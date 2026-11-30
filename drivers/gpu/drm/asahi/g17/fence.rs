// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Hardware completion fences and the aggregate fence of one submit ioctl.
//!
//! These fences can complete out of order, so each has an independent timeline.
//! Signalling belongs outside the device lock, after timestamp and VM-status writes.

use super::context::{Context, WorkStateLease};
use crate::file::SyncItem;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicU32, AtomicU64, AtomicU8, AtomicUsize, Ordering};
use kernel::{
    bindings, c_str,
    dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence, UniqueFence, UserFence},
    new_mutex,
    prelude::*,
    str::CStr,
    sync::{Arc, Mutex},
};

pub(crate) struct CompletionFence;

unsafe extern "C" {
    fn asahi_g17_finish_fence(fence: *mut bindings::dma_fence, error: i32, scoped: bool) -> bool;
}

/// Sets `error` (if non-zero) and signals `fence` in one step under the fence's lock, unless it
/// has already signalled: its waiters saw that result, and `dma_fence_set_error()` must neither
/// follow nor race a signal. A scoped output drains the queue scopes it completes. Returns
/// whether this call signalled the fence.
fn finish_exported(fence: &dyn RawDmaFence, error: i32, scoped: bool) -> bool {
    // SAFETY: The borrowed fence remains owned throughout synchronous signaling.
    // Ready completion scopes are drained iteratively after its lock is released.
    unsafe { asahi_g17_finish_fence(fence.raw(), error, scoped) }
}

#[vtable]
impl FenceOps for CompletionFence {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("aurora")
    }

    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("g17-submit")
    }
}

/// Give independently retired work a timeline that fence merging cannot subsume.
pub(crate) fn independent(contexts: &FenceContexts) -> Result<UserFence<CompletionFence>> {
    let fence = contexts.new_fence(0, CompletionFence)?;
    // SAFETY: The fence is unique and unpublished: there are no waiters, callbacks or
    // shared references. The DMA-fence allocator supplies a globally unique context.
    unsafe { (*fence.raw()).context = bindings::dma_fence_context_alloc(1) };
    Ok(fence.into())
}

/// An immutable failure fence allocated before the queue is exposed to ioctls.
/// Reusing it for rejected submissions cannot retain or subsume accepted work.
pub(crate) fn allocation_failure(contexts: &FenceContexts) -> Result<Fence> {
    let fence = independent(contexts)?;
    fence.set_error(ENOMEM);
    fence.signal();
    Ok(Fence::from_fence(&fence))
}

/// The existing aggregate-fence allocation owns the existing submission state.
/// Submission never owns this fence, so exported references cannot form a cycle.
pub(crate) struct ExportFence {
    source: Option<Arc<Submission>>,
    scoped: bool,
    compute_only: bool,
    /// A waiter enabled signalling on this ioctl output fence before it signalled ([`waiters`]).
    waited: AtomicBool,
    /// A host waiter enabled signalling on this unscoped pure-compute output fence.
    compute_waited: AtomicBool,
}
static EXPORT_OPS: AtomicUsize = AtomicUsize::new(0);

/// Output fences a waiter is waiting on: signalling enabled and not yet signalled.
static WAITERS: AtomicU32 = AtomicU32::new(0);
/// Waits begun on output fences, ever.
static WAITS: AtomicU64 = AtomicU64::new(0);
/// Pure-compute output fences a host waiter is blocked on now.
static COMPUTE_WAITERS: AtomicU32 = AtomicU32::new(0);
/// Host waits begun on pure-compute output fences, ever.
static COMPUTE_WAITS: AtomicU64 = AtomicU64::new(0);

/// The output fences a waiter is blocked on now, and the waits begun so far: the work a host
/// thread waits for, which the M5 performance effort follows ([`super::power::Effort`]).
pub(crate) fn waiters() -> (u32, u64) {
    (WAITERS.load(Ordering::Acquire), WAITS.load(Ordering::Acquire))
}

/// Pure-compute output fences a host thread is blocked on now, and total waits begun.
/// Scoped cumulative outputs count waits on their exported scope (excluding internal scope
/// chaining); unscoped outputs count waits directly on `ExportFence`.
pub(crate) fn compute_waiters() -> (u32, u64) {
    (
        COMPUTE_WAITERS.load(Ordering::Acquire),
        COMPUTE_WAITS.load(Ordering::Acquire),
    )
}

/// Called from fence `enable_signaling` (atomic, under `dma_fence->lock` with IRQs off) when a
/// host thread begins waiting on a pure-compute output fence.
#[no_mangle]
pub(super) extern "C" fn asahi_g17_note_compute_waiter() {
    COMPUTE_WAITERS.fetch_add(1, Ordering::AcqRel);
    COMPUTE_WAITS.fetch_add(1, Ordering::AcqRel);
    super::wake_for_compute_waiter();
}

/// Called once a previously waited pure-compute output fence signals or is released.
#[no_mangle]
pub(super) extern "C" fn asahi_g17_unnote_compute_waiter() {
    COMPUTE_WAITERS.fetch_sub(1, Ordering::AcqRel);
}

/// The first waiter on an unsignalled output fence (the fence core calls this once, under the
/// fence's lock).
fn waited(flag: &AtomicBool) {
    if !flag.swap(true, Ordering::AcqRel) {
        WAITERS.fetch_add(1, Ordering::AcqRel);
        WAITS.fetch_add(1, Ordering::AcqRel);
    }
}

/// The fence signalled or went away: a waiter on it no longer waits.
fn unwaited(flag: &AtomicBool) {
    if flag.swap(false, Ordering::AcqRel) {
        WAITERS.fetch_sub(1, Ordering::AcqRel);
    }
}

fn compute_waited(flag: &AtomicBool) {
    if !flag.swap(true, Ordering::AcqRel) {
        asahi_g17_note_compute_waiter();
    }
}

fn compute_unwaited(flag: &AtomicBool) {
    if flag.swap(false, Ordering::AcqRel) {
        asahi_g17_unnote_compute_waiter();
    }
}

impl Drop for ExportFence {
    fn drop(&mut self) {
        unwaited(&self.waited);
        compute_unwaited(&self.compute_waited);
    }
}

#[vtable]
impl FenceOps for ExportFence {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("aurora")
    }
    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("g17-aggregate")
    }
    fn enable_signaling(self: &FenceObject<Self>) -> bool {
        waited(&self.waited);
        if self.compute_only && !self.scoped {
            compute_waited(&self.compute_waited);
        }
        true
    }
}

#[inline(never)]
fn export_fallback(contexts: &FenceContexts) -> Result<UniqueFence<ExportFence>> {
    let fence = contexts.new_fence(
        0,
        ExportFence {
            source: None,
            scoped: false,
            compute_only: false,
            waited: AtomicBool::new(false),
            compute_waited: AtomicBool::new(false),
        },
    )?;
    // SAFETY: Unique, initialized and still private. Only this constructor
    // publishes ExportFence objects; its payload is immutable after sharing.
    let ops = unsafe {
        (*fence.raw()).context = bindings::dma_fence_context_alloc(1);
        (*fence.raw()).ops as usize
    };
    let previous = EXPORT_OPS.load(Ordering::Acquire);
    if previous == 0 {
        match EXPORT_OPS.compare_exchange(0, ops, Ordering::AcqRel, Ordering::Acquire) {
            Ok(_) => {}
            Err(previous) if previous == ops => {}
            Err(_) => return Err(EIO),
        }
    } else if previous != ops {
        return Err(EIO);
    }
    Ok(fence)
}

/// Find the submission behind a leaf fence with the exact registered operations.
/// Those operations identify the repr(C) FenceObject payload, not its name.
///
/// # Safety
///
/// `raw` must be non-null and point to an initialized dma_fence. The caller
/// must retain a fence reference throughout this lookup.
pub(super) unsafe fn exported_source_raw(raw: *mut bindings::dma_fence) -> Option<Arc<Submission>> {
    let expected = EXPORT_OPS.load(Ordering::Acquire);
    if expected == 0 {
        return None;
    }
    // SAFETY: The caller owns a live fence reference. ExportFence has a unique
    // timeline callback and nontrivial payload drop. No cast precedes the exact
    // registered vtable check. FenceObject begins with its dma_fence.
    let object = unsafe {
        if (*raw).ops as usize != expected {
            return None;
        }
        &*(raw as *const FenceObject<ExportFence>)
    };
    object
        .source
        .as_ref()
        .filter(|source| source.firmware_source)
        .cloned()
}

/// Immutable cross-QID kick metadata published once a compute source is committed in firmware.
/// Consumers on the same VM read this without acquiring the global device mutex.
#[derive(Clone)]
pub(crate) struct PublishedSource {
    pub(crate) epoch: u64,
    pub(crate) published: u64,
    pub(crate) dependency: super::fw::kick::KickDependency,
    pub(crate) readers: Arc<core::sync::atomic::AtomicU32>,
}

struct State {
    work: Option<Arc<WorkStateLease>>,
    ready: Option<Fence>,
    published: Option<PublishedSource>,
}

// One Member per parsed command, plus the enqueue guard. Exported references
// retain the allocation but do not contribute to either of these counters.
kernel::static_assert!(crate::file::MAX_COMMANDS_PER_SUBMISSION < u8::MAX as u32);

/// The initial member keeps the aggregate unsignalled until enqueue finishes.
#[pin_data]
pub(crate) struct Submission {
    #[pin]
    state: Mutex<State>,
    /// Immutable VM status of this submission, stored outside `state` so `same_vm()` is lock-free.
    vm_status: Option<Arc<super::status::VmStatus>>,
    remaining: AtomicU8,
    error: AtomicI32,
    /// Live Member objects, plus the enqueue guard, independently of signalling.
    owners: AtomicU8,
    firmware_source: bool,
    /// Set under the device mutex when the only member's successful retirement
    /// is queued, before its fence is signalled off-lock: a consumer published
    /// in between needs no wait on it.
    retired: AtomicBool,
    /// Non-zero encoded recovery epoch (`epoch.wrapping_add(1)`) while `state.published` holds a
    /// live `PublishedSource` snapshot, or `0` when unpublished.
    published_epoch: AtomicU64,
    /// Set atomically when a firmware kick depends on this source so replay/retirement
    /// observes consumers without scanning producer queues under the device mutex.
    firmware_consumer: AtomicBool,
}

impl Submission {
    fn encode_epoch(epoch: u64) -> u64 {
        epoch.wrapping_add(1)
    }
    fn new(context: Arc<Context>, firmware_source: bool) -> Result<Arc<Self>> {
        let work = Arc::new(WorkStateLease::deferred(context)?, GFP_KERNEL)?;
        Self::with_work(Some(work), firmware_source)
    }
    fn with_work(work: Option<Arc<WorkStateLease>>, firmware_source: bool) -> Result<Arc<Self>> {
        let vm_status = work.as_ref().map(|work| work.status().clone());
        Self::with_work_and_status(work, vm_status, firmware_source)
    }
    fn with_work_and_status(
        work: Option<Arc<WorkStateLease>>,
        vm_status: Option<Arc<super::status::VmStatus>>,
        firmware_source: bool,
    ) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                state <- new_mutex!(
                    State { work, ready: None, published: None },
                    "G17 submission work state"
                ),
                vm_status,
                remaining: AtomicU8::new(1),
                error: AtomicI32::new(0),
                owners: AtomicU8::new(1),
                firmware_source,
                retired: AtomicBool::new(false),
                published_epoch: AtomicU64::new(0),
                firmware_consumer: AtomicBool::new(false),
            }),
            GFP_KERNEL,
        )
    }
    pub(super) fn source_status(&self) -> Result<bool> {
        let complete =
            self.remaining.load(Ordering::Acquire) == 0 || self.retired.load(Ordering::Acquire);
        let error = self.error.load(Ordering::Acquire);
        if error != 0 {
            return Err(super::dependency::PRODUCER_FAILED);
        }
        Ok(complete)
    }
    pub(super) fn same_vm(&self, status: &Arc<super::status::VmStatus>) -> bool {
        self.vm_status
            .as_ref()
            .is_some_and(|vm| Arc::ptr_eq(vm, status))
    }
    pub(super) fn ready(&self) -> Option<Fence> {
        self.state.lock().ready.clone()
    }
    pub(super) fn set_published(&self, source: PublishedSource) {
        if !self.firmware_source {
            return;
        }
        let tag = Self::encode_epoch(source.epoch);
        let mut state = self.state.lock();
        if state.work.is_some()
            && self.error.load(Ordering::Acquire) == 0
            && !self.retired.load(Ordering::Acquire)
        {
            state.published = Some(source);
            self.published_epoch.store(tag, Ordering::Release);
        }
    }
    pub(super) fn clear_published(&self) {
        if self.published_epoch.swap(0, Ordering::AcqRel) == 0 {
            return;
        }
        let old = self.state.lock().published.take();
        drop(old);
    }
    pub(super) fn published_source(&self, epoch: u64) -> Option<PublishedSource> {
        if !self.has_published_epoch(epoch) {
            return None;
        }
        let state = self.state.lock();
        state
            .published
            .as_ref()
            .filter(|source| source.epoch == epoch)
            .cloned()
    }
    pub(super) fn has_published_epoch(&self, epoch: u64) -> bool {
        let tag = Self::encode_epoch(epoch);
        self.firmware_source && tag != 0 && self.published_epoch.load(Ordering::Acquire) == tag
    }
    pub(super) fn note_firmware_consumer(&self) {
        self.firmware_consumer.store(true, Ordering::Release);
    }
    pub(super) fn has_firmware_consumer(&self) -> bool {
        self.firmware_consumer.load(Ordering::Acquire)
    }
    fn set_ready(&self, ready: Fence) {
        if !self.firmware_source {
            return;
        }
        let mut state = self.state.lock();
        if state.work.is_some() && state.ready.is_none() {
            state.ready = Some(ready);
        }
    }
    fn note_error(&self, error: Error) -> bool {
        self.clear_published();
        self.error
            .compare_exchange(0, error.to_errno(), Ordering::AcqRel, Ordering::Acquire)
            .is_ok()
    }
    fn release_state(&self) {
        self.published_epoch.store(0, Ordering::Release);
        let old = {
            let mut state = self.state.lock();
            (state.work.take(), state.ready.take(), state.published.take())
        };
        drop(old);
    }
    fn owner_done(&self) {
        // Every hardware owner retains its Completion/Member through exact
        // retirement or stop. Exported fence FDs must not retain failed pins.
        if self.owners.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.release_state();
        }
    }
    fn member_done(&self, fence: &UserFence<ExportFence>, result: Result) {
        if let Err(error) = result {
            self.note_error(error);
        }
        if self.remaining.fetch_sub(1, Ordering::AcqRel) == 1 {
            let error = self.error.load(Ordering::Acquire);
            if error == 0 {
                self.release_state();
            }
            super::trace::output(fence, error);
            // An early completion path may already have signalled the fence: its waiters keep
            // the result they saw, even when this member was cancelled afterwards.
            finish_exported(fence, error, fence.scoped);
            unwaited(&fence.waited);
            compute_unwaited(&fence.compute_waited);
        }
    }
}

#[pin_data]
pub(crate) struct ChunkWork {
    #[pin]
    work: Mutex<Option<Arc<WorkStateLease>>>,
    remaining: AtomicU32,
    owners: AtomicU32,
    error: AtomicBool,
}
impl ChunkWork {
    pub(crate) fn new(work: Arc<WorkStateLease>) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                work <- new_mutex!(Some(work), "G17 chunk work state"),
                // Initial enqueue guard matching Submission's lifecycle so an
                // early-retiring or dropped member cannot release the work
                // state before later commands in the same chunk attach.
                remaining: AtomicU32::new(1),
                owners: AtomicU32::new(1),
                error: AtomicBool::new(false),
            }),
            GFP_KERNEL,
        )
    }
    fn attach(&self) {
        self.remaining.fetch_add(1, Ordering::Relaxed);
        self.owners.fetch_add(1, Ordering::Relaxed);
    }
    fn work_state(&self) -> Result<Arc<WorkStateLease>> {
        self.work.lock().clone().ok_or(ECANCELED)
    }
    fn release(&self) {
        let old = self.work.lock().take();
        drop(old);
    }
    fn member_done(&self, result: Result) {
        if result.is_err() {
            self.error.store(true, Ordering::Release);
        }
        if self.remaining.fetch_sub(1, Ordering::AcqRel) == 1
            && !self.error.load(Ordering::Acquire)
        {
            self.release();
        }
    }
    fn owner_done(&self) {
        if self.owners.fetch_sub(1, Ordering::AcqRel) == 1 {
            self.release();
        }
    }
    pub(crate) fn finish_enqueue(&self, result: Result) {
        self.member_done(result);
        self.owner_done();
    }
}

#[derive(Clone)]
pub(crate) struct Aggregate(UserFence<ExportFence>);
impl Aggregate {
    fn source(&self) -> &Arc<Submission> {
        // Only Outputs::publish constructs Aggregate, after setting the payload.
        self.0
            .source
            .as_ref()
            .expect("published aggregate has submission state")
    }
    pub(crate) fn fence(&self) -> Fence {
        Fence::from_fence(&self.0)
    }
    pub(crate) fn member(&self) -> Member {
        self.member_inner(None)
    }
    pub(crate) fn member_with_work(&self, work: Arc<ChunkWork>) -> Member {
        work.attach();
        self.member_inner(Some(work))
    }
    fn member_inner(&self, work: Option<Arc<ChunkWork>>) -> Member {
        self.source().remaining.fetch_add(1, Ordering::Relaxed);
        self.source().owners.fetch_add(1, Ordering::Relaxed);
        Member {
            aggregate: self.clone(),
            work,
            complete: AtomicBool::new(false),
        }
    }
    fn finish_enqueue(&self, result: Result) {
        if let Err(error) = result {
            self.source()
                .error
                .store(error.to_errno(), Ordering::Release);
        }
        self.source().member_done(&self.0, result);
        self.source().owner_done();
    }
    #[cfg(CONFIG_KUNIT = "y")]
    pub(super) fn test_member(contexts: &FenceContexts) -> Result<Member> {
        let mut fence = export_fallback(contexts)?;
        fence.source = Some(Submission::with_work(None, false)?);
        let aggregate = Self(fence.into());
        let member = aggregate.member();
        aggregate.finish_enqueue(Ok(()));
        Ok(member)
    }
}

pub(crate) struct Member {
    aggregate: Aggregate,
    work: Option<Arc<ChunkWork>>,
    complete: AtomicBool,
}
impl Member {
    pub(super) fn needs_source_ready(&self) -> bool {
        self.aggregate.source().firmware_source
    }
    pub(crate) fn work_state(&self) -> Result<Arc<WorkStateLease>> {
        if let Some(work) = &self.work {
            return work.work_state();
        }
        self.aggregate
            .source()
            .state
            .lock()
            .work
            .clone()
            .ok_or(ECANCELED)
    }
    pub(super) fn is_source(&self, source: &Arc<Submission>) -> bool {
        self.aggregate.source().firmware_source && Arc::ptr_eq(self.aggregate.source(), source)
    }
    pub(super) fn set_source_ready(&self, ready: Fence) {
        self.aggregate.source().set_ready(ready);
    }
    pub(super) fn note_error(&self, error: Error) -> bool {
        self.aggregate.source().note_error(error)
    }
    pub(super) fn note_retired(&self) {
        let source = self.aggregate.source();
        if source.firmware_source {
            source.retired.store(true, Ordering::Release);
            source.clear_published();
        }
    }
    pub(super) fn note_published(&self, published: PublishedSource) {
        self.aggregate.source().set_published(published);
    }
    pub(super) fn clear_published(&self) {
        self.aggregate.source().clear_published();
    }
    pub(super) fn has_firmware_consumer(&self) -> bool {
        self.aggregate.source().has_firmware_consumer()
    }
    pub(crate) fn complete(&self, result: Result) {
        if !self.complete.swap(true, Ordering::AcqRel) {
            if let Some(work) = &self.work {
                work.member_done(result);
            }
            self.aggregate
                .source()
                .member_done(&self.aggregate.0, result);
        }
    }
}

#[kunit_tests(asahi_g17_aggregate_promise)]
mod tests {
    use super::*;
    use kernel::sync::LockClassKey;
    static KEY: Pin<&LockClassKey> = kernel::static_lock_class!();

    fn contexts() -> FenceContexts {
        FenceContexts::new(1, c_str!("asahi_promise_test"), KEY).unwrap()
    }
    fn aggregate(contexts: &FenceContexts) -> Aggregate {
        let mut fence = export_fallback(contexts).unwrap();
        fence.source = Some(Submission::with_work(None, true).unwrap());
        Aggregate(fence.into())
    }

    #[test]
    fn exact_export_identity_recognizes_unpublished_source() {
        let contexts = contexts();
        let aggregate = aggregate(&contexts);
        let plain = independent(&contexts).unwrap();
        // SAFETY: Both references remain owned throughout the checked lookup.
        assert!(unsafe { exported_source_raw(plain.raw()) }.is_none());
        let source = unsafe { exported_source_raw(aggregate.0.raw()) }.unwrap();
        assert!(Arc::ptr_eq(&source, aggregate.source()));
        assert_eq!(source.source_status().unwrap(), false);
        aggregate.finish_enqueue(Ok(()));
        assert_eq!(source.source_status().unwrap(), true);
    }

    #[test]
    fn failed_export_releases_state_after_last_runtime_owner() {
        let contexts = contexts();
        let aggregate = aggregate(&contexts);
        let source = aggregate.source().clone();
        source.state.lock().ready = Some(Fence::from_fence(&independent(&contexts).unwrap()));
        let member = aggregate.member();
        aggregate.finish_enqueue(Ok(()));
        member.complete(Err(EIO));
        assert_eq!(
            super::super::job::fence_status(&aggregate.fence()),
            EIO.to_errno()
        );
        assert!(source.state.lock().ready.is_some());
        drop(member);
        // Keep both the exported fence and source state alive, as userspace can.
        assert!(source.state.lock().ready.is_none());
        assert_eq!(source.owners.load(Ordering::Acquire), 0);
    }

    #[test]
    fn actual_enqueue_error_wins_over_dropped_member_cancellation() {
        let aggregate = aggregate(&contexts());
        drop(aggregate.member());
        aggregate.finish_enqueue(Err(ENOMEM));
        assert_eq!(
            super::super::job::fence_status(&aggregate.fence()),
            ENOMEM.to_errno()
        );
    }

    #[test]
    fn rejected_private_fence_never_exports_source_state() {
        let fence = export_fallback(&contexts()).unwrap();
        fence.set_error(ENOMEM);
        fence.signal();
        // SAFETY: The unique fence owns its initialized allocation.
        assert!(unsafe { exported_source_raw(fence.raw()) }.is_none());
    }

    #[test]
    fn a_refusal_before_publication_leaves_the_outputs_untouched() {
        // Memory and capacity refusals before anything was published.
        assert!(untouched_refusal(false, &Err(ENOMEM)));
        assert!(untouched_refusal(false, &Err(ENOSPC)));
        // Not once published, not for other errors or success.
        assert!(!untouched_refusal(true, &Err(ENOMEM)));
        assert!(!untouched_refusal(true, &Err(ENOSPC)));
        assert!(!untouched_refusal(false, &Err(EIO)));
        assert!(!untouched_refusal(false, &Err(EINVAL)));
        assert!(!untouched_refusal(false, &Ok(())));
    }

    #[test]
    fn enomem_and_enospc_after_publication_become_eio() {
        assert_eq!(submit_result(true, Err(ENOMEM)), Err(EIO));
        assert_eq!(submit_result(true, Err(ENOSPC)), Err(EIO));
        // Before publication they keep their meaning: nothing changed.
        assert_eq!(submit_result(false, Err(ENOMEM)), Err(ENOMEM));
        assert_eq!(submit_result(false, Err(ENOSPC)), Err(ENOSPC));
        // Other results are never rewritten.
        assert_eq!(submit_result(true, Err(EINVAL)), Err(EINVAL));
        assert_eq!(submit_result(true, Ok(())), Ok(()));
    }

    #[test]
    fn maximum_submission_keeps_all_members_and_enqueue_guard() {
        let aggregate = aggregate(&contexts());
        let source = aggregate.source().clone();
        let mut members: [Option<Member>; crate::file::MAX_COMMANDS_PER_SUBMISSION as usize] =
            core::array::from_fn(|_| Some(aggregate.member()));
        assert_eq!(source.remaining.load(Ordering::Acquire), 65);
        assert_eq!(source.owners.load(Ordering::Acquire), 65);
        aggregate.finish_enqueue(Ok(()));
        for member in &members {
            assert_eq!(super::super::job::fence_status(&aggregate.fence()), 0);
            member.as_ref().unwrap().complete(Ok(()));
        }
        assert!(super::super::job::fence_status(&aggregate.fence()) > 0);
        assert_eq!(source.remaining.load(Ordering::Acquire), 0);
        for member in &mut members {
            drop(member.take());
        }
        assert_eq!(source.owners.load(Ordering::Acquire), 0);
    }
}
impl Drop for Member {
    fn drop(&mut self) {
        self.complete(Err(ECANCELED));
        if let Some(work) = &self.work {
            work.owner_done();
        }
        self.aggregate.source().owner_done();
    }
}

fn install(outputs: impl Iterator<Item = SyncItem>, fence: &Fence) {
    for mut sync in outputs {
        if let Some(chain) = sync.chain_fence.take() {
            sync.syncobj.add_point(chain, fence, sync.timeline_value);
        } else {
            sync.syncobj.replace_fence(Some(fence));
        }
    }
}

/// Whether a submission's outputs stay untouched: nothing of it was published, and it was
/// refused for memory (ENOMEM) or GPU capacity (ENOSPC)
/// (`DRM_ASAHI_FEATURE_SUBMIT_REFUSAL_UNTOUCHED`).
pub(crate) fn untouched_refusal(published: bool, result: &Result) -> bool {
    !published && matches!(result, Err(error) if *error == ENOMEM || *error == ENOSPC)
}

/// The result a submission returns. ENOMEM and ENOSPC promise that nothing changed, so the same
/// failures after its outputs were published are returned as EIO: the outputs carry the failure.
pub(crate) fn submit_result(published: bool, result: Result) -> Result {
    match result {
        Err(error) if published && (error == ENOMEM || error == ENOSPC) => Err(EIO),
        result => result,
    }
}

pub(crate) struct Outputs {
    fallback: Option<UniqueFence<ExportFence>>,
    syncs: KVVec<SyncItem>,
    input_count: usize,
    submission: Option<Aggregate>,
    chunks: KVec<Arc<ChunkWork>>,
    result: Result,
    cumulative: Option<super::sync_output::SignalBundle>,
    /// The submission's fence is in the outputs ([`Self::install`]).
    installed: bool,
}
impl Outputs {
    pub(crate) fn new(
        contexts: &FenceContexts,
        mut syncs: KVVec<SyncItem>,
        input_count: usize,
        allocation_failure: &Fence,
    ) -> Result<Self> {
        if input_count > syncs.len() {
            return Err(EINVAL);
        }
        let mut cumulative = syncs.iter_mut().find_map(|sync| sync.cumulative.take());
        let fallback = match export_fallback(contexts) {
            Ok(fence) => fence,
            Err(error) => {
                if untouched_refusal(false, &Err(error)) {
                    return Err(error);
                }
                if let Some(bundle) = &mut cumulative {
                    bundle.fail(allocation_failure);
                } else {
                    install(syncs.drain(input_count..), allocation_failure);
                }
                return Err(error);
            }
        };
        Ok(Self {
            fallback: Some(fallback),
            syncs,
            input_count,
            submission: None,
            chunks: KVec::new(),
            result: Err(ECANCELED),
            cumulative,
            installed: false,
        })
    }
    /// Whether the outputs carry this submission's fence already.
    pub(crate) fn published(&self) -> bool {
        self.installed
    }
    /// Stores the submission's fence, created by [`Self::publish`] or
    /// [`Self::publish_with_status`], in every output. Cannot fail.
    pub(crate) fn install(&mut self) {
        let Some(submission) = &self.submission else {
            return;
        };
        if self.installed {
            return;
        }
        self.installed = true;
        if let Some(bundle) = &mut self.cumulative {
            bundle.commit();
            self.syncs.truncate(self.input_count);
        } else {
            install(self.syncs.drain(self.input_count..), &submission.fence());
        }
    }
    pub(crate) fn inputs(&self) -> &[SyncItem] {
        &self.syncs[..self.input_count]
    }
    /// The fence installed, or about to be installed on error, in every output sync.
    pub(crate) fn output_fence(&self) -> Option<Fence> {
        self.submission
            .as_ref()
            .map(Aggregate::fence)
            .or_else(|| self.fallback.as_ref().map(|fence| Fence::from_fence(fence)))
    }
    pub(crate) fn publish(
        &mut self,
        context: Arc<Context>,
        firmware_source: bool,
        compute_only: bool,
    ) -> Result<Aggregate> {
        let source = Submission::new(context, firmware_source)?;
        self.publish_source(source, compute_only)
    }
    pub(crate) fn publish_with_status(
        &mut self,
        vm_status: Arc<super::status::VmStatus>,
        chunks: KVec<Arc<ChunkWork>>,
        compute_only: bool,
    ) -> Result<Aggregate> {
        self.chunks = chunks;
        let source = Submission::with_work_and_status(None, Some(vm_status), false)?;
        self.publish_source(source, compute_only)
    }
    fn publish_source(&mut self, source: Arc<Submission>, compute_only: bool) -> Result<Aggregate> {
        let mut fence = self.fallback.take().ok_or(EINVAL)?;
        fence.source = Some(source);
        fence.scoped = self.cumulative.is_some();
        fence.compute_only = compute_only;
        let submission = Aggregate(fence.into());
        self.submission = Some(submission.clone());
        // Outputs get the fence only at `install()`, once the commands are queued.
        if let Some(bundle) = &mut self.cumulative {
            bundle.prepare(&submission.fence(), compute_only)?;
        }
        Ok(submission)
    }
    pub(crate) fn finish(mut self, result: Result) -> Result {
        self.result = result;
        result
    }
}
impl Drop for Outputs {
    fn drop(&mut self) {
        for chunk in &self.chunks {
            chunk.finish_enqueue(self.result);
        }
        if self.submission.is_some() {
            if !self.installed && !untouched_refusal(false, &self.result) {
                self.install();
            }
            let Some(submission) = self.submission.take() else {
                return;
            };
            // A prepared cumulative signal that could not be committed falls back to the
            // submission's own fence; this does nothing once committed.
            if self.installed {
                if let Some(bundle) = &mut self.cumulative {
                    bundle.fail(&submission.fence());
                }
            }
            submission.finish_enqueue(self.result);
            return;
        }
        if let Some(fallback) = self.fallback.take() {
            if let Err(error) = self.result {
                fallback.set_error(error);
            }
            if untouched_refusal(false, &self.result) {
                // No output names the fallback: dropping the syncs leaves them as they were.
            } else if let Some(bundle) = &mut self.cumulative {
                bundle.fail(&Fence::from_fence(&fallback));
            } else {
                install(
                    self.syncs.drain(self.input_count..),
                    &Fence::from_fence(&fallback),
                );
            }
            super::trace::output(
                &fallback,
                self.result.as_ref().err().map_or(0, |error| error.to_errno()),
            );
            fallback.signal();
            unwaited(&fallback.waited);
            compute_unwaited(&fallback.compute_waited);
        }
    }
}
