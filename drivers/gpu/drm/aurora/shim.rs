// SPDX-License-Identifier: GPL-2.0-only

//! Safe Rust wrappers around the minimal `shim.c` FFI glue.

use core::ffi::{c_char, c_int, c_uint, c_ulong, c_void};
use kernel::bindings;
use kernel::error::{from_err_ptr, to_result, Result};
use kernel::prelude::*;

#[repr(C)]
pub(crate) struct PmCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct AppleMbox {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct ClpcCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct CoolingCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct FeedQosCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct FwMemHandle {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct RtWorkerCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct WorkCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct DelayedWorkCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct HrTimerCtx {
    _opaque: [u8; 0],
}

#[repr(C)]
pub(crate) struct GemVmapCookie {
    _opaque: [u8; 0],
}

#[allow(improper_ctypes)]
extern "C" {
    fn aurora_shim_pm_attach(
        dev: *mut bindings::device,
        is_classic: bool,
        prepare_pmp: bool,
    ) -> *mut PmCtx;
    fn aurora_shim_pm_post_fw_ready(ctx: *mut PmCtx);
    fn aurora_shim_set_auto_pm(dev: *mut bindings::device, enable: bool) -> c_int;
    fn aurora_shim_sleep_pd_init(dev: *mut bindings::device) -> i32;
    fn aurora_shim_sleep_pd_suspend_noirq_hold(
        dev: *mut bindings::device,
        hold_firmware: bool,
    ) -> i32;
    fn aurora_shim_sleep_pd_resume_noirq_release(dev: *mut bindings::device) -> i32;
    fn aurora_shim_pm_suspend_via_firmware() -> bool;
    fn aurora_shim_pm_resume_via_firmware() -> bool;
    fn aurora_shim_pm_dark_wake() -> bool;
    fn aurora_shim_sleep_resume_count() -> u64;
    fn aurora_shim_g16_tvm_enable(dev: *mut bindings::device) -> i32;
    fn aurora_shim_g16_hold_for_snapshot(dev: *mut bindings::device) -> i32;
    fn aurora_shim_sleep_power_lower(dev: *mut bindings::device) -> i32;
    fn aurora_shim_sleep_power_raise(dev: *mut bindings::device, saved: u32) -> i32;
    fn aurora_shim_sleep_power_auto_on(dev: *mut bindings::device, saved: u32) -> i32;
    fn aurora_shim_rtkit_sleep_return(rtk: *mut bindings::apple_rtkit, cpu: *mut u8) -> i32;
    fn aurora_shim_stage_a_supported(
        dev: *mut bindings::device,
        classic: bool,
        peers: *const SleepPeer,
    ) -> bool;
    fn aurora_shim_g17_pmp_restore(dev: *mut bindings::device) -> i32;
    fn aurora_shim_clpc_quiesce(ctx: *mut ClpcCtx);
    fn aurora_shim_stage_a_sysfs_unregister(dev: *mut bindings::device);
    fn aurora_shim_sleep_commit_prepare(
        dev: *mut bindings::device,
        peers: *const SleepPeer,
        bridge: *mut u8,
        gating: *mut u8,
    ) -> *mut c_void;
    fn aurora_shim_sleep_commit_finish(
        ptr: *mut c_void,
        saved: *mut u32,
        ok_out: *mut bool,
    ) -> bool;
    fn aurora_shim_stage_a_sysfs_register(
        dev: *mut bindings::device,
        ctx: *mut c_void,
        show: StageAShowFn,
        store: StageAStoreFn,
    ) -> i32;
    fn aurora_shim_pm_detach(ctx: *mut PmCtx);
    fn aurora_shim_of_mem_region(
        dev: *mut bindings::device,
        name: *const c_char,
        phys_out: *mut u64,
        size_out: *mut u64,
        cpu_out: *mut *mut c_void,
        is_wb_out: *mut bool,
    ) -> c_int;
    fn aurora_shim_memremap(phys: u64, size: usize, is_wb: bool) -> *mut c_void;
    fn aurora_shim_mem_unmap(cpu: *mut c_void, is_wb: bool);
    fn aurora_shim_ioremap_res(
        pdev: *mut bindings::platform_device,
        idx: c_int,
        name: *const c_char,
        phys_out: *mut u64,
        size_out: *mut u64,
    ) -> *mut c_void;
    fn aurora_shim_iounmap(base: *mut c_void);
    fn aurora_shim_dma_alloc(
        dev: *mut bindings::device,
        size: usize,
        dma_out: *mut u64,
    ) -> *mut c_void;
    fn aurora_shim_pt_alloc(dev: *mut bindings::device, dma_out: *mut u64) -> *mut c_void;
    fn aurora_shim_dma_free(dev: *mut bindings::device, size: usize, cpu: *mut c_void, dma: u64);
    fn aurora_shim_cond_resched_or_fatal() -> bool;
    fn aurora_shim_mem_new(
        dev: *mut bindings::device,
        nr_pages: usize,
        flags: c_uint,
    ) -> *mut FwMemHandle;
    fn aurora_shim_mem_add_chunk(handle: *mut FwMemHandle, order: c_uint) -> c_int;
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_shim_mem_chunk_gfp_bits(order: c_uint, account: bool) -> c_uint;
    fn aurora_shim_mem_finish(
        handle: *mut FwMemHandle,
        pages_out: *mut u64,
        max_pages: usize,
        cpu_out: *mut *mut c_void,
    ) -> c_int;
    fn aurora_shim_mem_write(
        handle: *mut FwMemHandle,
        off: usize,
        src: *const c_void,
        len: usize,
    ) -> c_int;
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_shim_mem_live() -> core::ffi::c_long;
    fn aurora_shim_fw_free(handle: *mut FwMemHandle);
    fn aurora_shim_rt_worker_alloc() -> *mut RtWorkerCtx;
    fn aurora_shim_rt_worker_destroy(rt_worker: *mut RtWorkerCtx);
    fn aurora_shim_work_alloc(
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
    ) -> *mut WorkCtx;
    fn aurora_shim_work_alloc_rt(
        rt_worker: *mut RtWorkerCtx,
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
    ) -> *mut WorkCtx;
    fn aurora_shim_work_queue(work_ctx: *mut WorkCtx) -> bool;
    fn aurora_shim_work_disable(work_ctx: *mut WorkCtx);
    fn aurora_shim_work_flush(work_ctx: *mut WorkCtx);
    fn aurora_shim_work_enable(work_ctx: *mut WorkCtx);
    fn aurora_shim_work_destroy(work_ctx: *mut WorkCtx);
    fn aurora_shim_delayed_work_alloc(
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
    ) -> *mut DelayedWorkCtx;
    fn aurora_shim_delayed_work_arm(dwork_ctx: *mut DelayedWorkCtx, delay_ms: c_uint) -> bool;
    fn aurora_shim_delayed_work_mod(dwork_ctx: *mut DelayedWorkCtx, delay_ms: c_uint) -> bool;
    fn aurora_shim_delayed_work_cancel(dwork_ctx: *mut DelayedWorkCtx);
    fn aurora_shim_delayed_work_destroy(dwork_ctx: *mut DelayedWorkCtx);
    fn aurora_shim_hrtimer_alloc(
        fn_cb: unsafe extern "C" fn(*mut c_void) -> bool,
        ctx: *mut c_void,
        period_ns: u64,
    ) -> *mut HrTimerCtx;
    fn aurora_shim_hrtimer_arm(hrtimer_ctx: *mut HrTimerCtx);
    fn aurora_shim_hrtimer_cancel(hrtimer_ctx: *mut HrTimerCtx);
    fn aurora_shim_hrtimer_destroy(hrtimer_ctx: *mut HrTimerCtx);
    fn aurora_shim_gem_vmap(
        obj: *mut bindings::drm_gem_object,
        cookie_out: *mut *mut GemVmapCookie,
    ) -> *mut c_void;
    fn aurora_shim_gem_vunmap(obj: *mut bindings::drm_gem_object, cookie: *mut GemVmapCookie);
    fn aurora_shim_clean_range(addr: *const c_void, len: usize);
    fn aurora_shim_clean_range_nodsb(addr: *const c_void, len: usize);
    fn aurora_shim_flush_inval_range(addr: *const c_void, len: usize);
    fn aurora_shim_dsb_sy();
    fn aurora_shim_dsb_ld();
    fn aurora_shim_fence_is_signaled(fence: *mut bindings::dma_fence) -> bool;
    fn aurora_shim_fence_leaves(
        head: *mut bindings::dma_fence,
        out: *mut *mut bindings::dma_fence,
        capacity: i32,
    ) -> i32;
    fn aurora_shim_out_alloc() -> *mut c_void;
    fn aurora_shim_out_free(prealloc: *mut c_void);
    fn aurora_shim_out_init(prealloc: *mut c_void, error: c_int) -> *mut bindings::dma_fence;
    fn aurora_shim_out_resolve(
        fence: *mut bindings::dma_fence,
        fences: *const *mut bindings::dma_fence,
        count: u32,
        error: c_int,
    );
    fn aurora_shim_out_arm(
        prealloc: *mut c_void,
        fences: *const *mut bindings::dma_fence,
        count: u32,
        error: c_int,
    ) -> *mut bindings::dma_fence;
    fn aurora_shim_out_keep(fence: *mut bindings::dma_fence, vm: u32, backlog: u64, seq: u64);
    fn aurora_shim_out_published(
        fence: *mut bindings::dma_fence,
        vm: u32,
    ) -> *mut bindings::dma_fence;
    fn aurora_shim_timeline_alloc(completed_ptr: *mut u64) -> *mut c_void;
    fn aurora_shim_timeline_detach(timeline: *mut c_void);
    fn aurora_shim_timeline_node_alloc() -> *mut c_void;
    fn aurora_shim_timeline_node_free(node: *mut c_void);
    #[cfg(CONFIG_KUNIT)]
    fn aurora_shim_timeline_arm(
        timeline: *mut c_void,
        node: *mut c_void,
        fence: *mut bindings::dma_fence,
        point: u64,
    );
    fn aurora_shim_timeline_arm_syncobj(
        timeline: *mut c_void,
        node: *mut c_void,
        syncobj: *mut bindings::drm_syncobj,
        fence: *mut bindings::dma_fence,
        point: u64,
    );
    fn aurora_shim_backlog_alloc(
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
        util_min: u32,
    ) -> *mut c_void;
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_shim_backlog_selftest(
        cpus: *mut c_int,
        policy: *mut c_int,
        prio: *mut c_int,
        online: *mut c_int,
    ) -> c_int;
    fn aurora_shim_backlog_kick(backlog: *mut c_void);
    fn aurora_shim_backlog_arm(
        backlog: *mut c_void,
        slot: u32,
        fence: *mut bindings::dma_fence,
    ) -> bool;
    fn aurora_shim_backlog_stop(backlog: *mut c_void);
    fn aurora_shim_backlog_free(backlog: *mut c_void);
    fn aurora_shim_progress_alloc() -> *mut c_void;
    fn aurora_shim_progress_observe(progress: *mut c_void) -> u64;
    fn aurora_shim_progress_wait(
        progress: *mut c_void,
        observed: u64,
        slice_ns: u64,
        out: *mut *mut bindings::dma_fence,
    ) -> c_int;
    fn aurora_shim_progress_notify(progress: *mut c_void);
    fn aurora_shim_progress_free(progress: *mut c_void);
    fn aurora_shim_memcg_get() -> *mut c_void;
    fn aurora_shim_memcg_put(memcg: *mut c_void);
    fn aurora_shim_memcg_enter(memcg: *mut c_void) -> *mut c_void;
    fn aurora_shim_memcg_leave(old: *mut c_void);
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_shim_memcg_active() -> *mut c_void;
    fn aurora_shim_signal_draining(fences: *mut *mut bindings::dma_fence, n: c_uint);
    fn aurora_shim_tlbi_vmalle1os();
    fn aurora_shim_tlbi_aside1os(asid: u32);
    fn aurora_shim_tlbi_rvae1os_range(asid: u32, va: u64, size: u64);
    fn aurora_shim_tlbi_pages(asid: u32, va: u64, size: u64);
    fn aurora_shim_zero_wc(ptr: *mut c_void, len: usize);
    fn aurora_shim_mbox_get(dev: *mut bindings::device, idx: c_int) -> *mut AppleMbox;
    fn aurora_shim_mbox_start_cpu(mbox: *mut AppleMbox) -> c_int;
    fn aurora_shim_mbox_stop_cpu(mbox: *mut AppleMbox) -> bool;
    fn aurora_shim_rtkit_boot_with_log(
        rtk: *mut bindings::apple_rtkit,
        log_msg: u64,
        shmem_ready: *const core::sync::atomic::AtomicI32,
        crashed: *const core::sync::atomic::AtomicI32,
    ) -> c_int;
    fn aurora_shim_sys_ram_bytes() -> u64;
    fn aurora_shim_timer_freq() -> u64;
    fn aurora_shim_timer_counter() -> u64;
    fn aurora_shim_of_read_u32_array(
        dev: *mut bindings::device,
        prop: *const c_char,
        out: *mut u32,
        count: usize,
    ) -> c_int;
    fn aurora_shim_of_read_opps(
        dev: *mut bindings::device,
        freq_mhz: *mut u32,
        volt_mv: *mut u32,
        sram_mv: *mut u32,
        volt1_mv: *mut u32,
        sram1_mv: *mut u32,
        lanes_out: *mut u32,
        max_count: usize,
    ) -> c_int;
    fn aurora_shim_of_read_aux_opps(
        dev: *mut bindings::device,
        freq_mhz: *mut u32,
        volt0_mv: *mut u32,
        volt1_mv: *mut u32,
        sram_floor_mv_out: *mut u32,
        lanes_out: *mut u32,
        max_count: usize,
    ) -> c_int;
    fn aurora_shim_of_read_opp_cells(
        dev: *mut bindings::device,
        table: *const c_char,
        hz: *mut u64,
        core_uv: *mut u32,
        sram_uv: *mut u32,
        cells: *mut u32,
        sram_cells: *mut u32,
        max_cells: usize,
        max_count: usize,
    ) -> c_int;
    fn aurora_shim_adt_read_gpu_opps(
        freq_mhz: *mut u32,
        aux_freq_mhz: *mut u32,
        volt_mv: *mut u32,
        sram_mv: *mut u32,
        max_count: usize,
    ) -> c_int;
    fn aurora_shim_clpc_get(dev: *mut bindings::device, out: *mut *mut ClpcCtx) -> c_int;
    fn aurora_shim_clpc_has_gpu(ctx: *const ClpcCtx) -> bool;
    fn aurora_shim_clpc_power_cap_level(ctx: *const ClpcCtx, max_level: *mut u32) -> u32;
    fn aurora_shim_clpc_set_effort(ctx: *mut ClpcCtx, effort_ptr: *mut c_void);
    fn aurora_shim_clpc_poke(ctx: *mut ClpcCtx);
    fn aurora_shim_clpc_set_power_mw(ctx: *mut ClpcCtx, power_mw: u32);
    fn aurora_shim_clpc_power_cap(ctx: *mut ClpcCtx) -> u32;
    fn aurora_shim_zone_temp(name: *const c_char, temp: *mut c_int) -> c_int;
    fn aurora_shim_zone_passive(name: *const c_char, temp: *mut c_int) -> c_int;
    fn aurora_shim_fans_request(
        dev: *mut bindings::device,
        permille: c_uint,
        min_step_rpm: c_uint,
    ) -> c_int;
    fn aurora_shim_clpc_put(ctx: *mut ClpcCtx);
    fn aurora_cooling_register(dev: *mut bindings::device, out: *mut *mut CoolingCtx) -> c_int;
    fn aurora_cooling_bind_cdev(cooling: *mut CoolingCtx, dev: *mut bindings::device) -> c_int;
    fn aurora_cooling_unregister(cooling: *mut CoolingCtx);
    fn aurora_cooling_has_pmp(cooling: *const CoolingCtx) -> bool;
    fn aurora_cooling_arm_startup(cooling: *mut CoolingCtx) -> bool;
    fn aurora_cooling_startup_poll_ms(cooling: *const CoolingCtx) -> u32;
    fn aurora_cooling_sample(
        cooling: *mut CoolingCtx,
        now: u64,
        idle: bool,
        temperature: *mut i64,
        governor: *mut u32,
        power: *mut u32,
        backstop: *mut u32,
        zone_seq: *mut u64,
        release_mc: *mut i64,
        hot_mc: *mut i64,
        critical_mc: *mut i64,
        limits_valid: *mut bool,
        zone_reconfirm: *mut bool,
    ) -> c_int;
    fn aurora_shim_feed_qos_alloc(floor_pct: c_uint) -> *mut FeedQosCtx;
    fn aurora_shim_feed_qos_apply(ctx: *mut FeedQosCtx, enabled: bool) -> bool;
    fn aurora_shim_feed_qos_begin_stop(ctx: *mut FeedQosCtx);
    fn aurora_shim_feed_qos_destroy(ctx: *mut FeedQosCtx);
    fn aurora_shim_rtkit_set_rx_util_min(
        rtk: *mut bindings::apple_rtkit,
        util_min: c_int,
    ) -> c_int;
    fn aurora_shim_cpu_capacity_bounds(max_non_top_out: *mut u32, top_out: *mut u32);
    fn aurora_shim_module_try_get() -> bool;
    fn aurora_shim_userptr_pin(
        dev: *mut bindings::device,
        userptr: u64,
        size: u64,
        readonly: bool,
        pages_out: *mut *mut *mut bindings::page,
        nr_pages_out: *mut c_ulong,
        sgt_out: *mut *mut bindings::sg_table,
        mm_out: *mut *mut bindings::mm_struct,
    ) -> c_int;
    fn aurora_shim_userptr_unpin(
        dev: *mut bindings::device,
        pages: *mut *mut bindings::page,
        nr_pages: c_ulong,
        sgt: *mut bindings::sg_table,
        readonly: bool,
        mm: *mut bindings::mm_struct,
    );
    fn aurora_shim_sg_cursor_init(
        c: *mut SgCursor,
        sgt: *mut bindings::sg_table,
        start: usize,
        count: usize,
    ) -> c_int;
    fn aurora_shim_sg_cursor_fill(c: *mut SgCursor, out: *mut u64, n: usize);
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_shim_sg_cursor_selftest() -> c_int;
    fn aurora_shim_gem_set_ro_mmap(obj: *mut bindings::drm_gem_object);
    fn aurora_shim_vma_allow(
        obj: *mut bindings::drm_gem_object,
        file: *mut bindings::drm_file,
    ) -> c_int;
    fn aurora_shim_vma_revoke(obj: *mut bindings::drm_gem_object, file: *mut bindings::drm_file);
    fn aurora_shim_warn_render_target(
        dev: *mut bindings::device,
        err: c_int,
        width: u32,
        height: u32,
        layers: u32,
        samples: u32,
        utile_w: u32,
        utile_h: u32,
        tilemap: u64,
        record: u64,
        tpc: u64,
        need: u64,
        avail: u64,
    );
    fn aurora_trace_kick(phase: u8, qid: u32, count: u32, result: i32);
    fn aurora_trace_doorbell(phase: u8, dm: u32, prio: u8, result: i32);
    fn aurora_trace_irq(phase: u8, is_sec: u8, ep: u8, msg: u64);
    fn aurora_trace_publish(
        engine: u8,
        qid: u32,
        stamp: u64,
        fence: *mut bindings::dma_fence,
        barriers: u8,
    );
    fn aurora_trace_keep(
        uq: u32,
        qid: u32,
        engine: u8,
        index: u32,
        reason: u8,
        fence: *mut bindings::dma_fence,
        depth: u32,
    );
    fn aurora_trace_vm_bind_enabled() -> bool;
    fn aurora_trace_vm_bind(phase: u8, ops: u32, pages: u64, value: u64, result: i32);
    fn aurora_trace_complete_enabled() -> bool;
    fn aurora_trace_complete(
        qid: u32,
        stamp: u64,
        hw_stamp: u64,
        gpu_start: u64,
        gpu_end: u64,
        fence: *mut bindings::dma_fence,
    );
}

pub(crate) struct PmGuard(*mut PmCtx);

// SAFETY: `PmCtx` is only dropped during device teardown after all active users stop.
unsafe impl Send for PmGuard {}
// SAFETY: `PmCtx` is immutable while held.
unsafe impl Sync for PmGuard {}

impl PmGuard {
    pub(crate) fn attach(
        dev: *mut bindings::device,
        is_classic: bool,
        prepare_pmp: bool,
    ) -> Result<Self> {
        // SAFETY: `dev` is a valid platform device pointer during probe.
        let p = from_err_ptr(unsafe { aurora_shim_pm_attach(dev, is_classic, prepare_pmp) })?;
        Ok(Self(p))
    }

    pub(crate) fn post_fw_ready(&self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` is live until `Drop`.
            unsafe { aurora_shim_pm_post_fw_ready(self.0) };
        }
    }
}

impl Drop for PmGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was returned by `aurora_shim_pm_attach`.
            unsafe { aurora_shim_pm_detach(self.0) };
        }
    }
}

pub(crate) struct ReservedRegion {
    pub(crate) phys: u64,
    pub(crate) size: u64,
    pub(crate) cpu: *mut u8,
    pub(crate) is_wb: bool,
}

// SAFETY: Reserved memory carveouts are device-lifetime mappings synchronized explicitly.
unsafe impl Send for ReservedRegion {}
// SAFETY: Reserved memory carveouts are synchronized by UAT/firmware ownership rules.
unsafe impl Sync for ReservedRegion {}

impl ReservedRegion {
    pub(crate) fn map(dev: *mut bindings::device, name: &CStr) -> Option<Self> {
        let mut phys = 0u64;
        let mut size = 0u64;
        let mut cpu = core::ptr::null_mut();
        let mut is_wb = false;
        // SAFETY: `dev` and `name` are valid; output pointers are valid stack locals.
        let ret = unsafe {
            aurora_shim_of_mem_region(
                dev,
                name.as_char_ptr(),
                &mut phys,
                &mut size,
                &mut cpu,
                &mut is_wb,
            )
        };
        if ret == 0 && !cpu.is_null() {
            Some(Self {
                phys,
                size,
                cpu: cpu.cast::<u8>(),
                is_wb,
            })
        } else {
            None
        }
    }
}

impl Drop for ReservedRegion {
    fn drop(&mut self) {
        if !self.cpu.is_null() {
            // SAFETY: `self.cpu` was returned by `aurora_shim_of_mem_region`.
            unsafe { aurora_shim_mem_unmap(self.cpu.cast::<c_void>(), self.is_wb) };
        }
    }
}

pub(crate) struct IoRegion {
    pub(crate) base: *mut u8,
    pub(crate) phys: u64,
    pub(crate) size: u64,
}

// SAFETY: MMIO mapping lives for the platform device binding and uses volatile accesses.
unsafe impl Send for IoRegion {}
// SAFETY: Volatile MMIO reads/writes to distinct registers are synchronized by callers.
unsafe impl Sync for IoRegion {}

impl IoRegion {
    /// No window: every access is out of its zero size.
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
        // SAFETY: `pdev` is a valid platform_device pointer.
        let base = unsafe { aurora_shim_ioremap_res(pdev, idx, cname, &mut phys, &mut size) };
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
            // SAFETY: `self.base` came from `aurora_shim_ioremap_res`.
            unsafe { aurora_shim_iounmap(self.base.cast::<c_void>()) };
        }
    }
}

#[inline]
pub(crate) fn dma_alloc(dev: *mut bindings::device, size: usize) -> Option<(*mut u8, u64)> {
    let mut dma = 0u64;
    // SAFETY: `dev` is either valid or null (for KUnit fallback).
    let p = unsafe { aurora_shim_dma_alloc(dev, size, &mut dma) };
    if p.is_null() {
        None
    } else {
        Some((p.cast::<u8>(), dma))
    }
}

#[inline]
pub(crate) fn pt_alloc(dev: *mut bindings::device) -> Option<(*mut u8, u64)> {
    let mut dma = 0u64;
    // SAFETY: `dev` is either valid or null (for KUnit fallback).
    let p = unsafe { aurora_shim_pt_alloc(dev, &mut dma) };
    if p.is_null() {
        None
    } else {
        Some((p.cast::<u8>(), dma))
    }
}

#[inline]
pub(crate) fn cond_resched_or_fatal() -> bool {
    // SAFETY: only called from sleepable task context during large page-table loops.
    unsafe { aurora_shim_cond_resched_or_fatal() }
}

/// Reschedule if needed, ignoring pending signals (page-table writes never stop half-way).
#[inline]
pub(crate) fn cond_resched() {
    let _ = cond_resched_or_fatal();
}

#[inline]
pub(crate) fn dma_free(dev: *mut bindings::device, size: usize, cpu: *mut u8, dma: u64) {
    if !cpu.is_null() {
        // SAFETY: pointer was allocated by `dma_alloc` with matching `dev`/`size`/`dma`.
        unsafe { aurora_shim_dma_free(dev, size, cpu.cast::<c_void>(), dma) };
    }
}

/// How the driver's pinned, never user-mapped memory (`mem_alloc`) is mapped in the kernel.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) enum MemMap {
    /// None: written page by page (`PinnedPages::write`).
    None,
    /// One cacheable mapping of the whole object.
    WriteBack,
    /// One write-combined mapping of the whole object.
    WriteCombined,
}

/// What `mem_alloc` allocates: its kernel mapping, its largest chunk (2^`max_order` pages), and
/// whether its pages are charged to the active memory cgroup (`__GFP_ACCOUNT`).
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub(crate) struct MemOpts {
    pub(crate) map: MemMap,
    pub(crate) max_order: u32,
    pub(crate) account: bool,
}

/* `aurora_shim_mem_new` flags. */
const MEM_WC: c_uint = 1 << 0;
const MEM_VMAP: c_uint = 1 << 1;
const MEM_ACCOUNT: c_uint = 1 << 2;

/// The order of the next chunk of an object that still needs `left` pages: the largest at most
/// `cap` whose chunk fits.
pub(crate) const fn chunk_order(left: usize, cap: u32) -> u32 {
    let mut order = cap;
    while order > 0 && (1usize << order) > left {
        order -= 1;
    }
    order
}

/// Fill an object of `pages` pages with chunks of at most 2^`max_order` pages, each from
/// `chunk(order)`. A chunk larger than a page that cannot be had (ENOMEM) caps every later one
/// below its order, down to single pages; a page that cannot be had fails the object (ENOMEM),
/// as any other error does. Returns how many chunks it took.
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

/// Pinned memory the driver owns and maps only for the GPU and its firmware, never into a process
/// nor exported: `size` bytes of zeroed pages from the page allocator in chunks (`fill_chunks`),
/// each mapped for `dev` (DMA addresses, or physical ones without a device), with the kernel
/// mapping and accounting `opts` asks for. Returns the kernel mapping (null for `MemMap::None`),
/// the DMA address of each page, and the handle `fw_free` frees once nothing maps the pages.
pub(crate) fn mem_alloc(
    dev: *mut bindings::device,
    size: usize,
    opts: MemOpts,
) -> Option<(*mut u8, KVec<u64>, *mut FwMemHandle)> {
    let nr_pages = size.div_ceil(crate::chip::PAGE_SIZE);
    if nr_pages == 0 {
        return None;
    }
    let mut pages = KVec::with_capacity(nr_pages, GFP_KERNEL).ok()?;
    for _ in 0..nr_pages {
        pages.push(0, GFP_KERNEL).ok()?;
    }
    let flags = match opts.map {
        MemMap::None => 0,
        MemMap::WriteBack => MEM_VMAP,
        MemMap::WriteCombined => MEM_VMAP | MEM_WC,
    } | if opts.account { MEM_ACCOUNT } else { 0 };
    // SAFETY: a new object of `nr_pages` pages, freed below on failure.
    let handle = unsafe { aurora_shim_mem_new(dev, nr_pages, flags) };
    if handle.is_null() {
        return None;
    }
    let filled = fill_chunks(nr_pages, opts.max_order, |order| {
        // SAFETY: `handle` is the live object above; it checks the chunk fits.
        to_result(unsafe { aurora_shim_mem_add_chunk(handle, order) })
    });
    let mut cpu = core::ptr::null_mut();
    let finished = filled.and_then(|_| {
        // SAFETY: `pages` holds `nr_pages` entries and `cpu` is a valid stack out-pointer.
        to_result(unsafe { aurora_shim_mem_finish(handle, pages.as_mut_ptr(), nr_pages, &mut cpu) })
    });
    if finished.is_err() {
        fw_free(handle);
        return None;
    }
    Some((cpu.cast::<u8>(), pages, handle))
}

/// A firmware object's memory: single zeroed pages with one cacheable kernel mapping, kernel
/// memory (`mem_alloc`).
pub(crate) fn fw_alloc(
    dev: *mut bindings::device,
    size: usize,
) -> Option<(*mut u8, KVec<u64>, *mut FwMemHandle)> {
    let opts = MemOpts {
        map: MemMap::WriteBack,
        max_order: 0,
        account: false,
    };
    mem_alloc(dev, size, opts)
}

/// `fw_alloc` with one write-combined kernel mapping.
pub(crate) fn fw_alloc_wc(
    dev: *mut bindings::device,
    size: usize,
) -> Option<(*mut u8, KVec<u64>, *mut FwMemHandle)> {
    let opts = MemOpts {
        map: MemMap::WriteCombined,
        max_order: 0,
        account: false,
    };
    mem_alloc(dev, size, opts)
}

/// The largest chunk of a graph's pinned pages (`PinnedPages`): 2^6 pages, 1 MiB at the Macs'
/// 16 KiB pages, one G17P pool block.
pub(crate) const MEM_CHUNK_MAX_ORDER: u32 = 6;

/// A graph's pool, bulk or grown object: pinned pages the driver maps only for the GPU and its
/// firmware, never into a process nor exported, with a kernel mapping only where the CPU writes
/// it whole (`new_mapped`), else written page by page (`mem_alloc`). It takes them from
/// the page allocator in chunks of up to `MEM_CHUNK_MAX_ORDER`, zeroed, charged to the active
/// memory cgroup (the file's on the backlog worker), each mapped for `dev`, where stock takes a
/// shmem object (`KernelObject::backing`, g17/object.rs:119-123). The pages go back when the last
/// holder drops it, which is after the graph unmapped them from the client VM and the firmware
/// lower table, with the TLBI (`release_after_unmap`), or after a scrub job that held them ended.
pub(crate) struct PinnedPages {
    handle: *mut FwMemHandle,
    /// The DMA address of each page.
    pages: KVec<u64>,
    /// The write-combined kernel mapping of `new_mapped`, else null.
    cpu: *mut u8,
}

// SAFETY: the object is the C allocator's, usable and freed from any task; `write` only touches
// device memory through it.
unsafe impl Send for PinnedPages {}
// SAFETY: as above; nothing in it changes after `new`.
unsafe impl Sync for PinnedPages {}

impl PinnedPages {
    /// `size` bytes of zeroed pinned pages for `dev`.
    pub(crate) fn new(dev: *mut bindings::device, size: usize) -> Result<Self> {
        Self::alloc(dev, size, MemMap::None)
    }

    /// `new`, with one write-combined kernel mapping of the whole object (`cpu`), as stock maps
    /// the target records it is for (`KernelObject::backing`, g17/buffer/target.rs:272-276).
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

    /// The kernel mapping of `new_mapped`.
    pub(crate) fn cpu(&self) -> Option<*mut u8> {
        (!self.cpu.is_null()).then_some(self.cpu)
    }

    /// Bytes the object holds.
    pub(crate) fn size(&self) -> usize {
        self.pages.len() * crate::chip::PAGE_SIZE
    }

    /// The DMA address of each page, for mapping them.
    pub(crate) fn pages(&self) -> &[u64] {
        &self.pages
    }

    /// The pages holding `[off, off + len)`, both page-aligned (`EINVAL` otherwise).
    pub(crate) fn range(&self, off: usize, len: usize) -> Result<&[u64]> {
        let pg = crate::chip::PAGE_SIZE;
        if off % pg != 0 || len % pg != 0 {
            return Err(EINVAL);
        }
        let end = off.checked_add(len).ok_or(EINVAL)? / pg;
        self.pages.get(off / pg..end).ok_or(EINVAL)
    }

    /// Copy `src` to `off`, page by page, cleaned to the point of coherency for the GPU.
    pub(crate) fn write(&self, off: usize, src: &[u8]) -> Result {
        // SAFETY: a live complete object; the C side checks the range.
        to_result(unsafe {
            aurora_shim_mem_write(self.handle, off, src.as_ptr().cast(), src.len())
        })
    }

    /// Zero `[off, off + len)`, as `write`.
    pub(crate) fn zero(&self, off: usize, len: usize) -> Result {
        // SAFETY: as in `write`; a null source writes zeroes.
        to_result(unsafe { aurora_shim_mem_write(self.handle, off, core::ptr::null(), len) })
    }
}

impl Drop for PinnedPages {
    fn drop(&mut self) {
        fw_free(self.handle);
    }
}

/// The allocation flags of a chunk of 2^`order` pages that matter to the KUnit cases
/// (`aurora_shim_mem_chunk_gfp_bits`): direct reclaim, kswapd reclaim, zeroing, accounting and
/// no retries, in that order.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn mem_chunk_gfp(order: u32, account: bool) -> [bool; 5] {
    // SAFETY: a pure function of its arguments.
    let bits = unsafe { aurora_shim_mem_chunk_gfp_bits(order, account) };
    [0, 1, 2, 3, 4].map(|i| bits & (1 << i) != 0)
}

/// Objects of `mem_alloc` not yet freed (`fw_free`).
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn mem_live() -> core::ffi::c_long {
    // SAFETY: reads a counter.
    unsafe { aurora_shim_mem_live() }
}

#[inline]
pub(crate) fn fw_free(handle: *mut FwMemHandle) {
    if !handle.is_null() {
        // SAFETY: `handle` was returned by `mem_alloc`.
        unsafe { aurora_shim_fw_free(handle) };
    }
}

#[inline]
pub(crate) fn rt_worker_alloc() -> *mut RtWorkerCtx {
    // SAFETY: spawns a dedicated `sched_set_fifo_low` kthread worker (`aurora_rt_ev`).
    unsafe { aurora_shim_rt_worker_alloc() }
}

#[inline]
pub(crate) fn rt_worker_destroy(rt_worker: *mut RtWorkerCtx) {
    if !rt_worker.is_null() {
        // SAFETY: `rt_worker` was returned by `rt_worker_alloc` and all its works are destroyed.
        unsafe { aurora_shim_rt_worker_destroy(rt_worker) };
    }
}

#[inline]
pub(crate) fn work_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut WorkCtx {
    // SAFETY: caller ensures `ctx` remains valid until `work_destroy` completes.
    unsafe { aurora_shim_work_alloc(fn_cb, ctx) }
}

#[inline]
pub(crate) fn work_alloc_rt(
    rt_worker: *mut RtWorkerCtx,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut WorkCtx {
    // SAFETY: `rt_worker` and `ctx` remain valid until `work_destroy` completes.
    unsafe { aurora_shim_work_alloc_rt(rt_worker, fn_cb, ctx) }
}

#[inline]
pub(crate) fn work_queue(work_ctx: *mut WorkCtx) -> bool {
    if work_ctx.is_null() {
        return false;
    }
    // SAFETY: `work_ctx` was returned by `work_alloc` and not yet destroyed.
    unsafe { aurora_shim_work_queue(work_ctx) }
}

/// Wait for a running `work_ctx` to finish and refuse every later `work_queue` (an IRQ that
/// loaded the pointer earlier) until `work_enable` or `work_destroy`. Sleeps.
#[inline]
pub(crate) fn work_disable(work_ctx: *mut WorkCtx) {
    if !work_ctx.is_null() {
        // SAFETY: `work_ctx` was returned by `work_alloc` and not yet destroyed.
        unsafe { aurora_shim_work_disable(work_ctx) };
    }
}

#[inline]
pub(crate) fn work_flush(work_ctx: *mut WorkCtx) {
    // SAFETY: the bound driver retains this work item until shutdown.
    unsafe { aurora_shim_work_flush(work_ctx) };
}

#[inline]
pub(crate) fn work_enable(work_ctx: *mut WorkCtx) {
    // SAFETY: balances work_disable on a live, device-owned work item.
    unsafe { aurora_shim_work_enable(work_ctx) };
}

#[inline]
pub(crate) fn work_destroy(work_ctx: *mut WorkCtx) {
    if !work_ctx.is_null() {
        // SAFETY: `work_ctx` was returned by `work_alloc`.
        unsafe { aurora_shim_work_destroy(work_ctx) };
    }
}

/// A delayed work item running `fn_cb(ctx)` on `system_dfl_wq`; null on allocation failure.
#[inline]
pub(crate) fn delayed_work_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut DelayedWorkCtx {
    // SAFETY: caller ensures `ctx` remains valid until `delayed_work_destroy` completes.
    unsafe { aurora_shim_delayed_work_alloc(fn_cb, ctx) }
}

/// Run `dwork_ctx` after `delay_ms`; does nothing while it is pending (the earlier expiry stands).
/// Never sleeps.
#[inline]
pub(crate) fn delayed_work_arm(dwork_ctx: *mut DelayedWorkCtx, delay_ms: u32) -> bool {
    if dwork_ctx.is_null() {
        return false;
    }
    // SAFETY: `dwork_ctx` was returned by `delayed_work_alloc` and not yet destroyed.
    unsafe { aurora_shim_delayed_work_arm(dwork_ctx, delay_ms) }
}

/// Run or reschedule `dwork_ctx` after `delay_ms`, replacing any pending timer. Never sleeps.
#[inline]
pub(crate) fn delayed_work_mod(dwork_ctx: *mut DelayedWorkCtx, delay_ms: u32) -> bool {
    if dwork_ctx.is_null() {
        return false;
    }
    // SAFETY: `dwork_ctx` was returned by `delayed_work_alloc` and not yet destroyed.
    unsafe { aurora_shim_delayed_work_mod(dwork_ctx, delay_ms) }
}

/// Cancel a pending run and wait for a running one. Sleeps.
#[inline]
pub(crate) fn delayed_work_cancel(dwork_ctx: *mut DelayedWorkCtx) {
    if !dwork_ctx.is_null() {
        // SAFETY: `dwork_ctx` was returned by `delayed_work_alloc` and not yet destroyed.
        unsafe { aurora_shim_delayed_work_cancel(dwork_ctx) };
    }
}

/// Cancel and wait as `delayed_work_cancel`, then free the work item. Sleeps.
#[inline]
pub(crate) fn delayed_work_destroy(dwork_ctx: *mut DelayedWorkCtx) {
    if !dwork_ctx.is_null() {
        // SAFETY: `dwork_ctx` was returned by `delayed_work_alloc`.
        unsafe { aurora_shim_delayed_work_destroy(dwork_ctx) };
    }
}

/// A timer running `fn_cb(ctx)` in hard-IRQ context `period_ns` after it is armed, and again a
/// period later while `fn_cb` returns true; null on allocation failure.
#[inline]
pub(crate) fn hrtimer_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void) -> bool,
    ctx: *mut c_void,
    period_ns: u64,
) -> *mut HrTimerCtx {
    // SAFETY: caller ensures `ctx` remains valid until `hrtimer_destroy` completes.
    unsafe { aurora_shim_hrtimer_alloc(fn_cb, ctx, period_ns) }
}

/// Run the timer's callback a period from now; does nothing while it is queued (the earlier
/// expiry stands). Any context.
#[inline]
pub(crate) fn hrtimer_arm(hrtimer_ctx: *mut HrTimerCtx) {
    if !hrtimer_ctx.is_null() {
        // SAFETY: `hrtimer_ctx` was returned by `hrtimer_alloc` and not yet destroyed.
        unsafe { aurora_shim_hrtimer_arm(hrtimer_ctx) };
    }
}

/// Dequeue the timer and wait for a running callback. Sleeps.
#[inline]
pub(crate) fn hrtimer_cancel(hrtimer_ctx: *mut HrTimerCtx) {
    if !hrtimer_ctx.is_null() {
        // SAFETY: `hrtimer_ctx` was returned by `hrtimer_alloc` and not yet destroyed.
        unsafe { aurora_shim_hrtimer_cancel(hrtimer_ctx) };
    }
}

/// Cancel as `hrtimer_cancel`, then free the timer. Sleeps.
#[inline]
pub(crate) fn hrtimer_destroy(hrtimer_ctx: *mut HrTimerCtx) {
    if !hrtimer_ctx.is_null() {
        // SAFETY: `hrtimer_ctx` was returned by `hrtimer_alloc`.
        unsafe { aurora_shim_hrtimer_destroy(hrtimer_ctx) };
    }
}

#[inline]
pub(crate) fn gem_vmap(
    obj: *mut bindings::drm_gem_object,
) -> Option<(*mut u8, *mut GemVmapCookie)> {
    let mut cookie: *mut GemVmapCookie = core::ptr::null_mut();
    // SAFETY: caller passes a live referenced shmem GEM object.
    let cpu = unsafe { aurora_shim_gem_vmap(obj, &mut cookie) };
    if cpu.is_null() || cookie.is_null() {
        None
    } else {
        Some((cpu.cast::<u8>(), cookie))
    }
}

#[inline]
pub(crate) fn gem_vunmap(obj: *mut bindings::drm_gem_object, cookie: *mut GemVmapCookie) {
    if !cookie.is_null() {
        // SAFETY: `cookie` was returned by `gem_vmap` for `obj`.
        unsafe { aurora_shim_gem_vunmap(obj, cookie) };
    }
}

#[inline]
pub(crate) fn clean_range(addr: *const u8, len: usize) {
    // SAFETY: caller guarantees `[addr, addr + len)` is a mapped kernel range.
    unsafe { aurora_shim_clean_range(addr.cast::<c_void>(), len) };
}

#[inline]
pub(crate) fn clean_range_nodsb(addr: *const u8, len: usize) {
    // SAFETY: caller guarantees `[addr, addr + len)` is a mapped kernel range.
    unsafe { aurora_shim_clean_range_nodsb(addr.cast::<c_void>(), len) };
}

#[inline]
pub(crate) fn flush_inval_range(addr: *const u8, len: usize) {
    // SAFETY: caller guarantees `[addr, addr + len)` is a mapped kernel range.
    unsafe { aurora_shim_flush_inval_range(addr.cast::<c_void>(), len) };
}

#[inline]
pub(crate) fn dsb_sy() {
    // SAFETY: memory barrier instruction with no preconditions.
    unsafe { aurora_shim_dsb_sy() };
}

/// `dsb ld`: loads before it complete before loads after it, as stock g16 orders reads of
/// write-combined words firmware writes (`rmb`, g16/regs.rs:31-48).
#[inline]
pub(crate) fn dsb_ld() {
    // SAFETY: memory barrier instruction with no preconditions.
    unsafe { aurora_shim_dsb_ld() };
}

#[inline]
pub(crate) fn fence_is_signaled(fence: *mut bindings::dma_fence) -> bool {
    // SAFETY: caller passes a live referenced `struct dma_fence`.
    unsafe { aurora_shim_fence_is_signaled(fence) }
}

/// The fences under `head` (itself, or the members of its timeline points and arrays) that have
/// not signalled, into `out`: how many, or `None` when there are more than `out` holds. The
/// fences of one timeline come back as its latest, and the output fences one backlog keeps
/// unresolved ([`out_keep`]) as the last it kept (`aurora_shim_fence_leaves`).
pub(crate) fn fence_leaves(
    head: &kernel::dma_fence::Fence,
    out: &mut [Option<kernel::dma_fence::Fence>],
) -> Option<usize> {
    let mut raw = [core::ptr::null_mut::<bindings::dma_fence>(); 8];
    let cap = out.len().min(raw.len());
    // SAFETY: `head` holds a reference; the helper writes at most `cap` entries of `raw`.
    let n = unsafe {
        aurora_shim_fence_leaves(
            kernel::dma_fence::RawDmaFence::raw(head),
            raw.as_mut_ptr(),
            cap as i32,
        )
    };
    let n = usize::try_from(n).ok()?;
    for (slot, &f) in out.iter_mut().zip(raw[..n].iter()) {
        // SAFETY: the helper took a reference on each fence it returned; it moves into `slot`.
        *slot = Some(unsafe { kernel::dma_fence::Fence::from_raw(f) });
    }
    Some(n)
}

#[inline]
/// Wait for `fence` interruptibly for at most `slice_ms`. A dependency that is slower is not an
/// error, as a dependency in stock never is: `EAGAIN`, which `drmIoctl` retries, so the caller
/// leaves its ioctl (and the device's unplug SRCU read section) between slices while the wait
/// as a whole has no limit. A signal ends the wait with `ERESTARTSYS`.
pub(crate) fn fence_wait(fence: *mut bindings::dma_fence, slice_ms: u32) -> Result {
    if fence_is_signaled(fence) {
        return Ok(());
    }
    // SAFETY: the caller holds a reference to `fence`.
    let ret = unsafe {
        bindings::dma_fence_wait_timeout(
            fence,
            true,
            bindings::__msecs_to_jiffies(slice_ms) as isize,
        )
    };
    match ret {
        r if r < 0 => Err(Error::from_errno(r as i32)),
        0 => Err(EAGAIN),
        _ => Ok(()),
    }
}

/// The kernel's always-signaled stub fence (`dma_fence_get_stub`), for an out-sync with no
/// pending work: it takes no sequence number on any driver timeline.
pub(crate) fn fence_stub() -> kernel::dma_fence::Fence {
    // SAFETY: `dma_fence_get_stub` returns a new reference to a static, always-valid fence.
    unsafe { kernel::dma_fence::Fence::from_raw(bindings::dma_fence_get_stub()) }
}

/// Signal a completion pass's fences, whose errors are set already, and complete at once the
/// output fences ([`OutFence`]) whose last child they are, as stock's completion pass completes
/// its queue scopes (`aurora_shim_signal_draining`). The references are put afterwards.
pub(crate) fn signal_draining(fences: &mut [Option<kernel::dma_fence::Fence>]) {
    let mut raw = [core::ptr::null_mut::<bindings::dma_fence>(); 64];
    for chunk in fences.chunks_mut(raw.len()) {
        let mut n = 0usize;
        for f in chunk.iter().flatten() {
            raw[n] = kernel::dma_fence::RawDmaFence::raw(f);
            n += 1;
        }
        // SAFETY: each of the `n` pointers is a fence `chunk` holds a reference to.
        unsafe { aurora_shim_signal_draining(raw.as_mut_ptr(), n as c_uint) };
        for f in chunk.iter_mut() {
            drop(f.take());
        }
    }
}

/// A kick's output fence, allocated before the kick commits so that the fence its outputs get
/// afterwards needs no allocation (`aurora_shim_out_alloc`): one fence per submission, as
/// stock's `ExportFence`, which the completion pass signals directly.
pub(crate) struct OutFence(core::ptr::NonNull<c_void>);

// SAFETY: an unarmed output fence is plain kmalloc memory owned by this handle.
unsafe impl Send for OutFence {}

impl OutFence {
    /// `None` when the allocation fails.
    pub(crate) fn new() -> Option<Self> {
        // SAFETY: no preconditions; returns an owned allocation or null.
        core::ptr::NonNull::new(unsafe { aurora_shim_out_alloc() }).map(Self)
    }

    /// Give up ownership, for `from_raw`.
    pub(crate) fn into_raw(self) -> *mut c_void {
        let p = self.0.as_ptr();
        core::mem::forget(self);
        p
    }

    /// # Safety
    /// `p` came from `into_raw` and is not owned by anything else.
    pub(crate) unsafe fn from_raw(p: *mut c_void) -> Option<Self> {
        core::ptr::NonNull::new(p).map(Self)
    }

    /// A fence that ends once the non-null `fences` (at most eight, `AURORA_OUT_CHILDREN`: the
    /// newest command of each compute channel and render pair plus pending foreign host-timestamp
    /// writers) have, carrying `error`, or else the first error among them. Cannot fail.
    pub(crate) fn arm(
        self,
        fences: &[*mut bindings::dma_fence],
        error: Option<Error>,
    ) -> kernel::dma_fence::Fence {
        let p = self.into_raw();
        let error = error.map_or(0, |e| e.to_errno());
        // SAFETY: `p` is an unarmed output fence from `aurora_shim_out_alloc`, which the armed
        // fence now owns; the caller passes live referenced (or null) fences.
        unsafe {
            kernel::dma_fence::Fence::from_raw(aurora_shim_out_arm(
                p,
                fences.as_ptr(),
                fences.len() as u32,
                error,
            ))
        }
    }
}

impl OutFence {
    /// A fence that stays pending until [`out_resolve`] gives it its children: what a deferred
    /// kick's outputs get when it is accepted. Cannot fail.
    pub(crate) fn defer(self) -> kernel::dma_fence::Fence {
        let p = self.into_raw();
        // SAFETY: `p` is an unarmed output fence from `aurora_shim_out_alloc`, which the fence
        // now owns.
        unsafe { kernel::dma_fence::Fence::from_raw(aurora_shim_out_init(p, 0)) }
    }
}

/// Preallocated tracking node for [`ProgressTimeline::arm`], allocated before commit so attaching
/// outputs never fails or allocates.
pub(crate) struct TimelineNode(core::ptr::NonNull<c_void>);

// SAFETY: an unarmed node is plain kmalloc memory owned by this handle.
unsafe impl Send for TimelineNode {}

impl TimelineNode {
    pub(crate) fn new() -> Option<Self> {
        // SAFETY: no preconditions; returns an owned allocation or null.
        core::ptr::NonNull::new(unsafe { aurora_shim_timeline_node_alloc() }).map(Self)
    }
}

impl Drop for TimelineNode {
    fn drop(&mut self) {
        // SAFETY: unarmed node owned by this handle.
        unsafe { aurora_shim_timeline_node_free(self.0.as_ptr()) };
    }
}

/// Per-queue cumulative `completed_timeline` publisher writing to the queue's RO progress page
/// with release semantics when each cumulative submission's fence completes.
pub(crate) struct ProgressTimeline(core::sync::atomic::AtomicPtr<c_void>);

// SAFETY: synchronized internally by its spinlock and kref.
unsafe impl Send for ProgressTimeline {}
// SAFETY: synchronized internally by its spinlock and kref.
unsafe impl Sync for ProgressTimeline {}

impl ProgressTimeline {
    /// # Safety
    /// `completed_ptr` must remain valid until [`Self::detach`] or [`Drop`] completes.
    pub(crate) unsafe fn new(completed_ptr: *mut u64) -> Option<Self> {
        // SAFETY: caller guarantees `completed_ptr` stays valid until `detach()`.
        let p = unsafe { aurora_shim_timeline_alloc(completed_ptr) };
        (!p.is_null()).then(|| Self(core::sync::atomic::AtomicPtr::new(p)))
    }

    /// Arm a completion callback for `fence` at cumulative `point` (KUnit helper).
    /// Callers hold `&Queue`, so `arm` cannot race with `detach()` in `Queue`'s `PinnedDrop::drop`.
    #[cfg(CONFIG_KUNIT)]
    pub(crate) fn arm(&self, node: TimelineNode, fence: &kernel::dma_fence::Fence, point: u64) {
        let tl = self.0.load(core::sync::atomic::Ordering::Acquire);
        if tl.is_null() {
            return;
        }
        let raw_node = node.0.as_ptr();
        core::mem::forget(node);
        // SAFETY: `tl` is live until `detach()`, `raw_node` transfers ownership to C, `fence` is live.
        unsafe {
            aurora_shim_timeline_arm(
                tl,
                raw_node,
                kernel::dma_fence::RawDmaFence::raw(fence),
                point,
            )
        };
    }

    /// Arm the progress-page tracker immediately after installing `fence` at `point` in `obj`.
    /// When `obj`'s previous fence is not the chain node installed by our immediately prior
    /// tracked cumulative point, also waits on that predecessor so `completed_timeline` never
    /// overtakes `dma_fence_chain_signaled()`.
    pub(crate) fn arm_syncobj(
        &self,
        node: TimelineNode,
        obj: &kernel::drm::syncobj::SyncObj,
        fence: &kernel::dma_fence::Fence,
        point: u64,
    ) {
        let tl = self.0.load(core::sync::atomic::Ordering::Acquire);
        if tl.is_null() {
            return;
        }
        let raw_node = node.0.as_ptr();
        core::mem::forget(node);
        // SAFETY: `tl` is live until `detach()`, `raw_node` transfers ownership to C,
        // and `obj` and `fence` are live.
        unsafe {
            aurora_shim_timeline_arm_syncobj(
                tl,
                raw_node,
                obj.as_raw(),
                kernel::dma_fence::RawDmaFence::raw(fence),
                point,
            )
        };
    }

    pub(crate) fn detach(&self) {
        let tl = self
            .0
            .swap(core::ptr::null_mut(), core::sync::atomic::Ordering::AcqRel);
        if !tl.is_null() {
            // SAFETY: owns the queue's reference to `tl`.
            unsafe { aurora_shim_timeline_detach(tl) };
        }
    }
}

impl Drop for ProgressTimeline {
    fn drop(&mut self) {
        self.detach();
    }
}

/// Resolve `fence`, from [`OutFence::defer`]: it ends once the non-null `fences` (at most eight, as
/// for [`OutFence::arm`]) have, carrying `error` unless it took one of theirs first. Once per
/// fence.
pub(crate) fn out_resolve(
    fence: &kernel::dma_fence::Fence,
    fences: &[*mut bindings::dma_fence],
    error: Option<Error>,
) {
    let error = error.map_or(0, |e| e.to_errno());
    // SAFETY: `fence` came from `OutFence::defer` and is resolved once; the caller passes live
    // referenced (or null) fences.
    unsafe {
        aurora_shim_out_resolve(
            kernel::dma_fence::RawDmaFence::raw(fence),
            fences.as_ptr(),
            fences.len() as u32,
            error,
        )
    }
}

/// `fence`, from [`OutFence::defer`], is its KICK's while the KICK is kept in a backlog of VM `vm`:
/// it gets a published fence, which signals once it is resolved ([`out_resolve`]), with the
/// error it is resolved with ([`out_published`]). Before `fence` reaches any syncobj. `backlog`
/// names the queue's backlog (non-zero, never another queue's) and `seq` the KICK's place in it,
/// larger than any KICK it kept before: [`fence_leaves`] gives the fences one backlog keeps
/// unresolved as one, the last kept.
pub(crate) fn out_keep(fence: &kernel::dma_fence::Fence, vm: u32, backlog: u64, seq: u64) {
    // SAFETY: `fence` came from `OutFence::defer` and is not resolved yet; once per fence.
    unsafe { aurora_shim_out_keep(kernel::dma_fence::RawDmaFence::raw(fence), vm, backlog, seq) }
}

/// The published fence of `fence` while it is an output fence of VM `vm` kept in a backlog and
/// not resolved yet ([`out_keep`]): what a kick waits for before it waits for `fence`'s commands
/// in firmware, as stock's publication waits for a source's ready fence
/// (g17/runtime/backend.rs:395-410).
pub(crate) fn out_published(
    fence: &kernel::dma_fence::Fence,
    vm: u32,
) -> Option<kernel::dma_fence::Fence> {
    // SAFETY: `fence` holds a reference.
    let p = unsafe { aurora_shim_out_published(kernel::dma_fence::RawDmaFence::raw(fence), vm) };
    // SAFETY: a non-null return carries a reference, which moves into the `Fence`.
    (!p.is_null()).then(|| unsafe { kernel::dma_fence::Fence::from_raw(p) })
}

/// The context and sequence number of `fence`, which never change.
pub(crate) fn fence_context_seqno(fence: *mut bindings::dma_fence) -> (u64, u64) {
    // SAFETY: the caller holds a reference to `fence`.
    unsafe { ((*fence).context, (*fence).seqno) }
}

/// The error `fence` signalled with (0 for none). Its error no longer changes once it has
/// signalled, which the caller checked.
pub(crate) fn fence_error(fence: *mut bindings::dma_fence) -> i32 {
    // SAFETY: the caller holds a reference to `fence`, which has signalled.
    unsafe { (*fence).error }
}

/// A queue's deferred publication (`aurora_shim_backlog_alloc`): a kthread worker of its own, at
/// the lowest real-time priority and bound to no CPU, that runs a function, and one fence
/// callback that queues it, as stock's submission worker (g17/rt_events.c:310-360).
/// Dropping it stops both, waiting for a run in progress.
pub(crate) struct Backlog(core::ptr::NonNull<c_void>);

// SAFETY: the C object synchronizes its work item and callback; arming is serialized by its user.
unsafe impl Send for Backlog {}
// SAFETY: as for `Send`.
unsafe impl Sync for Backlog {}

/// KUnit: the worker one item of a fresh backlog ran on: `(CPUs it may run on, its scheduling
/// policy, its real-time priority, CPUs online)`.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn backlog_selftest() -> Result<(i32, i32, i32, i32)> {
    let (mut cpus, mut policy, mut prio, mut online) = (0, 0, 0, 0);
    // SAFETY: the four out-pointers are valid for the call.
    let ret =
        unsafe { aurora_shim_backlog_selftest(&mut cpus, &mut policy, &mut prio, &mut online) };
    if ret < 0 {
        return Err(Error::from_errno(ret));
    }
    Ok((cpus, policy, prio, online))
}

impl Backlog {
    /// Run `fn_cb(ctx)` from the backlog's work, on a kthread worker of its own, bound to no CPU,
    /// at the lowest real-time priority, as stock's submission worker
    /// (`asahi_g17_rt_sub_create`, g17/rt_events.c:310-333). `None` when it cannot be made.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(fn_cb: unsafe extern "C" fn(*mut c_void), ctx: *mut c_void) -> Option<Self> {
        Self::new_with_util_min(fn_cb, ctx, 0)
    }

    /// Like [`Self::new`], ensuring the kthread worker's `uclamp_min` is at least `util_min`
    /// when non-zero and `CONFIG_UCLAMP_TASK` is enabled, so the scheduler steers it onto
    /// top-capacity CPUs without pinning CPU affinity.
    pub(crate) fn new_with_util_min(
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
        util_min: u32,
    ) -> Option<Self> {
        // SAFETY: the caller keeps `ctx` valid until `stop` returns.
        core::ptr::NonNull::new(unsafe { aurora_shim_backlog_alloc(fn_cb, ctx, util_min) })
            .map(Self)
    }

    /// Run the function soon.
    pub(crate) fn kick(&self) {
        // SAFETY: a live backlog object.
        unsafe { aurora_shim_backlog_kick(self.0.as_ptr()) }
    }

    /// The C object, for `backlog_kick_raw` from a context that cannot reach `self`.
    pub(crate) fn as_raw(&self) -> *mut c_void {
        self.0.as_ptr()
    }

    /// Run the function once `fence` has signalled, through wait `slot` (0 or 1, one per lane
    /// of the queue's backlog): false when it has already. Callers serialize this.
    pub(crate) fn arm(&self, slot: u32, fence: &kernel::dma_fence::Fence) -> bool {
        // SAFETY: a live backlog object; `fence` holds a reference.
        unsafe {
            aurora_shim_backlog_arm(
                self.0.as_ptr(),
                slot,
                kernel::dma_fence::RawDmaFence::raw(fence),
            )
        }
    }
}

/// The firmware's event passes, as work waits on them: stock's `progress` availability domain,
/// which each event pass notifies (g17/availability.rs; g17/runtime/events.rs:725-735). A waiter
/// samples the pass count (`observe`), checks what it waits for, then waits for the next pass
/// (`wait`), bounded by a slice as stock bounds it (`wait_release`, g17/runtime.rs:5427-5449).
pub(crate) struct Progress(core::ptr::NonNull<c_void>);

// SAFETY: the object is used through its own spinlock and atomics, from any context.
unsafe impl Send for Progress {}
// SAFETY: as above.
unsafe impl Sync for Progress {}

impl Progress {
    pub(crate) fn new() -> Result<Self> {
        // SAFETY: allocates an object `Drop` frees.
        core::ptr::NonNull::new(unsafe { aurora_shim_progress_alloc() })
            .map(Self)
            .ok_or(ENOMEM)
    }

    /// The pass count, sampled before checking what a wait is for (stock `observe`).
    pub(crate) fn observe(&self) -> u64 {
        // SAFETY: a live progress object.
        unsafe { aurora_shim_progress_observe(self.0.as_ptr()) }
    }

    /// A fence the next event pass after the sample `observed` signals, or a timer `slice_ns`
    /// after the first waiter of that pass at the latest. `None` when a pass ran since
    /// `observed`: the caller checks again at once. ENOMEM without memory for the fence.
    pub(crate) fn wait(
        &self,
        observed: u64,
        slice_ns: u64,
    ) -> Result<Option<kernel::dma_fence::Fence>> {
        let mut f: *mut bindings::dma_fence = core::ptr::null_mut();
        // SAFETY: a live progress object; `f` is valid for the call.
        let ret = unsafe { aurora_shim_progress_wait(self.0.as_ptr(), observed, slice_ns, &mut f) };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
        if ret != 0 || f.is_null() {
            return Ok(None);
        }
        // SAFETY: `f` is a live fence whose reference the call took for us.
        Ok(Some(unsafe { kernel::dma_fence::Fence::from_raw(f) }))
    }

    /// An event pass ran: count it and wake what waits on it. Any context, including the event
    /// interrupt; without waiters it costs an increment and a load.
    pub(crate) fn notify(&self) {
        // SAFETY: a live progress object.
        unsafe { aurora_shim_progress_notify(self.0.as_ptr()) }
    }
}

impl Drop for Progress {
    fn drop(&mut self) {
        // SAFETY: a live progress object; nothing uses it after this.
        unsafe { aurora_shim_progress_free(self.0.as_ptr()) }
    }
}

/// Run the function of the backlog `raw` (`Backlog::as_raw`) soon, in any context.
///
/// # Safety
///
/// `raw` is a live backlog object: its owner clears every copy of it before it stops it.
pub(crate) unsafe fn backlog_kick_raw(raw: *mut c_void) {
    // SAFETY: a live backlog object, as the caller guarantees; queueing its work takes an
    // IRQ-safe lock, so it runs in any context.
    unsafe { aurora_shim_backlog_kick(raw) }
}

/// A reference to a client's memory cgroup, taken in its ioctl (stock `memacct::Client`,
/// memcg_scope.c), or none without memory cgroups.
pub(crate) struct MemCgroup(*mut c_void);

// SAFETY: a counted `struct mem_cgroup` reference, usable and dropped from any task.
unsafe impl Send for MemCgroup {}
// SAFETY: as above; `charging` only reads the pointer.
unsafe impl Sync for MemCgroup {}

impl MemCgroup {
    /// The current task's memory cgroup: its mm's, or root for a task without one.
    pub(crate) fn current() -> Self {
        // SAFETY: takes a reference `Drop` gives back.
        Self(unsafe { aurora_shim_memcg_get() })
    }

    /// Run `f` with this cgroup as the one that pages populated in it are charged to, from any
    /// task (stock `memacct::Client::charging`), and restore the previous one after.
    pub(crate) fn charging<T>(&self, f: impl FnOnce() -> T) -> T {
        // SAFETY: the cgroup stays referenced while `self` exists; the previous one is restored
        // before returning.
        let old = unsafe { aurora_shim_memcg_enter(self.0) };
        let r = f();
        // SAFETY: restores what `aurora_shim_memcg_enter` replaced.
        unsafe { aurora_shim_memcg_leave(old) };
        r
    }

    /// The cgroup, for comparisons.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn as_ptr(&self) -> *mut c_void {
        self.0
    }
}

impl Drop for MemCgroup {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: drops the reference `aurora_shim_memcg_get` took.
            unsafe { aurora_shim_memcg_put(self.0) }
        }
    }
}

/// The cgroup the current task charges to instead of its own (`set_active_memcg`), if any.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn memcg_active() -> *mut c_void {
    // SAFETY: reads the current task's (or CPU's) active cgroup.
    unsafe { aurora_shim_memcg_active() }
}

impl Drop for Backlog {
    fn drop(&mut self) {
        // SAFETY: a live backlog object, stopped first so nothing runs or calls back after.
        unsafe {
            aurora_shim_backlog_stop(self.0.as_ptr());
            aurora_shim_backlog_free(self.0.as_ptr());
        }
    }
}

impl Drop for OutFence {
    fn drop(&mut self) {
        // SAFETY: an unarmed output fence from `aurora_shim_out_alloc` that this handle owns.
        unsafe { aurora_shim_out_free(self.0.as_ptr()) }
    }
}

#[inline]
pub(crate) fn tlbi_vmalle1os() {
    // SAFETY: EL1 outer-shareable TLB invalidation.
    unsafe { aurora_shim_tlbi_vmalle1os() };
}

#[inline]
pub(crate) fn tlbi_aside1os(asid: u32) {
    // SAFETY: EL1 outer-shareable ASID TLB invalidation.
    unsafe { aurora_shim_tlbi_aside1os(asid) };
}

#[inline]
pub(crate) fn tlbi_rvae1os_range(asid: u32, va: u64, size: u64) {
    // SAFETY: EL1 outer-shareable range TLB invalidation.
    unsafe { aurora_shim_tlbi_rvae1os_range(asid, va, size) };
}

#[inline]
pub(crate) fn tlbi_pages(asid: u32, va: u64, size: u64) {
    // SAFETY: EL1 outer-shareable per-page TLB invalidation.
    unsafe { aurora_shim_tlbi_pages(asid, va, size) };
}

#[inline]
pub(crate) fn zero_region(ptr: *mut u8, len: usize, is_wb: bool) {
    if is_wb {
        // SAFETY: caller guarantees `[ptr, ptr + len)` is writable normal WB memory.
        unsafe { core::ptr::write_bytes(ptr, 0, len) };
    } else {
        // SAFETY: caller guarantees `[ptr, ptr + len)` is writable WC/MMIO memory.
        unsafe { aurora_shim_zero_wc(ptr.cast::<c_void>(), len) };
    }
}

#[inline]
pub(crate) fn mbox_get(dev: *mut bindings::device, idx: i32) -> *mut AppleMbox {
    // SAFETY: `dev` is a valid platform device pointer.
    unsafe { aurora_shim_mbox_get(dev, idx) }
}

#[inline]
pub(crate) fn mbox_start_cpu(mbox: *mut AppleMbox) -> Result {
    // SAFETY: `mbox` is null or returned by `mbox_get`.
    to_result(unsafe { aurora_shim_mbox_start_cpu(mbox) })
}

#[inline]
pub(crate) fn mbox_stop_cpu(mbox: *mut AppleMbox) -> bool {
    // SAFETY: `mbox` is null or returned by `mbox_get`.
    unsafe { aurora_shim_mbox_stop_cpu(mbox) }
}

#[inline]
pub(crate) fn rtkit_boot_with_log(
    rtk: *mut bindings::apple_rtkit,
    log_msg: u64,
    shmem_ready: &core::sync::atomic::AtomicI32,
    crashed: &core::sync::atomic::AtomicI32,
) -> Result {
    // SAFETY: `rtk` is a live apple_rtkit handle and atomics outlive the synchronous call.
    to_result(unsafe {
        aurora_shim_rtkit_boot_with_log(
            rtk,
            log_msg,
            core::ptr::from_ref(shmem_ready),
            core::ptr::from_ref(crashed),
        )
    })
}

#[inline]
pub(crate) fn sys_ram_bytes() -> u64 {
    // SAFETY: reads global kernel memory info.
    unsafe { aurora_shim_sys_ram_bytes() }
}

#[inline]
pub(crate) fn timer_freq() -> u64 {
    // SAFETY: reads ARM64 CNTFRQ_EL0.
    unsafe { aurora_shim_timer_freq() }
}

/// Set once this module is pinned until reboot.
static MODULE_RETAINED: core::sync::atomic::AtomicBool = core::sync::atomic::AtomicBool::new(false);

/// Turn PMGR automatic power management of `dev`'s GPU domain on or off.
pub(crate) fn set_auto_pm(dev: *mut bindings::device, enable: bool) -> Result {
    if dev.is_null() {
        return Err(ENODEV);
    }
    // SAFETY: `dev` is the bound GPU device.
    to_result(unsafe { aurora_shim_set_auto_pm(dev, enable) })
}

/// Pin this module until reboot, once: the GPU firmware runs from probe on and calls back into
/// this module, and it cannot be started again on this boot. Fails (`ENODEV`, nothing pinned)
/// once the module's removal has begun.
pub(crate) fn retain_module() -> Result {
    use core::sync::atomic::Ordering;
    if MODULE_RETAINED.load(Ordering::Acquire) {
        return Ok(());
    }
    // SAFETY: takes a reference to this module unless its removal has begun.
    if !unsafe { aurora_shim_module_try_get() } {
        return Err(ENODEV);
    }
    /* Probes of one device are serialized by the driver core, so this is set only once and
     * the reference taken above is the only one, never put. */
    MODULE_RETAINED.store(true, Ordering::Release);
    Ok(())
}

/// The system counter now, in ns: the clock of GET_TIME and of the user timestamp cells,
/// which report nanoseconds as stock's do (file.rs:2347-2377, `get_time`).
pub(crate) fn timer_ns() -> u64 {
    counter_to_ns(timer_counter(), timer_freq())
}

/// `counter` ticks of a `freq` Hz counter in ns.
pub(crate) const fn counter_to_ns(counter: u64, freq: u64) -> u64 {
    const NSEC_PER_SEC: u64 = 1_000_000_000;
    if freq == 0 {
        return 0;
    }
    (counter / freq) * NSEC_PER_SEC + (counter % freq) * NSEC_PER_SEC / freq
}

#[inline]
pub(crate) fn timer_counter() -> u64 {
    // SAFETY: reads ARM64 CNTPCT_EL0.
    unsafe { aurora_shim_timer_counter() }
}

#[inline]
pub(crate) fn of_read_u32_array(dev: *mut bindings::device, prop: &CStr, out: &mut [u32]) -> i32 {
    // SAFETY: `dev` is valid or null; `out` slice provides valid writable buffer.
    unsafe { aurora_shim_of_read_u32_array(dev, prop.as_char_ptr(), out.as_mut_ptr(), out.len()) }
}

#[inline]
pub(crate) fn of_read_opps(
    dev: *mut bindings::device,
    freq: &mut [u32],
    volt: &mut [u32],
    sram: &mut [u32],
    volt1: &mut [u32],
    sram1: &mut [u32],
) -> (usize, usize) {
    let max_n = freq
        .len()
        .min(volt.len())
        .min(sram.len())
        .min(volt1.len())
        .min(sram1.len());
    let mut lanes = 1u32;
    // SAFETY: all slices have length >= `max_n`.
    let n = unsafe {
        aurora_shim_of_read_opps(
            dev,
            freq.as_mut_ptr(),
            volt.as_mut_ptr(),
            sram.as_mut_ptr(),
            volt1.as_mut_ptr(),
            sram1.as_mut_ptr(),
            &mut lanes,
            max_n,
        )
    };
    if n < 0 {
        (0, 1)
    } else {
        (n as usize, (lanes as usize).clamp(1, 2))
    }
}

/// Every operating point of `dev`'s operating-points-v2 table with all its voltage cells, one
/// row of `N` cells per entry; returns the entry count (`ENODEV` without a table, `EINVAL` for a
/// malformed entry or more than `N` cells or than the slices hold).
pub(crate) fn of_read_opp_cells<const N: usize>(
    dev: *mut bindings::device,
    table: &CStr,
    hz: &mut [u64],
    core_uv: &mut [[u32; N]],
    sram_uv: &mut [[u32; N]],
    cells: &mut [u32],
    sram_cells: &mut [u32],
) -> Result<usize> {
    let max_n = hz
        .len()
        .min(core_uv.len())
        .min(sram_uv.len())
        .min(cells.len())
        .min(sram_cells.len());
    // SAFETY: every slice holds `max_n` entries; `[[u32; N]]` is `max_n * N` contiguous `u32`s.
    let n = unsafe {
        aurora_shim_of_read_opp_cells(
            dev,
            table.as_char_ptr(),
            hz.as_mut_ptr(),
            core_uv.as_mut_ptr().cast::<u32>(),
            sram_uv.as_mut_ptr().cast::<u32>(),
            cells.as_mut_ptr(),
            sram_cells.as_mut_ptr(),
            N,
            max_n,
        )
    };
    if n < 0 {
        Err(Error::from_errno(n))
    } else {
        Ok(n as usize)
    }
}

#[inline]
pub(crate) fn of_read_aux_opps(
    dev: *mut bindings::device,
    freq: &mut [u32],
    volt0: &mut [u32],
    volt1: &mut [u32],
) -> (usize, usize, u32) {
    let max_n = freq.len().min(volt0.len()).min(volt1.len());
    let mut floor_mv = 0u32;
    let mut lanes = 1u32;
    // SAFETY: all slices have length >= `max_n`.
    let n = unsafe {
        aurora_shim_of_read_aux_opps(
            dev,
            freq.as_mut_ptr(),
            volt0.as_mut_ptr(),
            volt1.as_mut_ptr(),
            &mut floor_mv,
            &mut lanes,
            max_n,
        )
    };
    if n < 0 {
        (0, 1, 0)
    } else {
        (n as usize, (lanes as usize).clamp(1, 2), floor_mv)
    }
}

#[inline]
pub(crate) fn adt_read_gpu_opps(
    freq: &mut [u32],
    aux_freq: &mut [u32],
    volt: &mut [u32],
    sram: &mut [u32],
) -> usize {
    let max_n = freq
        .len()
        .min(aux_freq.len())
        .min(volt.len())
        .min(sram.len());
    // SAFETY: all slices have length >= `max_n`.
    let n = unsafe {
        aurora_shim_adt_read_gpu_opps(
            freq.as_mut_ptr(),
            aux_freq.as_mut_ptr(),
            volt.as_mut_ptr(),
            sram.as_mut_ptr(),
            max_n,
        )
    };
    if n < 0 {
        0
    } else {
        n as usize
    }
}

pub(crate) struct ClpcGuard(*mut ClpcCtx);

// SAFETY: `ClpcCtx` uses atomic hot-path updates and workqueue synchronization; freed only on unbind.
unsafe impl Send for ClpcGuard {}
// SAFETY: `aurora_shim_clpc_poke` is lockless and safe for concurrent callers.
unsafe impl Sync for ClpcGuard {}

impl ClpcGuard {
    pub(crate) fn get(dev: *mut bindings::device) -> Result<Self> {
        let mut ctx = core::ptr::null_mut();
        // SAFETY: `dev` is a valid platform device pointer during probe.
        to_result(unsafe { aurora_shim_clpc_get(dev, &mut ctx) })?;
        Ok(Self(ctx))
    }

    #[inline]
    pub(crate) fn raw(&self) -> *mut ClpcCtx {
        self.0
    }

    #[inline]
    pub(crate) fn is_present(&self) -> bool {
        // SAFETY: `self.0` is null or a live `ClpcCtx` owned by `self`.
        unsafe { aurora_shim_clpc_has_gpu(self.0) }
    }
}

impl Drop for ClpcGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` was returned by `aurora_shim_clpc_get`.
            unsafe { aurora_shim_clpc_put(self.0) };
            self.0 = core::ptr::null_mut();
        }
    }
}

#[inline]
pub(crate) fn clpc_set_effort(ctx: *mut ClpcCtx, effort_ptr: *mut u8) {
    if !ctx.is_null() {
        // SAFETY: `effort_ptr` is null or points to `RegionC.effort` (+0xe4, 8 B) owned by Firmware.
        unsafe { aurora_shim_clpc_set_effort(ctx, effort_ptr.cast::<c_void>()) };
    }
}

#[inline]
pub(crate) fn clpc_power_cap_level(ctx: *const ClpcCtx) -> (u32, u32) {
    let mut max_level = 0u32;
    // SAFETY: `ctx` is null or a live `ClpcCtx`; `aurora_shim_clpc_power_cap_level` is lockless.
    let level = unsafe { aurora_shim_clpc_power_cap_level(ctx, &mut max_level) };
    (level, max_level)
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

// SAFETY: `CoolingCtx` synchronizes thermal callbacks via atomics/IRQ-safe spinlock; freed on unbind.
unsafe impl Send for CoolingGuard {}
// SAFETY: `aurora_cooling_*` sampling is serialized under `Firmware::classic_power`.
unsafe impl Sync for CoolingGuard {}

impl CoolingGuard {
    pub(crate) fn register(dev: *mut bindings::device) -> Result<Self> {
        let mut ctx = core::ptr::null_mut();
        // SAFETY: `dev` is a valid platform device pointer during probe.
        to_result(unsafe { aurora_cooling_register(dev, &mut ctx) })?;
        Ok(Self(ctx))
    }

    pub(crate) fn bind_cdev(&self, dev: *mut bindings::device) -> Result {
        if self.0.is_null() {
            return Ok(());
        }
        // SAFETY: `self.0` and `dev` are live during probe.
        to_result(unsafe { aurora_cooling_bind_cdev(self.0, dev) })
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
            ctx,
            now,
            idle,
            &mut temperature,
            &mut governor,
            &mut power,
            &mut backstop,
            &mut zone_seq,
            &mut release_mc,
            &mut hot_mc,
            &mut critical_mc,
            &mut limits_valid,
            &mut zone_reconfirm,
        )
    };
    CoolingSample {
        err,
        temperature,
        governor,
        power,
        backstop,
        zone_seq,
        release_mc,
        hot_mc,
        critical_mc,
        limits_valid,
        zone_reconfirm,
    }
}

#[inline]
pub(crate) fn clpc_poke(ctx: *mut ClpcCtx) {
    if !ctx.is_null() {
        // SAFETY: `ctx` outlives all active kicks (dropped after DRM registration unbinds).
        unsafe { aurora_shim_clpc_poke(ctx) };
    }
}

#[inline]
pub(crate) fn clpc_set_power_mw(ctx: *mut ClpcCtx, power_mw: u32) {
    if !ctx.is_null() {
        // SAFETY: `ctx` is held alive by the caller's `ClpcGuard`.
        unsafe { aurora_shim_clpc_set_power_mw(ctx, power_mw) };
    }
}

#[inline]
pub(crate) fn clpc_power_cap(ctx: *mut ClpcCtx) -> u32 {
    if ctx.is_null() {
        return 0;
    }
    // SAFETY: `ctx` is held alive by the caller's `ClpcGuard`.
    unsafe { aurora_shim_clpc_power_cap(ctx) }
}

pub(crate) fn zone_temp(name: &CStr) -> Option<i32> {
    let mut temp: c_int = 0;
    // SAFETY: `name` is NUL-terminated and `temp` is a valid destination.
    let ret = unsafe { aurora_shim_zone_temp(name.as_char_ptr(), &mut temp) };
    (ret == 0 && (0..=125_000).contains(&temp)).then_some(temp)
}

pub(crate) fn zone_passive(name: &CStr) -> Option<i32> {
    let mut temp: c_int = 0;
    // SAFETY: `name` is NUL-terminated and `temp` is a valid destination.
    let ret = unsafe { aurora_shim_zone_passive(name.as_char_ptr(), &mut temp) };
    (ret == 0 && (1..=125_000).contains(&temp)).then_some(temp)
}

pub(crate) fn fans_request(
    dev: *mut bindings::device,
    permille: u32,
    min_step_rpm: u32,
) -> i32 {
    // SAFETY: `dev` is NULL (shim locks `macsmc-hwmon` internally) or a locked bound hwmon device.
    unsafe { aurora_shim_fans_request(dev, permille, min_step_rpm) }
}

pub(crate) fn feed_qos_alloc(floor_pct: u32) -> *mut FeedQosCtx {
    // SAFETY: Allocates and registers a cpufreq QoS context (or returns NULL when disabled).
    unsafe { aurora_shim_feed_qos_alloc(floor_pct) }
}

pub(crate) fn feed_qos_apply(ctx: *mut FeedQosCtx, enabled: bool) -> bool {
    // SAFETY: NULL is ignored; valid contexts serialize internally.
    unsafe { aurora_shim_feed_qos_apply(ctx, enabled) }
}

pub(crate) fn feed_qos_begin_stop(ctx: *mut FeedQosCtx) {
    // SAFETY: NULL is ignored; atomic store only.
    unsafe { aurora_shim_feed_qos_begin_stop(ctx) };
}

pub(crate) fn feed_qos_destroy(ctx: *mut FeedQosCtx) {
    // SAFETY: NULL is ignored; called once during firmware shutdown after feed work stops.
    unsafe { aurora_shim_feed_qos_destroy(ctx) };
}

pub(crate) fn rtkit_set_rx_util_min(rtk: *mut bindings::apple_rtkit, util_min: i32) -> i32 {
    // SAFETY: NULL is ignored; valid RTKit handle is live while caller holds it.
    unsafe { aurora_shim_rtkit_set_rx_util_min(rtk, util_min) }
}

/// Asymmetric CPU capacity bounds `(max_non_top, top)` on the 0..1024 scale across possible CPUs.
/// On symmetric systems `max_non_top` is `0`.
pub(crate) fn cpu_capacity_bounds() -> (u32, u32) {
    let (mut max_non_top, mut top) = (0u32, 0u32);
    // SAFETY: both out-pointers are valid for the duration of the call.
    unsafe { aurora_shim_cpu_capacity_bounds(&mut max_non_top, &mut top) };
    (max_non_top, top)
}

pub(crate) struct UserptrPin {
    pub(crate) dev: *mut bindings::device,
    pub(crate) pages: *mut *mut bindings::page,
    pub(crate) nr_pages: c_ulong,
    pub(crate) sgt: *mut bindings::sg_table,
    pub(crate) readonly: bool,
    /// The pinning process's mm (held with `mmgrab`), whose `pinned_vm` counts the pages.
    mm: *mut bindings::mm_struct,
}

// SAFETY: Pinned pages + DMA-mapped sg_table are owned by the GEM BO and freed on drop.
unsafe impl Send for UserptrPin {}
// SAFETY: Read-only access to `sgt` during VM_BIND is synchronized by GEM lifetime.
unsafe impl Sync for UserptrPin {}

impl UserptrPin {
    pub(crate) fn pin(
        dev: *mut bindings::device,
        userptr: u64,
        size: u64,
        readonly: bool,
    ) -> Result<Self> {
        let mut pages = core::ptr::null_mut();
        let mut nr_pages = 0;
        let mut sgt = core::ptr::null_mut();
        let mut mm = core::ptr::null_mut();
        // SAFETY: `dev` is valid and output pointers are valid locals.
        to_result(unsafe {
            aurora_shim_userptr_pin(
                dev,
                userptr,
                size,
                readonly,
                &mut pages,
                &mut nr_pages,
                &mut sgt,
                &mut mm,
            )
        })?;
        Ok(Self {
            dev,
            pages,
            nr_pages,
            sgt,
            readonly,
            mm,
        })
    }
}

impl Drop for UserptrPin {
    fn drop(&mut self) {
        // SAFETY: fields were populated by `aurora_shim_userptr_pin`.
        unsafe {
            aurora_shim_userptr_unpin(
                self.dev,
                self.pages,
                self.nr_pages,
                self.sgt,
                self.readonly,
                self.mm,
            );
        }
    }
}

/// A position in the DMA-mapped entries of an SG table, one 16 KiB page at a time (shim.c
/// `struct aurora_sg_cursor`).
#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct SgCursor {
    sg: *mut bindings::scatterlist,
    left: c_uint,
    off: u64,
}

/// A cursor at page `start` of `sgt`, once its DMA entries are known to hold `count` pages from
/// there (`EINVAL` otherwise). The table must stay mapped while the cursor is used.
pub(crate) fn sg_cursor(
    sgt: *mut bindings::sg_table,
    start: usize,
    count: usize,
) -> Result<SgCursor> {
    let mut c = SgCursor {
        sg: core::ptr::null_mut(),
        left: 0,
        off: 0,
    };
    // SAFETY: `sgt` is null or a DMA-mapped sg_table; `c` is writable.
    to_result(unsafe { aurora_shim_sg_cursor_init(&mut c, sgt, start, count) })?;
    Ok(c)
}

/// KUnit: the SG cursor over a table of three entries (shim.c): 0, or the first failed check.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn sg_cursor_selftest() -> i32 {
    // SAFETY: No arguments; the C side builds and frees its own table.
    unsafe { aurora_shim_sg_cursor_selftest() }
}

/// The DMA addresses of the next `out.len()` pages of `c`, which `sg_cursor` counted.
pub(crate) fn sg_fill(c: &mut SgCursor, out: &mut [u64]) {
    // SAFETY: `c` came from `sg_cursor` over a table still mapped, and its caller asks for no
    // more pages than it counted; `out` is writable for `out.len()` entries.
    unsafe { aurora_shim_sg_cursor_fill(c, out.as_mut_ptr(), out.len()) };
}

#[inline]
pub(crate) fn memremap(phys: u64, size: usize, is_wb: bool) -> *mut u8 {
    // SAFETY: `phys` is a firmware-published physical address range.
    unsafe { aurora_shim_memremap(phys, size, is_wb).cast::<u8>() }
}

#[inline]
pub(crate) fn mem_unmap(cpu: *mut u8, is_wb: bool) {
    if !cpu.is_null() {
        // SAFETY: `cpu` came from `memremap`.
        unsafe { aurora_shim_mem_unmap(cpu.cast::<c_void>(), is_wb) };
    }
}

#[inline]
pub(crate) fn gem_set_ro_mmap(obj: *mut bindings::drm_gem_object) {
    // SAFETY: `obj` is a freshly constructed shmem GEM object before exposure to userspace.
    unsafe { aurora_shim_gem_set_ro_mmap(obj) };
}

#[inline]
pub(crate) fn vma_allow(
    obj: *mut bindings::drm_gem_object,
    file: *mut bindings::drm_file,
) -> Result {
    // SAFETY: `obj` and `file` are live DRM objects.
    to_result(unsafe { aurora_shim_vma_allow(obj, file) })
}

#[inline]
pub(crate) fn vma_revoke(obj: *mut bindings::drm_gem_object, file: *mut bindings::drm_file) {
    // SAFETY: `obj` and `file` are live DRM objects (or tag pointer for revoke).
    unsafe { aurora_shim_vma_revoke(obj, file) };
}

/// Tile map, target record and TPC bytes a render target needs, the bytes of target state it
/// needed and what was available.
#[derive(Copy, Clone, Debug)]
pub(crate) struct RenderTargetBytes {
    pub(crate) tilemap: u64,
    pub(crate) record: u64,
    pub(crate) tpc: u64,
    pub(crate) need: u64,
    pub(crate) avail: u64,
}

/// Rate-limited warning for a KICK refused with `err` because of the geometry of `pkt`'s render
/// target, naming the target, the bytes it needs and the submitting task.
pub(crate) fn warn_render_target(
    dev: *mut bindings::device,
    err: Error,
    pkt: &kernel::uapi::drm_aurora_pkt_render,
    bytes: &RenderTargetBytes,
) {
    // SAFETY: `dev` is the live GPU device; the call only formats its integer arguments and the
    // current task's name and PID.
    unsafe {
        aurora_shim_warn_render_target(
            dev,
            err.to_errno(),
            pkt.width_px,
            pkt.height_px,
            u32::from(pkt.layers),
            u32::from(pkt.samples),
            u32::from(pkt.utile_width_px),
            u32::from(pkt.utile_height_px),
            bytes.tilemap,
            bytes.record,
            bytes.tpc,
            bytes.need,
            bytes.avail,
        )
    };
}

#[inline]
pub(crate) fn trace_kick(phase: u8, qid: u32, count: u32, result: i32) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe { aurora_trace_kick(phase, qid, count, result) };
}

#[inline]
pub(crate) fn trace_doorbell(phase: u8, dm: u32, prio: u8, result: i32) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe { aurora_trace_doorbell(phase, dm, prio, result) };
}

#[inline]
pub(crate) fn trace_irq(phase: u8, is_sec: bool, ep: u8, msg: u64) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe { aurora_trace_irq(phase, u8::from(is_sec), ep, msg) };
}

#[inline]
pub(crate) fn trace_publish(
    engine: u8,
    qid: u32,
    stamp: u64,
    fence: &kernel::dma_fence::Fence,
    barriers: u8,
) {
    let raw = kernel::dma_fence::RawDmaFence::raw(fence);
    // SAFETY: `raw` is a live `dma_fence` the caller holds a reference to for this call.
    unsafe { aurora_trace_publish(engine, qid, stamp, raw, barriers) };
}

/// `aurora_keep`: a command of queue `uq` (QID `qid`, `engine` 0 render or 1 compute, `index` in
/// its kick) kept for `reason` behind `fence`, its engine's slot `depth` deep.
#[inline]
pub(crate) fn trace_keep(
    uq: u32,
    qid: u32,
    engine: u8,
    index: u32,
    reason: u8,
    fence: Option<&kernel::dma_fence::Fence>,
    depth: u32,
) {
    let raw = fence.map_or(core::ptr::null_mut(), kernel::dma_fence::RawDmaFence::raw);
    // SAFETY: `raw` is null or a live `dma_fence` the caller holds a reference to for this call.
    unsafe { aurora_trace_keep(uq, qid, engine, index, reason, raw, depth) };
}

#[inline]
pub(crate) fn trace_vm_bind_enabled() -> bool {
    // SAFETY: reads the static-key branch of the `aurora_vm_bind` tracepoint.
    unsafe { aurora_trace_vm_bind_enabled() }
}

#[inline]
pub(crate) fn trace_vm_bind(phase: u8, ops: u32, pages: u64, value: u64, result: i32) {
    // SAFETY: static-key tracepoint helper with plain scalar arguments.
    unsafe { aurora_trace_vm_bind(phase, ops, pages, value, result) };
}

#[inline]
pub(crate) fn trace_complete_enabled() -> bool {
    // SAFETY: reads the static-key branch of the `aurora_complete` tracepoint.
    unsafe { aurora_trace_complete_enabled() }
}

#[inline]
pub(crate) fn trace_complete(
    qid: u32,
    stamp: u64,
    hw_stamp: u64,
    gpu_start: u64,
    gpu_end: u64,
    fence: Option<&kernel::dma_fence::Fence>,
) {
    let raw = fence.map_or(core::ptr::null_mut(), |f| {
        kernel::dma_fence::RawDmaFence::raw(f)
    });
    // SAFETY: `raw` is either null or a live `dma_fence` reference held by the caller.
    unsafe { aurora_trace_complete(qid, stamp, hw_stamp, gpu_start, gpu_end, raw) };
}

pub(crate) type StageAShowFn = unsafe extern "C" fn(*mut c_void, *mut u8, usize) -> isize;
pub(crate) type StageAStoreFn = unsafe extern "C" fn(*mut c_void, *const u8, usize) -> i32;

pub(crate) fn sleep_pd_init(dev: *mut bindings::device) -> Result {
    // SAFETY: `dev` is valid during platform probe.
    to_result(unsafe { aurora_shim_sleep_pd_init(dev) })
}

pub(crate) fn sleep_pd_suspend_noirq_hold(dev: *mut bindings::device, hold_firmware: bool) -> i32 {
    // SAFETY: called from PM core `suspend_noirq` on a bound GPU device.
    unsafe { aurora_shim_sleep_pd_suspend_noirq_hold(dev, hold_firmware) }
}

pub(crate) fn sleep_pd_resume_noirq_release(dev: *mut bindings::device) -> i32 {
    // SAFETY: called from PM core `resume_noirq` on a bound GPU device.
    unsafe { aurora_shim_sleep_pd_resume_noirq_release(dev) }
}

pub(crate) fn pm_suspend_via_firmware() -> bool {
    // SAFETY: reads PM core global suspend mode flag.
    unsafe { aurora_shim_pm_suspend_via_firmware() }
}

pub(crate) fn pm_resume_via_firmware() -> bool {
    // SAFETY: reads PM core global resume mode flag.
    unsafe { aurora_shim_pm_resume_via_firmware() }
}

pub(crate) fn pm_dark_wake() -> bool {
    // SAFETY: reads PM core global dark-wake flag.
    unsafe { aurora_shim_pm_dark_wake() }
}

pub(crate) fn sleep_resume_count() -> u64 {
    // SAFETY: reads atomic/READ_ONCE resume counter from apple_sleep.
    unsafe { aurora_shim_sleep_resume_count() }
}

pub(crate) fn g16_tvm_enable(dev: *mut bindings::device) -> Result {
    // SAFETY: `dev` is the bound GPU device.
    to_result(unsafe { aurora_shim_g16_tvm_enable(dev) })
}

pub(crate) fn g16_hold_for_snapshot(dev: *mut bindings::device) -> Result {
    // SAFETY: the bound GPU device has an active PM vote during probe.
    to_result(unsafe { aurora_shim_g16_hold_for_snapshot(dev) })
}

pub(crate) fn sleep_power_lower(dev: *mut bindings::device) -> Result {
    // SAFETY: `dev` is the bound GPU device.
    to_result(unsafe { aurora_shim_sleep_power_lower(dev) })
}

pub(crate) fn sleep_power_raise(dev: *mut bindings::device, saved: u32) -> Result {
    // SAFETY: `dev` is the bound GPU device.
    to_result(unsafe { aurora_shim_sleep_power_raise(dev, saved) })
}

pub(crate) fn sleep_power_auto_on(dev: *mut bindings::device, saved: u32) -> Result {
    // SAFETY: `dev` is the bound GPU device.
    to_result(unsafe { aurora_shim_sleep_power_auto_on(dev, saved) })
}

pub(crate) fn rtkit_sleep_return(rtk: *mut bindings::apple_rtkit, cpu: *mut u8) -> Result {
    // SAFETY: the primary RTKit handle and ASC control register remain live across sleep.
    to_result(unsafe { aurora_shim_rtkit_sleep_return(rtk, cpu) })
}

pub(crate) fn g17_pmp_restore(dev: *mut bindings::device) -> Result {
    // SAFETY: the GPU device and its DT node remain bound over sleep.
    to_result(unsafe { aurora_shim_g17_pmp_restore(dev) })
}

pub(crate) fn stage_a_supported(
    dev: *mut bindings::device,
    classic: bool,
    peers: [SleepPeer; 2],
) -> bool {
    // SAFETY: the bound device owns both records' handles. The check retains no pointers.
    unsafe { aurora_shim_stage_a_supported(dev, classic, peers.as_ptr()) }
}

pub(crate) fn clpc_quiesce(ctx: *mut ClpcCtx) {
    // SAFETY: the platform owns the optional context and Stage A has excluded new kicks.
    unsafe { aurora_shim_clpc_quiesce(ctx) }
}

pub(crate) fn stage_a_sysfs_unregister(dev: *mut bindings::device) {
    // SAFETY: the platform device is still live and retains its driver resources.
    unsafe { aurora_shim_stage_a_sysfs_unregister(dev) }
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct SleepPeer {
    pub(crate) rtk: *mut bindings::apple_rtkit,
    pub(crate) mbox: *mut AppleMbox,
}

pub(crate) fn sleep_commit_prepare(
    dev: *mut bindings::device,
    peers: [SleepPeer; 2],
    bridge: *mut u8,
    gating: *mut u8,
) -> Result<*mut c_void> {
    // SAFETY: copies both records. The bound GPU owns the handles and optional SGX mappings.
    let ptr = unsafe { aurora_shim_sleep_commit_prepare(dev, peers.as_ptr(), bridge, gating) };
    kernel::error::from_err_ptr(ptr)
}

pub(crate) fn sleep_commit_finish(ptr: *mut c_void, saved: &mut u32) -> (bool, bool) {
    let mut ok = false;
    // SAFETY: `ptr` came from `sleep_commit_prepare` and is finished at most once.
    let stopped = unsafe { aurora_shim_sleep_commit_finish(ptr, saved, &mut ok) };
    (stopped, ok)
}

pub(crate) fn stage_a_sysfs_register(
    dev: *mut bindings::device,
    ctx: *mut c_void,
    show: StageAShowFn,
    store: StageAStoreFn,
) -> Result {
    // SAFETY: `dev` is valid during probe and `ctx` outlives the devm sysfs attribute.
    to_result(unsafe { aurora_shim_stage_a_sysfs_register(dev, ctx, show, store) })
}
