// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Dedicated receive work for the legacy firmware path.
//!
//! RTKit normally allocates a work item for every mailbox message. The legacy
//! GPU only sends a doorbell here, and the event ring itself is authoritative,
//! so one preallocated, coalescing driver work item is enough.

use core::sync::atomic::{AtomicU64, Ordering};
#[cfg(not(test))]
use core::{
    ptr::{self, NonNull},
    sync::atomic::AtomicPtr,
};
#[cfg(not(test))]
use kernel::{
    bindings, c_str,
    prelude::*,
    time::{ClockId, Monotonic},
    workqueue::Queue,
};

/// Fallback utilization minimum on homogeneous topologies, matching the
/// legacy fixed default and `drm/aurora`'s `WAIT_UTIL_MIN_BASE`.
pub(crate) const LEGACY_RX_UTIL_MIN_BASE: u32 = 512;

/// Kernel `SCHED_CAPACITY_SCALE` (maximum CPU capacity on the 0..1024 scale).
pub(crate) const SCHED_CAPACITY_SCALE: u32 = 1024;

/// Matches `ASAHI_CLPC_PROFILE_LOW_POWER` / `ASAHI_CLPC_PROFILE_PERFORMANCE`
/// in `g17/clpc.h`.
const CLPC_PROFILE_LOW_POWER: u32 = 1;
const CLPC_PROFILE_PERFORMANCE: u32 = 2;

/// Active platform profile mirrored from Apple CLPC (`asahi_clpc_active_profile`).
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum PowerProfile {
    Balanced,
    LowPower,
    Performance,
}

impl PowerProfile {
    pub(crate) const fn from_raw(raw: u32) -> Self {
        match raw {
            CLPC_PROFILE_LOW_POWER => Self::LowPower,
            CLPC_PROFILE_PERFORMANCE => Self::Performance,
            _ => Self::Balanced,
        }
    }
}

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

/// Resolves the effective `uclamp_min` floor for `legacy_rx` given the module
/// parameter, active platform profile, and whether a client is currently in a
/// back-to-back submission burst:
/// - `param >= 0`: explicit override (`0` disables, `1..=1024` clamps directly)
/// - `param < 0` (`-1` default, auto):
///   - `LowPower`: `0` (drain RX completions on E-cores)
///   - `Balanced`: [`top_cpu_util_min`] while `burst_active`, else `0`
///   - `Performance`: unconditional [`top_cpu_util_min`]
pub(crate) const fn resolve_util_min_for_profile(
    param: i32,
    profile: PowerProfile,
    burst_active: bool,
    max_non_top: u32,
    top: u32,
) -> u32 {
    if param >= 0 {
        return resolve_util_min(param, max_non_top, top);
    }
    match profile {
        PowerProfile::LowPower => 0,
        PowerProfile::Balanced => {
            if burst_active {
                top_cpu_util_min(max_non_top, top)
            } else {
                0
            }
        }
        PowerProfile::Performance => top_cpu_util_min(max_non_top, top),
    }
}

/// Lockless monotonic deadline tracking whether any client has armed a
/// back-to-back submission burst (`WaitHint`).
///
/// Paced clients (e.g. 60/120 Hz video or compositors) never extend this
/// deadline, leaving `aurora-legacy-rx` at `uclamp_min = 0` on E-cores without
/// waking the P-cluster.
pub(crate) struct RxPace {
    until_ns: AtomicU64,
}

impl RxPace {
    pub(crate) const fn new() -> Self {
        Self {
            until_ns: AtomicU64::new(0),
        }
    }

    /// Monotonically extends the active burst deadline to at least `deadline_ns`.
    pub(crate) fn extend_until(&self, deadline_ns: u64) {
        if deadline_ns != 0 {
            self.until_ns.fetch_max(deadline_ns, Ordering::Relaxed);
        }
    }

    /// Returns `true` if a burst deadline is active at `now_ns`, lazily
    /// clearing an expired deadline via CAS so steady paced workloads avoid
    /// reading the monotonic clock on subsequent wakeups.
    pub(crate) fn is_armed_at(&self, now_ns: u64) -> bool {
        let until = self.until_ns.load(Ordering::Relaxed);
        if until == 0 {
            return false;
        }
        if now_ns <= until {
            return true;
        }
        let _ = self
            .until_ns
            .compare_exchange(until, 0, Ordering::Relaxed, Ordering::Relaxed);
        false
    }

    fn is_armed_with(&self, now_ns: impl FnOnce() -> u64) -> bool {
        if self.until_ns.load(Ordering::Relaxed) == 0 {
            return false;
        }
        self.is_armed_at(now_ns())
    }
}

/// Scoped `uclamp_min` controller with injectable hooks so both KUnit and host
/// tests verify `CONFIG_UCLAMP_TASK`, profile, pace, and rollback behavior.
struct UtilMinScope<F: FnMut(i32) -> bool> {
    active: bool,
    set_fn: F,
}

impl<F: FnMut(i32) -> bool> UtilMinScope<F> {
    fn resolve_and_apply(
        uclamp_enabled: bool,
        param: i32,
        profile: PowerProfile,
        pace: &RxPace,
        now_ns: impl FnOnce() -> u64,
        bounds: impl FnOnce() -> (u32, u32),
        set_fn: &mut F,
    ) -> bool {
        if !uclamp_enabled {
            return false;
        }
        let util_min = if param >= 0 {
            resolve_util_min(param, 0, 0)
        } else {
            let burst_active = match profile {
                PowerProfile::LowPower => return false,
                PowerProfile::Balanced => {
                    if !pace.is_armed_with(now_ns) {
                        return false;
                    }
                    true
                }
                PowerProfile::Performance => false,
            };
            let (max_non_top, top) = bounds();
            resolve_util_min_for_profile(param, profile, burst_active, max_non_top, top)
        };
        if util_min == 0 {
            return false;
        }
        set_fn(util_min as i32)
    }

    fn enter(
        uclamp_enabled: bool,
        param: i32,
        profile: PowerProfile,
        pace: &RxPace,
        now_ns: impl FnOnce() -> u64,
        bounds: impl FnOnce() -> (u32, u32),
        mut set_fn: F,
    ) -> Self {
        let active = Self::resolve_and_apply(
            uclamp_enabled,
            param,
            profile,
            pace,
            now_ns,
            bounds,
            &mut set_fn,
        );
        Self { active, set_fn }
    }

    fn maybe_raise(
        &mut self,
        uclamp_enabled: bool,
        param: i32,
        profile: PowerProfile,
        pace: &RxPace,
        now_ns: impl FnOnce() -> u64,
        bounds: impl FnOnce() -> (u32, u32),
    ) {
        if self.active {
            return;
        }
        self.active = Self::resolve_and_apply(
            uclamp_enabled,
            param,
            profile,
            pace,
            now_ns,
            bounds,
            &mut self.set_fn,
        );
    }
}

impl<F: FnMut(i32) -> bool> Drop for UtilMinScope<F> {
    fn drop(&mut self) {
        if self.active {
            // -1 restores the task's default clamp, matching the mailbox RX
            // hint contract.
            let _ = (self.set_fn)(-1);
        }
    }
}

#[cfg(not(test))]
unsafe extern "C" {
    fn asahi_clpc_active_profile() -> u32;
    fn asahi_cpu_capacity_bounds(max_non_top_out: *mut u32, top_out: *mut u32);
    fn asahi_legacy_set_current_util_min(util_min: i32) -> i32;
}

#[cfg(not(test))]
fn active_profile() -> PowerProfile {
    // SAFETY: Lockless read of the active CLPC platform profile.
    PowerProfile::from_raw(unsafe { asahi_clpc_active_profile() })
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
pub(crate) struct UtilMinGuard(UtilMinScope<fn(i32) -> bool>);

#[cfg(not(test))]
impl UtilMinGuard {
    pub(crate) fn new(value: i32, pace: &RxPace) -> Self {
        let profile = if cfg!(CONFIG_UCLAMP_TASK) && value < 0 {
            active_profile()
        } else {
            PowerProfile::Balanced
        };
        Self(UtilMinScope::enter(
            cfg!(CONFIG_UCLAMP_TASK),
            value,
            profile,
            pace,
            || <Monotonic as ClockId>::ktime_get() as u64,
            cpu_capacity_bounds,
            Self::set,
        ))
    }

    /// Raises the clamp mid-loop if the worker entered unarmed and a client
    /// armed a burst before the drain loop completed.
    pub(crate) fn maybe_raise(&mut self, value: i32, pace: &RxPace) {
        if self.0.active || !cfg!(CONFIG_UCLAMP_TASK) {
            return;
        }
        let profile = if value < 0 {
            active_profile()
        } else {
            PowerProfile::Balanced
        };
        self.0.maybe_raise(
            cfg!(CONFIG_UCLAMP_TASK),
            value,
            profile,
            pace,
            || <Monotonic as ClockId>::ktime_get() as u64,
            cpu_capacity_bounds,
        );
    }

    fn set(value: i32) -> bool {
        // SAFETY: The helper changes only current's utilization clamp and
        // accepts either 0..1024 or -1 to restore the default.
        unsafe { asahi_legacy_set_current_util_min(value) == 0 }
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

    #[test]
    fn power_profile_from_raw_and_resolve_matrix() {
        assert_eq!(PowerProfile::from_raw(0), PowerProfile::Balanced);
        assert_eq!(
            PowerProfile::from_raw(CLPC_PROFILE_LOW_POWER),
            PowerProfile::LowPower
        );
        assert_eq!(
            PowerProfile::from_raw(CLPC_PROFILE_PERFORMANCE),
            PowerProfile::Performance
        );
        assert_eq!(PowerProfile::from_raw(99), PowerProfile::Balanced);

        // Auto (-1): low-power stays 0 even during bursts.
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::LowPower, false, 459, 1024),
            0
        );
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::LowPower, true, 459, 1024),
            0
        );

        // Auto (-1): balanced is 0 for paced work, max_non_top + 1 during bursts.
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Balanced, false, 459, 1024),
            0
        );
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Balanced, true, 459, 1024),
            460
        );
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Balanced, true, 524, 1024),
            525
        );
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Balanced, true, 0, 1024),
            LEGACY_RX_UTIL_MIN_BASE
        );

        // Auto (-1): performance always applies top_cpu_util_min regardless of pace.
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Performance, false, 459, 1024),
            460
        );
        assert_eq!(
            resolve_util_min_for_profile(-1, PowerProfile::Performance, true, 459, 1024),
            460
        );
        assert_eq!(
            resolve_util_min_for_profile(i32::MIN, PowerProfile::Performance, false, 456, 1024),
            457
        );

        // Explicit module parameter >= 0 always overrides profile and pace.
        for profile in [
            PowerProfile::LowPower,
            PowerProfile::Balanced,
            PowerProfile::Performance,
        ] {
            for burst in [false, true] {
                assert_eq!(
                    resolve_util_min_for_profile(0, profile, burst, 459, 1024),
                    0
                );
                assert_eq!(
                    resolve_util_min_for_profile(512, profile, burst, 459, 1024),
                    512
                );
                assert_eq!(
                    resolve_util_min_for_profile(2048, profile, burst, 459, 1024),
                    SCHED_CAPACITY_SCALE
                );
            }
        }
    }

    #[test]
    fn rx_pace_monotonic_deadline_and_lazy_expiry() {
        const MS: u64 = 1_000_000;
        let pace = RxPace::new();

        // Initially unarmed: is_armed_with must not even read the clock.
        let mut clock_reads = 0u32;
        assert!(!pace.is_armed_with(|| {
            clock_reads += 1;
            10 * MS
        }));
        assert_eq!(clock_reads, 0);

        // Zero deadline is a no-op.
        pace.extend_until(0);
        assert!(!pace.is_armed_at(10 * MS));

        // Arming to 28 ms stays armed through 28 ms, ignores smaller stale deadlines.
        pace.extend_until(28 * MS);
        pace.extend_until(20 * MS);
        assert_eq!(pace.until_ns.load(Ordering::Relaxed), 28 * MS);
        assert!(pace.is_armed_at(20 * MS));
        assert!(pace.is_armed_at(28 * MS));

        // Past 28 ms expires and lazily resets until_ns to 0 so later wakeups skip clock reads.
        assert!(!pace.is_armed_at(28 * MS + 1));
        assert_eq!(pace.until_ns.load(Ordering::Relaxed), 0);
        assert!(!pace.is_armed_with(|| {
            clock_reads += 1;
            40 * MS
        }));
        assert_eq!(clock_reads, 0);

        // Re-arming after expiry works cleanly.
        pace.extend_until(50 * MS);
        assert!(pace.is_armed_at(45 * MS));
    }

    #[test]
    fn util_min_scope_uclamp_profile_pace_and_overrides() {
        const MS: u64 = 1_000_000;
        let pace = RxPace::new();

        // CONFIG_UCLAMP_TASK=n: skips clock, bounds, and setter even for explicit overrides.
        let (mut clocks, mut bounds, mut calls) = (0u32, 0u32, [0i32; 4]);
        let mut n = 0usize;
        {
            let mut scope = UtilMinScope::enter(
                false,
                512,
                PowerProfile::Performance,
                &pace,
                || {
                    clocks += 1;
                    10 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
            scope.maybe_raise(
                false,
                512,
                PowerProfile::Performance,
                &pace,
                || {
                    clocks += 1;
                    11 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
            );
        }
        assert_eq!((clocks, bounds, n), (0, 0, 0));

        // Balanced + unarmed pace: zero clock, bounds, or setter calls.
        {
            let _scope = UtilMinScope::enter(
                true,
                -1,
                PowerProfile::Balanced,
                &pace,
                || {
                    clocks += 1;
                    10 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
        }
        assert_eq!((clocks, bounds, n), (0, 0, 0));

        // Low-power + armed pace: still zero clock, bounds, or setter calls.
        pace.extend_until(28 * MS);
        {
            let _scope = UtilMinScope::enter(
                true,
                -1,
                PowerProfile::LowPower,
                &pace,
                || {
                    clocks += 1;
                    20 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
        }
        assert_eq!((clocks, bounds, n), (0, 0, 0));

        // Balanced + mid-loop burst arming via maybe_raise: upgrades once and restores once.
        let pace2 = RxPace::new();
        {
            let mut scope = UtilMinScope::enter(
                true,
                -1,
                PowerProfile::Balanced,
                &pace2,
                || {
                    clocks += 1;
                    20 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
            assert!(!scope.active);
            pace2.extend_until(28 * MS);
            scope.maybe_raise(
                true,
                -1,
                PowerProfile::Balanced,
                &pace2,
                || {
                    clocks += 1;
                    21 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
            );
            assert!(scope.active);
            // Already active: second maybe_raise is a no-op.
            scope.maybe_raise(
                true,
                -1,
                PowerProfile::Balanced,
                &pace2,
                || {
                    clocks += 1;
                    22 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
            );
        }
        assert_eq!(clocks, 1);
        assert_eq!(bounds, 1);
        assert_eq!(n, 2);
        assert_eq!(&calls[..n], &[460, -1]);

        // Performance + unarmed pace: sets floor unconditionally without reading clock.
        let (mut clocks, mut bounds, mut n) = (0u32, 0u32, 0usize);
        {
            let _scope = UtilMinScope::enter(
                true,
                -1,
                PowerProfile::Performance,
                &RxPace::new(),
                || {
                    clocks += 1;
                    20 * MS
                },
                || {
                    bounds += 1;
                    (459, 1024)
                },
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
        }
        assert_eq!((clocks, bounds, n), (0, 1, 2));
        assert_eq!(&calls[..n], &[460, -1]);

        // Explicit positive override beats LowPower; failed setter does not call restore.
        let mut n = 0usize;
        {
            let _scope = UtilMinScope::enter(
                true,
                512,
                PowerProfile::LowPower,
                &RxPace::new(),
                || 0,
                || (459, 1024),
                |v| {
                    calls[n] = v;
                    n += 1;
                    true
                },
            );
        }
        assert_eq!(n, 2);
        assert_eq!(&calls[..n], &[512, -1]);

        let mut n = 0usize;
        {
            let _scope = UtilMinScope::enter(
                true,
                512,
                PowerProfile::Performance,
                &RxPace::new(),
                || 0,
                || (459, 1024),
                |v| {
                    calls[n] = v;
                    n += 1;
                    false
                },
            );
        }
        assert_eq!(n, 1);
        assert_eq!(&calls[..n], &[512]);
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
