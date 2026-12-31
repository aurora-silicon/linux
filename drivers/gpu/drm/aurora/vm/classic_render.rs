// SPDX-License-Identifier: GPL-2.0-only

//! Classic render pools, PB heap growth, pass slots, pair leasing, and scrubbing.

use super::*;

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

pub(super) const PB_HEAP_GVA: u64 = 0x70_c000_0000;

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

#[inline]
pub(crate) const fn classic_pb_ext_index(blocks: u32) -> Option<usize> {
    match blocks {
        PB_HEAP_TIER1_BLOCKS => Some(0),
        PB_HEAP_MAX_BLOCKS => Some(1),
        _ => None,
    }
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

/// Leaf attributes for a Classic render pass slot's Tile Pointer Cache (`tpc`, 2 MiB/slot).
/// When `tpc_fw == 0` (generation 15 ABI), only the client UAT maps `tpc`, so TA writes and FS
/// reads can hit L2 + SLC (matching `drm/asahi` `g15/slots.rs`, `Client::cached`); recovery scrubs
/// downgrade + TLBI before CPU zeroing and remap afterward. When `tpc_fw != 0` (generation 16
/// ABI), firmware aliases `tpc` uncached in the kernel UAT, so it stays `PTE_GPU_SHARED_RW`.
pub(crate) const fn classic_tpc_pte(tpc_fw: u64) -> u64 {
    if tpc_fw == 0 {
        PTE_GPU_CACHED_RW
    } else {
        PTE_GPU_SHARED_RW
    }
}

pub(super) const R_POOL_GVA: u64 = 0x70_1000_0000;

pub(super) const R_STATE_GVA: u64 = 0x70_1200_0000;

pub(super) const R_LIST_GVA: u64 = 0x70_1202_0000;

pub(super) const R_AUX_GVA: u64 = 0x70_1203_0000;

pub(super) const R_PB_PAGES_GVA: u64 = 0x70_1204_0000;

pub(super) const R_PASS_BASE_GVA: u64 = 0x70_2000_0000;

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

const R_PASS_TPC_OFF: u64 = 0x8_0000;

const R_PASS_TILEMAP_OFF: u64 = R_PASS_TPC_OFF + CLASSIC_TPC_BYTES as u64;

const R_PASS_SPAN_BYTES: u64 = R_PASS_TILEMAP_OFF + CLASSIC_TILEMAP_BYTES as u64;

const _: () = {
    assert!(CLASSIC_TILEMAP_BYTES % PAGE_SIZE == 0);
    assert!(R_PASS_SPAN_BYTES <= R_PASS_STRIDE_GVA);
};

const CLASSIC_RENDER_PASS_RANGES: [(u64, u64); CLASSIC_RENDER_SLOTS] = {
    let mut r = [(0u64, 0u64); CLASSIC_RENDER_SLOTS];
    let mut s = 0;
    while s < CLASSIC_RENDER_SLOTS {
        r[s] = (R_PASS_BASE_GVA + (s as u64) * R_PASS_STRIDE_GVA, R_PASS_SPAN_BYTES);
        s += 1;
    }
    r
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
        r[6 + s] = CLASSIC_RENDER_PASS_RANGES[s];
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
    pb_mgr_ext: [Option<FwObj>; 2],
    pb_blocks_ext: [Option<FwObj>; 2],
}

impl ClassicRenderManagers {
    #[inline(never)]
    pub(super) fn new(fw: &Firmware) -> Result<KBox<Self>> {
        let pb_blocks_fw = fw.alloc_fw_obj_wb_fw_cached_device_nosync(0x8000)?;
        // SAFETY: `pb_blocks_fw` is an exclusively owned 0x8000-byte DMA object,
        // not yet visible to firmware; seed it once so it is never mutated after exposure.
        unsafe {
            let bb = core::slice::from_raw_parts_mut(pb_blocks_fw.cpu, 0x8000);
            Vm::encode_classic_pb_block_list_range(bb, 0, PB_HEAP_BLOCKS);
        }
        pb_blocks_fw.clean_all();
        KBox::try_init(
            try_init!(Self {
                uma_aux_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, true)?,
                /* Keep uma_desc_fw and pb_mgr_fw uncached: VM handover reseeds them from CPU. */
                uma_desc_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                uma_submitted_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_pages_fw: fw.alloc_fw_obj_wc_nosync(0x8000, true)?,
                pb_blocks_fw,
                pb_ring_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_counter_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_mgr_fw: fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false)?,
                pb_mgr_ext: [None, None],
                pb_blocks_ext: [None, None],
            }? Error),
            GFP_KERNEL,
        )
    }

    fn pb_mgr_ext_for_blocks(&self, blocks: u32) -> Option<&FwObj> {
        classic_pb_ext_index(blocks).and_then(|i| self.pb_mgr_ext[i].as_ref())
    }

    fn pb_blocks_ext_for_blocks(&self, blocks: u32) -> Option<&FwObj> {
        classic_pb_ext_index(blocks).and_then(|i| self.pb_blocks_ext[i].as_ref())
    }
}

pub(crate) struct ClassicRenderPool {
    fw: Arc<Firmware>,
    pb_heap: PinnedPages,
    pb_heap_ext: [Option<PinnedPages>; 2],
    pb_ext_charges: [Option<gem::MemReservation>; 2],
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
        self.managers.pb_mgr_ext_for_blocks(blocks)
    }

    fn pb_blocks_ext_for_blocks(&self, blocks: u32) -> Option<&FwObj> {
        self.managers.pb_blocks_ext_for_blocks(blocks)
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

pub(super) struct RenderPairClaim {
    pub(super) leased: bool,
    pub(super) kept: Option<QuotaClaim>,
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
    pub(super) claim: QuotaClaim,
}

impl Vm {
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

    pub(super) fn classic_render_idle(st: &VmClassicRenderState) -> bool {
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

    pub(super) fn retire_classic_render_slot(st: &mut VmClassicRenderState) {
        st.fw.finish_slot(st.pipe.fs_event_id);
        st.stamp_slot.detach_pages();
        st.pipe.stamp_base = st.stamp_slot.current_stamp();
    }

    pub(super) fn release_classic_render(vm: &Arc<Vm>) {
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
        } else {
            kernel::warn_on!(true);
            core::mem::forget(managers);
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
        // SAFETY: every uncached manager object written below is a 16 KiB coherent DMA buffer;
        // `pb_blocks` is ASC-cached and seeded once before exposure.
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
        let mapped_here =
            self.classic_render_mapped_pair.load(Ordering::Acquire) == st.pipe.pair_id;
        let mut rec_scrubbed = false;
        if let Some(rp) = st.pipe.pool.as_deref() {
            if rp.recovery_scrub_pending() {
                let res = if mapped_here {
                    self.scrub_classic_render_mapped(rp)
                } else {
                    Self::scrub_classic_render_slots(rp, false)
                };
                if let Err(e) = res {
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
            (sl.scene_list_gva, sl.scene_list.pages()),
            (sl.tilemap_gva, sl.tilemap.range(0, CLASSIC_TILEMAP_BYTES)?),
        ] {
            Self::map_within_attr(pt, span, base_va, pages, gpu_only)?;
        }
        Self::map_within_attr(
            pt,
            span,
            sl.tpc_gva,
            sl.tpc.range(0, CLASSIC_TPC_BYTES)?,
            classic_tpc_pte(sl.tpc_fw),
        )?;
        for (base_va, pages) in [
            (sl.aux_gva, sl.aux.pages()),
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
    #[inline(never)]
    fn grow_classic_render_slots_mapped(
        &self,
        ddev: &AuroraDrmDevice<kernel::drm::Registered>,
        fw: &Arc<Firmware>,
        min_slots: usize,
    ) {
        let (old_len, target, in_flight, pb_mapped, is_g15_abi, ct_meta_cap) = {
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
            (old_len, target, in_flight, pb_mapped, rp.is_g15_abi, rp.ct_meta_cap)
        };
        if target > old_len {
            let pass_ranges = &CLASSIC_RENDER_PASS_RANGES[old_len..target];
            if let Ok(new_slots) = Self::alloc_classic_render_slots(
                ddev, fw, is_g15_abi, ct_meta_cap, old_len, target,
            ) {
                let map_res: Result<u32> = (|| {
                    let mut g = self.inner.lock();
                    for (sl, &span) in new_slots.iter().zip(pass_ranges.iter()) {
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
                                    self.unmap_internal_ranges(pass_ranges);
                                }
                            } else {
                                drop(guard);
                                self.unmap_internal_ranges(pass_ranges);
                            }
                        } else {
                            drop(guard);
                            self.unmap_internal_ranges(pass_ranges);
                        }
                    }
                    Err(_) => {
                        self.unmap_internal_ranges(pass_ranges);
                    }
                }
            }
        }
        let eff_slots = target.max(old_len);
        let want_tier = classic_pb_target_tier(in_flight, eff_slots);
        self.grow_classic_pb_heap_mapped(ddev, fw, want_tier, pb_mapped);
    }

    #[inline(never)]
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
            let (already, need_fw) = {
                let guard = self.classic_render_pipe.lock();
                guard.as_ref().and_then(|st| st.pipe.pool.as_deref()).map_or(
                    (false, true),
                    |rp| (
                        rp.pb_heap_ext[ext_idx].is_some(),
                        rp.managers.pb_mgr_ext[ext_idx].is_none()
                            || rp.managers.pb_blocks_ext[ext_idx].is_none(),
                    ),
                )
            };
            if already {
                continue;
            }
            let (fits, charge) = ddev.registration_data_with(|reg| {
                let mut h = crate::shim::mem_headroom();
                let mut adm =
                    reg.ledger.headroom_admission(range.1, reg.ledger.reserve(), || h);
                if adm.shortfall > 0 && reg.ledger.has_reclaimable_activity() {
                    reg.idle.reclaim_shortfall(reg, Some(self.uid), adm);
                    h = crate::shim::mem_headroom();
                    adm = reg.ledger.headroom_admission(range.1, reg.ledger.reserve(), || h);
                }
                let fits = adm.shortfall == 0;
                if !classic_pb_tier_eligible(ext_idx + 1, cur_mapped, range.1, h.avail, fits) {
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
            // Allocate each growth tier's PB manager page and ASC-cached block list once on
            // `ClassicRenderManagers` so they survive idle pool trims and never expose mutated
            // non-coherent ASC D-cache lines at a reused VA.
            let mut fresh_fw = if need_fw {
                let Ok(fresh_mgr) = fw.alloc_fw_obj_wc_nosync(PAGE_SIZE, false) else { return; };
                let Ok(fresh_blocks) = fw.alloc_fw_obj_wb_fw_cached_device_nosync(0x8000) else {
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
                Some((fresh_mgr, fresh_blocks))
            } else {
                None
            };
            let mut guard = self.classic_render_pipe.lock();
            let Some(st) = (*guard).as_mut() else {
                drop(guard);
                drop(fresh_fw);
                drop(charge);
                drop(pages);
                return;
            };
            let Some(rp) = st.pipe.pool.as_deref_mut() else {
                drop(guard);
                drop(fresh_fw);
                drop(charge);
                drop(pages);
                return;
            };
            if rp.pb_heap_ext[ext_idx].is_some() {
                drop(guard);
                drop(fresh_fw);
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
                    drop(fresh_fw);
                    drop(charge);
                    drop(pages);
                    return;
                }
            }
            // Do not mutate `pb_blocks_fw`, `pb_pages_fw`, `pb_ring_fw`, `pb_counter_fw`,
            // or `pb_mgr_fw` while renders are in flight; `classic_render_acquire()` reseeds
            // the uncached tables and swaps to `pb_mgr_ext` / `pb_blocks_ext` on the next idle
            // InitBM.
            if let Some((fresh_mgr, fresh_blocks)) = fresh_fw.take() {
                if rp.managers.pb_mgr_ext[ext_idx].is_none()
                    && rp.managers.pb_blocks_ext[ext_idx].is_none()
                {
                    rp.managers.pb_mgr_ext[ext_idx] = Some(fresh_mgr);
                    rp.managers.pb_blocks_ext[ext_idx] = Some(fresh_blocks);
                } else {
                    fresh_fw = Some((fresh_mgr, fresh_blocks));
                }
            }
            rp.pb_heap_ext[ext_idx] = Some(pages);
            rp.pb_ext_charges[ext_idx] = Some(charge);
            rp.pb_mapped_blocks.store(end_block, Ordering::Release);
            drop(guard);
            drop(fresh_fw);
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
                let prepared_rgen = self.classic_render_prepare(rp)?;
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

    pub(crate) fn classic_render_trace_info_trylock(&self) -> Option<(u32, usize)> {
        if let Some(guard) = self.classic_render_pipe.try_lock() {
            guard.as_ref().map(|st| (st.pipe.pair_id, st.stamp_slot.in_flight()))
        } else {
            self.classic_render_mapped_pair_id().map(|pair_id| (pair_id, 0))
        }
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

    /// Scrubs a mapped Classic render pool after GPU recovery. Any slot whose `tpc` is mapped
    /// GPU-cached (`classic_tpc_pte(sl.tpc_fw) == PTE_GPU_CACHED_RW`) is downgraded to uncached
    /// and TLB-invalidated before CPU zeroing, then restored to GPU-cached afterward.
    #[inline(never)]
    fn scrub_classic_render_mapped(&self, rp: &ClassicRenderPool) -> Result {
        let has_cached_tpc = rp
            .slots
            .iter()
            .any(|sl| classic_tpc_pte(sl.tpc_fw) == PTE_GPU_CACHED_RW);
        if !has_cached_tpc {
            return Self::scrub_classic_render_slots(rp, false);
        }
        let (downgraded, asid) = {
            let mut g = self.inner.lock();
            let mut n = 0u64;
            for sl in rp.slots.iter() {
                if classic_tpc_pte(sl.tpc_fw) == PTE_GPU_CACHED_RW {
                    n += g
                        .pt
                        .downgrade_cached_range(sl.tpc_gva, CLASSIC_TPC_BYTES as u64);
                }
            }
            (n, g.binding.asid())
        };
        if downgraded != 0 {
            shim::dsb_sy();
            self.tlbi_bound(asid);
        }
        let scrub_res = Self::scrub_classic_render_slots(rp, false);
        if downgraded == 0 {
            return scrub_res;
        }
        let ranges = classic_render_client_ranges(rp.uma_seeds);
        let remap_res: Result<u32> = (|| {
            let mut g = self.inner.lock();
            for (sl, &span) in rp.slots.iter().zip(ranges[6..].iter()) {
                let pte = classic_tpc_pte(sl.tpc_fw);
                if pte == PTE_GPU_CACHED_RW {
                    Self::map_within_attr(
                        &mut g.pt,
                        span,
                        sl.tpc_gva,
                        sl.tpc.range(0, CLASSIC_TPC_BYTES)?,
                        pte,
                    )?;
                }
            }
            Ok(g.binding.asid())
        })();
        if let Ok(asid) = remap_res {
            self.tlbi_bound(asid);
        }
        scrub_res?;
        remap_res.map(|_| ())
    }

    #[inline(never)]
    fn classic_render_prepare(&self, rp: &ClassicRenderPool) -> Result<u64> {
        let cur_rgen = rp.fw.reset_generation();
        if rp.recovery_scrub_pending() {
            self.scrub_classic_render_mapped(rp)?;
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
        let slot = KBox::<ClassicRenderPool>::new_uninit(GFP_KERNEL)?;
        let managers = managers.take().or(fresh_managers).ok_or(EINVAL)?;
        let initial_pb_mgr_va = managers.pb_mgr_fw.gpu_va;
        Ok(slot.write(ClassicRenderPool {
            fw: fw.clone(),
            pb_heap,
            pb_heap_ext: [None, None],
            pb_ext_charges: [None, None],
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
            ct_meta_dirty: core::array::from_fn(|_| AtomicU64::new(0)),
            slots,
            _charge: charge,
        }))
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

    pub(super) fn unmap_classic_render_ranges(&self) {
        self.unmap_internal_ranges(&classic_render_client_ranges(
            self.spec.classic_render_seeds(),
        ));
        self.unmap_internal_ranges(&PB_HEAP_EXT_RANGES);
        if self.spec.is_classic_g15() {
            self.unmap_internal_ranges(&[CLASSIC_CT_RANGE]);
        }
    }
}
