// SPDX-License-Identifier: GPL-2.0-only

//! Classic compute UMA pool, per-pipe scratch, SCS compute/render pools, and leasing.

use super::*;

const COMPUTE_POOL_BYTES: usize = 0x0200_0000;

pub(crate) const COMPUTE_LIST_BYTES: usize = 0x0000_4000;

pub(super) const UMA_SEEDS: usize = COMPUTE_POOL_BYTES / 0x1000;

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

/// Whether a Classic compute scratch slot or SCS unit last owned by `last_pipe` is still busy
/// with respect to a new submission from `pipe`.
///
/// Same-pipe commands run FIFO in hardware, so a pipe may reuse its own slot immediately.
/// Cross-pipe handovers must wait both for the prior command's user-stamp fence (`0x03`) to
/// signal and for the prior pipe's firmware `COMPUTE_FINALIZE` (`0x0c`) to advance `qstate.dn`
/// to `qstate.wr` (`qstate_quiescent`).
#[inline]
pub(crate) const fn classic_compute_slot_busy(
    last_pipe: u64,
    pipe: u64,
    fence_signaled: bool,
    qstate_quiescent: bool,
) -> bool {
    if last_pipe == 0 || last_pipe == pipe {
        return false;
    }
    !fence_signaled || !qstate_quiescent
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum ClassicComputeSlotState {
    Free,
    Finalizing,
    Active,
}

#[inline]
fn inspect_classic_compute_slot(
    fw: &Firmware,
    last_pipe: u64,
    last_event_id: u32,
    fence: Option<&Fence>,
    pipe: u64,
    rgen: u64,
) -> ClassicComputeSlotState {
    if last_pipe == 0 || last_pipe == pipe {
        return ClassicComputeSlotState::Free;
    }
    let signaled = fence.is_none_or(|f| shim::fence_is_signaled(f.raw()));
    if !signaled {
        return ClassicComputeSlotState::Active;
    }
    let quiescent = fw.classic_comp_pipe_quiescent(last_event_id, last_pipe, rgen);
    if classic_compute_slot_busy(last_pipe, pipe, true, quiescent) {
        ClassicComputeSlotState::Finalizing
    } else {
        ClassicComputeSlotState::Free
    }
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
pub(crate) struct ClassicComputePoolRefs {
    pub(crate) pool_state_gva: u64,
    pub(crate) page_list_gva: u64,
    pub(crate) preempt_gva: u64,
    pub(crate) aux_gva: u64,
    pub(crate) context_store_gva: u64,
    pub(crate) aux_fw: u64,
    pub(crate) descriptor_fw: u64,
    pub(crate) counter_fw: u64,
    pub(crate) uma_slot: u32,
}

pub(super) struct ClassicComputeScratch {
    preempt: PinnedPages,
    context_store: PinnedPages,
    aux_fw: FwObj,
    last_pipe: u64,
    last_event_id: u32,
    fence: Option<Fence>,
}

pub(super) struct VmClassicComputeState {
    manager: Arc<ClassicScsFw>,
    pub(super) submitted: u64,
    last_rgen: u64,
    pub(super) _charge: gem::MemReservation,
    pub(super) pool: PinnedPages,
    pool_state: PinnedPages,
    page_list: PinnedPages,
    pub(super) scratch: KVec<ClassicComputeScratch>,
}

pub(crate) const CLASSIC_SCS_UNITS: usize = 2;

const _: () = assert!(CLASSIC_SCS_UNITS >= crate::chip::CLASSIC_VM_COMPUTE_PIPES);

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
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) const fn classic_scs_ranges_with_ctx(
    k: usize,
    seeds: u32,
    ctx_bytes: usize,
) -> [(u64, u64); 6] {
    classic_scs_ranges_with_sizes(k, seeds, COMPUTE_PREEMPT_BYTES, ctx_bytes)
}

/// Every client-VM range of SCS unit `k` with a pool of `seeds` and the default 256 KiB context store.
#[cfg(CONFIG_KUNIT = "y")]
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
    pub(super) desc: FwObj,
    pub(super) counter: FwObj,
}

struct ClassicScsUnit {
    fw: Arc<ClassicScsFw>,
    aux_fw: FwObj,
    pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    preempt: PinnedPages,
    context_store: PinnedPages,
    submitted: u64,
    last_pipe: u64,
    last_event_id: u32,
    fence: Option<Fence>,
}

pub(super) struct VmClassicScs {
    pub(super) _charge: gem::MemReservation,
    pub(super) seeds: u32,
    last_rgen: u64,
    units: KVec<ClassicScsUnit>,
}

pub(super) const CLASSIC_SCS_RENDER_POOL_GVA: u64 = 0x70_d000_0000;

pub(super) const CLASSIC_SCS_RENDER_RECORDS_GVA: u64 = R_POOL_GVA + 0x850_0000;

const R_LIST_OFF: u64 = R_LIST_GVA - R_STATE_GVA;

pub(super) const R_AUX_OFF: u64 = R_AUX_GVA - R_STATE_GVA;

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
    pub(super) _charge: gem::MemReservation,
    pub(super) seeds: u32,
    pub(super) fw: Arc<ClassicScsFw>,
    pub(super) aux_fw: FwObj,
    pub(super) pool: PinnedPages,
    freelist: PinnedPages,
    page_list: PinnedPages,
    pub(super) submitted: u64,
    param: Option<u32>,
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
    pub(super) pipe: Mutex<Option<KBox<ClassicCompPipe>>>,
}

impl ClassicComputeLease {
    pub(super) fn open(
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
    pub(super) pipe: Option<L>,
    pub(super) queues: u32,
    pub(super) claim: Option<C>,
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

impl Vm {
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
        let charge = self.charge_grown_with_reclaim(
            ddev,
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
            scratch.push(
                ClassicComputeScratch {
                    preempt,
                    context_store,
                    aux_fw,
                    last_pipe: 0,
                    last_event_id: 0,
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

    /// Wait for a Classic compute scratch slot (or SCS unit when `scs` is true) to become free
    /// for `pipe`.
    ///
    /// Returns `Ok(None)` once a slot is available, `Ok(Some(blocker))` if all slots are still
    /// held by unsignaled fences on other pipes (so the caller should park on `blocker`), or
    /// `Err(EIO)`/`Err(EAGAIN)` if firmware becomes unhealthy, enters recovery/reset, or
    /// `COMPUTE_FINALIZE` does not settle within the bounded poll window.
    #[inline(never)]
    pub(crate) fn wait_classic_compute_slot(
        &self,
        fw: &Firmware,
        pipe: u64,
        rgen: u64,
        scs: bool,
        mut on_wait: impl FnMut(),
    ) -> Result<Option<Fence>> {
        const MAX_FINALIZE_POLLS: u32 = 200;
        let mut polls = 0u32;
        loop {
            let (finalizing, active) = if scs {
                let guard = self.classic_scs.lock();
                let set = (*guard).as_ref().ok_or(ENODEV)?;
                if set.last_rgen != rgen {
                    return Ok(None);
                }
                let mut unit_states = [(0u64, false); CLASSIC_SCS_UNITS];
                let nunits = set.units.len().min(unit_states.len());
                let mut finalizing = false;
                let mut active: Option<Fence> = None;
                for (dst, u) in unit_states[..nunits].iter_mut().zip(set.units.iter()) {
                    let st = inspect_classic_compute_slot(
                        fw,
                        u.last_pipe,
                        u.last_event_id,
                        u.fence.as_ref(),
                        pipe,
                        rgen,
                    );
                    match st {
                        ClassicComputeSlotState::Free => *dst = (u.last_pipe, false),
                        ClassicComputeSlotState::Finalizing => {
                            finalizing = true;
                            *dst = (u.last_pipe, true);
                        }
                        ClassicComputeSlotState::Active => {
                            if active.is_none() {
                                active = u.fence.clone();
                            }
                            *dst = (u.last_pipe, true);
                        }
                    }
                }
                if pick_classic_compute_scratch(&unit_states[..nunits], pipe).is_some() {
                    return Ok(None);
                }
                (finalizing, active)
            } else {
                let guard = self.classic_compute_state.lock();
                let p = (*guard).as_ref().ok_or(ENODEV)?;
                if p.last_rgen != rgen {
                    return Ok(None);
                }
                let mut slot_states = [(0u64, false); crate::chip::CLASSIC_VM_COMPUTE_PIPES];
                let nslots = p.scratch.len().min(slot_states.len());
                let mut finalizing = false;
                let mut active: Option<Fence> = None;
                for (dst, sl) in slot_states[..nslots].iter_mut().zip(p.scratch.iter()) {
                    let st = inspect_classic_compute_slot(
                        fw,
                        sl.last_pipe,
                        sl.last_event_id,
                        sl.fence.as_ref(),
                        pipe,
                        rgen,
                    );
                    match st {
                        ClassicComputeSlotState::Free => *dst = (sl.last_pipe, false),
                        ClassicComputeSlotState::Finalizing => {
                            finalizing = true;
                            *dst = (sl.last_pipe, true);
                        }
                        ClassicComputeSlotState::Active => {
                            if active.is_none() {
                                active = sl.fence.clone();
                            }
                            *dst = (sl.last_pipe, true);
                        }
                    }
                }
                if pick_classic_compute_scratch(&slot_states[..nslots], pipe).is_some() {
                    return Ok(None);
                }
                (finalizing, active)
            };
            if !finalizing {
                if let Some(f) = active {
                    return Ok(Some(f));
                }
                return Err(EAGAIN);
            }
            if !fw.is_healthy() {
                return Err(EIO);
            }
            if fw.is_classic_recovering() || fw.reset_generation() != rgen {
                return Err(EAGAIN);
            }
            if polls >= MAX_FINALIZE_POLLS {
                return Err(EAGAIN);
            }
            on_wait();
            kernel::time::delay::fsleep(Delta::from_micros(50));
            polls += 1;
        }
    }

    #[inline(never)]
    pub(crate) fn commit_classic_compute_pool(
        &self,
        fw: &Firmware,
        fence: &Fence,
        event_id: u32,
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
                sl.last_event_id = 0;
                sl.fence = None;
                let _ = Self::zero_internal(&sl.preempt, preempt_bytes);
                let _ = Self::zero_internal(&sl.context_store, ctx_bytes);
                // SAFETY: `aux_fw.cpu` (`COMPUTE_AUX_BYTES`) is a private WC DMA allocation
                // serialized by `classic_compute_state`.
                unsafe {
                    core::ptr::write_bytes(sl.aux_fw.cpu, 0, COMPUTE_AUX_BYTES);
                }
                sl.aux_fw.clean_all();
            }
            shim::dsb_sy();
            p.last_rgen = rgen;
        }
        let mut slot_states = [(0u64, false); crate::chip::CLASSIC_VM_COMPUTE_PIPES];
        let nslots = p.scratch.len().min(slot_states.len());
        for (dst, sl) in slot_states[..nslots].iter_mut().zip(p.scratch.iter()) {
            let busy = inspect_classic_compute_slot(
                fw,
                sl.last_pipe,
                sl.last_event_id,
                sl.fence.as_ref(),
                pipe,
                rgen,
            ) != ClassicComputeSlotState::Free;
            *dst = (sl.last_pipe, busy);
        }
        let slot_idx = pick_classic_compute_scratch(&slot_states[..nslots], pipe).ok_or(EAGAIN)?;
        let sl = p.scratch.get_mut(slot_idx).ok_or(ENODEV)?;
        sl.last_pipe = pipe;
        sl.last_event_id = event_id;
        sl.fence = Some(fence.clone());
        let aux_fw = sl.aux_fw.gpu_va;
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
        let charge = self.charge_grown_with_reclaim(ddev, (unit_bytes * CLASSIC_SCS_UNITS) as u64)?;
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
            shim::dsb_sy();
            units.push(
                ClassicScsUnit {
                    fw: Arc::new(ClassicScsFw { desc, counter }, GFP_KERNEL)?,
                    aux_fw,
                    pool,
                    freelist,
                    page_list,
                    preempt,
                    context_store,
                    submitted: 0,
                    last_pipe: 0,
                    last_event_id: 0,
                    fence: None,
                },
                GFP_KERNEL,
            )?;
        }
        let set = KBox::new(
            VmClassicScs {
                _charge: charge,
                seeds,
                last_rgen: fw.reset_generation(),
                units,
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

    pub(super) fn unmap_classic_scs(&self, seeds: u32) {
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

    #[inline(never)]
    pub(crate) fn commit_classic_scs(
        &self,
        fw: &Firmware,
        fence: &Fence,
        event_id: u32,
        rgen: u64,
    ) -> Result<(ClassicComputePoolRefs, u32, usize, Arc<ClassicScsFw>)> {
        let (pipe, _) = shim::fence_context_seqno(fence.raw());
        let preempt_bytes = self.spec.classic_compute_preempt_bytes();
        let ctx_bytes = self.spec.classic_compute_ctx_bytes();
        let mut guard = self.classic_scs.lock();
        let set = (*guard).as_mut().ok_or(ENODEV)?;
        if set.last_rgen != rgen {
            for u in set.units.iter_mut() {
                u.last_pipe = 0;
                u.last_event_id = 0;
                u.fence = None;
                let _ = Self::zero_internal(&u.preempt, preempt_bytes);
                let _ = Self::zero_internal(&u.context_store, ctx_bytes);
                // SAFETY: `aux_fw.cpu` (`COMPUTE_AUX_BYTES`) is a private WC DMA allocation
                // serialized by `classic_scs`.
                unsafe {
                    core::ptr::write_bytes(u.aux_fw.cpu, 0, COMPUTE_AUX_BYTES);
                }
                u.aux_fw.clean_all();
            }
            shim::dsb_sy();
            set.last_rgen = rgen;
        }
        let seeds = set.seeds;
        let mut unit_states = [(0u64, false); CLASSIC_SCS_UNITS];
        let nunits = set.units.len().min(unit_states.len());
        for (dst, u) in unit_states[..nunits].iter_mut().zip(set.units.iter()) {
            let busy = inspect_classic_compute_slot(
                fw,
                u.last_pipe,
                u.last_event_id,
                u.fence.as_ref(),
                pipe,
                rgen,
            ) != ClassicComputeSlotState::Free;
            *dst = (u.last_pipe, busy);
        }
        let k = pick_classic_compute_scratch(&unit_states[..nunits], pipe).ok_or(EAGAIN)?;
        let u = set.units.get_mut(k).ok_or(ENODEV)?;
        u.last_pipe = pipe;
        u.last_event_id = event_id;
        u.fence = Some(fence.clone());
        u.submitted = u.submitted.wrapping_add(1);
        // SAFETY: `u.fw.counter.cpu` is a dedicated uncached WC page under this lock.
        unsafe {
            core::ptr::write_volatile(u.fw.counter.cpu.cast::<u64>(), u.submitted.to_le());
        }
        let [_, (state_gva, _), (list_gva, _), (preempt_gva, _), (ctx_gva, _), (aux_gva, _)] =
            classic_scs_ranges_with_sizes(k, seeds, preempt_bytes, ctx_bytes);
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
        let charge = self.charge_grown_with_reclaim(
            ddev,
            (pool_bytes + freelist_bytes + COMPUTE_LIST_BYTES) as u64,
        )?;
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
}
