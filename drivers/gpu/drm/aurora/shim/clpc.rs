// SPDX-License-Identifier: GPL-2.0-only

//! CLPC, thermal zones, fans, and CPU frequency floor (feed QoS) glue.

use core::cell::UnsafeCell;
use core::ffi::{c_int, c_void};
use core::pin::Pin;
use core::ptr;
use core::sync::atomic::{
    fence, AtomicBool, AtomicI32, AtomicI64, AtomicPtr, AtomicU32, AtomicU64, AtomicU8, AtomicUsize,
    Ordering,
};
use kernel::bindings;
use kernel::error::{Error, Result};
use kernel::ffi::c_ulong;
use kernel::prelude::*;
use kernel::time::msecs_to_jiffies;
use kernel::types::Opaque;

use crate::power::{CLPC_EFFORT_TABLE_MAX, FULL_EFFORT};

const AURORA_CLPC_IDLE_MS: u32 = 50;
const AURORA_CLPC_EFFORT_IDLE_NS: i64 = 2_000_000;
const AURORA_CLPC_EFFORT_LIGHT_ENTER: u32 = 160;
const AURORA_CLPC_EFFORT_LIGHT_EXIT: u32 = 180;
// Frequency-invariant continuous GPU effort controller (SKSM 26B123 Balanced/Low-Power):
//   work_norm = exec_permille * eff_win / 0x10000
//   req_util  = ceil(exec_permille * eff_win * 16 / 10000)   (1.6x headroom)
//   req_frame = ceil(max_run_us * eff_win / 4500)            (120 Hz margin)
// Instant UP to smallest OPP >= max(req_util, req_frame); when `base_bounded`
// is true (e.g. T6041's 338 -> 618 MHz >= 50% base gap), index 0 (`opp01`) is
// bounded to <110/120 permille predicted duty and <3500/4000 us predicted run
// (enter/stay) and uses a 5.0 ms in-flight lift guard; all other sub-full OPPs
// (and index 0 when `base_bounded == false`) use a 6.5 ms lift guard.
// Light loads (work_norm < 160 permille) descend immediately to max(down, 1)
// when `base_bounded` (and to opp01 on the next window, 400 ms total), or
// directly to `down` when `!base_bounded`; moderate loads use damped midpoint
// decay with 8% deadband and 1-window hold; FeedDetector boost from a sub-full
// rung snaps to FULL and holds 10 windows (~2 s).
const AURORA_CLPC_HEADROOM_NUM: u64 = 16;
const AURORA_CLPC_HEADROOM_DEN: u64 = 10;
const AURORA_CLPC_FRAME_BUDGET_US: u64 = 4500;
const AURORA_CLPC_FRAME_FULL_US: u32 = 8000;
const AURORA_CLPC_SAT_PERMILLE: u32 = 850;
const AURORA_CLPC_OPP01_ENTER_DUTY_PERMILLE: u64 = 110;
const AURORA_CLPC_OPP01_STAY_DUTY_PERMILLE: u64 = 120;
const AURORA_CLPC_OPP01_ENTER_RUN_US: u64 = 3500;
const AURORA_CLPC_OPP01_STAY_RUN_US: u64 = 4000;
const AURORA_CLPC_DOWN_DEADBAND_PCT: u64 = 8;
const AURORA_CLPC_DOWN_HOLD_WINDOWS: u8 = 1;
const AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS: u8 = 10;
const AURORA_CLPC_LIFT_OPP01_US: u32 = 5000;
const AURORA_CLPC_LIFT_SUBFULL_US: u32 = 6500;
const AURORA_CLPC_LIFT_OPP01_NS: u64 = (AURORA_CLPC_LIFT_OPP01_US as u64) * 1_000;
const AURORA_CLPC_LIFT_SUBFULL_NS: u64 = (AURORA_CLPC_LIFT_SUBFULL_US as u64) * 1_000;

pub(super) type ClpcInFlightFn = unsafe extern "C" fn(*mut c_void) -> bool;

struct ClpcInFlight {
    cb: Option<ClpcInFlightFn>,
    arg: *mut c_void,
}

struct ClpcState {
    drain_seq: u64,
    busy_start_ns: u64,
    effort_table: [u32; CLPC_EFFORT_TABLE_MAX],
    effort_table_len: usize,
    effort_idx: usize,
    base_bounded: bool,
    window_effort: u32,
    work_norm: u32,
    down_hold: u8,
    force_full_hold: bool,
    busy_valid: bool,
    effort_light: bool,
    split_effort: bool,
    busy_permille: u32,
    busy_exec_permille: u32,
    demand_target: u32,
}

const AURORA_CLPC_PROFILE_BALANCED: u32 = 0;
const AURORA_CLPC_PROFILE_LOW_POWER: u32 = 1;
const AURORA_CLPC_PROFILE_PERFORMANCE: u32 = 2;

const _: () = assert!(core::mem::size_of::<usize>() == core::mem::size_of::<c_ulong>());

#[repr(C)]
struct AppleClpcGpu {
    _opaque: [u8; 0],
}

// Host waiters on output fences, defined in `shim/fence.rs`. The CLPC effort
// code reads them with a barrier that pairs with `aurora_out_enable_signaling()`.
extern "C" {
    static aurora_out_waiters: AtomicI32;
    static aurora_out_waits: AtomicI64;
}

#[cfg(any(CONFIG_APPLE_CLPC = "y", all(CONFIG_APPLE_CLPC = "m", MODULE)))]
mod clpc_ffi {
    use super::*;
    use core::ffi::c_uint;

    #[allow(improper_ctypes)]
    extern "C" {
        fn apple_clpc_gpu_get(dev: *mut bindings::device, out: *mut *mut AppleClpcGpu) -> c_int;
        fn apple_clpc_gpu_has_demand(gpu: *const AppleClpcGpu) -> bool;
        fn apple_clpc_gpu_set_active(gpu: *mut AppleClpcGpu, active: bool);
        fn apple_clpc_gpu_poke(gpu: *mut AppleClpcGpu, count: u64);
        fn apple_clpc_gpu_note_submissions(gpu: *mut AppleClpcGpu, count: u64);
        fn apple_clpc_gpu_set_busy(gpu: *mut AppleClpcGpu, permille: c_uint);
        fn apple_clpc_gpu_clear_busy(gpu: *mut AppleClpcGpu);
        fn apple_clpc_gpu_set_power_mw(gpu: *mut AppleClpcGpu, power_mw: c_uint);
        fn apple_clpc_gpu_power_cap(gpu: *mut AppleClpcGpu) -> c_uint;
        fn apple_clpc_gpu_power_cap_level(
            gpu: *mut AppleClpcGpu,
            max_level: *mut c_uint,
        ) -> c_uint;
        fn apple_clpc_gpu_profile(gpu: *const AppleClpcGpu) -> bindings::platform_profile_option;
        fn apple_clpc_gpu_put(gpu: *mut AppleClpcGpu);
    }

    #[inline]
    pub(super) fn get(dev: *mut bindings::device) -> (c_int, *mut AppleClpcGpu) {
        let mut gpu = ptr::null_mut();
        // SAFETY: `dev` is a live platform device pointer; `gpu` is a valid out pointer.
        let ret = unsafe { apple_clpc_gpu_get(dev, &mut gpu) };
        (ret, gpu)
    }

    #[inline]
    pub(super) fn has_demand(gpu: *const AppleClpcGpu) -> bool {
        // SAFETY: `apple_clpc_gpu_has_demand` accepts null or a live handle.
        unsafe { apple_clpc_gpu_has_demand(gpu) }
    }

    #[inline]
    pub(super) fn set_active(gpu: *mut AppleClpcGpu, active: bool) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_set_active(gpu, active) };
    }

    #[inline]
    pub(super) fn poke(gpu: *mut AppleClpcGpu, count: u64) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_poke(gpu, count) };
    }

    #[inline]
    pub(super) fn note_submissions(gpu: *mut AppleClpcGpu, count: u64) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_note_submissions(gpu, count) };
    }

    #[inline]
    pub(super) fn set_busy(gpu: *mut AppleClpcGpu, permille: u32) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_set_busy(gpu, permille) };
    }

    #[inline]
    pub(super) fn clear_busy(gpu: *mut AppleClpcGpu) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_clear_busy(gpu) };
    }

    #[inline]
    pub(super) fn set_power_mw(gpu: *mut AppleClpcGpu, power_mw: u32) {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_set_power_mw(gpu, power_mw) };
    }

    #[inline]
    pub(super) fn power_cap(gpu: *mut AppleClpcGpu) -> u32 {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_power_cap(gpu) }
    }

    #[inline]
    pub(super) fn power_cap_level(gpu: *mut AppleClpcGpu) -> (u32, u32) {
        let mut max_lvl: c_uint = 0;
        // SAFETY: caller ensures `gpu` is a live CLPC handle; `max_lvl` is a stack local.
        let lvl = unsafe { apple_clpc_gpu_power_cap_level(gpu, &mut max_lvl) };
        (lvl, max_lvl)
    }

    #[inline]
    pub(super) fn profile(gpu: *const AppleClpcGpu) -> bindings::platform_profile_option {
        // SAFETY: caller ensures `gpu` is a live CLPC handle.
        unsafe { apple_clpc_gpu_profile(gpu) }
    }

    #[inline]
    pub(super) fn put(gpu: *mut AppleClpcGpu) {
        // SAFETY: releases the reference acquired by `apple_clpc_gpu_get`.
        unsafe { apple_clpc_gpu_put(gpu) };
    }
}

#[cfg(not(any(CONFIG_APPLE_CLPC = "y", all(CONFIG_APPLE_CLPC = "m", MODULE))))]
mod clpc_ffi {
    use super::*;

    #[inline]
    pub(super) fn get(_dev: *mut bindings::device) -> (c_int, *mut AppleClpcGpu) {
        (0, ptr::null_mut())
    }
    #[inline]
    pub(super) fn has_demand(_gpu: *const AppleClpcGpu) -> bool {
        false
    }
    #[inline]
    pub(super) fn set_active(_gpu: *mut AppleClpcGpu, _active: bool) {}
    #[inline]
    pub(super) fn poke(_gpu: *mut AppleClpcGpu, _count: u64) {}
    #[inline]
    pub(super) fn note_submissions(_gpu: *mut AppleClpcGpu, _count: u64) {}
    #[inline]
    pub(super) fn set_busy(_gpu: *mut AppleClpcGpu, _permille: u32) {}
    #[inline]
    pub(super) fn clear_busy(_gpu: *mut AppleClpcGpu) {}
    #[inline]
    pub(super) fn set_power_mw(_gpu: *mut AppleClpcGpu, _power_mw: u32) {}
    #[inline]
    pub(super) fn power_cap(_gpu: *mut AppleClpcGpu) -> u32 {
        0
    }
    #[inline]
    pub(super) fn power_cap_level(_gpu: *mut AppleClpcGpu) -> (u32, u32) {
        (0, 0)
    }
    #[inline]
    pub(super) fn profile(_gpu: *const AppleClpcGpu) -> bindings::platform_profile_option {
        bindings::platform_profile_option_PLATFORM_PROFILE_BALANCED
    }
    #[inline]
    pub(super) fn put(_gpu: *mut AppleClpcGpu) {}
}

#[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
mod pmgr_ffi {
    use super::*;

    pub(super) const REACHABLE: bool = true;

    extern "C" {
        fn apple_pmgr_gpu_tracking_start();
        fn apple_pmgr_gpu_tracking_stop();
        fn apple_pmgr_gpu_busy_get() -> c_int;
        fn apple_pmgr_gpu_busy_put();
    }

    #[inline]
    pub(super) fn tracking_start() {
        // SAFETY: exported symbol from reachable `apple-pmgr-misc`.
        unsafe { apple_pmgr_gpu_tracking_start() };
    }
    #[inline]
    pub(super) fn tracking_stop() {
        // SAFETY: pairs with `apple_pmgr_gpu_tracking_start`.
        unsafe { apple_pmgr_gpu_tracking_stop() };
    }
    #[inline]
    pub(super) fn busy_get() -> c_int {
        // SAFETY: exported symbol from reachable `apple-pmgr-misc`.
        unsafe { apple_pmgr_gpu_busy_get() }
    }
    #[inline]
    pub(super) fn busy_put() {
        // SAFETY: pairs with a successful `apple_pmgr_gpu_busy_get`.
        unsafe { apple_pmgr_gpu_busy_put() };
    }
}

#[cfg(not(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE))))]
mod pmgr_ffi {
    use super::*;

    pub(super) const REACHABLE: bool = false;

    #[inline]
    pub(super) fn tracking_start() {}
    #[inline]
    pub(super) fn tracking_stop() {}
    #[inline]
    pub(super) fn busy_get() -> c_int {
        0
    }
    #[inline]
    pub(super) fn busy_put() {}
}

#[cfg(any(
    CONFIG_SENSORS_MACSMC_HWMON = "y",
    all(CONFIG_SENSORS_MACSMC_HWMON = "m", MODULE)
))]
mod macsmc_ffi {
    use super::*;
    use core::ffi::c_uint;

    #[allow(improper_ctypes)]
    extern "C" {
        fn macsmc_hwmon_fans_request(
            dev: *mut bindings::device,
            permille: c_uint,
            min_step_rpm: c_uint,
        ) -> c_int;
        fn macsmc_hwmon_fans_managed(dev: *mut bindings::device) -> bool;
        fn macsmc_hwmon_fans_set_target_offset(dev: *mut bindings::device, offset_mc: c_uint);
    }

    #[inline]
    pub(super) fn fans_request(
        dev: *mut bindings::device,
        permille: u32,
        min_step_rpm: u32,
    ) -> i32 {
        // SAFETY: `dev` is a locked bound `macsmc-hwmon` device.
        unsafe { macsmc_hwmon_fans_request(dev, permille, min_step_rpm) }
    }

    #[inline]
    pub(super) fn fans_managed(dev: *mut bindings::device) -> bool {
        // SAFETY: `dev` is a locked bound `macsmc-hwmon` device.
        unsafe { macsmc_hwmon_fans_managed(dev) }
    }

    #[inline]
    pub(super) fn fans_set_target_offset(dev: *mut bindings::device, offset_mc: u32) {
        // SAFETY: `dev` is a locked bound `macsmc-hwmon` device.
        unsafe { macsmc_hwmon_fans_set_target_offset(dev, offset_mc) }
    }
}

#[cfg(not(any(
    CONFIG_SENSORS_MACSMC_HWMON = "y",
    all(CONFIG_SENSORS_MACSMC_HWMON = "m", MODULE)
)))]
mod macsmc_ffi {
    use super::*;

    #[inline]
    pub(super) fn fans_request(
        _dev: *mut bindings::device,
        _permille: u32,
        _min_step_rpm: u32,
    ) -> i32 {
        -(bindings::ENODEV as i32)
    }

    #[inline]
    pub(super) fn fans_managed(_dev: *mut bindings::device) -> bool {
        false
    }

    #[inline]
    pub(super) fn fans_set_target_offset(_dev: *mut bindings::device, _offset_mc: u32) {}
}

#[inline]
fn clpc_ktime_get_ns() -> u64 {
    // SAFETY: `ktime_get` reads the monotonic kernel clock.
    unsafe { bindings::ktime_get().max(0) as u64 }
}

#[inline]
fn jiffies_now() -> usize {
    // SAFETY: `jiffies` is a volatile kernel global updated by the timer tick.
    unsafe { ptr::read_volatile(ptr::addr_of!(bindings::jiffies)) }
}

#[inline]
fn queue_work_dfl(work: *mut bindings::work_struct) {
    // SAFETY: `system_dfl_wq` is always initialized and `work` is an initialized work item.
    unsafe {
        bindings::queue_work_on(
            bindings::wq_misc_consts_WORK_CPU_UNBOUND as c_int,
            bindings::system_dfl_wq,
            work,
        );
    }
}

#[inline]
fn mod_delayed_work_dfl(dwork: *mut bindings::delayed_work, delay: c_ulong) {
    // SAFETY: `system_dfl_wq` is always initialized and `dwork` is an initialized delayed work.
    unsafe {
        bindings::mod_delayed_work_on(
            bindings::wq_misc_consts_WORK_CPU_UNBOUND as c_int,
            bindings::system_dfl_wq,
            dwork,
            delay,
        );
    }
}

#[pin_data]
pub(crate) struct ClpcCtx {
    gpu: *mut AppleClpcGpu,
    #[pin]
    lock: Opaque<bindings::mutex>,
    /// Serializes active transitions and effort writes, inside `lock` when both are held.
    #[pin]
    state_lock: Opaque<bindings::spinlock_t>,
    /// In-flight callback registered by `Firmware`; guarded by `lock`.
    in_flight: UnsafeCell<ClpcInFlight>,
    /// Effort-hold and busy-share state; guarded by `state_lock`.
    state: UnsafeCell<ClpcState>,
    poke_seq: AtomicU64,
    #[pin]
    wake_work: Opaque<bindings::work_struct>,
    #[pin]
    idle_work: Opaque<bindings::delayed_work>,
    #[pin]
    effort_timer: Opaque<bindings::hrtimer>,
    #[pin]
    lift_timer: Opaque<bindings::hrtimer>,
    active: AtomicI32,
    effort_held: AtomicI32,
    effort_value: AtomicU32,
    gpu_busy: AtomicBool,
    force_full: AtomicBool,
    boost_busy: AtomicBool,
    clpc_busy_scaled: AtomicBool,
    dying: AtomicI32,
    pmgr_tracked: bool,
    pmgr_busy: AtomicBool,
    demand_effort: AtomicBool,
    effort_ptr: AtomicPtr<u8>,
    last_poke_jiffies: AtomicUsize,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_active_calls: AtomicI32,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_inactive_calls: AtomicI32,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_clear_busy_calls: AtomicI32,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_clpc_busy_valid: AtomicBool,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_last_clpc_busy: AtomicU32,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_has_profile_override: AtomicBool,
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    kunit_profile_override: AtomicU32,
}

impl ClpcCtx {
    #[inline]
    fn raw_effort_timer(&self) -> *mut bindings::hrtimer {
        let this = ptr::from_ref(self);
        // SAFETY: `this` points to a valid pinned `ClpcCtx`; `&raw const` preserves
        // whole-object provenance for `container_of!` in `clpc_effort_timer_fn`.
        Opaque::cast_into(unsafe { &raw const (*this).effort_timer })
    }

    #[inline]
    fn raw_lift_timer(&self) -> *mut bindings::hrtimer {
        let this = ptr::from_ref(self);
        // SAFETY: `this` points to a valid pinned `ClpcCtx`; `&raw const` preserves
        // whole-object provenance for `container_of!` in `clpc_lift_timer_fn`.
        Opaque::cast_into(unsafe { &raw const (*this).lift_timer })
    }
}

// SAFETY: `ClpcCtx` synchronizes all mutable state through its mutex, spinlock, and atomics.
unsafe impl Send for ClpcCtx {}
// SAFETY: `ClpcCtx` synchronizes all mutable state through its mutex, spinlock, and atomics.
unsafe impl Sync for ClpcCtx {}

struct StaticSpinLock(Opaque<bindings::spinlock_t>);

// SAFETY: `spinlock_t` is a kernel lock initialized once before concurrent use.
unsafe impl Sync for StaticSpinLock {}

// Active demand-effort M5 context for immediate host-waiter lift from
// `aurora_out_enable_signaling()`.
// Lock order: `ctx.lock` -> `M5_EFFORT_LOCK` -> `ctx.state_lock`;
//             `dma_fence->lock` -> `M5_EFFORT_LOCK` -> `ctx.state_lock`.
static M5_EFFORT_LOCK_STATE: AtomicU8 = AtomicU8::new(0);
static M5_EFFORT_LOCK: StaticSpinLock = StaticSpinLock(Opaque::uninit());
static M5_EFFORT_CTX: AtomicPtr<ClpcCtx> = AtomicPtr::new(ptr::null_mut());

#[export_name = "aurora_m5_below_full"]
static M5_BELOW_FULL: AtomicI32 = AtomicI32::new(0);

#[inline]
fn m5_effort_lock_ptr() -> *mut bindings::spinlock_t {
    if M5_EFFORT_LOCK_STATE.load(Ordering::Acquire) != 2 {
        m5_effort_lock_init_slow();
    }
    M5_EFFORT_LOCK.0.get()
}

#[cold]
fn m5_effort_lock_init_slow() {
    if M5_EFFORT_LOCK_STATE
        .compare_exchange(0, 1, Ordering::AcqRel, Ordering::Acquire)
        .is_ok()
    {
        // SAFETY: Exclusive one-time initialization of the pinned static `spinlock_t`
        // with a static lockdep class key.
        unsafe {
            bindings::__spin_lock_init(
                M5_EFFORT_LOCK.0.get(),
                c"aurora_m5_effort_lock".as_char_ptr(),
                kernel::static_lock_class!().as_ptr(),
            );
        }
        M5_EFFORT_LOCK_STATE.store(2, Ordering::Release);
    } else {
        while M5_EFFORT_LOCK_STATE.load(Ordering::Acquire) != 2 {
            core::hint::spin_loop();
        }
    }
}

#[inline]
fn clpc_write_effort(ptr: *mut u8, val: u32) {
    if ptr.is_null() {
        return;
    }
    let p = ptr.cast::<u32>();
    // SAFETY: `effort_ptr` points to the shared 64-byte firmware effort slot (at least two u32
    // words) kept mapped until cleared under `state_lock` in `clpc_set_effort` / `clpc_put`.
    unsafe {
        p.add(1).write_volatile(0);
        p.write_volatile(val);
    }
    super::clean_range_nodsb(ptr.cast_const(), 64);
    super::dsb_sy();
}

#[inline]
fn m5_sync_below_full(ctx: &ClpcCtx) {
    let demand = ctx.demand_effort.load(Ordering::Relaxed);
    let below = demand
        && !ctx.effort_ptr.load(Ordering::Relaxed).is_null()
        && ctx.dying.load(Ordering::Relaxed) == 0
        && ctx.active.load(Ordering::Relaxed) != 0
        && (ctx.effort_held.load(Ordering::Relaxed) == 0
            || ctx.effort_value.load(Ordering::Relaxed) < FULL_EFFORT);

    if demand {
        M5_BELOW_FULL.store(i32::from(below), Ordering::Relaxed);
    }
}

/// Called from `aurora_clpc_boost_for_waiter()` in `shim/fence.rs` after finding effort below full.
#[no_mangle]
pub(super) extern "C" fn __aurora_clpc_boost_for_waiter() {
    let lock = m5_effort_lock_ptr();
    // SAFETY: `M5_EFFORT_LOCK` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(lock) };
    let ctx_ptr = M5_EFFORT_CTX.load(Ordering::Relaxed);
    if !ctx_ptr.is_null() {
        // SAFETY: `ctx_ptr` remains valid while registered in `M5_EFFORT_CTX` because
        // `clpc_put` clears `M5_EFFORT_CTX` under `M5_EFFORT_LOCK` before freeing `ctx`.
        let ctx = unsafe { &*ctx_ptr };
        // SAFETY: Lock order is `M5_EFFORT_LOCK` -> `ctx.state_lock`; IRQs are disabled.
        unsafe { bindings::spin_lock(ctx.state_lock.get()) };
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        if ctx.dying.load(Ordering::Relaxed) == 0
            && ctx.active.load(Ordering::Relaxed) != 0
            && ctx.demand_effort.load(Ordering::Relaxed)
            && !effort_ptr.is_null()
            && (ctx.effort_held.load(Ordering::Relaxed) == 0
                || ctx.effort_value.load(Ordering::Relaxed) < FULL_EFFORT)
        {
            // SAFETY: `effort_timer` is initialized; non-blocking cancel under spinlock.
            unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer()) };
            // SAFETY: `ctx.state_lock` is held.
            unsafe { (*ctx.state.get()).demand_target = FULL_EFFORT };
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(FULL_EFFORT, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, FULL_EFFORT);
            M5_BELOW_FULL.store(0, Ordering::Relaxed);
        }
        // SAFETY: Paired with `spin_lock` above.
        unsafe { bindings::spin_unlock(ctx.state_lock.get()) };
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(lock, flags) };
}

#[inline]
fn clpc_is_perf_profile(ctx: &ClpcCtx) -> bool {
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    if ctx.kunit_has_profile_override.load(Ordering::Relaxed) {
        return ctx.kunit_profile_override.load(Ordering::Relaxed)
            == AURORA_CLPC_PROFILE_PERFORMANCE;
    }
    if ctx.gpu.is_null() {
        return false;
    }
    clpc_ffi::profile(ctx.gpu) == bindings::platform_profile_option_PLATFORM_PROFILE_PERFORMANCE
}

#[inline]
fn clpc_reset_continuous_locked(state: &mut ClpcState) {
    state.effort_idx = if state.effort_table_len >= 2 {
        state.effort_table_len - 1
    } else {
        0
    };
    state.window_effort = FULL_EFFORT;
    state.work_norm = 0;
    state.down_hold = 0;
    state.force_full_hold = false;
    state.effort_light = false;
}

#[inline]
fn clpc_effort_light_locked(ctx: &ClpcCtx, state: &ClpcState) -> bool {
    if !state.busy_valid || !state.effort_light {
        return false;
    }
    if !ctx.demand_effort.load(Ordering::Relaxed)
        && state.effort_table_len >= 2
        && (ctx.force_full.load(Ordering::Relaxed)
            || clpc_is_perf_profile(ctx)
            || state.effort_idx + 1 >= state.effort_table_len)
    {
        return false;
    }
    true
}

#[inline]
fn clpc_effort_target_locked(ctx: &ClpcCtx, state: &ClpcState) -> u32 {
    if ctx.demand_effort.load(Ordering::Relaxed) {
        return state.demand_target;
    }
    if state.effort_table_len < 2
        || !state.busy_valid
        || ctx.force_full.load(Ordering::Relaxed)
        || clpc_is_perf_profile(ctx)
    {
        return FULL_EFFORT;
    }
    state.effort_table[state.effort_idx.min(state.effort_table_len - 1)]
}

#[inline]
fn clpc_scale_busy(permille: u32, effort: u32) -> u32 {
    ((u64::from(permille) * u64::from(effort) + u64::from(FULL_EFFORT >> 1))
        / u64::from(FULL_EFFORT)) as u32
}

/// Caller must hold `ctx.state_lock`.
fn clpc_reported_busy_locked(ctx: &ClpcCtx, state: &ClpcState) -> (u32, bool) {
    if state.effort_table_len >= 2
        && !ctx.demand_effort.load(Ordering::Relaxed)
        && ctx.boost_busy.load(Ordering::Relaxed)
    {
        return (1000, false);
    }
    let target = clpc_effort_target_locked(ctx, state);
    if state.effort_table_len >= 2
        && !ctx.demand_effort.load(Ordering::Relaxed)
        && target < FULL_EFFORT
    {
        return (state.work_norm, true);
    }
    (state.busy_permille, false)
}

/// Caller must hold `ctx.state_lock`.
fn clpc_push_busy_locked(ctx: &ClpcCtx, reported: u32, scaled: bool) {
    ctx.clpc_busy_scaled.store(scaled, Ordering::Relaxed);
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    {
        ctx.kunit_last_clpc_busy.store(reported, Ordering::Relaxed);
        ctx.kunit_clpc_busy_valid.store(true, Ordering::Relaxed);
    }
    if !ctx.gpu.is_null() {
        clpc_ffi::set_busy(ctx.gpu, reported);
    }
}

/// Caller must hold `ctx.state_lock`.
fn clpc_clear_busy_locked(ctx: &ClpcCtx) {
    ctx.clpc_busy_scaled.store(false, Ordering::Relaxed);
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    {
        ctx.kunit_clpc_busy_valid.store(false, Ordering::Relaxed);
        ctx.kunit_clear_busy_calls.fetch_add(1, Ordering::Relaxed);
    }
    if !ctx.gpu.is_null() {
        clpc_ffi::clear_busy(ctx.gpu);
    }
}

fn clpc_gpu_set_inactive(ctx: &ClpcCtx) {
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    ctx.kunit_inactive_calls.fetch_add(1, Ordering::Relaxed);
    if !ctx.gpu.is_null() {
        clpc_ffi::set_active(ctx.gpu, false);
    }
}

/// Caller must hold `ctx.state_lock`.
fn clpc_restore_unscaled_busy_locked(ctx: &ClpcCtx, state: &ClpcState) {
    if ctx.clpc_busy_scaled.load(Ordering::Relaxed) && state.busy_valid {
        let reported = if state.effort_table_len >= 2
            && !ctx.demand_effort.load(Ordering::Relaxed)
            && ctx.boost_busy.load(Ordering::Relaxed)
        {
            1000
        } else {
            state.busy_permille
        };
        clpc_push_busy_locked(ctx, reported, false);
    }
}

#[inline]
fn clpc_need_effort_update(ctx: &ClpcCtx, has_demand_val: bool, effort: u32) -> bool {
    if ctx.effort_held.load(Ordering::Relaxed) == 0 {
        return true;
    }
    let cur = ctx.effort_value.load(Ordering::Relaxed);
    if ctx.demand_effort.load(Ordering::Relaxed) {
        return has_demand_val && cur != effort;
    }
    if cur == 0 {
        return true;
    }
    if (cur != FULL_EFFORT || ctx.clpc_busy_scaled.load(Ordering::Relaxed))
        && (ctx.force_full.load(Ordering::Relaxed) || clpc_is_perf_profile(ctx))
    {
        return true;
    }
    false
}

/// Caller must hold `ctx.state_lock`.
fn clpc_effort_try_clear_locked(ctx: &ClpcCtx) -> bool {
    if ctx.dying.load(Ordering::Relaxed) != 0 || ctx.effort_held.load(Ordering::Relaxed) == 0 {
        return false;
    }
    // SAFETY: Caller holds `ctx.state_lock`.
    let state = unsafe { &*ctx.state.get() };
    if ctx.gpu_busy.load(Ordering::Relaxed)
        || ctx.poke_seq.load(Ordering::Relaxed) != state.drain_seq
    {
        return false;
    }
    if !state.split_effort || !clpc_effort_light_locked(ctx, state) {
        return false;
    }
    ctx.effort_held.store(0, Ordering::Relaxed);
    ctx.effort_value.store(0, Ordering::Relaxed);
    clpc_write_effort(ctx.effort_ptr.load(Ordering::Relaxed), 0);
    m5_sync_below_full(ctx);
    true
}

unsafe extern "C" fn clpc_effort_timer_fn(
    timer: *mut bindings::hrtimer,
) -> bindings::hrtimer_restart {
    // SAFETY: `timer` is the embedded `effort_timer` field of a live pinned `ClpcCtx`;
    // `clpc_put` synchronously cancels `effort_timer` before freeing `ClpcCtx`.
    let ctx = unsafe {
        &*kernel::container_of!(timer.cast::<Opaque<bindings::hrtimer>>(), ClpcCtx, effort_timer)
    };
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    clpc_effort_try_clear_locked(ctx);
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    bindings::hrtimer_restart::HRTIMER_NORESTART
}

#[inline]
fn clpc_lift_ns_locked(state: &ClpcState) -> u64 {
    if state.base_bounded && state.effort_idx == 0 {
        AURORA_CLPC_LIFT_OPP01_NS
    } else {
        AURORA_CLPC_LIFT_SUBFULL_NS
    }
}

/// Caller must hold `ctx.state_lock`.
/// Returns `true` when an in-flight sub-full run exceeded its lift deadline and
/// lifted both GPU effort and the CLPC memory floor out of DCS 0.
fn clpc_sync_lift_locked(ctx: &ClpcCtx, state: &mut ClpcState) -> bool {
    if ctx.dying.load(Ordering::Relaxed) != 0
        || !ctx.gpu_busy.load(Ordering::Relaxed)
        || ctx.active.load(Ordering::Relaxed) == 0
        || ctx.demand_effort.load(Ordering::Relaxed)
        || ctx.effort_ptr.load(Ordering::Relaxed).is_null()
        || state.effort_table_len < 2
        || clpc_effort_target_locked(ctx, state) >= FULL_EFFORT
    {
        // SAFETY: `lift_timer` is initialized; non-blocking cancel under spinlock.
        unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer()) };
        return false;
    }
    let now_ns = clpc_ktime_get_ns();
    if state.busy_start_ns == 0 || now_ns < state.busy_start_ns {
        state.busy_start_ns = now_ns;
    }
    let lift_ns = clpc_lift_ns_locked(state);
    let elapsed_ns = now_ns - state.busy_start_ns;
    if elapsed_ns >= lift_ns {
        state.effort_idx = state.effort_table_len - 1;
        state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
        state.force_full_hold = false;
        state.window_effort = FULL_EFFORT;
        state.busy_permille = 1000;
        state.busy_exec_permille = 1000;
        state.busy_valid = true;
        // SAFETY: `lift_timer` is initialized; non-blocking cancel under spinlock.
        unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer()) };
        return true;
    }
    let rem_ns = lift_ns - elapsed_ns;
    // SAFETY: `lift_timer` was initialized in `clpc_ctx_alloc_init`.
    unsafe {
        bindings::hrtimer_start_range_ns(
            ctx.raw_lift_timer(),
            rem_ns as i64,
            0,
            bindings::hrtimer_mode_HRTIMER_MODE_REL_SOFT,
        );
    }
    false
}

/// Caller must hold `ctx.state_lock`.
fn clpc_lift_try_locked(ctx: &ClpcCtx) -> bool {
    if ctx.dying.load(Ordering::Relaxed) != 0
        || !ctx.gpu_busy.load(Ordering::Relaxed)
        || ctx.active.load(Ordering::Relaxed) == 0
        || ctx.demand_effort.load(Ordering::Relaxed)
    {
        return false;
    }
    let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
    if effort_ptr.is_null() {
        return false;
    }
    // SAFETY: Caller holds `ctx.state_lock`.
    let state = unsafe { &mut *ctx.state.get() };
    if state.effort_table_len < 2
        || clpc_effort_target_locked(ctx, state) >= FULL_EFFORT
        || state.busy_start_ns == 0
    {
        return false;
    }
    let now_ns = clpc_ktime_get_ns();
    let lift_ns = clpc_lift_ns_locked(state);
    if now_ns < state.busy_start_ns || now_ns - state.busy_start_ns < lift_ns {
        return false;
    }
    state.effort_idx = state.effort_table_len - 1;
    state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
    state.force_full_hold = false;
    state.window_effort = FULL_EFFORT;
    state.busy_permille = 1000;
    state.busy_exec_permille = 1000;
    state.busy_valid = true;
    if ctx.effort_held.load(Ordering::Relaxed) == 0
        || ctx.effort_value.load(Ordering::Relaxed) != FULL_EFFORT
    {
        ctx.effort_held.store(1, Ordering::Relaxed);
        ctx.effort_value.store(FULL_EFFORT, Ordering::Relaxed);
        clpc_write_effort(effort_ptr, FULL_EFFORT);
    }
    // Lift the CLPC memory floor out of DCS 0 alongside GPU effort so a
    // bandwidth-bound spike frame is not memory-starved until window close.
    clpc_push_busy_locked(ctx, 1000, false);
    true
}

unsafe extern "C" fn clpc_lift_timer_fn(
    timer: *mut bindings::hrtimer,
) -> bindings::hrtimer_restart {
    // SAFETY: `timer` is the embedded `lift_timer` field of a live pinned `ClpcCtx`;
    // `clpc_put` synchronously cancels `lift_timer` before freeing `ClpcCtx`.
    let ctx = unsafe {
        &*kernel::container_of!(timer.cast::<Opaque<bindings::hrtimer>>(), ClpcCtx, lift_timer)
    };
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    clpc_lift_try_locked(ctx);
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    bindings::hrtimer_restart::HRTIMER_NORESTART
}

/// Caller must hold `ctx.state_lock`.
fn clpc_step_continuous_locked(
    state: &mut ClpcState,
    clamped_exec: u32,
    max_run_us: u32,
    forced_now: bool,
) {
    let n = state.effort_table_len;
    let top_idx = n - 1;
    let cur_idx = state.effort_idx.min(top_idx);
    let mut eff_win = if forced_now {
        FULL_EFFORT
    } else {
        state.window_effort
    };
    if eff_win == 0 || eff_win > FULL_EFFORT {
        eff_win = FULL_EFFORT;
    }

    let work_norm = clpc_scale_busy(clamped_exec, eff_win);
    state.work_norm = work_norm;

    if work_norm < AURORA_CLPC_EFFORT_LIGHT_ENTER {
        state.effort_light = true;
    } else if work_norm >= AURORA_CLPC_EFFORT_LIGHT_EXIT {
        state.effort_light = false;
    }

    if forced_now {
        state.effort_idx = top_idx;
        if state.down_hold < AURORA_CLPC_DOWN_HOLD_WINDOWS {
            state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
        }
        state.window_effort = FULL_EFFORT;
        return;
    }

    let min_idx = if state.base_bounded {
        let eff0 = u64::from(state.effort_table[0]);
        let pred_duty_0 = (u64::from(clamped_exec) * u64::from(eff_win)).div_ceil(eff0);
        let pred_run_0 = (u64::from(max_run_us) * u64::from(eff_win)).div_ceil(eff0);
        let opp01_ok = if cur_idx == 0 {
            pred_duty_0 < AURORA_CLPC_OPP01_STAY_DUTY_PERMILLE
                && pred_run_0 < AURORA_CLPC_OPP01_STAY_RUN_US
        } else {
            pred_duty_0 < AURORA_CLPC_OPP01_ENTER_DUTY_PERMILLE
                && pred_run_0 < AURORA_CLPC_OPP01_ENTER_RUN_US
        };
        usize::from(!opp01_ok)
    } else {
        0
    };

    let req = if clamped_exec >= AURORA_CLPC_SAT_PERMILLE || max_run_us >= AURORA_CLPC_FRAME_FULL_US
    {
        u64::from(FULL_EFFORT)
    } else {
        let req_util = (u64::from(clamped_exec) * u64::from(eff_win) * AURORA_CLPC_HEADROOM_NUM)
            .div_ceil(AURORA_CLPC_HEADROOM_DEN * 1000);
        let req_frame =
            (u64::from(max_run_us) * u64::from(eff_win)).div_ceil(AURORA_CLPC_FRAME_BUDGET_US);
        req_util.max(req_frame).min(u64::from(FULL_EFFORT))
    };

    let mut up_idx = top_idx;
    for i in min_idx..n {
        if u64::from(state.effort_table[i]) >= req {
            up_idx = i;
            break;
        }
    }

    let mut next_idx = cur_idx;
    if up_idx > cur_idx {
        next_idx = up_idx;
        state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
        state.force_full_hold = false;
    } else if up_idx == cur_idx {
        if !state.force_full_hold {
            state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
        }
    } else {
        let mut down_idx = cur_idx;
        for i in min_idx..cur_idx {
            if req * 100 <= u64::from(state.effort_table[i]) * (100 - AURORA_CLPC_DOWN_DEADBAND_PCT)
            {
                down_idx = i;
                break;
            }
        }
        if down_idx < cur_idx {
            if state.force_full_hold && state.down_hold > 0 {
                state.down_hold -= 1;
                if state.down_hold == 0 {
                    state.force_full_hold = false;
                }
            } else if work_norm < AURORA_CLPC_EFFORT_LIGHT_ENTER {
                next_idx = if state.base_bounded && cur_idx > 1 {
                    down_idx.max(1)
                } else {
                    down_idx
                };
                state.down_hold = 0;
            } else if state.down_hold > 0 {
                state.down_hold -= 1;
            } else {
                next_idx = (cur_idx + down_idx) / 2;
            }
        } else if !state.force_full_hold {
            state.down_hold = AURORA_CLPC_DOWN_HOLD_WINDOWS;
        }
    }

    state.effort_idx = next_idx;
    state.window_effort = state.effort_table[next_idx];
}

unsafe extern "C" fn clpc_wake_fn(work: *mut bindings::work_struct) {
    // SAFETY: `work` is the embedded `wake_work` field of a live pinned `ClpcCtx`;
    // `clpc_put` disables and drains `wake_work` before freeing `ClpcCtx`.
    let ctx = unsafe { &*kernel::container_of!(Opaque::cast_from(work), ClpcCtx, wake_work) };

    // SAFETY: `ctx.lock` is initialized and paired with `mutex_unlock`.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 && ctx.active.load(Ordering::Relaxed) != 0 {
        if ctx.pmgr_tracked
            && !ctx.pmgr_busy.load(Ordering::Relaxed)
            && pmgr_ffi::busy_get() == 0
        {
            ctx.pmgr_busy.store(true, Ordering::Release);
        }
        if !ctx.gpu.is_null() {
            clpc_ffi::set_active(ctx.gpu, true);
        }
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

pub(crate) fn clpc_quiesce(ctx: *mut ClpcCtx) {
    if ctx.is_null() {
        return;
    }
    // SAFETY: `ctx` is a live `ClpcCtx` held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx };

    // SAFETY: Both work items are initialized and `ctx` stays alive across sync cancel.
    unsafe {
        bindings::cancel_delayed_work_sync(ctx.idle_work.get());
        bindings::cancel_work_sync(ctx.wake_work.get());
        bindings::mutex_lock(ctx.lock.get());
    }
    // SAFETY: Lock order is `ctx.lock` -> `ctx.state_lock`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    ctx.active.store(0, Ordering::Relaxed);
    ctx.effort_held.store(0, Ordering::Relaxed);
    ctx.effort_value.store(0, Ordering::Relaxed);
    ctx.gpu_busy.store(false, Ordering::Relaxed);
    ctx.force_full.store(false, Ordering::Relaxed);
    ctx.boost_busy.store(false, Ordering::Relaxed);
    // SAFETY: `ctx.state_lock` is held.
    {
        let state = unsafe { &mut *ctx.state.get() };
        state.busy_start_ns = 0;
        state.busy_valid = false;
        clpc_reset_continuous_locked(state);
        state.busy_permille = 0;
        state.busy_exec_permille = 0;
        state.demand_target = 0;
    }
    clpc_write_effort(ctx.effort_ptr.load(Ordering::Relaxed), 0);
    m5_sync_below_full(ctx);
    clpc_clear_busy_locked(ctx);
    let put_pmgr = ctx.pmgr_busy.load(Ordering::Relaxed);
    ctx.pmgr_busy.store(false, Ordering::Relaxed);
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    // SAFETY: Both timers are initialized; called outside `state_lock` so callbacks can finish.
    unsafe {
        bindings::hrtimer_cancel(ctx.raw_effort_timer());
        bindings::hrtimer_cancel(ctx.raw_lift_timer());
    }
    clpc_gpu_set_inactive(ctx);
    if put_pmgr {
        pmgr_ffi::busy_put();
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

unsafe extern "C" fn clpc_idle_fn(work: *mut bindings::work_struct) {
    // SAFETY: `work` is `idle_work.work` embedded in a live pinned `ClpcCtx`;
    // `clpc_put` disables and drains `idle_work` before freeing `ClpcCtx`.
    let dwork = unsafe { kernel::container_of!(work, bindings::delayed_work, work) };
    // SAFETY: `dwork` is the embedded `idle_work` field of `ClpcCtx`.
    let ctx = unsafe { &*kernel::container_of!(Opaque::cast_from(dwork), ClpcCtx, idle_work) };

    let idle_jiffies = msecs_to_jiffies(AURORA_CLPC_IDLE_MS);
    let seq = ctx.poke_seq.load(Ordering::Relaxed);

    // Sample the sequence before testing the idle interval.
    fence(Ordering::Acquire);
    let last = ctx.last_poke_jiffies.load(Ordering::Relaxed);
    let elapsed = jiffies_now().wrapping_sub(last);

    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }

    if elapsed < idle_jiffies {
        mod_delayed_work_dfl(ctx.idle_work.get(), (idle_jiffies - elapsed).max(1));
        return;
    }

    // SAFETY: `ctx.lock` is initialized and paired with `mutex_unlock`.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        // SAFETY: Paired with `mutex_lock` above.
        unsafe { bindings::mutex_unlock(ctx.lock.get()) };
        return;
    }
    // SAFETY: `ctx.lock` serializes `in_flight` registration and reads.
    let in_flight = unsafe {
        let slot = &*ctx.in_flight.get();
        slot.cb.map(|cb| (cb, slot.arg))
    };
    if let Some((cb, arg)) = in_flight {
        // SAFETY: Callback and `arg` stay live until cleared under `ctx.lock`.
        if unsafe { cb(arg) } {
            // SAFETY: Paired with `mutex_lock` above.
            unsafe { bindings::mutex_unlock(ctx.lock.get()) };
            mod_delayed_work_dfl(ctx.idle_work.get(), idle_jiffies);
            return;
        }
    }
    // SAFETY: Lock order is `ctx.lock` -> `ctx.state_lock`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        // SAFETY: Paired with `spin_lock_irqsave` and `mutex_lock` above.
        unsafe {
            bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags);
            bindings::mutex_unlock(ctx.lock.get());
        }
        return;
    }
    ctx.active.store(0, Ordering::Relaxed);
    // Pairs with `clpc_poke_effort`'s and `clpc_repoke_effort`'s barrier before reading `active`.
    fence(Ordering::SeqCst);
    if ctx.poke_seq.load(Ordering::Relaxed) != seq
        || ctx.last_poke_jiffies.load(Ordering::Relaxed) != last
    {
        ctx.active.store(1, Ordering::Relaxed);
        if ctx.gpu_busy.load(Ordering::Relaxed) {
            let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
            // SAFETY: `ctx.state_lock` is held.
            let state = unsafe { &mut *ctx.state.get() };
            if state.busy_start_ns == 0 {
                state.busy_start_ns = clpc_ktime_get_ns();
            }
            let lifted =
                !ctx.demand_effort.load(Ordering::Relaxed) && clpc_sync_lift_locked(ctx, state);
            let eff = clpc_effort_target_locked(ctx, state);
            if !ctx.demand_effort.load(Ordering::Relaxed) && eff > state.window_effort {
                state.window_effort = eff;
            }
            if !effort_ptr.is_null()
                && (ctx.effort_held.load(Ordering::Relaxed) == 0
                    || ctx.effort_value.load(Ordering::Relaxed) != eff)
            {
                ctx.effort_held.store(1, Ordering::Relaxed);
                ctx.effort_value.store(eff, Ordering::Relaxed);
                clpc_write_effort(effort_ptr, eff);
            }
            if lifted {
                clpc_push_busy_locked(ctx, 1000, false);
            } else if !ctx.demand_effort.load(Ordering::Relaxed) && eff == FULL_EFFORT {
                clpc_restore_unscaled_busy_locked(ctx, state);
            }
        }
        m5_sync_below_full(ctx);
        // SAFETY: Paired with `spin_lock_irqsave` and `mutex_lock` above.
        unsafe {
            bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags);
            bindings::mutex_unlock(ctx.lock.get());
        }
        if !ctx.gpu.is_null() || ctx.pmgr_tracked {
            queue_work_dfl(ctx.wake_work.get());
        }
        mod_delayed_work_dfl(ctx.idle_work.get(), idle_jiffies);
        return;
    }

    ctx.effort_held.store(0, Ordering::Relaxed);
    ctx.effort_value.store(0, Ordering::Relaxed);
    ctx.gpu_busy.store(false, Ordering::Relaxed);
    ctx.force_full.store(false, Ordering::Relaxed);
    ctx.boost_busy.store(false, Ordering::Relaxed);
    // SAFETY: `ctx.state_lock` is held.
    let state = unsafe { &mut *ctx.state.get() };
    state.busy_start_ns = 0;
    clpc_reset_continuous_locked(state);
    state.demand_target = 0;
    // SAFETY: Both timers are initialized; non-blocking cancel under spinlock.
    unsafe {
        bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer());
        bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer());
    }
    clpc_write_effort(ctx.effort_ptr.load(Ordering::Relaxed), 0);
    m5_sync_below_full(ctx);
    // Leave `busy_valid`, `busy_permille`, `busy_exec_permille`,
    // `clpc_busy_scaled`, and the CLPC busy share alone here:
    // `power::ClpcBusyShare` owns busy-share transitions across 50-100 ms gaps
    // and resets via `clpc_idle_reset()` at `CLPC_BUSY_IDLE_RESET_NS` (100 ms).
    // If a burst wakes at 50-99 ms after a scaled sub-full window,
    // `clpc_poke_effort_transition()` sees `target == FULL_EFFORT` and restores
    // `busy_permille` via `clpc_restore_unscaled_busy_locked()`.
    let put_pmgr = ctx.pmgr_busy.load(Ordering::Relaxed);
    ctx.pmgr_busy.store(false, Ordering::Relaxed);
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    clpc_gpu_set_inactive(ctx);
    if put_pmgr {
        pmgr_ffi::busy_put();
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

fn clpc_ctx_alloc_init(gpu: *mut AppleClpcGpu, pmgr_tracked: bool) -> Result<*mut ClpcCtx> {
    let boxed = KBox::pin_init(
        pin_init!(ClpcCtx {
            gpu,
            lock <- Opaque::ffi_init(|slot| {
                // SAFETY: `slot` is pinned inside `KBox` and key/name have static lifetime.
                unsafe {
                    bindings::__mutex_init(
                        slot,
                        c"aurora_clpc_lock".as_char_ptr(),
                        kernel::static_lock_class!().as_ptr(),
                    );
                }
            }),
            state_lock <- Opaque::ffi_init(|slot| {
                // SAFETY: `slot` is pinned inside `KBox` and key/name have static lifetime.
                unsafe {
                    bindings::__spin_lock_init(
                        slot,
                        c"aurora_clpc_state_lock".as_char_ptr(),
                        kernel::static_lock_class!().as_ptr(),
                    );
                }
            }),
            in_flight: UnsafeCell::new(ClpcInFlight {
                cb: None,
                arg: ptr::null_mut(),
            }),
            state: UnsafeCell::new(ClpcState {
                drain_seq: 0,
                busy_start_ns: 0,
                effort_table: [0; CLPC_EFFORT_TABLE_MAX],
                effort_table_len: 0,
                effort_idx: 0,
                base_bounded: false,
                window_effort: FULL_EFFORT,
                work_norm: 0,
                down_hold: 0,
                force_full_hold: false,
                busy_valid: false,
                effort_light: false,
                split_effort: false,
                busy_permille: 0,
                busy_exec_permille: 0,
                demand_target: 0,
            }),
            poke_seq: AtomicU64::new(0),
            wake_work <- Opaque::ffi_init(|slot| {
                // SAFETY: `slot` is pinned inside `KBox`; `clpc_wake_fn` matches `ClpcCtx::wake_work`.
                unsafe {
                    bindings::init_work_with_key(
                        slot,
                        Some(clpc_wake_fn),
                        false,
                        c"aurora_clpc_wake".as_char_ptr(),
                        kernel::static_lock_class!().as_ptr(),
                    );
                }
            }),
            idle_work <- Opaque::ffi_init(|slot: *mut bindings::delayed_work| {
                // SAFETY: `slot` is pinned inside `KBox`; `clpc_idle_fn` matches `ClpcCtx::idle_work`.
                unsafe {
                    bindings::init_work_with_key(
                        ptr::addr_of_mut!((*slot).work),
                        Some(clpc_idle_fn),
                        false,
                        c"aurora_clpc_idle".as_char_ptr(),
                        kernel::static_lock_class!().as_ptr(),
                    );
                    bindings::timer_init_key(
                        ptr::addr_of_mut!((*slot).timer),
                        Some(bindings::delayed_work_timer_fn),
                        bindings::TIMER_IRQSAFE,
                        c"aurora_clpc_idle_timer".as_char_ptr(),
                        kernel::static_lock_class!().as_ptr(),
                    );
                }
            }),
            effort_timer <- Opaque::ffi_init(|slot: *mut bindings::hrtimer| {
                // SAFETY: `slot` is pinned inside `KBox`; zero then setup `CLOCK_MONOTONIC`/`REL_SOFT`.
                unsafe {
                    ptr::write_bytes(slot, 0, 1);
                    bindings::hrtimer_setup(
                        slot,
                        Some(clpc_effort_timer_fn),
                        bindings::CLOCK_MONOTONIC as bindings::clockid_t,
                        bindings::hrtimer_mode_HRTIMER_MODE_REL_SOFT,
                    );
                }
            }),
            lift_timer <- Opaque::ffi_init(|slot: *mut bindings::hrtimer| {
                // SAFETY: `slot` is pinned inside `KBox`; zero then setup `CLOCK_MONOTONIC`/`REL_SOFT`.
                unsafe {
                    ptr::write_bytes(slot, 0, 1);
                    bindings::hrtimer_setup(
                        slot,
                        Some(clpc_lift_timer_fn),
                        bindings::CLOCK_MONOTONIC as bindings::clockid_t,
                        bindings::hrtimer_mode_HRTIMER_MODE_REL_SOFT,
                    );
                }
            }),
            active: AtomicI32::new(0),
            effort_held: AtomicI32::new(0),
            effort_value: AtomicU32::new(0),
            gpu_busy: AtomicBool::new(false),
            force_full: AtomicBool::new(false),
            boost_busy: AtomicBool::new(false),
            clpc_busy_scaled: AtomicBool::new(false),
            dying: AtomicI32::new(0),
            pmgr_tracked,
            pmgr_busy: AtomicBool::new(false),
            demand_effort: AtomicBool::new(false),
            effort_ptr: AtomicPtr::new(ptr::null_mut()),
            last_poke_jiffies: AtomicUsize::new(0),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_active_calls: AtomicI32::new(0),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_inactive_calls: AtomicI32::new(0),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_clear_busy_calls: AtomicI32::new(0),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_clpc_busy_valid: AtomicBool::new(false),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_last_clpc_busy: AtomicU32::new(0),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_has_profile_override: AtomicBool::new(false),
            #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
            kunit_profile_override: AtomicU32::new(0),
        }),
        GFP_KERNEL,
    )?;

    // SAFETY: Ownership transfers to `ClpcGuard` (or test guard), which keeps the allocation
    // pinned at this address until `clpc_put` cancels timers/works and drops the `KBox`.
    Ok(KBox::into_raw(unsafe { Pin::into_inner_unchecked(boxed) }))
}

fn clpc_get(dev: *mut bindings::device) -> Result<*mut ClpcCtx> {
    if dev.is_null() {
        return Ok(ptr::null_mut());
    }

    let (ret, mut gpu) = clpc_ffi::get(dev);
    if ret == -(bindings::EPROBE_DEFER as c_int) || ret == -(bindings::ENOMEM as c_int) {
        return Err(Error::from_errno(ret));
    }
    if ret != 0 {
        gpu = ptr::null_mut();
    }

    if gpu.is_null() && !pmgr_ffi::REACHABLE {
        return Ok(ptr::null_mut());
    }

    // Ensure the global waiter-boost spinlock is initialized before any `ClpcCtx` is published.
    let _ = m5_effort_lock_ptr();

    // Only track PMGR GPU busy directly on chips without a CLPC GPU input.
    let pmgr_tracked = !clpc_ffi::has_demand(gpu) && pmgr_ffi::REACHABLE;

    let ctx_ptr = match clpc_ctx_alloc_init(gpu, pmgr_tracked) {
        Ok(p) => p,
        Err(err) => {
            if !gpu.is_null() {
                clpc_ffi::put(gpu);
            }
            return Err(err);
        }
    };

    if pmgr_tracked {
        pmgr_ffi::tracking_start();
    }

    Ok(ctx_ptr)
}

fn clpc_put(ctx_ptr: *mut ClpcCtx) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` was returned by `clpc_get` and is owned exclusively by the dropping guard.
    let ctx = unsafe { &*ctx_ptr };

    let m5_lock = m5_effort_lock_ptr();
    // SAFETY: Lock order is `M5_EFFORT_LOCK` -> `ctx.state_lock`.
    let flags = unsafe { bindings::spin_lock_irqsave(m5_lock) };
    // SAFETY: IRQs are disabled by `spin_lock_irqsave` above.
    unsafe { bindings::spin_lock(ctx.state_lock.get()) };
    ctx.dying.store(1, Ordering::Relaxed);
    ctx.active.store(0, Ordering::Relaxed);
    ctx.effort_held.store(0, Ordering::Relaxed);
    ctx.effort_value.store(0, Ordering::Relaxed);
    ctx.gpu_busy.store(false, Ordering::Relaxed);
    ctx.force_full.store(false, Ordering::Relaxed);
    ctx.boost_busy.store(false, Ordering::Relaxed);
    ctx.clpc_busy_scaled.store(false, Ordering::Relaxed);
    // SAFETY: `ctx.state_lock` is held.
    {
        let state = unsafe { &mut *ctx.state.get() };
        state.busy_start_ns = 0;
        state.busy_valid = false;
        clpc_reset_continuous_locked(state);
        state.busy_permille = 0;
        state.busy_exec_permille = 0;
        state.demand_target = 0;
    }
    if M5_EFFORT_CTX.load(Ordering::Relaxed) == ctx_ptr {
        M5_EFFORT_CTX.store(ptr::null_mut(), Ordering::Relaxed);
        M5_BELOW_FULL.store(0, Ordering::Relaxed);
    }
    // SAFETY: Paired with `spin_lock` and `spin_lock_irqsave` above.
    unsafe {
        bindings::spin_unlock(ctx.state_lock.get());
        bindings::spin_unlock_irqrestore(m5_lock, flags);
    }

    // Cancel timers before disabling work items; `dying == 1` blocks any re-arm.
    // SAFETY: Both timers were initialized in `clpc_ctx_alloc_init`.
    unsafe {
        bindings::hrtimer_cancel(ctx.raw_effort_timer());
        bindings::hrtimer_cancel(ctx.raw_lift_timer());
    }
    // Disable `idle_work` BEFORE `wake_work` because `idle_work` can re-queue `wake_work`.
    // SAFETY: Both work items were initialized in `clpc_ctx_alloc_init` and `ctx` stays alive until return.
    unsafe {
        bindings::disable_delayed_work_sync(ctx.idle_work.get());
        bindings::disable_work_sync(ctx.wake_work.get());
    }
    clpc_write_effort(ctx.effort_ptr.load(Ordering::Relaxed), 0);
    ctx.effort_ptr.store(ptr::null_mut(), Ordering::Relaxed);
    if !ctx.gpu.is_null() {
        clpc_ffi::set_active(ctx.gpu, false);
        clpc_ffi::clear_busy(ctx.gpu);
        clpc_ffi::put(ctx.gpu);
    }
    if ctx.pmgr_busy.load(Ordering::Relaxed) {
        pmgr_ffi::busy_put();
        ctx.pmgr_busy.store(false, Ordering::Relaxed);
    }
    if ctx.pmgr_tracked {
        pmgr_ffi::tracking_stop();
    }
    // SAFETY: All work items are disabled and no other reference to `ctx` exists.
    unsafe {
        bindings::mutex_destroy(ctx.lock.get());
        drop(KBox::from_raw(ctx_ptr));
    }
}

pub(crate) struct ClpcGuard(*mut ClpcCtx);

// SAFETY: `ClpcCtx` is `Send + Sync` and synchronized internally.
unsafe impl Send for ClpcGuard {}
// SAFETY: `ClpcCtx` is `Send + Sync` and synchronized internally.
unsafe impl Sync for ClpcGuard {}

impl ClpcGuard {
    pub(crate) fn get(dev: *mut bindings::device) -> Result<Self> {
        Ok(Self(clpc_get(dev)?))
    }

    #[inline]
    pub(crate) fn raw(&self) -> *mut ClpcCtx {
        self.0
    }

    #[inline]
    pub(crate) fn is_present(&self) -> bool {
        // SAFETY: `self.0` is null or a live `ClpcCtx` owned by `self`.
        !self.0.is_null() && unsafe { !(*self.0).gpu.is_null() }
    }
}

impl Drop for ClpcGuard {
    fn drop(&mut self) {
        if !self.0.is_null() {
            clpc_put(self.0);
            self.0 = ptr::null_mut();
        }
    }
}

#[inline]
pub(crate) fn clpc_power_cap_level(ctx: *const ClpcCtx) -> (u32, u32) {
    if ctx.is_null() {
        return (0, 0);
    }
    // SAFETY: `ctx` is held alive by the caller's `ClpcGuard`.
    let gpu = unsafe { (*ctx).gpu };
    if gpu.is_null() {
        return (0, 0);
    }
    clpc_ffi::power_cap_level(gpu)
}

pub(crate) fn clpc_set_in_flight_cb(
    ctx_ptr: *mut ClpcCtx,
    cb: Option<ClpcInFlightFn>,
    arg: *mut c_void,
) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    // SAFETY: `ctx.lock` serializes `in_flight` updates against `clpc_idle_fn`.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };
    // SAFETY: `ctx.lock` is held exclusively.
    unsafe {
        let slot = &mut *ctx.in_flight.get();
        slot.cb = cb;
        slot.arg = arg;
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

pub(crate) fn clpc_set_effort_table(ctx_ptr: *mut ClpcCtx, efforts: &[u32], base_bounded: bool) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    let mut valid_table = [0u32; CLPC_EFFORT_TABLE_MAX];
    let mut valid_count = 0usize;
    if (2..=CLPC_EFFORT_TABLE_MAX).contains(&efforts.len()) {
        let mut ok = true;
        let mut prev = 0u32;
        for (i, &val) in efforts.iter().enumerate() {
            if val == 0 || val <= prev || val > FULL_EFFORT {
                ok = false;
                break;
            }
            valid_table[i] = val;
            prev = val;
        }
        if ok && valid_table[efforts.len() - 1] == FULL_EFFORT {
            valid_count = efforts.len();
        }
    }

    // SAFETY: Lock order is `ctx.lock` -> `ctx.state_lock`.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    // SAFETY: `ctx.state_lock` is held.
    let state = unsafe { &mut *ctx.state.get() };
    if valid_count >= 2 {
        let old_target = clpc_effort_target_locked(ctx, state);
        let old_len = state.effort_table_len;
        let mut new_idx = valid_count - 1;
        state.effort_table[..valid_count].copy_from_slice(&valid_table[..valid_count]);
        state.effort_table_len = valid_count;
        state.base_bounded = base_bounded;
        if old_len >= 2 {
            for (i, &val) in state.effort_table[..valid_count].iter().enumerate() {
                if val >= old_target {
                    new_idx = i;
                    break;
                }
            }
            state.effort_idx = new_idx;
            if state.window_effort < state.effort_table[new_idx] {
                state.window_effort = state.effort_table[new_idx];
            }
        } else {
            state.effort_idx = valid_count - 1;
            state.window_effort = FULL_EFFORT;
            state.down_hold = 0;
            state.force_full_hold = false;
        }
    } else {
        state.effort_table_len = 0;
        state.effort_idx = 0;
        state.base_bounded = false;
        state.window_effort = FULL_EFFORT;
        state.down_hold = 0;
        state.force_full_hold = false;
    }
    if ctx.dying.load(Ordering::Relaxed) == 0 && !ctx.demand_effort.load(Ordering::Relaxed) {
        let lifted = clpc_sync_lift_locked(ctx, state);
        let target = clpc_effort_target_locked(ctx, state);
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        if !effort_ptr.is_null()
            && ctx.active.load(Ordering::Relaxed) != 0
            && (ctx.effort_held.load(Ordering::Relaxed) != 0
                || (lifted && ctx.gpu_busy.load(Ordering::Relaxed)))
            && (ctx.effort_held.load(Ordering::Relaxed) == 0
                || ctx.effort_value.load(Ordering::Relaxed) != target)
        {
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
        }
        if lifted {
            clpc_push_busy_locked(ctx, 1000, false);
        } else if target == FULL_EFFORT {
            clpc_restore_unscaled_busy_locked(ctx, state);
        } else if state.busy_valid && ctx.clpc_busy_scaled.load(Ordering::Relaxed) {
            let (reported, scaled) = clpc_reported_busy_locked(ctx, state);
            clpc_push_busy_locked(ctx, reported, scaled);
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` and `mutex_lock` above.
    unsafe {
        bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags);
        bindings::mutex_unlock(ctx.lock.get());
    }
}

/// Caller must hold `ctx.state_lock`.
/// Updates `force_full` and `boost_busy` atomically with continuous-controller
/// window and hold state. Returns `(force_changed, boost_changed, boost_rising)`.
fn clpc_apply_force_full_locked(
    ctx: &ClpcCtx,
    state: &mut ClpcState,
    force_full: bool,
    boost_busy: bool,
) -> (bool, bool, bool) {
    let old_force = ctx.force_full.load(Ordering::Relaxed);
    let old_boost = ctx.boost_busy.load(Ordering::Relaxed);
    let force_changed = old_force != force_full;
    let boost_changed = old_boost != boost_busy;
    let boost_rising = boost_busy && !old_boost;
    if force_changed || boost_changed {
        if old_force || force_full {
            state.window_effort = FULL_EFFORT;
        }
        ctx.force_full.store(force_full, Ordering::Relaxed);
        ctx.boost_busy.store(boost_busy, Ordering::Relaxed);
        if state.effort_table_len >= 2
            && !ctx.demand_effort.load(Ordering::Relaxed)
            && boost_rising
            && (state.effort_idx < state.effort_table_len - 1 || state.force_full_hold)
        {
            state.effort_idx = state.effort_table_len - 1;
            state.down_hold = AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS;
            state.force_full_hold = true;
        }
    }
    (force_changed, boost_changed, boost_rising)
}

pub(crate) fn clpc_set_force_full(ctx_ptr: *mut ClpcCtx, force_full: bool, boost_busy: bool) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0
        || (ctx.force_full.load(Ordering::Relaxed) == force_full
            && ctx.boost_busy.load(Ordering::Relaxed) == boost_busy)
    {
        return;
    }
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        let (force_changed, boost_changed, boost_rising) =
            clpc_apply_force_full_locked(ctx, state, force_full, boost_busy);
        if force_changed || boost_changed {
            if state.effort_table_len >= 2
                && !ctx.demand_effort.load(Ordering::Relaxed)
                && (force_changed || boost_rising)
            {
                let lifted = clpc_sync_lift_locked(ctx, state);
                let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
                if force_full {
                    // SAFETY: `effort_timer` is initialized; non-blocking cancel under spinlock.
                    unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer()) };
                    if !effort_ptr.is_null()
                        && ctx.active.load(Ordering::Relaxed) != 0
                        && (ctx.gpu_busy.load(Ordering::Relaxed)
                            || ctx.effort_held.load(Ordering::Relaxed) != 0)
                        && ctx.effort_value.load(Ordering::Relaxed) != FULL_EFFORT
                    {
                        ctx.effort_held.store(1, Ordering::Relaxed);
                        ctx.effort_value.store(FULL_EFFORT, Ordering::Relaxed);
                        clpc_write_effort(effort_ptr, FULL_EFFORT);
                    }
                } else if !effort_ptr.is_null()
                    && ctx.active.load(Ordering::Relaxed) != 0
                    && (ctx.effort_held.load(Ordering::Relaxed) != 0
                        || (lifted && ctx.gpu_busy.load(Ordering::Relaxed)))
                {
                    let target = clpc_effort_target_locked(ctx, state);
                    if ctx.effort_held.load(Ordering::Relaxed) == 0
                        || ctx.effort_value.load(Ordering::Relaxed) != target
                    {
                        ctx.effort_held.store(1, Ordering::Relaxed);
                        ctx.effort_value.store(target, Ordering::Relaxed);
                        clpc_write_effort(effort_ptr, target);
                    }
                }
            }
            if state.effort_table_len >= 2
                && !ctx.demand_effort.load(Ordering::Relaxed)
                && state.busy_valid
            {
                let (reported, scaled) = clpc_reported_busy_locked(ctx, state);
                clpc_push_busy_locked(ctx, reported, scaled);
            }
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
}

pub(crate) fn clpc_set_effort(
    ctx_ptr: *mut ClpcCtx,
    effort_ptr: *mut u8,
    demand_effort: bool,
    split_effort: bool,
) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };

    // SAFETY: `ctx.lock` serializes configuration updates.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };

    if demand_effort || effort_ptr.is_null() {
        let m5_lock = m5_effort_lock_ptr();
        // SAFETY: Lock order is `ctx.lock` -> `M5_EFFORT_LOCK` -> `ctx.state_lock`.
        let flags = unsafe { bindings::spin_lock_irqsave(m5_lock) };
        // SAFETY: IRQs are disabled by `spin_lock_irqsave` above.
        unsafe { bindings::spin_lock(ctx.state_lock.get()) };

        ctx.effort_ptr.store(effort_ptr, Ordering::Relaxed);
        ctx.demand_effort.store(demand_effort, Ordering::Relaxed);
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        state.split_effort = !effort_ptr.is_null() && split_effort;
        let dying = ctx.dying.load(Ordering::Relaxed) != 0;
        if !effort_ptr.is_null() && demand_effort && !dying {
            M5_EFFORT_CTX.store(ctx_ptr, Ordering::Relaxed);
        } else if M5_EFFORT_CTX.load(Ordering::Relaxed) == ctx_ptr {
            M5_EFFORT_CTX.store(ptr::null_mut(), Ordering::Relaxed);
            M5_BELOW_FULL.store(0, Ordering::Relaxed);
        }
        if effort_ptr.is_null() {
            ctx.effort_held.store(0, Ordering::Relaxed);
            ctx.effort_value.store(0, Ordering::Relaxed);
        } else if ctx.effort_held.load(Ordering::Relaxed) != 0 && !dying {
            let target = state.demand_target;
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
        }
        m5_sync_below_full(ctx);

        // SAFETY: Paired with `spin_lock` and `spin_lock_irqsave` above.
        unsafe {
            bindings::spin_unlock(ctx.state_lock.get());
            bindings::spin_unlock_irqrestore(m5_lock, flags);
        }
    } else {
        if ctx.demand_effort.load(Ordering::Relaxed)
            || M5_EFFORT_CTX.load(Ordering::Acquire) == ctx_ptr
        {
            let m5_lock = m5_effort_lock_ptr();
            // SAFETY: Lock order is `ctx.lock` -> `M5_EFFORT_LOCK` -> `ctx.state_lock`.
            let flags = unsafe { bindings::spin_lock_irqsave(m5_lock) };
            // SAFETY: IRQs are disabled by `spin_lock_irqsave` above.
            unsafe { bindings::spin_lock(ctx.state_lock.get()) };
            if M5_EFFORT_CTX.load(Ordering::Relaxed) == ctx_ptr {
                M5_EFFORT_CTX.store(ptr::null_mut(), Ordering::Relaxed);
                M5_BELOW_FULL.store(0, Ordering::Relaxed);
            }
            ctx.demand_effort.store(false, Ordering::Relaxed);
            // SAFETY: Paired with `spin_lock` and `spin_lock_irqsave` above.
            unsafe {
                bindings::spin_unlock(ctx.state_lock.get());
                bindings::spin_unlock_irqrestore(m5_lock, flags);
            }
        }
        // SAFETY: `ctx.state_lock` is held without `M5_EFFORT_LOCK` so CLPC FFI calls stay out
        // of the waiter-boost lock class.
        let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
        ctx.effort_ptr.store(effort_ptr, Ordering::Relaxed);
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        state.split_effort = split_effort;
        if ctx.dying.load(Ordering::Relaxed) == 0 {
            let lifted = clpc_sync_lift_locked(ctx, state);
            if ctx.effort_held.load(Ordering::Relaxed) != 0 || lifted {
                let target = clpc_effort_target_locked(ctx, state);
                ctx.effort_held.store(1, Ordering::Relaxed);
                ctx.effort_value.store(target, Ordering::Relaxed);
                clpc_write_effort(effort_ptr, target);
                if lifted {
                    clpc_push_busy_locked(ctx, 1000, false);
                } else if target == FULL_EFFORT {
                    clpc_restore_unscaled_busy_locked(ctx, state);
                }
            }
        }
        // SAFETY: Paired with `spin_lock_irqsave` above.
        unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    }

    if effort_ptr.is_null() || !split_effort {
        // SAFETY: `effort_timer` is initialized; called outside `state_lock`.
        unsafe { bindings::hrtimer_cancel(ctx.raw_effort_timer()) };
    }
    if effort_ptr.is_null() {
        // SAFETY: `lift_timer` is initialized; called outside `state_lock`.
        unsafe { bindings::hrtimer_cancel(ctx.raw_lift_timer()) };
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

#[cold]
fn clpc_poke_effort_transition(
    ctx: &ClpcCtx,
    mut effort: u32,
    seen_waits: u64,
    force_override: Option<(bool, bool)>,
) -> bool {
    let mut need_wake = false;
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        let was_active = ctx.active.load(Ordering::Relaxed) != 0;
        let was_held = ctx.effort_held.load(Ordering::Relaxed) != 0;
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };

        let (force_changed, boost_changed) =
            if let Some((force_full, boost_busy)) = force_override {
                let (fc, bc, _) = clpc_apply_force_full_locked(ctx, state, force_full, boost_busy);
                (fc, bc)
            } else {
                (false, false)
            };
        if ctx.force_full.load(Ordering::Relaxed) || clpc_is_perf_profile(ctx) {
            state.window_effort = FULL_EFFORT;
        }
        if !ctx.gpu_busy.load(Ordering::Relaxed) {
            ctx.gpu_busy.store(true, Ordering::Relaxed);
            state.busy_start_ns = clpc_ktime_get_ns();
        }
        // SAFETY: `effort_timer` is initialized; non-blocking cancel under spinlock.
        unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer()) };
        if !was_active {
            ctx.active.store(1, Ordering::Relaxed);
            need_wake = true;
        }

        let (target, lifted) = if ctx.demand_effort.load(Ordering::Relaxed) {
            if effort < FULL_EFFORT && !effort_ptr.is_null() {
                M5_BELOW_FULL.store(1, Ordering::Relaxed);
                // Dekker pairing with `aurora_out_enable_signaling()`:
                // order `below_full = 1` before reading waiter counters.
                fence(Ordering::SeqCst);
                // SAFETY: Static atomics in `shim/fence.rs`.
                let (waiters, waits) = unsafe {
                    (
                        aurora_out_waiters.load(Ordering::Relaxed),
                        aurora_out_waits.load(Ordering::Relaxed) as u64,
                    )
                };
                if waiters > 0 || waits != seen_waits {
                    effort = FULL_EFFORT;
                }
            }
            state.demand_target = effort;
            (effort, false)
        } else {
            let lifted = clpc_sync_lift_locked(ctx, state);
            let target = clpc_effort_target_locked(ctx, state);
            if target > state.window_effort {
                state.window_effort = target;
            }
            (target, lifted)
        };
        if !was_active || !was_held || ctx.effort_value.load(Ordering::Relaxed) != target {
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
        }
        m5_sync_below_full(ctx);
        if !ctx.demand_effort.load(Ordering::Relaxed) {
            if lifted {
                clpc_push_busy_locked(ctx, 1000, false);
            } else if state.effort_table_len >= 2
                && state.busy_valid
                && (boost_changed || force_changed)
            {
                let (reported, scaled) = clpc_reported_busy_locked(ctx, state);
                clpc_push_busy_locked(ctx, reported, scaled);
            } else if target == FULL_EFFORT {
                clpc_restore_unscaled_busy_locked(ctx, state);
            }
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    if need_wake {
        if !ctx.gpu.is_null() {
            queue_work_dfl(ctx.wake_work.get());
        }
        mod_delayed_work_dfl(ctx.idle_work.get(), msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
    }
    need_wake
}

#[cold]
fn clpc_poke_pmgr_confirm(ctx: &ClpcCtx) {
    // SAFETY: `ctx.lock` is initialized and paired with `mutex_unlock`.
    unsafe { bindings::mutex_lock(ctx.lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0
        && ctx.active.load(Ordering::Relaxed) != 0
        && !ctx.pmgr_busy.load(Ordering::Relaxed)
        && pmgr_ffi::busy_get() == 0
    {
        ctx.pmgr_busy.store(true, Ordering::Release);
        mod_delayed_work_dfl(ctx.idle_work.get(), msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
    }
    // SAFETY: Paired with `mutex_lock` above.
    unsafe { bindings::mutex_unlock(ctx.lock.get()) };
}

#[inline]
fn clpc_poke_effort_inner(
    ctx_ptr: *mut ClpcCtx,
    effort: u32,
    seen_waits: u64,
    force_override: Option<(bool, bool)>,
) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    #[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
    ctx.kunit_active_calls.fetch_add(1, Ordering::Relaxed);
    ctx.poke_seq.fetch_add(1, Ordering::Relaxed);
    let now_jiffies = jiffies_now();
    if ctx.last_poke_jiffies.load(Ordering::Relaxed) != now_jiffies {
        ctx.last_poke_jiffies.store(now_jiffies, Ordering::Relaxed);
    }
    // Pair with the idle worker's and drain handler's barriers.
    fence(Ordering::SeqCst);

    let force_changed = force_override.is_some_and(|(force_full, boost_busy)| {
        ctx.force_full.load(Ordering::Relaxed) != force_full
            || ctx.boost_busy.load(Ordering::Relaxed) != boost_busy
    });
    let need_wake = if ctx.active.load(Ordering::Relaxed) == 0
        || force_changed
        || clpc_need_effort_update(ctx, true, effort)
        || !ctx.gpu_busy.load(Ordering::Relaxed)
    {
        clpc_poke_effort_transition(ctx, effort, seen_waits, force_override)
    } else {
        false
    };
    if !ctx.gpu.is_null() {
        clpc_ffi::poke(ctx.gpu, 1);
    }

    // On chips without a CLPC GPU input, confirm `apple-pmgr-misc` fabric,
    // DCS, and display rails synchronously before ringing the GPU doorbell
    // and retry on the next poke if a prior call raced suspend (-EAGAIN).
    // Checking `need_wake || !pmgr_busy.load(Acquire)` serializes behind any
    // in-progress idle/quiesce `clpc_clear_active()` under `ctx.lock`.
    if ctx.pmgr_tracked && (need_wake || !ctx.pmgr_busy.load(Ordering::Acquire)) {
        clpc_poke_pmgr_confirm(ctx);
    }
}

#[inline]
pub(crate) fn clpc_poke_effort(ctx_ptr: *mut ClpcCtx, effort: u32, seen_waits: u64) {
    clpc_poke_effort_inner(ctx_ptr, effort, seen_waits, None);
}

#[inline]
pub(crate) fn clpc_poke_effort_forced(
    ctx_ptr: *mut ClpcCtx,
    effort: u32,
    seen_waits: u64,
    force_full: bool,
    boost_busy: bool,
) {
    clpc_poke_effort_inner(ctx_ptr, effort, seen_waits, Some((force_full, boost_busy)));
}

#[cold]
fn clpc_repoke_effort_transition(ctx: &ClpcCtx) {
    let mut need_wake = false;
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        let was_active = ctx.active.load(Ordering::Relaxed) != 0;
        let was_held = ctx.effort_held.load(Ordering::Relaxed) != 0;
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };

        if ctx.force_full.load(Ordering::Relaxed) || clpc_is_perf_profile(ctx) {
            state.window_effort = FULL_EFFORT;
        }
        if !ctx.gpu_busy.load(Ordering::Relaxed) {
            ctx.gpu_busy.store(true, Ordering::Relaxed);
            state.busy_start_ns = clpc_ktime_get_ns();
        }
        // SAFETY: `effort_timer` is initialized; non-blocking cancel under spinlock.
        unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer()) };
        if !was_active {
            ctx.active.store(1, Ordering::Relaxed);
            if ctx.demand_effort.load(Ordering::Relaxed) {
                state.demand_target = FULL_EFFORT;
            }
            need_wake = true;
        }
        let lifted =
            !ctx.demand_effort.load(Ordering::Relaxed) && clpc_sync_lift_locked(ctx, state);
        let target = clpc_effort_target_locked(ctx, state);
        if !ctx.demand_effort.load(Ordering::Relaxed) && target > state.window_effort {
            state.window_effort = target;
        }
        if !was_active || !was_held || ctx.effort_value.load(Ordering::Relaxed) != target {
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(ctx.effort_ptr.load(Ordering::Relaxed), target);
        }
        m5_sync_below_full(ctx);
        if !ctx.demand_effort.load(Ordering::Relaxed) {
            if lifted {
                clpc_push_busy_locked(ctx, 1000, false);
            } else if target == FULL_EFFORT {
                clpc_restore_unscaled_busy_locked(ctx, state);
            }
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    if need_wake {
        if !ctx.gpu.is_null() || ctx.pmgr_tracked {
            queue_work_dfl(ctx.wake_work.get());
        }
        mod_delayed_work_dfl(ctx.idle_work.get(), msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
    }
}

#[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
fn clpc_is_ultra_light(ctx_ptr: *const ClpcCtx) -> bool {
    if ctx_ptr.is_null() {
        return false;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's test guard.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return false;
    }
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    // SAFETY: `ctx.state_lock` is held.
    let state = unsafe { &*ctx.state.get() };
    let is_ultra = !ctx.demand_effort.load(Ordering::Relaxed)
        && state.effort_table_len >= 2
        && state.base_bounded
        && state.busy_valid
        && state.effort_idx == 0
        && !ctx.force_full.load(Ordering::Relaxed)
        && !clpc_is_perf_profile(ctx);
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
    is_ultra
}

#[inline]
pub(crate) fn clpc_repoke_effort(ctx_ptr: *mut ClpcCtx) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    ctx.poke_seq.fetch_add(1, Ordering::Relaxed);
    let now_jiffies = jiffies_now();
    if ctx.last_poke_jiffies.load(Ordering::Relaxed) != now_jiffies {
        ctx.last_poke_jiffies.store(now_jiffies, Ordering::Relaxed);
    }
    // Pair with the idle worker's and drain handler's barriers.
    fence(Ordering::SeqCst);
    if ctx.active.load(Ordering::Relaxed) == 0
        || clpc_need_effort_update(ctx, false, 0)
        || !ctx.gpu_busy.load(Ordering::Relaxed)
    {
        clpc_repoke_effort_transition(ctx);
    }
}

#[inline]
pub(crate) fn clpc_poke_seq(ctx_ptr: *const ClpcCtx) -> u64 {
    if ctx_ptr.is_null() {
        return 0;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    let seq = ctx.poke_seq.load(Ordering::Relaxed);
    // Order the snapshot before the caller's in-flight slot check.
    fence(Ordering::SeqCst);
    seq
}

pub(crate) fn clpc_drained(ctx_ptr: *mut ClpcCtx, poke_seq: u64) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 && ctx.gpu_busy.load(Ordering::Relaxed) {
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        if ctx.force_full.load(Ordering::Relaxed) || clpc_is_perf_profile(ctx) {
            state.window_effort = FULL_EFFORT;
        }
        ctx.gpu_busy.store(false, Ordering::Relaxed);
        // Pair with poke()'s barrier after incrementing `poke_seq`.
        fence(Ordering::SeqCst);
        if ctx.poke_seq.load(Ordering::Relaxed) != poke_seq {
            ctx.gpu_busy.store(true, Ordering::Relaxed);
            if state.busy_start_ns == 0 {
                state.busy_start_ns = clpc_ktime_get_ns();
            }
            if !ctx.demand_effort.load(Ordering::Relaxed) && clpc_sync_lift_locked(ctx, state) {
                let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
                if !effort_ptr.is_null()
                    && ctx.active.load(Ordering::Relaxed) != 0
                    && (ctx.effort_held.load(Ordering::Relaxed) == 0
                        || ctx.effort_value.load(Ordering::Relaxed) != FULL_EFFORT)
                {
                    ctx.effort_held.store(1, Ordering::Relaxed);
                    ctx.effort_value.store(FULL_EFFORT, Ordering::Relaxed);
                    clpc_write_effort(effort_ptr, FULL_EFFORT);
                }
                clpc_push_busy_locked(ctx, 1000, false);
            }
            // SAFETY: Paired with `spin_lock_irqsave` above.
            unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
            return;
        }
        state.busy_start_ns = 0;
        // SAFETY: `lift_timer` is initialized; non-blocking cancel under spinlock.
        unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer()) };
        state.drain_seq = poke_seq;
        if !ctx.effort_ptr.load(Ordering::Relaxed).is_null()
            && state.split_effort
            && ctx.active.load(Ordering::Relaxed) != 0
            && ctx.effort_held.load(Ordering::Relaxed) != 0
            && ctx.effort_value.load(Ordering::Relaxed) != 0
            && clpc_effort_light_locked(ctx, state)
        {
            // SAFETY: `effort_timer` was initialized in `clpc_ctx_alloc_init`.
            unsafe {
                bindings::hrtimer_start_range_ns(
                    ctx.raw_effort_timer(),
                    AURORA_CLPC_EFFORT_IDLE_NS,
                    0,
                    bindings::hrtimer_mode_HRTIMER_MODE_REL_SOFT,
                );
            }
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
}

#[inline]
pub(crate) fn clpc_note_submissions(ctx_ptr: *mut ClpcCtx, count: u32) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.gpu.is_null() || count == 0 || ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    clpc_ffi::note_submissions(ctx.gpu, u64::from(count));
}

#[inline]
pub(crate) fn clpc_set_power_mw(ctx_ptr: *mut ClpcCtx, power_mw: u32) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.gpu.is_null() || ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    clpc_ffi::set_power_mw(ctx.gpu, power_mw);
}

pub(crate) fn clpc_set_busy_exec(
    ctx_ptr: *mut ClpcCtx,
    permille: u32,
    exec_permille: u32,
    max_run_us: u32,
) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    let clamped = permille.min(1000);
    let clamped_exec = exec_permille.min(1000);
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        state.busy_permille = clamped;
        state.busy_exec_permille = clamped_exec;
        state.busy_valid = true;
        if state.effort_table_len >= 2 && !ctx.demand_effort.load(Ordering::Relaxed) {
            let forced_now = ctx.force_full.load(Ordering::Relaxed) || clpc_is_perf_profile(ctx);
            clpc_step_continuous_locked(state, clamped_exec, max_run_us, forced_now);
        } else {
            if clamped < AURORA_CLPC_EFFORT_LIGHT_ENTER {
                state.effort_light = true;
            } else if clamped >= AURORA_CLPC_EFFORT_LIGHT_EXIT {
                state.effort_light = false;
            }
            state.work_norm = clamped_exec;
        }
        let lifted = clpc_sync_lift_locked(ctx, state);
        let target = clpc_effort_target_locked(ctx, state);
        let cur = ctx.effort_value.load(Ordering::Relaxed);
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        if !clpc_effort_light_locked(ctx, state) {
            // SAFETY: `effort_timer` is initialized; non-blocking cancel under spinlock.
            unsafe { bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer()) };
            if !effort_ptr.is_null()
                && ctx.active.load(Ordering::Relaxed) != 0
                && (ctx.gpu_busy.load(Ordering::Relaxed)
                    || ctx.effort_held.load(Ordering::Relaxed) != 0)
                && (ctx.effort_held.load(Ordering::Relaxed) == 0 || cur != target)
            {
                ctx.effort_held.store(1, Ordering::Relaxed);
                ctx.effort_value.store(target, Ordering::Relaxed);
                clpc_write_effort(effort_ptr, target);
                m5_sync_below_full(ctx);
            }
        } else if !effort_ptr.is_null()
            && ctx.active.load(Ordering::Relaxed) != 0
            && ctx.effort_held.load(Ordering::Relaxed) != 0
            && cur != target
        {
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
            m5_sync_below_full(ctx);
        }
        let (reported, scaled) = if lifted {
            (1000, false)
        } else {
            clpc_reported_busy_locked(ctx, state)
        };
        clpc_push_busy_locked(ctx, reported, scaled);
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
}

#[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
fn clpc_set_busy(ctx_ptr: *mut ClpcCtx, permille: u32) {
    clpc_set_busy_exec(ctx_ptr, permille, permille, 0);
}

pub(crate) fn clpc_idle_reset(ctx_ptr: *mut ClpcCtx) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        let cur = ctx.effort_value.load(Ordering::Relaxed);
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        clpc_reset_continuous_locked(state);
        state.busy_permille = 0;
        state.busy_exec_permille = 0;
        // SAFETY: Both timers are initialized; non-blocking cancel under spinlock.
        unsafe {
            bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer());
            bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer());
        }
        let target = clpc_effort_target_locked(ctx, state);
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        if !effort_ptr.is_null()
            && ctx.active.load(Ordering::Relaxed) != 0
            && (ctx.gpu_busy.load(Ordering::Relaxed)
                || ctx.effort_held.load(Ordering::Relaxed) != 0)
            && (ctx.effort_held.load(Ordering::Relaxed) == 0 || cur != target)
        {
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
            m5_sync_below_full(ctx);
        }
        if state.effort_table_len < 2
            || ctx.demand_effort.load(Ordering::Relaxed)
            || clpc_is_perf_profile(ctx)
        {
            state.busy_valid = false;
            clpc_clear_busy_locked(ctx);
        } else {
            state.busy_valid = true;
            let (reported, scaled) = clpc_reported_busy_locked(ctx, state);
            clpc_push_busy_locked(ctx, reported, scaled);
        }
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
}

pub(crate) fn clpc_clear_busy(ctx_ptr: *mut ClpcCtx) {
    if ctx_ptr.is_null() {
        return;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.dying.load(Ordering::Relaxed) != 0 {
        return;
    }
    // SAFETY: `ctx.state_lock` is initialized and paired with `spin_unlock_irqrestore`.
    let flags = unsafe { bindings::spin_lock_irqsave(ctx.state_lock.get()) };
    if ctx.dying.load(Ordering::Relaxed) == 0 {
        let cur = ctx.effort_value.load(Ordering::Relaxed);
        // SAFETY: `ctx.state_lock` is held.
        let state = unsafe { &mut *ctx.state.get() };
        state.busy_valid = false;
        clpc_reset_continuous_locked(state);
        state.busy_permille = 0;
        state.busy_exec_permille = 0;
        // SAFETY: Both timers are initialized; non-blocking cancel under spinlock.
        unsafe {
            bindings::hrtimer_try_to_cancel(ctx.raw_effort_timer());
            bindings::hrtimer_try_to_cancel(ctx.raw_lift_timer());
        }
        let target = clpc_effort_target_locked(ctx, state);
        let effort_ptr = ctx.effort_ptr.load(Ordering::Relaxed);
        if !effort_ptr.is_null()
            && ctx.active.load(Ordering::Relaxed) != 0
            && (ctx.gpu_busy.load(Ordering::Relaxed)
                || ctx.effort_held.load(Ordering::Relaxed) != 0)
            && (ctx.effort_held.load(Ordering::Relaxed) == 0 || cur != target)
        {
            ctx.effort_held.store(1, Ordering::Relaxed);
            ctx.effort_value.store(target, Ordering::Relaxed);
            clpc_write_effort(effort_ptr, target);
            m5_sync_below_full(ctx);
        }
        clpc_clear_busy_locked(ctx);
    }
    // SAFETY: Paired with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(ctx.state_lock.get(), flags) };
}

#[inline]
pub(crate) fn clpc_power_cap(ctx_ptr: *mut ClpcCtx) -> u32 {
    if ctx_ptr.is_null() {
        return 0;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.gpu.is_null() || ctx.dying.load(Ordering::Relaxed) != 0 {
        return 0;
    }
    clpc_ffi::power_cap(ctx.gpu)
}

#[inline]
pub(crate) fn clpc_profile(ctx_ptr: *const ClpcCtx) -> u32 {
    if ctx_ptr.is_null() {
        return AURORA_CLPC_PROFILE_BALANCED;
    }
    // SAFETY: `ctx_ptr` is held alive by the caller's `ClpcGuard`.
    let ctx = unsafe { &*ctx_ptr };
    if ctx.gpu.is_null() || ctx.dying.load(Ordering::Relaxed) != 0 {
        return AURORA_CLPC_PROFILE_BALANCED;
    }
    match clpc_ffi::profile(ctx.gpu) {
        bindings::platform_profile_option_PLATFORM_PROFILE_LOW_POWER => {
            AURORA_CLPC_PROFILE_LOW_POWER
        }
        bindings::platform_profile_option_PLATFORM_PROFILE_PERFORMANCE => {
            AURORA_CLPC_PROFILE_PERFORMANCE
        }
        _ => AURORA_CLPC_PROFILE_BALANCED,
    }
}

struct MacsmcHwmonGuard(*mut bindings::device);

impl MacsmcHwmonGuard {
    fn acquire() -> Option<Self> {
        // SAFETY: `platform_bus_type` and the name string have static lifetimes;
        // `bus_find_device` returns an owned device reference on success.
        let dev = unsafe {
            bindings::bus_find_device(
                ptr::addr_of!(bindings::platform_bus_type),
                ptr::null_mut(),
                c"macsmc-hwmon".as_char_ptr().cast(),
                Some(bindings::device_match_name),
            )
        };
        if dev.is_null() {
            return None;
        }
        // SAFETY: Owned device reference keeps `dev` and `dev->mutex` alive.
        unsafe { bindings::mutex_lock(ptr::addr_of_mut!((*dev).mutex)) };
        let guard = Self(dev);
        // SAFETY: `dev->mutex` serializes driver binding/unbinding.
        if unsafe { (*dev).driver.is_null() } {
            return None;
        }
        Some(guard)
    }
}

impl Drop for MacsmcHwmonGuard {
    fn drop(&mut self) {
        // SAFETY: `acquire` took the device reference and locked `dev->mutex` on this thread.
        unsafe {
            bindings::mutex_unlock(ptr::addr_of_mut!((*self.0).mutex));
            bindings::put_device(self.0);
        }
    }
}

#[cfg(CONFIG_THERMAL)]
unsafe extern "C" fn zone_passive_trip_cb(
    trip: *mut bindings::thermal_trip,
    data: *mut core::ffi::c_void,
) -> c_int {
    // SAFETY: `thermal_zone_for_each_trip` passes a valid `thermal_trip` and our `&mut c_int`.
    let (trip, temp) = unsafe { (&*trip, &mut *data.cast::<c_int>()) };
    if trip.type_ == bindings::thermal_trip_type_THERMAL_TRIP_PASSIVE
        && (*temp == bindings::THERMAL_TEMP_INVALID || trip.temperature < *temp)
    {
        *temp = trip.temperature;
    }
    0
}

#[cfg(CONFIG_THERMAL)]
fn zone_read(name: &CStr, passive_trip: bool) -> Option<i32> {
    let _hwmon = MacsmcHwmonGuard::acquire()?;
    // SAFETY: `name` is NUL-terminated; `_hwmon` pins the provider's zones during lookup and read.
    let zone = unsafe { bindings::thermal_zone_get_zone_by_name(name.as_char_ptr()) };
    if zone.is_null() || kernel::error::from_err_ptr(zone).is_err() {
        return None;
    }
    if !passive_trip {
        let mut temp: c_int = 0;
        // SAFETY: `zone` is valid and `_hwmon` keeps it registered; `temp` is a stack local.
        let ret = unsafe { bindings::thermal_zone_get_temp(zone, &mut temp) };
        (ret == 0).then_some(temp)
    } else {
        let mut passive: c_int = bindings::THERMAL_TEMP_INVALID;
        // SAFETY: `zone` is valid and `passive` is a valid `c_int` for `zone_passive_trip_cb`.
        unsafe {
            bindings::thermal_zone_for_each_trip(
                zone,
                Some(zone_passive_trip_cb),
                ptr::from_mut(&mut passive).cast(),
            );
        }
        (passive != bindings::THERMAL_TEMP_INVALID).then_some(passive)
    }
}

#[cfg(not(CONFIG_THERMAL))]
fn zone_read(_name: &CStr, _passive_trip: bool) -> Option<i32> {
    None
}

pub(crate) fn zone_temp(name: &CStr) -> Option<i32> {
    zone_read(name, false).filter(|temp| (0..=125_000).contains(temp))
}

pub(crate) fn zone_passive(name: &CStr) -> Option<i32> {
    zone_read(name, true).filter(|temp| (1..=125_000).contains(temp))
}

pub(crate) fn fans_request(dev: *mut bindings::device, permille: u32, min_step_rpm: u32) -> i32 {
    if dev.is_null() {
        let Some(hwmon) = MacsmcHwmonGuard::acquire() else {
            return if permille != 0 {
                -(bindings::ENODEV as i32)
            } else {
                0
            };
        };
        macsmc_ffi::fans_request(hwmon.0, permille, min_step_rpm)
    } else {
        macsmc_ffi::fans_request(dev, permille, min_step_rpm)
    }
}

pub(crate) fn fans_managed() -> bool {
    let Some(hwmon) = MacsmcHwmonGuard::acquire() else {
        return false;
    };
    macsmc_ffi::fans_managed(hwmon.0)
}

pub(crate) fn fans_set_target_offset(offset_mc: u32) {
    let Some(hwmon) = MacsmcHwmonGuard::acquire() else {
        return;
    };
    macsmc_ffi::fans_set_target_offset(hwmon.0, offset_mc);
}

#[cfg(CONFIG_CPU_FREQ)]
mod feed_qos_impl {
    use super::*;
    use core::ffi::c_void;
    use kernel::new_mutex;
    use kernel::sync::Mutex;

    const AURORA_FEED_MAX_POLICIES: usize = 8;

    #[pin_data]
    struct FeedQosState {
        policies: [*mut bindings::cpufreq_policy; AURORA_FEED_MAX_POLICIES],
        #[pin]
        reqs: Opaque<[bindings::freq_qos_request; AURORA_FEED_MAX_POLICIES]>,
        maxima: [u32; AURORA_FEED_MAX_POLICIES],
        applied: [u32; AURORA_FEED_MAX_POLICIES],
        rep_cpus: [c_int; AURORA_FEED_MAX_POLICIES],
        wanted: bool,
    }

    // SAFETY: Accessed exclusively while holding `FeedQosCtx::lock`.
    unsafe impl Send for FeedQosState {}

    /// # Safety
    /// `mask` must point to a live `bindings::cpumask_var_t` synchronized by `policy->rwsem`.
    #[inline]
    unsafe fn cpumask_var_ptr(mask: *const bindings::cpumask_var_t) -> *mut bindings::cpumask {
        #[cfg(CONFIG_CPUMASK_OFFSTACK)]
        {
            // SAFETY: Caller guarantees `mask` points to a live `cpumask_var_t` under `policy->rwsem`.
            unsafe { ptr::read(mask) }
        }
        #[cfg(not(CONFIG_CPUMASK_OFFSTACK))]
        {
            mask.cast::<bindings::cpumask>().cast_mut()
        }
    }

    fn feed_top_cpu_capacity() -> c_ulong {
        let mut top: c_ulong = 0;
        let nr = kernel::cpu::nr_cpu_ids();
        // SAFETY: `cpu_possible_mask` is a kernel global valid for the lifetime of the kernel.
        let mask = unsafe { bindings::cpu_possible_mask() };
        let mut cpu: c_int = -1;
        loop {
            // SAFETY: `mask` is a valid `cpumask` pointer.
            let next = unsafe { bindings::cpumask_next(cpu, mask) };
            if next >= nr {
                break;
            }
            // SAFETY: `next < nr_cpu_ids`.
            let cap = unsafe { bindings::arch_scale_cpu_capacity(next as c_int) };
            if cap > top {
                top = cap;
            }
            cpu = next as c_int;
        }
        top
    }

    /// # Safety
    /// `policy` must be null or a valid live `cpufreq_policy` with `policy->rwsem` held.
    unsafe fn feed_policy_rep_cpu(policy: *mut bindings::cpufreq_policy) -> c_int {
        if policy.is_null() {
            return -1;
        }
        // SAFETY: Caller holds `policy->rwsem` on a live `cpufreq_policy`.
        let related = unsafe { cpumask_var_ptr(ptr::addr_of!((*policy).related_cpus)) };
        // SAFETY: Non-null `cpumask` pointer is valid while `policy->rwsem` is held.
        let cpus = if !related.is_null() && unsafe { !bindings::cpumask_empty(related) } {
            related
        } else {
            // SAFETY: Caller holds `policy->rwsem` on a live `cpufreq_policy`.
            let active = unsafe { cpumask_var_ptr(ptr::addr_of!((*policy).cpus)) };
            // SAFETY: Non-null `cpumask` pointer is valid while `policy->rwsem` is held.
            if !active.is_null() && unsafe { !bindings::cpumask_empty(active) } {
                active
            } else {
                ptr::null_mut()
            }
        };

        let nr = kernel::cpu::nr_cpu_ids();
        let mut best_cpu: c_int = -1;
        let mut best_cap: c_ulong = 0;
        if !cpus.is_null() {
            let mut cpu: c_int = -1;
            loop {
                // SAFETY: `cpus` is a valid non-null `cpumask` pointer under `policy->rwsem`.
                let next = unsafe { bindings::cpumask_next(cpu, cpus) };
                if next >= nr {
                    break;
                }
                // SAFETY: `next < nr_cpu_ids`.
                let c = unsafe { bindings::arch_scale_cpu_capacity(next as c_int) };
                if best_cpu < 0 || c > best_cap {
                    best_cpu = next as c_int;
                    best_cap = c;
                }
                cpu = next as c_int;
            }
        } else {
            // SAFETY: Caller holds `policy->rwsem` on a live `cpufreq_policy`.
            let pcpu = unsafe { ptr::read(ptr::addr_of!((*policy).cpu)) };
            if pcpu < nr {
                best_cpu = pcpu as c_int;
            }
        }
        best_cpu
    }

    #[inline]
    fn feed_cpu_capacity(cpu: c_int) -> c_ulong {
        if cpu >= 0 && (cpu as u32) < kernel::cpu::nr_cpu_ids() {
            // SAFETY: `0 <= cpu < nr_cpu_ids`.
            unsafe { bindings::arch_scale_cpu_capacity(cpu) }
        } else {
            0
        }
    }

    // Floor high-capacity (P- and M-cluster) policies while skipping true
    // efficiency (E-cluster) policies. Across Apple Silicon DTs, normalized
    // E-cluster capacities span ~37% to ~56% of the top P-cluster (383/1024 on
    // T604x M4 Pro/Max up to 576/1024 on T6030 M3 Pro), whereas T6050 M5 Pro/Max
    // M-cores normalize to ~74% (754/1024, raw 794 at 4380 MHz vs P 1024 at
    // 4608 MHz) and run overflow renderer/submit threads. A 2/3 (66.7%) cutoff
    // keeps P- and M-clusters floored while leaving true E-clusters unfloored.
    #[inline]
    fn feed_policy_eligible(policy_cap: c_ulong, top_cap: c_ulong) -> bool {
        if top_cap == 0 || policy_cap == 0 {
            return true;
        }
        policy_cap.saturating_mul(3) >= top_cap.saturating_mul(2)
    }

    impl FeedQosState {
        fn new() -> impl PinInit<Self> {
            pin_init!(Self {
                policies: [ptr::null_mut(); AURORA_FEED_MAX_POLICIES],
                reqs <- Opaque::ffi_init(|slot| {
                    // SAFETY: `slot` is valid for writing a zeroed `freq_qos_request` array in place.
                    unsafe { ptr::write_bytes(slot, 0, 1) };
                }),
                maxima: [0; AURORA_FEED_MAX_POLICIES],
                applied: [bindings::FREQ_QOS_MIN_DEFAULT_VALUE; AURORA_FEED_MAX_POLICIES],
                rep_cpus: [-1; AURORA_FEED_MAX_POLICIES],
                wanted: false,
            })
        }

        #[inline]
        fn target_floor(
            maximum: u32,
            floor_pct: u32,
            enabled: bool,
            policy_cap: c_ulong,
            top_cap: c_ulong,
        ) -> u32 {
            if enabled && feed_policy_eligible(policy_cap, top_cap) {
                ((u64::from(maximum) * u64::from(floor_pct)) / 100) as u32
            } else {
                bindings::FREQ_QOS_MIN_DEFAULT_VALUE
            }
        }

        fn apply_caps(
            self: Pin<&mut Self>,
            floor_pct: u32,
            active: bool,
            caps: Option<&[c_ulong; AURORA_FEED_MAX_POLICIES]>,
            top_cap: c_ulong,
        ) -> bool {
            let this = self.project();
            let mut applied_any = false;
            for i in 0..AURORA_FEED_MAX_POLICIES {
                if this.policies[i].is_null() {
                    continue;
                }
                let policy_cap = match caps {
                    Some(c) => c[i],
                    None => feed_cpu_capacity(this.rep_cpus[i]),
                };
                let value =
                    Self::target_floor(this.maxima[i], floor_pct, active, policy_cap, top_cap);
                if this.applied[i] != value {
                    // SAFETY: Slot `i` is registered, pinned, and exclusively locked;
                    // the policy kobject reference keeps its constraints alive until removal.
                    let ret = unsafe {
                        bindings::freq_qos_update_request(
                            this.reqs
                                .get()
                                .cast::<bindings::freq_qos_request>()
                                .add(i),
                            value as i32,
                        )
                    };
                    if ret >= 0 {
                        this.applied[i] = value;
                    }
                }
                if this.applied[i] != bindings::FREQ_QOS_MIN_DEFAULT_VALUE {
                    applied_any = true;
                }
            }
            applied_any
        }

        fn apply(self: Pin<&mut Self>, floor_pct: u32, active: bool) -> bool {
            self.apply_caps(floor_pct, active, None, feed_top_cpu_capacity())
        }

        /// # Safety
        ///
        /// Caller keeps `policy` alive (with read or write lock held) and ensures
        /// subsequent policy removal passes through the registered notifier.
        unsafe fn add(self: Pin<&mut Self>, policy: *mut bindings::cpufreq_policy) {
            let this = self.project();
            let mut slot = None;
            for i in 0..AURORA_FEED_MAX_POLICIES {
                if this.policies[i] == policy {
                    return;
                }
                if slot.is_none() && this.policies[i].is_null() {
                    slot = Some(i);
                }
            }
            let Some(slot) = slot else {
                return;
            };
            // SAFETY: `policy` is initialized and live; slot `slot` is vacant and pinned.
            let ret = unsafe {
                bindings::freq_qos_add_request(
                    ptr::addr_of_mut!((*policy).constraints),
                    this.reqs
                        .get()
                        .cast::<bindings::freq_qos_request>()
                        .add(slot),
                    bindings::freq_qos_req_type_FREQ_QOS_MIN,
                    bindings::FREQ_QOS_MIN_DEFAULT_VALUE as i32,
                )
            };
            if ret < 0 {
                return;
            }
            // SAFETY: Take a kobject reference matched by `cpufreq_cpu_put` in `remove`.
            // Caller holds `policy->rwsem`, so reading policy cpumasks / cpu is synchronized.
            unsafe {
                bindings::kobject_get(ptr::addr_of_mut!((*policy).kobj));
                this.maxima[slot] = (*policy).cpuinfo.max_freq;
                this.rep_cpus[slot] = feed_policy_rep_cpu(policy);
            }
            this.policies[slot] = policy;
            this.applied[slot] = bindings::FREQ_QOS_MIN_DEFAULT_VALUE;
        }

        fn remove(self: Pin<&mut Self>, policy: *mut bindings::cpufreq_policy) {
            let this = self.project();
            for i in 0..AURORA_FEED_MAX_POLICIES {
                if this.policies[i] != policy {
                    continue;
                }
                // SAFETY: Slot `i` holds a registered pinned request and kobject reference.
                unsafe {
                    bindings::freq_qos_remove_request(
                        this.reqs
                            .get()
                            .cast::<bindings::freq_qos_request>()
                            .add(i),
                    );
                    bindings::cpufreq_cpu_put(policy);
                }
                this.policies[i] = ptr::null_mut();
                this.maxima[i] = 0;
                this.applied[i] = bindings::FREQ_QOS_MIN_DEFAULT_VALUE;
                this.rep_cpus[i] = -1;
                return;
            }
        }
    }

    #[pin_data]
    pub(crate) struct FeedQosCtx {
        #[pin]
        lock: Mutex<FeedQosState>,
        #[pin]
        nb: Opaque<bindings::notifier_block>,
        floor_pct: u32,
        registered: AtomicBool,
        stopping: AtomicI32,
    }

    // SAFETY: `FeedQosCtx` synchronizes mutable state via `lock` and atomics; `nb` is owned by
    // the cpufreq blocking notifier chain while registered.
    unsafe impl Send for FeedQosCtx {}
    // SAFETY: As above.
    unsafe impl Sync for FeedQosCtx {}

    unsafe extern "C" fn feed_policy_cb(
        nb: *mut bindings::notifier_block,
        event: c_ulong,
        data: *mut c_void,
    ) -> c_int {
        // SAFETY: `nb` is the embedded `FeedQosCtx::nb` field, kept pinned until unregistered.
        let q = unsafe { &*kernel::container_of!(Opaque::cast_from(nb), FeedQosCtx, nb) };
        let policy = data.cast::<bindings::cpufreq_policy>();

        let mut state = q.lock.lock();
        if event == bindings::CPUFREQ_REMOVE_POLICY as c_ulong {
            state.as_mut().remove(policy);
        } else if event == bindings::CPUFREQ_CREATE_POLICY as c_ulong
            && q.stopping.load(Ordering::Relaxed) == 0
        {
            // SAFETY: `CPUFREQ_CREATE_POLICY` passes an initialized policy under its write lock.
            unsafe { state.as_mut().add(policy) };
        } else {
            return bindings::NOTIFY_DONE as c_int;
        }
        let active = state.wanted && q.stopping.load(Ordering::Relaxed) == 0;
        let _ = state.as_mut().apply(q.floor_pct, active);
        bindings::NOTIFY_OK as c_int
    }

    pub(crate) fn feed_qos_alloc(floor_pct: u32) -> *mut FeedQosCtx {
        if floor_pct == 0 || floor_pct > 100 {
            return ptr::null_mut();
        }
        let Ok(q) = KBox::pin_init(
            pin_init!(FeedQosCtx {
                lock <- new_mutex!(FeedQosState::new(), "aurora_feed_qos"),
                nb: Opaque::new(bindings::notifier_block {
                    notifier_call: Some(feed_policy_cb),
                    next: ptr::null_mut(),
                    priority: 0,
                }),
                floor_pct,
                registered: AtomicBool::new(false),
                stopping: AtomicI32::new(0),
            }),
            GFP_KERNEL,
        ) else {
            return ptr::null_mut();
        };

        // SAFETY: `q` is pinned on the heap and remains alive until `feed_qos_destroy`
        // unregisters `nb` and frees `q`.
        let ret = unsafe {
            bindings::cpufreq_register_notifier(q.nb.get(), bindings::CPUFREQ_POLICY_NOTIFIER)
        };
        if ret < 0 {
            return ptr::null_mut();
        }
        q.registered.store(true, Ordering::Release);

        let cpus = kernel::cpu::nr_cpu_ids();
        for cpu in 0..cpus {
            // SAFETY: `cpu < nr_cpu_ids`; non-null return carries a policy reference.
            let policy = unsafe { bindings::cpufreq_cpu_get(cpu) };
            if policy.is_null() {
                continue;
            }
            // SAFETY: Policy reference keeps `policy` and `policy->rwsem` alive.
            unsafe { bindings::down_read(ptr::addr_of_mut!((*policy).rwsem)) };
            {
                let mut state = q.lock.lock();
                // SAFETY: Re-fetch policy under `rwsem` to verify it is still live and initialized.
                let current_pol = unsafe { bindings::cpufreq_cpu_get(cpu) };
                // SAFETY: `policy->rwsem` read lock excludes unfinished policy creation.
                if current_pol == policy && unsafe { !(*policy).max_freq_req.qos.is_null() } {
                    // SAFETY: Reference and `rwsem` keep `policy` alive.
                    unsafe { state.as_mut().add(policy) };
                }
                if !current_pol.is_null() {
                    // SAFETY: Balances the second `cpufreq_cpu_get` above.
                    unsafe { bindings::cpufreq_cpu_put(current_pol) };
                }
            }
            // SAFETY: Balances `down_read` and the first `cpufreq_cpu_get`.
            unsafe {
                bindings::up_read(ptr::addr_of_mut!((*policy).rwsem));
                bindings::cpufreq_cpu_put(policy);
            }
        }

        // SAFETY: Ownership transfers to the caller, who keeps `q` pinned until `feed_qos_destroy`.
        KBox::into_raw(unsafe { Pin::into_inner_unchecked(q) })
    }

    pub(crate) fn feed_qos_apply(ctx: *mut FeedQosCtx, enabled: bool) -> bool {
        if ctx.is_null() {
            return false;
        }
        // SAFETY: `ctx` is a live `FeedQosCtx` allocated by `feed_qos_alloc`.
        let q = unsafe { &*ctx };
        let mut state = q.lock.lock();
        *state.as_mut().project().wanted = enabled;
        let active = enabled && q.stopping.load(Ordering::Relaxed) == 0;
        state.as_mut().apply(q.floor_pct, active)
    }

    pub(crate) fn feed_qos_begin_stop(ctx: *mut FeedQosCtx) {
        if !ctx.is_null() {
            // SAFETY: `ctx` is a live `FeedQosCtx` allocated by `feed_qos_alloc`.
            unsafe { (*ctx).stopping.store(1, Ordering::Relaxed) };
        }
    }

    pub(crate) fn feed_qos_destroy(ctx: *mut FeedQosCtx) {
        if ctx.is_null() {
            return;
        }
        // SAFETY: `ctx` was returned by `feed_qos_alloc` and is exclusively owned for teardown.
        let q = unsafe { &*ctx };
        q.stopping.store(1, Ordering::Relaxed);
        if q.registered.swap(false, Ordering::AcqRel) {
            // SAFETY: `nb` was registered in `feed_qos_alloc` and remains pinned until return.
            unsafe {
                bindings::cpufreq_unregister_notifier(
                    q.nb.get(),
                    bindings::CPUFREQ_POLICY_NOTIFIER,
                );
            }
        }
        {
            let mut state = q.lock.lock();
            for i in 0..AURORA_FEED_MAX_POLICIES {
                let policy = state.policies[i];
                if !policy.is_null() {
                    state.as_mut().remove(policy);
                }
            }
        }
        // SAFETY: Notifier is unregistered and all QoS requests are removed; reclaim `KBox`.
        unsafe { drop(KBox::from_raw(ctx)) };
    }

    #[kernel::macros::kunit_tests(aurora_feed_qos)]
    mod feed_qos_tests {
        use super::*;

        #[test]
        fn aurora_feed_qos_eligibility_test() {
            // T6041 M4 Max / T6030 M3 Pro E-clusters stay below 2/3 cutoff.
            assert!(!feed_policy_eligible(383, 1024));
            assert!(!feed_policy_eligible(576, 1024));
            assert!(!feed_policy_eligible(682, 1024));
            assert!(feed_policy_eligible(683, 1024));
            assert!(feed_policy_eligible(1024, 1024));

            assert_eq!(
                FeedQosState::target_floor(2_592_000, 100, true, 383, 1024),
                bindings::FREQ_QOS_MIN_DEFAULT_VALUE
            );
            assert_eq!(
                FeedQosState::target_floor(4_512_000, 100, true, 1024, 1024),
                4_512_000
            );
            assert_eq!(
                FeedQosState::target_floor(4_512_000, 50, true, 1024, 1024),
                2_256_000
            );
            assert_eq!(
                FeedQosState::target_floor(4_512_000, 100, false, 1024, 1024),
                bindings::FREQ_QOS_MIN_DEFAULT_VALUE
            );

            // T6050 M-cores (~74% normalized, 754/1024; raw 794/1024) stay floored.
            assert!(feed_policy_eligible(754, 1024));
            assert!(feed_policy_eligible(794, 1024));
            assert_eq!(
                FeedQosState::target_floor(4_380_000, 100, true, 754, 1024),
                4_380_000
            );
            assert_eq!(
                FeedQosState::target_floor(4_380_000, 100, true, 794, 1024),
                4_380_000
            );

            // Symmetric SMP or uninitialized capacity allows all policies.
            assert!(feed_policy_eligible(1024, 1024));
            assert!(feed_policy_eligible(0, 0));
            assert_eq!(
                FeedQosState::target_floor(3_000_000, 100, true, 0, 0),
                3_000_000
            );
        }

        #[test]
        fn aurora_feed_qos_cluster_apply_test() -> Result {
            let maxima = [4_512_000u32, 2_592_000, 4_512_000];
            let asym_caps: [c_ulong; AURORA_FEED_MAX_POLICIES] = [1024, 383, 1024, 0, 0, 0, 0, 0];
            let sym_caps: [c_ulong; AURORA_FEED_MAX_POLICIES] = [1024, 1024, 1024, 0, 0, 0, 0, 0];

            let mut state = KBox::pin_init(FeedQosState::new(), GFP_KERNEL)?;
            let new_pol = || {
                KBox::pin_init(
                    Opaque::ffi_init(|slot: *mut bindings::cpufreq_policy| {
                        // SAFETY: `slot` is valid for writing a zeroed `cpufreq_policy` in place.
                        unsafe { ptr::write_bytes(slot, 0, 1) };
                    }),
                    GFP_KERNEL,
                )
            };
            let pols = [new_pol()?, new_pol()?, new_pol()?];

            for i in 0..3 {
                let pol = pols[i].get();
                // SAFETY: `pol` is a valid zeroed `cpufreq_policy` owned by `pols[i]`.
                unsafe {
                    bindings::freq_constraints_init(ptr::addr_of_mut!((*pol).constraints));
                    let this = state.as_mut().project();
                    let ret = bindings::freq_qos_add_request(
                        ptr::addr_of_mut!((*pol).constraints),
                        this.reqs
                            .get()
                            .cast::<bindings::freq_qos_request>()
                            .add(i),
                        bindings::freq_qos_req_type_FREQ_QOS_MIN,
                        bindings::FREQ_QOS_MIN_DEFAULT_VALUE as i32,
                    );
                    assert_eq!(ret, 0);
                    this.policies[i] = pol;
                    this.maxima[i] = maxima[i];
                    this.applied[i] = bindings::FREQ_QOS_MIN_DEFAULT_VALUE;
                }
            }

            // Asymmetric P0/E/P1: both P-clusters floored, E-cluster stays at 0.
            assert!(state.as_mut().apply_caps(100, true, Some(&asym_caps), 1024));
            assert_eq!(state.applied[0], 4_512_000);
            assert_eq!(state.applied[1], bindings::FREQ_QOS_MIN_DEFAULT_VALUE);
            assert_eq!(state.applied[2], 4_512_000);
            // SAFETY: `pols[i]` constraints are initialized and live.
            unsafe {
                assert_eq!(
                    bindings::freq_qos_read_value(
                        ptr::addr_of_mut!((*pols[0].get()).constraints),
                        bindings::freq_qos_req_type_FREQ_QOS_MIN,
                    ),
                    4_512_000
                );
                assert_eq!(
                    bindings::freq_qos_read_value(
                        ptr::addr_of_mut!((*pols[1].get()).constraints),
                        bindings::freq_qos_req_type_FREQ_QOS_MIN,
                    ),
                    bindings::FREQ_QOS_MIN_DEFAULT_VALUE as i32
                );
                assert_eq!(
                    bindings::freq_qos_read_value(
                        ptr::addr_of_mut!((*pols[2].get()).constraints),
                        bindings::freq_qos_req_type_FREQ_QOS_MIN,
                    ),
                    4_512_000
                );
            }

            // Disable drops both P-cluster floors cleanly.
            assert!(!state.as_mut().apply_caps(100, false, Some(&asym_caps), 1024));
            for i in 0..3 {
                assert_eq!(state.applied[i], bindings::FREQ_QOS_MIN_DEFAULT_VALUE);
                // SAFETY: `pols[i]` constraints are initialized and live.
                let val = unsafe {
                    bindings::freq_qos_read_value(
                        ptr::addr_of_mut!((*pols[i].get()).constraints),
                        bindings::freq_qos_req_type_FREQ_QOS_MIN,
                    )
                };
                assert_eq!(val, bindings::FREQ_QOS_MIN_DEFAULT_VALUE as i32);
            }

            // Symmetric SMP floors every policy; subsequent asymmetric normalization drops E.
            assert!(state.as_mut().apply_caps(100, true, Some(&sym_caps), 1024));
            assert_eq!(state.applied[1], 2_592_000);
            assert!(state.as_mut().apply_caps(100, true, Some(&asym_caps), 1024));
            assert_eq!(state.applied[0], 4_512_000);
            assert_eq!(state.applied[1], bindings::FREQ_QOS_MIN_DEFAULT_VALUE);
            assert_eq!(state.applied[2], 4_512_000);

            for i in 0..3 {
                // SAFETY: Slot `i` holds an active `freq_qos_request` added above.
                unsafe {
                    bindings::freq_qos_remove_request(
                        state
                            .as_mut()
                            .project()
                            .reqs
                            .get()
                            .cast::<bindings::freq_qos_request>()
                            .add(i),
                    );
                }
            }
            Ok(())
        }
    }
}

#[cfg(not(CONFIG_CPU_FREQ))]
mod feed_qos_impl {
    pub(crate) struct FeedQosCtx {
        _opaque: [u8; 0],
    }

    pub(crate) fn feed_qos_alloc(_floor_pct: u32) -> *mut FeedQosCtx {
        core::ptr::null_mut()
    }

    pub(crate) fn feed_qos_apply(_ctx: *mut FeedQosCtx, _enabled: bool) -> bool {
        false
    }

    pub(crate) fn feed_qos_begin_stop(_ctx: *mut FeedQosCtx) {}

    pub(crate) fn feed_qos_destroy(_ctx: *mut FeedQosCtx) {}
}

pub(crate) use feed_qos_impl::{
    feed_qos_alloc, feed_qos_apply, feed_qos_begin_stop, feed_qos_destroy, FeedQosCtx,
};

#[cfg(CONFIG_DRM_AURORA_KUNIT_TEST)]
#[kernel::macros::kunit_tests(aurora_clpc_effort)]
mod tests {
    use super::*;

    struct TestClpcCtx {
        raw: *mut ClpcCtx,
        effort: KBox<[u32; 16]>,
    }

    impl TestClpcCtx {
        fn new() -> Self {
            let _ = m5_effort_lock_ptr();
            let raw = clpc_ctx_alloc_init(ptr::null_mut(), false).expect("alloc ClpcCtx");
            let effort = KBox::new([0u32; 16], GFP_KERNEL).expect("alloc effort buf");
            Self { raw, effort }
        }

        fn ctx(&self) -> &ClpcCtx {
            // SAFETY: `self.raw` stays valid until `Drop`.
            unsafe { &*self.raw }
        }

        fn effort_ptr(&self) -> *mut u8 {
            self.effort.as_ptr().cast_mut().cast::<u8>()
        }

        fn read_effort(&self) -> u32 {
            // SAFETY: `self.effort` is a live 64-byte aligned buffer.
            unsafe { ptr::read_volatile(self.effort.as_ptr()) }
        }

        fn poke(&self) {
            clpc_poke_effort(self.raw, FULL_EFFORT, 0);
        }

        fn effort_timer_active(&self) -> bool {
            // SAFETY: `effort_timer` is initialized for the lifetime of `self`.
            unsafe { bindings::hrtimer_active(self.ctx().raw_effort_timer()) }
        }

        fn lift_timer_active(&self) -> bool {
            // SAFETY: `lift_timer` is initialized for the lifetime of `self`.
            unsafe { bindings::hrtimer_active(self.ctx().raw_lift_timer()) }
        }

        fn detach_timers(&self) {
            // SAFETY: `idle_work` is initialized for the lifetime of `self`.
            unsafe { bindings::cancel_delayed_work_sync(self.ctx().idle_work.get()) };
            clpc_drained(self.raw, clpc_poke_seq(self.raw));
            // SAFETY: Both timers are initialized for the lifetime of `self`.
            unsafe {
                bindings::hrtimer_cancel(self.ctx().raw_effort_timer());
                bindings::hrtimer_cancel(self.ctx().raw_lift_timer());
            }
        }

        fn read_state<R>(&self, f: impl FnOnce(&ClpcState) -> R) -> R {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(self.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            let res = f(unsafe { &*self.ctx().state.get() });
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(self.ctx().state_lock.get(), flags) };
            res
        }

        fn idle_work_pending(&self) -> bool {
            // SAFETY: `idle_work` is initialized for the lifetime of `self`.
            let work = unsafe { ptr::addr_of_mut!((*self.ctx().idle_work.get()).work) };
            // SAFETY: `work` is a valid initialized `work_struct`.
            (unsafe { bindings::work_busy(work) } & bindings::wq_misc_consts_WORK_BUSY_PENDING) != 0
        }
    }

    impl Drop for TestClpcCtx {
        fn drop(&mut self) {
            clpc_set_in_flight_cb(self.raw, None, ptr::null_mut());
            clpc_set_effort(self.raw, ptr::null_mut(), false, false);
            clpc_quiesce(self.raw);
            clpc_put(self.raw);
        }
    }

    fn sleep_us(min_us: u64, max_us: u64) {
        // SAFETY: Sleeping in KUnit test thread context.
        unsafe {
            bindings::usleep_range_state(
                min_us as c_ulong,
                max_us as c_ulong,
                bindings::TASK_UNINTERRUPTIBLE,
            );
        }
    }

    fn sleep_ms(ms: u32) {
        // SAFETY: Sleeping in KUnit test thread context.
        unsafe { bindings::msleep(ms) };
    }

    #[test]
    fn aurora_clpc_effort_light_drain_test() {
        let t = TestClpcCtx::new();

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        clpc_set_busy(t.raw, 20);
        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);

        // While work is still running (not drained), effort stays at full.
        sleep_us(5000, 6000);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Once a light (<160 permille) frame drains, effort drops after the
        // 2 ms drain delay while `ctx.active` keeps its 50 ms hold.
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);

        // Next paced 60 Hz frame restores full effort immediately on poke.
        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn aurora_clpc_effort_heavy_and_unknown_hold_test() {
        let t = TestClpcCtx::new();

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);

        // Unknown busy share fails safe and holds full effort across drain.
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        sleep_us(5000, 6000);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Heavy busy share (>=160 permille from unknown) keeps the full 50 ms hold.
        clpc_set_busy(t.raw, AURORA_CLPC_EFFORT_LIGHT_ENTER);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        sleep_us(5000, 6000);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Rising busy share above the exit threshold exits light mode so a
        // timer callback racing with `set_busy()` cannot clear effort.
        clpc_set_busy(t.raw, 20);
        t.poke();
        clpc_set_busy(t.raw, AURORA_CLPC_EFFORT_LIGHT_EXIT);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        let cleared = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            let r = clpc_effort_try_clear_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!cleared);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Clearing busy share back to unknown also prevents light-drain clear.
        clpc_set_busy(t.raw, 20);
        t.poke();
        clpc_clear_busy(t.raw);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        let cleared = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            let r = clpc_effort_try_clear_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!cleared);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Chips with `split_effort` disabled (G17P / A18 Pro) keep the
        // full 50 ms effort hold even in a light busy window.
        clpc_set_effort(t.raw, t.effort_ptr(), false, false);
        clpc_set_busy(t.raw, 20);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        let cleared = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            let r = clpc_effort_try_clear_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!cleared);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn aurora_clpc_effort_hysteresis_and_restore_test() {
        let t = TestClpcCtx::new();

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);

        // 150 permille (<160) enters light mode and drops effort after drain.
        clpc_set_busy(t.raw, 150);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);

        // 170 permille stays in light mode without thrashing across 160..180 (light_effort=0).
        clpc_set_busy(t.raw, 170);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);

        // 185 permille (>=180) exits light mode when light_effort=0 and holds effort.
        clpc_set_busy(t.raw, 185);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Dropping back to 170 permille holds heavy mode without thrashing.
        clpc_set_busy(t.raw, 170);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Rising to >=180 permille while work is busy restores effort if cleared.
        clpc_set_busy(t.raw, 150);
        t.poke();
        {
            // SAFETY: Acquiring `state_lock` to inject cleared effort state.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            t.ctx().effort_held.store(0, Ordering::Relaxed);
            t.ctx().effort_value.store(0, Ordering::Relaxed);
            clpc_write_effort(t.effort_ptr(), 0);
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
        }
        clpc_set_busy(t.raw, 185);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);

        // force_full and Performance profile are no-ops when light_effort == 0.
        clpc_set_busy(t.raw, 100);
        clpc_set_force_full(t.raw, true, false);
        t.ctx()
            .kunit_profile_override
            .store(AURORA_CLPC_PROFILE_PERFORMANCE, Ordering::Relaxed);
        t.ctx()
            .kunit_has_profile_override
            .store(true, Ordering::Relaxed);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);
        t.ctx()
            .kunit_has_profile_override
            .store(false, Ordering::Relaxed);
        clpc_set_force_full(t.raw, false, false);
    }

    const T6041_EFFORTS: [u32; 10] = [
        0x36d5, 0x6443, 0x8123, 0x95e7, 0xab51,
        0xbfc2, 0xd4d9, 0xdfe1, 0xee7b, 0x10000,
    ];
    const T6041_MHZ: [u32; 10] = [338, 618, 796, 924, 1056, 1182, 1312, 1380, 1470, 1578];

    fn div_round_closest_u64(num: u64, den: u64) -> u64 {
        (num + den / 2) / den
    }

    fn freq_for_effort(effort: u32) -> u32 {
        if effort == 0 || effort >= FULL_EFFORT {
            return 1578;
        }
        for (&eff, &mhz) in T6041_EFFORTS.iter().zip(T6041_MHZ.iter()) {
            if effort <= eff {
                return mhz;
            }
        }
        1578
    }

    // Closed-loop frequency-scaled GPU model:
    //   scale(f, alpha) = alpha * (1578 / f) + (1 - alpha)
    // where `alpha_pct` is 100 for pure compute-bound and 50 for memory-bound.
    fn model_step(
        t: &TestClpcCtx,
        work_at_full: u32,
        frame_us_at_full: u32,
        alpha_pct: u32,
    ) -> u32 {
        let freq_mhz = u64::from(freq_for_effort(t.read_effort()));
        let num_scale = u64::from(alpha_pct) * 1578 + u64::from(100 - alpha_pct) * freq_mhz;
        let den_scale = 100 * freq_mhz;
        let exec_permille =
            div_round_closest_u64(u64::from(work_at_full) * num_scale, den_scale).min(1000) as u32;
        let max_run_us =
            div_round_closest_u64(u64::from(frame_us_at_full) * num_scale, den_scale) as u32;
        clpc_set_busy_exec(t.raw, exec_permille, exec_permille, max_run_us);
        t.read_effort()
    }

    #[test]
    fn aurora_clpc_effort_continuous_ramp_and_decay_test() {
        let t = TestClpcCtx::new();
        let plain = TestClpcCtx::new();
        let opp01 = T6041_EFFORTS[0];
        let opp02 = T6041_EFFORTS[1];
        let opp05 = T6041_EFFORTS[4];
        let opp06 = T6041_EFFORTS[5];
        let opp08 = T6041_EFFORTS[7];

        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);

        // Cold start with no valid busy share must poke full 0x10000.
        t.poke();
        t.detach_timers();
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Fast desktop descent: cold-start FULL (idx 9) on light video
        // (10 permille @ 1578 MHz, 300 us) drops FULL -> opp02 in 1 window
        // (200 ms) and opp02 -> opp01 on window 2 (400 ms total).
        assert_eq!(model_step(&t, 10, 300, 100), opp02);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 10);
        assert_eq!(model_step(&t, 10, 300, 100), opp01);
        assert!(clpc_is_ultra_light(t.raw));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 10);

        // 2 ms drain clears to 0 at opp01; poke and repoke restore 0x36d5.
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        let calls_before = t.ctx().kunit_active_calls.load(Ordering::Relaxed);
        let seq_before = clpc_poke_seq(t.raw);
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert_eq!(t.read_effort(), opp01);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        clpc_repoke_effort(t.raw);
        t.detach_timers();
        assert_eq!(
            t.ctx().kunit_active_calls.load(Ordering::Relaxed),
            calls_before + 1
        );
        assert_eq!(clpc_poke_seq(t.raw), seq_before + 2);
        assert_eq!(t.read_effort(), opp01);

        // Instant UP across intermediate OPPs on rising load (zero lag).
        assert_eq!(model_step(&t, 400, 1000, 100), FULL_EFFORT);
        assert!(!clpc_is_ultra_light(t.raw));

        // Drop to opp01 via ultra-light 15 permille, then instant UP to opp02/FULL/opp06/opp08.
        for _ in 0..2 {
            model_step(&t, 15, 300, 100);
        }
        assert_eq!(t.read_effort(), opp01);
        assert_eq!(model_step(&t, 166, 1500, 100), opp02);
        assert_eq!(model_step(&t, 420, 1000, 100), FULL_EFFORT);

        // Damped midpoint decay on moderate 307 permille (9 -> 6 -> 5 -> 4), then instant UP.
        for _ in 0..5 {
            model_step(&t, 307, 2560, 100);
        }
        assert_eq!(t.read_effort(), opp05);
        assert_eq!(model_step(&t, 440, 1000, 100), opp06);
        assert_eq!(model_step(&t, 530, 1000, 100), opp08);

        // 1-window dip protection: steady opp05 holds through a single moderate 200 ms dip.
        for _ in 0..5 {
            model_step(&t, 307, 2560, 100);
        }
        assert_eq!(t.read_effort(), opp05);
        assert_eq!(model_step(&t, 180, 1500, 100), opp05);
        assert_eq!(model_step(&t, 307, 2560, 100), opp05);

        // Deadband anti-churn: +/-3% jitter around opp04/opp05 edge never thrashes.
        for w in 0..10 {
            let u = if (w & 1) != 0 { 355 } else { 375 };
            model_step(&t, u, 1000, 100);
        }
        let settled = t.read_effort();
        for w in 0..10 {
            let u = if (w & 1) != 0 { 355 } else { 375 };
            assert_eq!(model_step(&t, u, 1000, 100), settled);
        }

        // Performance profile forces FULL and unscaled CLPC busy immediately on poke;
        // switching back to Balanced mid-window keeps window_effort = FULL.
        for _ in 0..6 {
            model_step(&t, 10, 300, 100);
        }
        assert_eq!(t.read_effort(), opp01);
        t.ctx()
            .kunit_profile_override
            .store(AURORA_CLPC_PROFILE_PERFORMANCE, Ordering::Relaxed);
        t.ctx()
            .kunit_has_profile_override
            .store(true, Ordering::Relaxed);
        t.poke();
        t.detach_timers();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.read_state(|s| s.window_effort), FULL_EFFORT);
        clpc_set_busy_exec(t.raw, 20, 20, 300);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 20);

        t.ctx()
            .kunit_profile_override
            .store(AURORA_CLPC_PROFILE_BALANCED, Ordering::Relaxed);
        clpc_set_busy_exec(t.raw, 307, 307, 2560);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(model_step(&t, 20, 300, 100), opp02);
        assert_eq!(model_step(&t, 20, 300, 100), opp01);

        // FeedDetector boost (boost_busy=true) from a sub-full rung snaps effort_idx
        // to top (FULL) and arms a 10-window (~2 s) hold.
        clpc_set_force_full(t.raw, true, true);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold, s.force_full_hold, s.window_effort)),
            (T6041_EFFORTS.len() - 1, AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS, true, FULL_EFFORT)
        );
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        for _ in 0..AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS {
            assert_eq!(model_step(&t, 15, 300, 100), FULL_EFFORT);
        }
        assert_eq!(model_step(&t, 15, 300, 100), opp02);
        assert_eq!(model_step(&t, 15, 300, 100), opp01);

        // Standalone compute-only linger (force_full=true, boost_busy=false) from opp02
        // raises effective effort to FULL without arming the 10-window hold.
        assert_eq!(model_step(&t, 166, 1500, 100), opp02);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        clpc_set_force_full(t.raw, true, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold, s.force_full_hold)),
            (1, AURORA_CLPC_DOWN_HOLD_WINDOWS, false)
        );
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), opp02);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold, s.force_full_hold)),
            (1, AURORA_CLPC_DOWN_HOLD_WINDOWS, false)
        );
        assert_eq!(model_step(&t, 15, 300, 100), opp02);
        assert_eq!(model_step(&t, 15, 300, 100), opp01);

        // FeedDetector boost starting while compute-only linger is active still snaps
        // effort_idx to top and arms the 10-window hold.
        assert_eq!(model_step(&t, 166, 1500, 100), opp02);
        clpc_set_force_full(t.raw, true, false);
        assert_eq!(t.read_state(|s| (s.effort_idx, s.force_full_hold)), (1, false));
        clpc_set_force_full(t.raw, true, true);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold, s.force_full_hold)),
            (T6041_EFFORTS.len() - 1, AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS, true)
        );
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        for _ in 0..AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS {
            assert_eq!(model_step(&t, 15, 300, 100), FULL_EFFORT);
        }
        assert_eq!(model_step(&t, 15, 300, 100), opp02);
        assert_eq!(model_step(&t, 15, 300, 100), opp01);

        // Low-Power profile preserves continuous scaling.
        t.ctx()
            .kunit_profile_override
            .store(AURORA_CLPC_PROFILE_LOW_POWER, Ordering::Relaxed);
        for _ in 0..2 {
            model_step(&t, 10, 300, 100);
        }
        assert_eq!(t.read_effort(), opp01);
        t.ctx()
            .kunit_has_profile_override
            .store(false, Ordering::Relaxed);

        // Invalid tables and empty slices disable continuous mode.
        clpc_set_effort(plain.raw, plain.effort_ptr(), false, true);
        plain.poke();
        plain.detach_timers();
        clpc_set_effort_table(plain.raw, &[0x6443, 0x36d5, 0x10000], true);
        assert_eq!(plain.read_state(|s| (s.effort_table_len, s.base_bounded)), (0, false));
        clpc_set_effort_table(plain.raw, &[0x36d5, 0x6443, 0xee7b], true);
        assert_eq!(plain.read_state(|s| s.effort_table_len), 0);
        clpc_set_effort_table(plain.raw, &[0, 0x10000], true);
        assert_eq!(plain.read_state(|s| s.effort_table_len), 0);
        clpc_set_effort_table(plain.raw, &[0x10000], true);
        assert_eq!(plain.read_state(|s| s.effort_table_len), 0);
        clpc_set_busy_exec(plain.raw, 10, 10, 300);
        assert_eq!(plain.read_effort(), FULL_EFFORT);
    }

    #[test]
    fn aurora_clpc_effort_closed_loop_stability_test() {
        let t = TestClpcCtx::new();
        const SWEEP_LOADS: [u32; 11] = [10, 68, 120, 166, 240, 307, 400, 480, 550, 650, 850];
        const ALPHAS: [u32; 2] = [100, 50];
        let opp01 = T6041_EFFORTS[0];
        let opp02 = T6041_EFFORTS[1];
        let opp03 = T6041_EFFORTS[2];
        let opp05 = T6041_EFFORTS[4];

        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        t.poke();
        t.detach_timers();

        // Closed-loop non-oscillation across BOTH compute-bound (alpha=100%)
        // and memory-bound (alpha=50%) scaling over the full 0..1000pm range.
        for &alpha in &ALPHAS {
            for &u1 in &SWEEP_LOADS {
                let f1 = div_round_closest_u64(u64::from(u1) * 8333, 1000) as u32;
                clpc_idle_reset(t.raw);
                for _ in 0..10 {
                    model_step(&t, u1, f1, alpha);
                }
                let settled = t.read_effort();
                for _ in 0..10 {
                    assert_eq!(model_step(&t, u1, f1, alpha), settled);
                }
            }
        }

        // 0) Ultra-light video (20pm @ 1578, 300 us) -> opp01 with stay/exit hysteresis.
        clpc_idle_reset(t.raw);
        assert_eq!(model_step(&t, 20, 300, 100), opp02);
        assert_eq!(model_step(&t, 20, 300, 100), opp01);
        assert!(clpc_is_ultra_light(t.raw));
        clpc_set_busy_exec(t.raw, 115, 115, 3900);
        assert_eq!(t.read_effort(), opp01);
        clpc_set_busy_exec(t.raw, 120, 120, 1000);
        assert_eq!(t.read_effort(), opp02);
        assert!(!clpc_is_ultra_light(t.raw));

        // 1) 120 fps light scroll (68pm @ 1578, 570 us) settles at opp02 with 2 ms drain ON.
        clpc_idle_reset(t.raw);
        for _ in 0..6 {
            model_step(&t, 68, 570, 100);
        }
        assert_eq!(t.read_effort(), opp02);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 68);
        assert!(t.read_state(|s| s.effort_light));
        assert!(!clpc_is_ultra_light(t.raw));

        // 1b) 240 fps light load stays at opp02 for both compute- and memory-bound scaling.
        for &alpha in &ALPHAS {
            clpc_idle_reset(t.raw);
            for _ in 0..8 {
                let got = model_step(&t, 120, 500, alpha);
                assert!(got >= opp02);
            }
            assert_eq!(t.read_effort(), opp02);
            assert!(!clpc_is_ultra_light(t.raw));
        }

        // 2) Bursty 120 fps scroll (68pm @ 1578, 1100 us peak) -> opp02.
        clpc_idle_reset(t.raw);
        for _ in 0..6 {
            model_step(&t, 68, 1100, 100);
        }
        assert_eq!(t.read_effort(), opp02);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 68);
        assert!(t.read_state(|s| s.effort_light));

        // 3) Alternating calm/spike scroll stays <= opp02.
        for w in 0..12 {
            let (u, f) = if w % 4 == 2 { (166, 1500) } else { (37, 500) };
            assert!(model_step(&t, u, f, 100) <= opp02);
        }

        // 4) 120 fps paced workload (307pm @ 1578, 2560 us):
        //    compute-bound settles at opp05 with 2 ms drain OFF; memory-bound at opp03.
        clpc_idle_reset(t.raw);
        for _ in 0..8 {
            model_step(&t, 307, 2560, 100);
        }
        assert_eq!(t.read_effort(), opp05);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 307);
        assert!(!t.read_state(|s| s.effort_light));

        clpc_idle_reset(t.raw);
        for _ in 0..10 {
            model_step(&t, 307, 2560, 50);
        }
        assert_eq!(t.read_effort(), opp03);

        // 5) Heavy 3D stays locked at FULL.
        clpc_idle_reset(t.raw);
        for _ in 0..6 {
            assert_eq!(model_step(&t, 850, 7080, 100), FULL_EFFORT);
        }
    }

    #[test]
    fn aurora_clpc_effort_120hz_frame_and_lift_test() {
        let t = TestClpcCtx::new();
        let opp01 = T6041_EFFORTS[0];
        let opp02 = T6041_EFFORTS[1];
        let opp05 = T6041_EFFORTS[4];

        assert_eq!(AURORA_CLPC_LIFT_OPP01_US, 5000);
        assert_eq!(AURORA_CLPC_LIFT_SUBFULL_US, 6500);

        // Worst-case 120 Hz frame (8333 us at 618 MHz) runs LIFT_OPP01_US at 338 MHz
        // or LIFT_SUBFULL_US at 618 MHz and finishes at 1578 MHz: both stay < 8333 us.
        let worst_opp01_us = AURORA_CLPC_LIFT_OPP01_US
            + (8333 * 618 - AURORA_CLPC_LIFT_OPP01_US * 338).div_ceil(1578);
        let worst_opp02_us = AURORA_CLPC_LIFT_SUBFULL_US
            + (8333 * 618 - AURORA_CLPC_LIFT_SUBFULL_US * 618).div_ceil(1578);
        assert!(worst_opp01_us < 8333);
        assert!(worst_opp02_us < 8333);

        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        t.poke();
        t.detach_timers();

        // Single-frame max_run_us guard (<= 4500 us): low-average bursty stream
        // with one 2740 us @ 1578 MHz frame stays at opp05, never opp01.
        for _ in 0..8 {
            model_step(&t, 50, 2740, 100);
        }
        assert_eq!(t.read_effort(), opp05);
        assert!(!clpc_is_ultra_light(t.raw));

        // >= 8000 us single frame jumps straight to FULL from any OPP.
        clpc_set_busy_exec(t.raw, 40, 40, AURORA_CLPC_FRAME_FULL_US);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // Two-tier in-flight lift guard at opp05 (idx >= 1): 5.0 ms does not trip
        // 6.5 ms lift timer; 6.5 ms lifts to FULL and pushes 1000 permille out of DCS 0.
        for _ in 0..6 {
            model_step(&t, 307, 2560, 100);
        }
        assert_eq!(t.read_effort(), opp05);
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert!(t.lift_timer_active());
        let lifted = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe { (*t.ctx().state.get()).busy_start_ns = clpc_ktime_get_ns() - 5_000_000 };
            let r = clpc_lift_try_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!lifted);
        assert_eq!(t.read_effort(), opp05);

        let lifted = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe {
                (*t.ctx().state.get()).busy_start_ns =
                    clpc_ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS;
            }
            let r = clpc_lift_try_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(lifted);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.read_state(|s| s.window_effort), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        t.detach_timers();

        // After a lift, fast desktop descent drops straight to opp02 -> opp01 (400 ms),
        // and opp01 uses the 5.0 ms lift threshold (4.0 ms stays, real >5 ms timer lifts
        // both GPU effort to FULL and CLPC memory demand to 1000 permille).
        assert_eq!(model_step(&t, 15, 300, 100), opp02);
        assert_eq!(model_step(&t, 15, 300, 100), opp01);
        assert!(clpc_is_ultra_light(t.raw));
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert!(t.lift_timer_active());
        let lifted = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe { (*t.ctx().state.get()).busy_start_ns = clpc_ktime_get_ns() - 4_000_000 };
            let r = clpc_lift_try_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!lifted);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        // SAFETY: `effort_timer` is initialized.
        unsafe { bindings::hrtimer_cancel(t.ctx().raw_effort_timer()) };
        assert!(!t.lift_timer_active());

        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        sleep_ms(AURORA_CLPC_LIFT_OPP01_US / 1000 + 10);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        assert!(!clpc_is_ultra_light(t.raw));
    }

    #[test]
    fn aurora_clpc_effort_fine_rung_unbounded_base_test() {
        // Fine-rung table (`include_base == false` -> `base_bounded == false`, e.g. 9 OPPs
        // starting at 492 MHz / 0x55af): index 0 is a normal active rung, NOT an ultra-low
        // base state, so `opp01` bounds, 2-step light descent, `clpc_is_ultra_light()`, and
        // the 5.0 ms lift threshold must NOT apply to index 0.
        const FINE_EFFORTS: [u32; 9] = [
            0x55af, 0x6ba6, 0x8aa0, 0xa199, 0xb7e4, 0xcb95, 0xde82, 0xe8fa, 0x10000,
        ];
        let t = TestClpcCtx::new();

        clpc_set_effort_table(t.raw, &FINE_EFFORTS, false);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        t.poke();
        t.detach_timers();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(!t.read_state(|s| s.base_bounded));

        // Fast light descent drops directly FULL -> idx 0 in a single window (200 ms).
        clpc_set_busy_exec(t.raw, 15, 15, 300);
        assert_eq!(t.read_effort(), FINE_EFFORTS[0]);
        assert_eq!(t.read_state(|s| s.effort_idx), 0);
        assert!(!clpc_is_ultra_light(t.raw));

        // Duty 130 permille (>= 120 opp01 stay cap) and 4100 us (>= 4000 opp01 stay cap)
        // both stay at idx 0 when req <= FINE_EFFORTS[0] (19986 <= 21935).
        clpc_set_busy_exec(t.raw, 130, 130, 4100);
        assert_eq!(t.read_effort(), FINE_EFFORTS[0]);
        assert_eq!(t.read_state(|s| s.effort_idx), 0);
        assert!(!clpc_is_ultra_light(t.raw));

        // Index 0 uses the 6.5 ms sub-full lift guard (5.0 ms does not lift; 6.5 ms lifts
        // to FULL_EFFORT + 1000 permille out of DCS 0).
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert!(t.lift_timer_active());
        let lifted_5ms = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe {
                (*t.ctx().state.get()).busy_start_ns =
                    clpc_ktime_get_ns() - AURORA_CLPC_LIFT_OPP01_NS;
            }
            let r = clpc_lift_try_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!lifted_5ms);
        assert_eq!(t.read_effort(), FINE_EFFORTS[0]);

        let lifted_6_5ms = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe {
                (*t.ctx().state.get()).busy_start_ns =
                    clpc_ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS;
            }
            let r = clpc_lift_try_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(lifted_6_5ms);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        t.detach_timers();
    }

    #[test]
    fn aurora_clpc_effort_poke_race_and_teardown_test() {
        let t = TestClpcCtx::new();

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        clpc_set_busy(t.raw, 20);

        // Overlapping job race: poke(N) -> snapshot seq_N -> poke(N+1) -> drained(N, seq_N)
        // must leave gpu_busy set, must not arm the timer, and must keep effort at full.
        t.poke();
        let seq_n = clpc_poke_seq(t.raw);
        t.poke();
        clpc_drained(t.raw, seq_n);
        assert!(t.ctx().gpu_busy.load(Ordering::Relaxed));
        assert!(!t.effort_timer_active());
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);

        // Out-of-order stale drained(seq1) after drained(seq2) must not flip
        // gpu_busy back to true or defeat the 2 ms clear timer.
        t.poke();
        let seq_n = clpc_poke_seq(t.raw);
        t.poke();
        let seq_m = clpc_poke_seq(t.raw);
        clpc_drained(t.raw, seq_m);
        clpc_drained(t.raw, seq_n);
        assert!(!t.ctx().gpu_busy.load(Ordering::Relaxed));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 0);

        // A new submit arriving during the 2 ms clear window keeps effort at full.
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        t.poke();
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);

        // A stale timer callback racing with a newer poke_seq must not clear effort.
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        // SAFETY: `effort_timer` is initialized.
        unsafe { bindings::hrtimer_cancel(t.ctx().raw_effort_timer()) };
        t.ctx().poke_seq.fetch_add(1, Ordering::Relaxed);
        let cleared = {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            let r = clpc_effort_try_clear_locked(t.ctx());
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
            r
        };
        assert!(!cleared);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // poke() + post-publish repoke_effort() must count active poke once,
        // advance poke_seq by 2, and still recover from a concurrent drain.
        let calls_before = t.ctx().kunit_active_calls.load(Ordering::Relaxed);
        let seq_before = clpc_poke_seq(t.raw);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        clpc_repoke_effort(t.raw);
        assert_eq!(
            t.ctx().kunit_active_calls.load(Ordering::Relaxed),
            calls_before + 1
        );
        assert_eq!(clpc_poke_seq(t.raw), seq_before + 2);
        assert!(t.ctx().gpu_busy.load(Ordering::Relaxed));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);

        // set_effort() lifting via sync_lift must immediately lift CLPC busy to
        // 1000 permille out of DCS 0; drain racing a newer poke preserves non-zero
        // busy_start_ns (never delaying lift_timer) and lifts immediately if expired.
        t.detach_timers();
        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        clpc_set_busy_exec(t.raw, 100, 100, 500);
        clpc_set_busy_exec(t.raw, 300, 250, 1000);
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert!(t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        assert!(t.read_effort() < FULL_EFFORT);
        {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe {
                (*t.ctx().state.get()).busy_start_ns =
                    clpc_ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS - 1_000_000;
            }
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
        }
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(!t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        t.detach_timers();

        // Drain-vs-poke race: preserves active busy_start_ns and keeps lift_timer armed.
        clpc_set_busy_exec(t.raw, 100, 100, 500);
        t.poke();
        // SAFETY: `idle_work` is initialized for `t`.
        unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
        assert!(t.read_effort() < FULL_EFFORT);
        let seq_n = clpc_poke_seq(t.raw);
        let pinned_start = clpc_ktime_get_ns() - 2_000_000;
        {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe { (*t.ctx().state.get()).busy_start_ns = pinned_start };
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
        }
        t.poke();
        clpc_drained(t.raw, seq_n);
        assert!(t.ctx().gpu_busy.load(Ordering::Relaxed));
        assert!(t.lift_timer_active());
        assert_eq!(t.read_state(|s| s.busy_start_ns), pinned_start);

        // Drain-vs-poke race when busy_start_ns already passed lift deadline lifts immediately.
        let seq_stale = clpc_poke_seq(t.raw);
        {
            // SAFETY: Acquiring `state_lock` for unit test verification.
            let flags = unsafe { bindings::spin_lock_irqsave(t.ctx().state_lock.get()) };
            // SAFETY: `state_lock` is held.
            unsafe {
                (*t.ctx().state.get()).busy_start_ns =
                    clpc_ktime_get_ns() - AURORA_CLPC_LIFT_SUBFULL_NS - 1_000_000;
            }
            // SAFETY: Paired with `spin_lock_irqsave`.
            unsafe { bindings::spin_unlock_irqrestore(t.ctx().state_lock.get(), flags) };
        }
        t.ctx().poke_seq.fetch_add(1, Ordering::Relaxed);
        clpc_drained(t.raw, seq_stale);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        t.detach_timers();
        clpc_set_effort_table(t.raw, &[], false);

        // Detaching effort_ptr and quiesce cancel the timer and clear effort.
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        clpc_set_effort(t.raw, ptr::null_mut(), false, false);
        assert!(!t.effort_timer_active());
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 0);

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        clpc_quiesce(t.raw);
        assert!(!t.effort_timer_active());
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 0);
    }

    struct KUnitFlight {
        busy: AtomicI32,
        calls: AtomicI32,
    }

    unsafe extern "C" fn kunit_in_flight_cb(arg: *mut c_void) -> bool {
        // SAFETY: `arg` points to a heap-allocated `KUnitFlight` outliving `TestClpcCtx`.
        let f = unsafe { &*arg.cast::<KUnitFlight>() };
        f.calls.fetch_add(1, Ordering::Relaxed);
        f.busy.load(Ordering::Relaxed) != 0
    }

    #[test]
    fn aurora_clpc_effort_long_run_and_repoke_idle_test() {
        // Declare `flight` before `t` so LIFO drop clears the callback and
        // disables `idle_work` in `TestClpcCtx::drop` before `flight` frees.
        let flight = KBox::new(
            KUnitFlight {
                busy: AtomicI32::new(1),
                calls: AtomicI32::new(0),
            },
            GFP_KERNEL,
        )
        .expect("alloc KUnitFlight");
        let t = TestClpcCtx::new();

        clpc_set_in_flight_cb(
            t.raw,
            Some(kunit_in_flight_cb),
            ptr::from_ref(&*flight).cast_mut().cast::<c_void>(),
        );
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);

        // A lone job running past AURORA_CLPC_IDLE_MS (50 ms) with no new
        // submissions must NOT be cleared to effort 0 mid-execution.
        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        sleep_ms(AURORA_CLPC_IDLE_MS + 40);
        assert!(flight.calls.load(Ordering::Relaxed) > 0);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(t.idle_work_pending());

        // Once in-flight work completes, idle_fn clears active and effort cleanly.
        flight.busy.store(0, Ordering::Relaxed);
        sleep_ms(AURORA_CLPC_IDLE_MS + 40);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);
        assert_eq!(t.read_effort(), 0);

        // Sub-full continuous job running >50 ms lifts to FULL + 1000 permille at 5/6.5 ms
        // and stays non-zero while in flight.
        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_busy(t.raw, 80);
        flight.busy.store(1, Ordering::Relaxed);
        flight.calls.store(0, Ordering::Relaxed);
        t.poke();
        assert!(t.read_effort() < FULL_EFFORT);
        sleep_ms(AURORA_CLPC_IDLE_MS + 40);
        assert!(flight.calls.load(Ordering::Relaxed) > 0);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        flight.busy.store(0, Ordering::Relaxed);
        sleep_ms(AURORA_CLPC_IDLE_MS + 40);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(t.read_effort(), 0);

        // If idle_fn clears active during a >50 ms gap between poke and commit,
        // repoke_effort must restore active and re-arm idle_work.
        clpc_set_effort_table(t.raw, &[], false);
        clpc_repoke_effort(t.raw);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), FULL_EFFORT);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(t.idle_work_pending());

        sleep_ms(AURORA_CLPC_IDLE_MS + 40);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);
        assert_eq!(t.read_effort(), 0);

        clpc_set_in_flight_cb(t.raw, None, ptr::null_mut());
    }

    struct KUnitIdleRace {
        ctx: AtomicPtr<ClpcCtx>,
        fired: AtomicBool,
    }

    unsafe extern "C" fn kunit_idle_race_cb(arg: *mut c_void) -> bool {
        // SAFETY: `arg` points to a heap-allocated `KUnitIdleRace` outliving `TestClpcCtx`.
        let r = unsafe { &*arg.cast::<KUnitIdleRace>() };
        if !r.fired.swap(true, Ordering::AcqRel) {
            let ctx = r.ctx.load(Ordering::Acquire);
            // Simulate a light job that starts and drains between `idle_fn`'s
            // initial `poke_seq` sample and its `state_lock` backoff check.
            clpc_poke_effort(ctx, FULL_EFFORT, 0);
            clpc_drained(ctx, clpc_poke_seq(ctx));
        }
        false
    }

    #[test]
    fn aurora_clpc_effort_idle_backoff_preserves_drain_test() {
        let race = KBox::new(
            KUnitIdleRace {
                ctx: AtomicPtr::new(ptr::null_mut()),
                fired: AtomicBool::new(false),
            },
            GFP_KERNEL,
        )
        .expect("alloc KUnitIdleRace");
        let t = TestClpcCtx::new();
        race.ctx.store(t.raw, Ordering::Release);

        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        clpc_set_busy(t.raw, 20);
        t.poke();
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);

        // Register race callback and invoke `idle_fn` after forcing elapsed >= idle_jiffies.
        clpc_set_in_flight_cb(
            t.raw,
            Some(kunit_idle_race_cb),
            ptr::from_ref(&*race).cast_mut().cast::<c_void>(),
        );
        let stale_jiffies =
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS) + 2);
        t.ctx()
            .last_poke_jiffies
            .store(stale_jiffies, Ordering::Relaxed);
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe {
            clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work));
        }

        assert!(race.fired.load(Ordering::Acquire));
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        // Backoff must NOT overwrite `gpu_busy` back to true or cancel the 2 ms drain timer.
        assert!(!t.ctx().gpu_busy.load(Ordering::Relaxed));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 0);

        // Also verify idle_fn backoff does not clobber a racing sub-full continuous job to FULL.
        unsafe extern "C" fn kunit_idle_subfull_cb(arg: *mut c_void) -> bool {
            // SAFETY: `arg` points to a heap-allocated `KUnitIdleRace` outliving `TestClpcCtx`.
            let r = unsafe { &*arg.cast::<KUnitIdleRace>() };
            if !r.fired.swap(true, Ordering::AcqRel) {
                clpc_poke_effort(r.ctx.load(Ordering::Acquire), FULL_EFFORT, 0);
            }
            false
        }
        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_busy(t.raw, 80);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        race.fired.store(false, Ordering::Release);
        clpc_set_in_flight_cb(
            t.raw,
            Some(kunit_idle_subfull_cb),
            ptr::from_ref(&*race).cast_mut().cast::<c_void>(),
        );
        let stale_jiffies =
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS) + 2);
        t.ctx()
            .last_poke_jiffies
            .store(stale_jiffies, Ordering::Relaxed);
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe {
            clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work));
        }
        assert!(race.fired.load(Ordering::Acquire));
        assert_eq!(t.read_effort(), T6041_EFFORTS[1]);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        t.detach_timers();

        clpc_set_in_flight_cb(t.raw, None, ptr::null_mut());
    }

    #[test]
    fn aurora_clpc_effort_m5_demand_effort_test() {
        if !M5_EFFORT_CTX.load(Ordering::Acquire).is_null() {
            return;
        }
        {
            let t = TestClpcCtx::new();
            // SAFETY: Static atomics in `shim/fence.rs`.
            let (waiters, waits) = unsafe {
                (
                    aurora_out_waiters.load(Ordering::Relaxed),
                    aurora_out_waits.load(Ordering::Relaxed) as u64,
                )
            };
            assert_eq!(waiters, 0);

            clpc_set_effort(t.raw, t.effort_ptr(), true, true);
            assert_eq!(M5_EFFORT_CTX.load(Ordering::Relaxed), t.raw);

            // Demand effort at 0 arms M5_BELOW_FULL for immediate waiter lift.
            clpc_poke_effort(t.raw, 0, waits);
            // SAFETY: `idle_work` is initialized for `t`.
            unsafe { bindings::cancel_delayed_work_sync(t.ctx().idle_work.get()) };
            assert_eq!(t.read_effort(), 0);
            assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
            assert_eq!(t.ctx().effort_value.load(Ordering::Relaxed), 0);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 1);
            assert!(!clpc_is_ultra_light(t.raw));

            // Second poke at 0, repoke, busy updates, idle_reset, and clear_busy keep 0.
            clpc_poke_effort(t.raw, 0, waits);
            clpc_repoke_effort(t.raw);
            clpc_set_busy(t.raw, 40);
            assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 40);
            clpc_set_force_full(t.raw, true, true);
            assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 40);
            clpc_set_force_full(t.raw, false, false);
            clpc_set_busy(t.raw, 500);
            assert_eq!(t.read_effort(), 0);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 1);

            clpc_idle_reset(t.raw);
            assert_eq!(t.read_effort(), 0);
            assert!(!t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
            clpc_clear_busy(t.raw);
            assert_eq!(t.read_effort(), 0);
            clpc_set_effort(t.raw, t.effort_ptr(), true, true);
            assert_eq!(t.read_effort(), 0);

            // Host waiter lift raises effort to 0x10000 immediately and clears below_full.
            __aurora_clpc_boost_for_waiter();
            assert_eq!(t.read_effort(), FULL_EFFORT);
            assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 0);

            // Attempting to drop from 0x10000 to 0 with stale seen_waits stays at
            // 0x10000 via the Dekker waiter check; matching waits drops cleanly to 0.
            clpc_poke_effort(t.raw, 0, waits.wrapping_sub(1));
            assert_eq!(t.read_effort(), FULL_EFFORT);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 0);
            clpc_poke_effort(t.raw, 0, waits);
            assert_eq!(t.read_effort(), 0);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 1);

            // Light drain clears held effort after 2 ms and re-arms waiter boost.
            clpc_set_busy(t.raw, 20);
            clpc_poke_effort(t.raw, FULL_EFFORT, 0);
            assert_eq!(t.read_effort(), FULL_EFFORT);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 0);

            clpc_drained(t.raw, clpc_poke_seq(t.raw));
            sleep_us(6000, 8000);
            assert_eq!(t.read_effort(), 0);
            assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 0);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 1);

            // Host waiter boost cancels any timer and lifts effort_held and effort to FULL.
            __aurora_clpc_boost_for_waiter();
            assert_eq!(t.read_effort(), FULL_EFFORT);
            assert_eq!(t.ctx().effort_held.load(Ordering::Relaxed), 1);
            assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 0);
        }
        assert!(M5_EFFORT_CTX.load(Ordering::Relaxed).is_null());
        assert_eq!(M5_BELOW_FULL.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn aurora_clpc_idle_reset_and_boost_separation_test() {
        let t = TestClpcCtx::new();
        let plain = TestClpcCtx::new();
        let opp02 = T6041_EFFORTS[1];
        let top_idx = T6041_EFFORTS.len() - 1;

        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);
        clpc_set_effort(plain.raw, plain.effort_ptr(), false, true);

        // 2 ms light drain clears effort only and must NOT release CLPC active.
        clpc_set_busy(t.raw, 40);
        t.poke();
        assert_eq!(t.read_effort(), opp02);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        sleep_us(6000, 8000);
        assert_eq!(t.read_effort(), 0);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert_eq!(t.ctx().kunit_inactive_calls.load(Ordering::Relaxed), 0);

        // 50 ms idle_fn releases CLPC active once, resets effort_idx to top (FULL)
        // for cold full-effort bursts, and leaves the CLPC busy share to
        // ClpcBusyShare until the 100 ms IdleReset so 50-99 ms wakes never pin
        // CLPC at 0 permille.
        let clears_before = t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed);
        let inactive_before = t.ctx().kunit_inactive_calls.load(Ordering::Relaxed);
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(
            t.ctx().kunit_inactive_calls.load(Ordering::Relaxed),
            inactive_before + 1
        );
        assert_eq!(
            t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed),
            clears_before
        );
        assert_eq!(t.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert!(t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 40);

        // 50-99 ms wake after idle_fn wakes at FULL_EFFORT and keeps busy share intact.
        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 40);
        clpc_drained(t.raw, clpc_poke_seq(t.raw));
        assert!(!t.effort_timer_active());

        // ClpcBusyAction::IdleReset keeps busy_valid=true at 0 permille while
        // resetting effort_idx to top (FULL) and lifting active effort to 0x10000.
        clpc_set_busy(t.raw, 80);
        t.poke();
        assert_eq!(t.read_effort(), opp02);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 80);
        let clears_before = t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed);
        clpc_idle_reset(t.raw);
        assert_eq!(
            t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed),
            clears_before
        );
        assert_eq!(t.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert!(t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 0);
        assert_eq!(t.read_effort(), FULL_EFFORT);

        // FeedDetector boost on top of IdleReset lifts CLPC busy to 1000 and restores 0.
        clpc_set_force_full(t.raw, true, true);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 0);

        // Small periodic compute-only VM gets full 0x10000 effort with its measured
        // unscaled share; FeedDetector boost from sub-full snaps to FULL + 10-window hold.
        clpc_set_busy(t.raw, 20);
        clpc_set_busy(t.raw, 51); // at opp02 -> work_norm = 20
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 20);
        clpc_set_force_full(t.raw, true, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 51);
        clpc_set_force_full(t.raw, true, true);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        clpc_set_force_full(t.raw, true, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 51);
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 51);

        // FeedDetector boost from sub-full snaps to FULL; release drops 1000 -> unscaled busy.
        clpc_idle_reset(t.raw);
        clpc_set_busy_exec(t.raw, 120, 120, 0);
        assert_eq!(t.read_effort(), opp02);
        clpc_set_busy_exec(t.raw, 575, 306, 0);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 120);
        clpc_set_force_full(t.raw, true, true);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold)),
            (top_idx, AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS)
        );
        clpc_set_force_full(t.raw, false, false);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 575);

        // Performance profile clears CLPC busy on 100 ms IdleReset while
        // leaving CLPC busy share intact across 50 ms idle_fn gaps.
        t.ctx()
            .kunit_profile_override
            .store(AURORA_CLPC_PROFILE_PERFORMANCE, Ordering::Relaxed);
        t.ctx()
            .kunit_has_profile_override
            .store(true, Ordering::Relaxed);
        let clears_before = t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed);
        clpc_idle_reset(t.raw);
        assert!(!t.read_state(|s| s.busy_valid));
        assert!(!t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(
            t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed),
            clears_before + 1
        );
        clpc_set_busy(t.raw, 80);
        let clears_before = t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed);
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert_eq!(t.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert!(t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(
            t.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed),
            clears_before
        );

        // Non-table chips (effort_table_len == 0) stay untouched.
        clpc_idle_reset(plain.raw);
        assert!(!plain.read_state(|s| s.busy_valid));
        assert!(!plain.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(plain.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed), 1);

        clpc_set_busy(plain.raw, 80);
        plain.poke();
        clpc_set_force_full(plain.raw, true, true);
        assert_eq!(plain.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 80);
        clpc_set_force_full(plain.raw, false, false);
        assert_eq!(plain.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 80);

        clpc_idle_reset(plain.raw);
        assert!(!plain.read_state(|s| s.busy_valid));
        assert!(!plain.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(plain.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed), 2);

        clpc_set_busy(plain.raw, 80);
        plain.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `plain.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*plain.ctx().idle_work.get()).work)) };
        assert_eq!(plain.read_state(|s| (s.busy_valid, s.effort_idx)), (true, 0));
        assert!(plain.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(plain.ctx().kunit_clear_busy_calls.load(Ordering::Relaxed), 2);

        // Continuous-table chip on Balanced enters DCS 0 on IdleReset while keeping full effort.
        clpc_set_effort_table(plain.raw, &T6041_EFFORTS, true);
        clpc_idle_reset(plain.raw);
        assert_eq!(plain.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert!(plain.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(plain.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn aurora_clpc_50ms_lull_wake_and_force_full_race_test() {
        let t = TestClpcCtx::new();
        let top_idx = T6041_EFFORTS.len() - 1;
        clpc_set_effort_table(t.raw, &T6041_EFFORTS, true);
        clpc_set_effort(t.raw, t.effort_ptr(), false, true);

        // 1. Heavy burst (1000‰) -> 50-99 ms lull (clpc_idle_fn) -> heavy wake:
        // ClpcBusyShare has not reset yet (100 ms), so clpc_idle_fn must NOT push 0
        // permille and the 55-99 ms wake must keep CLPC at 1000 permille and FULL effort.
        t.poke();
        clpc_set_busy_exec(t.raw, 1000, 1000, 10_000);
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        assert!(!t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert_eq!(t.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert!(t.ctx().kunit_clpc_busy_valid.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);

        // 55-99 ms wake: full effort and 1000 permille preserved (never pinned at 0).
        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);

        // 2. Wall-guarded sub-full window (1000‰ wall, 120‰ exec -> scaled CLPC busy) ->
        // 50 ms lull keeps CLPC scaled while idle -> 55-99 ms wake restores unscaled 1000‰.
        clpc_set_busy_exec(t.raw, 120, 120, 0);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        clpc_set_busy_exec(t.raw, 1000, 120, 0);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        assert!(t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        let scaled_busy = t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed);
        assert!(scaled_busy < 1000);

        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert!(t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        assert_eq!(
            t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed),
            scaled_busy
        );

        t.poke();
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert!(!t.ctx().clpc_busy_scaled.load(Ordering::Relaxed));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);

        // 100 ms ClpcBusyShare::IdleReset is the sole path that drops CLPC busy to 0‰.
        clpc_idle_reset(t.raw);
        assert_eq!(t.read_state(|s| (s.busy_valid, s.effort_idx)), (true, top_idx));
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 0);

        // 3. Concurrent clpc_idle_fn vs clpc_poke_effort_forced race:
        // poke_clpc_for() passes (force_full, boost_busy) into clpc_poke_effort_forced()
        // so force_full/boost_busy are updated after bumping poke_seq and cannot be
        // cleared by a racing clpc_idle_fn.
        let race = KBox::new(
            KUnitIdleRace {
                ctx: AtomicPtr::new(t.raw),
                fired: AtomicBool::new(false),
            },
            GFP_KERNEL,
        )
        .expect("alloc KUnitIdleRace");

        unsafe extern "C" fn kunit_idle_force_boost_cb(arg: *mut c_void) -> bool {
            // SAFETY: `arg` points to a heap-allocated `KUnitIdleRace` outliving `TestClpcCtx`.
            let r = unsafe { &*arg.cast::<KUnitIdleRace>() };
            if !r.fired.swap(true, Ordering::AcqRel) {
                clpc_poke_effort_forced(r.ctx.load(Ordering::Acquire), FULL_EFFORT, 0, true, true);
            }
            false
        }

        // Start from a sub-full window so both effort snap and CLPC busy boost are exercised.
        clpc_set_busy_exec(t.raw, 120, 120, 0);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        clpc_set_busy_exec(t.raw, 575, 306, 0);
        assert_eq!(t.read_state(|s| s.effort_idx), 1);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 120);

        clpc_set_in_flight_cb(
            t.raw,
            Some(kunit_idle_force_boost_cb),
            ptr::from_ref(&*race).cast_mut().cast::<c_void>(),
        );
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert!(race.fired.load(Ordering::Acquire));
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert!(t.ctx().force_full.load(Ordering::Relaxed));
        assert!(t.ctx().boost_busy.load(Ordering::Relaxed));
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        assert_eq!(
            t.read_state(|s| (s.effort_idx, s.down_hold)),
            (top_idx, AURORA_CLPC_FORCE_FULL_HOLD_WINDOWS)
        );

        // Compute-only force_full (boost_busy=false) racing clpc_idle_fn preserves
        // force_full=true, restores unscaled busy share, and keeps boost_busy=false.
        unsafe extern "C" fn kunit_idle_force_compute_cb(arg: *mut c_void) -> bool {
            // SAFETY: `arg` points to a heap-allocated `KUnitIdleRace` outliving `TestClpcCtx`.
            let r = unsafe { &*arg.cast::<KUnitIdleRace>() };
            if !r.fired.swap(true, Ordering::AcqRel) {
                clpc_poke_effort_forced(r.ctx.load(Ordering::Acquire), FULL_EFFORT, 0, true, false);
            }
            false
        }
        clpc_set_in_flight_cb(t.raw, None, ptr::null_mut());
        clpc_set_force_full(t.raw, false, false);
        clpc_idle_reset(t.raw);
        clpc_set_busy(t.raw, 20);
        clpc_set_busy(t.raw, 51);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 20);
        race.fired.store(false, Ordering::Release);
        clpc_set_in_flight_cb(
            t.raw,
            Some(kunit_idle_force_compute_cb),
            ptr::from_ref(&*race).cast_mut().cast::<c_void>(),
        );
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert!(race.fired.load(Ordering::Acquire));
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert!(t.ctx().force_full.load(Ordering::Relaxed));
        assert!(!t.ctx().boost_busy.load(Ordering::Relaxed));
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 51);

        // Waking directly from committed idle (active == 0) with force_full + boost_busy
        // applies both atomically under state_lock.
        clpc_set_in_flight_cb(t.raw, None, ptr::null_mut());
        t.ctx().last_poke_jiffies.store(
            jiffies_now().wrapping_sub(msecs_to_jiffies(AURORA_CLPC_IDLE_MS + 10)),
            Ordering::Relaxed,
        );
        // SAFETY: `idle_work.work` is embedded in live `t.ctx()`.
        unsafe { clpc_idle_fn(ptr::addr_of_mut!((*t.ctx().idle_work.get()).work)) };
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 0);
        assert!(!t.ctx().force_full.load(Ordering::Relaxed));
        assert!(!t.ctx().boost_busy.load(Ordering::Relaxed));

        clpc_poke_effort_forced(t.raw, FULL_EFFORT, 0, true, true);
        assert_eq!(t.ctx().active.load(Ordering::Relaxed), 1);
        assert!(t.ctx().force_full.load(Ordering::Relaxed));
        assert!(t.ctx().boost_busy.load(Ordering::Relaxed));
        assert_eq!(t.read_effort(), FULL_EFFORT);
        assert_eq!(t.ctx().kunit_last_clpc_busy.load(Ordering::Relaxed), 1000);
        t.detach_timers();
    }
}
