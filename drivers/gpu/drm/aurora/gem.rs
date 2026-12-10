// SPDX-License-Identifier: GPL-2.0-only

//! Aurora GEM shmem buffer objects, accurate memory accounting (fixing
//! internal-BO underflow), userptr pinning, and RO mmap ACL enforcement.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use kernel::bindings;
use kernel::drm::gem::{self, shmem, BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::Arc;
use kernel::uapi;

use crate::chip::PAGE_SIZE;
use crate::driver::{AuroraDrmDevice, AuroraDrmDriver};
use crate::shim::{self, UserptrPin};

/// The memory of the BOs a DRM file created, for its fdinfo: every byte, and those whose pages
/// are pinned (a userptr's at once, a shmem BO's once its pages were first mapped for the GPU;
/// nothing unpins them before the BO is freed). Also the memory cgroup of the task that opened
/// the file, which what its queues' backlog workers allocate is charged to (stock
/// `memacct::Client`, taken at open, file.rs:716).
pub(crate) struct FileMem {
    total: AtomicU64,
    resident: AtomicU64,
    /// Bytes of user memory the file's userptr BOs pin (`try_pin`).
    pinned: AtomicU64,
    memcg: shim::MemCgroup,
}

/// Percent of RAM one client's pinned user memory stays within: stock's default per-client
/// limit on what idle reclaim never releases (`CLIENT_UNRECLAIMABLE_PCT`, memacct.rs:130).
pub(crate) const CLIENT_PIN_PCT: u64 = 50;

/// The bytes of user memory one client may pin of `total_ram`: `CLIENT_PIN_PCT` of it, as stock
/// takes a percentage of RAM (`pct_of`, memacct.rs:151-158).
pub(crate) const fn client_pin_limit(total_ram: u64) -> u64 {
    total_ram / 100 * CLIENT_PIN_PCT + total_ram % 100 * CLIENT_PIN_PCT / 100
}

impl FileMem {
    /// For a file the current task opens: its memory cgroup.
    pub(crate) fn new() -> Self {
        Self {
            total: AtomicU64::new(0),
            resident: AtomicU64::new(0),
            pinned: AtomicU64::new(0),
            memcg: shim::MemCgroup::current(),
        }
    }

    /// Take `bytes` of the file's pinned user memory if it stays within `limit`; else ENOMEM, as
    /// stock's ledger refuses a userptr over the client's limit before it pins
    /// (`LEDGER.admit`, file.rs:1299-1307; `Ledger::reserve`, memacct.rs:437-441).
    pub(crate) fn try_pin(&self, bytes: u64, limit: u64) -> Result {
        let mut cur = self.pinned.load(Ordering::Relaxed);
        loop {
            let next = cur.checked_add(bytes).ok_or(ENOMEM)?;
            if next > limit {
                return Err(ENOMEM);
            }
            match self
                .pinned
                .compare_exchange_weak(cur, next, Ordering::AcqRel, Ordering::Relaxed)
            {
                Ok(_) => return Ok(()),
                Err(actual) => cur = actual,
            }
        }
    }

    /// Give back `bytes` taken with `try_pin`.
    pub(crate) fn unpin(&self, bytes: u64) {
        self.pinned.fetch_sub(bytes, Ordering::AcqRel);
    }

    /// Bytes of user memory the file's userptr BOs pin.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn pinned(&self) -> u64 {
        self.pinned.load(Ordering::Relaxed)
    }

    /// Run `f` charging the pages it populates to the file's memory cgroup, as its ioctls are
    /// (stock `memacct::Client::charging`).
    pub(crate) fn charging<T>(&self, f: impl FnOnce() -> T) -> T {
        self.memcg.charging(f)
    }

    /// `(total, resident)` bytes.
    pub(crate) fn bytes(&self) -> (u64, u64) {
        (
            self.total.load(Ordering::Relaxed),
            self.resident.load(Ordering::Relaxed),
        )
    }
}

pub(crate) struct MemReservation {
    bytes: i64,
    counter: *const core::sync::atomic::AtomicI64,
    /// The creating file's tally, and whether this BO counts as resident in it.
    file: Option<Arc<FileMem>>,
    resident: AtomicBool,
    /// The bytes also count as the file's pinned user memory (`FileMem::try_pin`).
    pinned: bool,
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
            file: None,
            resident: AtomicBool::new(false),
            pinned: false,
        }
    }

    /// Count this BO's pages as resident in its file's tally, once.
    fn note_resident(&self) {
        if let Some(file) = self.file.as_ref() {
            if !self.resident.swap(true, Ordering::Relaxed) {
                file.resident
                    .fetch_add(self.bytes as u64, Ordering::Relaxed);
            }
        }
    }

    pub(crate) fn try_reserve(
        counter: &core::sync::atomic::AtomicI64,
        bytes: u64,
        limit: u64,
    ) -> Result<Self> {
        Self::reserve(counter, bytes, limit, None)
    }

    /// `try_reserve_for` for a userptr BO, whose bytes `file` pins: they also stay within the
    /// file's `pin_limit` (`FileMem::try_pin`), checked first, as stock checks the client's limit
    /// with the device's before it pins (memacct.rs:437-441).
    pub(crate) fn try_reserve_pinned(
        counter: &core::sync::atomic::AtomicI64,
        bytes: u64,
        limit: u64,
        file: &Arc<FileMem>,
        pin_limit: u64,
    ) -> Result<Self> {
        file.try_pin(bytes, pin_limit)?;
        match Self::reserve(counter, bytes, limit, Some(file)) {
            Ok(mut r) => {
                r.pinned = true;
                Ok(r)
            }
            Err(e) => {
                file.unpin(bytes);
                Err(e)
            }
        }
    }

    /// `try_reserve` for a BO `file` created, counted in its fdinfo.
    fn try_reserve_for(
        counter: &core::sync::atomic::AtomicI64,
        bytes: u64,
        limit: u64,
        file: &Arc<FileMem>,
    ) -> Result<Self> {
        Self::reserve(counter, bytes, limit, Some(file))
    }

    fn reserve(
        counter: &core::sync::atomic::AtomicI64,
        bytes: u64,
        limit: u64,
        file: Option<&Arc<FileMem>>,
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
                    if let Some(file) = file {
                        file.total.fetch_add(bytes, Ordering::Relaxed);
                    }
                    return Ok(Self {
                        bytes: add,
                        counter: core::ptr::from_ref(counter),
                        file: file.cloned(),
                        resident: AtomicBool::new(false),
                        pinned: false,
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
        if let Some(file) = self.file.as_ref() {
            let bytes = self.bytes as u64;
            file.total.fetch_sub(bytes, Ordering::Relaxed);
            if *self.resident.get_mut() {
                file.resident.fetch_sub(bytes, Ordering::Relaxed);
            }
            if self.pinned {
                file.unpin(bytes);
            }
        }
    }
}

#[pin_data(PinnedDrop)]
pub(crate) struct AuroraGemData {
    pub(crate) flags: u32,
    pub(crate) owner_vm_id: u32,
    pub(crate) readonly_mmap: bool,
    pub(crate) userptr: Option<UserptrPin>,
    pub(crate) size_bytes: usize,
    reservation: MemReservation,
    /// Whether PRIME may export the object (`export`).
    exportable: bool,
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
    pub(crate) exportable: bool,
}

/// Whether a GEM_CREATE object with `flags` may be exported: not when it is private to its VM,
/// as stock exports only objects without a parent (asahi/gem.rs:395, 676-684).
pub(crate) const fn user_bo_exportable(flags: u32) -> bool {
    flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE == 0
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
            userptr: args.userptr,
            size_bytes: size,
            reservation: args.reservation,
            exportable: args.exportable,
        })
    }

    /// Objects the DRM core allocates for the driver, dma-bufs imported from other devices,
    /// are shared objects: they may be exported again, as stock allows (asahi/gem.rs:647-656).
    fn core_object_args(_dev: &AuroraDrmDevice, _size: usize) -> Result<Self::Args> {
        Ok(AuroraGemArgs {
            flags: 0,
            owner_vm_id: 0,
            readonly_mmap: false,
            userptr: None,
            reservation: MemReservation::none(),
            exportable: true,
        })
    }

    /// PRIME export refuses what stock refuses with EINVAL (asahi/gem.rs:676-684): an object
    /// private to its VM, a kernel object and an object over user memory. Their pages may then
    /// reach only the GPU VM that owns them and the mappings the driver makes itself.
    fn export(
        obj: &<Self::Driver as kernel::drm::Driver>::Object,
        flags: u32,
    ) -> Result<gem::DmaBuf<AuroraBo>> {
        if !obj.exportable {
            return Err(EINVAL);
        }
        obj.prime_export(flags)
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
    file_mem: &Arc<FileMem>,
) -> Result<ARef<AuroraBo>> {
    let aligned = align_bo_size(size)?;
    let reservation =
        MemReservation::try_reserve_for(dev_mem_counter, aligned as u64, memory_limit, file_mem)?;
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
            exportable: user_bo_exportable(flags),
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
            exportable: false,
        },
    )?;
    if readonly_mmap {
        shim::gem_set_ro_mmap(bo.as_raw());
    }
    Ok(bo)
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn create_userptr_bo(
    ddev: &AuroraDrmDevice,
    raw_dev: *mut bindings::device,
    userptr: u64,
    size: u64,
    flags: u32,
    owner_vm_id: u32,
    dev_mem_counter: &core::sync::atomic::AtomicI64,
    memory_limit: u64,
    file_mem: &Arc<FileMem>,
    pin_limit: u64,
) -> Result<ARef<AuroraBo>> {
    let mask = (PAGE_SIZE as u64) - 1;
    if size == 0 || (userptr & mask) != 0 || (size & mask) != 0 {
        return Err(EINVAL);
    }
    /* Bounded by the device's limit and the file's share of pinned memory, not RLIMIT_MEMLOCK,
     * as stock bounds userptr pins (gem.rs:493-501, file.rs:894-898): checked before pinning. */
    let reservation = MemReservation::try_reserve_pinned(
        dev_mem_counter,
        size,
        memory_limit,
        file_mem,
        pin_limit,
    )?;
    /* The pin below holds every page. */
    reservation.note_resident();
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
            exportable: false,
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
    /* The table pins every page of the BO until it is freed. */
    bo.reservation.note_resident();
    let mut out = KVVec::with_capacity(n_pages, GFP_KERNEL)?;
    let end_page = start_page + n_pages;
    let mut page_idx = 0usize;
    for entry in sgt.iter() {
        let addr = entry.dma_address();
        let len = entry.dma_len();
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
