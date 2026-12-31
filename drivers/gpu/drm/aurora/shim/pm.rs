// SPDX-License-Identifier: GPL-2.0-only

//! Power domains, system sleep, and Stage A controlled warm restart.

#[cfg(CONFIG_APPLE_PMP_REPORT)]
use core::sync::atomic::AtomicBool;
use core::sync::atomic::{compiler_fence, Ordering};

use kernel::bindings;
use kernel::device::Device;
use kernel::error::{from_err_ptr, to_result, Result};
use kernel::ffi::{c_int, c_ulong, c_void};
use kernel::prelude::*;

use crate::shim::AppleMbox;
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
use crate::sleep::{SLEEP_F_COMMIT_RAISES, SLEEP_F_IDLE_OFF, SLEEP_F_PREPARE_DISABLE_AUTO};
use crate::sleep::{
    SLEEP_F_BUSY_TOLERANT_LOWER, SLEEP_F_CLASSIC, SLEEP_F_COMMIT_SRAM, SLEEP_F_DUAL_ASC,
    SLEEP_F_FABRIC_BRIDGE, SLEEP_F_STRICT_RAISE_POLL,
};

const MAX_PDS: usize = 8;

#[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
const PS_RESET_MASK: u32 = (1 << 31) | (0x7 << 10);
const PS_AUTO_ENABLE: u32 = 1 << 28;
const PS_AUTO_SHIFT: u32 = 24;
const PS_AUTO: u32 = 0xf << PS_AUTO_SHIFT;
const PS_MIN_SHIFT: u32 = 16;
const PS_MIN: u32 = 0xf << PS_MIN_SHIFT;
const PS_BUSY: u32 = 1 << 11;
const PS_FLAGS: u32 = 0x3 << 8;
const PS_ACTUAL_SHIFT: u32 = 4;
const PS_ACTUAL: u32 = 0xf << PS_ACTUAL_SHIFT;
const PS_TARGET_SHIFT: u32 = 0;
const PS_TARGET: u32 = 0xf << PS_TARGET_SHIFT;
const PS_ACTIVE: u32 = 0xf;

const PS_POLL_US: u64 = 100;
const PS_BUSY_SETTLE_US: u64 = 1000;
const PS_TIMEOUT_US: u64 = 50_000;
const ASC_CPU_CONTROL: usize = 0x44;
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
const ASC_CPU_STATUS: usize = 0x4;
const ASC_CPU_RUN: u32 = 1 << 4;
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
const MBOX_RECV_STOPPED: u32 = 1 << 1;
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
const MBOX_STOP_TIMEOUT_US: u64 = 10_000;

#[inline]
const fn field_get(mask: u32, shift: u32, val: u32) -> u32 {
    (val & mask) >> shift
}

#[inline]
const fn field_prep(mask: u32, shift: u32, val: u32) -> u32 {
    (val << shift) & mask
}

#[repr(C)]
#[derive(Clone, Copy)]
pub(crate) struct SleepPeer {
    pub(crate) rtk: *mut bindings::apple_rtkit,
    pub(crate) mbox: *mut AppleMbox,
}

/// Owned reference to a `struct device_node`, released with `of_node_put()` on drop.
struct OfNode(*mut bindings::device_node);

impl OfNode {
    /// Parses phandle at `index` of `prop` on `np`, returning an owned reference if present.
    fn parse_phandle(np: *const bindings::device_node, prop: &CStr, index: c_int) -> Option<Self> {
        if np.is_null() {
            return None;
        }
        // SAFETY: `np` is a valid device_node pointer and `prop` is NUL-terminated.
        let p = unsafe { bindings::of_parse_phandle(np, prop.as_char_ptr(), index) };
        if p.is_null() {
            None
        } else {
            Some(Self(p))
        }
    }

    #[inline]
    fn as_ptr(&self) -> *mut bindings::device_node {
        self.0
    }

    #[inline]
    fn parent(&self) -> *mut bindings::device_node {
        // SAFETY: `self.0` holds a live device_node reference.
        unsafe { (*self.0).parent }
    }

    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    #[inline]
    fn into_raw(self) -> *mut bindings::device_node {
        let p = self.0;
        core::mem::forget(self);
        p
    }
}

impl Drop for OfNode {
    fn drop(&mut self) {
        if !self.0.is_null() {
            // SAFETY: `self.0` holds a reference obtained from `of_parse_phandle`.
            unsafe { bindings::of_node_put(self.0) };
        }
    }
}

#[inline]
fn of_count_phandle_with_args(
    np: *const bindings::device_node,
    list_name: &CStr,
    cells_name: &CStr,
) -> i32 {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer; both names are NUL-terminated.
        unsafe {
            bindings::of_count_phandle_with_args(
                np,
                list_name.as_char_ptr(),
                cells_name.as_char_ptr(),
            )
        }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, list_name, cells_name);
        -(bindings::ENOSYS as i32)
    }
}

#[inline]
fn of_property_read_u32(np: *const bindings::device_node, prop: &CStr, out: &mut u32) -> i32 {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer; `prop` is NUL-terminated and
        // `out` points to a single writable `u32`.
        let ret = unsafe {
            bindings::of_property_read_variable_u32_array(np, prop.as_char_ptr(), out, 1, 0)
        };
        if ret >= 0 {
            0
        } else {
            ret
        }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, prop, out);
        -(bindings::ENOSYS as i32)
    }
}

#[inline]
fn of_device_is_compatible(np: *const bindings::device_node, compat: &CStr) -> bool {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer; `compat` is NUL-terminated.
        unsafe { bindings::of_device_is_compatible(np, compat.as_char_ptr()) != 0 }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, compat);
        false
    }
}

#[inline]
fn of_device_is_available(np: *const bindings::device_node) -> bool {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer.
        unsafe { bindings::of_device_is_available(np) }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = np;
        false
    }
}

#[inline]
fn of_property_match_string(
    np: *const bindings::device_node,
    prop: &CStr,
    string: &CStr,
) -> i32 {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer; both strings are NUL-terminated.
        unsafe { bindings::of_property_match_string(np, prop.as_char_ptr(), string.as_char_ptr()) }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, prop, string);
        -(bindings::ENOSYS as i32)
    }
}

#[inline]
fn of_property_present(np: *const bindings::device_node, prop: &CStr) -> bool {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is null or a valid device_node pointer; `prop` is NUL-terminated.
        !unsafe { bindings::of_find_property(np, prop.as_char_ptr(), core::ptr::null_mut()) }
            .is_null()
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, prop);
        false
    }
}

#[inline]
fn of_address_to_resource(
    np: *mut bindings::device_node,
    index: c_int,
    res: &mut bindings::resource,
) -> i32 {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is a valid device_node pointer and `res` is a writable `struct resource`.
        unsafe { bindings::of_address_to_resource(np, index, res) }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, index, res);
        -(bindings::EINVAL as i32)
    }
}

#[inline]
fn of_iomap(np: *mut bindings::device_node, index: c_int) -> *mut c_void {
    #[cfg(CONFIG_OF)]
    {
        // SAFETY: `np` is a valid device_node pointer.
        unsafe { bindings::of_iomap(np, index) }
    }
    #[cfg(not(CONFIG_OF))]
    {
        let _ = (np, index);
        core::ptr::null_mut()
    }
}

#[inline]
fn resource_size(res: &bindings::resource) -> u64 {
    res.end.wrapping_sub(res.start).wrapping_add(1)
}

#[inline]
fn syscon_node_to_regmap(np: *mut bindings::device_node) -> *mut bindings::regmap {
    #[cfg(CONFIG_MFD_SYSCON)]
    {
        // SAFETY: `np` is a valid device_node pointer.
        unsafe { bindings::syscon_node_to_regmap(np) }
    }
    #[cfg(not(CONFIG_MFD_SYSCON))]
    {
        let _ = np;
        (-(bindings::ENOTSUPP as isize)) as *mut bindings::regmap
    }
}

#[inline]
fn regmap_read(map: *mut bindings::regmap, reg: u32, val: &mut u32) -> i32 {
    #[cfg(CONFIG_REGMAP)]
    {
        // SAFETY: `map` is a valid regmap pointer and `val` is a writable `u32`.
        unsafe { bindings::regmap_read(map, reg, val) }
    }
    #[cfg(not(CONFIG_REGMAP))]
    {
        let _ = (map, reg, val);
        -(bindings::EINVAL as i32)
    }
}

#[inline]
fn regmap_write(map: *mut bindings::regmap, reg: u32, val: u32) -> i32 {
    #[cfg(CONFIG_REGMAP)]
    {
        // SAFETY: `map` is a valid regmap pointer.
        unsafe { bindings::regmap_write(map, reg, val) }
    }
    #[cfg(not(CONFIG_REGMAP))]
    {
        let _ = (map, reg, val);
        -(bindings::EINVAL as i32)
    }
}

#[inline]
fn dev_pm_domain_attach_by_id(dev: *mut bindings::device, index: u32) -> *mut bindings::device {
    #[cfg(CONFIG_PM)]
    {
        // SAFETY: `dev` is a valid platform device pointer.
        unsafe { bindings::dev_pm_domain_attach_by_id(dev, index) }
    }
    #[cfg(not(CONFIG_PM))]
    {
        let _ = (dev, index);
        core::ptr::null_mut()
    }
}

#[inline]
fn dev_pm_domain_detach(dev: *mut bindings::device, power_off: bool) {
    #[cfg(CONFIG_PM)]
    {
        // SAFETY: `dev` was returned by `dev_pm_domain_attach_by_id`.
        unsafe { bindings::dev_pm_domain_detach(dev, power_off) };
    }
    #[cfg(not(CONFIG_PM))]
    {
        let _ = (dev, power_off);
    }
}

#[inline]
fn pm_runtime_enable(dev: *mut bindings::device) {
    #[cfg(CONFIG_PM)]
    {
        // SAFETY: `dev` is a valid device pointer.
        unsafe { bindings::pm_runtime_enable(dev) };
    }
    #[cfg(not(CONFIG_PM))]
    {
        let _ = dev;
    }
}

#[inline]
fn pm_runtime_resume_and_get(dev: *mut bindings::device) -> i32 {
    // SAFETY: `dev` is a valid device pointer; mirrors `pm_runtime_get_active(dev, 0)`.
    let ret = unsafe { bindings::pm_runtime_get_sync(dev) };
    if ret < 0 {
        // SAFETY: balances the usage_count increment performed by `pm_runtime_get_sync`.
        unsafe { bindings::pm_runtime_put_noidle(dev) };
        ret
    } else {
        0
    }
}

#[inline]
fn dev_pm_genpd_is_on(dev: *mut bindings::device) -> bool {
    #[cfg(CONFIG_PM_GENERIC_DOMAINS)]
    {
        // SAFETY: `dev` is a valid device attached to a genpd.
        unsafe { bindings::dev_pm_genpd_is_on(dev) }
    }
    #[cfg(not(CONFIG_PM_GENERIC_DOMAINS))]
    {
        let _ = dev;
        false
    }
}

#[inline]
fn dev_pm_genpd_add_notifier(
    dev: *mut bindings::device,
    nb: *mut bindings::notifier_block,
) -> i32 {
    #[cfg(CONFIG_PM_GENERIC_DOMAINS)]
    {
        // SAFETY: `dev` is attached to a genpd and `nb` outlives the registration.
        unsafe { bindings::dev_pm_genpd_add_notifier(dev, nb) }
    }
    #[cfg(not(CONFIG_PM_GENERIC_DOMAINS))]
    {
        let _ = (dev, nb);
        -(bindings::EOPNOTSUPP as i32)
    }
}

#[inline]
fn dev_pm_genpd_remove_notifier(dev: *mut bindings::device) -> i32 {
    #[cfg(CONFIG_PM_GENERIC_DOMAINS)]
    {
        // SAFETY: `dev` is a valid device with a registered genpd notifier.
        unsafe { bindings::dev_pm_genpd_remove_notifier(dev) }
    }
    #[cfg(not(CONFIG_PM_GENERIC_DOMAINS))]
    {
        let _ = dev;
        -(bindings::EOPNOTSUPP as i32)
    }
}

#[inline]
fn apple_pmgr_ps_handoff(np: *mut bindings::device_node, live: u32, saved: &mut u32) -> i32 {
    #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
    {
        // SAFETY: `np` is a valid PMGR power-state device_node and `saved` is writable.
        unsafe { bindings::apple_pmgr_ps_handoff(np, live, saved) }
    }
    #[cfg(not(CONFIG_APPLE_PMGR_PWRSTATE))]
    {
        let _ = (np, live, saved);
        -(bindings::EOPNOTSUPP as i32)
    }
}

#[inline]
fn apple_pmgr_ps_set_auto_pm(dev: *mut bindings::device, enable: bool) -> i32 {
    #[cfg(CONFIG_APPLE_PMGR_PWRSTATE)]
    {
        // SAFETY: `dev` is a valid consumer device pointer.
        unsafe { bindings::apple_pmgr_ps_set_auto_pm(dev, enable) }
    }
    #[cfg(not(CONFIG_APPLE_PMGR_PWRSTATE))]
    {
        let _ = (dev, enable);
        -(bindings::EOPNOTSUPP as i32)
    }
}

#[inline]
fn apple_pmp_report_entry_request(entry: *const bindings::device_node, enable: bool) -> i32 {
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    {
        // SAFETY: `entry` is a valid PMP report entry device_node.
        unsafe { bindings::apple_pmp_report_entry_request(entry, enable) }
    }
    #[cfg(not(CONFIG_APPLE_PMP_REPORT))]
    {
        let _ = (entry, enable);
        0
    }
}

#[inline]
fn apple_pmp_report_entry_commit_owned(entry: *const bindings::device_node, owned: bool) -> i32 {
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    {
        // SAFETY: `entry` is a valid PMP report entry device_node.
        unsafe { bindings::apple_pmp_report_entry_commit_owned(entry, owned) }
    }
    #[cfg(not(CONFIG_APPLE_PMP_REPORT))]
    {
        let _ = (entry, owned);
        -(bindings::ENODEV as i32)
    }
}

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
#[inline]
fn apple_pmp_report_entry_withdraw_polled(entry: *const bindings::device_node) -> i32 {
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    {
        // SAFETY: `entry` is a valid PMP report entry device_node; called in atomic commit stop.
        unsafe { bindings::apple_pmp_report_entry_withdraw_polled(entry) }
    }
    #[cfg(not(CONFIG_APPLE_PMP_REPORT))]
    {
        let _ = entry;
        0
    }
}

#[inline]
fn apple_sleep_resume_count_available() -> bool {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        // SAFETY: Reads global sleep driver resume-count availability.
        unsafe { bindings::apple_sleep_resume_count_available() }
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        false
    }
}

/// Polls `step` with `usleep_range` until `step()` returns `true` or `timeout_us` elapses.
/// Matches `poll_timeout_us()` in `include/linux/iopoll.h`.
fn poll_timeout_us(mut step: impl FnMut() -> bool, sleep_us: u64, timeout_us: u64) -> i32 {
    // SAFETY: `ktime_get()` is valid in sleepable process context.
    let deadline = unsafe { bindings::ktime_get() }.saturating_add((timeout_us as i64) * 1000);
    if sleep_us != 0 {
        kernel::task::might_sleep();
    }
    loop {
        // SAFETY: `ktime_get()` is valid in sleepable process context.
        let expired = timeout_us != 0 && unsafe { bindings::ktime_get() } > deadline;
        // Guarantee `step()` is evaluated after timeout expiry check.
        compiler_fence(Ordering::SeqCst);
        if step() {
            return 0;
        }
        if expired {
            return -(bindings::ETIMEDOUT as i32);
        }
        if sleep_us != 0 {
            let min = ((sleep_us >> 2) + 1) as c_ulong;
            let max = sleep_us as c_ulong;
            // SAFETY: Process context; `min <= max` for all `sleep_us >= 1`.
            unsafe { bindings::usleep_range(min, max) };
        }
        kernel::processor::cpu_relax();
    }
}

/// Polls `regmap_read` until `cond(val)` holds, a read error occurs, or `timeout_us` elapses.
/// Matches `regmap_read_poll_timeout()` in `include/linux/regmap.h`.
fn regmap_read_poll_timeout(
    map: *mut bindings::regmap,
    offset: u32,
    val: &mut u32,
    mut cond: impl FnMut(u32) -> bool,
    sleep_us: u64,
    timeout_us: u64,
) -> i32 {
    let mut read_ret = 0i32;
    let poll_ret = poll_timeout_us(
        || {
            read_ret = regmap_read(map, offset, val);
            read_ret != 0 || cond(*val)
        },
        sleep_us,
        timeout_us,
    );
    if read_ret != 0 {
        read_ret
    } else {
        poll_ret
    }
}

/// Polls `readl(addr)` in sleepable context until `cond(val)` holds or `timeout_us` elapses.
/// Always leaves the final read in `*val`.
///
/// # Safety
///
/// `addr` must be a valid mapped 32-bit MMIO register address.
unsafe fn readl_poll_timeout(
    addr: *const c_void,
    val: &mut u32,
    mut cond: impl FnMut(u32) -> bool,
    sleep_us: u64,
    timeout_us: u64,
) -> i32 {
    poll_timeout_us(
        || {
            // SAFETY: Caller guarantees `addr` is a valid 32-bit MMIO address.
            *val = unsafe { bindings::readl(addr) };
            cond(*val)
        },
        sleep_us,
        timeout_us,
    )
}

/// Polls `step` in atomic/no-timekeeping context until `step()` returns `true` or `timeout_us`
/// elapses. Matches `poll_timeout_us_atomic()` in `include/linux/iopoll.h`.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
fn poll_timeout_us_atomic(mut step: impl FnMut() -> bool, delay_us: u64, timeout_us: u64) -> i32 {
    let mut left_ns: i64 = (timeout_us as i64) * 1000;
    let delay_ns: i64 = (delay_us as i64) * 1000;
    loop {
        let expired = timeout_us != 0 && left_ns < 0;
        // Guarantee `step()` is evaluated after timeout expiry check.
        compiler_fence(Ordering::SeqCst);
        if step() {
            return 0;
        }
        if expired {
            return -(bindings::ETIMEDOUT as i32);
        }
        if delay_us != 0 {
            // SAFETY: `udelay()` is safe in atomic context; `delay_us` is small (1..=10 us).
            unsafe { bindings::udelay(delay_us as c_ulong) };
            if timeout_us != 0 {
                left_ns -= delay_ns;
            }
        }
        kernel::processor::cpu_relax();
        if timeout_us != 0 {
            left_ns -= 1;
        }
    }
}

/// Polls `readl(addr)` in atomic/no-timekeeping context until `cond(val)` holds or `timeout_us`
/// elapses. Matches `poll_timeout_us_atomic()` in `include/linux/iopoll.h`.
/// Always leaves the final read in `*val`.
///
/// # Safety
///
/// `addr` must be a valid mapped 32-bit MMIO register address.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe fn readl_poll_timeout_atomic(
    addr: *const c_void,
    val: &mut u32,
    mut cond: impl FnMut(u32) -> bool,
    delay_us: u64,
    timeout_us: u64,
) -> i32 {
    poll_timeout_us_atomic(
        || {
            // SAFETY: Caller guarantees `addr` is a valid 32-bit MMIO address.
            *val = unsafe { bindings::readl(addr) };
            cond(*val)
        },
        delay_us,
        timeout_us,
    )
}

/// An auto-idled or active PMGR domain can answer SGX accesses without a forced raise.
#[inline]
const fn pm_ps_live(word: u32) -> bool {
    (word & PS_BUSY) == 0
        && field_get(PS_TARGET, PS_TARGET_SHIFT, word) == PS_ACTIVE
        && (field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, word) == PS_ACTIVE
            || (word & PS_AUTO_ENABLE) != 0)
}

/// Only a deliberately lowered (zeroed) domain may be raised by probe.
#[inline]
const fn pm_ps_unexpected_off(word: u32) -> bool {
    !pm_ps_live(word) && (word & (PS_BUSY | PS_TARGET | PS_ACTUAL | PS_AUTO_ENABLE)) != 0
}

/// Walks the GPU's single power-domain link to the PMGR power-state node (under a syscon PMGR
/// controller) and any associated PMP report entry (either wrapping the PMGR node in
/// `power-domains` or named by `apple,pmp-report-entry`).
fn resolve_domains(gpu: *mut bindings::device_node) -> Result<(OfNode, Option<OfNode>)> {
    if gpu.is_null() {
        return Err(EINVAL);
    }
    let dom = OfNode::parse_phandle(gpu, c"power-domains", 0).ok_or(ENODEV)?;
    let dom_parent = dom.parent();
    if !dom_parent.is_null() && from_err_ptr(syscon_node_to_regmap(dom_parent)).is_ok() {
        let req = OfNode::parse_phandle(gpu, c"apple,pmp-report-entry", 0);
        return Ok((dom, req));
    }

    if of_count_phandle_with_args(dom.as_ptr(), c"power-domains", c"#power-domain-cells") != 1 {
        return Err(ENODEV);
    }
    let ps = OfNode::parse_phandle(dom.as_ptr(), c"power-domains", 0).ok_or(ENODEV)?;
    let ps_parent = ps.parent();
    if ps_parent.is_null() || from_err_ptr(syscon_node_to_regmap(ps_parent)).is_err() {
        return Err(ENODEV);
    }
    if let Some(explicit) = OfNode::parse_phandle(gpu, c"apple,pmp-report-entry", 0) {
        if explicit.as_ptr() != dom.as_ptr() {
            return Err(EINVAL);
        }
    }
    Ok((ps, Some(dom)))
}

fn sleep_ps_node(dev: *mut bindings::device) -> Option<OfNode> {
    if dev.is_null() {
        return None;
    }
    // SAFETY: `dev` is a valid device pointer.
    let of_node = unsafe { (*dev).of_node };
    resolve_domains(of_node).ok().map(|(ps, _)| ps)
}

fn sleep_ps_regmap(dev: *mut bindings::device) -> Result<(*mut bindings::regmap, u32)> {
    let np = sleep_ps_node(dev).ok_or(EINVAL)?;
    let mut offset = 0u32;
    to_result(of_property_read_u32(np.as_ptr(), c"reg", &mut offset))?;
    let parent = np.parent();
    if parent.is_null() {
        return Err(EINVAL);
    }
    let regmap = from_err_ptr(syscon_node_to_regmap(parent))?;
    Ok((regmap, offset))
}

fn sleep_ps_on(dev: *mut bindings::device, mut val: u32, saved: u32) -> u32 {
    let of_node = if dev.is_null() {
        core::ptr::null()
    } else {
        // SAFETY: `dev` is a valid device pointer.
        unsafe { (*dev).of_node.cast_const() }
    };
    val &= !(PS_AUTO_ENABLE | PS_AUTO | PS_BUSY | PS_FLAGS | PS_ACTUAL | PS_TARGET);
    let mut ps_min = 0u32;
    if of_property_read_u32(of_node, c"apple,sleep-ps-min", &mut ps_min) == 0 {
        val = (val & !PS_MIN) | field_prep(PS_MIN, PS_MIN_SHIFT, ps_min & 0xf);
    } else {
        val = (val & !PS_MIN) | (saved & PS_MIN);
    }
    let mut ps_auto = 0u32;
    if of_property_read_u32(of_node, c"apple,sleep-ps-auto", &mut ps_auto) == 0 {
        val | field_prep(PS_AUTO, PS_AUTO_SHIFT, ps_auto)
            | field_prep(PS_TARGET, PS_TARGET_SHIFT, PS_ACTIVE)
    } else {
        val | (saved & PS_AUTO) | field_prep(PS_TARGET, PS_TARGET_SHIFT, PS_ACTIVE)
    }
}

/// Mirrors G17 probe power handoff: unwrap a single PMP report entry to its PMGR power-state
/// node, inspect the live hardware word, record the bootloader handoff via
/// `apple_pmgr_ps_handoff()`, and adopt an already-live domain without forcing
/// `pm_runtime_resume_and_get()`.
///
/// Returns `1` to adopt live bootloader power state, `0` to fall through to runtime PM raise,
/// or a negative errno (e.g. `-EIO` if a non-live domain carries unexpected bits).
fn probe_adopt_live_power(dev: *mut bindings::device) -> i32 {
    if dev.is_null() {
        return 0;
    }
    // SAFETY: `dev` is a valid device pointer during probe.
    let of_node = unsafe { (*dev).of_node };
    if of_node.is_null() {
        return 0;
    }

    let Ok((ps_np, _)) = resolve_domains(of_node) else {
        return 0;
    };

    let mut offset = 0u32;
    if of_property_read_u32(ps_np.as_ptr(), c"reg", &mut offset) != 0 {
        return 0;
    }
    let parent = ps_np.parent();
    if parent.is_null() {
        return 0;
    }
    let regmap = syscon_node_to_regmap(parent);
    if from_err_ptr(regmap).is_err() {
        return 0;
    }

    let mut word = 0u32;
    let ret = regmap_read(regmap, offset, &mut word);
    if ret != 0 {
        return ret;
    }

    // SAFETY: `dev` is a live device during probe.
    let dev_ref: &Device = unsafe { Device::from_raw(dev) };
    dev_info!(dev_ref, "Aurora GPU domain at probe: {:#x}\n", word);

    let live = pm_ps_live(word);
    if pm_ps_unexpected_off(word) {
        return -(bindings::EIO as i32);
    }

    let mut saved = 0u32;
    let ret = apple_pmgr_ps_handoff(ps_np.as_ptr(), if live { word } else { 0 }, &mut saved);
    drop(ps_np);
    if ret != 0 {
        // SAFETY: `dev` is live and the format string has no format specifiers.
        return unsafe {
            bindings::dev_err_probe(
                dev,
                ret,
                c"GPU power handoff unavailable\n".as_char_ptr(),
            )
        };
    }

    i32::from(live)
}

pub(crate) struct PmGuard {
    dev: *mut bindings::device,
    count: usize,
    rpm_adopted: bool,
    rpm_enabled: bool,
    rpm_active: bool,
    pds: [*mut bindings::device; MAX_PDS],
    links: [*mut bindings::device_link; MAX_PDS],
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    pmp_report_np: *mut bindings::device_node,
    #[cfg(CONFIG_APPLE_PMP_REPORT)]
    pmp_report_active: AtomicBool,
}

// SAFETY: `PmGuard` owns device power-domain links and runtime PM state managed across probe/drop.
unsafe impl Send for PmGuard {}
// SAFETY: `post_fw_ready` synchronizes `pmp_report_active` atomically; teardown runs in `Drop`.
unsafe impl Sync for PmGuard {}

impl PmGuard {
    pub(crate) fn attach(
        dev: *mut bindings::device,
        is_classic: bool,
        prepare_pmp: bool,
    ) -> Result<Self> {
        let mut guard = Self {
            dev,
            count: 0,
            rpm_adopted: false,
            rpm_enabled: false,
            rpm_active: false,
            pds: [core::ptr::null_mut(); MAX_PDS],
            links: [core::ptr::null_mut(); MAX_PDS],
            #[cfg(CONFIG_APPLE_PMP_REPORT)]
            pmp_report_np: core::ptr::null_mut(),
            #[cfg(CONFIG_APPLE_PMP_REPORT)]
            pmp_report_active: AtomicBool::new(false),
        };
        let mut adopt_live = is_classic;

        let n = if !dev.is_null() {
            // SAFETY: `dev` is a valid platform device pointer during probe.
            let of_node = unsafe { (*dev).of_node };
            of_count_phandle_with_args(of_node, c"power-domains", c"#power-domain-cells")
        } else {
            0
        };

        if n > 1 {
            let cap = (n as usize).min(MAX_PDS);
            for i in 0..cap {
                let pd = from_err_ptr(dev_pm_domain_attach_by_id(dev, i as u32))?;
                guard.pds[i] = pd;
                guard.count = i + 1;
                let flags = bindings::DL_FLAG_STATELESS
                    | bindings::DL_FLAG_PM_RUNTIME
                    | bindings::DL_FLAG_RPM_ACTIVE;
                // SAFETY: `dev` and `pd` are valid device pointers.
                let link = unsafe { bindings::device_link_add(dev, pd, flags) };
                if link.is_null() {
                    return Err(ENODEV);
                }
                guard.links[i] = link;
            }
        }

        if !dev.is_null() && !is_classic && n == 1 {
            let ret = probe_adopt_live_power(dev);
            if ret < 0 {
                return Err(Error::from_errno(ret));
            }
            adopt_live = ret > 0;
        }

        if !dev.is_null() {
            if adopt_live {
                // Adopt already-live bootloader power state without forcing a raise.
                // SAFETY: `dev` is a valid platform device pointer during probe.
                unsafe {
                    bindings::pm_runtime_get_noresume(dev);
                    let _ = bindings::pm_runtime_set_active(dev);
                }
                pm_runtime_enable(dev);
                guard.rpm_adopted = true;
                guard.rpm_enabled = true;
                guard.rpm_active = true;
            } else {
                pm_runtime_enable(dev);
                let ret = pm_runtime_resume_and_get(dev);
                if ret < 0
                    && ret != -(bindings::EACCES as i32)
                    && ret != -(bindings::ENOSYS as i32)
                {
                    // SAFETY: pairs with `pm_runtime_enable(dev)` above.
                    unsafe { bindings::pm_runtime_disable(dev) };
                    return Err(Error::from_errno(ret));
                }
                guard.rpm_enabled = true;
                // `pm_runtime_resume_and_get()` already called `put_noidle()` on error.
                guard.rpm_active = ret == 0;
            }
        }

        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        if !dev.is_null() {
            // SAFETY: `dev` is a valid platform device pointer during probe.
            let of_node = unsafe { (*dev).of_node };
            if !of_node.is_null() {
                // SAFETY: `of_node` is valid and the property name is NUL-terminated.
                guard.pmp_report_np = unsafe {
                    bindings::of_parse_phandle(
                        of_node,
                        c"apple,pmp-report-entry".as_char_ptr(),
                        0,
                    )
                };
                // On non-Classic chips request immediately; Classic defers until post-FW-ready.
                if !guard.pmp_report_np.is_null()
                    && !is_classic
                    && apple_pmp_report_entry_request(guard.pmp_report_np, true) == 0
                {
                    guard.pmp_report_active.store(true, Ordering::Release);
                }
            }
        }

        #[cfg(any(CONFIG_APPLE_PMP = "y", all(CONFIG_APPLE_PMP = "m", MODULE)))]
        if !dev.is_null() && prepare_pmp {
            // SAFETY: `dev` is a valid consumer device pointer during probe.
            let ret = unsafe { bindings::apple_pmp_j713_gpu_prepare(dev) };
            if ret == -(bindings::EPROBE_DEFER as i32) {
                return Err(EPROBE_DEFER);
            }
        }
        #[cfg(not(any(CONFIG_APPLE_PMP = "y", all(CONFIG_APPLE_PMP = "m", MODULE))))]
        let _ = prepare_pmp;

        Ok(guard)
    }

    pub(crate) fn post_fw_ready(&self) {
        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        if !self.pmp_report_np.is_null() && !self.pmp_report_active.load(Ordering::Acquire) {
            if apple_pmp_report_entry_request(self.pmp_report_np, true) == 0 {
                self.pmp_report_active.store(true, Ordering::Release);
            }
        }
    }
}

impl Drop for PmGuard {
    fn drop(&mut self) {
        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        if !self.pmp_report_np.is_null() {
            if self.pmp_report_active.swap(false, Ordering::AcqRel) {
                let _ = apple_pmp_report_entry_request(self.pmp_report_np, false);
            }
            // SAFETY: `self.pmp_report_np` holds a reference obtained in `attach`.
            unsafe { bindings::of_node_put(self.pmp_report_np) };
            self.pmp_report_np = core::ptr::null_mut();
        }
        if !self.dev.is_null() && self.rpm_enabled {
            self.rpm_enabled = false;
            if self.rpm_active {
                self.rpm_active = false;
                if self.rpm_adopted {
                    // SAFETY: balances `pm_runtime_get_noresume(self.dev)`.
                    unsafe { bindings::pm_runtime_put_noidle(self.dev) };
                } else {
                    // SAFETY: balances `pm_runtime_resume_and_get(self.dev)`.
                    unsafe { bindings::pm_runtime_put_sync(self.dev) };
                }
            }
            // SAFETY: balances `pm_runtime_enable(self.dev)`.
            unsafe { bindings::pm_runtime_disable(self.dev) };
        }
        for i in (0..self.count).rev() {
            if !self.links[i].is_null() {
                // SAFETY: `self.links[i]` was returned by `device_link_add`.
                unsafe { bindings::device_link_del(self.links[i]) };
            }
            if !self.pds[i].is_null() {
                dev_pm_domain_detach(self.pds[i], true);
            }
        }
    }
}

/// Turns PMGR automatic PM on the GPU's power domain on or off. Off powers the domain up and
/// waits for it. Process context; `EOPNOTSUPP` where PMGR does not manage automatic PM on the
/// domain, `EBUSY` while the domain is not on.
pub(crate) fn set_auto_pm(dev: *mut bindings::device, enable: bool) -> Result {
    if dev.is_null() {
        return Err(ENODEV);
    }
    to_result(apple_pmgr_ps_set_auto_pm(dev, enable))
}

#[repr(C)]
struct SleepPd {
    nb: bindings::notifier_block,
    active: bool,
}

#[inline]
const fn notifier_from_errno(err: c_int) -> c_int {
    if err != 0 {
        (bindings::NOTIFY_STOP_MASK as c_int) | ((bindings::NOTIFY_OK as c_int) - err)
    } else {
        bindings::NOTIFY_OK as c_int
    }
}

/// Genpd power notifier rejecting `GENPD_NOTIFY_PRE_OFF` while firmware must stay powered.
///
/// # Safety
///
/// Called by genpd notifier chain with C ABI.
unsafe extern "C" fn sleep_pd_notify(
    _nb: *mut bindings::notifier_block,
    action: c_ulong,
    _data: *mut c_void,
) -> c_int {
    if action != bindings::genpd_notication_GENPD_NOTIFY_PRE_OFF as c_ulong {
        return bindings::NOTIFY_OK as c_int;
    }
    notifier_from_errno(-(bindings::EBUSY as c_int))
}

/// Devres release callback removing any active genpd hold notifier on device unbind.
///
/// # Safety
///
/// `dev` is the owning device and `res` was allocated by `sleep_pd_init` as `SleepPd`.
unsafe extern "C" fn sleep_pd_release(dev: *mut bindings::device, res: *mut c_void) {
    let hold = res.cast::<SleepPd>();
    // SAFETY: `res` is a live `SleepPd` devres allocation owned by `dev`.
    if unsafe { (*hold).active } {
        let _ = dev_pm_genpd_remove_notifier(dev);
        // SAFETY: Exclusive access during devres teardown.
        unsafe { (*hold).active = false };
    }
}

/// Until the driver unbinds: `vetoes` says whether a deep sleep has to be a light one.
pub(crate) fn sleep_deep_veto(
    dev: *mut bindings::device,
    vetoes: unsafe extern "C" fn(*mut bindings::device) -> bool,
) -> Result {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    let ret = {
        // SAFETY: `dev` is the bound GPU device; `vetoes` matches the C callback ABI.
        unsafe { bindings::devm_apple_sleep_deep_veto(dev, Some(vetoes)) }
    };
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    let ret = {
        let _ = (dev, vetoes);
        0
    };
    to_result(ret)
}

pub(crate) fn sleep_pd_init(dev: *mut bindings::device) -> Result {
    if dev.is_null() {
        return Ok(());
    }
    // SAFETY: Allocates a devres payload sized for `SleepPd` with `sleep_pd_release` as destructor.
    let raw = unsafe {
        bindings::__devres_alloc_node(
            Some(sleep_pd_release),
            core::mem::size_of::<SleepPd>(),
            bindings::GFP_KERNEL,
            bindings::NUMA_NO_NODE,
            c"aurora_sleep_pd_release".as_char_ptr(),
        )
    };
    if raw.is_null() {
        return Err(ENOMEM);
    }
    let hold = raw.cast::<SleepPd>();
    // SAFETY: `hold` is freshly allocated and exclusively owned prior to `devres_add`.
    unsafe {
        hold.write(SleepPd {
            nb: bindings::notifier_block {
                notifier_call: Some(sleep_pd_notify),
                next: core::ptr::null_mut(),
                priority: 0,
            },
            active: false,
        });
        bindings::devres_add(dev, raw);
    }
    Ok(())
}

pub(crate) fn sleep_pd_suspend_noirq_hold(dev: *mut bindings::device, hold_firmware: bool) -> i32 {
    if dev.is_null() {
        return 0;
    }
    if pm_suspend_via_firmware() && !hold_firmware {
        return 0;
    }
    // SAFETY: `dev` is a live device in `suspend_noirq`.
    if unsafe { (*dev).pm_domain }.is_null() {
        // SAFETY: `dev` is a live device.
        let of_node = unsafe { (*dev).of_node };
        if of_count_phandle_with_args(of_node, c"power-domains", c"#power-domain-cells") > 1 {
            return -(bindings::EBUSY as i32);
        }
        return 0;
    }
    if !dev_pm_genpd_is_on(dev) {
        return 0;
    }
    // SAFETY: Searches devres entries registered with `sleep_pd_release` on `dev`.
    let hold = unsafe {
        bindings::devres_find(dev, Some(sleep_pd_release), None, core::ptr::null_mut())
    }
    .cast::<SleepPd>();
    if hold.is_null() {
        return -(bindings::ENODEV as i32);
    }
    // SAFETY: `hold` is a live `SleepPd` serialized by PM suspend/resume callbacks.
    if unsafe { (*hold).active } {
        return 0;
    }
    let ret = dev_pm_genpd_add_notifier(dev, hold.cast::<bindings::notifier_block>());
    if ret != 0 {
        return ret;
    }
    // SAFETY: `hold` is a live `SleepPd` and notifier registration succeeded.
    unsafe { (*hold).active = true };
    0
}

pub(crate) fn sleep_pd_resume_noirq_release(dev: *mut bindings::device) -> i32 {
    if dev.is_null() {
        return 0;
    }
    // SAFETY: Searches devres entries registered with `sleep_pd_release` on `dev`.
    let hold = unsafe {
        bindings::devres_find(dev, Some(sleep_pd_release), None, core::ptr::null_mut())
    }
    .cast::<SleepPd>();
    // SAFETY: `hold` is null or a live `SleepPd` serialized by PM suspend/resume callbacks.
    if !hold.is_null() && unsafe { (*hold).active } {
        let _ = dev_pm_genpd_remove_notifier(dev);
        // SAFETY: Exclusive in `resume_noirq`.
        unsafe { (*hold).active = false };
    }
    0
}

#[inline]
pub(crate) fn pm_suspend_via_firmware() -> bool {
    // SAFETY: Reads global PM core suspend state.
    unsafe { bindings::pm_suspend_via_firmware() }
}

#[inline]
pub(crate) fn pm_resume_via_firmware() -> bool {
    // SAFETY: Reads global PM core resume state.
    unsafe { bindings::pm_resume_via_firmware() }
}

#[inline]
pub(crate) fn pm_dark_wake() -> bool {
    // SAFETY: Reads global PM core dark-wake flag.
    unsafe { bindings::pm_dark_wake() }
}

#[inline]
pub(crate) fn sleep_resume_count() -> u64 {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        // SAFETY: Reads boot-object resume counter from sleep driver.
        unsafe { bindings::apple_sleep_resume_count() }
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        0
    }
}

#[repr(C)]
struct PmPost {
    nb: bindings::notifier_block,
    post_suspend: unsafe extern "C" fn(*mut c_void),
    data: *mut c_void,
}

/// Whether `action` ends a system sleep. A hybrid sleep suspends inside `hibernate()` and ends with
/// `PM_POST_HIBERNATION` only.
const fn pm_sleep_ended(action: c_ulong) -> bool {
    action == bindings::PM_POST_SUSPEND as c_ulong
        || action == bindings::PM_POST_HIBERNATION as c_ulong
}

/// Invoked once per system suspend or hibernation after user space is thawed.
///
/// # Safety
///
/// `nb` must point to the embedded `nb` field of a live `PmPost` registered via
/// `pm_post_register`.
unsafe extern "C" fn pm_post_cb(
    nb: *mut bindings::notifier_block,
    action: c_ulong,
    _unused: *mut c_void,
) -> c_int {
    // SAFETY: `nb` was registered from the full `PmPost` allocation (`nb` is at offset 0).
    let post = unsafe { &*kernel::container_of!(nb, PmPost, nb) };
    if pm_sleep_ended(action) {
        // SAFETY: Caller guarantees `data` stays valid until `pm_post_unregister` returns.
        unsafe { (post.post_suspend)(post.data) };
    }
    bindings::NOTIFY_DONE as c_int
}

/// # Safety
///
/// `data` must stay valid for `post_suspend` until `pm_post_unregister` has returned.
pub(crate) unsafe fn pm_post_register(
    post_suspend: unsafe extern "C" fn(*mut c_void),
    data: *mut c_void,
) -> Result<*mut c_void> {
    let post = KBox::new(
        PmPost {
            nb: bindings::notifier_block {
                notifier_call: Some(pm_post_cb),
                next: core::ptr::null_mut(),
                priority: 0,
            },
            post_suspend,
            data,
        },
        GFP_KERNEL,
    )?;
    let raw = KBox::into_raw(post);
    #[cfg(CONFIG_PM_SLEEP)]
    {
        // Pass full `PmPost` pointer cast to its first field (`nb`) to preserve struct provenance.
        // SAFETY: `raw` is a valid heap-allocated `PmPost` whose first field is `notifier_block`.
        let ret = unsafe { bindings::register_pm_notifier(raw.cast::<bindings::notifier_block>()) };
        if ret != 0 {
            // SAFETY: Registration failed; `raw` is exclusively owned here.
            drop(unsafe { KBox::from_raw(raw) });
            return Err(Error::from_errno(ret));
        }
    }
    Ok(raw.cast::<c_void>())
}

/// # Safety
///
/// `ptr` must come from `pm_post_register` and be unregistered once.
pub(crate) unsafe fn pm_post_unregister(ptr: *mut c_void) {
    if ptr.is_null() {
        return;
    }
    let raw = ptr.cast::<PmPost>();
    #[cfg(CONFIG_PM_SLEEP)]
    {
        // SAFETY: `raw` was registered with `register_pm_notifier` and returns once no callback
        // runs any more.
        let _ = unsafe { bindings::unregister_pm_notifier(raw.cast::<bindings::notifier_block>()) };
    }
    // SAFETY: `raw` was created with `KBox::into_raw` and unregistered above.
    drop(unsafe { KBox::from_raw(raw) });
}

pub(crate) fn g16_tvm_enable(dev: *mut bindings::device) -> Result {
    if dev.is_null() {
        return Err(EINVAL);
    }
    // SAFETY: `dev` is a valid device pointer.
    if unsafe { (*dev).of_node }.is_null() {
        return Err(EINVAL);
    }
    let gfx = sleep_ps_node(dev).ok_or(EINVAL)?;
    let Some(tvm) = OfNode::parse_phandle(gfx.as_ptr(), c"power-domains", 0) else {
        return Ok(());
    };
    drop(gfx);
    if !of_device_is_compatible(tvm.as_ptr(), c"apple,t8132-gfx-tvm")
        && !of_device_is_compatible(tvm.as_ptr(), c"apple,t8122-gfx-tvm")
    {
        return Ok(());
    }
    let reg = of_iomap(tvm.as_ptr(), 0);
    drop(tvm);
    if reg.is_null() {
        return Err(ENOMEM);
    }
    // SAFETY: `reg` is a live MMIO mapping of the TVM control register.
    let val = unsafe { bindings::readl(reg) };
    let mut ret = 0i32;
    if (val & 1) == 0 {
        // SAFETY: `reg` is a live MMIO mapping of the TVM control register.
        unsafe { bindings::writel(val | 1, reg) };
        let mut cur = 0u32;
        // SAFETY: `reg` is a live 32-bit MMIO register mapping.
        ret = unsafe { readl_poll_timeout(reg, &mut cur, |v| (v & 1) != 0, 1, 1000) };
    }
    // SAFETY: `reg` came from `of_iomap`.
    unsafe { bindings::iounmap(reg) };
    to_result(ret)
}

pub(crate) fn g16_hold_for_snapshot(dev: *mut bindings::device) -> Result {
    // Unlike normal probe, a snapshot requires confirmation that GFX is active.
    to_result(apple_pmgr_ps_set_auto_pm(dev, false))
}

pub(crate) fn sleep_power_lower(dev: *mut bindings::device, flags: u32) -> Result {
    let (regmap, offset) = sleep_ps_regmap(dev)?;
    let mut val = 0u32;
    to_result(regmap_read(regmap, offset, &mut val))?;
    val &= !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS | PS_TARGET);
    to_result(regmap_write(regmap, offset, val | PS_FLAGS))?;
    let mut cur = 0u32;
    if (flags & SLEEP_F_BUSY_TOLERANT_LOWER) != 0 {
        let ret = regmap_read_poll_timeout(
            regmap,
            offset,
            &mut cur,
            |v| {
                field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == 0
                    && field_get(PS_TARGET, PS_TARGET_SHIFT, v) == 0
                    && (v & PS_AUTO_ENABLE) == 0
            },
            PS_POLL_US,
            PS_TIMEOUT_US,
        );
        if ret == 0 && (cur & PS_BUSY) != 0 {
            // Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched.
            let _ = regmap_read_poll_timeout(
                regmap,
                offset,
                &mut cur,
                |v| (v & PS_BUSY) == 0,
                PS_POLL_US,
                PS_BUSY_SETTLE_US,
            );
        }
        return to_result(ret);
    }
    to_result(regmap_read_poll_timeout(
        regmap,
        offset,
        &mut cur,
        |v| field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == 0 && (v & PS_BUSY) == 0,
        PS_POLL_US,
        PS_TIMEOUT_US,
    ))
}

pub(crate) fn sleep_power_raise(dev: *mut bindings::device, saved: u32, flags: u32) -> Result {
    let (regmap, offset) = sleep_ps_regmap(dev)?;
    let mut val = 0u32;
    to_result(regmap_read(regmap, offset, &mut val))?;
    to_result(regmap_write(regmap, offset, sleep_ps_on(dev, val, saved)))?;
    let mut cur = 0u32;
    if (flags & SLEEP_F_STRICT_RAISE_POLL) != 0 {
        return to_result(regmap_read_poll_timeout(
            regmap,
            offset,
            &mut cur,
            |v| {
                field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == PS_ACTIVE
                    && (v & (PS_BUSY | PS_AUTO_ENABLE)) == 0
            },
            PS_POLL_US,
            PS_TIMEOUT_US,
        ));
    }
    to_result(regmap_read_poll_timeout(
        regmap,
        offset,
        &mut cur,
        |v| field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == PS_ACTIVE,
        PS_POLL_US,
        PS_TIMEOUT_US,
    ))
}

pub(crate) fn sleep_power_auto_on(dev: *mut bindings::device, saved: u32) -> Result {
    let (regmap, offset) = sleep_ps_regmap(dev)?;
    let mut val = 0u32;
    to_result(regmap_read(regmap, offset, &mut val))?;
    to_result(regmap_write(
        regmap,
        offset,
        sleep_ps_on(dev, val, saved) | (saved & PS_AUTO_ENABLE),
    ))
}

pub(crate) fn rtkit_sleep_return(rtk: *mut bindings::apple_rtkit, cpu: *mut u8) -> Result {
    // Only reached with the wake proven by the resume counter. `pm_resume_via_firmware()` may be
    // clear by now: a failed sleep after a dark wake resets it.
    // SAFETY: Caller passes a live RTKit handle and valid ASC CPU control MMIO mapping (or null).
    to_result(unsafe { bindings::apple_rtkit_slept_return(rtk, cpu.cast()) })
}

pub(crate) fn rtkit_prepare_restart(rtk: *mut bindings::apple_rtkit, cpu: *mut u8) -> Result {
    if rtk.is_null() || cpu.is_null() {
        return Err(EINVAL);
    }
    // SAFETY: `rtk` is a live RTKit handle; `resume_rx` runs unconditionally after `warm_restart`.
    let ret = unsafe { bindings::apple_rtkit_warm_restart(rtk) };
    // SAFETY: `rtk` is a live RTKit handle.
    unsafe { bindings::apple_rtkit_resume_rx(rtk) };
    to_result(ret)?;
    // SAFETY: `rtk` is a live RTKit handle.
    to_result(unsafe { bindings::apple_rtkit_mbox_restore(rtk) })?;
    // SAFETY: `cpu` is a valid ASC CPU control 32-bit MMIO register.
    unsafe {
        let cur = bindings::readl(cpu.cast());
        bindings::writel(cur | ASC_CPU_RUN, cpu.cast());
        // Order ASC RUN release before RTKit boot handshake.
        bindings::mb();
    }
    // SAFETY: `rtk` is a live RTKit handle ready to boot.
    to_result(unsafe { bindings::apple_rtkit_boot(rtk) })
}

pub(crate) fn sleep_pmp_restore(dev: *mut bindings::device, required: bool) -> Result {
    if dev.is_null() {
        return if required { Err(ENODEV) } else { Ok(()) };
    }
    // SAFETY: `dev` is a valid device pointer.
    let of_node = unsafe { (*dev).of_node };
    if of_node.is_null() {
        return if required { Err(ENODEV) } else { Ok(()) };
    }
    let Ok((_, Some(req))) = resolve_domains(of_node) else {
        return if required { Err(ENODEV) } else { Ok(()) };
    };
    to_result(apple_pmp_report_entry_request(req.as_ptr(), true))
}

/// 64-bit MMIO read with architecture I/O read barrier (`readq`).
///
/// # Safety
///
/// `ptr` must be a valid 8-byte aligned MMIO address.
#[inline]
pub(crate) unsafe fn readq(ptr: *const u8) -> u64 {
    #[cfg(CONFIG_64BIT)]
    {
        // SAFETY: Caller guarantees `ptr` is a valid 8-byte aligned MMIO address.
        unsafe { bindings::readq(ptr.cast()) }
    }
    #[cfg(not(CONFIG_64BIT))]
    {
        // SAFETY: Caller guarantees `ptr` points to 8 bytes of valid MMIO.
        let lo = unsafe { bindings::readl(ptr.cast()) };
        // SAFETY: `ptr + 4` is the upper 32-bit half of the 8-byte MMIO address.
        let hi = unsafe { bindings::readl(ptr.add(4).cast()) };
        u64::from(lo) | (u64::from(hi) << 32)
    }
}

/// 64-bit MMIO write with architecture I/O write barrier (`writeq`).
///
/// # Safety
///
/// `ptr` must be a valid 8-byte aligned MMIO address.
#[inline]
pub(crate) unsafe fn writeq(val: u64, ptr: *mut u8) {
    #[cfg(CONFIG_64BIT)]
    {
        // SAFETY: Caller guarantees `ptr` is a valid 8-byte aligned MMIO address.
        unsafe { bindings::writeq(val, ptr.cast()) };
    }
    #[cfg(not(CONFIG_64BIT))]
    {
        // SAFETY: Caller guarantees `ptr` points to 8 bytes of valid MMIO.
        unsafe {
            bindings::writel(val as u32, ptr.cast());
            bindings::writel((val >> 32) as u32, ptr.add(4).cast());
        }
    }
}

fn is_pmgr_pwrstate(np: *const bindings::device_node) -> bool {
    of_device_is_compatible(np, c"apple,pmgr-pwrstate")
        || of_device_is_compatible(np, c"apple,t8103-pmgr-pwrstate")
}

#[inline]
const fn topology_supported(classic: bool, dual: bool, domains: i32, mailboxes: i32) -> bool {
    if classic && dual {
        return false;
    }
    domains == 1 && mailboxes == if dual { 2 } else { 1 }
}

fn g16_resources(gpu: *mut bindings::device_node, ps: *mut bindings::device_node) -> bool {
    let tvm = OfNode::parse_phandle(ps, c"power-domains", 0);
    // SAFETY: `bindings::resource` is a plain C POD struct valid when zeroed.
    let mut res: bindings::resource = unsafe { core::mem::zeroed() };
    let idx = of_property_match_string(gpu, c"reg-names", c"asc");
    if idx < 0
        || of_address_to_resource(gpu, idx, &mut res) != 0
        || resource_size(&res) < (ASC_CPU_CONTROL + 8) as u64
    {
        return false;
    }

    // GFX may have no outer gate, or regular PMGR parents (e.g. T6030 ps_gpx/ps_afr). If a TVM
    // gate is present, it must be restorable.
    let Some(tvm) = tvm else {
        return !of_property_present(ps, c"power-domains");
    };
    if is_pmgr_pwrstate(tvm.as_ptr()) {
        return true;
    }
    of_device_is_available(tvm.as_ptr())
        && (of_device_is_compatible(tvm.as_ptr(), c"apple,t8132-gfx-tvm")
            || of_device_is_compatible(tvm.as_ptr(), c"apple,t8122-gfx-tvm"))
        && of_address_to_resource(tvm.as_ptr(), 0, &mut res) == 0
        && resource_size(&res) >= core::mem::size_of::<u32>() as u64
}

fn g17_resources(
    ps: *mut bindings::device_node,
    req: Option<&OfNode>,
    flags: u32,
    peers: &[SleepPeer; 2],
) -> bool {
    if let Some(req) = req {
        if !cfg!(CONFIG_APPLE_PMP_REPORT) {
            return false;
        }
        let parent = req.parent();
        let mut id = 0u32;
        if !of_device_is_available(req.as_ptr())
            || parent.is_null()
            || !of_device_is_available(parent)
            || of_property_read_u32(req.as_ptr(), c"reg", &mut id) != 0
        {
            return false;
        }
        let power = OfNode::parse_phandle(req.as_ptr(), c"power-domains", 0);
        if power.as_ref().map_or(core::ptr::null_mut(), OfNode::as_ptr) != ps {
            return false;
        }
    } else if (flags & SLEEP_F_FABRIC_BRIDGE) != 0 {
        return false;
    }

    if peers[0].mbox.is_null()
        // SAFETY: `peers[0].mbox` is a live `apple_mbox` pointer owned by the bound device.
        || unsafe { bindings::apple_mbox_ascwrap_v6_cpu_control(peers[0].mbox.cast()) }.is_null()
    {
        return false;
    }
    if (flags & SLEEP_F_DUAL_ASC) != 0 {
        return !peers[1].rtk.is_null()
            && peers[0].rtk != peers[1].rtk
            && !peers[1].mbox.is_null()
            && peers[0].mbox != peers[1].mbox
            // SAFETY: `peers[1].mbox` is a live `apple_mbox` pointer owned by the bound device.
            && !unsafe { bindings::apple_mbox_ascwrap_v6_cpu_control(peers[1].mbox.cast()) }
                .is_null();
    }
    peers[1].rtk.is_null() && peers[1].mbox.is_null()
}

pub(crate) fn stage_a_supported(
    dev: *mut bindings::device,
    flags: u32,
    peers: [SleepPeer; 2],
) -> bool {
    if !cfg!(CONFIG_APPLE_SOC_SLEEP) || dev.is_null() || peers[0].rtk.is_null() {
        return false;
    }
    // SAFETY: `dev` is a valid device pointer.
    let (gpu, pm_domain) = unsafe { ((*dev).of_node, (*dev).pm_domain) };
    if gpu.is_null() || pm_domain.is_null() || !apple_sleep_resume_count_available() {
        return false;
    }

    let classic = (flags & SLEEP_F_CLASSIC) != 0;
    let dual = (flags & SLEEP_F_DUAL_ASC) != 0;
    let domains = of_count_phandle_with_args(gpu, c"power-domains", c"#power-domain-cells");
    let mailboxes = of_count_phandle_with_args(gpu, c"mboxes", c"#mbox-cells");
    if !topology_supported(classic, dual, domains, mailboxes) {
        return false;
    }

    // The atomic stop maps the PMGR word directly. Wake uses its syscon.
    let Ok((ps, req)) = resolve_domains(gpu) else {
        return false;
    };
    let mut offset = 0u32;
    // SAFETY: `bindings::resource` is a plain C POD struct valid when zeroed.
    let mut res: bindings::resource = unsafe { core::mem::zeroed() };
    let ps_parent = ps.parent();
    if !of_device_is_available(ps.as_ptr())
        || !is_pmgr_pwrstate(ps.as_ptr())
        || of_property_read_u32(ps.as_ptr(), c"reg", &mut offset) != 0
        || (offset as usize) % core::mem::size_of::<u32>() != 0
        || ps_parent.is_null()
        || of_address_to_resource(ps_parent, 0, &mut res) != 0
        || u64::from(offset) + core::mem::size_of::<u32>() as u64 > resource_size(&res)
        || from_err_ptr(syscon_node_to_regmap(ps_parent)).is_err()
    {
        return false;
    }

    if classic {
        if (flags & SLEEP_F_COMMIT_SRAM) != 0 {
            if let Some(req) = req.as_ref() {
                let parent = req.parent();
                if !cfg!(CONFIG_APPLE_PMP_REPORT)
                    || !of_device_is_available(req.as_ptr())
                    || parent.is_null()
                    || !of_device_is_available(parent)
                {
                    return false;
                }
            }
        }
        peers[0].mbox.is_null() && peers[1].rtk.is_null() && g16_resources(gpu, ps.as_ptr())
    } else {
        g17_resources(ps.as_ptr(), req.as_ref(), flags, &peers)
    }
}

#[cfg_attr(not(CONFIG_APPLE_SOC_SLEEP), allow(dead_code))]
struct SleepCommit {
    dev: *mut bindings::device,
    flags: u32,
    peer: [SleepPeer; 2],
    cpu: [*mut c_void; 2],
    ps: *mut c_void,
    bridge: *mut c_void,
    gating: *mut c_void,
    request: *mut bindings::device_node,
    count: usize,
    ran: bool,
    idle_ret: [i32; 2],
    idle_us: [u32; 2],
    status: [u32; 2],
    saved: u32,
    lowered: u32,
    request_ret: i32,
    lower_ret: i32,
    lower_busy_latched: bool,
    auto_disabled: bool,
    quiesced: bool,
    early_pmp_withdrawn: bool,
}

impl SleepCommit {
    #[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
    const fn new(dev: *mut bindings::device, flags: u32, peer: [SleepPeer; 2]) -> Self {
        Self {
            dev,
            flags,
            peer,
            cpu: [core::ptr::null_mut(); 2],
            ps: core::ptr::null_mut(),
            bridge: core::ptr::null_mut(),
            gating: core::ptr::null_mut(),
            request: core::ptr::null_mut(),
            count: 0,
            ran: false,
            idle_ret: [0; 2],
            idle_us: [0; 2],
            status: [0; 2],
            saved: 0,
            lowered: 0,
            request_ret: 0,
            lower_ret: 0,
            lower_busy_latched: false,
            auto_disabled: false,
            quiesced: false,
            early_pmp_withdrawn: false,
        }
    }

    #[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
    #[inline]
    const fn commit_error(&self) -> i32 {
        if self.idle_ret[0] != 0 {
            self.idle_ret[0]
        } else if self.idle_ret[1] != 0 {
            self.idle_ret[1]
        } else if self.request_ret != 0 {
            self.request_ret
        } else {
            self.lower_ret
        }
    }

    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    fn stop_peer(&mut self, i: usize) {
        // SAFETY: `self.cpu[i]` maps at least 8 bytes (CPU_CONTROL + CPU_STATUS).
        self.status[i] = unsafe { bindings::readl(self.cpu[i].cast::<u8>().add(ASC_CPU_STATUS).cast()) };
        // SAFETY: `self.peer[i].rtk` is a live RTKit handle owned by the bound device.
        unsafe { bindings::apple_rtkit_mailbox_recv_off(self.peer[i].rtk) };
        if !self.peer[i].mbox.is_null() {
            // SAFETY: `self.peer[i].mbox` is a live `apple_mbox` handle.
            unsafe { bindings::apple_mbox_ascwrap_v6_stop_cpu_atomic(self.peer[i].mbox.cast()) };
        } else {
            // SAFETY: `self.cpu[i]` is a valid mapped ASC CPU control register.
            let ctrl = unsafe { bindings::readl(self.cpu[i]) };
            if !mmio_valid(self.status[i]) || !mmio_valid(ctrl) {
                if self.idle_ret[i] == 0 {
                    self.idle_ret[i] = -(bindings::EIO as i32);
                }
                return;
            }
            // SAFETY: `self.cpu[i]` is a valid mapped ASC CPU control register.
            unsafe { bindings::writel(ctrl & !ASC_CPU_RUN, self.cpu[i]) };
        }
        // SAFETY: `self.cpu[i]` is a valid mapped ASC CPU control register.
        let ctrl = unsafe { bindings::readl(self.cpu[i]) };
        if (!mmio_valid(ctrl) || (ctrl & ASC_CPU_RUN) != 0) && self.idle_ret[i] == 0 {
            self.idle_ret[i] = -(bindings::EIO as i32);
        }
        if i == 0 && !self.gating.is_null() {
            // SAFETY: `self.gating` is a valid SGX gating control MMIO register.
            let val = unsafe { bindings::readl(self.gating) };
            if !mmio_valid(val) {
                if self.idle_ret[i] == 0 {
                    self.idle_ret[i] = -(bindings::EIO as i32);
                }
            } else {
                // SAFETY: `self.gating` is a valid SGX gating control MMIO register.
                unsafe { bindings::writel(val | (1 << 2), self.gating) };
            }
        }
    }
}

impl Drop for SleepCommit {
    fn drop(&mut self) {
        if self.auto_disabled && !self.ran && !self.ps.is_null() {
            // SAFETY: `self.ps` is a live 4-byte ioremap of the PMGR power-state register.
            let val = unsafe { bindings::readl(self.ps) };
            if val != u32::MAX {
                let word = sleep_ps_on(self.dev, val, self.saved) | (self.saved & PS_AUTO_ENABLE);
                // SAFETY: `self.ps` is a live 4-byte ioremap of the PMGR power-state register.
                unsafe { bindings::writel(word, self.ps) };
            }
        }
        if self.early_pmp_withdrawn && !self.ran && !self.request.is_null() {
            let _ = apple_pmp_report_entry_request(self.request, true);
        }
        if !self.request.is_null() {
            let _ = apple_pmp_report_entry_commit_owned(self.request, false);
            // SAFETY: `self.request` holds a device_node reference owned by `self`.
            unsafe { bindings::of_node_put(self.request) };
            self.request = core::ptr::null_mut();
        }
        // G17P borrows both CPU mappings from the mailbox providers.
        if self.peer[0].mbox.is_null() && !self.cpu[0].is_null() {
            // SAFETY: `self.cpu[0]` was mapped with `sleep_map_res`.
            unsafe { bindings::iounmap(self.cpu[0]) };
        }
        if !self.ps.is_null() {
            // SAFETY: `self.ps` was mapped with `sleep_map_res`.
            unsafe { bindings::iounmap(self.ps) };
        }
    }
}

#[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
#[inline]
const fn mmio_valid(val: u32) -> bool {
    val != u32::MAX
}

#[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
#[inline]
const fn ps_lowered(val: u32, allow_busy: bool) -> bool {
    if !mmio_valid(val) {
        return false;
    }
    if field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) != 0
        || field_get(PS_TARGET, PS_TARGET_SHIFT, val) != 0
        || (val & PS_AUTO_ENABLE) != 0
    {
        return false;
    }
    allow_busy || (val & PS_BUSY) == 0
}

#[cfg(any(CONFIG_APPLE_SOC_SLEEP, CONFIG_KUNIT = "y"))]
#[inline]
const fn ps_manual_active(val: u32) -> bool {
    let bad = PS_RESET_MASK | PS_AUTO_ENABLE | PS_MIN;
    mmio_valid(val)
        && (val & bad) == 0
        && field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) == PS_ACTIVE
        && field_get(PS_TARGET, PS_TARGET_SHIFT, val) == PS_ACTIVE
}

/// Last-chance atomic check before irreversible commit stops: confirms `ps_gfx` is still held
/// manually at full power for a `COMMIT_SRAM` chip.
///
/// # Safety
///
/// `data` must point to a live `SleepCommit` registered with `apple_sleep_coproc_register_first`.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe extern "C" fn sleep_commit_sram_check(data: *mut c_void) -> c_int {
    // SAFETY: Caller contract ensures `data` points to the live `SleepCommit`.
    let c = unsafe { &*data.cast::<SleepCommit>() };
    let mut val = 0u32;
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    unsafe { readl_poll_timeout_atomic(c.ps, &mut val, ps_manual_active, 1, PS_TIMEOUT_US) }
}

/// The SGX SRAM window answers only while `ps_gfx` is held manually at full power.
pub(crate) fn sleep_sram_ready(dev: *mut bindings::device) -> Result {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        let (regmap, offset) = sleep_ps_regmap(dev)?;
        let mut val = 0u32;
        to_result(regmap_read_poll_timeout(
            regmap,
            offset,
            &mut val,
            ps_manual_active,
            PS_POLL_US,
            PS_TIMEOUT_US,
        ))
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        let _ = dev;
        Err(EOPNOTSUPP)
    }
}

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
fn sleep_map_res(
    np: *mut bindings::device_node,
    name: Option<&CStr>,
    offset: u64,
    len: usize,
) -> *mut c_void {
    let idx = match name {
        Some(n) => of_property_match_string(np, c"reg-names", n),
        None => 0,
    };
    if idx < 0 {
        return core::ptr::null_mut();
    }
    // SAFETY: `bindings::resource` is a plain C POD struct valid when zeroed.
    let mut res: bindings::resource = unsafe { core::mem::zeroed() };
    if of_address_to_resource(np, idx, &mut res) != 0 {
        return core::ptr::null_mut();
    }
    if match offset.checked_add(len as u64) {
        Some(end) => end > resource_size(&res),
        None => true,
    } {
        return core::ptr::null_mut();
    }
    let phys = res.start + offset as bindings::phys_addr_t;
    if (res.flags & (bindings::IORESOURCE_MEM_NONPOSTED as c_ulong)) != 0 {
        // SAFETY: `[phys, phys + len)` is within the resolved DT MMIO resource.
        unsafe { bindings::ioremap_np(phys, len) }
    } else {
        // SAFETY: `[phys, phys + len)` is within the resolved DT MMIO resource.
        unsafe { bindings::ioremap(phys, len) }
    }
}

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
fn sleep_commit_stop_sram(c: &mut SleepCommit) -> c_int {
    c.ran = true;
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    let val = unsafe { bindings::readl(c.ps) };
    if !ps_manual_active(val) {
        c.lower_ret = -(bindings::EBUSY as i32);
        return c.lower_ret;
    }
    c.saved = val;

    // SAFETY: `c.peer[0].rtk` is a live RTKit handle owned by the bound device.
    c.idle_ret[0] = unsafe {
        bindings::apple_rtkit_sleep_idle_polled(
            c.peer[0].rtk,
            core::ptr::null_mut(),
            &mut c.idle_us[0],
        )
    };
    if c.idle_ret[0] != 0 {
        return c.idle_ret[0];
    }

    // SAFETY: `c.peer[0].rtk` is a live RTKit handle owned by the bound device.
    unsafe { bindings::apple_rtkit_mailbox_recv_off(c.peer[0].rtk) };
    let mut mbox = 0u32;
    let ret = poll_timeout_us_atomic(
        || {
            // SAFETY: `c.peer[0].rtk` is a live RTKit handle owned by the bound device.
            mbox = unsafe { bindings::apple_rtkit_mailbox_status(c.peer[0].rtk) };
            !mmio_valid(mbox) || (mbox & MBOX_RECV_STOPPED) != 0
        },
        10,
        MBOX_STOP_TIMEOUT_US,
    );
    if ret != 0 || !mmio_valid(mbox) {
        c.idle_ret[0] = if ret != 0 { ret } else { -(bindings::EIO as i32) };
        return c.idle_ret[0];
    }

    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    if !ps_manual_active(unsafe { bindings::readl(c.ps) }) {
        c.idle_ret[0] = -(bindings::EIO as i32);
        return c.idle_ret[0];
    }
    // SAFETY: `c.cpu[0]` is a live ioremap of the ASC CPU control register.
    c.status[0] = unsafe { bindings::readl(c.cpu[0]) };
    if !mmio_valid(c.status[0]) {
        c.idle_ret[0] = -(bindings::EIO as i32);
        return c.idle_ret[0];
    }
    // SAFETY: `c.cpu[0]` is a live ioremap of the ASC CPU control register.
    unsafe { bindings::writel(0, c.cpu[0]) };
    // SAFETY: `c.cpu[0]` is a live ioremap of the ASC CPU control register.
    if !mmio_valid(unsafe { bindings::readl(c.cpu[0]) }) {
        c.idle_ret[0] = -(bindings::EIO as i32);
        return c.idle_ret[0];
    }
    // SAFETY: `c.cpu[0]` is a live ioremap of the ASC CPU control register.
    unsafe { bindings::writel(0, c.cpu[0]) };

    if !c.request.is_null() {
        c.request_ret = apple_pmp_report_entry_withdraw_polled(c.request);
        if c.request_ret != 0 {
            return c.request_ret;
        }
    }

    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    let val = unsafe { bindings::readl(c.ps) };
    if !ps_manual_active(val) {
        c.lower_ret = -(bindings::EIO as i32);
        return c.lower_ret;
    }
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    unsafe { bindings::writel(val & !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS), c.ps) };
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    let val = unsafe { bindings::readl(c.ps) };
    if !ps_manual_active(val) {
        c.lower_ret = -(bindings::EIO as i32);
        return c.lower_ret;
    }
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    unsafe { bindings::writel((val & !PS_TARGET) | PS_FLAGS, c.ps) };
    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
    c.lower_ret = unsafe {
        readl_poll_timeout_atomic(
            c.ps,
            &mut c.lowered,
            |v| ps_lowered(v, false),
            10,
            PS_TIMEOUT_US,
        )
    };
    c.commit_error()
}

/// Commit-time atomic coprocessor stop hook invoked by `apple-sleep` with IRQs disabled.
///
/// # Safety
///
/// `data` must point to a live `SleepCommit` registered with `apple_sleep_coproc_register_first`
/// and exclusively accessed during the single-CPU commit callback.
#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe extern "C" fn sleep_commit_stop(data: *mut c_void) -> c_int {
    // SAFETY: Caller contract ensures exclusive access to the live `SleepCommit`.
    let c = unsafe { &mut *data.cast::<SleepCommit>() };
    if (c.flags & SLEEP_F_COMMIT_SRAM) != 0 {
        return sleep_commit_stop_sram(c);
    }
    let raise = (c.flags & SLEEP_F_COMMIT_RAISES) != 0;

    c.ran = true;
    // The GPU is already idle-off. Leave the power domain to platform sleep.
    if (c.flags & SLEEP_F_IDLE_OFF) != 0 {
        // SAFETY: `c.peer[0].rtk` and `c.cpu[0]` are live for the commit callback.
        c.idle_ret[0] = unsafe {
            bindings::apple_rtkit_sleep_idle_polled(c.peer[0].rtk, c.cpu[0], &mut c.idle_us[0])
        };
        if c.idle_ret[0] == 0 {
            c.stop_peer(0);
        }
        return c.commit_error();
    }

    if raise {
        // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
        let mut val = unsafe { bindings::readl(c.ps) };
        c.saved = val;
        if !mmio_valid(val) {
            c.lower_ret = -(bindings::EIO as i32);
            return c.commit_error();
        }
        let auto_en = val & PS_AUTO_ENABLE;
        if field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) != PS_ACTIVE
            && field_get(PS_TARGET, PS_TARGET_SHIFT, val) != 0
            && (field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) != 0 || auto_en != 0)
        {
            let on = (val & !(PS_AUTO_ENABLE | PS_AUTO | PS_BUSY | PS_FLAGS | PS_ACTUAL | PS_TARGET))
                | field_prep(PS_AUTO, PS_AUTO_SHIFT, PS_ACTIVE)
                | field_prep(PS_TARGET, PS_TARGET_SHIFT, PS_ACTIVE);
            // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
            unsafe {
                bindings::writel(on, c.ps);
                let _ = readl_poll_timeout_atomic(
                    c.ps,
                    &mut val,
                    |v| !mmio_valid(v) || field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == PS_ACTIVE,
                    10,
                    PS_TIMEOUT_US,
                );
            }
            c.saved = val;
            if !mmio_valid(val) {
                c.lower_ret = -(bindings::EIO as i32);
                return c.commit_error();
            }
        }
        if field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) != PS_ACTIVE {
            c.idle_ret[0] = -(bindings::ENODEV as i32);
            c.idle_ret[1] = -(bindings::ENODEV as i32);
        } else {
            for i in 0..c.count {
                // SAFETY: `c.peer[i].rtk` and `c.cpu[i]` are live for `0..c.count`.
                c.idle_ret[i] = unsafe {
                    bindings::apple_rtkit_sleep_idle_polled(
                        c.peer[i].rtk,
                        c.cpu[i],
                        &mut c.idle_us[i],
                    )
                };
                c.stop_peer(i);
            }
            // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
            val = unsafe { bindings::readl(c.ps) };
            if !mmio_valid(val) {
                c.lower_ret = -(bindings::EIO as i32);
                return c.commit_error();
            }
        }
        c.saved = (val & !PS_AUTO_ENABLE) | auto_en;
    } else {
        for i in 0..c.count {
            // SAFETY: `c.peer[i].rtk` and `c.cpu[i]` are live for `0..c.count`.
            c.idle_ret[i] = unsafe {
                bindings::apple_rtkit_sleep_idle_polled(
                    c.peer[i].rtk,
                    c.cpu[i],
                    &mut c.idle_us[i],
                )
            };
        }
        for i in 0..c.count {
            c.stop_peer(i);
        }
    }

    if !c.request.is_null() {
        c.request_ret = apple_pmp_report_entry_withdraw_polled(c.request);
    }

    let val = if raise {
        c.saved
    } else {
        // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
        let v = unsafe { bindings::readl(c.ps) };
        if !c.auto_disabled {
            c.saved = v;
        }
        v
    };
    if !mmio_valid(val) {
        c.lower_ret = -(bindings::EIO as i32);
        return c.commit_error();
    }
    // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
    unsafe { bindings::writel(val & !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS), c.ps) };

    if !c.bridge.is_null() {
        // SAFETY: `c.bridge` maps the two adjacent 32-bit fabric bridge control registers.
        let (b0, b1) = unsafe {
            (
                bindings::readl(c.bridge),
                bindings::readl(c.bridge.cast::<u8>().add(4).cast()),
            )
        };
        if !mmio_valid(b0) || !mmio_valid(b1) {
            c.lower_ret = -(bindings::EIO as i32);
            return c.commit_error();
        }
        // SAFETY: `c.bridge` maps both 32-bit fabric bridge control registers.
        unsafe {
            bindings::writel(b0 & !1, c.bridge);
            bindings::writel(b1 & !1, c.bridge.cast::<u8>().add(4).cast());
        }
    }

    // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
    let val = unsafe { bindings::readl(c.ps) };
    if !mmio_valid(val) {
        c.lower_ret = -(bindings::EIO as i32);
        return c.commit_error();
    }
    // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
    unsafe {
        bindings::writel(
            (val & !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS | PS_TARGET)) | PS_FLAGS,
            c.ps,
        );
    }

    if (c.flags & SLEEP_F_BUSY_TOLERANT_LOWER) != 0 {
        // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
        c.lower_ret = unsafe {
            readl_poll_timeout_atomic(
                c.ps,
                &mut c.lowered,
                |v| ps_lowered(v, true),
                10,
                PS_TIMEOUT_US,
            )
        };
        if c.lower_ret == 0 && (c.lowered & PS_BUSY) != 0 {
            // Busy-tolerant domains may reach off (ACTUAL=0) with BUSY latched.
            // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
            if unsafe {
                readl_poll_timeout_atomic(
                    c.ps,
                    &mut c.lowered,
                    |v| ps_lowered(v, false),
                    10,
                    PS_BUSY_SETTLE_US,
                )
            } != 0
            {
                c.lower_busy_latched = true;
            }
        }
    } else {
        // SAFETY: `c.ps` is a valid 4-byte ioremap of the PMGR power-state register.
        c.lower_ret = unsafe {
            readl_poll_timeout_atomic(
                c.ps,
                &mut c.lowered,
                |v| ps_lowered(v, false),
                10,
                PS_TIMEOUT_US,
            )
        };
    }

    c.commit_error()
}

pub(crate) fn gpu_managed() -> bool {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    // SAFETY: Reads a flag latched across device prepare and complete.
    unsafe { bindings::apple_sleep_gpu_managed() }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    { false }
}

#[cfg(CONFIG_APPLE_SOC_SLEEP)]
unsafe extern "C" fn managed_stop(data: *mut c_void) -> c_int {
    // SAFETY: Only the single-CPU terminal restart path may invoke the real stop.
    if unsafe { bindings::apple_sleep_gpu_terminal() } {
        // SAFETY: The same registered SleepCommit stays live until reset.
        unsafe { sleep_commit_stop(data) }
    } else {
        EBUSY.to_errno()
    }
}

pub(crate) fn sleep_commit_prepare(
    dev: *mut bindings::device,
    flags: u32,
    peers: [SleepPeer; 2],
    bridge: *mut u8,
    gating: *mut u8,
) -> Result<*mut c_void> {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        // SAFETY: Reads global sleep-driver commit capability.
        if !gpu_managed() && !unsafe { bindings::apple_sleep_commit_stops_coprocs() }
            || !stage_a_supported(dev, flags, peers)
        {
            return Err(EOPNOTSUPP);
        }
        let mut c = KBox::new(SleepCommit::new(dev, flags, peers), GFP_KERNEL)?;
        // SAFETY: `dev` was validated non-null by `stage_a_supported`.
        let of_node = unsafe { (*dev).of_node };
        let (ps, mut req) = resolve_domains(of_node).map_err(|_| ENODEV)?;
        let mut offset = 0u32;
        if of_property_read_u32(ps.as_ptr(), c"reg", &mut offset) == 0 && !ps.parent().is_null() {
            c.ps = sleep_map_res(ps.parent(), None, u64::from(offset), 4);
        }
        drop(ps);
        if c.ps.is_null() {
            return Err(ENODEV);
        }

        if (flags & SLEEP_F_CLASSIC) == 0 {
            c.count = if (flags & SLEEP_F_DUAL_ASC) != 0 { 2 } else { 1 };
            if (flags & SLEEP_F_FABRIC_BRIDGE) != 0 {
                if bridge.is_null() || gating.is_null() || req.is_none() {
                    return Err(ENODEV);
                }
                c.bridge = bridge.cast();
                c.gating = gating.cast();
            }
            if c.count > 1 && peers[1].rtk.is_null() {
                return Err(ENODEV);
            }
            let count = c.count;
            for (cpu_slot, peer) in c.cpu[..count].iter_mut().zip(peers[..count].iter()) {
                // SAFETY: `peer.mbox` was validated by `stage_a_supported`.
                *cpu_slot =
                    unsafe { bindings::apple_mbox_ascwrap_v6_cpu_control(peer.mbox.cast()) };
                if cpu_slot.is_null() {
                    return Err(ENODEV);
                }
            }
            if (flags & SLEEP_F_PREPARE_DISABLE_AUTO) != 0 {
                // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
                let val = unsafe { bindings::readl(c.ps) };
                if !mmio_valid(val) {
                    return Err(EIO);
                }
                c.saved = val;
                if (val & PS_AUTO_ENABLE) != 0
                    || field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, val) != PS_ACTIVE
                {
                    let on = sleep_ps_on(dev, val, val);
                    let mut cur = 0u32;
                    // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
                    let ret = unsafe {
                        bindings::writel(on, c.ps);
                        readl_poll_timeout(
                            c.ps,
                            &mut cur,
                            |v| {
                                !mmio_valid(v)
                                    || (field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == PS_ACTIVE
                                        && (v & PS_BUSY) == 0)
                            },
                            PS_POLL_US,
                            PS_TIMEOUT_US,
                        )
                    };
                    if ret != 0 || !mmio_valid(cur) {
                        if mmio_valid(cur) && (val & PS_AUTO_ENABLE) != 0 {
                            let restore = sleep_ps_on(dev, cur, val) | PS_AUTO_ENABLE;
                            // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR register.
                            unsafe { bindings::writel(restore, c.ps) };
                        }
                        return Err(if ret != 0 {
                            Error::from_errno(ret)
                        } else {
                            EIO
                        });
                    }
                    c.auto_disabled = true;
                }
            }
            if let Some(r) = req.take() {
                to_result(apple_pmp_report_entry_commit_owned(r.as_ptr(), true))?;
                c.request = r.into_raw();
            }
        } else {
            c.count = 1;
            c.cpu[0] = sleep_map_res(of_node, Some(c"asc"), ASC_CPU_CONTROL as u64, 8);
            if c.cpu[0].is_null() {
                return Err(ENODEV);
            }
            if (flags & SLEEP_F_COMMIT_SRAM) == 0 {
                drop(req);
            } else if let Some(r) = req.take() {
                to_result(apple_pmp_report_entry_commit_owned(r.as_ptr(), true))?;
                c.request = r.into_raw();
            }
        }

        let request = c.request;
        let raw = KBox::into_raw(c);
        // SAFETY: `dev` is bound and `raw` stays alive until `sleep_commit_finish` unregisters it.
        let ret = unsafe {
            bindings::apple_sleep_coproc_register_first(
                dev,
                Some(if gpu_managed() { managed_stop } else { sleep_commit_stop }),
                raw.cast::<c_void>(),
            )
        };
        if ret != 0 {
            // SAFETY: Registration failed; `raw` is exclusively owned here.
            drop(unsafe { KBox::from_raw(raw) });
            return Err(Error::from_errno(ret));
        }
        if (flags & SLEEP_F_COMMIT_SRAM) != 0 {
            // SAFETY: `dev` was just registered above and `sleep_commit_sram_check` matches the C
            // callback ABI.
            let ret = unsafe {
                bindings::apple_sleep_coproc_set_last_check(dev, Some(sleep_commit_sram_check))
            };
            if ret != 0 {
                // SAFETY: Unregisters the commit hook so `raw` is exclusively owned again.
                unsafe { bindings::apple_sleep_coproc_unregister(dev) };
                // SAFETY: `raw` came from `KBox::into_raw` and was unregistered above.
                drop(unsafe { KBox::from_raw(raw) });
                return Err(Error::from_errno(ret));
            }
        }
        // SAFETY: `dev` was just registered above.
        unsafe { bindings::apple_sleep_coproc_set_ready(dev, true) };
        if (flags & SLEEP_F_COMMIT_SRAM) != 0 && !request.is_null() {
            let ret = apple_pmp_report_entry_request(request, false);
            if ret != 0 {
                // SAFETY: Unregisters the commit hook so `raw` is exclusively owned again.
                unsafe { bindings::apple_sleep_coproc_unregister(dev) };
                let _ = apple_pmp_report_entry_request(request, true);
                // SAFETY: `raw` came from `KBox::into_raw` and was unregistered above.
                drop(unsafe { KBox::from_raw(raw) });
                return Err(Error::from_errno(ret));
            }
            // SAFETY: `raw` points to the live `SleepCommit`; commit has not started yet.
            unsafe { (*raw).early_pmp_withdrawn = true };
        }
        Ok(raw.cast::<c_void>())
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        let _ = (dev, flags, peers, bridge, gating);
        Err(EOPNOTSUPP)
    }
}

/// Registers an already-stopped (dark-wake parked) GPU as quiesced with `apple-sleep` so
/// pre-commit coprocessor gates pass without re-running `sleep_commit_stop` or touching ASC MMIO.
pub(crate) fn sleep_commit_prepare_quiesced(
    dev: *mut bindings::device,
    flags: u32,
) -> Result<*mut c_void> {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        // SAFETY: Reads global sleep-driver commit capability.
        if !unsafe { bindings::apple_sleep_commit_stops_coprocs() } || dev.is_null() {
            return Err(EOPNOTSUPP);
        }
        let mut c = KBox::new(
            SleepCommit::new(
                dev,
                flags,
                [SleepPeer {
                    rtk: core::ptr::null_mut(),
                    mbox: core::ptr::null_mut(),
                }; 2],
            ),
            GFP_KERNEL,
        )?;
        c.quiesced = true;
        // SAFETY: `dev` is bound and unregistered by `sleep_commit_finish`.
        let ret = unsafe {
            bindings::apple_sleep_coproc_register(
                dev,
                core::ptr::null_mut(),
                false,
                None,
                core::ptr::null_mut(),
            )
        };
        if ret != 0 {
            return Err(Error::from_errno(ret));
        }
        // SAFETY: `dev` was just registered above.
        unsafe { bindings::apple_sleep_coproc_set_quiesced(dev) };
        Ok(KBox::into_raw(c).cast::<c_void>())
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        let _ = (dev, flags);
        Err(EOPNOTSUPP)
    }
}

pub(crate) fn sleep_stop_now(
    dev: *mut bindings::device,
    flags: u32,
    peers: [SleepPeer; 2],
) -> Result<*mut c_void> {
    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    {
        if !stage_a_supported(dev, flags, peers) {
            return Err(EOPNOTSUPP);
        }
        let mut c = KBox::new(SleepCommit::new(dev, 0, peers), GFP_KERNEL)?;
        c.count = 1;
        c.ran = true;

        if let Some(np) = sleep_ps_node(dev) {
            let mut offset = 0u32;
            if of_property_read_u32(np.as_ptr(), c"reg", &mut offset) == 0 && !np.parent().is_null()
            {
                c.ps = sleep_map_res(np.parent(), None, u64::from(offset), 4);
            }
        }
        if c.ps.is_null() {
            return Err(ENODEV);
        }
        // SAFETY: `dev` was validated non-null by `stage_a_supported`.
        let of_node = unsafe { (*dev).of_node };
        c.cpu[0] = sleep_map_res(of_node, Some(c"asc"), ASC_CPU_CONTROL as u64, 8);
        if c.cpu[0].is_null() {
            return Err(ENODEV);
        }

        // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
        c.saved = unsafe { bindings::readl(c.ps) };
        // SAFETY: `c.peer[0].rtk` is a live RTKit handle owned by the bound device.
        c.idle_ret[0] = unsafe {
            bindings::apple_rtkit_sleep_idle_polled(
                c.peer[0].rtk,
                core::ptr::null_mut(),
                &mut c.idle_us[0],
            )
        };

        // SAFETY: `c.peer[0].rtk` is a live RTKit handle.
        unsafe { bindings::apple_rtkit_mailbox_recv_off(c.peer[0].rtk) };
        let mut mbox = 0u32;
        for _ in 0..1000 {
            // SAFETY: `c.peer[0].rtk` is a live RTKit handle.
            mbox = unsafe { bindings::apple_rtkit_mailbox_status(c.peer[0].rtk) };
            if (mbox & (1 << 1)) != 0 {
                break;
            }
            // SAFETY: Called in `.prepare` sleepable process context.
            unsafe { bindings::usleep_range(10, 20) };
        }
        // SAFETY: `c.peer[0].rtk` is a live RTKit handle.
        unsafe { bindings::apple_rtkit_hold_rx(c.peer[0].rtk) };

        // SAFETY: `c.cpu[0]` is a live ioremap of the ASC CPU control register.
        unsafe {
            c.status[0] = bindings::readl(c.cpu[0]);
            bindings::writel(0, c.cpu[0]);
            let _ = bindings::readl(c.cpu[0]);
            bindings::writel(0, c.cpu[0]);
        }

        #[cfg(CONFIG_APPLE_PMP_REPORT)]
        if let Some(np) = OfNode::parse_phandle(of_node, c"apple,pmp-report-entry", 0) {
            c.request_ret = apple_pmp_report_entry_request(np.as_ptr(), false);
        }

        // SAFETY: `c.ps` is a live 4-byte ioremap of the PMGR power-state register.
        unsafe {
            let val = bindings::readl(c.ps);
            bindings::writel(val & !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS), c.ps);
            let val = bindings::readl(c.ps);
            bindings::writel(
                (val & !(PS_AUTO_ENABLE | PS_BUSY | PS_FLAGS | PS_TARGET)) | PS_FLAGS,
                c.ps,
            );
            c.lower_ret = readl_poll_timeout(
                c.ps,
                &mut c.lowered,
                |v| field_get(PS_ACTUAL, PS_ACTUAL_SHIFT, v) == 0 && (v & PS_BUSY) == 0,
                PS_POLL_US,
                PS_TIMEOUT_US,
            );
        }

        // SAFETY: `dev` is a live bound device.
        let dev_ref: &Device = unsafe { Device::from_raw(dev) };
        dev_info!(
            dev_ref,
            "Stage C prepare stop: idle={} in {} us mbox={:#x} ctl={:#x} pmp={} ps={:#x}->{:#x} ({})\n",
            c.idle_ret[0],
            c.idle_us[0],
            mbox,
            c.status[0],
            c.request_ret,
            c.saved,
            c.lowered,
            c.lower_ret,
        );
        Ok(KBox::into_raw(c).cast::<c_void>())
    }
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    {
        let _ = (dev, flags, peers);
        Err(EOPNOTSUPP)
    }
}

pub(crate) fn sleep_commit_finish(ptr: *mut c_void, saved: &mut u32) -> (bool, bool, i32) {
    if ptr.is_null() {
        return (false, false, 0);
    }
    // SAFETY: `ptr` came from `sleep_commit_prepare`, `sleep_commit_prepare_quiesced`, or
    // `sleep_stop_now` and is finished once.
    let mut c = unsafe { KBox::from_raw(ptr.cast::<SleepCommit>()) };

    #[cfg(CONFIG_APPLE_SOC_SLEEP)]
    let (stopped, ok, wake_err) = if c.quiesced {
        // SAFETY: `c.dev` is the bound device registered by `sleep_commit_prepare_quiesced`.
        let wake_err = if (c.flags & SLEEP_F_IDLE_OFF) != 0 && !c.dev.is_null() {
            unsafe { bindings::apple_sleep_coproc_wake_error(c.dev) }
        } else {
            0
        };
        // SAFETY: Unregisters the quiesced registration before `c` is dropped.
        unsafe { bindings::apple_sleep_coproc_unregister(c.dev) };
        (false, false, wake_err)
    } else {
        // SAFETY: `c.dev` is the bound device that registered this commit record.
        let stopped = unsafe { bindings::apple_sleep_coproc_stopped(c.dev) } || c.ran;
        if c.ran && (c.flags & SLEEP_F_IDLE_OFF) != 0 {
            // SAFETY: `c.dev` is the bound device that registered this commit record.
            c.lower_ret = unsafe { bindings::apple_sleep_coproc_wake_error(c.dev) };
        }
        // SAFETY: Unregisters the commit hook before `c` is dropped.
        unsafe { bindings::apple_sleep_coproc_unregister(c.dev) };
        let mut ok = false;
        if c.ran {
            *saved = c.saved;
            ok = c.commit_error() == 0;
            // SAFETY: `c.dev` is a live bound device.
            let dev_ref: &Device = unsafe { Device::from_raw(c.dev) };
            if !ok {
                dev_warn!(
                    dev_ref,
                    "Stage A stop: idle={}/{} PMP={} lower={} status={:#x}/{:#x} ps={:#x}->{:#x}\n",
                    c.idle_ret[0],
                    c.idle_ret[1],
                    c.request_ret,
                    c.lower_ret,
                    c.status[0],
                    c.status[1],
                    c.saved,
                    c.lowered,
                );
            } else {
                let latched = if c.lower_busy_latched {
                    " (busy_latched)"
                } else {
                    ""
                };
                dev_info!(
                    dev_ref,
                    "Stage A stopped: idle_us={}/{} ps={:#x}->{:#x}{}\n",
                    c.idle_us[0],
                    c.idle_us[1],
                    c.saved,
                    c.lowered,
                    latched,
                );
            }
        }
        (stopped, ok, 0)
    };
    #[cfg(not(CONFIG_APPLE_SOC_SLEEP))]
    let (stopped, ok, wake_err) = {
        let _ = (&mut c, saved);
        (false, false, 0)
    };

    drop(c);
    (stopped, ok, wake_err)
}

#[kernel::macros::kunit_tests(aurora_sleep)]
mod tests {
    use super::*;

    #[test]
    fn aurora_sleep_topology_test() {
        assert!(topology_supported(true, false, 1, 1));
        assert!(topology_supported(false, false, 1, 1));
        assert!(!topology_supported(false, false, 1, 2));
        assert!(topology_supported(false, true, 1, 2));
        assert!(!topology_supported(true, true, 1, 2));
        assert!(!topology_supported(true, false, 1, 2));
        assert!(!topology_supported(false, true, 1, 1));
        assert!(!topology_supported(true, false, -(bindings::EINVAL as i32), 1));
        assert!(!topology_supported(true, false, 0, 1));
        assert!(!topology_supported(false, true, 2, 2));
        assert!(!topology_supported(false, true, 1, -(bindings::ENOENT as i32)));
    }

    #[test]
    fn aurora_sleep_post_event_test() {
        unsafe extern "C" fn count(data: *mut c_void) {
            // SAFETY: `data` is the live counter below, and only this test calls the callback.
            unsafe { *data.cast::<u32>() += 1 };
        }
        let mut calls = 0u32;
        let mut post = PmPost {
            nb: bindings::notifier_block {
                notifier_call: Some(pm_post_cb),
                next: core::ptr::null_mut(),
                priority: 0,
            },
            post_suspend: count,
            data: (&raw mut calls).cast(),
        };
        let nb = (&raw mut post).cast::<bindings::notifier_block>();
        for (action, want) in [
            (bindings::PM_SUSPEND_PREPARE, 0),
            (bindings::PM_POST_SUSPEND, 1),
            (bindings::PM_HIBERNATION_PREPARE, 1),
            (bindings::PM_POST_HIBERNATION, 2),
        ] {
            // SAFETY: `nb` is the first field of the live `post`.
            unsafe { pm_post_cb(nb, action as c_ulong, core::ptr::null_mut()) };
            // SAFETY: `calls` outlives `post`, and nothing else accesses it now.
            assert_eq!(unsafe { (&raw const calls).read() }, want);
        }
    }

    #[test]
    fn aurora_sleep_commit_error_test() {
        let peers = [
            SleepPeer {
                rtk: core::ptr::null_mut(),
                mbox: core::ptr::null_mut(),
            },
            SleepPeer {
                rtk: core::ptr::null_mut(),
                mbox: core::ptr::null_mut(),
            },
        ];
        let mut c = SleepCommit::new(core::ptr::null_mut(), 0, peers);

        assert_eq!(c.commit_error(), 0);
        c.lower_ret = -(bindings::ETIMEDOUT as i32);
        assert_eq!(c.commit_error(), -(bindings::ETIMEDOUT as i32));
        c.request_ret = -(bindings::ENODEV as i32);
        assert_eq!(c.commit_error(), -(bindings::ENODEV as i32));
        c.idle_ret[1] = -(bindings::EIO as i32);
        assert_eq!(c.commit_error(), -(bindings::EIO as i32));
        c.idle_ret[0] = -(bindings::EBUSY as i32);
        assert_eq!(c.commit_error(), -(bindings::EBUSY as i32));
    }

    #[test]
    fn aurora_sleep_readback_guard_test() {
        assert!(!mmio_valid(u32::MAX));
        assert!(mmio_valid(0));
        assert!(mmio_valid(ASC_CPU_RUN));

        assert!(!ps_lowered(u32::MAX, true));
        assert!(!ps_lowered(u32::MAX, false));
        assert!(!ps_lowered(PS_AUTO_ENABLE, true));
        assert!(!ps_lowered(PS_ACTUAL, true));
        assert!(!ps_lowered(PS_TARGET, true));
        assert!(ps_lowered(PS_BUSY, true));
        assert!(!ps_lowered(PS_BUSY, false));
        assert!(ps_lowered(0x0f00_2100, true));
        assert!(ps_lowered(0x0f00_2100, false));

        assert!(ps_manual_active(0x0f00_21ff));
        assert!(!ps_manual_active(u32::MAX));
        assert!(!ps_manual_active(0x0f00_21ff | PS_AUTO_ENABLE));
        assert!(!ps_manual_active(0x0f00_21ff | PS_BUSY));
        assert!(!ps_manual_active(0x0f04_21ff));
        assert!(!ps_manual_active(0x0f00_210f));
    }

    #[test]
    fn aurora_pm_probe_live_test() {
        // Active domain (target=0xf, actual=0xf) and auto-idled domain (target=0xf, auto=1).
        assert!(pm_ps_live(0x0000_00ff));
        assert!(!pm_ps_unexpected_off(0x0000_00ff));
        assert!(pm_ps_live(PS_AUTO_ENABLE | 0x0004_004f));
        assert!(!pm_ps_unexpected_off(PS_AUTO_ENABLE | 0x0004_004f));

        // Cleanly lowered domain (all four state fields zero) may be raised by probe.
        assert!(!pm_ps_live(0));
        assert!(!pm_ps_unexpected_off(0));
        assert!(!pm_ps_live(0x0004_0000));
        assert!(!pm_ps_unexpected_off(0x0004_0000));

        // Unexpected non-live states (busy, target!=0xf with auto, or actual!=0xf without auto).
        assert!(!pm_ps_live(PS_BUSY | 0xff));
        assert!(pm_ps_unexpected_off(PS_BUSY | 0xff));
        assert!(!pm_ps_live(0x0000_004f));
        assert!(pm_ps_unexpected_off(0x0000_004f));
        assert!(!pm_ps_live(PS_AUTO_ENABLE | 0x44));
        assert!(pm_ps_unexpected_off(PS_AUTO_ENABLE | 0x44));
    }

    #[test]
    fn aurora_sleep_quiesced_finish_test() {
        assert_eq!(
            sleep_commit_prepare_quiesced(core::ptr::null_mut(), 0),
            Err(EOPNOTSUPP),
        );

        let peers = [SleepPeer {
            rtk: core::ptr::null_mut(),
            mbox: core::ptr::null_mut(),
        }; 2];
        let mut c = KBox::new(
            SleepCommit::new(core::ptr::null_mut(), crate::sleep::SLEEP_F_IDLE_OFF, peers),
            GFP_KERNEL,
        )
        .expect("KBox alloc failed");
        assert!(!c.quiesced);
        c.quiesced = true;
        c.saved = 0x1234_5678;

        let mut saved = 0xdead_beefu32;
        assert_eq!(
            sleep_commit_finish(KBox::into_raw(c).cast::<c_void>(), &mut saved),
            (false, false, 0),
        );
        // Quiesced finish must never clobber the saved PMGR word from the initial commit.
        assert_eq!(saved, 0xdead_beef);
    }
}
