// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust memory, cache maintenance, and TLB invalidation helpers for `drm_aurora`.

#[cfg(not(target_arch = "aarch64"))]
use kernel::bindings;

#[cfg(target_arch = "aarch64")]
use core::sync::atomic::{AtomicUsize, Ordering};

/// Cached data-cache minimum line size in bytes (`4 << CTR_EL0.DminLine`).
///
/// Exported with C linkage so `shim_internal.h` (`aurora_dcache_line_size`, used by `shim_clpc.c`)
/// shares the exact same cache-line stride without duplicating `read_sanitised_ftr_reg()`.
#[cfg(target_arch = "aarch64")]
#[no_mangle]
static aurora_dcache_stride_cached: AtomicUsize = AtomicUsize::new(0);

#[cfg(target_arch = "aarch64")]
extern "C" {
    fn read_sanitised_ftr_reg(id: u32) -> u64;
}

/// ARM64 `sys_reg(3, 3, 0, 0, 1)` (`SYS_CTR_EL0` from `arch/arm64/tools/sysreg`).
#[cfg(target_arch = "aarch64")]
const SYS_CTR_EL0: u32 = (3 << 19) | (3 << 16) | (1 << 5);

#[cfg(target_arch = "aarch64")]
#[cold]
#[inline(never)]
fn dcache_line_size_slow() -> usize {
    // SAFETY: `SYS_CTR_EL0` is a read-only architectural feature register sanitised by the arm64
    // cpufeature layer across all CPUs.
    let ctr = unsafe { read_sanitised_ftr_reg(SYS_CTR_EL0) };
    let dminline = ((ctr >> 16) & 0xf) as u32;
    let stride = 4usize << dminline;
    aurora_dcache_stride_cached.store(stride, Ordering::Relaxed);
    stride
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn dcache_line_size() -> usize {
    let stride = aurora_dcache_stride_cached.load(Ordering::Relaxed);
    if stride != 0 {
        stride
    } else {
        dcache_line_size_slow()
    }
}

/// Full-system data synchronization barrier (`dsb sy` on aarch64; `smp_mb()` fallback).
/// Always full-system (never `ish`) because ASC/AGX observe Normal-NC/WC rings outside ISH.
#[inline(always)]
pub(crate) fn dsb_sy() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: architectural full-system barrier; default asm options act as a compiler memory
    // barrier (matching `asm volatile("dsb sy" ::: "memory")`).
    unsafe {
        core::arch::asm!("dsb sy", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    // SAFETY: kernel full memory barrier fallback on non-aarch64 hosts.
    unsafe {
        bindings::smp_mb();
    }
}

/// Full-system store synchronization barrier (`dsb st` on aarch64; `smp_mb()` fallback).
/// Always full-system (never `ishst`) because ASC/AGX observe Normal-NC/WC rings outside ISH.
#[inline(always)]
pub(crate) fn dsb_st() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: architectural full-system store barrier; default asm options act as a compiler
    // memory barrier.
    unsafe {
        core::arch::asm!("dsb st", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    // SAFETY: kernel full memory barrier fallback on non-aarch64 hosts.
    unsafe {
        bindings::smp_mb();
    }
}

/// Full-system load synchronization barrier (`dsb ld` on aarch64; `smp_rmb()` fallback).
#[inline(always)]
pub(crate) fn dsb_ld() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: architectural full-system load barrier; default asm options act as a compiler
    // memory barrier.
    unsafe {
        core::arch::asm!("dsb ld", options(nostack, preserves_flags));
    }
    #[cfg(not(target_arch = "aarch64"))]
    // SAFETY: kernel read memory barrier fallback on non-aarch64 hosts.
    unsafe {
        bindings::smp_rmb();
    }
}

/// Cleans `[addr, addr + len)` to the Point of Coherency without issuing a trailing `dsb sy`.
#[inline(always)]
pub(crate) fn clean_range_nodsb(addr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        if len == 0 {
            return;
        }
        let stride = dcache_line_size();
        let mut p = (addr as usize) & !(stride - 1);
        let end = (addr as usize).wrapping_add(len);
        while p < end {
            // SAFETY: caller guarantees `[addr, addr + len)` is mapped kernel memory; `dc cvac`
            // cleans the cache line containing `p` to PoC without modifying architectural flags.
            unsafe {
                core::arch::asm!("dc cvac, {p}", p = in(reg) p, options(nostack, preserves_flags));
            }
            p = p.wrapping_add(stride);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (addr, len);
}

/// Cleans `[addr, addr + len)` to the Point of Coherency and waits with `dsb sy`.
#[inline(always)]
pub(crate) fn clean_range(addr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        clean_range_nodsb(addr, len);
        dsb_sy();
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (addr, len);
}

/// Cleans and invalidates `[addr, addr + len)` to the Point of Coherency without a trailing `dsb`.
#[inline(always)]
#[allow(dead_code)]
pub(crate) fn flush_inval_range_nodsb(addr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        if len == 0 {
            return;
        }
        let stride = dcache_line_size();
        let mut p = (addr as usize) & !(stride - 1);
        let end = (addr as usize).wrapping_add(len);
        while p < end {
            // SAFETY: caller guarantees `[addr, addr + len)` is mapped kernel memory; `dc civac`
            // cleans and invalidates the cache line containing `p` to PoC.
            unsafe {
                core::arch::asm!(
                    "dc civac, {p}",
                    p = in(reg) p,
                    options(nostack, preserves_flags),
                );
            }
            p = p.wrapping_add(stride);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (addr, len);
}

/// Cleans and invalidates `[addr, addr + len)` to the Point of Coherency and waits with `dsb sy`.
#[inline(always)]
pub(crate) fn flush_inval_range(addr: *const u8, len: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        flush_inval_range_nodsb(addr, len);
        dsb_sy();
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (addr, len);
}

/// Outer-shareable full EL1 TLB invalidation (`dsb sy; tlbi vmalle1os; dsb sy`).
#[inline(always)]
pub(crate) fn tlbi_vmalle1os() {
    #[cfg(target_arch = "aarch64")]
    // SAFETY: ARMv8.4 outer-shareable TLB invalidation with surrounding full-system barriers.
    unsafe {
        core::arch::asm!(
            ".arch armv8.4-a",
            "dsb sy",
            "tlbi vmalle1os",
            "dsb sy",
            options(nostack, preserves_flags),
        );
    }
    #[cfg(not(target_arch = "aarch64"))]
    // SAFETY: ordering fallback on non-aarch64 hosts.
    unsafe {
        bindings::smp_mb();
    }
}

/// Outer-shareable ASID TLB invalidation (`dsb sy; tlbi aside1os, asid<<48; dsb sy`).
#[inline(always)]
pub(crate) fn tlbi_aside1os(asid: u32) {
    #[cfg(target_arch = "aarch64")]
    {
        let val = u64::from(asid) << 48;
        // SAFETY: ARMv8.4 outer-shareable ASID TLB invalidation with surrounding full-system
        // barriers.
        unsafe {
            core::arch::asm!(
                ".arch armv8.4-a",
                "dsb sy",
                "tlbi aside1os, {val}",
                "dsb sy",
                val = in(reg) val,
                options(nostack, preserves_flags),
            );
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let _ = asid;
        // SAFETY: ordering fallback on non-aarch64 hosts.
        unsafe {
            bindings::smp_mb();
        }
    }
}

/// Single-VA outer-shareable TLB invalidation without barriers (`tlbi vae1os`).
#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) fn tlbi_vae1os(asid: u32, va: u64) {
    let val = (u64::from(asid) << 48) | ((va >> 12) & 0xfff_ffff_fffc);
    // SAFETY: ARMv8.4 outer-shareable VA TLB invalidation; caller supplies ordering barriers.
    unsafe {
        core::arch::asm!(
            ".arch armv8.4-a",
            "tlbi vae1os, {val}",
            val = in(reg) val,
            options(nostack, preserves_flags),
        );
    }
}

/// Range outer-shareable TLB invalidation for 16 KiB pages without trailing `dsb sy`
/// (`tlbi rvae1os` / `tlbi vae1os`).
#[inline(always)]
pub(crate) fn tlbi_rvae1os_range_nodsb(asid: u32, va: u64, size: u64) {
    #[cfg(target_arch = "aarch64")]
    {
        let mut pages = size >> 14;
        let mut cur_va = va;

        while pages > 0 {
            let mut scale = 0u32;
            while scale < 3 && (pages >> (5 * (scale + 1) + 1)) > 0 {
                scale += 1;
            }
            let mut num = (pages >> (5 * scale + 1)).min(31);
            if num == 0 {
                tlbi_vae1os(asid, cur_va);
                cur_va = cur_va.wrapping_add(16384);
                pages -= 1;
                continue;
            }
            let mut covered = (num + 1) << (5 * scale + 1);
            if covered > pages {
                num -= 1;
                covered = (num + 1) << (5 * scale + 1);
            }
            // ARM64 TLBI range operand (arch/arm64/include/asm/tlbflush.h):
            //   [63:48] ASID
            //   [47:46] TG    = 2 (16 KiB granule)
            //   [45:44] SCALE = scale (0..=3)
            //   [43:39] NUM   = num (0..=31)
            //   [38:37] TTL   = 0 (unknown level)
            //   [36:0]  BADDR = cur_va >> 14 (GENMASK_ULL(36, 0) = 0x1f_ffff_ffff)
            let arg = (u64::from(asid) << 48)
                | (2u64 << 46)
                | (u64::from(scale) << 44)
                | (num << 39)
                | ((cur_va >> 14) & 0x1f_ffff_ffff);
            // SAFETY: ARMv8.4 range outer-shareable TLB invalidation; caller supplies barriers.
            unsafe {
                core::arch::asm!(
                    ".arch armv8.4-a",
                    "tlbi rvae1os, {arg}",
                    arg = in(reg) arg,
                    options(nostack, preserves_flags),
                );
            }
            cur_va = cur_va.wrapping_add(covered << 14);
            pages -= covered;
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (asid, va, size);
}

/// Per-page outer-shareable TLB invalidation for 16 KiB pages without trailing `dsb sy`.
#[inline(always)]
pub(crate) fn tlbi_pages_nodsb(asid: u32, va: u64, size: u64) {
    #[cfg(target_arch = "aarch64")]
    {
        if size == 0 {
            return;
        }
        let mut page = va >> 14;
        let last = va.wrapping_add(size - 1) >> 14;
        while page <= last {
            tlbi_vae1os(asid, page << 14);
            page += 1;
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    let _ = (asid, va, size);
}
