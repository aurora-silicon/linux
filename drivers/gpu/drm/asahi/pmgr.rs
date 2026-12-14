// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Integration with `apple-pmgr-misc` GPU duty-cycle tracking and rail
//! confirmation.
//!
//! When `apple-pmgr-misc` scales fabric, DCS, or display performance states,
//! GPU backends register tracking once their firmware is initialized and hold
//! a busy reference across actually executing GPU work (never while waiting on
//! external `in_sync` fences). The C exports are called directly when
//! `CONFIG_APPLE_PMGR_MISC` is reachable from this compilation unit (`=y`, or
//! `=m` when `aurora` is also built as a module) and compile to no-ops
//! otherwise.

use core::sync::atomic::{AtomicBool, AtomicPtr, Ordering};
use kernel::prelude::*;
use kernel::sync::Arc;

#[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
unsafe extern "C" {
    fn apple_pmgr_gpu_tracking_start();
    fn apple_pmgr_gpu_tracking_stop();
    fn apple_pmgr_gpu_busy_get() -> kernel::ffi::c_int;
    fn apple_pmgr_gpu_busy_put();
}

unsafe extern "C" {
    fn asahi_sleep_pm_notify_register(
        ctx: *mut core::ffi::c_void,
        pause: unsafe extern "C" fn(*mut core::ffi::c_void) -> kernel::ffi::c_int,
        unpause: unsafe extern "C" fn(*mut core::ffi::c_void),
        out_handle: *mut *mut core::ffi::c_void,
    ) -> kernel::ffi::c_int;
    fn asahi_sleep_pm_notify_unregister(
        handle: *mut core::ffi::c_void,
    ) -> *mut core::ffi::c_void;
}

pub(crate) fn pmgr_gpu_tracking_start() {
    #[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
    // SAFETY: Exported symbol from reachable apple-pmgr-misc with no pointer arguments.
    unsafe {
        apple_pmgr_gpu_tracking_start();
    }
}

pub(crate) fn pmgr_gpu_tracking_stop() {
    #[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
    // SAFETY: Matches `pmgr_gpu_tracking_start`.
    unsafe {
        apple_pmgr_gpu_tracking_stop();
    }
}

pub(crate) fn pmgr_gpu_busy_get() -> Result {
    #[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
    {
        // SAFETY: Exported symbol from reachable apple-pmgr-misc with no pointer arguments.
        let ret = unsafe { apple_pmgr_gpu_busy_get() };
        if ret < 0 {
            return Err(Error::from_errno(ret));
        }
    }
    Ok(())
}

pub(crate) fn pmgr_gpu_busy_put() {
    #[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
    // SAFETY: Matches `pmgr_gpu_busy_get`.
    unsafe {
        apple_pmgr_gpu_busy_put();
    }
}

/// Idempotent RAII registration of GPU activity tracking with `apple-pmgr-misc`.
///
/// Calls `stop_fn` at most once across any combination of explicit [`Self::stop`]
/// calls (such as platform `unbind`) and `Drop` (including probe error unwinds).
pub(crate) struct TrackingGuard<F: Fn() = fn()> {
    active: AtomicBool,
    stop_fn: F,
}

impl<F: Fn()> TrackingGuard<F> {
    pub(crate) fn with_hooks(start_fn: impl FnOnce(), stop_fn: F) -> Self {
        start_fn();
        Self {
            active: AtomicBool::new(true),
            stop_fn,
        }
    }

    pub(crate) fn stop(&self) {
        if self.active.swap(false, Ordering::AcqRel) {
            (self.stop_fn)();
        }
    }
}

impl<F: Fn()> Drop for TrackingGuard<F> {
    fn drop(&mut self) {
        self.stop();
    }
}

/// RAII GPU tracking registration backed by `apple-pmgr-misc`.
pub(crate) type GpuTracking = TrackingGuard<fn()>;

impl GpuTracking {
    pub(crate) fn start() -> Self {
        Self::with_hooks(pmgr_gpu_tracking_start, pmgr_gpu_tracking_stop)
    }
}

/// RAII busy reference for one active GPU job in `apple-pmgr-misc`.
pub(crate) struct BusyGuard<F: Fn() = fn()> {
    put_fn: F,
}

impl<F: Fn()> BusyGuard<F> {
    pub(crate) fn with_hooks(get_fn: impl FnOnce() -> Result, put_fn: F) -> Result<Self> {
        get_fn()?;
        Ok(Self { put_fn })
    }
}

impl<F: Fn()> Drop for BusyGuard<F> {
    fn drop(&mut self) {
        (self.put_fn)();
    }
}

/// RAII busy reference backed by `apple-pmgr-misc`.
pub(crate) type GpuBusy = BusyGuard<fn()>;

impl GpuBusy {
    pub(crate) fn acquire() -> Result<Self> {
        Self::with_hooks(pmgr_gpu_busy_get, pmgr_gpu_busy_put)
    }
}

unsafe extern "C" fn sleep_pm_pause_cb(ctx: *mut core::ffi::c_void) -> kernel::ffi::c_int {
    // SAFETY: `ctx` is a live `KBox<Arc<dyn crate::gpu::Gpu>>` owned by `SleepPmNotify`
    // until `asahi_sleep_pm_notify_unregister()` completes synchronously.
    let gpu = unsafe { &*ctx.cast::<Arc<dyn crate::gpu::Gpu>>() };
    kernel::error::from_result(|| gpu.sleep_pause().map(|_| 0))
}

unsafe extern "C" fn sleep_pm_unpause_cb(ctx: *mut core::ffi::c_void) {
    // SAFETY: `ctx` is a live `KBox<Arc<dyn crate::gpu::Gpu>>` owned by `SleepPmNotify`
    // until `asahi_sleep_pm_notify_unregister()` completes synchronously.
    let gpu = unsafe { &*ctx.cast::<Arc<dyn crate::gpu::Gpu>>() };
    gpu.sleep_unpause();
}

/// Idempotent RAII registration of the legacy GPU sleep PM notifier.
///
/// Pauses legacy GPU scheduling in `PM_SUSPEND_PREPARE` / `PM_HIBERNATION_PREPARE`
/// (before `dpm_prepare()` and `apple_pmgr_misc_prepare()`) and unpauses in
/// `PM_POST_SUSPEND` / `PM_POST_HIBERNATION` (after `dpm_complete()`,
/// `apple_pmgr_misc_complete()`, and GPU `sleep_complete()`).
pub(crate) struct SleepPmNotify {
    handle: AtomicPtr<core::ffi::c_void>,
}

// SAFETY: `handle` is atomically swapped once on teardown and only passed to
// synchronized PM notifier registration/unregistration helpers.
unsafe impl Send for SleepPmNotify {}
// SAFETY: `stop()` synchronizes via `AtomicPtr::swap` and `unregister_pm_notifier`.
unsafe impl Sync for SleepPmNotify {}

impl SleepPmNotify {
    pub(crate) fn register(gpu: Arc<dyn crate::gpu::Gpu>) -> Result<Self> {
        let ctx = KBox::into_raw(KBox::new(gpu, GFP_KERNEL)?).cast::<core::ffi::c_void>();
        let mut handle = core::ptr::null_mut();
        // SAFETY: `ctx` stays valid until `asahi_sleep_pm_notify_unregister()` returns.
        let ret = unsafe {
            asahi_sleep_pm_notify_register(
                ctx,
                sleep_pm_pause_cb,
                sleep_pm_unpause_cb,
                &mut handle,
            )
        };
        if ret < 0 {
            // SAFETY: Registration failed; no callback can reference `ctx`.
            drop(unsafe { KBox::from_raw(ctx.cast::<Arc<dyn crate::gpu::Gpu>>()) });
            return Err(Error::from_errno(ret));
        }
        Ok(Self {
            handle: AtomicPtr::new(handle),
        })
    }

    pub(crate) fn stop(&self) {
        let handle = self.handle.swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !handle.is_null() {
            // SAFETY: `handle` was returned by `asahi_sleep_pm_notify_register` and
            // `swap` uniquely claims it; unregister waits for active callbacks.
            let ctx = unsafe { asahi_sleep_pm_notify_unregister(handle) };
            if !ctx.is_null() {
                // SAFETY: `ctx` was created by `KBox::into_raw` in `register`.
                drop(unsafe { KBox::from_raw(ctx.cast::<Arc<dyn crate::gpu::Gpu>>()) });
            }
        }
    }
}

impl Drop for SleepPmNotify {
    fn drop(&mut self) {
        self.stop();
    }
}

#[kunit_tests(asahi_pmgr)]
mod tests {
    use super::*;
    use core::sync::atomic::AtomicU32;

    #[test]
    fn tracking_guard_stops_once_on_explicit_stop_and_drop() {
        let starts = AtomicU32::new(0);
        let stops = AtomicU32::new(0);

        {
            let guard = TrackingGuard::with_hooks(
                || {
                    starts.fetch_add(1, Ordering::Relaxed);
                },
                || {
                    stops.fetch_add(1, Ordering::Relaxed);
                },
            );
            assert_eq!(starts.load(Ordering::Relaxed), 1);
            assert_eq!(stops.load(Ordering::Relaxed), 0);

            guard.stop();
            guard.stop();
            assert_eq!(stops.load(Ordering::Relaxed), 1);
        }

        assert_eq!(stops.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn tracking_guard_stops_on_probe_error_drop() {
        let starts = AtomicU32::new(0);
        let stops = AtomicU32::new(0);

        let probe_tail = || -> Result {
            let _guard = TrackingGuard::with_hooks(
                || {
                    starts.fetch_add(1, Ordering::Relaxed);
                },
                || {
                    stops.fetch_add(1, Ordering::Relaxed);
                },
            );
            Err(ENOMEM)
        };

        assert_eq!(probe_tail(), Err(ENOMEM));
        assert_eq!(starts.load(Ordering::Relaxed), 1);
        assert_eq!(stops.load(Ordering::Relaxed), 1);
    }

    #[test]
    fn busy_guard_balances_success_and_skips_put_on_error() {
        let gets = AtomicU32::new(0);
        let puts = AtomicU32::new(0);

        let err = BusyGuard::with_hooks(
            || {
                gets.fetch_add(1, Ordering::Relaxed);
                Err(EAGAIN)
            },
            || {
                puts.fetch_add(1, Ordering::Relaxed);
            },
        );
        assert!(err.is_err());
        assert_eq!(gets.load(Ordering::Relaxed), 1);
        assert_eq!(puts.load(Ordering::Relaxed), 0);

        {
            let g1 = BusyGuard::with_hooks(
                || {
                    gets.fetch_add(1, Ordering::Relaxed);
                    Ok(())
                },
                || {
                    puts.fetch_add(1, Ordering::Relaxed);
                },
            );
            assert!(g1.is_ok());
            let g2 = BusyGuard::with_hooks(
                || {
                    gets.fetch_add(1, Ordering::Relaxed);
                    Ok(())
                },
                || {
                    puts.fetch_add(1, Ordering::Relaxed);
                },
            );
            assert!(g2.is_ok());
            assert_eq!(gets.load(Ordering::Relaxed), 3);
            assert_eq!(puts.load(Ordering::Relaxed), 0);
            drop(g1);
            assert_eq!(puts.load(Ordering::Relaxed), 1);
        }
        assert_eq!(puts.load(Ordering::Relaxed), 2);
    }

    #[test]
    fn gpu_tracking_and_busy_live_wrappers_roundtrip() {
        let tracking = GpuTracking::start();
        {
            let busy = GpuBusy::acquire();
            assert!(busy.is_ok());
        }
        tracking.stop();
        tracking.stop();
    }

    #[test]
    fn sleep_pm_notify_register_and_unregister_roundtrip() {
        unsafe extern "C" fn dummy_pause(_ctx: *mut core::ffi::c_void) -> kernel::ffi::c_int {
            0
        }
        unsafe extern "C" fn dummy_unpause(_ctx: *mut core::ffi::c_void) {}

        let mut token: u32 = 0x5a5a_1234;
        let ctx = (&mut token as *mut u32).cast::<core::ffi::c_void>();
        let mut handle = core::ptr::null_mut();

        // SAFETY: `ctx` outlives the notifier registration, and `handle` is
        // unregistered immediately below before `token` leaves scope.
        let ret = unsafe {
            asahi_sleep_pm_notify_register(ctx, dummy_pause, dummy_unpause, &mut handle)
        };
        assert_eq!(ret, 0);
        assert!(!handle.is_null());

        // SAFETY: `handle` was just returned by `asahi_sleep_pm_notify_register`.
        let returned_ctx = unsafe { asahi_sleep_pm_notify_unregister(handle) };
        assert_eq!(returned_ctx, ctx);
        // SAFETY: NULL handle is an explicit no-op in `asahi_sleep_pm_notify_unregister`.
        assert!(unsafe { asahi_sleep_pm_notify_unregister(core::ptr::null_mut()) }.is_null());
    }
}
