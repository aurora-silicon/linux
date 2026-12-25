// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Whether the memory controller has system level cache allocation on.

unsafe extern "C" {
    fn asahi_g17_slc_enabled() -> bool;
}

/// Whether system level cache allocation is on now. It comes on once the devices that took
/// over DMA from the boot loader are bound, and is off before that, across a deep sleep, and
/// without the cache controller driver.
pub(crate) fn enabled() -> bool {
    // SAFETY: The helper only reads an atomic counter.
    unsafe { asahi_g17_slc_enabled() }
}
