// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Retained USC private-memory pools and their submission counters.
//!
//! A logical context owns one render pool, shared by its render pairs. A
//! physical compute queue owns a separate pool. All mutation and publication
//! runs under the device mutex. Pool aliases must outlive every firmware
//! reference and are released only after the owner's teardown is acknowledged.

use super::fw::freelist::*;
use super::fw::initdata::{FreeListArgs, FreeListClass, FreeListControl, FREE_LIST_BLOCK_PAGES, FREE_LIST_BLOCK_SIZE};
use super::object::{Allocator, CpuMap, KernelObject};
use crate::mmu;
use core::sync::atomic::{fence, AtomicBool, AtomicU16, AtomicU32, AtomicU64, Ordering};
use kernel::{
    new_condvar, new_mutex,
    prelude::*,
    sync::{Arc, CondVar, CondVarTimeoutResult, Mutex},
};

mod render_ids;

const NO_RENDER_ID: u16 = u16::MAX;
static NEXT_RENDER_OWNER: AtomicU64 = AtomicU64::new(1);

struct RenderIdCell {
    owner: u64,
    slot: AtomicU16,
    generation: AtomicU64,
    closed: AtomicBool,
    storage: Arc<RenderStorage>,
}
impl RenderIdCell {
    fn has_storage(&self) -> bool {
        self.storage.backing.lock().is_some() || self.storage.spare.lock().is_some()
    }
}

/// Detached after the device's final free-list release. Drop outside the
/// device and identity locks because mappings may take memory-management locks.
#[must_use]
pub(crate) struct ReclaimedRenderId {
    _backing: Option<RenderBacking>,
    spare: Option<Pages>,
}
impl ReclaimedRenderId {
    /// Caller is outside the device lock. Remove the previous client's alias
    /// before handing physical storage to another logical pool.
    fn into_pages(self) -> Option<Pages> {
        self._backing.map(RenderBacking::into_pages).or(self.spare)
    }
}

struct RenderIdState {
    leases: render_ids::State,
    cells: [Option<Arc<RenderIdCell>>; render_ids::COUNT],
}

/// Render pools occupy 129..255; compute uses its QID plus one, in 1..128.
/// First-free allocation keeps the shared firmware namespace deterministic.
#[pin_data]
pub(crate) struct RenderIds {
    used: [AtomicU64; 2],
    available: Arc<super::availability::Availability>,
    waiters: Option<Arc<super::availability::Availability>>,
    #[pin]
    state: Mutex<RenderIdState>,
}
impl RenderIds {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Result<Arc<Self>> {
        Self::with_waiters(None)
    }

    #[inline(never)]
    pub(crate) fn with_waiters(
        waiters: Option<Arc<super::availability::Availability>>,
    ) -> Result<Arc<Self>> {
        Arc::pin_init(try_pin_init!(Self {
            used: [AtomicU64::new(0), AtomicU64::new(1 << 63)],
            available: super::availability::Availability::new()?,
            waiters,
            state <- new_mutex!(RenderIdState {
                leases: render_ids::State::new(),
                cells: [const { None }; render_ids::COUNT],
            }, "G17 render identities"),
        }), GFP_KERNEL)
    }

    /// Whether at least one fixed render pool identity is free, without claiming it.
    pub(crate) fn has_room(&self) -> bool {
        self.used[0].load(Ordering::Acquire) != u64::MAX
            || self.used[1].load(Ordering::Acquire) != u64::MAX
    }

    fn pin(self: &Arc<Self>, cell: &Arc<RenderIdCell>, assigned: impl FnOnce()) -> Result<RenderIdPin> {
        let mut state = self.state.lock();
        let slot = cell.slot.load(Ordering::Acquire);
        if slot != NO_RENDER_ID {
            let lease = render_ids::Lease {
                slot, owner: cell.owner, generation: cell.generation.load(Ordering::Acquire),
            };
            match state.leases.pin(lease) {
                Ok(_) => return Ok(RenderIdPin { allocator: self.clone(), cell: cell.clone(), lease }),
                Err(render_ids::Error::Overflow) => return Err(EOVERFLOW),
                Err(_) => {}
            }
        }
        let claim = state.leases.claim(cell.owner, |_| false).map_err(|error| match error {
            render_ids::Error::Busy | render_ids::Error::PendingRelease => ENOSPC,
            render_ids::Error::Overflow => EOVERFLOW,
            _ => EIO,
        })?;
        let index = usize::from(claim.lease.slot - render_ids::FIRST);
        state.cells[index] = Some(cell.clone());
        assigned();
        cell.generation.store(claim.lease.generation, Ordering::Relaxed);
        cell.slot.store(claim.lease.slot, Ordering::Release);
        Ok(RenderIdPin { allocator: self.clone(), cell: cell.clone(), lease: claim.lease })
    }

    fn close(&self, cell: &Arc<RenderIdCell>) {
        cell.closed.store(true, Ordering::Release);
        let mut state = self.state.lock();
        let slot = cell.slot.load(Ordering::Acquire);
        if slot == NO_RENDER_ID { return; }
        let index = usize::from(slot - render_ids::FIRST);
        if state.cells[index].as_ref().is_some_and(|owner| Arc::ptr_eq(owner, cell))
            && state.leases.remove(cell.owner, |_| true).is_ok() {
            let old = state.cells[index].take();
            cell.slot.store(NO_RENDER_ID, Ordering::Release);
            drop(state);
            drop(old);
            self.available.notify();
        }
    }

    /// Caller holds the device mutex and supplies the exact final release proof.
    pub(crate) fn reclaim_one(&self, released: impl FnMut(u16) -> bool) -> Option<ReclaimedRenderId> {
        self.reclaim(false, released)
    }
    /// Reuse backing for a pool that already has an ID, without evicting an
    /// empty metadata-only owner. Caller supplies the same release proof.
    pub(crate) fn reclaim_backing(&self, released: impl FnMut(u16) -> bool) -> Option<ReclaimedRenderId> {
        self.reclaim(true, released)
    }
    fn reclaim(&self, only_storage: bool, mut released: impl FnMut(u16) -> bool) -> Option<ReclaimedRenderId> {
        let mut state = self.state.lock();
        let RenderIdState { leases, cells } = &mut *state;
        let mut select = |require_storage: bool| leases.reclaim_one(|lease| {
            cells[usize::from(lease.slot - render_ids::FIRST)].as_ref().is_some_and(|cell|
                cell.owner == lease.owner
                    && cell.slot.load(Ordering::Acquire) == lease.slot
                    && cell.generation.load(Ordering::Acquire) == lease.generation
                    && (!require_storage || cell.has_storage()))
                && released(lease.slot)
        });
        let lease = select(true).or_else(|| if only_storage { None } else { select(false) })?;
        let old = state.cells[usize::from(lease.slot - render_ids::FIRST)].take();
        let (backing, spare) = if let Some(cell) = old.as_ref() {
            let backing = cell.storage.backing.lock().take();
            let spare = cell.storage.spare.lock().take();
            cell.storage.page_list.store(0, Ordering::Release);
            cell.slot.store(NO_RENDER_ID, Ordering::Release);
            (backing, spare)
        } else { (None, None) };
        drop(state);
        drop(old);
        self.available.notify();
        Some(ReclaimedRenderId { _backing: backing, spare })
    }
}

pub(super) struct RenderIdPin {
    allocator: Arc<RenderIds>,
    cell: Arc<RenderIdCell>,
    lease: render_ids::Lease,
}
impl Drop for RenderIdPin {
    fn drop(&mut self) {
        let available = self.allocator.state.lock().leases.unpin(self.lease).unwrap_or(false);
        if self.cell.closed.load(Ordering::Acquire) { self.allocator.close(&self.cell); }
        if available { self.allocator.available.notify(); }
    }
}

enum RenderIdKind {
    Fixed(u16),
    Rebindable(Arc<RenderIdCell>),
}
pub(super) struct RenderId {
    kind: RenderIdKind,
    allocator: Arc<RenderIds>,
}
impl RenderId {
    pub(super) fn slot(&self) -> u16 {
        match &self.kind {
            RenderIdKind::Fixed(slot) => *slot,
            RenderIdKind::Rebindable(cell) => cell.slot.load(Ordering::Acquire),
        }
    }
    pub(super) fn logical(allocator: &Arc<RenderIds>) -> Result<Self> {
        let owner = NEXT_RENDER_OWNER.fetch_update(Ordering::Relaxed, Ordering::Relaxed,
            |next| next.checked_add(1)).map_err(|_| EOVERFLOW)?;
        let storage = RenderStorage::new(None)?;
        Ok(Self { kind: RenderIdKind::Rebindable(Arc::new(RenderIdCell {
            owner, slot: AtomicU16::new(NO_RENDER_ID), generation: AtomicU64::new(0),
            closed: AtomicBool::new(false),
            storage,
        }, GFP_KERNEL)?), allocator: allocator.clone() })
    }
    fn storage(&self) -> Option<Arc<RenderStorage>> {
        match &self.kind {
            RenderIdKind::Rebindable(cell) => Some(cell.storage.clone()),
            RenderIdKind::Fixed(_) => None,
        }
    }
    fn pin(&self, assigned: impl FnOnce()) -> Result<Option<RenderIdPin>> {
        match &self.kind {
            RenderIdKind::Fixed(_) => Ok(None),
            RenderIdKind::Rebindable(cell) => self.allocator.pin(cell, assigned).map(Some),
        }
    }
    pub(super) fn new(allocator: &Arc<RenderIds>) -> Result<Self> {
        for (bank, used) in allocator.used.iter().enumerate() {
            let mut value = used.load(Ordering::Acquire);
            loop {
                let bit = value.trailing_ones();
                if bit == 64 {
                    break;
                }
                match used.compare_exchange_weak(
                    value,
                    value | (1u64 << bit),
                    Ordering::AcqRel,
                    Ordering::Acquire,
                ) {
                    Ok(_) => {
                        return Ok(Self {
                            kind: RenderIdKind::Fixed(129 + bank as u16 * 64 + bit as u16),
                            allocator: allocator.clone(),
                        })
                    }
                    Err(current) => value = current,
                }
            }
        }
        Err(super::capacity::refused(super::capacity::Site::RenderPoolIds))
    }

    /// Gives back a fixed render pool identity that was never published,
    /// waking other waiters without ending the creator's own wait against `observed`.
    pub(super) fn cancel(self, observed: u64) -> u64 {
        let this = core::mem::ManuallyDrop::new(self);
        // SAFETY: `this` is never used or dropped again, so both fields move out once.
        let (kind, allocator) = unsafe {
            (core::ptr::read(&this.kind), core::ptr::read(&this.allocator))
        };
        match kind {
            RenderIdKind::Fixed(slot) => {
                let bit = slot as usize - 129;
                allocator.used[bit / 64].fetch_and(!(1u64 << (bit % 64)), Ordering::Release);
                allocator
                    .waiters
                    .as_ref()
                    .map_or(observed, |waiters| waiters.notify_own(observed))
            }
            RenderIdKind::Rebindable(cell) => {
                allocator.close(&cell);
                observed
            }
        }
    }
}
impl Drop for RenderId {
    fn drop(&mut self) {
        match &self.kind {
            RenderIdKind::Fixed(slot) => {
                let bit = *slot as usize - 129;
                self.allocator.used[bit / 64].fetch_and(!(1u64 << (bit % 64)), Ordering::Release);
                if let Some(waiters) = &self.allocator.waiters {
                    waiters.notify();
                }
            }
            RenderIdKind::Rebindable(cell) => self.allocator.close(cell),
        }
    }
}

/// What one command needs of its compute queue's USC pool, in the family's
/// terms: G17P pools count blocks, M5 pools have the command plan's geometry
/// (`None`: the default M5 pool). Derived once per command
/// (`Backend::compute_capacity`); every admission check and allocation takes it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ComputeCapacity {
    Blocks(usize),
    M5(Option<super::fw::m5::pool::PoolGeometry>),
}

/// Profile-specific descriptor data for a fresh physical pool. The runtime
/// installs this only before publication, or after an acknowledged release.
pub(crate) enum PoolDescriptor {
    Neo { slot: u16, page_list: u64, blocks: usize },
    M5 { slot: u16, words: [u64; 8] },
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum PageLayout {
    Neo { blocks: usize, runs: RunLayout },
    M5(super::fw::m5::pool::PoolGeometry),
}

/// A span of the lower pool region that free-list backing is placed in
/// ([`mmu::Uat::reserve_lower_window`]): a compute backing's own, or a render context's, which
/// holds one backing at a time. An eviction scan may take an idle one; its owner then reserves
/// another before it places backing again.
pub(crate) struct Window(mmu::LowerWindow);

impl Window {
    /// The span for backing of `size` bytes and its guard page. EINPROGRESS while idle windows
    /// evicted for it are on their way out; ENOSPC (counted) when none can be.
    pub(crate) fn reserve(uat: &mmu::Uat, size: usize) -> Result<Self> {
        let span = size.checked_add(mmu::UAT_PGSZ).ok_or(EOVERFLOW)? as u64;
        uat.reserve_lower_window(span).map(Self).map_err(|error| {
            if error == ENOSPC { super::capacity::refused(super::capacity::Site::LowerVa) } else { error }
        })
    }
    /// A render pool's window for `blocks`.
    pub(crate) fn render(uat: &mmu::Uat, blocks: usize) -> Result<Self> {
        Self::reserve(uat, Self::render_bytes(blocks)?)
    }
    fn render_bytes(blocks: usize) -> Result<usize> {
        blocks.checked_mul(FREE_LIST_BLOCK_SIZE).and_then(|bytes| bytes.checked_add(TABLE_SIZE)).ok_or(EOVERFLOW)
    }
    pub(crate) fn range(&self) -> core::ops::Range<u64> {
        self.0.range()
    }
    /// No eviction took it: backing may be placed in it.
    pub(crate) fn live(&self) -> bool {
        self.0.live()
    }
    pub(crate) fn pin(&self) -> mmu::WindowPin {
        self.0.pin()
    }
}

/// How a NEO GPU's lower dynamic range is split at boot ([`mmu::Uat::split_lower_window`]).
#[derive(Debug, PartialEq, Eq)]
pub(super) struct LowerSplit {
    /// The band at the end of the range for the small lower objects bound to queue identities.
    pub(super) fixed_bytes: u64,
    /// Base render pool windows the rest holds while no owner computes.
    pub(super) windows: u64,
}

/// The small canonical lower objects that belong to hardware queue identities stay with them until
/// the firmware stops, past the queue that made them, so their band is the bound of what the QIDs
/// allow: the render pairs, each with two kick rings and a current and a prepared graph; the
/// retired bindings; and the compute QIDs render leaves (`kick::render_reserve`) with their kits.
/// Nothing in it depends on how many queues exist. The rest of `range` bytes is shared as it is
/// used: render windows at a context's first render, compute windows, and computing owners'
/// budgets ([`owner_lower_bytes`]). ENOSPC if not even one base render pool window (from the
/// GPU's cores and clusters) fits beside the band.
pub(super) fn split_lower(
    range: u64,
    qid_floor: usize,
    active_cores: u32,
    clusters: u32,
    operand_bytes: usize,
) -> Result<LowerSplit> {
    use super::queue::compute::KIT_LOWER_BYTES;
    let qids = super::kick::QID_COUNT.checked_sub(qid_floor).ok_or(EINVAL)?;
    let pairs = qids / 2;
    let compute_qids = qids.saturating_sub(super::kick::render_reserve(0));
    let kit = KIT_LOWER_BYTES + operand_bytes + mmu::UAT_PGSZ;
    // A written render kick ring stays with its published QID until the firmware stops, so the
    // pairs bound those. shortcut: storage of a ring retired before it published is reused only by
    // its VM or a closed one (`kick::RenderRings::take`), so each open VM may keep its own peak of
    // it, which is not counted here; count it once that stock has a device-wide bound.
    let fixed_bytes = (pairs * 2 * super::fw::kick::KICK_RING_SIZE
        + (2 * pairs + super::runtime::RETIRED_BINDINGS) * super::queue::render::GRAPH_LOWER_BYTES
        + compute_qids * kit) as u64;
    let blocks = super::fw::render_rt::base_blocks(active_cores, clusters)?;
    let window = (TABLE_SIZE + blocks * FREE_LIST_BLOCK_SIZE + mmu::UAT_PGSZ) as u64;
    let windows = range.checked_sub(fixed_bytes).ok_or(ENOSPC)? / window;
    if windows == 0 {
        return Err(ENOSPC);
    }
    Ok(LowerSplit { fixed_bytes, windows })
}

/// A computing owner's small lower objects at most: its descriptor ring and spares, and a spare
/// kit. Taken from the band at its first compute SUBMIT and held until it closes.
pub(super) fn owner_lower_bytes(operand_bytes: usize) -> u64 {
    use super::queue::compute::{reserve::RINGS, DESCRIPTOR_RING_LOWER_BYTES, KIT_LOWER_BYTES};
    ((1 + RINGS) * DESCRIPTOR_RING_LOWER_BYTES + KIT_LOWER_BYTES + operand_bytes + mmu::UAT_PGSZ) as u64
}

pub(crate) struct Pages {
    backing: KernelObject,
    layout: PageLayout,
    /// The charge of an M5 backing sized by a client's request, released with it. It is the
    /// backing's only count: the backing itself is not counted as kernel memory.
    charge: Option<crate::memacct::Charge>,
    /// A NEO compute backing's own window and its placement there, given back after the backing
    /// is unmapped. A render backing is placed in its context's window instead ([`RenderPool`]).
    window: Option<(mmu::WindowPlacement, Window)>,
}
impl super::queue::compute::reserve::Capacity for Pages {
    fn fits(&self, required: ComputeCapacity) -> bool {
        self.fits_capacity(required)
    }
    fn covers(&self, other: &Self) -> bool {
        match (self.layout, other.layout) {
            (PageLayout::Neo { blocks, .. }, PageLayout::Neo { blocks: other, .. }) => blocks >= other,
            (PageLayout::M5(geometry), PageLayout::M5(other)) =>
                geometry.block_bytes() == other.block_bytes() && geometry.blocks >= other.blocks,
            _ => false,
        }
    }
}

impl Pages {
    /// Compute backing in a window of its own, reserved before any page is allocated.
    /// EINPROGRESS while windows evicted for it are on their way out.
    fn new(alloc: &Allocator<'_>, blocks: usize, runs: RunLayout) -> Result<Self> {
        let size = TABLE_SIZE + blocks * FREE_LIST_BLOCK_SIZE;
        let window = Window::reserve(alloc.uat, size)?;
        // A scan may have taken the fresh window already: ask again.
        let placement = window.0.place().map_err(|_| EINPROGRESS)?;
        let backing = alloc.lower_in(
            window.range(),
            size,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_SHARED_RW,
            CpuMap::WriteCombined,
        )?;
        Self::from_backing(backing, blocks, runs, Some((placement, window)))
    }
    fn from_backing(mut backing: KernelObject, blocks: usize, runs: RunLayout,
        window: Option<(mmu::WindowPlacement, Window)>) -> Result<Self> {
        let base = backing.gpu_va();
        backing.initialize::<PoolTables>(0, |tables| tables.init(base, blocks, runs))?;
        Ok(Self {
            backing,
            layout: PageLayout::Neo { blocks, runs },
            charge: None,
            window,
        })
    }
    /// An eviction took this compute backing's window: it is freed, not kept.
    pub(crate) fn window_evicting(&self) -> bool {
        self.window.as_ref().is_some_and(|(_, window)| window.0.evicting())
    }
    /// The backing is in use (LRU stamp of its window).
    pub(crate) fn touch(&self) {
        if let Some((_, window)) = &self.window {
            window.0.touch();
        }
    }
    /// An eviction pass found this backing in use: it keeps its window.
    pub(crate) fn keep_window(&self) {
        if let Some((_, window)) = &self.window {
            window.0.keep();
        }
    }
    /// Fresh compute backing at the admitted capacity, built off-lock, in the
    /// capacity's family format.
    /// An M5 backing is charged to `client` when one is given (see [`Self::m5`]).
    pub(crate) fn for_compute(alloc: &Allocator<'_>, capacity: ComputeCapacity,
        client: Option<&Arc<crate::memacct::Client>>) -> Result<Self> {
        match capacity {
            ComputeCapacity::Blocks(blocks) => Self::compute_sized(alloc, blocks),
            ComputeCapacity::M5(geometry) => Self::compute_m5(alloc, geometry, client),
        }
    }
    fn compute_sized(alloc: &Allocator<'_>, blocks: usize) -> Result<Self> {
        if blocks < COMPUTE_BLOCKS || blocks > PAGE_LIST_SIZE / (FREE_LIST_BLOCK_PAGES as usize * 8) {
            return Err(EINVAL);
        }
        Self::new(alloc, blocks, RunLayout::Compute)
    }
    /// Fresh zeroed M5 compute backing, built without the device mutex. M5 keeps
    /// its directory, block list and initial eight render blocks in one retained
    /// allocation.
    fn compute_m5(alloc: &Allocator<'_>, required: Option<super::fw::m5::pool::PoolGeometry>,
        client: Option<&Arc<crate::memacct::Client>>) -> Result<Self> {
        use super::fw::m5::pool;
        let geometry = match required { Some(geometry) => geometry,
            None => pool::PoolGeometry::g17s(8).map_err(|_| EINVAL)?, };
        Self::m5(alloc, geometry, client)
    }
    /// M5 pool sizes follow the client's program records, up to the board's whole inventory,
    /// so the backing is admitted against `client`'s and the device's limits before it is
    /// allocated, as a user object of that size would be, and counted as that client's held
    /// memory instead of kernel memory. A refusal fails with ENOMEM.
    fn m5(alloc: &Allocator<'_>, geometry: super::fw::m5::pool::PoolGeometry,
        client: Option<&Arc<crate::memacct::Client>>) -> Result<Self> {
        let tables = geometry.directory_bytes.checked_add(geometry.freelist_bytes).ok_or(EOVERFLOW)?;
        let size = geometry.blocks.checked_mul(geometry.block_bytes())
            .and_then(|n| n.checked_add(tables)).ok_or(EOVERFLOW)?;
        let (backing, charge) = match client {
            Some(client) => {
                let commit = crate::memacct::LEDGER.admit(client, size as u64)?;
                let backing = client.charging(|| alloc.lower_user_charged(
                    size, mmu::UAT_PGSZ as u64, mmu::PROT_GPU_SHARED_RW,
                ))?;
                let charge = crate::memacct::Charge::user(commit, None);
                charge.set_held(true);
                (backing, Some(charge))
            }
            None => (alloc.lower(size, mmu::UAT_PGSZ as u64,
                mmu::PROT_GPU_SHARED_RW, CpuMap::WriteCombined)?, None),
        };
        let mut pages = Self { backing, layout: PageLayout::M5(geometry), charge, window: None };
        pages.populate_m5()?;
        Ok(pages)
    }
    fn populate_m5(&mut self) -> Result {
        use super::fw::m5::pool;
        let PageLayout::M5(geometry) = self.layout else { return Err(EINVAL); };
        let tables = geometry.directory_bytes.checked_add(geometry.freelist_bytes).ok_or(EOVERFLOW)?;
        let base = self.backing.gpu_va();
        let mut blocks = KVec::with_capacity(geometry.blocks, GFP_KERNEL)?;
        for index in 0..geometry.blocks {
            blocks.push(base + (tables + index * geometry.block_bytes()) as u64, GFP_KERNEL)?;
        }
        pool::encode_directory(geometry, &blocks,
            &mut self.backing.bytes_mut()[..geometry.directory_bytes]).map_err(|_| EINVAL)?;
        pool::encode_freelist(geometry, &blocks,
            &mut self.backing.bytes_mut()[geometry.directory_bytes..tables]).map_err(|_| EINVAL)?;
        Ok(())
    }
    fn reset_for_client(&mut self) -> Result {
        // Released storage may contain the previous client's private data.
        // Clear it before exposing an alias in a different client VM.
        self.backing.bytes_mut().fill(0);
        self.populate_m5()?;
        fence(Ordering::SeqCst);
        Ok(())
    }
    /// Aliases the backing into `vm`, whose client becomes its user: a charged backing's
    /// charge moves to that client (ENOMEM over its limit), so storage that another client
    /// released and this one reuses is no longer counted against the first.
    pub(crate) fn map_client(&mut self, vm: &mmu::Vm) -> Result<mmu::KernelMapping> {
        if let (Some(charge), Some(client)) = (self.charge.as_mut(), vm.memory_client()) {
            charge.transfer(client)?;
        }
        self.backing.map_alias(vm, self.page_list_va(), mmu::PROT_GPU_SHARED_RW)
    }
    fn fits(&self, required: Option<super::fw::m5::pool::PoolGeometry>) -> bool {
        match (self.layout, required) {
            (PageLayout::M5(current), Some(required)) =>
                current.block_bytes() == required.block_bytes() && current.blocks >= required.blocks,
            (_, None) => true,
            _ => false,
        }
    }
    /// Whether this backing holds `required`; backing of the other family never does.
    pub(crate) fn fits_capacity(&self, required: ComputeCapacity) -> bool {
        match (self.layout, required) {
            (PageLayout::Neo { blocks, .. }, ComputeCapacity::Blocks(required)) => blocks >= required,
            (PageLayout::M5(_), ComputeCapacity::M5(geometry)) => self.fits(geometry),
            _ => false,
        }
    }
    /// Writes the tables of fresh backing again, for reuse by the owner that gave this backing
    /// back. The caller has seen the firmware consume the pool's release.
    pub(crate) fn reset(&mut self) -> Result {
        match self.layout {
            PageLayout::Neo { blocks, runs } => {
                let base = self.backing.gpu_va();
                self.backing.initialize::<PoolTables>(0, |tables| tables.init(base, blocks, runs))?;
            }
            PageLayout::M5(_) => self.populate_m5()?,
        }
        fence(Ordering::SeqCst);
        Ok(())
    }
    fn is_m5(&self) -> bool { matches!(self.layout, PageLayout::M5(_)) }
    pub(crate) fn page_list_va(&self) -> u64 { self.backing.gpu_va() }
    fn run_list_va(&self) -> u64 {
        self.page_list_va() + match self.layout {
            PageLayout::Neo { .. } => PAGE_LIST_SIZE,
            PageLayout::M5(g) => g.directory_bytes,
        } as u64
    }
    fn m5_layout(&self, slot: u16) -> Result<super::fw::m5::pool::PoolLayout> {
        let PageLayout::M5(geometry) = self.layout else { return Err(EINVAL); };
        Ok(super::fw::m5::pool::PoolLayout { geometry, directory: self.page_list_va(),
            freelist: self.run_list_va(), hardware_id: u32::from(slot) })
    }
    /// The descriptor row of this backing installed at `slot`.
    pub(crate) fn descriptor(&self, slot: u16) -> Result<PoolDescriptor> {
        match self.layout {
            PageLayout::M5(_) => {
                let words = super::fw::m5::pool::initial_uma_descriptor(self.m5_layout(slot)?)
                    .map_err(|_| EINVAL)?;
                Ok(PoolDescriptor::M5 { slot, words })
            }
            PageLayout::Neo { blocks, .. } =>
                Ok(PoolDescriptor::Neo { slot, page_list: self.page_list_va(), blocks }),
        }
    }
    fn repopulate(&self) -> Result {
        let PageLayout::Neo { blocks, runs } = self.layout else { return Err(EINVAL); };
        let table = self.backing.pointer(0, TABLE_SIZE)?.cast::<u64>();
        PoolTables::for_each_word(
            self.page_list_va(),
            blocks,
            runs,
            |index, value| {
                // SAFETY: The page-aligned backing was validated for the complete
                // tables. The enumerator bounds every index inside those tables;
                // the owner has proven firmware release before this update.
                unsafe { table.add(index).write_volatile(value) };
            },
        )
    }
}


/// Pool-object identities are independent of recycled firmware IDs and VAs.
static RENDER_POOL_SERIAL: AtomicU64 = AtomicU64::new(0);

/// The USC backing of a render pool and its two aliases. Field order drops
/// both aliases before the backing.
pub(crate) struct RenderBacking {
    _client: mmu::KernelMapping,
    _global: Option<mmu::KernelMapping>,
    pages: Pages,
    /// A NEO backing's place in its context's window, given back once this backing, also a
    /// vacated one still to be dropped, is unmapped from it.
    placement: Option<mmu::WindowPlacement>,
}

impl RenderBacking {
    fn into_pages(self) -> Pages {
        let Self { _client, _global, pages, placement } = self;
        drop(_client);
        drop(_global);
        drop(placement);
        pages
    }
    /// Fresh populated backing in its context's `window`, built without the device mutex.
    /// EAGAIN once an eviction took the window.
    pub(crate) fn new(
        alloc: &Allocator<'_>,
        render_global: &mmu::Vm,
        client: &mmu::Vm,
        blocks: usize,
        window: &Window,
    ) -> Result<Self> {
        if blocks < RENDER_BLOCKS || blocks > PAGE_LIST_SIZE / (FREE_LIST_BLOCK_PAGES as usize * 8) {
            return Err(EINVAL);
        }
        let placement = window.0.place()?;
        let size = TABLE_SIZE + blocks * FREE_LIST_BLOCK_SIZE;
        let (backing, [global, client]) = alloc.lower_with_aliases(
            window.range(),
            size,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_SHARED_RW,
            CpuMap::WriteCombined,
            [render_global, client],
        )?;
        let pages = Pages::from_backing(backing, blocks, RunLayout::Render, None)?;
        Ok(Self {
            _client: client,
            _global: Some(global),
            pages,
            placement: Some(placement),
        })
    }
    /// Names `storage`, where this backing is installed, to eviction passes; `None` forgets it,
    /// as the backing leaves the storage.
    fn hold(&self, holder: Option<RenderHolder>) {
        if let Some(placement) = &self.placement {
            placement.hold_render(holder);
        }
    }
    /// Fresh M5 backing, aliased into the client VM only: M5 firmware uses
    /// the canonical and client mappings of these pages.
    fn m5(alloc: &Allocator<'_>, client: &mmu::Vm,
        geometry: super::fw::m5::pool::PoolGeometry) -> Result<Self> {
        let mut pages = Pages::m5(alloc, geometry, client.memory_client())?;
        let client = pages.map_client(client)?;
        Ok(Self { _client: client, _global: None, pages, placement: None })
    }
}

#[pin_data]
struct RenderStorage {
    #[pin]
    backing: Mutex<Option<RenderBacking>>,
    #[pin]
    spare: Mutex<Option<Pages>>,
    page_list: AtomicU64,
    /// Render commands between their SUBMIT and their drop ([`RenderClaim`]): while any, the
    /// backing is not vacated.
    claims: AtomicU32,
    /// Vacated backings not unmapped yet ([`VacatedRender`]), changed under `backing`. A NEO
    /// pool's window holds one backing, so a re-arm waits for them.
    unmapping: AtomicU64,
    /// Notified under `backing` as each vacated backing is unmapped.
    #[pin]
    unmapped: CondVar,
}
impl RenderStorage {
    fn new(backing: Option<RenderBacking>) -> Result<Arc<Self>> {
        let address = backing.as_ref().map_or(0, |backing| backing.pages.page_list_va());
        Arc::pin_init(try_pin_init!(Self {
            backing <- new_mutex!(backing, "G17 render pool backing"),
            spare <- new_mutex!(None, "G17 render pool spare"),
            page_list: AtomicU64::new(address),
            claims: AtomicU32::new(0),
            unmapping: AtomicU64::new(0),
            unmapped <- new_condvar!("G17 render pool unmapped"),
        }), GFP_KERNEL)
    }

    /// With `backing` (this storage's, locked) empty, waits until every backing vacated from it
    /// is unmapped, until `deadline` (EBUSY).
    fn wait_unmapped(&self, backing: &mut kernel::sync::MutexGuard<'_, Option<RenderBacking>>, deadline: u64) -> Result {
        while backing.is_none() && self.unmapping.load(Ordering::Relaxed) != 0 {
            let remaining = deadline.saturating_sub(super::now_ns());
            if remaining == 0 {
                // Counted for the capacity snapshot, as a refusal is.
                let _ = super::capacity::refused(super::capacity::Site::RenderUnmapWait);
                return Err(EBUSY);
            }
            let jiffies = kernel::time::msecs_to_jiffies((remaining.div_ceil(1_000_000) as u32).clamp(1, 50));
            if matches!(self.unmapped.wait_interruptible_timeout(backing, jiffies), CondVarTimeoutResult::Signal { .. }) {
                return Err(ERESTARTSYS);
            }
        }
        Ok(())
    }

    /// See [`RenderPool::vacate`].
    fn vacate(self: &Arc<Self>) -> Option<VacatedRender> {
        let mut backing = self.backing.lock();
        if self.claims.load(Ordering::Acquire) != 0 {
            return None;
        }
        let vacated = backing.take()?;
        // The window no longer names this storage: nothing it holds refers back to it.
        vacated.hold(None);
        self.page_list.store(0, Ordering::Release);
        self.unmapping.fetch_add(1, Ordering::Relaxed);
        Some(VacatedRender { backing: Some(vacated), storage: self.clone() })
    }
}

/// The render pool storage placed in a context's window, for eviction passes
/// ([`mmu::Uat::evicting_render_windows`]): named while a backing is installed there.
#[derive(Clone)]
pub(crate) struct RenderHolder {
    storage: Arc<RenderStorage>,
    slot: u16,
}

impl RenderHolder {
    /// The pool's identity slot, whose free-list lease must be released before a vacate.
    pub(crate) fn slot(&self) -> u16 {
        self.slot
    }
    /// A render command holds the pool.
    pub(crate) fn claimed(&self) -> bool {
        self.storage.claims.load(Ordering::Acquire) != 0
    }
    /// As [`RenderPool::vacate`].
    pub(crate) fn vacate(&self) -> Option<VacatedRender> {
        self.storage.vacate()
    }
}

/// A render pool's backing that [`RenderPool::vacate`] gave back, to drop outside the device
/// mutex. Dropping it unmaps the backing, then wakes a re-arm waiting for the pool's window.
pub(crate) struct VacatedRender {
    backing: Option<RenderBacking>,
    storage: Arc<RenderStorage>,
}

impl Drop for VacatedRender {
    fn drop(&mut self) {
        drop(self.backing.take());
        let _backing = self.storage.backing.lock();
        self.storage.unmapping.fetch_sub(1, Ordering::Relaxed);
        self.storage.unmapped.notify_all();
    }
}

/// Bound for a re-arm waiting for a vacated backing to leave its window: the pass that vacated
/// it drops it as soon as it leaves the device mutex.
const UNMAP_WAIT_NS: u64 = 1_000_000_000;

/// A render pool retained by a logical context and every graph referencing it.
/// Its backing can be given back while the pool's free-list release has been
/// consumed: when the client VM is evicted, or when its queue is idle and the
/// shared window is short. A fresh backing is installed before the pool is
/// staged again.
pub(crate) struct RenderPool {
    storage: Arc<RenderStorage>,
    /// Counts installed backings, so a re-armed backing is a new free-list
    /// owner even if its addresses repeat.
    epoch: AtomicU64,
    /// Residency of the client VM the backing is aliased into.
    client_residency: Option<Arc<mmu::ResidencyGate>>,
    /// The one VM (`mmu::Vm::id`) this pool's backing is aliased into.
    client_vm: u64,
    control: KernelObject,
    state: KernelObject,
    served: AtomicBool,
    serial: u64,
    id: RenderId,
    layout: PageLayout,
}

impl Drop for RenderPool {
    fn drop(&mut self) {
        // The window names the storage while a backing is installed: forget it, so the storage
        // goes with the pool.
        if let Some(backing) = self.storage.backing.lock().as_ref() {
            backing.hold(None);
        }
    }
}

/// One render command of a NEO context, from its SUBMIT, which re-arms a vacated pool, until the
/// command is dropped. While any is held, the pool's backing stays ([`RenderPool::vacate`]), so
/// publication only takes it, and no eviction takes the context's window: the one a vacant pool
/// is re-armed in, or a context's first pool is built in.
pub(crate) struct RenderClaim {
    pool: Option<Arc<RenderPool>>,
    window: Option<mmu::WindowPin>,
}

impl RenderClaim {
    /// A claim on the context's `window` alone: its first pool is built at publication.
    pub(crate) fn window(window: &Window) -> Self {
        Self { pool: None, window: Some(window.pin()) }
    }
    pub(crate) fn pool(&self) -> Option<&Arc<RenderPool>> {
        self.pool.as_ref()
    }
    /// Holds `window` instead of the one held so far.
    pub(crate) fn hold_window(&mut self, window: &Window) {
        self.window = Some(window.pin());
    }
}

impl Drop for RenderClaim {
    fn drop(&mut self) {
        if let Some(pool) = &self.pool {
            pool.storage.claims.fetch_sub(1, Ordering::AcqRel);
        }
    }
}

/// Keeps both a physical identity and its logical pool alive during use.
/// Drop the identity pin before releasing the retained pool reference.
pub(crate) struct PoolPin {
    _identity: RenderIdPin,
    _pool: Arc<RenderPool>,
}

impl RenderPool {
    /// The caller retains this guard across construction and all firmware use.
    pub(crate) fn pin_id(self: &Arc<Self>) -> Result<Option<PoolPin>> {
        let pin = self.id.pin(|| {
            self.epoch.fetch_add(1, Ordering::AcqRel);
            self.served.store(true, Ordering::Release);
        })?;
        Ok(pin.map(|pin| PoolPin { _identity: pin, _pool: self.clone() }))
    }

    /// Uses the identity in `reserved` when there is one
    /// ([`super::fw::Variant::render_id_at_create`]) and takes it only once the backing is
    /// placed, so a refused placement keeps it. Without one, the identity is taken first, so a
    /// refused identity places no backing.
    pub(super) fn new(
        alloc: &Allocator<'_>,
        ids: &Arc<RenderIds>,
        render_global: &mmu::Vm,
        client: &mmu::Vm,
        blocks: usize,
        reserved: Option<&Mutex<Option<RenderId>>>,
        window: &Window,
    ) -> Result<Self> {
        let fresh = match reserved {
            Some(reserved) if reserved.lock().is_some() => None,
            _ => Some(RenderId::new(ids)?),
        };
        let backing = RenderBacking::new(alloc, render_global, client, blocks, window)?;
        let id = match fresh.or_else(|| reserved.and_then(|reserved| reserved.lock().take())) {
            Some(id) => id,
            None => RenderId::new(ids)?,
        };
        Self::with_backing(alloc, id, client, backing)
    }

    /// Explicit initial geometry; allocation policy remains with the caller.
    /// M5 firmware uses the canonical and client mappings of these pages.
    pub(super) fn m5(alloc: &Allocator<'_>, id: RenderId, client: &mmu::Vm,
        geometry: super::fw::m5::pool::PoolGeometry) -> Result<Self> {
        if !alloc.uat.is_m5() { return Err(EINVAL); }
        // Logical metadata is cheap; physical backing is installed only once
        // preparation owns both an identity pin and admission capacity.
        let storage = id.storage().ok_or(EINVAL)?;
        let state = alloc.kernel(CONTROL_SIZE, mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_FW_SHARED_RW, CpuMap::WriteCombined)?;
        let control = alloc.kernel(CONTROL_SIZE, mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_FW_SHARED_RW, CpuMap::WriteCombined)?;
        let serial = RENDER_POOL_SERIAL.fetch_update(Ordering::Relaxed, Ordering::Relaxed,
            |value| value.checked_add(1)).map_err(|_| EOVERFLOW)? + 1;
        Ok(Self { storage, epoch: AtomicU64::new(0), client_residency: client.residency_gate(),
            client_vm: client.id(),
            control, state, served: AtomicBool::new(true), serial, id,
            layout: PageLayout::M5(geometry) })
    }

    fn with_backing(alloc: &Allocator<'_>, id: RenderId, client: &mmu::Vm,
        backing: RenderBacking) -> Result<Self> {
        let layout = backing.pages.layout;
        let address = backing.pages.page_list_va();
        let run_list_va = backing.pages.run_list_va();
        let state = alloc.kernel(
            CONTROL_SIZE,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_FW_SHARED_RW,
            CpuMap::WriteCombined,
        )?;
        let mut control = alloc.kernel(
            CONTROL_SIZE,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_FW_SHARED_RW,
            CpuMap::WriteCombined,
        )?;
        match layout {
            PageLayout::M5(_) => {
                super::fw::m5::pool::encode_g17s_render_state(backing.pages.m5_layout(id.slot())?,
                    state.gpu_va(), control.bytes_mut()).map_err(|_| EINVAL)?;
            }
            PageLayout::Neo { blocks, .. } => control.write(
                0,
                FreeListControl::render(
                    &FreeListArgs {
                        buffer_slot: u32::from(id.slot()),
                        class: FreeListClass::Two,
                        page_list_va: address,
                        run_list_va,
                        blocks: blocks as u32,
                        state_va: state.gpu_va(),
                    },
                    0,
                ),
            )?,
        }
        fence(Ordering::SeqCst);
        let serial = RENDER_POOL_SERIAL
            .fetch_update(Ordering::Relaxed, Ordering::Relaxed, |value| value.checked_add(1))
            .map_err(|_| EOVERFLOW)? + 1;
        let slot = id.slot();
        let storage = RenderStorage::new(Some(backing))?;
        if let Some(backing) = storage.backing.lock().as_ref() {
            backing.hold(Some(RenderHolder { storage: storage.clone(), slot }));
        }
        Ok(Self {
            storage,
            epoch: AtomicU64::new(0),
            client_residency: client.residency_gate(),
            client_vm: client.id(),
            control,
            state,
            served: AtomicBool::new(false),
            serial,
            id,
            layout,
        })
    }

    /// No backing is installed: the pool must be re-armed before staging.
    pub(crate) fn vacant(&self) -> bool {
        self.storage.page_list.load(Ordering::Acquire) == 0
    }
    pub(crate) fn needs_storage(&self) -> bool {
        self.vacant() && self.storage.spare.lock().is_none()
    }
    /// Pressure reclaim evicted the client VM, which is idle.
    pub(crate) fn client_evicted(&self) -> bool {
        self.client_residency.as_ref().is_some_and(|gate| gate.evicted())
    }
    /// Removes the backing. The caller holds the device mutex and observed this
    /// pool's free-list release consumed, so no firmware reference remains; the
    /// next staging requires a re-armed backing. The caller drops the result
    /// after releasing the device mutex.
    /// A claimed pool keeps its backing ([`RenderClaim`]).
    pub(crate) fn vacate(&self) -> Option<VacatedRender> {
        self.storage.vacate()
    }
    /// Claims the backing for a render command ([`RenderClaim`]), and holds `window`, the
    /// context's, if it has one. Taken under the backing lock, so a [`Self::vacate`] either
    /// finished before it, leaving the pool vacant for the caller to re-arm, or keeps the backing.
    pub(crate) fn claim(self: &Arc<Self>, window: Option<&Window>) -> RenderClaim {
        let _backing = self.storage.backing.lock();
        self.storage.claims.fetch_add(1, Ordering::AcqRel);
        RenderClaim { pool: Some(self.clone()), window: window.map(Window::pin) }
    }
    /// Installs fresh backing into the vacant pool whose `backing` lock the caller holds. The
    /// next staging rewrites the control header and descriptor row for it (its run-list address
    /// changes the free-list owner identity).
    fn install(&self, backing: &mut Option<RenderBacking>, fresh: RenderBacking) {
        let address = fresh.pages.page_list_va();
        fresh.hold(Some(RenderHolder { storage: self.storage.clone(), slot: self.id.slot() }));
        *backing = Some(fresh);
        self.epoch.fetch_add(1, Ordering::AcqRel);
        self.served.store(true, Ordering::Release);
        self.storage.page_list.store(address, Ordering::Release);
    }
    /// Keep released physical storage for the incoming owner, without keeping
    /// the old VM alias or assigning backing to every logical context. Its
    /// charge moves to the owner's client when the owner maps it
    /// ([`Pages::map_client`]).
    pub(crate) fn cache_reclaimed(&self, reclaimed: ReclaimedRenderId) {
        let pages = reclaimed.into_pages();
        let backing = self.storage.backing.lock();
        let mut spare = self.storage.spare.lock();
        let mut pages = pages;
        if backing.is_none() && spare.is_none()
            && pages.as_ref().is_some_and(|pages| pages.layout == self.layout) {
            *spare = pages.take();
        }
        drop(spare);
        drop(backing);
        drop(pages);
    }
    /// Re-arms a vacant pool with fresh backing built here, without the device
    /// mutex, in its context's live `window` (NEO). `client` is the VM of the context that owns
    /// this pool; EPERM for any other VM.
    pub(crate) fn ensure_backing(
        &self,
        alloc: &Allocator<'_>,
        render_global: &mmu::Vm,
        client: &mmu::Vm,
        window: Option<&Window>,
    ) -> Result {
        if client.id() != self.client_vm {
            return Err(EPERM);
        }
        let geometry = match self.layout {
            PageLayout::M5(geometry) => geometry,
            PageLayout::Neo { blocks, .. } => {
                let window = window.ok_or(EINVAL)?;
                // The window holds one backing: re-arm one caller at a time, once a backing
                // vacated from it is unmapped.
                let mut backing = self.storage.backing.lock();
                self.storage.wait_unmapped(&mut backing, super::now_ns().saturating_add(UNMAP_WAIT_NS))?;
                if backing.is_none() {
                    let fresh = RenderBacking::new(alloc, render_global, client, blocks, window)?;
                    self.install(&mut backing, fresh);
                }
                return Ok(());
            }
        };
        let mut backing = self.storage.backing.lock();
        if backing.is_some() { return Ok(()); }
        let spare = self.storage.spare.lock().take();
        let fresh = if let Some(mut pages) = spare {
            pages.reset_for_client()?;
            let alias = pages.map_client(client)?;
            RenderBacking { _client: alias, _global: None, pages, placement: None }
        } else {
            RenderBacking::m5(alloc, client, geometry)?
        };
        self.install(&mut backing, fresh);
        Ok(())
    }

    pub(crate) fn serial(&self) -> u64 {
        self.serial
    }
    pub(crate) fn epoch(&self) -> u64 {
        self.epoch.load(Ordering::Acquire)
    }
    pub(crate) fn id(&self) -> u16 {
        self.id.slot()
    }
    pub(crate) fn control_va(&self) -> u64 {
        self.control.gpu_va()
    }
    /// Zero while vacant.
    pub(crate) fn page_list_va(&self) -> u64 {
        self.storage.page_list.load(Ordering::Acquire)
    }
    pub(crate) fn run_list_va(&self) -> u64 {
        self.page_list_va() + match self.layout {
            PageLayout::Neo { .. } => PAGE_LIST_SIZE,
            PageLayout::M5(g) => g.directory_bytes,
        } as u64
    }
    pub(crate) fn end_va(&self) -> u64 {
        self.run_list_va() + match self.layout {
            PageLayout::Neo { blocks, .. } => blocks * size_of::<super::fw::initdata::FreeListRunSlot>(),
            PageLayout::M5(g) => g.blocks * 8,
        } as u64
    }

    /// Fresh pools are already populated. Reuse requires the previous release
    /// to have been consumed; command completion alone does not establish it.
    pub(crate) fn repopulate(&self) -> Result {
        if !self.served.swap(true, Ordering::AcqRel) {
            return Ok(());
        }
        let submitted = self.state.dword(0)?.load(Ordering::Relaxed);
        let blocks = match self.layout {
            PageLayout::Neo { blocks, .. } => blocks,
            PageLayout::M5(_) => {
                let backing = self.storage.backing.lock();
                let pages = &backing.as_ref().ok_or(EAGAIN)?.pages;
                if pages.page_list_va() != self.page_list_va() { return Err(EIO); }
                let mut bytes = [0; super::fw::m5::pool::STATE_BYTES];
                super::fw::m5::pool::encode_g17s_render_state(pages.m5_layout(self.id())?,
                    self.state.gpu_va(), &mut bytes).map_err(|_| EINVAL)?;
                let completed_at = super::fw::m5::pool::completed_offset();
                bytes[completed_at..completed_at + 8]
                    .copy_from_slice(&submitted.to_le_bytes());
                let raw = self.control.pointer(0, bytes.len())?;
                for (index, byte) in bytes.into_iter().enumerate() {
                    // SAFETY: The whole retained range was checked and the caller
                    // observed final release before installing fresh pool backing.
                    unsafe { raw.add(index).write_volatile(byte) };
                }
                fence(Ordering::SeqCst);
                return Ok(());
            }
        };
        let header = FreeListControl::render(
            &FreeListArgs {
                buffer_slot: u32::from(self.id()),
                class: FreeListClass::Two,
                page_list_va: self.page_list_va(),
                run_list_va: self.run_list_va(),
                blocks: blocks as u32,
                state_va: self.state.gpu_va(),
            },
            submitted,
        );
        let mut image = KVVec::from_elem(0u64, CONTROL_SIZE / 8, GFP_KERNEL)?;
        // SAFETY: `image` owns a zeroed control page, is large enough for the
        // header, and every header byte is initialized integer data.
        unsafe {
            image
                .as_mut_ptr()
                .cast::<FreeListControl>()
                .write_unaligned(header)
        };
        let control = self.control.pointer(0, CONTROL_SIZE)?.cast::<u64>();
        let backing = self.storage.backing.lock();
        let pages = &backing.as_ref().ok_or(EAGAIN)?.pages;
        if pages.page_list_va() != self.page_list_va() {
            return Err(EIO);
        }
        pages.repopulate()?;
        for (index, value) in image.iter().enumerate() {
            // SAFETY: The entire retained page was checked before any store;
            // the allocation is page-aligned and release excludes the firmware.
            unsafe { control.add(index).write_volatile(*value) };
        }
        fence(Ordering::SeqCst);
        Ok(())
    }

    /// Submitted is host-owned and aligned. Completed is the packed firmware
    /// counter, so retain the byte accesses required by that interface.
    pub(crate) fn counters(&self) -> Result<[u64; 2]> {
        let submitted = self.state.dword(0)?.load(Ordering::Relaxed);
        let offset = if self.is_m5() { super::fw::m5::pool::completed_offset() }
            else { FreeListControl::COMPLETED };
        let completed = self.control.pointer(offset, 8)?;
        let mut bytes = [0; 8];
        for (index, byte) in bytes.iter_mut().enumerate() {
            // SAFETY: The checked eight-byte range stays mapped; byte accesses
            // permit the unaligned counter without widening shared accesses.
            *byte = unsafe { completed.add(index).read_volatile() };
        }
        Ok([submitted, u64::from_le_bytes(bytes)])
    }

    pub(crate) fn fits(&self, geometry: Option<super::fw::m5::pool::PoolGeometry>) -> bool {
        match (self.layout, geometry) {
            (PageLayout::M5(current), Some(required)) =>
                current.block_bytes() == required.block_bytes() && current.blocks >= required.blocks,
            (PageLayout::Neo { .. }, None) => true,
            _ => false,
        }
    }

    pub(crate) fn is_m5(&self) -> bool { matches!(self.layout, PageLayout::M5(_)) }

    fn m5_state(&self) -> Result<super::fw::m5::pool::PoolState> {
        if !self.is_m5() { return Err(EINVAL); }
        let mut state = super::fw::m5::pool::PoolState([0; super::fw::m5::pool::STATE_BYTES]);
        let raw = self.control.pointer(0, state.0.len())?;
        fence(Ordering::Acquire);
        for (index, byte) in state.0.iter_mut().enumerate() {
            // SAFETY: The entire retained header range was checked above.
            *byte = unsafe { raw.add(index).read_volatile() };
        }
        Ok(state)
    }

    pub(crate) fn m5_descriptor(&self) -> Result<[u64; 8]> { Ok(self.m5_state()?.descriptor()) }

    pub(crate) fn store_m5_descriptor(&self, words: [u64; 8]) -> Result {
        let mut state = self.m5_state()?;
        if !state.matches(&words) { return Err(EIO); }
        state.restore(words);
        for offset in super::fw::m5::pool::SAVED_FIELDS {
            let raw = self.control.pointer(offset, 4)?;
            for index in 0..4 {
                // SAFETY: Each mutable field was checked; the caller owns the
                // retired descriptor, and immutable header bytes stay intact.
                unsafe { raw.add(index).write_volatile(state.0[offset + index]) };
            }
        }
        fence(Ordering::SeqCst);
        Ok(())
    }

    /// Snapshot the unaligned shared fields before loading their descriptor.
    pub(crate) fn page_pool_state(&self) -> Result<PagePoolState> {
        let raw = self.control.pointer(0x14, 0x1c)?;
        fence(Ordering::Acquire);
        let read = |offset: usize, count: usize| -> u64 {
            let mut bytes = [0; 8];
            for (index, byte) in bytes.iter_mut().take(count).enumerate() {
                // SAFETY: The complete 0x14..0x30 span was checked. These fixed
                // field ranges lie inside it; byte loads permit unaligned words.
                *byte = unsafe { raw.add(offset + index).read_volatile() };
            }
            u64::from_le_bytes(bytes)
        };
        Ok(PagePoolState {
            page_list_va: read(0, 8),
            unk_1c: read(8, 4) as u32,
            unk_20: read(12, 4) as u32,
            unk_24: read(16, 4) as u32,
            unk_28: read(20, 4) as u32,
            page_count: read(24, 4) as u32,
        })
    }

    /// Save mutable descriptor state only after both engines and free-list
    /// references retire, before the physical slot changes owners.
    pub(crate) fn store_page_pool_state(&self, state: PagePoolState) -> Result {
        let raw = self.control.pointer(0x20, 0x10)?;
        for (word, value) in [state.unk_20, state.unk_24, state.unk_28, state.page_count]
            .into_iter()
            .enumerate()
        {
            for (index, byte) in value.to_le_bytes().into_iter().enumerate() {
                // SAFETY: The entire mutable range was checked, and each
                // enumerated byte lies inside it. Caller owns the retired pool.
                unsafe { raw.add(word * 4 + index).write_volatile(byte) };
            }
        }
        fence(Ordering::SeqCst);
        Ok(())
    }

    /// Prepares the counter before any producer is written. Commit belongs to
    /// the publication transaction; dropping this plan does not reserve work.
    pub(crate) fn prepare_submission(&self, commands: u32) -> Result<Submitted<'_>> {
        if commands > 2 {
            return Err(EINVAL);
        }
        let counter = self.state.dword(0)?;
        Ok(Submitted {
            counter,
            next: counter
                .load(Ordering::Relaxed)
                .wrapping_add(u64::from(commands)),
        })
    }
}

/// One checked, infallible counter update in a submission transaction.
pub(crate) struct Submitted<'a> {
    counter: &'a AtomicU64,
    next: u64,
}
impl Submitted<'_> {
    pub(crate) fn commit(self) {
        self.counter.store(self.next, Ordering::Relaxed);
        fence(Ordering::SeqCst);
    }
}

/// A pool owned by one physical compute queue, with fixed QID-derived slot.
/// Idle retained queues may give their USC backing back (`pages` is `None`)
/// once the firmware consumed the pool's release; the control and state
/// objects the queue record names stay until processor stop.
///
/// A backing serves one VM: its blocks hold the stack and scratch memory of
/// that VM's work, so a view of it in another VM is refused
/// ([`Self::map_client`]). Another VM gets the queue only after the backing
/// was given back and fresh, zeroed backing installed ([`Self::rearm`]).
/// The control and state objects of a compute pool, allocated before a QID is reserved for it.
pub(crate) struct PoolObjects {
    control: KernelObject,
    state: KernelObject,
}
impl PoolObjects {
    pub(crate) fn new(alloc: &Allocator<'_>) -> Result<Self> {
        let object = || alloc.kernel(
            CONTROL_SIZE,
            mmu::UAT_PGSZ as u64,
            mmu::PROT_GPU_FW_SHARED_RW,
            CpuMap::WriteCombined,
        );
        Ok(Self { control: object()?, state: object()? })
    }
}

pub(crate) struct ComputePool {
    pages: Option<Pages>,
    /// The VM (`mmu::Vm::id`) the backing serves, from its first client view
    /// until it is given back; zero while no client has had a view of it.
    client_vm: u64,
    control: KernelObject,
    state: KernelObject,
    id: u16,
    m5: bool,
}
impl ComputePool {
    /// Capacity check for admission and growth.
    pub(crate) fn fits_capacity(&self, required: ComputeCapacity) -> bool {
        self.pages.as_ref().is_some_and(|pages| pages.fits_capacity(required))
    }

    /// Binds `objects` and `pages` to the pool slot of `qid`: stores only.
    pub(crate) fn prepare(objects: &mut PoolObjects, qid: u8, pages: &Pages) -> Result {
        if qid > super::fw::kick::QID_MAX { return Err(EINVAL); }
        Self::initialize_control(&mut objects.control, pages, Self::slot(qid), objects.state.gpu_va(), [0; 8])?;
        fence(Ordering::SeqCst);
        Ok(())
    }

    pub(crate) fn bind(objects: PoolObjects, qid: u8, pages: Pages, client_vm: u64) -> Self {
        let PoolObjects { control, state } = objects;
        let m5 = pages.is_m5();
        Self { pages: Some(pages), client_vm, control, state, id: Self::slot(qid), m5 }
    }
    /// The pool slot (buffer slot) of `qid`'s pool.
    pub(crate) fn slot(qid: u8) -> u16 {
        u16::from(qid) + 1
    }
    fn initialize_control(control: &mut KernelObject, pages: &Pages, id: u16,
        submitted: u64, completed: [u8; 8]) -> Result {
        match pages.layout {
            PageLayout::M5(_) => {
                use super::fw::m5::pool;
                pool::encode_g17s_compute_state(pages.m5_layout(id)?, submitted,
                    &mut control.bytes_mut()[..pool::STATE_BYTES]).map_err(|_| EINVAL)?;
                let completed_at = pool::completed_offset();
                control.bytes_mut()[completed_at..completed_at + 8].copy_from_slice(&completed);
                Ok(())
            }
            PageLayout::Neo { blocks, .. } => {
                let mut header = FreeListControl::compute(&FreeListArgs {
                    buffer_slot: u32::from(id), class: FreeListClass::One,
                    page_list_va: pages.page_list_va(), run_list_va: pages.run_list_va(),
                    blocks: blocks as u32, state_va: submitted,
                });
                header.unk_54[..8].copy_from_slice(&completed);
                control.write(0, header)
            }
        }
    }
    pub(crate) fn descriptor(&self) -> Result<PoolDescriptor> {
        self.pages.as_ref().ok_or(EAGAIN)?.descriptor(self.id)
    }
    fn completed_bytes(&self) -> Result<[u8; 8]> {
        let offset = if self.m5 { super::fw::m5::pool::completed_offset() } else { FreeListControl::COMPLETED };
        let pointer = self.control.pointer(offset, 8)?;
        let mut bytes = [0; 8];
        for (index, byte) in bytes.iter_mut().enumerate() {
            // SAFETY: The checked packed counter remains mapped. Firmware may
            // update it; callers use it only with the queue's completion proof.
            *byte = unsafe { pointer.add(index).read_volatile() };
        }
        Ok(bytes)
    }
    pub(crate) fn id(&self) -> u16 {
        self.id
    }
    pub(crate) fn control_va(&self) -> u64 {
        self.control.gpu_va()
    }
    pub(crate) fn fits(&self, required: Option<super::fw::m5::pool::PoolGeometry>) -> bool {
        self.pages.as_ref().is_some_and(|pages| pages.fits(required))
    }
    pub(crate) fn populated(&self) -> bool {
        self.pages.is_some()
    }
    /// The pages are in use (LRU stamp of their window).
    pub(crate) fn touch(&self) {
        if let Some(pages) = &self.pages {
            pages.touch();
        }
    }
    /// An eviction took the window of the pages ([`Pages::window_evicting`]).
    pub(crate) fn pages_evicting(&self) -> bool {
        self.pages.as_ref().is_some_and(Pages::window_evicting)
    }
    /// See [`Pages::keep_window`].
    pub(crate) fn keep_window(&self) {
        if let Some(pages) = &self.pages {
            pages.keep_window();
        }
    }
    /// Whether a view of the backing may be given to `vm`.
    pub(crate) fn serves(&self, vm: &mmu::Vm) -> bool {
        self.client_vm == 0 || self.client_vm == vm.id()
    }
    /// The release record for this pool's buffer slot under the free-list
    /// generation the queue last published.
    pub(crate) fn release_record(&self, generation: u64) -> super::fw::channels::FreeListRelease {
        super::fw::channels::FreeListRelease::new(generation, u32::from(self.id))
    }
    /// The caller has observed the firmware consume this pool's release and
    /// frees the returned backing after releasing the device mutex.
    pub(crate) fn take_pages(&mut self) -> Option<Pages> {
        self.client_vm = 0;
        self.pages.take()
    }
    /// Rewrites the shared control header for fresh backing. The caller then
    /// rewrites the page-pool descriptor row before the queue is kicked again.
    /// As render repopulation does, the firmware-completed counter is carried
    /// over so it stays consistent with the host submitted counter in `state`.
    /// Takes `pages` only once they are written in: on failure they stay with the caller.
    pub(crate) fn rearm(&mut self, pages: &mut Option<Pages>) -> Result {
        if self.pages.is_some() {
            return Err(EBUSY);
        }
        self.write_pages(pages.as_ref().ok_or(EINVAL)?)?;
        self.pages = pages.take();
        if let Some(pages) = &self.pages {
            pages.touch();
        }
        Ok(())
    }
    /// Preserve both sets of pages on failure. The caller owns the consumed
    /// release and returns old pages for destruction outside the device mutex.
    /// The grown backing's alias is in the VM the old backing served, which it
    /// keeps serving.
    pub(crate) fn replace_pages(&mut self, pages: &mut Option<Pages>) -> Result {
        self.write_pages(pages.as_ref().ok_or(EINVAL)?)?;
        core::mem::swap(&mut self.pages, pages);
        Ok(())
    }
    fn write_pages(&mut self, pages: &Pages) -> Result {
        if pages.is_m5() != self.m5 { return Err(EINVAL); }
        let completed = self.completed_bytes()?;
        Self::initialize_control(&mut self.control, pages, self.id, self.state.gpu_va(), completed)?;
        fence(Ordering::SeqCst);
        Ok(())
    }

    /// EPERM for a VM other than the one the backing serves.
    pub(crate) fn map_client(&mut self, vm: &mmu::Vm) -> Result<mmu::KernelMapping> {
        if !self.serves(vm) {
            return Err(EPERM);
        }
        let alias = self.pages.as_mut().ok_or(EAGAIN)?.map_client(vm)?;
        self.client_vm = vm.id();
        Ok(alias)
    }
    pub(crate) fn reserve_submission(&self) -> Result<u64> {
        let counter = self.state.dword(0)?;
        let next = counter
            .load(Ordering::Relaxed)
            .checked_add(1)
            .ok_or(EOVERFLOW)?;
        counter.store(next, Ordering::Relaxed);
        fence(Ordering::SeqCst);
        Ok(next)
    }
    /// The caller has proved no pointer from this submission was published.
    pub(crate) fn cancel_unpublished(&self, target: u64) -> Result {
        let counter = self.state.dword(0)?;
        if target == 0 || counter.load(Ordering::Acquire) != target {
            return Err(EINVAL);
        }
        counter.store(target - 1, Ordering::Relaxed);
        fence(Ordering::SeqCst);
        Ok(())
    }
}

/// Registration identity held by a free-list lease. The cookie is the end of
/// the run list; it remains stable while overlapping command pairs share it.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) struct Owner {
    /// Identifies the host pool object even when every firmware address recycles.
    pub(crate) serial: u64,
    /// Identifies the pool's installed backing (render pools are re-armed).
    pub(crate) epoch: u64,
    pub(crate) buffer_slot: u32,
    pub(crate) control_va: u64,
    pub(crate) ring_va: u64,
    pub(crate) cookie: u64,
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum LeasePhase {
    /// Active and/or preparing. `references == commands + preparing` with
    /// `commands >= 2 * preparing`. When `references == 0`, `published` is
    /// true and a final `FreeListRelease` is pending.
    Ready,
    /// No reference since the given time. The registration stays live so that
    /// the owner's next render reuses it without a control-ring release; the
    /// release becomes pending when the linger ends.
    Lingering(u64),
    ReleaseSent(u32),
    Released,
}

/// How long an idle registration of an open owner may stay live: the
/// firmware's effort idle hold.
pub(crate) const LINGER_NS: u64 = 16_000_000;

/// References to one prepopulated owner: preparation and two engine commands
/// per render. Published releases do not gate reacquisition; their consumption
/// witnesses are carried into the successor.
#[derive(Copy, Clone, Debug)]
pub(crate) struct Lease {
    owner: Owner,
    generation: u64,
    references: u32,
    commands: u32,
    preparing: u32,
    published: bool,
    phase: LeasePhase,
    previous_release: Option<u32>,
}

impl Lease {
    /// Acquires an unchanged overlapping owner, or an owner whose previous
    /// release was sent. A changed owner additionally requires caller-side
    /// proof of old-pool release before its backing can be repopulated.
    pub(crate) fn acquire(previous: Option<&Self>, owner: Owner) -> Result<Self> {
        let Some(previous) = previous else {
            return Ok(Self {
                owner,
                generation: 0,
                references: 3,
                commands: 2,
                preparing: 1,
                published: false,
                phase: LeasePhase::Ready,
                previous_release: None,
            });
        };
        if previous.owner.buffer_slot != owner.buffer_slot {
            return Err(EINVAL);
        }
        let generation = previous.generation.checked_add(1).ok_or(EOVERFLOW)?;
        let same_owner = previous.owner == owner;
        // A lingering registration was never released: it continues like an
        // overlap of the owner's previous render.
        let overlapping = same_owner
            && match previous.phase {
                LeasePhase::Ready => previous.references >= 2 && previous.commands >= 2,
                LeasePhase::Lingering(_) => true,
                _ => false,
            };
        let reacquire = previous.reacquirable();
        if !overlapping && !reacquire {
            return Err(EBUSY);
        }
        let references = previous.references.checked_add(3).ok_or(EOVERFLOW)?;
        let commands = previous.commands.checked_add(2).ok_or(EOVERFLOW)?;
        let preparing = previous.preparing.checked_add(1).ok_or(EOVERFLOW)?;
        Ok(Self {
            owner,
            generation: if overlapping {
                previous.generation
            } else {
                generation
            },
            references,
            commands,
            preparing,
            published: overlapping && previous.published,
            phase: LeasePhase::Ready,
            previous_release: previous.release_witness(),
        })
    }

    pub(crate) fn owner(&self) -> Owner {
        self.owner
    }
    pub(crate) fn generation(&self) -> u64 {
        self.generation
    }
    pub(crate) fn reacquirable(&self) -> bool {
        matches!(
            self.phase,
            LeasePhase::ReleaseSent(_) | LeasePhase::Released
        ) && self.references == 0
            && self.commands == 0
            && self.preparing == 0
    }
    pub(crate) fn released(&self) -> bool {
        self.phase == LeasePhase::Released
            && self.previous_release.is_none()
            && self.references == 0
            && self.commands == 0
            && self.preparing == 0
    }
    pub(crate) fn release_witness(&self) -> Option<u32> {
        match self.phase {
            LeasePhase::ReleaseSent(cursor) => Some(cursor),
            _ => self.previous_release,
        }
    }

    /// Publication retires preparation independently of the command references.
    pub(crate) fn retire_prepare(&mut self) -> Result {
        let reserved_refs = self.preparing.checked_mul(3).ok_or(EINVAL)?;
        let reserved_cmds = self.preparing.checked_mul(2).ok_or(EINVAL)?;
        if self.phase != LeasePhase::Ready
            || self.preparing == 0
            || self.references < reserved_refs
            || self.commands < reserved_cmds
        {
            return Err(EINVAL);
        }
        self.preparing -= 1;
        self.references -= 1;
        self.published = true;
        Ok(())
    }
    /// Rolls back one unpublished `acquire()` without disturbing sibling
    /// completions or observed release witnesses that occurred meanwhile.
    /// If the rolled-back preparation held the last reference on an already
    /// published generation, its final release becomes pending.
    pub(crate) fn cancel_prepare(
        &mut self,
    ) -> Result<Option<super::fw::channels::FreeListRelease>> {
        let reserved_refs = self.preparing.checked_mul(3).ok_or(EINVAL)?;
        let reserved_cmds = self.preparing.checked_mul(2).ok_or(EINVAL)?;
        if self.phase != LeasePhase::Ready
            || self.preparing == 0
            || self.references < reserved_refs
            || self.commands < reserved_cmds
        {
            return Err(EINVAL);
        }
        self.preparing -= 1;
        self.references -= 3;
        self.commands -= 2;
        if self.references == 0 && !self.published {
            self.phase = match self.previous_release.take() {
                Some(cursor) => LeasePhase::ReleaseSent(cursor),
                None => LeasePhase::Released,
            };
        }
        Ok(self.pending_release())
    }
    /// Fixed prepopulated pools never submit an asynchronous growth request.
    /// An incoming growth completion therefore cannot name a live request.
    pub(crate) fn complete_grow(
        &mut self,
        _event: super::fw::channels::FreeListCompletion,
    ) -> Result {
        Err(EIO)
    }
    /// Both engines have retired this render's exact retained submission.
    /// With `linger`, a registration left without references stays live
    /// instead of making its final release pending.
    pub(crate) fn complete_render(
        &mut self,
        linger: bool,
    ) -> Result<Option<super::fw::channels::FreeListRelease>> {
        let reserved_refs = self.preparing.checked_mul(3).ok_or(EINVAL)?;
        let reserved_cmds = self.preparing.checked_mul(2).ok_or(EINVAL)?;
        if self.phase != LeasePhase::Ready
            || !self.published
            || self.references < reserved_refs.saturating_add(2)
            || self.commands < reserved_cmds.saturating_add(2)
        {
            return Err(EINVAL);
        }
        self.references -= 2;
        self.commands -= 2;
        if self.references == 0 && linger {
            self.phase = LeasePhase::Lingering(super::now_ns().max(1));
        }
        Ok(self.pending_release())
    }
    /// The time since which an idle registration lingers, if it does.
    pub(crate) fn lingering(&self) -> Option<u64> {
        match self.phase {
            LeasePhase::Lingering(since) => Some(since),
            _ => None,
        }
    }
    /// Ends a linger; the final release becomes pending.
    pub(crate) fn end_linger(&mut self) {
        if matches!(self.phase, LeasePhase::Lingering(_)) {
            self.phase = LeasePhase::Ready;
        }
    }
    pub(crate) fn pending_release(&self) -> Option<super::fw::channels::FreeListRelease> {
        (self.phase == LeasePhase::Ready && self.references == 0 && self.published).then(|| {
            super::fw::channels::FreeListRelease::new(self.generation, self.owner.buffer_slot)
        })
    }
    /// Records the producer-after cursor once the final release was published.
    pub(crate) fn mark_release_sent(&mut self, cursor: u32) -> Result {
        if self.pending_release().is_none() || cursor >= super::fw::channels::DEVICE_CONTROL_SLOTS {
            return Err(EINVAL);
        }
        self.phase = LeasePhase::ReleaseSent(cursor);
        Ok(())
    }

    /// Observes all older release records passed by one consumer snapshot.
    /// A sent release whose consumption [`Self::observe_releases`] has yet to witness.
    pub(crate) fn awaits_release(&self) -> bool {
        self.previous_release.is_some() || matches!(self.phase, LeasePhase::ReleaseSent(_))
    }

    pub(crate) fn observe_releases(&mut self, consumer: u32, producer: u32) -> Result {
        if let Some(cursor) = self.previous_release {
            if control_consumed(consumer, producer, cursor)? {
                self.previous_release = None;
            }
        }
        if let LeasePhase::ReleaseSent(cursor) = self.phase {
            if control_consumed(consumer, producer, cursor)? {
                self.phase = LeasePhase::Released;
            }
        }
        Ok(())
    }
}

/// A publication is retired once its producer-after cursor leaves the
/// current `(consumer, producer]` interval, including wrapped intervals.
pub(crate) fn control_consumed(consumer: u32, producer: u32, cursor: u32) -> Result<bool> {
    let slots = super::fw::channels::DEVICE_CONTROL_SLOTS;
    if consumer >= slots || producer >= slots || cursor >= slots {
        return Err(EIO);
    }
    let pending = producer.wrapping_sub(consumer) & (slots - 1);
    let ahead = cursor.wrapping_sub(consumer) & (slots - 1);
    Ok(ahead == 0 || ahead > pending)
}

impl RenderIds {
    pub(crate) fn used(&self) -> u32 {
        self.used[0].load(Ordering::Acquire).count_ones()
            + (self.used[1].load(Ordering::Acquire) & !(1u64 << 63)).count_ones()
    }
}

#[kunit_tests(asahi_g17_render_id_capacity)]
mod capacity_tests {
    use super::*;

    /// Each split of the lower dynamic range keeps the band for the queue-identity objects and room
    /// for base render pool windows beside it, for GPU shapes that use it.
    #[test]
    fn a_rearm_waits_for_a_vacated_backing_to_leave_its_window() -> Result {
        let storage = RenderStorage::new(None)?;
        // Nothing vacated: the window is free.
        storage.wait_unmapped(&mut storage.backing.lock(), crate::g17::now_ns())?;
        // A vacated backing not unmapped yet holds the window: the wait runs out.
        storage.unmapping.fetch_add(1, Ordering::Relaxed);
        let vacated = VacatedRender { backing: None, storage: storage.clone() };
        let deadline = crate::g17::now_ns() + 20_000_000;
        assert_eq!(storage.wait_unmapped(&mut storage.backing.lock(), deadline), Err(EBUSY));
        // Unmapped: free at once.
        drop(vacated);
        assert_eq!(storage.unmapping.load(Ordering::Relaxed), 0);
        storage.wait_unmapped(&mut storage.backing.lock(), crate::g17::now_ns())?;
        Ok(())
    }

    #[test]
    fn lower_split_keeps_room_for_windows() {
        use crate::hw::t8140::dynamic::{LOWER, WIDE_LOWER};
        // (range, QID floor, active cores, clusters, operand state bytes, band bytes, base windows)
        for (range, floor, cores, clusters, operand, band, windows) in [
            (LOWER, 32, 20, 2, 0x44000, 124_125_184, 40),
            (LOWER, 0, 20, 2, 0x44000, 159_252_480, 39),
            (WIDE_LOWER, 0, 6, 1, 0x14000, 143_917_056, 67),
            (WIDE_LOWER, 32, 40, 4, 0x80000, 135_430_144, 25),
        ] {
            let bytes = range.end - range.start;
            let split = split_lower(bytes, floor, cores, clusters, operand).unwrap();
            assert_eq!(split, LowerSplit { fixed_bytes: band, windows });
            let blocks = super::super::fw::render_rt::base_blocks(cores, clusters).unwrap();
            let window = (TABLE_SIZE + blocks * FREE_LIST_BLOCK_SIZE + mmu::UAT_PGSZ) as u64;
            assert!(split.windows * window + split.fixed_bytes <= bytes);
            assert!((split.windows + 1) * window + split.fixed_bytes > bytes);
        }
        // A range without room for one window beside the band refuses the probe.
        assert_eq!(split_lower(64 << 20, 32, 20, 2, 0x44000), Err(ENOSPC));
        // An M4 Pro owner: four 64-descriptor rings (1 MiB each) and a kit.
        assert_eq!(owner_lower_bytes(0x44000), 4_784_128);
    }

    #[test]
    fn rejected_pool_construction_returns_all_render_ids() {
        let ids = RenderIds::new().unwrap();
        for _ in 0..8 {
            let mut pools = KVec::with_capacity(127, GFP_KERNEL).unwrap();
            for _ in 0..127 {
                pools.push(RenderId::new(&ids).unwrap(), GFP_KERNEL).unwrap();
            }
            assert_eq!(ids.used(), 127);
            assert!(matches!(RenderId::new(&ids), Err(ENOSPC)));
            drop(pools);
            assert_eq!(ids.used(), 0);
        }
    }

    #[test]
    fn fixed_render_id_drop_wakes_queue_waiters_and_cancel_avoids_self_wake() {
        let waiters = crate::g17::availability::Availability::new().unwrap();
        let ids = RenderIds::with_waiters(Some(waiters.clone())).unwrap();
        let mut pools = KVec::with_capacity(127, GFP_KERNEL).unwrap();
        for _ in 0..127 {
            assert!(ids.has_room());
            pools.push(RenderId::new(&ids).unwrap(), GFP_KERNEL).unwrap();
        }
        assert!(!ids.has_room());
        let observed = waiters.observe();
        assert!(matches!(RenderId::new(&ids), Err(ENOSPC)));
        assert_eq!(waiters.observe(), observed);

        drop(pools.pop());
        assert!(ids.has_room());
        let after_drop = waiters.observe();
        assert_ne!(after_drop, observed);

        let peer = waiters.observe();
        let id = RenderId::new(&ids).unwrap();
        let next = id.cancel(after_drop);
        assert_eq!(next, waiters.observe());
        assert_ne!(waiters.observe(), peer);
        drop(pools);
    }

    fn owner(slot: u32, serial: u64) -> Owner {
        Owner {
            serial,
            epoch: 1,
            buffer_slot: slot,
            control_va: 0x1000,
            ring_va: 0x2000,
            cookie: 0x3000,
        }
    }

    #[test]
    fn sibling_render_completes_while_direct_prepare_is_lent() {
        let owner = owner(129, 1);
        let mut lease = Lease::acquire(None, owner).unwrap();
        // An unactivated preparation cannot complete as a render.
        assert!(matches!(lease.complete_render(false), Err(EINVAL)));
        lease.retire_prepare().unwrap();

        // Sibling pair lends the same pool off-lock.
        lease = Lease::acquire(Some(&lease), owner).unwrap();
        assert_eq!(lease.generation(), 0);
        // Active sibling completes while the direct preparation is still lent.
        assert!(lease.complete_render(false).unwrap().is_none());
        // No other published render remains until the lent preparation activates.
        assert!(matches!(lease.complete_render(false), Err(EINVAL)));

        lease.retire_prepare().unwrap();
        let release = lease.complete_render(false).unwrap();
        assert!(release.is_some());
        assert!(lease.pending_release().is_some());
    }

    #[test]
    fn rollback_after_sibling_completion_exposes_pending_release() {
        let owner = owner(129, 1);
        let mut lease = Lease::acquire(None, owner).unwrap();
        lease.retire_prepare().unwrap();

        // Sibling prepares off-lock, active sibling retires, then preparation rolls back.
        lease = Lease::acquire(Some(&lease), owner).unwrap();
        assert!(lease.complete_render(false).unwrap().is_none());
        let release = lease.cancel_prepare().unwrap();
        assert!(release.is_some());
        assert!(lease.pending_release().is_some());
        lease.mark_release_sent(4).unwrap();
        assert!(lease.reacquirable());
    }

    #[test]
    fn rollback_of_unpublished_generation_preserves_release_witness() {
        let owner = owner(129, 1);
        let mut lease = Lease::acquire(None, owner).unwrap();
        assert!(lease.cancel_prepare().unwrap().is_none());
        assert!(lease.released());
        assert!(lease.pending_release().is_none());

        // Publish and send release at cursor 5, then reacquire and observe consumption
        // before rolling back the unpublished successor.
        lease = Lease::acquire(Some(&lease), owner).unwrap();
        lease.retire_prepare().unwrap();
        assert!(lease.complete_render(false).unwrap().is_some());
        lease.mark_release_sent(5).unwrap();

        let mut unconsumed = Lease::acquire(Some(&lease), owner).unwrap();
        assert!(unconsumed.cancel_prepare().unwrap().is_none());
        assert!(unconsumed.reacquirable());
        assert!(!unconsumed.released());
        assert_eq!(unconsumed.release_witness(), Some(5));

        let mut consumed = Lease::acquire(Some(&lease), owner).unwrap();
        consumed.observe_releases(6, 6).unwrap();
        assert!(consumed.cancel_prepare().unwrap().is_none());
        assert!(consumed.released());
        assert_eq!(consumed.release_witness(), None);
    }
}
