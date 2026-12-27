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

const COMPUTE_POOL_BYTES: usize = 0x0200_0000;
pub(crate) const COMPUTE_LIST_BYTES: usize = 0x0000_4000;
const UMA_SEEDS: usize = COMPUTE_POOL_BYTES / 0x1000;
const COMPUTE_PREEMPT_BYTES: usize = 0x0000_4000;
const MAX_COMPUTE_PREEMPT_BYTES: usize = 0x0000_8000; /* 32 KiB (8 clusters, G15D) */
const COMPUTE_AUX_BYTES: usize = 0x0000_4000;
const COMPUTE_CTX_STORE_BYTES: usize = 0x0004_0000; /* 256 KiB (<=2 clusters) */
const MAX_COMPUTE_CTX_STORE_BYTES: usize = 0x0010_0000; /* 1 MiB (8 clusters, G15D) */
const C_POOL_GVA: u64 = 0x70_0400_0000;
const C_STATE_GVA: u64 = 0x70_0600_0000;
const C_LIST_GVA: u64 = 0x70_0602_0000;
const C_PREEMPT_GVA: u64 = 0x70_0603_0000;
const C_AUX_GVA: u64 = 0x70_0604_0000;
const C_CTX_STORE_GVA: u64 = 0x70_0608_0000;

pub(crate) const CLASSIC_RENDER_SLOTS: usize = 48;
/// Initial pass slots allocated for a new Classic render pool.
/// Deeper render pipelines grow the pool on demand in powers of two up to [`CLASSIC_RENDER_SLOTS`].
pub(crate) const CLASSIC_RENDER_INITIAL_SLOTS: usize = 4;
pub(crate) const CLASSIC_TPC_BYTES: usize = 0x0020_0000;
/// Each utile needs five tilemap bytes and eight TPC bytes per cluster.
/// A single cluster can use the full TPC for 512 × 512 utiles.
pub(crate) const CLASSIC_TILEMAP_BYTES: usize = CLASSIC_TPC_BYTES / 8 * 5;
const PB_HEAP_BLOCKS: u32 = 512;
pub(crate) const PB_HEAP_TIER1_BLOCKS: u32 = 1024;
pub(crate) const PB_HEAP_MAX_BLOCKS: u32 = 2048;
pub(crate) const PB_HEAP_BLOCK_BYTES: usize = 0x20000;
pub(crate) const PB_HEAP_BYTES: usize = (PB_HEAP_BLOCKS as usize) * PB_HEAP_BLOCK_BYTES;
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const PB_HEAP_MAX_BYTES: usize = (PB_HEAP_MAX_BLOCKS as usize) * PB_HEAP_BLOCK_BYTES;
pub(crate) const PB_HEAP_EXT_RANGES: [(u64, u64); 2] = [
    (PB_HEAP_GVA + PB_HEAP_BYTES as u64, (PB_HEAP_TIER1_BLOCKS - PB_HEAP_BLOCKS) as u64 * PB_HEAP_BLOCK_BYTES as u64),
    (PB_HEAP_GVA + (PB_HEAP_TIER1_BLOCKS as u64) * PB_HEAP_BLOCK_BYTES as u64, (PB_HEAP_MAX_BLOCKS - PB_HEAP_TIER1_BLOCKS) as u64 * PB_HEAP_BLOCK_BYTES as u64),
];
pub(crate) const PB_HEAP_TIER_BLOCKS: [u32; 3] = [PB_HEAP_BLOCKS, PB_HEAP_TIER1_BLOCKS, PB_HEAP_MAX_BLOCKS];
const PB_HEAP_GVA: u64 = 0x70_c000_0000;

#[inline]
pub(crate) const fn classic_pb_target_tier(in_flight: usize, slots: usize) -> usize {
    if in_flight >= 3 || slots >= 8 {
        2
    } else {
        0
    }
}

#[inline]
pub(crate) const fn classic_pb_tier_eligible(
    want_tier: usize, cur_blocks: u32, ext_bytes: u64, avail_bytes: u64, ledger_fits: bool,
) -> bool {
    want_tier > 0
        && want_tier < PB_HEAP_TIER_BLOCKS.len()
        && PB_HEAP_TIER_BLOCKS[want_tier] > cur_blocks
        && ledger_fits
        && avail_bytes >= ext_bytes.saturating_mul(4)
}
/// Shared per-pool 64-segment clustered tilemap buffer for multi-cluster Classic G15 GPUs
/// (`0x70_8000_0000..0x70_8100_0000`, between SCS compute pools and SCS compute records).
const CLASSIC_CT_GVA: u64 = 0x70_8000_0000;
pub(crate) const CLASSIC_CT_BYTES: usize = 0x0100_0000;
pub(crate) const CLASSIC_CT_PTE: u64 = PTE_GPU_SHARED_RW;
const CLASSIC_CT_RANGE: (u64, u64) = (CLASSIC_CT_GVA, CLASSIC_CT_BYTES as u64);

/// Leaf attributes of the memory of a Classic render pair that only the GPU touches while a VM
/// maps it: no firmware mapping, and no CPU write before the pair is unmapped. Generation 15 keeps
/// it in the GPU's L2 and the SLC, as `drm/asahi` does (g15/vm.rs, `LEAF_CACHED`). Its generation
/// 16 allocator maps it uncached, so that stays as it is.
pub(crate) const fn classic_gpu_only_pte(g15_abi: bool) -> u64 {
    if g15_abi {
        PTE_GPU_CACHED_RW
    } else {
        PTE_GPU_SHARED_RW
    }
}
const R_POOL_GVA: u64 = 0x70_1000_0000;
const R_STATE_GVA: u64 = 0x70_1200_0000;
const R_LIST_GVA: u64 = 0x70_1202_0000;
const R_AUX_GVA: u64 = 0x70_1203_0000;
const R_PB_PAGES_GVA: u64 = 0x70_1204_0000;
const R_PASS_BASE_GVA: u64 = 0x70_2000_0000;
const R_PASS_STRIDE_GVA: u64 = 0x0080_0000;
pub(crate) const CLASSIC_REINIT_IDLE: Delta = Delta::from_millis(50);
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

pub(crate) const CLASSIC_PASS_SLOT_BYTES: usize = {
    let mut slot = 0;
    let mut i = 0;
    while i < CLASSIC_PASS_SLOT_BOS.len() {
        slot += CLASSIC_PASS_SLOT_BOS[i];
        i += 1;
    }
    slot
};

pub(crate) const fn classic_render_base_bytes(seeds: u32) -> usize {
    let pool_bytes = (seeds as u64 * crate::rt::classic::SEED_BYTES) as usize;
    let state_bytes = crate::rt::classic::freelist_bytes(seeds) as usize;
    PB_HEAP_BYTES + pool_bytes + state_bytes + COMPUTE_LIST_BYTES
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn classic_render_pool_bytes(seeds: u32) -> usize {
    classic_render_base_bytes(seeds) + CLASSIC_RENDER_SLOTS * CLASSIC_PASS_SLOT_BYTES
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const CLASSIC_RENDER_BASE_BYTES: usize = classic_render_base_bytes(UMA_SEEDS as u32);

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const CLASSIC_RENDER_POOL_BYTES: usize = classic_render_pool_bytes(UMA_SEEDS as u32);

/// Target number of pass slots for a Classic render pool given `current` allocated slots and
/// `demand` concurrent renders (`in_flight + queued`). Starts at [`CLASSIC_RENDER_INITIAL_SLOTS`]
/// and doubles until it covers `demand`, capped at [`CLASSIC_RENDER_SLOTS`].
pub(crate) const fn classic_render_target_slots(current: usize, demand: usize) -> usize {
    let cap = CLASSIC_RENDER_SLOTS;
    if current >= cap {
        return cap;
    }
    let mut target = if current < CLASSIC_RENDER_INITIAL_SLOTS {
        CLASSIC_RENDER_INITIAL_SLOTS
    } else {
        current
    };
    let want = if demand > cap { cap } else { demand };
    while target < want {
        let next = target * 2;
        target = if next > cap { cap } else { next };
    }
    target
}

/// Shmem bytes of one VM's Classic compute pool for a given seed count, preemption buffer,
/// context-store size, and per-pipe scratch slot count.
const fn classic_compute_vm_bytes(
    seeds: u32,
    preempt_bytes: usize,
    ctx_bytes: usize,
    slots: usize,
) -> usize {
    let pool_bytes = (seeds as u64 * crate::rt::classic::SEED_BYTES) as usize;
    let state_bytes = crate::rt::classic::freelist_bytes(seeds) as usize;
    pool_bytes + state_bytes + COMPUTE_LIST_BYTES + slots * (preempt_bytes + ctx_bytes)
}

const R_PASS_TPC_OFF: u64 = 0x8_0000;
const R_PASS_TILEMAP_OFF: u64 = R_PASS_TPC_OFF + CLASSIC_TPC_BYTES as u64;
const R_PASS_SPAN_BYTES: u64 = R_PASS_TILEMAP_OFF + CLASSIC_TILEMAP_BYTES as u64;
const _: () = {
    assert!(CLASSIC_TILEMAP_BYTES % PAGE_SIZE == 0);
    assert!(R_PASS_SPAN_BYTES <= R_PASS_STRIDE_GVA);
};

pub(crate) const fn classic_render_client_ranges(
    seeds: u32,
) -> [(u64, u64); 6 + CLASSIC_RENDER_SLOTS] {
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let state_gva = R_POOL_GVA + pool_bytes;
    let state_bytes = crate::rt::classic::freelist_bytes(seeds);
    let list_gva = state_gva + state_bytes;
    let aux_gva = list_gva + 0x1_0000;
    let pb_pages_gva = list_gva + 0x2_0000;
    let mut r = [(0u64, 0u64); 6 + CLASSIC_RENDER_SLOTS];
    r[0] = (PB_HEAP_GVA, PB_HEAP_BYTES as u64);
    r[1] = (R_POOL_GVA, pool_bytes);
    r[2] = (state_gva, state_bytes);
    r[3] = (list_gva, COMPUTE_LIST_BYTES as u64);
    r[4] = (aux_gva, PAGE_SIZE as u64);
    r[5] = (pb_pages_gva, 0x8000);
    let mut s = 0;
    while s < CLASSIC_RENDER_SLOTS {
        r[6 + s] = (R_PASS_BASE_GVA + (s as u64) * R_PASS_STRIDE_GVA, R_PASS_SPAN_BYTES);
        s += 1;
    }
    r
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const CLASSIC_RENDER_CLIENT_RANGES: [(u64, u64); 6 + CLASSIC_RENDER_SLOTS] =
    classic_render_client_ranges(UMA_SEEDS as u32);

/// Maximum TA/FS ring entries a single Classic render pass can append.
pub(crate) const CLASSIC_MAX_TA_RING_ENTRIES: u32 = 5;
pub(crate) const CLASSIC_MAX_FS_RING_ENTRIES: u32 = 4;

const _: () = {
    assert!(CLASSIC_RENDER_SLOTS >= 16);
    assert!(R_PASS_SPAN_BYTES <= R_PASS_STRIDE_GVA);
    assert!(
        R_PASS_BASE_GVA + (CLASSIC_RENDER_SLOTS as u64) * R_PASS_STRIDE_GVA <= 0x70_6000_0000
    );
    assert!(CLASSIC_RENDER_SLOTS * (CLASSIC_MAX_TA_RING_ENTRIES as usize) < 0x100);
    assert!(CLASSIC_RENDER_SLOTS * (CLASSIC_MAX_FS_RING_ENTRIES as usize) < 0x100);
};

/// Every client-VM range of a VM's private Classic compute pool (`ensure_classic_compute_mapped`),
/// parameterized by the family's base UMA pool seeds (8192 = 32 MiB on 1/2 clusters; 32768 =
/// 128 MiB on G15C/G15D), preemption buffer size (16 KiB on <=4 clusters; 32 KiB on 8 clusters),
/// and context-store size (256 KiB on 1/2 clusters; 512 KiB on 4 clusters; 1 MiB on 8 clusters).
pub(crate) const fn classic_compute_client_ranges(
    seeds: u32,
    preempt_bytes: usize,
    ctx_bytes: usize,
) -> [(u64, u64); 6] {
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let state_gva = C_POOL_GVA + pool_bytes;
    let state_bytes = crate::rt::classic::freelist_bytes(seeds);
    let list_gva = state_gva + state_bytes;
    let preempt_gva = list_gva + 0x1_0000;
    let aux_gva = list_gva + 0x2_0000;
    let ctx_gva = list_gva + 0x6_0000;
    [
        (C_POOL_GVA, pool_bytes),
        (state_gva, state_bytes),
        (list_gva, COMPUTE_LIST_BYTES as u64),
        (preempt_gva, preempt_bytes as u64),
        (ctx_gva, ctx_bytes as u64),
        (aux_gva, COMPUTE_AUX_BYTES as u64),
    ]
}

const CLASSIC_COMPUTE_SCRATCH_STRIDE: u64 = 0x20_0000;

/// Client-VM `(preempt, context_store, aux)` ranges for Classic compute scratch slot `slot`
/// (`0..CLASSIC_VM_COMPUTE_PIPES`). Slot 0 sits at the legacy `C_PREEMPT_GVA`/`C_CTX_STORE_GVA`/
/// `C_AUX_GVA` offsets; additional slots step by `CLASSIC_COMPUTE_SCRATCH_STRIDE` (2 MiB) so
/// concurrent same-VM compute pipes never share preemption/context-store scratch.
pub(crate) const fn classic_compute_scratch_ranges(
    seeds: u32,
    preempt_bytes: usize,
    ctx_bytes: usize,
    slot: usize,
) -> [(u64, u64); 3] {
    let base = classic_compute_client_ranges(seeds, preempt_bytes, ctx_bytes);
    let off = (slot as u64) * CLASSIC_COMPUTE_SCRATCH_STRIDE;
    [
        (base[3].0 + off, base[3].1),
        (base[4].0 + off, base[4].1),
        (base[5].0 + off, base[5].1),
    ]
}

/// Choose a Classic compute scratch slot for `pipe`. Reuses any slot already bound to `pipe`
/// (same-pipe commands run FIFO in hardware), otherwise claims the first idle slot.
pub(crate) fn pick_classic_compute_scratch(slots: &[(u64, bool)], pipe: u64) -> Option<usize> {
    if pipe != 0 {
        if let Some(idx) = slots.iter().position(|&(last_pipe, _)| last_pipe == pipe) {
            return Some(idx);
        }
    }
    slots.iter().position(|&(_, busy)| !busy)
}

const _: () = {
    let base = classic_compute_client_ranges(
        UMA_SEEDS as u32,
        COMPUTE_PREEMPT_BYTES,
        COMPUTE_CTX_STORE_BYTES,
    );
    assert!(
        base[0].0 == C_POOL_GVA
            && base[1].0 == C_STATE_GVA
            && base[2].0 == C_LIST_GVA
            && base[3].0 == C_PREEMPT_GVA
            && base[4].0 == C_CTX_STORE_GVA
            && base[5].0 == C_AUX_GVA
    );
    let s0 = classic_compute_scratch_ranges(
        UMA_SEEDS as u32,
        COMPUTE_PREEMPT_BYTES,
        COMPUTE_CTX_STORE_BYTES,
        0,
    );
    assert!(s0[0].0 == base[3].0 && s0[1].0 == base[4].0 && s0[2].0 == base[5].0);
    let g15d = classic_compute_client_ranges(
        32768,
        MAX_COMPUTE_PREEMPT_BYTES,
        MAX_COMPUTE_CTX_STORE_BYTES,
    );
    assert!(g15d[3].0 + g15d[3].1 <= g15d[5].0);
    let mut s = 0;
    while s < crate::chip::CLASSIC_VM_COMPUTE_PIPES {
        let cur = classic_compute_scratch_ranges(
            32768,
            MAX_COMPUTE_PREEMPT_BYTES,
            MAX_COMPUTE_CTX_STORE_BYTES,
            s,
        );
        assert!(cur[0].0 + cur[0].1 <= cur[2].0);
        assert!(cur[2].0 + cur[2].1 <= cur[1].0);
        if s + 1 < crate::chip::CLASSIC_VM_COMPUTE_PIPES {
            let next = classic_compute_scratch_ranges(
                32768,
                MAX_COMPUTE_PREEMPT_BYTES,
                MAX_COMPUTE_CTX_STORE_BYTES,
                s + 1,
            );
            assert!(cur[1].0 + cur[1].1 <= next[0].0);
        } else {
            assert!(cur[1].0 + cur[1].1 <= R_POOL_GVA);
        }
        s += 1;
    }
    let rbase = classic_render_client_ranges(UMA_SEEDS as u32);
    assert!(
        rbase[1].0 == R_POOL_GVA
            && rbase[2].0 == R_STATE_GVA
            && rbase[3].0 == R_LIST_GVA
            && rbase[4].0 == R_AUX_GVA
            && rbase[5].0 == R_PB_PAGES_GVA
    );
    let r128 = classic_render_client_ranges(32768);
    assert!(r128[5].0 + r128[5].1 < CLASSIC_SCS_RENDER_RECORDS_GVA);
    assert!(r128[5].0 + r128[5].1 <= R_PASS_BASE_GVA);
};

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
    pub(crate) ct_gva: u64,
    pub(crate) ct_bytes: u64,
    pub(crate) ct_meta_gva: u64,
    pub(crate) ct_meta_bytes: u64,
}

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

struct ClassicRenderPassSlot {
    pre0: PinnedPages,
    pre1: PinnedPages,
    pre2: PinnedPages,
    heap_meta: PinnedPages,
    aux: PinnedPages,
    scene_list: PinnedPages,
    ct_meta: Option<PinnedPages>,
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
    ct_meta_gva: u64,
    ct_meta_bytes: usize,
    _charge: gem::MemReservation,
}

/// The firmware objects of a Classic render pool that firmware addresses directly: the UMA and
/// PB managers and the pages, blocks, ring and counters they point to (about 100 KiB). A pair
/// keeps them when its idle pool is trimmed and builds its next pool on them, so a manager of a
/// pair never moves and firmware never sees a freed one. A VM's next render on the pair reseeds
/// them in place, as a handover to another VM does.
pub(crate) struct ClassicRenderManagers {
    uma_aux_fw: FwObj,
    uma_desc_fw: FwObj,
    uma_submitted_fw: FwObj,
    pb_pages_fw: FwObj,
    pb_blocks_fw: FwObj,
    pb_ring_fw: FwObj,
    pb_counter_fw: FwObj,
    pb_mgr_fw: FwObj,
}

impl ClassicRenderManagers {
    #[inline(never)]
    fn new(fw: &Firmware) -> Result<KBox<Self>> {
        KBox::try_init(
            try_init!(Self {
                uma_aux_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                /* Keep uma_desc_fw and pb_mgr_fw uncached: VM handover reseeds them from CPU. */
                uma_desc_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                uma_submitted_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_pages_fw: fw.alloc_fw_obj_wc_nosync(0x8000, true)?,
                pb_blocks_fw: fw.alloc_fw_obj_wb_fw_cached_nosync(0x8000)?,
                pb_ring_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_counter_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_mgr_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
            }? Error),
            GFP_KERNEL,
        )
    }
}

pub(crate) struct ClassicRenderPool {
    fw: Arc<Firmware>,
    pb_heap: PinnedPages,
    pb_heap_ext: [Option<PinnedPages>; 2],
    pb_ext_charges: [Option<gem::MemReservation>; 2],
    pb_mgr_ext: [Option<FwObj>; 2],
    pb_blocks_ext: [Option<FwObj>; 2],
    active_pb_mgr_va: AtomicU64,
    pb_mapped_blocks: AtomicU32,
    pb_active_blocks: AtomicU32,
    uma_pool: PinnedPages,
    uma_state: PinnedPages,
    uma_list: PinnedPages,
    managers: KBox<ClassicRenderManagers>,
    parameter_id: u32,
    uma_seeds: u32,
    is_g15_abi: bool,
    uma_submitted: AtomicU64,
    last_reset_gen: AtomicU64,
    scrubbed_rgen: AtomicU64,
    last_vm_id: AtomicU32,
    owner_vm_uid: AtomicU64,
    ct: Option<PinnedPages>,
    ct_meta_cap: usize,
    ct_meta_dirty: [AtomicU64; CLASSIC_RENDER_SLOTS],
    slots: KVec<ClassicRenderPassSlot>,
    _charge: gem::MemReservation,
}

pub(crate) fn prepare_unlocked<T>(
    lock: &Mutex<Option<T>>, preparing: &AtomicBool, needed: impl FnOnce(Option<&T>) -> bool,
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

/// Both preparation and last-queue teardown can take the render pair out
/// of its slot. An empty slot proves idleness only outside those sections.
/// They can take the VM lock, which the scanner already holds, so never wait.
pub(crate) fn classic_render_drained<T>(
    prep: &Mutex<()>, slot: &Mutex<Option<T>>, idle: impl FnOnce(&T) -> bool,
) -> bool {
    let Some(_prep) = prep.try_lock() else { return false };
    let Some(pipe) = slot.try_lock() else { return false };
    pipe.as_ref().is_none_or(idle)
}

/// Keeps renders off a VM whose render pair is `idle` while the result is held: no submit is
/// inside `gate` and none left a command behind, so the next render first prepares the pair,
/// which takes `prep`. The caller holds the VM lock.
pub(crate) fn hold_idle_pair<'a>(
    gate: &Residency, prep: &'a Mutex<()>, idle: impl FnOnce() -> bool,
) -> Option<MutexGuard<'a, ()>> {
    let newly_closed = gate.close_idle()?;
    let held = if idle() { prep.try_lock() } else { None };
    if newly_closed {
        gate.reopen();
    }
    held
}

/// What the scrub work did with the pool of a render pair that an open VM holds.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum OpenPairStep {
    /// The VM has no pool to give back.
    Skip,
    /// Look again after this long.
    Wait(Delta),
    /// The pool can be freed, or was.
    Trim,
}

impl OpenPairStep {
    pub(crate) fn new(has_pool: bool, since_submit: Delta, idle: Delta) -> Self {
        if !has_pool {
            Self::Skip
        } else if since_submit < idle {
            Self::Wait(idle - since_submit)
        } else {
            Self::Trim
        }
    }

    /// The step for several VMs that were all left alone.
    pub(crate) fn earliest(self, other: Self) -> Self {
        match (self, other) {
            (Self::Wait(a), Self::Wait(b)) => Self::Wait(a.min(b)),
            (Self::Skip, step) | (step, _) => step,
        }
    }
}

pub(crate) const fn classic_ready_inline(pool: bool, mapped: bool, recovery_scrub: bool) -> bool {
    pool && mapped && !recovery_scrub
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn classic_uma_seed_qword(list: bool, q: usize, pool_gva: u64) -> u64 {
    classic_uma_qword(list, q, pool_gva, UMA_SEEDS as u32)
}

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

pub(crate) const fn classic_recovery_scrub(
    rendered_rgen: u64,
    scrubbed_rgen: u64,
    cur_rgen: u64,
) -> bool {
    rendered_rgen != cur_rgen && scrubbed_rgen != cur_rgen
}

impl ClassicRenderPool {
    pub(crate) fn recovery_scrub_pending(&self) -> bool {
        classic_recovery_scrub(
            self.last_reset_gen.load(Ordering::Acquire),
            self.scrubbed_rgen.load(Ordering::Acquire),
            self.fw.reset_generation(),
        )
    }

    pub(crate) fn owner(&self) -> u64 {
        self.owner_vm_uid.load(Ordering::Acquire)
    }

    pub(crate) fn slot_count(&self) -> usize {
        self.slots.len()
    }

    fn pb_mgr_ext_for_blocks(&self, blocks: u32) -> Option<&FwObj> {
        match blocks {
            PB_HEAP_TIER1_BLOCKS => self.pb_mgr_ext[0].as_ref(),
            PB_HEAP_MAX_BLOCKS => self.pb_mgr_ext[1].as_ref(),
            _ => None,
        }
    }

    fn pb_blocks_ext_for_blocks(&self, blocks: u32) -> Option<&FwObj> {
        match blocks {
            PB_HEAP_TIER1_BLOCKS => self.pb_blocks_ext[0].as_ref(),
            PB_HEAP_MAX_BLOCKS => self.pb_blocks_ext[1].as_ref(),
            _ => None,
        }
    }

    /// Releases pass slots grown beyond [`CLASSIC_RENDER_INITIAL_SLOTS`] once a pair is idle and
    /// unmapped from every VM. Returns `true` if any extra slots were freed.
    pub(crate) fn trim_extra_slots(&mut self) -> bool {
        if self.slots.len() > CLASSIC_RENDER_INITIAL_SLOTS {
            self.slots.truncate(CLASSIC_RENDER_INITIAL_SLOTS);
            true
        } else {
            false
        }
    }

    /// Frees a pool that no VM maps and firmware has finished with, keeping its managers for the
    /// pair's next pool. The pass slots, PB heap and UMA pool (up to about 450 MiB) reach the GPU
    /// only through the VM that holds the pair, which unmapped them before it returned the pair
    /// or gave back the pool; firmware reads a pass slot's scene and TPC only for a render queued
    /// on it, and both happen only once every render of the pair has retired.
    #[inline(never)]
    pub(crate) fn trim(pool: KBox<Self>) -> KBox<ClassicRenderManagers> {
        KBox::into_inner(pool).managers
    }

    /// Zeroes any bytes dirtied by a previous clustered render on pass slot `rslot` and records
    /// `next_dirty` bytes for the upcoming clustered render without sleeping under locks.
    pub(crate) fn prepare_ct_meta(&self, rslot: usize, next_dirty: u64) -> Result {
        let sidx = rslot % CLASSIC_RENDER_SLOTS;
        let prev = self.ct_meta_dirty[sidx].swap(next_dirty, Ordering::AcqRel);
        if prev > 0 {
            if let Some(sl) = self.slots.get(sidx) {
                if let Some(ref ct_meta) = sl.ct_meta {
                    let len = (prev as usize).min(sl.ct_meta_bytes);
                    if len > 0 {
                        if let Some(cpu) = ct_meta.cpu() {
                            // SAFETY: `len <= sl.ct_meta_bytes <= ct_meta.size()` and `cpu` is a
                            // live WC vmap owned by `sl.ct_meta`; slot `sidx` is retired/exclusive.
                            unsafe { core::ptr::write_bytes(cpu, 0, len); }
                            shim::dsb_sy();
                        } else {
                            ct_meta.zero(0, len)?;
                        }
                    }
                }
            }
        }
        Ok(())
    }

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

struct ClassicComputeScratch {
    preempt: PinnedPages,
    context_store: PinnedPages,
    aux_fw: FwObj,
    its_fw: FwObj,
    last_pipe: u64,
    fence: Option<Fence>,
}

struct VmClassicComputeState {
    manager: Arc<ClassicScsFw>,
    submitted: u64,
    last_rgen: u64,
    _charge: gem::MemReservation,
    pool: PinnedPages,
    pool_state: PinnedPages,
    page_list: PinnedPages,
    scratch: KVec<ClassicComputeScratch>,
}

pub(crate) const CLASSIC_SCS_UNITS: usize = 2;
/// Base compute uses hardware UMA slot 1; SCS units start at slot 2 so they never collide.
pub(crate) const CLASSIC_SCS_UMA_BASE: u32 = 2;
const _: () = assert!(CLASSIC_SCS_UMA_BASE + CLASSIC_SCS_UNITS as u32 <= 32);

pub(crate) const fn classic_scs_pool_gva(k: usize) -> u64 {
    0x70_6000_0000 + (k as u64) * crate::rt::classic::POOL_WINDOW
}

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
const _: () = assert!(
    classic_scs_pool_gva(CLASSIC_SCS_UNITS) <= 0x70_8000_0000
        && C_PREEMPT_OFF + MAX_COMPUTE_PREEMPT_BYTES as u64 <= C_AUX_OFF
        && classic_scs_records_gva(CLASSIC_SCS_UNITS - 1)
            + C_CTX_STORE_OFF
            + MAX_COMPUTE_CTX_STORE_BYTES as u64
            <= PB_HEAP_GVA
);

/// Every client-VM range of SCS unit `k` with a pool of `seeds`, preemption buffer
/// `preempt_bytes`, and context store `ctx_bytes`.
pub(crate) const fn classic_scs_ranges_with_sizes(
    k: usize,
    seeds: u32,
    preempt_bytes: usize,
    ctx_bytes: usize,
) -> [(u64, u64); 6] {
    let pool = classic_scs_pool_gva(k);
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let r = classic_scs_records_gva(k);
    [
        (pool, pool_bytes),
        (pool + pool_bytes, crate::rt::classic::freelist_bytes(seeds)),
        (r + C_LIST_OFF, COMPUTE_LIST_BYTES as u64),
        (r + C_PREEMPT_OFF, preempt_bytes as u64),
        (r + C_CTX_STORE_OFF, ctx_bytes as u64),
        (r + C_AUX_OFF, COMPUTE_AUX_BYTES as u64),
    ]
}

/// Every client-VM range of SCS unit `k` with a pool of `seeds` and context store `ctx_bytes`.
pub(crate) const fn classic_scs_ranges_with_ctx(
    k: usize,
    seeds: u32,
    ctx_bytes: usize,
) -> [(u64, u64); 6] {
    classic_scs_ranges_with_sizes(k, seeds, COMPUTE_PREEMPT_BYTES, ctx_bytes)
}

/// Every client-VM range of SCS unit `k` with a pool of `seeds` and the default 256 KiB context store.
pub(crate) const fn classic_scs_ranges(k: usize, seeds: u32) -> [(u64, u64); 6] {
    classic_scs_ranges_with_ctx(k, seeds, COMPUTE_CTX_STORE_BYTES)
}

/// Leaf attributes of range `i` of an SCS reservation (`classic_scs_ranges_with_sizes`,
/// `classic_scs_render_ranges`). Range 0 is the pool: the private memory and traversal stacks of
/// the shaders. Only they load and store it, as it has no CPU mapping and no firmware address, so
/// it can live in the GPU's L2 and the SLC. The CPU seeds the free list and the page list, and
/// firmware shares the auxiliary page, so every other range stays uncached.
pub(crate) const fn classic_scs_pte(i: usize) -> u64 {
    if i == 0 {
        PTE_GPU_CACHED_RW
    } else {
        PTE_GPU_SHARED_RW
    }
}

/// Encode a Classic compute UMA manager (`d`, at least 0xa0 bytes) at `desc_va` for UMA slot
/// `uma_slot`: its freelist at `state_gva` of `records`, `seeds` seeds, its page list at
/// `list_gva` and their valid rows, its submission counter at `counter_va` (stock
/// `compute_uma_manager_image`, g16/fw/buffer.rs:210-258). +0x00 names the manager itself, as
/// the slot can outlive any work descriptor.
#[allow(clippy::too_many_arguments)]
pub(crate) fn encode_classic_compute_uma_manager(
    d: &mut [u8], desc_va: u64, uma_slot: u32, state_gva: u64, list_gva: u64, counter_va: u64,
    seeds: u32, records: u32,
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
    put_u32(d, 0x5c, 1);
    put_u32(d, 0x84, 1);
    put_u32(d, 0x94, 2);
}

pub(crate) struct ClassicScsFw {
    desc: FwObj,
    counter: FwObj,
}

struct ClassicScsUnit {
    fw: Arc<ClassicScsFw>,
    its_fw: FwObj,
    aux_fw: FwObj,
    pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    preempt: PinnedPages,
    context_store: PinnedPages,
    submitted: u64,
}

struct VmClassicScs {
    _charge: gem::MemReservation,
    seeds: u32,
    units: KVec<ClassicScsUnit>,
    next: usize,
}

const CLASSIC_SCS_RENDER_POOL_GVA: u64 = 0x70_d000_0000;
const CLASSIC_SCS_RENDER_RECORDS_GVA: u64 = R_POOL_GVA + 0x850_0000;
const R_LIST_OFF: u64 = R_LIST_GVA - R_STATE_GVA;
const R_AUX_OFF: u64 = R_AUX_GVA - R_STATE_GVA;
const _: () = assert!(
    R_LIST_OFF == 0x2_0000
        && R_AUX_OFF == 0x3_0000
        && CLASSIC_SCS_RENDER_POOL_GVA == PB_HEAP_GVA + 0x1000_0000
        && CLASSIC_SCS_RENDER_POOL_GVA + crate::rt::classic::WIDE_RENDER_WINDOW
            <= DEFAULT_KERNEL_HOLE_END
        && CLASSIC_SCS_RENDER_RECORDS_GVA > R_PB_PAGES_GVA + 0x8000
        && CLASSIC_SCS_RENDER_RECORDS_GVA + R_AUX_OFF + PAGE_SIZE as u64 <= R_PASS_BASE_GVA
);

pub(crate) const fn classic_scs_render_ranges(seeds: u32) -> [(u64, u64); 4] {
    let pool_bytes = seeds as u64 * crate::rt::classic::SEED_BYTES;
    let r = CLASSIC_SCS_RENDER_RECORDS_GVA;
    [
        (CLASSIC_SCS_RENDER_POOL_GVA, pool_bytes),
        (CLASSIC_SCS_RENDER_POOL_GVA + pool_bytes, crate::rt::classic::freelist_bytes(seeds)),
        (r + R_LIST_OFF, COMPUTE_LIST_BYTES as u64),
        (r + R_AUX_OFF, PAGE_SIZE as u64),
    ]
}

pub(crate) struct ClassicScsRender {
    _charge: gem::MemReservation,
    seeds: u32,
    fw: Arc<ClassicScsFw>,
    aux_fw: FwObj,
    pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    submitted: u64,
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
    pub(crate) alias_epoch: u64,
    pub(crate) any: bool,
    pub(crate) overflow: bool,
    pub(crate) unresolved_fast: bool,
}

impl ObjectSpans {
    pub(crate) const fn empty() -> Self {
        Self {
            spans: [ObjSpan { object: 0, start: 0, end: 0 }; MAX_FOOTPRINT_OBJECTS],
            count: 0,
            alias_epoch: 0,
            any: false,
            overflow: false,
            unresolved_fast: false,
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn unaliased(alias_epoch: u64) -> Self {
        Self {
            spans: [ObjSpan { object: 0, start: 0, end: 0 }; MAX_FOOTPRINT_OBJECTS],
            count: 0,
            alias_epoch,
            any: false,
            overflow: false,
            unresolved_fast: true,
        }
    }

    #[inline]
    pub(crate) fn reset_empty(&mut self) {
        self.count = 0;
        self.alias_epoch = 0;
        self.any = false;
        self.overflow = false;
        self.unresolved_fast = false;
    }

    #[inline]
    pub(crate) fn reset_unaliased(&mut self, alias_epoch: u64) {
        self.count = 0;
        self.alias_epoch = alias_epoch;
        self.any = false;
        self.overflow = false;
        self.unresolved_fast = true;
    }

    #[inline]
    pub(crate) fn copy_into(&self, dst: &mut Self) {
        dst.count = self.count;
        dst.alias_epoch = self.alias_epoch;
        dst.any = self.any;
        dst.overflow = self.overflow;
        dst.unresolved_fast = self.unresolved_fast;
        if self.any && !self.overflow && self.count != 0 {
            dst.spans[..self.count].copy_from_slice(&self.spans[..self.count]);
        }
    }

    pub(crate) fn push(&mut self, object: usize, start: u64, end: u64) {
        if end <= start { return; }
        self.any = true;
        if let Some(slot) = self.spans.get_mut(self.count) {
            *slot = ObjSpan { object, start, end };
            self.count += 1;
        } else {
            self.overflow = true;
        }
    }
}

pub(crate) struct VmMapping {
    pub(crate) size: u64,
    pub(crate) bo_offset: u64,
    pub(crate) prot: u32,
    pub(crate) single_page: bool,
    pub(crate) evicted: bool,
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) kunit_bo_key: u16,
    pub(crate) _bo: Option<ARef<AuroraBo>>,
}

const _: () = assert!(core::mem::size_of::<VmMapping>() == 32);

impl VmMapping {
    #[inline]
    fn bo_key(&self) -> usize {
        if let Some(bo) = self._bo.as_ref() {
            return bo.as_raw() as usize;
        }
        #[cfg(CONFIG_KUNIT = "y")]
        {
            return usize::from(self.kunit_bo_key);
        }
        #[cfg(not(CONFIG_KUNIT = "y"))]
        {
            0
        }
    }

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
            evicted: self.evicted,
            #[cfg(CONFIG_KUNIT = "y")]
            kunit_bo_key: self.kunit_bo_key,
            _bo: self._bo.clone(),
        }
    }
}

type MapNode = RBTreeNodeReservation<u64, VmMapping>;
type BoCountNode = RBTreeNodeReservation<usize, u32>;

const SPARE_MAP_NODES: usize = 16;

fn reserve_map_nodes(nodes: &mut KVec<MapNode>, target: usize) -> Result {
    if nodes.len() >= target {
        return Ok(());
    }
    nodes.reserve(target - nodes.len(), GFP_KERNEL_ACCOUNT)?;
    while nodes.len() < target {
        if shim::cond_resched_or_fatal() {
            return Err(EINTR);
        }
        let node = MapNode::new(GFP_KERNEL_ACCOUNT)?;
        if let Err(PushError(node)) = nodes.push_within_capacity(node) {
            drop(node);
            return Err(ENOMEM);
        }
    }
    Ok(())
}

fn reserve_bo_count_nodes(nodes: &mut KVec<BoCountNode>, target: usize) -> Result {
    if nodes.len() >= target {
        return Ok(());
    }
    nodes.reserve(target - nodes.len(), GFP_KERNEL_ACCOUNT)?;
    while nodes.len() < target {
        if shim::cond_resched_or_fatal() {
            return Err(EINTR);
        }
        let node = BoCountNode::new(GFP_KERNEL_ACCOUNT)?;
        if let Err(PushError(node)) = nodes.push_within_capacity(node) {
            drop(node);
            return Err(ENOMEM);
        }
    }
    Ok(())
}

fn note_mapping_removed(
    bo_counts: &mut RBTree<usize, u32>,
    bo_spare: &mut KVec<BoCountNode>,
    aliased_bos: &mut u32,
    single_page_maps: &mut u32,
    bo_key: usize,
    single_page: bool,
) {
    if single_page {
        *single_page_maps = single_page_maps.saturating_sub(1);
    }
    if bo_key != 0 {
        if let Some(mut cur) = bo_counts.cursor_lower_bound_mut(&bo_key) {
            if *cur.current().0 == bo_key {
                let next_cnt = cur.current().1.saturating_sub(1);
                if next_cnt == 1 {
                    *aliased_bos = aliased_bos.saturating_sub(1);
                }
                if next_cnt == 0 {
                    let (_, node) = cur.remove_current();
                    let _ = bo_spare.push_within_capacity(node.into_reservation());
                } else {
                    *cur.current_mut().1 = next_cnt;
                }
            }
        }
    }
}

pub(crate) struct Mappings {
    tree: RBTree<u64, VmMapping>,
    spare: KVec<MapNode>,
    bo_counts: RBTree<usize, u32>,
    bo_spare: KVec<BoCountNode>,
    aliased_bos: u32,
    single_page_maps: u32,
    fallback_alias: bool,
}

impl Mappings {
    /// Follow the cached unmap sequence for all live aliases of one BO.
    /// Keep logical protections intact for restore. Already displaced aliases
    /// point at scratch and must not be rewritten during a subsequent scan.
    pub(crate) fn displace(
        &mut self, pt: &mut PgTable, scratch: u64, selected: impl Fn(&VmMapping) -> bool,
        flush: impl Fn(),
    ) {
        let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let rw = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
            | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
        let mut vas = [0u64; 8];
        let mut n = 0usize;
        let mut overflow = false;
        let mut downgraded = false;
        for (&va, m) in self.tree.iter() {
            if !m.evicted && selected(m) {
                if n < vas.len() {
                    vas[n] = va;
                    n += 1;
                } else {
                    overflow = true;
                }
                if m.prot & cached != 0 {
                    pt.reprot_user(va, m.size, m.prot & !cached);
                    downgraded = true;
                }
            }
        }
        if n == 0 {
            return;
        }
        if downgraded {
            flush();
            let _ = pt.take_need_full_tlbi();
        }
        if !overflow {
            for &va in &vas[..n] {
                if let Some(m) = self.tree.get(&va) {
                    pt.clear_range(va, m.size);
                }
            }
            flush();
            let _ = pt.take_need_full_tlbi();
            for &va in &vas[..n] {
                if let Some(m) = self.tree.get_mut(&va) {
                    pt.write_user(va, m.size, rw, |_| scratch);
                    m.evicted = true;
                }
            }
            flush();
            let _ = pt.take_need_full_tlbi();
            return;
        }

        for (&va, m) in self.tree.iter() {
            if !m.evicted && selected(m) {
                pt.clear_range(va, m.size);
            }
        }
        flush();
        let _ = pt.take_need_full_tlbi();
        for (&va, m) in self.tree.iter_mut() {
            if !m.evicted && selected(m) {
                pt.write_user(va, m.size, rw, |_| scratch);
                m.evicted = true;
            }
        }
        flush();
        let _ = pt.take_need_full_tlbi();
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Self {
        Self {
            tree: RBTree::new(),
            spare: KVec::new(),
            bo_counts: RBTree::new(),
            bo_spare: KVec::new(),
            aliased_bos: 0,
            single_page_maps: 0,
            fallback_alias: false,
        }
    }

    pub(crate) fn with_spare_capacity(cap: usize, gfp: kernel::alloc::Flags) -> Result<Self> {
        Ok(Self {
            tree: RBTree::new(),
            spare: KVec::with_capacity(cap, gfp)?,
            bo_counts: RBTree::new(),
            bo_spare: KVec::with_capacity(cap, gfp)?,
            aliased_bos: 0,
            single_page_maps: 0,
            fallback_alias: false,
        })
    }

    #[inline]
    pub(crate) fn spare_len(&self) -> usize {
        self.spare.len()
    }

    #[inline]
    pub(crate) fn bo_spare_len(&self) -> usize {
        self.bo_spare.len()
    }

    #[inline]
    pub(crate) fn has_aliases(&self) -> bool {
        self.fallback_alias || self.aliased_bos != 0 || self.single_page_maps != 0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn reserve(&mut self, inserts: usize, gfp: kernel::alloc::Flags) -> Result {
        if self.spare.len() < inserts {
            self.spare.reserve(inserts.max(SPARE_MAP_NODES) - self.spare.len(), gfp)?;
            while self.spare.len() < inserts {
                let node = MapNode::new(gfp)?;
                if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                    drop(node);
                    return Err(ENOMEM);
                }
            }
        }
        if self.bo_spare.len() < inserts {
            self.bo_spare.reserve(inserts.max(SPARE_MAP_NODES) - self.bo_spare.len(), gfp)?;
            while self.bo_spare.len() < inserts {
                let node = BoCountNode::new(gfp)?;
                if let Err(PushError(node)) = self.bo_spare.push_within_capacity(node) {
                    drop(node);
                    return Err(ENOMEM);
                }
            }
        }
        Ok(())
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn reserve_map_only(&mut self, inserts: usize, gfp: kernel::alloc::Flags) -> Result {
        if self.spare.len() < inserts {
            self.spare.reserve(inserts.max(SPARE_MAP_NODES) - self.spare.len(), gfp)?;
            while self.spare.len() < inserts {
                let node = MapNode::new(gfp)?;
                if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                    drop(node);
                    return Err(ENOMEM);
                }
            }
        }
        Ok(())
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn kunit_simulate_map_only_refill_passes(n_maps: usize) -> Result<usize> {
        let mut maps = Self::with_spare_capacity(SPARE_MAP_NODES, GFP_KERNEL)?;
        let mut total_passes = 0usize;
        for i in 0..n_maps {
            let mut prep_nodes: KVec<MapNode> = KVec::new();
            let mut prep_bo_nodes: KVec<BoCountNode> = KVec::new();
            let mut attempt = 0u32;
            loop {
                total_passes += 1;
                let inserts = 2usize;
                let map_ops = 1usize;
                let shared_nodes = if attempt == 0 { maps.spare_len() } else { 0 };
                let shared_bo_nodes = if attempt == 0 { maps.bo_spare_len() } else { 0 };
                let need_nodes = inserts.saturating_sub(shared_nodes);
                let need_bo_nodes = map_ops.saturating_sub(shared_bo_nodes);
                if prep_nodes.len() < need_nodes || prep_bo_nodes.len() < need_bo_nodes {
                    let refill_spares = need_nodes > 0 || need_bo_nodes > 0;
                    let target_map = if refill_spares {
                        inserts.saturating_add(SPARE_MAP_NODES)
                    } else {
                        inserts
                    };
                    let target_bo = if refill_spares {
                        map_ops.saturating_add(SPARE_MAP_NODES)
                    } else {
                        map_ops
                    };
                    reserve_map_nodes(&mut prep_nodes, target_map)?;
                    reserve_bo_count_nodes(&mut prep_bo_nodes, target_bo)?;
                    attempt += 1;
                    continue;
                }
                maps.insert_from(
                    (i as u64 + 1) * 0x4000,
                    VmMapping {
                        size: 0x4000,
                        bo_offset: 0,
                        prot: 0,
                        single_page: false,
                        evicted: false,
                        kunit_bo_key: (i as u16) + 1,
                        _bo: None,
                    },
                    &mut prep_nodes,
                    &mut prep_bo_nodes,
                );
                maps.absorb_spare(&mut prep_nodes, &mut prep_bo_nodes);
                maps.trim();
                break;
            }
        }
        assert!(!maps.has_aliases());
        Ok(total_passes)
    }

    pub(crate) fn trim(&mut self) {
        self.spare.truncate(SPARE_MAP_NODES);
        self.bo_spare.truncate(SPARE_MAP_NODES);
    }

    pub(crate) fn absorb_spare(
        &mut self,
        extra: &mut KVec<MapNode>,
        bo_extra: &mut KVec<BoCountNode>,
    ) {
        while self.spare.len() < SPARE_MAP_NODES {
            let Some(node) = extra.pop() else {
                break;
            };
            if let Err(PushError(node)) = self.spare.push_within_capacity(node) {
                let _ = extra.push_within_capacity(node);
                break;
            }
        }
        while self.bo_spare.len() < SPARE_MAP_NODES {
            let Some(node) = bo_extra.pop() else {
                break;
            };
            if let Err(PushError(node)) = self.bo_spare.push_within_capacity(node) {
                let _ = bo_extra.push_within_capacity(node);
                break;
            }
        }
    }

    fn note_mapping_added(
        &mut self,
        bo_key: usize,
        single_page: bool,
        bo_extra: &mut KVec<BoCountNode>,
    ) -> bool {
        let mut alias_created = false;
        if single_page {
            self.single_page_maps = self.single_page_maps.saturating_add(1);
            alias_created = true;
        }
        if bo_key != 0 {
            if let Some(cnt) = self.bo_counts.get_mut(&bo_key) {
                *cnt = cnt.saturating_add(1);
                if *cnt == 2 {
                    self.aliased_bos = self.aliased_bos.saturating_add(1);
                    alias_created = true;
                }
            } else if let Some(node) = bo_extra.pop().or_else(|| self.bo_spare.pop()) {
                self.bo_counts.insert(node.into_node(bo_key, 1));
            } else {
                kernel::pr_warn_once!(
                    "drm_aurora: no reserved BO count node, falling back to full alias scans\n"
                );
                self.fallback_alias = true;
                alias_created = true;
            }
        }
        alias_created
    }

    fn last_at_or_before(&self, va: u64) -> Option<u64> {
        match self.tree.cursor_lower_bound(&va) {
            Some(c) if *c.current().0 == va => Some(va),
            Some(c) => c.peek_prev().map(|(k, _)| *k),
            None => self.tree.cursor_back().map(|c| *c.current().0),
        }
    }

    #[inline]
    fn start_before(&self, va: u64) -> Option<u64> {
        self.last_at_or_before(va.checked_sub(1)?)
    }

    pub(crate) fn find(&self, va: u64) -> Option<(u64, &VmMapping)> {
        let start = self.last_at_or_before(va)?;
        let m = self.tree.get(&start)?;
        (start.saturating_add(m.size) > va).then_some((start, m))
    }

    pub(crate) fn for_each_overlapping(
        &mut self, va: u64, size: u64, mut f: impl FnMut(u64, &VmMapping),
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

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn count_overlapping(&mut self, va: u64, size: u64) -> usize {
        self.count_overlapping_cached(va, size).0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn insert(&mut self, va: u64, m: VmMapping) -> bool {
        let mut empty = KVec::new();
        let mut bo_empty = KVec::new();
        self.insert_from(va, m, &mut empty, &mut bo_empty)
    }

    pub(crate) fn insert_from(
        &mut self,
        va: u64,
        m: VmMapping,
        extra: &mut KVec<MapNode>,
        bo_extra: &mut KVec<BoCountNode>,
    ) -> bool {
        let bo_key = m.bo_key();
        let single_page = m.single_page;
        match extra.pop().or_else(|| self.spare.pop()) {
            Some(node) => {
                self.tree.insert(node.into_node(va, m));
                self.note_mapping_added(bo_key, single_page, bo_extra)
            }
            None => {
                kernel::pr_warn_once!(
                    "drm_aurora: no reserved mapping node, leaking a BO reference\n"
                );
                core::mem::forget(m);
                self.fallback_alias = true;
                true
            }
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn clear(&mut self, va: u64, size: u64, dead: &mut KVVec<ARef<AuroraBo>>) -> bool {
        let mut empty = KVec::new();
        let mut bo_empty = KVec::new();
        self.clear_with(va, size, dead, &mut empty, &mut bo_empty).0
    }

    pub(crate) fn clear_with(
        &mut self,
        va: u64,
        size: u64,
        dead: &mut KVVec<ARef<AuroraBo>>,
        extra: &mut KVec<MapNode>,
        bo_extra: &mut KVec<BoCountNode>,
    ) -> (bool, bool) {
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
                let alias_created = self.insert_from(end, right, extra, bo_extra);
                return (true, alias_created);
            }
        }
        let mut cur = self.tree.cursor_lower_bound_mut(&va);
        while let Some(mut c) = cur {
            let start = *c.current().0;
            if start < va || start >= end {
                break;
            }
            hit = true;
            let m_end = start.saturating_add(c.current().1.size);
            if m_end > end {
                let tail = c.current().1.tail_from(start, m_end, end);
                let (_, node) = c.remove_current();
                self.tree.insert(node.into_reservation().into_node(end, tail));
                break;
            }
            let bo_key = c.current().1.bo_key();
            let single_page = c.current().1.single_page;
            let bo = c.current_mut().1._bo.take();
            let (next, node) = c.remove_current();
            note_mapping_removed(
                &mut self.bo_counts,
                &mut self.bo_spare,
                &mut self.aliased_bos,
                &mut self.single_page_maps,
                bo_key,
                single_page,
            );
            if let Some(bo) = bo {
                if let Err(PushError(bo)) = dead.push_within_capacity(bo) {
                    kernel::pr_warn_once!("drm_aurora: unbind list full, leaking a BO reference\n");
                    core::mem::forget(bo);
                }
            }
            let _ = self.spare.push_within_capacity(node.into_reservation());
            cur = next;
        }
        (hit, false)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn iter(&self) -> impl Iterator<Item = (u64, &VmMapping)> {
        self.tree.iter().map(|(k, m)| (*k, m))
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn is_empty(&self) -> bool {
        self.tree.is_empty()
    }

    pub(crate) fn take_all(&mut self) -> (RBTree<u64, VmMapping>, RBTree<usize, u32>) {
        self.aliased_bos = 0;
        self.single_page_maps = 0;
        self.fallback_alias = false;
        (core::mem::take(&mut self.tree), core::mem::take(&mut self.bo_counts))
    }
}

/// Maximum disjoint spans tracked for range TLB invalidation before falling back to an ASID flush.
const MAX_COALESCED_TLBI_RANGES: usize = 32;

/// Maximum op count scanned when a batch contains out-of-order (non-monotone) VAs, bounding the
/// pairwise overlap check in `next_disjoint_run` to O(1) work per op.
const DISJOINT_RUN_UNORDERED_CAP: usize = 64;

/// Fixed-capacity sorted set of disjoint half-open `[start, end)` VA spans with online coalescing.
///
/// Adjacent or overlapping ranges merge immediately on insertion, so multi-op sparse binds with
/// hundreds of contiguous tiles collapse into a handful of spans without prematurely falling back
/// to an ASID flush. If inserting a disjoint span would exceed capacity, `overflowed` latches
/// fail-closed so callers fall back to `tlbi_asid`.
#[derive(Clone, Copy)]
pub(crate) struct TlbiSpans {
    spans: [(u64, u64); MAX_COALESCED_TLBI_RANGES],
    len: usize,
    overflowed: bool,
}

impl Default for TlbiSpans {
    fn default() -> Self {
        Self::new()
    }
}

impl TlbiSpans {
    #[inline]
    pub(crate) const fn new() -> Self {
        Self {
            spans: [(0, 0); MAX_COALESCED_TLBI_RANGES],
            len: 0,
            overflowed: false,
        }
    }

    #[inline]
    pub(crate) fn clear(&mut self) {
        self.len = 0;
        self.overflowed = false;
    }

    #[inline]
    pub(crate) fn is_empty(&self) -> bool {
        self.len == 0 && !self.overflowed
    }

    #[inline]
    pub(crate) fn overflowed(&self) -> bool {
        self.overflowed
    }

    #[inline]
    pub(crate) fn as_slice(&self) -> &[(u64, u64)] {
        &self.spans[..self.len]
    }

    /// Insert `[va, va + size)`, merging immediately with any overlapping or adjacent spans.
    pub(crate) fn insert(&mut self, va: u64, size: u64) {
        if size == 0 || self.overflowed {
            return;
        }
        let end = va.saturating_add(size);
        if end <= va {
            return;
        }
        let mut lo = 0usize;
        while lo < self.len && self.spans[lo].1 < va {
            lo += 1;
        }
        let mut hi = lo;
        while hi < self.len && self.spans[hi].0 <= end {
            hi += 1;
        }
        if lo < hi {
            let merged_start = va.min(self.spans[lo].0);
            let merged_end = end.max(self.spans[hi - 1].1);
            self.spans[lo] = (merged_start, merged_end);
            let drop = hi - lo - 1;
            if drop != 0 {
                self.spans.copy_within(hi..self.len, lo + 1);
                self.len -= drop;
            }
            return;
        }
        if self.len == MAX_COALESCED_TLBI_RANGES {
            self.overflowed = true;
            return;
        }
        if lo < self.len {
            self.spans.copy_within(lo..self.len, lo + 1);
        }
        self.spans[lo] = (va, end);
        self.len += 1;
    }

    /// Whether `[va, va + size)` overlaps any tracked span (fail-closed `true` on overflow).
    pub(crate) fn overlaps(&self, va: u64, size: u64) -> bool {
        if size == 0 {
            return false;
        }
        if self.overflowed {
            return true;
        }
        let end = va.saturating_add(size);
        if end <= va {
            return false;
        }
        for &(s, e) in self.as_slice() {
            if s >= end {
                break;
            }
            if e > va {
                return true;
            }
        }
        false
    }

    /// Merge all spans (or overflow state) from `other` into `self`.
    pub(crate) fn merge_from(&mut self, other: &Self) {
        if other.overflowed {
            self.overflowed = true;
            return;
        }
        for &(s, e) in other.as_slice() {
            self.insert(s, e - s);
            if self.overflowed {
                return;
            }
        }
    }
}

/// Sort and merge overlapping or adjacent `(va, size)` ranges into disjoint half-open `[start, end)`
/// spans in `out`, skipping empty ranges. Returns the number of merged spans written to `out`.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn coalesce_va_ranges(
    ranges: impl IntoIterator<Item = (u64, u64)>,
    out: &mut [(u64, u64)],
) -> usize {
    let mut len = 0usize;
    for (va, size) in ranges {
        if size == 0 {
            continue;
        }
        let end = va.saturating_add(size);
        if end <= va {
            continue;
        }
        let mut lo = 0usize;
        while lo < len && out[lo].1 < va {
            lo += 1;
        }
        let mut hi = lo;
        while hi < len && out[hi].0 <= end {
            hi += 1;
        }
        if lo < hi {
            out[lo] = (va.min(out[lo].0), end.max(out[hi - 1].1));
            let drop = hi - lo - 1;
            if drop != 0 {
                out.copy_within(hi..len, lo + 1);
                len -= drop;
            }
        } else if len < out.len() {
            if lo < len {
                out.copy_within(lo..len, lo + 1);
            }
            out[lo] = (va, end);
            len += 1;
        }
    }
    len
}

/// Return `run_end > start` such that every pair of ops in `ops[start..run_end]` covers strictly
/// disjoint VA ranges. Monotone increasing or decreasing VA sequences are verified in O(1) per op;
/// out-of-order sequences scan up to `DISJOINT_RUN_UNORDERED_CAP` ops so partitioning stays O(N).
fn next_disjoint_run(
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    start: usize,
) -> usize {
    if start >= ops.len() {
        return start;
    }
    let mut min_va = u64::MAX;
    let mut max_end = 0u64;
    let first = &ops[start].0;
    if first.size != 0 {
        let first_end = first.va.saturating_add(first.size);
        if first_end > first.va {
            min_va = first.va;
            max_end = first_end;
        }
    }
    let mut end = start + 1;
    while end < ops.len() {
        let op = &ops[end].0;
        let op_va = op.va;
        let op_end = op_va.saturating_add(op.size);
        if op.size == 0 || op_end <= op_va {
            end += 1;
            continue;
        }
        if min_va > max_end {
            min_va = op_va;
            max_end = op_end;
            end += 1;
            continue;
        }
        if op_va >= max_end {
            max_end = op_end;
            end += 1;
            continue;
        }
        if op_end <= min_va {
            min_va = op_va;
            end += 1;
            continue;
        }
        if end - start >= DISJOINT_RUN_UNORDERED_CAP {
            break;
        }
        let overlaps = ops[start..end].iter().any(|(prev, _)| {
            let prev_end = prev.va.saturating_add(prev.size);
            prev.size != 0 && prev_end > prev.va && op_va < prev_end && op_end > prev.va
        });
        if overlaps {
            break;
        }
        min_va = min_va.min(op_va);
        max_end = max_end.max(op_end);
        end += 1;
    }
    end
}

/// Reclaim emptied L3/L2 tables after `apply_batch`. On success, non-`UNMAP` ops always leave
/// every touched slot populated (`write_user` or `write_const`), so only `UNMAP` ops can leave
/// empty tables. On error, `prepare*` may have allocated empty tables for any op in the batch.
#[cfg(CONFIG_KUNIT = "y")]
fn reclaim_bind_batch_pt(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
) -> bool {
    reclaim_bind_batch_pt_inner(pt, ops, batch_err, true)
}

fn reclaim_bind_batch_pt_noalloc(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
) -> bool {
    reclaim_bind_batch_pt_inner(pt, ops, batch_err, false)
}

fn reclaim_bind_batch_pt_inner(
    pt: &mut PgTable,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    batch_err: bool,
    allow_alloc: bool,
) -> bool {
    let mut reclaimed_l2 = false;
    for (op, _) in ops {
        if batch_err || op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP {
            reclaimed_l2 |= if allow_alloc {
                pt.reclaim_empty(op.va, op.size)
            } else {
                pt.reclaim_empty_noalloc(op.va, op.size)
            };
        }
    }
    reclaimed_l2
}

/// Issue post-batch TLB invalidations for `asid`, coalescing overlapping or adjacent VA ranges
/// online into disjoint spans so multi-op sparse binds issue range TLBIs under one `dsb sy`
/// barrier pair instead of falling back to an ASID flush based on raw op count.
#[inline(never)]
fn tlbi_bind_batch(
    uat: &Uat,
    asid: u32,
    ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    total_pages: u64,
    reclaimed_l2: bool,
) {
    if asid == 0 {
        return;
    }
    if reclaimed_l2 || total_pages > 2048 {
        uat.tlbi_asid(asid);
        return;
    }
    let mut spans = TlbiSpans::new();
    for (op, _) in ops {
        spans.insert(op.va, op.size);
        if spans.overflowed() {
            uat.tlbi_asid(asid);
            return;
        }
    }
    uat.tlbi_ranges(asid, spans.as_slice());
}

/// Unmap `ranges` in two steps: rewrite GPU-cached leaves uncached and invalidate the TLB, so that
/// no cached translation is left when the pages are freed, then clear the leaves and invalidate
/// again. `locked` runs one step on the page tables under their lock and returns the ASID, 0 if the
/// VM has none. Returns the tables left empty, for the caller to free.
fn unmap_ranges(
    uat: &Uat,
    ranges: &[(u64, u64)],
    mut locked: impl FnMut(&mut dyn FnMut(&mut PgTable)) -> u32,
) -> KVec<(*mut u8, u64)> {
    let mut downgraded = false;
    let asid = locked(&mut |pt| {
        for &(va, size) in ranges {
            if size != 0 && pt.downgrade_cached_range(va, size) != 0 {
                downgraded = true;
            }
        }
        if downgraded {
            shim::dsb_sy();
        }
    });
    if downgraded && asid != 0 {
        uat.tlbi_asid(asid);
    }
    let mut any = false;
    let mut freed_l3 = KVec::new();
    let asid = locked(&mut |pt| {
        for &(va, size) in ranges {
            if size != 0 && pt.unmap_range(va, size) != 0 {
                any = true;
            }
        }
        if any {
            shim::dsb_sy();
        }
        freed_l3 = pt.take_freed_pt();
    });
    if (any || !freed_l3.is_empty()) && asid != 0 {
        uat.tlbi_asid(asid);
    }
    freed_l3
}

#[derive(Default)]
pub(crate) struct BindBreaks {
    pending_unmaps: TlbiSpans,
}

impl BindBreaks {
    #[inline]
    pub(crate) fn has_pending(&self) -> bool {
        !self.pending_unmaps.is_empty()
    }

    #[inline]
    pub(crate) fn clear_pending(&mut self) {
        self.pending_unmaps.clear();
    }

    /// Pass 1 (Break) for one op inside a pairwise-disjoint run: clears any live PTEs in
    /// `[va, va + size)`, deferring `UNMAP` breaks into `pending_unmaps` while recording `MAP*`
    /// overwrites (and flagging any overlap with prior `pending_unmaps`) in `make_breaks`.
    pub(crate) fn break_op(
        &mut self,
        pt: &mut PgTable,
        va: u64,
        size: u64,
        unmap: bool,
        make_breaks: &mut TlbiSpans,
        flush_pending_unmaps: &mut bool,
    ) {
        let cleared = pt.clear_range(va, size) != 0;
        if unmap {
            if cleared {
                self.pending_unmaps.insert(va, size);
            }
        } else {
            if cleared {
                make_breaks.insert(va, size);
            }
            if !*flush_pending_unmaps && self.pending_unmaps.overlaps(va, size) {
                *flush_pending_unmaps = true;
            }
        }
    }

    /// Finalize Pass 1 of a pairwise-disjoint run by folding any overlapped `pending_unmaps` into
    /// `make_breaks` before the caller issues the coalesced Break-Before-Make TLBI.
    pub(crate) fn finish_break_run(
        &mut self,
        make_breaks: &mut TlbiSpans,
        flush_pending_unmaps: bool,
    ) {
        if flush_pending_unmaps {
            make_breaks.merge_from(&self.pending_unmaps);
            self.pending_unmaps.clear();
        }
    }
}

pub(crate) fn downgrade_cached_range_spans(
    pt: &mut PgTable,
    mappings: &mut Mappings,
    va: u64,
    size: u64,
    spans: &mut TlbiSpans,
) {
    let cached = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
    let end = va.saturating_add(size);
    mappings.for_each_overlapping(va, size, |m_va, m| {
        if m.prot & cached == 0 {
            return;
        }
        let ov_lo = va.max(m_va);
        let ov_hi = end.min(m_va.saturating_add(m.size));
        if ov_lo < ov_hi {
            pt.reprot_user(ov_lo, ov_hi - ov_lo, m.prot & !cached);
            spans.insert(ov_lo, ov_hi - ov_lo);
        }
    });
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn downgrade_cached_range(
    pt: &mut PgTable, mappings: &mut Mappings, va: u64, size: u64,
) -> Option<(u64, u64)> {
    let mut spans = TlbiSpans::new();
    downgrade_cached_range_spans(pt, mappings, va, size, &mut spans);
    let s = spans.as_slice();
    if s.is_empty() {
        None
    } else {
        Some((s[0].0, s[s.len() - 1].1))
    }
}

struct RenderPairClaim {
    leased: bool,
    kept: Option<QuotaClaim>,
}

pub(crate) enum ClassicRenderLock<'a> {
    Locked(MutexGuard<'a, Option<VmClassicRenderState>>, u64),
    Kept(Option<Fence>),
}

pub(crate) const fn classic_initbm(
    submitted: u64, reset_changed: bool, last_vm: u32, vm: u32,
) -> bool {
    submitted == 0 || reset_changed || last_vm != vm
}

pub(crate) const CLASSIC_SLOT_SPIN_ITERS: u32 = 8;
pub(crate) const CLASSIC_SLOT_SPIN_US: i64 = 2;
pub(crate) const CLASSIC_SLOT_SETTLE_LIMIT_NS: u64 = 500_000_000;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ClassicSlotSettle {
    Spin,
    Keep,
    TimedOut,
}

pub(crate) const fn classic_slot_settle_step(
    spins: u32,
    waited_ns: u64,
    limit_ns: u64,
) -> ClassicSlotSettle {
    if spins < CLASSIC_SLOT_SPIN_ITERS {
        ClassicSlotSettle::Spin
    } else if waited_ns >= limit_ns {
        ClassicSlotSettle::TimedOut
    } else {
        ClassicSlotSettle::Keep
    }
}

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
    claim: QuotaClaim,
}

/// A Classic compute pipe in use by a VM, with the stamp slot that tracks its ring. The pipe is
/// locked from the check that a command fits to its publication. Lock order: `Queue::inner`,
/// `pipe`, `Vm::classic_compute_state`.
#[pin_data]
pub(crate) struct ClassicComputeLease {
    /// The QID that names the pipe, and stays taken for as long as the lease holds it.
    pub(crate) qid: u32,
    pub(crate) event_id: u32,
    pub(crate) user_stamp_va: u64,
    pub(crate) stamp_slot: Arc<StampSlot>,
    #[pin]
    pipe: Mutex<Option<KBox<ClassicCompPipe>>>,
}

impl ClassicComputeLease {
    fn open(
        fw: &Firmware, vm: &Vm, qid: u32, usage: &Arc<EngineTime>, timeout_ms: u32,
    ) -> Result<Arc<Self>> {
        let pipe = fw.checkout_classic_comp_pipe(qid)?;
        let event_id = pipe.event_id;
        let user_stamp_va = pipe.fw_scratch.gpu_va + CL_USER_STAMP_OFF as u64;
        let made = Arc::pin_init(
            StampSlot::new_with_base(qid, pipe.stamp_base, vm.status_page_ptr()), GFP_KERNEL,
        ).and_then(|stamp_slot| {
            Arc::pin_init(
                pin_init!(Self {
                    qid,
                    event_id,
                    user_stamp_va,
                    stamp_slot,
                    pipe <- new_mutex!(None),
                }),
                GFP_KERNEL,
            )
        });
        let lease = match made {
            Ok(lease) => lease,
            Err(e) => {
                fw.return_classic_comp_pipe(pipe);
                return Err(e);
            }
        };
        lease.stamp_slot.set_usage(usage.clone());
        let user_stamp_cpu = (pipe.fw_scratch.cpu as usize) + CL_USER_STAMP_OFF;
        *lease.pipe.lock() = Some(pipe);
        let watch = ProgressWatch {
            timeout_ms, tiling_stamp_cpu: 0, unit: lease.event_id, sksm: None,
        };
        fw.register_slot(
            lease.event_id, lease.stamp_slot.clone(), user_stamp_cpu, vm.asid(), u32::MAX,
            Some(watch),
        );
        Ok(lease)
    }

    /// Lock the pipe to submit on it. `on_busy` runs before sleeping on another queue: a caller
    /// with doorbells outstanding rings them there, so that the queue ahead never waits for it.
    pub(crate) fn lock(
        &self, on_busy: impl FnOnce(),
    ) -> MutexGuard<'_, Option<KBox<ClassicCompPipe>>> {
        if let Some(g) = self.pipe.try_lock() {
            return g;
        }
        on_busy();
        self.pipe.lock()
    }

    pub(crate) fn idle_trylock(&self, fw: &Firmware) -> bool {
        let Some(g) = self.pipe.try_lock() else { return false; };
        g.as_deref().is_some_and(|pipe| fw.classic_comp_pipe_idle(pipe))
    }
}

/// The compute pipe that the queues of a VM share ([`ChipSpec::shares_vm_compute_pipe`]), from
/// the first queue to the last. The queue that opened it named it with its own QID; `claim` is
/// that queue's quota claim, once the queue has gone and left both to the pipe.
pub(crate) struct ComputeShare<L, C> {
    pipe: Option<L>,
    queues: u32,
    claim: Option<C>,
}

impl<L: Clone, C> ComputeShare<L, C> {
    pub(crate) const fn new() -> Self {
        Self { pipe: None, queues: 0, claim: None }
    }

    pub(crate) fn attach(&mut self, open: impl FnOnce() -> Result<L>) -> Result<L> {
        let pipe = match self.pipe.as_ref() {
            Some(pipe) => pipe.clone(),
            None => self.pipe.insert(open()?).clone(),
        };
        self.queues += 1;
        Ok(pipe)
    }

    /// Detach a queue, which holds `claim` and `names_pipe` if its QID is the pipe's. The last
    /// one gets the pipe's claim, and closes the pipe.
    pub(crate) fn detach(&mut self, names_pipe: bool, claim: &mut Option<C>) -> Option<Option<C>> {
        if names_pipe {
            self.claim = claim.take();
        }
        self.queues = self.queues.saturating_sub(1);
        if self.queues != 0 {
            return None;
        }
        self.pipe = None;
        Some(self.claim.take())
    }
}

struct VmInner {
    pt: ManuallyDrop<PgTable>,
    mappings: Mappings,
    binding: AsidBinding,
    binding_claim: Option<QuotaClaim>,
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

pub(crate) const SKSM_WN_COUNT: usize = 63;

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
    words: [u32; SKSM_WN_COUNT],
    owners: [u64; SKSM_WN_COUNT],
}

#[inline]
fn next_wn_word(word: u32) -> u32 {
    let next = word.wrapping_add(1);
    if next < 0x40 { 0x40 } else { next }
}

/// Number of `next_wn_word` steps from `tail` to `head` (skipping the reserved `0..0x40` band).
#[inline]
fn wn_distance(head: u32, tail: u32) -> u32 {
    let raw = head.wrapping_sub(tail);
    if head < tail { raw.wrapping_sub(0x40) } else { raw }
}

impl WnTable {
    pub(crate) const fn new() -> Self {
        Self {
            claimed: 0,
            lease: [None; SKSM_WN_COUNT],
            words: [0; SKSM_WN_COUNT],
            owners: [0; SKSM_WN_COUNT],
        }
    }

    /// `Vm::claim_sksm_wn` on this table for context `owner` (linux#6056): keep each context's
    /// WorkNode allocation within the non-wrapping window `[next .. oldest_live + 64)` so a
    /// completed node linked behind an older live node on firmware's work list cannot be
    /// overwritten, and advance `wn_next` only on a successful claim.
    pub(crate) fn claim_for(&mut self, owner: u64, wn_next: &mut u32) -> Option<(usize, u32)> {
        let mut live = self.claimed;
        while live != 0 {
            let idx = live.trailing_zeros() as usize;
            live &= live - 1;
            if idx < SKSM_WN_COUNT && self.lease[idx].is_some_and(|l| l.completed()) {
                self.claimed &= !(1u64 << idx);
                self.lease[idx] = None;
            }
        }

        let start = *wn_next;
        let mut oldest: Option<u32> = None;
        let mut max_dist: u32 = 0;
        let mut rem = self.claimed;
        while rem != 0 {
            let idx = rem.trailing_zeros() as usize;
            rem &= rem - 1;
            if idx < SKSM_WN_COUNT && self.owners[idx] == owner {
                let w = self.words[idx];
                let d = wn_distance(start, w);
                if oldest.is_none() || d > max_dist {
                    oldest = Some(w);
                    max_dist = d;
                }
            }
        }

        let mut word = start;
        for _ in 0..64 {
            if let Some(old) = oldest {
                if wn_distance(word, old) >= 64 {
                    return None;
                }
            }
            let idx = (word & 63) as usize;
            if idx < SKSM_WN_COUNT {
                let bit = 1u64 << idx;
                if self.claimed & bit == 0 {
                    self.claimed |= bit;
                    self.words[idx] = word;
                    self.owners[idx] = owner;
                    *wn_next = next_wn_word(word);
                    return Some((idx, word));
                }
            }
            word = next_wn_word(word);
        }
        None
    }

    pub(crate) fn release(&mut self, idx: usize) {
        if idx < SKSM_WN_COUNT {
            self.claimed &= !(1u64 << idx);
            self.lease[idx] = None;
        }
    }
}

// SAFETY: the leases' pointers stay valid while held (`WnLease::completed`); the table is only
unsafe impl Send for WnTable {}

struct VmTier3RenderScratch {
    mem: GrownPages,
    ext_mem: Option<GrownPages>,
    mapped_slots: usize,
    multi_cluster: bool,
    large_tpc: Option<GrownPages>,
    large_tilemap: Option<GrownPages>,
}

/// Pages charged to the client whose VM they are for ([`Vm::charge_grown`]).
struct GrownPages {
    mem: PinnedPages,
    _charge: gem::MemReservation,
}

impl core::ops::Deref for GrownPages {
    type Target = PinnedPages;
    fn deref(&self) -> &PinnedPages { &self.mem }
}

/// Submitters take a counted lease before examining a queue. The high bit
/// closes entry until the VM lock holder has restored every displaced alias.
/// One atomic modification order covers entry, idle selection and reopening.
pub(crate) struct Residency(AtomicU32);
const RESTORE: u32 = 1 << 31;

pub(crate) struct GpuLease<'a>(&'a Residency);

impl Drop for GpuLease<'_> {
    fn drop(&mut self) { self.0.0.fetch_sub(1, Ordering::Release); }
}

impl Residency {
    pub(crate) const fn new() -> Self { Self(AtomicU32::new(0)) }

    /// Serialized by the VM lock. A previous scan can leave the gate shut
    /// with no submitters. Only the scan that closed it may undo that close.
    pub(crate) fn close_idle(&self) -> Option<bool> {
        match self.0.compare_exchange(0, RESTORE, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => Some(true),
            Err(RESTORE) => Some(false),
            Err(_) => None,
        }
    }

    pub(crate) fn closed(&self) -> bool { self.0.load(Ordering::Acquire) & RESTORE != 0 }

    pub(crate) fn note_evicted(&self) { self.0.fetch_or(RESTORE, Ordering::Release); }

    pub(crate) fn reopen(&self) { self.0.fetch_and(!RESTORE, Ordering::Release); }

    /// End an idle scan. The gate stays shut when any PTE was displaced, even if
    /// no page was freed: only the next submitter's restore repairs those PTEs.
    pub(crate) fn finish_idle(&self, newly_closed: bool, displaced: bool) {
        if newly_closed && !displaced { self.reopen(); }
    }

    pub(crate) fn enter(&self, slow: impl FnOnce() -> Result) -> Result<GpuLease<'_>> {
        // There can be at most one holder per running task, below PID_MAX_LIMIT.
        let old = self.0.fetch_add(1, Ordering::Acquire);
        let lease = GpuLease(self);
        if old & RESTORE != 0 { slow()?; }
        Ok(lease)
    }
}

const MAX_TS_VMAPS: usize = 8;

struct TsVmapEntry<V> {
    va_start: u64,
    va_end: u64,
    bo_offset: u64,
    bo_size: usize,
    single_page: bool,
    bo_key: usize,
    vmap: V,
}

/// Preallocated VA-range cache for timestamp buffer vmaps so `Queue::kick` resolves timestamp
/// addresses under a lightweight lock without contending on `Vm::inner`.
struct TsVmapCache<V> {
    entries: KVec<TsVmapEntry<V>>,
}

impl<V: Clone> TsVmapCache<V> {
    fn new_preallocated() -> Result<Self> {
        Ok(Self {
            entries: KVec::with_capacity(MAX_TS_VMAPS, GFP_KERNEL)?,
        })
    }

    fn lookup(&mut self, va: u64) -> Option<(V, usize)> {
        let end = va.checked_add(8)?;
        let idx = self
            .entries
            .iter()
            .position(|e| va >= e.va_start && end <= e.va_end)?;
        let e = &self.entries[idx];
        let bo_off = if e.single_page {
            let page_off = (va - e.va_start) & ((PAGE_SIZE as u64) - 1);
            if page_off + 8 > PAGE_SIZE as u64 {
                return None;
            }
            e.bo_offset.checked_add(page_off)?
        } else {
            e.bo_offset.checked_add(va - e.va_start)?
        };
        let off = usize::try_from(bo_off).ok()?;
        if off.checked_add(8)? > e.bo_size {
            return None;
        }
        let vmap = e.vmap.clone();
        if idx + 1 < self.entries.len() {
            self.entries[idx..].rotate_left(1);
        }
        Some((vmap, off))
    }

    fn find_by_bo(&self, bo_key: usize) -> Option<V> {
        self.entries
            .iter()
            .find(|e| e.bo_key == bo_key)
            .map(|e| e.vmap.clone())
    }

    /// Insert `entry` into the preallocated cache without allocating. Returns `(chosen, evicted)`
    /// so the caller drops any evicted or duplicate `V` strictly outside locks.
    fn insert(&mut self, entry: TsVmapEntry<V>) -> (V, Option<V>) {
        if let Some(idx) = self.entries.iter().position(|e| {
            e.va_start == entry.va_start
                && e.va_end == entry.va_end
                && e.bo_key == entry.bo_key
                && e.bo_offset == entry.bo_offset
                && e.single_page == entry.single_page
        }) {
            let chosen = self.entries[idx].vmap.clone();
            if idx + 1 < self.entries.len() {
                self.entries[idx..].rotate_left(1);
            }
            return (chosen, Some(entry.vmap));
        }
        let evicted = if self.entries.len() >= MAX_TS_VMAPS {
            self.entries.remove(0).ok().map(|e| e.vmap)
        } else {
            None
        };
        let chosen = entry.vmap.clone();
        if let Err(PushError(entry)) = self.entries.push_within_capacity(entry) {
            return (entry.vmap, evicted);
        }
        (chosen, evicted)
    }

    /// Move entries matching `pred` into `out` without dropping them under the cache lock.
    fn evict_matching(
        &mut self,
        pred: impl Fn(&TsVmapEntry<V>) -> bool,
        out: &mut [Option<V>; MAX_TS_VMAPS],
    ) -> usize {
        let mut n = 0usize;
        let mut i = 0usize;
        while i < self.entries.len() {
            if pred(&self.entries[i]) {
                let removed = self.entries.swap_remove(i);
                if n < out.len() {
                    out[n] = Some(removed.vmap);
                    n += 1;
                }
            } else {
                i += 1;
            }
        }
        n
    }

    /// Move all cached entries into `out` without dropping them under the cache lock.
    fn clear_into(&mut self, out: &mut [Option<V>; MAX_TS_VMAPS]) -> usize {
        let mut n = 0usize;
        while let Some(removed) = self.entries.pop() {
            if n < out.len() {
                out[n] = Some(removed.vmap);
                n += 1;
            }
        }
        n
    }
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
    /// Monotonically bumped whenever a new BO alias or `single_page` mapping is created (or when
    /// mappings are evicted), so live renders spanning an alias transition fail closed.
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

    /// The steady state needs no VM or device lock. If repopulation fails
    /// (e.g. memory pressure), a retry starts at the first unfinished mapping.
    pub(crate) fn enter_gpu(&self, dev: &Device<Bound>) -> Result<Option<GpuLease<'_>>> {
        if self.ledger.capacity == 0 { return Ok(None); }
        let lease = self.residency.enter(|| {
            let mut inner = self.inner.lock();
            if !self.residency.closed() { return Ok(()); }
            let VmInner { pt, mappings, binding, .. } = &mut *inner;
            let asid = binding.asid();
            for (&va, m) in mappings.tree.iter_mut() {
                if !m.evicted { continue; }
                let bo = m._bo.as_ref().ok_or(EIO)?;
                /* Purged DONTNEED objects have no contents to restore; keep them
                 * displaced on scratch until userspace unbinds them. A concurrent
                 * out-of-lock purge holding `dma_resv` may finish while we wait in
                 * `bo_pages`, which then returns `EINVAL` with `is_purged()` set. */
                if bo.is_purged() { continue; }
                let pages = match bo.restore(|| {
                    gem::bo_pages(bo, dev, m.bo_offset, m.size, m.single_page)
                }) {
                    Ok(pages) => pages,
                    Err(e) if e == EINVAL && bo.is_purged() => continue,
                    Err(e) => return Err(e),
                };
                let mut stream = pages.stream();
                pt.clear_range(va, m.size);
                if pt.take_need_full_tlbi() {
                    self.tlbi_bound(asid);
                } else {
                    self.tlbi_range_or_dsb(asid, va, m.size);
                }
                if m.single_page {
                    let page = stream.page(0);
                    pt.write_user(va, m.size, m.prot, |_| page);
                } else {
                    pt.write_user(va, m.size, m.prot, |i| stream.page(i));
                }
                if pt.take_need_full_tlbi() {
                    self.tlbi_bound(asid);
                } else {
                    self.tlbi_range_or_dsb(asid, va, m.size);
                }
                self.ledger.restored.fetch_add(m.size, Ordering::Relaxed);
                m.evicted = false;
            }
            self.residency.reopen();
            Ok(())
        })?;
        self.last_submit.store(shim::timer_counter(), Ordering::Relaxed);
        Ok(Some(lease))
    }

    /// Discard the backing of private BOs userspace advised DONTNEED in this VM,
    /// even while the VM is active. Userspace guarantees no pending or future GPU
    /// references to a DONTNEED object until WILLNEED reports it retained.
    ///
    /// Releases `self.inner` before running `drm_gem_shmem_purge_locked` (which unmaps
    /// CPU VMAs, unmaps scatterlists, and truncates shmem pages) and re-acquires with
    /// `try_lock` per victim so active submits and binds never stall behind shrinker I/O.
    /// When `reaper` is provided (direct reclaim), temporary `ARef<AuroraBo>` drops after
    /// releasing `self.inner` are deferred to the reaper work item without allocating.
    pub(crate) fn purge_advised_pages(&self, target: u64, reaper: Option<&TsReaper>) -> u64 {
        if target == 0 {
            return 0;
        }
        let mut spare_freed = 0u64;
        let mut bo_freed = 0u64;
        let mut skipped: [*const AuroraBo; 8] = [core::ptr::null(); 8];
        let mut skipped_len = 0usize;
        let mut drained_spares = false;

        for _ in 0..64 {
            if bo_freed.saturating_add(spare_freed) >= target
                || self.is_faulted()
                || self.user_released.load(Ordering::Acquire)
                || self.quarantined.load(Ordering::Acquire)
            {
                break;
            }
            let bo_slot = match reaper {
                Some(r) => match r.try_reserve_bo() {
                    Some(slot) => Some(slot),
                    None => break,
                },
                None => None,
            };

            let mut spare_batch = [(core::ptr::null_mut(), 0u64); 8];
            let mut spare_n = 0usize;
            let mut victim_hold: Option<gem::PurgeHold> = None;
            let mut stop_after_spares = false;

            {
                let Some(mut inner) = self.inner.try_lock() else {
                    break;
                };
                if !drained_spares {
                    while spare_n < spare_batch.len() {
                        let Some(pair) = inner.pt.pop_spare() else {
                            drained_spares = true;
                            break;
                        };
                        spare_batch[spare_n] = pair;
                        spare_n += 1;
                    }
                }
                let projected = bo_freed
                    .saturating_add(spare_freed)
                    .saturating_add((spare_n as u64).saturating_mul(PAGE_SIZE as u64));
                if projected < target {
                    let VmInner { pt, mappings, binding, .. } = &mut *inner;
                    let asid = binding.asid();
                    loop {
                        let Some(bo) = mappings
                            .tree
                            .iter()
                            .filter_map(|(_, m)| {
                                let bo = m._bo.as_ref()?;
                                let ptr: *const AuroraBo = &**bo;
                                if skipped[..skipped_len].contains(&ptr) {
                                    return None;
                                }
                                (!m.evicted && bo.purge_candidate(self.uid)).then_some(bo)
                            })
                            .max_by_key(|bo| bo.size())
                            .cloned()
                        else {
                            stop_after_spares = true;
                            break;
                        };
                        match gem::PurgeHold::try_begin(bo) {
                            Ok(hold) => {
                                let target_bo = hold.bo();
                                mappings.displace(
                                    pt,
                                    self.scratch_page_dma,
                                    |m| {
                                        m._bo
                                            .as_ref()
                                            .is_some_and(|b| core::ptr::eq(&**b, target_bo))
                                    },
                                    || {
                                        if asid != 0 {
                                            self.tlbi_bound(asid);
                                        } else {
                                            shim::dsb_sy();
                                        }
                                    },
                                );
                                self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
                                victim_hold = Some(hold);
                                break;
                            }
                            Err((bo, _)) => {
                                let ptr: *const AuroraBo = &*bo;
                                /* `inner` is still held, so `mappings` keeps refcount >= 1. */
                                drop(bo);
                                if skipped_len < skipped.len() {
                                    skipped[skipped_len] = ptr;
                                    skipped_len += 1;
                                } else {
                                    stop_after_spares = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }

            for &(cpu, dma) in &spare_batch[..spare_n] {
                if !cpu.is_null() {
                    shim::dma_free(self.raw_dev, PAGE_SIZE, cpu, dma);
                    spare_freed = spare_freed.saturating_add(PAGE_SIZE as u64);
                }
            }

            if let Some(hold) = victim_hold {
                let bo_ptr: *const AuroraBo = hold.bo();
                // SAFETY: All GPU aliases of `hold.bo()` were displaced to scratch and
                // TLB-invalidated under `self.inner` above, and `hold` owns `dma_resv`.
                let (bo, res) = unsafe { hold.finish(|| self.residency.note_evicted()) };
                match bo_slot {
                    Some(slot) => slot.defer(bo),
                    None => drop(bo),
                }
                match res {
                    Ok(n) => {
                        bo_freed = bo_freed.saturating_add(n);
                        self.ledger.reclaimed.fetch_add(n, Ordering::Relaxed);
                    }
                    Err(gem::PurgeOutcome::Busy | gem::PurgeOutcome::DisplacedNotPurged) => {
                        if skipped_len < skipped.len() {
                            skipped[skipped_len] = bo_ptr;
                            skipped_len += 1;
                        } else {
                            break;
                        }
                    }
                }
            } else if stop_after_spares && drained_spares {
                break;
            }
        }
        bo_freed.saturating_add(spare_freed)
    }

    fn idle_reclaim_eligible(&self, drained: impl FnOnce(u32) -> bool) -> bool {
        let attached = self.active_queues.load(Ordering::Acquire);
        // Ignore gaps between adjacent frames or inference submissions.
        const IDLE_MS: u64 = 250;
        let elapsed = shim::timer_counter()
            .saturating_sub(self.last_submit.load(Ordering::Relaxed));
        elapsed >= shim::timer_freq() * IDLE_MS / 1000
            && drained(attached)
            && (!self.spec.is_classic() || classic_render_drained(
                &self.classic_render_prep, &self.classic_render_pipe, |st| {
                    st.stamp_slot.in_flight() == 0 && st.fw.is_healthy() && !st.fw.stopped()
                        && Self::classic_render_idle(st)
                },
            ))
            && !self.is_faulted()
            && !self.user_released.load(Ordering::Acquire)
            && !self.quarantined.load(Ordering::Acquire)
    }

    /// Count reclaimable pages on this VM for the OS shrinker without allocating or blocking:
    /// DONTNEED objects on any healthy VM plus idle private objects on idle VMs.
    pub(crate) fn reclaim_idle_count(
        &self,
        min_bytes: usize,
        drained: impl FnOnce(u32) -> bool,
    ) -> u64 {
        if self.is_faulted()
            || self.user_released.load(Ordering::Acquire)
            || self.quarantined.load(Ordering::Acquire)
        {
            return 0;
        }
        let Some(inner) = self.inner.try_lock() else { return 0 };
        let idle = self.idle_reclaim_eligible(drained);
        let mut seen = [0usize; 64];
        let mut seen_n = 0usize;
        let mut bytes = (inner.pt.spare_pages() as u64).saturating_mul(PAGE_SIZE as u64);
        for (_, m) in inner.mappings.tree.iter() {
            let Some(bo) = m._bo.as_ref() else { continue };
            let eligible = (!m.evicted && bo.purge_candidate(self.uid))
                || (idle && bo.size() >= min_bytes && bo.reclaimable(self.uid));
            if !eligible {
                continue;
            }
            let ptr = core::ptr::from_ref(&**bo) as usize;
            if seen[..seen_n].contains(&ptr) {
                continue;
            }
            if seen_n < seen.len() {
                seen[seen_n] = ptr;
                seen_n += 1;
            }
            bytes = bytes.saturating_add(bo.resident_bytes());
        }
        bytes / PAGE_SIZE as u64
    }

    /// Revoke reclaimable objects on this idle VM until `target` bytes are freed (or bounded
    /// per-VM cap reached). Leave scratch PTEs so overlapping unmaps cannot free a page table
    /// needed on the next kick, and pre-check `idle_releasable` so pinned objects (e.g. cached
    /// `TsVmap` BOs) are never pointlessly displaced.
    pub(crate) fn reclaim_idle(
        &self,
        target: u64,
        min_bytes: usize,
        drained: impl FnOnce(u32) -> bool,
    ) -> u64 {
        if target == 0 {
            return 0;
        }
        let Some(mut inner) = self.inner.try_lock() else { return 0 };
        let Some(newly_closed) = self.residency.close_idle() else { return 0 };
        let abort = || {
            if newly_closed { self.residency.reopen(); }
            0
        };
        if !self.idle_reclaim_eligible(drained) {
            return abort();
        }

        let VmInner { pt, mappings, binding, .. } = &mut *inner;
        let asid = binding.asid();
        let spare_freed = (pt.drain_spare() as u64).saturating_mul(PAGE_SIZE as u64);
        const MAX_VICTIMS_PER_VM: usize = 64;
        let mut skipped = [0usize; 8];
        let mut skipped_n = 0usize;
        let mut bo_freed = 0u64;
        let mut displaced = false;

        for _ in 0..MAX_VICTIMS_PER_VM {
            if bo_freed.saturating_add(spare_freed) >= target {
                break;
            }
            // Prefer a fresh victim over retrying one whose SG lease was busy.
            // Aliases can be partially restored or rebound between scans.
            let Some((_, bo)) = mappings.tree.iter().filter_map(|(_, m)| {
                let bo = m._bo.as_ref()?;
                let ptr = core::ptr::from_ref(&**bo) as usize;
                (bo.size() >= min_bytes
                    && bo.reclaimable(self.uid)
                    && !skipped[..skipped_n].contains(&ptr))
                    .then_some((!m.evicted, bo))
            }).max_by_key(|(fresh, bo)| (*fresh, bo.size())) else {
                break;
            };
            let bo = bo.clone();
            let ptr = core::ptr::from_ref(&*bo) as usize;
            if !gem::idle_releasable(&bo) {
                if skipped_n < skipped.len() {
                    skipped[skipped_n] = ptr;
                    skipped_n += 1;
                    continue;
                }
                break;
            }
            displaced = true;
            mappings.displace(pt, self.scratch_page_dma,
                |m| m._bo.as_ref().is_some_and(|b| core::ptr::eq(&**b, &*bo)),
                || if asid != 0 { self.tlbi_bound(asid); } else { shim::dsb_sy(); },
            );
            self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
            // SAFETY: No other VM can bind this private object. All aliases have
            // been invalidated, and the VM lock excludes bind and restoration.
            let freed = unsafe { gem::release_idle(&bo) };
            self.ledger.reclaimed.fetch_add(freed, Ordering::Relaxed);
            bo_freed = bo_freed.saturating_add(freed);
            if freed == 0 {
                if skipped_n < skipped.len() {
                    skipped[skipped_n] = ptr;
                    skipped_n += 1;
                } else {
                    break;
                }
            }
        }
        self.residency.finish_idle(newly_closed, displaced);
        bo_freed.saturating_add(spare_freed)
    }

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
            let pinned = self.quarantined.load(Ordering::Acquire);
            let fence = self.asid_fence.load(Ordering::Acquire);
            let unbind = |asid| self.uat.free_asid(asid, fence);
            let freed = if queue_closed {
                g.binding.detach(pinned, unbind)
            } else {
                g.binding.release(pinned, unbind)
            };
            if freed.is_none() {
                return;
            }
            g.pt.live_asid = 0;
            self.asid.store(0, Ordering::Release);
            g.binding_claim.take()
        };
        drop(claim);
    }

    pub(crate) fn claim_sksm_wn(&self, owner: u64, wn_next: &mut u32) -> Option<(usize, u32)> {
        self.sksm_wn.lock().claim_for(owner, wn_next)
    }

    pub(crate) fn release_sksm_wn(&self, idx: usize) {
        self.sksm_wn.lock().release(idx);
    }

    pub(crate) fn lease_sksm_wn(&self, idx: usize, lease: WnLease) {
        if idx < SKSM_WN_COUNT {
            self.sksm_wn.lock().lease[idx] = Some(lease);
        }
    }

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

    pub(crate) fn sksm_wn_holder_fence(&self) -> Option<Fence> {
        let t = self.sksm_wn.lock();
        let ahead = |l: &WnLease| {
            // SAFETY: as in `WnLease::completed`.
            l.stamp
                .saturating_sub(unsafe { &*l.slot }.retired_lockless())
        };
        let lease = t
            .lease
            .iter()
            .flatten()
            .filter(|l| !l.open && !l.completed())
            .min_by_key(|l| ahead(l))?;
        // SAFETY: as in `WnLease::completed`.
        unsafe { &*lease.slot }.pending_fence(lease.stamp)
    }

    pub(crate) fn release_sksm_wns_of(&self, slot: &StampSlot) {
        let mut t = self.sksm_wn.lock();
        for idx in 0..SKSM_WN_COUNT {
            if t.lease[idx].is_some_and(|l| core::ptr::eq(l.slot, slot)) {
                t.lease[idx] = None;
                t.claimed &= !(1u64 << idx);
            }
        }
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

    /// The compute pipe for a new queue, whose QID is `qid`: the one the VM's queues share, or
    /// one opened on `qid`.
    pub(crate) fn lease_classic_compute(
        &self, fw: &Firmware, qid: u32, usage: &Arc<EngineTime>, timeout_ms: u32,
    ) -> Result<Arc<ClassicComputeLease>> {
        let open = || ClassicComputeLease::open(fw, self, qid, usage, timeout_ms);
        if !self.spec.shares_vm_compute_pipe() {
            return open();
        }
        self.classic_compute_share.lock().attach(open)
    }

    /// Give back the lease of a queue that submits no more. The last queue on the pipe returns
    /// it, or quarantines it with the VM while work is left on its ring. Returns whether the
    /// queue's QID and `claim` went to the pipe, so that the queue must not free them.
    pub(crate) fn release_classic_compute(
        vm: &Arc<Vm>, fw: &Firmware, lease: &ClassicComputeLease, qid: u32,
        claim: &mut Option<QuotaClaim>,
    ) -> bool {
        let names_pipe = qid == lease.qid;
        let last = if vm.spec.shares_vm_compute_pipe() {
            vm.classic_compute_share.lock().detach(names_pipe, claim)
        } else {
            Some(claim.take())
        };
        let Some(pipe_claim) = last else { return names_pipe; };
        let Some(mut pipe) = lease.pipe.lock().take() else { return names_pipe; };
        pipe.stamp_base = lease.stamp_slot.current_stamp();
        if fw.classic_comp_pipe_idle(&pipe) {
            fw.finish_slot(lease.event_id);
            fw.return_classic_comp_pipe(pipe);
            fw.free_qid(lease.qid);
        } else {
            vm.note_quarantine();
            fw.quarantine_classic_comp_pipe(pipe, vm.clone(), pipe_claim);
        }
        names_pipe
    }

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

    fn classic_render_idle(st: &VmClassicRenderState) -> bool {
        let target = (st.pipe.submitted != 0).then_some(st.pipe.last_target);
        // SAFETY: offsets lie within `rgraph` (`CL_R_GRAPH_BYTES` = 0x9000).
        unsafe {
            let ta = st.fw.classic_qstate_idle(
                st.pipe.rgraph.cpu.add(CL_R_TA_QSTATE_OFF),
                st.pipe.rgraph.cpu.add(CL_R_TA_USER_STAMP_OFF),
                target,
            );
            let fs = st.fw.classic_qstate_idle(
                st.pipe.rgraph.cpu.add(CL_R_FS_QSTATE_OFF),
                st.pipe.rgraph.cpu.add(CL_R_FS_USER_STAMP_OFF),
                target,
            );
            ta && fs
        }
    }

    fn retire_classic_render_slot(st: &mut VmClassicRenderState) {
        st.fw.finish_slot(st.pipe.fs_event_id);
        st.stamp_slot.detach_pages();
        st.pipe.stamp_base = st.stamp_slot.current_stamp();
    }

    fn release_classic_render(vm: &Arc<Vm>) {
        let _prep = vm.classic_render_prep.lock();
        let st = {
            let mut guard = vm.classic_render_pipe.lock();
            if vm.active_queues.load(Ordering::Acquire) != 0 {
                return;
            }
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
            st.pipe.stamp_base = st.stamp_slot.current_stamp();
        }
        let VmClassicRenderState {
            fw, pipe, claim, ..
        } = st;
        if drained {
            if vm.classic_render_mapped_pair.load(Ordering::Acquire) != u32::MAX {
                vm.unmap_classic_render_ranges();
                vm.classic_render_mapped_pair.store(u32::MAX, Ordering::Release);
            }
            fw.return_classic_render_pipe(pipe);
        } else {
            vm.quarantined.store(true, Ordering::Release);
            fw.quarantine_classic_render_pipe(pipe, vm.clone(), claim);
        }
    }

    /// Frees the pool of this VM's render pair once the VM has submitted nothing for `idle`. The
    /// VM keeps the pair, so its next render only builds a new pool and never waits for a pair.
    pub(crate) fn trim_idle_classic_render(
        &self, idle: Delta, drained: impl FnOnce(u32) -> bool,
    ) -> OpenPairStep {
        let has_pool = match self.classic_render_pipe.try_lock() {
            /* The preparation has the pair and may have armed the work before this run. */
            Some(pipe) if pipe.is_none()
                && self.classic_render_preparing.load(Ordering::Acquire) =>
            {
                return OpenPairStep::Wait(idle);
            }
            Some(pipe) => pipe.as_ref().is_some_and(|st| st.pipe.pool.is_some()),
            None => return OpenPairStep::Wait(idle),
        };
        let since_submit = shim::counter_to_ns(
            shim::timer_counter().saturating_sub(self.last_submit.load(Ordering::Relaxed)),
            shim::timer_freq(),
        );
        let step = OpenPairStep::new(has_pool, Delta::from_nanos(since_submit as i64), idle);
        if step != OpenPairStep::Trim {
            return step;
        }
        let held = {
            let Some(_inner) = self.inner.try_lock() else { return OpenPairStep::Wait(idle) };
            hold_idle_pair(&self.residency, &self.classic_render_prep, || {
                self.idle_reclaim_eligible(drained)
            })
        };
        let Some(_prep) = held else { return OpenPairStep::Wait(idle) };
        let pool = {
            /* Only try: a submit that has this lock can be waiting at the kick gate, held here. */
            let Some(mut pipe) = self.classic_render_pipe.try_lock() else {
                return OpenPairStep::Wait(idle);
            };
            /* The last queue can have closed meanwhile. A pair it quarantined stays mapped. */
            let Some(st) = (*pipe).as_mut() else { return OpenPairStep::Skip };
            /* A ring that userspace rewrote after its preparation can publish a render without
             * the preparation lock. Look again; it finds no pool once this lock is dropped. */
            if st.stamp_slot.in_flight() != 0
                || !st.fw.is_healthy()
                || st.fw.stopped()
                || !Self::classic_render_idle(st)
            {
                return OpenPairStep::Wait(idle);
            }
            /* A long render can have ended just now: keep the quiet time of a returned pair. */
            let quiet = crate::fence::now_ns().saturating_sub(st.stamp_slot.retired_at_ns());
            if quiet < CLASSIC_REINIT_IDLE.as_nanos() as u64 {
                return OpenPairStep::Wait(CLASSIC_REINIT_IDLE);
            }
            st.pipe.pool.take()
        };
        let Some(pool) = pool else { return OpenPairStep::Skip };
        /* The unmap and freeing the pages take a while, so not under the pipe lock. */
        if self.classic_render_mapped_pair.load(Ordering::Acquire) != u32::MAX {
            self.unmap_classic_render_ranges();
            self.classic_render_mapped_pair.store(u32::MAX, Ordering::Release);
        }
        let managers = ClassicRenderPool::trim(pool);
        if let Some(st) = (*self.classic_render_pipe.lock()).as_mut() {
            st.pipe.keep_managers(managers);
            st.pipe.idle_since = Some(Instant::now());
        }
        OpenPairStep::Trim
    }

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

    pub(crate) fn release_quarantined_classic_render(&self, pair_id: u32) {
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
        let mut evicted_ts: [Option<Arc<TsVmap>>; MAX_TS_VMAPS] = [const { None }; MAX_TS_VMAPS];
        let (evicted, evicted_bo_counts, asid) = {
            let mut g = self.inner.lock();
            let (old, old_bo_counts) = g.mappings.take_all();
            self.alias_epoch.fetch_add(1, Ordering::AcqRel);
            self.alias_active.store(false, Ordering::Release);
            {
                let mut cache = self.ts_vmaps.lock();
                self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
                cache.clear_into(&mut evicted_ts);
            }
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
                let _ = g.pt.take_need_full_tlbi();
            }
            let scratch = self.scratch_page_dma;
            for (&va, m) in old.iter() {
                g.pt.write_user(va, m.size, rw, |_| scratch);
            }
            if !old.is_empty() {
                let _ = g.pt.take_need_full_tlbi();
            }
            (old, old_bo_counts, asid)
        };
        drop(evicted_ts);
        drop(evicted_bo_counts);
        if !evicted.is_empty() {
            self.tlbi_bound(asid);
            drop(evicted);
        }
    }

    #[inline]
    pub(crate) fn va_overlaps_reserved(
        spec: &ChipSpec, kstart: u64, kend: u64, va: u64, end: u64,
    ) -> bool {
        if va < kend && end > kstart {
            return true;
        }
        if !spec.is_m5_family() && va < DEFAULT_KERNEL_HOLE_END && end > DEFAULT_KERNEL_HOLE_START {
            return true;
        }
        if !spec.is_classic_or_tier3()
            && va < target_arena_end(spec.is_m5_family(), spec.is_g17p_silicon())
            && end > SKSM_COMPACT_RESV_START
        {
            return true;
        }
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
        if (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE) == 0
            || bo.userptr.is_some()
        {
            prot & !uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED
        } else {
            prot
        }
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn bind_bo(
        &self, bound_dev: &Device<Bound>, bo: &ARef<AuroraBo>, va: u64, bo_offset: u64, size: u64,
        prot: u32, single_page: bool,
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

    pub(crate) fn bind_batch(
        &self,
        bound_dev: &Device<Bound>,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
    ) -> Result {
        if ops.is_empty() {
            return Ok(());
        }
        let trace = shim::trace_vm_bind_enabled();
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
                    Some(gem::bo_pages(bo, bound_dev, op.bo_offset, op.size, single_page)?)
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

        let total_pages = ops.iter().fold(0u64, |n, (op, _)| {
            n.saturating_add(op.size / PAGE_SIZE as u64)
        });
        let stage = |phase: u8, value: u64, res: Option<&Result>| {
            if trace {
                let err = res.and_then(|r| r.as_ref().err()).map_or(0, |e| e.to_errno());
                shim::trace_vm_bind(phase, ops.len() as u32, total_pages, value, err);
            }
        };
        stage(2, total_pages.saturating_mul(PAGE_SIZE as u64), None);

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
        let has_unmap = ops.iter().any(|(op, _)| {
            op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP
        });
        let map_ops = ops.iter().fold(0usize, |n, (op, _)| {
            n + usize::from(matches!(
                op.op,
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP
                    | uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE
            ))
        });

        let mut dropped: KVVec<ARef<AuroraBo>> = KVVec::new();
        if batch {
            dropped.reserve(ops.len().saturating_add(map_ops), GFP_KERNEL)?;
        }
        let mut prep_nodes: KVec<MapNode> = KVec::new();
        let mut prep_bo_nodes: KVec<BoCountNode> = KVec::new();
        let mut pt_prealloc = PtPrealloc::new(self.raw_dev, true, true);
        let mut evicted_ts: [Option<Arc<TsVmap>>; MAX_TS_VMAPS] = [const { None }; MAX_TS_VMAPS];
        let mut attempt = 0u32;

        let (res, mut freed_l3, deferred_tlbi) = loop {
            let mut need_dropped = 0usize;
            let mut need_inserts = 0usize;
            let mut need_nodes = 0usize;
            let mut need_bo_nodes = 0usize;
            let mut need_pt = PtAllocNeed::default();
            let mut need_alloc = false;

            let outcome = {
                let mut g = self.inner.lock();
                if attempt == 0 {
                    stage(3, 0, None);
                }
                if let Err(e) = self.check_user_reachable() {
                    Some((Err(e), KVec::new(), None))
                } else {
                    let mut removable = 0usize;
                    let mut any_cached = false;
                    let mut seen_l1 = 0u64;
                    let mut seen_const = [false; 2];
                    let mut inspect_res = Ok(());

                    for (op, _) in ops {
                        let (ov, ov_cached) = g.mappings.count_overlapping_cached(op.va, op.size);
                        removable = removable.saturating_add(ov);
                        any_cached |= ov_cached;
                        inspect_res = match op.op {
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                                g.pt.inspect_reclaim(op.va, op.size, &mut need_pt);
                                g.pt.inspect_prepare_clear(
                                    op.va,
                                    op.size,
                                    batch,
                                    &mut seen_l1,
                                    &mut need_pt,
                                )
                            }
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                                g.pt.inspect_prepare_const(
                                    op.va,
                                    op.size,
                                    CONST_ZERO,
                                    zero_pte,
                                    &mut seen_l1,
                                    &mut seen_const,
                                    &mut need_pt,
                                )
                            }
                            uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                                g.pt.inspect_prepare_const(
                                    op.va,
                                    op.size,
                                    CONST_SCRATCH,
                                    scratch_pte,
                                    &mut seen_l1,
                                    &mut seen_const,
                                    &mut need_pt,
                                )
                            }
                            _ => g.pt.inspect_prepare(
                                op.va,
                                op.size,
                                true,
                                &mut seen_l1,
                                &mut need_pt,
                            ),
                        };
                        if inspect_res.is_err() {
                            break;
                        }
                    }

                    if let Err(e) = inspect_res {
                        Some((Err(e), KVec::new(), None))
                    } else {
                        /* Prepared tables can also be reclaimed on UNMAP or error rollback. */
                        need_pt.freed_pt = need_pt.freed_pt.saturating_add(need_pt.pages);
                        let inserts = ops.len().saturating_add(map_ops);
                        need_inserts = inserts;
                        let later = if batch { inserts } else { 0 };
                        need_dropped = removable.saturating_add(later);

                        /* Reuse cached spares on attempt 0; on retry ignore shared spares so
                         * concurrent spare drains cannot cause livelock. */
                        let shared_nodes = if attempt == 0 {
                            g.mappings.spare_len()
                        } else {
                            0
                        };
                        let shared_bo_nodes = if attempt == 0 {
                            g.mappings.bo_spare_len()
                        } else {
                            0
                        };
                        let shared_pages = if attempt == 0 {
                            g.pt.spare_pages()
                        } else {
                            0
                        };
                        need_nodes = inserts.saturating_sub(shared_nodes);
                        need_bo_nodes = map_ops.saturating_sub(shared_bo_nodes);
                        let need_pre_pages = need_pt.pages.saturating_sub(shared_pages);

                        let have_freed_cap = g
                            .pt
                            .freed_pt_capacity()
                            .max(pt_prealloc.freed_pt_capacity());
                        if dropped.capacity() < need_dropped
                            || prep_nodes.len() < need_nodes
                            || prep_bo_nodes.len() < need_bo_nodes
                            || pt_prealloc.pages_len() < need_pre_pages
                            || pt_prealloc.l2_indices_len() < need_pt.l2_indices
                            || have_freed_cap < need_pt.freed_pt
                        {
                            need_pt.pages = need_pre_pages;
                            need_alloc = true;
                            None
                        } else {
                            g.pt.attach_freed_pt_buf(&mut pt_prealloc.freed_pt);
                            g.pt.trace_clean = trace;
                            let (res, has_pending_unmap_tlbi) = self.apply_batch(
                                &mut g,
                                ops,
                                pages,
                                any_cached,
                                zero_pte,
                                scratch_pte,
                                &mut dropped,
                                &mut prep_nodes,
                                &mut prep_bo_nodes,
                                &mut pt_prealloc,
                                &stage,
                            );
                            g.pt.trace_clean = false;
                            g.mappings.absorb_spare(&mut prep_nodes, &mut prep_bo_nodes);
                            g.mappings.trim();
                            if res.is_ok() {
                                self.evict_ts_vmaps_locked(ops, &dropped, &mut evicted_ts);
                            }
                            let reclaimed_l2 =
                                reclaim_bind_batch_pt_noalloc(&mut g.pt, ops, res.is_err());
                            stage(6, 0, None);
                            let asid = g.binding.asid();
                            let need_full = reclaimed_l2 || g.pt.take_need_full_tlbi();
                            let freed = g.pt.take_freed_pt();
                            /* Pure-MAP / overwrite-only batches already ran coalesced
                             * break-before-make TLBIs inside `apply_disjoint_run` and unlinked no
                             * page tables. Publish PTEs with `dsb_sy`, drop `Vm::inner`, and run
                             * the final post-MAP TLBI outside `Vm::inner` so concurrent binds and
                             * kicks never wait behind TLBI. */
                            let defer_tlbi = res.is_ok()
                                && !has_unmap
                                && !has_pending_unmap_tlbi
                                && !need_full
                                && freed.is_empty();
                            if defer_tlbi {
                                shim::dsb_sy();
                                if !g.mappings.has_aliases() {
                                    self.alias_active.store(false, Ordering::Release);
                                }
                                g.pt.absorb_prealloc_spare(&mut pt_prealloc);
                                Some((res, freed, Some((asid, need_full))))
                            } else {
                                tlbi_bind_batch(&self.uat, asid, ops, total_pages, need_full);
                                if !g.mappings.has_aliases() {
                                    self.alias_active.store(false, Ordering::Release);
                                }
                                stage(7, u64::from(asid), None);
                                let excess = g.pt.keep_spare(freed);
                                g.pt.absorb_prealloc_spare(&mut pt_prealloc);
                                Some((res, excess, None))
                            }
                        }
                    }
                }
            };

            if let Some(done) = outcome {
                break done;
            }
            if !need_alloc {
                break (Err(ENOMEM), KVec::new(), None);
            }
            if shim::cond_resched_or_fatal() {
                break (Err(EINTR), KVec::new(), None);
            }
            if dropped.capacity() < need_dropped {
                dropped.reserve(need_dropped - dropped.len(), GFP_KERNEL)?;
            }
            let refill_spares = need_nodes > 0 || need_bo_nodes > 0;
            let target_map_nodes = if refill_spares {
                need_inserts.saturating_add(SPARE_MAP_NODES)
            } else {
                need_inserts
            };
            let target_bo_nodes = if refill_spares {
                map_ops.saturating_add(SPARE_MAP_NODES)
            } else {
                map_ops
            };
            reserve_map_nodes(&mut prep_nodes, target_map_nodes)?;
            reserve_bo_count_nodes(&mut prep_bo_nodes, target_bo_nodes)?;
            pt_prealloc.reserve(need_pt)?;
            attempt = attempt.saturating_add(1);
        };

        if let Some((asid, need_full)) = deferred_tlbi {
            tlbi_bind_batch(&self.uat, asid, ops, total_pages, need_full);
            stage(7, u64::from(asid), None);
        }
        self.free_reclaimed_l3(&mut freed_l3);
        drop(pt_prealloc);
        drop(prep_bo_nodes);
        drop(prep_nodes);
        drop(evicted_ts);
        drop(dropped);
        stage(8, 0, Some(&res));
        res
    }

    #[inline(never)]
    fn tlbi_spans_or_dsb(&self, asid: u32, spans: &TlbiSpans) {
        if spans.is_empty() {
            return;
        }
        if asid == 0 {
            shim::dsb_sy();
            return;
        }
        if spans.overflowed() {
            self.uat.tlbi_asid(asid);
        } else {
            self.uat.tlbi_ranges(asid, spans.as_slice());
        }
    }

    #[inline(never)]
    fn downgrade_cached_ops(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        asid: u32,
        filter: Option<(u64, u64)>,
    ) -> bool {
        let mut dg_spans = TlbiSpans::new();
        for (op, _) in ops {
            if let Some((f_lo, f_hi)) = filter {
                let op_end = op.va.saturating_add(op.size);
                if op.va >= f_hi || op_end <= f_lo {
                    continue;
                }
            }
            downgrade_cached_range_spans(
                &mut g.pt,
                &mut g.mappings,
                op.va,
                op.size,
                &mut dg_spans,
            );
        }
        if !dg_spans.is_empty() {
            if g.pt.take_need_full_tlbi() || dg_spans.overflowed() {
                if asid != 0 {
                    self.uat.tlbi_asid(asid);
                } else {
                    shim::dsb_sy();
                }
                return true;
            }
            self.tlbi_spans_or_dsb(asid, &dg_spans);
        }
        false
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn apply_disjoint_run(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        pages: &[Option<gem::BoPages<'_>>],
        asid: u32,
        cached_bit: u32,
        batch_cached: &mut Option<(u64, u64)>,
        breaks: &mut BindBreaks,
        dropped: &mut KVVec<ARef<AuroraBo>>,
        prep_nodes: &mut KVec<MapNode>,
        prep_bo_nodes: &mut KVec<BoCountNode>,
    ) {
        if let Some(bc) = *batch_cached {
            if self.downgrade_cached_ops(g, ops, asid, Some(bc)) {
                breaks.clear_pending();
            }
        }

        /* Pass 1 (Break): clear existing PTEs across all pairwise-disjoint ops in this run and
         * issue one coalesced TLBI pass before writing any replacement PTEs. */
        let mut make_breaks = TlbiSpans::new();
        let mut flush_pending_unmaps = false;
        for (op, _) in ops {
            let unmap = op.op == uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP;
            breaks.break_op(
                &mut g.pt,
                op.va,
                op.size,
                unmap,
                &mut make_breaks,
                &mut flush_pending_unmaps,
            );
        }
        breaks.finish_break_run(&mut make_breaks, flush_pending_unmaps);
        if !make_breaks.is_empty() {
            if g.pt.take_need_full_tlbi() || make_breaks.overflowed() {
                if asid != 0 {
                    self.uat.tlbi_asid(asid);
                } else {
                    shim::dsb_sy();
                }
                breaks.clear_pending();
            } else {
                self.tlbi_spans_or_dsb(asid, &make_breaks);
            }
        }

        /* Pass 2 (Make): install replacement PTEs and update the mapping tree. */
        for ((op, bo_opt), pages) in ops.iter().zip(pages) {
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
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.write_const(op.va, op.size, CONST_ZERO);
                    None
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.write_const(op.va, op.size, CONST_SCRATCH);
                    None
                }
                _ => None,
            };
            let (_, split_alias) =
                g.mappings.clear_with(op.va, op.size, dropped, prep_nodes, prep_bo_nodes);
            let mut alias_created = split_alias;
            if let Some((prot, single_page)) = mapped_bo {
                if prot & cached_bit != 0 {
                    let op_end = op.va.saturating_add(op.size);
                    *batch_cached = Some(match *batch_cached {
                        Some((lo, hi)) => (lo.min(op.va), hi.max(op_end)),
                        None => (op.va, op_end),
                    });
                }
                alias_created |= g.mappings.insert_from(
                    op.va,
                    VmMapping {
                        size: op.size,
                        bo_offset: op.bo_offset,
                        prot,
                        single_page,
                        evicted: false,
                        #[cfg(CONFIG_KUNIT = "y")]
                        kunit_bo_key: 0,
                        _bo: bo_opt.clone(),
                    },
                    prep_nodes,
                    prep_bo_nodes,
                );
            }
            if alias_created {
                self.alias_active.store(true, Ordering::SeqCst);
                self.alias_epoch.fetch_add(1, Ordering::SeqCst);
            }
        }
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn apply_batch(
        &self,
        g: &mut VmInner,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        pages: &[Option<gem::BoPages<'_>>],
        any_cached: bool,
        zero_pte: u64,
        scratch_pte: u64,
        dropped: &mut KVVec<ARef<AuroraBo>>,
        prep_nodes: &mut KVec<MapNode>,
        prep_bo_nodes: &mut KVec<BoCountNode>,
        pt_prealloc: &mut PtPrealloc,
        stage: &dyn Fn(u8, u64, Option<&Result>),
    ) -> (Result, bool) {
        let batch = ops.len() > 1;
        let prep_res = ops.iter().try_for_each(|(op, _)| {
            if shim::cond_resched_or_fatal() {
                return Err(EINTR);
            }
            match op.op {
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP => {
                    g.pt.prepare_clear_from(op.va, op.size, batch, pt_prealloc)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO => {
                    g.pt.prepare_const_from(op.va, op.size, CONST_ZERO, zero_pte, pt_prealloc)
                }
                uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH => {
                    g.pt.prepare_const_from(op.va, op.size, CONST_SCRATCH, scratch_pte, pt_prealloc)
                }
                _ => g.pt.prepare_from(op.va, op.size, pt_prealloc),
            }
        });
        if let Err(e) = prep_res {
            return (Err(e), false);
        }
        stage(4, 0, None);
        g.pt.clean_ticks = 0;

        let cached_bit = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let asid = g.binding.asid();
        if any_cached {
            let _ = self.downgrade_cached_ops(g, ops, asid, None);
        }

        let mut batch_cached: Option<(u64, u64)> = None;
        let mut breaks = BindBreaks::default();
        let mut run_start = 0usize;
        while run_start < ops.len() {
            let run_end = next_disjoint_run(ops, run_start);
            self.apply_disjoint_run(
                g,
                &ops[run_start..run_end],
                &pages[run_start..run_end],
                asid,
                cached_bit,
                &mut batch_cached,
                &mut breaks,
                dropped,
                prep_nodes,
                prep_bo_nodes,
            );
            run_start = run_end;
        }
        stage(5, g.pt.clean_ticks, None);
        (Ok(()), breaks.has_pending())
    }

    fn zero_internal(mem: &PinnedPages, len: usize) -> Result {
        mem.zero(0, len)
    }

    pub(crate) fn encode_classic_uma_manager_sized(
        d: &mut [u8], desc_va: u64, uma_slot: u32, state_gva: u64, list_gva: u64,
        counter_va: u64, seeds: u32, records: u32,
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
        put_u32(d, 0x84, 1);
        put_u32(d, 0x94, 2);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn encode_classic_uma_manager(
        d: &mut [u8], desc_va: u64, uma_slot: u32, counter_va: u64,
    ) {
        Self::encode_classic_uma_manager_sized(
            d,
            desc_va,
            uma_slot,
            R_STATE_GVA,
            R_LIST_GVA,
            counter_va,
            UMA_SEEDS as u32,
            crate::rt::classic::freelist_records(UMA_SEEDS as u32),
        );
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn encode_classic_pb_block_list(bb: &mut [u8]) {
        Self::encode_classic_pb_block_list_range(bb, 0, PB_HEAP_BLOCKS);
    }

    pub(crate) fn encode_classic_pb_block_list_range(bb: &mut [u8], start: u32, end: u32) {
        let pb_compact = PB_HEAP_GVA - 0x10_0000_0000;
        if start == 0 {
            bb.fill(0);
        }
        let max_blocks = (bb.len() / 8) as u32;
        let stop = end.min(max_blocks);
        for b in start..stop {
            let rec = (pb_compact + u64::from(b) * (PB_HEAP_BLOCK_BYTES as u64)) / 0x8000;
            put_u64(bb, (b as usize) * 8, rec);
        }
    }

    pub(crate) fn encode_classic_pb_page_list_range(pp: &mut [u8], start_block: u32, end_block: u32) {
        let pb_compact = PB_HEAP_GVA - 0x10_0000_0000;
        if start_block == 0 {
            pp.fill(0);
        }
        let max_pages = (pp.len() / 4) as u32;
        let start = start_block.saturating_mul(4);
        let stop = end_block.saturating_mul(4).min(max_pages);
        for i in start..stop {
            let rec = ((pb_compact + u64::from(i) * 0x8000) / 0x8000) as u32;
            put_u32(pp, (i as usize) * 4, rec);
        }
    }

    #[inline(never)]
    fn init_classic_render_allocators(rp: &ClassicRenderPool) -> Result {
        let mgr = &rp.managers;
        let ranges = classic_render_client_ranges(rp.uma_seeds);
        let active_blocks = rp.pb_active_blocks.load(Ordering::Acquire).max(PB_HEAP_BLOCKS);
        let pb_mgr = rp.pb_mgr_ext_for_blocks(active_blocks).unwrap_or(&mgr.pb_mgr_fw);
        let pb_blocks = rp.pb_blocks_ext_for_blocks(active_blocks).unwrap_or(&mgr.pb_blocks_fw);
        Self::zero_internal(&rp.uma_state, rp.uma_state.size())?;
        Self::zero_internal(&rp.uma_list, rp.uma_list.size())?;
        Self::seed_uma_pool(&rp.uma_state, &rp.uma_list, ranges[1].0, rp.uma_seeds)?;
        Self::seed_pb_page_list_for(&mgr.pb_pages_fw, active_blocks);
        // SAFETY: `pb_blocks` is a 0x8000-byte and every other object a 16 KiB coherent DMA
        unsafe {
            Self::encode_classic_uma_manager_sized(
                core::slice::from_raw_parts_mut(mgr.uma_desc_fw.cpu, PAGE_SIZE),
                mgr.uma_desc_fw.gpu_va,
                33 + rp.parameter_id,
                ranges[2].0,
                ranges[3].0,
                mgr.uma_submitted_fw.gpu_va,
                rp.uma_seeds,
                crate::rt::classic::freelist_records(rp.uma_seeds),
            );
            core::ptr::write_bytes(mgr.uma_submitted_fw.cpu, 0, PAGE_SIZE);
            core::ptr::write_bytes(mgr.uma_aux_fw.cpu, 0, PAGE_SIZE);
            Self::encode_classic_pb_block_list_range(
                core::slice::from_raw_parts_mut(pb_blocks.cpu, 0x8000),
                0,
                active_blocks,
            );
            let rr = core::slice::from_raw_parts_mut(mgr.pb_ring_fw.cpu, PAGE_SIZE);
            rr.fill(0);
            put_u32(rr, 0, active_blocks);
            put_u32(rr, 4, active_blocks);
            let cc = core::slice::from_raw_parts_mut(mgr.pb_counter_fw.cpu, PAGE_SIZE);
            cc.fill(0);
            put_u64(cc, 0, 1);
            let mm = core::slice::from_raw_parts_mut(pb_mgr.cpu, PAGE_SIZE);
            mm.fill(0);
            crate::cmd::encode_classic_pb_manager(
                mm,
                rp.is_g15_abi,
                rp.parameter_id,
                mgr.pb_pages_fw.gpu_va,
                ranges[5].0,
                pb_blocks.gpu_va,
                mgr.pb_ring_fw.gpu_va,
                mgr.pb_counter_fw.gpu_va,
                active_blocks,
            );
        }
        for obj in [
            &mgr.uma_desc_fw,
            &mgr.uma_submitted_fw,
            &mgr.uma_aux_fw,
            pb_blocks,
            &mgr.pb_ring_fw,
            &mgr.pb_counter_fw,
            pb_mgr,
        ] {
            obj.clean_all();
        }
        rp.active_pb_mgr_va.store(pb_mgr.gpu_va, Ordering::Release);
        rp.uma_submitted.store(0, Ordering::Release);
        rp.last_vm_id.store(0, Ordering::Release);
        shim::dsb_sy();
        Ok(())
    }

    pub(crate) fn wait_classic_reinit_idle(since: Option<Instant<Monotonic>>) {
        if let Some(since) = since {
            let left = CLASSIC_REINIT_IDLE - since.elapsed();
            if left > Delta::ZERO {
                kernel::time::delay::fsleep(left);
            }
        }
    }

    fn seed_pb_page_list_for(pb_pages_fw: &FwObj, blocks: u32) {
        // SAFETY: `pb_pages_fw.cpu` is a 0x8000-byte coherent DMA object.
        let pp = unsafe { core::slice::from_raw_parts_mut(pb_pages_fw.cpu, 0x8000) };
        Self::encode_classic_pb_page_list_range(pp, 0, blocks);
        pb_pages_fw.clean_all();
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

    pub(crate) fn ensure_classic_compute_mapped(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
    ) -> Result {
        let _prep = self.classic_render_prep.lock();
        if self.classic_compute_ready() {
            return Ok(());
        }
        let seeds = self.spec.classic_compute_seeds();
        let preempt_bytes = self.spec.classic_compute_preempt_bytes();
        let ctx_bytes = self.spec.classic_compute_ctx_bytes();
        let slot_count = usize::from(self.spec.vm_compute_pipes)
            .clamp(1, crate::chip::CLASSIC_VM_COMPUTE_PIPES);
        let base_ranges = classic_compute_client_ranges(seeds, preempt_bytes, ctx_bytes);
        let pool_bytes = usize::try_from(base_ranges[0].1)?;
        let state_bytes = usize::try_from(base_ranges[1].1)?;
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let charge = self.charge_grown(
            classic_compute_vm_bytes(seeds, preempt_bytes, ctx_bytes, slot_count) as u64,
        )?;
        let dev = bound_dev.as_raw();
        let pool = PinnedPages::new(dev, pool_bytes)?;
        let pool_state = PinnedPages::new(dev, state_bytes)?;
        let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;

        /* Seed this VM's private pool_state (`seeds` x 4 KiB freelist entries) & page_list. */
        Self::seed_uma_pool(&pool_state, &page_list, base_ranges[0].0, seeds)?;

        let desc = fw.alloc_fw_obj_wb_fw_cached_nosync(PAGE_SIZE)?;
        let counter = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let mut scratch = KVec::with_capacity(slot_count, GFP_KERNEL)?;
        for _ in 0..slot_count {
            let preempt = PinnedPages::new(dev, preempt_bytes)?;
            let context_store = PinnedPages::new(dev, ctx_bytes)?;
            let aux_fw = fw.alloc_fw_obj_wc_nosync(COMPUTE_AUX_BYTES, true)?;
            let its_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            scratch.push(
                ClassicComputeScratch {
                    preempt,
                    context_store,
                    aux_fw,
                    its_fw,
                    last_pipe: 0,
                    fence: None,
                },
                GFP_KERNEL,
            )?;
        }
        fw.sync_and_tlbi_fw();
        // SAFETY: these fresh DMA pages are private until the first submission.
        unsafe {
            encode_classic_compute_uma_manager(
                core::slice::from_raw_parts_mut(desc.cpu, 0xa0),
                desc.gpu_va,
                1,
                base_ranges[1].0,
                base_ranges[2].0,
                counter.gpu_va,
                seeds,
                crate::rt::classic::freelist_records(seeds),
            );
        }
        desc.clean_range(0, 0x200);
        for sl in scratch.iter() {
            sl.its_fw.clean_all();
            sl.aux_fw.clean_all();
        }
        shim::dsb_sy();

        let state = KBox::new(
            VmClassicComputeState {
                manager: Arc::new(ClassicScsFw { desc, counter }, GFP_KERNEL)?,
                submitted: 0,
                last_rgen: fw.reset_generation(),
                _charge: charge,
                pool,
                pool_state,
                page_list,
                scratch,
            },
            GFP_KERNEL,
        )?;

        const MAX_RANGES: usize = 3 + 3 * crate::chip::CLASSIC_VM_COMPUTE_PIPES;
        let mut ranges = [(0u64, 0u64); MAX_RANGES];
        let mut pages: [&[u64]; MAX_RANGES] = [&[]; MAX_RANGES];
        ranges[0] = base_ranges[0];
        ranges[1] = base_ranges[1];
        ranges[2] = base_ranges[2];
        pages[0] = state.pool.pages();
        pages[1] = state.pool_state.pages();
        pages[2] = state.page_list.pages();
        for (s, sl) in state.scratch.iter().enumerate() {
            let sr = classic_compute_scratch_ranges(seeds, preempt_bytes, ctx_bytes, s);
            let off = 3 + 3 * s;
            ranges[off] = sr[0];
            ranges[off + 1] = sr[1];
            ranges[off + 2] = sr[2];
            pages[off] = sl.preempt.pages();
            pages[off + 1] = sl.context_store.pages();
            pages[off + 2] = sl.aux_fw.pages.as_slice();
        }
        let n = 3 + 3 * slot_count;
        self.map_internal_ranges(&ranges[..n], &pages[..n], |_| PTE_GPU_SHARED_RW)?;
        *self.classic_compute_state.lock() = Some(state);
        self.classic_compute_mapped.store(true, Ordering::Release);
        Ok(())
    }

    pub(crate) fn classic_compute_ready(&self) -> bool {
        self.classic_compute_mapped.load(Ordering::Acquire)
    }

    pub(crate) fn commit_classic_compute_pool(
        &self,
        fence: &Fence,
        rgen: u64,
    ) -> Result<(ClassicComputePoolRefs, Arc<ClassicScsFw>)> {
        let (pipe, _) = shim::fence_context_seqno(fence.raw());
        let seeds = self.spec.classic_compute_seeds();
        let preempt_bytes = self.spec.classic_compute_preempt_bytes();
        let ctx_bytes = self.spec.classic_compute_ctx_bytes();
        let mut guard = self.classic_compute_state.lock();
        let p = (*guard).as_mut().ok_or(ENODEV)?;
        if p.last_rgen != rgen {
            for sl in p.scratch.iter_mut() {
                sl.last_pipe = 0;
                sl.fence = None;
                let _ = Self::zero_internal(&sl.preempt, preempt_bytes);
                let _ = Self::zero_internal(&sl.context_store, ctx_bytes);
                // SAFETY: `aux_fw.cpu` (`COMPUTE_AUX_BYTES`) and `its_fw.cpu` (`PAGE_SIZE`) are
                // private WC DMA allocations serialized by `classic_compute_state`.
                unsafe {
                    core::ptr::write_bytes(sl.aux_fw.cpu, 0, COMPUTE_AUX_BYTES);
                    core::ptr::write_bytes(sl.its_fw.cpu, 0, PAGE_SIZE);
                }
                sl.aux_fw.clean_all();
                sl.its_fw.clean_all();
            }
            shim::dsb_sy();
            p.last_rgen = rgen;
        }
        let mut slot_states = [(0u64, false); crate::chip::CLASSIC_VM_COMPUTE_PIPES];
        let nslots = p.scratch.len().min(slot_states.len());
        for (dst, sl) in slot_states[..nslots].iter_mut().zip(p.scratch.iter()) {
            let busy = sl
                .fence
                .as_ref()
                .is_some_and(|f| !shim::fence_is_signaled(f.raw()));
            *dst = (sl.last_pipe, busy);
        }
        let slot_idx = pick_classic_compute_scratch(&slot_states[..nslots], pipe).ok_or(EBUSY)?;
        let was_busy = slot_states[slot_idx].1;
        let sl = p.scratch.get_mut(slot_idx).ok_or(ENODEV)?;
        if !was_busy {
            // SAFETY: no GPU command is active on this slot; clear the 16-byte ITS pair.
            unsafe {
                core::ptr::write_bytes(sl.its_fw.cpu, 0, 16);
            }
        }
        sl.last_pipe = pipe;
        sl.fence = Some(fence.clone());
        let aux_fw = sl.aux_fw.gpu_va;
        let its_fw = sl.its_fw.gpu_va;
        p.submitted = p.submitted.wrapping_add(1);
        let counter = &p.manager.counter;
        // SAFETY: `counter.cpu` is a dedicated uncached WC page, serialized by this lock.
        unsafe {
            core::ptr::write_volatile(counter.cpu.cast::<u64>(), p.submitted.to_le());
        }
        let base_ranges = classic_compute_client_ranges(seeds, preempt_bytes, ctx_bytes);
        let sr = classic_compute_scratch_ranges(seeds, preempt_bytes, ctx_bytes, slot_idx);
        Ok((
            ClassicComputePoolRefs {
                pool_state_gva: base_ranges[1].0,
                page_list_gva: base_ranges[2].0,
                preempt_gva: sr[0].0,
                aux_gva: sr[2].0,
                context_store_gva: sr[1].0,
                aux_fw,
                descriptor_fw: p.manager.desc.gpu_va,
                counter_fw: counter.gpu_va,
                its_fw,
                uma_slot: 1,
            },
            p.manager.clone(),
        ))
    }

    pub(crate) fn classic_scs_seeds(&self) -> u32 {
        self.classic_scs_seeds.load(Ordering::Acquire)
    }

    pub(crate) fn ensure_classic_scs(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, seeds: u32,
    ) -> Result {
        use crate::rt::classic;
        let _prep = self.classic_render_prep.lock();
        if self.classic_scs_seeds() != 0 {
            return Ok(());
        }
        if seeds <= classic::BASE_SEEDS
            || seeds % classic::SEEDS_PER_ROW != 0
            || seeds > classic::MAX_SCS_SEEDS
        {
            return Err(E2BIG);
        }
        let preempt_bytes = self.spec.classic_compute_preempt_bytes();
        let ctx_bytes = self.spec.classic_compute_ctx_bytes();
        let pool_bytes = usize::try_from(u64::from(seeds) * classic::SEED_BYTES)?;
        let freelist_bytes = usize::try_from(classic::freelist_bytes(seeds))?;
        let unit_bytes = pool_bytes
            + freelist_bytes
            + COMPUTE_LIST_BYTES
            + preempt_bytes
            + ctx_bytes;
        let charge = self.charge_grown((unit_bytes * CLASSIC_SCS_UNITS) as u64)?;
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        let mut units = KVec::with_capacity(CLASSIC_SCS_UNITS, GFP_KERNEL)?;
        for k in 0..CLASSIC_SCS_UNITS {
            let [(pool_gva, _), (state_gva, _), (list_gva, _), ..] =
                classic_scs_ranges_with_sizes(k, seeds, preempt_bytes, ctx_bytes);
            let pool = PinnedPages::new(dev, pool_bytes)?;
            let freelist = PinnedPages::new(dev, freelist_bytes)?;
            let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
            let preempt = PinnedPages::new(dev, preempt_bytes)?;
            let context_store = PinnedPages::new(dev, ctx_bytes)?;
            Self::seed_uma_pool(&freelist, &page_list, pool_gva, seeds)?;
            let aux_fw = fw.alloc_fw_obj_wc_nosync(COMPUTE_AUX_BYTES, true)?;
            let desc = fw.alloc_fw_obj_wb_fw_cached_nosync(PAGE_SIZE)?;
            let counter = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            let its_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
            fw.sync_and_tlbi_fw();
            // SAFETY: `desc.cpu` is a whole page of coherent DMA memory nothing else uses yet.
            unsafe {
                encode_classic_compute_uma_manager(
                    core::slice::from_raw_parts_mut(desc.cpu, 0xa0),
                    desc.gpu_va,
                    CLASSIC_SCS_UMA_BASE + k as u32,
                    state_gva,
                    list_gva,
                    counter.gpu_va,
                    seeds,
                    classic::freelist_records(seeds),
                );
            }
            desc.clean_range(0, 0x200);
            aux_fw.clean_all();
            its_fw.clean_all();
            shim::dsb_sy();
            units.push(
                ClassicScsUnit {
                    fw: Arc::new(ClassicScsFw { desc, counter }, GFP_KERNEL)?,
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
                Self::map_ranges(
                    &mut g.pt,
                    &classic_scs_ranges_with_sizes(k, seeds, preempt_bytes, ctx_bytes),
                    &[
                        u.pool.pages(),
                        u.freelist.pages(),
                        u.page_list.pages(),
                        u.preempt.pages(),
                        u.context_store.pages(),
                        u.aux_fw.pages.as_slice(),
                    ],
                    classic_scs_pte,
                )?;
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                self.unmap_classic_scs(seeds);
                return Err(e);
            }
        }
        *self.classic_scs.lock() = Some(set);
        self.classic_scs_seeds.store(seeds, Ordering::Release);
        Ok(())
    }

    fn unmap_classic_scs(&self, seeds: u32) {
        let preempt_bytes = self.spec.classic_compute_preempt_bytes();
        let ctx_bytes = self.spec.classic_compute_ctx_bytes();
        let mut ranges = [(0u64, 0u64); 6 * CLASSIC_SCS_UNITS];
        for (k, chunk) in ranges.chunks_mut(6).enumerate() {
            chunk.copy_from_slice(&classic_scs_ranges_with_sizes(
                k,
                seeds,
                preempt_bytes,
                ctx_bytes,
            ));
        }
        self.unmap_internal_ranges(&ranges);
    }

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
        // SAFETY: `u.fw.counter.cpu` is a dedicated uncached WC page under this lock.
        unsafe {
            core::ptr::write_volatile(u.fw.counter.cpu.cast::<u64>(), u.submitted.to_le());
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
                descriptor_fw: u.fw.desc.gpu_va,
                counter_fw: u.fw.counter.gpu_va,
                its_fw: u.its_fw.gpu_va,
                uma_slot: CLASSIC_SCS_UMA_BASE + k as u32,
            },
            seeds,
            k,
            u.fw.clone(),
        ))
    }

    pub(crate) fn seed_uma_pool(
        state: &PinnedPages, list: &PinnedPages, pool_gva: u64, seeds: u32,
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

    pub(crate) fn classic_scs_render_seeds(&self) -> u32 {
        self.classic_scs_render_seeds.load(Ordering::Acquire)
    }

    pub(crate) fn classic_scs_render_ready(&self, needed: u32, param: u32) -> Result<bool> {
        let seeds = self.classic_scs_render_seeds.load(Ordering::Acquire);
        if seeds != 0 && seeds < needed {
            return Err(E2BIG);
        }
        Ok(seeds != 0 && self.classic_scs_render_param.load(Ordering::Acquire) == param)
    }

    pub(crate) fn ensure_classic_scs_render(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>, seeds: u32,
    ) -> Result {
        use crate::rt::classic;
        let _prep = self.classic_render_prep.lock();
        if self.classic_scs_render_seeds() != 0 {
            return Ok(());
        }
        let clusters = ddev.registration_data_with(|reg| reg.topo.num_clusters_total);
        let max_seeds = classic::render_max_seeds(clusters);
        if seeds <= classic::BASE_SEEDS
            || seeds % classic::SEEDS_PER_ROW != 0
            || seeds > max_seeds
        {
            return Err(E2BIG);
        }
        let [(pool_gva, pool_bytes), (_, freelist_bytes), ..] = classic_scs_render_ranges(seeds);
        let pool_bytes = usize::try_from(pool_bytes)?;
        let freelist_bytes = usize::try_from(freelist_bytes)?;
        let charge =
            self.charge_grown((pool_bytes + freelist_bytes + COMPUTE_LIST_BYTES) as u64)?;
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        let pool = PinnedPages::new(dev, pool_bytes)?;
        let freelist = PinnedPages::new(dev, freelist_bytes)?;
        let page_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
        Self::seed_uma_pool(&freelist, &page_list, pool_gva, seeds)?;
        let aux_fw = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?;
        let desc = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        let counter = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?;
        fw.sync_and_tlbi_fw();
        aux_fw.clean_all();
        let set = KBox::new(
            ClassicScsRender {
                _charge: charge,
                seeds,
                fw: Arc::new(ClassicScsFw { desc, counter }, GFP_KERNEL)?,
                aux_fw,
                pool,
                freelist,
                page_list,
                submitted: 0,
                param: None,
            },
            GFP_KERNEL,
        )?;
        self.map_internal_ranges(
            &classic_scs_render_ranges(seeds),
            &[
                set.pool.pages(), set.freelist.pages(),
                set.page_list.pages(), set.aux_fw.pages.as_slice(),
            ],
            classic_scs_pte,
        )?;
        *self.classic_scs_render.lock() = Some(set);
        self.classic_scs_render_seeds.store(seeds, Ordering::Release);
        Ok(())
    }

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
        // SAFETY: `desc`, `counter`, and `aux_fw` are whole DMA pages no command uses:
        unsafe {
            let d = core::slice::from_raw_parts_mut(set.fw.desc.cpu, PAGE_SIZE);
            d.fill(0);
            encode_classic_compute_uma_manager(
                d,
                set.fw.desc.gpu_va,
                33 + param,
                state_gva,
                list_gva,
                set.fw.counter.gpu_va,
                set.seeds,
                classic::freelist_records(set.seeds),
            );
            put_u32(d, 0x5c, 0);
            core::ptr::write_volatile(set.fw.counter.cpu.cast::<u64>(), 0u64.to_le());
            core::ptr::write_bytes(set.aux_fw.cpu, 0, PAGE_SIZE);
        }
        set.fw.desc.clean_all();
        set.aux_fw.clean_all();
        shim::dsb_sy();
        set.submitted = 0;
        set.param = Some(param);
        self.classic_scs_render_param.store(param, Ordering::Release);
        Ok(())
    }

    pub(crate) fn lock_classic_scs_render(&self) -> MutexGuard<'_, Option<KBox<ClassicScsRender>>> {
        self.classic_scs_render.lock()
    }

    pub(crate) fn classic_scs_render_submitted(&self) -> u64 {
        self.classic_scs_render
            .lock()
            .as_ref()
            .map_or(0, |set| set.submitted)
    }

    pub(crate) fn classic_scs_render_page(set: &ClassicScsRender) -> Arc<ClassicScsFw> {
        set.fw.clone()
    }

    pub(crate) fn claim_classic_render_at_kick(&self) -> Result {
        let mut c = self.classic_render_claim.lock();
        if crate::queue::classic_render_claim_at_kick(c.leased, c.kept.is_some()) {
            c.kept = Some(self.quota.claim(QuotaKind::ClassicRenderPair)?);
        }
        Ok(())
    }

    pub(crate) fn ensure_classic_render_ready(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>, inline: bool, min_slots: usize,
    ) -> Result<bool> {
        if inline {
            return Ok(self.lease_classic_render_inline());
        }
        let _prep = self.classic_render_prep.lock();
        if self.classic_render_pipe.lock().is_none() {
            self.reclaim_before_lease(fw)?;
        }
        prepare_unlocked(
            &self.classic_render_pipe,
            &self.classic_render_preparing,
            |st| !st.is_some_and(|st| self.classic_ready_here(st)),
            |taken| self.prepare_classic_pair(ddev, fw, usage, taken, min_slots),
            |_| Ok(()),
        )?;
        self.grow_classic_render_slots_mapped(ddev, fw, min_slots);
        Ok(true)
    }

    fn classic_ready_here(&self, st: &VmClassicRenderState) -> bool {
        let pool = st.pipe.pool.as_deref();
        classic_ready_inline(
            pool.is_some(),
            self.classic_render_mapped_pair.load(Ordering::Acquire) == st.pipe.pair_id,
            pool.is_some_and(ClassicRenderPool::recovery_scrub_pending),
        )
    }

    fn lease_classic_render_inline(&self) -> bool {
        kick_lease(
            &self.classic_render_pipe,
            &self.classic_render_preparing,
            |guard| guard.as_ref().is_some_and(|st| self.classic_ready_here(st)),
        )
        .unwrap_or(false)
    }

    #[inline(never)]
    fn lease_classic_pair(
        &self,
        fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>,
    ) -> Result<VmClassicRenderState> {
        let kept = self.classic_render_claim.lock().kept.take();
        let claim = match kept {
            Some(claim) => claim,
            None => self.quota.claim(QuotaKind::ClassicRenderPair)?,
        };
        let pipe = fw.checkout_classic_render_pipe(self.uid)?;
        let pair_id = pipe.pair_id;
        let slot = match StampSlot::new_arc_with_base(
            pair_id,
            pipe.stamp_base,
            self.status_page_ptr(),
        ) {
            Ok(s) => s,
            Err(e) => {
                fw.return_classic_render_pipe(pipe);
                return Err(e);
            }
        };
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

    fn note_classic_leased(&self) {
        let mut c = self.classic_render_claim.lock();
        c.leased = true;
        drop(c.kept.take());
    }

    #[inline(never)]
    fn prepare_classic_pair(
        &self, ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>,
        usage: &Arc<EngineTime>, taken: Option<VmClassicRenderState>, min_slots: usize,
    ) -> (Option<VmClassicRenderState>, Result) {
        let mut st = match taken {
            Some(st) => st,
            None => {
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
            let pair_id = st.pipe.pair_id;
            let initial = classic_render_target_slots(0, min_slots);
            if st.pipe.managers.is_some() {
                Self::wait_classic_reinit_idle(st.pipe.idle_since);
            }
            match Self::create_classic_render_pool(
                ddev, fw, self.spec, pair_id, initial, &mut st.pipe.managers,
            ) {
                Ok(pool) => {
                    st.pipe.pool = Some(pool);
                    st.pipe.render_template.invalidate_all();
                }
                Err(e) => return (Some(st), Err(e)),
            }
        }
        if self.classic_render_mapped_pair.load(Ordering::Acquire) != st.pipe.pair_id {
            let idle_since = st.pipe.idle_since;
            let mut scrubbed = false;
            if let Some(rp) = st.pipe.pool.as_deref_mut() {
                let owner = rp.owner();
                if owner != 0 && owner != self.uid {
                    Self::wait_classic_reinit_idle(idle_since);
                    Self::wait_classic_recovery(fw);
                    if let Err(e) = Self::scrub_classic_render_slots(rp, true) {
                        return (Some(st), Err(e));
                    }
                    rp.owner_vm_uid.store(self.uid, Ordering::Release);
                    scrubbed = true;
                }
                let target = classic_render_target_slots(rp.slots.len(), min_slots);
                if target > rp.slots.len() {
                    if let Ok(new_slots) = Self::alloc_classic_render_slots(
                        ddev, fw, rp.is_g15_abi, rp.ct_meta_cap, rp.slots.len(), target,
                    ) {
                        for sl in new_slots {
                            let _ = rp.slots.push_within_capacity(sl);
                        }
                    }
                }
            }
            if scrubbed {
                st.pipe.render_template.invalidate_all();
            }
        }
        let mut rec_scrubbed = false;
        if let Some(rp) = st.pipe.pool.as_deref() {
            if rp.recovery_scrub_pending() {
                if let Err(e) = Self::scrub_classic_render_slots(rp, false) {
                    return (Some(st), Err(e));
                }
                rec_scrubbed = true;
            }
        }
        if rec_scrubbed {
            st.pipe.render_template.invalidate_all();
        }
        let mapped = self.map_classic_pair(&st);
        fw.arm_classic_trim();
        (Some(st), mapped)
    }

    fn map_classic_slot(
        pt: &mut PgTable, sl: &ClassicRenderPassSlot, span: (u64, u64), g15_abi: bool,
    ) -> Result {
        let gpu_only = classic_gpu_only_pte(g15_abi);
        for (base_va, pages) in [
            (sl.pre_gva[0], sl.pre0.pages()),
            (sl.pre_gva[1], sl.pre1.pages()),
            (sl.pre_gva[2], sl.pre2.pages()),
            (sl.heap_gva, sl.heap_meta.pages()),
            (sl.tilemap_gva, sl.tilemap.range(0, CLASSIC_TILEMAP_BYTES)?),
        ] {
            Self::map_within_attr(pt, span, base_va, pages, gpu_only)?;
        }
        /* The CPU zeroes the TPC buffer after a GPU recovery, while it is mapped. */
        for (base_va, pages) in [
            (sl.aux_gva, sl.aux.pages()),
            (sl.scene_list_gva, sl.scene_list.pages()),
            (sl.tpc_gva, sl.tpc.range(0, CLASSIC_TPC_BYTES)?),
            (sl.scene_user_gva, sl.scene_user_fw.pages.as_slice()),
        ] {
            Self::map_within(pt, span, base_va, pages)?;
        }
        if let Some(ref ct_meta) = sl.ct_meta {
            /* Keep ct_meta GPU-uncached: prepare_ct_meta() zeroes it from CPU via WC. */
            Self::map_within(pt, span, sl.ct_meta_gva, ct_meta.pages())?;
        }
        Ok(())
    }

    /// Grows an already-mapped Classic render pool on demand while keeping `st` installed in
    /// `self.classic_render_pipe` so concurrent compute barriers never observe a missing pair.
    /// Caller must hold `self.classic_render_prep`. Under OOM, keeps the existing mapped slots
    /// intact rather than failing the kick.
    fn grow_classic_render_slots_mapped(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        min_slots: usize,
    ) {
        let (old_len, target, in_flight, pb_mapped, is_g15_abi, ct_meta_cap, uma_seeds) = {
            let guard = self.classic_render_pipe.lock();
            let Some(st) = guard.as_ref() else { return };
            if self.classic_render_mapped_pair.load(Ordering::Acquire) != st.pipe.pair_id {
                return;
            }
            let Some(rp) = st.pipe.pool.as_deref() else { return };
            let old_len = rp.slots.len();
            let in_flight = st.stamp_slot.in_flight();
            // Grow one step ahead when renders are already pipelining so the next kick avoids
            // spinning on the last occupied pass slot before slot 0 retires.
            let demand = in_flight.saturating_add(min_slots).saturating_add(usize::from(in_flight > 0));
            let target = classic_render_target_slots(old_len, demand);
            let pb_mapped = rp.pb_mapped_blocks.load(Ordering::Acquire);
            (old_len, target, in_flight, pb_mapped, rp.is_g15_abi, rp.ct_meta_cap, rp.uma_seeds)
        };
        if target > old_len {
            let ranges = classic_render_client_ranges(uma_seeds);
            if let Ok(new_slots) = Self::alloc_classic_render_slots(
                ddev, fw, is_g15_abi, ct_meta_cap, old_len, target,
            ) {
                let map_res: Result<u32> = (|| {
                    let mut g = self.inner.lock();
                    for (sl, &span) in new_slots
                        .iter()
                        .zip(ranges[6 + old_len..6 + target].iter())
                    {
                        Self::map_classic_slot(&mut g.pt, sl, span, is_g15_abi)?;
                    }
                    Ok(g.binding.asid())
                })();
                match map_res {
                    Ok(asid) => {
                        self.tlbi_bound(asid);
                        let mut guard = self.classic_render_pipe.lock();
                        if let Some(st) = (*guard).as_mut() {
                            if let Some(rp) = st.pipe.pool.as_deref_mut() {
                                if rp.slots.len() == old_len {
                                    for sl in new_slots {
                                        let _ = rp.slots.push_within_capacity(sl);
                                    }
                                    let cur = st.pipe.next_slot % old_len;
                                    if !Self::classic_pass_slot_retired(&st.pipe, cur) {
                                        st.pipe.next_slot = old_len;
                                    }
                                } else {
                                    drop(guard);
                                    self.unmap_internal_ranges(&ranges[6 + old_len..6 + target]);
                                }
                            } else {
                                drop(guard);
                                self.unmap_internal_ranges(&ranges[6 + old_len..6 + target]);
                            }
                        } else {
                            drop(guard);
                            self.unmap_internal_ranges(&ranges[6 + old_len..6 + target]);
                        }
                    }
                    Err(_) => {
                        self.unmap_internal_ranges(&ranges[6 + old_len..6 + target]);
                    }
                }
            }
        }
        let eff_slots = target.max(old_len);
        let want_tier = classic_pb_target_tier(in_flight, eff_slots);
        self.grow_classic_pb_heap_mapped(ddev, fw, want_tier, pb_mapped);
    }

    fn grow_classic_pb_heap_mapped(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        want_tier: usize,
        cur_mapped: u32,
    ) {
        if want_tier == 0 || want_tier >= PB_HEAP_TIER_BLOCKS.len() {
            return;
        }
        let target_blocks = PB_HEAP_TIER_BLOCKS[want_tier];
        if target_blocks <= cur_mapped {
            return;
        }
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        for ext_idx in 0..want_tier {
            let end_block = PB_HEAP_TIER_BLOCKS[ext_idx + 1];
            let range = PB_HEAP_EXT_RANGES[ext_idx];
            let already = {
                let guard = self.classic_render_pipe.lock();
                guard.as_ref().and_then(|st| st.pipe.pool.as_deref())
                    .is_some_and(|rp| rp.pb_heap_ext[ext_idx].is_some())
            };
            if already {
                continue;
            }
            let avail = crate::shim::available_bytes();
            let (fits, charge) = ddev.registration_data_with(|reg| {
                let fits = reg.ledger.fits(range.1, crate::shim::available_bytes);
                if !classic_pb_tier_eligible(ext_idx + 1, cur_mapped, range.1, avail, fits) {
                    return (false, None);
                }
                (true, Some(gem::MemReservation::kernel(&reg.ledger, range.1)))
            });
            if !fits {
                return;
            }
            let Some(charge) = charge else { return; };
            let Ok(ext_bytes) = usize::try_from(range.1) else { return; };
            let Ok(pages) = PinnedPages::new(dev, ext_bytes) else { return; };
            // Allocate a brand-new PB manager page and ASC-cached block list per growth tier
            // so ASC firmware never sees a mutated non-coherent D-cache line at a reused VA.
            let Ok(fresh_mgr) = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false) else { return; };
            let Ok(fresh_blocks) = fw.alloc_fw_obj_wb_fw_cached_nosync(0x8000) else {
                drop(fresh_mgr);
                return;
            };
            // SAFETY: `fresh_blocks` is an exclusively owned 0x8000-byte DMA object,
            // not yet visible to firmware; seed it once so it is never mutated after exposure.
            unsafe {
                let bb = core::slice::from_raw_parts_mut(fresh_blocks.cpu, 0x8000);
                Self::encode_classic_pb_block_list_range(bb, 0, end_block);
            }
            fresh_blocks.clean_all();
            fw.sync_and_tlbi_fw();
            let mut guard = self.classic_render_pipe.lock();
            let Some(st) = (*guard).as_mut() else {
                drop(guard);
                drop(fresh_blocks);
                drop(fresh_mgr);
                drop(charge);
                drop(pages);
                return;
            };
            let Some(rp) = st.pipe.pool.as_deref_mut() else {
                drop(guard);
                drop(fresh_blocks);
                drop(fresh_mgr);
                drop(charge);
                drop(pages);
                return;
            };
            if rp.pb_heap_ext[ext_idx].is_some() {
                drop(guard);
                drop(fresh_blocks);
                drop(fresh_mgr);
                drop(charge);
                drop(pages);
                return;
            }
            let map_res: Result<u32> = (|| {
                let mut g = self.inner.lock();
                Self::map_within_attr(
                    &mut g.pt,
                    range,
                    range.0,
                    pages.pages(),
                    classic_gpu_only_pte(rp.is_g15_abi),
                )?;
                Ok(g.binding.asid())
            })();
            match map_res {
                Ok(asid) => self.tlbi_bound(asid),
                Err(_) => {
                    self.unmap_internal_ranges(&[range]);
                    drop(guard);
                    drop(fresh_blocks);
                    drop(fresh_mgr);
                    drop(charge);
                    drop(pages);
                    return;
                }
            }
            // Do not mutate `pb_blocks_fw`, `pb_pages_fw`, `pb_ring_fw`, `pb_counter_fw`,
            // or `pb_mgr_fw` while renders are in flight; `classic_render_acquire()` reseeds
            // the uncached tables and swaps to `fresh_mgr` / `fresh_blocks` on the next idle
            // InitBM.
            rp.pb_heap_ext[ext_idx] = Some(pages);
            rp.pb_ext_charges[ext_idx] = Some(charge);
            rp.pb_mgr_ext[ext_idx] = Some(fresh_mgr);
            rp.pb_blocks_ext[ext_idx] = Some(fresh_blocks);
            rp.pb_mapped_blocks.store(end_block, Ordering::Release);
        }
    }

    #[inline(never)]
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
        let ranges = classic_render_client_ranges(rp.uma_seeds);
        let map_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            Self::map_within_attr(
                &mut g.pt,
                ranges[0],
                ranges[0].0,
                rp.pb_heap.pages(),
                classic_gpu_only_pte(rp.is_g15_abi),
            )?;
            for (&range, pages) in ranges[1..].iter().zip([
                rp.uma_pool.pages(),
                rp.uma_state.pages(),
                rp.uma_list.pages(),
                rp.managers.uma_aux_fw.pages.as_slice(),
                rp.managers.pb_pages_fw.pages.as_slice(),
            ]) {
                Self::map_within(&mut g.pt, range, range.0, pages)?;
            }
            for (ext, &range) in rp.pb_heap_ext.iter().zip(PB_HEAP_EXT_RANGES.iter()) {
                if let Some(pages) = ext.as_ref() {
                    Self::map_within_attr(
                        &mut g.pt,
                        range,
                        range.0,
                        pages.pages(),
                        classic_gpu_only_pte(rp.is_g15_abi),
                    )?;
                }
            }
            for (sl, &span) in rp
                .slots
                .iter()
                .zip(ranges[6..].iter())
            {
                Self::map_classic_slot(&mut g.pt, sl, span, rp.is_g15_abi)?;
            }
            if let Some(ref ct) = rp.ct {
                Self::map_within_attr(
                    &mut g.pt,
                    CLASSIC_CT_RANGE,
                    CLASSIC_CT_GVA,
                    ct.pages(),
                    CLASSIC_CT_PTE,
                )?;
            }
            Ok(g.binding.asid())
        })();
        match map_res {
            Ok(asid) => self.tlbi_bound(asid),
            Err(e) => {
                self.unmap_classic_render_ranges();
                return Err(e);
            }
        }
        self.classic_render_mapped_pair.store(pair_id, Ordering::Release);
        Ok(())
    }

    /// Returns `true` when firmware has retired pass slot `rslot` and both TA/FS 256-entry work
    /// rings have headroom for the next pass without lapping unread entries.
    #[inline]
    pub(crate) const fn classic_ring_slot_ready(
        head: u32, rd: u32, slot_head: u32, max_entries: u32,
    ) -> bool {
        let used = head.wrapping_sub(rd) & 0xff;
        let age = head.wrapping_sub(slot_head) & 0xff;
        used <= 0xff - max_entries && age >= used
    }

    fn classic_pass_slot_retired(pipe: &ClassicRenderPipe, rslot: usize) -> bool {
        // The stamp wraps through zero, which still names a live pass.
        let Some(target) = pipe.slot_target[rslot] else { return true };
        let rg = pipe.rgraph.cpu;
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
            && Self::classic_ring_slot_ready(
                pipe.ta_head, ta_rd, pipe.slot_ta_head[rslot], CLASSIC_MAX_TA_RING_ENTRIES,
            )
            && Self::classic_ring_slot_ready(
                pipe.fs_head, fs_rd, pipe.slot_fs_head[rslot], CLASSIC_MAX_FS_RING_ENTRIES,
            )
    }

    fn classic_ring_has_room(pipe: &ClassicRenderPipe) -> bool {
        let rg = pipe.rgraph.cpu;
        // SAFETY: offsets lie within `rgraph` (`CL_R_GRAPH_BYTES`).
        let (ta_rd, fs_rd) = unsafe {
            let rd = |off: usize| u32::from_le(core::ptr::read_volatile(rg.add(off).cast::<u32>()));
            (rd(CL_R_TA_QSTATE_OFF + 0x30), rd(CL_R_FS_QSTATE_OFF + 0x30))
        };
        (pipe.ta_head.wrapping_sub(ta_rd) & 0xff) <= 0xff - CLASSIC_MAX_TA_RING_ENTRIES
            && (pipe.fs_head.wrapping_sub(fs_rd) & 0xff) <= 0xff - CLASSIC_MAX_FS_RING_ENTRIES
    }

    pub(crate) fn lock_classic_render_noalloc(
        &self,
        fw: &Arc<Firmware>,
        inline: bool,
        slot_since: &mut Option<u64>,
        mut on_busy: impl FnMut(),
    ) -> Result<ClassicRenderLock<'_>> {
        let mut spins = 0u32;
        let mut flushed = false;
        loop {
            if !fw.is_healthy() {
                *slot_since = None;
                return Err(EIO);
            }
            let mut guard = self.classic_render_pipe.lock();
            if self.classic_render_preparing.load(Ordering::Acquire) {
                drop(guard);
                if !flushed {
                    on_busy();
                }
                *slot_since = None;
                return Ok(ClassicRenderLock::Kept(None));
            }
            let Some(st) = guard.as_ref() else {
                *slot_since = None;
                return Err(ENOMEM);
            };
            if self.classic_render_mapped_pair.load(Ordering::Acquire) != st.pipe.pair_id {
                *slot_since = None;
                return Err(ENOMEM);
            }
            let rp = st.pipe.pool.as_deref().ok_or(ENOMEM)?;
            let rslot = st.pipe.next_slot % rp.slots.len();
            let same_gen = rp.last_reset_gen.load(Ordering::Acquire) == fw.reset_generation();
            let busy = same_gen
                && (!Self::classic_pass_slot_retired(&st.pipe, rslot)
                    || (st.pipe.registered && !Self::classic_ring_has_room(&st.pipe)));
            if !busy {
                let need_scrub = rp.recovery_scrub_pending();
                let prepared_rgen = Self::classic_render_prepare(rp)?;
                if need_scrub {
                    if let Some(st_mut) = (*guard).as_mut() {
                        st_mut.pipe.render_template.invalidate_all();
                    }
                }
                *slot_since = None;
                return Ok(ClassicRenderLock::Locked(guard, prepared_rgen));
            }
            let oldest = st.stamp_slot.oldest_pending();
            let pair = st.pipe.pair_id;
            drop(guard);
            if !flushed {
                on_busy();
                flushed = true;
            }
            if let Some(gate) = classic_slot_gate(oldest, inline) {
                *slot_since = None;
                return Ok(ClassicRenderLock::Kept(gate));
            }
            let now = shim::timer_ns();
            let start = slot_since.unwrap_or(now);
            match classic_slot_settle_step(
                spins,
                now.saturating_sub(start),
                CLASSIC_SLOT_SETTLE_LIMIT_NS,
            ) {
                ClassicSlotSettle::Spin => {
                    spins += 1;
                    kernel::time::delay::udelay(Delta::from_micros(CLASSIC_SLOT_SPIN_US));
                }
                ClassicSlotSettle::Keep => {
                    *slot_since = Some(start);
                    return Ok(ClassicRenderLock::Kept(None));
                }
                ClassicSlotSettle::TimedOut => {
                    *slot_since = None;
                    fw.log_kick_timeout(
                        "classic_pass_slot",
                        pair,
                        self.asid(),
                        0,
                        (CLASSIC_SLOT_SETTLE_LIMIT_NS / 1_000_000) as u32,
                    );
                    return Err(ETIMEDOUT);
                }
            }
        }
    }

    pub(crate) fn classic_render_mapped_pair_id(&self) -> Option<u32> {
        let id = self.classic_render_mapped_pair.load(Ordering::Acquire);
        (id != u32::MAX).then_some(id)
    }

    #[inline]
    pub(crate) fn note_classic_render_ts(&self) {
        self.has_classic_render_ts.store(true, Ordering::Release);
    }

    pub(crate) fn drain_classic_render_timestamps(&self) {
        if !self.has_classic_render_ts.load(Ordering::Acquire) {
            return;
        }
        if !self.has_classic_render_ts.swap(false, Ordering::AcqRel) {
            return;
        }
        let slot = self.classic_render_pipe.lock().as_ref().map(|st| st.stamp_slot.clone());
        if let Some(slot) = slot {
            if slot.drain_retired_timestamps_pending() {
                self.has_classic_render_ts.store(true, Ordering::Release);
            }
        }
    }

    pub(crate) fn take_classic_render_timestamps_trylock(
        &self,
        into: &mut crate::fence::TsDropList,
    ) {
        if !self.has_classic_render_ts.load(Ordering::Acquire) {
            return;
        }
        let Some(pipe) = self.classic_render_pipe.try_lock() else { return };
        if let Some(st) = pipe.as_ref() {
            st.stamp_slot.take_retired_timestamps(into);
        }
    }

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

    pub(crate) fn classic_render_barrier_through(
        &self, pair_id: u32, target: u32, initbm: bool,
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

    pub(crate) fn classic_render_ts_writer(&self) -> Option<Fence> {
        let guard = self.classic_render_pipe.lock();
        guard.as_ref().and_then(|st| st.stamp_slot.host_timestamps_writer())
    }

    pub(crate) fn scrub_classic_render_pair(rp: &ClassicRenderPool) -> Result {
        Self::scrub_classic_render_slots(rp, true)?;
        rp.owner_vm_uid.store(0, Ordering::Release);
        Ok(())
    }

    #[inline(never)]
    fn scrub_classic_render_slots(rp: &ClassicRenderPool, full_handover: bool) -> Result {
        let rgen = rp.fw.reset_generation();
        if full_handover {
            Self::zero_internal(&rp.pb_heap, PB_HEAP_BYTES)?;
            for (ext, &range) in rp.pb_heap_ext.iter().zip(PB_HEAP_EXT_RANGES.iter()) {
                if let Some(pages) = ext.as_ref() {
                    if let Ok(len) = usize::try_from(range.1) {
                        Self::zero_internal(pages, len)?;
                    }
                }
            }
            Self::zero_internal(&rp.uma_pool, rp.uma_pool.size())?;
            Self::init_classic_render_allocators(rp)?;
            for sl in rp.slots.iter() {
                Self::zero_internal(&sl.pre0, CLASSIC_PASS_SLOT_BOS[0])?;
                Self::zero_internal(&sl.pre1, CLASSIC_PASS_SLOT_BOS[1])?;
                Self::zero_internal(&sl.pre2, CLASSIC_PASS_SLOT_BOS[2])?;
                Self::zero_internal(&sl.heap_meta, CLASSIC_PASS_SLOT_BOS[3])?;
                Self::zero_internal(&sl.aux, CLASSIC_PASS_SLOT_BOS[4])?;
                Self::zero_internal(&sl.scene_list, CLASSIC_PASS_SLOT_BOS[5])?;
                Self::zero_internal(&sl.tilemap, CLASSIC_TILEMAP_BYTES)?;
                if let Some(ref ct_meta) = sl.ct_meta {
                    Self::zero_internal(ct_meta, sl.ct_meta_bytes)?;
                }
            }
            if let Some(ref ct) = rp.ct {
                Self::zero_internal(ct, CLASSIC_CT_BYTES)?;
            }
            for dirty in rp.ct_meta_dirty.iter() {
                dirty.store(0, Ordering::Release);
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

    fn classic_render_prepare(rp: &ClassicRenderPool) -> Result<u64> {
        let cur_rgen = rp.fw.reset_generation();
        if rp.recovery_scrub_pending() {
            Self::scrub_classic_render_slots(rp, false)?;
        }
        Ok(cur_rgen)
    }

    pub(crate) fn classic_render_initbm(
        rp: &ClassicRenderPool, vm_id: u32, prepared_rgen: u64, mode_changed: bool,
        scs_submitted: Option<u64>,
    ) -> bool {
        let pb_grow = rp.pb_mapped_blocks.load(Ordering::Acquire)
            > rp.pb_active_blocks.load(Ordering::Acquire);
        classic_initbm(
            scs_submitted.unwrap_or_else(|| rp.uma_submitted.load(Ordering::Relaxed)),
            rp.last_reset_gen.load(Ordering::Acquire) != prepared_rgen,
            rp.last_vm_id.load(Ordering::Acquire),
            vm_id,
        ) || mode_changed
            || pb_grow
    }

    #[inline]
    pub(crate) fn classic_render_acquire(
        rp: &ClassicRenderPool, vm_id: u32, rslot: usize, prepared_rgen: u64, mode_changed: bool,
        idle: bool, mut scs: Option<&mut ClassicScsRender>,
    ) -> (ClassicRenderAcquire, bool) {
        let reset_changed =
            rp.last_reset_gen.swap(prepared_rgen, Ordering::AcqRel) != prepared_rgen;
        let prev_vm = rp.last_vm_id.swap(vm_id, Ordering::AcqRel);
        let (prev, counter) = match scs.as_deref_mut() {
            Some(s) => {
                let prev = s.submitted;
                s.submitted = prev + 2;
                (prev, s.fw.counter.cpu)
            }
            None => (
                rp.uma_submitted.fetch_add(2, Ordering::Relaxed),
                rp.managers.uma_submitted_fw.cpu,
            ),
        };
        let sub = prev + 2;
        let mapped_blocks = rp.pb_mapped_blocks.load(Ordering::Acquire).max(PB_HEAP_BLOCKS);
        let mut active_blocks = rp.pb_active_blocks.load(Ordering::Acquire).max(PB_HEAP_BLOCKS);
        let (fresh_pb_mgr, fresh_pb_blocks) = if mapped_blocks > active_blocks {
            (
                rp.pb_mgr_ext_for_blocks(mapped_blocks),
                rp.pb_blocks_ext_for_blocks(mapped_blocks),
            )
        } else {
            (None, None)
        };
        let pb_grow = idle
            && mapped_blocks > active_blocks
            && fresh_pb_mgr.is_some()
            && fresh_pb_blocks.is_some();
        let init_buffer = classic_initbm(prev, reset_changed, prev_vm, vm_id)
            || mode_changed
            || pb_grow;
        if init_buffer {
            if pb_grow {
                active_blocks = mapped_blocks;
            }
            let ranges = classic_render_client_ranges(rp.uma_seeds);
            // SAFETY: `pb_pages_fw` is a 0x8000-byte and `pb_ring_fw`/`pb_counter_fw`/
            // `fresh_mgr` are 16 KiB coherent DMA buffers.
            unsafe {
                if pb_grow {
                    let pp = core::slice::from_raw_parts_mut(rp.managers.pb_pages_fw.cpu, 0x8000);
                    Self::encode_classic_pb_page_list_range(pp, 0, active_blocks);
                }
                let meta_len = if pb_grow { PAGE_SIZE } else { 0x40 };
                let rr = core::slice::from_raw_parts_mut(rp.managers.pb_ring_fw.cpu, meta_len);
                rr.fill(0);
                put_u32(rr, 0, active_blocks);
                put_u32(rr, 4, active_blocks);
                let cc = core::slice::from_raw_parts_mut(rp.managers.pb_counter_fw.cpu, meta_len);
                cc.fill(0);
                put_u64(cc, 0, 1);
                if let Some((fresh_mgr, fresh_blocks)) =
                    fresh_pb_mgr.zip(fresh_pb_blocks).filter(|_| pb_grow)
                {
                    let mm = core::slice::from_raw_parts_mut(fresh_mgr.cpu, PAGE_SIZE);
                    mm.fill(0);
                    crate::cmd::encode_classic_pb_manager(
                        mm,
                        rp.is_g15_abi,
                        rp.parameter_id,
                        rp.managers.pb_pages_fw.gpu_va,
                        ranges[5].0,
                        fresh_blocks.gpu_va,
                        rp.managers.pb_ring_fw.gpu_va,
                        rp.managers.pb_counter_fw.gpu_va,
                        active_blocks,
                    );
                }
            }
            if let Some(fresh_mgr) = fresh_pb_mgr.filter(|_| pb_grow) {
                rp.managers.pb_pages_fw.clean_all();
                rp.managers.pb_ring_fw.clean_all();
                rp.managers.pb_counter_fw.clean_all();
                fresh_mgr.clean_all();
                shim::dsb_sy();
                rp.active_pb_mgr_va.store(fresh_mgr.gpu_va, Ordering::Release);
                rp.pb_active_blocks.store(active_blocks, Ordering::Release);
            }
        }
        // SAFETY: `counter` is the 8-byte counter of a manager page, serialized by
        unsafe {
            core::ptr::write_volatile(counter.cast::<u64>(), sub.to_le());
        }
        let (uma_mgr_fw, aux_fw, uma_gpu) = match scs {
            Some(s) => (
                s.fw.desc.gpu_va,
                s.aux_fw.gpu_va,
                CLASSIC_SCS_RENDER_RECORDS_GVA + R_AUX_OFF,
            ),
            None => (
                rp.managers.uma_desc_fw.gpu_va,
                rp.managers.uma_aux_fw.gpu_va,
                classic_render_client_ranges(rp.uma_seeds)[4].0,
            ),
        };

        let sidx = rslot % rp.slots.len();
        let sl = &rp.slots[sidx];
        (
            ClassicRenderAcquire {
                uma_mgr_fw,
                uma_aux_fw: [aux_fw + 0x100, aux_fw + 0x200],
                uma_gpu,
                pb_mgr_fw: rp.active_pb_mgr_va.load(Ordering::Acquire),
                pb_init_blocks: active_blocks,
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
                ct_gva: if rp.ct.is_some() { CLASSIC_CT_GVA } else { 0 },
                ct_bytes: if rp.ct.is_some() { CLASSIC_CT_BYTES as u64 } else { 0 },
                ct_meta_gva: sl.ct_meta_gva,
                ct_meta_bytes: sl.ct_meta_bytes as u64,
            },
            reset_changed,
        )
    }

    #[inline(never)]
    fn create_classic_render_pass_slot(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, dev: *mut bindings::device,
        fw: &Arc<Firmware>, is_g15_abi: bool, ct_meta_cap: usize, s: usize,
    ) -> Result<ClassicRenderPassSlot> {
        let slot_charge_bytes = (CLASSIC_PASS_SLOT_BYTES + ct_meta_cap) as u64;
        let charge = ddev.registration_data_with(|reg| {
            gem::MemReservation::kernel(&reg.ledger, slot_charge_bytes)
        });
        let base = R_PASS_BASE_GVA + (s as u64) * R_PASS_STRIDE_GVA;
        let pre_gva = [base, base + 0x4000, base + 0x8000];
        let heap_gva = base + 0x10000;
        let scene_user_gva = base + 0x20000;
        let aux_gva = base + 0x30000;
        let scene_list_gva = base + 0x50000;
        let ct_meta_gva = if ct_meta_cap > 0 { base + 0x60000 } else { 0 };
        let tpc_gva = base + R_PASS_TPC_OFF;
        let tilemap_gva = base + R_PASS_TILEMAP_OFF;

        let pre0 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[0])?;
        let pre1 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[1])?;
        let pre2 = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[2])?;
        let heap_meta = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[3])?;
        let aux = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[4])?;
        let scene_list = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[5])?;
        let ct_meta = if ct_meta_cap > 0 {
            Some(PinnedPages::new_mapped(dev, ct_meta_cap)?)
        } else {
            None
        };
        let tpc = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[6])?;
        let tilemap = PinnedPages::new(dev, CLASSIC_PASS_SLOT_BOS[7])?;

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
        let scene_user_fw = fw.alloc_fw_obj_wc_nosync(0x10000, true)?;
        let scene_fw = fw.alloc_fw_obj_wc_nosync(0x4000, true)?;
        scene_user_fw.clean_all();
        scene_fw.clean_all();

        Ok(ClassicRenderPassSlot {
            pre0,
            pre1,
            pre2,
            heap_meta,
            aux,
            scene_list,
            ct_meta,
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
            ct_meta_gva,
            ct_meta_bytes: ct_meta_cap,
            _charge: charge,
        })
    }

    #[inline(never)]
    fn alloc_classic_render_slots(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        is_g15_abi: bool,
        ct_meta_cap: usize,
        from: usize,
        to: usize,
    ) -> Result<KVec<ClassicRenderPassSlot>> {
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();
        let dev = bound_dev.as_raw();
        let mut slots: KVec<ClassicRenderPassSlot> =
            KVec::with_capacity(to.saturating_sub(from), GFP_KERNEL)?;
        for s in from..to {
            slots.push(
                Self::create_classic_render_pass_slot(ddev, dev, fw, is_g15_abi, ct_meta_cap, s)?,
                GFP_KERNEL,
            )?;
        }
        fw.sync_and_tlbi_fw();
        Ok(slots)
    }

    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn alloc_classic_render_pool_box(
        dev: *mut bindings::device, fw: &Arc<Firmware>, param_id: u32, uma_seeds: u32,
        is_g15_abi: bool, ct_meta_cap: usize, slots: KVec<ClassicRenderPassSlot>,
        charge: gem::MemReservation, managers: &mut Option<KBox<ClassicRenderManagers>>,
    ) -> Result<KBox<ClassicRenderPool>> {
        let ranges = classic_render_client_ranges(uma_seeds);
        let pool_bytes = usize::try_from(ranges[1].1)?;
        let state_bytes = usize::try_from(ranges[2].1)?;
        let rgen = fw.reset_generation();
        let pb_heap = PinnedPages::new(dev, PB_HEAP_BYTES)?;
        let uma_pool = PinnedPages::new(dev, pool_bytes)?;
        let uma_state = PinnedPages::new(dev, state_bytes)?;
        let uma_list = PinnedPages::new(dev, COMPUTE_LIST_BYTES)?;
        let ct = if ct_meta_cap > 0 {
            Some(PinnedPages::new(dev, CLASSIC_CT_BYTES)?)
        } else {
            None
        };
        let fresh_managers = if managers.is_none() {
            Some(ClassicRenderManagers::new(fw)?)
        } else {
            None
        };
        let managers = managers.take().or(fresh_managers).ok_or(EINVAL)?;
        let initial_pb_mgr_va = managers.pb_mgr_fw.gpu_va;
        KBox::try_init(
            try_init!(ClassicRenderPool {
                fw: fw.clone(),
                pb_heap,
                pb_heap_ext: [None, None],
                pb_ext_charges: [None, None],
                pb_mgr_ext: [None, None],
                pb_blocks_ext: [None, None],
                active_pb_mgr_va: AtomicU64::new(initial_pb_mgr_va),
                pb_mapped_blocks: AtomicU32::new(PB_HEAP_BLOCKS),
                pb_active_blocks: AtomicU32::new(PB_HEAP_BLOCKS),
                uma_pool,
                uma_state,
                uma_list,
                managers,
                parameter_id: param_id,
                uma_seeds,
                is_g15_abi,
                uma_submitted: AtomicU64::new(0),
                last_reset_gen: AtomicU64::new(rgen),
                scrubbed_rgen: AtomicU64::new(rgen),
                last_vm_id: AtomicU32::new(0),
                owner_vm_uid: AtomicU64::new(0),
                ct,
                ct_meta_cap,
                ct_meta_dirty <- pin_init::init_array_from_fn(|_| AtomicU64::new(0)),
                slots,
                _charge: charge,
            }? Error),
            GFP_KERNEL,
        )
    }

    #[inline(never)]
    fn create_classic_render_pool(
        ddev: &AuroraDrmDevice<kernel::drm::Registered>, fw: &Arc<Firmware>,
        spec: &'static ChipSpec, pair_id: u32, initial_slots: usize,
        managers: &mut Option<KBox<ClassicRenderManagers>>,
    ) -> Result<KBox<ClassicRenderPool>> {
        let bound_dev: &Device<Bound> = ddev.as_ref().as_ref();

        let is_g15_abi = spec.is_classic_g15();
        let param_id = pair_id;
        let uma_seeds = spec.classic_render_seeds();

        let (ct_meta_cap, charge) = ddev.registration_data_with(|reg| {
            let cap = if is_g15_abi {
                crate::cmd::classic_cluster_meta_capacity(reg.topo.num_clusters_total)
            } else {
                0
            };
            let extra = if cap > 0 { CLASSIC_CT_BYTES } else { 0 };
            (
                cap,
                gem::MemReservation::kernel(
                    &reg.ledger,
                    (classic_render_base_bytes(uma_seeds) + extra) as u64,
                ),
            )
        });

        let dev = bound_dev.as_raw();
        let mut slots: KVec<ClassicRenderPassSlot> =
            KVec::with_capacity(CLASSIC_RENDER_SLOTS, GFP_KERNEL)?;
        let initial = initial_slots.clamp(CLASSIC_RENDER_INITIAL_SLOTS, CLASSIC_RENDER_SLOTS);
        let init_slots =
            Self::alloc_classic_render_slots(ddev, fw, is_g15_abi, ct_meta_cap, 0, initial)?;
        for sl in init_slots {
            let _ = slots.push_within_capacity(sl);
        }
        let pool = Self::alloc_classic_render_pool_box(
            dev, fw, param_id, uma_seeds, is_g15_abi, ct_meta_cap, slots, charge, managers,
        )?;
        fw.sync_and_tlbi_fw();
        if let Err(e) = Self::init_classic_render_allocators(&pool) {
            *managers = Some(ClassicRenderPool::trim(pool));
            return Err(e);
        }
        Ok(pool)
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
                    let shared_pages = if attempt == 0 {
                        g.pt.spare_pages()
                    } else {
                        0
                    };
                    let need_pre_pages = need_pt.pages.saturating_sub(shared_pages);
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

    fn map_tier3_render_scratch_slots(
        &self,
        mem: &PinnedPages,
        slot_start: usize,
        slot_count: usize,
        multi_cluster: bool,
    ) -> Result {
        use crate::v27_2_rt as t3;
        let slot_bytes = t3::tier3_render_scratch_slot_bytes(multi_cluster);
        let entries = slot_count * if multi_cluster { 6 } else { 4 };
        let mut batch: KVec<(u64, &[u64], u64)> = KVec::with_capacity(entries, GFP_KERNEL)?;
        for i in 0..slot_count {
            let s = slot_start + i;
            let base = i * slot_bytes;
            let va_off = (s as u64) * t3::TIER3_RENDER_SLOT_STRIDE;
            batch.push(
                (
                    t3::TIER3_RENDER_SCENE_SCRATCH_VA + va_off,
                    mem.range(base, t3::RENDER_SCENE_SCRATCH_BYTES)?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            /* `tpc_buf` is FW-writable while staying per-ASID in user TTB0. */
            batch.push(
                (
                    t3::TIER3_RENDER_TPC_VA + va_off,
                    mem.range(base + t3::RENDER_SCRATCH_TPC_OFF, t3::RENDER_TPC_BYTES)?,
                    PTE_GPU_FW_USER_RW,
                ),
                GFP_KERNEL,
            )?;
            batch.push(
                (
                    t3::TIER3_RENDER_TILEMAP_VA + va_off,
                    mem.range(
                        base + t3::RENDER_SCRATCH_TILEMAP_OFF,
                        t3::RENDER_TILEMAP_BYTES,
                    )?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            batch.push(
                (
                    t3::TIER3_RENDER_AUX_FB_VA + va_off,
                    mem.range(
                        base + t3::RENDER_SCRATCH_AUX_FB_OFF,
                        t3::RENDER_AUX_FB_BYTES,
                    )?,
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            if multi_cluster {
                batch.push(
                    (
                        t3::TIER3_RENDER_CLUSTER_TILEMAPS_VA + va_off,
                        mem.range(
                            base + t3::RENDER_SCRATCH_CL_TILEMAPS_OFF,
                            t3::RENDER_CLUSTER_TILEMAPS_BYTES,
                        )?,
                        PTE_GPU_SHARED_RW,
                    ),
                    GFP_KERNEL,
                )?;
                batch.push(
                    (
                        t3::TIER3_RENDER_CLUSTER_META_VA + va_off,
                        mem.range(
                            base + t3::RENDER_SCRATCH_CL_META_OFF,
                            t3::RENDER_CLUSTER_META_BYTES,
                        )?,
                        PTE_GPU_SHARED_RW,
                    ),
                    GFP_KERNEL,
                )?;
            }
        }
        self.map_internal_batch(&batch)
    }

    #[inline]
    pub(crate) fn tier3_render_mapped_slots(&self) -> usize {
        self.tier3_render_mapped_slots.load(Ordering::Acquire) as usize
    }

    /// Lazily allocate and map private per-VM Tier 3 render scratch buffers
    /// (`scene_scratch`, `tpc_buf`, `tilemap_buf`, `aux_fb`, plus multi-cluster buffers).
    /// Initially backs only `RENDER_PASS_SLOTS_BASE` (4) slots so idle or shallow VMs do
    /// not pin all 8 slots upfront; slots `4..8` are expanded on demand by
    /// `expand_tier3_render_scratch`.
    /// When `recovery_epoch` advances after a GPU recovery, zeroes the VM's scratch outside
    /// the device submit lock before reuse.
    pub(crate) fn ensure_tier3_render_scratch(
        &self,
        multi_cluster: bool,
        epoch: &AtomicU64,
    ) -> Result<u64> {
        let recovery_epoch = epoch.load(Ordering::Acquire);
        if self.tier3_render_epoch.load(Ordering::Acquire) == recovery_epoch {
            return Ok(recovery_epoch);
        }
        let mut slot = self.tier3_render_scratch.lock();
        // Another queue may already be using this VM's scratch after recovery.
        // Never scrub it on behalf of a generation sampled before the lock.
        let recovery_epoch = epoch.load(Ordering::Acquire);
        if self.tier3_render_epoch.load(Ordering::Acquire) == recovery_epoch {
            return Ok(recovery_epoch);
        }
        if let Some(ref sc) = *slot {
            sc.mem.zero(0, sc.mem.size())?;
            if let Some(ref ext) = sc.ext_mem {
                ext.zero(0, ext.size())?;
            }
            if let Some(ref p) = sc.large_tpc {
                p.zero(0, p.size())?;
            }
            if let Some(ref p) = sc.large_tilemap {
                p.zero(0, p.size())?;
            }
            self.tier3_render_epoch
                .store(recovery_epoch, Ordering::Release);
            return Ok(recovery_epoch);
        }
        use crate::v27_2_rt as t3;
        let base_slots = t3::RENDER_PASS_SLOTS_BASE;
        let base_bytes = t3::tier3_render_scratch_slots_bytes(multi_cluster, base_slots);
        let mem = self.grown_pages(base_bytes)?;
        self.map_tier3_render_scratch_slots(&mem, 0, base_slots, multi_cluster)?;
        *slot = Some(VmTier3RenderScratch {
            mem,
            ext_mem: None,
            mapped_slots: base_slots,
            multi_cluster,
            large_tpc: None,
            large_tilemap: None,
        });
        self.tier3_render_mapped_slots
            .store(base_slots as u8, Ordering::Release);
        self.tier3_render_epoch
            .store(recovery_epoch, Ordering::Release);
        Ok(recovery_epoch)
    }

    /// Charge an object of this VM whose size its client's commands choose, before it is
    /// allocated. ENOMEM refuses it.
    pub(crate) fn charge_grown(&self, bytes: u64) -> Result<gem::MemReservation> {
        gem::MemReservation::grown(&self.ledger, bytes, &self.file_mem, shim::available_bytes)
    }

    fn grown_pages(&self, bytes: usize) -> Result<GrownPages> {
        let charge = self.charge_grown(bytes as u64)?;
        Ok(GrownPages { mem: PinnedPages::new(self.raw_dev, bytes)?, _charge: charge })
    }

    /// Lazily allocate and map the upper render scratch slots
    /// (`RENDER_PASS_SLOTS_BASE..RENDER_PASS_SLOTS`) for an already-live VM when a
    /// concurrent burst exceeds the initial 4 slots.
    pub(crate) fn expand_tier3_render_scratch(&self) -> Result {
        use crate::v27_2_rt as t3;
        let mut slot = self.tier3_render_scratch.lock();
        let Some(ref mut sc) = *slot else {
            return Err(EINVAL);
        };
        if sc.ext_mem.is_some() {
            return Ok(());
        }
        let ext_slots = t3::RENDER_PASS_SLOTS - t3::RENDER_PASS_SLOTS_BASE;
        let ext_bytes = t3::tier3_render_scratch_slots_bytes(sc.multi_cluster, ext_slots);
        let ext = self.grown_pages(ext_bytes)?;
        self.map_tier3_render_scratch_slots(
            &ext,
            t3::RENDER_PASS_SLOTS_BASE,
            ext_slots,
            sc.multi_cluster,
        )?;
        sc.ext_mem = Some(ext);
        sc.mapped_slots = t3::RENDER_PASS_SLOTS;
        self.tier3_render_mapped_slots
            .store(t3::RENDER_PASS_SLOTS as u8, Ordering::Release);
        Ok(())
    }

    /// Lazily allocate or grow on-demand oversized Tier 3 render scratch buffers
    /// (`TIER3_RENDER_LARGE_TPC_VA` / `TIER3_RENDER_LARGE_TILEMAP_VA`) when a render exceeds
    /// the per-slot 1 MiB TPC or 4 MiB tilemap size. Callers must ensure no Tier 3 render is
    /// in flight on this VM before growing or remapping either range.
    pub(crate) fn ensure_tier3_large_render_scratch(
        &self,
        need_tpc: usize,
        need_tilemap: usize,
    ) -> Result {
        use crate::v27_2_rt as t3;
        let want_tpc = need_tpc.checked_next_multiple_of(PAGE_SIZE).ok_or(ENOMEM)?;
        let want_tilemap = need_tilemap
            .checked_next_multiple_of(PAGE_SIZE)
            .ok_or(ENOMEM)?;
        if want_tpc > t3::RENDER_LARGE_TPC_MAX_BYTES
            || want_tilemap > t3::RENDER_LARGE_TILEMAP_MAX_BYTES
        {
            return Err(ENOMEM);
        }
        let mut slot = self.tier3_render_scratch.lock();
        let sc = (*slot).as_mut().ok_or(ENODEV)?;
        let grow_tpc = want_tpc > 0
            && sc
                .large_tpc
                .as_ref()
                .is_none_or(|p| p.size() < want_tpc);
        let grow_tilemap = want_tilemap > 0
            && sc
                .large_tilemap
                .as_ref()
                .is_none_or(|p| p.size() < want_tilemap);
        if !grow_tpc && !grow_tilemap {
            return Ok(());
        }
        let new_tpc = if grow_tpc {
            Some(self.grown_pages(want_tpc)?)
        } else {
            None
        };
        let new_tilemap = if grow_tilemap {
            Some(self.grown_pages(want_tilemap)?)
        } else {
            None
        };

        let mut batch: KVec<(u64, &[u64], u64)> = KVec::with_capacity(2, GFP_KERNEL)?;
        let mut unmap = [(0u64, 0u64); 2];
        let mut un = 0usize;
        let old_tpc = if grow_tpc { sc.large_tpc.take() } else { None };
        if let Some(ref old) = old_tpc {
            unmap[un] = (t3::TIER3_RENDER_LARGE_TPC_VA, old.size() as u64);
            un += 1;
        }
        let old_tilemap = if grow_tilemap {
            sc.large_tilemap.take()
        } else {
            None
        };
        if let Some(ref old) = old_tilemap {
            unmap[un] = (t3::TIER3_RENDER_LARGE_TILEMAP_VA, old.size() as u64);
            un += 1;
        }
        if un > 0 {
            self.unmap_internal_ranges(&unmap[..un]);
        }
        drop(old_tpc);
        drop(old_tilemap);

        let mut new_ranges = [(0u64, 0u64); 2];
        let mut nr = 0usize;
        if let Some(ref p) = new_tpc {
            batch.push(
                (t3::TIER3_RENDER_LARGE_TPC_VA, p.pages(), PTE_GPU_FW_USER_RW),
                GFP_KERNEL,
            )?;
            new_ranges[nr] = (t3::TIER3_RENDER_LARGE_TPC_VA, p.size() as u64);
            nr += 1;
        }
        if let Some(ref p) = new_tilemap {
            batch.push(
                (
                    t3::TIER3_RENDER_LARGE_TILEMAP_VA,
                    p.pages(),
                    PTE_GPU_SHARED_RW,
                ),
                GFP_KERNEL,
            )?;
            new_ranges[nr] = (t3::TIER3_RENDER_LARGE_TILEMAP_VA, p.size() as u64);
            nr += 1;
        }
        if let Err(e) = self.map_internal_batch(&batch) {
            self.unmap_internal_ranges(&new_ranges[..nr]);
            return Err(e);
        }
        drop(batch);
        if let Some(p) = new_tpc {
            sc.large_tpc = Some(p);
        }
        if let Some(p) = new_tilemap {
            sc.large_tilemap = Some(p);
        }
        Ok(())
    }

    /// Zero all mapped pipelined `tpc_buf` slots for this VM before answering a Tier 3
    /// recovery round that reports a stopped tiler.
    pub(crate) fn zero_tier3_render_tpc(&self) -> Result {
        use crate::v27_2_rt as t3;
        let slot = self.tier3_render_scratch.lock();
        let Some(ref sc) = *slot else {
            return Ok(());
        };
        let slot_bytes = t3::tier3_render_scratch_slot_bytes(sc.multi_cluster);
        for s in 0..t3::RENDER_PASS_SLOTS_BASE {
            sc.mem
                .zero(s * slot_bytes + t3::RENDER_SCRATCH_TPC_OFF, t3::RENDER_TPC_BYTES)?;
        }
        if let Some(ref ext) = sc.ext_mem {
            for i in 0..(t3::RENDER_PASS_SLOTS - t3::RENDER_PASS_SLOTS_BASE) {
                ext.zero(
                    i * slot_bytes + t3::RENDER_SCRATCH_TPC_OFF,
                    t3::RENDER_TPC_BYTES,
                )?;
            }
        }
        if let Some(ref p) = sc.large_tpc {
            p.zero(0, p.size())?;
        }
        Ok(())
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

    /// Lazily allocate and map a private per-VM Tier 3 compute preemption buffer
    /// (covering all `COMP_QUEUES` hardware compute queues) outside the global submit
    /// lock, eliminating cross-VM compute serialization and preemption-buffer scrubbing.
    pub(crate) fn ensure_tier3_comp_preempt(&self, gva: u64, size: usize) -> Result {
        if self.tier3_comp_preempt_mapped.load(Ordering::Acquire) {
            return Ok(());
        }
        let mut slot = self.tier3_comp_preempt.lock();
        if self.tier3_comp_preempt_mapped.load(Ordering::Acquire) {
            return Ok(());
        }
        let mem = PinnedPages::new(self.raw_dev, size)?;
        self.map_internal_cached_pages(gva, mem.pages())?;
        *slot = Some((gva, mem));
        self.tier3_comp_preempt_mapped.store(true, Ordering::Release);
        Ok(())
    }
    /// Unmap internal driver VA ranges from this VM with one coalesced ASID TLBI
    /// and reclaim emptied L3 tables strictly after invalidation.
    pub(crate) fn unmap_internal_ranges(&self, ranges: &[(u64, u64)]) {
        let mut freed_l3 = unmap_ranges(&self.uat, ranges, |step| {
            let mut g = self.inner.lock();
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

    fn unmap_classic_render_ranges(&self) {
        self.unmap_internal_ranges(&classic_render_client_ranges(
            self.spec.classic_render_seeds(),
        ));
        self.unmap_internal_ranges(&PB_HEAP_EXT_RANGES);
        if self.spec.is_classic_g15() {
            self.unmap_internal_ranges(&[CLASSIC_CT_RANGE]);
        }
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

    /// Evict timestamp VA cache entries overlapped by `ops` or backed by `dropped` BOs.
    /// Must be called while holding `self.inner` (canonical lock order `inner -> ts_vmaps`).
    /// Moves evicted `Arc<TsVmap>` values into `out` so the caller drops them outside all locks.
    fn evict_ts_vmaps_locked(
        &self,
        ops: &[(uapi::drm_aurora_vm_bind_op, Option<ARef<AuroraBo>>)],
        dropped: &[ARef<AuroraBo>],
        out: &mut [Option<Arc<TsVmap>>; MAX_TS_VMAPS],
    ) {
        let mut cache = self.ts_vmaps.lock();
        self.ts_vmaps_gen.fetch_add(1, Ordering::AcqRel);
        cache.evict_matching(
            |e| {
                ops.iter()
                    .any(|(op, _)| op.va < e.va_end && op.va.saturating_add(op.size) > e.va_start)
                    || dropped.iter().any(|bo| bo.as_raw() as usize == e.bo_key)
            },
            out,
        );
    }

    /// Resolves a writable non-userptr timestamp VA to a cached persistent [`TsVmap`] and BO
    /// byte offset. Steady-state hits take only `self.ts_vmaps` without contending on `self.inner`
    /// and without cloning/dropping `ARef<AuroraBo>`.
    pub(crate) fn lookup_ts_vmap_at_va(&self, va: u64) -> Result<Option<(Arc<TsVmap>, usize)>> {
        if let Some(hit) = self.ts_vmaps.lock().lookup(va) {
            return Ok(Some(hit));
        }

        let Some((observed_gen, va_start, va_end, bo_offset, bo_size, single_page, bo, off)) =
            self.lookup_ts_mapping_at_va(va)
        else {
            return Ok(None);
        };
        let bo_key = bo.as_raw() as usize;

        /* Reuse an existing vmap if this timestamp BO is already cached at another VA alias. */
        let mut evicted: Option<Arc<TsVmap>> = None;
        let mut purged_hit: Option<Arc<TsVmap>> = None;
        let reused = {
            let mut cache = self.ts_vmaps.lock();
            if let Some(hit) = cache.find_by_bo(bo_key) {
                if hit.is_purged() {
                    purged_hit = Some(hit);
                    None
                } else {
                    let chosen = if self.ts_vmaps_gen.load(Ordering::Acquire) == observed_gen {
                        let (chosen, ev) = cache.insert(TsVmapEntry {
                            va_start,
                            va_end,
                            bo_offset,
                            bo_size,
                            single_page,
                            bo_key,
                            vmap: hit,
                        });
                        evicted = ev;
                        chosen
                    } else {
                        hit
                    };
                    Some(chosen)
                }
            } else {
                None
            }
        };
        drop(evicted);
        if purged_hit.is_some() {
            drop(purged_hit);
            return Ok(None);
        }
        if let Some(vmap) = reused {
            return Ok(Some((vmap, off)));
        }

        let fresh = TsVmap::new(bo)?;
        if fresh.is_purged() {
            return Ok(None);
        }
        let mut evicted: Option<Arc<TsVmap>> = None;
        let mut evicted2: Option<Arc<TsVmap>> = None;
        let chosen = {
            let mut cache = self.ts_vmaps.lock();
            if self.ts_vmaps_gen.load(Ordering::Acquire) == observed_gen {
                if let Some(hit) = cache.find_by_bo(bo_key) {
                    evicted = Some(fresh);
                    let (chosen, ev2) = cache.insert(TsVmapEntry {
                        va_start,
                        va_end,
                        bo_offset,
                        bo_size,
                        single_page,
                        bo_key,
                        vmap: hit,
                    });
                    evicted2 = ev2;
                    chosen
                } else {
                    let (chosen, ev) = cache.insert(TsVmapEntry {
                        va_start,
                        va_end,
                        bo_offset,
                        bo_size,
                        single_page,
                        bo_key,
                        vmap: fresh,
                    });
                    evicted = ev;
                    chosen
                }
            } else {
                fresh
            }
        };
        drop(evicted2);
        drop(evicted);
        Ok(Some((chosen, off)))
    }

    /// Resolve backing GEM object byte spans covered by a render's attachment VA intervals into
    /// `out` so same-VM aliases mapped at disjoint VAs still order (drm/asahi #5645).
    ///
    /// When the VM currently has no multi-VA BO aliases and no `single_page` mappings, VA overlap
    /// within a stable mapping state is identical to BO overlap; skip locking `Vm::inner` and
    /// walking the mapping RBTree and record the observed `alias_epoch` so `Footprint::overlaps()`
    /// fails closed across any concurrent alias transition.
    #[inline(never)]
    pub(crate) fn fill_attachment_objects(&self, ranges: &[(u64, u64)], out: &mut ObjectSpans) {
        if ranges.is_empty() {
            out.reset_empty();
            return;
        }
        let epoch = self.alias_epoch.load(Ordering::Acquire);
        if !self.alias_active.load(Ordering::Acquire)
            && self.alias_epoch.load(Ordering::Acquire) == epoch
        {
            out.reset_unaliased(epoch);
            return;
        }
        let mut g = self.inner.lock();
        if !g.mappings.has_aliases() {
            out.reset_unaliased(self.alias_epoch.load(Ordering::Acquire));
            return;
        }
        out.reset_empty();
        for &(va_start, va_end) in ranges {
            if va_end <= va_start { continue; }
            g.mappings.for_each_overlapping(va_start, va_end - va_start, |m_va, m| {
                let bo_key = m.bo_key();
                if bo_key == 0 { return; }
                let ov_start = va_start.max(m_va);
                let ov_end = va_end.min(m_va.saturating_add(m.size));
                if ov_end <= ov_start { return; }
                let (obj_start, obj_end) = if m.single_page {
                    (m.bo_offset, m.bo_offset.saturating_add(PAGE_SIZE as u64))
                } else {
                    (
                        m.bo_offset.saturating_add(ov_start - m_va),
                        m.bo_offset.saturating_add(ov_end - m_va),
                    )
                };
                out.push(bo_key, obj_start, obj_end);
            });
        }
    }

    #[allow(clippy::type_complexity)]
    fn lookup_ts_mapping_at_va(
        &self,
        va: u64,
    ) -> Option<(u64, u64, u64, u64, usize, bool, ARef<AuroraBo>, usize)> {
        let end = va.checked_add(8)?;
        let g = self.inner.lock();
        let observed_gen = self.ts_vmaps_gen.load(Ordering::Acquire);
        let (m_va, m) = g.mappings.find(va)?;
        let va_end = m_va.saturating_add(m.size);
        if m.evicted
            || end > va_end
            || (m.prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) == 0
        {
            return None;
        }
        let bo = m._bo.as_ref()?;
        if bo.userptr.is_some() || bo.is_purged() {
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
        let bo_size = bo.size();
        if off_usize.checked_add(8)? <= bo_size {
            return Some((
                observed_gen,
                m_va,
                va_end,
                m.bo_offset,
                bo_size,
                m.single_page,
                bo.clone(),
                off_usize,
            ));
        }
        None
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
            Uat::free_asid,
            || vm.evict_user_mappings_to_scratch(),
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

#[kernel::macros::kunit_tests(aurora_vm_bind_batch)]
mod tests {
    use super::{
        coalesce_va_ranges, downgrade_cached_range_spans, next_disjoint_run, reclaim_bind_batch_pt,
        tlbi_bind_batch, BindBreaks, Mappings, TlbiSpans, VmMapping, DISJOINT_RUN_UNORDERED_CAP,
        MAX_COALESCED_TLBI_RANGES,
    };
    use crate::chip::PAGE_SIZE;
    use crate::uat::{
        encode_user_pte, PgTable, Uat, CONST_SCRATCH, CONST_ZERO, L1_SHIFT, L2_SHIFT,
        PTE_ADDR_MASK,
    };
    use core::sync::atomic::Ordering;
    use kernel::prelude::*;
    use kernel::uapi;

    const PG: u64 = PAGE_SIZE as u64;
    const VM_RO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
    const VM_RW: u32 = VM_RO | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;

    fn make_op(op: u32, va: u64, size: u64) -> uapi::drm_aurora_vm_bind_op {
        uapi::drm_aurora_vm_bind_op {
            op,
            prot: VM_RW,
            va,
            size,
            ..Default::default()
        }
    }

    #[test]
    fn test_coalesce_va_ranges() {
        let mut out = [(0u64, 0u64); MAX_COALESCED_TLBI_RANGES];

        /* Empty and all-zero-size inputs produce zero spans. */
        assert_eq!(coalesce_va_ranges([], &mut out), 0);
        assert_eq!(
            coalesce_va_ranges([(0x10_0000_0000, 0), (0x20_0000_0000, 0)], &mut out),
            0
        );

        /* Single range. */
        assert_eq!(coalesce_va_ranges([(0x1_0000_0000, 2 * PG)], &mut out), 1);
        assert_eq!(out[0], (0x1_0000_0000, 0x1_0000_0000 + 2 * PG));

        /* 16 adjacent pages coalesce into 1 span. */
        let base = 0x10_0000_0000u64;
        let adj: [(u64, u64); 16] = core::array::from_fn(|i| (base + (i as u64) * PG, PG));
        assert_eq!(coalesce_va_ranges(adj, &mut out), 1);
        assert_eq!(out[0], (base, base + 16 * PG));

        /* Unsorted / reverse adjacent ranges coalesce into 1 span. */
        let rev: [(u64, u64); 16] =
            core::array::from_fn(|i| (base + ((15 - i) as u64) * PG, PG));
        assert_eq!(coalesce_va_ranges(rev, &mut out), 1);
        assert_eq!(out[0], (base, base + 16 * PG));

        /* Overlapping ranges merge into one span. */
        let ov = [
            (base + 2 * PG, 3 * PG),
            (base, 3 * PG),
            (base + 4 * PG, 2 * PG),
        ];
        assert_eq!(coalesce_va_ranges(ov, &mut out), 1);
        assert_eq!(out[0], (base, base + 6 * PG));

        /* Nested / contained ranges (outer first, shorter-first same start, longer-first same start). */
        let nested = [
            (base, 8 * PG),
            (base + 2 * PG, 2 * PG),
            (base, 3 * PG),
            (base, 10 * PG),
            (base, PG),
        ];
        assert_eq!(coalesce_va_ranges(nested, &mut out), 1);
        assert_eq!(out[0], (base, base + 10 * PG));

        /* Duplicate ranges collapse to 1 span. */
        let dups = [(base, 4 * PG), (base, 4 * PG), (base, 4 * PG)];
        assert_eq!(coalesce_va_ranges(dups, &mut out), 1);
        assert_eq!(out[0], (base, base + 4 * PG));

        /* Disjoint ranges stay separate and sorted; zero-size entries are skipped. */
        let disjoint = [
            (base + 10 * PG, PG),
            (base + 5 * PG, 0),
            (base, 2 * PG),
            (base + 4 * PG, PG),
            (base + 5 * PG, PG),
        ];
        assert_eq!(coalesce_va_ranges(disjoint, &mut out), 3);
        assert_eq!(
            &out[..3],
            &[
                (base, base + 2 * PG),
                (base + 4 * PG, base + 6 * PG),
                (base + 10 * PG, base + 11 * PG),
            ]
        );

        /* u64::MAX saturating boundary: saturating intervals merge cleanly; (u64::MAX, >0) is skipped. */
        let sat = [
            (u64::MAX, PG),
            (u64::MAX - PG, 2 * PG),
            (u64::MAX - 2 * PG, PG),
        ];
        assert_eq!(coalesce_va_ranges(sat, &mut out), 1);
        assert_eq!(out[0], (u64::MAX - 2 * PG, u64::MAX));
        assert_eq!(coalesce_va_ranges([(u64::MAX, PG)], &mut out), 0);
    }

    #[test]
    fn test_bind_batch_tlbi_coalescing() -> Result {
        let spec = crate::chip::lookup_by_id(0x6041).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let base = 0x10_0000_0000u64;
        let op_zero = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO;

        /* 16 adjacent sparse-bind ops coalesce into a single range TLBI under 1 barrier pair. */
        let mut adj_ops = KVec::with_capacity(64, GFP_KERNEL)?;
        for i in 0..16u64 {
            adj_ops.push((make_op(op_zero, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &adj_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* 64 adjacent ops (> MAX_COALESCED_TLBI_RANGES) still coalesce online into 1 range TLBI
         * with zero ASID flushes. */
        for i in 16..64u64 {
            adj_ops.push((make_op(op_zero, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &adj_ops, 64, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* Two disjoint runs of 8 adjacent ops issue 2 range TLBIs under ONE barrier pair. */
        let mut split_ops = KVec::with_capacity(16, GFP_KERNEL)?;
        for i in 0..16u64 {
            let va = if i < 8 {
                base + i * PG
            } else {
                base + 64 * PG + (i - 8) * PG
            };
            split_ops.push((make_op(op_zero, va, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* 256 sparse-tile ops across 16 disjoint rows (16 adjacent 64 KiB tiles/row = 1024 pages)
         * coalesce to 16 range TLBIs under ONE barrier pair with zero ASID flushes. */
        let mut tiled_ops = KVec::with_capacity(256, GFP_KERNEL)?;
        for row in 0..16u64 {
            let row_base = base + row * 256 * PG;
            for col in 0..16u64 {
                let op = make_op(op_zero, row_base + col * 4 * PG, 4 * PG);
                tiled_ops.push((op, None), GFP_KERNEL)?;
            }
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &tiled_ops, 1024, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 16);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* Unbound VM (asid == 0) skips TLBI completely. */
        let before = uat.tlbi_count.load(Ordering::Relaxed);
        tlbi_bind_batch(&uat, 0, &split_ops, 16, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - before, 0);

        /* Reclaimed L2, >2048 pages, or >MAX_COALESCED_TLBI_RANGES disjoint spans fall back to
         * one ASID TLBI. */
        let (c0, a0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 16, true);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        let (c0, a0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &split_ops, 2049, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        let mut many_disjoint = KVec::with_capacity(MAX_COALESCED_TLBI_RANGES + 1, GFP_KERNEL)?;
        for i in 0..=(MAX_COALESCED_TLBI_RANGES as u64) {
            many_disjoint.push((make_op(op_zero, base + i * 2 * PG, PG), None), GFP_KERNEL)?;
        }
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        tlbi_bind_batch(&uat, 2, &many_disjoint, (MAX_COALESCED_TLBI_RANGES + 1) as u64, false);
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        /* CHIP_F_PAGE_TLBI (G16S / 0x6040): 2048 combined pages across 2 spans stay range-targeted
         * under 1 barrier pair; 2049 combined pages fall back to 1 ASID flush. */
        let page_spec = crate::chip::lookup_by_id(0x6040).ok_or(ENODEV)?;
        let page_uat = Uat::new(core::ptr::null_mut(), page_spec)?;
        let (c0, a0, b0) = (
            page_uat.tlbi_count.load(Ordering::Relaxed),
            page_uat.tlbi_asid_count.load(Ordering::Relaxed),
            page_uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        page_uat.tlbi_ranges(
            2,
            &[
                (base, base + 1024 * PG),
                (base + 4096 * PG, base + 5120 * PG),
            ],
        );
        assert_eq!(page_uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(page_uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(page_uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        let (c0, a0) = (
            page_uat.tlbi_count.load(Ordering::Relaxed),
            page_uat.tlbi_asid_count.load(Ordering::Relaxed),
        );
        page_uat.tlbi_ranges(
            2,
            &[
                (base, base + 1024 * PG),
                (base + 4096 * PG, base + 5121 * PG),
            ],
        );
        assert_eq!(page_uat.tlbi_count.load(Ordering::Relaxed) - c0, 1);
        assert_eq!(page_uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 1);

        Ok(())
    }

    #[test]
    fn test_tlbi_spans_online_coalescing_and_overflow() {
        let base = 0x10_0000_0000u64;
        let mut s = TlbiSpans::new();
        assert!(s.is_empty());
        assert!(!s.overflowed());
        assert!(!s.overlaps(base, PG));

        /* Fill to exact capacity with disjoint 1-page spans separated by 1-page gaps. */
        for i in 0..(MAX_COALESCED_TLBI_RANGES as u64) {
            s.insert(base + i * 2 * PG, PG);
        }
        assert!(!s.overflowed());
        assert_eq!(s.as_slice().len(), MAX_COALESCED_TLBI_RANGES);

        /* Bridging two adjacent spans when already at capacity shrinks len without overflowing. */
        s.insert(base + PG, PG);
        assert!(!s.overflowed());
        assert_eq!(s.as_slice().len(), MAX_COALESCED_TLBI_RANGES - 1);
        assert_eq!(s.as_slice()[0], (base, base + 3 * PG));
        assert!(s.overlaps(base + 2 * PG, PG));
        assert!(!s.overlaps(base + 3 * PG, PG));

        /* Adding two more disjoint spans overflows fail-closed; overlaps() returns true for any
         * non-empty range and merge_from propagates overflow. */
        let far = base + 0x1_0000_0000;
        s.insert(far, PG);
        assert!(!s.overflowed());
        s.insert(far + 2 * PG, PG);
        assert!(s.overflowed());
        assert!(!s.is_empty());
        assert!(s.overlaps(0x20_0000_0000, PG));
        assert!(!s.overlaps(0x20_0000_0000, 0));

        let mut dst = TlbiSpans::new();
        dst.merge_from(&s);
        assert!(dst.overflowed());
    }

    #[test]
    fn test_next_disjoint_run_partitioning() -> Result {
        let base = 0x10_0000_0000u64;
        let op_map = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO;
        let op_unmap = uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP;

        /* 128 monotone increasing ops form a single run (no unordered cap). */
        let mut inc = KVec::with_capacity(128, GFP_KERNEL)?;
        for i in 0..128u64 {
            inc.push((make_op(op_map, base + i * PG, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&inc, 0), 128);

        /* 128 monotone decreasing ops also form a single run. */
        let mut dec = KVec::with_capacity(128, GFP_KERNEL)?;
        for i in 0..128u64 {
            dec.push((make_op(op_map, base + (127 - i) * PG, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&dec, 0), 128);

        /* Overlapping [UNMAP A, MAP A] splits into two 1-op runs. */
        let ov_same = [
            (make_op(op_unmap, base, 2 * PG), None),
            (make_op(op_map, base, 2 * PG), None),
        ];
        assert_eq!(next_disjoint_run(&ov_same, 0), 1);
        assert_eq!(next_disjoint_run(&ov_same, 1), 2);

        /* Partial overlap splits strictly before the colliding op. */
        let ov_part = [
            (make_op(op_map, base, 2 * PG), None),
            (make_op(op_map, base + 4 * PG, 2 * PG), None),
            (make_op(op_map, base + PG, 2 * PG), None),
        ];
        assert_eq!(next_disjoint_run(&ov_part, 0), 2);
        assert_eq!(next_disjoint_run(&ov_part, 2), 3);

        /* Out-of-order disjoint sequence caps at DISJOINT_RUN_UNORDERED_CAP so partitioning stays
         * O(N) while still batching large unordered runs. */
        let n = DISJOINT_RUN_UNORDERED_CAP + 8;
        let mut unord = KVec::with_capacity(n, GFP_KERNEL)?;
        unord.push((make_op(op_map, base + 1000 * PG, PG), None), GFP_KERNEL)?;
        for i in 1..n {
            let va = if i % 2 == 1 {
                base + (i as u64) * 2 * PG
            } else {
                base + (500 - i as u64) * 2 * PG
            };
            unord.push((make_op(op_map, va, PG), None), GFP_KERNEL)?;
        }
        assert_eq!(next_disjoint_run(&unord, 0), DISJOINT_RUN_UNORDERED_CAP);

        Ok(())
    }

    #[test]
    fn test_downgrade_cached_spans_avoids_bounding_box_asid_flush() -> Result {
        let spec = crate::chip::lookup_by_id(0x6041).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let mut pt = PgTable::new_user(core::ptr::null_mut())?;
        let mut maps = Mappings::new();
        maps.reserve(4, GFP_KERNEL)?;

        let cached = VM_RW | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let va0 = 0x10_0000_0000u64;
        /* Separated by 64 MiB (4096 pages > 2048 range-TLBI threshold). */
        let va1 = va0 + 4096 * PG;
        pt.prepare(va0, 4 * PG)?;
        pt.prepare(va1, 4 * PG)?;
        pt.write_user(va0, 4 * PG, cached, |i| 0x4000_0000 + (i as u64) * PG);
        pt.write_user(va1, 4 * PG, cached, |i| 0x5000_0000 + (i as u64) * PG);
        maps.insert(
            va0,
            VmMapping {
                size: 4 * PG,
                bo_offset: 0,
                prot: cached,
                single_page: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );
        maps.insert(
            va1,
            VmMapping {
                size: 4 * PG,
                bo_offset: 0,
                prot: cached,
                single_page: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );

        let mut spans = TlbiSpans::new();
        downgrade_cached_range_spans(&mut pt, &mut maps, va0, 4 * PG, &mut spans);
        downgrade_cached_range_spans(&mut pt, &mut maps, va1, 4 * PG, &mut spans);
        assert!(!spans.overflowed());
        assert_eq!(
            spans.as_slice(),
            &[(va0, va0 + 4 * PG), (va1, va1 + 4 * PG)]
        );

        /* Dispatching the two disjoint spans issues 2 range TLBIs under 1 barrier pair and
         * ZERO ASID flushes (a 64 MiB bounding box would have flushed the full ASID). */
        let (c0, a0, b0) = (
            uat.tlbi_count.load(Ordering::Relaxed),
            uat.tlbi_asid_count.load(Ordering::Relaxed),
            uat.tlbi_barrier_count.load(Ordering::Relaxed),
        );
        uat.tlbi_ranges(2, spans.as_slice());
        assert_eq!(uat.tlbi_count.load(Ordering::Relaxed) - c0, 2);
        assert_eq!(uat.tlbi_asid_count.load(Ordering::Relaxed) - a0, 0);
        assert_eq!(uat.tlbi_barrier_count.load(Ordering::Relaxed) - b0, 1);

        let _ = pt.unmap_range(va0, 4 * PG);
        let _ = pt.unmap_range(va1, 4 * PG);
        PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        Ok(())
    }

    #[test]
    fn test_bind_breaks_disjoint_run_and_cross_run_overlap() -> Result {
        let mut pt = PgTable::new_user(core::ptr::null_mut())?;
        let base = 0x10_0000_0000u64;

        /* 1. 16 contiguous overwrites in one disjoint run collapse into 1 BBM span. */
        pt.prepare(base, 16 * PG)?;
        pt.write_user(base, 16 * PG, VM_RW, |i| 0x4000_0000 + (i as u64) * PG);
        let mut brk = BindBreaks::default();
        let mut make = TlbiSpans::new();
        let mut flush = false;
        for i in 0..16u64 {
            brk.break_op(&mut pt, base + i * PG, PG, false, &mut make, &mut flush);
        }
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(base, base + 16 * PG)]);
        assert!(!brk.has_pending());

        /* 2. Disjoint UNMAP A + MAP B keeps A pending and flushes only B in make_breaks. */
        pt.write_user(base, 4 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        let va_a = base;
        let va_b = base + 2 * PG;
        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, va_a, PG, true, &mut make, &mut flush);
        brk.break_op(&mut pt, va_b, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(va_b, va_b + PG)]);
        assert!(brk.has_pending());

        /* 3. Subsequent run MAP A sees clear_range == 0 (already cleared by Run 1), but
         * pending_unmaps.overlaps(va_a) folds A into make_breaks and clears pending_unmaps. */
        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, va_a, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert_eq!(make.as_slice(), &[(va_a, va_a + PG)]);
        assert!(!brk.has_pending());

        /* 4. Overflowed pending_unmaps (> MAX_COALESCED_TLBI_RANGES disjoint UNMAPs) followed by
         * any MAP fails closed into make_breaks.overflowed() and clears pending_unmaps. */
        let unmap_base = base + 64 * PG;
        let span_pages = (MAX_COALESCED_TLBI_RANGES as u64 + 1) * 2;
        pt.prepare(unmap_base, span_pages * PG)?;
        pt.write_user(unmap_base, span_pages * PG, VM_RW, |i| 0x6000_0000 + (i as u64) * PG);
        let mut make = TlbiSpans::new();
        let mut flush = false;
        for i in 0..=(MAX_COALESCED_TLBI_RANGES as u64) {
            brk.break_op(&mut pt, unmap_base + i * 2 * PG, PG, true, &mut make, &mut flush);
        }
        brk.finish_break_run(&mut make, flush);
        assert!(make.is_empty());
        assert!(brk.has_pending());

        let mut make = TlbiSpans::new();
        let mut flush = false;
        brk.break_op(&mut pt, base + 8 * PG, PG, false, &mut make, &mut flush);
        brk.finish_break_run(&mut make, flush);
        assert!(make.overflowed());
        assert!(!brk.has_pending());

        let _ = pt.unmap_range(base, 16 * PG);
        let _ = pt.unmap_range(unmap_base, span_pages * PG);
        PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        Ok(())
    }

    #[test]
    fn test_bind_batch_reclaim_policy() -> Result {
        const SLOT: u64 = 1 << L2_SHIFT;
        const L1_SPAN: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = PgTable::new_user(p)?;
        let base_pages = pt.pt_pages;

        let va_a = L1_SPAN;
        let va_b = L1_SPAN + SLOT;
        let va_c = 2 * L1_SPAN;
        let va_z = 3 * L1_SPAN;
        let va_s = 3 * L1_SPAN + SLOT;

        let zero_pte = encode_user_pte(0x4000_0000, VM_RO);
        let scratch_pte = encode_user_pte(0x4000_4000, VM_RW);

        /* 1. Successful pure-MAP batch (MAP, MAP_SINGLE_PAGE, MAP_ZERO, MAP_SCRATCH): no reclaim. */
        pt.prepare(va_a, 2 * PG)?;
        pt.prepare(va_b, PG)?;
        pt.prepare(va_c, PG)?;
        pt.prepare_const(va_z, PG, CONST_ZERO, zero_pte)?;
        pt.prepare_const(va_s, SLOT, CONST_SCRATCH, scratch_pte)?;
        pt.write_user(va_a, 2 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        pt.write_user(va_b, PG, VM_RW, |_| 0x5001_0000);
        pt.write_user(va_c, PG, VM_RW, |_| 0x5002_0000);
        pt.write_const(va_z, PG, CONST_ZERO);
        pt.write_const(va_s, SLOT, CONST_SCRATCH);

        let map_ops = [
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_a, 2 * PG),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SINGLE_PAGE,
                    va_b,
                    PG,
                ),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_c, PG),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_ZERO,
                    va_z,
                    PG,
                ),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP_SCRATCH,
                    va_s,
                    SLOT,
                ),
                None,
            ),
        ];
        assert!(!reclaim_bind_batch_pt(&mut pt, &map_ops, false));
        assert!(pt.take_freed_pt().is_empty());
        assert_eq!(pt.lookup(va_a) & PTE_ADDR_MASK, 0x5000_0000);
        assert_eq!(pt.lookup(va_b) & PTE_ADDR_MASK, 0x5001_0000);
        assert_eq!(pt.lookup(va_c) & PTE_ADDR_MASK, 0x5002_0000);

        /* 2. Mixed UNMAP + MAP batch: reclaims emptied L3 (va_a) while keeping L2[1] for va_b,
         *    and reclaims both L3 and L2[2] for va_c. */
        assert_eq!(pt.clear_range(va_a, 2 * PG), 2);
        assert_eq!(pt.clear_range(va_b, PG), 1);
        pt.write_user(va_b, PG, VM_RW, |_| 0x6000_0000);
        assert_eq!(pt.clear_range(va_c, PG), 1);

        let mixed_ops = [
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP, va_a, 2 * PG),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_b, PG),
                None,
            ),
            (
                make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP, va_c, PG),
                None,
            ),
        ];
        assert!(reclaim_bind_batch_pt(&mut pt, &mixed_ops, false));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 3);
        assert_eq!(pt.l3_dma_of(va_a), 0);
        assert_ne!(pt.l2_dma(1), 0);
        assert_eq!(pt.lookup(va_b) & PTE_ADDR_MASK, 0x6000_0000);
        assert_eq!(pt.l2_dma(2), 0);
        PgTable::free_pt_pages(p, freed);

        /* Clean up remaining mappings before rollback check. */
        assert_eq!(pt.unmap_range(va_b, PG), 1);
        assert_eq!(pt.unmap_range(va_z, PG), 1);
        assert_eq!(pt.unmap_range(va_s, SLOT), 2048);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        /* Only L1 + the two shared constant L3 tables remain. */
        let clean_pages = pt.pt_pages;
        assert_eq!(clean_pages, base_pages + 2);

        /* 3. Rollback on apply_batch error: prepared tables for MAP-only ops are reclaimed. */
        let va_err = 4 * L1_SPAN;
        pt.prepare(va_err, 2 * PG)?;
        assert_eq!(pt.pt_pages, clean_pages + 2);
        let err_ops = [(
            make_op(uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_MAP, va_err, 2 * PG),
            None,
        )];
        assert!(reclaim_bind_batch_pt(&mut pt, &err_ops, true));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 2);
        assert_eq!(pt.pt_pages, clean_pages);
        assert_eq!(pt.l2_dma(4), 0);
        PgTable::free_pt_pages(p, freed);

        Ok(())
    }

    #[test]
    fn test_ts_vmap_cache() -> Result {
        use super::{TsVmapCache, TsVmapEntry, MAX_TS_VMAPS};

        let mut cache: TsVmapCache<u32> = TsVmapCache::new_preallocated()?;
        let base = 0x10_0000_0000u64;

        /* Normal mapping: exact bounds, interior lookup, and BO size guard. */
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: base,
            va_end: base + 2 * PG,
            bo_offset: PG,
            bo_size: 2 * PAGE_SIZE,
            single_page: false,
            bo_key: 100,
            vmap: 1,
        });
        assert_eq!(chosen, 1);
        assert_eq!(ev, None);
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));
        assert_eq!(cache.lookup(base + PG - 8), Some((1, 2 * PAGE_SIZE - 8)));
        /* Exceeds bo_size (bo_offset + PG = 2 * PAGE_SIZE). */
        assert_eq!(cache.lookup(base + PG), None);
        /* Exceeds va_end. */
        assert_eq!(cache.lookup(base + 2 * PG - 4), None);

        /* Single-page mapping: wraps within 16 KiB page and rejects straddling a page boundary. */
        let sp_va = base + 16 * PG;
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: sp_va,
            va_end: sp_va + 4 * PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: true,
            bo_key: 101,
            vmap: 2,
        });
        assert_eq!(chosen, 2);
        assert_eq!(ev, None);
        assert_eq!(cache.lookup(sp_va + 2 * PG + 16), Some((2, 16)));
        assert_eq!(cache.lookup(sp_va + PG - 8), Some((2, PAGE_SIZE - 8)));
        assert_eq!(cache.lookup(sp_va + PG - 4), None);

        /* Duplicate insert returns existing entry and yields duplicate as evicted. */
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: sp_va,
            va_end: sp_va + 4 * PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: true,
            bo_key: 101,
            vmap: 99,
        });
        assert_eq!(chosen, 2);
        assert_eq!(ev, Some(99));

        /* Fill to MAX_TS_VMAPS and verify LRU eviction preserves a recently hit entry. */
        for i in 2..MAX_TS_VMAPS {
            let va = base + ((i as u64 + 1) * 32) * PG;
            let (_, ev) = cache.insert(TsVmapEntry {
                va_start: va,
                va_end: va + PG,
                bo_offset: 0,
                bo_size: PAGE_SIZE,
                single_page: false,
                bo_key: 100 + i,
                vmap: (i + 1) as u32,
            });
            assert_eq!(ev, None);
        }
        /* Touch entry 1 (originally oldest) so entry 2 becomes LRU. */
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));
        let overflow_va = base + 0x1000 * PG;
        let (chosen, ev) = cache.insert(TsVmapEntry {
            va_start: overflow_va,
            va_end: overflow_va + PG,
            bo_offset: 0,
            bo_size: PAGE_SIZE,
            single_page: false,
            bo_key: 200,
            vmap: 200,
        });
        assert_eq!(chosen, 200);
        assert_eq!(ev, Some(2));
        assert_eq!(cache.lookup(sp_va), None);
        assert_eq!(cache.lookup(base), Some((1, PAGE_SIZE)));

        /* VA-overlap eviction leaves disjoint entries intact and moves evicted into `out`. */
        let mut out = [None; MAX_TS_VMAPS];
        let evicted_n = cache.evict_matching(
            |e| (base + PG) < e.va_end && (base + 2 * PG) > e.va_start,
            &mut out,
        );
        assert_eq!(evicted_n, 1);
        assert_eq!(out[0], Some(1));
        assert_eq!(cache.lookup(base), None);
        assert_eq!(cache.lookup(overflow_va), Some((200, 0)));

        /* clear_into drains remaining entries without losing any. */
        let mut drained = [None; MAX_TS_VMAPS];
        let rem = cache.clear_into(&mut drained);
        assert_eq!(rem, MAX_TS_VMAPS - 1);
        assert_eq!(cache.lookup(overflow_va), None);

        Ok(())
    }

    #[test]
    fn test_pt_prealloc_and_noalloc_reclaim() -> Result {
        use super::reclaim_bind_batch_pt_noalloc;
        use crate::uat::{PtAllocNeed, PtPrealloc, PTE_GPU_SHARED_RW};

        const SLOT: u64 = 1 << L2_SHIFT;
        const L1_SPAN: u64 = 1 << L1_SHIFT;
        let p = core::ptr::null_mut();

        let mut pt = PgTable::new_user(p)?;
        let base_pages = pt.pt_pages;
        let mut pre = PtPrealloc::new(p, true, true);

        let va_map = L1_SPAN;
        let va_zero = 2 * L1_SPAN;
        let zero_pte = encode_user_pte(0x4000_0000, VM_RO);

        /* 1. Preallocate for MAP + whole-slot MAP_ZERO + partial UNMAP splitting MAP_ZERO. */
        let mut need = PtAllocNeed::default();
        let mut seen_l1 = 0u64;
        let mut seen_const = [false; 2];
        pt.inspect_prepare(va_map, 2 * PG, true, &mut seen_l1, &mut need)?;
        pt.inspect_prepare_const(
            va_zero,
            SLOT,
            CONST_ZERO,
            zero_pte,
            &mut seen_l1,
            &mut seen_const,
            &mut need,
        )?;
        pt.inspect_prepare_clear(va_zero, PG, true, &mut seen_l1, &mut need)?;
        need.freed_pt = need.freed_pt.saturating_add(need.pages);
        pre.reserve(need)?;

        pt.attach_freed_pt_buf(&mut pre.freed_pt);
        pt.prepare_from(va_map, 2 * PG, &mut pre)?;
        pt.prepare_const_from(va_zero, SLOT, CONST_ZERO, zero_pte, &mut pre)?;
        pt.prepare_clear_from(va_zero, PG, true, &mut pre)?;
        pt.write_user(va_map, 2 * PG, VM_RW, |i| 0x5000_0000 + (i as u64) * PG);
        pt.write_const(va_zero, SLOT, CONST_ZERO);
        assert_eq!(pt.clear_range(va_zero, PG), 1);
        assert_eq!(pt.lookup(va_zero), 0);
        assert_eq!(pt.lookup(va_zero + PG) & PTE_ADDR_MASK, 0x4000_0000);
        assert_eq!(pt.lookup(va_map) & PTE_ADDR_MASK, 0x5000_0000);

        /* 2. Full UNMAP of both ranges using zero-alloc reclaim into pre-reserved freed_pt. */
        let mut unmap_need = PtAllocNeed::default();
        pt.inspect_reclaim(va_map, 2 * PG, &mut unmap_need);
        pt.inspect_reclaim(va_zero, SLOT, &mut unmap_need);
        pre.reserve(unmap_need)?;
        pt.attach_freed_pt_buf(&mut pre.freed_pt);

        assert_eq!(pt.clear_range(va_map, 2 * PG), 2);
        assert_eq!(pt.clear_range(va_zero + PG, SLOT - PG), 2047);
        let unmap_ops = [
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                    va_map,
                    2 * PG,
                ),
                None,
            ),
            (
                make_op(
                    uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                    va_zero,
                    SLOT,
                ),
                None,
            ),
        ];
        assert!(reclaim_bind_batch_pt_noalloc(&mut pt, &unmap_ops, false));
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 4);
        assert_eq!(pt.l2_dma(1), 0);
        assert_eq!(pt.l2_dma(2), 0);
        /* Only L1 + the constant ZERO L3 table remain. */
        assert_eq!(pt.pt_pages, base_pages + 1);
        PgTable::free_pt_pages(p, freed);

        /* 3. map_fw_pages_from + absorb_prealloc_spare. */
        let fw_va = 3 * L1_SPAN;
        let fw_pages = [0x6000_0000u64, 0x6000_4000u64];
        let mut fw_need = PtAllocNeed::default();
        let mut fw_l1 = 0u64;
        pt.inspect_prepare(fw_va, 2 * PG, true, &mut fw_l1, &mut fw_need)?;
        fw_need.pages += 1; /* Extra clean page to verify spare absorption. */
        pre.reserve(fw_need)?;
        pt.map_fw_pages_from(fw_va, &fw_pages, PTE_GPU_SHARED_RW, &mut pre)?;
        pt.absorb_prealloc_spare(&mut pre);
        assert!(pt.spare_pages() >= 1);
        assert_eq!(pt.lookup(fw_va) & PTE_ADDR_MASK, 0x6000_0000);
        assert_eq!(pt.lookup(fw_va + PG) & PTE_ADDR_MASK, 0x6000_4000);
        assert_eq!(pt.unmap_range(fw_va, 2 * PG), 2);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        let _ = pt.drain_spare();
        drop(pre);

        Ok(())
    }

    #[test]
    fn test_mappings_displace_fast_and_overflow() -> Result {
        use super::{Mappings, VmMapping};
        use core::cell::Cell;

        let p = core::ptr::null_mut();
        let mut pt = PgTable::new_user(p)?;
        let mut mappings = Mappings::with_spare_capacity(16, GFP_KERNEL)?;
        let scratch = 0x7000_0000u64;
        let vm_cached = VM_RW | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;
        let base = 1u64 << L1_SHIFT;

        /* Insert 10 cached mappings (keyed by bo_offset == 0x4000 for selected, 0 for other)
         * plus 2 fast-path mappings (bo_offset == 0x8000). */
        mappings.reserve(13, GFP_KERNEL)?;
        for i in 0..10u64 {
            let va = base + i * 2 * PG;
            pt.prepare(va, PG)?;
            pt.write_user(va, PG, vm_cached, |_| 0x5000_0000 + i * PG);
            mappings.insert(
                va,
                VmMapping {
                    size: PG,
                    bo_offset: 0x4000,
                    prot: vm_cached,
                    single_page: false,
                    evicted: false,
                    kunit_bo_key: 0,
                    _bo: None,
                },
            );
        }
        for i in 0..2u64 {
            let va = base + (20 + i * 2) * PG;
            pt.prepare(va, PG)?;
            pt.write_user(va, PG, VM_RW, |_| 0x5100_0000 + i * PG);
            mappings.insert(
                va,
                VmMapping {
                    size: PG,
                    bo_offset: 0x8000,
                    prot: VM_RW,
                    single_page: false,
                    evicted: false,
                    kunit_bo_key: 0,
                    _bo: None,
                },
            );
        }
        let untouched_va = base + 40 * PG;
        pt.prepare(untouched_va, PG)?;
        pt.write_user(untouched_va, PG, VM_RW, |_| 0x5200_0000);
        mappings.insert(
            untouched_va,
            VmMapping {
                size: PG,
                bo_offset: 0,
                prot: VM_RW,
                single_page: false,
                evicted: false,
                kunit_bo_key: 0,
                _bo: None,
            },
        );

        /* Fast path (<= 8 uncached aliases): 2 flushes (clear + write scratch), marks evicted. */
        let flushes = Cell::new(0usize);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x8000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 2);
        for i in 0..2u64 {
            let va = base + (20 + i * 2) * PG;
            assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, scratch);
            assert!(mappings.find(va).is_some_and(|(_, m)| m.evicted));
        }

        /* Re-running displace on already-evicted aliases is a no-op (0 flushes). */
        flushes.set(0);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x8000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 0);

        /* Overflow path (> 8 cached aliases): 3 flushes (downgrade + clear + scratch). */
        flushes.set(0);
        mappings.displace(
            &mut pt,
            scratch,
            |m| m.bo_offset == 0x4000,
            || flushes.set(flushes.get() + 1),
        );
        assert_eq!(flushes.get(), 3);
        for i in 0..10u64 {
            let va = base + i * 2 * PG;
            assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, scratch);
            assert!(mappings.find(va).is_some_and(|(_, m)| m.evicted && m.prot == vm_cached));
        }
        /* Unselected mapping stays intact. */
        assert_eq!(pt.lookup(untouched_va) & PTE_ADDR_MASK, 0x5200_0000);
        assert!(mappings.find(untouched_va).is_some_and(|(_, m)| !m.evicted));

        let _ = pt.unmap_range(base, 64 * PG);
        PgTable::free_pt_pages(p, pt.take_freed_pt());
        Ok(())
    }
}

#[kernel::macros::kunit_tests(aurora_vm_scs_map)]
mod scs_map_tests {
    use super::{
        classic_scs_pool_gva, classic_scs_pte, classic_scs_ranges, classic_scs_render_ranges,
        unmap_ranges, Vm, CLASSIC_SCS_RENDER_POOL_GVA,
    };
    use crate::chip::PAGE_SIZE;
    use crate::uat::{PgTable, Uat, PTE_GPU_CACHED_RW, PTE_GPU_SHARED_RW};
    use core::sync::atomic::Ordering;
    use kernel::prelude::*;

    const PG: u64 = PAGE_SIZE as u64;
    const SEEDS: u32 = 95 * 512;

    /// Pages mapped at the start of range `i`: a few of the pool, one of everything else.
    const fn page_count(i: usize) -> usize {
        if i == 0 {
            4
        } else {
            1
        }
    }

    fn phys(i: usize, page: usize) -> u64 {
        0x4000_0000 + (i * page_count(0) + page) as u64 * PG
    }

    fn map(pt: &mut PgTable, ranges: &[(u64, u64)], pte: fn(usize) -> u64) -> Result {
        let backing: [[u64; page_count(0)]; 6] =
            core::array::from_fn(|i| core::array::from_fn(|page| phys(i, page)));
        let pages: [&[u64]; 6] = core::array::from_fn(|i| &backing[i][..page_count(i)]);
        Vm::map_ranges(pt, ranges, &pages[..ranges.len()], pte)
    }

    /// Whether every page `map` mapped has the attributes `pte` of its range.
    fn mapped_as(pt: &PgTable, ranges: &[(u64, u64)], pte: fn(usize) -> u64) -> bool {
        ranges.iter().enumerate().all(|(i, &(va, _))| {
            (0..page_count(i))
                .all(|page| pt.lookup(va + page as u64 * PG) == phys(i, page) | pte(i))
        })
    }

    #[test]
    fn test_scs_pool_cached_records_shared() -> Result {
        let compute = classic_scs_ranges(1, SEEDS);
        let render = classic_scs_render_ranges(SEEDS);
        assert_eq!(compute[0].0, classic_scs_pool_gva(1));
        assert_eq!(render[0].0, CLASSIC_SCS_RENDER_POOL_GVA);
        for ranges in [&compute[..], &render[..]] {
            let mut pt = PgTable::new(core::ptr::null_mut())?;
            map(&mut pt, ranges, classic_scs_pte)?;
            assert!(mapped_as(&pt, ranges, |i| {
                [
                    PTE_GPU_CACHED_RW, /* pool */
                    PTE_GPU_SHARED_RW, /* free list */
                    PTE_GPU_SHARED_RW, /* page list */
                    PTE_GPU_SHARED_RW, /* preemption buffer, or a render's auxiliary page */
                    PTE_GPU_SHARED_RW, /* context store */
                    PTE_GPU_SHARED_RW, /* auxiliary page */
                ][i]
            }));
            for &(va, size) in ranges {
                let _ = pt.unmap_range(va, size);
            }
            PgTable::free_pt_pages(core::ptr::null_mut(), pt.take_freed_pt());
        }
        Ok(())
    }

    #[test]
    fn test_scs_teardown_downgrades_first() -> Result {
        let spec = crate::chip::lookup_by_id(0x8132).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), spec)?;
        let tlbis = || uat.tlbi_count.load(Ordering::Relaxed);
        for ranges in [
            &classic_scs_ranges(0, SEEDS)[..],
            &classic_scs_render_ranges(SEEDS)[..],
        ] {
            let mut pt = PgTable::new(core::ptr::null_mut())?;
            map(&mut pt, ranges, classic_scs_pte)?;
            let before = tlbis();
            let mut steps = 0u64;
            let freed = unmap_ranges(&uat, ranges, |step| {
                /* One TLBI separates the steps. The second starts with every leaf still mapped
                 * and none cached. */
                assert_eq!(tlbis() - before, steps);
                if steps == 1 {
                    assert!(mapped_as(&pt, ranges, |_| PTE_GPU_SHARED_RW));
                }
                step(&mut pt);
                steps += 1;
                2
            });
            assert_eq!(steps, 2);
            assert_eq!(tlbis() - before, 2);
            for &(va, _) in ranges {
                assert_eq!(pt.lookup(va), 0);
            }
            PgTable::free_pt_pages(core::ptr::null_mut(), freed);

            /* Uncached leaves need only the second TLBI, and a VM without an ASID neither. */
            for (asid, expected) in [(2u32, 1u64), (0, 0)] {
                map(&mut pt, ranges, |_| PTE_GPU_SHARED_RW)?;
                let before = tlbis();
                let freed = unmap_ranges(&uat, ranges, |step| {
                    step(&mut pt);
                    asid
                });
                assert_eq!(tlbis() - before, expected);
                PgTable::free_pt_pages(core::ptr::null_mut(), freed);
            }
        }
        Ok(())
    }
}

#[kernel::macros::kunit_tests(aurora_vm_drop)]
mod vm_drop_tests {
    use super::{
        complete_vm_drop, count_queue_out, AsidBinding, ParkVerdict, Parkable, ParkedVms,
    };
    use crate::file::{FileQuota, QuotaClaim, QuotaKind};
    use crate::uat::{PgTable, Uat, PTE_GPU_SHARED_RW};
    use core::mem::ManuallyDrop;
    use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
    use kernel::prelude::*;
    use kernel::sync::{new_mutex, Arc, Mutex};

    struct DropOrder<'a> {
        step: &'a AtomicU32,
        dropped_at: &'a AtomicU32,
    }

    impl Drop for DropOrder<'_> {
        fn drop(&mut self) {
            let s = self.step.fetch_add(1, Ordering::AcqRel) + 1;
            self.dropped_at.store(s, Ordering::Release);
        }
    }

    #[test]
    fn test_tier3_quarantined_vm_drop_preserves_asid_and_internal_pools() -> Result {
        let spec = crate::chip::lookup_by_id(0x6022).ok_or(ENODEV)?;
        assert!(spec.is_tier3());
        /* `Uat::new(null, tier3)` rejects missing DT `shared-l2`; use a synthetic TTB1-sharing
         * UAT controller while keeping Tier 3's 39-bit page table geometry and `is_tier3()`. */
        let uat_spec = crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?;
        let uat = Uat::new(core::ptr::null_mut(), uat_spec)?;
        uat.note_vm_created();

        let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
            core::ptr::null_mut(),
            spec.uat_l1_entries(),
        )?);
        let internal_va = crate::v27_2_rt::TIER3_COMP_PREEMPT_LOWER_BASE;
        let internal_pa = 0x4000_0000u64;
        pt.map_fw_pages(internal_va, &[internal_pa], PTE_GPU_SHARED_RW)?;

        let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
        assert!(uat.asid_is_live(asid));

        let step = AtomicU32::new(0);
        let internal_dropped_at = AtomicU32::new(0);
        let pt_destroyed_at = AtomicU32::new(0);
        let evicted = AtomicU32::new(0);

        let kept = complete_vm_drop(
            &uat,
            1,
            spec.is_tier3(),
            true,
            false,
            asid,
            0,
            DropOrder {
                step: &step,
                dropped_at: &internal_dropped_at,
            },
            Uat::free_asid,
            || {
                evicted.fetch_add(1, Ordering::AcqRel);
            },
            || {
                let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                pt_destroyed_at.store(s, Ordering::Release);
            },
        );

        assert!(kept);
        assert!(uat.address_space_leaked());
        assert_eq!(uat.live_vms(), 0);
        assert!(uat.asid_is_live(asid));
        assert_eq!(evicted.load(Ordering::Acquire), 1);
        assert_eq!(internal_dropped_at.load(Ordering::Acquire), 0);
        assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 0);
        assert_eq!(pt.lookup(internal_va), internal_pa | PTE_GPU_SHARED_RW);

        /* A subsequent allocation must not recycle the quarantined ASID. */
        let (other_asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 2)?;
        assert_ne!(other_asid, asid);

        /* Clean up test allocations so KUnit does not leak test pages. */
        assert!(uat.free_asid(other_asid, 0));
        assert!(uat.free_asid(asid, 0));
        // SAFETY: `pt` was kept alive by `complete_vm_drop` and both test ASIDs are now detached.
        unsafe { ManuallyDrop::drop(&mut pt) };
        Ok(())
    }

    #[test]
    fn test_vm_drop_retains_internal_pools_on_undrained_render_or_asid_fail() -> Result {
        let spec = crate::chip::lookup_by_id(0x8132).ok_or(ENODEV)?;
        assert!(!spec.is_tier3());

        for undrained_classic_render in [true, false] {
            let uat = Uat::new(core::ptr::null_mut(), spec)?;
            uat.note_vm_created();
            let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
                core::ptr::null_mut(),
                spec.uat_l1_entries(),
            )?);
            let internal_va = 0x70_d000_0000u64;
            let internal_pa = 0x4100_0000u64;
            pt.map_fw_pages(internal_va, &[internal_pa], PTE_GPU_SHARED_RW)?;

            let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
            let step = AtomicU32::new(0);
            let internal_dropped_at = AtomicU32::new(0);
            let pt_destroyed_at = AtomicU32::new(0);
            let free_asid_called = AtomicU32::new(0);
            let evicted = AtomicU32::new(0);

            let kept = complete_vm_drop(
                &uat,
                2,
                spec.is_tier3(),
                false,
                undrained_classic_render,
                asid,
                0,
                DropOrder {
                    step: &step,
                    dropped_at: &internal_dropped_at,
                },
                |_, _, _| {
                    free_asid_called.fetch_add(1, Ordering::AcqRel);
                    false
                },
                || {
                    evicted.fetch_add(1, Ordering::AcqRel);
                },
                || {
                    let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                    pt_destroyed_at.store(s, Ordering::Release);
                },
            );

            assert!(kept);
            assert!(uat.address_space_leaked());
            assert!(uat.asid_is_live(asid));
            assert_eq!(
                free_asid_called.load(Ordering::Acquire),
                u32::from(!undrained_classic_render)
            );
            assert_eq!(evicted.load(Ordering::Acquire), 1);
            assert_eq!(internal_dropped_at.load(Ordering::Acquire), 0);
            assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 0);
            assert_eq!(pt.lookup(internal_va), internal_pa | PTE_GPU_SHARED_RW);

            assert!(uat.free_asid(asid, 0));
            // SAFETY: `pt` was kept alive by `complete_vm_drop` and `asid` is now detached.
            unsafe { ManuallyDrop::drop(&mut pt) };
        }
        Ok(())
    }

    #[test]
    fn test_vm_drop_releases_drained_classic_quarantined_and_clean_tier3() -> Result {
        for (chip_id, quarantined) in [(0x8132u32, true), (0x6002u32, false)] {
            let spec = crate::chip::lookup_by_id(chip_id).ok_or(ENODEV)?;
            let uat_spec = if spec.is_tier3() {
                crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?
            } else {
                spec
            };
            let uat = Uat::new(core::ptr::null_mut(), uat_spec)?;
            uat.note_vm_created();
            let mut pt = ManuallyDrop::new(PgTable::new_user_with_l1(
                core::ptr::null_mut(),
                spec.uat_l1_entries(),
            )?);
            let (asid, _, _) = uat.alloc_asid(pt.l1_dma, 0, 0, 1)?;
            assert!(uat.asid_is_live(asid));

            let step = AtomicU32::new(0);
            let internal_dropped_at = AtomicU32::new(0);
            let pt_destroyed_at = AtomicU32::new(0);
            let evicted = AtomicU32::new(0);

            let kept = complete_vm_drop(
                &uat,
                3,
                spec.is_tier3(),
                quarantined,
                false,
                asid,
                0,
                DropOrder {
                    step: &step,
                    dropped_at: &internal_dropped_at,
                },
                Uat::free_asid,
                || {
                    evicted.fetch_add(1, Ordering::AcqRel);
                },
                || {
                    let s = step.fetch_add(1, Ordering::AcqRel) + 1;
                    pt_destroyed_at.store(s, Ordering::Release);
                    // SAFETY: `free_asid` already detached `asid`.
                    unsafe { ManuallyDrop::drop(&mut pt) };
                },
            );

            assert!(!kept);
            assert!(!uat.address_space_leaked());
            assert_eq!(uat.live_vms(), 0);
            assert!(!uat.asid_is_live(asid));
            assert_eq!(evicted.load(Ordering::Acquire), 0);
            /* Page table must be torn down strictly before internal backing pools drop. */
            assert_eq!(pt_destroyed_at.load(Ordering::Acquire), 1);
            assert_eq!(internal_dropped_at.load(Ordering::Acquire), 2);
        }
        Ok(())
    }

    struct Counted(Arc<AtomicU32>);

    impl Drop for Counted {
        fn drop(&mut self) {
            self.0.fetch_add(1, Ordering::AcqRel);
        }
    }

    /// The parts of a Tier 3 `Vm` that its last queue and its drop release.
    #[pin_data(PinnedDrop)]
    struct TestVm {
        uat: Arc<Uat>,
        quarantined: AtomicBool,
        active_queues: AtomicU32,
        #[pin]
        binding: Mutex<(AsidBinding, Option<QuotaClaim>)>,
        #[pin]
        pools: Mutex<Option<Counted>>,
        tables_freed: Arc<AtomicU32>,
    }

    impl TestVm {
        fn queue_opened(&self) -> Result<u32> {
            let asid = self.binding.lock().0.attach(|| Err(EINVAL))?;
            self.active_queues.fetch_add(1, Ordering::AcqRel);
            Ok(asid)
        }

        fn queue_closed(&self) {
            let pinned = self.quarantined.load(Ordering::Acquire);
            let mut b = self.binding.lock();
            if b.0.detach(pinned, |asid| self.uat.free_asid(asid, 0)).is_some() {
                b.1 = None;
            }
        }
    }

    impl Parkable for TestVm {
        fn set_quarantined(&self, on: bool) {
            self.quarantined.store(on, Ordering::Release);
        }

        fn release_binding(&self) {
            let pinned = self.quarantined.load(Ordering::Acquire);
            let mut b = self.binding.lock();
            if b.0.release(pinned, |asid| self.uat.free_asid(asid, 0)).is_some() {
                b.1 = None;
            }
        }
    }

    #[pinned_drop]
    impl PinnedDrop for TestVm {
        fn drop(self: Pin<&mut Self>) {
            let asid = self.binding.lock().0.asid();
            let pools = self.pools.lock().take();
            complete_vm_drop(
                &self.uat,
                1,
                true,
                self.quarantined.load(Ordering::Acquire),
                false,
                asid,
                0,
                pools,
                Uat::free_asid,
                || {},
                || {
                    self.tables_freed.fetch_add(1, Ordering::AcqRel);
                },
            );
        }
    }

    struct ParkRig {
        uat: Arc<Uat>,
        quota: Arc<FileQuota>,
        pt: PgTable,
        parked: Pin<KBox<ParkedVms<TestVm>>>,
        pools_freed: Arc<AtomicU32>,
        tables_freed: Arc<AtomicU32>,
    }

    impl ParkRig {
        fn new() -> Result<Self> {
            let spec = crate::chip::lookup_by_id(0x6050).ok_or(ENODEV)?;
            Ok(Self {
                uat: Uat::new(core::ptr::null_mut(), spec)?,
                quota: FileQuota::new(spec)?,
                pt: PgTable::new_user_with_l1(core::ptr::null_mut(), spec.uat_l1_entries())?,
                parked: KBox::pin_init(
                    ParkedVms::new(KVec::with_capacity(crate::chip::MAX_ASIDS, GFP_KERNEL)?),
                    GFP_KERNEL,
                )?,
                pools_freed: Arc::new(AtomicU32::new(0), GFP_KERNEL)?,
                tables_freed: Arc::new(AtomicU32::new(0), GFP_KERNEL)?,
            })
        }

        /// A VM with one queue. Returns its ASID too.
        fn vm(&self) -> Result<(Arc<TestVm>, u32)> {
            let mut binding = AsidBinding::new();
            let claim = self.quota.claim(QuotaKind::Vm)?;
            let asid = binding.attach(|| Ok(self.uat.alloc_asid(self.pt.l1_dma, 0, 0, 1)?.0))?;
            self.uat.note_vm_created();
            let vm = Arc::pin_init(
                pin_init!(TestVm {
                    uat: self.uat.clone(),
                    quarantined: AtomicBool::new(false),
                    active_queues: AtomicU32::new(1),
                    binding <- new_mutex!((binding, Some(claim))),
                    pools <- new_mutex!(Some(Counted(self.pools_freed.clone()))),
                    tables_freed: self.tables_freed.clone(),
                }),
                GFP_KERNEL,
            )?;
            Ok((vm, asid))
        }

        fn claims(&self) -> u32 {
            self.quota.held(QuotaKind::Vm)
        }

        fn freed(&self) -> (u32, u32) {
            (
                self.pools_freed.load(Ordering::Acquire),
                self.tables_freed.load(Ordering::Acquire),
            )
        }
    }

    fn healthy(idle: bool) -> impl Fn(&TestVm) -> ParkVerdict {
        move |vm| {
            let quarantined = vm.quarantined.load(Ordering::Acquire);
            ParkVerdict::new(false, idle, quarantined, true, false)
        }
    }

    #[test]
    fn test_park_verdict() {
        use ParkVerdict::{Abandon, Keep, Release};
        for (halted, idle, quarantined, healthy, shutting_down, want) in [
            /* An expired wait does not matter once firmware is done. */
            (false, true, false, true, false, Release),
            (false, true, true, true, false, Release),
            (false, false, false, true, false, Keep),
            (false, false, true, true, false, Keep),
            /* A failed firmware clears its slots, which looks idle. */
            (false, true, true, false, false, Abandon),
            (false, false, false, false, false, Abandon),
            (false, true, false, false, false, Release),
            /* The driver's shutdown frees what is parked once firmware has stopped. */
            (false, true, true, false, true, Keep),
            (false, false, false, false, true, Keep),
            (true, false, true, false, true, Release),
        ] {
            assert_eq!(
                ParkVerdict::new(halted, idle, quarantined, healthy, shutting_down),
                want
            );
        }
    }

    #[test]
    fn test_tier3_quarantined_then_drained_frees_everything() -> Result {
        let rig = ParkRig::new()?;
        /* More rounds than there are user ASIDs. */
        for round in 1..=80 {
            let (vm, asid) = rig.vm()?;
            /* The queue's own wait expired, but the drain after it did not. */
            vm.set_quarantined(true);
            assert!(!rig.parked.settle(&vm, healthy(true)));
            vm.queue_closed();
            assert!(rig.parked.is_empty());
            assert!(!rig.uat.asid_is_live(asid));
            assert_eq!(rig.claims(), 0);
            drop(vm);
            assert_eq!(rig.freed(), (round, round));
        }
        assert_eq!(rig.uat.live_vms(), 0);
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_busy_vm_parks_until_drained() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        let (other, other_asid) = rig.vm()?;
        for v in [&vm, &other] {
            assert!(rig.parked.settle(v, healthy(false)));
            v.queue_closed();
        }
        drop(other);

        /* Both keep everything, their quota claims too, however often the worker looks. */
        rig.parked.reclaim(healthy(false));
        rig.parked.reclaim(healthy(false));
        assert!(!rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid) && rig.uat.asid_is_live(other_asid));
        assert_eq!(rig.claims(), 2);
        assert_eq!(rig.freed(), (0, 0));

        /* A second queue on a parked VM keeps the ASID it finds, and does not park it twice. */
        let again = vm.queue_opened()?;
        assert_eq!(again, asid);
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();

        /* The VM userspace still has loses its ASID and claim, the other one goes for good. */
        rig.parked.reclaim(healthy(true));
        assert!(rig.parked.is_empty());
        assert!(!rig.uat.asid_is_live(asid) && !rig.uat.asid_is_live(other_asid));
        assert_eq!(rig.claims(), 0);
        assert_eq!(rig.freed(), (1, 1));
        drop(vm);
        assert_eq!(rig.freed(), (2, 2));
        assert_eq!(rig.uat.live_vms(), 0);
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_reclaim_spares_vm_with_new_queue() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();
        vm.queue_opened()?;
        rig.parked.reclaim(healthy(true));
        assert!(rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid));
        assert_eq!(rig.claims(), 1);

        /* The last queue then finds it idle. */
        assert!(!rig.parked.settle(&vm, healthy(true)));
        vm.queue_closed();
        assert!(!rig.uat.asid_is_live(asid));
        assert_eq!(rig.claims(), 0);
        Ok(())
    }

    /* A queue whose create fails can outlive the VM's other queues, and is then the last one. */
    #[test]
    fn test_tier3_failed_create_settles_vm() -> Result {
        let rig = ParkRig::new()?;
        for (timed_out, idle) in [(true, true), (true, false), (false, false)] {
            let (vm, asid) = rig.vm()?;
            vm.queue_opened()?;
            let mut settled = 0;
            let mut close = |timed_out: bool| {
                count_queue_out(&vm.active_queues, &vm.quarantined, timed_out, || {
                    settled += 1;
                    rig.parked.settle(&vm, healthy(idle));
                });
                vm.queue_closed();
                settled
            };
            assert_eq!(close(timed_out), 0);
            assert_eq!(close(false), 1);
            drop(vm);
            assert_eq!(rig.parked.is_empty(), idle);
            assert_eq!(rig.uat.asid_is_live(asid), !idle);
            assert_eq!(rig.claims(), u32::from(!idle));
            rig.parked.reclaim(healthy(true));
            assert!(!rig.uat.asid_is_live(asid));
            assert_eq!(rig.claims(), 0);
        }
        assert_eq!(rig.freed(), (3, 3));
        assert!(!rig.uat.address_space_leaked());
        Ok(())
    }

    #[test]
    fn test_tier3_failed_firmware_abandons_parked_vm() -> Result {
        let rig = ParkRig::new()?;
        let (vm, asid) = rig.vm()?;
        assert!(rig.parked.settle(&vm, healthy(false)));
        vm.queue_closed();
        drop(vm);
        rig.parked.reclaim(|vm| {
            let quarantined = vm.quarantined.load(Ordering::Acquire);
            ParkVerdict::new(false, true, quarantined, false, false)
        });
        assert!(rig.parked.is_empty());
        assert!(rig.uat.asid_is_live(asid));
        assert!(rig.uat.address_space_leaked());
        assert_eq!(rig.freed(), (0, 0));
        /* Nothing frees the ASID of an abandoned VM: detach it before `rig` frees its tables. */
        assert!(rig.uat.free_asid(asid, 0));
        Ok(())
    }
}
