// SPDX-License-Identifier: GPL-2.0-only

//! 16 KiB 3-level ARM64/Apple UAT page tables, PPL V2/V3 handoff,
//! PublishedRoots L1[2] adoption, dual-ASC mirroring, and coalesced TLBI.

use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use kernel::alloc::kvec::PushError;
use kernel::bindings;
use kernel::prelude::*;
use kernel::sync::{new_mutex, new_spinlock_irq, Mutex, SpinLockIrq};
use kernel::uapi;

use crate::chip::{ChipSpec, UatMode, MAX_ASIDS, PAGE_SHIFT, PAGE_SIZE};
use crate::shim::{self, ReservedRegion};

pub(crate) const PT_ENTRIES: usize = PAGE_SIZE / 8; // 2048
pub(crate) const L1_SHIFT: u32 = 36;
pub(crate) const L2_SHIFT: u32 = 25;
pub(crate) const L3_SHIFT: u32 = 14;
/// Maximum L1 page-table entries across supported UAT geometries (42-bit IAS = 64; 39-bit IAS = 8).
pub(crate) const L1_ENTRIES: usize = 64;

/// Check a single reserved-memory extent against 16 KiB UAT page alignment and
/// the chip's output address space (`1u64 << uat_oas`), returning its exclusive end.
pub(crate) fn validate_reserved_region_oas(start: u64, size: u64, uat_oas: u32) -> Result<u64> {
    let limit = 1u64.checked_shl(uat_oas).ok_or(EINVAL)?;
    if size == 0 || (start & ((PAGE_SIZE as u64) - 1)) != 0 {
        return Err(EINVAL);
    }
    let end = start.checked_add(size).ok_or(EOVERFLOW)?;
    if end > limit {
        return Err(EINVAL);
    }
    Ok(end)
}

fn check_and_record_extent(
    ranges: &mut KVec<(u64, u64)>,
    start: u64,
    size: u64,
    uat_oas: u32,
) -> Result<bool> {
    let end = validate_reserved_region_oas(start, size, uat_oas)?;
    if ranges.iter().any(|&(s, e)| s == start && e == end) {
        kernel::pr_warn_once!(
            "drm_aurora: duplicate DT memory-region ({:#x}+{:#x}); skipping alias\n",
            start, size,
        );
        return Ok(false);
    }
    if ranges.iter().any(|&(s, e)| {
        let overlaps = start < e && s < end;
        let nested = (s <= start && end <= e) || (start <= s && e <= end);
        overlaps && !nested
    }) {
        return Err(EINVAL);
    }
    ranges.push((start, end), GFP_KERNEL)?;
    Ok(true)
}

/// Check that every reserved-memory extent fits within `1u64 << uat_oas` and no two extents
/// partially overlap. Identical `(start, size)` duplicates are accepted once, and full nested
/// containment (such as sub-regions inside an enclosing `fw-data` segment) is allowed.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn validate_reserved_extents(extents: &[(u64, u64)], uat_oas: u32) -> Result {
    let mut ranges = KVec::<(u64, u64)>::with_capacity(extents.len(), GFP_KERNEL)?;
    for &(start, size) in extents {
        let _ = check_and_record_extent(&mut ranges, start, size, uat_oas)?;
    }
    Ok(())
}

fn validate_dt_reserved_regions(dev: *mut bindings::device, uat_oas: u32) -> Result {
    let count = ReservedRegion::count(dev);
    if count == 0 {
        return Ok(());
    }
    let mut ranges = KVec::<(u64, u64)>::with_capacity(count, GFP_KERNEL)?;
    for idx in 0..count {
        let Some((start, size)) = ReservedRegion::bounds_at(dev, idx)? else {
            continue;
        };
        if let Err(err) = check_and_record_extent(&mut ranges, start, size, uat_oas) {
            if !dev.is_null() {
                // SAFETY: `dev` is a live platform device pointer during `Uat::new`.
                let d: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
                dev_err!(
                    d, "DT memory-region[{}] ({:#x}+{:#x}) invalid for {}-bit UAT OAS ({:?})\n",
                    idx, start, size, uat_oas, err,
                );
            }
            return Err(err);
        }
    }
    Ok(())
}

/* Exact Apple UAT PTE bitfields */
pub(crate) const PTE_VALID: u64 = 1 << 0;
pub(crate) const PTE_TABLE: u64 = 1 << 1;
pub(crate) const PTE_PAGE: u64 = 1 << 1;
pub(crate) const PTE_ADDR_MASK: u64 = 0x0000_ffff_ffff_c000;
/// ARM64 16 KiB granule Contiguous bit (bit 52): 128 contiguous L3 PTEs = 2 MiB.
pub(crate) const PTE_CONT: u64 = 1 << 52;
pub(crate) const CONT_PAGES: usize = 128;
pub(crate) const CONT_SIZE: u64 = (CONT_PAGES * PAGE_SIZE) as u64;
pub(crate) const CONT_MASK: u64 = CONT_SIZE - 1;
/// Maximum whole 2 MiB `PTE_CONT` groups coalesced behind a single Break-Before-Make
/// ASID TLBI (`64 * 2 MiB = 128 MiB` per `tlbi aside1os`).
const BBM_BATCH_GROUPS: usize = 64;
const _: () = assert!(PT_ENTRIES / CONT_PAGES == 16);

#[derive(Clone, Copy)]
enum ContUpdate {
    Reprot(u64),
    DowngradeCached,
}

const UAT_STAT_CONT_BLOCKS: u32 = 0;
const UAT_STAT_CONT_SPLITS: u32 = 1;
const UAT_STAT_BBM_TLBI: u32 = 2;
const UAT_STAT_MISS_ALIGN: u32 = 3;
const UAT_STAT_MISS_PA_ALIGN: u32 = 4;
const UAT_STAT_MISS_CONTIG: u32 = 5;

const PTE_ATTR_CACHED: u64 = 0 << 2; // Full GPU L2 + SLC write-back caching
const PTE_ATTR_DEV: u64 = 1 << 2; // Device MMIO
const PTE_ATTR_UNCACHED: u64 = 2 << 2; // Coherent uncached shared

const PTE_AP_FW_GPU: u64 = 0 << 6;
const PTE_AP_FW: u64 = 1 << 6;
const PTE_AP_GPU: u64 = 2 << 6;

const PTE_AF: u64 = 1 << 10;
pub(crate) const PTE_NG: u64 = 1 << 11;
const PTE_PXN: u64 = 1 << 53;
const PTE_UXN: u64 = 1 << 54;
const PTE_GPU_ACCESS: u64 = 1 << 55;

/* Verified Apple UAT firmware & GPU leaf attributes */
pub(crate) const PTE_FW_MMIO_RW: u64 =
    PTE_VALID | PTE_PAGE | PTE_AP_FW | PTE_ATTR_DEV | PTE_AF | PTE_UXN | PTE_GPU_ACCESS;
pub(crate) const PTE_FW_MMIO_RO: u64 =
    PTE_VALID | PTE_PAGE | PTE_AP_FW | PTE_ATTR_DEV | PTE_AF | PTE_GPU_ACCESS;
pub(crate) const PTE_FW_CACHED_RW: u64 =
    PTE_VALID | PTE_PAGE | PTE_AP_FW | PTE_ATTR_CACHED | PTE_AF | PTE_UXN | PTE_GPU_ACCESS;
pub(crate) const PTE_FW_SHARED_RW: u64 =
    PTE_VALID | PTE_PAGE | PTE_AP_FW | PTE_ATTR_UNCACHED | PTE_AF | PTE_UXN | PTE_GPU_ACCESS;
pub(crate) const PTE_GPU_FW_SHARED_RW: u64 = PTE_VALID
    | PTE_PAGE
    | PTE_AP_FW_GPU
    | PTE_ATTR_UNCACHED
    | PTE_AF
    | PTE_PXN
    | PTE_UXN
    | PTE_GPU_ACCESS;
pub(crate) const PTE_GPU_FW_CACHED_RW: u64 = PTE_VALID
    | PTE_PAGE
    | PTE_AP_FW_GPU
    | PTE_ATTR_CACHED
    | PTE_AF
    | PTE_PXN
    | PTE_UXN
    | PTE_GPU_ACCESS;
/// Per-ASID FW+GPU RW cached mapping in user TTB0 (matches `drm/asahi` `PROT_GPU_FW_PRIV_RW`,
/// required for Tier 3 `tpc_buf` which firmware and the hardware tiler access while remaining
/// ASID-scoped via `PTE_NG`).
pub(crate) const PTE_GPU_FW_USER_RW: u64 = PTE_GPU_FW_CACHED_RW | PTE_NG;
pub(crate) const PTE_GPU_CACHED_RW: u64 = PTE_VALID
    | PTE_PAGE
    | PTE_AP_GPU
    | PTE_ATTR_CACHED
    | PTE_AF
    | PTE_NG
    | PTE_UXN
    | PTE_GPU_ACCESS;
pub(crate) const PTE_GPU_SHARED_RW: u64 = PTE_VALID
    | PTE_PAGE
    | PTE_AP_GPU
    | PTE_ATTR_UNCACHED
    | PTE_AF
    | PTE_NG
    | PTE_UXN
    | PTE_GPU_ACCESS;
pub(crate) const PTE_GPU_SHARED_RO: u64 =
    PTE_VALID | PTE_PAGE | PTE_AP_GPU | PTE_ATTR_UNCACHED | PTE_AF | PTE_NG | PTE_GPU_ACCESS;

/// Encode a user-VM 16 KiB UAT leaf PTE with exact Apple AP/PXN/UXN + SLC cache policy.
#[inline]
pub(crate) fn encode_user_pte(phys: u64, prot: u32) -> u64 {
    let memattr = if (prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED) != 0 {
        PTE_ATTR_CACHED
    } else {
        PTE_ATTR_UNCACHED
    };
    let can_read = (prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ) != 0;
    let can_write = (prot & uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE) != 0;

    /* Apple UAT AP_GPU encoding: RW=(uxn=1,pxn=0), RO=(uxn=0,pxn=0), WO=(uxn=0,pxn=1) */
    let high = match (can_read, can_write) {
        (true, true) => PTE_UXN | PTE_GPU_ACCESS,
        (true, false) => PTE_GPU_ACCESS,
        (false, true) => PTE_PXN | PTE_GPU_ACCESS,
        (false, false) => PTE_PXN | PTE_UXN | PTE_GPU_ACCESS,
    };

    (phys & PTE_ADDR_MASK) | PTE_VALID | PTE_PAGE | PTE_AP_GPU | memattr | PTE_AF | PTE_NG | high
}

/// Convert an `AP_GPU` leaf PTE into native `AP_FW_GPU` (`AP = 0`, `PXN = read`, `UXN = write`)
/// for parts with `CHIP_F_NATIVE_GPU_PERMS` (stock `Prot::native_gpu`, pgtable.rs:444-455).
/// Firmware (`AP_FW`) and already-native (`AP_FW_GPU`) leaves are returned unchanged.
#[inline]
pub(crate) const fn to_native_gpu_pte(pte: u64) -> u64 {
    if (pte & (3 << 6)) != PTE_AP_GPU {
        return pte;
    }
    /* Native read is !PXN, native write is UXN ^ PXN. */
    let flip_write = if pte & PTE_PXN != 0 { PTE_UXN } else { 0 };
    (pte & !PTE_AP_GPU) ^ PTE_PXN ^ flip_write
}

#[inline]
pub(crate) const fn encode_fw_pte(phys: u64, attrs: u64) -> u64 {
    (phys & PTE_ADDR_MASK) | attrs
}

/* =========================================================================
 * PPL Handoff & TTBAT Hardware Layouts
 * ========================================================================= */

const PPL_MAGIC_V2: u64 = 0x4b1d_0000_0000_0002;
const PPL_MAGIC_V3: u64 = 0x4b1d_0000_0000_0003;

#[repr(C)]
pub(crate) struct TtbatEntry {
    pub(crate) ttb0: u64,
    pub(crate) ttb1: u64,
}

#[repr(C)]
struct UatFlushInfo {
    state: u64,
    addr: u64,
    size: u64,
}

#[repr(C)]
pub(crate) struct UatHandoff {
    magic_ap: u64,
    magic_fw: u64,
    lock_ap: u8,
    lock_fw: u8,
    pad0: [u8; 2],
    turn: u32,
    cur_slot: u32,
    pad1: u32,
    flush: [UatFlushInfo; MAX_ASIDS + 1],
    unk2: u8,
    pad2: [u8; 7],
    unk3: u64,
}

/* =========================================================================
 * 3-Level 16 KiB ARM64/Apple UAT Page Table (Per-VM Owned, Zero Global Lock)
 * ========================================================================= */

struct L2Entry {
    cpu: *mut u64,
    dma: u64,
    borrowed: bool,
    /// Explicitly preallocated (`prealloc_l2`) or adopted (`adopt_l2`): must stay linked even
    /// when `active_l3 == 0` because firmware may sample its L1 entry.
    pinned: bool,
    /// Active L3 slots linked in `cpu` (owned L3 tables plus constant-table links).
    active_l3: u16,
    l3_cpu: KVec<*mut u64>,
    l3_mapped: KVec<u16>,
}

impl L2Entry {
    /// Read the L3 table DMA address stored in hardware L2 entry `l2_idx`, or 0 if invalid.
    #[inline]
    fn l3_dma(&self, l2_idx: usize) -> u64 {
        if self.cpu.is_null() {
            return 0;
        }
        // SAFETY: `l2_idx < PT_ENTRIES` and `self.cpu` is a valid 16 KiB L2 page.
        let desc = unsafe { core::ptr::read_volatile(self.cpu.add(l2_idx)) };
        if (desc & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE) {
            desc & PTE_ADDR_MASK
        } else {
            0
        }
    }
}

pub(crate) struct PgTable {
    dev: *mut bindings::device,
    pub(crate) l1_count: usize,
    pub(crate) l1_cpu: *mut u64,
    pub(crate) l1_dma: u64,
    pub(crate) borrowed_l1: bool,
    pub(crate) l1_is_wb: bool,
    pub(crate) clean_tables: bool,
    /// Store GPU-only leaves (`AP_GPU`) in native `AP = 0` (`PXN = read`, `UXN = write`) form.
    pub(crate) native_gpu: bool,
    /// While set (`aurora_vm_bind` enabled), counter ticks spent in leaf cleans add up in
    /// `clean_ticks`.
    pub(crate) trace_clean: bool,
    pub(crate) clean_ticks: u64,
    pub(crate) accounted: bool,
    pub(crate) pt_pages: usize,
    /// Live hardware ASID bound to this table (0 when detached), used for BBM TLBI.
    pub(crate) live_asid: u8,
    /// Set whenever a `PTE_CONT` group is modified/cleared so callers widen to a full ASID TLBI.
    need_full_tlbi: bool,
    /// Number of live 2 MiB `PTE_CONT` groups in this table.
    pub(crate) cont_blocks: u32,
    l2: KVec<Option<L2Entry>>,
    freed_pt: KVec<(*mut u8, u64)>,
    /// Emptied tables kept for reuse (`keep_spare`): every entry zero, cleaned, and invalidated
    /// from the TLB since they were unlinked.
    spare: KVec<(*mut u8, u64)>,
    /// The constant tables (`ConstL3`) of `MAP_ZERO` and `MAP_SCRATCH`, made on first use.
    const_l3: [Option<ConstL3>; 2],
    #[cfg(CONFIG_KUNIT = "y")]
    force_cont: Option<bool>,
    #[cfg(CONFIG_KUNIT = "y")]
    clean_calls: usize,
    #[cfg(CONFIG_KUNIT = "y")]
    last_clean_addr: usize,
    #[cfg(CONFIG_KUNIT = "y")]
    last_clean_len: usize,
    #[cfg(CONFIG_KUNIT = "y")]
    drop_seq: *const AtomicU32,
}

/// An L3 table every entry of which is one user leaf, `MAP_ZERO`'s or `MAP_SCRATCH`'s. A sparse
/// op links it from every whole 32 MiB slot it covers (`write_const`), so that such a slot costs
/// one L2 entry instead of 2048 leaves and their cleans. Filled and cleaned once, never written
/// again, never freed before its `PgTable`. A slot that links one has a null `l3_cpu`, its
/// L2 hardware entry holding `c.dma`, and 2048 mapped entries; `get_l3` gives it a table of its
/// own, holding the same leaves, before anything writes or clears part of it.
#[derive(Clone, Copy)]
struct ConstL3 {
    cpu: *mut u64,
    dma: u64,
    pte: u64,
}

/// `PgTable::const_l3` index of `MAP_ZERO`'s table.
pub(crate) const CONST_ZERO: usize = 0;
/// `PgTable::const_l3` index of `MAP_SCRATCH`'s table.
pub(crate) const CONST_SCRATCH: usize = 1;

/// Emptied tables a client VM keeps for reuse: one 1 GiB range's L3 tables, so that mapping and
/// unmapping a range again allocates, zeroes and cleans no table.
const SPARE_TABLES: usize = 32;

/// Page-table resources a batch needs to allocate before entering a lock-held update.
#[derive(Copy, Clone, Default, Debug, PartialEq, Eq)]
pub(crate) struct PtAllocNeed {
    pub(crate) pages: usize,
    pub(crate) l2_indices: usize,
    pub(crate) freed_pt: usize,
    recent_l3: crate::bind_tables::RecentLeafTables,
}

type L2Index = (KVec<*mut u64>, KVec<u16>);

/// Preallocated page-table pages, L2 index vectors, and `freed_pt` capacity prepared outside
/// `Vm::inner` so `GFP_KERNEL`/`GFP_KERNEL_ACCOUNT` allocations and initial zero-page cache
/// cleans never run while holding the VM lock.
pub(crate) struct PtPrealloc {
    dev: *mut bindings::device,
    accounted: bool,
    clean_tables: bool,
    pages: KVec<(*mut u8, u64)>,
    l2_indices: KVec<L2Index>,
    pub(crate) freed_pt: KVec<(*mut u8, u64)>,
}

impl PtPrealloc {
    pub(crate) fn new(dev: *mut bindings::device, accounted: bool, clean_tables: bool) -> Self {
        Self {
            dev,
            accounted,
            clean_tables,
            pages: KVec::new(),
            l2_indices: KVec::new(),
            freed_pt: KVec::new(),
        }
    }

    #[inline]
    pub(crate) fn pages_len(&self) -> usize {
        self.pages.len()
    }

    #[inline]
    pub(crate) fn l2_indices_len(&self) -> usize {
        self.l2_indices.len()
    }

    #[inline]
    pub(crate) fn freed_pt_capacity(&self) -> usize {
        self.freed_pt.capacity()
    }

    /// Top up this preallocation pool outside the VM lock to cover `need`.
    pub(crate) fn reserve(&mut self, need: PtAllocNeed) -> Result {
        let gfp = if self.accounted {
            GFP_KERNEL_ACCOUNT
        } else {
            GFP_KERNEL
        };
        if self.pages.len() < need.pages {
            self.pages.reserve(need.pages - self.pages.len(), gfp)?;
            while self.pages.len() < need.pages {
                if shim::cond_resched_or_fatal() {
                    return Err(EINTR);
                }
                let (cpu, dma) = if self.accounted {
                    shim::pt_alloc(self.dev).ok_or(ENOMEM)?
                } else {
                    shim::dma_alloc(self.dev, PAGE_SIZE).ok_or(ENOMEM)?
                };
                if self.clean_tables {
                    shim::clean_range(cpu, PAGE_SIZE);
                }
                if let Err(PushError((cpu, dma))) = self.pages.push_within_capacity((cpu, dma)) {
                    shim::dma_free(self.dev, PAGE_SIZE, cpu, dma);
                    return Err(ENOMEM);
                }
            }
        }
        if self.l2_indices.len() < need.l2_indices {
            self.l2_indices
                .reserve(need.l2_indices - self.l2_indices.len(), gfp)?;
            while self.l2_indices.len() < need.l2_indices {
                if shim::cond_resched_or_fatal() {
                    return Err(EINTR);
                }
                let mut l3_cpu = KVec::new();
                let mut l3_mapped = KVec::new();
                l3_cpu.resize(PT_ENTRIES, core::ptr::null_mut(), gfp)?;
                l3_mapped.resize(PT_ENTRIES, 0, gfp)?;
                let _ = self.l2_indices.push_within_capacity((l3_cpu, l3_mapped));
            }
        }
        if self.freed_pt.capacity() < need.freed_pt {
            self.freed_pt
                .reserve(need.freed_pt - self.freed_pt.len(), gfp)?;
        }
        Ok(())
    }
}

impl Drop for PtPrealloc {
    fn drop(&mut self) {
        while let Some((cpu, dma)) = self.pages.pop() {
            if !cpu.is_null() {
                shim::dma_free(self.dev, PAGE_SIZE, cpu, dma);
            }
        }
    }
}

enum PtSource<'a> {
    Alloc,
    Prealloc(&'a mut PtPrealloc),
}

// SAFETY: `PgTable` is always accessed exclusively under its owning VM or kernel-PT mutex.
unsafe impl Send for PgTable {}

impl PgTable {
    /// Full 42-bit IAS geometry (64 L1 entries); probe paths size by `ChipSpec`.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(dev: *mut bindings::device) -> Result<Self> {
        Self::new_inner(dev, L1_ENTRIES, false)
    }

    #[inline(never)]
    pub(crate) fn new_boxed_with_l1(
        dev: *mut bindings::device,
        l1_count: usize,
    ) -> Result<KBox<Self>> {
        KBox::new(Self::new_inner(dev, l1_count, false)?, GFP_KERNEL).map_err(|_| ENOMEM)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_with_l1(dev: *mut bindings::device, l1_count: usize) -> Result<Self> {
        Self::new_inner(dev, l1_count, false)
    }

    /// A client VM's tables: every table page is charged to the caller's memory cgroup.
    /// Full 42-bit IAS geometry (64 L1 entries); probe paths size by `ChipSpec`.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_user(dev: *mut bindings::device) -> Result<Self> {
        Self::new_inner(dev, L1_ENTRIES, true)
    }

    pub(crate) fn new_user_with_l1(dev: *mut bindings::device, l1_count: usize) -> Result<Self> {
        Self::new_inner(dev, l1_count, true)
    }

    #[inline(never)]
    fn new_inner(dev: *mut bindings::device, l1_count: usize, accounted: bool) -> Result<Self> {
        if !l1_count.is_power_of_two() || l1_count < 4 || l1_count > L1_ENTRIES {
            return Err(EINVAL);
        }
        let gfp = if accounted {
            GFP_KERNEL_ACCOUNT
        } else {
            GFP_KERNEL
        };
        let mut l2 = KVec::with_capacity(l1_count, gfp)?;
        for _ in 0..l1_count {
            l2.push(None, gfp)?;
        }
        let spare = if accounted {
            KVec::with_capacity(SPARE_TABLES, gfp)?
        } else {
            KVec::new()
        };
        let freed_pt = if accounted {
            KVec::with_capacity(SPARE_TABLES, gfp)?
        } else {
            KVec::new()
        };
        let (l1_cpu, l1_dma) = if accounted {
            shim::pt_alloc(dev).ok_or(ENOMEM)?
        } else {
            shim::dma_alloc(dev, PAGE_SIZE).ok_or(ENOMEM)?
        };
        shim::clean_range(l1_cpu, PAGE_SIZE);

        Ok(Self {
            dev,
            l1_count,
            l1_cpu: l1_cpu.cast::<u64>(),
            l1_dma,
            borrowed_l1: false,
            l1_is_wb: true,
            clean_tables: true,
            native_gpu: false,
            trace_clean: false,
            clean_ticks: 0,
            accounted,
            pt_pages: 1,
            live_asid: 0,
            need_full_tlbi: false,
            cont_blocks: 0,
            l2,
            freed_pt,
            spare,
            const_l3: [None; 2],
            #[cfg(CONFIG_KUNIT = "y")]
            force_cont: None,
            #[cfg(CONFIG_KUNIT = "y")]
            clean_calls: 0,
            #[cfg(CONFIG_KUNIT = "y")]
            last_clean_addr: 0,
            #[cfg(CONFIG_KUNIT = "y")]
            last_clean_len: 0,
            #[cfg(CONFIG_KUNIT = "y")]
            drop_seq: core::ptr::null(),
        })
    }

    #[inline]
    fn cont_enabled(&self) -> bool {
        #[cfg(CONFIG_KUNIT = "y")]
        if let Some(v) = self.force_cont {
            return v;
        }
        shim::uat_cont_enabled()
    }

    /// Consume the sticky flag indicating a `PTE_CONT` transition occurred that requires a
    /// full ASID TLBI.
    #[inline]
    pub(crate) fn take_need_full_tlbi(&mut self) -> bool {
        core::mem::take(&mut self.need_full_tlbi)
    }

    /// Break-Before-Make TLB invalidation for a live user ASID.
    #[inline]
    fn bbm_tlbi(&self) {
        if self.live_asid != 0 {
            shim::tlbi_aside1os(u32::from(self.live_asid));
            shim::uat_stat_add(UAT_STAT_BBM_TLBI, 1);
        } else {
            shim::dsb_sy();
        }
    }

    /// Break all 128 entries of a `PTE_CONT` group to invalid, clean, barrier, and TLBI.
    fn bbm_break_cont_group(&mut self, tbl: *mut u64, base: usize) {
        for k in 0..CONT_PAGES {
            // SAFETY: `base + k < PT_ENTRIES` and `tbl` is a valid L3 page.
            unsafe { core::ptr::write_volatile(tbl.add(base + k), 0) };
        }
        if self.clean_tables {
            // SAFETY: `[base .. base + CONT_PAGES)` lies within the L3 page.
            shim::clean_range_nodsb(
                unsafe { tbl.add(base).cast::<u8>() },
                CONT_PAGES * 8,
            );
        }
        shim::dsb_sy();
        self.bbm_tlbi();
    }

    /// Split a 2 MiB `PTE_CONT` group into 128 independent 16 KiB PTEs using Break-Before-Make.
    /// Every `PTE_CONT` group this table emits is physically contiguous with identical attributes,
    /// so `tbl[base] & !PTE_CONT` suffices to reconstruct all 128 entries without allocation.
    fn bbm_split_cont_group(&mut self, tbl: *mut u64, base: usize) {
        // SAFETY: `base < PT_ENTRIES` and `tbl` is a valid L3 page.
        let p0 = unsafe { core::ptr::read_volatile(tbl.add(base)) } & !PTE_CONT;
        self.bbm_break_cont_group(tbl, base);
        for k in 0..CONT_PAGES {
            // SAFETY: `base + k < PT_ENTRIES` and `tbl` is a valid L3 page.
            unsafe {
                core::ptr::write_volatile(tbl.add(base + k), p0 + (k as u64) * (PAGE_SIZE as u64))
            };
        }
        if self.clean_tables {
            // SAFETY: `[base .. base + CONT_PAGES)` lies within the L3 page.
            shim::clean_range_nodsb(
                unsafe { tbl.add(base).cast::<u8>() },
                CONT_PAGES * 8,
            );
        }
        shim::dsb_sy();
        self.cont_blocks = self.cont_blocks.saturating_sub(1);
        shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, -1);
        shim::uat_stat_add(UAT_STAT_CONT_SPLITS, 1);
        if self.live_asid == 0 {
            self.need_full_tlbi = true;
        }
    }

    /// The constant table slot `(tbl, dma)` links, if it links one.
    fn const_of(consts: &[Option<ConstL3>; 2], tbl: *mut u64, dma: u64) -> Option<ConstL3> {
        if !tbl.is_null() || dma == 0 {
            return None;
        }
        consts.iter().flatten().find(|c| c.dma == dma).copied()
    }

    /// A table page whose every entry is `pte`, written back to memory.
    fn alloc_filled_pt_page_with(
        &mut self,
        pte: u64,
        src: &mut PtSource<'_>,
    ) -> Result<(*mut u8, u64)> {
        let (cpu, dma) = self.alloc_pt_page_with(src)?;
        let tbl = cpu.cast::<u64>();
        for j in 0..PT_ENTRIES {
            // SAFETY: `j < PT_ENTRIES` and `tbl` is a valid L3 page.
            unsafe { core::ptr::write_volatile(tbl.add(j), pte) };
        }
        shim::clean_range(cpu, PAGE_SIZE);
        Ok((cpu, dma))
    }

    /// A zeroed table page, written back to memory: a spare one, a preallocated one, or a new one.
    fn alloc_pt_page_with(&mut self, src: &mut PtSource<'_>) -> Result<(*mut u8, u64)> {
        let pair = match self.spare.pop() {
            Some(pair) => pair,
            None => match src {
                PtSource::Prealloc(pre) => pre.pages.pop().ok_or(ENOMEM)?,
                PtSource::Alloc => {
                    let (cpu, dma) = if self.accounted {
                        shim::pt_alloc(self.dev).ok_or(ENOMEM)?
                    } else {
                        shim::dma_alloc(self.dev, PAGE_SIZE).ok_or(ENOMEM)?
                    };
                    if self.clean_tables {
                        shim::clean_range(cpu, PAGE_SIZE);
                    }
                    (cpu, dma)
                }
            },
        };
        self.pt_pages += 1;
        Ok(pair)
    }

    /// Absorb leftover clean preallocated pages into `spare` up to `SPARE_TABLES`. Never allocates.
    pub(crate) fn absorb_prealloc_spare(&mut self, prealloc: &mut PtPrealloc) {
        if !self.accounted {
            return;
        }
        while self.spare.len() < SPARE_TABLES {
            let Some(pair) = prealloc.pages.pop() else {
                break;
            };
            if let Err(PushError(pair)) = self.spare.push_within_capacity(pair) {
                let _ = prealloc.pages.push_within_capacity(pair);
                break;
            }
        }
    }

    /// Attach a pre-reserved empty `freed_pt` buffer if it has more capacity than `self.freed_pt`.
    pub(crate) fn attach_freed_pt_buf(&mut self, buf: &mut KVec<(*mut u8, u64)>) {
        if self.freed_pt.is_empty() && buf.is_empty() && buf.capacity() > self.freed_pt.capacity() {
            core::mem::swap(&mut self.freed_pt, buf);
        }
    }

    #[inline]
    pub(crate) fn freed_pt_capacity(&self) -> usize {
        self.freed_pt.capacity()
    }

    /// Keep emptied tables from `freed` (`take_freed_pt`) for reuse, once the caller invalidated
    /// the TLB since they were unlinked, up to `SPARE_TABLES` on a client VM. Returns the rest,
    /// to free. Never allocates.
    pub(crate) fn keep_spare(&mut self, mut freed: KVec<(*mut u8, u64)>) -> KVec<(*mut u8, u64)> {
        if !self.accounted {
            return freed;
        }
        while self.spare.len() < SPARE_TABLES {
            let Some(pair) = freed.pop() else {
                break;
            };
            if let Err(PushError(pair)) = self.spare.push_within_capacity(pair) {
                /* Unreachable: a client VM's table reserves the room. `pair` came from
                 * `freed`, which has room for it again. */
                let _ = freed.push_within_capacity(pair);
                break;
            }
        }
        if freed.is_empty() {
            self.attach_freed_pt_buf(&mut freed);
        }
        freed
    }

    /// Number of cached spare page-table pages currently held for reuse.
    #[inline]
    pub(crate) fn spare_pages(&self) -> usize {
        self.spare.len()
    }

    /// Pop one cached spare page-table page so the caller can `dma_free` it outside the VM lock.
    #[inline]
    pub(crate) fn pop_spare(&mut self) -> Option<(*mut u8, u64)> {
        self.spare.pop()
    }

    /// Free all cached spare page-table pages back to the allocator while keeping the
    /// preallocated `spare` vector capacity so subsequent `keep_spare()` calls never allocate.
    /// Every spare page was already unlinked and TLB-invalidated before entering `spare`.
    /// Returns the number of pages freed.
    pub(crate) fn drain_spare(&mut self) -> usize {
        let mut drained = 0usize;
        while let Some((cpu, dma)) = self.spare.pop() {
            if !cpu.is_null() {
                shim::dma_free(self.dev, PAGE_SIZE, cpu, dma);
                drained += 1;
            }
        }
        drained
    }

    /// Allocation flags for this table's bookkeeping: a client VM's is charged to the caller's
    /// memory cgroup, like its table pages.
    fn gfp(&self) -> kernel::alloc::Flags {
        if self.accounted {
            GFP_KERNEL_ACCOUNT
        } else {
            GFP_KERNEL
        }
    }

    /// The per-L2 index of its L3 tables (CPU pointers and mapped-entry counts).
    /// L3 DMA addresses are read directly from the hardware L2 page table (`L2Entry::l3_dma`).
    fn alloc_l3_index(&self) -> Result<L2Index> {
        let gfp = self.gfp();
        let mut l3_cpu = KVec::new();
        let mut l3_mapped = KVec::new();
        l3_cpu.resize(PT_ENTRIES, core::ptr::null_mut(), gfp)?;
        l3_mapped.resize(PT_ENTRIES, 0, gfp)?;
        Ok((l3_cpu, l3_mapped))
    }

    fn alloc_l3_index_with(&self, src: &mut PtSource<'_>) -> Result<L2Index> {
        match src {
            PtSource::Prealloc(pre) => pre.l2_indices.pop().ok_or(ENOMEM),
            PtSource::Alloc => self.alloc_l3_index(),
        }
    }

    /// Take deferred empty page-table pages (L3 and L2) to free strictly AFTER TLBI completes.
    /// When empty, return a zero-capacity `KVec` so `self.freed_pt` retains its capacity across
    /// subsequent binds.
    pub(crate) fn take_freed_pt(&mut self) -> KVec<(*mut u8, u64)> {
        if self.freed_pt.is_empty() {
            return KVec::new();
        }
        core::mem::take(&mut self.freed_pt)
    }

    pub(crate) fn free_pt_pages(dev: *mut bindings::device, pages: KVec<(*mut u8, u64)>) {
        for (cpu, dma) in pages {
            if !cpu.is_null() {
                shim::dma_free(dev, PAGE_SIZE, cpu, dma);
            }
        }
    }

    pub(crate) fn adopt_l1(&mut self, cpu: *mut u64, dma: u64, is_wb: bool) {
        if !self.borrowed_l1 && !self.l1_cpu.is_null() {
            shim::dma_free(self.dev, PAGE_SIZE, self.l1_cpu.cast::<u8>(), self.l1_dma);
            self.pt_pages = self.pt_pages.saturating_sub(1);
        }
        self.l1_cpu = cpu;
        self.l1_dma = dma;
        self.borrowed_l1 = true;
        self.l1_is_wb = is_wb;
    }

    fn ensure_l1_points_to(&self, idx: usize, dma: u64) {
        if self.l1_cpu.is_null() {
            return;
        }
        // SAFETY: `idx < self.l1_count` and `l1_cpu` is a valid L1 table.
        let cur = unsafe { core::ptr::read_volatile(self.l1_cpu.add(idx)) };
        let addr = dma & PTE_ADDR_MASK;
        if (cur & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE)
            || (cur & PTE_ADDR_MASK) != addr
        {
            let pte = addr | PTE_VALID | PTE_TABLE;
            // SAFETY: `idx < self.l1_count` and `l1_cpu` is a valid L1 table.
            unsafe { core::ptr::write_volatile(self.l1_cpu.add(idx), pte) };
            if self.clean_tables {
                // SAFETY: `l1_cpu.add(idx)` is inside the L1 page.
                shim::clean_range(unsafe { self.l1_cpu.add(idx).cast::<u8>() }, 8);
            }
        }
    }

    pub(crate) fn pin_l2(&mut self, idx: usize) {
        if let Some(Some(entry)) = self.l2.get_mut(idx) {
            entry.pinned = true;
        }
    }

    pub(crate) fn has_l2(&self, idx: usize) -> bool {
        self.l2.get(idx).is_some_and(Option::is_some)
    }

    /// Adopt an externally-owned L2 table `(cpu, dma)` at `l1[idx]`.
    ///
    /// Returns `Ok(true)` if `(cpu, dma)` was installed as the new L2 mapping, or
    /// `Ok(false)` if `l2[idx]` already tracks the same physical `dma` page (in which
    /// case the existing canonical mapping and ownership are retained and pinned so a
    /// live L2 page is never self-freed or leaked).
    ///
    /// When replacing a previously host-owned L2 page with a different physical `dma`,
    /// the retired L2 page is queued onto `self.freed_pt` so the caller can free it
    /// strictly after L1 mirroring and TLBI complete.
    pub(crate) fn adopt_l2(
        &mut self,
        idx: usize,
        cpu: *mut u64,
        dma: u64,
        migrate: bool,
    ) -> Result<bool> {
        if idx >= self.l1_count || cpu.is_null() {
            return Err(EINVAL);
        }
        if let Some(ref mut old) = self.l2[idx] {
            if old.dma == dma {
                old.pinned = true;
                if !old.cpu.is_null() {
                    shim::clean_range(old.cpu.cast::<u8>(), PAGE_SIZE);
                }
                self.ensure_l1_points_to(idx, dma);
                return Ok(false);
            }
        }

        let gfp = self.gfp();
        let (l3_cpu, l3_mapped, active_l3, retired) = if let Some(old) = self.l2[idx].as_ref() {
            let needs_free = !old.borrowed && !old.cpu.is_null();
            if needs_free {
                self.freed_pt.reserve(1, gfp)?;
            }
            let old = self.l2[idx].take().ok_or(EINVAL)?;
            if migrate && !old.cpu.is_null() {
                for j in 0..PT_ENTRIES {
                    // SAFETY: both `old.cpu` and `cpu` are 16 KiB L2 tables.
                    let e = unsafe { core::ptr::read_volatile(old.cpu.add(j)) };
                    if e != 0 {
                        // SAFETY: `cpu` is a valid 16 KiB L2 table.
                        unsafe { core::ptr::write_volatile(cpu.add(j), e) };
                    }
                }
            }
            let retired = needs_free.then_some((old.cpu.cast::<u8>(), old.dma));
            (old.l3_cpu, old.l3_mapped, old.active_l3, retired)
        } else {
            let (l3_cpu, l3_mapped) = self.alloc_l3_index()?;
            (l3_cpu, l3_mapped, 0u16, None)
        };

        shim::clean_range(cpu.cast::<u8>(), PAGE_SIZE);
        self.ensure_l1_points_to(idx, dma);
        self.l2[idx] = Some(L2Entry {
            cpu,
            dma,
            borrowed: true,
            pinned: true,
            active_l3,
            l3_cpu,
            l3_mapped,
        });
        if let Some(page) = retired {
            let _ = self.freed_pt.push_within_capacity(page);
            self.pt_pages = self.pt_pages.saturating_sub(1);
        }
        Ok(true)
    }

    fn ensure_l2_with(&mut self, idx: usize, pinned: bool, src: &mut PtSource<'_>) -> Result<u64> {
        if idx >= self.l1_count {
            return Err(EINVAL);
        }
        if let Some(ref mut e) = self.l2[idx] {
            if pinned {
                e.pinned = true;
            }
            return Ok(e.dma);
        }
        let (l3_cpu, l3_mapped) = self.alloc_l3_index_with(src)?;
        let (cpu, dma) = self.alloc_pt_page_with(src)?;
        let pte = (dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
        // SAFETY: `idx < self.l1_count` and `l1_cpu` is a valid L1 table.
        unsafe { core::ptr::write_volatile(self.l1_cpu.add(idx), pte) };
        if self.clean_tables {
            // SAFETY: `l1_cpu.add(idx)` is inside the L1 page.
            shim::clean_range(unsafe { self.l1_cpu.add(idx).cast::<u8>() }, 8);
        }
        self.l2[idx] = Some(L2Entry {
            cpu: cpu.cast::<u64>(),
            dma,
            borrowed: false,
            pinned,
            active_l3: 0,
            l3_cpu,
            l3_mapped,
        });
        Ok(dma)
    }

    pub(crate) fn prealloc_l2(&mut self, idx: usize) -> Result<u64> {
        self.ensure_l2_with(idx, true, &mut PtSource::Alloc)
    }

    fn get_l3_with(
        &mut self,
        l1: usize,
        l2_idx: usize,
        create: bool,
        src: &mut PtSource<'_>,
    ) -> Result<*mut u64> {
        if l1 >= self.l1_count || l2_idx >= PT_ENTRIES {
            return Err(EINVAL);
        }
        if self.l2[l1].is_none() {
            if !create {
                return Ok(core::ptr::null_mut());
            }
            self.ensure_l2_with(l1, false, src)?;
        }
        let entry = self.l2[l1].as_ref().ok_or(ENOMEM)?;
        if entry.l3_cpu[l2_idx].is_null() {
            if !create {
                return Ok(core::ptr::null_mut());
            }
            /* A slot that links a constant table gets its own copy, at the point of coherency
             * before it replaces the shared one. */
            let shared = Self::const_of(
                &self.const_l3,
                entry.l3_cpu[l2_idx],
                entry.l3_dma(l2_idx),
            );
            let (cpu, dma) = match shared {
                Some(c) => self.alloc_filled_pt_page_with(c.pte, src)?,
                None => self.alloc_pt_page_with(src)?,
            };
            let entry = self.l2[l1].as_mut().ok_or(ENOMEM)?;
            let pte = (dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
            // SAFETY: `l2_idx < PT_ENTRIES` and `entry.cpu` is a valid L2 page.
            unsafe { core::ptr::write_volatile(entry.cpu.add(l2_idx), pte) };
            if self.clean_tables {
                // SAFETY: inside the L2 page.
                shim::clean_range(unsafe { entry.cpu.add(l2_idx).cast::<u8>() }, 8);
            }
            entry.l3_cpu[l2_idx] = cpu.cast::<u64>();
            entry.l3_mapped[l2_idx] = if shared.is_some() {
                PT_ENTRIES as u16
            } else {
                0
            };
            if shared.is_none() {
                entry.active_l3 = entry.active_l3.saturating_add(1);
            }
        }
        Ok(self.l2[l1].as_ref().ok_or(ENOMEM)?.l3_cpu[l2_idx])
    }

    /// Count an upper bound on the L2 indices and page-table pages `prepare_slots` will consume
    /// for `[va, va + size)` without allocating or modifying page tables.
    pub(crate) fn inspect_prepare(
        &self,
        va: u64,
        size: u64,
        whole: bool,
        seen_l1: &mut u64,
        need: &mut PtAllocNeed,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let slot = 1u64 << L2_SHIFT;
        let mut cur = va;
        while cur < end {
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let start = cur & !(slot - 1);
            let l2_missing = self.l2[l1].is_none();
            if l2_missing && (*seen_l1 & (1u64 << l1)) == 0 {
                *seen_l1 |= 1u64 << l1;
                need.l2_indices = need.l2_indices.saturating_add(1);
                need.pages = need.pages.saturating_add(1);
            }
            if whole || start < va || end - start < slot {
                let l3_missing =
                    l2_missing || self.l2[l1].as_ref().is_some_and(|e| e.l3_cpu[l2].is_null());
                // All tables are prepared before any leaf is written or reclaimed.
                // Only count requests for a private L3, never a whole shared slot.
                if l3_missing && need.recent_l3.insert(start) {
                    need.pages = need.pages.saturating_add(1);
                }
            }
            let Some(next) = start.checked_add(slot) else {
                break;
            };
            cur = next;
        }
        Ok(())
    }

    /// Count an upper bound on allocations `prepare_const` will consume without allocating.
    pub(crate) fn inspect_prepare_const(
        &self,
        va: u64,
        size: u64,
        kind: usize,
        pte: u64,
        seen_l1: &mut u64,
        seen_const: &mut [bool; 2],
        need: &mut PtAllocNeed,
    ) -> Result {
        if (pte & PTE_VALID) == 0 {
            return Err(EINVAL);
        }
        let pte = self.store_pte(pte);
        match self.const_l3.get(kind).ok_or(EINVAL)? {
            Some(c) if c.pte != pte => return Err(EINVAL),
            Some(_) => {}
            None => {
                if !seen_const[kind] {
                    seen_const[kind] = true;
                    need.pages = need.pages.saturating_add(1);
                }
            }
        }
        self.inspect_prepare(va, size, false, seen_l1, need)
    }

    /// Count an upper bound on allocations `prepare_clear` will consume without allocating.
    pub(crate) fn inspect_prepare_clear(
        &self,
        va: u64,
        size: u64,
        own_empty: bool,
        seen_l1: &mut u64,
        need: &mut PtAllocNeed,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let slot = 1u64 << L2_SHIFT;
        let first = va & !(slot - 1);
        let last = (end - 1) & !(slot - 1);
        let count = if last == first { 1 } else { 2 };
        for start in [first, last].into_iter().take(count) {
            if start >= va && end - start >= slot {
                continue;
            }
            let l1 = ((start >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((start >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let (l2_missing, needs) = match self.l2[l1].as_ref() {
                None => (true, own_empty),
                Some(e) => (
                    false,
                    e.l3_cpu[l2].is_null()
                        && (own_empty
                            || Self::const_of(&self.const_l3, e.l3_cpu[l2], e.l3_dma(l2))
                                .is_some()),
                ),
            };
            if needs && need.recent_l3.insert(start) {
                if l2_missing && (*seen_l1 & (1u64 << l1)) == 0 {
                    *seen_l1 |= 1u64 << l1;
                    need.l2_indices = need.l2_indices.saturating_add(1);
                    need.pages = need.pages.saturating_add(1);
                }
                need.pages = need.pages.saturating_add(1);
            }
        }
        Ok(())
    }

    /// Count an upper bound on existing owned L3/L2 tables `reclaim_empty(va, size)` could unlink.
    pub(crate) fn inspect_reclaim(&self, va: u64, size: u64, need: &mut PtAllocNeed) {
        let Some(end) = va.checked_add(size) else {
            return;
        };
        let mut cur = va;
        while cur < end {
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l1_end = end.min((cur | ((1u64 << L1_SHIFT) - 1)).saturating_add(1));
            let Some(entry) = self.l2[l1].as_ref() else {
                cur = l1_end;
                continue;
            };
            while cur < l1_end {
                let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
                cur = (cur | ((1u64 << L2_SHIFT) - 1)).saturating_add(1);
                if !entry.l3_cpu[l2].is_null() {
                    need.freed_pt = need.freed_pt.saturating_add(1);
                }
            }
            if !entry.borrowed && !entry.pinned {
                need.freed_pt = need.freed_pt.saturating_add(1);
            }
            cur = l1_end;
        }
    }

    /// Allocate every L2/L3 table `[va, va + size)` needs, so that a following `write_user`
    /// over that range cannot fail. Stops with `EINTR` when a fatal signal is pending. Writes
    /// no leaf entry: on error, tables allocated so far stay linked and empty until
    /// `reclaim_empty` frees them.
    pub(crate) fn prepare(&mut self, va: u64, size: u64) -> Result {
        self.prepare_slots_with(va, size, true, &mut PtSource::Alloc)
    }

    /// Zero-allocation [`Self::prepare`] drawing pages and L2 indices from `spare` / `prealloc`.
    pub(crate) fn prepare_from(&mut self, va: u64, size: u64, prealloc: &mut PtPrealloc) -> Result {
        self.prepare_slots_with(va, size, true, &mut PtSource::Prealloc(prealloc))
    }

    /// `prepare`, giving the 32 MiB slots `[va, va + size)` covers whole an L3 table only with
    /// `whole`.
    fn prepare_slots_with(
        &mut self,
        va: u64,
        size: u64,
        whole: bool,
        src: &mut PtSource<'_>,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let slot = 1u64 << L2_SHIFT;
        let mut cur = va;
        while cur < end {
            if cur != va && shim::cond_resched_or_fatal() {
                return Err(EINTR);
            }
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let start = cur & !(slot - 1);
            if whole || start < va || end - start < slot {
                self.get_l3_with(l1, l2, true, src)?;
            } else {
                self.ensure_l2_with(l1, false, src)?;
            }
            let Some(next) = start.checked_add(slot) else {
                break;
            };
            cur = next;
        }
        Ok(())
    }

    #[inline]
    fn store_pte(&self, pte: u64) -> u64 {
        if self.native_gpu {
            to_native_gpu_pte(pte)
        } else {
            pte
        }
    }

    /// `prepare` for a `MAP_ZERO` or `MAP_SCRATCH` op, whose every leaf is `pte` (`write_const`):
    /// constant table `kind` (made and filled on first use), the L2 tables of the range, and an
    /// L3 table of its own for each slot the range covers only in part. A whole slot needs none.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn prepare_const(&mut self, va: u64, size: u64, kind: usize, pte: u64) -> Result {
        self.prepare_const_with(va, size, kind, pte, &mut PtSource::Alloc)
    }

    /// Zero-allocation [`Self::prepare_const`] backed by `prealloc`.
    pub(crate) fn prepare_const_from(
        &mut self,
        va: u64,
        size: u64,
        kind: usize,
        pte: u64,
        prealloc: &mut PtPrealloc,
    ) -> Result {
        self.prepare_const_with(va, size, kind, pte, &mut PtSource::Prealloc(prealloc))
    }

    fn prepare_const_with(
        &mut self,
        va: u64,
        size: u64,
        kind: usize,
        pte: u64,
        src: &mut PtSource<'_>,
    ) -> Result {
        if (pte & PTE_VALID) == 0 {
            return Err(EINVAL);
        }
        let pte = self.store_pte(pte);
        match self.const_l3.get(kind).ok_or(EINVAL)? {
            /* One leaf per kind, for the life of the table. */
            Some(c) if c.pte != pte => return Err(EINVAL),
            Some(_) => {}
            None => {
                let (cpu, dma) = self.alloc_filled_pt_page_with(pte, src)?;
                let cpu = cpu.cast::<u64>();
                self.const_l3[kind] = Some(ConstL3 { cpu, dma, pte });
            }
        }
        self.prepare_slots_with(va, size, false, src)
    }

    /// Before a `VM_BIND` batch clears `[va, va + size)` (`clear_range`, which clears part of a
    /// slot only in a table of the slot's own): each slot the range covers only in part gets a
    /// table of its own if it links a constant table, or, with `own_empty`, if it has none (an
    /// earlier op of the batch may link one there). At most two slots; whole ones need nothing.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn prepare_clear(&mut self, va: u64, size: u64, own_empty: bool) -> Result {
        self.prepare_clear_with(va, size, own_empty, &mut PtSource::Alloc)
    }

    /// Zero-allocation [`Self::prepare_clear`] backed by `prealloc`.
    pub(crate) fn prepare_clear_from(
        &mut self,
        va: u64,
        size: u64,
        own_empty: bool,
        prealloc: &mut PtPrealloc,
    ) -> Result {
        self.prepare_clear_with(va, size, own_empty, &mut PtSource::Prealloc(prealloc))
    }

    fn prepare_clear_with(
        &mut self,
        va: u64,
        size: u64,
        own_empty: bool,
        src: &mut PtSource<'_>,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        let end = va.checked_add(size).ok_or(EINVAL)?;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        let slot = 1u64 << L2_SHIFT;
        let first = va & !(slot - 1);
        let last = (end - 1) & !(slot - 1);
        for start in [first, last] {
            /* A whole slot needs nothing. When `last` is `first`, the second pass finds a table. */
            if start >= va && end - start >= slot {
                continue;
            }
            let l1 = ((start >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((start >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let needs = match self.l2[l1].as_ref() {
                None => own_empty,
                Some(e) => {
                    e.l3_cpu[l2].is_null()
                        && (own_empty
                            || Self::const_of(&self.const_l3, e.l3_cpu[l2], e.l3_dma(l2))
                                .is_some())
                }
            };
            if needs {
                self.get_l3_with(l1, l2, true, src)?;
            }
        }
        Ok(())
    }

    /// Write user leaf entries over `[va, va + size)`, which `prepare` has covered. `phys`
    /// gives the physical address of page `i`, asked for in increasing order. Never fails and
    /// never stops on a signal, so a range is either written completely or, if `prepare` failed,
    /// not at all.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn write_user(
        &mut self,
        va: u64,
        size: u64,
        prot: u32,
        phys: impl FnMut(usize) -> u64,
    ) {
        self.write_user_with_cont(va, size, prot, true, phys);
    }

    /// Write user leaf entries over `[va, va + size)`, which `prepare` has covered, with explicit
    /// control over whether aligned 2 MiB contiguous runs may form `PTE_CONT` groups. Callers
    /// whose mappings may undergo live partial sub-range rebinds (such as `VM_BIND` sparse
    /// resources) pass `allow_cont = false` so 16 KiB leaves are emitted and partial tile
    /// rebinds never trigger a live `PTE_CONT` BBM split.
    pub(crate) fn write_user_with_cont(
        &mut self,
        va: u64,
        size: u64,
        prot: u32,
        allow_cont: bool,
        mut phys: impl FnMut(usize) -> u64,
    ) {
        let leaf_template = self.store_pte(encode_user_pte(0, prot));
        self.write_leaves(va, size, None, allow_cont, |i| {
            (phys(i) & PTE_ADDR_MASK) | leaf_template
        });
    }

    /// Map every page of `[va, va + size)`, which `prepare_const` covered, to the leaf of
    /// constant table `kind`: a whole slot without a table of its own links the constant table
    /// (one L2 entry), any other slot gets the leaf written into its table, as `write_user`
    /// writes it. Never fails and never stops on a signal.
    pub(crate) fn write_const(&mut self, va: u64, size: u64, kind: usize) {
        let Some(c) = self.const_l3.get(kind).copied().flatten() else {
            kernel::pr_warn_once!("drm_aurora: constant page-table write without its table\n");
            return;
        };
        self.write_leaves(va, size, Some(c), false, |_| c.pte);
    }

    /// Rewrite whole 2 MiB `PTE_CONT` groups already cleared to 0 and cleaned to PoC: issue one
    /// barrier + ASID TLBI, write all new `PTE_CONT` entries, clean them, and finish with one
    /// barrier.
    fn flush_cont_bbm_batch(
        &mut self,
        tbls: &[*mut u64],
        bases: &[u16],
        new0s: &[u64],
    ) {
        if tbls.is_empty() {
            return;
        }
        shim::dsb_sy();
        self.bbm_tlbi();
        for i in 0..tbls.len() {
            let tbl = tbls[i];
            let base = usize::from(bases[i]);
            let new0 = new0s[i];
            for k in 0..CONT_PAGES {
                // SAFETY: `base + k < PT_ENTRIES` and `tbl` is a valid L3 page.
                unsafe {
                    core::ptr::write_volatile(
                        tbl.add(base + k),
                        new0 + (k as u64) * (PAGE_SIZE as u64),
                    )
                };
            }
            if self.clean_tables {
                // SAFETY: `[base .. base + CONT_PAGES)` lies within the L3 page.
                self.clean_leaves(unsafe { tbl.add(base).cast::<u8>() }, CONT_PAGES * 8);
            }
        }
        shim::dsb_sy();
        if self.live_asid == 0 {
            self.need_full_tlbi = true;
        }
    }

    /// Outlined `PTE_CONT`-aware attribute rewrite for `reprot_user` and `downgrade_cached_range`.
    /// Batches up to `BBM_BATCH_GROUPS` whole 2 MiB `PTE_CONT` groups across L3 tables behind a
    /// single Break-Before-Make ASID TLBI while keeping `cond_resched()` outside any zeroed BBM
    /// window. Dropping `PTE_ATTR_CACHED` clears `PTE_CONT` in the same BBM pass so the teardown
    /// `clear_range()` / scratch overwrite that immediately follows needs no extra full-ASID TLBI.
    #[inline(never)]
    fn reprot_or_downgrade_cont(&mut self, va: u64, size: u64, mode: ContUpdate) -> u64 {
        const ATTR_MASK: u64 = 3 << 2;
        let total_pages = (size / (PAGE_SIZE as u64)) as usize;
        let mut idx = 0usize;
        let mut rewritten = 0u64;
        let mut tbls = [core::ptr::null_mut::<u64>(); BBM_BATCH_GROUPS];
        let mut new0s = [0u64; BBM_BATCH_GROUPS];
        let mut bases = [0u16; BBM_BATCH_GROUPS];
        let mut batch_len = 0usize;

        while idx < total_pages {
            if idx != 0 && batch_len == 0 {
                shim::cond_resched();
            }
            let cur = va + (idx as u64) * (PAGE_SIZE as u64);
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let l3 = ((cur >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
            let run = (PT_ENTRIES - l3).min(total_pages - idx);
            idx += run;
            let Some((tbl, prev_mapped)) = self.l2[l1]
                .as_ref()
                .map(|entry| (entry.l3_cpu[l2], entry.l3_mapped[l2]))
            else {
                continue;
            };
            if tbl.is_null() || prev_mapped == 0 {
                continue;
            }
            let mut pos = l3;
            let end = l3 + run;
            while pos < end {
                let g_base = pos & !(CONT_PAGES - 1);
                let g_end = (g_base + CONT_PAGES).min(end);
                let whole = pos == g_base && g_end == g_base + CONT_PAGES;
                // SAFETY: `g_base < PT_ENTRIES` and `tbl` is valid.
                let g0 = unsafe { core::ptr::read_volatile(tbl.add(g_base)) };
                if (g0 & (PTE_VALID | PTE_CONT)) == (PTE_VALID | PTE_CONT) {
                    let next0 = match mode {
                        ContUpdate::Reprot(tmpl) => {
                            let drops_cache = (g0 & ATTR_MASK) == PTE_ATTR_CACHED
                                && (tmpl & ATTR_MASK) != PTE_ATTR_CACHED;
                            let keep_cont = if drops_cache { 0 } else { PTE_CONT };
                            let new0 = (g0 & PTE_ADDR_MASK) | keep_cont | tmpl;
                            if whole {
                                rewritten += CONT_PAGES as u64;
                                if new0 == g0 {
                                    pos = g_end;
                                    continue;
                                }
                                Some((new0, drops_cache))
                            } else {
                                None
                            }
                        }
                        ContUpdate::DowngradeCached => {
                            if (g0 & ATTR_MASK) != PTE_ATTR_CACHED {
                                pos = g_end;
                                continue;
                            }
                            if whole {
                                rewritten += CONT_PAGES as u64;
                                Some(((g0 & !(ATTR_MASK | PTE_CONT)) | PTE_ATTR_UNCACHED, true))
                            } else {
                                None
                            }
                        }
                    };
                    if let Some((new0, drop_cont)) = next0 {
                        for k in 0..CONT_PAGES {
                            // SAFETY: `g_base + k < PT_ENTRIES` and `tbl` is valid.
                            unsafe { core::ptr::write_volatile(tbl.add(g_base + k), 0) };
                        }
                        if self.clean_tables {
                            // SAFETY: `[g_base .. g_base + CONT_PAGES)` lies within the L3 page.
                            shim::clean_range_nodsb(
                                unsafe { tbl.add(g_base).cast::<u8>() },
                                CONT_PAGES * 8,
                            );
                        }
                        if drop_cont {
                            self.cont_blocks = self.cont_blocks.saturating_sub(1);
                            shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, -1);
                        }
                        tbls[batch_len] = tbl;
                        new0s[batch_len] = new0;
                        bases[batch_len] = g_base as u16;
                        batch_len += 1;
                        if batch_len == BBM_BATCH_GROUPS {
                            self.flush_cont_bbm_batch(
                                &tbls[..batch_len],
                                &bases[..batch_len],
                                &new0s[..batch_len],
                            );
                            batch_len = 0;
                            shim::cond_resched();
                        }
                        pos = g_end;
                        continue;
                    }
                    if batch_len != 0 {
                        self.flush_cont_bbm_batch(
                            &tbls[..batch_len],
                            &bases[..batch_len],
                            &new0s[..batch_len],
                        );
                        batch_len = 0;
                    }
                    self.bbm_split_cont_group(tbl, g_base);
                }
                let mut dirty = 0u16;
                let mut first_dirty = 0usize;
                let mut last_dirty = 0usize;
                for slot in pos..g_end {
                    // SAFETY: `slot < PT_ENTRIES` and `tbl` is valid.
                    let old = unsafe { core::ptr::read_volatile(tbl.add(slot)) };
                    let new_pte = match mode {
                        ContUpdate::Reprot(tmpl) if (old & PTE_VALID) != 0 => {
                            Some((old & PTE_ADDR_MASK) | tmpl)
                        }
                        ContUpdate::DowngradeCached
                            if (old & PTE_VALID) != 0 && (old & ATTR_MASK) == PTE_ATTR_CACHED =>
                        {
                            Some((old & !ATTR_MASK) | PTE_ATTR_UNCACHED)
                        }
                        _ => None,
                    };
                    if let Some(pte) = new_pte {
                        // SAFETY: `slot < PT_ENTRIES` and `tbl` is valid.
                        unsafe { core::ptr::write_volatile(tbl.add(slot), pte) };
                        if dirty == 0 {
                            first_dirty = slot;
                        }
                        last_dirty = slot;
                        dirty += 1;
                    }
                }
                if dirty != 0 {
                    rewritten += u64::from(dirty);
                    if self.clean_tables {
                        // SAFETY: `[first_dirty ..= last_dirty]` lies within the L3 page.
                        self.clean_leaves(
                            unsafe { tbl.add(first_dirty).cast::<u8>() },
                            (last_dirty - first_dirty + 1) * 8,
                        );
                    }
                }
                pos = g_end;
            }
        }
        if batch_len != 0 {
            self.flush_cont_bbm_batch(
                &tbls[..batch_len],
                &bases[..batch_len],
                &new0s[..batch_len],
            );
        }
        rewritten
    }

    /// Outlined 2 MiB `PTE_CONT` leaf-write path so the `< 2 MiB` / non-cont fast path of
    /// `write_leaves` does not reserve the 1 KiB `vals` buffer on the stack.
    #[inline(never)]
    #[allow(clippy::too_many_arguments)]
    fn write_leaves_cont(
        &mut self,
        tbl: *mut u64,
        l1: usize,
        l2: usize,
        l3: usize,
        run: usize,
        prev_mapped: u16,
        idx: usize,
        cont_en: bool,
        pte: &mut dyn FnMut(usize) -> u64,
    ) {
        let pg = PAGE_SIZE as u64;
        if cont_en && run >= CONT_PAGES && (l3 & (CONT_PAGES - 1)) != 0 {
            shim::uat_stat_add(UAT_STAT_MISS_ALIGN, 1);
        }
        let end = l3 + run;
        let mut newly_mapped = 0u16;
        /* Batch Break-Before-Make across all whole live `PTE_CONT` groups in this L3 table before
         * consuming the page stream so overwriting a large contiguous BO issues one ASID TLBI per
         * 32 MiB instead of one per 2 MiB group. Non-contiguous groups are handled per group only
         * if promoted to `PTE_CONT` over existing valid PTEs (never when `!was_cont && !is_cont`).
         */
        let mut broken_mask = 0u16;
        if prev_mapped != 0 && self.cont_blocks != 0 {
            let mut p = l3;
            while p < end {
                let g_base = p & !(CONT_PAGES - 1);
                let g_end = (g_base + CONT_PAGES).min(end);
                let whole = p == g_base && g_end == g_base + CONT_PAGES;
                if whole {
                    // SAFETY: `g_base < PT_ENTRIES` and `tbl` is valid.
                    let g0 = unsafe { core::ptr::read_volatile(tbl.add(g_base)) };
                    if (g0 & (PTE_VALID | PTE_CONT)) == (PTE_VALID | PTE_CONT) {
                        for k in 0..CONT_PAGES {
                            // SAFETY: `g_base + k < PT_ENTRIES` and `tbl` is valid.
                            unsafe { core::ptr::write_volatile(tbl.add(g_base + k), 0) };
                        }
                        if self.clean_tables {
                            // SAFETY: `[g_base .. g_base + CONT_PAGES)` lies within the L3 page.
                            shim::clean_range_nodsb(
                                unsafe { tbl.add(g_base).cast::<u8>() },
                                CONT_PAGES * 8,
                            );
                        }
                        self.cont_blocks = self.cont_blocks.saturating_sub(1);
                        shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, -1);
                        broken_mask |= 1u16 << (g_base / CONT_PAGES);
                    }
                }
                p = g_end;
            }
            if broken_mask != 0 {
                shim::dsb_sy();
                self.bbm_tlbi();
            }
        }
        let mut pos = l3;
        let mut vals = [0u64; CONT_PAGES];
        while pos < end {
            let g_base = pos & !(CONT_PAGES - 1);
            let g_end = (g_base + CONT_PAGES).min(end);
            let seg = g_end - pos;
            let whole = pos == g_base && seg == CONT_PAGES;
            let was_broken = whole && (broken_mask & (1u16 << (g_base / CONT_PAGES))) != 0;
            if !whole && prev_mapped != 0 && self.cont_blocks != 0 {
                // SAFETY: `g_base < PT_ENTRIES` and `tbl` is valid.
                let g0 = unsafe { core::ptr::read_volatile(tbl.add(g_base)) };
                if (g0 & (PTE_VALID | PTE_CONT)) == (PTE_VALID | PTE_CONT) {
                    self.bbm_split_cont_group(tbl, g_base);
                }
            }
            if whole && cont_en {
                let base_i = idx + (pos - l3);
                for k in 0..CONT_PAGES {
                    vals[k] = pte(base_i + k);
                }
                let v0 = vals[0];
                let pa_aligned = (v0 & PTE_ADDR_MASK & CONT_MASK) == 0;
                let is_cont =
                    pa_aligned && (1..CONT_PAGES).all(|k| vals[k] == v0 + (k as u64) * pg);
                if !was_broken {
                    if prev_mapped == 0 {
                        newly_mapped = newly_mapped.saturating_add(CONT_PAGES as u16);
                    } else if prev_mapped == PT_ENTRIES as u16 {
                        if is_cont {
                            self.bbm_break_cont_group(tbl, g_base);
                        }
                    } else {
                        let mut had_valid = false;
                        let mut added = 0u16;
                        for k in 0..CONT_PAGES {
                            // SAFETY: `g_base + k < PT_ENTRIES` and `tbl` is valid.
                            let old = unsafe { core::ptr::read_volatile(tbl.add(g_base + k)) };
                            if (old & PTE_VALID) != 0 {
                                had_valid = true;
                            } else {
                                added += 1;
                            }
                        }
                        newly_mapped = newly_mapped.saturating_add(added);
                        if is_cont && had_valid {
                            self.bbm_break_cont_group(tbl, g_base);
                        }
                    }
                }
                let cont_bit = if is_cont { PTE_CONT } else { 0 };
                for (k, &v) in vals.iter().enumerate() {
                    // SAFETY: `g_base + k < PT_ENTRIES` and `tbl` is valid.
                    unsafe { core::ptr::write_volatile(tbl.add(g_base + k), v | cont_bit) };
                }
                if is_cont {
                    self.cont_blocks += 1;
                    shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, 1);
                } else if vals[1] != v0 || vals[CONT_PAGES - 1] != v0 {
                    if !pa_aligned {
                        shim::uat_stat_add(UAT_STAT_MISS_PA_ALIGN, 1);
                    } else {
                        shim::uat_stat_add(UAT_STAT_MISS_CONTIG, 1);
                    }
                }
            } else {
                let base_i = idx + (pos - l3);
                for j in 0..seg {
                    let val = pte(base_i + j);
                    if prev_mapped != 0 && !was_broken {
                        // SAFETY: `pos + j < PT_ENTRIES` and `tbl` is valid.
                        let old = unsafe { core::ptr::read_volatile(tbl.add(pos + j)) };
                        if (old & PTE_VALID) == 0 {
                            newly_mapped = newly_mapped.saturating_add(1);
                        }
                    } else if prev_mapped == 0 {
                        newly_mapped = newly_mapped.saturating_add(1);
                    }
                    // SAFETY: `pos + j < PT_ENTRIES` and `tbl` is valid.
                    unsafe { core::ptr::write_volatile(tbl.add(pos + j), val) };
                }
            }
            pos = g_end;
        }
        if newly_mapped != 0 {
            if let Some(ref mut entry) = self.l2[l1] {
                entry.l3_mapped[l2] = prev_mapped.saturating_add(newly_mapped);
            }
        }
        if self.clean_tables {
            // SAFETY: `[l3 .. l3 + run)` lies within the L3 page.
            self.clean_leaves(unsafe { tbl.add(l3).cast::<u8>() }, run * 8);
        }
    }

    /// Write valid leaf entries `pte(i)` (already converted with `store_pte`, with `PTE_VALID`
    /// set) over `[va, va + size)`, which `prepare` has covered: each L3 table's run of entries
    /// at once, cleaned once without a barrier (the caller's barrier and TLB invalidation follow).
    /// With `link`, a whole slot without a table of its own links that constant table instead, its
    /// L2 entries cleaned once per L2 table. Callers pass `allow_cont = true` only for whole-BO
    /// mappings (`BIND_ON_CREATE`) that do not undergo live partial sub-range rebinds; `VM_BIND`,
    /// constant, and firmware writes pass `allow_cont = false` so they never form new `PTE_CONT`
    /// groups while accounted user tables still run BBM when overwriting pre-existing `PTE_CONT`
    /// entries. Never fails and never stops on a signal.
    fn write_leaves(
        &mut self,
        va: u64,
        size: u64,
        link: Option<ConstL3>,
        allow_cont: bool,
        mut pte: impl FnMut(usize) -> u64,
    ) {
        let total_pages = (size / (PAGE_SIZE as u64)) as usize;
        let mut idx = 0usize;
        /* The L2 entries linked and not yet cleaned: L2 table, first and last index. */
        let mut linked: Option<(usize, usize, usize)> = None;
        let cont_en = allow_cont && self.accounted && self.cont_enabled();
        while idx < total_pages {
            if idx != 0 {
                shim::cond_resched();
            }
            let cur = va + (idx as u64) * (PAGE_SIZE as u64);
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let l3 = ((cur >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
            let run = (PT_ENTRIES - l3).min(total_pages - idx);
            if let (Some(c), Some(entry)) = (link, self.l2[l1].as_mut()) {
                if run == PT_ENTRIES && entry.l3_cpu[l2].is_null() {
                    let prev_dma = entry.l3_dma(l2);
                    if prev_dma != c.dma {
                        let desc = (c.dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
                        // SAFETY: `l2 < PT_ENTRIES` and `entry.cpu` is a valid L2 page.
                        unsafe { core::ptr::write_volatile(entry.cpu.add(l2), desc) };
                        if prev_dma == 0 {
                            entry.active_l3 = entry.active_l3.saturating_add(1);
                        }
                        entry.l3_mapped[l2] = PT_ENTRIES as u16;
                        linked = match linked {
                            Some((t, lo, _)) if t == l1 => Some((t, lo, l2)),
                            other => {
                                self.clean_l2_entries(other);
                                Some((l1, l2, l2))
                            }
                        };
                    }
                    idx += run;
                    continue;
                }
            }
            let (tbl, prev_mapped) = match self.l2[l1].as_ref() {
                Some(entry) => (entry.l3_cpu[l2], entry.l3_mapped[l2]),
                None => (core::ptr::null_mut(), 0),
            };
            if tbl.is_null() {
                /* `prepare` allocated every table of the range. */
                kernel::pr_warn_once!("drm_aurora: page-table write over an unprepared range\n");
                idx += run;
                continue;
            }
            /* Fast 2 MiB PTE_CONT path for accounted user VMs (leaves kernel FW tables on 16 KiB).
             * Skip the outlined path for `< 2 MiB` / non-cont writes into empty L3s (or when no
             * `PTE_CONT` blocks exist), while still entering it with `cont_en = false` if an
             * accounted user write overlaps pre-existing `PTE_CONT` entries that require BBM. */
            if (cont_en && run >= CONT_PAGES)
                || (self.accounted && self.cont_blocks != 0 && prev_mapped != 0)
            {
                self.write_leaves_cont(tbl, l1, l2, l3, run, prev_mapped, idx, cont_en, &mut pte);
                idx += run;
                continue;
            }
            /* `entry.l3_mapped[l2]` tracks the exact count of valid leaves in `tbl`.
             * When `prev_mapped == 0` every slot is empty (`newly_mapped = run`); when
             * `prev_mapped == PT_ENTRIES` every slot is already valid (`newly_mapped = 0`).
             * Both cases avoid per-entry volatile reads. */
            let newly_mapped = if prev_mapped == 0 || prev_mapped == PT_ENTRIES as u16 {
                for j in 0..run {
                    let val = pte(idx + j);
                    // SAFETY: `l3 + j < PT_ENTRIES` and `tbl` is a valid L3 page.
                    unsafe { core::ptr::write_volatile(tbl.add(l3 + j), val) };
                }
                if prev_mapped == 0 {
                    run as u16
                } else {
                    0
                }
            } else {
                let mut count = 0u16;
                for j in 0..run {
                    let val = pte(idx + j);
                    // SAFETY: `l3 + j < PT_ENTRIES` and `tbl` is a valid L3 page.
                    let old = unsafe { core::ptr::read_volatile(tbl.add(l3 + j)) };
                    // SAFETY: `l3 + j < PT_ENTRIES` and `tbl` is a valid L3 page.
                    unsafe { core::ptr::write_volatile(tbl.add(l3 + j), val) };
                    if (old & PTE_VALID) == 0 {
                        count += 1;
                    }
                }
                count
            };
            if newly_mapped != 0 {
                if let Some(ref mut entry) = self.l2[l1] {
                    entry.l3_mapped[l2] = prev_mapped.saturating_add(newly_mapped);
                }
            }
            if self.clean_tables {
                // SAFETY: `[l3 .. l3 + run)` lies within the L3 page.
                self.clean_leaves(unsafe { tbl.add(l3).cast::<u8>() }, run * 8);
            }
            idx += run;
        }
        self.clean_l2_entries(linked);
    }

    /// Clean L2 entries `lo..=hi` of L2 table `l1`, `(l1, lo, hi)`, without a barrier.
    fn clean_l2_entries(&self, run: Option<(usize, usize, usize)>) {
        let Some((l1, lo, hi)) = run else {
            return;
        };
        if let (true, Some(entry)) = (self.clean_tables, self.l2[l1].as_ref()) {
            // SAFETY: `lo <= hi < PT_ENTRIES`: entries `lo..=hi` lie within the L2 page.
            shim::clean_range_nodsb(unsafe { entry.cpu.add(lo).cast::<u8>() }, (hi - lo + 1) * 8);
        }
    }

    /// Clean `len` bytes of leaf entries without a barrier, adding the time to `clean_ticks`
    /// while `trace_clean` is set.
    #[inline]
    fn clean_leaves(&mut self, addr: *const u8, len: usize) {
        #[cfg(CONFIG_KUNIT = "y")]
        {
            self.clean_calls += 1;
            self.last_clean_addr = addr as usize;
            self.last_clean_len = len;
        }
        if !self.trace_clean {
            shim::clean_range_nodsb(addr, len);
            return;
        }
        let t0 = shim::timer_counter();
        shim::clean_range_nodsb(addr, len);
        self.clean_ticks = self
            .clean_ticks
            .wrapping_add(shim::timer_counter().wrapping_sub(t0));
    }

    /// `prepare` then `write_user` for page list `pages`.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn map_user_pages(&mut self, va: u64, pages: &[u64], prot: u32) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if pages.is_empty() || pages.iter().any(|&pa| (pa & mask) != 0) {
            return Err(EINVAL);
        }
        let size = (pages.len() as u64) * (PAGE_SIZE as u64);
        self.prepare(va, size)?;
        self.write_user(va, size, prot, |i| pages[i]);
        Ok(())
    }

    /// `prepare` then `write_user` for a physically contiguous range, or for one page repeated
    /// over the whole range (`single_page`).
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn map_user_range(
        &mut self,
        va: u64,
        phys: u64,
        size: u64,
        prot: u32,
        single_page: bool,
    ) -> Result {
        if (phys & ((PAGE_SIZE as u64) - 1)) != 0 {
            return Err(EINVAL);
        }
        self.prepare(va, size)?;
        self.write_user(va, size, prot, |i| {
            if single_page {
                phys
            } else {
                phys + (i as u64) * (PAGE_SIZE as u64)
            }
        });
        Ok(())
    }

    /// `map_fw_pages` for the physically contiguous range at `phys`.
    pub(crate) fn map_fw_range(&mut self, va: u64, phys: u64, size: u64, attrs: u64) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return Err(EINVAL);
        }
        if let Err(e) = self.prepare(va, size) {
            let _ = self.reclaim_empty(va, size);
            return Err(e);
        }
        let attrs = self.store_pte(attrs);
        self.write_leaves(va, size, None, false, |i| {
            encode_fw_pte(phys + (i as u64) * (PAGE_SIZE as u64), attrs)
        });
        shim::dsb_sy();
        Ok(())
    }

    /// Map page list `pages` at `va` with `attrs`: every table the range needs allocated first
    /// (`prepare`), then each L3 table's run of entries written at once and cleaned once, and one
    /// barrier, as VM_BIND writes a range (`write_user`) and as stock maps a list of segments,
    /// with at most one point-of-coherency clean per leaf-table slice and a single `dsb sy` at
    /// the end (`map_segments`, pgtable.rs:1269-1271). It used to clean each entry with a full
    /// barrier of its own: 7808 barriers for a Classic render pair. On error nothing is mapped;
    /// tables left empty are queued on `freed_pt`.
    pub(crate) fn map_fw_pages(&mut self, va: u64, pages: &[u64], attrs: u64) -> Result {
        self.map_fw_pages_with(va, pages, |_| attrs)
    }

    /// Zero-allocation [`Self::map_fw_pages`] drawing all page tables from `spare` / `prealloc`.
    pub(crate) fn map_fw_pages_from(
        &mut self,
        va: u64,
        pages: &[u64],
        attrs: u64,
        prealloc: &mut PtPrealloc,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if pages.is_empty() || (va & mask) != 0 {
            return Err(EINVAL);
        }
        let size = (pages.len() as u64)
            .checked_mul(PAGE_SIZE as u64)
            .ok_or(EINVAL)?;
        if let Err(e) = self.prepare_from(va, size, prealloc) {
            let _ = self.reclaim_empty_noalloc(va, size);
            return Err(e);
        }
        let attrs = self.store_pte(attrs);
        self.write_leaves(va, size, None, false, |i| encode_fw_pte(pages[i], attrs));
        shim::dsb_sy();
        Ok(())
    }

    /// Map page list `pages` at `va` with per-page attributes from `attr_for(page_index)`.
    pub(crate) fn map_fw_pages_with(
        &mut self,
        va: u64,
        pages: &[u64],
        mut attr_for: impl FnMut(usize) -> u64,
    ) -> Result {
        let mask = (PAGE_SIZE as u64) - 1;
        if pages.is_empty() || (va & mask) != 0 {
            return Err(EINVAL);
        }
        let size = (pages.len() as u64)
            .checked_mul(PAGE_SIZE as u64)
            .ok_or(EINVAL)?;
        if let Err(e) = self.prepare(va, size) {
            let _ = self.reclaim_empty(va, size);
            return Err(e);
        }
        let native_gpu = self.native_gpu;
        self.write_leaves(va, size, None, false, |i| {
            let attrs = attr_for(i);
            let attrs = if native_gpu {
                to_native_gpu_pte(attrs)
            } else {
                attrs
            };
            encode_fw_pte(pages[i], attrs)
        });
        shim::dsb_sy();
        Ok(())
    }

    /// Clear the leaf entries of `[va, va + size)` and queue L3 and L2 tables left empty on
    /// `freed_pt` (freed by the caller after its TLB invalidation). Returns the number of
    /// entries cleared. Never fails and never stops on a signal.
    pub(crate) fn unmap_range(&mut self, va: u64, size: u64) -> u64 {
        let n = self.clear_range(va, size);
        let _ = self.reclaim_empty(va, size);
        n
    }

    /// Rewrite the valid user leaves of `[va, va + size)` with `prot`, keeping the pages they map,
    /// as stock's `reprot_pages` (pgtable.rs:1338-1360) does for the uncached downgrade of a
    /// GPU-cached leaf before it is unmapped. Each L3 table's modified span is cleaned once,
    /// without a barrier: the caller's TLB invalidation brings one. Returns the leaves rewritten.
    /// Never fails and never stops on a signal.
    pub(crate) fn reprot_user(&mut self, va: u64, size: u64, prot: u32) -> u64 {
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return 0;
        }
        let leaf_template = self.store_pte(encode_user_pte(0, prot));
        if self.cont_blocks != 0 {
            return self.reprot_or_downgrade_cont(va, size, ContUpdate::Reprot(leaf_template));
        }
        let total_pages = (size / (PAGE_SIZE as u64)) as usize;
        let mut idx = 0usize;
        let mut rewritten = 0u64;
        while idx < total_pages {
            if idx != 0 {
                shim::cond_resched();
            }
            let cur = va + (idx as u64) * (PAGE_SIZE as u64);
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let l3 = ((cur >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
            let run = (PT_ENTRIES - l3).min(total_pages - idx);
            idx += run;
            let Some((tbl, prev_mapped)) = self.l2[l1]
                .as_ref()
                .map(|entry| (entry.l3_cpu[l2], entry.l3_mapped[l2]))
            else {
                continue;
            };
            if tbl.is_null() || prev_mapped == 0 {
                continue;
            }
            let mut rewritten_in_l3 = 0u16;
            let mut first_dirty = 0usize;
            let mut last_dirty = 0usize;
            for j in 0..run {
                let slot = l3 + j;
                // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                let old = unsafe { core::ptr::read_volatile(tbl.add(slot)) };
                if (old & PTE_VALID) != 0 {
                    let pte = (old & PTE_ADDR_MASK) | leaf_template;
                    // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                    unsafe { core::ptr::write_volatile(tbl.add(slot), pte) };
                    if rewritten_in_l3 == 0 {
                        first_dirty = slot;
                    }
                    last_dirty = slot;
                    rewritten_in_l3 += 1;
                    if rewritten_in_l3 == prev_mapped {
                        break;
                    }
                }
            }
            if rewritten_in_l3 != 0 {
                rewritten += u64::from(rewritten_in_l3);
                if self.clean_tables {
                    // SAFETY: `[first_dirty ..= last_dirty]` lies within `[l3 .. l3 + run)` inside
                    // the L3 page.
                    self.clean_leaves(
                        unsafe { tbl.add(first_dirty).cast::<u8>() },
                        (last_dirty - first_dirty + 1) * 8,
                    );
                }
            }
        }
        rewritten
    }

    /// Downgrade any valid GPU-cached (`PTE_ATTR_CACHED`) leaves in `[va, va + size)` to
    /// `PTE_ATTR_UNCACHED` before unmapping, matching `reprot_user`'s SLC teardown ordering.
    pub(crate) fn downgrade_cached_range(&mut self, va: u64, size: u64) -> u64 {
        const ATTR_MASK: u64 = 3 << 2;
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return 0;
        }
        if self.cont_blocks != 0 {
            return self.reprot_or_downgrade_cont(va, size, ContUpdate::DowngradeCached);
        }
        let total_pages = (size / (PAGE_SIZE as u64)) as usize;
        let mut idx = 0usize;
        let mut rewritten = 0u64;
        while idx < total_pages {
            if idx != 0 {
                shim::cond_resched();
            }
            let cur = va + (idx as u64) * (PAGE_SIZE as u64);
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let l3 = ((cur >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
            let run = (PT_ENTRIES - l3).min(total_pages - idx);
            idx += run;
            let Some((tbl, prev_mapped)) = self.l2[l1]
                .as_ref()
                .map(|entry| (entry.l3_cpu[l2], entry.l3_mapped[l2]))
            else {
                continue;
            };
            if tbl.is_null() || prev_mapped == 0 {
                continue;
            }
            let mut seen_valid = 0u16;
            let mut dirty_in_l3 = 0u16;
            let mut first_dirty = 0usize;
            let mut last_dirty = 0usize;
            for j in 0..run {
                let slot = l3 + j;
                // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                let old = unsafe { core::ptr::read_volatile(tbl.add(slot)) };
                if (old & PTE_VALID) != 0 {
                    if (old & ATTR_MASK) == PTE_ATTR_CACHED {
                        let pte = (old & !ATTR_MASK) | PTE_ATTR_UNCACHED;
                        // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                        unsafe { core::ptr::write_volatile(tbl.add(slot), pte) };
                        if dirty_in_l3 == 0 {
                            first_dirty = slot;
                        }
                        last_dirty = slot;
                        dirty_in_l3 += 1;
                    }
                    seen_valid += 1;
                    if seen_valid == prev_mapped {
                        break;
                    }
                }
            }
            if dirty_in_l3 != 0 {
                rewritten += u64::from(dirty_in_l3);
                if self.clean_tables {
                    // SAFETY: `[first_dirty ..= last_dirty]` lies within `[l3 .. l3 + run)` inside
                    // the L3 page.
                    self.clean_leaves(
                        unsafe { tbl.add(first_dirty).cast::<u8>() },
                        (last_dirty - first_dirty + 1) * 8,
                    );
                }
            }
        }
        rewritten
    }

    /// `unmap_range` without freeing empty tables: within a VM_BIND batch a later op may
    /// write into a table an earlier one emptied (`bind_batch` reclaims once at the end).
    pub(crate) fn clear_range(&mut self, va: u64, size: u64) -> u64 {
        let mask = (PAGE_SIZE as u64) - 1;
        if size == 0 || (va & mask) != 0 || (size & mask) != 0 {
            return 0;
        }
        let total_pages = (size / (PAGE_SIZE as u64)) as usize;
        let mut idx = 0usize;
        let mut unmapped = 0u64;
        while idx < total_pages {
            if idx != 0 {
                shim::cond_resched();
            }
            let cur = va + (idx as u64) * (PAGE_SIZE as u64);
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
            let l3 = ((cur >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
            let run = (PT_ENTRIES - l3).min(total_pages - idx);
            idx += run;
            let consts = self.const_l3;
            let Some(entry) = self.l2[l1].as_mut() else {
                continue;
            };
            let tbl = entry.l3_cpu[l2];
            if tbl.is_null() {
                if Self::const_of(&consts, tbl, entry.l3_dma(l2)).is_none() {
                    continue;
                }
                /* The slot links a constant table: a whole one drops the link. `prepare_clear`
                 * gave a slot cleared in part a table of its own. */
                if run != PT_ENTRIES {
                    kernel::pr_warn_once!("drm_aurora: partial clear of a constant slot\n");
                    continue;
                }
                // SAFETY: `l2 < PT_ENTRIES` and `entry.cpu` is a valid L2 page.
                unsafe { core::ptr::write_volatile(entry.cpu.add(l2), 0) };
                if self.clean_tables {
                    // SAFETY: inside the L2 page.
                    shim::clean_range_nodsb(unsafe { entry.cpu.add(l2).cast::<u8>() }, 8);
                }
                entry.active_l3 = entry.active_l3.saturating_sub(1);
                unmapped += u64::from(entry.l3_mapped[l2]);
                entry.l3_mapped[l2] = 0;
                continue;
            }
            let prev_mapped = entry.l3_mapped[l2];
            if prev_mapped == 0 {
                continue;
            }
            if self.cont_blocks != 0 {
                let mut pos = l3;
                let end = l3 + run;
                while pos < end {
                    let g_base = pos & !(CONT_PAGES - 1);
                    let g_end = (g_base + CONT_PAGES).min(end);
                    let whole = pos == g_base && g_end == g_base + CONT_PAGES;
                    // SAFETY: `g_base < PT_ENTRIES` and `tbl` is valid.
                    let g0 = unsafe { core::ptr::read_volatile(tbl.add(g_base)) };
                    if (g0 & (PTE_VALID | PTE_CONT)) == (PTE_VALID | PTE_CONT) {
                        if whole {
                            for k in 0..CONT_PAGES {
                                // SAFETY: `g_base + k < PT_ENTRIES`.
                                unsafe { core::ptr::write_volatile(tbl.add(g_base + k), 0) };
                            }
                            if self.clean_tables {
                                // SAFETY: inside L3 page.
                                self.clean_leaves(
                                    unsafe { tbl.add(g_base).cast::<u8>() },
                                    CONT_PAGES * 8,
                                );
                            }
                            if let Some(entry) = self.l2[l1].as_mut() {
                                entry.l3_mapped[l2] =
                                    entry.l3_mapped[l2].saturating_sub(CONT_PAGES as u16);
                            }
                            unmapped += CONT_PAGES as u64;
                            self.cont_blocks = self.cont_blocks.saturating_sub(1);
                            shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, -1);
                            self.need_full_tlbi = true;
                            pos = g_end;
                            continue;
                        }
                        self.bbm_split_cont_group(tbl, g_base);
                    }
                    let mut cleared = 0u16;
                    let mut first_dirty = 0usize;
                    let mut last_dirty = 0usize;
                    for slot in pos..g_end {
                        // SAFETY: `slot < PT_ENTRIES` and `tbl` is valid.
                        let old = unsafe { core::ptr::read_volatile(tbl.add(slot)) };
                        if (old & PTE_VALID) != 0 {
                            // SAFETY: `slot < PT_ENTRIES` and `tbl` is valid.
                            unsafe { core::ptr::write_volatile(tbl.add(slot), 0) };
                            if cleared == 0 {
                                first_dirty = slot;
                            }
                            last_dirty = slot;
                            cleared += 1;
                        }
                    }
                    if cleared != 0 {
                        if let Some(entry) = self.l2[l1].as_mut() {
                            entry.l3_mapped[l2] = entry.l3_mapped[l2].saturating_sub(cleared);
                        }
                        unmapped += u64::from(cleared);
                        if self.clean_tables {
                            // SAFETY: inside L3 page.
                            self.clean_leaves(
                                unsafe { tbl.add(first_dirty).cast::<u8>() },
                                (last_dirty - first_dirty + 1) * 8,
                            );
                        }
                    }
                    pos = g_end;
                }
                continue;
            }
            if prev_mapped == PT_ENTRIES as u16 {
                for j in 0..run {
                    // SAFETY: `l3 + j < PT_ENTRIES` and `tbl` is a valid L3 page.
                    unsafe { core::ptr::write_volatile(tbl.add(l3 + j), 0) };
                }
                entry.l3_mapped[l2] = prev_mapped.saturating_sub(run as u16);
                unmapped += run as u64;
                if self.clean_tables {
                    // SAFETY: `[l3 .. l3 + run)` lies within the L3 page.
                    self.clean_leaves(unsafe { tbl.add(l3).cast::<u8>() }, run * 8);
                }
                continue;
            }
            let mut cleared = 0u16;
            let mut first_dirty = 0usize;
            let mut last_dirty = 0usize;
            for j in 0..run {
                let slot = l3 + j;
                // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                let old = unsafe { core::ptr::read_volatile(tbl.add(slot)) };
                if (old & PTE_VALID) != 0 {
                    // SAFETY: `slot < PT_ENTRIES` and `tbl` is a valid L3 page.
                    unsafe { core::ptr::write_volatile(tbl.add(slot), 0) };
                    if cleared == 0 {
                        first_dirty = slot;
                    }
                    last_dirty = slot;
                    cleared += 1;
                    if cleared == prev_mapped {
                        break;
                    }
                }
            }
            if cleared != 0 {
                entry.l3_mapped[l2] = prev_mapped.saturating_sub(cleared);
                unmapped += u64::from(cleared);
                if self.clean_tables {
                    // SAFETY: `[first_dirty ..= last_dirty]` lies within `[l3 .. l3 + run)` inside
                    // the L3 page.
                    self.clean_leaves(
                        unsafe { tbl.add(first_dirty).cast::<u8>() },
                        (last_dirty - first_dirty + 1) * 8,
                    );
                }
            }
        }
        unmapped
    }

    /// Unlink empty owned L3 tables and empty unpinned owned L2 tables in `[va, va + size)` and
    /// queue their DMA pages on `freed_pt` (freed strictly after TLB invalidation). Returns
    /// `true` if any L2 table was unlinked, signaling callers using range TLBI to flush the full
    /// ASID so no intermediate walk-cache entry can still reference the freed L2 page. A table
    /// stays linked if `freed_pt` cannot grow.
    pub(crate) fn reclaim_empty(&mut self, va: u64, size: u64) -> bool {
        self.reclaim_empty_inner(va, size, true)
    }

    /// Zero-allocation [`Self::reclaim_empty`], pushing only into pre-reserved `freed_pt` capacity.
    pub(crate) fn reclaim_empty_noalloc(&mut self, va: u64, size: u64) -> bool {
        self.reclaim_empty_inner(va, size, false)
    }

    fn reclaim_empty_inner(&mut self, va: u64, size: u64, allow_alloc: bool) -> bool {
        let Some(end) = va.checked_add(size) else {
            return false;
        };
        let gfp = self.gfp();
        let mut cur = va;
        let mut reclaimed_l2 = false;
        while cur < end {
            let l1 = ((cur >> L1_SHIFT) as usize) & (self.l1_count - 1);
            let l1_end = end.min((cur | ((1u64 << L1_SHIFT) - 1)).saturating_add(1));
            let Some(entry) = self.l2[l1].as_mut() else {
                cur = l1_end;
                continue;
            };
            while cur < l1_end {
                let l2 = ((cur >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
                cur = (cur | ((1u64 << L2_SHIFT) - 1)).saturating_add(1);
                let tbl = entry.l3_cpu[l2];
                if tbl.is_null() || entry.l3_mapped[l2] != 0 {
                    continue;
                }
                let l3_dma = entry.l3_dma(l2);
                let pushed = if self.freed_pt.len() < self.freed_pt.capacity() {
                    self.freed_pt
                        .push_within_capacity((tbl.cast::<u8>(), l3_dma))
                        .is_ok()
                } else if allow_alloc {
                    self.freed_pt.push((tbl.cast::<u8>(), l3_dma), gfp).is_ok()
                } else {
                    false
                };
                if !pushed {
                    continue;
                }
                // SAFETY: `l2 < PT_ENTRIES` and `entry.cpu` is a valid L2 page.
                unsafe { core::ptr::write_volatile(entry.cpu.add(l2), 0) };
                if self.clean_tables {
                    // SAFETY: inside the L2 page.
                    shim::clean_range_nodsb(unsafe { entry.cpu.add(l2).cast::<u8>() }, 8);
                }
                entry.l3_cpu[l2] = core::ptr::null_mut();
                entry.active_l3 = entry.active_l3.saturating_sub(1);
                self.pt_pages = self.pt_pages.saturating_sub(1);
            }
            if !entry.borrowed && !entry.pinned && entry.active_l3 == 0 {
                let l2_cpu = entry.cpu.cast::<u8>();
                let l2_dma = entry.dma;
                let pushed = if self.freed_pt.len() < self.freed_pt.capacity() {
                    self.freed_pt
                        .push_within_capacity((l2_cpu, l2_dma))
                        .is_ok()
                } else if allow_alloc {
                    self.freed_pt.push((l2_cpu, l2_dma), gfp).is_ok()
                } else {
                    false
                };
                if pushed {
                    // SAFETY: `l1 < self.l1_count` and `l1_cpu` is a valid L1 page.
                    unsafe { core::ptr::write_volatile(self.l1_cpu.add(l1), 0) };
                    if self.clean_tables {
                        // SAFETY: `l1_cpu.add(l1)` is inside the L1 page.
                        shim::clean_range_nodsb(unsafe { self.l1_cpu.add(l1).cast::<u8>() }, 8);
                    }
                    self.l2[l1] = None;
                    self.pt_pages = self.pt_pages.saturating_sub(1);
                    reclaimed_l2 = true;
                }
            }
            cur = l1_end;
        }
        reclaimed_l2
    }

    /// DMA address of the L3 table that maps `va`, 0 for none.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn l3_dma_of(&self, va: u64) -> u64 {
        let l1 = ((va >> L1_SHIFT) as usize) & (self.l1_count - 1);
        let l2 = ((va >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
        self.l2[l1].as_ref().map_or(0, |e| e.l3_dma(l2))
    }

    #[cfg(CONFIG_KUNIT = "y")]
    fn l3_cpu_of(&self, va: u64) -> *mut u64 {
        let l1 = ((va >> L1_SHIFT) as usize) & (self.l1_count - 1);
        let l2 = ((va >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
        self.l2[l1]
            .as_ref()
            .map_or(core::ptr::null_mut(), |e| e.l3_cpu[l2])
    }

    #[cfg(CONFIG_KUNIT = "y")]
    fn l3_mapped_of(&self, va: u64) -> u16 {
        let l1 = ((va >> L1_SHIFT) as usize) & (self.l1_count - 1);
        let l2 = ((va >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
        self.l2[l1].as_ref().map_or(0, |e| e.l3_mapped[l2])
    }

    #[cfg(CONFIG_KUNIT = "y")]
    fn reset_clean_stats(&mut self) {
        self.clean_calls = 0;
        self.last_clean_addr = 0;
        self.last_clean_len = 0;
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn lookup(&self, va: u64) -> u64 {
        let l1 = ((va >> L1_SHIFT) as usize) & (self.l1_count - 1);
        let l2 = ((va >> L2_SHIFT) as usize) & (PT_ENTRIES - 1);
        let l3 = ((va >> L3_SHIFT) as usize) & (PT_ENTRIES - 1);
        let Some(ref entry) = self.l2[l1] else {
            return 0;
        };
        let tbl = entry.l3_cpu[l2];
        if tbl.is_null() {
            return Self::const_of(&self.const_l3, tbl, entry.l3_dma(l2)).map_or(0, |c| c.pte);
        }
        // SAFETY: `l3 < PT_ENTRIES` and `tbl` is a valid L3 page.
        unsafe { core::ptr::read_volatile(tbl.add(l3)) }
    }

    pub(crate) fn clean_all(&self) {
        for entry in self.l2.iter().flatten() {
            for &tbl in entry.l3_cpu.iter() {
                if !tbl.is_null() {
                    shim::clean_range(tbl.cast::<u8>(), PAGE_SIZE);
                }
            }
            if !entry.cpu.is_null() {
                shim::clean_range(entry.cpu.cast::<u8>(), PAGE_SIZE);
            }
        }
        if !self.l1_cpu.is_null() {
            shim::clean_range(self.l1_cpu.cast::<u8>(), PAGE_SIZE);
        }
    }

    /// Clean host-owned L2 and L3 table pages back to PoC before a cold hibernation restart,
    /// without touching borrowed DT reserved pages (`l1_cpu` or firmware's `l2[2]`).
    pub(crate) fn clean_host_tables(&self) {
        for entry in self.l2.iter().flatten() {
            for &tbl in entry.l3_cpu.iter() {
                if !tbl.is_null() {
                    shim::clean_range(tbl.cast::<u8>(), PAGE_SIZE);
                }
            }
            if !entry.borrowed && !entry.cpu.is_null() {
                shim::clean_range(entry.cpu.cast::<u8>(), PAGE_SIZE);
            }
        }
        if !self.borrowed_l1 && !self.l1_cpu.is_null() {
            shim::clean_range(self.l1_cpu.cast::<u8>(), PAGE_SIZE);
        }
    }

    pub(crate) fn l2_dma(&self, idx: usize) -> u64 {
        self.l2
            .get(idx)
            .and_then(|o| o.as_ref())
            .map_or(0, |e| e.dma)
    }
}

impl Drop for PgTable {
    fn drop(&mut self) {
        if self.cont_blocks != 0 {
            shim::uat_stat_add(UAT_STAT_CONT_BLOCKS, -(self.cont_blocks as i64));
            self.cont_blocks = 0;
        }
        let pending = core::mem::take(&mut self.freed_pt);
        Self::free_pt_pages(self.dev, pending);
        let spare = core::mem::take(&mut self.spare);
        Self::free_pt_pages(self.dev, spare);
        /* Slots that link a constant table have a null `l3_cpu`: freed once, here. */
        for c in self.const_l3.iter_mut().filter_map(Option::take) {
            shim::dma_free(self.dev, PAGE_SIZE, c.cpu.cast::<u8>(), c.dma);
        }
        for slot in self.l2.iter_mut() {
            if let Some(entry) = slot.take() {
                for (i, &tbl) in entry.l3_cpu.iter().enumerate() {
                    if !tbl.is_null() {
                        shim::dma_free(self.dev, PAGE_SIZE, tbl.cast::<u8>(), entry.l3_dma(i));
                    }
                }
                if !entry.borrowed && !entry.cpu.is_null() {
                    shim::dma_free(self.dev, PAGE_SIZE, entry.cpu.cast::<u8>(), entry.dma);
                }
            }
        }
        if !self.borrowed_l1 && !self.l1_cpu.is_null() {
            shim::dma_free(self.dev, PAGE_SIZE, self.l1_cpu.cast::<u8>(), self.l1_dma);
        }
        #[cfg(CONFIG_KUNIT = "y")]
        if !self.drop_seq.is_null() {
            let seq = UAT_DROP_ORDER_SEQ.fetch_add(1, Ordering::AcqRel) + 1;
            // SAFETY: test-only pointer to a live stack `AtomicU32` outliving `PgTable`.
            unsafe { (*self.drop_seq).store(seq, Ordering::Release) };
        }
    }
}

/* =========================================================================
 * UAT Controller (TTBAT, PPL Handoff, PublishedRoots Adoption, Coalesced TLBI)
 * ========================================================================= */

/// The reuse generation an ASID takes after `generation`: on M5 (`m5`) it wraps from 255 to 1,
/// never 0, which M5's context token reserves for none; elsewhere it wraps to 0 (stock
/// mmu.rs:4490-4499).
pub(crate) const fn next_asid_generation(generation: u8, m5: bool) -> u8 {
    match generation.checked_add(1) {
        Some(next) => next,
        None if m5 => 1,
        None => 0,
    }
}

/// The ASID a VM gets (`Uat::alloc_asid`), among the `free` ones: the one given back longest
/// ago (`returns`, by a counter; 0 for never) whose control-ring fence firmware's progress
/// `witnessed` meets; if none does, the one with the oldest fence. One a firmware-visible record
/// still `names` (a pooled graph's queue record) waits as if its fence were never met. The flag
/// says whether the fence was met. This is stock's `pick_returned` with its held contexts
/// (mmu.rs:5196-5222, `effective_fences`, mmu.rs:2347-2357), as `new_execution_context` takes
/// a G17 application context (mmu.rs:4428-4470), and as our QoS IDs are taken
/// (`SksmQos::acquire_id`).
pub(crate) fn pick_asid(
    free: u64,
    returns: &[u64; MAX_ASIDS],
    fences: &[u64; MAX_ASIDS],
    names: u64,
    witnessed: u64,
) -> Option<(usize, bool)> {
    /* (id, return) of the best met candidate; (id, fence, return) of the best waiting one. */
    let mut met: Option<(usize, u64)> = None;
    let mut waiting: Option<(usize, u64, u64)> = None;
    for (id, (&ret, &fence)) in returns.iter().zip(fences.iter()).enumerate() {
        if free & (1u64 << id) == 0 {
            continue;
        }
        let fence = if names & (1u64 << id) != 0 {
            u64::MAX
        } else {
            fence
        };
        if fence <= witnessed {
            if met.is_none_or(|(_, r)| ret < r) {
                met = Some((id, ret));
            }
        } else if waiting.is_none_or(|(_, f, r)| (fence, ret) < (f, r)) {
            waiting = Some((id, fence, ret));
        }
    }
    met.map(|(id, _)| (id, true))
        .or(waiting.map(|(id, _, _)| (id, false)))
}

/// The binding generation Classic firmware is given for incarnation `incarnation` of an ASID's
/// root: never 0 once bound, wrapping from 255 to 1 (stock `binding_wire_generation`,
/// mmu.rs:278-285).
pub(crate) const fn binding_wire_generation(incarnation: u64) -> u8 {
    if incarnation == 0 {
        0
    } else {
        (1 + (incarnation - 1) % 255) as u8
    }
}

/// The incarnation an ASID's root takes after `previous` when a VM other than its last owner takes
/// it: the next one, except on M4 (`hold_unpublished`), where one no command reached firmware with
/// (`published`) is kept, so bind churn never wraps the wire generation back to one firmware last
/// saw for another root (stock `Vm::bind`, mmu.rs:4350-4361).
pub(crate) const fn next_binding_incarnation(
    previous: u64,
    published: bool,
    hold_unpublished: bool,
) -> u64 {
    if hold_unpublished && previous != 0 && !published {
        previous
    } else {
        previous.saturating_add(1)
    }
}

struct AsidState {
    bitmap: u64,
    /// Each ASID's reuse generation, bumped whenever a VM takes it (stock `context_generations`,
    /// mmu.rs:4490-4499).
    generations: [u8; MAX_ASIDS],
    /// When each ASID was given back, by `clock` (0: never), and the control-ring fence its
    /// last user left (`pick_asid`).
    returns: [u64; MAX_ASIDS],
    fences: [u64; MAX_ASIDS],
    clock: u64,
    /// Each ASID's root incarnation (stock `binding_generations`, mmu.rs:4350-4377), and the
    /// `Vm::uid` of the VM that last took it (0: none).
    incarnations: [u64; MAX_ASIDS],
    owners: [u64; MAX_ASIDS],
}

struct UatHibSnapshot {
    ttbat: [(u64, u64); MAX_ASIDS],
    l1_links: KVec<(usize, u64)>,
    fw_l2_links: KVec<(usize, u64)>,
}

#[cfg(CONFIG_KUNIT = "y")]
static UAT_DROP_ORDER_SEQ: AtomicU32 = AtomicU32::new(0);

/// RAII guard for an optional `memremap`ped firmware L2 page table from
/// `post_wake_adopt_published_roots()`. Declared after `kernel_pt` in `Uat` so
/// Rust's deterministic drop order completes `PgTable::drop` (which reads
/// borrowed L2 entries via `L2Entry::l3_dma`) before unmapping.
struct AdoptedL2Remap {
    ptr: AtomicU64,
    is_wb: bool,
    #[cfg(CONFIG_KUNIT = "y")]
    drop_seq: AtomicU64,
}

impl AdoptedL2Remap {
    fn new(is_wb: bool) -> Self {
        Self {
            ptr: AtomicU64::new(0),
            is_wb,
            #[cfg(CONFIG_KUNIT = "y")]
            drop_seq: AtomicU64::new(0),
        }
    }

    fn replace(&self, new_ptr: *mut u8) -> *mut u8 {
        self.ptr.swap(new_ptr as usize as u64, Ordering::AcqRel) as usize as *mut u8
    }

    #[cfg(CONFIG_KUNIT = "y")]
    fn current(&self) -> *mut u8 {
        self.ptr.load(Ordering::Acquire) as usize as *mut u8
    }
}

impl Drop for AdoptedL2Remap {
    fn drop(&mut self) {
        #[cfg(CONFIG_KUNIT = "y")]
        {
            let p = *self.drop_seq.get_mut() as usize as *const AtomicU32;
            if !p.is_null() {
                let seq = UAT_DROP_ORDER_SEQ.fetch_add(1, Ordering::AcqRel) + 1;
                // SAFETY: test-only pointer to a live stack `AtomicU32` outliving `Uat`.
                unsafe { (*p).store(seq, Ordering::Release) };
            }
        }
        let remap = *self.ptr.get_mut() as usize as *mut u8;
        if !remap.is_null() {
            shim::mem_unmap(remap, self.is_wb);
        }
    }
}

/// Offset of the page at `pa` in the region `[base, base + size)`, or `None` if the region is
/// absent or does not hold the whole page.
fn region_page_offset(pa: u64, base: u64, size: u64) -> Option<usize> {
    let off = pa.checked_sub(base)?;
    let end = off.checked_add(PAGE_SIZE as u64)?;
    (base != 0 && end <= size).then_some(off as usize)
}

/// The regions that the device tree reserves for the firmware's page tables, as mapped at probe.
/// The region of the L2 table is called `l2-pagetables` or `shared-l2`, depending on the chip.
struct TableRegions {
    pagetables: Option<ReservedRegion>,
    l2_pagetables: Option<ReservedRegion>,
    shared_l2: Option<ReservedRegion>,
}

impl TableRegions {
    fn iter(&self) -> impl Iterator<Item = &ReservedRegion> {
        [&self.pagetables, &self.l2_pagetables, &self.shared_l2].into_iter().flatten()
    }

    /// Drop the CPU's cached copies, to read what the firmware wrote.
    fn invalidate(&self) {
        for r in self.iter().filter(|r| r.is_wb) {
            shim::flush_inval_range(r.cpu, r.size as usize);
        }
    }

    /// CPU address of the table at `pa`, or `None` if no region holds the whole page.
    fn table_cpu(&self, pa: u64) -> Option<*mut u64> {
        self.iter().find_map(|r| {
            region_page_offset(pa, r.phys, r.size).map(|off| r.cpu.wrapping_add(off).cast())
        })
    }
}

fn range_touches_l1(va_rel: u64, size: u64, l1_count: usize, target_l1: usize) -> bool {
    if size == 0 || target_l1 >= l1_count {
        return false;
    }
    let Some(last) = va_rel.checked_add(size - 1) else {
        return false;
    };
    let first_l1 = (va_rel >> L1_SHIFT) as usize;
    let last_l1 = (last >> L1_SHIFT) as usize;
    let mask = l1_count - 1;
    if last_l1.saturating_sub(first_l1) >= l1_count {
        return true;
    }
    for l1 in first_l1..=last_l1 {
        if (l1 & mask) == target_l1 {
            return true;
        }
    }
    false
}

#[pin_data(PinnedDrop)]
pub(crate) struct Uat {
    dev: *mut bindings::device,
    spec: &'static ChipSpec,
    /// Declared before the reserved regions and `adopted_l2_remap` so Rust's declaration-order
    /// drop completes `PgTable::drop` while every borrowed L1/L2 mapping is live.
    #[pin]
    pub(crate) kernel_pt: Mutex<KBox<PgTable>>,
    #[pin]
    pub(crate) kernel_lower_pt: Mutex<KBox<PgTable>>,
    _mem_ttbs: Option<ReservedRegion>,
    _mem_handoff: Option<ReservedRegion>,
    table_regions: TableRegions,
    /// Optional `memremap` pointer from `post_wake_adopt_published_roots()`, unmapped on drop
    /// after `kernel_pt` has finished dropping.
    adopted_l2_remap: AdoptedL2Remap,
    pub(crate) dt_uat: [u8; 4],
    ttbat_cpu: *mut TtbatEntry,
    ttbat_dma: u64,
    ttbat_from_dt: bool,
    ttbat_is_wb: bool,
    handoff_cpu: *mut UatHandoff,
    handoff_dma: u64,
    handoff_from_dt: bool,
    handoff_is_wb: bool,
    secondary_l1_cpu: *mut u64,
    pagetables_phys: u64,
    pagetables_size: u64,
    pagetables_cpu: *mut u8,
    pagetables_wb: bool,
    l2_pagetables_phys: u64,
    l2_pagetables_size: u64,
    l2_pagetables_cpu: *mut u8,
    l2_pagetables_wb: bool,
    pub(crate) zero_page_cpu: *mut u8,
    pub(crate) zero_page_dma: u64,
    pub(crate) scratch_page_cpu: *mut u8,
    pub(crate) scratch_page_dma: u64,
    /// AP-side IRQ-disabling spinlock serializing Dekker `ppl_lock`..`ppl_unlock` across CPUs
    /// and hard-IRQ `while_gpu_powered()` callers.
    #[pin]
    ppl_ap_lock: SpinLockIrq<()>,
    /// Shared empty L1 page table used as TTBR1 for Classic (`PplHandoff`) user contexts so
    /// shader writes with bit 42 set drop as normal soft faults instead of wedging firmware
    /// (linux#4180, linux#5713).
    empty_ttb1_cpu: *mut u8,
    empty_ttb1_dma: u64,
    #[pin]
    asids: SpinLockIrq<AsidState>,
    #[pin]
    hib_snap: Mutex<Option<KBox<UatHibSnapshot>>>,
    pub(crate) tlbi_count: AtomicU64,
    pub(crate) tlbi_asid_count: AtomicU64,
    pub(crate) tlbi_barrier_count: AtomicU64,
    /// One bit per ASID: a command naming its root's current incarnation went to firmware
    /// (`mark_binding_published`; stock `binding_published`).
    binding_published: AtomicU64,
    /// Number of live `Vm` instances attached to this UAT (for Stage A quiescence checks).
    live_vms: AtomicU32,
    /// Sticky latch set if any `Vm::drop` had to retain an address space after failed detach.
    address_space_leaked: AtomicBool,
    /// Set when the driver unbinds: the DT tables (TTBAT, handoff, kernel L0-L2) then belong to
    /// the next probe, so objects of this instance freed later must not write them.
    detached: AtomicBool,
}

// SAFETY: Interior pointers are synchronized by `asids`, `kernel_pt`, `kernel_lower_pt`, or PPL lock.
unsafe impl Send for Uat {}
// SAFETY: Shared access uses fine-grained leaf locks and atomics.
unsafe impl Sync for Uat {}

/// Unwind guard freeing the zeroed TTBR1 page if `Uat::new` fails before ownership transfers.
struct EmptyTtb1Guard {
    dev: *mut bindings::device,
    cpu: *mut u8,
    dma: u64,
}

impl EmptyTtb1Guard {
    fn new(dev: *mut bindings::device, cpu: *mut u8, dma: u64) -> Self {
        Self { dev, cpu, dma }
    }

    fn disarm(&mut self) {
        self.cpu = core::ptr::null_mut();
        self.dma = 0;
    }
}

impl Drop for EmptyTtb1Guard {
    fn drop(&mut self) {
        if !self.cpu.is_null() {
            shim::dma_free(self.dev, PAGE_SIZE, self.cpu, self.dma);
        }
    }
}

/// Unmap `ranges` in two steps: downgrade any GPU-cached (`PTE_ATTR_CACHED`) leaves to
/// `PTE_ATTR_UNCACHED` and invalidate the TLB before clearing them and invalidating again,
/// returning emptied page tables to free strictly after the final TLBI.
fn unmap_pt_ranges_two_step(
    ranges: &[(u64, u64)],
    mut locked: impl FnMut(&mut dyn FnMut(&mut PgTable)),
    mut tlbi: impl FnMut(),
) -> KVec<(*mut u8, u64)> {
    let mut downgraded = false;
    locked(&mut |pt| {
        for &(va, size) in ranges {
            if va != 0 && size != 0 && pt.downgrade_cached_range(va, size) != 0 {
                downgraded = true;
            }
        }
        if downgraded {
            shim::dsb_sy();
        }
    });
    if downgraded {
        tlbi();
    }
    let mut freed = KVec::new();
    locked(&mut |pt| {
        for &(va, size) in ranges {
            if va != 0 && size != 0 {
                let _ = pt.unmap_range(va, size);
            }
        }
        shim::dsb_sy();
        freed = pt.take_freed_pt();
    });
    tlbi();
    freed
}

impl Uat {
    #[inline]
    pub(crate) fn note_vm_created(&self) {
        self.live_vms.fetch_add(1, Ordering::AcqRel);
    }

    #[inline]
    pub(crate) fn note_vm_dropped(&self) {
        self.live_vms.fetch_sub(1, Ordering::AcqRel);
    }

    #[inline]
    pub(crate) fn live_vms(&self) -> u32 {
        self.live_vms.load(Ordering::Acquire)
    }

    /// Hand the shared tables over to the next probe (see `detached`). Kernel mappings and
    /// ASIDs of this instance are leaked from here on: its firmware is stopped or gone.
    pub(crate) fn detach(&self) {
        self.detached.store(true, Ordering::Release);
        /* Every shared-table writer re-checks `is_detached()` under one of these locks;
         * acquiring and releasing each in turn drains in-flight writers before returning. */
        drop(self.kernel_pt.lock());
        drop(self.kernel_lower_pt.lock());
        drop(self.ppl_ap_lock.lock());
        drop(self.asids.lock());
    }

    #[inline]
    fn is_detached(&self) -> bool {
        self.detached.load(Ordering::Acquire)
    }

    #[inline]
    pub(crate) fn note_address_space_leaked(&self) {
        self.address_space_leaked.store(true, Ordering::Release);
    }

    #[inline]
    pub(crate) fn address_space_leaked(&self) -> bool {
        self.address_space_leaked.load(Ordering::Acquire)
    }

    pub(crate) fn new(
        dev: *mut bindings::device,
        spec: &'static ChipSpec,
    ) -> Result<kernel::sync::Arc<Self>> {
        validate_dt_reserved_regions(dev, spec.uat_oas_bits)?;
        let mem_ttbs = ReservedRegion::map(dev, c"ttbs");
        let mem_handoff = ReservedRegion::map(dev, c"handoff");
        let mem_pagetables = ReservedRegion::map(dev, c"pagetables");
        let mem_l2_pagetables = ReservedRegion::map(dev, c"l2-pagetables");
        let mem_shared_l2 = ReservedRegion::map(dev, c"shared-l2");
        let dt_uat = [
            u8::from(mem_ttbs.is_some()),
            u8::from(mem_handoff.is_some()),
            u8::from(mem_pagetables.is_some()),
            u8::from(mem_shared_l2.is_some()),
        ];

        let mut bitmap = 0u64;
        for i in 0..MAX_ASIDS {
            if (i as u32) < spec.first_user_asid || (i as u32) > spec.last_user_asid {
                bitmap |= 1u64 << i;
            }
        }

        struct DmaPageGuard {
            dev: *mut bindings::device,
            cpu: *mut u8,
            dma: u64,
            owned: bool,
        }
        impl Drop for DmaPageGuard {
            fn drop(&mut self) {
                if self.owned && !self.cpu.is_null() {
                    shim::dma_free(self.dev, PAGE_SIZE, self.cpu, self.dma);
                }
            }
        }

        let (ttbat_cpu, ttbat_dma, ttbat_from_dt, ttbat_is_wb, ttbat_guard) =
            if let Some(ref r) = mem_ttbs {
                (
                    r.cpu.cast::<TtbatEntry>(),
                    r.phys,
                    true,
                    r.is_wb,
                    DmaPageGuard {
                        dev,
                        cpu: core::ptr::null_mut(),
                        dma: 0,
                        owned: false,
                    },
                )
            } else {
                let (c, d) = shim::dma_alloc(dev, PAGE_SIZE).ok_or(ENOMEM)?;
                (
                    c.cast::<TtbatEntry>(),
                    d,
                    false,
                    true,
                    DmaPageGuard {
                        dev,
                        cpu: c,
                        dma: d,
                        owned: true,
                    },
                )
            };

        let (handoff_cpu, handoff_dma, handoff_from_dt, handoff_is_wb, handoff_guard) =
            if let Some(ref r) = mem_handoff {
                (
                    r.cpu.cast::<UatHandoff>(),
                    r.phys,
                    true,
                    r.is_wb,
                    DmaPageGuard {
                        dev,
                        cpu: core::ptr::null_mut(),
                        dma: 0,
                        owned: false,
                    },
                )
            } else {
                let (c, d) = shim::dma_alloc(dev, PAGE_SIZE).ok_or(ENOMEM)?;
                (
                    c.cast::<UatHandoff>(),
                    d,
                    false,
                    true,
                    DmaPageGuard {
                        dev,
                        cpu: c,
                        dma: d,
                        owned: true,
                    },
                )
            };

        let (zero_page_cpu, zero_page_dma) = shim::dma_alloc(dev, PAGE_SIZE).ok_or(ENOMEM)?;
        let zero_guard = DmaPageGuard {
            dev,
            cpu: zero_page_cpu,
            dma: zero_page_dma,
            owned: true,
        };
        let (scratch_page_cpu, scratch_page_dma) = shim::dma_alloc(dev, PAGE_SIZE).ok_or(ENOMEM)?;
        let scratch_guard = DmaPageGuard {
            dev,
            cpu: scratch_page_cpu,
            dma: scratch_page_dma,
            owned: true,
        };
        let (empty_ttb1_cpu, empty_ttb1_dma) = if !spec.shares_kernel_ttb1() {
            let (c, d) = shim::pt_alloc(dev).ok_or(ENOMEM)?;
            shim::clean_range(c, PAGE_SIZE);
            (c, d)
        } else {
            (core::ptr::null_mut(), 0)
        };
        let mut empty_ttb1_guard = EmptyTtb1Guard::new(dev, empty_ttb1_cpu, empty_ttb1_dma);

        let mut kpt = PgTable::new_boxed_with_l1(dev, spec.uat_l1_entries())?;
        let mut klpt = PgTable::new_boxed_with_l1(dev, spec.uat_l1_entries())?;
        klpt.native_gpu = spec.has_flag(crate::chip::CHIP_F_NATIVE_GPU_PERMS);
        /* Firmware samples these kernel-lower links at startup: compact render and tables,
         * plus the canonical queue arena on M5. */
        for &l2 in spec.klpt_prealloc_l2 {
            klpt.prealloc_l2(l2)?;
        }
        let merged = spec.has_flag(crate::chip::CHIP_F_UAT_MERGED_ROOTS);
        let mut secondary_l1_cpu = core::ptr::null_mut();

        if let Some(ref pt) = mem_pagetables {
            kpt.adopt_l1(pt.cpu.cast::<u64>(), pt.phys, pt.is_wb);
            let clear_start = match spec.uat_mode {
                _ if merged => kpt.l1_count,
                UatMode::PublishedRoots => 3,
                _ => 2,
            };
            for i in clear_start..kpt.l1_count {
                // SAFETY: `i < kpt.l1_count` inside L1 page.
                unsafe { core::ptr::write_volatile(kpt.l1_cpu.add(i), 0) };
                // SAFETY: inside L1 page.
                shim::clean_range(unsafe { kpt.l1_cpu.add(i).cast::<u8>() }, 8);
            }
            if spec.secondary_root_offset != 0
                && pt.size >= spec.secondary_root_offset + (PAGE_SIZE as u64)
            {
                // SAFETY: bounds checked against `pt.size`.
                secondary_l1_cpu = unsafe {
                    pt.cpu
                        .add(spec.secondary_root_offset as usize)
                        .cast::<u64>()
                };
                for i in clear_start..kpt.l1_count {
                    // SAFETY: inside secondary L1 page.
                    unsafe { core::ptr::write_volatile(secondary_l1_cpu.add(i), 0) };
                    // SAFETY: inside secondary L1 page.
                    shim::clean_range(unsafe { secondary_l1_cpu.add(i).cast::<u8>() }, 8);
                }
            }
        }

        if spec.is_tier3() && mem_shared_l2.is_none() {
            if !dev.is_null() {
                // SAFETY: `dev` is live during probe.
                let d: &kernel::device::Device = unsafe { kernel::device::Device::from_raw(dev) };
                dev_err!(
                    d,
                    "Tier 3 UAT requires DT reserved memory-region \"shared-l2\"\n"
                );
            }
            return Err(ENODEV);
        }

        if let Some(ref sl2) = mem_shared_l2 {
            if kpt.l1_count > 2 {
                shim::zero_region(sl2.cpu, PAGE_SIZE, sl2.is_wb);
                let _ = kpt.adopt_l2(2, sl2.cpu.cast::<u64>(), sl2.phys, false)?;
            }
        } else if spec.uat_mode != UatMode::PublishedRoots && kpt.l1_count > 2 {
            kpt.prealloc_l2(2)?;
        }

        if spec.uat_mode == UatMode::PublishedRoots && handoff_from_dt && !handoff_cpu.is_null() {
            let h = handoff_cpu;
            let init_slot = spec.handoff_init_slot;
            let init_unk2 = spec.handoff_init_unk2;
            // SAFETY: `handoff_cpu` maps the DT `handoff` reserved region (>= PAGE_SIZE).
            unsafe {
                core::ptr::write_volatile(&raw mut (*h).magic_ap, PPL_MAGIC_V2.to_le());
                core::ptr::write_volatile(&raw mut (*h).cur_slot, init_slot.to_le());
                core::ptr::write_volatile(&raw mut (*h).unk2, init_unk2);
                core::ptr::write_volatile(&raw mut (*h).unk3, 0);
                shim::zero_region(
                    (&raw mut (*h).flush).cast::<u8>(),
                    core::mem::size_of::<[UatFlushInfo; MAX_ASIDS + 1]>(),
                    handoff_is_wb,
                );
                shim::clean_range(h.cast::<u8>(), core::mem::size_of::<UatHandoff>());
                shim::dsb_sy();
            }
        }

        shim::zero_region(
            ttbat_cpu.cast::<u8>(),
            MAX_ASIDS * core::mem::size_of::<TtbatEntry>(),
            !ttbat_from_dt || ttbat_is_wb,
        );
        if spec.uat_mode != UatMode::PplHandoff || !handoff_from_dt {
            // SAFETY: `ttbat_cpu` holds `MAX_ASIDS` entries.
            unsafe {
                core::ptr::write_volatile(
                    &raw mut (*ttbat_cpu).ttb0,
                    (klpt.l1_dma | PTE_VALID).to_le(),
                );
                core::ptr::write_volatile(
                    &raw mut (*ttbat_cpu).ttb1,
                    (kpt.l1_dma | PTE_VALID).to_le(),
                );
                if spec.uat_mode == UatMode::PublishedRoots {
                    let e1 = ttbat_cpu.add(1);
                    core::ptr::write_volatile(
                        &raw mut (*e1).ttb0,
                        (klpt.l1_dma | PTE_VALID | (1u64 << 48)).to_le(),
                    );
                    core::ptr::write_volatile(
                        &raw mut (*e1).ttb1,
                        (kpt.l1_dma | PTE_VALID | (1u64 << 48)).to_le(),
                    );
                }
            }
        }
        shim::clean_range(ttbat_cpu.cast::<u8>(), PAGE_SIZE);
        shim::tlbi_vmalle1os();

        let region = |r: &ReservedRegion| (r.phys, r.size, r.cpu, r.is_wb);
        let (pt_phys, pt_size, pt_cpu, pt_wb) =
            mem_pagetables.as_ref().map(region).unwrap_or_default();
        let (l2_phys, l2_size, l2_cpu, l2_wb) =
            mem_l2_pagetables.as_ref().map(region).unwrap_or_default();

        let uat = kernel::sync::Arc::pin_init(
            pin_init!(Self {
                dev,
                spec,
                kernel_pt <- new_mutex!(kpt),
                kernel_lower_pt <- new_mutex!(klpt),
                _mem_ttbs: mem_ttbs,
                _mem_handoff: mem_handoff,
                table_regions: TableRegions {
                    pagetables: mem_pagetables,
                    l2_pagetables: mem_l2_pagetables,
                    shared_l2: mem_shared_l2,
                },
                adopted_l2_remap: AdoptedL2Remap::new(pt_wb),
                dt_uat,
                ttbat_cpu,
                ttbat_dma,
                ttbat_from_dt,
                ttbat_is_wb,
                handoff_cpu,
                handoff_dma,
                handoff_from_dt,
                handoff_is_wb,
                secondary_l1_cpu,
                pagetables_phys: pt_phys,
                pagetables_size: pt_size,
                pagetables_cpu: pt_cpu,
                pagetables_wb: pt_wb,
                l2_pagetables_phys: l2_phys,
                l2_pagetables_size: l2_size,
                l2_pagetables_cpu: l2_cpu,
                l2_pagetables_wb: l2_wb,
                zero_page_cpu,
                zero_page_dma,
                scratch_page_cpu,
                scratch_page_dma,
                ppl_ap_lock <- new_spinlock_irq!(()),
                empty_ttb1_cpu,
                empty_ttb1_dma,
                asids <- new_spinlock_irq!(AsidState {
                    bitmap,
                    generations: [0; MAX_ASIDS],
                    returns: [0; MAX_ASIDS],
                    fences: [0; MAX_ASIDS],
                    clock: 0,
                    incarnations: [0; MAX_ASIDS],
                    owners: [0; MAX_ASIDS],
                }),
                hib_snap <- new_mutex!(None),
                tlbi_count: AtomicU64::new(0),
                tlbi_asid_count: AtomicU64::new(0),
                tlbi_barrier_count: AtomicU64::new(0),
                binding_published: AtomicU64::new(0),
                live_vms: AtomicU32::new(0),
                address_space_leaked: AtomicBool::new(false),
                detached: AtomicBool::new(false),
            }),
            GFP_KERNEL,
        )?;
        core::mem::forget(ttbat_guard);
        core::mem::forget(handoff_guard);
        core::mem::forget(zero_guard);
        core::mem::forget(scratch_guard);
        empty_ttb1_guard.disarm();
        Ok(uat)
    }

    pub(crate) fn map_kernel_fw_range(
        &self,
        va_rel: u64,
        phys: u64,
        size: u64,
        attrs: u64,
    ) -> Result {
        let (res, stale_remap) = {
            let mut kpt = self.kernel_pt.lock();
            if self.is_detached() {
                return Err(ENODEV);
            }
            let mut stale_remap = core::ptr::null_mut();
            if self.spec.uat_mode == UatMode::PublishedRoots
                && kpt.l1_count > 2
                && !kpt.has_l2(2)
                && range_touches_l1(va_rel, size, kpt.l1_count, 2)
            {
                let (_, remap) = self.adopt_published_l2_locked(&mut kpt)?;
                stale_remap = remap;
            }
            (kpt.map_fw_range(va_rel, phys, size, attrs), stale_remap)
        };
        if !stale_remap.is_null() {
            shim::mem_unmap(stale_remap, self.pagetables_wb);
        }
        res
    }

    pub(crate) fn map_kernel_fw_pages(&self, va_rel: u64, pages: &[u64], attrs: u64) -> Result {
        let mut kpt = self.kernel_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        kpt.map_fw_pages(va_rel, pages, attrs)
    }

    pub(crate) fn map_kernel_fw_pages_with(
        &self,
        va_rel: u64,
        pages: &[u64],
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result {
        let mut kpt = self.kernel_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        kpt.map_fw_pages_with(va_rel, pages, attr_for)
    }

    pub(crate) fn unmap_kernel_fw_range(&self, va_rel: u64, size: u64) {
        let freed = {
            let mut kpt = self.kernel_pt.lock();
            if self.is_detached() {
                return;
            }
            let _ = kpt.unmap_range(va_rel, size);
            shim::dsb_sy();
            kpt.take_freed_pt()
        };
        if !freed.is_empty() {
            if !self.secondary_l1_cpu.is_null() {
                self.sync_and_mirror();
            } else {
                self.tlbi_all();
            }
            PgTable::free_pt_pages(self.dev, freed);
        }
    }

    pub(crate) fn map_lower_fw_pages(&self, va: u64, pages: &[u64], attrs: u64) -> Result {
        let mut klpt = self.kernel_lower_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        klpt.map_fw_pages(va, pages, attrs)
    }

    pub(crate) fn map_lower_fw_pages_with(
        &self,
        va: u64,
        pages: &[u64],
        attr_for: impl FnMut(usize) -> u64,
    ) -> Result {
        let mut klpt = self.kernel_lower_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        klpt.map_fw_pages_with(va, pages, attr_for)
    }

    pub(crate) fn unmap_lower_fw_range(&self, va: u64, size: u64) {
        self.unmap_lower_fw_ranges(&[(va, size)]);
    }

    /// Unmap several lower-table ranges under the lower-table lock, downgrading any
    /// GPU-cached leaves to uncached with a TLBI before clearing them and issuing the
    /// final TLBI, freeing emptied tables only after invalidation.
    pub(crate) fn unmap_lower_fw_ranges(&self, ranges: &[(u64, u64)]) {
        if self.is_detached() {
            return;
        }
        let freed = unmap_pt_ranges_two_step(
            ranges,
            |step| {
                let mut klpt = self.kernel_lower_pt.lock();
                if !self.is_detached() {
                    step(&mut klpt);
                }
            },
            || self.tlbi_all(),
        );
        PgTable::free_pt_pages(self.dev, freed);
    }

    fn ppl_magic(&self) -> u64 {
        let prop = self
            .spec
            .classic
            .and_then(|c| c.handoff.as_ref())
            .map_or(c"apple,g16-handoff-version", |h| h.property);
        if crate::abi::read_handoff_version(self.dev, prop).is_some_and(|ver| ver >= 2) {
            return PPL_MAGIC_V3;
        }
        if self.spec.has_flag(crate::chip::CHIP_F_PPL_MAGIC_V3) {
            PPL_MAGIC_V3
        } else {
            PPL_MAGIC_V2
        }
    }

    /// Run `f` under both AP-side IRQ-disabling spinlock (`ppl_ap_lock`) and firmware Dekker
    /// mutual exclusion (`ppl_lock_locked`..`ppl_unlock_locked`). Serializes concurrent AP task
    /// callers (`alloc_asid`/`free_asid`) and hard-IRQ callers (`while_gpu_powered`).
    fn with_ppl_lock<T>(&self, f: impl FnOnce() -> T) -> Option<T> {
        let _irq = self.ppl_ap_lock.lock();
        if self.is_detached() {
            return None;
        }
        if !self.ppl_lock_locked() {
            return None;
        }
        let r = f();
        self.ppl_unlock_locked();
        Some(r)
    }

    fn ppl_lock_locked(&self) -> bool {
        if !self.handoff_from_dt || self.handoff_cpu.is_null() {
            return true;
        }
        let h = self.handoff_cpu;
        // SAFETY: `handoff_cpu` is a valid mapped handoff structure.
        unsafe {
            core::ptr::write_volatile(&raw mut (*h).lock_ap, 1);
            if self.handoff_is_wb {
                shim::clean_range((&raw const (*h).lock_ap).cast::<u8>(), 64);
            }
            shim::dsb_sy();
            for _ in 0..200_000 {
                if self.handoff_is_wb {
                    shim::flush_inval_range((&raw const (*h).lock_fw).cast::<u8>(), 64);
                }
                if core::ptr::read_volatile(&raw const (*h).lock_fw) == 0 {
                    shim::dsb_sy();
                    return true;
                }
                if u32::from_le(core::ptr::read_volatile(&raw const (*h).turn)) != 0 {
                    core::ptr::write_volatile(&raw mut (*h).lock_ap, 0);
                    if self.handoff_is_wb {
                        shim::clean_range((&raw const (*h).lock_ap).cast::<u8>(), 64);
                    }
                    shim::dsb_sy();
                    let mut spins = 0u32;
                    while u32::from_le(core::ptr::read_volatile(&raw const (*h).turn)) != 0 {
                        if self.handoff_is_wb {
                            shim::flush_inval_range((&raw const (*h).turn).cast::<u8>(), 64);
                        }
                        spins += 1;
                        if spins > 200_000 {
                            return false;
                        }
                        core::hint::spin_loop();
                    }
                    core::ptr::write_volatile(&raw mut (*h).lock_ap, 1);
                    if self.handoff_is_wb {
                        shim::clean_range((&raw const (*h).lock_ap).cast::<u8>(), 64);
                    }
                    shim::dsb_sy();
                }
                core::hint::spin_loop();
            }
            core::ptr::write_volatile(&raw mut (*h).lock_ap, 0);
            if self.handoff_is_wb {
                shim::clean_range((&raw const (*h).lock_ap).cast::<u8>(), 64);
            }
        }
        false
    }

    fn ppl_unlock_locked(&self) {
        if !self.handoff_from_dt || self.handoff_cpu.is_null() {
            return;
        }
        let h = self.handoff_cpu;
        // SAFETY: `handoff_cpu` is a valid mapped handoff structure.
        unsafe {
            shim::dsb_sy();
            core::ptr::write_volatile(&raw mut (*h).turn, 1u32.to_le());
            core::ptr::write_volatile(&raw mut (*h).lock_ap, 0);
            if self.handoff_is_wb {
                shim::clean_range((&raw const (*h).lock_ap).cast::<u8>(), 64);
            }
            shim::dsb_sy();
        }
    }

    /// Run `f` with the GPU held powered, or return `None` while the firmware has it powered
    /// down (or the handoff lock cannot be taken). A firmware that powers the GPU off while idle
    /// changes its power only under the PPL handoff lock and records the result in the handoff
    /// byte at `powered` before releasing it, so holding the lock across that byte and `f` keeps
    /// the GPU up for `f` (stock g16/boot.rs:530-547 `while_powered`). Reading a GPU register
    /// while it is down takes an SError.
    pub(crate) fn while_gpu_powered<T>(&self, powered: usize, f: impl FnOnce() -> T) -> Option<T> {
        if self.handoff_cpu.is_null() {
            return None;
        }
        self.with_ppl_lock(|| {
            let p = self.handoff_cpu.cast::<u8>();
            if self.handoff_is_wb {
                // SAFETY: the handoff mapping is at least a page long.
                shim::flush_inval_range(unsafe { p.add(powered & !63) }, 64);
            }
            // SAFETY: as above.
            let on = unsafe { core::ptr::read_volatile(p.add(powered)) } != 0;
            on.then(f)
        })
        .flatten()
    }

    /// Classic 27.2 pre-RUN PPL V3 + L1[2] + TTBAT[0] publication.
    pub(crate) fn pre_run_ppl_bootstrap(&self) {
        let kpt = self.kernel_pt.lock();
        let klpt = self.kernel_lower_pt.lock();
        if self.is_detached() {
            return;
        }
        kpt.clean_all();
        klpt.clean_all();

        if self.handoff_from_dt && !self.handoff_cpu.is_null() {
            let h = self.handoff_cpu;
            let magic = self.ppl_magic();
            let (cur_slot, unk2) = if self.spec.is_tier3() {
                (0u32, 0u8)
            } else {
                (0xffffu32, 1u8)
            };
            // SAFETY: `handoff_cpu` is valid for writes.
            unsafe {
                core::ptr::write_volatile(&raw mut (*h).magic_fw, 0);
                core::ptr::write_volatile(&raw mut (*h).magic_ap, magic.to_le());
                core::ptr::write_volatile(&raw mut (*h).lock_ap, 0);
                core::ptr::write_volatile(&raw mut (*h).lock_fw, 0);
                core::ptr::write_volatile(&raw mut (*h).turn, 0);
                core::ptr::write_volatile(&raw mut (*h).cur_slot, cur_slot.to_le());
                core::ptr::write_volatile(&raw mut (*h).unk2, unk2);
                shim::zero_region(
                    (&raw mut (*h).flush).cast::<u8>(),
                    core::mem::size_of::<[UatFlushInfo; MAX_ASIDS + 1]>(),
                    self.handoff_is_wb,
                );
                core::ptr::write_volatile(&raw mut (*h).unk3, 0);
                if self.handoff_is_wb {
                    shim::clean_range(h.cast::<u8>(), core::mem::size_of::<UatHandoff>());
                }
                shim::dsb_sy();
            }
        }

        let l2_dma = kpt.l2_dma(2);
        if kpt.l1_count > 2 && l2_dma != 0 {
            let pte = (l2_dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE;
            // SAFETY: `l1_count > 2`.
            unsafe { core::ptr::write_volatile(kpt.l1_cpu.add(2), pte) };
            shim::clean_range(kpt.l1_cpu.cast::<u8>(), PAGE_SIZE);
        }

        // SAFETY: `ttbat_cpu` is valid for slot 0.
        unsafe {
            core::ptr::write_volatile(
                &raw mut (*self.ttbat_cpu).ttb0,
                (klpt.l1_dma | PTE_VALID).to_le(),
            );
            core::ptr::write_volatile(
                &raw mut (*self.ttbat_cpu).ttb1,
                (kpt.l1_dma | PTE_VALID).to_le(),
            );
        }
        shim::clean_range(self.ttbat_cpu.cast::<u8>(), PAGE_SIZE);
        shim::tlbi_vmalle1os();
    }

    pub(crate) fn await_ppl_magic(&self) -> Result<(u64, [u64; 3])> {
        if !self.handoff_from_dt || self.handoff_cpu.is_null() {
            return Ok((0, [0; 3]));
        }
        let h = self.handoff_cpu;
        let magic = self.ppl_magic();
        let mut fw_magic = 0u64;

        for _ in 0..2000 {
            if self.handoff_is_wb {
                // SAFETY: inside handoff page.
                shim::flush_inval_range(unsafe { (&raw const (*h).magic_fw).cast::<u8>() }, 64);
            }
            // SAFETY: valid handoff struct.
            fw_magic = u64::from_le(unsafe { core::ptr::read_volatile(&raw const (*h).magic_fw) });
            if fw_magic == PPL_MAGIC_V2 || fw_magic == PPL_MAGIC_V3 {
                if fw_magic != magic {
                    // SAFETY: valid handoff struct.
                    unsafe { core::ptr::write_volatile(&raw mut (*h).magic_ap, fw_magic.to_le()) };
                    if self.handoff_is_wb {
                        // SAFETY: inside handoff page.
                        shim::clean_range(unsafe { (&raw const (*h).magic_ap).cast::<u8>() }, 64);
                    }
                    shim::dsb_sy();
                }
                let kpt = self.kernel_pt.lock();
                if kpt.l1_is_wb {
                    shim::flush_inval_range(kpt.l1_cpu.cast::<u8>(), 24);
                }
                // SAFETY: `l1_count >= 3` on 42-bit / 39-bit UAT.
                let r = unsafe {
                    [
                        core::ptr::read_volatile(kpt.l1_cpu),
                        core::ptr::read_volatile(kpt.l1_cpu.add(1)),
                        core::ptr::read_volatile(kpt.l1_cpu.add(2)),
                    ]
                };
                return Ok((fw_magic, r));
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_micros(500));
        }
        let _ = fw_magic;
        Err(ETIMEDOUT)
    }

    /// Snapshot live TTBAT entries and host kernel page-table links before hibernation freeze.
    /// The restore boot re-initializes the nomap DT reserved regions (`ttbs`, `handoff`,
    /// `pagetables`, `l2-pagetables`), so a cold in-place SKSM restart re-attaches these links
    /// under the newly booted firmware's published roots and restores live user TTBAT slots.
    pub(crate) fn snapshot_hib(&self) -> Result {
        let kpt = self.kernel_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        let mut ttbat = [(0u64, 0u64); MAX_ASIDS];
        {
            let _irq = self.ppl_ap_lock.lock();
            if self.ttbat_is_wb {
                shim::flush_inval_range(
                    self.ttbat_cpu.cast::<u8>(),
                    MAX_ASIDS * core::mem::size_of::<TtbatEntry>(),
                );
            }
            for (slot, dst) in ttbat.iter_mut().enumerate() {
                // SAFETY: `slot < MAX_ASIDS` inside `ttbat_cpu`.
                unsafe {
                    let e = self.ttbat_cpu.add(slot);
                    *dst = (
                        core::ptr::read_volatile(&raw const (*e).ttb0),
                        core::ptr::read_volatile(&raw const (*e).ttb1),
                    );
                }
            }
        }
        let mut l1_links = KVec::new();
        for i in 3..kpt.l1_count {
            // SAFETY: `i < kpt.l1_count` inside L1 page.
            let desc = unsafe { core::ptr::read_volatile(kpt.l1_cpu.add(i)) };
            if (desc & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE) {
                l1_links.push((i, desc), GFP_KERNEL)?;
            }
        }
        let mut fw_l2_links = KVec::new();
        if let Some(ref e) = kpt.l2[2] {
            for (j, &tbl) in e.l3_cpu.iter().enumerate() {
                if !tbl.is_null() {
                    // SAFETY: `j < PT_ENTRIES` inside `e.cpu`.
                    let desc = unsafe { core::ptr::read_volatile(e.cpu.add(j)) };
                    if (desc & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE) {
                        fw_l2_links.push((j, desc), GFP_KERNEL)?;
                    }
                }
            }
        }
        drop(kpt);
        let snap = KBox::new(
            UatHibSnapshot {
                ttbat,
                l1_links,
                fw_l2_links,
            },
            GFP_KERNEL,
        )?;
        *self.hib_snap.lock() = Some(snap);
        Ok(())
    }

    pub(crate) fn clear_hib_snapshot(&self) {
        let _ = self.hib_snap.lock().take();
    }

    /// Prepare DT reserved handoff, L1 upper slots, and kernel TTBAT[0..1] before restarting
    /// `PublishedRoots` SKSM ASCs on a cold hibernation restore. User TTBAT entries stay zeroed
    /// while the firmware starts and are restored once it retires its opening records.
    pub(crate) fn cold_restore_prepare(&self) -> Result {
        if self.hib_snap.lock().is_none() {
            return Err(ENODATA);
        }
        let kpt = self.kernel_pt.lock();
        let klpt = self.kernel_lower_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }

        if self.handoff_from_dt && !self.handoff_cpu.is_null() {
            let h = self.handoff_cpu;
            let init_slot = self.spec.handoff_init_slot;
            let init_unk2 = self.spec.handoff_init_unk2;
            // SAFETY: `handoff_cpu` maps the DT `handoff` reserved region (>= PAGE_SIZE).
            unsafe {
                core::ptr::write_volatile(&raw mut (*h).magic_fw, 0);
                core::ptr::write_volatile(&raw mut (*h).magic_ap, PPL_MAGIC_V2.to_le());
                core::ptr::write_volatile(&raw mut (*h).lock_ap, 0);
                core::ptr::write_volatile(&raw mut (*h).lock_fw, 0);
                core::ptr::write_volatile(&raw mut (*h).turn, 0);
                core::ptr::write_volatile(&raw mut (*h).cur_slot, init_slot.to_le());
                core::ptr::write_volatile(&raw mut (*h).unk2, init_unk2);
                core::ptr::write_volatile(&raw mut (*h).unk3, 0);
                shim::zero_region(
                    (&raw mut (*h).flush).cast::<u8>(),
                    core::mem::size_of::<[UatFlushInfo; MAX_ASIDS + 1]>(),
                    self.handoff_is_wb,
                );
                shim::clean_range(h.cast::<u8>(), core::mem::size_of::<UatHandoff>());
                shim::dsb_sy();
            }
        }

        if !self.spec.has_flag(crate::chip::CHIP_F_UAT_MERGED_ROOTS) {
            for i in 3..kpt.l1_count {
                // SAFETY: `i < kpt.l1_count` inside L1 page.
                unsafe { core::ptr::write_volatile(kpt.l1_cpu.add(i), 0) };
            }
            // SAFETY: `[3..l1_count)` lies inside the L1 page.
            shim::clean_range(
                unsafe { kpt.l1_cpu.add(3).cast::<u8>() },
                (kpt.l1_count - 3) * 8,
            );
            if !self.secondary_l1_cpu.is_null() {
                for i in 3..kpt.l1_count {
                    // SAFETY: inside secondary L1 page.
                    unsafe { core::ptr::write_volatile(self.secondary_l1_cpu.add(i), 0) };
                }
                // SAFETY: `[3..l1_count)` lies inside secondary L1 page.
                shim::clean_range(
                    unsafe { self.secondary_l1_cpu.add(3).cast::<u8>() },
                    (kpt.l1_count - 3) * 8,
                );
            }
        }

        {
            let _irq = self.ppl_ap_lock.lock();
            shim::zero_region(
                self.ttbat_cpu.cast::<u8>(),
                MAX_ASIDS * core::mem::size_of::<TtbatEntry>(),
                !self.ttbat_from_dt || self.ttbat_is_wb,
            );
            // SAFETY: `ttbat_cpu` holds `MAX_ASIDS` entries.
            unsafe {
                core::ptr::write_volatile(
                    &raw mut (*self.ttbat_cpu).ttb0,
                    (klpt.l1_dma | PTE_VALID).to_le(),
                );
                core::ptr::write_volatile(
                    &raw mut (*self.ttbat_cpu).ttb1,
                    (kpt.l1_dma | PTE_VALID).to_le(),
                );
                let e1 = self.ttbat_cpu.add(1);
                core::ptr::write_volatile(
                    &raw mut (*e1).ttb0,
                    (klpt.l1_dma | PTE_VALID | (1u64 << 48)).to_le(),
                );
                core::ptr::write_volatile(
                    &raw mut (*e1).ttb1,
                    (kpt.l1_dma | PTE_VALID | (1u64 << 48)).to_le(),
                );
            }
            shim::clean_range(self.ttbat_cpu.cast::<u8>(), PAGE_SIZE);
        }

        kpt.clean_host_tables();
        klpt.clean_all();
        shim::dsb_sy();
        shim::tlbi_vmalle1os();
        Ok(())
    }

    /// Adopt the restarted firmware's `PublishedRoots` L1[2] table and re-attach all snapshotted
    /// host L3/L1 links without migrating stale pre-hibernation L2 entries. Fails closed with
    /// `EBUSY` if the restarted firmware placed a different descriptor in any host slot, and with
    /// `EIO` if its L2 table is not in a page table region that the device tree reserves for it.
    pub(crate) fn cold_restore_reattach(&self) -> Result<([u64; 3], u64, usize)> {
        let mut kpt = self.kernel_pt.lock();
        if self.is_detached() {
            return Err(ENODEV);
        }
        if kpt.l1_count <= 2 {
            return Err(EIO);
        }
        self.table_regions.invalidate();
        if self.table_regions.pagetables.is_none() && kpt.l1_is_wb {
            shim::flush_inval_range(kpt.l1_cpu.cast::<u8>(), PAGE_SIZE);
        }

        // SAFETY: `l1_count >= 3`, checked above.
        let roots = unsafe {
            [
                core::ptr::read_volatile(kpt.l1_cpu),
                core::ptr::read_volatile(kpt.l1_cpu.add(1)),
                core::ptr::read_volatile(kpt.l1_cpu.add(2)),
            ]
        };
        if (roots[2] & (PTE_VALID | PTE_TABLE)) != (PTE_VALID | PTE_TABLE) {
            return Err(EIO);
        }

        // The address comes from the firmware: only a page inside one of the regions that the
        // device tree reserves for its page tables is used, through the mapping made at probe.
        let fw_l2_pa = roots[2] & PTE_ADDR_MASK;
        let mut fw_l2_cpu = self.table_regions.table_cpu(fw_l2_pa).ok_or(EIO)?;

        let mut stale_remap: *mut u8 = core::ptr::null_mut();
        let link_count = {
            let snap_guard = self.hib_snap.lock();
            let snap = snap_guard.as_ref().ok_or(ENODATA)?;
            for &(j, desc) in snap.fw_l2_links.iter() {
                // SAFETY: `j < PT_ENTRIES` inside the newly adopted 16 KiB L2 page.
                let cur = unsafe { core::ptr::read_volatile(fw_l2_cpu.add(j)) };
                if cur != 0 && cur != desc {
                    return Err(EBUSY);
                }
            }
            for &(i, desc) in snap.l1_links.iter() {
                // SAFETY: `i < kpt.l1_count` inside L1 page.
                let cur = unsafe { core::ptr::read_volatile(kpt.l1_cpu.add(i)) };
                if cur != 0 && cur != desc {
                    return Err(EBUSY);
                }
            }
            if kpt.adopt_l2(2, fw_l2_cpu, fw_l2_pa, false)? {
                stale_remap = self.adopted_l2_remap.replace(core::ptr::null_mut());
            } else if let Some(e) = kpt.l2[2].as_ref() {
                // The same page as before: its existing mapping stays the canonical one.
                fw_l2_cpu = e.cpu;
            }
            for &(j, desc) in snap.fw_l2_links.iter() {
                // SAFETY: `j < PT_ENTRIES` inside `fw_l2_cpu`.
                unsafe { core::ptr::write_volatile(fw_l2_cpu.add(j), desc) };
            }
            shim::clean_range(fw_l2_cpu.cast::<u8>(), PAGE_SIZE);
            for &(i, desc) in snap.l1_links.iter() {
                // SAFETY: `i < kpt.l1_count` inside L1 page.
                unsafe { core::ptr::write_volatile(kpt.l1_cpu.add(i), desc) };
            }
            shim::clean_range(kpt.l1_cpu.cast::<u8>(), PAGE_SIZE);
            snap.fw_l2_links.len() + snap.l1_links.len()
        };

        let fw_l2 = kpt.l2_dma(2);
        let freed = kpt.take_freed_pt();
        drop(kpt);
        self.sync_and_mirror();
        if !stale_remap.is_null() {
            shim::mem_unmap(stale_remap, self.pagetables_wb);
        }
        PgTable::free_pt_pages(self.dev, freed);
        Ok((roots, fw_l2, link_count))
    }

    /// Restore live user VMs' TTBAT entries once the restarted firmware has retired its opening
    /// records, consuming the hibernation snapshot.
    pub(crate) fn cold_restore_user_ttbat(&self) -> Result<usize> {
        let snap = self.hib_snap.lock().take().ok_or(ENODATA)?;
        let first = self.spec.first_user_asid as usize;
        let last = (self.spec.last_user_asid as usize).min(MAX_ASIDS - 1);
        let mut restored = 0usize;
        {
            let _irq = self.ppl_ap_lock.lock();
            if self.is_detached() {
                return Err(ENODEV);
            }
            for slot in first..=last {
                let (ttb0, ttb1) = snap.ttbat[slot];
                if ttb0 != 0 || ttb1 != 0 {
                    // SAFETY: `slot < MAX_ASIDS` inside `ttbat_cpu`.
                    unsafe {
                        let e = self.ttbat_cpu.add(slot);
                        core::ptr::write_volatile(&raw mut (*e).ttb0, ttb0);
                        core::ptr::write_volatile(&raw mut (*e).ttb1, ttb1);
                    }
                    restored += 1;
                }
            }
            shim::clean_range(self.ttbat_cpu.cast::<u8>(), PAGE_SIZE);
            shim::dsb_sy();
        }
        self.binding_published.store(0, Ordering::Release);
        shim::tlbi_vmalle1os();
        Ok(restored)
    }

    fn adopt_published_l2_locked(&self, kpt: &mut PgTable) -> Result<([u64; 3], *mut u8)> {
        if !self.pagetables_cpu.is_null() && self.pagetables_wb {
            shim::flush_inval_range(self.pagetables_cpu, self.pagetables_size as usize);
        } else if kpt.l1_is_wb {
            shim::flush_inval_range(kpt.l1_cpu.cast::<u8>(), PAGE_SIZE);
        }
        if !self.l2_pagetables_cpu.is_null() && self.l2_pagetables_wb {
            shim::flush_inval_range(self.l2_pagetables_cpu, self.l2_pagetables_size as usize);
        }

        // SAFETY: `l1_count >= 3`.
        let roots = unsafe {
            [
                core::ptr::read_volatile(kpt.l1_cpu),
                core::ptr::read_volatile(kpt.l1_cpu.add(1)),
                core::ptr::read_volatile(kpt.l1_cpu.add(2)),
            ]
        };

        let mut stale_remap: *mut u8 = core::ptr::null_mut();
        if kpt.l1_count > 2 && (roots[2] & (PTE_VALID | PTE_TABLE)) == (PTE_VALID | PTE_TABLE) {
            let fw_l2_pa = roots[2] & PTE_ADDR_MASK;
            if fw_l2_pa != 0 {
                if kpt.l2_dma(2) == fw_l2_pa {
                    kpt.pin_l2(2);
                } else {
                    let mut new_remap: *mut u8 = core::ptr::null_mut();
                    let offset = |base: u64, size: u64| {
                        (base != 0
                            && fw_l2_pa >= base
                            && fw_l2_pa + PAGE_SIZE as u64 <= base + size)
                            .then(|| (fw_l2_pa - base) as usize)
                    };
                    let fw_l2_cpu = if let Some(off) =
                        offset(self.pagetables_phys, self.pagetables_size)
                    {
                        self.pagetables_cpu.wrapping_add(off).cast::<u64>()
                    } else if let Some(off) =
                        offset(self.l2_pagetables_phys, self.l2_pagetables_size)
                    {
                        self.l2_pagetables_cpu.wrapping_add(off).cast::<u64>()
                    } else {
                        let mapped = shim::memremap(fw_l2_pa, PAGE_SIZE, self.pagetables_wb);
                        if mapped.is_null() {
                            return Err(ENOMEM);
                        }
                        new_remap = mapped;
                        mapped.cast::<u64>()
                    };
                    match kpt.adopt_l2(2, fw_l2_cpu, fw_l2_pa, true) {
                        Ok(true) => {
                            stale_remap = self.adopted_l2_remap.replace(new_remap);
                        }
                        Ok(false) => {
                            if !new_remap.is_null() {
                                shim::mem_unmap(new_remap, self.pagetables_wb);
                            }
                        }
                        Err(e) => {
                            if !new_remap.is_null() {
                                shim::mem_unmap(new_remap, self.pagetables_wb);
                            }
                            return Err(e);
                        }
                    }
                }
            }
        }
        Ok((roots, stale_remap))
    }

    /// PublishedRoots post-wake adoption of firmware's L1[2] L2 table + dual-ASC mirror.
    pub(crate) fn post_wake_adopt_published_roots(&self) -> Result<([u64; 3], u64)> {
        let (roots, fw_l2, freed, stale_remap) = {
            let mut kpt = self.kernel_pt.lock();
            if self.is_detached() {
                return Err(ENODEV);
            }
            let (roots, stale_remap) = self.adopt_published_l2_locked(&mut kpt)?;

            if !self.spec.has_flag(crate::chip::CHIP_F_UAT_MERGED_ROOTS) {
                for i in 3..kpt.l1_count {
                    // SAFETY: inside L1 page.
                    unsafe { core::ptr::write_volatile(kpt.l1_cpu.add(i), 0) };
                }
                shim::clean_range(kpt.l1_cpu.cast::<u8>(), PAGE_SIZE);
            }
            let fw_l2 = kpt.l2_dma(2);
            let freed = kpt.take_freed_pt();
            (roots, fw_l2, freed, stale_remap)
        };
        self.sync_and_mirror();
        if !stale_remap.is_null() {
            shim::mem_unmap(stale_remap, self.pagetables_wb);
        }
        PgTable::free_pt_pages(self.dev, freed);
        Ok((roots, fw_l2))
    }

    #[inline]
    pub(crate) fn ttbat_phys(&self) -> u64 {
        self.ttbat_dma
    }

    pub(crate) fn sync_and_mirror(&self) {
        /* Every write to the kernel and lower tables cleaned its own entries as it was made
         * (`PgTable` writers: `write_leaves`, `clear_range`, `reclaim_empty`, `get_l3`,
         * `prealloc_l2`, `adopt_l2`, a new table in `alloc_pt_page`), as stock cleans only the
         * slices `map_segments` wrote (pgtable.rs:1269-1271): no table page is cleaned whole here.
         * The barrier in the clean below and in the invalidation orders those cleans first. */
        let kpt = self.kernel_pt.lock();
        if self.is_detached() {
            return;
        }

        if !self.secondary_l1_cpu.is_null() && !kpt.l1_cpu.is_null() {
            for i in 2..kpt.l1_count {
                // SAFETY: both primary and secondary L1 tables have `l1_count` entries.
                unsafe {
                    let e = core::ptr::read_volatile(kpt.l1_cpu.add(i));
                    core::ptr::write_volatile(self.secondary_l1_cpu.add(i), e);
                }
            }
            shim::clean_range(self.secondary_l1_cpu.cast::<u8>(), PAGE_SIZE);
        }
        shim::clean_range(self.ttbat_cpu.cast::<u8>(), PAGE_SIZE);
        shim::tlbi_vmalle1os();
    }

    /// Take a free ASID for the page tables at `ttb0_dma` of the VM `owner` (`Vm::uid`): the one
    /// given back longest ago that firmware's control-ring progress `witnessed` is past, and that no
    /// firmware-visible record still `names` (`pick_asid`). Returns it, its new reuse generation,
    /// which an M5 context token carries and so is never 0 there: it wraps from 255 to 1, where it
    /// wraps to 0 elsewhere (stock mmu.rs:4490-4499), and the binding generation of its root
    /// (`binding_wire_generation`), a new incarnation when another VM had it last (stock
    /// `Vm::bind`, mmu.rs:4342-4377).
    pub(crate) fn alloc_asid(
        &self,
        ttb0_dma: u64,
        witnessed: u64,
        names: u64,
        owner: u64,
    ) -> Result<(u32, u8, u8)> {
        let (slot, generation) = {
            let mut g = self.asids.lock();
            if self.is_detached() {
                return Err(ENODEV);
            }
            let Some((free, _)) = pick_asid(!g.bitmap, &g.returns, &g.fences, names, witnessed)
            else {
                return Err(ENOSPC);
            };
            g.bitmap |= 1u64 << free;
            let generation = next_asid_generation(
                g.generations[free],
                self.spec.has_flag(crate::chip::CHIP_F_NONZERO_ASID_GEN),
            );
            g.generations[free] = generation;
            (free, generation)
        };

        let shares_kpt = self.spec.shares_kernel_ttb1();
        let kpt_dma = if shares_kpt {
            self.kernel_pt.lock().l1_dma
        } else {
            0
        };
        let ttb1_val = user_ttb1_entry(shares_kpt, kpt_dma, self.empty_ttb1_dma, slot);

        let use_ppl = self.spec.uat_mode == UatMode::PplHandoff && self.handoff_from_dt;
        let write_ttbat = || {
            // SAFETY: `slot < MAX_ASIDS` and `ttbat_cpu` holds `MAX_ASIDS` entries.
            unsafe {
                let e = self.ttbat_cpu.add(slot);
                core::ptr::write_volatile(
                    &raw mut (*e).ttb0,
                    (ttb0_dma | PTE_VALID | ((slot as u64) << 48)).to_le(),
                );
                core::ptr::write_volatile(&raw mut (*e).ttb1, ttb1_val.to_le());
                shim::clean_range(e.cast::<u8>(), core::mem::size_of::<TtbatEntry>());
                shim::dsb_sy();
            }
        };
        if use_ppl {
            if self.with_ppl_lock(write_ttbat).is_none() {
                self.asids.lock().bitmap &= !(1u64 << slot);
                return Err(if self.is_detached() { ENODEV } else { ETIMEDOUT });
            }
        } else {
            let _irq = self.ppl_ap_lock.lock();
            if self.is_detached() {
                drop(_irq);
                self.asids.lock().bitmap &= !(1u64 << slot);
                return Err(ENODEV);
            }
            write_ttbat();
        }
        self.tlbi_asid(slot as u32);
        let binding = {
            let mut g = self.asids.lock();
            if g.owners[slot] != owner {
                let bit = 1u64 << slot;
                let published =
                    self.binding_published.fetch_and(!bit, Ordering::Relaxed) & bit != 0;
                g.incarnations[slot] = next_binding_incarnation(
                    g.incarnations[slot],
                    published,
                    self.spec.has_flag(crate::chip::CHIP_F_INC_PER_BINDING),
                );
                g.owners[slot] = owner;
            }
            binding_wire_generation(g.incarnations[slot])
        };
        Ok((slot as u32, generation, binding))
    }

    /// A command naming `asid`'s root goes to firmware: its incarnation is published, and the
    /// next VM to take the ASID gets a new one (stock `Vm::mark_binding_published`,
    /// mmu.rs:3537-3552).
    pub(crate) fn mark_binding_published(&self, asid: u32) {
        let bit = 1u64 << (asid as usize % MAX_ASIDS);
        if self.binding_published.load(Ordering::Relaxed) & bit == 0 {
            self.binding_published.fetch_or(bit, Ordering::Relaxed);
        }
    }

    /// Detach `asid` from its page tables and make it reusable, last in line (`pick_asid`),
    /// fenced by `fence`, the control-ring progress firmware must show before it is handed out
    /// again where another is free (`Firmware::control_fence`). Returns false if the firmware
    /// handoff lock could not be taken: the TTBAT entry then still points at the page tables,
    /// which the caller must keep, and the ASID stays allocated so it is never reused.
    #[must_use]
    pub(crate) fn free_asid(&self, asid: u32, fence: u64) -> bool {
        if asid < self.spec.first_user_asid || asid > self.spec.last_user_asid {
            return true;
        }
        let slot = asid as usize;
        let use_ppl = self.spec.uat_mode == UatMode::PplHandoff && self.handoff_from_dt;
        let clear_ttbat = || {
            // SAFETY: `slot < MAX_ASIDS`.
            unsafe {
                let e = self.ttbat_cpu.add(slot);
                core::ptr::write_volatile(&raw mut (*e).ttb0, 0);
                core::ptr::write_volatile(&raw mut (*e).ttb1, 0);
                shim::clean_range(e.cast::<u8>(), core::mem::size_of::<TtbatEntry>());
                shim::dsb_sy();
            }
        };
        if use_ppl {
            if self.with_ppl_lock(clear_ttbat).is_none() && !self.is_detached() {
                /* Do not modify TTBAT or recycle this ASID without the firmware handoff lock. */
                return false;
            }
        } else {
            let _irq = self.ppl_ap_lock.lock();
            if !self.is_detached() {
                clear_ttbat();
            }
        }
        {
            let mut g = self.asids.lock();
            g.clock += 1;
            let clock = g.clock;
            if let Some(r) = g.returns.get_mut(slot) {
                *r = clock;
            }
            if let Some(f) = g.fences.get_mut(slot) {
                *f = fence;
            }
            g.bitmap &= !(1u64 << slot);
        }
        self.tlbi_asid(asid);
        true
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn asid_is_live(&self, asid: u32) -> bool {
        if asid < self.spec.first_user_asid || asid > self.spec.last_user_asid {
            return false;
        }
        let slot = asid as usize;
        let allocated = (self.asids.lock().bitmap & (1u64 << slot)) != 0;
        // SAFETY: `slot < MAX_ASIDS` and `ttbat_cpu` is live for `&self`.
        let ttb0 = unsafe { core::ptr::read_volatile(&raw const (*self.ttbat_cpu.add(slot)).ttb0) };
        allocated && ttb0 != 0
    }

    #[inline]
    pub(crate) fn tlbi_all(&self) {
        self.tlbi_count.fetch_add(1, Ordering::Relaxed);
        self.tlbi_barrier_count.fetch_add(1, Ordering::Relaxed);
        shim::tlbi_vmalle1os();
    }

    #[inline]
    pub(crate) fn tlbi_asid(&self, asid: u32) {
        self.tlbi_count.fetch_add(1, Ordering::Relaxed);
        self.tlbi_asid_count.fetch_add(1, Ordering::Relaxed);
        self.tlbi_barrier_count.fetch_add(1, Ordering::Relaxed);
        shim::tlbi_aside1os(asid);
    }

    /// Invalidate a slice of half-open `[start, end)` VA spans for `asid` under a single
    /// leading/trailing `dsb sy` barrier pair, falling back to an ASID flush if the combined
    /// page count reaches the chip's range-TLBI limit.
    pub(crate) fn tlbi_ranges(&self, asid: u32, spans: &[(u64, u64)]) {
        if spans.is_empty() {
            return;
        }
        let page_tlbi = self.spec.has_flag(crate::chip::CHIP_F_PAGE_TLBI);
        let mut total_pages = 0u64;
        let mut non_empty = 0u64;
        for &(start, end) in spans {
            if end <= start {
                continue;
            }
            non_empty += 1;
            let pages = if page_tlbi {
                /* One `tlbi vae1os` per page, the whole ASID past 2048 pages (stock mem.rs
                 * `tlbi_pages`, `PAGE_TLBI_MAX_PAGES`). */
                let first = start >> PAGE_SHIFT;
                let last = (end - 1) >> PAGE_SHIFT;
                last.saturating_sub(first).saturating_add(1)
            } else {
                (end - start) >> PAGE_SHIFT
            };
            total_pages = total_pages.saturating_add(pages);
            if (page_tlbi && total_pages > 2048) || (!page_tlbi && total_pages >= 2048) {
                self.tlbi_asid(asid);
                return;
            }
        }
        if non_empty == 0 {
            return;
        }
        self.tlbi_count.fetch_add(non_empty, Ordering::Relaxed);
        self.tlbi_barrier_count.fetch_add(1, Ordering::Relaxed);
        shim::dsb_sy();
        for &(start, end) in spans {
            if end <= start {
                continue;
            }
            let size = end - start;
            if page_tlbi {
                shim::tlbi_pages_nodsb(asid, start, size);
            } else {
                shim::tlbi_rvae1os_range_nodsb(asid, start, size);
            }
        }
        shim::dsb_sy();
    }

    pub(crate) fn tlbi_range(&self, asid: u32, va: u64, size: u64) {
        if size == 0 {
            return;
        }
        let end = va.saturating_add(size);
        if end <= va {
            return;
        }
        self.tlbi_ranges(asid, &[(va, end)]);
    }
}

/// Compute the TTBR1 entry for a user ASID `slot`: chips that share the kernel upper root
/// (`PublishedRoots` SKSM and Tier-3 M1/M2) point at `kpt_dma`; G15/G16 Classic (`PplHandoff`,
/// non-Tier-3) points at a dedicated empty L1 table so upper-half shader accesses drop as normal
/// unmapped soft faults instead of failing before level 1 (linux#5713).
pub(crate) fn user_ttb1_entry(
    shares_kernel_ttb1: bool,
    kpt_dma: u64,
    empty_ttb1_dma: u64,
    slot: usize,
) -> u64 {
    let dma = if shares_kernel_ttb1 { kpt_dma } else { empty_ttb1_dma };
    if dma == 0 {
        0
    } else {
        dma | PTE_VALID | ((slot as u64) << 48)
    }
}

#[pinned_drop]
impl PinnedDrop for Uat {
    fn drop(self: Pin<&mut Self>) {
        shim::dma_free(
            self.dev,
            PAGE_SIZE,
            self.scratch_page_cpu,
            self.scratch_page_dma,
        );
        shim::dma_free(self.dev, PAGE_SIZE, self.zero_page_cpu, self.zero_page_dma);
        if !self.empty_ttb1_cpu.is_null() {
            shim::dma_free(self.dev, PAGE_SIZE, self.empty_ttb1_cpu, self.empty_ttb1_dma);
        }
        if !self.handoff_from_dt {
            shim::dma_free(
                self.dev,
                PAGE_SIZE,
                self.handoff_cpu.cast::<u8>(),
                self.handoff_dma,
            );
        }
        if !self.ttbat_from_dt {
            shim::dma_free(
                self.dev,
                PAGE_SIZE,
                self.ttbat_cpu.cast::<u8>(),
                self.ttbat_dma,
            );
        }
    }
}

#[kernel::macros::kunit_tests(aurora_uat_fastpath)]
mod tests {
    use super::{
        encode_fw_pte, encode_user_pte, region_page_offset, unmap_pt_ranges_two_step, PgTable,
        ReservedRegion, TableRegions, CONST_ZERO, L2_SHIFT, PTE_ADDR_MASK, PTE_GPU_CACHED_RW,
        PTE_GPU_SHARED_RW, PTE_VALID, PT_ENTRIES,
    };
    use crate::chip::PAGE_SIZE;
    use core::cell::RefCell;
    use kernel::uapi;

    const PG: u64 = PAGE_SIZE as u64;
    const SLOT: u64 = 1u64 << L2_SHIFT;
    const VM_RO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ;
    const VM_WO: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
    const VM_RW: u32 = VM_RO | VM_WO;
    const VM_CA: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;

    fn free_pt(pt: &mut PgTable) {
        let freed = pt.take_freed_pt();
        PgTable::free_pt_pages(core::ptr::null_mut(), freed);
    }

    #[test]
    fn test_leaf_template_equivalence() {
        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let addrs = [
            0u64,
            0x4000,
            0x4000_0000,
            0x3ff_ffff_c000,
            0xffff_ffff_c000,
            0xdead_beef_1234,
            0xffff_0000_4000_1fff,
        ];
        for native_gpu in [false, true] {
            pt.native_gpu = native_gpu;
            for bits in 0u32..8 {
                let mut prot = 0u32;
                if (bits & 1) != 0 {
                    prot |= VM_RO;
                }
                if (bits & 2) != 0 {
                    prot |= VM_WO;
                }
                if (bits & 4) != 0 {
                    prot |= VM_CA;
                }
                let template = pt.store_pte(encode_user_pte(0, prot));
                assert_eq!(template & PTE_ADDR_MASK, 0);
                assert_ne!(template & PTE_VALID, 0);
                for &phys in &addrs {
                    let via_template = (phys & PTE_ADDR_MASK) | template;
                    let direct = pt.store_pte(encode_user_pte(phys, prot));
                    assert_eq!(via_template, direct);
                }
            }

            let va = 0x10_0000_0000u64;
            let phys = |i: u64| 0x4000_0000 + i * PG;
            assert!(pt.prepare(va, 4 * PG).is_ok());
            pt.write_user(va, 4 * PG, VM_RW | VM_CA, |i| phys(i as u64));
            for i in 0..4u64 {
                assert_eq!(
                    pt.lookup(va + i * PG),
                    pt.store_pte(encode_user_pte(phys(i), VM_RW | VM_CA))
                );
            }
            assert_eq!(pt.reprot_user(va, 4 * PG, VM_RO | VM_CA), 4);
            for i in 0..4u64 {
                assert_eq!(
                    pt.lookup(va + i * PG),
                    pt.store_pte(encode_user_pte(phys(i), VM_RO | VM_CA))
                );
            }
            assert_eq!(pt.downgrade_cached_range(va, 4 * PG), 4);
            for i in 0..4u64 {
                assert_eq!(
                    pt.lookup(va + i * PG),
                    pt.store_pte(encode_user_pte(phys(i), VM_RO))
                );
            }
            assert_eq!(pt.unmap_range(va, 4 * PG), 4);
            free_pt(&mut pt);
        }
    }

    #[test]
    fn test_l3_mapped_fastpath_write_overwrite_clear() {
        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let base = 0x10_0000_0000u64;
        let phys_a = |i: u64| 0x4000_0000 + i * PG;
        let phys_b = |i: u64| 0x8000_0000 + i * PG;

        /* Fresh L3 (prev_mapped == 0): partial write, then overlapping partial extend. */
        assert!(pt.prepare(base, SLOT).is_ok());
        assert_eq!(pt.l3_mapped_of(base), 0);
        pt.write_user(base + 3 * PG, 5 * PG, VM_RW, |i| phys_a(i as u64));
        assert_eq!(pt.l3_mapped_of(base), 5);
        assert_eq!(pt.lookup(base + 2 * PG), 0);
        assert_eq!(pt.lookup(base + 3 * PG), encode_user_pte(phys_a(0), VM_RW));
        assert_eq!(pt.lookup(base + 7 * PG), encode_user_pte(phys_a(4), VM_RW));
        assert_eq!(pt.lookup(base + 8 * PG), 0);

        /* Overlap slots 6..8 and add slots 8..12 (partial read-check-write path). */
        pt.write_user(base + 6 * PG, 6 * PG, VM_RO, |i| phys_b(i as u64));
        assert_eq!(pt.l3_mapped_of(base), 9);
        assert_eq!(pt.lookup(base + 5 * PG), encode_user_pte(phys_a(2), VM_RW));
        assert_eq!(pt.lookup(base + 6 * PG), encode_user_pte(phys_b(0), VM_RO));
        assert_eq!(pt.lookup(base + 11 * PG), encode_user_pte(phys_b(5), VM_RO));
        assert_eq!(pt.unmap_range(base, SLOT), 9);
        assert_eq!(pt.l3_mapped_of(base), 0);
        free_pt(&mut pt);

        /* Fresh L3 full write (prev_mapped == 0 -> PT_ENTRIES), then full-L3 overwrite fast path. */
        assert!(pt.prepare(base, 2 * SLOT).is_ok());
        pt.write_user(base, SLOT, VM_RW, |i| phys_a(i as u64));
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        assert_eq!(pt.lookup(base), encode_user_pte(phys_a(0), VM_RW));
        assert_eq!(
            pt.lookup(base + (PT_ENTRIES as u64 - 1) * PG),
            encode_user_pte(phys_a(PT_ENTRIES as u64 - 1), VM_RW)
        );

        /* Overwrite subrange while prev_mapped == PT_ENTRIES (write-only fast path). */
        pt.write_user(base + 100 * PG, 16 * PG, VM_RO, |i| phys_b(i as u64));
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        assert_eq!(pt.lookup(base + 99 * PG), encode_user_pte(phys_a(99), VM_RW));
        assert_eq!(pt.lookup(base + 100 * PG), encode_user_pte(phys_b(0), VM_RO));
        assert_eq!(pt.lookup(base + 115 * PG), encode_user_pte(phys_b(15), VM_RO));
        assert_eq!(pt.lookup(base + 116 * PG), encode_user_pte(phys_a(116), VM_RW));

        /* Partial clear inside full L3 (prev_mapped == PT_ENTRIES write-only zero fast path). */
        let tbl0 = pt.l3_cpu_of(base);
        assert!(!tbl0.is_null());
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base + 50 * PG, 10 * PG), 10);
        assert_eq!(pt.l3_mapped_of(base), (PT_ENTRIES - 10) as u16);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl0.wrapping_add(50) as usize);
        assert_eq!(pt.last_clean_len, 10 * 8);
        assert_eq!(pt.lookup(base + 49 * PG), encode_user_pte(phys_a(49), VM_RW));
        assert_eq!(pt.lookup(base + 50 * PG), 0);
        assert_eq!(pt.lookup(base + 59 * PG), 0);
        assert_eq!(pt.lookup(base + 60 * PG), encode_user_pte(phys_a(60), VM_RW));

        /* Refill hole back to PT_ENTRIES and map 4 pages in slot 1, then clear across boundary. */
        pt.write_user(base + 50 * PG, 10 * PG, VM_RW, |i| phys_a(50 + i as u64));
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        pt.write_user(base + SLOT, 4 * PG, VM_RW, |i| phys_b(i as u64));
        assert_eq!(pt.l3_mapped_of(base + SLOT), 4);
        assert_eq!(pt.clear_range(base + (PT_ENTRIES as u64 - 8) * PG, 12 * PG), 12);
        assert_eq!(pt.l3_mapped_of(base), (PT_ENTRIES - 8) as u16);
        assert_eq!(pt.l3_mapped_of(base + SLOT), 0);

        /* Refill slot 0 to full, clear entire L3 via full fast path, then repeat on empty L3. */
        pt.write_user(base + (PT_ENTRIES as u64 - 8) * PG, 8 * PG, VM_RW, |i| {
            phys_a(i as u64)
        });
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base, SLOT), PT_ENTRIES as u64);
        assert_eq!(pt.l3_mapped_of(base), 0);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl0 as usize);
        assert_eq!(pt.last_clean_len, PT_ENTRIES * 8);

        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base, SLOT), 0);
        assert_eq!(pt.clean_calls, 0);

        assert!(pt.reclaim_empty(base, 2 * SLOT));
        free_pt(&mut pt);
    }

    #[test]
    fn test_sparse_dirty_span_clear_reprot_downgrade() {
        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let base = 0x10_0000_0000u64;
        assert!(pt.prepare(base, SLOT).is_ok());
        let tbl = pt.l3_cpu_of(base);
        assert!(!tbl.is_null());

        /* Sparse reprot_user: only slots 10 and 25 mapped in a 32 MiB L3 table. */
        pt.write_user(base + 10 * PG, PG, VM_RW | VM_CA, |_| 0x4001_0000);
        pt.write_user(base + 25 * PG, PG, VM_RW | VM_CA, |_| 0x4002_0000);
        assert_eq!(pt.l3_mapped_of(base), 2);

        pt.reset_clean_stats();
        assert_eq!(pt.reprot_user(base, SLOT, VM_RO | VM_CA), 2);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl.wrapping_add(10) as usize);
        assert_eq!(pt.last_clean_len, (25 - 10 + 1) * 8);
        assert_eq!(pt.lookup(base + 10 * PG), encode_user_pte(0x4001_0000, VM_RO | VM_CA));
        assert_eq!(pt.lookup(base + 25 * PG), encode_user_pte(0x4002_0000, VM_RO | VM_CA));
        assert_eq!(pt.lookup(base + 11 * PG), 0);
        assert_eq!(pt.l3_mapped_of(base), 2);

        /* Subrange with no valid entries inside non-empty L3 must skip clean_leaves. */
        pt.reset_clean_stats();
        assert_eq!(pt.reprot_user(base + 30 * PG, 100 * PG, VM_RW), 0);
        assert_eq!(pt.clean_calls, 0);

        /* Sparse downgrade_cached_range: uncached at 5 & 30, cached at 12 & 19. */
        assert_eq!(pt.clear_range(base, SLOT), 2);
        pt.write_user(base + 5 * PG, PG, VM_RW, |_| 0x5000_0000);
        pt.write_user(base + 12 * PG, PG, VM_RW | VM_CA, |_| 0x5001_0000);
        pt.write_user(base + 19 * PG, PG, VM_RO | VM_CA, |_| 0x5002_0000);
        pt.write_user(base + 30 * PG, PG, VM_RO, |_| 0x5003_0000);
        assert_eq!(pt.l3_mapped_of(base), 4);

        pt.reset_clean_stats();
        assert_eq!(pt.downgrade_cached_range(base, SLOT), 2);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl.wrapping_add(12) as usize);
        assert_eq!(pt.last_clean_len, (19 - 12 + 1) * 8);
        assert_eq!(pt.lookup(base + 5 * PG), encode_user_pte(0x5000_0000, VM_RW));
        assert_eq!(pt.lookup(base + 12 * PG), encode_user_pte(0x5001_0000, VM_RW));
        assert_eq!(pt.lookup(base + 19 * PG), encode_user_pte(0x5002_0000, VM_RO));
        assert_eq!(pt.lookup(base + 30 * PG), encode_user_pte(0x5003_0000, VM_RO));

        /* Second downgrade finds 0 cached leaves and skips clean_leaves. */
        pt.reset_clean_stats();
        assert_eq!(pt.downgrade_cached_range(base, SLOT), 0);
        assert_eq!(pt.clean_calls, 0);

        /* Sparse clear_range: subrange 10..25 clears only 12 and 19, cleaning 12..=19. */
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base + 10 * PG, 15 * PG), 2);
        assert_eq!(pt.l3_mapped_of(base), 2);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl.wrapping_add(12) as usize);
        assert_eq!(pt.last_clean_len, (19 - 12 + 1) * 8);

        /* Repeating clear_range on empty subrange skips clean_leaves. */
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base + 10 * PG, 15 * PG), 0);
        assert_eq!(pt.clean_calls, 0);

        /* Full-slot clear hits remaining slots 5 and 30 and early-breaks at 30. */
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base, SLOT), 2);
        assert_eq!(pt.l3_mapped_of(base), 0);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl.wrapping_add(5) as usize);
        assert_eq!(pt.last_clean_len, (30 - 5 + 1) * 8);

        /* Empty L3 table (l3_mapped == 0) skips reads and cleans in all three ops. */
        pt.reset_clean_stats();
        assert_eq!(pt.reprot_user(base, SLOT, VM_RW), 0);
        assert_eq!(pt.downgrade_cached_range(base, SLOT), 0);
        assert_eq!(pt.clear_range(base, SLOT), 0);
        assert_eq!(pt.clean_calls, 0);

        assert!(pt.reclaim_empty(base, SLOT));
        free_pt(&mut pt);
    }

    #[test]
    fn test_const_l3_split_overwrite_and_clear() {
        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let base = 0x10_0000_0000u64;
        let zero = encode_user_pte(0x4000_0000, VM_RO);

        /* prepare_const must reject an invalid (non-PTE_VALID) leaf. */
        assert!(pt.prepare_const(base, SLOT, CONST_ZERO, 0).is_err());

        /* Link two whole 32 MiB slots to CONST_ZERO. */
        assert!(pt.prepare_const(base, 2 * SLOT, CONST_ZERO, zero).is_ok());
        pt.write_const(base, 2 * SLOT, CONST_ZERO);
        assert!(pt.l3_cpu_of(base).is_null());
        assert!(pt.l3_cpu_of(base + SLOT).is_null());
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        assert_eq!(pt.l3_mapped_of(base + SLOT), PT_ENTRIES as u16);

        /* Split slot 0 for a partial clear: l3_mapped stays PT_ENTRIES until clear_range runs. */
        assert!(pt.prepare_clear(base + 7 * PG, 3 * PG, false).is_ok());
        let tbl0 = pt.l3_cpu_of(base);
        assert!(!tbl0.is_null());
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);

        /* Partial clear on split ConstL3 takes the prev_mapped == PT_ENTRIES write-only path. */
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base + 7 * PG, 3 * PG), 3);
        assert_eq!(pt.l3_mapped_of(base), (PT_ENTRIES - 3) as u16);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl0.wrapping_add(7) as usize);
        assert_eq!(pt.last_clean_len, 3 * 8);
        assert_eq!(pt.lookup(base + 6 * PG), zero);
        assert_eq!(pt.lookup(base + 7 * PG), 0);
        assert_eq!(pt.lookup(base + 9 * PG), 0);
        assert_eq!(pt.lookup(base + 10 * PG), zero);

        /* Refill the cleared hole, then overwrite inside the full split table. */
        pt.write_user(base + 7 * PG, 3 * PG, VM_RW, |i| 0x6000_0000 + (i as u64) * PG);
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        pt.write_user(base + 100 * PG, 4 * PG, VM_RW, |i| {
            0x7000_0000 + (i as u64) * PG
        });
        assert_eq!(pt.l3_mapped_of(base), PT_ENTRIES as u16);
        assert_eq!(pt.lookup(base + 100 * PG), encode_user_pte(0x7000_0000, VM_RW));
        assert_eq!(pt.lookup(base + 103 * PG), encode_user_pte(0x7000_c000, VM_RW));
        assert_eq!(pt.lookup(base + 104 * PG), zero);

        /* Clear the entire split slot 0 and unlink the unsplit const slot 1. */
        pt.reset_clean_stats();
        assert_eq!(pt.clear_range(base, SLOT), PT_ENTRIES as u64);
        assert_eq!(pt.l3_mapped_of(base), 0);
        assert_eq!(pt.clean_calls, 1);
        assert_eq!(pt.last_clean_addr, tbl0 as usize);
        assert_eq!(pt.last_clean_len, PT_ENTRIES * 8);

        assert_eq!(pt.clear_range(base + SLOT, SLOT), PT_ENTRIES as u64);
        assert_eq!(pt.l3_mapped_of(base + SLOT), 0);
        assert_eq!(pt.l3_dma_of(base + SLOT), 0);

        assert!(pt.reclaim_empty(base, 2 * SLOT));
        free_pt(&mut pt);
    }

    #[test]
    fn test_cont_pte_bbm() {
        use super::{
            CONT_PAGES, CONT_SIZE, PTE_ADDR_MASK, PTE_ATTR_CACHED, PTE_ATTR_UNCACHED, PTE_CONT,
            UAT_STAT_CONT_BLOCKS,
        };
        const ATTR_MASK: u64 = 3 << 2;
        let base_blocks = crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS);

        let mut pt = PgTable::new_user(core::ptr::null_mut()).unwrap();
        pt.native_gpu = true;
        pt.force_cont = Some(true);

        let va = 0x10_0000_0000u64;
        let pa = 0x4000_0000u64;
        let pa2 = 0x4040_0000u64;
        let pa3 = 0x4080_0000u64;
        assert!(pt.prepare(va, 4 * CONT_SIZE).is_ok());
        pt.write_user(va, 2 * CONT_SIZE, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks + 2
        );
        /* Invalid -> PTE_CONT needs no full-ASID TLBI so pure MAPs keep deferred range TLBI. */
        assert!(!pt.take_need_full_tlbi());
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_ne!(pt.lookup(va + (CONT_PAGES as u64 - 1) * PG) & PTE_CONT, 0);

        /* Whole-group reprot keeping caching preserves PTE_CONT. */
        assert_eq!(pt.reprot_user(va, CONT_SIZE, VM_RO | VM_CA), CONT_PAGES as u64);
        assert_eq!(pt.cont_blocks, 2);
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & ATTR_MASK, PTE_ATTR_CACHED);
        assert!(pt.take_need_full_tlbi());

        /* Whole-group downgrade drops both caching and PTE_CONT in the same BBM sequence so
         * the teardown clear/overwrite that follows needs no extra full-ASID TLBI. */
        assert_eq!(pt.downgrade_cached_range(va, CONT_SIZE), CONT_PAGES as u64);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert!(pt.take_need_full_tlbi());

        /* Partial downgrade on an already-uncached PTE_CONT group is a no-op without splitting. */
        pt.write_user(va, CONT_SIZE, VM_RW, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert_eq!(pt.downgrade_cached_range(va + PG, 4 * PG), 0);
        assert_eq!(pt.cont_blocks, 2);
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert!(!pt.take_need_full_tlbi());

        /* Overwriting a live PTE_CONT group with force_cont=true stays contiguous. */
        pt.write_user(va, CONT_SIZE, VM_RW | VM_CA, |i| pa2 + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks + 2
        );
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa2);
        assert!(!pt.take_need_full_tlbi());

        /* Overwriting a live PTE_CONT group with force_cont=false (1 -> 0 toggle) clears PTE_CONT. */
        pt.force_cont = Some(false);
        pt.write_user(va, CONT_SIZE, VM_RW | VM_CA, |i| pa3 + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks + 1
        );
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa3);
        assert_ne!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);

        /* Re-enable and re-establish group 0, then verify partial reprot splits group 0 only. */
        pt.force_cont = Some(true);
        pt.write_user(va, CONT_SIZE, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert!(!pt.take_need_full_tlbi());
        assert_eq!(pt.reprot_user(va, PG, VM_RO | VM_CA), 1);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + PG) & PTE_CONT, 0);
        assert_ne!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);

        /* Whole-group clear removes group 1 without splitting. */
        assert_eq!(pt.clear_range(va + CONT_SIZE, CONT_SIZE), CONT_PAGES as u64);
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks
        );
        assert_eq!(pt.lookup(va + CONT_SIZE), 0);
        assert!(pt.take_need_full_tlbi());

        /* Re-populate group 0 & 1 to cover partial downgrade and partial clear. */
        pt.write_user(va, 2 * CONT_SIZE, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert_eq!(pt.downgrade_cached_range(va, PG), 1);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + PG) & PTE_CONT, 0);
        assert_ne!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);

        assert_eq!(pt.clear_range(va + CONT_SIZE + PG, PG), 1);
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va + CONT_SIZE + PG), 0);
        assert_eq!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va, 2 * CONT_SIZE), (2 * CONT_PAGES - 1) as u64);

        /* Misaligned VA, misaligned PA, non-contiguous PA, and FW mappings must reject PTE_CONT. */
        let va_mis = va + 2 * CONT_SIZE + PG;
        assert!(pt.prepare(va_mis, CONT_SIZE).is_ok());
        pt.write_user(va_mis, CONT_SIZE, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va_mis) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va_mis, CONT_SIZE), CONT_PAGES as u64);

        let va_pa_mis = va + 2 * CONT_SIZE;
        assert!(pt.prepare(va_pa_mis, CONT_SIZE).is_ok());
        pt.write_user(va_pa_mis, CONT_SIZE, VM_RW | VM_CA, |i| {
            pa + PG + (i as u64) * PG
        });
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va_pa_mis) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va_pa_mis, CONT_SIZE), CONT_PAGES as u64);

        let va_noncontig = va + 2 * CONT_SIZE;
        assert!(pt.prepare(va_noncontig, CONT_SIZE).is_ok());
        pt.write_user(va_noncontig, CONT_SIZE, VM_RW | VM_CA, |i| {
            if i == 5 {
                pa + 0x10_0000
            } else {
                pa + (i as u64) * PG
            }
        });
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va_noncontig) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va_noncontig, CONT_SIZE), CONT_PAGES as u64);

        let va_fw = va + 2 * CONT_SIZE;
        assert!(pt
            .map_fw_range(va_fw, pa, CONT_SIZE, super::PTE_FW_CACHED_RW)
            .is_ok());
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va_fw) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va_fw, CONT_SIZE), CONT_PAGES as u64);

        /* Dropping a table with a live PTE_CONT group returns uat_cont_blocks to baseline. */
        assert!(pt.prepare(va, CONT_SIZE).is_ok());
        pt.write_user(va, CONT_SIZE, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks + 1
        );
        free_pt(&mut pt);
        drop(pt);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks
        );
    }

    #[test]
    fn test_unmap_lower_two_step_cached_pool_split() {
        for native_gpu in [false, true] {
            let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
            pt.native_gpu = native_gpu;
            let pt = RefCell::new(pt);

            /* Model an SKSM pool split: 2 uncached table pages followed by 2 cached block pages. */
            let va_pool = 0x10_0200_0000u64;
            let va_uncached = 0x10_0208_0000u64;
            let pool_pages = [
                0x4000_0000u64,
                0x4000_4000u64,
                0x4000_8000u64,
                0x4000_c000u64,
            ];
            let uncached_pages = [0x5000_0000u64, 0x5000_4000u64];

            assert!(pt
                .borrow_mut()
                .map_fw_pages_with(va_pool, &pool_pages, |i| {
                    if i < 2 {
                        PTE_GPU_SHARED_RW
                    } else {
                        PTE_GPU_CACHED_RW
                    }
                })
                .is_ok());
            assert!(pt
                .borrow_mut()
                .map_fw_pages(va_uncached, &uncached_pages, PTE_GPU_SHARED_RW)
                .is_ok());

            let exp_init = [
                pt.borrow()
                    .store_pte(encode_fw_pte(pool_pages[0], PTE_GPU_SHARED_RW)),
                pt.borrow()
                    .store_pte(encode_fw_pte(pool_pages[1], PTE_GPU_SHARED_RW)),
                pt.borrow()
                    .store_pte(encode_fw_pte(pool_pages[2], PTE_GPU_CACHED_RW)),
                pt.borrow()
                    .store_pte(encode_fw_pte(pool_pages[3], PTE_GPU_CACHED_RW)),
            ];
            for (i, &want) in exp_init.iter().enumerate() {
                assert_eq!(pt.borrow().lookup(va_pool + (i as u64) * PG), want);
            }

            let exp_downgraded = pool_pages
                .map(|pa| pt.borrow().store_pte(encode_fw_pte(pa, PTE_GPU_SHARED_RW)));
            let exp_uncached = uncached_pages
                .map(|pa| pt.borrow().store_pte(encode_fw_pte(pa, PTE_GPU_SHARED_RW)));

            let mut tlbis = 0u32;
            let freed = unmap_pt_ranges_two_step(
                &[(va_pool, 4 * PG), (va_uncached, 2 * PG)],
                |step| step(&mut *pt.borrow_mut()),
                || {
                    tlbis += 1;
                    let tbl = pt.borrow();
                    if tlbis == 1 {
                        /* First TLBI must happen after cached tail downgrade and before clear. */
                        for (i, &want) in exp_downgraded.iter().enumerate() {
                            assert_eq!(tbl.lookup(va_pool + (i as u64) * PG), want);
                        }
                        for (i, &want) in exp_uncached.iter().enumerate() {
                            assert_eq!(tbl.lookup(va_uncached + (i as u64) * PG), want);
                        }
                    } else {
                        /* Second TLBI must happen after every leaf is cleared. */
                        for i in 0..4u64 {
                            assert_eq!(tbl.lookup(va_pool + i * PG), 0);
                        }
                        for i in 0..2u64 {
                            assert_eq!(tbl.lookup(va_uncached + i * PG), 0);
                        }
                    }
                },
            );
            assert_eq!(tlbis, 2);
            PgTable::free_pt_pages(core::ptr::null_mut(), freed);

            /* Uncached-only unmap skips the downgrade TLBI and issues one TLBI after clear. */
            assert!(pt
                .borrow_mut()
                .map_fw_pages(va_uncached, &uncached_pages, PTE_GPU_SHARED_RW)
                .is_ok());
            let mut tlbis = 0u32;
            let freed = unmap_pt_ranges_two_step(
                &[(va_uncached, 2 * PG)],
                |step| step(&mut *pt.borrow_mut()),
                || {
                    tlbis += 1;
                    let tbl = pt.borrow();
                    assert_eq!(tbl.lookup(va_uncached), 0);
                    assert_eq!(tbl.lookup(va_uncached + PG), 0);
                },
            );
            assert_eq!(tlbis, 1);
            PgTable::free_pt_pages(core::ptr::null_mut(), freed);
            free_pt(&mut *pt.borrow_mut());
        }
    }

    #[test]
    fn test_adopt_l2_same_dma_alias_no_self_free() {
        use super::{L1_SHIFT, PTE_FW_SHARED_RW};

        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let va = 2u64 << L1_SHIFT;
        let phys = 0x4000_0000u64;
        assert!(pt.map_fw_range(va, phys, PG, PTE_FW_SHARED_RW).is_ok());

        let orig_cpu = pt.l2[2].as_ref().unwrap().cpu;
        let orig_dma = pt.l2_dma(2);
        let orig_pt_pages = pt.pt_pages;
        assert!(!orig_cpu.is_null());
        assert_ne!(orig_dma, 0);
        assert!(!pt.l2[2].as_ref().unwrap().borrowed);
        assert!(!pt.l2[2].as_ref().unwrap().pinned);

        /* Pass a distinct CPU virtual pointer aliasing the same physical L2 DMA address. */
        let (alias_cpu, alias_dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("alias scratch page");
        assert_ne!(alias_cpu.cast::<u64>(), orig_cpu);

        let adopted = pt
            .adopt_l2(2, alias_cpu.cast::<u64>(), orig_dma, true)
            .unwrap();
        assert!(!adopted);
        assert!(pt.take_freed_pt().is_empty());
        assert_eq!(pt.pt_pages, orig_pt_pages);
        assert_eq!(pt.l2_dma(2), orig_dma);
        {
            let e = pt.l2[2].as_ref().unwrap();
            assert_eq!(e.cpu, orig_cpu);
            assert!(!e.borrowed);
            assert!(e.pinned);
        }
        assert_eq!(pt.lookup(va), encode_fw_pte(phys, PTE_FW_SHARED_RW));

        /* Unmapping the leaf must keep the now-pinned L2 linked. */
        assert_eq!(pt.clear_range(va, PG), 1);
        assert!(!pt.reclaim_empty(va, PG));
        assert_eq!(pt.l2_dma(2), orig_dma);
        free_pt(&mut pt);
        drop(pt);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, alias_cpu, alias_dma);
    }

    #[test]
    fn test_adopt_l2_replace_defers_free_after_l1_update() {
        use super::{L1_SHIFT, PTE_FW_SHARED_RW, PTE_TABLE};

        let mut pt = PgTable::new(core::ptr::null_mut()).unwrap();
        let va = (2u64 << L1_SHIFT) + 3 * PG;
        let phys = 0x5000_0000u64;
        assert!(pt.map_fw_range(va, phys, PG, PTE_FW_SHARED_RW).is_ok());

        let old_cpu = pt.l2[2].as_ref().unwrap().cpu;
        let old_dma = pt.l2_dma(2);
        let l3_dma = pt.l3_dma_of(va);
        let orig_pt_pages = pt.pt_pages;
        assert_ne!(l3_dma, 0);

        let (fw_cpu, fw_dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("simulated firmware L2 page");
        assert_ne!(fw_dma, old_dma);

        /* Pre-populate an unrelated firmware L2 entry to verify migration preserves it. */
        let fw_sentinel = 0x8_0000_0000u64 | PTE_VALID | PTE_TABLE;
        // SAFETY: slot 7 is within the 16 KiB simulated L2 page.
        unsafe { core::ptr::write_volatile(fw_cpu.cast::<u64>().add(7), fw_sentinel) };

        let adopted = pt
            .adopt_l2(2, fw_cpu.cast::<u64>(), fw_dma, true)
            .unwrap();
        assert!(adopted);
        assert_eq!(pt.l2_dma(2), fw_dma);
        assert_eq!(pt.pt_pages, orig_pt_pages - 1);
        {
            let e = pt.l2[2].as_ref().unwrap();
            assert_eq!(e.cpu, fw_cpu.cast::<u64>());
            assert!(e.borrowed);
            assert!(e.pinned);
        }

        /* L1[2] must now point to the adopted L2 table before the old L2 is reclaimed. */
        // SAFETY: `l1_cpu` has at least 4 entries.
        let l1_desc = unsafe { core::ptr::read_volatile(pt.l1_cpu.add(2)) };
        assert_eq!(l1_desc, (fw_dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE);

        /* Host L3 entry was migrated and existing firmware slot 7 was preserved. */
        assert_eq!(pt.l3_dma_of(va), l3_dma);
        assert_eq!(pt.lookup(va), encode_fw_pte(phys, PTE_FW_SHARED_RW));
        // SAFETY: slot 7 is within the 16 KiB simulated L2 page.
        assert_eq!(
            unsafe { core::ptr::read_volatile(fw_cpu.cast::<u64>().add(7)) },
            fw_sentinel
        );

        /* Replaced host L2 page must be deferred on `freed_pt` (never freed inline before TLBI). */
        let freed = pt.take_freed_pt();
        assert_eq!(freed.len(), 1);
        assert_eq!(freed[0], (old_cpu.cast::<u8>(), old_dma));

        /* Re-adopting the same physical `fw_dma` via another CPU alias is a safe no-op. */
        let (alias_cpu, alias_dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("second alias page");
        assert!(!pt
            .adopt_l2(2, alias_cpu.cast::<u64>(), fw_dma, true)
            .unwrap());
        assert!(pt.take_freed_pt().is_empty());
        assert_eq!(pt.l2[2].as_ref().unwrap().cpu, fw_cpu.cast::<u64>());

        /* Simulate post-TLBI free of the retired host L2, then clean up borrowed L2 after drop. */
        PgTable::free_pt_pages(core::ptr::null_mut(), freed);
        drop(pt);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, alias_cpu, alias_dma);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, fw_cpu, fw_dma);
    }

    #[test]
    fn test_region_page_offset() {
        const PAGE: u64 = PAGE_SIZE as u64;
        const BASE: u64 = 0x10_0000;
        let at = |pa: u64| region_page_offset(pa, BASE, 2 * PAGE);
        assert_eq!(at(BASE), Some(0));
        assert_eq!(at(BASE + PAGE), Some(PAGE_SIZE));
        // Below the region, only partly inside it and behind it.
        assert_eq!(at(BASE - PAGE), None);
        assert_eq!(at(BASE + PAGE + 1), None);
        assert_eq!(at(BASE + 2 * PAGE), None);
        // No region, and an address whose page wraps around.
        assert_eq!(region_page_offset(0, 0, 2 * PAGE), None);
        assert_eq!(region_page_offset(u64::MAX, 1, u64::MAX), None);
    }

    /// A page that stands in for a table in reserved memory, and the region that holds it.
    fn reserved_table() -> (*mut u8, u64, ReservedRegion) {
        let (cpu, dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("simulated firmware table");
        let map = crate::shim::memremap(dma, PAGE_SIZE, true);
        assert!(!map.is_null());
        let region = ReservedRegion {
            phys: dma,
            size: PAGE_SIZE as u64,
            cpu: map,
            is_wb: true,
        };
        (cpu, dma, region)
    }

    #[test]
    fn test_table_regions_under_each_name() {
        for name in 0..3 {
            let (cpu, dma, region) = reserved_table();
            let map = region.cpu.cast::<u64>();
            let mut region = Some(region);
            let mut only = |n: usize| if n == name { region.take() } else { None };
            let regions = TableRegions {
                pagetables: only(0),
                l2_pagetables: only(1),
                shared_l2: only(2),
            };
            regions.invalidate();
            assert_eq!(regions.table_cpu(dma), Some(map));
            assert_eq!(regions.table_cpu(dma + PAGE_SIZE as u64), None);
            drop(regions);
            crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, cpu, dma);
        }
    }

    #[test]
    fn test_cold_restore_reattach_needs_a_reserved_l2() {
        use super::{Uat, L1_SHIFT, PTE_FW_SHARED_RW, PTE_TABLE};
        use kernel::error::code::EIO;

        let spec = crate::chip::lookup_by_id(0x6050).expect("M5 Max PublishedRoots spec");
        let uat = Uat::new(core::ptr::null_mut(), spec).expect("Uat::new");
        let mut uat = kernel::sync::Arc::into_unique_or_drop(uat).expect("only reference");
        let va = 2u64 << L1_SHIFT;
        let phys = 0x6000_0000u64;
        assert!(uat
            .map_kernel_fw_range(va, phys, PG, PTE_FW_SHARED_RW)
            .is_ok());
        assert!(uat.snapshot_hib().is_ok());

        // The restarted firmware publishes an empty L2 table of its own.
        let (fw_cpu, fw_dma, region) = reserved_table();
        let host_dma = {
            let kpt = uat.kernel_pt.lock();
            // SAFETY: `l1_cpu` has at least 3 entries.
            unsafe {
                core::ptr::write_volatile(
                    kpt.l1_cpu.add(2),
                    (fw_dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE,
                );
            }
            kpt.l2_dma(2)
        };
        assert_ne!(host_dma, fw_dma);

        // In no reserved region: refused, and nothing is adopted.
        assert_eq!(uat.cold_restore_reattach().err(), Some(EIO));
        assert_eq!(uat.kernel_pt.lock().l2_dma(2), host_dma);

        // In a region that is only called `shared-l2`, as on T8142: adopted with the host's link.
        // SAFETY: only an unpinned field is replaced, and nothing is moved out of `uat`.
        unsafe { uat.as_mut().get_unchecked_mut() }.table_regions.shared_l2 = Some(region);
        let (roots, fw_l2, links) = uat.cold_restore_reattach().unwrap();
        assert_eq!(roots[2] & PTE_ADDR_MASK, fw_dma);
        assert_eq!(fw_l2, fw_dma);
        assert_eq!(links, 1);
        assert_eq!(
            uat.kernel_pt.lock().lookup(va),
            encode_fw_pte(phys, PTE_FW_SHARED_RW)
        );
        assert!(uat.adopted_l2_remap.current().is_null());

        drop(uat);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, fw_cpu, fw_dma);
    }

    #[test]
    fn test_post_wake_adopt_published_roots_same_dma_and_replace() {
        use super::{Uat, L1_SHIFT, PTE_FW_SHARED_RW, PTE_TABLE};

        let spec = crate::chip::lookup_by_id(0x6050).expect("M5 Max PublishedRoots spec");
        let uat = Uat::new(core::ptr::null_mut(), spec).expect("Uat::new");
        let va = 2u64 << L1_SHIFT;
        let phys = 0x6000_0000u64;

        /* Case A: host maps into L1[2] before firmware publishes a separate root. */
        assert!(uat
            .map_kernel_fw_range(va, phys, PG, PTE_FW_SHARED_RW)
            .is_ok());
        let (host_cpu, host_dma) = {
            let kpt = uat.kernel_pt.lock();
            (kpt.l2[2].as_ref().unwrap().cpu, kpt.l2_dma(2))
        };
        assert_ne!(host_dma, 0);

        let (roots, fw_l2) = uat.post_wake_adopt_published_roots().unwrap();
        assert_eq!(fw_l2, host_dma);
        assert_eq!(roots[2] & PTE_ADDR_MASK, host_dma);
        assert!(uat.adopted_l2_remap.current().is_null());
        {
            let kpt = uat.kernel_pt.lock();
            let e = kpt.l2[2].as_ref().unwrap();
            assert_eq!(e.cpu, host_cpu);
            assert!(!e.borrowed);
            assert!(e.pinned);
            assert_eq!(kpt.lookup(va), encode_fw_pte(phys, PTE_FW_SHARED_RW));
        }

        /* Case B: firmware overwrites L1[2] with a distinct L2 root; post-wake adopts it,
         * migrates host entries, mirrors/TLBIs, and drains the retired host L2. */
        let (fw_cpu, fw_dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("simulated firmware L2");
        assert_ne!(fw_dma, host_dma);
        {
            let kpt = uat.kernel_pt.lock();
            // SAFETY: `l1_cpu` has at least 3 entries.
            unsafe {
                core::ptr::write_volatile(
                    kpt.l1_cpu.add(2),
                    (fw_dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE,
                );
            }
        }

        let (roots2, fw_l2_2) = uat.post_wake_adopt_published_roots().unwrap();
        assert_eq!(fw_l2_2, fw_dma);
        assert_eq!(roots2[2] & PTE_ADDR_MASK, fw_dma);
        let first_remap = uat.adopted_l2_remap.current();
        assert!(!first_remap.is_null());
        {
            let mut kpt = uat.kernel_pt.lock();
            assert!(kpt.take_freed_pt().is_empty());
            assert!(kpt.l2[2].as_ref().unwrap().borrowed);
            assert!(kpt.l2[2].as_ref().unwrap().pinned);
            assert_eq!(kpt.lookup(va), encode_fw_pte(phys, PTE_FW_SHARED_RW));
        }

        /* Calling post-wake adoption again for the same fw_dma keeps the existing remap intact. */
        let (_, fw_l2_3) = uat.post_wake_adopt_published_roots().unwrap();
        assert_eq!(fw_l2_3, fw_dma);
        assert_eq!(uat.adopted_l2_remap.current(), first_remap);

        drop(uat);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, fw_cpu, fw_dma);

        /* Case C: firmware published L1[2] before an early RTKit map_kernel_fw_range;
         * map_kernel_fw_range adopts firmware's root instead of overwriting l1_cpu[2]. */
        let uat2 = Uat::new(core::ptr::null_mut(), spec).expect("Uat::new 2");
        let (fw_cpu2, fw_dma2) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("simulated firmware L2 2");
        {
            let kpt = uat2.kernel_pt.lock();
            assert!(!kpt.has_l2(2));
            // SAFETY: `l1_cpu` has at least 3 entries.
            unsafe {
                core::ptr::write_volatile(
                    kpt.l1_cpu.add(2),
                    (fw_dma2 & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE,
                );
            }
        }
        assert!(uat2
            .map_kernel_fw_range(va, 0x7000_0000, PG, PTE_FW_SHARED_RW)
            .is_ok());
        {
            let kpt = uat2.kernel_pt.lock();
            assert_eq!(kpt.l2_dma(2), fw_dma2);
            // SAFETY: `l1_cpu` has at least 3 entries.
            let l1_desc = unsafe { core::ptr::read_volatile(kpt.l1_cpu.add(2)) };
            assert_eq!(l1_desc & PTE_ADDR_MASK, fw_dma2);
            assert_eq!(kpt.lookup(va), encode_fw_pte(0x7000_0000, PTE_FW_SHARED_RW));
        }
        drop(uat2);
        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, fw_cpu2, fw_dma2);
    }

    #[test]
    fn test_uat_drop_order_pgtable_before_remaps() {
        use super::{Uat, L1_SHIFT, PTE_FW_SHARED_RW, PTE_TABLE};
        use core::sync::atomic::{AtomicU32, Ordering};

        let spec = crate::chip::lookup_by_id(0x6050).expect("M5 Max PublishedRoots spec");
        let uat = Uat::new(core::ptr::null_mut(), spec).expect("Uat::new");
        let (fw_cpu, fw_dma) = crate::shim::dma_alloc(core::ptr::null_mut(), PAGE_SIZE)
            .expect("simulated firmware L2");
        {
            let kpt = uat.kernel_pt.lock();
            // SAFETY: `l1_cpu` has at least 3 entries.
            unsafe {
                core::ptr::write_volatile(
                    kpt.l1_cpu.add(2),
                    (fw_dma & PTE_ADDR_MASK) | PTE_VALID | PTE_TABLE,
                );
            }
        }
        let (_, fw_l2) = uat.post_wake_adopt_published_roots().unwrap();
        assert_eq!(fw_l2, fw_dma);
        assert!(!uat.adopted_l2_remap.current().is_null());

        /* Populate a live L3 table under borrowed L1[2] so PgTable::drop reads entry.l3_dma(). */
        let va = 2u64 << L1_SHIFT;
        assert!(uat
            .map_kernel_fw_range(va, 0x4000_0000, PG, PTE_FW_SHARED_RW)
            .is_ok());

        let kpt_seq = AtomicU32::new(0);
        let klpt_seq = AtomicU32::new(0);
        let remap_seq = AtomicU32::new(0);
        uat.kernel_pt.lock().drop_seq = &raw const kpt_seq;
        uat.kernel_lower_pt.lock().drop_seq = &raw const klpt_seq;
        uat.adopted_l2_remap
            .drop_seq
            .store(&raw const remap_seq as usize as u64, Ordering::Release);

        drop(uat);

        let k = kpt_seq.load(Ordering::Acquire);
        let kl = klpt_seq.load(Ordering::Acquire);
        let r = remap_seq.load(Ordering::Acquire);
        assert!(k > 0);
        assert!(kl > k);
        assert!(r > kl);

        crate::shim::dma_free(core::ptr::null_mut(), PAGE_SIZE, fw_cpu, fw_dma);
    }

    #[test]
    fn test_cont_pte_default_and_batched_bbm() {
        use super::{
            CONT_PAGES, CONT_SIZE, PTE_ADDR_MASK, PTE_ATTR_CACHED, PTE_ATTR_UNCACHED, PTE_CONT,
            UAT_STAT_BBM_TLBI, UAT_STAT_CONT_BLOCKS, UAT_STAT_CONT_SPLITS, UAT_STAT_MISS_CONTIG,
            UAT_STAT_MISS_PA_ALIGN,
        };
        const ATTR_MASK: u64 = 3 << 2;
        let base_blocks = crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS);

        /* Default module parameter (`force_cont == None`) must emit 2 MiB PTE_CONT blocks
         * while keeping `< 2 MiB` writes into empty L3 tables on the non-cont fast path. */
        let mut pt = PgTable::new_user(core::ptr::null_mut()).unwrap();
        pt.native_gpu = true;
        pt.live_asid = 1;

        let va_small = 0x20_0000_0000u64;
        assert!(pt.prepare(va_small, 4 * PG).is_ok());
        pt.write_user(va_small, 4 * PG, VM_RW | VM_CA, |i| {
            0x6000_0000 + (i as u64) * PG
        });
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.l3_mapped_of(va_small), 4);
        assert_eq!(pt.lookup(va_small) & PTE_CONT, 0);
        assert_eq!(pt.unmap_range(va_small, 4 * PG), 4);

        /* Map 20 contiguous 2 MiB groups (40 MiB, spanning two L3 tables) with default config. */
        let groups = 20u32;
        let groups_u64 = u64::from(groups);
        let span = groups_u64 * CONT_SIZE;
        let va = 0x10_0000_0000u64;
        let pa = 0x4000_0000u64;
        let pa2 = 0x8000_0000u64;
        assert!(pt.prepare(va, span).is_ok());
        let tlbi_map = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        pt.write_user(va, span, VM_RW | VM_CA, |i| pa + (i as u64) * PG);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi_map);
        assert_eq!(pt.cont_blocks, groups);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks + i64::from(groups)
        );
        assert!(!pt.take_need_full_tlbi());

        /* Batched multi-L3 reprot_user (keeping caching) across all 20 groups must issue 1 BBM
         * TLBI, preserve PTE_CONT, and avoid a second full-ASID TLBI when live_asid != 0. */
        let tlbi0 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        assert_eq!(
            pt.reprot_user(va, span, VM_RO | VM_CA),
            groups_u64 * CONT_PAGES as u64
        );
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi0 + 1);
        assert_eq!(pt.cont_blocks, groups);
        assert!(!pt.take_need_full_tlbi());
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_ne!(pt.lookup(va + (groups_u64 - 1) * CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(
            pt.lookup(va + (groups_u64 - 1) * CONT_SIZE) & ATTR_MASK,
            PTE_ATTR_CACHED
        );

        /* Batched overwrite of 4 live PTE_CONT groups in one L3 issues 1 BBM TLBI, not 4. */
        let tlbi1 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        pt.write_user(va, 4 * CONT_SIZE, VM_RW | VM_CA, |i| pa2 + (i as u64) * PG);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi1 + 1);
        assert_eq!(pt.cont_blocks, groups);
        assert_eq!(pt.l3_mapped_of(va), PT_ENTRIES as u16);
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa2);
        assert_eq!(pt.lookup(va + 3 * CONT_SIZE) & PTE_ADDR_MASK, pa2 + 3 * CONT_SIZE);
        assert!(!pt.take_need_full_tlbi());

        /* Mixed range: leading partial (group 0) + 2 whole groups (1, 2) + trailing partial
         * (group 3) splits only groups 0 and 3 and batches groups 1 and 2 behind 1 BBM TLBI,
         * dropping PTE_CONT on all 4 downgraded groups. */
        let splits0 = crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS);
        let tlbi2 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        let mixed_va = va + (CONT_PAGES as u64 - 2) * PG;
        let mixed_pages = 2 + 2 * CONT_PAGES as u64 + 3;
        assert_eq!(pt.downgrade_cached_range(mixed_va, mixed_pages * PG), mixed_pages);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS), splits0 + 2);
        /* 2 splits (groups 0 and 3) + 1 batched BBM TLBI (groups 1 and 2) = 3 total. */
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi2 + 3);
        assert_eq!(pt.cont_blocks, groups - 4);
        assert!(!pt.take_need_full_tlbi());
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & ATTR_MASK, PTE_ATTR_CACHED);
        assert_eq!(pt.lookup(mixed_va) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert_eq!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + CONT_SIZE) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert_eq!(pt.lookup(va + 2 * CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + 2 * CONT_SIZE) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert_eq!(pt.lookup(va + 3 * CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + 3 * CONT_SIZE + 2 * PG) & ATTR_MASK, PTE_ATTR_UNCACHED);
        assert_eq!(pt.lookup(va + 3 * CONT_SIZE + 3 * PG) & ATTR_MASK, PTE_ATTR_CACHED);

        /* Overwriting existing non-PTE_CONT valid PTEs with PA-misaligned (!is_cont) pages or
         * repeated single-page scratch mappings must issue 0 BBM TLBIs, and repeated single-page
         * mappings must not inflate PA-align / contiguity miss counters. */
        let tlbi_noncont = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        let pa_miss0 = crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN);
        let contig_miss0 = crate::shim::uat_stat_get(UAT_STAT_MISS_CONTIG);
        pt.write_user(va + CONT_SIZE, CONT_SIZE, VM_RW, |i| {
            pa + PG + (i as u64) * PG
        });
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi_noncont);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN), pa_miss0 + 1);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_CONTIG), contig_miss0);

        pt.write_user(va + 2 * CONT_SIZE, CONT_SIZE, VM_RW, |_| pa + PG);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi_noncont);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN), pa_miss0 + 1);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_CONTIG), contig_miss0);

        /* Promoting existing valid 16 KiB PTEs to 2 MiB PTE_CONT must still issue 1 BBM TLBI. */
        pt.write_user(va + CONT_SIZE, CONT_SIZE, VM_RW | VM_CA, |i| {
            pa + (i as u64) * PG
        });
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi_noncont + 1);
        assert_ne!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.cont_blocks, groups - 3);

        /* Batched multi-L3 downgrade_cached_range across the remaining 16 cached PTE_CONT groups
         * issues 1 BBM TLBI, drops PTE_CONT, and leaves clear_range without a full-ASID TLBI. */
        let tlbi3 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        assert_eq!(
            pt.downgrade_cached_range(va + 4 * CONT_SIZE, (groups_u64 - 4) * CONT_SIZE),
            (groups_u64 - 4) * CONT_PAGES as u64
        );
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi3 + 1);
        assert_eq!(pt.cont_blocks, 1);
        assert!(!pt.take_need_full_tlbi());
        assert_eq!(pt.lookup(va + 4 * CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(
            pt.lookup(va + (groups_u64 - 1) * CONT_SIZE) & ATTR_MASK,
            PTE_ATTR_UNCACHED
        );
        assert_eq!(
            pt.clear_range(va + 4 * CONT_SIZE, (groups_u64 - 4) * CONT_SIZE),
            (groups_u64 - 4) * CONT_PAGES as u64
        );
        assert!(!pt.take_need_full_tlbi());

        /* Batched overwrite of live PTE_CONT groups with force_cont=false clears PTE_CONT
         * in 1 TLBI. */
        pt.write_user(va + 4 * CONT_SIZE, 2 * CONT_SIZE, VM_RW | VM_CA, |i| {
            pa + (i as u64) * PG
        });
        assert_eq!(pt.cont_blocks, 3);
        pt.force_cont = Some(false);
        let tlbi4 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        pt.write_user(va + 4 * CONT_SIZE, 2 * CONT_SIZE, VM_RW, |i| {
            pa2 + (i as u64) * PG
        });
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi4 + 1);
        assert_eq!(pt.cont_blocks, 1);
        assert_eq!(pt.lookup(va + 4 * CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + 5 * CONT_SIZE) & PTE_CONT, 0);

        /* Whole-group clear on remaining live PTE_CONT group must still set need_full_tlbi. */
        assert_eq!(pt.clear_range(va + CONT_SIZE, CONT_SIZE), CONT_PAGES as u64);
        assert!(pt.take_need_full_tlbi());
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.unmap_range(va, span), 5 * CONT_PAGES as u64);
        assert_eq!(
            crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS),
            base_blocks
        );
        free_pt(&mut pt);
    }

    #[test]
    fn test_cont_pte_allow_cont_policy() {
        use super::{
            CONT_PAGES, CONT_SIZE, PTE_ADDR_MASK, PTE_CONT, UAT_STAT_BBM_TLBI,
            UAT_STAT_CONT_BLOCKS, UAT_STAT_CONT_SPLITS, UAT_STAT_MISS_ALIGN, UAT_STAT_MISS_CONTIG,
            UAT_STAT_MISS_PA_ALIGN,
        };
        let base_blocks = crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS);
        let mut pt = PgTable::new_user(core::ptr::null_mut()).unwrap();
        pt.native_gpu = true;
        pt.live_asid = 3;

        let va = 0x24_0000_0000u64;
        let pa = 0x8_0000_0000u64;
        let pa2 = 0x9_0000_0000u64;
        let scratch = 0xa_0000_4000u64;
        pt.prepare(va, 2 * CONT_SIZE).unwrap();

        /* 1. Sparse / VM_BIND path (`allow_cont = false`) never forms PTE_CONT even on
         *    2 MiB-aligned contiguous physical memory, and never increments miss counters. */
        let miss_pa0 = crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN);
        let miss_cg0 = crate::shim::uat_stat_get(UAT_STAT_MISS_CONTIG);
        let miss_al0 = crate::shim::uat_stat_get(UAT_STAT_MISS_ALIGN);
        let tlbi0 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        let splits0 = crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS);
        pt.write_user_with_cont(va, 2 * CONT_SIZE, VM_RW | VM_CA, false, |i| {
            pa + (i as u64) * PG
        });
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS), base_blocks);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN), miss_pa0);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_CONTIG), miss_cg0);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_ALIGN), miss_al0);

        /* Partial 64 KiB (4-page) tile rebind inside that 2 MiB sparse mapping touches zero
         * neighbour entries and issues zero BBM splits / TLBIs. */
        assert_eq!(pt.clear_range(va + 4 * PG, 4 * PG), 4);
        pt.write_user_with_cont(va + 4 * PG, 4 * PG, VM_RW | VM_CA, false, |i| {
            pa2 + (i as u64) * PG
        });
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS), splits0);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa);
        assert_eq!(pt.lookup(va + 3 * PG) & PTE_ADDR_MASK, pa + 3 * PG);
        assert_eq!(pt.lookup(va + 4 * PG) & PTE_ADDR_MASK, pa2);
        assert_eq!(pt.lookup(va + 8 * PG) & PTE_ADDR_MASK, pa + 8 * PG);
        assert_eq!(pt.clear_range(va, 2 * CONT_SIZE), 2 * CONT_PAGES as u64);

        /* 2. Whole-BO BIND_ON_CREATE (`allow_cont = true`) forms 2 MiB PTE_CONT groups, and an
         *    `allow_cont = false` overwrite (e.g. evict_user_mappings_to_scratch on an uncached
         *    mapping) still runs batched BBM before replacing them with 16 KiB scratch leaves. */
        pt.write_user_with_cont(va, 2 * CONT_SIZE, VM_RW, true, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 2);
        assert_ne!(pt.lookup(va) & PTE_CONT, 0);
        assert_ne!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);

        let tlbi1 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        let miss_pa1 = crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN);
        pt.write_user_with_cont(va, 2 * CONT_SIZE, VM_RW, false, |_| scratch);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi1 + 1);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_MISS_PA_ALIGN), miss_pa1);
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, scratch);
        assert_eq!(pt.lookup(va + CONT_SIZE) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va + CONT_SIZE) & PTE_ADDR_MASK, scratch);

        /* 3. Partial `allow_cont = false` overwrite of a live PTE_CONT group still splits via BBM
         *    and leaves neighbours valid on 16 KiB entries. */
        assert_eq!(pt.clear_range(va, 2 * CONT_SIZE), 2 * CONT_PAGES as u64);
        pt.write_user_with_cont(va, CONT_SIZE, VM_RW, true, |i| pa + (i as u64) * PG);
        assert_eq!(pt.cont_blocks, 1);
        let tlbi2 = crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI);
        let splits2 = crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS);
        pt.write_user_with_cont(va + 4 * PG, 4 * PG, VM_RW, false, |i| {
            pa2 + (i as u64) * PG
        });
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_CONT_SPLITS), splits2 + 1);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_BBM_TLBI), tlbi2 + 1);
        assert_eq!(pt.cont_blocks, 0);
        assert_eq!(pt.lookup(va) & PTE_CONT, 0);
        assert_eq!(pt.lookup(va) & PTE_ADDR_MASK, pa);
        assert_eq!(pt.lookup(va + 4 * PG) & PTE_ADDR_MASK, pa2);
        assert_eq!(pt.lookup(va + 8 * PG) & PTE_ADDR_MASK, pa + 8 * PG);

        assert_eq!(pt.unmap_range(va, 2 * CONT_SIZE), CONT_PAGES as u64);
        assert_eq!(crate::shim::uat_stat_get(UAT_STAT_CONT_BLOCKS), base_blocks);
        free_pt(&mut pt);
    }
}
