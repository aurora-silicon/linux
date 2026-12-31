// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Thermal cooling device wrapper for legacy (12.x/13.x) Apple AGX GPUs.
//!
//! Binds the GPU into thermal zones (including `power_allocator` via OPP power
//! tables) so passive-cooled Macs can share die thermal headroom between CPU
//! clusters and the GPU.

use core::ptr::NonNull;
use kernel::{
    device,
    prelude::*, //
};

use crate::hw::PwrConfig;

const MAX_PSTATES: usize = 16;

unsafe extern "C" {
    fn asahi_legacy_cooling_create(
        dev: *mut core::ffi::c_void,
        base_pstate: u32,
        top_pstate: u32,
        power_mw: *const u32,
        nr_pstates: u32,
    ) -> *mut core::ffi::c_void;
    fn asahi_legacy_cooling_register(cooling: *mut core::ffi::c_void) -> core::ffi::c_int;
    fn asahi_legacy_cooling_unregister(cooling: *mut core::ffi::c_void);
    fn asahi_legacy_cooling_free(cooling: *mut core::ffi::c_void);
    fn asahi_legacy_cooling_ceiling(cooling: *const core::ffi::c_void) -> u32;
    fn asahi_legacy_cooling_set_active(cooling: *mut core::ffi::c_void, active: bool);
    fn asahi_legacy_cooling_set_pstate(cooling: *mut core::ffi::c_void, pstate: u32);
    fn asahi_legacy_cooling_set_util(cooling: *mut core::ffi::c_void, util_pct: u32);
    fn asahi_legacy_cooling_clear_load(cooling: *mut core::ffi::c_void);
}

/// Thermal cooling device handle owned by a legacy `GpuManager`.
///
/// The backing C state outlives thermal unregistration so [`Self::unregister`]
/// can detach sysfs/thermal-zone callbacks during `shutdown()` even when a
/// retained manager stays pinned until reboot.
pub(crate) struct ThermalCooling(NonNull<core::ffi::c_void>);

// SAFETY: The C state serializes registration/unregistration with a dedicated
// mutex and handles every runtime thermal callback with lockless atomics and
// its leaf sample spinlock.
unsafe impl Send for ThermalCooling {}
// SAFETY: As above; shared references only invoke synchronized C helpers.
unsafe impl Sync for ThermalCooling {}

impl ThermalCooling {
    /// Allocates the cooling state for `dev` from `pwr`'s OPP table without
    /// registering it with the thermal core yet.
    pub(crate) fn new(dev: &device::Device, pwr: &PwrConfig) -> Option<Self> {
        let count = pwr.perf_states.len().min(MAX_PSTATES);
        let mut power_mw = [0u32; MAX_PSTATES];
        for (dst, st) in power_mw.iter_mut().zip(pwr.perf_states.iter().take(count)) {
            *dst = st.pwr_mw;
        }
        // SAFETY: `dev` is a live platform device and `power_mw` holds `count`
        // readable u32 entries for the duration of the call.
        let ptr = unsafe {
            asahi_legacy_cooling_create(
                dev.as_raw().cast(),
                pwr.perf_base_pstate,
                pwr.perf_max_pstate,
                power_mw.as_ptr(),
                count as u32,
            )
        };
        NonNull::new(ptr).map(Self)
    }

    /// Exposes the cooling device to the thermal framework.
    pub(crate) fn register(&self) -> Result {
        // SAFETY: `self.0` stays allocated until `Drop`.
        kernel::error::to_result(unsafe { asahi_legacy_cooling_register(self.0.as_ptr()) })
    }

    /// Detaches the cooling device from the thermal framework (idempotent).
    pub(crate) fn unregister(&self) {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_unregister(self.0.as_ptr()) };
    }

    /// Returns the thermal-requested P-state ceiling (`base_pstate..=top_pstate`).
    pub(crate) fn ceiling_pstate(&self) -> u32 {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_ceiling(self.0.as_ptr()) }
    }

    /// Reports whether GPU work is currently executing on hardware.
    pub(crate) fn set_active(&self, active: bool) {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_set_active(self.0.as_ptr(), active) };
    }

    /// Records the latest firmware-reported GPU performance state.
    pub(crate) fn set_pstate(&self, pstate: u32) {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_set_pstate(self.0.as_ptr(), pstate) };
    }

    /// Records the latest firmware-reported GPU utilization percentage (0..=100).
    pub(crate) fn set_util(&self, util_pct: u32) {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_set_util(self.0.as_ptr(), util_pct) };
    }

    /// Clears cached activity/utilization across system sleep transitions.
    pub(crate) fn clear_load(&self) {
        // SAFETY: `self.0` stays allocated until `Drop`.
        unsafe { asahi_legacy_cooling_clear_load(self.0.as_ptr()) };
    }
}

impl Drop for ThermalCooling {
    fn drop(&mut self) {
        // SAFETY: `self.0` was allocated by `asahi_legacy_cooling_create` and
        // is freed exactly once here after unregistering any live cdev.
        unsafe { asahi_legacy_cooling_free(self.0.as_ptr()) };
    }
}

/// Combines optional CLPC and thermal-cooling P-state ceilings, returning the
/// stricter limit clamped to `[base, top]`, or `None` when neither controller
/// is attached.
pub(crate) const fn effective_ceiling_pstate(
    base: u32,
    top: u32,
    clpc: Option<u32>,
    cooling: Option<u32>,
) -> Option<u32> {
    let raw = match (clpc, cooling) {
        (None, None) => return None,
        (Some(a), None) => a,
        (None, Some(b)) => b,
        (Some(a), Some(b)) => {
            if a < b {
                a
            } else {
                b
            }
        }
    };
    let floor = if base < 1 { 1 } else { base };
    let ceil = if top < floor { floor } else { top };
    let clamped = if raw < floor {
        floor
    } else if raw > ceil {
        ceil
    } else {
        raw
    };
    Some(clamped)
}

#[kunit_tests(asahi_cooling)]
mod tests {
    use super::*;

    #[test]
    fn effective_ceiling_combines_clpc_and_thermal_strictly() {
        assert_eq!(effective_ceiling_pstate(1, 6, None, None), None);
        assert_eq!(effective_ceiling_pstate(1, 6, Some(4), None), Some(4));
        assert_eq!(effective_ceiling_pstate(1, 6, None, Some(3)), Some(3));
        assert_eq!(effective_ceiling_pstate(1, 6, Some(5), Some(3)), Some(3));
        assert_eq!(effective_ceiling_pstate(1, 6, Some(2), Some(4)), Some(2));
        assert_eq!(effective_ceiling_pstate(1, 6, Some(0), Some(6)), Some(1));
        assert_eq!(effective_ceiling_pstate(2, 6, Some(1), Some(9)), Some(2));
        assert_eq!(effective_ceiling_pstate(1, 6, Some(9), Some(8)), Some(6));
    }

    #[test]
    fn c_helpers_handle_null_safely() {
        let power = [0u32, 3817, 5120, 7484, 11760, 17127, 19551];
        // SAFETY: Passing NULL verifies defensive argument guards in C.
        unsafe {
            assert!(asahi_legacy_cooling_create(
                core::ptr::null_mut(),
                1,
                6,
                power.as_ptr(),
                power.len() as u32,
            )
            .is_null());
            assert_eq!(asahi_legacy_cooling_register(core::ptr::null_mut()), 0);
            assert_eq!(asahi_legacy_cooling_ceiling(core::ptr::null()), 0);
            asahi_legacy_cooling_set_active(core::ptr::null_mut(), true);
            asahi_legacy_cooling_set_pstate(core::ptr::null_mut(), 3);
            asahi_legacy_cooling_set_util(core::ptr::null_mut(), 50);
            asahi_legacy_cooling_clear_load(core::ptr::null_mut());
            asahi_legacy_cooling_unregister(core::ptr::null_mut());
            asahi_legacy_cooling_free(core::ptr::null_mut());
        }
    }
}
