// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Dedicated receive work for the legacy firmware path.
//!
//! RTKit normally allocates a work item for every mailbox message. The legacy
//! GPU only sends a doorbell here, and the event ring itself is authoritative,
//! so one preallocated, coalescing driver work item is enough.

#[cfg(not(test))]
use core::{
    ptr::{self, NonNull},
    sync::atomic::{AtomicPtr, Ordering},
};
#[cfg(not(test))]
use kernel::{bindings, c_str, prelude::*, workqueue::Queue};

/// Fallback utilization minimum on homogeneous topologies, matching the
/// legacy fixed default and `drm/aurora`'s `WAIT_UTIL_MIN_BASE`.
pub(crate) const LEGACY_RX_UTIL_MIN_BASE: u32 = 512;

/// Kernel `SCHED_CAPACITY_SCALE` (maximum CPU capacity on the 0..1024 scale).
pub(crate) const SCHED_CAPACITY_SCALE: u32 = 1024;

/// Minimum `uclamp_min` floor that steers the legacy event-drain worker onto
/// top-capacity CPUs on asymmetric systems (`0 < max_non_top < top`) without
/// inflating the P-cluster DVFS floor above what placement requires.
///
/// Both `util_fits_cpu()` and `rt_task_fits_capacity()` compare `uclamp_min`
/// directly against CPU capacity with no margin, so `max_non_top + 1` makes
/// every non-top CPU a misfit while preserving maximum thermal headroom below
/// `top` and avoiding spurious OPP/CLPC bumps.
pub(crate) const fn top_cpu_util_min(max_non_top: u32, top: u32) -> u32 {
    if top == 0 || max_non_top == 0 || max_non_top >= top {
        return LEGACY_RX_UTIL_MIN_BASE;
    }
    let floor = max_non_top + 1;
    if floor > SCHED_CAPACITY_SCALE {
        SCHED_CAPACITY_SCALE
    } else {
        floor
    }
}

/// Resolves the effective `uclamp_min` floor from `legacy_rx_util_min`:
/// - `< 0` (`-1` default): automatic topology-derived floor via [`top_cpu_util_min`]
/// - `0`: disabled (caller skips `sched_setattr_nocheck`)
/// - `> 0`: explicit clamp in `1..=1024`
pub(crate) const fn resolve_util_min(param: i32, max_non_top: u32, top: u32) -> u32 {
    if param < 0 {
        top_cpu_util_min(max_non_top, top)
    } else if param == 0 {
        0
    } else if param as u32 > SCHED_CAPACITY_SCALE {
        SCHED_CAPACITY_SCALE
    } else {
        param as u32
    }
}

#[cfg(not(test))]
unsafe extern "C" {
    fn asahi_cpu_capacity_bounds(max_non_top_out: *mut u32, top_out: *mut u32);
    fn asahi_legacy_set_current_util_min(util_min: i32) -> i32;
}

#[cfg(not(test))]
fn cpu_capacity_bounds() -> (u32, u32) {
    let (mut max_non_top, mut top) = (0u32, 0u32);
    // SAFETY: Both out-pointers are valid stack variables and the C helper only
    // reads the per-CPU capacity table.
    unsafe { asahi_cpu_capacity_bounds(&mut max_non_top, &mut top) };
    (max_non_top, top)
}

#[cfg(not(test))]
static QUEUE: AtomicPtr<bindings::workqueue_struct> = AtomicPtr::new(ptr::null_mut());

/// Destroyed after platform-driver unregister has stopped every RTKit producer.
#[cfg(not(test))]
pub(crate) struct QueueOwner(NonNull<bindings::workqueue_struct>);

// SAFETY: QueueOwner only transfers ownership of a thread-safe kernel queue.
#[cfg(not(test))]
unsafe impl Send for QueueOwner {}
// SAFETY: The queue API synchronizes all accesses; destruction requires ownership.
#[cfg(not(test))]
unsafe impl Sync for QueueOwner {}

#[cfg(not(test))]
impl QueueOwner {
    pub(crate) fn new() -> Result<Self> {
        // SAFETY: The name is NUL terminated and contains no format specifiers.
        let raw = unsafe {
            bindings::alloc_workqueue_noprof(
                c_str!("aurora-legacy-rx").as_char_ptr(),
                bindings::wq_flags_WQ_UNBOUND
                    | bindings::wq_flags_WQ_HIGHPRI
                    | bindings::wq_flags_WQ_MEM_RECLAIM,
                1,
            )
        };
        let raw = NonNull::new(raw).ok_or(ENOMEM)?;
        if QUEUE
            .compare_exchange(
                ptr::null_mut(),
                raw.as_ptr(),
                Ordering::AcqRel,
                Ordering::Acquire,
            )
            .is_err()
        {
            // SAFETY: This fresh queue has never been published or used.
            unsafe { bindings::destroy_workqueue(raw.as_ptr()) };
            return Err(EBUSY);
        }
        Ok(Self(raw))
    }
}

#[cfg(not(test))]
fn teardown_queue(
    slot: &AtomicPtr<bindings::workqueue_struct>,
    raw: NonNull<bindings::workqueue_struct>,
    destroy: impl FnOnce(*mut bindings::workqueue_struct),
) {
    // Unpublish the queue before draining/destroying it so concurrent `get()`
    // callers can never observe a pointer to a destroyed `workqueue_struct`.
    slot.store(ptr::null_mut(), Ordering::Release);
    destroy(raw.as_ptr());
}

#[cfg(not(test))]
impl Drop for QueueOwner {
    fn drop(&mut self) {
        teardown_queue(&QUEUE, self.0, |wq| {
            // SAFETY: Registration has already been dropped, so no callback can
            // enqueue after this drain begins; `wq` was created in `new()`.
            unsafe { bindings::destroy_workqueue(wq) };
        });
    }
}

#[cfg(not(test))]
pub(crate) fn get() -> Option<&'static Queue> {
    let raw = QUEUE.load(Ordering::Acquire);
    if raw.is_null() {
        None
    } else {
        // SAFETY: QueueOwner retains the allocation until driver unregister has
        // joined the callback producers and drained this queue.
        Some(unsafe { Queue::from_raw(raw) })
    }
}

/// A scoped capacity request for the shared unbound worker executing RX work.
/// Resetting it before returning prevents the hint leaking to unrelated work.
#[cfg(not(test))]
pub(crate) struct UtilMinGuard(bool);

#[cfg(not(test))]
impl UtilMinGuard {
    pub(crate) fn new(value: i32) -> Self {
        if !cfg!(CONFIG_UCLAMP_TASK) {
            return Self(false);
        }
        let util_min = if value < 0 {
            let (max_non_top, top) = cpu_capacity_bounds();
            resolve_util_min(value, max_non_top, top)
        } else {
            resolve_util_min(value, 0, 0)
        };
        if util_min == 0 {
            return Self(false);
        }
        Self(Self::set(util_min as i32))
    }

    fn set(value: i32) -> bool {
        // SAFETY: The helper changes only current's utilization clamp and
        // accepts either 0..1024 or -1 to restore the default.
        unsafe { asahi_legacy_set_current_util_min(value) == 0 }
    }
}

#[cfg(not(test))]
impl Drop for UtilMinGuard {
    fn drop(&mut self) {
        if self.0 {
            // -1 restores the task's default clamp, matching the mailbox RX
            // hint contract.
            let _ = Self::set(-1);
        }
    }
}

#[cfg_attr(not(test), kernel::macros::kunit_tests(asahi_legacy_rx))]
mod tests {
    use super::*;

    #[cfg(not(test))]
    #[test]
    fn teardown_unpublishes_queue_before_destroy() {
        let mut sentinel = 0u8;
        let raw = NonNull::new(ptr::from_mut(&mut sentinel).cast::<bindings::workqueue_struct>())
            .unwrap();
        let slot = AtomicPtr::new(raw.as_ptr());
        let mut destroyed = ptr::null_mut();
        let mut slot_was_null_during_destroy = false;

        teardown_queue(&slot, raw, |wq| {
            slot_was_null_during_destroy = slot.load(Ordering::Acquire).is_null();
            destroyed = wq;
        });

        assert!(slot_was_null_during_destroy);
        assert!(slot.load(Ordering::Acquire).is_null());
        assert_eq!(destroyed, raw.as_ptr());
    }

    #[test]
    fn top_cpu_util_min_topologies() {
        for (non_top, top) in [(0, 1024), (0, 0), (1024, 1024), (512, 512), (1024, 512)] {
            assert_eq!(top_cpu_util_min(non_top, top), LEGACY_RX_UTIL_MIN_BASE);
        }

        // Apple Silicon asymmetric topologies (M1/M2/M3/M4/M5 families plus bounds).
        for (non_top, top, expected) in [
            (1, 1024, 2),
            (383, 1024, 384),
            (443, 1024, 444),
            (456, 1024, 457),
            (459, 1024, 460),
            (510, 1024, 511),
            (511, 1024, 512),
            (512, 1024, 513),
            (522, 1024, 523),
            (524, 1024, 525),
            (544, 1024, 545),
            (576, 1024, 577),
            (794, 1024, 795),
            (1023, 1024, 1024),
            (300, 500, 301),
            (1500, 2000, SCHED_CAPACITY_SCALE),
        ] {
            let floor = top_cpu_util_min(non_top, top);
            assert_eq!(floor, expected);
            assert!(floor <= SCHED_CAPACITY_SCALE);
            if non_top < SCHED_CAPACITY_SCALE {
                assert!(floor > non_top);
                assert!(floor <= top);
            }
        }

        // M1 (t8103 459/1024, t600x 456/1024) stays strictly above E-cores and
        // below the 50% CLPC quartile boundary (512).
        assert!(top_cpu_util_min(459, 1024) < LEGACY_RX_UTIL_MIN_BASE);
        assert!(top_cpu_util_min(456, 1024) < LEGACY_RX_UTIL_MIN_BASE);
        // M2 (t8112 524/1024) rises above E-cores instead of stalling at 512.
        assert!(top_cpu_util_min(524, 1024) > 524);
    }

    #[test]
    fn resolve_util_min_modes() {
        // Auto (< 0) tracks asymmetric topologies and falls back to 512 on homogeneous.
        assert_eq!(resolve_util_min(-1, 459, 1024), 460);
        assert_eq!(resolve_util_min(-1, 456, 1024), 457);
        assert_eq!(resolve_util_min(-1, 524, 1024), 525);
        assert_eq!(resolve_util_min(-1, 0, 1024), LEGACY_RX_UTIL_MIN_BASE);
        assert_eq!(resolve_util_min(-1, 1024, 1024), LEGACY_RX_UTIL_MIN_BASE);
        assert_eq!(resolve_util_min(i32::MIN, 459, 1024), 460);

        // Zero disables the clamp regardless of topology.
        assert_eq!(resolve_util_min(0, 459, 1024), 0);
        assert_eq!(resolve_util_min(0, 0, 1024), 0);

        // Positive values act as explicit overrides clamped to SCHED_CAPACITY_SCALE.
        assert_eq!(resolve_util_min(1, 459, 1024), 1);
        assert_eq!(resolve_util_min(512, 459, 1024), 512);
        assert_eq!(resolve_util_min(1024, 459, 1024), 1024);
        assert_eq!(resolve_util_min(2048, 459, 1024), SCHED_CAPACITY_SCALE);
        assert_eq!(resolve_util_min(i32::MAX, 459, 1024), SCHED_CAPACITY_SCALE);
    }

    #[cfg(not(test))]
    #[test]
    fn live_cpu_capacity_bounds() {
        let (non_top, top) = cpu_capacity_bounds();
        let live = top_cpu_util_min(non_top, top);
        assert!(top <= SCHED_CAPACITY_SCALE);
        assert!(non_top <= top);
        if non_top > 0 && non_top < top {
            assert_eq!(live, non_top + 1);
            assert!(live > non_top);
            assert!(live <= top);
        } else {
            assert_eq!(live, LEGACY_RX_UTIL_MIN_BASE);
        }
    }
}
