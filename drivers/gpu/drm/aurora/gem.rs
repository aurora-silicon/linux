// SPDX-License-Identifier: GPL-2.0-only

//! Aurora GEM shmem buffer objects, accurate memory accounting (fixing
//! internal-BO underflow), userptr pinning, and RO mmap ACL enforcement.

#![allow(dead_code)]

use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use kernel::bindings;
use kernel::drm::gem::{self, shmem, BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::uapi;

use crate::chip::PAGE_SIZE;
use crate::driver::{AuroraDrmDevice, AuroraDrmDriver};
use crate::shim::{self, UserptrPin};

pub(crate) struct MemReservation {
    bytes: i64,
    counter: *const core::sync::atomic::AtomicI64,
}

// SAFETY: `counter` points to the DRM device's `AtomicI64`, which outlives all GEM BOs.
unsafe impl Send for MemReservation {}
// SAFETY: Atomic updates only.
unsafe impl Sync for MemReservation {}

impl MemReservation {
    fn none() -> Self {
        Self {
            bytes: 0,
            counter: core::ptr::null(),
        }
    }

    pub(crate) fn try_reserve(
        counter: &core::sync::atomic::AtomicI64,
        bytes: u64,
        limit: u64,
    ) -> Result<Self> {
        let add = i64::try_from(bytes).map_err(|_| ENOMEM)?;
        let mut cur = counter.load(Ordering::Relaxed);
        loop {
            let base = cur.max(0) as u64;
            if base.saturating_add(bytes) > limit {
                return Err(ENOMEM);
            }
            let next = cur.checked_add(add).ok_or(ENOMEM)?;
            match counter.compare_exchange_weak(cur, next, Ordering::AcqRel, Ordering::Relaxed) {
                Ok(_) => {
                    return Ok(Self {
                        bytes: add,
                        counter: counter as *const _,
                    });
                }
                Err(actual) => cur = actual,
            }
        }
    }
}

impl Drop for MemReservation {
    fn drop(&mut self) {
        if self.bytes != 0 && !self.counter.is_null() {
            // SAFETY: counter lives on `AuroraRegData` for the lifetime of the DRM device.
            unsafe {
                (*self.counter).fetch_sub(self.bytes, Ordering::Relaxed);
            }
        }
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct AuroraGemData {
    pub(crate) flags: u32,
    pub(crate) owner_vm_id: u32,
    pub(crate) readonly_mmap: bool,
    pub(crate) residency: AtomicU32,
    pub(crate) purged: AtomicBool,
    pub(crate) userptr: Option<UserptrPin>,
    pub(crate) size_bytes: usize,
    _reservation: MemReservation,
}

// SAFETY: Interior state is immutable, atomic, or owned RAII (`MemReservation`/`UserptrPin`).
unsafe impl Send for AuroraGemData {}
// SAFETY: Interior state is immutable or atomic.
unsafe impl Sync for AuroraGemData {}

pub(crate) struct AuroraGemArgs {
    pub(crate) flags: u32,
    pub(crate) owner_vm_id: u32,
    pub(crate) readonly_mmap: bool,
    pub(crate) userptr: Option<UserptrPin>,
    pub(crate) reservation: MemReservation,
}

#[vtable]
impl gem::DriverObject for AuroraGemData {
    type Driver = AuroraDrmDriver;
    type Args = AuroraGemArgs;

    fn new(_dev: &AuroraDrmDevice, size: usize, args: AuroraGemArgs) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            flags: args.flags,
            owner_vm_id: args.owner_vm_id,
            readonly_mmap: args.readonly_mmap,
            residency: AtomicU32::new(
                uapi::drm_aurora_gem_control_op_DRM_AURORA_GEM_CTRL_RESIDENCY_NORMAL
            ),
            purged: AtomicBool::new(false),
            userptr: args.userptr,
            size_bytes: size,
            _reservation: args.reservation,
        })
    }

    fn core_object_args(_dev: &AuroraDrmDevice, _size: usize) -> Result<Self::Args> {
        Ok(AuroraGemArgs {
            flags: 0,
            owner_vm_id: 0,
            readonly_mmap: false,
            userptr: None,
            reservation: MemReservation::none(),
        })
    }

    fn close(_obj: &<Self::Driver as kernel::drm::Driver>::Object, _file: &gem::DriverFile<Self>) {
        /* VM mappings hold an `ARef<AuroraBo>` and remain valid until explicit
         * `VM_BIND(UNMAP)` or `VM_DESTROY`, so closing a GEM handle never rips
         * live PTEs out from under in-flight GPU work. */
    }
}

#[pinned_drop]
impl PinnedDrop for AuroraGemData {
    fn drop(self: Pin<&mut Self>) {}
}

pub(crate) type AuroraBo = shmem::Object<AuroraGemData>;

pub(crate) fn align_bo_size(size: usize) -> Result<usize> {
    if size == 0 {
        return Err(EINVAL);
    }
    let aligned = size.checked_add(PAGE_SIZE - 1).ok_or(EINVAL)? & !(PAGE_SIZE - 1);
    if aligned == 0 {
        return Err(EINVAL);
    }
    Ok(aligned)
}

pub(crate) fn create_user_bo(
    ddev: &AuroraDrmDevice,
    size: usize,
    flags: u32,
    owner_vm_id: u32,
    dev_mem_counter: &core::sync::atomic::AtomicI64,
    memory_limit: u64,
) -> Result<ARef<AuroraBo>> {
    let aligned = align_bo_size(size)?;
    let reservation = MemReservation::try_reserve(dev_mem_counter, aligned as u64, memory_limit)?;
    let map_wc = (flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) == 0;
    AuroraBo::new(
        ddev,
        aligned,
        shmem::ObjectConfig {
            map_wc,
            ..Default::default()
        },
        AuroraGemArgs {
            flags,
            owner_vm_id,
            readonly_mmap: false,
            userptr: None,
            reservation,
        },
    )
}

pub(crate) fn create_internal_bo(
    ddev: &AuroraDrmDevice,
    size: usize,
    readonly_mmap: bool,
) -> Result<ARef<AuroraBo>> {
    let aligned = align_bo_size(size)?;
    let bo = AuroraBo::new(
        ddev,
        aligned,
        shmem::ObjectConfig {
            map_wc: false,
            ..Default::default()
        },
        AuroraGemArgs {
            flags: 0,
            owner_vm_id: 0,
            readonly_mmap,
            userptr: None,
            reservation: MemReservation::none(),
        },
    )?;
    if readonly_mmap {
        shim::gem_set_ro_mmap(bo.as_raw());
    }
    Ok(bo)
}

pub(crate) fn create_userptr_bo(
    ddev: &AuroraDrmDevice,
    raw_dev: *mut bindings::device,
    userptr: u64,
    size: u64,
    flags: u32,
    owner_vm_id: u32,
    dev_mem_counter: &core::sync::atomic::AtomicI64,
    memory_limit: u64,
) -> Result<ARef<AuroraBo>> {
    let mask = (PAGE_SIZE as u64) - 1;
    if size == 0 || (userptr & mask) != 0 || (size & mask) != 0 {
        return Err(EINVAL);
    }
    let reservation = MemReservation::try_reserve(dev_mem_counter, size, memory_limit)?;
    let readonly = (flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0;
    let pin = UserptrPin::pin(raw_dev, userptr, size, readonly)?;
    AuroraBo::new(
        ddev,
        size as usize,
        shmem::ObjectConfig {
            map_wc: false,
            ..Default::default()
        },
        AuroraGemArgs {
            flags,
            owner_vm_id,
            readonly_mmap: readonly,
            userptr: Some(pin),
            reservation,
        },
    )
}

/// Extract the DMA physical address list (16 KiB UAT pages) for a GEM BO. One entry per page
/// of the range, so binding a large BO needs hundreds of KiB: kvmalloc-backed, so it never
/// needs a high-order contiguous allocation.
pub(crate) fn bo_dma_pages(
    bo: &AuroraBo,
    bound_dev: &kernel::device::Device<kernel::device::Bound>,
    bo_offset: u64,
    size: u64,
    single_page: bool,
) -> Result<KVVec<u64>> {
    let mask = (PAGE_SIZE as u64) - 1;
    if size == 0 || (bo_offset & mask) != 0 || (size & mask) != 0 {
        return Err(EINVAL);
    }
    let start_page = usize::try_from(bo_offset >> 14).map_err(|_| EINVAL)?;
    let n_pages = if single_page {
        1
    } else {
        usize::try_from(size >> 14).map_err(|_| EINVAL)?
    };
    let total_bo_pages = bo.size() >> 14;
    if start_page
        .checked_add(n_pages)
        .is_none_or(|e| e > total_bo_pages)
    {
        return Err(EINVAL);
    }

    if let Some(ref up) = bo.userptr {
        let mut all = KVVec::with_capacity(total_bo_pages, GFP_KERNEL)?;
        all.resize(total_bo_pages, 0u64, GFP_KERNEL)?;
        let got = shim::sgt_iter_pages(up.sgt, &mut all)?;
        if start_page + n_pages > got {
            return Err(EINVAL);
        }
        if start_page == 0 && n_pages == total_bo_pages {
            return Ok(all);
        }
        let mut out = KVVec::with_capacity(n_pages, GFP_KERNEL)?;
        for &p in &all[start_page..start_page + n_pages] {
            out.push(p, GFP_KERNEL)?;
        }
        return Ok(out);
    }

    let sgt = bo.sg_table(bound_dev)?;
    let mut out = KVVec::with_capacity(n_pages, GFP_KERNEL)?;
    let end_page = start_page + n_pages;
    let mut page_idx = 0usize;
    for entry in sgt.iter() {
        let addr = entry.dma_address() as u64;
        let len = entry.dma_len() as u64;
        let mut off = 0u64;
        while off < len {
            if page_idx >= end_page {
                break;
            }
            if page_idx >= start_page {
                out.push(addr + off, GFP_KERNEL)?;
            }
            page_idx += 1;
            off += PAGE_SIZE as u64;
        }
        if page_idx >= end_page {
            break;
        }
    }
    if out.len() != n_pages {
        return Err(EINVAL);
    }
    Ok(out)
}
