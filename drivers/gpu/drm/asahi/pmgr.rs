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

use core::sync::atomic::{AtomicBool, Ordering};
use kernel::{
    device,
    prelude::*, //
};

#[cfg(any(CONFIG_APPLE_PMGR_MISC = "y", all(CONFIG_APPLE_PMGR_MISC = "m", MODULE)))]
unsafe extern "C" {
    fn apple_pmgr_gpu_tracking_start();
    fn apple_pmgr_gpu_tracking_stop();
    fn apple_pmgr_gpu_busy_get() -> kernel::ffi::c_int;
    fn apple_pmgr_gpu_busy_put();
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

unsafe extern "C" {
    fn asahi_clpc_gpu_get(dev: *mut core::ffi::c_void, out: *mut *mut core::ffi::c_void)
        -> core::ffi::c_int;
    fn asahi_clpc_gpu_set_active(gpu: *mut core::ffi::c_void, active: bool);
    fn asahi_clpc_gpu_power_cap_level(gpu: *mut core::ffi::c_void,
                                      max_level: *mut core::ffi::c_uint) -> core::ffi::c_uint;
    fn asahi_clpc_gpu_put(gpu: *mut core::ffi::c_void);
}

/// The DT-selected CLPC's low-power GPU cap (`apple,clpc`), when the GPU node names one and it
/// offers the cap (`apple,low-power-gpu-cap` with a Low Power mode ceiling). The backend reports
/// when work is in flight, which is when the cap may step down, and holds the firmware's
/// performance ceiling at the cap's level ([`clpc_ceiling`]).
pub(crate) struct ClpcCap(core::ptr::NonNull<core::ffi::c_void>);

// SAFETY: the provider's leaf spinlock and READ_ONCE/WRITE_ONCE serialize every access; the
// reference has its own lifetime, independent of the provider device.
unsafe impl Send for ClpcCap {}
// SAFETY: as above; shared access never changes the reference's lifetime.
unsafe impl Sync for ClpcCap {}

impl ClpcCap {
    /// The cap, `None` without one, or `EPROBE_DEFER` while its provider has not probed.
    pub(crate) fn get(dev: &device::Device) -> Result<Option<Self>> {
        let mut out = core::ptr::null_mut();
        // SAFETY: a live platform device and a writable result; C returns an owned reference,
        // or NULL when the GPU has no CLPC cap.
        let ret = unsafe { asahi_clpc_gpu_get(dev.as_raw().cast(), &mut out) };
        if ret == ENODEV.to_errno() {
            return Ok(None);
        }
        kernel::error::to_result(ret)?;
        Ok(core::ptr::NonNull::new(out).map(Self))
    }

    pub(crate) fn set_active(&self, active: bool) {
        // SAFETY: the reference returned by get is live until Drop.
        unsafe { asahi_clpc_gpu_set_active(self.0.as_ptr(), active) };
    }

    /// The cap's reduction level and its maximum (0 when uncapped).
    pub(crate) fn level(&self) -> (u32, u32) {
        let mut max_level: core::ffi::c_uint = 0;
        // SAFETY: the reference is live and `max_level` is writable.
        let level = unsafe { asahi_clpc_gpu_power_cap_level(self.0.as_ptr(), &mut max_level) };
        (level, max_level)
    }
}

impl Drop for ClpcCap {
    fn drop(&mut self) {
        // SAFETY: releases exactly the reference returned by get (clearing its activity).
        unsafe { asahi_clpc_gpu_put(self.0.as_ptr()) };
    }
}

/// The performance-state ceiling for the CLPC low-power GPU cap's reduction `level` of
/// `max_level` (`apple_clpc_gpu_power_cap_level()`): `top` at level 0 (no cap), state 1 (the
/// lowest powered state; state 0 is off) at `max_level`, evenly in between, rounded to the
/// nearest state. The same steps as the G16 backend's ceiling for that cap.
pub(crate) const fn clpc_ceiling(top: u32, level: u32, max_level: u32) -> u32 {
    let top = if top == 0 { 1 } else { top };
    if level == 0 || max_level == 0 {
        return top;
    }
    if level >= max_level {
        return 1;
    }
    let drop = (level * (top - 1) + max_level / 2) / max_level;
    if top - drop < 1 { 1 } else { top - drop }
}

#[kunit_tests(asahi_pmgr)]
mod tests {
    use super::*;
    use core::sync::atomic::AtomicU32;

    #[test]
    fn clpc_ceiling_steps_from_the_top_to_state_one() {
        // No cap, or a provider without levels: the top state, as the root sets it.
        assert_eq!(clpc_ceiling(8, 0, 6), 8);
        assert_eq!(clpc_ceiling(8, 3, 0), 8);
        // The nine-row T8112 table (top state 8): 7 states of headroom over 6 levels.
        let steps: [u32; 7] = core::array::from_fn(|level| clpc_ceiling(8, level as u32, 6));
        assert_eq!(steps, [8, 7, 6, 4, 3, 2, 1]);
        // Monotonic, never 0 (off) and never above the top, on every table size.
        for top in 1..=10 {
            let mut last = top;
            for level in 0..=8 {
                let ceiling = clpc_ceiling(top, level, 6);
                assert!(ceiling >= 1 && ceiling <= last);
                last = ceiling;
            }
            assert_eq!(clpc_ceiling(top, 6, 6), 1);
        }
        assert_eq!(clpc_ceiling(0, 0, 6), 1);
    }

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

}
