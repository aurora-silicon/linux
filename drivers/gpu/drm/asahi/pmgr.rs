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
use kernel::prelude::*;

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

}
