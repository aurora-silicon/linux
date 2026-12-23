// SPDX-License-Identifier: GPL-2.0-only

//! Keeps memory that lost a GPU-cached mapping until the jobs that can have used it are off the
//! GPU.
//!
//! Invalidating the TLB ends new accesses through a mapping. It does not write back lines that a
//! running job left dirty in the GPU's caches, so the pages may only be freed once that job is off
//! the GPU.
//!
//! What says so is a stamp that the GPU has reached, a restart of the GPU or its stop. That dirty
//! lines are in memory by then is an assumption, for a job that retires as much as for one that a
//! restart ends: the driver relies on it, and nothing here can check it.
//!
//! Each VM counts its running jobs in two groups. New jobs join the newest one. What is held waits
//! for both groups. Once the older one is empty, new jobs join that one, and the group they leave
//! can only shrink. So held memory waits for the jobs that ran at that moment and for those that
//! started before the older group was empty, but for no later one: a program that always has a job
//! running cannot keep memory held.

use core::sync::atomic::{AtomicPtr, Ordering};
use kernel::prelude::*;
use kernel::rbtree::RBTree;
use kernel::sync::aref::ARef;
use kernel::sync::{new_spinlock_irq, Arc, SpinLockIrq};
use kernel::time::{delay::fsleep, Delta, Instant, Monotonic};

use crate::gem::{self, AuroraBo, FileMem, Ledger};
use crate::shim;
use crate::vm::VmMapping;

/// Once more than this is held for a client, over all its VMs, a VM_BIND of that client that adds
/// to it waits for the client's own jobs, and memory reclaim leaves its cached objects alone.
pub(crate) const HOLD_LIMIT: u64 = 256 << 20;
/// How long an ioctl waits for held memory. What is still held then stays held, and counts for the
/// client. A job may hang, or wait for what the calling thread does next, so the wait has an end.
const HOLD_WAIT: Delta = Delta::from_millis(100);
const POLL: Delta = Delta::from_micros(500);

pub(crate) enum Held {
    /// Nothing yet: a node allocated before its caller changes any mapping.
    Empty,
    /* Only kept, and then dropped. */
    Objects(#[allow(dead_code)] KVVec<ARef<AuroraBo>>),
    Mappings(#[allow(dead_code)] RBTree<u64, VmMapping>),
    /// An object `gem::purge_advised` marked purged, whose pages are still there.
    Purge(ARef<AuroraBo>),
}

pub(crate) struct HeldNode {
    held: Held,
    bytes: u64,
    /// Whether `file` and `ledger` count `bytes` as waiting for jobs.
    counted: bool,
    file: Arc<FileMem>,
    ledger: Arc<Ledger>,
    next: Option<KBox<HeldNode>>,
}

impl HeldNode {
    pub(crate) fn new(
        file: &Arc<FileMem>, ledger: &Arc<Ledger>, flags: kernel::alloc::Flags,
    ) -> Result<KBox<Self>> {
        Ok(KBox::new(
            Self {
                held: Held::Empty,
                bytes: 0,
                counted: false,
                file: file.clone(),
                ledger: ledger.clone(),
                next: None,
            },
            flags,
        )?)
    }

    /// `bytes` is what lost its mapping. That can be less than the size of the objects.
    pub(crate) fn fill(mut node: KBox<Self>, held: Held, bytes: u64) -> KBox<Self> {
        node.held = held;
        node.bytes = bytes;
        node
    }

    /// Counts the node as waiting until it is dropped.
    fn count(&mut self) {
        self.counted = true;
        self.file.note_waiting(self.bytes);
        self.ledger.note_waiting(self.bytes);
    }
}

impl Drop for HeldNode {
    fn drop(&mut self) {
        /* The memory first, so that who waits for the count to fall finds it free. */
        self.held = Held::Empty;
        if self.counted {
            self.file.note_freed(self.bytes);
            self.ledger.note_freed(self.bytes);
        }
    }
}

struct HeldList {
    head: Option<KBox<HeldNode>>,
}

impl HeldList {
    const fn new() -> Self { Self { head: None } }

    fn is_empty(&self) -> bool { self.head.is_none() }

    fn push(&mut self, mut node: KBox<HeldNode>) {
        node.next = self.head.take();
        self.head = Some(node);
    }

    fn pop(&mut self) -> Option<KBox<HeldNode>> {
        let mut node = self.head.take()?;
        self.head = node.next.take();
        Some(node)
    }

    fn append(&mut self, mut other: Self) {
        while let Some(node) = other.pop() { self.push(node); }
    }

    /// Frees what is in the list. Takes reservations, so not for memory reclaim.
    fn free(mut self) {
        while let Some(node) = self.pop() {
            if let Held::Purge(bo) = &node.held { gem::finish_purge(bo); }
        }
    }
}

impl Drop for HeldList {
    fn drop(&mut self) {
        /* One at a time: dropping the first node with the others behind it would recurse. */
        while self.pop().is_some() {}
    }
}

/// Frees what is no longer held from a work item: the last job retires in the interrupt handler,
/// and memory reclaim may hold the reservations that freeing takes.
#[pin_data(PinnedDrop)]
pub(crate) struct HeldReaper {
    #[pin]
    ready: SpinLockIrq<HeldList>,
    work: AtomicPtr<shim::WorkCtx>,
}

// SAFETY: `ready` is locked and `work` is a work item, which any thread may queue.
unsafe impl Send for HeldReaper {}
// SAFETY: as above.
unsafe impl Sync for HeldReaper {}

impl HeldReaper {
    pub(crate) fn new() -> Result<Arc<Self>> {
        let reaper = Arc::pin_init(
            pin_init!(Self {
                ready <- new_spinlock_irq!(HeldList::new()),
                work: AtomicPtr::new(core::ptr::null_mut()),
            }),
            GFP_KERNEL,
        )?;
        let ctx = core::ptr::from_ref(&*reaper).cast_mut().cast();
        let work = shim::work_alloc(held_reaper_cb, ctx);
        if work.is_null() {
            return Err(ENOMEM);
        }
        reaper.work.store(work, Ordering::Release);
        Ok(reaper)
    }

    /// Neither sleeps nor allocates.
    fn defer(&self, ready: HeldList) {
        if ready.is_empty() {
            return;
        }
        self.ready.lock().append(ready);
        shim::work_queue(self.work.load(Ordering::Acquire));
    }

    /// Waits until all that was handed over is freed.
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn flush(&self) { shim::work_flush(self.work.load(Ordering::Acquire)); }
}

#[pinned_drop]
impl PinnedDrop for HeldReaper {
    fn drop(self: Pin<&mut Self>) {
        /* Waits for a running pass. What is still queued is freed with `ready`. */
        shim::work_destroy(self.work.load(Ordering::Acquire));
    }
}

extern "C" fn held_reaper_cb(ctx: *mut core::ffi::c_void) {
    // SAFETY: `ctx` is the `HeldReaper` that owns this work item and destroys it, waiting for this
    // callback, before it goes away.
    let reaper = unsafe { &*ctx.cast::<HeldReaper>() };
    let ready = core::mem::replace(&mut *reaper.ready.lock(), HeldList::new());
    ready.free();
}

struct State {
    /// The group that new jobs join.
    newest: usize,
    /// The jobs of each group that may still be on the GPU.
    running: [u32; 2],
    /// What was held while the group was the newest.
    held: [HeldList; 2],
}

impl State {
    /// Takes what no running job can have used. The caller frees it without the lock.
    fn take_ready(&mut self) -> HeldList {
        let mut ready = HeldList::new();
        loop {
            let older = self.newest ^ 1;
            if self.running[older] != 0 {
                break;
            }
            while let Some(node) = self.held[older].pop() { ready.push(node); }
            if self.held[self.newest].is_empty() {
                break;
            }
            self.newest = older;
        }
        ready
    }
}

/// The running jobs of a VM and the memory held for them. Each job has a reference, so what a VM
/// leaves behind stays until its last job is off the GPU.
#[pin_data]
pub(crate) struct VmJobs {
    #[pin]
    state: SpinLockIrq<State>,
    reaper: Arc<HeldReaper>,
}

// SAFETY: `state` is locked, and what it holds are references to objects any thread may drop.
unsafe impl Send for VmJobs {}
// SAFETY: as above.
unsafe impl Sync for VmJobs {}

impl VmJobs {
    pub(crate) fn new(reaper: &Arc<HeldReaper>) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                state <- new_spinlock_irq!(State {
                    newest: 0,
                    running: [0; 2],
                    held: [HeldList::new(), HeldList::new()],
                }),
                reaper: reaper.clone(),
            }),
            GFP_KERNEL,
        )
    }

    /// Counts a job, before the GPU can see it.
    pub(crate) fn start(jobs: &Arc<Self>) -> Job {
        let group = {
            let mut s = jobs.state.lock();
            let group = s.newest;
            s.running[group] += 1;
            group
        };
        Job { jobs: jobs.clone(), group }
    }

    pub(crate) fn running(&self) -> bool { self.state.lock().running != [0; 2] }

    /// Frees `node` once every job that runs now has retired, at once if none does. The caller has
    /// ended new accesses first: changed the page table and invalidated the TLB.
    pub(crate) fn hold(&self, mut node: KBox<HeldNode>) {
        if !self.running() {
            return;
        }
        node.count();
        let ready = {
            let mut s = self.state.lock();
            let newest = s.newest;
            s.held[newest].push(node);
            s.take_ready()
        };
        ready.free();
    }

    /// Like [`Self::hold`] for memory reclaim, which must not free `node` here: returns whether
    /// it is held, or drops it if no job runs.
    pub(crate) fn hold_if_running(&self, mut node: KBox<HeldNode>) -> bool {
        if !self.running() {
            return false;
        }
        node.count();
        let ready = {
            let mut s = self.state.lock();
            let newest = s.newest;
            s.held[newest].push(node);
            s.take_ready()
        };
        self.reaper.defer(ready);
        true
    }
}

/// Waits until at most [`HOLD_LIMIT`] is held for `file`, for a bounded time.
pub(crate) fn wait_below_limit(file: &FileMem) {
    let start = Instant::<Monotonic>::now();
    while file.waiting() > HOLD_LIMIT
        && start.elapsed() < HOLD_WAIT
        && !shim::cond_resched_or_fatal()
    {
        fsleep(POLL);
    }
}

/// Repeats `f` for a bounded time while it finds no memory although `waiting` bytes are about to
/// be freed.
pub(crate) fn retry_while_waiting<T>(
    waiting: impl Fn() -> u64, mut f: impl FnMut() -> Result<T>,
) -> Result<T> {
    let start = Instant::<Monotonic>::now();
    loop {
        /* Before `f`: memory freed while it ran is worth another try. */
        let more = waiting() != 0;
        match f() {
            Err(e)
                if e == ENOMEM
                    && more
                    && start.elapsed() < HOLD_WAIT
                    && !shim::cond_resched_or_fatal() =>
            {
                fsleep(POLL)
            }
            r => return r,
        }
    }
}

/// A job that may be on the GPU. Dropping it says that it no longer is; that may happen in the
/// interrupt handler.
pub(crate) struct Job {
    jobs: Arc<VmJobs>,
    group: usize,
}

impl Job {
    pub(crate) fn same_vm(&self, other: &Self) -> bool { Arc::ptr_eq(&self.jobs, &other.jobs) }

    /// One job that keeps all that `self` and `other`, of the same VM, keep: the one in the older
    /// group, since nothing held after it joined can be freed before it ends.
    pub(crate) fn merge(self, other: Self) -> Self {
        let newest = self.jobs.state.lock().newest;
        if self.group == newest { other } else { self }
    }

    /// Never lets go of what this job keeps, because nothing says that the GPU is done with it.
    pub(crate) fn keep(self) {
        kernel::pr_warn_once!("drm_aurora: a job was dropped unfinished; keeping its memory\n");
        core::mem::forget(self);
    }
}

impl Drop for Job {
    fn drop(&mut self) {
        let ready = {
            let mut s = self.jobs.state.lock();
            s.running[self.group] -= 1;
            s.take_ready()
        };
        self.jobs.reaper.defer(ready);
    }
}

#[kernel::macros::kunit_tests(aurora_hold)]
mod tests {
    use super::*;
    use crate::chip::{self, ChipSpec, PAGE_SIZE};
    use crate::driver::AuroraDrmDriver;
    use crate::fence::{FwTimes, StampSlot};
    use crate::file::{FileQuota, QuotaKind};
    use crate::uat::Uat;
    use crate::v27_2_rt::{Tier3CursorGate, COMP_QUEUES, FS_QUEUES};
    use crate::vm::Vm;
    use kernel::device::{Bound, Device};
    use kernel::{bindings, drm, platform, uapi};

    const SIZE: u64 = 4 * PAGE_SIZE as u64;
    const VA: u64 = 0x10_0000_0000;
    const UNCACHED: u32 = uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_READ
        | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_WRITE;
    const CACHED: u32 = UNCACHED | uapi::drm_aurora_vm_bind_prot_DRM_AURORA_VM_PROT_CACHED;

    /// A platform device that no driver binds.
    struct TestDevice(*mut bindings::platform_device);

    impl TestDevice {
        fn new() -> Result<Self> {
            // SAFETY: The name is a C string, which is copied.
            let pdev = unsafe {
                bindings::platform_device_alloc(
                    c"aurora-hold-kunit".as_ptr().cast(),
                    bindings::PLATFORM_DEVID_AUTO,
                )
            };
            if pdev.is_null() {
                return Err(ENOMEM);
            }
            // SAFETY: The new device is private to the test. Direct DMA with a 64-bit mask.
            let ret = unsafe {
                (*pdev).dev.coherent_dma_mask = u64::MAX;
                (*pdev).dev.dma_mask = &raw mut (*pdev).dev.coherent_dma_mask;
                bindings::platform_device_add(pdev)
            };
            if ret != 0 {
                // SAFETY: It was not added, so this drops the only reference.
                unsafe { bindings::platform_device_put(pdev) };
                return Err(Error::from_errno(ret));
            }
            Ok(Self(pdev))
        }

        fn platform(&self) -> &platform::Device<Bound> {
            // SAFETY: `platform::Device` is a transparent `struct platform_device`, alive as long
            // as `self`. No driver can unbind from it.
            unsafe { &*self.0.cast() }
        }
    }

    impl Drop for TestDevice {
        fn drop(&mut self) {
            // SAFETY: Added by `new`, and nothing else unregisters it.
            unsafe { bindings::platform_device_unregister(self.0) };
        }
    }

    /// What `probe` sets up, without firmware. The device goes last.
    struct Rig {
        reaper: Arc<HeldReaper>,
        ledger: Arc<Ledger>,
        uat: Arc<Uat>,
        spec: &'static ChipSpec,
        drm: drm::UnregisteredDevice<AuroraDrmDriver>,
        dev: TestDevice,
    }

    impl Rig {
        fn new() -> Result<Self> {
            let spec = chip::lookup_by_id(0x8132).ok_or(ENODEV)?;
            let dev = TestDevice::new()?;
            let drm = drm::UnregisteredDevice::<AuroraDrmDriver>::new(dev.platform(), Ok(()))?;
            let ledger = Ledger::new(1 << 30, 1 << 30).with_private_heap(4 << 30);
            Ok(Self {
                reaper: HeldReaper::new()?,
                ledger: Arc::new(ledger, GFP_KERNEL)?,
                uat: Uat::new(core::ptr::null_mut(), spec)?,
                spec,
                drm,
                dev,
            })
        }

        fn device(&self) -> &Device<Bound> { self.dev.platform().as_ref() }

        fn vm(&self, client: &Arc<FileMem>) -> Result<Arc<Vm>> {
            let quota = FileQuota::new(self.spec)?;
            let claim = quota.claim(QuotaKind::VmObject)?;
            // SAFETY: The device lives as long as `self`.
            let raw_dev = unsafe { &raw mut (*self.dev.0).dev };
            /* Only compared, never followed. */
            let owner = Arc::as_ptr(client).cast_mut().cast();
            Vm::new(
                &self.drm, raw_dev, owner, self.spec, self.uat.clone(), quota, claim,
                &self.ledger, client, &self.reaper, 1, 0, 0,
            )
        }

        /// A new object private to `vm`, mapped at `va`.
        fn map(
            &self, vm: &Vm, client: &Arc<FileMem>, va: u64, prot: u32,
        ) -> Result<ARef<AuroraBo>> {
            let bo = gem::create_user_bo(
                &self.drm,
                SIZE as usize,
                uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_VM_PRIVATE,
                1,
                Some(vm.uid()),
                &self.ledger,
                client,
            )?;
            vm.bind_bo(self.device(), &bo, va, 0, SIZE, prot, false)?;
            Ok(bo)
        }

        fn unmap(&self, vm: &Vm, va: u64) -> Result {
            let op = uapi::drm_aurora_vm_bind_op {
                op: uapi::drm_aurora_vm_bind_op_type_DRM_AURORA_VM_BIND_OP_UNMAP,
                va,
                size: SIZE,
                ..Default::default()
            };
            vm.bind_batch(self.device(), &[(op, None)])
        }
    }

    fn client() -> Result<Arc<FileMem>> { Ok(Arc::new(FileMem::new(), GFP_KERNEL)?) }

    /// What the client's objects and VMs take, freed or not.
    fn used(client: &FileMem) -> u64 { client.bytes().0 }

    /// A command on a queue of its own, as far as the driver can tell on the GPU until the stamp
    /// says otherwise.
    struct Command {
        slot: Arc<StampSlot>,
        stamp: u64,
    }

    impl Command {
        fn start(vm: &Vm) -> Result<Self> {
            let slot = Arc::pin_init(
                StampSlot::new_with_base(1, 0, core::ptr::null_mut()), GFP_KERNEL,
            )?;
            let stamp = Self::push(&slot, vm)?;
            Ok(Self { slot, stamp })
        }

        fn push(slot: &StampSlot, vm: &Vm) -> Result<u64> {
            let mut prep = slot.prepare_with_flags(true, Some(vm.jobs()), GFP_KERNEL)?;
            Ok(slot.push_full(&mut prep, None, FwTimes::None)?.1)
        }

        fn retire(&self) { self.slot.retire_hardirq(self.stamp, 1); }
    }

    #[test]
    fn unmapped_memory_waits_for_the_running_job() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        let command = Command::start(&vm)?;
        rig.unmap(&vm, VA)?;
        drop(bo);
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);
        assert_eq!(client.waiting(), SIZE);
        assert_eq!(rig.ledger.waiting(), SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        assert_eq!(client.waiting(), 0);
        assert_eq!(rig.ledger.waiting(), 0);
        Ok(())
    }

    /// Mapping something else at the address removes the mapping just as well.
    #[test]
    fn replaced_memory_waits_for_the_running_job() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;

        let old = rig.map(&vm, &client, VA, CACHED)?;
        let before = used(&client);
        let command = Command::start(&vm)?;
        let new = rig.map(&vm, &client, VA, CACHED)?;
        drop(old);
        assert_eq!(used(&client), before + SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        drop(new);
        Ok(())
    }

    #[test]
    fn memory_is_freed_at_once_if_no_job_can_have_cached_it() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        rig.unmap(&vm, VA)?;
        drop(bo);
        assert_eq!(used(&client), before);

        let bo = rig.map(&vm, &client, VA, UNCACHED)?;
        let command = Command::start(&vm)?;
        rig.unmap(&vm, VA)?;
        drop(bo);
        assert_eq!(used(&client), before);
        command.retire();
        Ok(())
    }

    #[test]
    fn evicted_memory_waits_for_the_running_job() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        let command = Command::start(&vm)?;
        vm.evict_user_mappings_to_scratch();
        drop(bo);
        assert_eq!(used(&client), before + SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        Ok(())
    }

    #[test]
    fn memory_outlives_its_vm_until_the_job_retires() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;

        drop(rig.map(&vm, &client, VA, CACHED)?);
        let command = Command::start(&vm)?;
        drop(vm);
        assert_eq!(used(&client), SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), 0);
        Ok(())
    }

    #[test]
    fn purged_pages_wait_for_the_running_job() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        assert_eq!(gem::madvise(&bo, true)?, 1);
        let command = Command::start(&vm)?;
        assert!(vm.purge_advised_pages(u64::MAX) >= SIZE);
        assert_eq!(bo.resident_bytes(), SIZE);

        /* Lost for the client from here on, whatever it does next. */
        assert_eq!(gem::madvise(&bo, false)?, 0);
        assert!(vm.bind_bo(rig.device(), &bo, VA, 0, SIZE, CACHED, false).is_err());
        assert_eq!(vm.purge_advised_pages(u64::MAX), 0);

        command.retire();
        rig.reaper.flush();
        assert_eq!(bo.resident_bytes(), 0);
        assert_eq!(client.waiting(), 0);
        assert_eq!(gem::madvise(&bo, false)?, 0);

        /* Without a job, at once. */
        let bo = rig.map(&vm, &client, VA + SIZE, CACHED)?;
        assert_eq!(gem::madvise(&bo, true)?, 1);
        assert!(vm.purge_advised_pages(u64::MAX) >= SIZE);
        assert_eq!(bo.resident_bytes(), 0);
        Ok(())
    }

    /// The object's cached mapping is gone, and the one that is left is not cached.
    #[test]
    fn purge_counts_a_cached_mapping_that_is_already_gone() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        vm.bind_bo(rig.device(), &bo, VA + SIZE, 0, SIZE, UNCACHED, false)?;
        let command = Command::start(&vm)?;
        rig.unmap(&vm, VA)?;
        assert_eq!(gem::madvise(&bo, true)?, 1);
        assert!(vm.purge_advised_pages(u64::MAX) >= SIZE);
        assert_eq!(bo.resident_bytes(), SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(bo.resident_bytes(), 0);
        Ok(())
    }

    /// An aborted command has signalled its fence, but may still be on the GPU.
    #[test]
    fn aborted_job_keeps_memory_until_the_gpu_is_done() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        for restarted in [false, true] {
            let command = Command::start(&vm)?;
            command.slot.abort_all(EIO);
            assert_eq!(command.slot.in_flight(), 0);
            /* Unmapped after the abort, as a client does that sees the error. */
            let bo = rig.map(&vm, &client, VA, CACHED)?;
            rig.unmap(&vm, VA)?;
            drop(bo);
            rig.reaper.flush();
            assert_eq!(used(&client), before + SIZE);

            if restarted { command.slot.settle_aborted(); } else { command.retire(); }
            rig.reaper.flush();
            assert_eq!(used(&client), before);
        }
        Ok(())
    }

    /// The firmware reports the error of a command before its stamp moves.
    #[test]
    fn failed_job_keeps_memory_until_its_stamp() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        let command = Command::start(&vm)?;
        assert!(command.slot.fail_entry(command.stamp, EIO));
        assert_eq!(command.slot.in_flight(), 0);
        rig.unmap(&vm, VA)?;
        drop(bo);
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);

        command.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        Ok(())
    }

    #[test]
    fn a_program_that_never_pauses_gets_its_memory_back() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let first = rig.map(&vm, &client, VA, CACHED)?;
        let second = rig.map(&vm, &client, VA + SIZE, CACHED)?;
        let full = used(&client);

        let a = Command::start(&vm)?;
        rig.unmap(&vm, VA)?;
        drop(first);
        let b = Command::start(&vm)?;
        rig.unmap(&vm, VA + SIZE)?;
        drop(second);
        let c = Command::start(&vm)?;
        assert_eq!(used(&client), full);

        a.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), full - SIZE);

        /* `c` started while `a` still ran, so it counts too, but nothing later does. */
        let d = Command::start(&vm)?;
        b.retire();
        c.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), full - 2 * SIZE);
        assert!(vm.jobs().running());
        d.retire();
        assert!(!vm.jobs().running());
        Ok(())
    }

    #[test]
    fn all_vms_of_a_client_share_the_limit() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let (one, two) = (rig.vm(&client)?, rig.vm(&client)?);
        drop(rig.map(&one, &client, VA, CACHED)?);
        drop(rig.map(&two, &client, VA, CACHED)?);
        let kept = rig.map(&one, &client, VA + SIZE, CACHED)?;
        let (a, b) = (Command::start(&one)?, Command::start(&two)?);
        rig.unmap(&one, VA)?;
        rig.unmap(&two, VA)?;
        assert_eq!(client.waiting(), 2 * SIZE);

        /* As if as much as is allowed were held already. The job hangs, but the wait ends. */
        client.note_waiting(HOLD_LIMIT);
        let start = Instant::<Monotonic>::now();
        wait_below_limit(&client);
        assert!(start.elapsed() >= HOLD_WAIT);
        /* Reclaim does not wait, and leaves the client's cached objects alone. */
        assert_eq!(gem::madvise(&kept, true)?, 1);
        let _ = one.purge_advised_pages(u64::MAX);
        assert_eq!(gem::madvise(&kept, false)?, 1);
        assert_eq!(client.waiting(), HOLD_LIMIT + 2 * SIZE);
        client.note_freed(HOLD_LIMIT);

        a.retire();
        b.retire();
        rig.reaper.flush();
        assert_eq!(client.waiting(), 0);
        Ok(())
    }

    #[test]
    fn a_job_that_hangs_holds_nothing_of_another_client() -> Result {
        let rig = Rig::new()?;
        let (hung, other) = (client()?, client()?);
        let (hung_vm, other_vm) = (rig.vm(&hung)?, rig.vm(&other)?);
        let before = used(&other);
        let command = Command::start(&hung_vm)?;
        drop(rig.map(&hung_vm, &hung, VA, CACHED)?);
        rig.unmap(&hung_vm, VA)?;
        assert_eq!(hung.waiting(), SIZE);

        drop(rig.map(&other_vm, &other, VA, CACHED)?);
        rig.unmap(&other_vm, VA)?;
        assert_eq!(other.waiting(), 0);
        assert_eq!(used(&other), before);
        command.retire();
        Ok(())
    }

    #[test]
    fn an_allocation_retries_only_while_memory_is_about_to_be_freed() {
        let mut tries = 0;
        let r: Result = retry_while_waiting(|| 0, || {
            tries += 1;
            Err(ENOMEM)
        });
        assert_eq!(r, Err(ENOMEM));
        assert_eq!(tries, 1);

        let mut tries = 0;
        let r = retry_while_waiting(|| 1, || {
            tries += 1;
            if tries < 3 { Err(ENOMEM) } else { Ok(tries) }
        });
        assert_eq!(r, Ok(3));

        /* A job that hangs does not keep the caller either. */
        let r: Result = retry_while_waiting(|| 1, || Err(ENOMEM));
        assert_eq!(r, Err(ENOMEM));
    }

    /// The M5 cell of a failed command still has the stamp before it. The driver then goes by the
    /// newest stamp that was there, which must not be the failed command's.
    #[test]
    fn failed_m5_compute_keeps_memory_until_its_own_stamp() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let bo = rig.map(&vm, &client, VA, CACHED)?;
        let command = Command::start(&vm)?;
        let slot = &command.slot;
        assert!(slot.fail_entry(command.stamp, EIO));
        assert_eq!(slot.retired_lockless(), command.stamp);
        rig.unmap(&vm, VA)?;
        drop(bo);

        /* As the recovery does before it restarts the GPU, and a second report of the error. */
        for _ in 0..2 {
            slot.retire_hardirq(slot.m5_compute_stamp(0), 1);
        }
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);

        slot.retire_hardirq(slot.m5_compute_stamp((command.stamp as u32) << 8), 1);
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        Ok(())
    }

    /// One slot for all clients, as on Tier 3, with the gate that reads the stamps.
    fn tier3(vm: &Vm) -> Result<(Command, KBox<Tier3CursorGate>)> {
        let command = Command::start(vm)?;
        command.slot.expect_reached();
        Ok((command, Tier3CursorGate::new_boxed(0, 0)?))
    }

    /// A failed render retires by its cursor, which moves before its stores are in memory.
    #[test]
    fn failed_tier3_render_keeps_memory_until_its_own_stamp() -> Result {
        let rig = Rig::new()?;
        let (client, other) = (client()?, client()?);
        let (vm, other_vm) = (rig.vm(&client)?, rig.vm(&other)?);
        let before = used(&client);
        let bo = rig.map(&vm, &client, VA, CACHED)?;

        let (failed, mut gate) = tier3(&vm)?;
        let slot = &failed.slot;
        gate.push_render_q(failed.stamp, 2, 1, 1, 1);
        let next = Command::push(slot, &other_vm)?;
        gate.push_render_q(next, 3, 1, 2, 1);
        assert_eq!(gate.mark_render_flight_failed(2, 1), Some(failed.stamp));
        assert!(slot.mark_entry_failed(failed.stamp, EIO));
        rig.unmap(&vm, VA)?;
        drop(bo);

        /* Both cursors have moved. Queue 3 has its stamps, queue 2 has none. */
        let queue = |stamp_2: u64| move |qi: usize| match qi {
            2 => (1, stamp_2, stamp_2),
            3 => (1, 1, 1),
            _ => (0, 0, 0),
        };
        let (stamp, _) = gate.complete_render(slot, 2, queue(0), |_, _| {});
        assert_eq!(stamp, next);
        slot.retire_hardirq(stamp, 1);
        assert_eq!(slot.in_flight(), 0);
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);
        /* The other client's render is done, whatever became of the first one. */
        assert!(!other_vm.jobs().running());

        /* The stamp comes when no command is left in the slot. */
        assert!(gate.render_open());
        let _ = gate.complete_render(slot, 2, queue(1), |_, _| {});
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        assert!(!gate.render_open());
        Ok(())
    }

    /// The last command of a queue fails, and nothing follows it.
    #[test]
    fn failed_tier3_compute_lets_go_without_another_command() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);
        let bo = rig.map(&vm, &client, VA, CACHED)?;

        let (failed, mut gate) = tier3(&vm)?;
        gate.push_compute(1, failed.stamp, 1);
        assert!(failed.slot.mark_entry_failed(failed.stamp, EIO));
        let (stamp, _) = gate.complete_compute(1, &failed.slot, 0, 0);
        failed.slot.retire_hardirq(stamp, 1);
        assert_eq!(failed.slot.in_flight(), 0);
        rig.unmap(&vm, VA)?;
        drop(bo);
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);

        let _ = gate.complete_compute(1, &failed.slot, 1, failed.stamp);
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        Ok(())
    }

    /// A restart ends what was issued before it, and nothing that came after.
    #[test]
    fn a_tier3_restart_ends_only_what_it_saw() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let (hung, mut gate) = tier3(&vm)?;
        let slot = &hung.slot;
        gate.push_render_q(hung.stamp, 0, 1, 1, 1);
        let late = Command::push(slot, &vm)?;
        gate.push_render_q(late, 1, 1, 2, 1);
        slot.abort_all(EIO);
        let retired = slot.retired_lockless();
        gate.reset_after_abort([0; COMP_QUEUES], 2, [1; FS_QUEUES], [0; COMP_QUEUES], retired);
        let bo = rig.map(&vm, &client, VA, CACHED)?;
        rig.unmap(&vm, VA)?;
        drop(bo);

        let compute = Command::start(&vm)?;
        let slots = core::array::from_fn(|_| compute.slot.clone());
        compute.retire();
        gate.settle_through(&slots, slot, ([0; COMP_QUEUES], hung.stamp));
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);

        /* The later one has a stamp of its own. */
        let _ = gate.complete_render(slot, 2, |qi| (1, 0, u64::from(qi == 1)), |_, _| {});
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);
        let _ = gate.complete_render(slot, 2, |qi| (1, 1, u64::from(qi == 1)), |_, _| {});
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        Ok(())
    }

    #[test]
    fn two_aborted_jobs_of_a_vm_both_count() -> Result {
        let rig = Rig::new()?;
        let client = client()?;
        let vm = rig.vm(&client)?;
        let before = used(&client);

        let first = Command::start(&vm)?;
        let bo = rig.map(&vm, &client, VA, CACHED)?;
        rig.unmap(&vm, VA)?;
        drop(bo);
        /* In the other group than the first. */
        let second = Command::push(&first.slot, &vm)?;
        first.slot.abort_all(EIO);
        first.retire();
        rig.reaper.flush();
        assert_eq!(used(&client), before + SIZE);

        first.slot.retire_hardirq(second, 1);
        rig.reaper.flush();
        assert_eq!(used(&client), before);
        assert!(!vm.jobs().running());
        Ok(())
    }
}
