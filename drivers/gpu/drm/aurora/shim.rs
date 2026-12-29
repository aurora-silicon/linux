// SPDX-License-Identifier: GPL-2.0-only

//! Safe Rust wrappers around the `shim*.c` FFI glue and pure-Rust core shims.

#[path = "shim/core.rs"]
mod core_shim;

pub(crate) use core_shim::{
    classic_vertex_clustering, coarse_now_ns, cond_resched_or_fatal, display_prepare,
    dma_resv_trylock, mbox_check_lifecycle, mbox_get, mbox_start_cpu, mbox_stop_cpu,
    memory_limits_sysfs_register, memory_sysfs_register, psd_set, rtkit_boot_with_log,
    rtkit_set_rx_util_min, save_crash_log,
    stage_a_sysfs_register, stage_a_sysfs_unregister, stats_sysfs_register, timer_counter,
    timer_freq, warn_render_target,
};

mod pm;
pub(crate) use pm::*;

mod work;

pub(crate) use work::{
    allow_spinlocks, cpu_capacity_bounds, delayed_work_alloc, delayed_work_arm,
    delayed_work_cancel, delayed_work_destroy, delayed_work_mod, hrtimer_alloc, hrtimer_arm,
    hrtimer_cancel, hrtimer_destroy, hrtimer_disable, rt_worker_alloc, rt_worker_destroy,
    work_alloc, work_alloc_rt, work_destroy, work_disable, work_enable, work_flush, work_queue,
    DelayedWorkCtx, HrtimerCtx, WorkCtx,
};
#[allow(unused_imports)]
pub(crate) use work::RtWorkerCtx;
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use work::{max_cap_selftest, mbox_irq_selftest};

mod mem;

pub(crate) use mem::{
    clean_range, clean_range_nodsb, dma_alloc, dma_free, dsb_ld, dsb_st, dsb_sy, flush_inval_range,
    fw_free, gem_reclaim_state, gem_set_ro_mmap, gem_vmap, gem_vunmap, huge_mnt_create,
    mem_headroom, mem_unmap, memremap, pt_alloc, swap_free_bytes, sys_ram_bytes, tlbi_aside1os,
    tlbi_pages_nodsb, tlbi_rvae1os_range_nodsb, tlbi_vmalle1os, uat_cont_enabled, uat_stat_add,
    vma_allow, vma_revoke,
};
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use mem::{
    mem_live, memcg_active, sg_cursor_selftest, sg_seek_index_selftest, uat_stat_get,
    userptr_headroom_selftest,
};

use core::ffi::{c_int, c_uint, c_ulong, c_void};
use kernel::bindings;
use kernel::error::{to_result, Result};
use kernel::mm::{Mm, RssCounter};
use kernel::prelude::*;

mod clpc;
pub(crate) use clpc::{
    clpc_clear_busy, clpc_drained, clpc_idle_reset, clpc_note_submissions, clpc_poke_effort,
    clpc_poke_effort_forced, clpc_poke_seq, clpc_power_cap, clpc_power_cap_level, clpc_profile,
    clpc_quiesce, clpc_repoke_effort, clpc_set_busy_exec, clpc_set_effort, clpc_set_force_full,
    clpc_set_in_flight_cb, clpc_set_light_effort, clpc_set_power_mw, fans_managed, fans_request,
    fans_set_target_offset, feed_qos_alloc, feed_qos_apply, feed_qos_begin_stop, feed_qos_destroy,
    zone_passive, zone_temp, ClpcCtx, ClpcGuard, FeedQosCtx,
};

mod fence;
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) use fence::{backlog_selftest, kept_backlog_dominates, out_keep};
pub(crate) use fence::{
    backlog_kick_raw, fence_is_signaled, fence_leaves, out_compute_waiters, out_keep_lanes,
    out_mark_exported, out_published, out_resolve, out_waiters, signal_draining, Backlog,
    BacklogPool, OutFence, Progress, ProgressTimeline, TimelineNode,
};

mod of;

pub(crate) use of::{
    adt_read_gpu_classic_into, adt_read_gpu_opps, of_read_adt_sram, of_read_aux_opps,
    of_read_chosen_string, of_read_opp_cells, of_read_opps, of_read_u32_array,
    of_read_u32_array_exact, of_read_u32_var, of_read_u64_array_exact, of_read_v27_2_opps,
    pmp_t602x_agx_vote, AdtGpuClassic,
};

macro_rules! opaque_types {
    ($($name:ident),* $(,)?) => {
        $(#[repr(C)] pub(crate) struct $name { _opaque: [u8; 0] })*
    };
}

macro_rules! unsafe_send_sync {
    ($($ty:ident),* $(,)?) => {
        $(
            // SAFETY: kernel handle synchronized by caller/C shim locking.
            unsafe impl Send for $ty {}
            // SAFETY: kernel handle synchronized by caller/C shim locking.
            unsafe impl Sync for $ty {}
        )*
    };
}

macro_rules! shim_pass {
    ($($(#[$attr:meta])* fn $rs:ident => $c:ident($($a:ident: $t:ty),* $(,)?) $(-> $r:ty)?;)*) => {
        #[allow(improper_ctypes)]
        extern "C" { $($(#[$attr])* fn $c($($a: $t),*) $(-> $r)?;)* }
        $(
            $(#[$attr])*
            #[inline]
            #[allow(clippy::too_many_arguments)]
            pub(crate) fn $rs($($a: $t),*) $(-> $r)? {
                // SAFETY: caller upholds C shim preconditions for `$c`.
                unsafe { $c($($a),*) }
            }
        )*
    };
}

opaque_types!(
    AppleMbox, CoolingCtx, FwMemHandle, GemVmapCookie,
);

#[allow(improper_ctypes)]
extern "C" {
    fn aurora_cooling_register(dev: *mut bindings::device, out: *mut *mut CoolingCtx) -> c_int;
    fn aurora_cooling_bind_cdev(
        cooling: *mut CoolingCtx, dev: *mut bindings::device, freqs_mhz: *const u32, rows: u32,
    ) -> c_int;
    fn aurora_cooling_update_load(
        cooling: *mut CoolingCtx, pstate: u32, util_pct: u32, active: bool,
    );
    fn aurora_cooling_clear_load(cooling: *mut CoolingCtx);
    fn aurora_cooling_unregister(cooling: *mut CoolingCtx);
    fn aurora_cooling_has_pmp(cooling: *const CoolingCtx) -> bool;
    fn aurora_cooling_arm_startup(cooling: *mut CoolingCtx) -> bool;
    fn aurora_cooling_startup_poll_ms(cooling: *const CoolingCtx) -> u32;
    fn aurora_cooling_sample(
        cooling: *mut CoolingCtx, now: u64, idle: bool, temperature: *mut i64,
        governor: *mut u32, power: *mut u32, backstop: *mut u32, zone_seq: *mut u64,
        release_mc: *mut i64, hot_mc: *mut i64, critical_mc: *mut i64,
        limits_valid: *mut bool, zone_reconfirm: *mut bool,
    ) -> c_int;
    fn aurora_trace_irq(phase: u8, is_sec: u8, ep: u8, msg: u64);
    fn aurora_trace_publish(
        engine: u8, qid: u32, stamp: u64, fence: *mut bindings::dma_fence, barriers: u8,
    );
    fn aurora_trace_keep(
        uq: u32, qid: u32, engine: u8, index: u32, reason: u8, fence: *mut bindings::dma_fence,
        depth: u32,
    );
    fn aurora_trace_complete(
        qid: u32, stamp: u64, hw_stamp: u64, gpu_start: u64, gpu_end: u64,
        fence: *mut bindings::dma_fence,
    );
    fn aurora_trace_memory_refused(
        bytes: u64,
        used: u64,
        kernel: u64,
        limit: u64,
        device: bool,
        unreclaimable: bool,
        transfer: bool,
    );
    fn aurora_trace_pool_refused(
        req_bytes: u64,
        req_blocks: u32,
        old_bytes: u64,
        arena_used: u64,
        arena_largest_free: u64,
        arena_count: u32,
        render: bool,
        sibling: bool,
        err: i32,
    );
    fn aurora_trace_restore_failed(
        bytes: u64,
        vm_id: u32,
        bounded_reclaim: bool,
        gfp_mask: u32,
        err: i32,
    );
}

shim_pass!(
    fn trace_kick => aurora_trace_kick(phase: u8, qid: u32, count: u32, result: i32);
    fn trace_doorbell => aurora_trace_doorbell(phase: u8, dm: u32, prio: u8, result: i32);
    fn trace_vm_bind_enabled => aurora_trace_vm_bind_enabled() -> bool;
    fn trace_vm_bind => aurora_trace_vm_bind(
        phase: u8, ops: u32, pages: u64, value: u64, result: i32,
    );
    fn trace_complete_enabled => aurora_trace_complete_enabled() -> bool;
);

unsafe_send_sync!(
    ReservedRegion, IoRegion, PinnedPages, MemCgroup, CoolingGuard, UserptrPin,
);

pub(crate) struct ReservedRegion {
    pub(crate) phys: u64,
    pub(crate) size: u64,
    pub(crate) cpu: *mut u8,
    pub(crate) is_wb: bool,
}

impl ReservedRegion {
    pub(crate) fn count(dev: *mut bindings::device) -> usize {
        of::mem_region_count(dev)
    }

    pub(crate) fn bounds_at(dev: *mut bindings::device, idx: usize) -> Result<Option<(u64, u64)>> {
        of::mem_region_bounds_at(dev, idx)
    }

    pub(crate) fn map(dev: *mut bindings::device, name: &CStr) -> Option<Self> {
        let (phys, size, cpu, is_wb) = of::mem_region_map(dev, name)?;
        Some(Self {
            phys,
            size,
            cpu,
            is_wb,
        })
    }
}

impl Drop for ReservedRegion {
    fn drop(&mut self) {
        mem_unmap(self.cpu, self.is_wb);
    }
}

pub(crate) struct IoRegion {
    pub(crate) base: *mut u8,
    pub(crate) phys: u64,
    pub(crate) size: u64,
}

impl IoRegion {
    pub(crate) const NONE: Self = Self {
        base: core::ptr::null_mut(),
        phys: 0,
        size: 0,
    };

    pub(crate) fn ioremap(
        pdev: *mut bindings::platform_device,
        idx: i32,
        name: Option<&CStr>,
    ) -> Option<Self> {
        let mut phys = 0u64;
        let mut size = 0u64;
        let cname = name.map_or(core::ptr::null(), |s| s.as_char_ptr());
        let base = mem::ioremap_res(pdev, idx, cname, &mut phys, &mut size);
        if base.is_null() {
            None
        } else {
            Some(Self {
                base: base.cast::<u8>(),
                phys,
                size,
            })
        }
    }

    #[inline]
    pub(crate) fn read32(&self, off: usize) -> u32 {
        // SAFETY: callers check `off + 4 <= self.size`.
        unsafe { core::ptr::read_volatile(self.base.add(off).cast::<u32>()) }
    }

    #[inline]
    pub(crate) fn write32(&self, off: usize, val: u32) {
        // SAFETY: callers check `off + 4 <= self.size`.
        unsafe { core::ptr::write_volatile(self.base.add(off).cast::<u32>(), val) }
    }
}

impl Drop for IoRegion {
    fn drop(&mut self) {
        if !self.base.is_null() {
            mem::iounmap(self.base.cast::<c_void>());
        }
    }
}

#[inline]
pub(crate) fn cond_resched() {
    let _ = cond_resched_or_fatal();
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum MemMap {
    None,
    WriteBack,
    WriteCombined,
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) struct MemOpts {
    pub(crate) map: MemMap,
    pub(crate) max_order: u32,
    pub(crate) account: bool,
}

const MEM_WC: c_uint = 1 << 0;
const MEM_VMAP: c_uint = 1 << 1;
const MEM_ACCOUNT: c_uint = 1 << 2;

pub(crate) const fn chunk_order(left: usize, cap: u32) -> u32 {
    let mut order = cap;
    while order > 0 && (1usize << order) > left {
        order -= 1;
    }
    order
}

pub(crate) fn fill_chunks(
    pages: usize,
    max_order: u32,
    mut chunk: impl FnMut(u32) -> Result,
) -> Result<usize> {
    let mut cap = max_order;
    let mut left = pages;
    let mut chunks = 0usize;
    while left > 0 {
        let order = chunk_order(left, cap);
        match chunk(order) {
            Ok(()) => {
                left -= 1usize << order;
                chunks += 1;
            }
            Err(e) if e == ENOMEM && order > 0 => cap = order - 1,
            Err(e) => return Err(e),
        }
    }
    Ok(chunks)
}

pub(crate) fn mem_alloc(
    dev: *mut bindings::device,
    size: usize,
    opts: MemOpts,
) -> Option<(*mut u8, KVVec<u64>, *mut FwMemHandle)> {
    let nr_pages = size.div_ceil(crate::chip::PAGE_SIZE);
    if nr_pages == 0 {
        return None;
    }
    let mut pages = KVVec::with_capacity(nr_pages, GFP_KERNEL).ok()?;
    for _ in 0..nr_pages {
        pages.push(0, GFP_KERNEL).ok()?;
    }
    let flags = match opts.map {
        MemMap::None => 0,
        MemMap::WriteBack => MEM_VMAP,
        MemMap::WriteCombined => MEM_VMAP | MEM_WC,
    } | if opts.account { MEM_ACCOUNT } else { 0 };
    let handle = mem::mem_new(dev, nr_pages, flags);
    if handle.is_null() {
        return None;
    }
    let filled = fill_chunks(nr_pages, opts.max_order, |order| {
        to_result(mem::mem_add_chunk(handle, order))
    });
    let mut cpu = core::ptr::null_mut();
    let finished = filled.and_then(|_| {
        to_result(mem::mem_finish(handle, pages.as_mut_ptr(), nr_pages, &mut cpu))
    });
    if finished.is_err() {
        fw_free(handle);
        return None;
    }
    Some((cpu.cast::<u8>(), pages, handle))
}

pub(crate) fn fw_alloc(
    dev: *mut bindings::device,
    size: usize,
) -> Option<(*mut u8, KVVec<u64>, *mut FwMemHandle)> {
    let opts = MemOpts {
        map: MemMap::WriteBack,
        max_order: 0,
        account: false,
    };
    mem_alloc(dev, size, opts)
}

pub(crate) fn fw_alloc_wc(
    dev: *mut bindings::device,
    size: usize,
) -> Option<(*mut u8, KVVec<u64>, *mut FwMemHandle)> {
    let opts = MemOpts {
        map: MemMap::WriteCombined,
        max_order: 0,
        account: false,
    };
    mem_alloc(dev, size, opts)
}

pub(crate) const MEM_CHUNK_MAX_ORDER: u32 = 6;

pub(crate) struct PinnedPages {
    handle: *mut FwMemHandle,
    pages: KVVec<u64>,
    cpu: *mut u8,
}

impl PinnedPages {
    #[inline(never)]
    pub(crate) fn new(dev: *mut bindings::device, size: usize) -> Result<Self> {
        Self::alloc(dev, size, MemMap::None)
    }

    #[inline(never)]
    pub(crate) fn new_mapped(dev: *mut bindings::device, size: usize) -> Result<Self> {
        Self::alloc(dev, size, MemMap::WriteCombined)
    }

    fn alloc(dev: *mut bindings::device, size: usize, map: MemMap) -> Result<Self> {
        let opts = MemOpts {
            map,
            max_order: MEM_CHUNK_MAX_ORDER,
            account: true,
        };
        let (cpu, pages, handle) = mem_alloc(dev, size, opts).ok_or(ENOMEM)?;
        Ok(Self { handle, pages, cpu })
    }

    pub(crate) fn cpu(&self) -> Option<*mut u8> {
        (!self.cpu.is_null()).then_some(self.cpu)
    }

    pub(crate) fn size(&self) -> usize {
        self.pages.len() * crate::chip::PAGE_SIZE
    }

    pub(crate) fn pages(&self) -> &[u64] {
        &self.pages
    }

    pub(crate) fn range(&self, off: usize, len: usize) -> Result<&[u64]> {
        let pg = crate::chip::PAGE_SIZE;
        if off % pg != 0 || len % pg != 0 {
            return Err(EINVAL);
        }
        let end = off.checked_add(len).ok_or(EINVAL)? / pg;
        self.pages.get(off / pg..end).ok_or(EINVAL)
    }

    pub(crate) fn write(&self, off: usize, src: &[u8]) -> Result {
        to_result(mem::mem_write(self.handle, off, src.as_ptr().cast(), src.len()))
    }

    pub(crate) fn zero(&self, off: usize, len: usize) -> Result {
        to_result(mem::mem_write(self.handle, off, core::ptr::null(), len))
    }
}

impl Drop for PinnedPages {
    fn drop(&mut self) {
        fw_free(self.handle);
    }
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn mem_chunk_gfp(order: u32, account: bool) -> [bool; 5] {
    let bits = mem::mem_chunk_gfp_bits(order, account);
    [0, 1, 2, 3, 4].map(|i| bits & (1 << i) != 0)
}

#[inline]
fn fence_wait_inner(fence: *mut bindings::dma_fence, slice_ms: u32, intr: bool) -> Result {
    if fence_is_signaled(fence) {
        return Ok(());
    }
    // SAFETY: the caller holds a reference to `fence`.
    let ret = unsafe {
        bindings::dma_fence_wait_timeout(
            fence,
            intr,
            bindings::__msecs_to_jiffies(slice_ms) as isize,
        )
    };
    match ret {
        r if r < 0 => Err(Error::from_errno(r as i32)),
        0 => Err(EAGAIN),
        _ => Ok(()),
    }
}

#[inline]
pub(crate) fn fence_wait(fence: *mut bindings::dma_fence, slice_ms: u32) -> Result {
    fence_wait_inner(fence, slice_ms, true)
}

#[inline]
pub(crate) fn fence_wait_uninterruptible(fence: *mut bindings::dma_fence, slice_ms: u32) -> Result {
    fence_wait_inner(fence, slice_ms, false)
}

pub(crate) fn fence_stub() -> kernel::dma_fence::Fence {
    // SAFETY: `dma_fence_get_stub` returns a new reference to a static, always-valid fence.
    unsafe { kernel::dma_fence::Fence::from_raw(bindings::dma_fence_get_stub()) }
}

pub(crate) fn fence_context_seqno(fence: *mut bindings::dma_fence) -> (u64, u64) {
    // SAFETY: the caller holds a reference to `fence`.
    unsafe { ((*fence).context, (*fence).seqno) }
}

pub(crate) fn fence_error(fence: *mut bindings::dma_fence) -> i32 {
    // SAFETY: the caller holds a reference to `fence`, which has signalled.
    unsafe { (*fence).error }
}

pub(crate) struct MemCgroup(*mut c_void);

impl MemCgroup {
    pub(crate) fn current() -> Self {
        Self(mem::memcg_get())
    }

    pub(crate) fn charging<T>(&self, f: impl FnOnce() -> T) -> T {
        let old = mem::memcg_enter(self.0);
        let r = f();
        mem::memcg_leave(old);
        r
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn as_ptr(&self) -> *mut c_void {
        self.0
    }
}

impl Drop for MemCgroup {
    fn drop(&mut self) {
        if !self.0.is_null() {
            mem::memcg_put(self.0);
        }
    }
}

#[inline]
pub(crate) fn zero_region(ptr: *mut u8, len: usize, is_wb: bool) {
    if is_wb {
        // SAFETY: caller guarantees `[ptr, ptr + len)` is writable normal WB memory.
        unsafe { core::ptr::write_bytes(ptr, 0, len) };
    } else {
        mem::zero_wc(ptr.cast::<c_void>(), len);
    }
}

static MODULE_RETAINED: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);

pub(crate) fn retain_module() -> Result {
    use core::sync::atomic::Ordering;
    if MODULE_RETAINED.load(Ordering::Acquire) {
        return Ok(());
    }
    if !core_shim::module_try_get() {
        return Err(ENODEV);
    }
    MODULE_RETAINED.store(true, Ordering::Release);
    Ok(())
}

pub(crate) fn timer_ns() -> u64 {
    counter_to_ns(timer_counter(), timer_freq())
}

pub(crate) const fn counter_to_ns(counter: u64, freq: u64) -> u64 {
    const NSEC_PER_SEC: u64 = 1_000_000_000;
    if freq == 0 {
        return 0;
    }
    (counter / freq) * NSEC_PER_SEC + (counter % freq) * NSEC_PER_SEC / freq
}

pub(crate) const fn ns_to_counter(ns: u64, freq: u64) -> u64 {
    const NSEC_PER_SEC: u64 = 1_000_000_000;
    if freq == 0 {
        return 0;
    }
    (ns / NSEC_PER_SEC)
        .saturating_mul(freq)
        .saturating_add((ns % NSEC_PER_SEC).saturating_mul(freq) / NSEC_PER_SEC)
}

pub(crate) struct CoolingSample {
    pub(crate) err: i32,
    pub(crate) temperature: i64,
    pub(crate) governor: u32,
    pub(crate) power: u32,
    pub(crate) backstop: u32,
    pub(crate) zone_seq: u64,
    pub(crate) release_mc: i64,
    pub(crate) hot_mc: i64,
    pub(crate) critical_mc: i64,
    pub(crate) limits_valid: bool,
    pub(crate) zone_reconfirm: bool,
}

pub(crate) struct CoolingGuard(*mut CoolingCtx);

impl CoolingGuard {
    pub(crate) fn register(dev: *mut bindings::device) -> Result<Self> {
        let mut ctx = core::ptr::null_mut();
        // SAFETY: `dev` is a valid platform device pointer during probe.
        to_result(unsafe { aurora_cooling_register(dev, &mut ctx) })?;
        Ok(Self(ctx))
    }

    /// Registers the thermal cooling device. `freqs_mhz[s]` is p-state `s`'s frequency (row 0
    /// unused); with it the device gets a power model from the GPU OPP table.
    pub(crate) fn bind_cdev(&self, dev: *mut bindings::device, freqs_mhz: &[u32]) -> Result {
        if self.0.is_null() {
            return Ok(());
        }
        // SAFETY: `self.0` and `dev` are live during probe; `freqs_mhz` is valid for its length.
        to_result(unsafe {
            aurora_cooling_bind_cdev(self.0, dev, freqs_mhz.as_ptr(), freqs_mhz.len() as u32)
        })
    }

    #[inline]
    pub(crate) fn raw(&self) -> *mut CoolingCtx {
        self.0
    }
}

impl Drop for CoolingGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was returned by `aurora_cooling_register`.
            unsafe { aurora_cooling_unregister(self.0) };
            self.0 = core::ptr::null_mut();
        }
    }
}

/// Feeds the published p-state and the governor's load to the cooling device's power model.
#[inline]
pub(crate) fn cooling_update_load(ctx: *mut CoolingCtx, pstate: u32, util_pct: u32, active: bool) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is a live `CoolingCtx`; the callee only stores atomics.
    unsafe { aurora_cooling_update_load(ctx, pstate, util_pct, active) }
}

/// Tells the cooling device's power model the GPU draws no load (after a fail-stop).
#[inline]
pub(crate) fn cooling_clear_load(ctx: *mut CoolingCtx) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is a live `CoolingCtx`; the callee only stores atomics.
    unsafe { aurora_cooling_clear_load(ctx) }
}

#[inline]
pub(crate) fn cooling_has_pmp(ctx: *const CoolingCtx) -> bool {
    // SAFETY: `ctx` is null or a live `CoolingCtx`.
    unsafe { aurora_cooling_has_pmp(ctx) }
}

#[inline]
pub(crate) fn cooling_arm_startup(ctx: *mut CoolingCtx) -> bool {
    // SAFETY: `ctx` is null or a live `CoolingCtx`.
    unsafe { aurora_cooling_arm_startup(ctx) }
}

#[inline]
pub(crate) fn cooling_startup_poll_ms(ctx: *const CoolingCtx) -> u32 {
    // SAFETY: `ctx` is null or a live `CoolingCtx`.
    unsafe { aurora_cooling_startup_poll_ms(ctx) }
}

#[inline]
pub(crate) fn cooling_sample(ctx: *mut CoolingCtx, now: u64, idle: bool) -> CoolingSample {
    let mut temperature = 0i64;
    let mut governor = 0u32;
    let mut power = 0u32;
    let mut backstop = 0u32;
    let mut zone_seq = 0u64;
    let mut release_mc = 0i64;
    let mut hot_mc = 0i64;
    let mut critical_mc = 0i64;
    let mut limits_valid = false;
    let mut zone_reconfirm = false;
    // SAFETY: `ctx` is null or a live `CoolingCtx` serialized by caller's lock.
    let err = unsafe {
        aurora_cooling_sample(
            ctx, now, idle, &mut temperature, &mut governor, &mut power, &mut backstop,
            &mut zone_seq, &mut release_mc, &mut hot_mc, &mut critical_mc,
            &mut limits_valid, &mut zone_reconfirm,
        )
    };
    CoolingSample {
        err, temperature, governor, power, backstop, zone_seq,
        release_mc, hot_mc, critical_mc, limits_valid, zone_reconfirm,
    }
}

/// The pages of a `GEM_USERPTR` object, pinned long-term in the creating process and DMA-mapped.
///
/// The pages count in the process's `pinned_vm` and, for the OOM killer, in its `MM_SHMEMPAGES`
/// for as long as they are pinned: long-term pinned file pages cannot be evicted even when no CPU
/// page table maps them (never faulted in, or unmapped by reclaim), and pinned anonymous pages
/// outlive their VMA, so without this a process holding gigabytes of them scores only its mapped
/// RSS in `oom_badness()` and the OOM killer picks the compositor instead. Pages the process also
/// maps count twice while mapped, on purpose: the pinner must be the one the OOM killer picks.
pub(crate) struct UserptrPin {
    pub(crate) dev: *mut bindings::device,
    pub(crate) pages: *mut *mut bindings::page,
    pub(crate) nr_pages: c_ulong,
    /// Pages among `pages` accounted with `si_mem_account_pinned_file_pages()`.
    file_pages: c_ulong,
    pub(crate) sgt: *mut bindings::sg_table,
    pub(crate) readonly: bool,
    /// The creating process's mm, held by `mmgrab()` until the pages are uncharged and unpinned.
    mm: *mut bindings::mm_struct,
    /// Opaque `CONFIG_MM_SUBPAGE` fragment pin handle, or null for native-page pins.
    frags: *mut c_void,
}

impl UserptrPin {
    pub(crate) fn pin(
        dev: *mut bindings::device, userptr: u64, size: u64, readonly: bool,
    ) -> Result<Self> {
        let mut pages = core::ptr::null_mut();
        let mut nr_pages = 0;
        let mut file_pages = 0;
        let mut sgt = core::ptr::null_mut();
        let mut mm = core::ptr::null_mut();
        let mut frags = core::ptr::null_mut();
        mem::userptr_pin(
            dev,
            userptr,
            size,
            readonly,
            &mut pages,
            &mut nr_pages,
            &mut file_pages,
            &mut sgt,
            &mut mm,
            &mut frags,
        )?;
        let this = Self {
            dev,
            pages,
            nr_pages,
            file_pages,
            sgt,
            readonly,
            mm,
            frags,
        };
        this.charge_rss(true);
        Ok(this)
    }

    /// Adds the pinned pages to the owning mm's `MM_SHMEMPAGES` (`held`) or takes them off again.
    fn charge_rss(&self, held: bool) {
        // `nr_pages` is at most `INT_MAX` (`aurora_shim_userptr_pin`).
        let pages = self.nr_pages as isize;
        // SAFETY: `mm` was returned by `aurora_shim_userptr_pin` with an `mmgrab()` reference,
        // dropped only by `aurora_shim_userptr_unpin`, which keeps it and its counters alive.
        let mm = unsafe { Mm::from_raw(self.mm) };
        mm.add_rss_counter(RssCounter::Shmem, if held { pages } else { -pages });
    }
}

impl Drop for UserptrPin {
    fn drop(&mut self) {
        // Uncharged before the unpin drops the `mmgrab()` reference: `__mmdrop()` reports a
        // counter left non-zero.
        self.charge_rss(false);
        mem::userptr_unpin(
            self.dev,
            self.pages,
            self.nr_pages,
            self.file_pages,
            self.sgt,
            self.readonly,
            self.mm,
            self.frags,
        );
    }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct SgCursor {
    sg: *mut bindings::scatterlist,
    left: c_uint,
    off: u64,
}

/// Lazy O(log n) cumulative segment-end seek cache for a BO's sg_table (shim.c
/// `struct aurora_sg_seek_cache`, linux#5438).
#[repr(C)]
pub(crate) struct SgSeekCache {
    sgt: *mut bindings::sg_table,
    sgs: *mut *mut bindings::scatterlist,
    ends: *mut u64,
    nents: c_uint,
    indexed: c_uint,
    prefix_bytes: u64,
    total_bytes: u64,
    nonzero_seeks: u8,
    backing_gen: u64,
}

// SAFETY: Access is serialized by the owning BO's mutex; raw pointers are only dereferenced
// against a live `sg_table` lease or freed on `Drop`.
unsafe impl Send for SgSeekCache {}

impl SgSeekCache {
    pub(crate) const fn new() -> Self {
        Self {
            sgt: core::ptr::null_mut(),
            sgs: core::ptr::null_mut(),
            ends: core::ptr::null_mut(),
            nents: 0,
            indexed: 0,
            prefix_bytes: 0,
            total_bytes: 0,
            nonzero_seeks: 0,
            backing_gen: 0,
        }
    }

    /// A cursor at page `start` of `sgt`. `backing_gen` names the owner's backing: an index
    /// built for another generation is dropped, even when a rebuilt table reuses the address.
    pub(crate) fn cursor(
        &mut self,
        sgt: *mut bindings::sg_table,
        backing_gen: u64,
        start: usize,
        count: usize,
    ) -> Result<SgCursor> {
        let mut c = SgCursor {
            sg: core::ptr::null_mut(),
            left: 0,
            off: 0,
        };
        to_result(mem::sg_cursor_init_indexed(
            &mut c,
            self,
            sgt,
            backing_gen,
            start,
            count,
        ))?;
        Ok(c)
    }
}

impl Drop for SgSeekCache {
    fn drop(&mut self) {
        mem::sg_seek_cache_free(self);
    }
}

pub(crate) fn sg_fill(c: &mut SgCursor, out: &mut [u64]) {
    mem::sg_cursor_fill(c, out);
}

#[derive(Copy, Clone, Debug)]
pub(crate) struct RenderTargetBytes {
    pub(crate) tilemap: u64,
    pub(crate) record: u64,
    pub(crate) tpc: u64,
    pub(crate) need: u64,
    pub(crate) avail: u64,
}

#[inline]
pub(crate) fn trace_irq(phase: u8, is_sec: bool, ep: u8, msg: u64) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe { aurora_trace_irq(phase, u8::from(is_sec), ep, msg) };
}

#[inline]
pub(crate) fn trace_publish(
    engine: u8, qid: u32, stamp: u64, fence: &kernel::dma_fence::Fence, barriers: u8,
) {
    let raw = kernel::dma_fence::RawDmaFence::raw(fence);
    // SAFETY: `raw` is a live `dma_fence` the caller holds a reference to for this call.
    unsafe { aurora_trace_publish(engine, qid, stamp, raw, barriers) };
}

#[inline]
pub(crate) fn trace_keep(
    uq: u32, qid: u32, engine: u8, index: u32, reason: u8,
    fence: Option<&kernel::dma_fence::Fence>, depth: u32,
) {
    let raw = fence.map_or(core::ptr::null_mut(), kernel::dma_fence::RawDmaFence::raw);
    // SAFETY: `raw` is null or a live `dma_fence` the caller holds a reference to for this call.
    unsafe { aurora_trace_keep(uq, qid, engine, index, reason, raw, depth) };
}

#[inline]
pub(crate) fn trace_complete(
    qid: u32, stamp: u64, hw_stamp: u64, gpu_start: u64, gpu_end: u64,
    fence: Option<&kernel::dma_fence::Fence>,
) {
    let raw = fence.map_or(core::ptr::null_mut(), |f| {
        kernel::dma_fence::RawDmaFence::raw(f)
    });
    // SAFETY: `raw` is either null or a live `dma_fence` reference held by the caller.
    unsafe { aurora_trace_complete(qid, stamp, hw_stamp, gpu_start, gpu_end, raw) };
}

#[inline]
pub(crate) fn trace_memory_refused(
    bytes: u64,
    used: u64,
    kernel: u64,
    limit: u64,
    device: bool,
    unreclaimable: bool,
    transfer: bool,
) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe {
        aurora_trace_memory_refused(
            bytes,
            used,
            kernel,
            limit,
            device,
            unreclaimable,
            transfer,
        );
    }
}

#[inline]
#[allow(clippy::too_many_arguments)]
pub(crate) fn trace_pool_refused(
    req_bytes: u64,
    req_blocks: u32,
    old_bytes: u64,
    arena_used: u64,
    arena_largest_free: u64,
    arena_count: u32,
    render: bool,
    sibling: bool,
    err: i32,
) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe {
        aurora_trace_pool_refused(
            req_bytes,
            req_blocks,
            old_bytes,
            arena_used,
            arena_largest_free,
            arena_count,
            render,
            sibling,
            err,
        );
    }
}

#[inline]
pub(crate) fn trace_restore_failed(
    bytes: u64,
    vm_id: u32,
    bounded_reclaim: bool,
    gfp_mask: u32,
    err: i32,
) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe {
        aurora_trace_restore_failed(bytes, vm_id, bounded_reclaim, gfp_mask, err);
    }
}

pub(crate) type StageAShowFn = unsafe extern "C" fn(*mut c_void, *mut u8, usize) -> isize;
pub(crate) type StageAStoreFn = unsafe extern "C" fn(*mut c_void, *const u8, usize) -> i32;
