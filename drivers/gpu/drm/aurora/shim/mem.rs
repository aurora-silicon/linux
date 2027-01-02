// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust memory, mapping, GEM, UAT, cache maintenance, and TLB invalidation helpers for
//! `drm_aurora`.

use core::cell::UnsafeCell;
use core::fmt::Write as _;
use core::sync::atomic::{AtomicI64, AtomicIsize, AtomicU32, AtomicU8, Ordering};
use kernel::bindings;
use kernel::error::{to_result, Result};
use kernel::ffi::{c_char, c_int, c_long, c_uint, c_ulong, c_void};
use kernel::prelude::*;

#[cfg(target_arch = "aarch64")]
use core::sync::atomic::AtomicUsize;

use super::{FwMemHandle, GemVmapCookie, SgCursor, SgSeekCache};

/// Cached data-cache minimum line size in bytes (`4 << CTR_EL0.DminLine`).
#[cfg(target_arch = "aarch64")]
static DCACHE_STRIDE_CACHED: AtomicUsize = AtomicUsize::new(0);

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
    DCACHE_STRIDE_CACHED.store(stride, Ordering::Relaxed);
    stride
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
fn dcache_line_size() -> usize {
    let stride = DCACHE_STRIDE_CACHED.load(Ordering::Relaxed);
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
    fn aurora_vmap_pages(pages: *mut *mut bindings::page, nr_pages: c_uint, wc: bool)
        -> *mut c_void;
    fn aurora_page_is_file_lru(page: *mut bindings::page) -> bool;
    #[cfg(CONFIG_MM_SUBPAGE)]
    fn aurora_mm_page_size(mm: *const bindings::mm_struct) -> c_ulong;
    fn aurora_memcg_put(memcg: *mut c_void);
    fn aurora_memcg_enter(memcg: *mut c_void) -> *mut c_void;
    fn aurora_memcg_leave(old: *mut c_void);
    #[cfg(CONFIG_KUNIT = "y")]
    fn aurora_memcg_active() -> *mut c_void;
}

#[allow(improper_ctypes)]
extern "C" {
    fn vunmap(addr: *const c_void);
    fn memset_io(addr: *mut c_void, val: c_int, count: usize);
    static param_ops_uint: bindings::kernel_param_ops;
    #[cfg(CONFIG_SWAP)]
    static mut nr_swap_pages: bindings::atomic_long_t;
    #[cfg(CONFIG_MEMCG)]
    fn get_mem_cgroup_from_mm(mm: *mut bindings::mm_struct) -> *mut c_void;
    #[cfg(CONFIG_SHMEM)]
    fn shmem_mapping(mapping: *const bindings::address_space) -> bool;
    #[cfg(CONFIG_MM_SUBPAGE)]
    fn pin_user_fragments_remote(
        mm: *mut bindings::mm_struct,
        start: c_ulong,
        length: c_ulong,
        gup_flags: c_uint,
        fragments: *mut UserPageFragment,
        capacity: c_ulong,
    ) -> c_long;
    #[cfg(CONFIG_MM_SUBPAGE)]
    fn release_user_fragments(fragments: *mut UserPageFragment, count: c_ulong, dirty: bool);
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

/// Returns `(pages_bounded_reclaim, mapping gfp mask)` of a shmem GEM object, for tracing a
/// failed restore. Takes the object's reservation lock.
pub(crate) fn gem_reclaim_state(obj: *mut bindings::drm_gem_object) -> (bool, u32) {
    if obj.is_null() {
        return (false, 0);
    }
    // SAFETY: `obj` is a live shmem GEM object owned by the caller, so it is the `base` of a
    // `drm_gem_shmem_object`. Its reservation lock, which cannot fail without an acquire context,
    // is held across the reads of the reclaim flag and the mapping's gfp mask.
    unsafe {
        let shmem = kernel::container_of!(obj, bindings::drm_gem_shmem_object, base);
        bindings::dma_resv_lock((*obj).resv, core::ptr::null_mut());
        let bounded = (*shmem).pages_bounded_reclaim;
        let filp = (*obj).filp;
        let gfp = if filp.is_null() || (*filp).f_mapping.is_null() {
            0
        } else {
            (*(*filp).f_mapping).gfp_mask
        };
        bindings::dma_resv_unlock((*obj).resv);
        (bounded, gfp)
    }
}

// ---------------------------------------------------------------------------
// System RAM queries and memory cgroup helpers
// ---------------------------------------------------------------------------

#[inline]
fn available_bytes() -> u64 {
    // SAFETY: `si_mem_available()` reads global VM availability counters with no preconditions.
    let avail: c_long = unsafe { bindings::si_mem_available() };
    (avail.max(0) as u64) << bindings::PAGE_SHIFT
}

/// # Safety
///
/// `ptr` must point to a live, properly aligned kernel `atomic_long_t`.
#[inline]
unsafe fn read_atomic_long(ptr: *const bindings::atomic_long_t) -> isize {
    const {
        assert!(
            core::mem::size_of::<bindings::atomic_long_t>() == core::mem::size_of::<AtomicIsize>()
                && core::mem::align_of::<bindings::atomic_long_t>()
                    == core::mem::align_of::<AtomicIsize>()
        );
    }
    // SAFETY: caller guarantees `ptr` points to a live `atomic_long_t`; size and alignment match
    // `AtomicIsize`, and `atomic_long_read` performs a relaxed load.
    unsafe { AtomicIsize::from_ptr(ptr.cast_mut().cast::<isize>()).load(Ordering::Relaxed) }
}

#[inline]
fn global_node_page_state_pages(item: bindings::node_stat_item) -> u64 {
    const {
        assert!(
            (bindings::node_stat_item_NR_ACTIVE_ANON as usize)
                < (bindings::node_stat_item_NR_VM_NODE_STAT_ITEMS as usize)
        );
        assert!(
            (bindings::node_stat_item_NR_INACTIVE_ANON as usize)
                < (bindings::node_stat_item_NR_VM_NODE_STAT_ITEMS as usize)
        );
    }
    let idx = item as usize;
    if idx >= bindings::node_stat_item_NR_VM_NODE_STAT_ITEMS as usize {
        return 0;
    }
    // SAFETY: `bindings::vm_node_stat` is an exported `[atomic_long_t; NR_VM_NODE_STAT_ITEMS]`
    // (`mm/vmstat.c`) and `idx` was bounds-checked above.
    let x = unsafe {
        let ptr = (&raw const bindings::vm_node_stat)
            .cast::<bindings::atomic_long_t>()
            .add(idx);
        read_atomic_long(ptr)
    };
    let x = if cfg!(CONFIG_SMP) { x.max(0) } else { x };
    x as c_ulong as u64
}

/// Free swap in bytes (`get_nr_swap_pages()`): one relaxed load, 0 without `CONFIG_SWAP`.
#[inline]
pub(crate) fn swap_free_bytes() -> u64 {
    #[cfg(CONFIG_SWAP)]
    // SAFETY: `nr_swap_pages` is an exported global `atomic_long_t` (`mm/swapfile.c`) whenever
    // `CONFIG_SWAP` is enabled.
    let swap_pages = unsafe { read_atomic_long(&raw mut nr_swap_pages) };
    #[cfg(not(CONFIG_SWAP))]
    let swap_pages: isize = 0;
    (swap_pages.max(0) as u64) << bindings::PAGE_SHIFT
}

#[inline]
pub(crate) fn mem_headroom() -> crate::gem::MemHeadroom {
    let avail = available_bytes();
    let swap_free = swap_free_bytes();
    let anon_pages = global_node_page_state_pages(bindings::node_stat_item_NR_ACTIVE_ANON)
        .wrapping_add(global_node_page_state_pages(
            bindings::node_stat_item_NR_INACTIVE_ANON,
        ));
    crate::gem::MemHeadroom {
        avail,
        swap_free,
        evictable_anon: anon_pages << bindings::PAGE_SHIFT,
    }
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

static UAT_CONT_PTE: AtomicU32 = AtomicU32::new(1);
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
    "Enable 2 MiB ARM64 contiguous L3 PTE (PTE_CONT) user UAT mappings (0=off, 1=on, default=1)"
);
aurora_uint_param!(
    __PARAM_UAT_HUGE_SHMEM,
    __MODINFO_TYPE_UAT_HUGE_SHMEM,
    __MODINFO_DESC_UAT_HUGE_SHMEM,
    "uat_huge_shmem",
    "drm_aurora.uat_huge_shmem",
    UAT_HUGE_SHMEM,
    0o444,
    "Enable huge=within_size shmem tmpfs mount for GEM BOs at probe (0=off, 1=on, default=0)"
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
/// Creates a `huge=within_size` shmem tmpfs mount at probe only when explicitly
/// opted in via `uat_huge_shmem=1`.
pub(crate) fn huge_mnt_create(ddev: *mut bindings::drm_device) {
    if ddev.is_null() || UAT_HUGE_SHMEM.load(Ordering::Relaxed) == 0 {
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

// ---------------------------------------------------------------------------
// Page-table page allocator and multi-order firmware memory pool
// ---------------------------------------------------------------------------

#[inline]
pub(crate) fn pt_alloc(dev: *mut bindings::device) -> Option<(*mut u8, u64)> {
    let mut dma = 0u64;
    let cpu = alloc_mapped_page(
        dev,
        bindings::GFP_KERNEL_ACCOUNT | bindings::__GFP_ZERO,
        &mut dma,
    );
    (!cpu.is_null()).then_some((cpu, dma))
}

const AURORA_MEM_WC: c_uint = 1 << 0;
const AURORA_MEM_VMAP: c_uint = 1 << 1;
const AURORA_MEM_ACCOUNT: c_uint = 1 << 2;

const GFP_DIRECT_RECLAIM: bindings::gfp_t = 1 << bindings::___GFP_DIRECT_RECLAIM_BIT;
#[cfg(CONFIG_KUNIT = "y")]
const GFP_KSWAPD_RECLAIM: bindings::gfp_t = 1 << bindings::___GFP_KSWAPD_RECLAIM_BIT;
#[cfg(CONFIG_KUNIT = "y")]
const GFP_ZERO_BIT: bindings::gfp_t = 1 << bindings::___GFP_ZERO_BIT;
const GFP_ACCOUNT_BIT: bindings::gfp_t = 1 << bindings::___GFP_ACCOUNT_BIT;
const GFP_NORETRY_BIT: bindings::gfp_t = 1 << bindings::___GFP_NORETRY_BIT;
const GFP_NOWARN_BIT: bindings::gfp_t = 1 << bindings::___GFP_NOWARN_BIT;
const GFP_NOMEMALLOC_BIT: bindings::gfp_t = 1 << bindings::___GFP_NOMEMALLOC_BIT;

struct MemChunk {
    page: *mut bindings::page,
    dma: bindings::dma_addr_t,
    order: c_uint,
}

struct FwMem {
    dev: *mut bindings::device,
    /// Every page of the object in order, for vmap and CPU writes.
    pages: KVVec<*mut bindings::page>,
    /// The chunks the pages came in, each freed as allocated.
    chunks: KVVec<MemChunk>,
    cpu: *mut c_void,
    nr_pages: usize,
    filled: usize,
    flags: c_uint,
    vmapped: bool,
}

/// Objects allocated and not yet freed, for the KUnit cases.
static AURORA_MEM_LIVE: AtomicIsize = AtomicIsize::new(0);

#[inline]
fn mem_chunk_gfp_flags(order: c_uint, account: bool) -> bindings::gfp_t {
    let mut gfp = bindings::GFP_KERNEL | bindings::__GFP_ZERO;
    if account {
        gfp |= GFP_ACCOUNT_BIT;
    }
    if order != 0 {
        gfp = (gfp & !GFP_DIRECT_RECLAIM) | GFP_NORETRY_BIT | GFP_NOWARN_BIT | GFP_NOMEMALLOC_BIT;
    }
    gfp
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn mem_chunk_gfp_bits(order: c_uint, account: bool) -> c_uint {
    let gfp = mem_chunk_gfp_flags(order, account);
    let mut bits: c_uint = 0;
    if (gfp & GFP_DIRECT_RECLAIM) != 0 {
        bits |= 1 << 0;
    }
    if (gfp & GFP_KSWAPD_RECLAIM) != 0 {
        bits |= 1 << 1;
    }
    if (gfp & GFP_ZERO_BIT) != 0 {
        bits |= 1 << 2;
    }
    if (gfp & GFP_ACCOUNT_BIT) != 0 {
        bits |= 1 << 3;
    }
    if (gfp & GFP_NORETRY_BIT) != 0 {
        bits |= 1 << 4;
    }
    bits
}

pub(crate) fn mem_new(
    dev: *mut bindings::device,
    nr_pages: usize,
    flags: c_uint,
) -> *mut FwMemHandle {
    if nr_pages == 0 {
        return core::ptr::null_mut();
    }
    let Ok(pages) = KVVec::with_capacity(nr_pages, GFP_KERNEL) else {
        return core::ptr::null_mut();
    };
    let Ok(chunks) = KVVec::with_capacity(nr_pages, GFP_KERNEL) else {
        return core::ptr::null_mut();
    };
    let Ok(fw) = KBox::new(
        FwMem {
            dev,
            pages,
            chunks,
            cpu: core::ptr::null_mut(),
            nr_pages,
            filled: 0,
            flags,
            vmapped: false,
        },
        GFP_KERNEL,
    ) else {
        return core::ptr::null_mut();
    };
    AURORA_MEM_LIVE.fetch_add(1, Ordering::Relaxed);
    KBox::into_raw(fw).cast::<FwMemHandle>()
}

pub(crate) fn mem_add_chunk(handle: *mut FwMemHandle, order: c_uint) -> c_int {
    if handle.is_null() || order > bindings::MAX_PAGE_ORDER {
        return -(bindings::EINVAL as c_int);
    }
    // SAFETY: `handle` is an exclusive live `FwMem` created by `mem_new`.
    let m = unsafe { &mut *handle.cast::<FwMem>() };
    let n = 1usize << order;
    if n > m.nr_pages - m.filled {
        return -(bindings::EINVAL as c_int);
    }
    let gfp = mem_chunk_gfp_flags(order, (m.flags & AURORA_MEM_ACCOUNT) != 0);
    // SAFETY: allocates `2^order` contiguous pages with validated `order <= MAX_PAGE_ORDER`.
    let page = unsafe { bindings::alloc_pages(gfp, order) };
    if page.is_null() {
        return -(bindings::ENOMEM as c_int);
    }
    if (m.flags & AURORA_MEM_WC) != 0 {
        // SAFETY: `page` is a valid lowmem allocation of `PAGE_SIZE << order` bytes.
        let addr = unsafe { aurora_page_address(page) }.cast::<u8>();
        flush_inval_range_nodsb(addr, bindings::PAGE_SIZE << order);
    }
    let dma = if !m.dev.is_null() {
        let attrs = if (m.flags & AURORA_MEM_WC) != 0 {
            bindings::DMA_ATTR_SKIP_CPU_SYNC as c_ulong
        } else {
            0
        };
        // SAFETY: `m.dev` is live and `page` is a valid `order`-sized allocation.
        let dma = unsafe {
            bindings::dma_map_page_attrs(
                m.dev,
                page,
                0,
                bindings::PAGE_SIZE << order,
                bindings::dma_data_direction::DMA_BIDIRECTIONAL,
                attrs,
            )
        };
        // SAFETY: checks whether `dma` failed mapping on `m.dev`.
        if unsafe { bindings::dma_mapping_error(m.dev, dma) } != 0 {
            // SAFETY: frees the `order`-sized page allocation just obtained above.
            unsafe { bindings::__free_pages(page, order) };
            return -(bindings::ENOMEM as c_int);
        }
        dma
    } else {
        // SAFETY: `page` is a valid allocated page (KUnit null-device fallback).
        unsafe { bindings::page_to_phys(page) }
    };

    // Capacity was pre-allocated to `nr_pages` in `mem_new`, so pushes never reallocate.
    if m.chunks.push_within_capacity(MemChunk { page, dma, order }).is_err() {
        if !m.dev.is_null() {
            // SAFETY: unmaps the chunk just mapped above.
            unsafe {
                bindings::dma_unmap_page_attrs(
                    m.dev,
                    dma,
                    bindings::PAGE_SIZE << order,
                    bindings::dma_data_direction::DMA_BIDIRECTIONAL,
                    0,
                )
            };
        }
        // SAFETY: frees the chunk just allocated above.
        unsafe { bindings::__free_pages(page, order) };
        return -(bindings::ENOMEM as c_int);
    }
    for i in 0..n {
        // SAFETY: `page` is a contiguous `2^order` page block; `i < n` stays in bounds.
        let sub = unsafe { page.add(i) };
        let _ = m.pages.push_within_capacity(sub);
    }
    m.filled += n;
    0
}

pub(crate) fn mem_finish(
    handle: *mut FwMemHandle,
    pages_out: *mut u64,
    max_pages: usize,
    cpu_out: *mut *mut c_void,
) -> c_int {
    if handle.is_null() || pages_out.is_null() || cpu_out.is_null() {
        return -(bindings::EINVAL as c_int);
    }
    // SAFETY: `handle` is an exclusive live `FwMem` created by `mem_new`.
    let m = unsafe { &mut *handle.cast::<FwMem>() };
    if m.filled != m.nr_pages || m.nr_pages > max_pages {
        return -(bindings::EINVAL as c_int);
    }

    let mut out_idx = 0usize;
    for c in m.chunks.iter() {
        let n = 1usize << c.order;
        for j in 0..n {
            // SAFETY: `out_idx < m.nr_pages <= max_pages`, within caller's `pages_out` buffer.
            unsafe {
                *pages_out.add(out_idx) = c.dma + (j * bindings::PAGE_SIZE) as u64;
            }
            out_idx += 1;
        }
    }
    if (m.flags & AURORA_MEM_WC) != 0 {
        dsb_sy();
    }
    // SAFETY: `cpu_out` was checked non-null above.
    unsafe { *cpu_out = core::ptr::null_mut() };
    if (m.flags & AURORA_MEM_VMAP) == 0 {
        return 0;
    }

    if (m.flags & AURORA_MEM_WC) != 0 {
        // SAFETY: `m.pages` holds `m.nr_pages` valid page pointers.
        m.cpu = unsafe { aurora_vmap_pages(m.pages.as_mut_ptr(), m.nr_pages as c_uint, true) };
        m.vmapped = true;
    } else if m.nr_pages == 1 {
        // SAFETY: `m.pages[0]` is a valid lowmem page.
        m.cpu = unsafe { aurora_page_address(m.pages[0]) };
        m.vmapped = false;
    } else {
        // SAFETY: `m.pages` holds `m.nr_pages` valid page pointers.
        m.cpu = unsafe { aurora_vmap_pages(m.pages.as_mut_ptr(), m.nr_pages as c_uint, false) };
        m.vmapped = true;
    }
    if m.cpu.is_null() {
        return -(bindings::ENOMEM as c_int);
    }
    // SAFETY: `cpu_out` is a valid writable out-pointer.
    unsafe { *cpu_out = m.cpu };
    0
}

fn pages_write(pages: &[*mut bindings::page], mut off: usize, mut src: *const u8, len: usize) {
    let end = off + len;
    let page_mask = bindings::PAGE_SIZE - 1;
    while off < end {
        let in_page = off & page_mask;
        let n = (bindings::PAGE_SIZE - in_page).min(end - off);
        let page = pages[off >> bindings::PAGE_SHIFT];
        // SAFETY: `page` is a valid page owned by the `FwMem` object.
        let va = unsafe { bindings::kmap_local_page(page) }.cast::<u8>();
        // SAFETY: `in_page + n <= PAGE_SIZE`; `src` is either null or valid for `n` bytes.
        unsafe {
            let dst = va.add(in_page);
            if !src.is_null() {
                core::ptr::copy_nonoverlapping(src, dst, n);
                src = src.add(n);
            } else {
                core::ptr::write_bytes(dst, 0, n);
            }
            clean_range_nodsb(dst, n);
            bindings::kunmap_local(va.cast::<c_void>());
        }
        off += n;
        #[cfg(not(CONFIG_PREEMPTION))]
        // SAFETY: voluntary preemption point in sleepable context, matching `cond_resched()`.
        unsafe {
            bindings::__cond_resched();
        }
    }
    #[cfg(target_arch = "aarch64")]
    dsb_sy();
}

pub(crate) fn mem_write(
    handle: *mut FwMemHandle,
    off: usize,
    src: *const c_void,
    len: usize,
) -> c_int {
    if handle.is_null() {
        return -(bindings::EINVAL as c_int);
    }
    // SAFETY: `handle` is a live complete `FwMem` object.
    let m = unsafe { &*handle.cast::<FwMem>() };
    if m.filled != m.nr_pages {
        return -(bindings::EINVAL as c_int);
    }
    if len == 0 {
        return 0;
    }
    let Some(end) = off.checked_add(len) else {
        return -(bindings::EINVAL as c_int);
    };
    if end > m.nr_pages * bindings::PAGE_SIZE {
        return -(bindings::EINVAL as c_int);
    }
    pages_write(&m.pages, off, src.cast::<u8>(), len);
    0
}

#[cfg(CONFIG_KUNIT = "y")]
#[inline]
pub(crate) fn mem_live() -> core::ffi::c_long {
    AURORA_MEM_LIVE.load(Ordering::Relaxed) as core::ffi::c_long
}

pub(crate) fn fw_free(handle: *mut FwMemHandle) {
    if handle.is_null() {
        return;
    }
    // SAFETY: `handle` was created by `mem_new` via `KBox::into_raw` and is freed once.
    let m = unsafe { KBox::from_raw(handle.cast::<FwMem>()) };
    if m.vmapped && !m.cpu.is_null() {
        // SAFETY: `m.cpu` came from `aurora_vmap_pages`.
        unsafe { vunmap(m.cpu) };
    }
    for c in m.chunks.iter() {
        if !m.dev.is_null() {
            // SAFETY: unmaps the DMA chunk mapped in `mem_add_chunk`.
            unsafe {
                bindings::dma_unmap_page_attrs(
                    m.dev,
                    c.dma,
                    bindings::PAGE_SIZE << c.order,
                    bindings::dma_data_direction::DMA_BIDIRECTIONAL,
                    0,
                )
            };
        }
        // SAFETY: frees the `c.order`-order page block allocated in `mem_add_chunk`.
        unsafe { bindings::__free_pages(c.page, c.order) };
    }
    drop(m);
    AURORA_MEM_LIVE.fetch_sub(1, Ordering::Relaxed);
}

// ---------------------------------------------------------------------------
// Scatter-gather cursor and lazy O(log n) seek cache
// ---------------------------------------------------------------------------

pub(crate) fn sg_cursor_init(
    c: &mut SgCursor,
    sgt: *mut bindings::sg_table,
    start: usize,
    count: usize,
) -> c_int {
    if sgt.is_null() || count == 0 {
        return -(bindings::EINVAL as c_int);
    }
    let page_sz = bindings::PAGE_SIZE as u64;
    let skip = (start as u64).wrapping_mul(page_sz);
    let need = (start.wrapping_add(count) as u64).wrapping_mul(page_sz);
    let mut seen = 0u64;
    c.sg = core::ptr::null_mut();

    // SAFETY: `sgt` is a live DMA-mapped `sg_table` with `(*sgt).nents` entries starting at `sgl`.
    let (mut sg, nents) = unsafe { ((*sgt).sgl, (*sgt).nents) };
    for i in 0..nents {
        if sg.is_null() {
            break;
        }
        // SAFETY: `sg` is a valid entry within `sgt`.
        let len = u64::from(unsafe { bindings::sg_dma_len(sg) });
        if c.sg.is_null() && skip < seen.wrapping_add(len) {
            c.sg = sg;
            c.left = nents - i;
            c.off = skip - seen;
        }
        seen = seen.wrapping_add(len);
        if seen >= need {
            return 0;
        }
        // SAFETY: advances to the next entry in the scatterlist chain.
        sg = unsafe { bindings::sg_next(sg) };
    }
    -(bindings::EINVAL as c_int)
}

/// Fills `out` with the DMA addresses of the next `out.len()` pages from `c`, which init counted.
#[inline]
pub(crate) fn sg_cursor_fill(c: &mut SgCursor, out: &mut [u64]) {
    let page_sz = bindings::PAGE_SIZE as u64;
    for dst in out.iter_mut() {
        // Mirror sg_dma_address() and sg_dma_len() without two out-of-line
        // helper calls per page. The DMA length can differ from the CPU length.
        // SAFETY: init validated the range and the mapping lives through the walk.
        let (addr, len) = unsafe {
            #[cfg(CONFIG_NEED_SG_DMA_LENGTH)]
            let len = (*c.sg).dma_length;
            #[cfg(not(CONFIG_NEED_SG_DMA_LENGTH))]
            let len = (*c.sg).length;
            ((*c.sg).dma_address, u64::from(len))
        };
        *dst = addr + c.off;
        c.off += page_sz;
        if c.off >= len && c.left > 1 {
            // SAFETY: `c.left > 1` guarantees a following scatterlist entry exists.
            c.sg = unsafe { bindings::sg_next(c.sg) };
            c.left -= 1;
            c.off = 0;
        }
    }
}

pub(crate) fn sg_seek_cache_free(cache: &mut SgSeekCache) {
    if !cache.sgs.is_null() {
        // SAFETY: `cache.sgs` was allocated with `kvrealloc_node_align` in `sg_seek_build`.
        unsafe { bindings::kvfree(cache.sgs.cast::<c_void>()) };
    }
    if !cache.ends.is_null() {
        // SAFETY: `cache.ends` was allocated with `kvrealloc_node_align` in `sg_seek_build`.
        unsafe { bindings::kvfree(cache.ends.cast::<c_void>()) };
    }
    // Reset fields in place rather than `*cache = SgSeekCache::new()` to avoid invoking
    // `Drop::drop` recursively when called from `<SgSeekCache as Drop>::drop`.
    cache.sgt = core::ptr::null_mut();
    cache.sgs = core::ptr::null_mut();
    cache.ends = core::ptr::null_mut();
    cache.nents = 0;
    cache.indexed = 0;
    cache.prefix_bytes = 0;
    cache.total_bytes = 0;
    cache.nonzero_seeks = 0;
    cache.backing_gen = 0;
}

fn sg_seek_build(cache: &mut SgSeekCache, sgt: *mut bindings::sg_table) {
    if sgt.is_null() {
        return;
    }
    // SAFETY: `sgt` is a live `sg_table`.
    let (mut sg, nents) = unsafe { ((*sgt).sgl, (*sgt).nents) };
    if nents <= 1 {
        return;
    }
    let n = nents as usize;
    let sgs_bytes = match n.checked_mul(core::mem::size_of::<*mut bindings::scatterlist>()) {
        Some(b) => b,
        None => return,
    };
    let ends_bytes = match n.checked_mul(core::mem::size_of::<u64>()) {
        Some(b) => b,
        None => return,
    };
    let gfp = bindings::GFP_KERNEL_ACCOUNT | bindings::__GFP_ZERO;
    // SAFETY: zeroed kvcalloc equivalent; freed by `kvfree` in `sg_seek_cache_free`.
    let sgs = unsafe {
        bindings::kvrealloc_node_align(
            core::ptr::null(),
            sgs_bytes,
            core::mem::align_of::<*mut bindings::scatterlist>(),
            gfp,
            bindings::NUMA_NO_NODE,
        )
    }
    .cast::<*mut bindings::scatterlist>();
    if sgs.is_null() {
        return;
    }
    // SAFETY: zeroed kvcalloc equivalent; freed by `kvfree` in `sg_seek_cache_free`.
    let ends = unsafe {
        bindings::kvrealloc_node_align(
            core::ptr::null(),
            ends_bytes,
            core::mem::align_of::<u64>(),
            gfp,
            bindings::NUMA_NO_NODE,
        )
    }
    .cast::<u64>();
    if ends.is_null() {
        // SAFETY: frees `sgs` allocated above.
        unsafe { bindings::kvfree(sgs.cast::<c_void>()) };
        return;
    }

    let page_mask = (bindings::PAGE_SIZE as u64) - 1;
    let mut indexed = 0u32;
    let mut seen = 0u64;
    let mut prefix = 0u64;
    let mut valid_prefix = true;

    for _ in 0..nents {
        if sg.is_null() {
            break;
        }
        // SAFETY: `sg` is a valid scatterlist entry within `sgt`.
        let len = u64::from(unsafe { bindings::sg_dma_len(sg) });
        if valid_prefix && (len == 0 || (len & page_mask) != 0 || len > u64::MAX - seen) {
            valid_prefix = false;
        }
        seen = seen.saturating_add(len);
        if valid_prefix {
            let idx = indexed as usize;
            // SAFETY: `idx < nents`, within both `sgs` and `ends` allocations.
            unsafe {
                *sgs.add(idx) = sg;
                *ends.add(idx) = seen;
            }
            indexed += 1;
            prefix = seen;
        }
        // SAFETY: advances along `sgt`'s scatterlist chain.
        sg = unsafe { bindings::sg_next(sg) };
    }

    cache.sgt = sgt;
    cache.sgs = sgs;
    cache.ends = ends;
    cache.nents = nents;
    cache.indexed = indexed;
    cache.prefix_bytes = prefix;
    cache.total_bytes = seen;
}

pub(crate) fn sg_cursor_init_indexed(
    c: &mut SgCursor,
    cache: &mut SgSeekCache,
    sgt: *mut bindings::sg_table,
    backing_gen: u64,
    start: usize,
    count: usize,
) -> c_int {
    if sgt.is_null() || count == 0 {
        return -(bindings::EINVAL as c_int);
    }
    // SAFETY: `sgt` is a live `sg_table`.
    let nents = unsafe { (*sgt).nents };

    // Fast paths: zero-offset or single-segment stay allocation-free.
    if start == 0 || nents <= 1 {
        return sg_cursor_init(c, sgt, start, count);
    }

    // A released shmem table is kfree()d and a later rebuild may reuse its address and entry
    // count, so the table pointer alone cannot tell a stale index apart: the owner bumps
    // `backing_gen` before each release.
    if cache.sgt != sgt || cache.nents != nents || cache.backing_gen != backing_gen {
        sg_seek_cache_free(cache);
        cache.sgt = sgt;
        cache.nents = nents;
        cache.backing_gen = backing_gen;
    }

    // Keep the first nonzero seek linear without index allocation.
    if cache.ends.is_null() {
        if cache.nonzero_seeks == 0 {
            cache.nonzero_seeks = 1;
            return sg_cursor_init(c, sgt, start, count);
        }
        sg_seek_build(cache, sgt);
        if cache.ends.is_null() {
            return sg_cursor_init(c, sgt, start, count);
        }
    }

    let max_pages = (u64::MAX >> bindings::PAGE_SHIFT) as usize;
    if start > max_pages || count > max_pages - start {
        return -(bindings::EINVAL as c_int);
    }
    let page_sz = bindings::PAGE_SIZE as u64;
    let skip = (start as u64) * page_sz;
    let need = ((start + count) as u64) * page_sz;
    if need > cache.total_bytes {
        return -(bindings::EINVAL as c_int);
    }

    if cache.indexed > 0 && skip < cache.prefix_bytes {
        let mut lo = 0u32;
        let mut hi = cache.indexed;
        while lo < hi {
            let mid = lo + (hi - lo) / 2;
            // SAFETY: `mid < cache.indexed <= cache.nents`.
            if unsafe { *cache.ends.add(mid as usize) } <= skip {
                lo = mid + 1;
            } else {
                hi = mid;
            }
        }
        // SAFETY: `lo < cache.indexed <= cache.nents`.
        c.sg = unsafe { *cache.sgs.add(lo as usize) };
        c.left = cache.nents - lo;
        let prev_end = if lo > 0 {
            // SAFETY: `lo > 0` and `lo < cache.indexed <= cache.nents`, so `lo - 1` is in bounds.
            unsafe { *cache.ends.add((lo - 1) as usize) }
        } else {
            0
        };
        c.off = skip - prev_end;
        return 0;
    }

    // Past the valid prefix: fall back to linear scan for identical error semantics.
    sg_cursor_init(c, sgt, start, count)
}

/// # Safety
///
/// `sg` must point to a valid, writable `struct scatterlist` entry in a test table.
#[cfg(CONFIG_KUNIT = "y")]
#[inline]
unsafe fn sg_set_dma(sg: *mut bindings::scatterlist, addr: u64, len: u32) {
    // SAFETY: caller passes a valid scatterlist entry in a test table.
    unsafe {
        (*sg).dma_address = addr;
        #[cfg(CONFIG_NEED_SG_DMA_LENGTH)]
        {
            (*sg).dma_length = len;
        }
        #[cfg(not(CONFIG_NEED_SG_DMA_LENGTH))]
        {
            (*sg).length = len;
        }
    }
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn sg_cursor_selftest() -> c_int {
    const SZ_1G: u64 = 1u64 << 30;
    let page_sz = bindings::PAGE_SIZE as u64;
    let base: [u64; 3] = [SZ_1G, 2 * SZ_1G, 3 * SZ_1G];
    let pages: [u32; 3] = [2, 1, 3];
    let want: [u64; 4] = [SZ_1G + page_sz, 2 * SZ_1G, 3 * SZ_1G, 3 * SZ_1G + page_sz];
    let mut c = SgCursor {
        sg: core::ptr::null_mut(),
        left: 0,
        off: 0,
    };
    let mut sgt = core::mem::MaybeUninit::<bindings::sg_table>::zeroed();
    // SAFETY: allocates a 3-entry scatterlist table freed before return.
    if unsafe { bindings::sg_alloc_table(sgt.as_mut_ptr(), 3, bindings::GFP_KERNEL) } != 0 {
        return -(bindings::ENOMEM as c_int);
    }
    // SAFETY: initialized by `sg_alloc_table`.
    let mut sgt = unsafe { sgt.assume_init() };
    let mut sg = sgt.sgl;
    for i in 0..3 {
        // SAFETY: `sgt` has 3 valid entries.
        unsafe {
            sg_set_dma(sg, base[i], pages[i] * bindings::PAGE_SIZE as u32);
            sg = bindings::sg_next(sg);
        }
    }

    let mut out = [0u64; 4];
    let mut ret: c_int = 0;
    if sg_cursor_init(&mut c, &mut sgt, 1, 4) != 0 {
        ret = 1;
    } else {
        sg_cursor_fill(&mut c, &mut out[0..1]);
        sg_cursor_fill(&mut c, &mut out[1..4]);
        for i in 0..4 {
            if ret == 0 && out[i] != want[i] {
                ret = 2 + i as c_int;
            }
        }
    }
    if ret == 0 && sg_cursor_init(&mut c, &mut sgt, 5, 1) != 0 {
        ret = 6;
    }
    if ret == 0 {
        sg_cursor_fill(&mut c, &mut out[0..1]);
        if out[0] != 3 * SZ_1G + 2 * page_sz {
            ret = 7;
        }
    }
    if ret == 0 && sg_cursor_init(&mut c, &mut sgt, 0, 7) != -(bindings::EINVAL as c_int) {
        ret = 8;
    }
    // SAFETY: frees the test table allocated above.
    unsafe { bindings::sg_free_table(&mut sgt) };
    ret
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn sg_seek_index_selftest() -> c_int {
    const SZ_1G: u64 = 1u64 << 30;
    const SEGS: u32 = 32;
    let mut sgt = core::mem::MaybeUninit::<bindings::sg_table>::zeroed();
    // SAFETY: allocates a 32-entry scatterlist table freed before return.
    if unsafe { bindings::sg_alloc_table(sgt.as_mut_ptr(), SEGS, bindings::GFP_KERNEL) } != 0 {
        return -(bindings::ENOMEM as c_int);
    }
    // SAFETY: initialized by `sg_alloc_table`.
    let mut sgt = unsafe { sgt.assume_init() };
    let mut cache = SgSeekCache::new();
    let mut c_idx = SgCursor {
        sg: core::ptr::null_mut(),
        left: 0,
        off: 0,
    };
    let mut c_lin = c_idx;
    let mut total_pages = 0usize;

    let mut sg = sgt.sgl;
    for i in 0..SEGS {
        let np = (i % 4) + 1;
        // SAFETY: `sgt` has `SEGS` entries.
        unsafe {
            sg_set_dma(sg, u64::from(i + 1) * SZ_1G, np * bindings::PAGE_SIZE as u32);
            sg = bindings::sg_next(sg);
        }
        total_pages += np as usize;
    }
    sgt.nents = SEGS;

    let mut ret: c_int = 0;
    'check: {
        // Zero-offset seek must NOT allocate index.
        if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 0, 0, 1) != 0
            || !cache.ends.is_null()
        {
            ret = 1;
            break 'check;
        }
        // First nonzero seek must stay linear (no index yet).
        if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 0, 1, 1) != 0
            || !cache.ends.is_null()
        {
            ret = 2;
            break 'check;
        }
        // Second nonzero seek lazily builds the index covering all 32 segments.
        if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 0, 2, 1) != 0
            || cache.ends.is_null()
            || cache.indexed != SEGS
        {
            ret = 3;
            break 'check;
        }
        // Verify exact equivalence with linear cursor across every single page offset.
        for i in 0..total_pages {
            if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 0, i, 1) != 0
                || sg_cursor_init(&mut c_lin, &mut sgt, i, 1) != 0
            {
                ret = 10 + i as c_int;
                break 'check;
            }
            let (mut a_idx, mut a_lin) = ([0u64; 1], [0u64; 1]);
            sg_cursor_fill(&mut c_idx, &mut a_idx);
            sg_cursor_fill(&mut c_lin, &mut a_lin);
            if a_idx[0] != a_lin[0] {
                ret = 1000 + i as c_int;
                break 'check;
            }
        }
        // Out-of-range request must return -EINVAL.
        if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 0, total_pages, 1)
            != -(bindings::EINVAL as c_int)
        {
            ret = 4;
            break 'check;
        }

        // Rebuild the table at the same address with the same number of entries but different
        // segment lengths: bumping `backing_gen` must invalidate the stale index.
        // SAFETY: frees the initial test table before reallocating in place.
        unsafe { bindings::sg_free_table(&mut sgt) };
        // SAFETY: reallocates a 32-entry table at the same `&mut sgt` address.
        if unsafe { bindings::sg_alloc_table(&mut sgt, SEGS, bindings::GFP_KERNEL) } != 0 {
            sg_seek_cache_free(&mut cache);
            return -(bindings::ENOMEM as c_int);
        }
        let mut sg = sgt.sgl;
        for i in 0..SEGS {
            let np = 4 - (i % 4);
            // SAFETY: `sgt` has `SEGS` entries.
            unsafe {
                sg_set_dma(
                    sg,
                    u64::from(i + 101) * SZ_1G,
                    np * bindings::PAGE_SIZE as u32,
                );
                sg = bindings::sg_next(sg);
            }
        }
        sgt.nents = SEGS;
        for i in 1..total_pages {
            if sg_cursor_init_indexed(&mut c_idx, &mut cache, &mut sgt, 1, i, 1) != 0
                || sg_cursor_init(&mut c_lin, &mut sgt, i, 1) != 0
            {
                ret = 5000 + i as c_int;
                break 'check;
            }
            let (mut a_idx, mut a_lin) = ([0u64; 1], [0u64; 1]);
            sg_cursor_fill(&mut c_idx, &mut a_idx);
            sg_cursor_fill(&mut c_lin, &mut a_lin);
            if a_idx[0] != a_lin[0] {
                ret = 6000 + i as c_int;
                break 'check;
            }
        }
    }

    sg_seek_cache_free(&mut cache);
    // SAFETY: frees the test table allocated above.
    unsafe { bindings::sg_free_table(&mut sgt) };
    ret
}

// ---------------------------------------------------------------------------
// GEM_USERPTR pinning, headroom reserve policy, and subpage fragments
// ---------------------------------------------------------------------------

const SZ_1M: u64 = 1u64 << 20;
const SZ_16M: u64 = 16 * SZ_1M;
#[cfg(CONFIG_KUNIT = "y")]
const SZ_32M: u64 = 32 * SZ_1M;
#[cfg(CONFIG_KUNIT = "y")]
const SZ_64M: u64 = 64 * SZ_1M;
#[cfg(CONFIG_KUNIT = "y")]
const SZ_128M: u64 = 128 * SZ_1M;
#[cfg(CONFIG_KUNIT = "y")]
const SZ_512M: u64 = 512 * SZ_1M;
const SZ_1G: u64 = 1u64 << 30;
const SZ_2G: u64 = 2 * SZ_1G;

const USERPTR_RESERVE_MAX: u64 = SZ_2G;
const USERPTR_HEADROOM_MIN_BYTES: u64 = SZ_16M;
const USERPTR_PIN_CHUNK: usize = 4096;

#[inline]
const fn userptr_reserve_bytes(total_ram: u64) -> u64 {
    let eighth = total_ram / 8;
    if eighth < USERPTR_RESERVE_MAX {
        eighth
    } else {
        USERPTR_RESERVE_MAX
    }
}

#[inline]
const fn userptr_headroom_enforced(size: u64) -> bool {
    size >= USERPTR_HEADROOM_MIN_BYTES
}

#[inline]
const fn userptr_precheck_refused(size: u64, file_bytes: u64, avail: u64, reserve: u64) -> bool {
    if !userptr_headroom_enforced(size) || file_bytes < USERPTR_HEADROOM_MIN_BYTES {
        return false;
    }
    avail < reserve || file_bytes > avail - reserve
}

#[inline]
const fn userptr_chunk_exceeded_reserve(
    avail_before: u64,
    avail_after: u64,
    chunk_bytes: u64,
    file_pages: usize,
    reserve: u64,
) -> bool {
    if avail_after >= reserve {
        return false;
    }
    if file_pages != 0 {
        return true;
    }
    let half = if chunk_bytes / 2 > 1 {
        chunk_bytes / 2
    } else {
        1
    };
    avail_before > avail_after && (avail_before - avail_after) >= half
}

#[inline]
fn userptr_mem_available() -> u64 {
    // SAFETY: `si_mem_available()` already excludes pinned file pages accounted below.
    (unsafe { bindings::si_mem_available() } as u64) << bindings::PAGE_SHIFT
}

#[inline]
fn fatal_signal_pending(tsk: *mut bindings::task_struct) -> bool {
    // SAFETY: `tsk` is `current`; checks `signal_pending(tsk)` and `SIGKILL` in `pending.signal`.
    unsafe {
        if bindings::signal_pending(tsk) == 0 {
            return false;
        }
        let sig_idx = (bindings::SIGKILL - 1) as usize;
        let bits_per_word = usize::BITS as usize;
        ((*tsk).pending.signal.sig[sig_idx / bits_per_word] & (1usize << (sig_idx % bits_per_word)))
            != 0
    }
}

fn userptr_range_file_bytes(mm: *mut bindings::mm_struct, addr: usize, size: usize) -> Result<u64> {
    let Some(end) = addr.checked_add(size) else {
        return Ok(0);
    };
    if size == 0 {
        return Ok(0);
    }
    // SAFETY: acquires `mm->mmap_lock` for reading (killable).
    if unsafe { bindings::down_read_killable(&raw mut (*mm).__bindgen_anon_1.mmap_lock) } != 0 {
        return Err(EINTR);
    }

    let vm_locked: bindings::vm_flags_t = (1usize << bindings::VMA_LOCKED_BIT) as bindings::vm_flags_t;
    let mut cur = addr;
    let mut total = 0u64;

    while cur < end {
        // SAFETY: `mm->mmap_lock` is held for reading.
        let vma = unsafe { bindings::find_vma(mm, cur) };
        if vma.is_null() {
            break;
        }
        // SAFETY: `mm->mmap_lock` is held for reading and `vma` is non-null.
        let (vma_start, vma_end, vm_flags, vm_file) = unsafe {
            (
                (*vma).__bindgen_anon_1.__bindgen_anon_1.vm_start,
                (*vma).__bindgen_anon_1.__bindgen_anon_1.vm_end,
                (*vma).__bindgen_anon_2.vm_flags,
                (*vma).vm_file,
            )
        };
        if vma_start >= end {
            break;
        }
        let seg_start = cur.max(vma_start);
        let seg_end = end.min(vma_end);
        if !vm_file.is_null() && (vm_flags & vm_locked) == 0 {
            #[cfg(CONFIG_SHMEM)]
            // SAFETY: `vm_file` is non-null while `mmap_lock` is held.
            let is_shmem = unsafe { shmem_mapping((*vm_file).f_mapping) };
            #[cfg(not(CONFIG_SHMEM))]
            let is_shmem = false;
            if !is_shmem {
                total += (seg_end - seg_start) as u64;
            }
        }
        cur = seg_end;
    }

    // SAFETY: releases the read lock acquired via `down_read_killable` above.
    unsafe { bindings::up_read(&raw mut (*mm).__bindgen_anon_1.mmap_lock) };
    Ok(total)
}

fn userptr_count_file_lru(pages: &[*mut bindings::page]) -> usize {
    let mut file_pages = 0usize;
    for &page in pages {
        // SAFETY: `page` is a valid pinned page returned by GUP.
        if unsafe { aurora_page_is_file_lru(page) } {
            file_pages += 1;
        }
    }
    file_pages
}

#[cfg(CONFIG_MM_SUBPAGE)]
#[repr(C)]
struct UserPageFragment {
    folio: *mut bindings::folio,
    subpage: *mut c_void,
    offset: c_ulong,
    length: c_uint,
    pinned: bool,
}

#[cfg(CONFIG_MM_SUBPAGE)]
struct UserFragments {
    count: usize,
    max_records: usize,
    granule: usize,
    per_page: usize,
    records: KVVec<UserPageFragment>,
}

#[cfg(CONFIG_MM_SUBPAGE)]
fn whole_native_page(rec: &[UserPageFragment], granule: usize) -> *mut bindings::page {
    let first = &rec[0];
    if (first.offset & (bindings::PAGE_SIZE - 1)) != 0 {
        return core::ptr::null_mut();
    }
    for (i, r) in rec.iter().enumerate() {
        if r.folio != first.folio
            || (r.length as usize) != granule
            || r.offset != first.offset + i * granule
        {
            return core::ptr::null_mut();
        }
    }
    // `folio_page(folio, n)` is `&folio->page + n`.
    // SAFETY: `first.folio` is a valid pinned folio and `first.offset >> PAGE_SHIFT` is in bounds.
    unsafe {
        first
            .folio
            .cast::<bindings::page>()
            .add(first.offset >> bindings::PAGE_SHIFT)
    }
}

#[cfg(CONFIG_MM_SUBPAGE)]
fn userptr_alloc_fragments(
    mm: *mut bindings::mm_struct,
    nr_pages: usize,
) -> Result<*mut c_void> {
    // SAFETY: `mm` is the current task's live `mm_struct`.
    let granule = unsafe { aurora_mm_page_size(mm) };
    if granule >= bindings::PAGE_SIZE {
        return Ok(core::ptr::null_mut());
    }
    let per_page = bindings::PAGE_SIZE / granule;
    if nr_pages > (usize::MAX >> bindings::PAGE_SHIFT) / per_page {
        return Err(ENOMEM);
    }
    let max_records = nr_pages * per_page;
    let mut records = KVVec::with_capacity(max_records, GFP_KERNEL_ACCOUNT)?;
    for _ in 0..max_records {
        records.push_within_capacity(UserPageFragment {
            folio: core::ptr::null_mut(),
            subpage: core::ptr::null_mut(),
            offset: 0,
            length: 0,
            pinned: false,
        }).map_err(|_| ENOMEM)?;
    }
    let frags = KBox::new(
        UserFragments {
            count: 0,
            max_records,
            granule,
            per_page,
            records,
        },
        GFP_KERNEL_ACCOUNT,
    )?;
    Ok(KBox::into_raw(frags).cast::<c_void>())
}

#[cfg(not(CONFIG_MM_SUBPAGE))]
fn userptr_alloc_fragments(
    _mm: *mut bindings::mm_struct,
    _nr_pages: usize,
) -> Result<*mut c_void> {
    Ok(core::ptr::null_mut())
}

#[cfg(CONFIG_MM_SUBPAGE)]
fn pin_user_fragments_chunk(
    mm: *mut bindings::mm_struct,
    start: usize,
    chunk_pages: usize,
    gup_flags: c_uint,
    pages: &mut [*mut bindings::page],
    frags_opaque: *mut c_void,
) -> isize {
    // SAFETY: `frags_opaque` was created by `userptr_alloc_fragments`.
    let frags = unsafe { &mut *frags_opaque.cast::<UserFragments>() };
    let start_rec = frags.count;
    let length = chunk_pages << bindings::PAGE_SHIFT;
    let mut done = 0usize;

    while done < length {
        // SAFETY: `get_current()` returns the current running task.
        if fatal_signal_pending(unsafe { bindings::get_current() }) {
            return -(bindings::EINTR as isize);
        }
        if frags.count >= frags.max_records {
            return -(bindings::EFAULT as isize);
        }
        // SAFETY: `mm` is live and `records[frags.count..max_records]` is writable.
        let n = unsafe {
            pin_user_fragments_remote(
                mm,
                start + done,
                length - done,
                gup_flags,
                frags.records.as_mut_ptr().add(frags.count),
                frags.max_records - frags.count,
            )
        };
        if n <= 0 {
            return if n != 0 { n } else { -(bindings::EFAULT as isize) };
        }
        let n = n as usize;
        for r in &frags.records[frags.count..frags.count + n] {
            done += r.length as usize;
        }
        frags.count += n;
    }

    if frags.count - start_rec != chunk_pages * frags.per_page {
        return -(bindings::EFAULT as isize);
    }

    for (i, slot) in pages.iter_mut().enumerate().take(chunk_pages) {
        let base = start_rec + i * frags.per_page;
        let p = whole_native_page(&frags.records[base..base + frags.per_page], frags.granule);
        if p.is_null() {
            return -(bindings::EFAULT as isize);
        }
        *slot = p;
    }
    chunk_pages as isize
}

#[cfg(not(CONFIG_MM_SUBPAGE))]
fn pin_user_fragments_chunk(
    _mm: *mut bindings::mm_struct,
    _start: usize,
    _chunk_pages: usize,
    _gup_flags: c_uint,
    _pages: &mut [*mut bindings::page],
    _frags_opaque: *mut c_void,
) -> isize {
    -(bindings::EOPNOTSUPP as isize)
}

fn release_pinned_pages(
    pages: *mut *mut bindings::page,
    nr_pages: usize,
    frags: *mut c_void,
    dirty: bool,
    dirty_lock: bool,
) {
    #[cfg(CONFIG_MM_SUBPAGE)]
    if !frags.is_null() {
        // SAFETY: `frags` was allocated by `userptr_alloc_fragments` via `KBox::into_raw`.
        let mut sub = unsafe { KBox::from_raw(frags.cast::<UserFragments>()) };
        if sub.count != 0 {
            // SAFETY: releases `sub.count` pinned fragments.
            unsafe { release_user_fragments(sub.records.as_mut_ptr(), sub.count, dirty) };
        }
        drop(sub);
        return;
    }
    #[cfg(not(CONFIG_MM_SUBPAGE))]
    let _ = frags;

    if nr_pages != 0 {
        if dirty_lock {
            // SAFETY: `pages` holds `nr_pages` long-term pinned pages.
            unsafe { bindings::unpin_user_pages_dirty_lock(pages, nr_pages, dirty) };
        } else {
            // SAFETY: `pages` holds `nr_pages` long-term pinned pages.
            unsafe { bindings::unpin_user_pages(pages, nr_pages) };
        }
    }
}

/// Pins `size` bytes at `userptr` in the current process, long-term, and maps them for `dev`.
#[allow(clippy::too_many_arguments)]
pub(crate) fn userptr_pin(
    dev: *mut bindings::device,
    userptr: u64,
    size: u64,
    readonly: bool,
    pages_out: &mut *mut *mut bindings::page,
    nr_pages_out: &mut core::ffi::c_ulong,
    file_pages_out: &mut core::ffi::c_ulong,
    sgt_out: &mut *mut bindings::sg_table,
    mm_out: &mut *mut bindings::mm_struct,
    frags_out: &mut *mut c_void,
) -> Result {
    let page_mask = (bindings::PAGE_SIZE as u64) - 1;
    let nr_pages_u64 = size >> bindings::PAGE_SHIFT;
    if nr_pages_u64 == 0
        || dev.is_null()
        || (size & page_mask) != 0
        || (userptr & page_mask) != 0
        || nr_pages_u64 > c_int::MAX as u64
    {
        return Err(EINVAL);
    }
    let nr_pages = nr_pages_u64 as usize;
    let gup_flags: c_uint = bindings::FOLL_LONGTERM
        | if readonly {
            0
        } else {
            bindings::FOLL_WRITE
        };
    let enforce = userptr_headroom_enforced(size);
    // SAFETY: `get_current()` returns the current running task.
    let cur = unsafe { bindings::get_current() };
    // SAFETY: reads `current->mm`.
    let mm = unsafe { (*cur).mm };
    if mm.is_null() {
        return Err(EFAULT);
    }

    let mut reserve = 0u64;
    if enforce {
        // SAFETY: reads exported global `_totalram_pages` atomic counter.
        let total_pages = unsafe {
            AtomicIsize::from_ptr(&raw const bindings::_totalram_pages as *mut isize)
                .load(Ordering::Relaxed)
        } as u64;
        reserve = userptr_reserve_bytes(total_pages << bindings::PAGE_SHIFT);
        let file_bytes = userptr_range_file_bytes(mm, userptr as usize, size as usize)?;
        if userptr_precheck_refused(size, file_bytes, userptr_mem_available(), reserve) {
            return Err(ENOMEM);
        }
    }

    let pages_bytes = nr_pages
        .checked_mul(core::mem::size_of::<*mut bindings::page>())
        .ok_or(ENOMEM)?;
    // SAFETY: kvmalloc_array equivalent freed with `kvfree` on error or in `userptr_unpin`.
    let pages = unsafe {
        bindings::kvrealloc_node_align(
            core::ptr::null(),
            pages_bytes,
            core::mem::align_of::<*mut bindings::page>(),
            bindings::GFP_KERNEL,
            bindings::NUMA_NO_NODE,
        )
    }
    .cast::<*mut bindings::page>();
    if pages.is_null() {
        return Err(ENOMEM);
    }

    let frags = match userptr_alloc_fragments(mm, nr_pages) {
        Ok(f) => f,
        Err(e) => {
            // SAFETY: frees `pages` allocated above.
            unsafe { bindings::kvfree(pages.cast::<c_void>()) };
            return Err(e);
        }
    };

    let mut done = 0usize;
    let mut file_pages = 0usize;
    let mut err: Option<Error> = None;

    while done < nr_pages {
        let chunk = (nr_pages - done).min(USERPTR_PIN_CHUNK);
        if fatal_signal_pending(cur) {
            err = Some(EINTR);
            break;
        }
        let avail_before = if enforce {
            userptr_mem_available()
        } else {
            0
        };
        let pinned = if !frags.is_null() {
            // SAFETY: `pages.add(done)` has room for `chunk` elements.
            let slice = unsafe { core::slice::from_raw_parts_mut(pages.add(done), chunk) };
            pin_user_fragments_chunk(
                mm,
                (userptr as usize) + (done << bindings::PAGE_SHIFT),
                chunk,
                gup_flags,
                slice,
                frags,
            )
        } else {
            // SAFETY: pins up to `chunk` user pages into `pages.add(done)`.
            unsafe {
                bindings::pin_user_pages_fast(
                    (userptr as usize) + (done << bindings::PAGE_SHIFT),
                    chunk as c_int,
                    gup_flags,
                    pages.add(done),
                ) as isize
            }
        };
        if pinned <= 0 {
            err = Some(if pinned != 0 {
                Error::from_errno(pinned as c_int)
            } else {
                EFAULT
            });
            break;
        }
        let pinned = (pinned as usize).min(chunk);
        // SAFETY: `pages[done..done + pinned]` were just pinned above.
        let file = userptr_count_file_lru(unsafe {
            core::slice::from_raw_parts(pages.add(done), pinned)
        });
        done += pinned;
        if file != 0 {
            // SAFETY: accounts `file` long-term pinned file-LRU pages.
            unsafe { bindings::si_mem_account_pinned_file_pages(file as c_long) };
            file_pages += file;
        }
        if enforce
            && userptr_chunk_exceeded_reserve(
                avail_before,
                userptr_mem_available(),
                (pinned as u64) << bindings::PAGE_SHIFT,
                file,
                reserve,
            )
        {
            err = Some(ENOMEM);
            break;
        }
    }

    if let Some(e) = err {
        release_pinned_pages(pages, done, frags, false, false);
        if file_pages != 0 {
            // SAFETY: reverses file-LRU accounting performed above.
            unsafe { bindings::si_mem_account_pinned_file_pages(-(file_pages as c_long)) };
        }
        // SAFETY: frees `pages` allocated above.
        unsafe { bindings::kvfree(pages.cast::<c_void>()) };
        return Err(e);
    }

    // SAFETY: `sg_table` is valid when all-zero before `sg_alloc_table_from_pages_segment`.
    let Ok(sgt_box) = KBox::new(
        unsafe { core::mem::zeroed::<bindings::sg_table>() },
        GFP_KERNEL,
    ) else {
        release_pinned_pages(pages, done, frags, false, false);
        if file_pages != 0 {
            // SAFETY: reverses file-LRU accounting performed above.
            unsafe { bindings::si_mem_account_pinned_file_pages(-(file_pages as c_long)) };
        }
        // SAFETY: frees `pages` allocated above.
        unsafe { bindings::kvfree(pages.cast::<c_void>()) };
        return Err(ENOMEM);
    };
    let sgt = KBox::into_raw(sgt_box);

    // SAFETY: builds an sg_table from the `nr_pages` pinned pages.
    let ret = unsafe {
        bindings::sg_alloc_table_from_pages_segment(
            sgt,
            pages,
            nr_pages as c_uint,
            0,
            size as c_ulong,
            c_uint::MAX,
            bindings::GFP_KERNEL,
        )
    };
    if ret != 0 {
        // SAFETY: `sgt` came from `KBox::into_raw` above.
        drop(unsafe { KBox::from_raw(sgt) });
        release_pinned_pages(pages, done, frags, false, false);
        if file_pages != 0 {
            // SAFETY: reverses file-LRU accounting performed above.
            unsafe { bindings::si_mem_account_pinned_file_pages(-(file_pages as c_long)) };
        }
        // SAFETY: frees `pages` allocated above.
        unsafe { bindings::kvfree(pages.cast::<c_void>()) };
        return Err(Error::from_errno(ret));
    }

    let dir = if readonly {
        bindings::dma_data_direction::DMA_TO_DEVICE
    } else {
        bindings::dma_data_direction::DMA_BIDIRECTIONAL
    };
    // SAFETY: maps `sgt` for `dev` skipping redundant CPU cache sync.
    let map_ret = unsafe {
        bindings::dma_map_sgtable(dev, sgt, dir, bindings::DMA_ATTR_SKIP_CPU_SYNC as c_ulong)
    };
    if map_ret != 0 {
        // SAFETY: frees the table allocated by `sg_alloc_table_from_pages_segment`.
        unsafe { bindings::sg_free_table(sgt) };
        // SAFETY: `sgt` came from `KBox::into_raw` above.
        drop(unsafe { KBox::from_raw(sgt) });
        release_pinned_pages(pages, done, frags, false, false);
        if file_pages != 0 {
            // SAFETY: reverses file-LRU accounting performed above.
            unsafe { bindings::si_mem_account_pinned_file_pages(-(file_pages as c_long)) };
        }
        // SAFETY: frees `pages` allocated above.
        unsafe { bindings::kvfree(pages.cast::<c_void>()) };
        return Err(Error::from_errno(map_ret));
    }

    // SAFETY: takes an `mmgrab` reference dropped in `userptr_unpin`, and accounts `pinned_vm`.
    unsafe {
        bindings::mmgrab(mm);
        AtomicI64::from_ptr(&raw mut (*mm).__bindgen_anon_1.pinned_vm.counter)
            .fetch_add(nr_pages as i64, Ordering::Relaxed);
    }

    *pages_out = pages;
    *nr_pages_out = nr_pages as core::ffi::c_ulong;
    *file_pages_out = file_pages as core::ffi::c_ulong;
    *sgt_out = sgt;
    *mm_out = mm;
    *frags_out = frags;
    Ok(())
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn userptr_unpin(
    dev: *mut bindings::device,
    pages: *mut *mut bindings::page,
    nr_pages: core::ffi::c_ulong,
    file_pages: core::ffi::c_ulong,
    sgt: *mut bindings::sg_table,
    readonly: bool,
    mm: *mut bindings::mm_struct,
    frags: *mut c_void,
) {
    let nr_pages = nr_pages as usize;
    let file_pages = file_pages as usize;
    if !sgt.is_null() {
        if !dev.is_null() {
            let dir = if readonly {
                bindings::dma_data_direction::DMA_TO_DEVICE
            } else {
                bindings::dma_data_direction::DMA_BIDIRECTIONAL
            };
            // SAFETY: unmaps `sgt` mapped by `userptr_pin`.
            unsafe {
                bindings::dma_unmap_sgtable(
                    dev,
                    sgt,
                    dir,
                    bindings::DMA_ATTR_SKIP_CPU_SYNC as c_ulong,
                )
            };
        }
        // SAFETY: frees the scatterlist table allocated in `userptr_pin`.
        unsafe { bindings::sg_free_table(sgt) };
        // SAFETY: `sgt` was allocated via `KBox::into_raw` in `userptr_pin`.
        drop(unsafe { KBox::from_raw(sgt) });
    }
    if !pages.is_null() {
        release_pinned_pages(pages, nr_pages, frags, !readonly, true);
        // SAFETY: `pages` was allocated via `kvrealloc_node_align` in `userptr_pin`.
        unsafe { bindings::kvfree(pages.cast::<c_void>()) };
    }
    if file_pages != 0 {
        // SAFETY: reverses file-LRU accounting performed in `userptr_pin`.
        unsafe { bindings::si_mem_account_pinned_file_pages(-(file_pages as c_long)) };
    }
    if !mm.is_null() {
        // SAFETY: reverses `pinned_vm` accounting and drops the `mmgrab` reference from `pin`.
        unsafe {
            AtomicI64::from_ptr(&raw mut (*mm).__bindgen_anon_1.pinned_vm.counter)
                .fetch_sub(nr_pages as i64, Ordering::Relaxed);
            bindings::mmdrop(mm);
        }
    }
}

/// Returns 0, or the number of the first userptr headroom case that fails.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn userptr_headroom_selftest() -> c_int {
    let page_sz = bindings::PAGE_SIZE as u64;
    let chunks: [(u64, u64, u64, usize, bool); 10] = [
        // Above the reserve: always allowed.
        (4 * SZ_1G, 3 * SZ_1G, SZ_64M, 1024, false),
        (3 * SZ_1G, SZ_2G, SZ_64M, 1024, false),
        // Resident anonymous memory below it, small drops: allowed.
        (SZ_1G, SZ_1G, SZ_64M, 0, false),
        (SZ_1G, 1100 * SZ_1M, SZ_64M, 0, false),
        (1900 * SZ_1M, 1899 * SZ_1M, SZ_64M, 0, false),
        (1900 * SZ_1M, 1900 * SZ_1M - SZ_32M + 1, SZ_64M, 0, false),
        // Faulting or swapping in half the chunk or more: refused.
        (1900 * SZ_1M, 1900 * SZ_1M - SZ_32M, SZ_64M, 0, true),
        (2100 * SZ_1M, 2000 * SZ_1M, SZ_64M, 0, true),
        (SZ_1G, 960 * SZ_1M, SZ_64M, 0, true),
        // Pinning file-LRU pages below it: always refused.
        (SZ_1G, SZ_1G, SZ_64M, 64, true),
    ];
    let prechecks: [(u64, u64, u64, bool); 8] = [
        // Under 16 MiB, or under 16 MiB of file pages: no check.
        (SZ_16M - page_sz, SZ_16M - page_sz, 0, false),
        (SZ_1G, SZ_16M - page_sz, 0, false),
        (SZ_1G, 0, SZ_1G, false),
        // File pages must fit above the reserve.
        (SZ_16M, SZ_16M, SZ_2G + SZ_16M, false),
        (SZ_16M, SZ_16M, SZ_2G + SZ_16M - 1, true),
        (10 * SZ_1G, 10 * SZ_1G, 12 * SZ_1G, false),
        (10 * SZ_1G, 10 * SZ_1G, 11 * SZ_1G, true),
        (SZ_1G, SZ_16M, SZ_1G, true),
    ];

    let reserve = userptr_reserve_bytes(16 * SZ_1G);
    let mut n: c_int = 1;
    if userptr_reserve_bytes(SZ_512M) != SZ_64M {
        return n;
    }
    n += 1;
    if userptr_reserve_bytes(SZ_1G) != SZ_128M {
        return n;
    }
    n += 1;
    if reserve != SZ_2G {
        return n;
    }
    n += 1;
    if userptr_reserve_bytes(128 * SZ_1G) != SZ_2G {
        return n;
    }
    n += 1;
    if userptr_headroom_enforced(SZ_16M - 1) || !userptr_headroom_enforced(SZ_16M) {
        return n;
    }
    for (before, after, chunk, file, exceeded) in chunks {
        n += 1;
        if userptr_chunk_exceeded_reserve(before, after, chunk, file, reserve) != exceeded {
            return n;
        }
    }
    for (size, file, avail, refused) in prechecks {
        n += 1;
        if userptr_precheck_refused(size, file, avail, reserve) != refused {
            return n;
        }
    }
    0
}
