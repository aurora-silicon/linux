// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust replacements for the core `shim.c` FFI helpers: architectural timer
//! reads, coarse monotonic time, preemption/fatal-signal polling, mailbox and
//! RTKit helpers, PSD power-state transitions, native display handoff linking,
//! module retention, crash-log devcoredumps, ratelimited render-target warnings,
//! devres-managed sysfs attributes, `dma_resv_trylock`, and the
//! `classic_vertex_clustering` module parameter.

use core::sync::atomic::{AtomicI32, Ordering};
use kernel::bindings;
use kernel::error::{from_err_ptr, to_result, Result};
use kernel::ffi::{c_char, c_int, c_uint, c_ulong, c_void};
use kernel::prelude::*;

use super::{AppleMbox, RenderTargetBytes, StageAShowFn, StageAStoreFn};

#[allow(improper_ctypes)]
extern "C" {
    fn ktime_get_coarse_ts64(ts: *mut bindings::timespec64);
    #[cfg(not(CONFIG_ARM64))]
    fn ktime_get_raw() -> bindings::ktime_t;
    fn usleep_range_state(min: c_ulong, max: c_ulong, state: c_uint);
    #[cfg(CONFIG_DRM_APPLE)]
    fn apple_drm_link_device(
        consumer: *mut bindings::device,
        display_node: *const bindings::device_node,
    ) -> c_int;
    #[cfg(CONFIG_DEV_COREDUMP)]
    fn vmalloc_noprof(size: c_ulong) -> *mut c_void;
    #[cfg(CONFIG_DEV_COREDUMP)]
    fn dev_coredumpv(
        dev: *mut bindings::device,
        data: *mut c_void,
        datalen: usize,
        gfp: bindings::gfp_t,
    );
    #[cfg(all(CONFIG_KUNIT = "y", CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    fn dev_coredump_put(dev: *mut bindings::device);
    #[cfg(all(CONFIG_KUNIT = "y", CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    fn kunit_device_register(
        test: *mut bindings::kunit,
        name: *const c_char,
    ) -> *mut bindings::device;
    #[cfg(all(CONFIG_KUNIT = "y", CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    fn kernfs_find_and_get_ns(
        parent: *mut bindings::kernfs_node,
        name: *const c_char,
        ns: *const c_void,
    ) -> *mut bindings::kernfs_node;
    #[cfg(all(CONFIG_KUNIT = "y", CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    fn kernfs_put(kn: *mut bindings::kernfs_node);
}

#[inline]
pub(crate) fn cond_resched_or_fatal() -> bool {
    #[cfg(CONFIG_DEBUG_ATOMIC_SLEEP)]
    // SAFETY: static NUL-terminated file name and line number; checks atomic sleep rules.
    unsafe {
        bindings::__might_resched(
            kernel::c_str!(file!()).as_char_ptr(),
            line!() as c_int,
            0,
        );
    }
    #[cfg(not(CONFIG_PREEMPTION))]
    // SAFETY: voluntary preemption point in process context.
    unsafe {
        bindings::__cond_resched();
    }

    let task = kernel::task::Task::current_raw();
    // SAFETY: `task` is the live current `task_struct`.
    if unsafe { bindings::signal_pending(task) } == 0 {
        return false;
    }
    // SAFETY: `task` is the live current `task_struct`. `SIGKILL` (9) always lives in word 0
    // (`SIGKILL - 1 == 8 < 32`). Volatile read avoids data races with concurrent signal delivery.
    let sig0 = unsafe { core::ptr::read_volatile(&raw const (*task).pending.signal.sig[0]) };
    const SIGKILL_BIT: c_ulong = 1 << (9 - 1);
    (sig0 & SIGKILL_BIT) != 0
}

#[inline]
pub(crate) fn mbox_get(dev: *mut bindings::device, idx: i32) -> *mut AppleMbox {
    #[cfg(CONFIG_APPLE_MAILBOX)]
    {
        // SAFETY: `dev` is a valid device pointer; `apple_mbox_get` returns an ERR_PTR or handle.
        let mb = unsafe { bindings::apple_mbox_get(dev, idx as c_int) };
        match from_err_ptr(mb) {
            Ok(p) => p.cast::<AppleMbox>(),
            Err(_) => core::ptr::null_mut(),
        }
    }
    #[cfg(not(CONFIG_APPLE_MAILBOX))]
    {
        let _ = (dev, idx);
        core::ptr::null_mut()
    }
}

#[inline]
pub(crate) fn mbox_check_lifecycle(dev: *mut bindings::device, idx: i32) -> Result {
    #[cfg(CONFIG_APPLE_MAILBOX)]
    {
        // SAFETY: `dev` is a valid device pointer.
        let mb = from_err_ptr(unsafe { bindings::apple_mbox_get(dev, idx as c_int) })?;
        // SAFETY: `mb` is a valid non-ERR mailbox handle returned by `apple_mbox_get`.
        to_result(unsafe { bindings::apple_mbox_ascwrap_v6_require_safe_cpu_lifecycle(mb) })
    }
    #[cfg(not(CONFIG_APPLE_MAILBOX))]
    {
        let _ = (dev, idx);
        Err(ENODEV)
    }
}

#[inline]
pub(crate) fn mbox_start_cpu(mbox: *mut AppleMbox) -> Result {
    #[cfg(CONFIG_APPLE_MAILBOX)]
    {
        if mbox.is_null() {
            return Ok(());
        }
        // SAFETY: `mbox` is a live `apple_mbox` pointer owned by the caller.
        to_result(unsafe {
            bindings::apple_mbox_ascwrap_v6_start_cpu(mbox.cast::<bindings::apple_mbox>())
        })
    }
    #[cfg(not(CONFIG_APPLE_MAILBOX))]
    {
        let _ = mbox;
        Ok(())
    }
}

#[inline]
pub(crate) fn mbox_stop_cpu(mbox: *mut AppleMbox) -> bool {
    #[cfg(CONFIG_APPLE_MAILBOX)]
    {
        if mbox.is_null() {
            return false;
        }
        // SAFETY: `mbox` is a live `apple_mbox` pointer owned by the caller.
        unsafe {
            bindings::apple_mbox_ascwrap_v6_stop_cpu(mbox.cast::<bindings::apple_mbox>()) == 0
        }
    }
    #[cfg(not(CONFIG_APPLE_MAILBOX))]
    {
        let _ = mbox;
        false
    }
}

/// The boot that resumed the image left the ASC CPU halted: drop the started mark, no MMIO.
#[inline]
pub(crate) fn mbox_forget_cpu(mbox: *mut AppleMbox) {
    #[cfg(CONFIG_APPLE_MAILBOX)]
    if !mbox.is_null() {
        // SAFETY: `mbox` is a live `apple_mbox` pointer owned by the caller.
        unsafe { bindings::apple_mbox_ascwrap_v6_cpu_stopped(mbox.cast::<bindings::apple_mbox>()) };
    }
    #[cfg(not(CONFIG_APPLE_MAILBOX))]
    let _ = mbox;
}

#[inline]
pub(crate) fn rtkit_reinit_cold(rtk: *mut bindings::apple_rtkit) -> Result {
    if rtk.is_null() {
        return Err(ENODEV);
    }
    // SAFETY: `rtk` is a live RTKit instance owned by the caller.
    to_result(unsafe { bindings::apple_rtkit_reinit_cold_retaining_buffers(rtk) })
}

#[inline]
pub(crate) fn hib_reprobe(dev: *mut bindings::device) -> Result {
    #[cfg(CONFIG_APPLE_AURA_HIBERNATE)]
    {
        // SAFETY: `dev` is the bound device of the caller.
        to_result(unsafe { bindings::aura_hibernate_reprobe_after_thaw(dev) })
    }
    #[cfg(not(CONFIG_APPLE_AURA_HIBERNATE))]
    {
        let _ = dev;
        Err(EOPNOTSUPP)
    }
}

struct IomemGuard(*mut c_void);

impl Drop for IomemGuard {
    fn drop(&mut self) {
        // SAFETY: `self.0` was returned by `ioremap` or `ioremap_np`.
        unsafe { bindings::iounmap(self.0) };
    }
}

pub(crate) fn psd_set(dev: *mut bindings::device, name: &CStr, target: u32) -> Result {
    if dev.is_null() {
        return Err(EINVAL);
    }
    // SAFETY: `dev` is embedded in a `platform_device` (checked by caller's probe contract).
    let pdev = unsafe { kernel::container_of!(dev, bindings::platform_device, dev) };
    // SAFETY: `pdev` is a valid `platform_device` and `name` is NUL-terminated.
    let res = unsafe {
        bindings::platform_get_resource_byname(pdev, bindings::IORESOURCE_MEM, name.as_char_ptr())
    };
    if res.is_null() {
        return Err(ENODEV);
    }
    // SAFETY: `res` is a valid `struct resource` returned by `platform_get_resource_byname`.
    let size = unsafe { bindings::resource_size(res) } as usize;
    if size < 0xc0 {
        return Err(ENODEV);
    }
    // SAFETY: `res` is valid; mapping `[res->start, res->start + size)` as MMIO.
    let base = unsafe {
        let start = (*res).start;
        if ((*res).flags & (bindings::IORESOURCE_MEM_NONPOSTED as c_ulong)) != 0 {
            bindings::ioremap_np(start, size)
        } else {
            bindings::ioremap(start, size)
        }
    };
    if base.is_null() {
        return Err(ENOMEM);
    }
    let _guard = IomemGuard(base);

    // SAFETY: `size >= 0xc0`, so offsets `0x80`, `0x90`, and `0xbc` are 4-byte aligned in bounds.
    unsafe {
        if (bindings::readl(base.cast::<u8>().add(0x80).cast::<c_void>()) & 7) == target {
            return Ok(());
        }
        bindings::writel(target, base.cast::<u8>().add(0x90).cast::<c_void>());
        // Reading +0x80 clears +0xbc ack; poll ack first, then sample state.
        for i in 0..1000u32 {
            let ack = bindings::readl(base.cast::<u8>().add(0xbc).cast::<c_void>()) & 1;
            if ack != 0 || i >= 5 {
                if (bindings::readl(base.cast::<u8>().add(0x80).cast::<c_void>()) & 7) == target {
                    return Ok(());
                }
            }
            usleep_range_state(1000, 1200, bindings::TASK_UNINTERRUPTIBLE);
        }
    }

    // SAFETY: `dev` is a live `struct device`.
    let kdev: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
    let name_bstr = kernel::str::BStr::from_bytes(name.to_bytes());
    kernel::dev_err!(kdev, "Aurora GPU: PSD {} -> {} timed out\n", name_bstr, target);
    Err(ETIMEDOUT)
}

#[cfg(CONFIG_APPLE_RTKIT)]
struct BootLogCtx<'a> {
    rtk: *mut bindings::apple_rtkit,
    log_msg: u64,
    shmem_ready: &'a AtomicI32,
    crashed: &'a AtomicI32,
    result: c_int,
}

#[cfg(CONFIG_APPLE_RTKIT)]
unsafe extern "C" fn boot_log_cb(data: *mut c_void) {
    // SAFETY: `data` points to the stack-allocated `BootLogCtx` in `rtkit_boot_with_log`,
    // which stays live for the duration of the synchronous `apple_rtkit_boot_with` call.
    let ctx = unsafe { &mut *data.cast::<BootLogCtx<'_>>() };
    let start = kernel::time::Instant::<kernel::time::Monotonic>::now();
    let timeout = kernel::time::Delta::from_millis(1000);

    while ctx.shmem_ready.load(Ordering::Relaxed) == 0 {
        if ctx.crashed.load(Ordering::Relaxed) != 0 {
            ctx.result = EIO.to_errno();
            return;
        }
        if start.elapsed() > timeout {
            ctx.result = ETIMEDOUT.to_errno();
            return;
        }
        // SAFETY: `boot_log_cb` runs in sleepable process context during `apple_rtkit_boot_with`.
        unsafe { usleep_range_state(500, 1000, bindings::TASK_UNINTERRUPTIBLE) };
    }
    // SAFETY: `ctx.rtk` is a live `apple_rtkit` handle owned by the caller.
    ctx.result = unsafe {
        bindings::apple_rtkit_send_message(
            ctx.rtk,
            1,
            ctx.log_msg,
            core::ptr::null_mut(),
            false,
        )
    };
}

#[inline]
pub(crate) fn rtkit_boot_with_log(
    rtk: *mut bindings::apple_rtkit,
    log_msg: u64,
    shmem_ready: &AtomicI32,
    crashed: &AtomicI32,
) -> Result {
    #[cfg(CONFIG_APPLE_RTKIT)]
    {
        let mut ctx = BootLogCtx {
            rtk,
            log_msg,
            shmem_ready,
            crashed,
            result: 0,
        };
        // SAFETY: `rtk` is a live `apple_rtkit` handle; `ctx` stays on the stack until return.
        let ret = unsafe {
            bindings::apple_rtkit_boot_with(
                rtk,
                Some(boot_log_cb),
                (&raw mut ctx).cast::<c_void>(),
            )
        };
        to_result(if ret != 0 { ret } else { ctx.result })
    }
    #[cfg(not(CONFIG_APPLE_RTKIT))]
    {
        let _ = (rtk, log_msg, shmem_ready, crashed);
        Ok(())
    }
}

#[inline(always)]
pub(crate) fn timer_freq() -> u64 {
    #[cfg(target_arch = "aarch64")]
    {
        let f: u64;
        // SAFETY: `cntfrq_el0` is the architectural timer frequency register, readable at EL1.
        unsafe {
            core::arch::asm!(
                "mrs {}, cntfrq_el0",
                out(reg) f,
                options(nomem, nostack, preserves_flags),
            );
        }
        if f != 0 { f } else { 24_000_000 }
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        24_000_000
    }
}

#[inline(always)]
pub(crate) fn timer_counter() -> u64 {
    #[cfg(CONFIG_ARM64)]
    // SAFETY: reads the architectural physical counter via `__arch_counter_get_cntpct()`,
    // preserving the `ARM64_HAS_ECV` (`cntpctss_el0`) alternative and dependency ordering.
    unsafe {
        bindings::arch_timer_cntpct()
    }
    #[cfg(not(CONFIG_ARM64))]
    // SAFETY: `ktime_get_raw()` returns raw monotonic nanoseconds (`ktime_t` = `s64`).
    unsafe {
        ktime_get_raw() as u64
    }
}

#[inline]
pub(crate) fn coarse_now_ns() -> u64 {
    let mut ts = bindings::timespec64 {
        tv_sec: 0,
        tv_nsec: 0,
    };
    // SAFETY: `ts` is a valid stack-allocated output struct.
    unsafe { ktime_get_coarse_ts64(&mut ts) };
    (ts.tv_sec as u64)
        .wrapping_mul(1_000_000_000)
        .wrapping_add(ts.tv_nsec as u64)
}

/// As in the G16 backend, only a native display handed over this boot must be
/// published before we power the GPU. Otherwise keep the boot fb.
pub(crate) fn display_prepare(dev: *mut bindings::device, compat: *const c_char) -> Result {
    #[cfg(CONFIG_DRM_APPLE)]
    {
        // SAFETY: `compat` is a valid NUL-terminated C string; `of_find_compatible_node` returns
        // a referenced `device_node` or null.
        let np = unsafe {
            bindings::of_find_compatible_node(core::ptr::null_mut(), core::ptr::null(), compat)
        };
        let mut ret: c_int = 0;
        // SAFETY: `np` is live until `of_node_put(np)` below; `dev` is the GPU device being probed.
        if !np.is_null() && unsafe { bindings::of_device_is_available(np) } {
            ret = unsafe { apple_drm_link_device(dev, np) };
        }
        // SAFETY: `of_node_put` handles null cleanly and releases the ref from `of_find_compatible_node`.
        unsafe { bindings::of_node_put(np) };
        to_result(ret)
    }
    #[cfg(not(CONFIG_DRM_APPLE))]
    {
        let _ = (dev, compat);
        Ok(())
    }
}

#[inline]
pub(crate) fn module_try_get() -> bool {
    #[cfg(all(MODULE, CONFIG_MODULE_UNLOAD))]
    {
        // SAFETY: `__this_module` is constructed by the kernel at load time and stays live
        // while this module is loaded.
        unsafe { bindings::try_module_get(&raw mut bindings::__this_module) }
    }
    #[cfg(not(all(MODULE, CONFIG_MODULE_UNLOAD)))]
    {
        true
    }
}

#[inline]
pub(crate) fn rtkit_set_rx_util_min(rtk: *mut bindings::apple_rtkit, util_min: i32) -> i32 {
    if rtk.is_null() {
        return ENODEV.to_errno();
    }
    // SAFETY: `rtk` is non-null and live while caller holds it.
    unsafe { bindings::apple_rtkit_set_rx_util_min(rtk, util_min as c_int) }
}

/// Publish a firmware crash log as a device coredump. RTKit frees its copy of
/// the log when the crashed callback returns, so the coredump gets its own.
/// devcoredump holds one coredump per device: while the first is held, the log
/// of a second coprocessor is dropped.
pub(crate) fn save_crash_log(dev: *mut bindings::device, log: *const c_void, size: usize) {
    #[cfg(CONFIG_DEV_COREDUMP)]
    {
        if dev.is_null() || log.is_null() || size == 0 {
            return;
        }
        // SAFETY: allocates a `size`-byte vmalloc buffer; ownership transfers to `dev_coredumpv`
        // which frees it with `vfree`.
        let copy = unsafe { vmalloc_noprof(size as c_ulong) };
        if copy.is_null() {
            return;
        }
        // SAFETY: `log` is valid for `size` bytes and `copy` is a fresh non-overlapping buffer.
        unsafe {
            core::ptr::copy_nonoverlapping(log.cast::<u8>(), copy.cast::<u8>(), size);
            dev_coredumpv(dev, copy, size, bindings::GFP_KERNEL);
        }
    }
    #[cfg(not(CONFIG_DEV_COREDUMP))]
    {
        let _ = (dev, log, size);
    }
}

struct ErrFmt(Error);

impl kernel::fmt::Display for ErrFmt {
    fn fmt(&self, f: &mut kernel::fmt::Formatter<'_>) -> kernel::fmt::Result {
        match self.0.name() {
            Some(name) => {
                let s = core::str::from_utf8(name.to_bytes()).unwrap_or("?");
                f.write_str("-")?;
                f.write_str(s)
            }
            None => write!(f, "{}", self.0.to_errno()),
        }
    }
}

pub(crate) fn warn_render_target(
    dev: *mut bindings::device,
    err: Error,
    pkt: &kernel::uapi::drm_aurora_pkt_render,
    bytes: &RenderTargetBytes,
) {
    kernel::ratelimit::ratelimit_state_init!(
        _rs,
        kernel::ratelimit::Ratelimit::DEFAULT_INTERVAL,
        kernel::ratelimit::Ratelimit::DEFAULT_BURST,
    );
    let loc = kernel::c_str!(concat!(file!(), ":", line!()));
    if !_rs.ratelimit(loc) {
        return;
    }

    const COMM_LEN: usize = bindings::TASK_COMM_LEN as usize;
    let task = kernel::current!();
    let pid = task.pid();
    let mut comm_buf = [0u8; COMM_LEN];
    // SAFETY: `task.as_ptr()` is the live current `task_struct`; `comm` is `TASK_COMM_LEN` bytes.
    // Raw pointer copy avoids creating a shared reference to concurrently mutable `task_struct.comm`.
    unsafe {
        let src = (&raw const (*task.as_ptr()).comm).cast::<u8>();
        core::ptr::copy_nonoverlapping(src, comm_buf.as_mut_ptr(), COMM_LEN);
    }
    comm_buf[COMM_LEN - 1] = 0;
    let comm_len = comm_buf
        .iter()
        .position(|&b| b == 0)
        .unwrap_or(comm_buf.len());
    let comm = kernel::str::BStr::from_bytes(&comm_buf[..comm_len]);
    let err_fmt = ErrFmt(err);

    if !dev.is_null() {
        // SAFETY: `dev` is the live GPU device passed by the caller.
        let kdev: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
        kernel::dev_warn!(
            kdev,
            "KICK {}: render target {}x{} layers={} samples={} utile={}x{} tilemap={:#x} record={:#x} tpc={:#x} need={:#x} avail={:#x} [{}:{}]\n",
            err_fmt,
            pkt.width_px,
            pkt.height_px,
            pkt.layers,
            pkt.samples,
            pkt.utile_width_px,
            pkt.utile_height_px,
            bytes.tilemap,
            bytes.record,
            bytes.tpc,
            bytes.need,
            bytes.avail,
            comm,
            pid,
        );
    } else {
        kernel::pr_warn!(
            "KICK {}: render target {}x{} layers={} samples={} utile={}x{} tilemap={:#x} record={:#x} tpc={:#x} need={:#x} avail={:#x} [{}:{}]\n",
            err_fmt,
            pkt.width_px,
            pkt.height_px,
            pkt.layers,
            pkt.samples,
            pkt.utile_width_px,
            pkt.utile_height_px,
            bytes.tilemap,
            bytes.record,
            bytes.tpc,
            bytes.need,
            bytes.avail,
            comm,
            pid,
        );
    }
}

#[repr(C)]
struct AuroraSysfsAttr {
    attr: bindings::device_attribute,
    ctx: *mut c_void,
    show: StageAShowFn,
    store: Option<StageAStoreFn>,
}

unsafe extern "C" fn aurora_sysfs_show(
    _dev: *mut bindings::device,
    attr: *mut bindings::device_attribute,
    buf: *mut c_char,
) -> isize {
    // SAFETY: `attr` is embedded as the first field of `AuroraSysfsAttr` allocated in `sysfs_register`.
    let s = unsafe { &*kernel::container_of!(attr, AuroraSysfsAttr, attr) };
    // SAFETY: `s.ctx` stays live until `stage_a_sysfs_unregister` drains all active readers;
    // `buf` is a `PAGE_SIZE` sysfs output buffer.
    unsafe { (s.show)(s.ctx, buf.cast::<u8>(), bindings::PAGE_SIZE) }
}

unsafe extern "C" fn aurora_sysfs_store(
    _dev: *mut bindings::device,
    attr: *mut bindings::device_attribute,
    buf: *const c_char,
    count: usize,
) -> isize {
    // SAFETY: `attr` is embedded in `AuroraSysfsAttr` allocated in `sysfs_register`.
    let s = unsafe { &*kernel::container_of!(attr, AuroraSysfsAttr, attr) };
    let Some(store) = s.store else {
        return EINVAL.to_errno() as isize;
    };
    // SAFETY: `s.ctx` stays live until `stage_a_sysfs_unregister` drains all active writers;
    // `buf` is valid for `count` bytes.
    let ret = unsafe { store(s.ctx, buf.cast::<u8>(), count) };
    if ret < 0 { ret as isize } else { count as isize }
}

unsafe extern "C" fn aurora_sysfs_remove(dev: *mut bindings::device, data: *mut c_void) {
    let s = data.cast::<AuroraSysfsAttr>();
    // SAFETY: `dev` is the owning device and `s->attr` was registered with `device_create_file`.
    unsafe { bindings::device_remove_file(dev, &raw const (*s).attr) };
}

fn sysfs_register(
    dev: *mut bindings::device,
    name: &'static CStr,
    ctx: *mut c_void,
    show: StageAShowFn,
    store: Option<StageAStoreFn>,
) -> Result {
    if dev.is_null() || ctx.is_null() {
        return Err(EINVAL);
    }
    // SAFETY: allocates a devres-managed `AuroraSysfsAttr` with release callback `aurora_sysfs_remove`.
    let raw = unsafe {
        bindings::__devres_alloc_node(
            Some(aurora_sysfs_remove),
            core::mem::size_of::<AuroraSysfsAttr>(),
            bindings::GFP_KERNEL,
            bindings::NUMA_NO_NODE,
            c"aurora_sysfs_remove".as_char_ptr(),
        )
    };
    if raw.is_null() {
        return Err(ENOMEM);
    }
    let s = raw.cast::<AuroraSysfsAttr>();
    // SAFETY: `s` is a freshly allocated exclusive `AuroraSysfsAttr` buffer.
    unsafe {
        core::ptr::write_bytes(s, 0, 1);
        (*s).ctx = ctx;
        (*s).show = show;
        (*s).store = store;
        #[cfg(CONFIG_DEBUG_LOCK_ALLOC)]
        {
            (*s).attr.attr.key = kernel::static_lock_class!().as_ptr();
        }
        (*s).attr.attr.name = name.as_char_ptr();
        (*s).attr.attr.mode = if store.is_some() { 0o600 } else { 0o444 };
        (*s).attr.__bindgen_anon_1.show = Some(aurora_sysfs_show);
        (*s).attr.__bindgen_anon_2.store = if store.is_some() {
            Some(aurora_sysfs_store)
        } else {
            None
        };
    }
    // SAFETY: `dev` is valid and `(*s).attr` is fully initialized above.
    let ret = unsafe { bindings::device_create_file(dev, &raw const (*s).attr) };
    if ret != 0 {
        // SAFETY: `raw` has not been added to `dev` yet.
        unsafe { bindings::devres_free(raw) };
        return Err(Error::from_errno(ret));
    }
    // SAFETY: transfers ownership of `raw` to `dev`'s devres list.
    unsafe { bindings::devres_add(dev, raw) };
    Ok(())
}

pub(crate) fn stage_a_sysfs_register(
    dev: *mut bindings::device,
    ctx: *mut c_void,
    show: StageAShowFn,
    store: StageAStoreFn,
) -> Result {
    sysfs_register(dev, c"stage_a_restart", ctx, show, Some(store))
}

pub(crate) fn memory_sysfs_register(
    dev: *mut bindings::device,
    ctx: *mut c_void,
    show: StageAShowFn,
) -> Result {
    sysfs_register(dev, c"gpu_memory", ctx, show, None)
}

pub(crate) fn memory_limits_sysfs_register(
    dev: *mut bindings::device,
    ctx: *mut c_void,
    show: StageAShowFn,
    store: StageAStoreFn,
) -> Result {
    sysfs_register(dev, c"gpu_mem_limits_pct", ctx, show, Some(store))
}

pub(crate) fn stats_sysfs_register(
    dev: *mut bindings::device,
    ctx: *mut c_void,
    show: StageAShowFn,
) -> Result {
    sysfs_register(dev, c"agx_stats", ctx, show, None)
}

pub(crate) fn stage_a_sysfs_unregister(dev: *mut bindings::device) {
    if dev.is_null() {
        return;
    }
    // Optional sysfs files borrow firmware-owned state. Drain readers before shutdown.
    // SAFETY: `dev` is a live device; `devres_release` removes matching entries one by one.
    while unsafe {
        bindings::devres_release(
            dev,
            Some(aurora_sysfs_remove),
            None,
            core::ptr::null_mut(),
        )
    } == 0
    {}
}

#[inline]
pub(crate) fn dma_resv_trylock(resv: *mut bindings::dma_resv) -> bool {
    if resv.is_null() {
        return false;
    }
    // SAFETY: `resv` is non-null and live per caller contract.
    unsafe { bindings::dma_resv_trylock(resv) }
}

static CLASSIC_VERTEX_CLUSTERING: AtomicI32 = AtomicI32::new(-1);

unsafe extern "C" fn classic_vertex_clustering_set(
    val: *const c_char,
    _kp: *const bindings::kernel_param,
) -> c_int {
    if val.is_null() {
        return EINVAL.to_errno();
    }
    let mut v: c_int = 0;
    // SAFETY: `val` is a non-null NUL-terminated string from kernel module param handling.
    let ret = unsafe { bindings::kstrtoint(val, 0, &mut v) };
    if ret != 0 {
        return ret;
    }
    if !(-1..=3).contains(&v) {
        return EINVAL.to_errno();
    }
    CLASSIC_VERTEX_CLUSTERING.store(v, Ordering::Relaxed);
    0
}

unsafe extern "C" fn classic_vertex_clustering_get(
    buffer: *mut c_char,
    _kp: *const bindings::kernel_param,
) -> c_int {
    let s: &[u8] = match CLASSIC_VERTEX_CLUSTERING.load(Ordering::Relaxed) {
        -1 => b"-1\n\0",
        0 => b"0\n\0",
        1 => b"1\n\0",
        2 => b"2\n\0",
        3 => b"3\n\0",
        _ => b"-1\n\0",
    };
    // SAFETY: `buffer` is a kernel-allocated `PAGE_SIZE` buffer from `param_attr_show`.
    unsafe { core::ptr::copy_nonoverlapping(s.as_ptr(), buffer.cast::<u8>(), s.len()) };
    (s.len() - 1) as c_int
}

static CLASSIC_VERTEX_CLUSTERING_OPS: bindings::kernel_param_ops = bindings::kernel_param_ops {
    flags: 0,
    set: Some(classic_vertex_clustering_set),
    get: Some(classic_vertex_clustering_get),
    free: None,
};

#[cfg(MODULE)]
#[cfg_attr(not(target_os = "macos"), link_section = ".modinfo")]
#[used(compiler)]
static __DRM_AURORA_CLASSIC_VERTEX_CLUSTERING_PARM: [u8; 184] = *b"parm=classic_vertex_clustering:Classic G15S/G15C multi-cluster vertex tiling (-1=per-GPU default, 0=off, 1=32x32 1x, 2=all 1x utiles [experimental], 3=all single-layer [experimental])\0";

#[cfg(not(MODULE))]
#[cfg_attr(not(target_os = "macos"), link_section = ".modinfo")]
#[used(compiler)]
static __DRM_AURORA_CLASSIC_VERTEX_CLUSTERING_PARM: [u8; 195] = *b"drm_aurora.parm=classic_vertex_clustering:Classic G15S/G15C multi-cluster vertex tiling (-1=per-GPU default, 0=off, 1=32x32 1x, 2=all 1x utiles [experimental], 3=all single-layer [experimental])\0";

const _: () = {
    #[allow(non_upper_case_globals)]
    #[link_section = "__param"]
    #[used(compiler)]
    static __drm_aurora_classic_vertex_clustering_struct: kernel::module_param::KernelParam =
        kernel::module_param::KernelParam::new(bindings::kernel_param {
            name: kernel::str::as_char_ptr_in_const_context(if cfg!(MODULE) {
                c"classic_vertex_clustering"
            } else {
                c"drm_aurora.classic_vertex_clustering"
            }),
            // SAFETY: `__this_module` is constructed by the kernel at load time and stays live
            // until the module is unloaded.
            #[cfg(MODULE)]
            mod_: &raw mut bindings::__this_module,
            #[cfg(not(MODULE))]
            mod_: core::ptr::null_mut(),
            ops: core::ptr::from_ref(&CLASSIC_VERTEX_CLUSTERING_OPS),
            perm: 0o644,
            level: -1,
            flags: 0,
            __bindgen_anon_1: bindings::kernel_param__bindgen_ty_1 {
                arg: core::ptr::from_ref(&CLASSIC_VERTEX_CLUSTERING)
                    .cast_mut()
                    .cast(),
            },
        });
};

#[inline]
pub(crate) fn classic_vertex_clustering() -> i32 {
    CLASSIC_VERTEX_CLUSTERING.load(Ordering::Relaxed)
}

#[kernel::macros::kunit_tests(aurora_crash_log)]
mod tests {
    #[cfg(all(CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    use super::*;

    #[test]
    #[cfg(all(CONFIG_DEV_COREDUMP, CONFIG_SYSFS))]
    fn aurora_crash_log_save_test() {
        const LOG: [u8; 8] = [b'E', b'H', b'L', b'C', 0, 0xa5, 0x5a, 0xff];

        // SAFETY: running inside a KUnit test; returns the active `struct kunit *`.
        let test = unsafe { bindings::kunit_get_current_test() };
        assert!(!test.is_null());

        // SAFETY: `test` is the live KUnit test context; name is NUL-terminated.
        let dev = unsafe { kunit_device_register(test, c"aurora-crash-log".as_char_ptr()) };
        assert!(from_err_ptr(dev).is_ok() && !dev.is_null());

        // RTKit passes no log when it could not map or read the buffer.
        save_crash_log(dev, core::ptr::null(), 0);
        save_crash_log(dev, LOG.as_ptr().cast(), 0);
        save_crash_log(core::ptr::null_mut(), LOG.as_ptr().cast(), LOG.len());
        // SAFETY: `dev->kobj.sd` is a valid kernfs_node for the registered KUnit device.
        let no_link = unsafe {
            kernfs_find_and_get_ns((*dev).kobj.sd, c"devcoredump".as_char_ptr(), core::ptr::null())
        };
        if !no_link.is_null() {
            // SAFETY: release reference before asserting failure.
            unsafe { kernfs_put(no_link) };
        }
        assert!(no_link.is_null());

        // The coredump outlives the caller's buffer.
        let mut src = LOG;
        save_crash_log(dev, src.as_ptr().cast(), src.len());
        src.fill(0);

        // SAFETY: `dev->kobj.sd` is valid; returns a referenced kernfs_node on success.
        let link = unsafe {
            kernfs_find_and_get_ns((*dev).kobj.sd, c"devcoredump".as_char_ptr(), core::ptr::null())
        };
        if link.is_null() {
            // SAFETY: drop any coredump attached to `dev` before asserting failure.
            unsafe { dev_coredump_put(dev) };
        }
        assert!(!link.is_null());

        let mut out = [0u8; LOG.len()];
        // SAFETY: `link` is the `devcoredump` symlink created by `dev_coredumpv`; its target's
        // `priv_` is the devcd `kobject` embedded in `struct device`, whose class exposes
        // `dev_groups[0]->bin_attrs[0]` (`data`) with a `read` callback.
        let (target_ok, has_read, nread) = unsafe {
            let target = (*link).__bindgen_anon_1.symlink.target_kn;
            if target.is_null() {
                (false, false, -1)
            } else {
                let kobj = (*target).priv_.cast::<bindings::kobject>();
                let dump = kernel::container_of!(kobj, bindings::device, kobj);
                let group = *(*(*dump).class).dev_groups;
                let data = *(*group).bin_attrs;
                match (*data).read {
                    Some(f) => (
                        true,
                        true,
                        f(
                            core::ptr::null_mut(),
                            &raw mut (*dump).kobj,
                            data,
                            out.as_mut_ptr().cast::<c_char>(),
                            0,
                            out.len(),
                        ),
                    ),
                    None => (true, false, -1),
                }
            }
        };

        // Release references before assertions so a test failure cannot leak them.
        // SAFETY: releases the kernfs ref from `kernfs_find_and_get_ns` and drops the coredump.
        unsafe {
            kernfs_put(link);
            dev_coredump_put(dev);
        }

        assert!(target_ok);
        assert!(has_read);
        assert_eq!(nread, LOG.len() as isize);
        assert_eq!(out, LOG);
    }
}
