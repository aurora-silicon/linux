// SPDX-License-Identifier: GPL-2.0-only

//! Firmware object/pool allocator, cached reuse pool, and generic idle graph pools.

use super::*;

pub(crate) const SKSM_COMP_QID_BASE: u32 = 32;

pub(crate) const SKSM_COMP_GRAPH_SLOTS: usize = 32;

pub(crate) struct KilledSchedPages {
    pub(super) pages: KVec<(u128, FwObj)>,
}

impl KilledSchedPages {
    pub(crate) const fn new() -> Self {
        Self { pages: KVec::new() }
    }

    pub(crate) fn park(&mut self, qids: u128, page: FwObj) {
        if self.pages.reserve(1, GFP_KERNEL).is_err() {
            core::mem::forget(page);
            return;
        }
        if let Err(e) = self.pages.push_within_capacity((qids, page)) { core::mem::forget(e); }
    }

    pub(crate) fn release(&mut self, qid: u32) {
        if qid < u128::BITS {
            for (qids, _) in self.pages.iter_mut() {
                *qids &= !(1u128 << qid);
            }
        }
    }

    pub(crate) fn take_released(&mut self) -> Option<FwObj> {
        let i = self.pages.iter().position(|(qids, _)| *qids == 0)?;
        Some(self.pages.swap_remove(i).1)
    }

    pub(crate) fn holds_va(&self, va: u64) -> bool {
        self.pages.iter().any(|(_, p)| p.gpu_va == va)
    }

    pub(crate) fn killed_mask(&self) -> u128 { self.pages.iter().fold(0, |m, (qids, _)| m | qids) }
}

pub(crate) fn avoid_mask(killed: u128, is_m5: bool) -> u128 {
    if is_m5 { 0 } else { killed }
}

pub(crate) fn pick_qid(
    bitmap: &[u64; 2],
    candidates: impl Iterator<Item = u32> + Clone,
    avoid: u128,
) -> Option<u32> {
    let free = |q: u32| bitmap[(q / 64) as usize] & (1u64 << (q % 64)) == 0;
    let mut all = candidates.clone();
    let mut clean = candidates;
    clean.find(|&q| free(q) && avoid & (1u128 << q) == 0).or_else(|| all.find(|&q| free(q)))
}

pub(crate) trait PooledGraph {
    fn warm(&self) -> bool;
    fn warm_bytes(&self) -> u64 { 0 }
    fn named_asid(&self) -> u32 { 0 }
    fn firmware_done(&self) -> bool;
    fn shrink(&mut self);
    fn ready(&self) -> bool { self.warm() }
    fn scrub_pending(&self) -> bool { false }
}

impl<T: PooledGraph> PooledGraph for KBox<T> {
    fn warm(&self) -> bool { (**self).warm() }
    fn warm_bytes(&self) -> u64 { (**self).warm_bytes() }
    fn named_asid(&self) -> u32 { (**self).named_asid() }
    fn firmware_done(&self) -> bool { (**self).firmware_done() }
    fn shrink(&mut self) { (**self).shrink() }
    fn ready(&self) -> bool { (**self).ready() }
    fn scrub_pending(&self) -> bool { (**self).scrub_pending() }
}

pub(super) struct Idle<G> {
    pub(super) graph: G,
    pub(super) since: Instant<Monotonic>,
}

pub(crate) struct IdlePool<G, const N: usize> {
    pub(super) slots: [Option<Idle<G>>; N],
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum ShrinkStep {
    Shrunk(usize),
    Wait(Option<Delta>),
}

impl<G: PooledGraph, const N: usize> IdlePool<G, N> {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn new() -> Self {
        const_assert!(N <= u64::BITS as usize);
        Self {
            slots: [const { None }; N],
        }
    }

    pub(crate) fn put(&mut self, i: usize, graph: G, now: Instant<Monotonic>) {
        if let Some(slot) = self.slots.get_mut(i) {
            *slot = Some(Idle { graph, since: now });
        }
    }

    pub(crate) fn take(&mut self, i: usize) -> Option<G> {
        self.slots.get_mut(i)?.take().map(|e| e.graph)
    }

    pub(crate) fn occupied(&self) -> u64 { self.slots_where(|_| true) }

    pub(crate) fn warm(&self) -> u64 { self.slots_where(PooledGraph::warm) }

    pub(crate) fn ready(&self) -> u64 { self.slots_where(PooledGraph::ready) }

    pub(crate) fn scrub_pending(&self) -> u64 { self.slots_where(PooledGraph::scrub_pending) }

    pub(crate) fn named_asids(&self) -> u64 {
        self.slots.iter().flatten().map(|e| e.graph.named_asid())
            .filter(|&a| a != 0 && a < u64::BITS).fold(0, |m, a| m | (1u64 << a))
    }

    fn slots_where(&self, f: impl Fn(&G) -> bool) -> u64 {
        let mut mask = 0u64;
        for (i, slot) in self.slots.iter().enumerate() {
            if slot.as_ref().is_some_and(|e| f(&e.graph)) { mask |= 1u64 << i; }
        }
        mask
    }

    pub(crate) fn clear(&mut self) {
        for slot in self.slots.iter_mut() {
            *slot = None;
        }
    }

    pub(crate) fn shrink_step(&mut self, now: Instant<Monotonic>, held: u64) -> ShrinkStep {
        let mut rest = self.warm() & !held;
        let warm = rest.trailing_zeros() as usize;
        let mut next: Option<Delta> = None;
        while rest != 0 {
            let i = rest.trailing_zeros() as usize;
            rest &= rest - 1;
            let Some(e) = self.slots.get_mut(i).and_then(Option::as_mut) else { continue; };
            let delay = if i == warm { WARM_POOL_IDLE } else { SKSM_GRAPH_IDLE_SHRINK };
            let left = delay - (now - e.since);
            let retry = if left > Delta::ZERO {
                left
            } else if !e.graph.firmware_done() {
                SKSM_GRAPH_IDLE_SHRINK
            } else {
                e.graph.shrink();
                return ShrinkStep::Shrunk(i);
            };
            next = Some(next.map_or(retry, |n| n.min(retry)));
        }
        ShrinkStep::Wait(next)
    }

    /// Sum of reclaimable warm bytes across unheld firmware-done graphs.
    pub(crate) fn warm_bytes(&self, held: u64) -> u64 {
        let mut rest = self.warm() & !held;
        let mut bytes = 0u64;
        while rest != 0 {
            let i = rest.trailing_zeros() as usize;
            rest &= rest - 1;
            if let Some(e) = self.slots.get(i).and_then(Option::as_ref) {
                if e.graph.firmware_done() {
                    bytes = bytes.saturating_add(e.graph.warm_bytes());
                }
            }
        }
        bytes
    }

    /// Shrinks every unheld warm graph whose firmware work has finished,
    /// without waiting for the normal idle deadlines.
    pub(crate) fn shrink_all_warm(&mut self, held: u64) -> usize {
        let mut rest = self.warm() & !held;
        let mut shrunk = 0usize;
        while rest != 0 {
            let i = rest.trailing_zeros() as usize;
            rest &= rest - 1;
            let Some(e) = self.slots.get_mut(i).and_then(Option::as_mut) else {
                continue;
            };
            if e.graph.firmware_done() {
                e.graph.shrink();
                shrunk += 1;
            }
        }
        shrunk
    }
}

pub(crate) struct FwObj {
    handle: *mut shim::FwMemHandle,
    pub(crate) cpu: *mut u8,
    pub(crate) pages: KVVec<u64>,
    pub(crate) gpu_va: u64,
    pub(crate) lower_va: u64,
    pub(crate) size: usize,
    pub(super) pool: Option<Arc<FwPool>>,
    pub(super) wc: bool,
    pub(super) cached: Option<CachedFamily>,
    reuse_fence: u64,
    poisoned: bool,
}

// SAFETY: Firmware objects are device-lifetime coherent DMA allocations synchronized by owners.
unsafe impl Send for FwObj {}

// SAFETY: Concurrent access is partitioned by offset or ring ownership.
unsafe impl Sync for FwObj {}

impl FwObj {
    pub(crate) fn empty() -> Self {
        Self {
            handle: core::ptr::null_mut(), cpu: core::ptr::null_mut(), pages: KVVec::new(),
            gpu_va: 0, lower_va: 0, size: 0, pool: None, wc: false, cached: None, reuse_fence: 0,
            poisoned: false,
        }
    }

    pub(crate) fn cached_qrec(&self) -> bool { self.cached == Some(CachedFamily::Qrec) }

    fn take_retained(&mut self, family: CachedFamily) -> RetainedFwObj {
        RetainedFwObj {
            handle: core::mem::take(&mut self.handle), cpu: core::mem::take(&mut self.cpu),
            pages: core::mem::take(&mut self.pages), family, reuse_fence: self.reuse_fence,
            poisoned: self.poisoned, order: 0, gpu_va: self.gpu_va, size: self.size,
        }
    }

    pub(crate) fn set_cached_return(&mut self, fence: u64, poisoned: bool) {
        self.poisoned |= poisoned;
        self.reuse_fence = if self.poisoned { u64::MAX } else { fence };
    }

    pub(crate) fn as_fw_buf(&self) -> FwBuf {
        FwBuf {
            cpu: self.cpu, pages_ptr: self.pages.as_ptr(), nr_pages: self.pages.len(),
            gpu_va: self.gpu_va, size: self.size,
        }
    }

    #[inline]
    pub(crate) fn pages_slice(&self, byte_off: usize, byte_len: usize) -> &[u64] {
        let start = byte_off >> crate::chip::PAGE_SHIFT;
        let count = (byte_len + PAGE_SIZE - 1) >> crate::chip::PAGE_SHIFT;
        let end = start.saturating_add(count).min(self.pages.len());
        if start >= end { &[] } else { &self.pages[start..end] }
    }

    fn clean_span(&self, off: usize, len: usize) -> Option<*mut u8> {
        if self.wc || self.cpu.is_null() || len == 0 || off.saturating_add(len) > self.size {
            return None;
        }
        // SAFETY: `off + len <= size`, inside the mapping.
        Some(unsafe { self.cpu.add(off) })
    }

    pub(crate) fn clean_all(&self) {
        if let Some(p) = self.clean_span(0, self.size) { shim::clean_range(p, self.size); }
    }

    pub(crate) fn clean_range(&self, off: usize, len: usize) {
        if let Some(p) = self.clean_span(off, len) { shim::clean_range(p, len); }
    }

    pub(crate) fn clean_range_nodsb(&self, off: usize, len: usize) {
        if let Some(p) = self.clean_span(off, len) { shim::clean_range_nodsb(p, len); }
    }

    #[inline]
    pub(crate) fn sync_for_cpu(&self, off: usize, len: usize) {
        if self.wc {
            shim::dsb_ld();
        } else if let Some(p) = self.clean_span(off, len) { shim::flush_inval_range(p, len); }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn kunit_view(cpu: *mut u8, size: usize, wc: bool) -> Self {
        Self {
            handle: core::ptr::null_mut(), cpu, pages: KVVec::new(), gpu_va: 0, lower_va: 0, size,
            pool: None, wc, cached: None, reuse_fence: 0, poisoned: false,
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn kunit_cleans(&self, off: usize, len: usize) -> bool {
        self.clean_span(off, len).is_some()
    }
}

pub(crate) const fn fw_obj_wc_pte(gpu_accessible: bool) -> u64 {
    if gpu_accessible { PTE_GPU_FW_SHARED_RW } else { PTE_FW_SHARED_RW }
}

pub(crate) const FW_OBJ_WC_FW_CACHED_PTE: u64 = PTE_FW_CACHED_RW;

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
        if self.released || self.total_objs >= FW_CACHED_MAX_OBJS { return false; }
        match family {
            CachedFamily::Context => self.ctx_count < FW_CACHED_CTX_MAX,
            CachedFamily::Qrec => self.qrec_count < FW_CACHED_QREC_MAX,
            CachedFamily::Descriptor => self.desc_bytes
                .checked_add(size).is_some_and(|n| n <= FW_CACHED_DESC_MAX_BYTES),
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

    pub(crate) fn is_released(&self) -> bool { self.released }

    pub(crate) fn mark_released(&mut self) {
        self.ctx_count = 0;
        self.qrec_count = 0;
        self.desc_bytes = 0;
        self.total_objs = 0;
        self.released = true;
    }

    pub(crate) fn reset(&mut self) { self.released = false; }
}

const SKSM_CTX_SIZE: usize = 0xc000;

pub(crate) const SKSM_RENDER_QUEUE_SIZE: usize = 0x1c000;

const QREC_PREFIX: usize = 0x8000;

const _: () = assert!(MAX_QIDS as usize * 0xc0 <= QREC_PREFIX);

pub(crate) const fn render_queue_pte(spec: &ChipSpec, page: usize) -> u64 {
    if spec.has_flag(CHIP_F_DUAL_ASC) && !spec.is_m5_family() && page < QREC_PREFIX / PAGE_SIZE {
        PTE_FW_CACHED_RW
    } else { PTE_FW_SHARED_RW }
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
    pub(crate) render_pool_installed: u64,
    pub(crate) render_pool_idle_vacated: u64,
    pub(crate) render_pool_pressure_vacated: u64,
    pub(crate) queue_parked_render: u64,
    pub(crate) queue_parked_qid: u64,
    pub(crate) queue_park_timeout: u64,
    pub(crate) render_pool_pressure_timeout: u64,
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
    pages: KVVec<u64>,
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
    pub(crate) fn kunit_entry(family: CachedFamily, fence: u64, poisoned: bool) -> Self {
        let size = if family == CachedFamily::Qrec {
            SKSM_RENDER_QUEUE_SIZE
        } else { SKSM_CTX_SIZE };
        let mut obj = FwObj::kunit_view(core::ptr::null_mut(), size, true);
        obj.set_cached_return(fence, poisoned);
        obj.take_retained(family)
    }

    pub(crate) fn kunit_fence(&self) -> u64 { self.reuse_fence }
}

// SAFETY: Ownership moves exclusively between the pool and a single live FwObj.
unsafe impl Send for RetainedFwObj {}

// SAFETY: Protected by `FwPool::inner`.
unsafe impl Sync for RetainedFwObj {}

impl Drop for FwObj {
    fn drop(&mut self) {
        if let Some(pool) = self.pool.take() {
            if self.lower_va != 0 && self.size != 0 {
                pool.uat.unmap_lower_fw_range(self.lower_va, self.size as u64);
            }
            if let Some(family) = self.cached.filter(|_| !self.handle.is_null()) {
                pool.retain_cached(self.take_retained(family));
                return;
            }
            if self.gpu_va != 0 {
                pool.recycle(self.gpu_va, self.size);
            }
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
        let _ = self.free_list.push_within_capacity((va, size));
    }

    pub(crate) fn all_cached_retained(&self) -> bool {
        self.cached.total_objs == self.cached_retained.len()
    }

    pub(crate) fn release_cached(&mut self) -> KVec<RetainedFwObj> {
        self.cached.mark_released();
        self.stats = FwCachedStats::default();
        self.returns = 0;
        core::mem::take(&mut self.cached_retained)
    }

    // Leave room in the shared descriptor pool for all compute configurations.
    pub(crate) fn reserve_render_desc(&mut self, size: usize) -> bool {
        const COMPUTE: usize = SKSM_COMP_GRAPH_SLOTS * crate::queue::SKSM_COMP_CFG_BYTES;
        if self.cached.desc_bytes.saturating_add(size) > FW_CACHED_DESC_MAX_BYTES - COMPUTE {
            return false;
        }
        self.reserve_cached(CachedFamily::Descriptor, size)
    }

    pub(crate) fn reserve_cached(&mut self, family: CachedFamily, size: usize) -> bool {
        if !self.cached.can_reserve(family, size) { return false; }
        let need = self.cached.total_objs + 1;
        if self.cached_retained.capacity() < need {
            let extra = need - self.cached_retained.len();
            if self.cached_retained.reserve(extra, GFP_KERNEL).is_err() { return false; }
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
        let _ = self.cached_retained.push_within_capacity(obj);
    }

    pub(crate) fn take_ctx(&mut self, witnessed: u64) -> Option<RetainedFwObj> {
        if self.cached.is_released() { return None; }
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
        if self.cached.is_released() { return None; }
        let pos = self.cached_retained.iter().position(|e| {
            e.family == CachedFamily::Qrec && e.size == SKSM_RENDER_QUEUE_SIZE
                && !e.poisoned && witnessed >= e.reuse_fence && released > e.reuse_fence
        })?;
        let entry = self.cached_retained.remove(pos).ok()?;
        self.stats.qrec_retained -= 1;
        self.stats.qrec_reused += 1;
        Some(entry)
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct FwPool {
    pub(super) dev: *mut bindings::device,
    pub(super) spec: &'static ChipSpec,
    pub(super) uat: Arc<Uat>,
    pub(super) quarantine_held_comp: AtomicU32,
    pub(super) quarantine_held_render: AtomicU32,
    #[pin]
    pub(super) inner: Mutex<FwPoolInner>,
}

#[pinned_drop]
impl PinnedDrop for FwPool {
    fn drop(self: Pin<&mut Self>) { self.release_cached(); }
}

// SAFETY: Pool allocations are serialized by `inner` Mutex.
unsafe impl Send for FwPool {}

// SAFETY: Pool allocations are serialized by `inner` Mutex.
unsafe impl Sync for FwPool {}

impl FwPool {
    pub(super) fn new(
        dev: *mut bindings::device, spec: &'static ChipSpec, uat: Arc<Uat>,
    ) -> Result<Arc<Self>> {
        let start = spec.fw_host_va_base + 0x0010_0000;
        Arc::pin_init(
            pin_init!(Self {
                dev, spec, uat,
                quarantine_held_comp: AtomicU32::new(0),
                quarantine_held_render: AtomicU32::new(0),
                inner <- new_mutex!(FwPoolInner {
                    cursor_va: start, ..Default::default()
                }),
            }),
            GFP_KERNEL,
        )
    }

    pub(super) fn note_quarantine_held(&self, render: bool) {
        let slot = if render { &self.quarantine_held_render } else { &self.quarantine_held_comp };
        slot.fetch_add(1, Ordering::Relaxed);
    }

    pub(super) fn note_quarantine_unheld(&self, render: bool) {
        let slot = if render { &self.quarantine_held_render } else { &self.quarantine_held_comp };
        let _ = slot.try_update(Ordering::Relaxed, Ordering::Relaxed, |n| n.checked_sub(1));
    }

    pub(super) fn clear_quarantine_held(&self) {
        self.quarantine_held_comp.store(0, Ordering::Relaxed);
        self.quarantine_held_render.store(0, Ordering::Relaxed);
    }

    pub(super) fn recycle(&self, gpu_va: u64, size: usize) {
        if size == 0 { return; }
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
            handle: e.handle, cpu: e.cpu, pages: e.pages, gpu_va: e.gpu_va, lower_va: 0,
            size: e.size, pool: Some(self.clone()), wc: true, cached: Some(e.family),
            reuse_fence: 0, poisoned: false,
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
            if !obj.handle.is_null() { shim::fw_free(obj.handle); }
        }
    }

    pub(crate) fn release_cached(&self) {
        let retained = self.inner.lock().release_cached();
        if retained.is_empty() { return; }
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
            for obj in &retained { g.return_va(obj.gpu_va, obj.size); }
        }
        for obj in retained {
            if !obj.handle.is_null() { shim::fw_free(obj.handle); }
        }
    }

    pub(crate) fn all_cached_retained(&self) -> bool {
        self.inner.lock().all_cached_retained()
    }

    pub(crate) fn reset_cached_released(&self) { self.inner.lock().cached.reset(); }

    pub(crate) fn try_reserve_cached(&self, family: CachedFamily, req_size: usize) -> bool {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        self.inner.lock().reserve_cached(family, size)
    }

    pub(crate) fn unreserve_cached(&self, family: CachedFamily, req_size: usize) {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        self.inner.lock().cached.rollback_reserve(family, size);
    }

    pub(crate) fn alloc_raw(
        self: &Arc<Self>, req_size: usize, pte_attrs: u64, sync: bool,
    ) -> Result<FwObj> {
        self.alloc_raw_inner(req_size, false, None, sync, |u, r, p| {
            u.map_kernel_fw_pages(r, p, pte_attrs)
        })
    }

    pub(crate) fn alloc_raw_wc(
        self: &Arc<Self>, req_size: usize, pte_attrs: u64, sync: bool,
    ) -> Result<FwObj> {
        self.alloc_raw_inner(req_size, true, None, sync, |u, r, p| {
            u.map_kernel_fw_pages(r, p, pte_attrs)
        })
    }

    pub(crate) fn alloc_raw_with(
        self: &Arc<Self>, req_size: usize, wc: bool, sync: bool,
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        self.alloc_raw_inner(req_size, wc, None, sync, |u, r, p| {
            u.map_kernel_fw_pages_with(r, p, attr_for)
        })
    }

    pub(crate) fn alloc_raw_wc_with(
        self: &Arc<Self>, req_size: usize, family: CachedFamily, sync: bool,
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        self.alloc_raw_inner(req_size, true, Some(family), sync, |u, r, p| {
            u.map_kernel_fw_pages_with(r, p, attr_for)
        })
    }

    pub(crate) fn alloc_raw_wb_with(
        self: &Arc<Self>, req_size: usize, family: CachedFamily, sync: bool,
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        self.alloc_raw_inner(req_size, false, Some(family), sync, |u, r, p| {
            u.map_kernel_fw_pages_with(r, p, attr_for)
        })
    }

    fn alloc_raw_inner(
        self: &Arc<Self>, req_size: usize, wc: bool, cached: Option<CachedFamily>, sync: bool,
        map: impl FnOnce(&Uat, u64, &[u64]) -> Result,
    ) -> Result<FwObj> {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        if size == 0 { return Err(EINVAL); }
        let alloc = if wc { shim::fw_alloc_wc } else { shim::fw_alloc };
        let (cpu, pages, handle) = alloc(self.dev, size).ok_or(ENOMEM)?;
        let gpu_va = self.inner.lock().alloc_va(size).inspect_err(|_| shim::fw_free(handle))?;
        let rel_va = gpu_va.wrapping_sub(self.spec.ttb1_base);
        if let Err(e) = map(&self.uat, rel_va, &pages) {
            self.inner.lock().return_va(gpu_va, size);
            shim::fw_free(handle);
            return Err(e);
        }
        if sync { self.uat.sync_and_mirror(); }
        Ok(FwObj {
            handle, cpu, pages, gpu_va, lower_va: 0, size,
            pool: Some(self.clone()), wc, cached, reuse_fence: 0, poisoned: false,
        })
    }

    pub(crate) fn alloc_lower_only_wc(
        self: &Arc<Self>, lower_va: u64, req_size: usize, pte_attrs: u64,
    ) -> Result<FwObj> {
        let size = (req_size + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        if size == 0 || lower_va == 0 { return Err(EINVAL); }
        let (cpu, pages, handle) = shim::fw_alloc_wc(self.dev, size).ok_or(ENOMEM)?;
        // SAFETY: `cpu` is an exclusive newly allocated WC buffer of `size` bytes.
        unsafe { core::slice::from_raw_parts_mut(cpu, size).fill(0); }
        shim::clean_range(cpu, size);
        if let Err(e) = self.uat.map_lower_fw_pages(lower_va, &pages, pte_attrs) {
            shim::fw_free(handle);
            return Err(e);
        }
        self.uat.sync_and_mirror();
        Ok(FwObj {
            handle, cpu, pages, gpu_va: 0, lower_va, size,
            pool: Some(self.clone()), wc: true, cached: None, reuse_fence: 0, poisoned: false,
        })
    }

    pub(crate) fn alloc(self: &Arc<Self>, req_size: usize, pte_attrs: u64) -> Result<FwObj> {
        self.alloc_raw(req_size, pte_attrs, true)
    }

    pub(crate) fn alloc_nosync(self: &Arc<Self>, req_size: usize, pte_attrs: u64) -> Result<FwObj> {
        self.alloc_raw(req_size, pte_attrs, false)
    }

    pub(crate) fn map_pages(&self, pages: &[u64], pte_attrs: u64) -> Result<u64> {
        let size = pages.len().checked_mul(PAGE_SIZE).ok_or(EINVAL)?;
        if size == 0 { return Err(EINVAL); }
        let gpu_va = self.inner.lock().alloc_va(size)?;
        let base_rel = gpu_va.wrapping_sub(self.spec.ttb1_base);
        for (i, &pa) in pages.iter().enumerate() {
            let rel = base_rel + (i as u64) * (PAGE_SIZE as u64);
            if let Err(e) = self.uat.map_kernel_fw_range(rel, pa, PAGE_SIZE as u64, pte_attrs) {
                self.recycle(gpu_va, size);
                return Err(e);
            }
        }
        self.uat.sync_and_mirror();
        Ok(gpu_va)
    }
}

/// PTE attributes for page `pg` of an SKSM `SksmContext` allocation, or `None` for Classic.
///
/// On G17P (`!is_m5_family()`), page 1 carries `PTE_FW_CACHED_RW` to match firmware's cached
/// scheduler region. On M5/M6 (`is_m5_family()`), all three pages stay `PTE_FW_SHARED_RW`
/// while still participating in `CachedFamily::Context` so dropped or poisoned scheduler pages
/// remain mapped in TTB1 until firmware passes their reuse fence (or shuts down).
#[inline]
pub(crate) const fn sksm_context_page_pte(spec: &ChipSpec, pg: usize) -> Option<u64> {
    if spec.is_classic() {
        None
    } else if spec.is_m5_family() {
        Some(PTE_FW_SHARED_RW)
    } else if pg == 1 {
        Some(PTE_FW_CACHED_RW)
    } else {
        Some(PTE_FW_SHARED_RW)
    }
}

impl Firmware {
    #[inline(never)]
    pub(crate) fn alloc_fw_obj_nosync(&self, size: usize, gpu_accessible: bool) -> Result<FwObj> {
        let pte = if gpu_accessible { PTE_GPU_FW_SHARED_RW } else { PTE_FW_SHARED_RW };
        self.pool.alloc_nosync(size, pte)
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_wc_nosync(
        &self, size: usize, gpu_accessible: bool,
    ) -> Result<FwObj> { self.pool.alloc_raw_wc(size, fw_obj_wc_pte(gpu_accessible), false) }

    fn alloc_cached_wc_nosync(
        &self, size: usize, family: CachedFamily, lower_gva: Option<u64>,
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        // On HAL300 the only cached WC descriptors with a GPU alias are
        // render descriptors. Compute configuration records have no alias.
        let reserved = if self.spec.is_m5_family() && lower_gva.is_some() {
            self.pool.inner.lock().reserve_render_desc(size.next_multiple_of(PAGE_SIZE))
        } else {
            self.pool.try_reserve_cached(family, size)
        };
        if !reserved {
            self.pool.inner.lock().stats.allocated(family, false);
            return match lower_gva {
                Some(va) => self.alloc_fw_obj_with_lower_wc_nosync(size, va),
                None => self.alloc_fw_obj_wc_nosync(size, false),
            };
        }
        let mut obj = self.pool.alloc_raw_wc_with(size, family, false, attr_for)
            .inspect_err(|_| self.pool.unreserve_cached(family, size))?;
        if let Some(va) = lower_gva {
            if let Err(e) = self.uat.map_lower_fw_pages(va, &obj.pages, PTE_GPU_FW_SHARED_RW) {
                obj.cached = None;
                drop(obj);
                self.pool.unreserve_cached(family, size);
                return Err(e);
            }
            obj.lower_va = va;
        }
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(obj)
    }

    fn alloc_cached_wb_nosync(
        &self, size: usize, family: CachedFamily, attr_for: impl FnMut(usize) -> u64,
    ) -> Result<FwObj> {
        if !self.pool.try_reserve_cached(family, size) {
            self.pool.inner.lock().stats.allocated(family, false);
            return self.alloc_fw_obj_nosync(size, false);
        }
        let obj = self.pool.alloc_raw_wb_with(size, family, false, attr_for)
            .inspect_err(|_| self.pool.unreserve_cached(family, size))?;
        self.pool.inner.lock().stats.allocated(family, true);
        Ok(obj)
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_wc_fw_cached_nosync(&self, size: usize) -> Result<FwObj> {
        self.alloc_cached_wc_nosync(size, CachedFamily::Descriptor, None, |_| {
            FW_OBJ_WC_FW_CACHED_PTE
        })
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_wb_fw_cached_nosync(&self, size: usize) -> Result<FwObj> {
        self.alloc_cached_wb_nosync(size, CachedFamily::Descriptor, |_| PTE_FW_CACHED_RW)
    }

    /// Allocates a CPU-WB, ASC-cached (`PTE_FW_CACHED_RW`) device-lifetime firmware object.
    ///
    /// Callers must keep the object alive until [`Firmware::shutdown`] stops the ASC (or drop it
    /// only on an error path before its `gpu_va` is ever exposed to firmware). Because it never
    /// retires into `cached_retained` while the ASC runs, it bypasses [`FwCachedBudget`] so
    /// ephemeral per-VM descriptors cannot starve persistent Classic engine pipes and managers.
    #[inline(never)]
    pub(crate) fn alloc_fw_obj_wb_fw_cached_device_nosync(&self, size: usize) -> Result<FwObj> {
        self.pool.alloc_nosync(size, PTE_FW_CACHED_RW)
    }

    /// Like [`Self::alloc_fw_obj_wb_fw_cached_device_nosync`], plus an uncached lower GPU alias
    /// (`PTE_GPU_FW_SHARED_RW`) at `lower_gva`.
    #[inline(never)]
    pub(crate) fn alloc_fw_obj_with_lower_wb_fw_cached_device_nosync(
        &self, size: usize, lower_gva: u64,
    ) -> Result<FwObj> {
        let mut obj = self.pool.alloc_nosync(size, PTE_FW_CACHED_RW)?;
        self.uat.map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        Ok(obj)
    }

    pub(crate) fn alloc_sksm_context_page_nosync(&self) -> Result<FwObj> {
        let Some(_) = sksm_context_page_pte(self.spec, 0) else {
            return self.alloc_fw_obj_wc_nosync(SKSM_CTX_SIZE, false);
        };
        let witnessed = self.sksm_control_witnessed();
        let entry = self.pool.inner.lock().take_ctx(witnessed);
        if let Some(entry) = entry {
            return Ok(self.pool.reuse(entry));
        }
        let spec = self.spec;
        self.alloc_cached_wc_nosync(SKSM_CTX_SIZE, CachedFamily::Context, None, |pg| {
            sksm_context_page_pte(spec, pg).unwrap_or(PTE_FW_SHARED_RW)
        })
    }

    #[inline(never)]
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
        self.alloc_cached_wc_nosync(size, CachedFamily::Qrec, None, |pg| {
            render_queue_pte(self.spec, pg)
        })
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_with_lower_wc_fw_cached_nosync(
        &self, size: usize, lower_gva: u64, fw_cached: bool,
    ) -> Result<FwObj> {
        if !fw_cached { return self.alloc_fw_obj_with_lower_wc_nosync(size, lower_gva); }
        self.alloc_cached_wc_nosync(size, CachedFamily::Descriptor, Some(lower_gva), |_| {
            PTE_FW_CACHED_RW
        })
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_with_lower_wc_nosync(
        &self, size: usize, lower_gva: u64,
    ) -> Result<FwObj> {
        let mut obj = self.pool.alloc_raw_wc(size, PTE_GPU_FW_SHARED_RW, false)?;
        self.uat.map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        Ok(obj)
    }

    #[inline(never)]
    pub(crate) fn alloc_fw_obj_with_lower_nosync(
        &self, size: usize, lower_gva: u64,
    ) -> Result<FwObj> {
        let mut obj = self.pool.alloc_nosync(size, PTE_GPU_FW_SHARED_RW)?;
        self.uat.map_lower_fw_pages(lower_gva, &obj.pages, PTE_GPU_FW_SHARED_RW)?;
        obj.lower_va = lower_gva;
        Ok(obj)
    }
}
