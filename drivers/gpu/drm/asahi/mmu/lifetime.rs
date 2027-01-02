// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Keeps user mappings alive until accepted work has relinquished firmware ownership.
//!
//! The state lock is taken after GPUVM's exec lock when committing user mappings. Waiting for
//! that lock's commits never holds a GPUVM reservation. Draining takes no state lock while it
//! unmaps memory. Driver aliases retain only the inner GPUVM, so they create no cycle with Vm.

use super::*;
use kernel::{
    new_condvar,
    sync::{CondVar, CondVarTimeoutResult, MutexGuard},
    time::msecs_to_jiffies,
    types::ScopeGuard,
};

const ADMISSION_WAIT_MS: u32 = 1000;

pub(super) struct DriverMappings {
    mappings: KVec<KernelMapping>,
    reserved: KVec<Range<u64>>,
    compute: Option<PoolMappings>,
    render: [Option<PoolMappings>; crate::hw::t8140::queues::RENDER_SLOTS],
}

struct PoolMappings {
    id: u64,
    blocks: usize,
    /// `blocks` when the pool was installed: what it holds beyond that is growth.
    installed: usize,
    mappings: KVec<KernelMapping>,
}

/// A graph's pool mappings moved out of a VM slot (see
/// Vm::take_render_pool_mappings). Dropping it unmaps them.
pub(crate) struct RenderPoolMappings(PoolMappings);

impl DriverMappings {
    fn ranges(&self) -> impl Iterator<Item = Range<u64>> + '_ {
        Iterator::chain(
            Iterator::chain(
                self.mappings.iter(),
                Iterator::chain(
                    self.compute.iter().flat_map(|pool| pool.mappings.iter()),
                    self.render
                        .iter()
                        .flatten()
                        .flat_map(|pool| pool.mappings.iter()),
                ),
            )
            .map(KernelMapping::iova_range),
            self.reserved.iter().cloned(),
        )
    }
}

struct ClosedObject {
    gem: ARef<gem::Object>,
    /// Highest binding sequence covered by the close or merged closes.
    bind_sequence: u64,
}

struct State {
    active: usize,
    /// `active` by the epoch in which the jobs were accepted. New jobs join `epoch`, and those of
    /// the other one only retire ([`State::advance_epoch`]).
    running: [usize; 2],
    epoch: usize,
    /// Shared VM handle and residency lease retained while `active > 0`,
    /// cleared on the `1 -> 0` drop so no `Vm <-> VmLifetime` cycle exists when idle.
    active_vm: Option<Vm>,
    active_residency: Option<residency::Lease>,
    commits: usize,
    blocked: bool,
    quarantined: bool,
    quarantine_gen: u64,
    draining: bool,
    closed: bool,
    close_drained: bool,
    cleanup_failed: bool,
    close_ranges: Option<(Range<u64>, Range<u64>)>,
    unmaps: KVec<super::bind::PreparedUserUnmap>,
    objects: KVec<ClosedObject>,
    /// Objects that lost a GPU-cached mapping while jobs could run ([`VmLifetime::hold`]).
    held: KVVec<ARef<gem::Object>>,
    /// The `objects` and `held` that wait only for the jobs of the other epoch.
    retiring_objects: KVec<ClosedObject>,
    retiring_held: KVVec<ARef<gem::Object>>,
}

impl State {
    /// Accepts `count` jobs, into the epoch of a running job if the caller names one. Returns
    /// their epoch.
    fn accept(&mut self, count: usize, epoch: Option<usize>) -> Result<usize> {
        let epoch = epoch.unwrap_or(self.epoch);
        self.active = self.active.checked_add(count).ok_or(EOVERFLOW)?;
        self.running[epoch] += count;
        Ok(epoch)
    }

    /// Lets later jobs join the other epoch once that one is empty, so that `objects` and `held`
    /// wait only for the jobs accepted until now. Not during a commit: a job accepted before its
    /// end can still use the leaves that it removes.
    fn advance_epoch(&mut self, purge_in_flight: bool) {
        if self.commits == 0
            && !purge_in_flight
            && self.running[self.epoch ^ 1] == 0
            && self.retiring_objects.is_empty()
            && self.retiring_held.is_empty()
            && !(self.objects.is_empty() && self.held.is_empty())
        {
            core::mem::swap(&mut self.objects, &mut self.retiring_objects);
            core::mem::swap(&mut self.held, &mut self.retiring_held);
            self.epoch ^= 1;
        }
    }

    /// Whether a busy VM can give back `retiring_objects` and `retiring_held`. With no job left,
    /// or after a failure or the close of the VM, its last job does that.
    fn retired(&mut self, purge_in_flight: bool) -> bool {
        if self.active == 0 || self.blocked || self.closed {
            return false;
        }
        self.advance_epoch(purge_in_flight);
        self.running[self.epoch ^ 1] == 0
            && !(self.retiring_objects.is_empty() && self.retiring_held.is_empty())
    }

    fn has_objects(&self) -> bool {
        !(self.objects.is_empty() && self.retiring_objects.is_empty())
    }

    fn take_objects(&mut self) -> [KVec<ClosedObject>; 2] {
        [
            core::mem::take(&mut self.retiring_objects),
            core::mem::take(&mut self.objects),
        ]
    }

    /// Takes the held objects if no job is running that could have used them. A commit may still
    /// be changing leaves, and a job that starts meanwhile can use those, so its owner asks again
    /// once it is done. The caller releases the lock before it drops the objects, which may free
    /// them.
    fn take_idle_holds(&mut self, purge_in_flight: bool) -> [KVVec<ARef<gem::Object>>; 2] {
        if self.active != 0 || self.commits != 0 || purge_in_flight {
            return [KVVec::new(), KVVec::new()];
        }
        [
            core::mem::take(&mut self.retiring_held),
            core::mem::take(&mut self.held),
        ]
    }
}

#[pin_data]
pub(super) struct VmLifetime {
    #[pin]
    state: Mutex<State>,
    /// Lock-free mirror of `state.active != 0`, used to skip the active-VM fast path
    /// when idle instead of locking `state` twice.
    has_active: AtomicBool,
    /// Lock-free mirror of `state.closed`, set once in [`Vm::unmap_user_ranges`].
    closed: AtomicBool,
    /// Latched once any submitted work on this VM fails, disabling idle reclaim
    /// without altering legacy `VM_BIND` or `VM_STATUS` UAPI semantics.
    no_reclaim: AtomicBool,
    /// Lock-free mirror of `*purge_state != 0`, published under both `state`
    /// and `purge_state` so waiters holding `state` observe active purges
    /// without requiring `Drop for PurgeCommit` to acquire `state`.
    purge_active: AtomicBool,
    /// Leaf mutex guarding the active advised-page purge commit count.
    /// Never allocates and never nests another lock, keeping shrinker drop
    /// free of any `fs_reclaim <-> VM job lifetime` lock inversion.
    #[pin]
    purge_state: Mutex<usize>,
    #[pin]
    purge_done: CondVar,
    #[pin]
    changed: CondVar,
    #[pin]
    driver: Mutex<Option<DriverMappings>>,
    #[pin]
    retained: Mutex<KVec<KernelMapping>>,
}

impl VmLifetime {
    fn vm_status_clean(status: Option<&Arc<crate::g17::status::VmStatus>>) -> bool {
        status.is_none_or(|status| status.get() == 0)
    }

    fn vm_status_healthy(status: Option<&Arc<crate::g17::status::VmStatus>>) -> bool {
        status.is_none_or(|status| status.get() == 0 && status.reported_error() == 0)
    }

    fn purge_in_flight(&self) -> bool {
        self.purge_active.load(Ordering::Acquire)
    }

    fn wait_no_purge(&self) {
        let mut purge = self.purge_state.lock();
        while *purge != 0 {
            self.purge_done.wait(&mut purge);
        }
    }

    /// Waits until both regular `state.commits` and any in-flight `PurgeCommit`
    /// have drained. Drops `state` while sleeping on `purge_done` so `state`
    /// never stays held across a purge wait.
    fn wait_for_commits<'a>(&'a self, mut state: MutexGuard<'a, State>) -> MutexGuard<'a, State> {
        loop {
            while state.commits != 0 {
                self.changed.wait(&mut state);
            }
            if !self.purge_in_flight() {
                return state;
            }
            drop(state);
            self.wait_no_purge();
            state = self.state.lock();
        }
    }

    fn can_fast_release_last_job(
        state: &State,
        status: Option<&Arc<crate::g17::status::VmStatus>>,
        purge_in_flight: bool,
    ) -> bool {
        !state.blocked
            && !state.quarantined
            && !state.draining
            && !state.closed
            && !state.cleanup_failed
            && state.commits == 0
            && !purge_in_flight
            && state.close_ranges.is_none()
            && state.unmaps.is_empty()
            && !state.has_objects()
            && Self::vm_status_healthy(status)
    }

    fn drop_mappings_already_drained(state: &State) -> bool {
        state.close_drained
    }

    /// Waits while a fault quarantine is draining in-flight mapping commits, then reports:
    /// - `Ok(Some(gen))` when quarantined and ready to enqueue deferred unmaps,
    /// - `Ok(None)` when admission is no longer blocked,
    /// - `Err(ENOENT)` when closed, `Err(EIO)` when cleanup failed, or `Err(ERESTARTSYS)`
    ///   on signal.
    fn wait_for_defer_quarantine(&self, state: &mut MutexGuard<'_, State>) -> Result<Option<u64>> {
        loop {
            if state.closed {
                return Err(ENOENT);
            }
            if state.cleanup_failed {
                return Err(EIO);
            }
            if !state.blocked {
                return Ok(None);
            }
            if state.quarantined {
                return Ok(Some(state.quarantine_gen));
            }
            if self.changed.wait_interruptible(state) {
                return Err(ERESTARTSYS);
            }
        }
    }

    /// Waits for in-flight mapping commits, any active purge commit, and any
    /// concurrent `drain_mappings()` to finish, then either defers close ranges
    /// to active jobs (`None`) or claims `state.draining = true` and returns
    /// superseded queued cleanups to drop outside `state` (`Some(...)`).
    fn wait_and_claim_close_drain<'a>(
        &'a self,
        mut state: MutexGuard<'a, State>,
        user: Range<u64>,
        kernel: Range<u64>,
    ) -> Option<(
        KVec<super::bind::PreparedUserUnmap>,
        [KVec<ClosedObject>; 2],
    )> {
        loop {
            while state.commits != 0 || state.draining {
                self.changed.wait(&mut state);
            }
            if !self.purge_in_flight() {
                break;
            }
            drop(state);
            self.wait_no_purge();
            state = self.state.lock();
        }
        if state.active != 0 {
            state.close_ranges = Some((user, kernel));
            return None;
        }
        let stale_unmaps = core::mem::take(&mut state.unmaps);
        let stale_objects = state.take_objects();
        state.draining = true;
        Some((stale_unmaps, stale_objects))
    }

    fn finish_unmap_user_ranges(&self, succeeded: bool) {
        let mut state = self.state.lock();
        let lingering_objects = if succeeded {
            state.close_drained = true;
            state.take_objects()
        } else {
            state.cleanup_failed = true;
            [KVec::new(), KVec::new()]
        };
        state.draining = false;
        drop(state);
        drop(lingering_objects);
        self.changed.notify_all();
    }

    /// Keeps the backing of `gem`, which is about to lose a GPU-cached mapping, until the jobs
    /// that can have used that mapping retire. Such a job may have left lines of the object dirty
    /// in the GPU's caches. A TLB invalidation does not write them back, so without this they
    /// could land on pages that already have another owner. An open VM keeps closed objects that
    /// long anyway ([`Vm::drop_mappings`]), but a destroyed one no longer hears of the close.
    ///
    /// Called with the VM reservation and a [`MappingCommit`] held, before the leaves change. The
    /// caller runs [`Self::release_idle_holds`] once it has released both.
    pub(super) fn hold(&self, gem: &gem::Object) -> Result {
        let mut state = self.state.lock();
        if !state.held.iter().any(|held| core::ptr::eq(&**held, gem)) {
            state.held.push(gem.into(), GFP_KERNEL)?;
        }
        Ok(())
    }

    /// Releases the held objects if the VM is idle. Otherwise its last job does.
    pub(super) fn release_idle_holds(&self) {
        let held = self.state.lock().take_idle_holds(self.purge_in_flight());
        drop(held);
    }

    pub(super) fn reclaim_disabled(&self) -> bool {
        self.no_reclaim.load(Ordering::Acquire)
    }

    pub(super) fn can_purge(&self) -> bool {
        !self.no_reclaim.load(Ordering::Acquire)
            && !self.purge_in_flight()
            && self.state.try_lock().is_some_and(|state| {
                state.commits == 0
                    && !state.blocked
                    && !state.quarantined
                    && !state.draining
                    && !state.closed
                    && !state.cleanup_failed
            })
    }

    /// Non-blocking commit guard for advised-page purge under `fs_reclaim`.
    /// Acquires both `state` and `purge_state` via `try_lock()` so shrinker
    /// context never blocks on `state`, and drops via `purge_state` only so
    /// releasing the guard cannot invert against `GFP_KERNEL` allocations
    /// performed under `state`.
    pub(super) fn try_purge_commit(self: &Arc<Self>) -> Option<PurgeCommit> {
        if self.no_reclaim.load(Ordering::Acquire) || self.purge_in_flight() {
            return None;
        }
        let state = self.state.try_lock()?;
        if state.commits != 0
            || state.blocked
            || state.quarantined
            || state.draining
            || state.closed
            || state.cleanup_failed
        {
            return None;
        }
        let mut purge = self.purge_state.try_lock()?;
        if *purge != 0 {
            return None;
        }
        *purge = 1;
        self.purge_active.store(true, Ordering::Release);
        drop(purge);
        drop(state);
        Some(PurgeCommit {
            lifetime: self.clone(),
        })
    }

    pub(super) fn can_reclaim(&self) -> bool {
        !self.no_reclaim.load(Ordering::Acquire)
            && !self.purge_in_flight()
            && self.state.try_lock().is_some_and(|state| {
                state.active == 0
                    && state.commits == 0
                    && !state.blocked
                    && !state.quarantined
                    && !state.draining
                    && !state.closed
                    && !state.cleanup_failed
            })
    }

    pub(super) fn new() -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                state <- new_mutex!(State { active:0, running:[0; 2], epoch:0,
                    active_vm:None, active_residency:None,
                    commits:0, blocked:false, quarantined:false, quarantine_gen:0,
                    draining:false, closed:false, close_drained:false, cleanup_failed:false,
                    close_ranges:None, unmaps:KVec::new(), objects:KVec::new(),
                    held:KVVec::new(), retiring_objects:KVec::new(),
                    retiring_held:KVVec::new() }, "VM job lifetime"),
                has_active: AtomicBool::new(false),
                closed: AtomicBool::new(false),
                no_reclaim: AtomicBool::new(false),
                purge_active: AtomicBool::new(false),
                purge_state <- new_mutex!(0usize, "VM purge commit"),
                purge_done <- new_condvar!("VM purge done"),
                changed <- new_condvar!("VM mapping admission"),
                driver <- new_mutex!(None, "VM driver mappings"),
                retained <- new_mutex!(KVec::new(), "VM retained mappings"),
            }),
            GFP_KERNEL,
        )
    }
}

/// Retains a VM's mappings through a command's exact retirement. An error fence is not
/// retirement: potentially visible work must retain its guard through quarantine or stop.
pub(crate) struct VmJobGuard {
    lifetime: Arc<VmLifetime>,
    epoch: usize,
}

impl VmJobGuard {
    /// Permanently disables idle residency reclaim on this VM after a job error.
    /// Lock-free so callers may invoke it while holding workqueue locks.
    pub(crate) fn disable_reclaim(&self) {
        self.lifetime.no_reclaim.store(true, Ordering::Release);
    }

    /// Blocks mapping commits until existing commits drain, before the error fence becomes visible.
    /// May sleep; callers must run in sleepable context. This runs in the crash callback with no
    /// timeout, so the mapping-commit window must never wait on the firmware.
    pub(crate) fn quarantine(&self) {
        let mut state = self.lifetime.state.lock();
        state.blocked = true;
        state = self.lifetime.wait_for_commits(state);
        if !state.quarantined {
            state.quarantine_gen = state.quarantine_gen.wrapping_add(1);
            state.quarantined = true;
        }
        drop(state);
        self.lifetime.changed.notify_all();
    }
}

pub(super) struct MappingCommit {
    lifetime: Arc<VmLifetime>,
}
impl Drop for MappingCommit {
    fn drop(&mut self) {
        let mut state = self.lifetime.state.lock();
        state.commits -= 1;
        if state.commits == 0 {
            self.lifetime.changed.notify_all();
        }
    }
}

/// Shrinker-safe commit guard for advised-page purge. Releases through the
/// leaf `purge_state` mutex without ever reacquiring `VmLifetime::state`.
pub(super) struct PurgeCommit {
    lifetime: Arc<VmLifetime>,
}
impl Drop for PurgeCommit {
    fn drop(&mut self) {
        let mut purge = self.lifetime.purge_state.lock();
        debug_assert!(*purge != 0);
        *purge -= 1;
        if *purge == 0 {
            self.lifetime.purge_active.store(false, Ordering::Release);
            self.lifetime.purge_done.notify_all();
        }
    }
}

impl Vm {
    /// Attaches aliases while constructing this VM, before exposing it to userspace.
    pub(crate) fn install_driver_mappings(
        &self,
        mappings: KVec<KernelMapping>,
        reserved: KVec<Range<u64>>,
    ) -> Result {
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        if driver.is_some() {
            return Err(EBUSY);
        }
        *driver = Some(DriverMappings {
            mappings,
            reserved,
            compute: None,
            render: core::array::from_fn(|_| None),
        });
        Ok(())
    }

    /// Keeps fixed kernel aliases alive while accepted work can still reference them.
    pub(crate) fn retain_mapping(&self, mapping: KernelMapping) -> Result {
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        Ok(lifetime.retained.lock().push(mapping, GFP_KERNEL)?)
    }

    /// Move a drained graph's pool mappings for `slot` out of this VM
    /// (so another graph of the same VM can install there); `put` returns them
    /// if that install fails. Only the exact owner identity is taken.
    pub(crate) fn take_render_pool_mappings(&self, slot: u8, id: u64) -> Option<RenderPoolMappings> {
        if id == 0 {
            return None;
        }
        let lifetime = self.lifetime.as_ref()?;
        let mut driver = lifetime.driver.lock();
        Option::as_mut(&mut *driver)?
            .render
            .get_mut(usize::from(slot))?
            .take_if(|pool| pool.id == id)
            .map(RenderPoolMappings)
    }
    pub(crate) fn put_render_pool_mappings(&self, slot: u8, mappings: RenderPoolMappings) -> Result {
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        let driver = Option::as_mut(&mut *driver).ok_or(EINVAL)?;
        let pool = driver.render.get_mut(usize::from(slot)).ok_or(EINVAL)?;
        if pool.is_some() {
            return Err(EBUSY);
        }
        *pool = Some(mappings.0);
        Ok(())
    }

    pub(crate) fn render_pool_tvb_blocks(&self, slot: u8, id: u64) -> Option<usize> {
        if id == 0 {
            return None;
        }
        self.lifetime
            .as_ref()?
            .driver
            .lock()
            .as_ref()?
            .render
            .get(usize::from(slot))?
            .as_ref()
            .filter(|pool| pool.id == id)
            .map(|pool| pool.blocks)
    }

    /// The render pools of this VM and the heap blocks they grew by after they were installed.
    pub(crate) fn render_pool_growth(&self) -> (usize, usize) {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return (0, 0);
        };
        let driver = lifetime.driver.lock();
        driver.as_ref().map_or((0, 0), |driver| {
            driver.render.iter().flatten().fold((0, 0), |(pools, grown), pool| {
                (pools + 1, grown + pool.blocks.saturating_sub(pool.installed))
            })
        })
    }

    /// Retains a new generation after all references to a replaced pool retire.
    pub(crate) fn install_render_pool_mappings(
        &self,
        slot: u8,
        id: u64,
        blocks: usize,
        mappings: KVec<KernelMapping>,
    ) -> Result {
        if id == 0 {
            return Err(EINVAL);
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        let driver = Option::as_mut(&mut *driver).ok_or(EINVAL)?;
        let pool = driver.render.get_mut(usize::from(slot)).ok_or(EINVAL)?;
        if pool.is_some() {
            return Err(EBUSY);
        }
        *pool = Some(PoolMappings {
            id,
            blocks,
            installed: blocks,
            mappings,
        });
        Ok(())
    }

    /// Consumes aliases only after the exact cached owner and complete append
    /// capacity have been checked. Failed preparation retains its mappings for
    /// destruction after the caller releases the device mutex.
    pub(crate) fn append_render_pool_mappings_prepared(
        &self,
        slot: u8,
        id: u64,
        previous: usize,
        blocks: usize,
        mappings: &mut KVec<KernelMapping>,
    ) -> Result {
        if id == 0 || blocks <= previous || mappings.len() != blocks - previous {
            return Err(EINVAL);
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        let pool = Option::as_mut(&mut *driver)
            .and_then(|driver| driver.render.get_mut(usize::from(slot)))
            .and_then(Option::as_mut)
            .filter(|pool| pool.id == id)
            .ok_or(EINVAL)?;
        if pool.blocks != previous {
            return Err(EBUSY);
        }
        pool.mappings
            .len()
            .checked_add(mappings.len())
            .ok_or(EOVERFLOW)?;
        pool.mappings.reserve(mappings.len(), GFP_KERNEL)?;
        for mapping in mappings.drain_all() {
            pool.mappings.push(mapping, GFP_KERNEL)?;
        }
        pool.blocks = blocks;
        Ok(())
    }

    /// Moves the aliases of the last `blocks - kept` heap blocks of the exact
    /// cached owner into `out`, which the caller drops after its locks. The
    /// growth path appends one alias per added block, so these are the
    /// blocks a shrink removed. Nothing moves unless all of them fit in `out`.
    pub(crate) fn truncate_render_pool_mappings(
        &self,
        slot: u8,
        id: u64,
        blocks: usize,
        kept: usize,
        out: &mut KVec<KernelMapping>,
    ) -> Result {
        let count = blocks.checked_sub(kept).ok_or(EINVAL)?;
        if id == 0 || count == 0 || out.capacity() - out.len() < count {
            return Err(EINVAL);
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        let pool = Option::as_mut(&mut *driver)
            .and_then(|driver| driver.render.get_mut(usize::from(slot)))
            .and_then(Option::as_mut)
            .filter(|pool| pool.id == id)
            .ok_or(EINVAL)?;
        if pool.blocks != blocks || pool.mappings.len() < count {
            return Err(EBUSY);
        }
        for _ in 0..count {
            let mapping = pool.mappings.pop().ok_or(EIO)?;
            out.push_within_capacity(mapping).map_err(|_| EIO)?;
        }
        pool.blocks = kept;
        Ok(())
    }

    /// A delayed teardown must not remove a successor generation. Remove
    /// under the cache lock, then unmap after dropping that lock.
    pub(crate) fn clear_render_pool_mappings_if_owner(&self, slot: u8, id: u64) {
        if id == 0 {
            return;
        }
        let previous = self.lifetime.as_ref().and_then(|lifetime| {
            let mut driver = lifetime.driver.lock();
            Option::as_mut(&mut *driver)
                .and_then(|driver| driver.render.get_mut(usize::from(slot)))
                .filter(|pool| pool.as_ref().is_some_and(|pool| pool.id == id))
                .and_then(Option::take)
        });
        drop(previous);
    }

    pub(crate) fn compute_pool_mappings_match(&self, id: u64) -> bool {
        id != 0
            && self.lifetime.as_ref().is_some_and(|lifetime| {
                lifetime
                    .driver
                    .lock()
                    .as_ref()
                    .is_some_and(|driver| driver.compute.as_ref().is_some_and(|pool| pool.id == id))
            })
    }

    /// The device publication lock serializes first-use alias construction.
    /// Never replace a live generation; its jobs must retire before clearing.
    pub(crate) fn install_compute_pool_mappings(
        &self,
        id: u64,
        mappings: KVec<KernelMapping>,
    ) -> Result {
        if id == 0 {
            return Err(EINVAL);
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut driver = lifetime.driver.lock();
        let driver = Option::as_mut(&mut *driver).ok_or(EINVAL)?;
        if driver.compute.is_some() {
            return Err(EBUSY);
        }
        driver.compute = Some(PoolMappings {
            id,
            blocks: 0,
            installed: 0,
            mappings,
        });
        Ok(())
    }

    /// Called under the publication lock after all obsolete pool work retires.
    /// Drop outside the driver lock because mapping teardown acquires GPUVM locks.
    pub(crate) fn clear_compute_pool_mappings(&self) {
        let previous = self.lifetime.as_ref().and_then(|lifetime| {
            let mut driver = lifetime.driver.lock();
            Option::as_mut(&mut *driver).and_then(|driver| driver.compute.take())
        });
        drop(previous);
    }

    /// Whether the client's handle of this VM is gone ([`Self::unmap_user_ranges`] closed
    /// admission for good). Lock-free so callers holding spinlocks (such as G16's standby
    /// epoch lock) can test close state without sleeping.
    pub(crate) fn is_closed(&self) -> bool {
        self.lifetime
            .as_ref()
            .is_some_and(|lifetime| lifetime.closed.load(Ordering::Acquire))
    }

    /// Track accepted work on the legacy submission path. Called for every backend; a no-op where
    /// tracking already exists (G15 and later attach it when they create the VM).
    pub(crate) fn with_job_lifetime(mut self) -> Result<Self> {
        if self.lifetime.is_none() {
            self.lifetime = Some(VmLifetime::new()?);
        }
        Ok(self)
    }

    /// Tests mappings and reservations which userspace must never replace.
    pub(crate) fn driver_range_overlaps(&self, range: Range<u64>) -> bool {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return false;
        };
        let driver = lifetime.driver.lock();
        driver.as_ref().is_some_and(|driver| {
            driver
                .ranges()
                .any(|reserved| range.start < reserved.end && reserved.start < range.end)
        })
    }

    fn status_clean(&self) -> bool {
        VmLifetime::vm_status_clean(self.status.as_ref())
    }

    /// Waits before reservation acquisition, allowing healthy retirement to drain.
    pub(crate) fn wait_for_user_map_admission(&self) -> Result {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return Ok(());
        };
        let mut state = lifetime.state.lock();
        let mut remaining = msecs_to_jiffies(ADMISSION_WAIT_MS);
        loop {
            let failed = !self.status_clean();
            if !failed
                && !state.closed
                && !state.cleanup_failed
                && (state.blocked || (state.active != 0 && state.quarantined))
                && remaining != 0
            {
                remaining = match lifetime
                    .changed
                    .wait_interruptible_timeout(&mut state, remaining)
                {
                    CondVarTimeoutResult::Signal { .. } => return Err(ERESTARTSYS),
                    CondVarTimeoutResult::Timeout => 0,
                    CondVarTimeoutResult::Woken { jiffies } => jiffies,
                };
                continue;
            }
            if state.closed {
                return Err(ENOENT);
            }
            if failed || state.blocked || (state.active != 0 && state.quarantined) {
                return Err(EIO);
            }
            if !state.draining {
                return Ok(());
            }
            if lifetime.changed.wait_interruptible(&mut state) {
                return Err(ERESTARTSYS);
            }
        }
    }

    /// Reuses the shared active VM handle and residency lease when jobs are already in flight
    /// and the residency gate needs neither restoration nor close handling. Returns the epoch of
    /// the accepted jobs ([`State::accept`]).
    fn try_retain_active_jobs(
        &self,
        lifetime: &Arc<VmLifetime>,
        count: usize,
        epoch: Option<usize>,
    ) -> Result<Option<usize>> {
        if !lifetime.has_active.load(Ordering::Relaxed)
            || self
                .residency
                .as_ref()
                .is_some_and(|gate| gate.needs_slow_enter())
        {
            return Ok(None);
        }
        let mut state = lifetime.state.lock();
        if state.closed {
            return Err(ENOENT);
        }
        if state.blocked {
            return Err(EIO);
        }
        if state.draining
            || state.active == 0
            || self
                .residency
                .as_ref()
                .is_some_and(|gate| gate.needs_slow_enter())
        {
            return Ok(None);
        }
        state.accept(count, epoch).map(Some)
    }

    /// Acquires a job reference without imposing a VM-wide limit on healthy work.
    pub(crate) fn retain_job(&self) -> Result<VmJobGuard> {
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        if let Some(epoch) = self.try_retain_active_jobs(lifetime, 1, None)? {
            return Ok(VmJobGuard {
                lifetime: lifetime.clone(),
                epoch,
            });
        }
        let mut residency = self.enter_residency()?;
        let mut state = lifetime.state.lock();
        loop {
            if state.closed {
                drop(state);
                drop(residency);
                return Err(ENOENT);
            }
            if state.blocked {
                drop(state);
                drop(residency);
                return Err(EIO);
            }
            if !state.draining {
                let first = state.active == 0;
                let epoch = state.accept(1, None)?;
                if first {
                    state.active_vm = Some(self.clone());
                    state.active_residency = residency.take();
                    lifetime.has_active.store(true, Ordering::Release);
                }
                drop(state);
                // Drop any redundant lease outside lifetime.state to preserve lock order.
                drop(residency);
                return Ok(VmJobGuard {
                    lifetime: lifetime.clone(),
                    epoch,
                });
            }
            lifetime.changed.wait(&mut state);
        }
    }

    /// Acquires `count` additional job references under one lifetime lock acquisition. They keep
    /// the mappings that the first one in `out`, if any, keeps.
    pub(crate) fn retain_jobs(&self, count: usize, out: &mut KVVec<VmJobGuard>) -> Result {
        if count == 0 {
            return Ok(());
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        out.reserve(count, GFP_KERNEL)?;
        let epoch = out.first().map(|guard| guard.epoch);
        if let Some(epoch) = self.try_retain_active_jobs(lifetime, count, epoch)? {
            for _ in 0..count {
                let _ = out.push_within_capacity(VmJobGuard {
                    lifetime: lifetime.clone(),
                    epoch,
                });
            }
            return Ok(());
        }
        let mut residency = self.enter_residency()?;
        let mut state = lifetime.state.lock();
        loop {
            if state.closed {
                drop(state);
                drop(residency);
                return Err(ENOENT);
            }
            if state.blocked {
                drop(state);
                drop(residency);
                return Err(EIO);
            }
            if !state.draining {
                let first = state.active == 0;
                let epoch = state.accept(count, epoch)?;
                if first {
                    state.active_vm = Some(self.clone());
                    state.active_residency = residency.take();
                    lifetime.has_active.store(true, Ordering::Release);
                }
                drop(state);
                drop(residency);
                for _ in 0..count {
                    let _ = out.push_within_capacity(VmJobGuard {
                        lifetime: lifetime.clone(),
                        epoch,
                    });
                }
                return Ok(());
            }
            lifetime.changed.wait(&mut state);
        }
    }

    /// The first job of a submission may wait for a clean VM's quarantine drain.
    pub(crate) fn retain_first_job(&self) -> Result<VmJobGuard> {
        match self.retain_job() {
            Err(error) if error == EIO && self.status_clean() => {}
            result => return result,
        }
        let lifetime = self.lifetime.as_ref().ok_or(EINVAL)?;
        let mut remaining = msecs_to_jiffies(ADMISSION_WAIT_MS);
        let mut state = lifetime.state.lock();
        while state.blocked
            && !state.closed
            && !state.cleanup_failed
            && remaining != 0
            && self.status_clean()
        {
            remaining = match lifetime
                .changed
                .wait_interruptible_timeout(&mut state, remaining)
            {
                CondVarTimeoutResult::Signal { .. } => return Err(ERESTARTSYS),
                CondVarTimeoutResult::Timeout => 0,
                CondVarTimeoutResult::Woken { jiffies } => jiffies,
            };
        }
        drop(state);
        self.retain_job()
    }

    /// Called only after the GPUVM exec/reservation locks have been acquired.
    pub(super) fn mapping_commit(&self) -> Result<Option<MappingCommit>> {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return Ok(None);
        };
        let mut state = lifetime.state.lock();
        if state.closed {
            return Err(ENOENT);
        }
        if state.blocked {
            return Err(EIO);
        }
        state.commits = state.commits.checked_add(1).ok_or(EOVERFLOW)?;
        Ok(Some(MappingCommit {
            lifetime: lifetime.clone(),
        }))
    }

    /// See [`VmLifetime::release_idle_holds`].
    pub(super) fn release_idle_holds(&self) {
        if let Some(lifetime) = self.lifetime.as_ref() {
            lifetime.release_idle_holds();
        }
    }

    /// Reserves cleanup bookkeeping before a batch starts committing leaves.
    pub(crate) fn reserve_deferred_user_unmaps(&self, count: usize) -> Result {
        if let Some(lifetime) = self.lifetime.as_ref() {
            lifetime.state.lock().unmaps.reserve(count, GFP_KERNEL)?;
        }
        Ok(())
    }

    pub(super) fn defer_bind_batch(
        &self,
        batch: &mut PreparedUserBindBatch<'_>,
        start: usize,
    ) -> Result<bool> {
        use super::bind::PreparedUserBindOp;
        let Some(lifetime) = self.lifetime.as_ref() else {
            return Ok(false);
        };
        let has_map = batch
            .ops
            .iter()
            .skip(start)
            .any(|op| matches!(op, PreparedUserBindOp::Map(_)));
        let mut discarded: KVec<super::bind::PreparedUserUnmap> = KVec::new();
        loop {
            let gen = {
                let mut state = lifetime.state.lock();
                if state.closed {
                    return Err(ENOENT);
                }
                if state.cleanup_failed {
                    return Err(EIO);
                }
                if !state.blocked {
                    return Ok(false);
                }
                if has_map {
                    return Err(EIO);
                }
                let Some(gen) = lifetime.wait_for_defer_quarantine(&mut state)? else {
                    return Ok(false);
                };
                gen
            };

            // Reserve a split charge before accepting any deferred hole-punch unmap so
            // drain_mappings() never hits ENOMEM after VM_BIND returned 0 and quarantined
            // unmaps cannot bypass client/device limits. While quarantined, maps cannot
            // commit, so any unmap that can split at drain time is already strictly inside
            // an existing GPUVA here.
            if let Some(client) = self.memory_client() {
                let inner = self.gpuvm.lock_inner();
                for op in batch.ops.iter_mut().skip(start) {
                    if let PreparedUserBindOp::Unmap(unmap) = op {
                        if inner.range_strictly_inside_va(unmap.iova, unmap.size, |va| {
                            va.data()._charge.is_some()
                        }) {
                            unmap.resources.reserve_split_charge(Some(client))?;
                        }
                    }
                }
            }

            let count = batch.ops.len().saturating_sub(start);
            discarded.reserve(count, GFP_KERNEL)?;

            let mut state = lifetime.state.lock();
            let Some(gen_now) = lifetime.wait_for_defer_quarantine(&mut state)? else {
                return Ok(false);
            };
            if gen_now != gen {
                continue;
            }
            // Reserve before accepting any range, so a deferred batch is accepted whole.
            state.unmaps.reserve(count, GFP_KERNEL)?;
            // Transfer the preallocated split nodes (and any reserved split charge)
            // along with each accepted range. Already-committed prefix operations
            // must not be replayed: their nodes may have been consumed and another
            // binding may now occupy the range. Duplicate unmaps are collected into
            // `discarded` so their residency leases and charges drop outside `state`.
            for op in batch.ops.drain(start..) {
                if let PreparedUserBindOp::Unmap(unmap) = op {
                    if state
                        .unmaps
                        .iter()
                        .any(|old| old.iova == unmap.iova && old.size == unmap.size)
                    {
                        let _ = discarded.push_within_capacity(unmap);
                    } else if let Err(err) = state.unmaps.push_within_capacity(unmap) {
                        let _ = discarded.push_within_capacity(err.0);
                    }
                }
            }
            drop(state);
            drop(discarded);
            return Ok(true);
        }
    }

    /// Returns true if a quarantined owner requires this unmap to be deferred.
    pub(super) fn defer_unmap(&self, iova: u64, size: u64) -> Result<bool> {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return Ok(false);
        };
        let mut prepared: Option<bind::PreparedUserUnmap> = None;
        loop {
            let gen = {
                let mut state = lifetime.state.lock();
                let Some(gen) = lifetime.wait_for_defer_quarantine(&mut state)? else {
                    return Ok(false);
                };
                if state
                    .unmaps
                    .iter()
                    .any(|old| old.iova == iova && old.size == size)
                {
                    drop(state);
                    drop(prepared);
                    return Ok(true);
                }
                gen
            };

            let unmap = match prepared.as_mut() {
                Some(unmap) => unmap,
                None => prepared.insert(self.prepare_user_unmap(iova, size)?),
            };
            if let Some(client) = self.memory_client() {
                let inner = self.gpuvm.lock_inner();
                if inner.range_strictly_inside_va(iova, size, |va| va.data()._charge.is_some()) {
                    unmap.resources.reserve_split_charge(Some(client))?;
                }
            }

            let mut state = lifetime.state.lock();
            let Some(gen_now) = lifetime.wait_for_defer_quarantine(&mut state)? else {
                return Ok(false);
            };
            if gen_now != gen {
                continue;
            }
            if !state
                .unmaps
                .iter()
                .any(|old| old.iova == iova && old.size == size)
            {
                state.unmaps.reserve(1, GFP_KERNEL)?;
                if let Some(unmap) = prepared.take() {
                    if let Err(err) = state.unmaps.push_within_capacity(unmap) {
                        prepared = Some(err.0);
                    }
                }
            }
            drop(state);
            drop(prepared);
            return Ok(true);
        }
    }

    /// See [`State::retired`].
    pub(crate) fn has_retired(&self) -> bool {
        self.lifetime.as_ref().is_some_and(|lifetime| {
            lifetime
                .state
                .lock()
                .retired(lifetime.purge_in_flight())
        })
    }

    /// Unmaps and releases what waited only for jobs that have retired, while later jobs run. The
    /// last job does this too, but a client that always has a job on the GPU never gets there.
    ///
    /// Clients call this when they submit, since only that keeps a VM busy. The retirement of a
    /// job must not: this takes the VM reservation, whose holder may wait for another job.
    pub(crate) fn release_retired(&self) {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return;
        };
        // The last job may retire during one of the commits below, and leaves the holds to it.
        let _holds = ScopeGuard::new(|| lifetime.release_idle_holds());
        loop {
            let mut state = lifetime.state.lock();
            if !state.retired(lifetime.purge_in_flight()) {
                return;
            }
            let held = core::mem::take(&mut state.retiring_held);
            // It stays queued until it is unmapped, so that the last job tries again if this fails.
            let object = state.retiring_objects.last().map(|object| ClosedObject {
                gem: (&*object.gem).into(),
                bind_sequence: object.bind_sequence,
            });
            drop(state);
            drop(held);
            let Some(object) = object else {
                continue;
            };
            if self
                .drop_mappings_before(&object.gem, object.bind_sequence, true)
                .is_err()
            {
                return;
            }
            let mut state = lifetime.state.lock();
            // Another thread may have been faster.
            let released = if state.retiring_objects.last().is_some_and(|last| {
                core::ptr::eq(&*last.gem, &*object.gem)
                    && last.bind_sequence == object.bind_sequence
            }) {
                state.retiring_objects.pop()
            } else {
                None
            };
            drop(state);
            drop(released);
        }
    }

    /// Defers handle-close cleanup while any accepted job can still use the BO.
    pub(crate) fn drop_mappings(&self, gem: &gem::Object) -> Result {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return self.drop_mappings_now(gem);
        };
        let mut state = lifetime.state.lock();
        // Wait for in-flight mapping commits (so `current_bind_sequence()`
        // observes any concurrent map), any active purge commit, and an idle
        // close drain to finish rather than stealing `state.draining` from
        // `unmap_user_ranges()`.
        loop {
            while state.commits != 0
                || (state.closed
                    && !state.close_drained
                    && !state.cleanup_failed
                    && state.active == 0)
            {
                lifetime.changed.wait(&mut state);
            }
            if !lifetime.purge_in_flight() {
                break;
            }
            drop(state);
            lifetime.wait_no_purge();
            state = lifetime.state.lock();
        }
        if VmLifetime::drop_mappings_already_drained(&state) {
            return Ok(());
        }
        let bind_sequence = self.current_bind_sequence();
        if let Some(object) = state.objects.iter_mut().find(|object| {
            core::ptr::eq(&*object.gem, gem)
        }) {
            object.bind_sequence = object.bind_sequence.max(bind_sequence);
        } else {
            state.objects.push(ClosedObject {
                gem: gem.into(),
                bind_sequence,
            }, GFP_KERNEL)?;
        }
        if state.active != 0 || state.draining || (state.closed && !state.cleanup_failed) {
            state.advance_epoch(lifetime.purge_in_flight());
            return Ok(());
        }
        state.draining = true;
        drop(state);
        self.drain_mappings(lifetime);
        Ok(())
    }

    /// Closes admission permanently and preserves mappings referenced by accepted jobs.
    pub(crate) fn unmap_user_ranges(&self, user: Range<u64>, kernel: Range<u64>) -> Result {
        let Some(lifetime) = self.lifetime.as_ref() else {
            return self.unmap_user_ranges_now(user, kernel);
        };
        let mut state = lifetime.state.lock();
        state.blocked = true;
        state.closed = true;
        lifetime.closed.store(true, Ordering::Release);
        let Some((stale_unmaps, stale_objects)) =
            lifetime.wait_and_claim_close_drain(state, user.clone(), kernel.clone())
        else {
            return Ok(());
        };
        drop(stale_unmaps);
        drop(stale_objects);
        let succeeded = core::cell::Cell::new(false);
        let _finish = ScopeGuard::new(|| lifetime.finish_unmap_user_ranges(succeeded.get()));
        let result = self.unmap_user_ranges_now(user, kernel);
        if result.is_ok() {
            succeeded.set(true);
        }
        result
    }

    fn unmap_user_ranges_now(&self, user: Range<u64>, _kernel: Range<u64>) -> Result {
        let _residency = self.enter_retirement_residency();
        // User mappings alone have GPUVA nodes. Kernel and driver aliases use
        // mm::Node and are untouched; GPUVM's embedded kernel cutout is skipped.
        // Closed admission and zero accepted jobs make whole-node teardown safe.
        let mut inner = self.gpuvm.lock_inner();
        let result = inner.with_deferred_tlbi(|inner| inner.unmap_all(VmInner::unmap_gpuva));
        if result.is_ok() {
            self.untrack_shared_range(user.start, user.end - user.start);
        }
        drop(inner);
        // Final GEM/SG-table destruction may acquire reservations itself.
        self.bo_deferred_cleanup();
        result
    }
}

impl Drop for VmJobGuard {
    fn drop(&mut self) {
        // Declared before the lock guard, so dropped after it; `_residency` is
        // declared first so it outlives `vm` on every exit path.
        let _residency;
        let _held;
        let mut state = self.lifetime.state.lock();
        state.active -= 1;
        state.running[self.epoch] -= 1;
        if state.active != 0 {
            return;
        }
        let purge = self.lifetime.purge_in_flight();
        _held = state.take_idle_holds(purge);
        self.lifetime.has_active.store(false, Ordering::Release);
        // Retain the residency lease after `vm` drops, matching the previous struct order.
        _residency = state.active_residency.take();
        let Some(vm) = state.active_vm.take() else {
            return;
        };
        // Healthy last-job release need not close mapping/job admission when
        // there is no accepted cleanup to drain. Keep every recovery, close,
        // in-progress commit and failed-cleanup path on the existing drain.
        if VmLifetime::can_fast_release_last_job(&state, vm.status.as_ref(), purge) {
            drop(state);
            // The C deferred list is independent of the queues above. Its
            // GEM puts may sleep/reenter; run after unlocking, while this
            // job guard still retains the VM and its residency lease.
            vm.bo_deferred_cleanup();
            return;
        }
        state.draining = true;
        drop(state);
        vm.drain_mappings(&self.lifetime);
    }
}

impl Vm {
    fn drain_unmaps(&self, unmaps: &mut [bind::PreparedUserUnmap]) -> Result {
        if unmaps.is_empty() {
            return Ok(());
        }
        let mut inner = self.gpuvm.lock_inner();
        inner.with_deferred_tlbi(|inner| {
            let mut first_error = None;
            for unmap in unmaps {
                if let Err(error) = self.unmap_prepared_locked(inner, unmap) {
                    // Keep retiring accepted ranges after a failed one.
                    first_error.get_or_insert(error);
                }
            }
            first_error.map_or(Ok(()), Err)
        })
    }

    /// Admission stays closed to new jobs while the exec lock is acquired for cleanup.
    /// Recheck queued cleanup and reopen under the same lock used to append it.
    fn drain_mappings(&self, lifetime: &VmLifetime) {
        let _residency = self.enter_retirement_residency();
        let mut state = lifetime.state.lock();
        let mut failure = None;
        let mut close_succeeded = false;
        loop {
            state = lifetime.wait_for_commits(state);
            let close = state.close_ranges.take();
            let mut unmaps = core::mem::take(&mut state.unmaps);
            let objects = state.take_objects();
            drop(state);
            if let Some((user, kernel)) = close {
                if let Err(error) = self.unmap_user_ranges_now(user, kernel) {
                    failure.get_or_insert(error);
                    pr_err!("MMU: deferred VM close failed\n");
                } else {
                    close_succeeded = true;
                }
            } else if let Err(error) = self.drain_unmaps(&mut unmaps) {
                failure.get_or_insert(error);
                pr_err!("MMU: deferred user unmap failed\n");
            }
            drop(unmaps);
            if !close_succeeded {
                for object in objects.into_iter().flatten() {
                    if let Err(error) =
                        self.drop_mappings_before(&object.gem, object.bind_sequence, false)
                    {
                        failure.get_or_insert(error);
                        pr_err!("MMU: deferred object unmap failed\n");
                    }
                }
            } else {
                drop(objects);
            }
            state = lifetime.state.lock();
            if close_succeeded {
                state.close_drained = true;
            }
            state = lifetime.wait_for_commits(state);
            if !state.close_drained
                && (state.close_ranges.is_some() || !state.unmaps.is_empty() || state.has_objects())
            {
                continue;
            }
            let lingering_objects = if state.close_drained {
                state.take_objects()
            } else {
                [KVec::new(), KVec::new()]
            };
            let held = state.take_idle_holds(false);
            state.quarantined = false;
            state.draining = false;
            if let Some(error) = failure {
                // Cleanup is allocation-free for accepted ranges and has a
                // whole-node low-memory fallback for objects. An unexpected
                // invariant error must not reopen admission over stale leaves.
                // GPUVA owners retain backing until final VM close; report the
                // terminal failure instead of silently discarding its outcome.
                state.blocked = true;
                state.cleanup_failed = true;
                if let Some(status) = &self.status {
                    status.record(error);
                }
            } else if !state.closed && !state.cleanup_failed {
                state.blocked = false;
            }
            drop(state);
            drop(held);
            drop(lingering_objects);
            lifetime.changed.notify_all();
            break;
        }
        self.bo_deferred_cleanup();
    }
}


#[kernel::macros::kunit_tests(asahi_mmu_lifetime)]
mod tests {
    use super::*;
    use kernel::{
        new_work,
        sync::Arc,
        workqueue::{self, impl_has_work, Work, WorkItem},
    };

    #[test]
    fn none_status_is_clean_and_healthy_for_g13_g14_vms() {
        // Legacy G13/G14 user VMs carry no VmStatus (`None`): both clean and healthy
        // checks must treat `None` as healthy rather than forcing quarantine/drain.
        assert!(VmLifetime::vm_status_clean(None));
        assert!(VmLifetime::vm_status_healthy(None));

        let lifetime = VmLifetime::new().unwrap();
        let state = lifetime.state.lock();
        assert!(VmLifetime::can_fast_release_last_job(&state, None, false));
        assert!(!VmLifetime::can_fast_release_last_job(&state, None, true));
        drop(state);

        // A real VmStatus starts clean and healthy, becomes unhealthy on a
        // reported failure, and becomes unclean on a recorded permanent error.
        let status = Arc::pin_init(crate::g17::status::VmStatus::new(), GFP_KERNEL).unwrap();
        assert!(VmLifetime::vm_status_clean(Some(&status)));
        assert!(VmLifetime::vm_status_healthy(Some(&status)));
        {
            let state = lifetime.state.lock();
            assert!(VmLifetime::can_fast_release_last_job(
                &state,
                Some(&status),
                false
            ));
        }

        status.report_failure(EIO);
        assert!(VmLifetime::vm_status_clean(Some(&status)));
        assert!(!VmLifetime::vm_status_healthy(Some(&status)));
        {
            let state = lifetime.state.lock();
            assert!(!VmLifetime::can_fast_release_last_job(
                &state,
                Some(&status),
                false
            ));
        }

        status.record(EIO);
        assert!(!VmLifetime::vm_status_clean(Some(&status)));
        assert!(!VmLifetime::vm_status_healthy(Some(&status)));
    }

    #[test]
    fn unmap_user_ranges_waits_for_concurrent_drain_and_marks_draining() {
        #[pin_data]
        struct DrainReleaser {
            #[pin]
            work: Work<Self>,
            lifetime: Arc<VmLifetime>,
            released: Arc<AtomicBool>,
        }

        impl_has_work! {
            impl HasWork<Self> for DrainReleaser { self.work }
        }

        impl WorkItem for DrainReleaser {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                // Wait until `begin_unmap_user_ranges()` has marked the VM closed
                // and entered its wait on `state.draining`.
                for _ in 0..200 {
                    if this.lifetime.closed.load(Ordering::Acquire) {
                        break;
                    }
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
                }
                let mut state = this.lifetime.state.lock();
                this.released.store(true, Ordering::Release);
                state.draining = false;
                drop(state);
                this.lifetime.changed.notify_all();
            }
        }

        let lifetime = VmLifetime::new().unwrap();
        {
            let mut state = lifetime.state.lock();
            state.draining = true;
        }

        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let worker_lifetime = lifetime.clone();
        let worker_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(DrainReleaser {
                work <- new_work!("asahi_mmu_lifetime_drain_releaser"),
                lifetime: worker_lifetime,
                released: worker_released,
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        // Must block until the simulated `drain_mappings()` clears `state.draining`.
        let claimed = {
            let mut state = lifetime.state.lock();
            state.blocked = true;
            state.closed = true;
            lifetime.closed.store(true, Ordering::Release);
            lifetime.wait_and_claim_close_drain(state, 0..0x4000, 0..0)
        };
        assert!(claimed.is_some());
        drop(claimed);
        assert!(released.load(Ordering::Acquire));

        {
            let state = lifetime.state.lock();
            assert!(state.blocked);
            assert!(state.closed);
            assert!(state.draining);
            assert!(lifetime.closed.load(Ordering::Acquire));
            // While `unmap_user_ranges_now()` is still running (`draining == true`),
            // `drop_mappings` does not yet consider teardown finished.
            assert!(!VmLifetime::drop_mappings_already_drained(&state));
        }

        lifetime.finish_unmap_user_ranges(true);

        {
            let state = lifetime.state.lock();
            assert!(!state.draining);
            assert!(state.closed);
            assert!(state.close_drained);
            assert!(!state.cleanup_failed);
            assert_eq!(state.active, 0);
            assert!(VmLifetime::drop_mappings_already_drained(&state));
        }
    }

    #[test]
    fn unmap_user_ranges_defers_when_jobs_are_active() {
        let lifetime = VmLifetime::new().unwrap();
        {
            let mut state = lifetime.state.lock();
            state.accept(1, None).unwrap();
        }

        let claimed = {
            let mut state = lifetime.state.lock();
            state.blocked = true;
            state.closed = true;
            lifetime.closed.store(true, Ordering::Release);
            lifetime.wait_and_claim_close_drain(state, 0x4000..0x8000, 0..0)
        };
        assert!(claimed.is_none());
        let state = lifetime.state.lock();
        assert!(state.blocked);
        assert!(state.closed);
        assert!(!state.close_drained);
        assert!(!state.draining);
        assert_eq!(state.close_ranges, Some((0x4000..0x8000, 0..0)));
        assert!(!VmLifetime::drop_mappings_already_drained(&state));
    }

    #[test]
    fn drop_mappings_waits_for_close_drain_and_records_close_failure() {
        let lifetime = VmLifetime::new().unwrap();
        {
            // Simulate `unmap_user_ranges()` having marked `closed = true` while waiting
            // for an in-flight `MappingCommit` before `unmap_user_ranges_now()` starts.
            let mut state = lifetime.state.lock();
            state.blocked = true;
            state.closed = true;
            state.commits = 1;
            assert!(!VmLifetime::drop_mappings_already_drained(&state));
            state.commits = 0;
            state.draining = true;
            assert!(!VmLifetime::drop_mappings_already_drained(&state));
        }

        // Failed close drain must mark `cleanup_failed` and keep `close_drained == false`.
        lifetime.finish_unmap_user_ranges(false);
        {
            let state = lifetime.state.lock();
            assert!(!state.draining);
            assert!(state.cleanup_failed);
            assert!(!state.close_drained);
            assert!(!VmLifetime::drop_mappings_already_drained(&state));
        }
    }

    #[test]
    fn defer_quarantine_returns_eio_on_cleanup_failed_and_wakes_on_quarantine() {
        #[pin_data]
        struct QuarantineRunner {
            #[pin]
            work: Work<Self>,
            guard: VmJobGuard,
        }

        impl_has_work! {
            impl HasWork<Self> for QuarantineRunner { self.work }
        }

        impl WorkItem for QuarantineRunner {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                this.guard.quarantine();
            }
        }

        #[pin_data]
        struct CommitReleaser {
            #[pin]
            work: Work<Self>,
            lifetime: Arc<VmLifetime>,
            #[pin]
            commit: Mutex<Option<MappingCommit>>,
        }

        impl_has_work! {
            impl HasWork<Self> for CommitReleaser { self.work }
        }

        impl WorkItem for CommitReleaser {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                for _ in 0..200 {
                    if this.lifetime.state.lock().blocked {
                        break;
                    }
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
                }
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(5));
                let commit = this.commit.lock().take();
                drop(commit);
            }
        }

        // Failed cleanup must report EIO, not EBUSY.
        let failed = VmLifetime::new().unwrap();
        {
            let mut state = failed.state.lock();
            state.blocked = true;
            state.cleanup_failed = true;
            assert_eq!(failed.wait_for_defer_quarantine(&mut state), Err(EIO));
        }

        // Closed VM reports ENOENT; unblocked VM reports Ok(None).
        let unblocked = VmLifetime::new().unwrap();
        {
            let mut state = unblocked.state.lock();
            assert_eq!(unblocked.wait_for_defer_quarantine(&mut state), Ok(None));
            state.closed = true;
            state.blocked = true;
            assert_eq!(unblocked.wait_for_defer_quarantine(&mut state), Err(ENOENT));
        }

        // Concurrent quarantine sets `blocked = true`, drains `commits`, sets
        // `quarantined = true`, and wakes waiters via `notify_all()`.
        let lifetime = VmLifetime::new().unwrap();
        let commit = {
            let mut state = lifetime.state.lock();
            state.accept(2, None).unwrap();
            state.commits = 1;
            MappingCommit {
                lifetime: lifetime.clone(),
            }
        };
        let q_lifetime = lifetime.clone();
        let c_lifetime = lifetime.clone();
        let q_worker = Arc::pin_init(
            pin_init!(QuarantineRunner {
                work <- new_work!("asahi_mmu_lifetime_quarantine_runner"),
                guard: VmJobGuard {
                    lifetime: q_lifetime,
                    epoch: 0,
                },
            }),
            GFP_KERNEL,
        )
        .unwrap();
        let c_worker = Arc::pin_init(
            pin_init!(CommitReleaser {
                work <- new_work!("asahi_mmu_lifetime_commit_releaser"),
                lifetime: c_lifetime,
                commit <- new_mutex!(Some(commit), "test commit releaser"),
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(q_worker).is_ok());
        assert!(workqueue::system_dfl().enqueue(c_worker).is_ok());

        for _ in 0..200 {
            if lifetime.state.lock().blocked {
                break;
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
        }
        {
            let mut state = lifetime.state.lock();
            assert!(state.blocked);
            assert_eq!(lifetime.wait_for_defer_quarantine(&mut state), Ok(Some(1)));
            assert!(state.quarantined);
        }
        for _ in 0..200 {
            if lifetime.state.lock().active == 1 {
                break;
            }
            kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
        }
        assert_eq!(lifetime.state.lock().active, 1);
    }

    #[test]
    fn drop_mappings_and_drain_wait_for_commits_without_stealing_close_drain() {
        #[pin_data]
        struct CommitFinisher {
            #[pin]
            work: Work<Self>,
            lifetime: Arc<VmLifetime>,
            released: Arc<AtomicBool>,
            finish_close: bool,
            #[pin]
            commit: Mutex<Option<MappingCommit>>,
        }

        impl_has_work! {
            impl HasWork<Self> for CommitFinisher { self.work }
        }

        impl WorkItem for CommitFinisher {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(5));
                let commit = this.commit.lock().take();
                this.released.store(true, Ordering::Release);
                drop(commit);
                if this.finish_close {
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(5));
                    this.lifetime.finish_unmap_user_ranges(true);
                }
            }
        }

        let can_claim_drop_drain = |s: &State| {
            s.active == 0 && !s.draining && (!s.closed || s.cleanup_failed)
        };

        // 1. Open VM waits for an active `MappingCommit` before snapshotting/draining.
        let lifetime = VmLifetime::new().unwrap();
        let commit = {
            let mut state = lifetime.state.lock();
            state.commits = 1;
            MappingCommit {
                lifetime: lifetime.clone(),
            }
        };
        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let w_lifetime = lifetime.clone();
        let w_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(CommitFinisher {
                work <- new_work!("asahi_mmu_lifetime_drop_commit_wait"),
                lifetime: w_lifetime,
                released: w_released,
                finish_close: false,
                commit <- new_mutex!(Some(commit), "drop commit wait"),
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        {
            let mut state = lifetime.state.lock();
            while state.commits != 0
                || (state.closed
                    && !state.close_drained
                    && !state.cleanup_failed
                    && state.active == 0)
            {
                lifetime.changed.wait(&mut state);
            }
            assert!(released.load(Ordering::Acquire));
            assert_eq!(state.commits, 0);
            assert!(can_claim_drop_drain(&state));
        }

        // 2. While an idle `unmap_user_ranges()` waits on commits and drains,
        // `drop_mappings()` waits until `close_drained` and never steals `draining`.
        let closing = VmLifetime::new().unwrap();
        let commit = {
            let mut state = closing.state.lock();
            state.blocked = true;
            state.closed = true;
            state.commits = 1;
            assert!(!can_claim_drop_drain(&state));
            MappingCommit {
                lifetime: closing.clone(),
            }
        };
        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let w_closing = closing.clone();
        let w_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(CommitFinisher {
                work <- new_work!("asahi_mmu_lifetime_close_commit_wait"),
                lifetime: w_closing,
                released: w_released,
                finish_close: true,
                commit <- new_mutex!(Some(commit), "close commit wait"),
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        {
            let mut state = closing.state.lock();
            while state.commits != 0
                || (state.closed
                    && !state.close_drained
                    && !state.cleanup_failed
                    && state.active == 0)
            {
                closing.changed.wait(&mut state);
            }
            assert!(released.load(Ordering::Acquire));
            assert_eq!(state.commits, 0);
            assert!(VmLifetime::drop_mappings_already_drained(&state));
            assert!(!can_claim_drop_drain(&state));
        }

        // 3. `drain_mappings()` waits while `state.commits != 0`.
        let draining = VmLifetime::new().unwrap();
        let commit = {
            let mut state = draining.state.lock();
            state.draining = true;
            state.commits = 1;
            assert!(!can_claim_drop_drain(&state));
            MappingCommit {
                lifetime: draining.clone(),
            }
        };
        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let w_draining = draining.clone();
        let w_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(CommitFinisher {
                work <- new_work!("asahi_mmu_lifetime_drain_commit_wait"),
                lifetime: w_draining,
                released: w_released,
                finish_close: false,
                commit <- new_mutex!(Some(commit), "drain commit wait"),
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        {
            let mut state = draining.state.lock();
            while state.commits != 0 {
                draining.changed.wait(&mut state);
            }
            assert!(released.load(Ordering::Acquire));
            assert_eq!(state.commits, 0);
            state.draining = false;
            state.closed = true;
            state.cleanup_failed = true;
            assert!(can_claim_drop_drain(&state));
        }
    }

    #[test]
    fn failed_job_disables_reclaim_after_guard_drop() {
        let lifetime = VmLifetime::new().unwrap();
        assert!(lifetime.can_reclaim());
        assert!(!lifetime.reclaim_disabled());

        let epoch = {
            let mut state = lifetime.state.lock();
            let epoch = state.accept(1, None).unwrap();
            lifetime.has_active.store(true, Ordering::Release);
            epoch
        };
        let guard = VmJobGuard {
            lifetime: lifetime.clone(),
            epoch,
        };
        assert!(!lifetime.can_reclaim());
        guard.disable_reclaim();
        drop(guard);

        assert!(lifetime.reclaim_disabled());
        assert!(!lifetime.can_reclaim());
    }

    #[test]
    fn healthy_job_remains_reclaimable_after_guard_drop() {
        let lifetime = VmLifetime::new().unwrap();
        let epoch = {
            let mut state = lifetime.state.lock();
            let epoch = state.accept(1, None).unwrap();
            lifetime.has_active.store(true, Ordering::Release);
            epoch
        };
        let guard = VmJobGuard {
            lifetime: lifetime.clone(),
            epoch,
        };
        assert!(!lifetime.can_reclaim());
        drop(guard);

        assert!(!lifetime.reclaim_disabled());
        assert!(lifetime.can_reclaim());
    }

    #[test]
    fn purge_commit_allows_active_jobs_and_excludes_lifetime_barriers() {
        let lifetime = VmLifetime::new().unwrap();
        assert!(lifetime.can_purge());

        // Active healthy jobs do not block advised-page purge.
        let epoch = {
            let mut state = lifetime.state.lock();
            let epoch = state.accept(1, None).unwrap();
            lifetime.has_active.store(true, Ordering::Release);
            epoch
        };
        let guard = VmJobGuard {
            lifetime: lifetime.clone(),
            epoch,
        };
        assert!(!lifetime.can_reclaim());
        assert!(lifetime.can_purge());

        // Holding a purge commit blocks a second concurrent commit and marks purge_in_flight.
        let commit = lifetime.try_purge_commit().unwrap();
        assert!(!lifetime.can_purge());
        assert!(!lifetime.can_reclaim());
        assert!(lifetime.try_purge_commit().is_none());
        assert!(lifetime.purge_in_flight());
        assert_eq!(lifetime.state.lock().commits, 0);
        drop(commit);
        assert!(!lifetime.purge_in_flight());
        assert!(lifetime.can_purge());

        // Quarantine, draining, closed, cleanup_failed, and disable_reclaim all block purge.
        {
            let mut state = lifetime.state.lock();
            state.blocked = true;
            assert!(!lifetime.can_purge());
            assert!(lifetime.try_purge_commit().is_none());
            state.blocked = false;

            state.quarantined = true;
            assert!(!lifetime.can_purge());
            assert!(lifetime.try_purge_commit().is_none());
            state.quarantined = false;

            state.draining = true;
            assert!(!lifetime.can_purge());
            assert!(lifetime.try_purge_commit().is_none());
            state.draining = false;

            state.closed = true;
            assert!(!lifetime.can_purge());
            assert!(lifetime.try_purge_commit().is_none());
            state.closed = false;

            state.cleanup_failed = true;
            assert!(!lifetime.can_purge());
            assert!(lifetime.try_purge_commit().is_none());
            state.cleanup_failed = false;
        }
        assert!(lifetime.can_purge());

        guard.disable_reclaim();
        assert!(!lifetime.can_purge());
        assert!(lifetime.try_purge_commit().is_none());
        drop(guard);
    }

    #[test]
    fn quarantine_waits_for_active_purge_commit() {
        #[pin_data]
        struct CommitReleaser {
            #[pin]
            work: Work<Self>,
            lifetime: Arc<VmLifetime>,
            #[pin]
            commit: Mutex<Option<PurgeCommit>>,
            released: Arc<AtomicBool>,
        }

        impl_has_work! {
            impl HasWork<Self> for CommitReleaser { self.work }
        }

        impl WorkItem for CommitReleaser {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                for _ in 0..200 {
                    if this.lifetime.state.try_lock().is_some_and(|s| s.blocked) {
                        break;
                    }
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
                }
                let commit = this.commit.lock().take();
                this.released.store(true, Ordering::Release);
                drop(commit);
            }
        }

        let lifetime = VmLifetime::new().unwrap();
        let epoch = {
            let mut state = lifetime.state.lock();
            let epoch = state.accept(1, None).unwrap();
            lifetime.has_active.store(true, Ordering::Release);
            epoch
        };
        let guard = VmJobGuard {
            lifetime: lifetime.clone(),
            epoch,
        };
        let commit = lifetime.try_purge_commit().unwrap();
        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let worker_lifetime = lifetime.clone();
        let worker_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(CommitReleaser {
                work <- new_work!("asahi_lifetime_purge_commit_releaser"),
                lifetime: worker_lifetime,
                commit <- new_mutex!(Some(commit), "asahi_lifetime_test_purge_commit"),
                released: worker_released,
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        guard.quarantine();
        assert!(released.load(Ordering::Acquire));
        assert!(lifetime.state.lock().quarantined);
        assert!(!lifetime.purge_in_flight());
        assert!(!lifetime.can_purge());
        assert!(lifetime.try_purge_commit().is_none());
        drop(guard);
    }

    #[test]
    fn close_drain_waits_for_active_purge_commit() {
        #[pin_data]
        struct ClosePurgeReleaser {
            #[pin]
            work: Work<Self>,
            lifetime: Arc<VmLifetime>,
            #[pin]
            commit: Mutex<Option<PurgeCommit>>,
            released: Arc<AtomicBool>,
        }

        impl_has_work! {
            impl HasWork<Self> for ClosePurgeReleaser { self.work }
        }

        impl WorkItem for ClosePurgeReleaser {
            type Pointer = Arc<Self>;

            fn run(this: Arc<Self>) {
                for _ in 0..200 {
                    if this.lifetime.closed.load(Ordering::Acquire) {
                        break;
                    }
                    kernel::time::delay::fsleep(kernel::time::Delta::from_millis(1));
                }
                let commit = this.commit.lock().take();
                this.released.store(true, Ordering::Release);
                drop(commit);
            }
        }

        let lifetime = VmLifetime::new().unwrap();
        let commit = lifetime.try_purge_commit().unwrap();
        let released = Arc::new(AtomicBool::new(false), GFP_KERNEL).unwrap();
        let worker_lifetime = lifetime.clone();
        let worker_released = released.clone();
        let worker = Arc::pin_init(
            pin_init!(ClosePurgeReleaser {
                work <- new_work!("asahi_lifetime_close_purge_releaser"),
                lifetime: worker_lifetime,
                commit <- new_mutex!(Some(commit), "asahi_lifetime_test_close_purge"),
                released: worker_released,
            }),
            GFP_KERNEL,
        )
        .unwrap();
        assert!(workqueue::system_dfl().enqueue(worker).is_ok());

        let claimed = {
            let mut state = lifetime.state.lock();
            state.blocked = true;
            state.closed = true;
            lifetime.closed.store(true, Ordering::Release);
            lifetime.wait_and_claim_close_drain(state, 0..0x4000, 0..0)
        };
        assert!(claimed.is_some());
        drop(claimed);
        assert!(released.load(Ordering::Acquire));
        assert!(!lifetime.purge_in_flight());
        lifetime.finish_unmap_user_ranges(true);
    }

    #[test]
    fn purge_commit_drop_under_fs_reclaim_has_no_lock_inversion() {
        struct ShrinkerCtx {
            lifetime: Arc<VmLifetime>,
            scanned: AtomicBool,
        }

        unsafe extern "C" fn count_objects(
            raw: *mut kernel::bindings::shrinker,
            _sc: *mut kernel::bindings::shrink_control,
        ) -> kernel::ffi::c_ulong {
            // SAFETY: `raw` points to the live shrinker registered below until `shrinker_free`.
            let ctx = unsafe { &*((*raw).private_data as *const ShrinkerCtx) };
            usize::from(!ctx.scanned.load(Ordering::Acquire))
        }

        unsafe extern "C" fn scan_objects(
            raw: *mut kernel::bindings::shrinker,
            _sc: *mut kernel::bindings::shrink_control,
        ) -> kernel::ffi::c_ulong {
            // SAFETY: `raw` points to the live shrinker registered below until `shrinker_free`.
            let ctx = unsafe { &*((*raw).private_data as *const ShrinkerCtx) };
            if ctx.scanned.swap(true, Ordering::AcqRel) {
                return 0;
            }
            // `drop_slab()` skips `fs_reclaim_acquire()`, unlike kswapd and
            // direct/proactive reclaim; acquire `fs_reclaim` explicitly under
            // lockdep so any blocking lock of `state` in `Drop` is caught.
            #[cfg(CONFIG_LOCKDEP)]
            // SAFETY: Pairs with `fs_reclaim_release` immediately below.
            unsafe {
                kernel::bindings::fs_reclaim_acquire(kernel::bindings::GFP_KERNEL)
            };
            let commit = ctx.lifetime.try_purge_commit();
            assert!(commit.is_some());
            drop(commit);
            #[cfg(CONFIG_LOCKDEP)]
            // SAFETY: Matches `fs_reclaim_acquire` above.
            unsafe {
                kernel::bindings::fs_reclaim_release(kernel::bindings::GFP_KERNEL)
            };
            1
        }

        let lifetime = VmLifetime::new().unwrap();
        // Record `VM job lifetime -> fs_reclaim` under lockdep, matching
        // `reserve_deferred_user_unmaps()`, `hold()`, and `drop_mappings()`.
        {
            let mut state = lifetime.state.lock();
            state.unmaps.reserve(1, GFP_KERNEL).unwrap();
        }

        let ctx = KBox::new(
            ShrinkerCtx {
                lifetime: lifetime.clone(),
                scanned: AtomicBool::new(false),
            },
            GFP_KERNEL,
        )
        .unwrap();

        // SAFETY: Static format string with no arguments; shrinker is freed below before `ctx`.
        let raw = unsafe {
            kernel::bindings::shrinker_alloc(0, c_str!("asahi-lifetime-lockdep-test").as_char_ptr())
        };
        assert!(!raw.is_null());
        // SAFETY: Exclusively owned unregistered shrinker; `shrinker_free` drains callbacks.
        unsafe {
            (*raw).count_objects = Some(count_objects);
            (*raw).scan_objects = Some(scan_objects);
            (*raw).private_data = core::ptr::from_ref(&*ctx).cast_mut().cast();
            (*raw).seeks = 2;
            kernel::bindings::shrinker_register(raw);
            kernel::bindings::drop_slab();
            kernel::bindings::shrinker_free(raw);
        }
        assert!(ctx.scanned.load(Ordering::Acquire));
        assert!(!lifetime.purge_in_flight());
    }
}
