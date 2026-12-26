// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust memory, mapping, GEM, UAT, cache maintenance, and TLB invalidation helpers for
//! `drm_aurora`.

use core::cell::UnsafeCell;
use core::fmt::Write as _;
use core::sync::atomic::{AtomicI64, AtomicU32, AtomicU8, Ordering};
use kernel::bindings;
use kernel::error::{to_result, Result};
use kernel::ffi::{c_char, c_int, c_long, c_uint, c_ulong, c_void};
use kernel::prelude::*;

#[cfg(target_arch = "aarch64")]
use core::sync::atomic::AtomicUsize;

use super::GemVmapCookie;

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

// ---------------------------------------------------------------------------
// Minimal C-macro bridge (arch/config-dependent macros without exported symbols)
// ---------------------------------------------------------------------------

#[allow(improper_ctypes)]
extern "C" {
    fn aurora_page_address(page: *mut bindings::page) -> *mut c_void;
    fn aurora_virt_to_page(cpu: *const c_void) -> *mut bindings::page;
    fn aurora_virt_to_phys(cpu: *const c_void) -> u64;
    fn aurora_memcg_put(memcg: *mut c_void);
    fn aurora_memcg_enter(memcg: *mut c_void) -> *mut c_void;
    fn aurora_memcg_leave(old: *mut c_void);
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_memcg_active() -> *mut c_void;
}

#[allow(improper_ctypes)]
extern "C" {
    fn memset_io(addr: *mut c_void, val: c_int, count: usize);
    static param_ops_uint: bindings::kernel_param_ops;
    #[cfg(CONFIG_MEMCG)]
    fn get_mem_cgroup_from_mm(mm: *mut bindings::mm_struct) -> *mut c_void;
}

// ---------------------------------------------------------------------------
// Standard memory, IO, and DMA mappings
// ---------------------------------------------------------------------------

pub(crate) fn memremap(phys: u64, size: usize, is_wb: bool) -> *mut u8 {
    let mut flags = if is_wb {
        bindings::MEMREMAP_WB
    } else {
        bindings::MEMREMAP_WC
    } as c_ulong;

    if !is_wb {
        // SAFETY: `region_intersects` queries the global iomem resource tree.
        let intersects = unsafe {
            bindings::region_intersects(
                phys,
                size,
                bindings::IORESOURCE_SYSTEM_RAM as c_ulong,
                bindings::IORES_DESC_NONE as c_ulong,
            )
        };
        if intersects == bindings::REGION_INTERSECTS as c_int {
            flags = bindings::MEMREMAP_WB as c_ulong;
        }
    }
    // SAFETY: caller provides valid physical address and size for remapping.
    unsafe { bindings::memremap(phys, size, flags) }.cast::<u8>()
}

#[inline]
pub(crate) fn mem_unmap(cpu: *mut u8, _is_wb: bool) {
    if !cpu.is_null() {
        // SAFETY: `cpu` was returned by `memremap` and is unmapped once.
        unsafe { bindings::memunmap(cpu.cast::<c_void>()) };
    }
}

pub(crate) fn ioremap_res(
    pdev: *mut bindings::platform_device,
    idx: c_int,
    name: *const c_char,
    phys_out: *mut u64,
    size_out: *mut u64,
) -> *mut c_void {
    let mut res = core::ptr::null_mut();
    if !name.is_null() {
        // SAFETY: `pdev` is a live platform_device and `name` is NUL-terminated.
        res = unsafe {
            bindings::platform_get_resource_byname(pdev, bindings::IORESOURCE_MEM, name)
        };
    }
    if res.is_null() && idx >= 0 {
        // SAFETY: `pdev` is a live platform_device and `idx` is non-negative.
        res = unsafe {
            bindings::platform_get_resource(pdev, bindings::IORESOURCE_MEM, idx as c_uint)
        };
    }
    if res.is_null() {
        return core::ptr::null_mut();
    }

    // SAFETY: `res` is a non-null resource pointer owned by `pdev`.
    let mut sz = unsafe { bindings::resource_size(res) };
    // Clamp ASC mapping to 0x4000 so it never overlaps adjacent mbox at +0x8000.
    if !name.is_null() {
        // SAFETY: `name` is a valid NUL-terminated C string.
        let cname = unsafe { CStr::from_char_ptr(name) };
        if cname.to_bytes() == b"asc" && sz > 0x4000 {
            sz = 0x4000;
        }
    }

    // SAFETY: `res` is non-null and valid for the lifetime of `pdev`.
    let (start, flags) = unsafe { ((*res).start, (*res).flags) };
    // SAFETY: maps the platform device's verified MMIO resource `[start, start + sz)`.
    let base = unsafe {
        if (flags & (bindings::IORESOURCE_MEM_NONPOSTED as c_ulong)) != 0 {
            bindings::ioremap_np(start, sz as usize)
        } else {
            bindings::ioremap(start, sz as usize)
        }
    };
    if base.is_null() {
        return core::ptr::null_mut();
    }
    if !phys_out.is_null() {
        // SAFETY: caller passed a valid writable out-pointer.
        unsafe { *phys_out = start };
    }
    if !size_out.is_null() {
        // SAFETY: caller passed a valid writable out-pointer.
        unsafe { *size_out = sz };
    }
    base
}

#[inline]
pub(crate) fn iounmap(base: *mut c_void) {
    if !base.is_null() {
        // SAFETY: `base` was returned by `ioremap_res`.
        unsafe { bindings::iounmap(base) };
    }
}

#[inline]
pub(crate) fn zero_wc(ptr: *mut c_void, len: usize) {
    // SAFETY: caller guarantees `[ptr, ptr + len)` is writable WC/MMIO memory.
    unsafe { memset_io(ptr, 0, len) };
}

pub(crate) fn alloc_mapped_page(
    dev: *mut bindings::device,
    gfp: bindings::gfp_t,
    dma_out: &mut u64,
) -> *mut u8 {
    // SAFETY: `alloc_pages(gfp, 0)` allocates one zeroed/requested page or returns null.
    let page = unsafe { bindings::alloc_pages(gfp, 0) };
    if page.is_null() {
        return core::ptr::null_mut();
    }
    if !dev.is_null() {
        // SAFETY: `dev` is a live DMA-capable device and `page` is a valid order-0 page.
        let dma = unsafe {
            bindings::dma_map_page_attrs(
                dev,
                page,
                0,
                bindings::PAGE_SIZE,
                bindings::dma_data_direction::DMA_BIDIRECTIONAL,
                0,
            )
        };
        // SAFETY: `dev` is live; checks whether `dma` failed mapping.
        if unsafe { bindings::dma_mapping_error(dev, dma) } != 0 {
            // SAFETY: `page` was allocated above with order 0.
            unsafe { bindings::__free_pages(page, 0) };
            return core::ptr::null_mut();
        }
        *dma_out = dma;
    } else {
        // SAFETY: `page` is a valid allocated page (KUnit null-device fallback).
        *dma_out = unsafe { bindings::page_to_phys(page) };
    }
    // SAFETY: `page` is a valid lowmem page allocated above.
    unsafe { aurora_page_address(page) }.cast::<u8>()
}

#[inline]
pub(crate) fn dma_alloc(dev: *mut bindings::device, size: usize) -> Option<(*mut u8, u64)> {
    #[cfg(target_arch = "aarch64")]
    const {
        assert!(bindings::PAGE_SIZE == 16384);
    }

    let mut dma = 0u64;
    if size <= bindings::PAGE_SIZE {
        let cpu = alloc_mapped_page(dev, bindings::GFP_KERNEL | bindings::__GFP_ZERO, &mut dma);
        return (!cpu.is_null()).then_some((cpu, dma));
    }

    if !dev.is_null() {
        let mut dma_addr: bindings::dma_addr_t = 0;
        // SAFETY: `dev` is a live DMA device; allocates coherent zeroed DMA memory.
        let cpu = unsafe {
            bindings::dma_alloc_attrs(
                dev,
                size,
                &mut dma_addr,
                bindings::GFP_KERNEL | bindings::__GFP_ZERO,
                0,
            )
        };
        return (!cpu.is_null()).then_some((cpu.cast::<u8>(), dma_addr));
    }

    // KUnit null-device fallback: zeroed kmalloc buffer paired with `kfree` in `dma_free`.
    // SAFETY: allocates `size` zeroed bytes via kmalloc (freed by `kfree` in `dma_free`).
    let cpu = unsafe {
        bindings::krealloc_node_align(
            core::ptr::null(),
            size,
            1,
            bindings::GFP_KERNEL | bindings::__GFP_ZERO,
            bindings::NUMA_NO_NODE,
        )
    };
    if cpu.is_null() {
        return None;
    }
    // SAFETY: `cpu` is a valid kmalloc linear-map pointer.
    dma = unsafe { aurora_virt_to_phys(cpu) };
    Some((cpu.cast::<u8>(), dma))
}

#[inline]
pub(crate) fn dma_free(dev: *mut bindings::device, size: usize, cpu: *mut u8, dma: u64) {
    if cpu.is_null() {
        return;
    }
    if size <= bindings::PAGE_SIZE {
        // SAFETY: `cpu` came from `alloc_mapped_page` (order-0 linear-map page).
        let page = unsafe { aurora_virt_to_page(cpu.cast::<c_void>()) };
        if !dev.is_null() {
            // SAFETY: unmaps the order-0 page mapped by `alloc_mapped_page`.
            unsafe {
                bindings::dma_unmap_page_attrs(
                    dev,
                    dma,
                    bindings::PAGE_SIZE,
                    bindings::dma_data_direction::DMA_BIDIRECTIONAL,
                    0,
                )
            };
        }
        // SAFETY: frees the order-0 page allocated by `alloc_mapped_page`.
        unsafe { bindings::__free_pages(page, 0) };
        return;
    }
    if !dev.is_null() {
        // SAFETY: matches `dma_alloc_attrs` call in `dma_alloc`.
        unsafe { bindings::dma_free_attrs(dev, size, cpu.cast::<c_void>(), dma, 0) };
    } else {
        // SAFETY: matches `krealloc_node_align` fallback in `dma_alloc`.
        unsafe { bindings::kfree(cpu.cast::<c_void>()) };
    }
}

// ---------------------------------------------------------------------------
// GEM read-only mmap, VMA permissions, and GEM vmap
// ---------------------------------------------------------------------------

/// # Safety
///
/// Invoked by the DRM core `mmap` path with a valid, live `obj` and a newly created `vma`
/// owned under the caller's mmap write lock.
unsafe extern "C" fn ro_gem_mmap(
    obj: *mut bindings::drm_gem_object,
    vma: *mut bindings::vm_area_struct,
) -> c_int {
    // SAFETY: DRM mmap callback passes a live `obj` and a newly created `vma` under mmap write
    // lock (same invariant as `kernel::mm::virt::VmaNew::update_flags`).
    unsafe {
        if ((*vma).__bindgen_anon_2.vm_flags & (bindings::VM_WRITE as bindings::vm_flags_t)) != 0 {
            return -(bindings::EACCES as c_int);
        }
        (*vma).__bindgen_anon_2.vm_flags &= !(bindings::VM_MAYWRITE as bindings::vm_flags_t);
        bindings::drm_gem_shmem_object_mmap(obj, vma)
    }
}

struct RoShmemFuncs {
    /// 0 = uninitialized, 1 = initializing, 2 = initialized and published.
    state: AtomicU8,
    funcs: UnsafeCell<bindings::drm_gem_object_funcs>,
}

// SAFETY: `funcs` is written once by the sole thread that transitions `state` 0 -> 1 before
// publishing `state = 2` with Release ordering; readers load `state` with Acquire before access.
unsafe impl Sync for RoShmemFuncs {}

static RO_SHMEM_FUNCS: RoShmemFuncs = RoShmemFuncs {
    state: AtomicU8::new(0),
    // SAFETY: `drm_gem_object_funcs` is a plain C vtable struct of nullable function pointers.
    funcs: UnsafeCell::new(unsafe { core::mem::zeroed() }),
};

pub(crate) fn gem_set_ro_mmap(obj: *mut bindings::drm_gem_object) {
    if obj.is_null() {
        return;
    }
    // SAFETY: `obj` is a live GEM object passed by the caller.
    let funcs = unsafe { (*obj).funcs };
    if funcs.is_null() {
        return;
    }
    if RO_SHMEM_FUNCS.state.load(Ordering::Acquire) != 2 {
        if RO_SHMEM_FUNCS
            .state
            .compare_exchange(0, 1, Ordering::Acquire, Ordering::Acquire)
            .is_ok()
        {
            // SAFETY: sole initializer; `funcs` is a valid `drm_gem_object_funcs` table.
            unsafe {
                let dst = RO_SHMEM_FUNCS.funcs.get();
                *dst = *funcs;
                (*dst).mmap = Some(ro_gem_mmap);
            }
            RO_SHMEM_FUNCS.state.store(2, Ordering::Release);
        } else {
            while RO_SHMEM_FUNCS.state.load(Ordering::Acquire) != 2 {
                // Sole caller runs in sleepable process context (after GFP_KERNEL BO allocation);
                // sleeping avoids priority-inversion livelock if a SCHED_NORMAL initializer is
                // preempted by an RT waiter under CONFIG_PREEMPT=y or CONFIG_SMP=n.
                kernel::time::delay::fsleep(kernel::time::Delta::from_micros(50));
            }
        }
    }
    // SAFETY: `RO_SHMEM_FUNCS.funcs` is permanently initialized and immutable once `state == 2`.
    unsafe { (*obj).funcs = RO_SHMEM_FUNCS.funcs.get().cast_const() };
}

#[inline]
pub(crate) fn vma_allow(
    obj: *mut bindings::drm_gem_object,
    file: *mut bindings::drm_file,
) -> Result {
    if obj.is_null() || file.is_null() {
        return Err(EINVAL);
    }
    // SAFETY: `obj` and `file` are live DRM objects for the duration of the call.
    to_result(unsafe { bindings::drm_vma_node_allow(&raw mut (*obj).vma_node, file) })
}

#[inline]
pub(crate) fn vma_revoke(obj: *mut bindings::drm_gem_object, file: *mut bindings::drm_file) {
    if !obj.is_null() && !file.is_null() {
        // SAFETY: `obj` and `file` are live DRM objects for the duration of the call.
        unsafe { bindings::drm_vma_node_revoke(&raw mut (*obj).vma_node, file) };
    }
}

#[inline]
pub(crate) fn gem_vmap(
    obj: *mut bindings::drm_gem_object,
) -> Option<(*mut u8, *mut GemVmapCookie)> {
    if obj.is_null() {
        return None;
    }
    // SAFETY: `iosys_map` is valid when all-zero (`vaddr = null, is_iomem = false`).
    let map = KBox::new(unsafe { core::mem::zeroed::<bindings::iosys_map>() }, GFP_KERNEL).ok()?;
    let map_ptr = KBox::into_raw(map);
    // SAFETY: `obj` is a live referenced GEM object and `map_ptr` is a valid `iosys_map`.
    let ret = unsafe { bindings::drm_gem_vmap(obj, map_ptr) };
    // SAFETY: `map_ptr` was allocated above and populated by `drm_gem_vmap`.
    let (is_iomem, vaddr) = unsafe { ((*map_ptr).is_iomem, (*map_ptr).__bindgen_anon_1.vaddr) };
    if ret != 0 || is_iomem || vaddr.is_null() {
        if ret == 0 {
            // SAFETY: reverses the successful `drm_gem_vmap` above.
            unsafe { bindings::drm_gem_vunmap(obj, map_ptr) };
        }
        // SAFETY: `map_ptr` came from `KBox::into_raw` above.
        drop(unsafe { KBox::from_raw(map_ptr) });
        return None;
    }
    Some((vaddr.cast::<u8>(), map_ptr.cast::<GemVmapCookie>()))
}

#[inline]
pub(crate) fn gem_vunmap(obj: *mut bindings::drm_gem_object, cookie: *mut GemVmapCookie) {
    if cookie.is_null() {
        return;
    }
    let map_ptr = cookie.cast::<bindings::iosys_map>();
    if !obj.is_null() {
        // SAFETY: `cookie` was returned by `gem_vmap` for `obj`.
        unsafe { bindings::drm_gem_vunmap(obj, map_ptr) };
    }
    // SAFETY: `map_ptr` came from `KBox::into_raw` in `gem_vmap`.
    drop(unsafe { KBox::from_raw(map_ptr) });
}

// ---------------------------------------------------------------------------
// System RAM queries and memory cgroup helpers
// ---------------------------------------------------------------------------

#[inline]
pub(crate) fn available_bytes() -> u64 {
    // SAFETY: `si_mem_available()` reads global VM availability counters with no preconditions.
    let avail: c_long = unsafe { bindings::si_mem_available() };
    (avail.max(0) as u64) << bindings::PAGE_SHIFT
}

#[inline]
pub(crate) fn sys_ram_bytes() -> u64 {
    let mut si = core::mem::MaybeUninit::<bindings::sysinfo>::zeroed();
    // SAFETY: `si` is a valid writable `struct sysinfo`.
    unsafe { bindings::si_meminfo(si.as_mut_ptr()) };
    // SAFETY: `si_meminfo` initializes `totalram` and `mem_unit`.
    let si = unsafe { si.assume_init() };
    (si.totalram as u64).wrapping_mul(u64::from(si.mem_unit))
}

#[inline]
pub(crate) fn memcg_get() -> *mut c_void {
    #[cfg(CONFIG_MEMCG)]
    // SAFETY: `current->mm` is either null (handled by `get_mem_cgroup_from_mm`) or the current
    // task's mm; returns a referenced `mem_cgroup` released via `memcg_put`.
    unsafe {
        let cur = bindings::get_current();
        get_mem_cgroup_from_mm((*cur).mm)
    }
    #[cfg(not(CONFIG_MEMCG))]
    core::ptr::null_mut()
}

#[inline]
pub(crate) fn memcg_put(memcg: *mut c_void) {
    // SAFETY: drops the reference acquired by `memcg_get` (null is ignored).
    unsafe { aurora_memcg_put(memcg) };
}

#[inline]
pub(crate) fn memcg_enter(memcg: *mut c_void) -> *mut c_void {
    // SAFETY: caller holds a reference on `memcg` and restores the returned pointer via
    // `memcg_leave`.
    unsafe { aurora_memcg_enter(memcg) }
}

#[inline]
pub(crate) fn memcg_leave(old: *mut c_void) {
    // SAFETY: restores the previous active memcg returned by `memcg_enter`.
    unsafe { aurora_memcg_leave(old) };
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline]
pub(crate) fn memcg_active() -> *mut c_void {
    // SAFETY: queries the current task/interrupt active memcg pointer.
    unsafe { aurora_memcg_active() }
}

// ---------------------------------------------------------------------------
// UAT contiguous-PTE / huge-shmem module parameters, stats, and huge tmpfs mount
// ---------------------------------------------------------------------------

static UAT_CONT_PTE: AtomicU32 = AtomicU32::new(0);
static UAT_HUGE_SHMEM: AtomicU32 = AtomicU32::new(0);
static UAT_STATS: [AtomicI64; 6] = [
    AtomicI64::new(0),
    AtomicI64::new(0),
    AtomicI64::new(0),
    AtomicI64::new(0),
    AtomicI64::new(0),
    AtomicI64::new(0),
];

struct ParamBufWriter {
    buf: *mut u8,
    cap: usize,
    pos: usize,
}

impl core::fmt::Write for ParamBufWriter {
    fn write_str(&mut self, s: &str) -> core::fmt::Result {
        let avail = self.cap.saturating_sub(self.pos);
        let n = s.len().min(avail);
        if n > 0 {
            // SAFETY: `self.buf` is valid for `self.cap + 1` writable bytes.
            unsafe {
                core::ptr::copy_nonoverlapping(s.as_ptr(), self.buf.add(self.pos), n);
            }
            self.pos += n;
        }
        Ok(())
    }
}

/// # Safety
///
/// Invoked by `kernel/params.c` with a writable `PAGE_SIZE`-byte `buf` and a valid pointer `kp`
/// to one of our static `kernel_param` descriptors.
unsafe extern "C" fn uat_stat_param_get(
    buf: *mut c_char,
    kp: *const bindings::kernel_param,
) -> c_int {
    // SAFETY: `kp` points to one of our static `kernel_param` descriptors whose `arg` stores the
    // stat index in `0..UAT_STATS.len()`.
    let idx = unsafe { (*kp).__bindgen_anon_1.arg } as usize;
    let val = UAT_STATS
        .get(idx)
        .map_or(0, |a| a.load(Ordering::Relaxed));
    let mut w = ParamBufWriter {
        buf: buf.cast::<u8>(),
        cap: bindings::PAGE_SIZE - 1,
        pos: 0,
    };
    let _ = writeln!(w, "{val}");
    // SAFETY: `w.pos <= bindings::PAGE_SIZE - 1`, so writing the NUL terminator stays in bounds
    // of the `PAGE_SIZE` sysfs parameter buffer.
    unsafe { *w.buf.add(w.pos) = 0 };
    w.pos as c_int
}

static UAT_STAT_OPS: bindings::kernel_param_ops = bindings::kernel_param_ops {
    flags: 0,
    set: None,
    get: Some(uat_stat_param_get),
    free: None,
};

const fn str_to_bytes<const N: usize>(s: &str) -> [u8; N] {
    let bytes = s.as_bytes();
    let mut out = [0u8; N];
    let mut i = 0;
    while i < N {
        out[i] = bytes[i];
        i += 1;
    }
    out
}

const fn cstr_from_bytes_const(b: &'static [u8]) -> &'static CStr {
    match CStr::from_bytes_with_nul(b) {
        Ok(c) => c,
        Err(_) => panic!("invalid CStr literal"),
    }
}

macro_rules! aurora_uint_param {
    ($static_name:ident, $modinfo_type:ident, $modinfo_desc:ident,
     $name:literal, $builtin_name:literal, $var:ident, $perm:expr, $desc:literal) => {
        const _: () = {
            #[link_section = "__param"]
            #[used(compiler)]
            static $static_name: kernel::module_param::KernelParam =
                kernel::module_param::KernelParam::new(bindings::kernel_param {
                    name: kernel::str::as_char_ptr_in_const_context(cstr_from_bytes_const(
                        if cfg!(MODULE) {
                            concat!($name, "\0").as_bytes()
                        } else {
                            concat!($builtin_name, "\0").as_bytes()
                        },
                    )),
                    #[cfg(MODULE)]
                    mod_: &raw mut bindings::__this_module,
                    #[cfg(not(MODULE))]
                    mod_: core::ptr::null_mut(),
                    ops: &raw const param_ops_uint,
                    perm: $perm,
                    level: -1,
                    flags: 0,
                    __bindgen_anon_1: bindings::kernel_param__bindgen_ty_1 {
                        arg: $var.as_ptr().cast::<c_void>(),
                    },
                });

            #[cfg(MODULE)]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_type: [u8; concat!("parmtype=", $name, ":uint\0").len()] =
                str_to_bytes(concat!("parmtype=", $name, ":uint\0"));

            #[cfg(not(MODULE))]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_type: [u8; concat!("drm_aurora.parmtype=", $name, ":uint\0").len()] =
                str_to_bytes(concat!("drm_aurora.parmtype=", $name, ":uint\0"));

            #[cfg(MODULE)]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_desc: [u8; concat!("parm=", $name, ":", $desc, "\0").len()] =
                str_to_bytes(concat!("parm=", $name, ":", $desc, "\0"));

            #[cfg(not(MODULE))]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_desc: [u8; concat!("drm_aurora.parm=", $name, ":", $desc, "\0").len()] =
                str_to_bytes(concat!("drm_aurora.parm=", $name, ":", $desc, "\0"));
        };
    };
}

macro_rules! aurora_uat_stat_param {
    ($static_name:ident, $modinfo_desc:ident, $name:literal, $builtin_name:literal,
     $idx:expr, $desc:literal) => {
        const _: () = {
            #[link_section = "__param"]
            #[used(compiler)]
            static $static_name: kernel::module_param::KernelParam =
                kernel::module_param::KernelParam::new(bindings::kernel_param {
                    name: kernel::str::as_char_ptr_in_const_context(cstr_from_bytes_const(
                        if cfg!(MODULE) {
                            concat!($name, "\0").as_bytes()
                        } else {
                            concat!($builtin_name, "\0").as_bytes()
                        },
                    )),
                    #[cfg(MODULE)]
                    mod_: &raw mut bindings::__this_module,
                    #[cfg(not(MODULE))]
                    mod_: core::ptr::null_mut(),
                    ops: core::ptr::from_ref(&UAT_STAT_OPS),
                    perm: 0o444,
                    level: -1,
                    flags: 0,
                    __bindgen_anon_1: bindings::kernel_param__bindgen_ty_1 {
                        arg: ($idx as usize) as *mut c_void,
                    },
                });

            #[cfg(MODULE)]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_desc: [u8; concat!("parm=", $name, ":", $desc, "\0").len()] =
                str_to_bytes(concat!("parm=", $name, ":", $desc, "\0"));

            #[cfg(not(MODULE))]
            #[link_section = ".modinfo"]
            #[used(compiler)]
            static $modinfo_desc: [u8; concat!("drm_aurora.parm=", $name, ":", $desc, "\0").len()] =
                str_to_bytes(concat!("drm_aurora.parm=", $name, ":", $desc, "\0"));
        };
    };
}

aurora_uint_param!(
    __PARAM_UAT_CONT_PTE,
    __MODINFO_TYPE_UAT_CONT_PTE,
    __MODINFO_DESC_UAT_CONT_PTE,
    "uat_cont_pte",
    "drm_aurora.uat_cont_pte",
    UAT_CONT_PTE,
    0o644,
    "Enable 2 MiB ARM64 contiguous L3 PTE (PTE_CONT) user UAT mappings (0=off, 1=on)"
);
aurora_uint_param!(
    __PARAM_UAT_HUGE_SHMEM,
    __MODINFO_TYPE_UAT_HUGE_SHMEM,
    __MODINFO_DESC_UAT_HUGE_SHMEM,
    "uat_huge_shmem",
    "drm_aurora.uat_huge_shmem",
    UAT_HUGE_SHMEM,
    0o444,
    "Enable huge=within_size shmem tmpfs mount for GEM BOs at probe (0=off, 1=on; also enabled when uat_cont_pte=1 at probe)"
);

aurora_uat_stat_param!(
    __PARAM_UAT_CONT_BLOCKS,
    __MODINFO_UAT_CONT_BLOCKS,
    "uat_cont_blocks",
    "drm_aurora.uat_cont_blocks",
    0,
    "Live 2 MiB PTE_CONT groups mapped"
);
aurora_uat_stat_param!(
    __PARAM_UAT_CONT_SPLITS,
    __MODINFO_UAT_CONT_SPLITS,
    "uat_cont_splits",
    "drm_aurora.uat_cont_splits",
    1,
    "Total 2 MiB PTE_CONT BBM splits"
);
aurora_uat_stat_param!(
    __PARAM_UAT_BBM_TLBI,
    __MODINFO_UAT_BBM_TLBI,
    "uat_bbm_tlbi",
    "drm_aurora.uat_bbm_tlbi",
    2,
    "Total BBM ASID TLBIs issued for large mappings"
);
aurora_uat_stat_param!(
    __PARAM_UAT_LARGE_MISS_ALIGN,
    __MODINFO_UAT_LARGE_MISS_ALIGN,
    "uat_large_miss_align",
    "drm_aurora.uat_large_miss_align",
    3,
    "Large user writes skipped for VA misalignment"
);
aurora_uat_stat_param!(
    __PARAM_UAT_LARGE_MISS_PA_ALIGN,
    __MODINFO_UAT_LARGE_MISS_PA_ALIGN,
    "uat_large_miss_pa_align",
    "drm_aurora.uat_large_miss_pa_align",
    4,
    "Aligned VA groups skipped for PA misalignment"
);
aurora_uat_stat_param!(
    __PARAM_UAT_LARGE_MISS_CONTIG,
    __MODINFO_UAT_LARGE_MISS_CONTIG,
    "uat_large_miss_contig",
    "drm_aurora.uat_large_miss_contig",
    5,
    "Aligned VA+PA groups skipped for non-contiguity"
);

#[inline]
pub(crate) fn uat_cont_enabled() -> bool {
    UAT_CONT_PTE.load(Ordering::Relaxed) != 0
}

#[inline]
pub(crate) fn uat_stat_add(id: u32, delta: i64) {
    if let Some(stat) = UAT_STATS.get(id as usize) {
        stat.fetch_add(delta, Ordering::Relaxed);
    }
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline]
pub(crate) fn uat_stat_get(id: u32) -> i64 {
    UAT_STATS
        .get(id as usize)
        .map_or(0, |stat| stat.load(Ordering::Relaxed))
}

/// Must be called single-threaded during device probe before `drm_dev_register()`.
/// Creates a `huge=within_size` shmem tmpfs mount only when opted in via either
/// `uat_huge_shmem=1` or `uat_cont_pte=1` at probe time.
pub(crate) fn huge_mnt_create(ddev: *mut bindings::drm_device) {
    if ddev.is_null()
        || (UAT_HUGE_SHMEM.load(Ordering::Relaxed) == 0
            && UAT_CONT_PTE.load(Ordering::Relaxed) == 0)
    {
        return;
    }

    #[cfg(CONFIG_TRANSPARENT_HUGEPAGE)]
    {
        // SAFETY: `ddev` is a live `drm_device` during single-threaded probe.
        if !unsafe { (*ddev).huge_mnt }.is_null() {
            return;
        }
        // SAFETY: `ddev` is a live `drm_device`; `"within_size"` is a valid NUL-terminated string.
        let mut ret = unsafe {
            bindings::drm_gem_huge_mnt_create(ddev, c"within_size".as_char_ptr())
        };
        // SAFETY: `ddev` is live during probe.
        let mut mnt = unsafe { (*ddev).huge_mnt };
        let mnt_err = if !mnt.is_null() {
            kernel::error::from_err_ptr(mnt).err().map(|e| e.to_errno())
        } else {
            None
        };
        if ret != 0 || mnt_err.is_some() {
            if let Some(err) = mnt_err {
                ret = err;
            }
            // SAFETY: clears an error-pointer `huge_mnt` during single-threaded probe.
            unsafe { (*ddev).huge_mnt = core::ptr::null_mut() };
            mnt = core::ptr::null_mut();
        }
        // SAFETY: `ddev->dev` is the live parent device during probe.
        let raw_dev = unsafe { (*ddev).dev };
        if ret != 0 {
            if !raw_dev.is_null() {
                // SAFETY: `raw_dev` is valid for the duration of probe.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(raw_dev) };
                dev_warn!(dev, "drm_aurora: huge shmem mount failed ({})\n", ret);
            }
        } else if !mnt.is_null() {
            const SZ_2M: usize = 2 * 1024 * 1024;
            let compact_order = (SZ_2M / bindings::PAGE_SIZE).trailing_zeros();
            // SAFETY: `ddev` is live and `huge_mnt` was just created above.
            unsafe { bindings::drm_gem_huge_mnt_set_compact_order(ddev, compact_order) };
            // SAFETY: reads back the configured compact order on `ddev`.
            let configured = unsafe { (*ddev).huge_compact_order };
            if !raw_dev.is_null() {
                // SAFETY: `raw_dev` is valid for the duration of probe.
                let dev: &kernel::device::Device =
                    unsafe { kernel::device::Device::from_raw(raw_dev) };
                dev_info!(
                    dev,
                    "drm_aurora: huge shmem mount active (within_size, compact_order={})\n",
                    configured
                );
            }
        }
    }

    #[cfg(not(CONFIG_TRANSPARENT_HUGEPAGE))]
    {
        // SAFETY: `ddev->dev` is the live parent device during probe.
        let raw_dev = unsafe { (*ddev).dev };
        if !raw_dev.is_null() {
            // SAFETY: `raw_dev` is valid for the duration of probe.
            let dev: &kernel::device::Device =
                unsafe { kernel::device::Device::from_raw(raw_dev) };
            dev_warn!(
                dev,
                "drm_aurora: huge shmem mount failed ({})\n",
                -(bindings::EOPNOTSUPP as c_int)
            );
        }
    }
}
