// SPDX-License-Identifier: GPL-2.0-only

//! Aurora GEM shmem buffer objects, accurate memory accounting (fixing
//! internal-BO underflow), userptr pinning, and RO mmap ACL enforcement.

use core::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use kernel::bindings;
use kernel::drm::gem::{self, shmem, BaseObject, IntoGEMObject};
use kernel::mm::{Mm, RssCounter};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_mutex, Arc, Mutex};
use kernel::uapi;

use crate::chip::PAGE_SIZE;
use crate::driver::{AuroraDrmDevice, AuroraDrmDriver};
use crate::shim::{self, UserptrPin};

/// File-local commitments and actual residency for fdinfo. The opening task's cgroup
/// also pays for the pages populated on its behalf by backlog workers.
pub(crate) struct FileMem {
    total: AtomicU64,
    resident: AtomicU64,
    purgeable: AtomicU64,
    /// Objects without a revocable private shmem mapping.
    unreclaimable: AtomicU64,
    /// Memory the client gave back that waits for its own running jobs (`crate::hold`).
    waiting: AtomicU64,
    /// When an unmap may next wait for `waiting` to fall, in `now_ns` time.
    pub(crate) next_wait: AtomicU64,
    /// Kernel objects that grew to the size this file's commands ask for.
    grown: AtomicU64,
    memcg: shim::MemCgroup,
    /// Opening process address space for OOM killer `MM_SHMEMPAGES` attribution.
    mm: Option<ARef<Mm>>,
}

impl FileMem {
    /// For a file the current task opens: its memory cgroup and mm.
    pub(crate) fn new() -> Self {
        let mm = kernel::current!().mm().map(|mm| ARef::from(&**mm));
        Self {
            total: AtomicU64::new(0),
            resident: AtomicU64::new(0),
            purgeable: AtomicU64::new(0),
            unreclaimable: AtomicU64::new(0),
            waiting: AtomicU64::new(0),
            next_wait: AtomicU64::new(0),
            grown: AtomicU64::new(0),
            memcg: shim::MemCgroup::current(),
            mm,
        }
    }

    #[cfg(all(CONFIG_DRM_AURORA_KUNIT_TEST = "y", not(MODULE)))]
    pub(crate) fn with_mm(mm: Option<ARef<Mm>>) -> Self {
        Self {
            total: AtomicU64::new(0),
            resident: AtomicU64::new(0),
            purgeable: AtomicU64::new(0),
            unreclaimable: AtomicU64::new(0),
            waiting: AtomicU64::new(0),
            next_wait: AtomicU64::new(0),
            grown: AtomicU64::new(0),
            memcg: shim::MemCgroup::current(),
            mm,
        }
    }

    /// Bytes the file holds that are never reclaimed.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn unreclaimable(&self) -> u64 {
        self.unreclaimable.load(Ordering::Relaxed)
    }

    pub(crate) fn waiting(&self) -> u64 {
        self.waiting.load(Ordering::Acquire)
    }

    pub(crate) fn note_waiting(&self, bytes: u64) {
        self.waiting.fetch_add(bytes, Ordering::AcqRel);
    }

    pub(crate) fn note_freed(&self, bytes: u64) {
        sub(&self.waiting, bytes);
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn grown(&self) -> u64 {
        self.grown.load(Ordering::Relaxed)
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

    /// Resident bytes currently marked purgeable (`DONTNEED`).
    pub(crate) fn purgeable(&self) -> u64 {
        self.purgeable.load(Ordering::Relaxed)
    }
}

/// The share of RAM, in percent, that what is never reclaimed may take on the device: stock's
/// `UNRECLAIMABLE_PCT` (memacct.rs:127-131).
pub(crate) const UNRECLAIMABLE_PCT: u64 = 67;
/// The share of RAM, in percent, that what one client holds and is never reclaimed may take:
/// stock's `CLIENT_UNRECLAIMABLE_PCT` (memacct.rs:127-131).
pub(crate) const CLIENT_UNRECLAIMABLE_PCT: u64 = 50;

/// Leave one eighth of usable RAM outside user commitments.
const OS_RESERVE_DIVISOR: u64 = 8;
/// Protect 1/16 of the fixed client allowance (1/32 of RAM) for other
/// files, including the compositor. Keep that much available on large grows.
const CLIENT_RESERVE_DIVISOR: u64 = 16;
/// Exclude small objects from the headroom check.
pub(crate) const LARGE_BO_BYTES: usize = 1 << 20;
/// Minimum private object size eligible for idle reclaim and OS shrinker scans.
pub(crate) const SHRINK_BO_BYTES: usize = 256 << 10;
/// Limit direct reclaim for bulk allocations and their eventual restores.
const BOUNDED_RECLAIM_BYTES: usize = 256 << 20;
/// Rate-limit walks of other clients during allocation bursts.
const SCAN_INTERVAL_NS: u64 = 100_000_000;

/// `pct` percent of `total`, as stock takes a share of RAM (`pct_of`, memacct.rs:151-158).
pub(crate) const fn pct_of(total: u64, pct: u64) -> u64 {
    total / 100 * pct + total % 100 * pct / 100
}

/// The inputs of the failing atomic memory check. Sampling counters later can miss a short peak.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct Refusal {
    pub(crate) bytes: u64,
    pub(crate) used: u64,
    pub(crate) limit: u64,
    /// `Some(kernel)` for a device-scope check (even when 0), `None` for a client-scope check.
    pub(crate) kernel: Option<u64>,
}

impl Refusal {
    pub(crate) const fn is_device(&self) -> bool {
        self.kernel.is_some()
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn overflow(&self) -> bool {
        self.bytes > u64::MAX - self.used
    }
}

/// Add `bytes` to `counter` unless it would then exceed `limit` (0: no limit) together with
/// `extra`; concurrent callers cannot overshoot (stock `try_add_within`, memacct.rs:198-212).
/// `kernel` tags a device-scope check (`Some(observed_kernel)`) vs a client-scope check (`None`)
/// without altering the comparison (`extra` controls whether additional bytes count against
/// `limit`).
fn try_add_within(
    counter: &AtomicU64,
    bytes: u64,
    limit: u64,
    extra: u64,
    kernel: Option<u64>,
) -> core::result::Result<(), Refusal> {
    let mut cur = counter.load(Ordering::Relaxed);
    loop {
        let refused = || Refusal {
            bytes,
            used: cur,
            limit,
            kernel,
        };
        let new = cur.checked_add(bytes).ok_or_else(refused)?;
        if limit != 0 && new.saturating_add(extra) > limit {
            return Err(refused());
        }
        match counter.compare_exchange_weak(cur, new, Ordering::AcqRel, Ordering::Relaxed) {
            Ok(_) => return Ok(()),
            Err(actual) => cur = actual,
        }
    }
}

/// Take back `bytes` added to `counter` (stock `sub`, memacct.rs:231-237).
fn sub(counter: &AtomicU64, bytes: u64) {
    let prev = counter.fetch_sub(bytes, Ordering::AcqRel);
    if prev < bytes {
        pr_warn!(
            "drm_aurora: GPU memory accounting underflow ({} < {})\n",
            prev,
            bytes
        );
        counter.store(0, Ordering::Relaxed);
    }
}

/// Keep the fixed pin limits separate from private shmem. The latter can shed its
/// DMA backing when its VM goes idle. Even after eviction its contents still need
/// storage, so bound aggregate commitments too, leaving 1/8 of RAM outside GEM.
pub(crate) struct Ledger {
    pub(crate) capacity: u64,
    committed: AtomicU64,
    held: AtomicU64,
    pub(crate) reclaimed: AtomicU64,
    pub(crate) restored: AtomicU64,
    next_scan: AtomicU64,
    /// User objects (stock `user_unreclaimable`).
    user: AtomicU64,
    /// Kernel objects (stock `kernel_resident`).
    kernel: AtomicU64,
    /// Reservations refused by a client or device limit.
    refused: AtomicU64,
    /// What `FileMem::waiting` counts, of all clients, and the most there was of it.
    waiting: AtomicU64,
    waiting_peak: AtomicU64,
    /// The device's limit on `user`.
    device_limit: u64,
    /// Each client's limit on its user objects (`FileMem::unreclaimable`).
    client_limit: u64,
}

impl Ledger {
    pub(crate) const fn new(device_limit: u64, client_limit: u64) -> Self {
        Self {
            capacity: 0,
            committed: AtomicU64::new(0),
            held: AtomicU64::new(0),
            reclaimed: AtomicU64::new(0),
            restored: AtomicU64::new(0),
            next_scan: AtomicU64::new(0),
            user: AtomicU64::new(0),
            kernel: AtomicU64::new(0),
            refused: AtomicU64::new(0),
            waiting: AtomicU64::new(0),
            waiting_peak: AtomicU64::new(0),
            device_limit,
            client_limit,
        }
    }

    fn record_refusal(&self, r: Refusal, unreclaimable: bool) -> Error {
        self.refused.fetch_add(1, Ordering::Relaxed);
        shim::trace_memory_refused(
            r.bytes,
            r.used,
            r.kernel.unwrap_or(0),
            r.limit,
            r.is_device(),
            unreclaimable,
            false,
        );
        ENOMEM
    }

    /// Number of user reservations refused by a limit.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn refused_count(&self) -> u64 {
        self.refused.load(Ordering::Relaxed)
    }

    pub(crate) fn with_private_heap(mut self, ram: u64) -> Self {
        self.capacity = ram - ram / OS_RESERVE_DIVISOR;
        self
    }

    fn reserve(&self) -> u64 {
        self.client_limit / CLIENT_RESERVE_DIVISOR
    }

    pub(crate) fn client_capacity(&self) -> u64 {
        self.capacity.saturating_sub(self.reserve())
    }

    /// Fixed and private objects share the file ceiling. Returning idle pages
    /// preserves both commitments until the last reference goes away.
    fn commit_checked(&self, file: &FileMem, bytes: u64) -> core::result::Result<(), Refusal> {
        try_add_within(&file.total, bytes, self.client_capacity(), 0, None)?;
        let kernel = self.kernel.load(Ordering::Relaxed);
        if let Err(r) = try_add_within(&self.committed, bytes, self.capacity, 0, Some(kernel)) {
            sub(&file.total, bytes);
            return Err(r);
        }
        Ok(())
    }

    fn commit(&self, file: &FileMem, bytes: u64) -> Result {
        self.commit_checked(file, bytes)
            .map_err(|r| self.record_refusal(r, false))
    }

    pub(crate) fn snapshot(&self, w: &mut impl core::fmt::Write) -> core::fmt::Result {
        let read = |v: &AtomicU64| v.load(Ordering::Relaxed);
        writeln!(w, "limit {}", self.capacity)?;
        writeln!(w, "client_limit {}", self.client_capacity())?;
        writeln!(w, "held_limit {}", self.client_limit)?;
        writeln!(w, "unreclaimable_limit {}", self.device_limit)?;
        writeln!(w, "client_unreclaimable_limit {}", self.client_limit)?;
        writeln!(w, "user_committed {}", read(&self.committed))?;
        writeln!(w, "user_unreclaimable {}", read(&self.user))?;
        writeln!(w, "kernel_resident {}", read(&self.kernel))?;
        writeln!(w, "private_held {}", read(&self.held))?;
        writeln!(w, "idle_reclaimed {}", read(&self.reclaimed))?;
        writeln!(w, "idle_restored {}", read(&self.restored))?;
        writeln!(w, "waiting_for_jobs {}", read(&self.waiting))?;
        writeln!(w, "waiting_for_jobs_peak {}", read(&self.waiting_peak))
    }

    pub(crate) fn waiting(&self) -> u64 {
        self.waiting.load(Ordering::Acquire)
    }

    pub(crate) fn note_waiting(&self, bytes: u64) {
        let now = self.waiting.fetch_add(bytes, Ordering::AcqRel).saturating_add(bytes);
        self.waiting_peak.fetch_max(now, Ordering::Relaxed);
    }

    pub(crate) fn note_freed(&self, bytes: u64) {
        sub(&self.waiting, bytes);
    }

    /// The aggregate limit is a ceiling, not a promise that applications
    /// outside DRM left those bytes free. Refuse a large extension before
    /// pinning its first page if it would exhaust the remaining OS reserve.
    pub(crate) fn fits(&self, bytes: u64, available: impl FnOnce() -> u64) -> bool {
        self.shortfall(bytes, available) == 0
    }

    /// How many bytes have to be freed before `bytes` fit.
    pub(crate) fn shortfall(&self, bytes: u64, available: impl FnOnce() -> u64) -> u64 {
        if self.capacity == 0 || bytes < LARGE_BO_BYTES as u64 {
            return 0;
        }
        let over = self.device_used().saturating_add(bytes).saturating_sub(self.client_limit);
        if over == 0 {
            return 0;
        }
        over.min(bytes.saturating_add(self.reserve()).saturating_sub(available()))
    }

    /// Whether an object of `bytes` for `file`, private to a VM or not, is over a limit now, but no
    /// longer once the memory that waits for jobs is free: that of `file` for its own limits, that
    /// of all clients for the device's.
    pub(crate) fn fits_after_jobs(&self, file: &FileMem, bytes: u64, private: bool) -> bool {
        /* In this order: what is freed in between is no longer missing. */
        let (own, all) = (file.waiting(), self.waiting());
        let over = |used: &AtomicU64, limit: u64| match limit {
            0 => 0,
            _ => used.load(Ordering::Relaxed).saturating_add(bytes).saturating_sub(limit),
        };
        let mut client = over(&file.total, self.client_capacity());
        let mut device = over(&self.committed, self.capacity);
        if !private {
            client = client.max(over(&file.unreclaimable, self.client_limit));
            device = device.max(over(&self.user, self.device_limit));
        }
        (client != 0 || device != 0) && client <= own && device <= all
    }

    /// As [`Self::fits`], for what the kernel grows for a client that has `held` such bytes. The
    /// reserve is there for a small client, like the compositor, when another one fills memory:
    /// up to the size of the reserve it only needs `bytes` to be available.
    fn grown_fits(&self, held: u64, bytes: u64, available: impl FnOnce() -> u64) -> bool {
        let small = held.saturating_add(bytes) <= self.reserve();
        self.fits(bytes, || available().saturating_add(if small { self.reserve() } else { 0 }))
    }

    /// Half of RAM is a pressure signal, not a refusal for pageable buffers.
    /// Coalesce scans during bursts of small allocations.
    pub(crate) fn scan_target(&self, incoming: u64) -> u64 {
        let excess = self.device_used().saturating_add(incoming).saturating_sub(self.client_limit);
        if excess == 0 || self.capacity == 0 || self.held.load(Ordering::Relaxed) == 0 {
            return 0;
        }
        let next = self.next_scan.load(Ordering::Relaxed);
        let now = shim::timer_ns();
        if now < next || self.next_scan.compare_exchange(
            next, now.saturating_add(SCAN_INTERVAL_NS), Ordering::Relaxed, Ordering::Relaxed,
        ).is_err() { return 0; }
        excess
    }

    fn fixed_used(&self) -> u64 {
        self.user.load(Ordering::Relaxed).saturating_add(self.kernel.load(Ordering::Relaxed))
    }

    /// Include private backing when checking physical headroom and scanning.
    pub(crate) fn device_used(&self) -> u64 {
        self.fixed_used().saturating_add(self.held.load(Ordering::Relaxed))
    }

    /// Resident private shmem bytes currently held across all VMs.
    pub(crate) fn held_bytes(&self) -> u64 {
        self.held.load(Ordering::Relaxed)
    }

    /// Preserve the fixed pin budget's 1/8 margin for kernel growth. Private
    /// backing competes for the aggregate budget. Other clients can still
    /// grow their tile buffers when one file reaches its private ceiling.
    pub(crate) fn growth_fits(&self, bytes: u64) -> bool {
        let fixed = self.fixed_used().saturating_add(bytes);
        (self.device_limit == 0 || fixed <= self.device_limit - self.device_limit / 8)
            && (self.capacity == 0
                || fixed.saturating_add(self.held.load(Ordering::Relaxed)) <= self.capacity)
    }

    pub(crate) fn pressed(&self) -> bool {
        self.device_limit != 0 && self.fixed_used() > self.device_limit - self.device_limit / 8
    }

    /// `(user, kernel)` bytes.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn totals(&self) -> (u64, u64) {
        (
            self.user.load(Ordering::Relaxed),
            self.kernel.load(Ordering::Relaxed),
        )
    }
}

/// What a `MemReservation` counts.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Charge {
    /// Nothing: a dma-buf another device exported, charged to its exporter.
    None,
    /// A user object of `file`, admitted within the limits (stock `Ledger::admit`).
    User,
    /// Non-exportable shmem. The unique VM cookie never aliases a recycled UAPI ID.
    Private(u64),
    /// A kernel object, never refused (stock `kernel_resident`).
    Kernel,
    /// A kernel object of a size that `file` chose, admitted within the client limit.
    Grown,
}

/// Bytes counted in the device's `Ledger`, given back when this is dropped.
pub(crate) struct MemReservation {
    bytes: u64,
    charge: Charge,
    ledger: Option<Arc<Ledger>>,
    /// The file a user object counts for.
    file: Option<Arc<FileMem>>,
    resident: AtomicU64,
    /// Whether `pages_changed` tracks this reservation's resident pages in `MM_SHMEMPAGES`.
    rss_tracked: bool,
    advised_dontneed: AtomicBool,
    purged: AtomicBool,
    counted_purgeable: AtomicU64,
}

fn update_rss(mm: Option<&Mm>, old_bytes: u64, new_bytes: u64) {
    let Some(mm) = mm else { return };
    let old_pages = old_bytes / PAGE_SIZE as u64;
    let new_pages = new_bytes / PAGE_SIZE as u64;
    if new_pages > old_pages {
        let delta = isize::try_from(new_pages - old_pages).unwrap_or(isize::MAX);
        mm.add_rss_counter(RssCounter::Shmem, delta);
    } else if old_pages > new_pages {
        let delta = isize::try_from(old_pages - new_pages).unwrap_or(isize::MAX);
        mm.add_rss_counter(RssCounter::Shmem, -delta);
    }
}

impl MemReservation {
    /// No charge: a dma-buf another device exported is charged to its exporter (stock
    /// `Charge::none`, memacct.rs:752-766).
    pub(crate) fn none() -> Self {
        Self {
            bytes: 0,
            charge: Charge::None,
            ledger: None,
            file: None,
            resident: AtomicU64::new(0),
            rss_tracked: false,
            advised_dontneed: AtomicBool::new(false),
            purged: AtomicBool::new(false),
            counted_purgeable: AtomicU64::new(0),
        }
    }

    /// Count this BO's pages as resident in its file's tally, once.
    fn note_resident(&self) {
        if let (Charge::User, Some(file)) = (self.charge, self.file.as_ref()) {
            if !self.rss_tracked && self.resident.swap(self.bytes, Ordering::Relaxed) == 0 {
                file.resident.fetch_add(self.bytes, Ordering::Relaxed);
            }
        }
    }

    /// A user shmem object of `bytes` that `file` creates, admitted within the file's and
    /// device's fixed limits; `pages_changed()` tracks its actual resident pages and
    /// `MM_SHMEMPAGES` OOM attribution.
    pub(crate) fn user(ledger: &Arc<Ledger>, bytes: u64, file: &Arc<FileMem>) -> Result<Self> {
        Self::user_with_rss(ledger, bytes, file, true)
    }

    /// Same as [`Self::user`], returning the exact failed check inputs on refusal after rolling
    /// back any partial client charge.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn user_checked(
        ledger: &Arc<Ledger>,
        bytes: u64,
        file: &Arc<FileMem>,
    ) -> core::result::Result<Self, Refusal> {
        Self::user_checked_with_rss(ledger, bytes, file, true).map_err(|(r, _)| r)
    }

    fn user_with_rss(
        ledger: &Arc<Ledger>,
        bytes: u64,
        file: &Arc<FileMem>,
        rss_tracked: bool,
    ) -> Result<Self> {
        Self::user_checked_with_rss(ledger, bytes, file, rss_tracked)
            .map_err(|(r, unreclaimable)| ledger.record_refusal(r, unreclaimable))
    }

    fn user_checked_with_rss(
        ledger: &Arc<Ledger>,
        bytes: u64,
        file: &Arc<FileMem>,
        rss_tracked: bool,
    ) -> core::result::Result<Self, (Refusal, bool)> {
        try_add_within(&file.unreclaimable, bytes, ledger.client_limit, 0, None)
            .map_err(|r| (r, true))?;
        let kernel = ledger.kernel.load(Ordering::Relaxed);
        if let Err(r) = try_add_within(&ledger.user, bytes, ledger.device_limit, 0, Some(kernel)) {
            sub(&file.unreclaimable, bytes);
            return Err((r, true));
        }
        if let Err(r) = ledger.commit_checked(file, bytes) {
            sub(&ledger.user, bytes);
            sub(&file.unreclaimable, bytes);
            return Err((r, false));
        }
        Ok(Self {
            bytes,
            charge: Charge::User,
            ledger: Some(ledger.clone()),
            file: Some(file.clone()),
            resident: AtomicU64::new(0),
            rss_tracked,
            advised_dontneed: AtomicBool::new(false),
            purged: AtomicBool::new(false),
            counted_purgeable: AtomicU64::new(0),
        })
    }

    pub(crate) fn private(
        ledger: &Arc<Ledger>, bytes: u64, file: &Arc<FileMem>, uid: u64,
    ) -> Result<Self> {
        if ledger.capacity == 0 {
            return Err(ENOMEM);
        }
        ledger.commit(file, bytes)?;
        Ok(Self {
            bytes,
            charge: Charge::Private(uid),
            ledger: Some(ledger.clone()),
            file: Some(file.clone()),
            resident: AtomicU64::new(0),
            rss_tracked: true,
            advised_dontneed: AtomicBool::new(false),
            purged: AtomicBool::new(false),
            counted_purgeable: AtomicU64::new(0),
        })
    }

    /// Synchronize this reservation's contribution to `file.purgeable`.
    /// Callers must serialize with `dma_resv` (or run during `Drop`).
    fn sync_purgeable_locked(&self) {
        let Some(f) = self.file.as_ref() else { return };
        let target = if self.advised_dontneed.load(Ordering::Relaxed)
            && !self.purged.load(Ordering::Relaxed)
        {
            self.resident.load(Ordering::Relaxed)
        } else {
            0
        };
        let old = self.counted_purgeable.swap(target, Ordering::Relaxed);
        if target > old {
            f.purgeable.fetch_add(target - old, Ordering::Relaxed);
        } else if target < old {
            sub(&f.purgeable, old - target);
        }
    }

    /// Record the current `shmem->madv` value under the object's `dma_resv` lock.
    pub(crate) fn set_madv_locked(&self, madv: i32) {
        if madv < 0 {
            self.purged.store(true, Ordering::Release);
            self.advised_dontneed.store(false, Ordering::Release);
        } else {
            self.advised_dontneed.store(madv > 0, Ordering::Release);
        }
        self.sync_purgeable_locked();
    }

    /// Called under the shmem reservation for both SG backing and individual CPU faults.
    pub(crate) fn update_held(&self, bytes: u64) {
        let bytes = bytes.min(self.bytes);
        match (self.charge, self.ledger.as_ref(), self.file.as_ref()) {
            (Charge::Private(_), Some(l), Some(f)) => {
                let old = self.resident.swap(bytes, Ordering::AcqRel);
                if bytes == old {
                    return;
                }
                for counter in [&l.held, &f.resident] {
                    if bytes > old {
                        counter.fetch_add(bytes - old, Ordering::Relaxed);
                    } else {
                        sub(counter, old - bytes);
                    }
                }
                if self.rss_tracked {
                    update_rss(f.mm.as_deref(), old, bytes);
                }
            }
            (Charge::User, _, Some(f)) if self.rss_tracked => {
                let old = self.resident.swap(bytes, Ordering::AcqRel);
                if bytes == old {
                    return;
                }
                if bytes > old {
                    f.resident.fetch_add(bytes - old, Ordering::Relaxed);
                } else {
                    sub(&f.resident, old - bytes);
                }
                update_rss(f.mm.as_deref(), old, bytes);
            }
            _ => {}
        }
        self.sync_purgeable_locked();
    }

    /// A user object whose pages are pinned immediately (e.g. userptr or VM status/PT pages).
    pub(crate) fn user_pinned(
        ledger: &Arc<Ledger>,
        bytes: u64,
        file: &Arc<FileMem>,
    ) -> Result<Self> {
        let res = Self::user_with_rss(ledger, bytes, file, false)?;
        res.note_resident();
        Ok(res)
    }

    /// A kernel object: counted, never refused, and not in the user objects' check (stock
    /// `kernel_resident`, memacct.rs:41-50, 436-441).
    pub(crate) fn kernel(ledger: &Arc<Ledger>, bytes: u64) -> Self {
        ledger.kernel.fetch_add(bytes, Ordering::AcqRel);
        Self {
            bytes,
            charge: Charge::Kernel,
            ledger: Some(ledger.clone()),
            file: None,
            resident: AtomicU64::new(0),
            rss_tracked: false,
            advised_dontneed: AtomicBool::new(false),
            purged: AtomicBool::new(false),
            counted_purgeable: AtomicU64::new(0),
        }
    }

    /// A kernel object that grows to the size `file`'s commands ask for: counted as one, but
    /// refused past the client limit, and when a large one would take the memory that is left
    /// for the system and small clients. The file's own buffers don't count towards this limit.
    pub(crate) fn grown(
        ledger: &Arc<Ledger>,
        bytes: u64,
        file: &Arc<FileMem>,
        available: impl FnOnce() -> u64,
    ) -> Result<Self> {
        if !ledger.grown_fits(file.grown.load(Ordering::Relaxed), bytes, available) {
            let kernel = ledger.kernel.load(Ordering::Relaxed);
            let used = ledger.device_used().saturating_sub(kernel);
            let refusal = Refusal { bytes, used, limit: ledger.client_limit, kernel: Some(kernel) };
            return Err(ledger.record_refusal(refusal, true));
        }
        try_add_within(&file.grown, bytes, ledger.client_limit, 0, None)
            .map_err(|r| ledger.record_refusal(r, true))?;
        let mut res = Self::kernel(ledger, bytes);
        res.charge = Charge::Grown;
        res.file = Some(file.clone());
        Ok(res)
    }
}

impl Drop for MemReservation {
    fn drop(&mut self) {
        let Some(ledger) = self.ledger.as_ref() else {
            return;
        };
        match self.charge {
            Charge::None => {}
            Charge::Kernel => sub(&ledger.kernel, self.bytes),
            Charge::Grown => {
                sub(&ledger.kernel, self.bytes);
                if let Some(file) = self.file.as_ref() {
                    sub(&file.grown, self.bytes);
                }
            }
            Charge::Private(_) => {
                self.update_held(0);
                sub(&ledger.committed, self.bytes);
                if let Some(file) = self.file.as_ref() {
                    sub(&file.total, self.bytes);
                }
            }
            Charge::User => {
                if self.rss_tracked {
                    self.update_held(0);
                }
                sub(&ledger.committed, self.bytes);
                sub(&ledger.user, self.bytes);
                if let Some(file) = self.file.as_ref() {
                    sub(&file.unreclaimable, self.bytes);
                    sub(&file.total, self.bytes);
                    if !self.rss_tracked && *self.resident.get_mut() != 0 {
                        sub(&file.resident, self.bytes);
                    }
                }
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
    /// Lazy O(log n) scatterlist seek index for repeated offset VM_BINDs (linux#5438).
    #[pin]
    sg_seek: Mutex<shim::SgSeekCache>,
    /// Bumped before every release or purge of the shmem SG table, so `sg_seek` never reuses an
    /// index over a freed table whose address and entry count a rebuild happened to reuse.
    sg_backing_gen: AtomicU64,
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
            sg_seek <- new_mutex!(shim::SgSeekCache::new()),
            sg_backing_gen: AtomicU64::new(0),
        })
    }

    fn pages_changed(obj: &AuroraBo, resident: usize) {
        let bytes = resident.saturating_mul(PAGE_SIZE);
        obj.reservation.update_held(u64::try_from(bytes).unwrap_or(u64::MAX));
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

impl AuroraGemData {
    pub(crate) fn permits_vm(&self, uid: u64) -> bool {
        !matches!(self.reservation.charge, Charge::Private(owner) if owner != uid)
    }

    /// Only a displaced private mapping needs this, including worker restores.
    pub(crate) fn restore<T>(&self, f: impl FnOnce() -> Result<T>) -> Result<T> {
        self.reservation.file.as_ref().ok_or(EIO)?.charging(f)
    }

    pub(crate) fn reclaimable(&self, uid: u64) -> bool {
        self.reservation.charge == Charge::Private(uid)
            && self.reservation.resident.load(Ordering::Relaxed) != 0
    }

    pub(crate) fn resident_bytes(&self) -> u64 {
        self.reservation.resident.load(Ordering::Relaxed)
    }

    pub(crate) fn purge_candidate(&self, uid: u64) -> bool {
        self.reclaimable(uid)
            && self.reservation.advised_dontneed.load(Ordering::Acquire)
            && !self.reservation.purged.load(Ordering::Acquire)
    }

    pub(crate) fn is_purged(&self) -> bool {
        self.reservation.purged.load(Ordering::Acquire)
    }
}

/// Purge advice for a VM-private, non-exportable shmem object. Returns 1 if
/// the backing contents are retained, 0 if they were already purged.
pub(crate) fn madvise(bo: &AuroraBo, dontneed: bool) -> Result<u32> {
    if !matches!(bo.reservation.charge, Charge::Private(_))
        || bo.exportable
        || bo.userptr.is_some()
    {
        return Err(EINVAL);
    }
    let retained = bo.madvise(i32::from(dontneed));
    // SAFETY: The referenced GEM object owns this reservation for its full lifetime.
    let resv = unsafe { (*bo.as_raw()).resv };
    // SAFETY: No other reservation is held. Sync our fast-path hint and fdinfo
    // purgeable counter with the authoritative `shmem->madv` under `dma_resv`.
    if unsafe { bindings::dma_resv_lock(resv, core::ptr::null_mut()) } == 0 {
        // SAFETY: Reservation lock is held above.
        let madv = unsafe { bo.madv_locked() };
        bo.reservation.set_madv_locked(madv);
        // SAFETY: Acquired above.
        unsafe { bindings::dma_resv_unlock(resv) };
    }
    /* An object whose purge waits for running jobs has lost its contents already. */
    Ok(u32::from(retained && !bo.is_purged()))
}

pub(crate) enum PurgeOutcome {
    Busy,
    DisplacedNotPurged,
    /// Marked purged. [`finish_purge`] frees that many bytes once the running jobs retired.
    Held(u64),
}

struct ResvLockGuard(*mut bindings::dma_resv);

impl Drop for ResvLockGuard {
    fn drop(&mut self) {
        // SAFETY: `self.0` was acquired in `PurgeHold::try_begin`.
        unsafe { bindings::dma_resv_unlock(self.0) };
    }
}

/// Holds a VM-private DONTNEED object's DMA reservation lock from validation through
/// GPU PTE displacement (under the VM lock) and `purge_locked()` (which runs after the
/// VM lock has been dropped so `drm_vma_node_unmap`, `dma_unmap_sgtable`, and
/// `shmem_truncate_range` never stall concurrent VM binds or kicks).
/// Field order matters: `_resv` drops before `bo` if a `PurgeHold` is dropped directly.
pub(crate) struct PurgeHold {
    _resv: ResvLockGuard,
    bo: ARef<AuroraBo>,
    bytes: u64,
}

impl PurgeHold {
    /// Non-blocking trylock of `bo`'s reservation and eligibility check.
    /// Canonical lock order: VM lock -> `dma_resv`.
    /// On failure, returns `bo` so the caller can drop the temporary reference while still
    /// holding the VM lock (keeping refcount >= 1 in direct reclaim).
    pub(crate) fn try_begin(
        bo: ARef<AuroraBo>,
    ) -> core::result::Result<Self, (ARef<AuroraBo>, PurgeOutcome)> {
        // SAFETY: The referenced GEM object owns this reservation for its full lifetime.
        let resv = unsafe { (*bo.as_raw()).resv };
        // SAFETY: Non-blocking trylock; VM lock -> dma_resv is the canonical lock order.
        if !unsafe { bindings::dma_resv_trylock(resv) } {
            return Err((bo, PurgeOutcome::Busy));
        }
        let guard = ResvLockGuard(resv);
        // SAFETY: Reservation lock is held by `guard`.
        let madv = unsafe { bo.madv_locked() };
        let bytes = bo.reservation.resident.load(Ordering::Relaxed);
        // SAFETY: Reservation lock is held by `guard`.
        let releasable = unsafe { bo.unleased_pages_releasable_locked() };
        if madv <= 0 || bytes == 0 || !releasable {
            bo.reservation.set_madv_locked(madv);
            drop(guard);
            return Err((bo, PurgeOutcome::Busy));
        }
        Ok(Self {
            _resv: guard,
            bo,
            bytes,
        })
    }

    #[inline]
    pub(crate) fn bo(&self) -> &AuroraBo {
        &self.bo
    }

    /// Finish purging `bo` after all GPU aliases have been displaced to scratch and TLB-flushed,
    /// and the owning VM lock has been released. Holding `dma_resv` serializes against
    /// `GEM_MADVISE(WILLNEED)` and concurrent page-table restores. If `hold` returns true, the
    /// object counts as purged from here on, while its pages stay until [`finish_purge`]. If
    /// purging fails after displacement, `on_not_purged` runs before releasing `dma_resv` so the
    /// caller can mark the VM's residency closed before `WILLNEED` can report the BO retained.
    /// Returns the owned `ARef<AuroraBo>` after unlocking `dma_resv` so direct reclaim can
    /// hand it to [`crate::fence::TsReaper`] without dropping it in reclaim context.
    ///
    /// # Safety
    ///
    /// Every GPU alias of `bo` has been displaced and TLB-invalidated before calling this.
    pub(crate) unsafe fn finish(
        self,
        hold: impl FnOnce() -> bool,
        on_not_purged: impl FnOnce(),
    ) -> (ARef<AuroraBo>, core::result::Result<u64, PurgeOutcome>) {
        let Self { _resv, bo, bytes } = self;
        if hold() {
            bo.reservation.set_madv_locked(-1);
            drop(_resv);
            return (bo, Err(PurgeOutcome::Held(bytes)));
        }
        bo.sg_backing_gen.fetch_add(1, Ordering::Release);
        // SAFETY: Reservation lock is held by `_resv`, all GPU aliases were invalidated, and
        // `purge_locked()` re-checks `is_purgeable`, `idle_pages_releasable_locked`, and
        // `sgt_access == 0` before clearing the shmem backing.
        let res = unsafe { bo.purge_locked() };
        let outcome = if res.is_ok() {
            bo.reservation.set_madv_locked(-1);
            Ok(bytes)
        } else {
            // SAFETY: Reservation lock is held by `_resv`.
            bo.reservation.set_madv_locked(unsafe { bo.madv_locked() });
            on_not_purged();
            Err(PurgeOutcome::DisplacedNotPurged)
        };
        drop(_resv);
        (bo, outcome)
    }
}

/// Frees the pages of an object that [`PurgeHold::finish`] marked purged and left to running jobs,
/// which have retired since. If the CPU uses them, or a bind that is about to fail leases them at
/// this moment, they stay until the object goes away.
pub(crate) fn finish_purge(bo: &AuroraBo) {
    /* A later WILLNEED, answered with "not retained", took the advice back. */
    let _ = bo.madvise(1);
    // SAFETY: The referenced GEM object owns this reservation for its full lifetime.
    let resv = unsafe { (*bo.as_raw()).resv };
    // SAFETY: No other reservation is held.
    if unsafe { bindings::dma_resv_lock(resv, core::ptr::null_mut()) } != 0 {
        return;
    }
    bo.sg_backing_gen.fetch_add(1, Ordering::Release);
    // SAFETY: Reservation lock is held. `purge_advised` invalidated every GPU mapping, and
    // `bo_pages` and `Vm::enter_gpu` make no new one of an object that is marked purged.
    let _ = unsafe { bo.purge_locked() };
    // SAFETY: Acquired above.
    unsafe { bindings::dma_resv_unlock(resv) };
}

/// Non-blocking check that `bo`'s pages can be released (no active SG lease, vmap, or pin).
/// Avoids displacing GPU PTEs for objects pinned by `TsVmap` or concurrent binds.
pub(crate) fn idle_releasable(bo: &AuroraBo) -> bool {
    if bo.reservation.resident.load(Ordering::Relaxed) == 0 {
        return false;
    }
    // SAFETY: The referenced GEM object owns this reservation for its full lifetime.
    let resv = unsafe { (*bo.as_raw()).resv };
    if !shim::dma_resv_trylock(resv) {
        return false;
    }
    // SAFETY: Reservation lock is held above.
    let ok = bo.reservation.resident.load(Ordering::Relaxed) != 0
        && unsafe { bo.unleased_pages_releasable_locked() };
    // SAFETY: Acquired above.
    unsafe { bindings::dma_resv_unlock(resv) };
    ok
}

/// Release idle pages of a private shmem BO after GPU aliases have been invalidated.
/// Uses `trylock` so shrinker direct-reclaim callers never invert against a held `dma_resv`.
///
/// # Safety
///
/// The caller must have invalidated every GPU alias of `bo` and excluded concurrent GPU
/// submissions and new mappings while releasing its pages.
pub(crate) unsafe fn release_idle(bo: &AuroraBo) -> u64 {
    // SAFETY: The referenced GEM object owns this reservation for its full lifetime.
    let resv = unsafe { (*bo.as_raw()).resv };
    if !shim::dma_resv_trylock(resv) {
        return 0;
    }
    let bytes = bo.reservation.resident.load(Ordering::Relaxed);
    /* Before the table can be freed: a bind that leases the rebuilt table sees the new value. */
    bo.sg_backing_gen.fetch_add(1, Ordering::Release);
    // SAFETY: The VM holds off device access as required above, and we hold the reservation.
    let released = bytes != 0 && unsafe { bo.release_idle_pages_locked() }.is_ok();
    // SAFETY: Acquired above.
    unsafe { bindings::dma_resv_unlock(resv) };
    if released { bytes } else { 0 }
}

pub(crate) fn create_user_bo(
    ddev: &AuroraDrmDevice,
    size: usize,
    flags: u32,
    owner_vm_id: u32,
    private_uid: Option<u64>,
    ledger: &Arc<Ledger>,
    file_mem: &Arc<FileMem>,
) -> Result<ARef<AuroraBo>> {
    let aligned = align_bo_size(size)?;
    let reservation = match private_uid {
        Some(uid) if !user_bo_exportable(flags) =>
            MemReservation::private(ledger, aligned as u64, file_mem, uid)?,
        Some(_) => return Err(EINVAL),
        None => MemReservation::user(ledger, aligned as u64, file_mem)?,
    };
    let map_wc = (flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) == 0;
    AuroraBo::new(
        ddev,
        aligned,
        shmem::ObjectConfig {
            map_wc,
            reclaimable_cpu_mappings: private_uid.is_some(),
            pages_bounded_reclaim: private_uid.is_some() && aligned >= BOUNDED_RECLAIM_BYTES,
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

/// Align `size` and reserve client/device unreclaimable memory for a driver-internal
/// shmem BO (queue ring, progress page, VM status page) owned by `file_mem`.
pub(crate) fn internal_bo_reservation(
    size: usize,
    ledger: &Arc<Ledger>,
    file_mem: &Arc<FileMem>,
) -> Result<(usize, MemReservation)> {
    let aligned = align_bo_size(size)?;
    let reservation = MemReservation::user(ledger, aligned as u64, file_mem)?;
    Ok((aligned, reservation))
}

pub(crate) fn create_internal_bo(
    ddev: &AuroraDrmDevice,
    size: usize,
    readonly_mmap: bool,
    ledger: &Arc<Ledger>,
    file_mem: &Arc<FileMem>,
) -> Result<ARef<AuroraBo>> {
    let (aligned, reservation) = internal_bo_reservation(size, ledger, file_mem)?;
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
            reservation,
            exportable: false,
        },
    )?;
    if readonly_mmap {
        shim::gem_set_ro_mmap(bo.as_raw());
    }
    Ok(bo)
}

/// Maximum pages a single userptr BO may pin (`aurora_shim_userptr_pin` caps at `INT_MAX`
/// kernel pages, using `kernel::page::PAGE_SHIFT`).
const MAX_USERPTR_PAGES: u64 = i32::MAX as u64;

/// Validate user-supplied `(userptr, size)` for `DRM_IOCTL_AURORA_GEM_USERPTR`:
/// non-zero, device-page-aligned, non-wrapping in 64-bit address space, within `INT_MAX`
/// kernel pages, and representable as `usize`.
pub(crate) fn validate_userptr_range(userptr: u64, size: u64) -> Result<usize> {
    let mask = (PAGE_SIZE as u64) - 1;
    if size == 0 || (userptr & mask) != 0 || (size & mask) != 0 {
        return Err(EINVAL);
    }
    if userptr.checked_add(size).is_none() {
        return Err(EINVAL);
    }
    if (size >> kernel::page::PAGE_SHIFT) > MAX_USERPTR_PAGES {
        return Err(EINVAL);
    }
    usize::try_from(size).map_err(|_| EINVAL)
}

/// Validate `(userptr, size)` and acquire the `MemReservation` before running `reclaim`.
/// Requests that cannot be admitted against the client/device memory limits fail with
/// `EINVAL`/`ENOMEM` without triggering device-wide idle-VM reclaim.
pub(crate) fn admit_userptr_and_reclaim(
    userptr: u64,
    size: u64,
    ledger: &Arc<Ledger>,
    file_mem: &Arc<FileMem>,
    reclaim: impl FnOnce(),
) -> Result<(usize, MemReservation)> {
    let size_usize = validate_userptr_range(userptr, size)?;
    /* Bounded by the file's and the device's share of RAM, not RLIMIT_MEMLOCK, as stock bounds
     * userptr pins: checked before idle reclaim and before pinning. */
    let reservation = MemReservation::user_pinned(ledger, size, file_mem)?;
    reclaim();
    Ok((size_usize, reservation))
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn create_userptr_bo(
    ddev: &AuroraDrmDevice,
    raw_dev: *mut bindings::device,
    userptr: u64,
    size: u64,
    size_usize: usize,
    flags: u32,
    owner_vm_id: u32,
    reservation: MemReservation,
) -> Result<ARef<AuroraBo>> {
    let readonly = (flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_USERPTR_RO) != 0;
    let pin = UserptrPin::pin(raw_dev, userptr, size, readonly)?;
    AuroraBo::new(
        ddev,
        size_usize,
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

/// The pages a `VM_BIND` map writes, `[bo_offset, bo_offset + size)` of a BO (its first only
/// for `single_page`): a cursor at the first in the BO's SG table, which holds them all. A shmem
/// BO's table stays leased, its backing with it, until the batch is written. No list of them is
/// built: the page-table writer reads them from the table as it writes (`BoPages::stream`).
pub(crate) struct BoPages<'a> {
    cursor: shim::SgCursor,
    count: usize,
    _lease: Option<shmem::SGTable<'a, AuroraGemData>>,
}

impl BoPages<'_> {
    /// The pages in order, from the first.
    pub(crate) fn stream(&self) -> PageStream {
        PageStream {
            cursor: self.cursor,
            left: self.count,
            base: 0,
            len: 0,
            buf: [0; PageStream::BATCH],
        }
    }
}

/// DMA addresses read from an SG table `BATCH` at a time, for a writer that asks for page `i`
/// in increasing order.
pub(crate) struct PageStream {
    cursor: shim::SgCursor,
    left: usize,
    base: usize,
    len: usize,
    buf: [u64; PageStream::BATCH],
}

impl PageStream {
    const BATCH: usize = 32;

    /// The DMA address of page `i`, no lower than the last asked for; 0 past the last page.
    pub(crate) fn page(&mut self, i: usize) -> u64 {
        while i >= self.base + self.len {
            if self.left == 0 {
                return 0;
            }
            let n = self.left.min(Self::BATCH);
            shim::sg_fill(&mut self.cursor, &mut self.buf[..n]);
            self.base += self.len;
            self.len = n;
            self.left -= n;
        }
        self.buf.get(i - self.base).copied().unwrap_or(0)
    }
}

/// The pages of a `VM_BIND` map of `bo` (`BoPages`), checked to lie within the BO and its table.
pub(crate) fn bo_pages<'a>(
    bo: &'a AuroraBo,
    bound_dev: &'a kernel::device::Device<kernel::device::Bound>,
    bo_offset: u64,
    size: u64,
    single_page: bool,
) -> Result<BoPages<'a>> {
    let mask = (PAGE_SIZE as u64) - 1;
    if size == 0 || (bo_offset & mask) != 0 || (size & mask) != 0 {
        return Err(EINVAL);
    }
    let start_page = usize::try_from(bo_offset >> 14).map_err(|_| EINVAL)?;
    let count = if single_page {
        1
    } else {
        usize::try_from(size >> 14).map_err(|_| EINVAL)?
    };
    let total_bo_pages = bo.size() >> 14;
    if start_page
        .checked_add(count)
        .is_none_or(|e| e > total_bo_pages)
    {
        return Err(EINVAL);
    }

    if let Some(ref up) = bo.userptr {
        /* Pinned and mapped for the life of the BO. */
        let cursor = bo.sg_seek.lock().cursor(up.sgt, 0, start_page, count)?;
        return Ok(BoPages {
            cursor,
            count,
            _lease: None,
        });
    }

    if bo.is_purged() {
        return Err(EINVAL);
    }

    // A restore can use its own populated shmem, which MemAvailable does
    // not include. Only check new commitments, in create_user_bo.
    let sgt = bo.sg_table(bound_dev)?;
    /* `purge_advised` marks no object with a lease, but may have come before this one. */
    if bo.is_purged() {
        return Err(EINVAL);
    }
    /* Private objects track all holders in pages_changed instead. */
    bo.reservation.note_resident();
    /* `scatterlist::SGTable` is a transparent `struct sg_table`, leased while `sgt` lives. */
    let raw = core::ptr::from_ref::<kernel::scatterlist::SGTable>(&sgt)
        .cast_mut()
        .cast::<bindings::sg_table>();
    /* Read under the lease, which excludes release: a later release bumps it first. */
    let backing_gen = bo.sg_backing_gen.load(Ordering::Acquire);
    let cursor = bo.sg_seek.lock().cursor(raw, backing_gen, start_page, count)?;
    Ok(BoPages {
        cursor,
        count,
        _lease: Some(sgt),
    })
}

#[kernel::macros::kunit_tests(aurora_gem_userptr)]
mod userptr_tests {
    use super::*;

    #[test]
    fn test_validate_userptr_range_bounds() {
        let page = PAGE_SIZE as u64;
        assert_eq!(validate_userptr_range(0x10_0000, 0), Err(EINVAL));
        assert_eq!(validate_userptr_range(0x10_0001, page), Err(EINVAL));
        assert_eq!(validate_userptr_range(0x10_0000, page + 1), Err(EINVAL));

        // 64-bit wraparound must be rejected with EINVAL before reclaim or pinning.
        assert_eq!(
            validate_userptr_range(u64::MAX - page + 1, page * 2),
            Err(EINVAL)
        );
        assert_eq!(
            validate_userptr_range(0xffff_ffff_f000_0000, 0x1000_0000),
            Err(EINVAL)
        );

        // Page count above INT_MAX kernel pages must be rejected with EINVAL.
        let over_int_max = (i32::MAX as u64 + 1) << kernel::page::PAGE_SHIFT;
        assert_eq!(validate_userptr_range(0x10_0000, over_int_max), Err(EINVAL));

        // Valid ranges succeed, including up to the exact top of u64 space without wrapping.
        assert_eq!(validate_userptr_range(0x10_0000, page), Ok(PAGE_SIZE));
        let max_valid = ((i32::MAX as u64) << kernel::page::PAGE_SHIFT) & !((PAGE_SIZE as u64) - 1);
        assert_eq!(
            validate_userptr_range(0x10_0000, max_valid),
            Ok(max_valid as usize)
        );
        assert_eq!(
            validate_userptr_range(u64::MAX - page * 2 + 1, page),
            Ok(PAGE_SIZE)
        );
    }

    #[test]
    fn test_admit_userptr_blocks_reclaim_on_oversized_and_bad_requests() {
        let page = PAGE_SIZE as u64;
        let client_limit = page * 16;
        let device_limit = page * 32;
        let ledger = Arc::new(
            Ledger::new(device_limit, client_limit).with_private_heap(page * 64),
            GFP_KERNEL,
        )
        .unwrap();
        let file_mem = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();

        // 1. Non-wrapping, page-aligned oversized request (> client_limit, < INT_MAX pages)
        //    must fail with ENOMEM and never invoke reclaim().
        let mut reclaimed = false;
        let res = admit_userptr_and_reclaim(0x10_0000, 1u64 << 30, &ledger, &file_mem, || {
            reclaimed = true;
        });
        assert!(res.is_err());
        assert_eq!(res.err(), Some(ENOMEM));
        assert!(!reclaimed);
        assert_eq!(ledger.totals(), (0, 0));

        // 2. Wrapping range fails with EINVAL without invoking reclaim().
        let mut reclaimed = false;
        let res = admit_userptr_and_reclaim(
            u64::MAX - page + 1,
            page * 2,
            &ledger,
            &file_mem,
            || reclaimed = true,
        );
        assert!(res.is_err());
        assert_eq!(res.err(), Some(EINVAL));
        assert!(!reclaimed);

        // 3. Admitted request charges ledger before invoking reclaim().
        let mut reclaimed = false;
        let mut used_during_reclaim = 0u64;
        let hold = admit_userptr_and_reclaim(0x10_0000, page * 12, &ledger, &file_mem, || {
            reclaimed = true;
            used_during_reclaim = ledger.totals().0;
        })
        .unwrap();
        assert!(reclaimed);
        assert_eq!(hold.0, (page * 12) as usize);
        assert_eq!(used_during_reclaim, page * 12);

        // 4. A second request exceeding the file's remaining headroom fails without reclaim().
        let mut reclaimed = false;
        let res = admit_userptr_and_reclaim(0x20_0000, page * 8, &ledger, &file_mem, || {
            reclaimed = true;
        });
        assert!(res.is_err());
        assert_eq!(res.err(), Some(ENOMEM));
        assert!(!reclaimed);

        drop(hold);
        assert_eq!(ledger.totals(), (0, 0));
    }
}
