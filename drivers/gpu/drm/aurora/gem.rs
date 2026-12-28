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
/// Minimum physical `MemAvailable` fraction of `Ledger::reserve()` (`RAM / 512`)
/// required before swap headroom may be credited to pageable GPU allocations.
const SWAP_PHYSICAL_FLOOR_DIV: u64 = 16;
/// Credit at most `1 / SWAP_CREDIT_DIV` (`50%`) of `min(swap_free, evictable_anon)`
/// as recoverable RAM headroom, matching typical zram compression and keeping a
/// safety margin for hot anonymous pages.
const SWAP_CREDIT_DIV: u64 = 2;

/// Snapshot of system memory headroom relevant to pageable GPU BO admission.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct MemHeadroom {
    /// Linux `si_mem_available()` in bytes (free RAM + immediately reclaimable cache/slab).
    pub(crate) avail: u64,
    /// Free swap space (`get_nr_swap_pages()`) in bytes (`0` when swap is absent or full).
    pub(crate) swap_free: u64,
    /// Evictable anonymous LRU bytes (`NR_ACTIVE_ANON + NR_INACTIVE_ANON`).
    pub(crate) evictable_anon: u64,
}

/// Result of evaluating a VM-private shmem allocation against physical and swap-backed headroom.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct PrivateAdmission {
    /// Bytes by which `bytes + reserve` exceeds `effective_available` when above `client_limit`
    /// (`0` means admitted).
    pub(crate) shortfall: u64,
    /// True when the allocation relies on swap-backed headroom (`bytes + reserve > avail` and
    /// `bytes + reserve <= effective_available`), so bulk objects (`>= BOUNDED_RECLAIM_BYTES`)
    /// must keep `__GFP_IO | __GFP_FS` direct reclaim to page out cold anonymous memory.
    pub(crate) needs_swap: bool,
    /// Bytes above `client_limit` (`device_used + bytes - client_limit`).
    excess: u64,
    /// Remaining `swap_free` room above current evictable anonymous bytes (`swap_free - eff_anon`).
    swap_room: u64,
    /// Whether physical `avail` meets the swap physical floor and swap is available.
    swap_usable: bool,
    /// Whether `bytes >= BOUNDED_RECLAIM_BYTES`.
    bulk: bool,
}

impl PrivateAdmission {
    const fn admitted() -> Self {
        Self {
            shortfall: 0,
            needs_swap: false,
            excess: 0,
            swap_room: 0,
            swap_usable: false,
            bulk: false,
        }
    }

    /// Bytes of idle-VM backing to evict after `DONTNEED` purging freed `purged` bytes
    /// (`purged < self.shortfall`). Purging frees physical RAM 1:1, whereas idle-VM eviction
    /// moves pages to `NR_INACTIVE_ANON` (yielding `1 / SWAP_CREDIT_DIV` headroom credit)
    /// while reducing `device_used()` 1:1.
    pub(crate) fn idle_target_after_purge(&self, purged: u64) -> u64 {
        let rem_shortfall = self.shortfall.saturating_sub(purged);
        if rem_shortfall == 0 {
            return 0;
        }
        let rem_excess = self.excess.saturating_sub(purged);
        let swap_need = rem_shortfall.saturating_mul(SWAP_CREDIT_DIV);
        if self.swap_usable && swap_need <= self.swap_room {
            if self.bulk {
                swap_need
            } else {
                rem_excess.min(swap_need)
            }
        } else {
            rem_excess
        }
    }
}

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
    /// DMA-pinned user objects (`GEM_USERPTR`, VM metadata) whose pages may still sit on
    /// anonymous LRU lists (`NR_ACTIVE_ANON` / `NR_INACTIVE_ANON`) even though reclaim
    /// cannot swap them out.
    user_pinned: AtomicU64,
    /// Kernel objects (stock `kernel_resident`).
    kernel: AtomicU64,
    /// Reservations refused by a client or device limit.
    refused: AtomicU64,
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
            user_pinned: AtomicU64::new(0),
            kernel: AtomicU64::new(0),
            refused: AtomicU64::new(0),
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

    /// Physical `MemAvailable` floor (`RAM / 512`) below which swap headroom is withheld so
    /// pinned-RAM or incompressible-zram exhaustion still trips `ENOMEM` before OOM deadlock.
    pub(crate) fn swap_physical_floor(&self) -> u64 {
        self.reserve() / SWAP_PHYSICAL_FLOOR_DIV
    }

    fn effective_anon(&self, h: MemHeadroom) -> u64 {
        h.evictable_anon
            .saturating_sub(self.user_pinned.load(Ordering::Relaxed))
    }

    /// Recoverable RAM headroom from swapping cold anonymous pages, bounded by both free
    /// swap capacity and actual swappable anonymous LRU bytes (excluding DMA-pinned
    /// `GEM_USERPTR` reservations that remain on anon LRUs).
    pub(crate) fn swap_credit(&self, h: MemHeadroom) -> u64 {
        if h.swap_free == 0 || h.avail < self.swap_physical_floor() {
            return 0;
        }
        h.swap_free.min(self.effective_anon(h)) / SWAP_CREDIT_DIV
    }

    /// Effective headroom for pageable VM-private shmem objects: physical `MemAvailable`
    /// plus bounded swap-backed reclaim headroom.
    pub(crate) fn effective_available(&self, h: MemHeadroom) -> u64 {
        h.avail.saturating_add(self.swap_credit(h))
    }

    /// Evaluate admission of a VM-private shmem object of `bytes`.
    /// Small objects (`< LARGE_BO_BYTES`) and non-bulk objects within `client_limit` pass
    /// without sampling VM counters. Bulk objects (`>= BOUNDED_RECLAIM_BYTES`) also check
    /// whether direct reclaim must retain `__GFP_IO | __GFP_FS` (`needs_swap`) to succeed.
    pub(crate) fn private_admission(
        &self,
        bytes: u64,
        headroom: impl FnOnce() -> MemHeadroom,
    ) -> PrivateAdmission {
        if self.capacity == 0 || bytes < LARGE_BO_BYTES as u64 {
            return PrivateAdmission::admitted();
        }
        let excess = self
            .device_used()
            .saturating_add(bytes)
            .saturating_sub(self.client_limit);
        let bulk = bytes >= BOUNDED_RECLAIM_BYTES as u64;
        if excess == 0 && !bulk {
            return PrivateAdmission::admitted();
        }
        let h = headroom();
        let need = bytes.saturating_add(self.reserve());
        let effective = self.effective_available(h);
        let swap_usable = h.swap_free != 0 && h.avail >= self.swap_physical_floor();
        let needs_swap = need > h.avail && need <= effective;
        if excess == 0 {
            return PrivateAdmission {
                shortfall: 0,
                needs_swap,
                excess: 0,
                swap_room: 0,
                swap_usable,
                bulk,
            };
        }
        let shortfall = need.saturating_sub(effective);
        let swap_room = h.swap_free.saturating_sub(self.effective_anon(h));
        PrivateAdmission {
            shortfall,
            needs_swap,
            excess,
            swap_room,
            swap_usable,
            bulk,
        }
    }

    /// Record a headroom refusal for a VM-private shmem allocation in `refused` and the
    /// `aurora_memory_refused` tracepoint.
    pub(crate) fn record_private_headroom_refusal(&self, bytes: u64) -> Error {
        let kernel = self.kernel.load(Ordering::Relaxed);
        let used = self.device_used().saturating_sub(kernel);
        let refusal = Refusal {
            bytes,
            used,
            limit: self.client_limit,
            kernel: Some(kernel),
        };
        self.record_refusal(refusal, false)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn user_pinned_bytes(&self) -> u64 {
        self.user_pinned.load(Ordering::Relaxed)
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
        writeln!(w, "idle_restored {}", read(&self.restored))
    }

    /// The aggregate limit is a ceiling, not a promise that applications
    /// outside DRM left those bytes free. Refuse a large extension before
    /// pinning its first page if it would exhaust the remaining OS reserve.
    pub(crate) fn fits(&self, bytes: u64, available: impl FnOnce() -> u64) -> bool {
        self.capacity == 0 || bytes < LARGE_BO_BYTES as u64
            || self.device_used().saturating_add(bytes) <= self.client_limit
            || bytes.saturating_add(self.reserve()) <= available()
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
        if !rss_tracked {
            ledger.user_pinned.fetch_add(bytes, Ordering::Relaxed);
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
                } else {
                    sub(&ledger.user_pinned, self.bytes);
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
    Ok(u32::from(retained))
}

pub(crate) enum PurgeOutcome {
    Busy,
    DisplacedNotPurged,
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
    /// `GEM_MADVISE(WILLNEED)` and concurrent page-table restores. If purging fails after
    /// displacement, `on_not_purged` runs before releasing `dma_resv` so the caller can mark
    /// the VM's residency closed before `WILLNEED` can report the BO retained.
    /// Returns the owned `ARef<AuroraBo>` after unlocking `dma_resv` so direct reclaim can
    /// hand it to [`crate::fence::TsReaper`] without dropping it in reclaim context.
    ///
    /// # Safety
    ///
    /// Every GPU alias of `bo` has been displaced and TLB-invalidated before calling this.
    pub(crate) unsafe fn finish(
        self,
        on_not_purged: impl FnOnce(),
    ) -> (ARef<AuroraBo>, core::result::Result<u64, PurgeOutcome>) {
        let Self { _resv, bo, bytes } = self;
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

/// Run opportunistic idle reclaim and check physical + swap-backed admission for a
/// VM-private shmem object of `bytes`. When the initial check still has a shortfall
/// and resident private backing exists on the device, run an unthrottled shortfall
/// reclaim (`DONTNEED` purge + idle-VM eviction) and re-check once before refusing.
pub(crate) fn admit_private_with_reclaim(
    ledger: &Ledger,
    bytes: u64,
    mut headroom: impl FnMut() -> MemHeadroom,
    opportunistic_reclaim: impl FnOnce(),
    shortfall_reclaim: impl FnOnce(PrivateAdmission),
) -> Result<PrivateAdmission> {
    opportunistic_reclaim();
    let mut adm = ledger.private_admission(bytes, &mut headroom);
    if adm.shortfall > 0 && ledger.held_bytes() != 0 {
        shortfall_reclaim(adm);
        adm = ledger.private_admission(bytes, &mut headroom);
    }
    if adm.shortfall > 0 {
        return Err(ledger.record_private_headroom_refusal(bytes));
    }
    Ok(adm)
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn create_user_bo(
    ddev: &AuroraDrmDevice,
    size: usize,
    flags: u32,
    owner_vm_id: u32,
    private_uid: Option<u64>,
    ledger: &Arc<Ledger>,
    file_mem: &Arc<FileMem>,
    admit_private: impl FnOnce(u64) -> Result<PrivateAdmission>,
) -> Result<ARef<AuroraBo>> {
    let aligned = align_bo_size(size)?;
    let (reservation, needs_swap) = match private_uid {
        Some(uid) if !user_bo_exportable(flags) => {
            let reservation = MemReservation::private(ledger, aligned as u64, file_mem, uid)?;
            let adm = admit_private(aligned as u64)?;
            (reservation, adm.needs_swap)
        }
        Some(_) => return Err(EINVAL),
        None => (MemReservation::user(ledger, aligned as u64, file_mem)?, false),
    };
    let map_wc = (flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) == 0;
    AuroraBo::new(
        ddev,
        aligned,
        shmem::ObjectConfig {
            map_wc,
            reclaimable_cpu_mappings: private_uid.is_some(),
            pages_bounded_reclaim: private_uid.is_some()
                && aligned >= BOUNDED_RECLAIM_BYTES
                && !needs_swap,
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

struct BatchBoLease<'a> {
    key: usize,
    _sgt: shmem::SGTable<'a, AuroraGemData>,
    raw: *mut bindings::sg_table,
    backing_gen: u64,
}

/// Per-batch cache of leased shmem SG tables keyed by `AuroraBo` identity.
///
/// Sparse `VM_BIND` batches commonly map hundreds of tiles from the same tile-pool BO.
/// Acquiring `bo.sg_table()` once per unique BO instead of once per op eliminates repeated
/// `sgt_lock` + `dma_resv_lock` + `sgt_access` churn while keeping every backing leased for
/// the entire `bind_batch()` transaction.
pub(crate) struct BatchBoLeases<'a> {
    entries: KVec<BatchBoLease<'a>>,
    last: Option<(usize, *mut bindings::sg_table, u64)>,
}

impl<'a> BatchBoLeases<'a> {
    pub(crate) fn new() -> Self {
        Self {
            entries: KVec::new(),
            last: None,
        }
    }

    fn lease(
        &mut self,
        bo: &'a AuroraBo,
        bound_dev: &'a kernel::device::Device<kernel::device::Bound>,
    ) -> Result<(*mut bindings::sg_table, u64)> {
        let key = core::ptr::from_ref::<AuroraBo>(bo) as usize;
        if let Some((last_key, raw, backing_gen)) = self.last {
            if last_key == key {
                return Ok((raw, backing_gen));
            }
        }
        match self.entries.binary_search_by_key(&key, |e| e.key) {
            Ok(idx) => {
                let entry = &self.entries[idx];
                self.last = Some((key, entry.raw, entry.backing_gen));
                Ok((entry.raw, entry.backing_gen))
            }
            Err(idx) => {
                if bo.is_purged() {
                    return Err(EINVAL);
                }
                // A restore can use its own populated shmem, which MemAvailable does
                // not include. Only check new commitments, in create_user_bo.
                let sgt = bo.sg_table(bound_dev)?;
                /* Private objects track all holders in pages_changed instead. */
                bo.reservation.note_resident();
                /* `scatterlist::SGTable` is a transparent `struct sg_table`, leased while `sgt`
                 * lives inside `self.entries` (its deref points at C's heap `shmem->sgt`, so
                 * moving `sgt` on `KVec` growth preserves `raw`). */
                let raw = core::ptr::from_ref::<kernel::scatterlist::SGTable>(&sgt)
                    .cast_mut()
                    .cast::<bindings::sg_table>();
                /* Read under the lease, which excludes release: a later release bumps it first. */
                let backing_gen = bo.sg_backing_gen.load(Ordering::Acquire);
                self.entries.push(
                    BatchBoLease {
                        key,
                        _sgt: sgt,
                        raw,
                        backing_gen,
                    },
                    GFP_KERNEL,
                )?;
                self.entries[idx..].rotate_right(1);
                self.last = Some((key, raw, backing_gen));
                Ok((raw, backing_gen))
            }
        }
    }
}

fn validate_bo_page_range(
    bo: &AuroraBo,
    bo_offset: u64,
    size: u64,
    single_page: bool,
) -> Result<(usize, usize)> {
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
    Ok((start_page, count))
}

/// The pages of a `VM_BIND` map of `bo` (`BoPages`), checked to lie within the BO and its table.
pub(crate) fn bo_pages<'a>(
    bo: &'a AuroraBo,
    bound_dev: &'a kernel::device::Device<kernel::device::Bound>,
    bo_offset: u64,
    size: u64,
    single_page: bool,
) -> Result<BoPages<'a>> {
    let (start_page, count) = validate_bo_page_range(bo, bo_offset, size, single_page)?;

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

/// Batched counterpart to [`bo_pages`] that deduplicates SG-table leases across repeated maps of
/// the same BO in a single `VM_BIND` ioctl.
///
/// The caller must keep `leases` alive for at least as long as the returned `BoPages` is read.
pub(crate) fn bo_pages_batched<'a>(
    bo: &'a AuroraBo,
    bound_dev: &'a kernel::device::Device<kernel::device::Bound>,
    leases: &mut BatchBoLeases<'a>,
    bo_offset: u64,
    size: u64,
    single_page: bool,
) -> Result<BoPages<'a>> {
    let (start_page, count) = validate_bo_page_range(bo, bo_offset, size, single_page)?;

    if let Some(ref up) = bo.userptr {
        /* Pinned and mapped for the life of the BO. */
        let cursor = bo.sg_seek.lock().cursor(up.sgt, 0, start_page, count)?;
        return Ok(BoPages {
            cursor,
            count,
            _lease: None,
        });
    }

    let (raw, backing_gen) = leases.lease(bo, bound_dev)?;
    let cursor = bo.sg_seek.lock().cursor(raw, backing_gen, start_page, count)?;
    Ok(BoPages {
        cursor,
        count,
        _lease: None,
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

#[kernel::macros::kunit_tests(aurora_gem_admission)]
mod admission_tests {
    use super::*;
    use core::cell::Cell;

    const MIB: u64 = 1 << 20;
    const GIB: u64 = 1 << 30;

    fn j700_ledger() -> Arc<Ledger> {
        let ram = 7470 * MIB;
        Arc::new(
            Ledger::new(
                pct_of(ram, UNRECLAIMABLE_PCT),
                pct_of(ram, CLIENT_UNRECLAIMABLE_PCT),
            )
            .with_private_heap(ram),
            GFP_KERNEL,
        )
        .unwrap()
    }

    #[test]
    fn test_j700_8gib_swap_backed_growth_above_half_ram() {
        let ledger = j700_ledger();
        let file = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let client_limit = 3735 * MIB;
        let floor = ledger.swap_physical_floor();
        // RAM / 512 on 7470 MiB is ~14.59 MiB.
        assert!(floor >= 14 * MIB && floor <= 15 * MIB);

        // Hold 3.65 GiB (50% RAM) in private BOs.
        let held = MemReservation::private(&ledger, client_limit, &file, 1).unwrap();
        held.update_held(client_limit);

        let headroom = MemHeadroom {
            avail: 100 * MIB,
            swap_free: 4872 * MIB,
            evictable_anon: 2800 * MIB,
        };
        assert_eq!(ledger.swap_credit(headroom), 1400 * MIB);
        assert_eq!(ledger.effective_available(headroom), 1500 * MIB);

        // Small (< 1 MiB) BOs bypass headroom sampling entirely.
        let sampled = Cell::new(false);
        let small = ledger.private_admission(512 << 10, || {
            sampled.set(true);
            headroom
        });
        assert_eq!(small.shortfall, 0);
        assert!(!small.needs_swap);
        assert!(!sampled.get());

        // Representative Blender/Vulkan allocations above 50% RAM succeed via swap headroom.
        for size in [2 * MIB, 16 * MIB, 171 * MIB] {
            let adm = ledger.private_admission(size, || headroom);
            assert_eq!(adm.shortfall, 0);
            assert!(adm.needs_swap);
        }

        // 256 MiB bulk BO needs swap credit so pages_bounded_reclaim must be cleared.
        let bulk = ledger.private_admission(256 * MIB, || headroom);
        assert_eq!(bulk.shortfall, 0);
        assert!(bulk.needs_swap);

        // Below 50% RAM: non-bulk BO skips sampling, bulk BO still samples for needs_swap.
        held.update_held(3200 * MIB);
        let sampled_mid = Cell::new(false);
        let mid = ledger.private_admission(16 * MIB, || {
            sampled_mid.set(true);
            headroom
        });
        assert_eq!(mid.shortfall, 0);
        assert!(!mid.needs_swap);
        assert!(!sampled_mid.get());

        let sampled_bulk = Cell::new(false);
        let bulk_under = ledger.private_admission(256 * MIB, || {
            sampled_bulk.set(true);
            headroom
        });
        assert_eq!(bulk_under.shortfall, 0);
        assert!(bulk_under.needs_swap);
        assert!(sampled_bulk.get());

        drop(held);
    }

    #[test]
    fn test_8gib_oom_protection_floor_swapless_and_anon_exhaustion() {
        let ledger = j700_ledger();
        let file = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let client_limit = 3735 * MIB;
        let held = MemReservation::private(&ledger, client_limit, &file, 1).unwrap();
        held.update_held(client_limit);

        // 1. Below physical RAM floor: withhold all swap credit (protects against
        //    pinned-RAM deadlock and incompressible-zram exhaustion).
        let below_floor = MemHeadroom {
            avail: ledger.swap_physical_floor() - 1,
            swap_free: 4872 * MIB,
            evictable_anon: 2800 * MIB,
        };
        assert_eq!(ledger.swap_credit(below_floor), 0);
        let adm = ledger.private_admission(16 * MIB, || below_floor);
        assert!(adm.shortfall > 0);
        assert!(!adm.needs_swap);

        // 2. Swapless machine: swap credit is 0; preserves legacy fits() behavior.
        let swapless = MemHeadroom {
            avail: 100 * MIB,
            swap_free: 0,
            evictable_anon: 2800 * MIB,
        };
        assert_eq!(ledger.swap_credit(swapless), 0);
        let adm = ledger.private_admission(16 * MIB, || swapless);
        assert!(adm.shortfall > 0);
        assert!(!adm.needs_swap);

        // 3. Hot CPU working-set protection: low evictable_anon limits swap credit
        //    even when multi-GiB swap_free remains.
        let low_anon = MemHeadroom {
            avail: 80 * MIB,
            swap_free: 4872 * MIB,
            evictable_anon: 200 * MIB,
        };
        assert_eq!(ledger.swap_credit(low_anon), 100 * MIB);
        assert_eq!(ledger.effective_available(low_anon), 180 * MIB);
        let adm = ledger.private_admission(16 * MIB, || low_anon);
        assert!(adm.shortfall > 0);
        assert!(!adm.needs_swap);

        // 4. Hard aggregate client_capacity (27/32 RAM) and unreclaimable (50% RAM)
        //    caps remain strictly enforced even with ample swap.
        let rest = ledger.client_capacity() - client_limit;
        let fill = MemReservation::private(&ledger, rest, &file, 1).unwrap();
        assert_eq!(
            MemReservation::private(&ledger, PAGE_SIZE as u64, &file, 1).err(),
            Some(ENOMEM)
        );
        drop(fill);
        drop(held);

        let unrec = MemReservation::user(&ledger, client_limit, &file).unwrap();
        assert_eq!(
            MemReservation::user(&ledger, PAGE_SIZE as u64, &file).err(),
            Some(ENOMEM)
        );
        drop(unrec);
    }

    #[test]
    fn test_user_pinned_deducted_from_evictable_anon() {
        let ledger = j700_ledger();
        let file = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let headroom = MemHeadroom {
            avail: 100 * MIB,
            swap_free: 4800 * MIB,
            evictable_anon: 1200 * MIB,
        };
        assert_eq!(ledger.user_pinned_bytes(), 0);
        assert_eq!(ledger.swap_credit(headroom), 600 * MIB);

        // Regular shmem Charge::User (rss_tracked = true) does not deduct from anon LRU.
        let shmem_user = MemReservation::user(&ledger, 400 * MIB, &file).unwrap();
        assert_eq!(ledger.user_pinned_bytes(), 0);
        assert_eq!(ledger.swap_credit(headroom), 600 * MIB);

        // DMA-pinned GEM_USERPTR deducts from evictable_anon so pinned anon pages
        // cannot generate spurious swap credit.
        let pinned = MemReservation::user_pinned(&ledger, 1000 * MIB, &file).unwrap();
        assert_eq!(ledger.user_pinned_bytes(), 1000 * MIB);
        assert_eq!(ledger.swap_credit(headroom), 100 * MIB);

        // More user_pinned than reported evictable_anon saturates cleanly at 0.
        let smaller_anon = MemHeadroom {
            avail: 100 * MIB,
            swap_free: 4800 * MIB,
            evictable_anon: 500 * MIB,
        };
        assert_eq!(ledger.swap_credit(smaller_anon), 0);

        drop(pinned);
        assert_eq!(ledger.user_pinned_bytes(), 0);
        assert_eq!(ledger.swap_credit(headroom), 600 * MIB);
        drop(shmem_user);
    }

    #[test]
    fn test_admit_private_with_reclaim_shortfall_and_refusal() {
        let ledger = j700_ledger();
        let file = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let client_limit = 3735 * MIB;
        let held = MemReservation::private(&ledger, 4200 * MIB, &file, 1).unwrap();
        held.update_held(4200 * MIB);

        // A. DONTNEED purge frees physical RAM 1:1 and resolves shortfall on retry.
        let state = Cell::new(MemHeadroom {
            avail: 100 * MIB,
            swap_free: 4000 * MIB,
            evictable_anon: 200 * MIB, // effective = 200 MiB, need(16 MiB) = 249.4 MiB
        });
        let opp_calls = Cell::new(0u32);
        let sf_calls = Cell::new(0u32);
        let adm = admit_private_with_reclaim(
            &ledger,
            16 * MIB,
            || state.get(),
            || opp_calls.set(opp_calls.get() + 1),
            |initial| {
                sf_calls.set(sf_calls.get() + 1);
                // Non-bulk idle target uses min(excess, shortfall * 2).
                let want_idle = initial.idle_target_after_purge(0);
                assert_eq!(want_idle, initial.shortfall * SWAP_CREDIT_DIV);
                // Partial purge shrinks idle target by 2x per purged byte.
                let half = initial.shortfall / 2;
                assert_eq!(
                    initial.idle_target_after_purge(half),
                    (initial.shortfall - half) * SWAP_CREDIT_DIV
                );
                assert_eq!(initial.idle_target_after_purge(initial.shortfall), 0);

                // Simulate DONTNEED purge freeing `initial.shortfall` directly to avail.
                let mut h = state.get();
                h.avail += initial.shortfall;
                state.set(h);
            },
        )
        .unwrap();
        assert_eq!(opp_calls.get(), 1);
        assert_eq!(sf_calls.get(), 1);
        assert_eq!(adm.shortfall, 0);
        assert_eq!(ledger.refused_count(), 0);

        // B. Bulk 256 MiB BO just past client_limit: idle_target must request full
        //    shortfall * 2 (not capped by smaller excess) so retry enables needs_swap.
        held.update_held(3600 * MIB); // excess(256 MiB) = 121 MiB
        let bulk_state = Cell::new(MemHeadroom {
            avail: 100 * MIB,
            swap_free: 4000 * MIB,
            // effective = 200 MiB, need = 489.4 MiB, shortfall ~ 289.4 MiB.
            evictable_anon: 200 * MIB,
        });
        let bulk_adm = admit_private_with_reclaim(
            &ledger,
            256 * MIB,
            || bulk_state.get(),
            || {},
            |initial| {
                let want_idle = initial.idle_target_after_purge(0);
                assert_eq!(want_idle, initial.shortfall * SWAP_CREDIT_DIV);
                assert!(want_idle > initial.excess);
                // Simulate idle-VM eviction moving `want_idle` bytes to NR_INACTIVE_ANON.
                let mut h = bulk_state.get();
                h.evictable_anon += want_idle;
                bulk_state.set(h);
            },
        )
        .unwrap();
        assert_eq!(bulk_adm.shortfall, 0);
        assert!(bulk_adm.needs_swap);
        assert_eq!(ledger.refused_count(), 0);

        // C. Insufficient swap_room falls back to excess for idle_target.
        let tight_swap = ledger.private_admission(256 * MIB, || MemHeadroom {
            avail: 100 * MIB,
            swap_free: 300 * MIB,
            evictable_anon: 200 * MIB,
        });
        assert!(tight_swap.shortfall > 0);
        assert_eq!(tight_swap.idle_target_after_purge(0), 121 * MIB);

        // D. When shortfall reclaim cannot free enough memory, fail with ENOMEM and
        //    record the refusal counter.
        let err = admit_private_with_reclaim(
            &ledger,
            256 * MIB,
            || MemHeadroom {
                avail: 50 * MIB,
                swap_free: 0,
                evictable_anon: 2000 * MIB,
            },
            || {},
            |_| {},
        );
        assert_eq!(err, Err(ENOMEM));
        assert_eq!(ledger.refused_count(), 1);

        // E. With zero held private bytes, shortfall_reclaim is skipped directly.
        drop(held);
        let fixed = MemReservation::user(&ledger, client_limit, &file).unwrap();
        let skipped = Cell::new(true);
        let err = admit_private_with_reclaim(
            &ledger,
            16 * MIB,
            || MemHeadroom {
                avail: 50 * MIB,
                swap_free: 0,
                evictable_anon: 2000 * MIB,
            },
            || {},
            |_| skipped.set(false),
        );
        assert_eq!(err, Err(ENOMEM));
        assert!(skipped.get());
        assert_eq!(ledger.refused_count(), 2);

        drop(fixed);
    }

    #[test]
    fn test_large_memory_macs_16gib_128gib_non_regression() {
        // 128 GiB Mac: large bulk BO fitting in raw physical RAM keeps needs_swap == false
        // (preserving pages_bounded_reclaim = true), while impossible allocations refuse.
        let ram128 = 128 * GIB;
        let ledger128 = Arc::new(
            Ledger::new(
                pct_of(ram128, UNRECLAIMABLE_PCT),
                pct_of(ram128, CLIENT_UNRECLAIMABLE_PCT),
            )
            .with_private_heap(ram128),
            GFP_KERNEL,
        )
        .unwrap();
        let file128 = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let held128 = MemReservation::private(&ledger128, 64 * GIB, &file128, 1).unwrap();
        held128.update_held(64 * GIB);

        let fit_ram = ledger128.private_admission(40 * GIB, || MemHeadroom {
            avail: 45 * GIB,
            swap_free: 16 * GIB,
            evictable_anon: 30 * GIB,
        });
        assert_eq!(fit_ram.shortfall, 0);
        assert!(!fit_ram.needs_swap);

        let too_big = ledger128.private_admission(40 * GIB, || MemHeadroom {
            avail: 2 * GIB,
            swap_free: 16 * GIB,
            evictable_anon: 50 * GIB,
        });
        assert!(too_big.shortfall > 0);
        assert!(!too_big.needs_swap);
        drop(held128);

        // 16 GiB Mac: reserve = 512 MiB, floor = 32 MiB.
        let ram16 = 16 * GIB;
        let ledger16 = Arc::new(
            Ledger::new(
                pct_of(ram16, UNRECLAIMABLE_PCT),
                pct_of(ram16, CLIENT_UNRECLAIMABLE_PCT),
            )
            .with_private_heap(ram16),
            GFP_KERNEL,
        )
        .unwrap();
        assert_eq!(ledger16.swap_physical_floor(), 32 * MIB);
        let file16 = Arc::new(FileMem::new(), GFP_KERNEL).unwrap();
        let held16 = MemReservation::private(&ledger16, 8 * GIB, &file16, 1).unwrap();
        held16.update_held(8 * GIB);

        let ok16 = ledger16.private_admission(256 * MIB, || MemHeadroom {
            avail: 128 * MIB,
            swap_free: 8 * GIB,
            evictable_anon: 4 * GIB,
        });
        assert_eq!(ok16.shortfall, 0);
        assert!(ok16.needs_swap);

        let low16 = ledger16.private_admission(256 * MIB, || MemHeadroom {
            avail: 16 * MIB,
            swap_free: 8 * GIB,
            evictable_anon: 4 * GIB,
        });
        assert!(low16.shortfall > 0);
        assert!(!low16.needs_swap);
        drop(held16);

        // Exercise live C shim wrapper once on the KUnit host.
        let ram = shim::sys_ram_bytes();
        let live = shim::mem_headroom();
        assert!(ram > 0);
        assert!(live.avail <= ram);
        assert!(live.evictable_anon <= ram.saturating_add(16 * MIB));
    }
}
