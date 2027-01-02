// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! GPU command execution queues
//!
//! The AGX GPU firmware schedules GPU work commands out of work queues, which are ring buffers of
//! pointers to work commands. There can be an arbitrary number of work queues. Work queues have an
//! associated type (vertex, fragment, or compute) and may only contain generic commands or commands
//! specific to that type.
//!
//! This module manages queueing work commands into a work queue and submitting them for execution
//! by the firmware. An active work queue needs an event to signal completion of its work, which is
//! owned by what we call a batch. This event then notifies the work queue when work is completed,
//! and that triggers freeing of all resources associated with that work. An idle work queue gives
//! up its associated event.

use crate::debug::*;
use crate::fw::channels::{
    ChannelErrorType,
    PipeType, //
};
use crate::fw::types::*;
use crate::fw::workqueue::*;
use crate::module_parameters;
use crate::no_debug;
use crate::object::OpaqueGpuObject;
use crate::{
    channel,
    driver,
    event,
    fw,
    gpu,
    mmu,
    regs, //
};
use core::any::Any;
use core::num::NonZeroU64;
use core::ptr::NonNull;
use core::sync::atomic::Ordering;
use kernel::{
    c_str,
    dma_fence,
    error::code::*,
    new_mutex,
    new_spinlock,
    prelude::*,
    sync::{
        lock::{
            mutex::MutexBackend,
            Guard, //
        },
        Arc,
        Mutex,
        SpinLock, //
    },
    workqueue::{
        self,
        impl_has_work,
        new_work,
        Work,
        WorkItem, //
    }, //
};

pub(crate) trait OpaqueCommandObject: OpaqueGpuObject {}

impl<T: GpuStruct + Sync + Send> OpaqueCommandObject for GpuObject<T> where T: Command {}

const DEBUG_CLASS: DebugFlags = DebugFlags::WorkQueue;

const MAX_JOB_SLOTS: u32 = 127;

fn can_submit_inline(
    submit_seq: u64,
    job_seq: u64,
    pending_commands: usize,
    free_slots: usize,
    event_count: usize,
    free_space: usize,
    command_count: usize,
) -> bool {
    submit_seq == job_seq
        && pending_commands == 0
        && free_slots > event_count
        && free_space > command_count
}

/// Monotonic sequence and event-stamp ordering state for a single work queue.
///
/// Once a job commits, `tail_value`, `commit_seq`, and `event_seq` never move
/// backwards on pre-publication failure: later jobs may already be building or
/// committed against them. Instead, aborting a committed job before publication
/// advances `submit_seq` past its commands while leaving `last_submitted` and
/// `published_event_seq` at the last work that actually reached the firmware.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
struct WorkQueueOrder {
    pending_jobs: usize,
    tail_value: Option<EventValue>,
    last_submitted: Option<EventValue>,
    last_completed: Option<EventValue>,
    commit_seq: u64,
    submit_seq: u64,
    event_seq: u64,
    published_event_seq: u64,
}

impl WorkQueueOrder {
    fn attach_event(&mut self, cur: EventValue) {
        self.tail_value = Some(cur);
        self.last_submitted = Some(cur);
        self.last_completed = Some(cur);
    }

    fn clear_event(&mut self) {
        self.tail_value = None;
        self.last_submitted = None;
        self.last_completed = None;
    }

    fn new_job(&mut self) -> (EventValue, u64, u64) {
        self.pending_jobs += 1;
        (
            self.tail_value.expect("WorkQueue: missing event tail"),
            self.commit_seq,
            self.event_seq,
        )
    }

    fn commit(
        &mut self,
        start_value: EventValue,
        end_value: EventValue,
        command_count: u64,
        event_count: u64,
    ) -> core::result::Result<(), Option<EventValue>> {
        if self.tail_value != Some(start_value) {
            return Err(self.tail_value);
        }

        self.tail_value = Some(end_value);
        self.commit_seq += command_count;
        self.event_seq += event_count;
        Ok(())
    }

    fn uncommit(
        &mut self,
        start_value: EventValue,
        end_value: EventValue,
        cmd_seq: u64,
        command_count: u64,
        start_event_seq: u64,
        event_count: u64,
    ) -> bool {
        if self.tail_value == Some(end_value)
            && self.commit_seq == cmd_seq + command_count
            && self.event_seq == start_event_seq + event_count
            && self.submit_seq <= cmd_seq
        {
            self.tail_value = Some(start_value);
            self.commit_seq = cmd_seq;
            self.event_seq = start_event_seq;
            true
        } else {
            false
        }
    }

    fn publish(&mut self, command_count: u64, end_value: EventValue, end_event_seq: u64) {
        self.last_submitted = Some(end_value);
        self.submit_seq += command_count;
        self.published_event_seq = end_event_seq;
    }

    fn abort_committed(&mut self, cmd_seq: u64, command_count: u64) -> bool {
        if self.submit_seq == cmd_seq {
            self.submit_seq += command_count;
            true
        } else {
            false
        }
    }

    fn release_job(&mut self, pending_empty: bool) -> bool {
        self.pending_jobs -= 1;
        if pending_empty && self.pending_jobs == 0 {
            self.clear_event();
            true
        } else {
            false
        }
    }

    /// Return the latest live `(stamp_value, event_seq)` a newly built explicit
    /// barrier should wait for, skipping work that has already aborted before
    /// publishing.
    fn wait_target(&self, pending_empty: bool) -> Option<(EventValue, u64)> {
        let tail = self.tail_value?;
        if self.submit_seq < self.commit_seq {
            Some((tail, self.event_seq))
        } else if !pending_empty {
            Some((self.last_submitted?, self.published_event_seq))
        } else {
            None
        }
    }

    fn free_slots(&self) -> usize {
        let busy_slots = if let Some(ls) = self.last_submitted {
            let lc = self
                .last_completed
                .expect("last_submitted but not completed?");
            ls.delta(&lc)
        } else {
            0
        };

        ((MAX_JOB_SLOTS as i32) - busy_slots).max(0) as usize
    }
}

/// An enum of possible errors that might cause a piece of work to fail execution.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub(crate) enum WorkError {
    /// GPU timeout (command execution took too long).
    Timeout,
    /// GPU MMU fault (invalid access).
    Fault(regs::FaultInfo),
    /// Work failed due to an error caused by other concurrent GPU work.
    Killed,
    /// Channel error
    ChannelError(ChannelErrorType),
    /// The GPU crashed.
    NoDevice,
    /// Unknown reason.
    Unknown,
}

impl From<WorkError> for kernel::error::Error {
    fn from(err: WorkError) -> Self {
        match err {
            WorkError::Timeout => ETIMEDOUT,
            // Not EFAULT because that's for userspace faults
            WorkError::Fault(_) => EIO,
            WorkError::Unknown => ENODATA,
            WorkError::Killed => ECANCELED,
            WorkError::NoDevice => ENODEV,
            WorkError::ChannelError(_) => EIO,
        }
    }
}

/// An object the firmware may still reference while its GPU context is live.
pub(crate) type RetainedObject = KBox<dyn Any + Send>;

/// Objects retained by every context: the notifier and the vertex, fragment and compute work
/// queues of the owning queue.
const CONTEXT_RETAINED_OBJECTS: usize = 4;

/// A dropped GPU context waiting for invalidation. Its queue structures are then kept until the
/// following firmware power-off boundary.
pub(crate) struct RetiredContext {
    /// The context data named in the invalidation request.
    pub(crate) data: KBox<GpuObject<fw::workqueue::GpuContextData>>,
    /// Firmware structures of the context's queues. They must not be freed, and so must not be
    /// reused, until firmware has powered off after the invalidation completed.
    pub(crate) retained: KVec<RetainedObject>,
    /// Firmware epoch this context was created for. Contexts from an earlier epoch belong to a
    /// firmware instance that was cold-restarted and must be dropped without sending invalidation.
    pub(crate) fw_epoch: u32,
}

/// A GPU context tracking structure, which must be explicitly invalidated when dropped.
///
/// The firmware learns about the work queues of a context as they are run. Invalidation removes the
/// context from firmware lookup, but data masters may retain queue references until they power off.
/// The queue structures are therefore handed to the context when their owner drops them, and freed
/// only after invalidation and a following firmware power-off report. The context data itself is
/// freed right after the invalidation.
pub(crate) struct GpuContext {
    dev: driver::AsahiDevice,
    data: Option<KBox<GpuObject<fw::workqueue::GpuContextData>>>,
    retained: Pin<KBox<Mutex<KVec<RetainedObject>>>>,
    fw_epoch: u32,
}
no_debug!(GpuContext);

impl GpuContext {
    /// Allocate a new GPU context.
    pub(crate) fn new(
        dev: driver::AsahiDevice,
        alloc: &mut gpu::KernelAllocators,
        buffer: Arc<dyn core::any::Any + Send + Sync>,
        fw_epoch: u32,
    ) -> Result<GpuContext> {
        Ok(GpuContext {
            dev,
            data: Some(KBox::new(
                alloc.shared.new_object(
                    fw::workqueue::GpuContextData { _buffer: buffer },
                    |_inner| Default::default(),
                )?,
                GFP_KERNEL,
            )?),
            retained: KBox::pin_init(
                new_mutex!(
                    KVec::with_capacity(CONTEXT_RETAINED_OBJECTS, GFP_KERNEL)?,
                    "GpuContext::retained"
                ),
                GFP_KERNEL,
            )?,
            fw_epoch,
        })
    }

    /// Returns a weak GPU pointer to the inner GPU context data structure.
    pub(crate) fn weak_pointer(&self) -> GpuWeakPointer<fw::workqueue::GpuContextData> {
        self.data.as_ref().unwrap().weak_pointer()
    }

    /// Keep `object` allocated until the firmware has invalidated this context.
    pub(crate) fn retain(&self, object: RetainedObject) -> Result {
        self.retained.lock().push(object, GFP_KERNEL)?;
        Ok(())
    }
}

impl Drop for GpuContext {
    fn drop(&mut self) {
        let data = self.data.take().unwrap();
        let retained = core::mem::take(&mut *self.retained.lock());
        let fw_epoch = self.fw_epoch;

        let Some(guard) = self.dev.registration_guard() else {
            return;
        };

        guard.registration_data_with(|reg_data| {
            // A context only exists for the manager whose allocators created it, so the manager is
            // always present.
            if let Some(gpu) = reg_data.gpu.manager() {
                gpu.free_context(RetiredContext {
                    data,
                    retained,
                    fw_epoch,
                });
            }
        })
    }
}

struct SubmittedWork<O, C>
where
    O: OpaqueCommandObject,
    C: FnOnce(Option<WorkError>) + Send + Sync + 'static,
{
    object: O,
    value: EventValue,
    error: Option<WorkError>,
    wptr: u32,
    vm_slot: u32,
    callback: Option<C>,
    fence: dma_fence::Fence,
    _vm_job: Arc<mmu::VmJobGuard>,
    _vm_bind: Arc<mmu::VmBind>,
    next: Option<KBox<dyn GenSubmittedWork>>,
}

pub(crate) trait GenSubmittedWork: Send + Sync {
    fn gpu_va(&self) -> NonZeroU64;
    fn value(&self) -> event::EventValue;
    fn wptr(&self) -> u32;
    fn set_wptr(&mut self, wptr: u32);
    fn quarantine_vm(&self);
    fn mark_error(&mut self, error: WorkError);
    fn complete(&mut self);
    fn get_fence(&self) -> dma_fence::Fence;
    fn set_next(&mut self, next: Option<KBox<dyn GenSubmittedWork>>);
    fn take_next(&mut self) -> Option<KBox<dyn GenSubmittedWork>>;
}

/// Intrusive singly-linked list of retired commands waiting for deferred drop.
///
/// Reuses the `next` slot inside each already-allocated [`SubmittedWork`] so
/// retiring commands under `WorkQueue::inner` or `dma_fence::SignallingGuard`
/// requires zero heap allocations. Drops iteratively to keep stack depth O(1).
#[derive(Default)]
pub(crate) struct RetiredWorkList {
    head: Option<KBox<dyn GenSubmittedWork>>,
}

impl RetiredWorkList {
    fn is_empty(&self) -> bool {
        self.head.is_none()
    }

    fn push(&mut self, mut item: KBox<dyn GenSubmittedWork>) {
        let prev_next = item.take_next();
        debug_assert!(prev_next.is_none());
        item.set_next(self.head.take());
        self.head = Some(item);
    }

    fn pop(&mut self) -> Option<KBox<dyn GenSubmittedWork>> {
        let mut node = self.head.take()?;
        self.head = node.take_next();
        Some(node)
    }

    /// Prepends all items from `batch` in reverse order, so a batch collected
    /// via [`Self::push`] in completion order pops and drops in FIFO order.
    fn append_reversed(&mut self, mut batch: Self) {
        while let Some(node) = batch.pop() {
            self.push(node);
        }
    }
}

impl Drop for RetiredWorkList {
    fn drop(&mut self) {
        while let Some(node) = self.pop() {
            mod_pr_debug!("WorkQueue: Freeing command @ {:?}\n", node.gpu_va());
            drop(node);
        }
    }
}

struct RetireWq(NonNull<kernel::bindings::workqueue_struct>);

// SAFETY: Kernel workqueues synchronize concurrent enqueues across CPUs.
unsafe impl Send for RetireWq {}
// SAFETY: Kernel workqueues synchronize concurrent enqueues across CPUs.
unsafe impl Sync for RetireWq {}

impl RetireWq {
    fn new() -> Result<Self> {
        // SAFETY: The name is NUL-terminated; `alloc_workqueue_flags` passes
        // it as a `"%s"` format argument with `WQ_PERCPU` so cleanup runs on
        // the already-awake local CPU without `WQ_UNBOUND` IPI wakeups.
        let raw = unsafe {
            kernel::bindings::alloc_workqueue_flags(
                c_str!("aurora-wq-retire").as_char_ptr(),
                kernel::bindings::wq_flags_WQ_PERCPU,
            )
        };
        Ok(Self(NonNull::new(raw).ok_or(ENOMEM)?))
    }

    fn queue(&self) -> &workqueue::Queue {
        // SAFETY: `self.0` stays valid until `Drop` destroys the workqueue.
        unsafe { workqueue::Queue::from_raw(self.0.as_ptr()) }
    }
}

impl Drop for RetireWq {
    fn drop(&mut self) {
        // SAFETY: Exclusively owned by `self`; `destroy_workqueue()` drains
        // all pending and running cleanup work before freeing the queue.
        unsafe { kernel::bindings::destroy_workqueue(self.0.as_ptr()) };
    }
}

#[pin_data]
struct RetireCleaner {
    #[pin]
    pending: SpinLock<RetiredWorkList>,
    #[pin]
    work: Work<Self>,
}

impl_has_work! {
    impl HasWork<Self> for RetireCleaner { self.work }
}

impl WorkItem for RetireCleaner {
    type Pointer = Arc<Self>;

    fn run(this: Arc<Self>) {
        loop {
            let batch = {
                let mut pending = this.pending.lock();
                core::mem::take(&mut *pending)
            };
            if batch.is_empty() {
                break;
            }
            drop(batch);
        }
    }
}

/// Per-device coalescing workqueue for dropping retired legacy GPU commands.
///
/// Commands are released strictly outside `WorkQueue::inner`, `rx_channels`,
/// `aurora-legacy-rx`, and `dma_fence::SignallingGuard`, while coalescing all
/// completions from an RX drain into a single local per-CPU worker execution.
pub(crate) struct RetireQueue {
    // Drop order is load-bearing: `wq` drains before `cleaner` is released.
    wq: RetireWq,
    cleaner: Arc<RetireCleaner>,
}

impl RetireQueue {
    pub(crate) fn new() -> Result<Self> {
        let cleaner = Arc::pin_init(
            pin_init!(RetireCleaner {
                pending <- new_spinlock!(RetiredWorkList::default(), "RetireCleaner::pending"),
                work <- new_work!("RetireCleaner::work"),
            }),
            GFP_KERNEL,
        )?;
        let wq = RetireWq::new()?;
        Ok(Self { wq, cleaner })
    }

    /// Hand off a batch of retired commands for asynchronous local-CPU drop.
    ///
    /// Performs no heap allocation and acquires only the leaf `pending`
    /// spinlock, so callers may invoke it inside `dma_fence::SignallingGuard`.
    pub(crate) fn retire(&self, batch: RetiredWorkList) {
        if batch.is_empty() {
            return;
        }
        self.cleaner.pending.lock().append_reversed(batch);
        let _ = self.wq.queue().enqueue(self.cleaner.clone());
    }
}

impl<O: OpaqueCommandObject, C: FnOnce(Option<WorkError>) + Send + Sync> GenSubmittedWork
    for SubmittedWork<O, C>
{
    fn gpu_va(&self) -> NonZeroU64 {
        self.object.gpu_va()
    }

    fn value(&self) -> event::EventValue {
        self.value
    }

    fn wptr(&self) -> u32 {
        self.wptr
    }

    fn set_wptr(&mut self, wptr: u32) {
        self.wptr = wptr;
    }

    fn quarantine_vm(&self) {
        self._vm_job.quarantine();
    }

    fn complete(&mut self) {
        if let Some(cb) = self.callback.take() {
            cb(self.error);
        }
    }

    fn mark_error(&mut self, error: WorkError) {
        self._vm_job.disable_reclaim();
        mod_pr_debug!("WorkQueue: Command at value {:#x?} failed\n", self.value);
        self.error = Some(match error {
            WorkError::Fault(info) if info.vm_slot != self.vm_slot => WorkError::Killed,
            err => err,
        });
    }

    fn get_fence(&self) -> dma_fence::Fence {
        self.fence.clone()
    }

    fn set_next(&mut self, next: Option<KBox<dyn GenSubmittedWork>>) {
        self.next = next;
    }

    fn take_next(&mut self) -> Option<KBox<dyn GenSubmittedWork>> {
        self.next.take()
    }
}

/// Inner data for managing a single work queue.
#[versions(AGX)]
struct WorkQueueInner {
    dev: driver::AsahiDevice,
    event_manager: Arc<event::EventManager>,
    /// The firmware structures of this queue. Always `Some` until the queue is dropped, when they
    /// move to `gpu_context`.
    info: Option<KBox<GpuObject<QueueInfo::ver>>>,
    gpu_context: Arc<GpuContext>,
    new: bool,
    pipe_type: PipeType,
    size: u32,
    wptr: u32,
    pending: KVec<KBox<dyn GenSubmittedWork>>,
    /// The most recently completed command, held back from cleanup until a later command's stamp
    /// (or queue idle) proves the firmware is done with its descriptor. The firmware stores a
    /// command's completion stamps through the microsequence embedded in its descriptor, and keeps
    /// touching that descriptor after the driver-visible stamp is observed. Freeing (and reusing)
    /// the descriptor at that point lets the firmware store through a stale/reused target and crash
    /// with a non-canonical pointer (seen on G13 under sustained CTS). Commands are retired in
    /// order, so observing a later command's stamp proves this one's firmware tail is done.
    last_completed_work: Option<KBox<dyn GenSubmittedWork>>,
    last_token: Option<event::Token>,
    event: Option<event::Event>,
    order: WorkQueueOrder,
    priority: u32,
}

/// An instance of a work queue.
#[versions(AGX)]
#[pin_data]
pub(crate) struct WorkQueue {
    info_pointer: GpuWeakPointer<QueueInfo::ver>,
    #[pin]
    inner: Mutex<WorkQueueInner::ver>,
}

#[versions(AGX)]
impl WorkQueueInner::ver {
    fn info(&self) -> &GpuObject<QueueInfo::ver> {
        self.info
            .as_deref()
            .expect("WorkQueue: lost its queue info")
    }

    fn info_mut(&mut self) -> &mut GpuObject<QueueInfo::ver> {
        self.info
            .as_deref_mut()
            .expect("WorkQueue: lost its queue info")
    }

    /// Return the GPU done pointer, representing how many work items have been completed by the
    /// GPU.
    fn doneptr(&self) -> u32 {
        self.info()
            .state
            .with(|raw, _inner| raw.gpu_doneptr.load(Ordering::Acquire))
    }
}

#[versions(AGX)]
#[derive(Copy, Clone)]
pub(crate) struct QueueEventInfo {
    pub(crate) stamp_pointer: GpuWeakPointer<Stamp>,
    pub(crate) fw_stamp_pointer: GpuWeakPointer<FwStamp>,
    pub(crate) slot: u32,
    pub(crate) value: event::EventValue,
    pub(crate) cmd_seq: u64,
    pub(crate) event_seq: u64,
    pub(crate) info_ptr: GpuWeakPointer<QueueInfo::ver>,
}

#[versions(AGX)]
pub(crate) struct Job {
    wq: Arc<WorkQueue::ver>,
    event_info: QueueEventInfo::ver,
    start_value: EventValue,
    pending: KVec<KBox<dyn GenSubmittedWork>>,
    committed: bool,
    submitted: bool,
    event_count: usize,
    fence: dma_fence::Fence,
    vm_job: Arc<mmu::VmJobGuard>,
    vm_bind: Arc<mmu::VmBind>,
}

#[versions(AGX)]
pub(crate) struct JobSubmission<'a> {
    inner: Option<Guard<'a, WorkQueueInner::ver, MutexBackend>>,
    wptr: u32,
    cmd_seq: u64,
    command_count: usize,
    end_value: EventValue,
    end_event_seq: u64,
}

#[versions(AGX)]
impl Job::ver {
    pub(crate) fn event_info(&self) -> QueueEventInfo::ver {
        let mut info = self.event_info;
        info.cmd_seq += self.pending.len() as u64;
        info.event_seq += self.event_count as u64;

        info
    }

    pub(crate) fn next_seq(&mut self) {
        self.event_count += 1;
        self.event_info.value.increment();
    }


    /// Pre-reserve space for the expected number of commands in this job,
    /// so that add()/add_cb() calls do not trigger per-command KVec reallocs.
    pub(crate) fn reserve(&mut self, command_count: usize) -> Result {
        self.pending.reserve(command_count, GFP_KERNEL)?;
        Ok(())
    }
    pub(crate) fn add<O: OpaqueCommandObject + 'static>(
        &mut self,
        command: O,
        vm_slot: u32,
    ) -> Result {
        self.add_cb(command, vm_slot, |_| {})
    }

    pub(crate) fn add_cb<O: OpaqueCommandObject + 'static>(
        &mut self,
        command: O,
        vm_slot: u32,
        callback: impl FnOnce(Option<WorkError>) + Sync + Send + 'static,
    ) -> Result {
        if self.committed {
            pr_err!("WorkQueue: Tried to mutate committed Job\n");
            return Err(EINVAL);
        }

        let fence = self.fence.clone();
        let value = self.event_info.value.next();
        let vm_job = self.vm_job.clone();
        let vm_bind = self.vm_bind.clone();
        let cmd: KBox<dyn GenSubmittedWork> = KBox::new(
            SubmittedWork::<_, _> {
                object: command,
                value,
                error: None,
                callback: Some(callback),
                wptr: 0,
                vm_slot,
                fence,
                _vm_job: vm_job,
                _vm_bind: vm_bind,
                next: None,
            },
            GFP_KERNEL,
        )?;
        self.pending.push(cmd, GFP_KERNEL)?;

        Ok(())
    }

    pub(crate) fn commit(&mut self) -> Result {
        if self.committed {
            pr_err!("WorkQueue: Tried to commit committed Job\n");
            return Err(EINVAL);
        }

        if self.pending.is_empty() {
            pr_err!("WorkQueue: Job::commit() with no commands\n");
            return Err(EINVAL);
        }

        let mut inner = self.wq.inner.lock();

        let slot = inner.event.as_ref().expect("WorkQueue: Job lost its event").slot();

        if let Err(cur) = inner.order.commit(
            self.start_value,
            self.event_info.value,
            self.pending.len() as u64,
            self.event_count as u64,
        ) {
            pr_err!(
                "WorkQueue: Job::commit() out of order (event slot {} {:?} != {:?})\n",
                slot,
                cur,
                self.start_value
            );
            return Err(EINVAL);
        }

        self.committed = true;

        Ok(())
    }

    /// Roll back a just-committed tail job when a sibling subqueue fails
    /// `commit()` under the submission queue lock.
    pub(crate) fn uncommit(&mut self) {
        if !self.committed || self.submitted {
            return;
        }

        let mut inner = self.wq.inner.lock();
        if inner.order.uncommit(
            self.start_value,
            self.event_info.value,
            self.event_info.cmd_seq,
            self.pending.len() as u64,
            self.event_info.event_seq,
            self.event_count as u64,
        ) {
            self.committed = false;
        }
    }

    pub(crate) fn can_submit(&self) -> Option<dma_fence::Fence> {
        let inner = self.wq.inner.lock();
        if inner.free_slots() > self.event_count && inner.free_space() > self.pending.len() {
            None
        } else if let Some(work) = inner.pending.first() {
            Some(work.get_fence())
        } else {
            pr_err!(
                "WorkQueue: Cannot submit, but queue is empty? {} > {}, {} > {} (pend={} ls={:#x?} lc={:#x?}) ev={:#x?} cur={:#x?} slot {:?}\n",
                inner.free_slots(),
                self.event_count,
                inner.free_space(),
                self.pending.len(),
                inner.pending.len(),
                inner.order.last_submitted,
                inner.order.last_completed,
                inner.order.tail_value,
                inner.event.as_ref().map(|a| a.current()),
                inner.event.as_ref().map(|a| a.slot()),
            );
            None
        }
    }

    /// Whether this committed job is the next unpublished prefix, the firmware
    /// queue has no backlog, and the job fits. Holding the same queue lock as
    /// `submit()` makes the sequence and backlog observations authoritative.
    pub(crate) fn can_submit_inline(&self) -> bool {
        let inner = self.wq.inner.lock();

        can_submit_inline(
            inner.order.submit_seq,
            self.event_info.cmd_seq,
            inner.pending.len(),
            inner.free_slots(),
            self.event_count,
            inner.free_space(),
            self.pending.len(),
        )
    }

    pub(crate) fn submit(&mut self) -> Result<JobSubmission::ver<'_>> {
        if !self.committed {
            pr_err!("WorkQueue: Tried to submit uncommitted Job\n");
            return Err(EINVAL);
        }

        if self.submitted {
            pr_err!("WorkQueue: Tried to submit Job twice\n");
            return Err(EINVAL);
        }

        if self.pending.is_empty() {
            pr_err!("WorkQueue: Job::submit() with no commands\n");
            return Err(EINVAL);
        }

        let mut inner = self.wq.inner.lock();

        if inner.order.submit_seq != self.event_info.cmd_seq {
            pr_err!(
                "WorkQueue: Job::submit() out of order (submit_seq {} != {})\n",
                inner.order.submit_seq,
                self.event_info.cmd_seq
            );
            return Err(EINVAL);
        }

        if inner.order.commit_seq < (self.event_info.cmd_seq + self.pending.len() as u64) {
            pr_err!(
                "WorkQueue: Job::submit() out of order (commit_seq {} != {})\n",
                inner.order.commit_seq,
                (self.event_info.cmd_seq + self.pending.len() as u64)
            );
            return Err(EINVAL);
        }

        let mut wptr = inner.wptr;
        let command_count = self.pending.len();

        if inner.free_space() <= command_count {
            pr_err!("WorkQueue: Job does not fit in ring buffer\n");
            return Err(EBUSY);
        }

        // The done pointer is written by the firmware. One inside the slots this job is about to
        // fill does not match our own count of pending commands: refuse the job rather than
        // overwrite entries the firmware may still read.
        // A done pointer outside the ring is no position at all: refuse it as well.
        let doneptr = inner.doneptr();
        if doneptr >= inner.size || ring_reaches_done(wptr, command_count, inner.size, doneptr) {
            // Every refused job would log again; the first report is the useful one.
            kernel::pr_err_once!(
                "WorkQueue: firmware done pointer {} out of range or inside the {} slots after {} (ring size {})\n",
                doneptr,
                command_count,
                wptr,
                inner.size
            );
            return Err(EIO);
        }

        if inner.pending.capacity() - inner.pending.len() < command_count {
            pr_err!(
                "WorkQueue: pending queue capacity {} exhausted (len {}, need {})\n",
                inner.pending.capacity(),
                inner.pending.len(),
                command_count
            );
            return Err(ENOMEM);
        }

        mod_dev_dbg!(
            inner.dev,
            "WorkQueue: submitting {} cmds at {:#x?}, ls {:#x?}, lc {:#x?}, cur {:#x?}, pending {}, events {}\n",
            self.pending.len(),
            self.event_info.value,
            inner.order.last_submitted,
            inner.order.last_completed,
            inner.event.as_ref().map(|a| a.current()),
            inner.pending.len(),
            self.event_count,
        );

        for mut command in self.pending.drain(..) {
            command.set_wptr(wptr);

            let next_wptr = (wptr + 1) % inner.size;
            inner.info_mut().ring[wptr as usize] = command.gpu_va().get();
            wptr = next_wptr;

            // Cannot fail: `pending` is pre-sized to `inner.size` and checked above.
            if inner.pending.push_within_capacity(command).is_err() {
                unreachable!("WorkQueue: push_within_capacity() failed after capacity check");
            }
        }

        self.submitted = true;

        Ok(JobSubmission::ver {
            inner: Some(inner),
            wptr,
            cmd_seq: self.event_info.cmd_seq,
            command_count,
            end_value: self.event_info.value,
            end_event_seq: self.event_info.event_seq + self.event_count as u64,
        })
    }
}

/// Applies the outcome of sending a `RunWorkQueueMsg` to a pipe TX channel.
///
/// On `Ok(())`, updates `*wptr` and clears `*is_new` before running `on_publish`.
/// On `Err(err)`, leaves `*wptr` and `*is_new` untouched and runs `on_abort` with
/// the mapped [`WorkError`].
fn apply_job_send_outcome(
    send_res: Result,
    wptr: &mut u32,
    new_wptr: u32,
    is_new: &mut bool,
    order: &mut WorkQueueOrder,
    on_publish: impl FnOnce(&mut WorkQueueOrder),
    on_abort: impl FnOnce(&mut WorkQueueOrder, WorkError),
) -> Result {
    match send_res {
        Ok(()) => {
            *wptr = new_wptr;
            *is_new = false;
            on_publish(order);
            Ok(())
        }
        Err(err) => {
            let work_err = if err == ETIMEDOUT {
                WorkError::Timeout
            } else {
                WorkError::NoDevice
            };
            on_abort(order, work_err);
            Err(err)
        }
    }
}

#[versions(AGX)]
impl<'a> JobSubmission::ver<'a> {
    pub(crate) fn run(mut self, channel: &mut channel::PipeChannel::ver) -> Result {
        let command_count = self.command_count;
        let mut inner = self.inner.take().expect("No inner?");
        let wptr = self.wptr;
        let cmd_seq = self.cmd_seq;
        let end_value = self.end_value;
        let end_event_seq = self.end_event_seq;
        core::mem::forget(self);

        let event_slot = inner
            .event
            .as_ref()
            .expect("JobSubmission lost its event")
            .slot();

        let msg = fw::channels::RunWorkQueueMsg::ver {
            pipe_type: inner.pipe_type,
            work_queue: Some(inner.info().weak_pointer()),
            wptr,
            event_slot,
            is_new: inner.new,
            __pad: Default::default(),
        };

        // Publish `cpu_wptr` only once the pipe TX channel has reserved a ring
        // slot, right before `RunWorkQueueMsg` becomes visible to firmware. If
        // the send fails, firmware never observes `wptr` or these commands.
        let send_res = channel.send(&msg, || {
            inner
                .info()
                .state
                .with(|raw, _inner| raw.cpu_wptr.store(wptr, Ordering::Release));
        });

        let mut retired = RetiredWorkList::default();
        let res = {
            let WorkQueueInner::ver {
                wptr: inner_wptr,
                new: inner_new,
                pending: inner_pending,
                order: inner_order,
                ..
            } = &mut *inner;

            apply_job_send_outcome(
                send_res,
                inner_wptr,
                wptr,
                inner_new,
                inner_order,
                |order| {
                    order.publish(command_count as u64, end_value, end_event_seq);
                },
                |order, work_err| {
                    let new_len = inner_pending.len() - command_count;
                    for mut cmd in inner_pending.drain(new_len..) {
                        cmd.mark_error(work_err);
                        cmd.complete();
                        retired.push(cmd);
                    }
                    order.abort_committed(cmd_seq, command_count as u64);
                },
            )
        };
        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }
        res
    }

    pub(crate) fn abort_with_error(mut self, error: WorkError) {
        let command_count = self.command_count;
        let cmd_seq = self.cmd_seq;
        let mut inner = self.inner.take().expect("No inner?");
        core::mem::forget(self);

        let new_len = inner.pending.len() - command_count;
        let mut retired = RetiredWorkList::default();
        for mut cmd in inner.pending.drain(new_len..) {
            cmd.mark_error(error);
            cmd.complete();
            retired.push(cmd);
        }

        inner.order.abort_committed(cmd_seq, command_count as u64);
        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }
    }

    pub(crate) fn pipe_type(&self) -> PipeType {
        self.inner.as_ref().expect("No inner?").pipe_type
    }

    pub(crate) fn priority(&self) -> u32 {
        self.inner.as_ref().expect("No inner?").priority
    }
}

#[versions(AGX)]
impl Drop for Job::ver {
    fn drop(&mut self) {
        mod_pr_debug!("WorkQueue: Dropping Job\n");
        let mut inner = self.wq.inner.lock();

        if !self.committed {
            pr_info!(
                "WorkQueue: Dropping uncommitted job with {} events\n",
                self.event_count
            );
        }

        if self.committed && !self.submitted {
            let pipe_type = inner.pipe_type;
            let slot = inner.event.as_ref().expect("Job lost its event").slot();
            pr_info!(
                "WorkQueue({:?}): Abort {} events and {} commands at seq {} (slot {} tail {:#x?})\n",
                pipe_type,
                self.event_count,
                self.pending.len(),
                self.event_info.cmd_seq,
                slot,
                inner.order.tail_value,
            );
            inner
                .order
                .abort_committed(self.event_info.cmd_seq, self.pending.len() as u64);
        }

        let pipe_type = inner.pipe_type;
        let mut retired = RetiredWorkList::default();
        let pending_empty = inner.pending.is_empty();
        if inner.order.release_job(pending_empty) {
            mod_pr_debug!("WorkQueue({:?}): Dropping event\n", pipe_type);
            // Queue is idle with all work completed; release any held completed command.
            if let Some(last_cmd) = inner.last_completed_work.take() {
                retired.push(last_cmd);
            }
            inner.event = None;
        }
        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }
        mod_pr_debug!("WorkQueue({:?}): Dropped Job\n", pipe_type);
    }
}

#[versions(AGX)]
impl<'a> Drop for JobSubmission::ver<'a> {
    fn drop(&mut self) {
        let mut inner = self.inner.take().expect("No inner?");
        mod_pr_debug!("WorkQueue({:?}): Dropping JobSubmission\n", inner.pipe_type);

        let new_len = inner.pending.len() - self.command_count;
        // Job retains its guard until this submission drops the queue lock.
        // Defer dropping aborted commands off the queue lock and dma_fence
        // signalling section so allocation teardown cannot deadlock or reclaim.
        let mut retired = RetiredWorkList::default();
        for cmd in inner.pending.drain(new_len..) {
            retired.push(cmd);
        }

        let pipe_type = inner.pipe_type;
        let slot = inner
            .event
            .as_ref()
            .expect("JobSubmission lost its event")
            .slot();
        pr_info!(
            "WorkQueue({:?}): JobSubmission: Abort {} commands at seq {} (slot {} tail {:#x?})\n",
            pipe_type,
            self.command_count,
            self.cmd_seq,
            slot,
            inner.order.tail_value,
        );
        inner
            .order
            .abort_committed(self.cmd_seq, self.command_count as u64);
        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }
        mod_pr_debug!("WorkQueue({:?}): Dropped JobSubmission\n", pipe_type);
    }
}

#[versions(AGX)]
impl Drop for WorkQueueInner::ver {
    fn drop(&mut self) {
        // Release any command held back for the firmware's completion tail. The queue is being torn
        // down and its firmware context invalidated (below), so the firmware is done with it.
        if let Some(last_cmd) = self.last_completed_work.take() {
            let mut retired = RetiredWorkList::default();
            retired.push(last_cmd);
            self.event_manager.retire(retired);
        }
        // The firmware keeps referring to this queue until its context is invalidated. When the
        // queue's owner went away with work in flight, the queue is dropped as soon as that work
        // completes, which can be well before the invalidation.
        if let Some(info) = self.info.take() {
            if self.gpu_context.retain(info).is_err() {
                pr_err!(
                    "WorkQueue({:?}): Failed to keep the queue until its context is invalidated\n",
                    self.pipe_type
                );
            }
        }
    }
}

#[versions(AGX)]
impl WorkQueueInner::ver {
    /// Return the number of free entries in the workqueue
    pub(crate) fn free_space(&self) -> usize {
        self.size as usize - self.pending.len() - 1
    }

    pub(crate) fn free_slots(&self) -> usize {
        self.order.free_slots()
    }
}

#[versions(AGX)]
impl WorkQueue::ver {
    /// Create a new WorkQueue of a given type and priority.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        dev: driver::AsahiDevice,
        cfg: &crate::hw::HwConfig,
        alloc: &mut gpu::KernelAllocators,
        event_manager: Arc<event::EventManager>,
        gpu_context: Arc<GpuContext>,
        notifier_list: Arc<GpuObject<fw::event::NotifierList>>,
        pipe_type: PipeType,
        id: u64,
        priority: u32,
        size: u32,
    ) -> Result<Arc<WorkQueue::ver>> {
        let gpu_buf = alloc.private.array_empty_tagged(0x2c18, b"GPBF")?;
        let mut state = alloc.shared.new_default::<RingState>()?;
        let ring = alloc.shared.array_empty(size as usize)?;
        let mut prio = *raw::PRIORITY.get(priority as usize).ok_or(EINVAL)?;

        let _ = cfg;
        #[ver(G == G13 || G == G14X)]
        let preempt_auto = true;
        #[ver(G != G13 && G != G14X)]
        let preempt_auto = false;
        let preempt = match module_parameters::compute_preempt.value() {
            -1 => preempt_auto || debug_enabled(DebugFlags::Debug0),
            value => value != 0,
        };

        // Without preemption the compute queue takes priority fields 0 and 5 of the highest
        // priority entry. The firmware then cannot switch compute work out when another client
        // needs the GPU, and on G14X it kills the work when the context-switch and kill
        // timeouts expire.
        if pipe_type == PipeType::Compute && !preempt {
            prio.0 = 0;
            prio.5 = 1;
        }

        let gpu_context_pointer = gpu_context.weak_pointer();

        // Use shared (coherent) state with verbose faults so we can dump state correctly
        let info = if debug_enabled(DebugFlags::VerboseFaults) {
            &mut alloc.shared
        } else {
            &mut alloc.private
        }
        .new_init(
            try_init!(QueueInfo::ver {
                state: {
                    state.with_mut(|raw, _inner| {
                        raw.rb_size = size;
                    });
                    state
                },
                ring,
                gpu_buf,
                notifier_list: notifier_list,
            }),
            |inner, _p| {
                try_init!(raw::QueueInfo::ver {
                    state: inner.state.gpu_pointer(),
                    ring: inner.ring.gpu_pointer(),
                    notifier_list: inner.notifier_list.gpu_pointer(),
                    gpu_buf: inner.gpu_buf.gpu_pointer(),
                    gpu_rptr1: Default::default(),
                    gpu_rptr2: Default::default(),
                    gpu_rptr3: Default::default(),
                    event_id: AtomicI32::new(-1),
                    priority: prio,
                    unk_4c: -1,
                    uuid: id as u32,
                    unk_54: -1,
                    unk_58: Default::default(),
                    busy: Default::default(),
                    __pad: Default::default(),
                    #[ver(V >= V13_2 && G < G14X)]
                    unk_84_0: 0,
                    unk_84_state: Default::default(),
                    error_count: Default::default(),
                    unk_8c: 0,
                    unk_90: 0,
                    unk_94: 0,
                    pending: Default::default(),
                    unk_9c: 0,
                    gpu_context: gpu_context_pointer,
                    unk_a8: Default::default(),
                    #[ver(V >= V13_2 && G < G14X)]
                    unk_b0: 0,
                })
            },
        )?;

        let inner = WorkQueueInner::ver {
            dev,
            event_manager,
            info: Some(KBox::new(info, GFP_KERNEL)?),
            gpu_context,
            new: true,
            pipe_type,
            size,
            wptr: 0,
            // Pre-size to the full ring capacity so `Job::submit()` never
            // allocates while holding `WorkQueue::inner` (which `signal()`
            // acquires under `dma_fence::SignallingGuard`).
            pending: KVec::with_capacity(size as usize, GFP_KERNEL)?,
            last_completed_work: None,
            last_token: None,
            event: None,
            order: WorkQueueOrder::default(),
            priority,
        };

        let info_pointer = inner.info().weak_pointer();

        Arc::pin_init(
            pin_init!(Self {
                info_pointer,
                inner <- match pipe_type {
                    PipeType::Vertex => new_mutex!(inner, "WorkQueue::inner (Vertex)"),
                    PipeType::Fragment => new_mutex!(inner, "WorkQueue::inner (Fragment)"),
                    PipeType::Compute => new_mutex!(inner, "WorkQueue::inner (Compute)"),
                },
            }),
            GFP_KERNEL,
        )
    }

    pub(crate) fn event_info(&self) -> Option<QueueEventInfo::ver> {
        let inner = self.inner.lock();
        let ev = inner.event.as_ref()?;
        let (value, event_seq) = inner.order.wait_target(inner.pending.is_empty())?;

        Some(QueueEventInfo::ver {
            stamp_pointer: ev.stamp_pointer(),
            fw_stamp_pointer: ev.fw_stamp_pointer(),
            slot: ev.slot(),
            value,
            cmd_seq: inner.order.commit_seq,
            event_seq,
            info_ptr: self.info_pointer,
        })
    }

    pub(crate) fn new_job(
        self: &Arc<Self>,
        fence: dma_fence::Fence,
        vm_job: Arc<mmu::VmJobGuard>,
        vm_bind: Arc<mmu::VmBind>,
    ) -> Result<Job::ver> {
        let pending = KVec::with_capacity(2, GFP_KERNEL)?;
        let mut inner = self.inner.lock();

        if inner.event.is_none() {
            mod_pr_debug!("WorkQueue({:?}): Grabbing event\n", inner.pipe_type);
            let event = inner.event_manager.get(inner.last_token, self.clone())?;
            let cur = event.current();
            inner.last_token = Some(event.token());
            mod_pr_debug!(
                "WorkQueue({:?}): Grabbed event slot {}: {:#x?}\n",
                inner.pipe_type,
                event.slot(),
                cur
            );
            inner.event = Some(event);
            inner.order.attach_event(cur);
        }

        let (start_value, cmd_seq, event_seq) = inner.order.new_job();

        let ev = inner.event.as_ref().unwrap();

        mod_pr_debug!(
            "WorkQueue({:?}): New job at value {:#x?} slot {}\n",
            inner.pipe_type,
            start_value,
            ev.slot()
        );
        Ok(Job::ver {
            wq: self.clone(),
            event_info: QueueEventInfo::ver {
                stamp_pointer: ev.stamp_pointer(),
                fw_stamp_pointer: ev.fw_stamp_pointer(),
                slot: ev.slot(),
                value: start_value,
                cmd_seq,
                event_seq,
                info_ptr: self.info_pointer,
            },
            start_value,
            pending,
            event_count: 0,
            committed: false,
            submitted: false,
            fence,
            vm_job,
            vm_bind,
        })
    }

    pub(crate) fn pipe_type(&self) -> PipeType {
        self.inner.lock().pipe_type
    }

    pub(crate) fn dump_info(&self) {
        pr_info!("WorkQueue @ {:?}:", self.info_pointer);
        self.inner.lock().info().with(|raw, _inner| {
            pr_info!("  GPU rptr1: {:#x}", raw.gpu_rptr1.load(Ordering::Relaxed));
            pr_info!("  GPU rptr1: {:#x}", raw.gpu_rptr2.load(Ordering::Relaxed));
            pr_info!("  GPU rptr1: {:#x}", raw.gpu_rptr3.load(Ordering::Relaxed));
            pr_info!("  Event ID: {:#x}", raw.event_id.load(Ordering::Relaxed));
            pr_info!("  Busy: {:#x}", raw.busy.load(Ordering::Relaxed));
            pr_info!("  Unk 84: {:#x}", raw.unk_84_state.load(Ordering::Relaxed));
            pr_info!(
                "  Error count: {:#x}",
                raw.error_count.load(Ordering::Relaxed)
            );
            pr_info!("  Pending: {:#x}", raw.pending.load(Ordering::Relaxed));
        });
    }

    pub(crate) fn info_pointer(&self) -> GpuWeakPointer<QueueInfo::ver> {
        self.info_pointer
    }
}

/// Trait used to erase the version-specific type of WorkQueues, to avoid leaking
/// version-specificity into the event module.
pub(crate) trait WorkQueue {
    /// Cast as an Any type.
    fn as_any(&self) -> &dyn Any;

    fn signal(&self) -> bool;
    fn mark_error(&self, value: event::EventValue, error: WorkError);
    /// Fails all pending commands. Returns true when commands were left pinned: the caller
    /// must then keep its reference to this queue, whose ring they still point at.
    fn fail_all(&self, error: WorkError) -> bool;
}

#[versions(AGX)]
impl WorkQueue for WorkQueue::ver {
    fn as_any(&self) -> &dyn Any {
        self
    }

    /// Signal a workqueue that some work was completed.
    ///
    /// This will check the event stamp value to find out exactly how many commands were processed.
    fn signal(&self) -> bool {
        let signalling = dma_fence::SignallingGuard::new();
        let mut inner = self.inner.lock();
        let event = inner.event.as_ref();
        let value = match event {
            None => {
                mod_pr_debug!("WorkQueue: signal() called but no event?\n");

                if inner.order.pending_jobs > 0 || !inner.pending.is_empty() {
                    pr_crit!("WorkQueue: signal() called with no event and pending jobs.\n");
                }
                return true;
            }
            Some(event) => event.current(),
        };

        if inner.order.last_completed.is_none() {
            pr_crit!("WorkQueue: signal() called with no last_completed.\n");
        }
        if !accept_completed_stamp(&mut inner.order, value) {
            pr_err!(
                "WorkQueue: event rolled back? cur {:#x?}, lc {:#x?}, ls {:#x?}",
                value,
                inner.order.last_completed,
                inner.order.last_submitted
            );
            return inner.pending.is_empty();
        }

        mod_pr_debug!(
            "WorkQueue({:?}): Signaling event {:?} value {:#x?}\n",
            inner.pipe_type,
            inner.last_token,
            value
        );

        let mut completed_commands: usize = 0;

        for cmd in inner.pending.iter() {
            if cmd.value() <= value {
                mod_pr_debug!(
                    "WorkQueue({:?}): Command at value {:#x?} complete\n",
                    inner.pipe_type,
                    cmd.value()
                );
                completed_commands += 1;
            } else {
                break;
            }
        }

        if completed_commands == 0 {
            return inner.pending.is_empty();
        }

        let last_wptr = inner.pending[completed_commands - 1].wptr();
        let pipe_type = inner.pipe_type;

        // Hold back the most recently completed command: the firmware may still be storing its
        // completion stamps through its descriptor after we observe the driver-visible stamp.
        // Release each held command only once a strictly-later command has completed (retirement is
        // in order, so a later stamp proves this one's firmware tail is done), or at queue idle
        // below. This keeps at most one extra command (and its BufferManager slot) alive per queue,
        // released promptly, so it does not reintroduce the 127-queue limit that the original
        // deferred-free (commit 513cd1502fb9) hit.
        let mut retired = RetiredWorkList::default();
        let mut last_cmd = inner.last_completed_work.take();
        for mut cmd in inner.pending.drain(..completed_commands) {
            mod_pr_debug!(
                "WorkQueue({:?}): Queueing command @ {:?} for cleanup\n",
                pipe_type,
                cmd.gpu_va()
            );
            cmd.complete();
            if let Some(last_cmd) = last_cmd.replace(cmd) {
                retired.push(last_cmd);
            }
        }
        inner.last_completed_work = last_cmd;
        drop(signalling);

        mod_pr_debug!(
            "WorkQueue({:?}): Completed {} commands, left pending {}, ls {:#x?}, lc {:#x?}\n",
            inner.pipe_type,
            completed_commands,
            inner.pending.len(),
            inner.order.last_submitted,
            inner.order.last_completed,
        );

        inner
            .info()
            .state
            .with(|raw, _inner| raw.cpu_freeptr.store(last_wptr, Ordering::Release));

        let empty = inner.pending.is_empty();
        if empty && inner.order.pending_jobs == 0 {
            // The queue is idle. This completion was signalled by the last command's RetireStamp,
            // the final op of its microsequence, so the firmware is done with every retired
            // descriptor including the held one. Release it now rather than pinning its slot until
            // the next submission or queue drop.
            if let Some(last_cmd) = inner.last_completed_work.take() {
                retired.push(last_cmd);
            }
            inner.event = None;
            inner.order.clear_event();
        }

        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }

        empty
    }

    /// Mark this queue's work up to a certain stamp value as having failed.
    fn mark_error(&self, value: event::EventValue, error: WorkError) {
        // If anything is marked completed, we can consider it successful
        // at this point, even if we didn't get the signal event yet.
        self.signal();

        let mut inner = self.inner.lock();

        if inner.event.is_none() {
            mod_pr_debug!("WorkQueue: signal_fault() called but no event?\n");

            if inner.order.pending_jobs > 0 || !inner.pending.is_empty() {
                pr_crit!("WorkQueue: signal_fault() called with no event and pending jobs.\n");
            }
            return;
        }

        mod_pr_debug!(
            "WorkQueue({:?}): Signaling fault for event {:?} at value {:#x?}\n",
            inner.pipe_type,
            inner.last_token,
            value
        );

        for cmd in inner.pending.iter_mut() {
            if cmd.value() <= value {
                cmd.mark_error(error);
            } else {
                break;
            }
        }
    }

    /// Mark all of this queue's work as having failed, and complete it.
    fn fail_all(&self, error: WorkError) -> bool {
        // If anything is marked completed, we can consider it successful
        // at this point, even if we didn't get the signal event yet.
        self.signal();

        let mut inner = self.inner.lock();

        if inner.event.is_none() {
            mod_pr_debug!("WorkQueue: fail_all() called but no event?\n");

            if inner.order.pending_jobs > 0 || !inner.pending.is_empty() {
                pr_crit!("WorkQueue: fail_all() called with no event and pending jobs.\n");
            }
            return false;
        }

        mod_pr_debug!(
            "WorkQueue({:?}): Failing all jobs {:?}\n",
            inner.pipe_type,
            error
        );

        let mut cmds = KVec::new();

        if !inner.pending.is_empty() {
            core::mem::swap(&mut inner.pending, &mut cmds);
        }

        // The GPU has failed, so the firmware will not touch any descriptor again: defer
        // releasing the held completed command off the lock and signalling path.
        let mut retired = RetiredWorkList::default();
        if let Some(held) = inner.last_completed_work.take() {
            retired.push(held);
        }

        if inner.order.pending_jobs == 0 {
            inner.event = None;
            inner.order.clear_event();
        }

        let event_manager = (!retired.is_empty()).then(|| inner.event_manager.clone());
        core::mem::drop(inner);
        if let Some(event_manager) = event_manager {
            event_manager.retire(retired);
        }

        let pinned = !cmds.is_empty();
        if pinned {
            let _signalling = dma_fence::SignallingGuard::new();
            for mut cmd in cmds {
                cmd.quarantine_vm();
                cmd.mark_error(error);
                cmd.complete();
                // No confirmed GPU stop exists after a firmware crash; retain
                // command resources until reboot.
                core::mem::forget(cmd);
            }
        }
        pinned
    }
}

/// Records a firmware completion stamp into `order` unless it rolled back behind `last_completed`.
///
/// Returns `false` and preserves `order.last_completed` when `value < lc`, preventing a stale or
/// corrupted stamp from inflating `busy_slots` and starving subsequent submissions.
fn accept_completed_stamp(order: &mut WorkQueueOrder, value: EventValue) -> bool {
    if let Some(lc) = order.last_completed {
        if value < lc {
            return false;
        }
    }
    order.last_completed = Some(value);
    true
}

/// Returns whether writing `count` ring entries from `wptr` would move the write pointer onto
/// `doneptr`, the firmware's done pointer, in a ring of `size` entries.
///
/// O(1) modular range check: `doneptr` lies in `(wptr, wptr + count] mod size`.
fn ring_reaches_done(wptr: u32, count: usize, size: u32, doneptr: u32) -> bool {
    if count == 0 || size == 0 || doneptr >= size || wptr >= size {
        return false;
    }
    // Forward distance from wptr to doneptr, excluding wptr itself.
    let distance = if doneptr > wptr {
        doneptr - wptr - 1
    } else {
        size - wptr - 1 + doneptr
    };
    (distance as usize) < count
}

#[kunit_tests(asahi_legacy_inline_workqueue)]
mod tests {
    use super::{
        accept_completed_stamp, apply_job_send_outcome, can_submit_inline, ring_reaches_done,
        GenSubmittedWork, RetireQueue, RetiredWorkList, WorkError, WorkQueueOrder, MAX_JOB_SLOTS,
    };
    use crate::event::EventValue;
    use core::num::NonZeroU64;
    use core::sync::atomic::{AtomicU32, Ordering};
    use kernel::{
        alloc::{flags::GFP_KERNEL, KBox, KVec},
        error::code::*,
        new_spinlock,
        prelude::*,
        sync::{Arc, SpinLock},
    };

    struct TestRetiredWork {
        id: u32,
        dropped: Arc<AtomicU32>,
        order: Option<Arc<SpinLock<KVec<u32>>>>,
        next: Option<KBox<dyn GenSubmittedWork>>,
    }

    impl TestRetiredWork {
        fn new_boxed(
            id: u32,
            dropped: Arc<AtomicU32>,
            order: Option<Arc<SpinLock<KVec<u32>>>>,
        ) -> kernel::error::Result<KBox<dyn GenSubmittedWork>> {
            Ok(KBox::new(
                Self {
                    id,
                    dropped,
                    order,
                    next: None,
                },
                GFP_KERNEL,
            )?)
        }
    }

    impl Drop for TestRetiredWork {
        fn drop(&mut self) {
            self.dropped.fetch_add(1, Ordering::AcqRel);
            if let Some(order) = &self.order {
                let _ = order.lock().push_within_capacity(self.id);
            }
        }
    }

    impl GenSubmittedWork for TestRetiredWork {
        fn gpu_va(&self) -> NonZeroU64 {
            NonZeroU64::new(0x1000 + u64::from(self.id)).unwrap()
        }

        fn value(&self) -> EventValue {
            EventValue::from_raw(self.id)
        }

        fn wptr(&self) -> u32 {
            self.id
        }

        fn set_wptr(&mut self, _wptr: u32) {}
        fn quarantine_vm(&self) {}
        fn mark_error(&mut self, _error: WorkError) {}
        fn complete(&mut self) {}

        fn get_fence(&self) -> kernel::dma_fence::Fence {
            unreachable!("TestRetiredWork::get_fence unused")
        }

        fn set_next(&mut self, next: Option<KBox<dyn GenSubmittedWork>>) {
            self.next = next;
        }

        fn take_next(&mut self) -> Option<KBox<dyn GenSubmittedWork>> {
            self.next.take()
        }
    }

    const BASE: EventValue = EventValue::from_raw(20 << 24);

    #[test]
    fn done_pointer_inside_the_new_entries_is_refused() {
        // Firmware caught up: done == wptr, the next entries are free.
        assert!(!ring_reaches_done(5, 3, 8, 5));
        // Done pointer in the slots the job would fill, including after the wrap.
        assert!(ring_reaches_done(5, 3, 8, 6));
        assert!(ring_reaches_done(5, 3, 8, 0));
        assert!(!ring_reaches_done(5, 3, 8, 1));
    }

    #[test]
    fn ring_reaches_done_zero_count_is_always_false() {
        assert!(!ring_reaches_done(0, 0, 8, 1));
        assert!(!ring_reaches_done(5, 0, 8, 6));
        assert!(!ring_reaches_done(0, 0, 8, 0));
    }

    #[test]
    fn ring_reaches_done_full_ring_wrap() {
        // Writing 7 entries in a ring of 8 starting from 6: covers slots 7,0,1,2,3,4,5.
        assert!(ring_reaches_done(6, 7, 8, 7));
        assert!(ring_reaches_done(6, 7, 8, 0));
        assert!(ring_reaches_done(6, 7, 8, 5));
        // Slot 6 (the starting wptr) is not written.
        assert!(!ring_reaches_done(6, 7, 8, 6));
    }

    #[test]
    fn ring_reaches_done_single_entry() {
        // Writing 1 entry from slot 3 covers only slot 4.
        assert!(ring_reaches_done(3, 1, 8, 4));
        assert!(!ring_reaches_done(3, 1, 8, 3));
        assert!(!ring_reaches_done(3, 1, 8, 5));
        // Wrap: writing 1 entry from slot 7 covers only slot 0.
        assert!(ring_reaches_done(7, 1, 8, 0));
        assert!(!ring_reaches_done(7, 1, 8, 7));
        assert!(!ring_reaches_done(7, 1, 8, 1));
    }

    #[test]
    fn ring_reaches_done_out_of_range_is_false() {
        // doneptr >= size or wptr >= size are out of range; submit() rejects
        // them before calling, but the function must still return false.
        assert!(!ring_reaches_done(5, 3, 8, 8));
        assert!(!ring_reaches_done(5, 3, 8, u32::MAX));
        assert!(!ring_reaches_done(8, 3, 8, 1));
        assert!(!ring_reaches_done(u32::MAX, 3, 8, 1));
    }

    #[test]
    fn depth_192_stops_at_the_first_inflight_command() {
        const DEPTH: usize = 192;
        let mut submit_seq = 0;
        let mut pending = 0;
        let mut inline = 0;

        for job_seq in 0..DEPTH as u64 {
            if can_submit_inline(submit_seq, job_seq, pending, 127, 1, 0x4ff, 1) {
                inline += 1;
                submit_seq += 1;
                pending += 1;
            }
        }

        assert_eq!(inline, 1);
    }

    #[test]
    fn capacity_keeps_one_firmware_slot_and_ring_entry_free() {
        assert!(!can_submit_inline(4, 4, 0, 1, 1, 2, 1));
        assert!(!can_submit_inline(4, 4, 0, 2, 1, 1, 1));
        assert!(can_submit_inline(4, 4, 0, 2, 1, 2, 1));
    }

    #[test]
    fn prepub_abort_preserves_concurrent_commit_and_submit_order() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        // J1 commits 2 commands / 1 event.
        let (j1_start, j1_cmd, j1_ev) = q.new_job();
        let j1_end = j1_start.next();
        assert_eq!(q.commit(j1_start, j1_end, 2, 1), Ok(()));
        assert_eq!(q.wait_target(true), Some((j1_end, j1_ev + 1)));

        // J2 starts building while J1 has not yet run.
        let (j2_start, j2_cmd, j2_ev) = q.new_job();
        let j2_end = j2_start.next();

        // J1 fails before publishing and releases its job while J2 is still building.
        assert!(q.abort_committed(j1_cmd, 2));
        assert!(!q.release_job(true));
        assert_eq!(q.submit_seq, j2_cmd);
        assert!(q.published_event_seq < j1_ev + 1);

        // J2 must still commit cleanly and line up with submit_seq.
        assert_eq!(q.commit(j2_start, j2_end, 2, 1), Ok(()));
        assert_eq!(q.submit_seq, j2_cmd);
        assert_eq!(q.free_slots(), MAX_JOB_SLOTS as usize);

        // J2 publishes and completes cleanly; releasing J2 leaves the queue idle.
        q.publish(2, j2_end, j2_ev + 1);
        assert_eq!(q.published_event_seq, j2_ev + 1);
        assert_eq!(q.last_submitted, Some(j2_end));
        assert!(!q.release_job(false));
        q.last_completed = Some(j2_end);
        assert_eq!(q.free_slots(), MAX_JOB_SLOTS as usize);
        q.clear_event();
        assert_eq!(q.tail_value, None);
    }

    #[test]
    fn prepub_abort_never_corrupts_last_submitted_or_wait_target() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        // J0 publishes and remains in flight on the GPU.
        let (j0_start, _j0_cmd, j0_ev) = q.new_job();
        let j0_end = j0_start.next();
        assert_eq!(q.commit(j0_start, j0_end, 2, 1), Ok(()));
        q.publish(2, j0_end, j0_ev + 1);
        assert!(!q.release_job(false));

        // J1 commits, then aborts before publishing (e.g. sibling submit() ENOMEM).
        let (j1_start, j1_cmd, j1_ev) = q.new_job();
        let j1_end = j1_start.next();
        assert_eq!(q.commit(j1_start, j1_end, 2, 1), Ok(()));
        assert!(q.abort_committed(j1_cmd, 2));
        assert!(!q.release_job(false));

        // last_submitted stays at J0, free_slots counts only J0, and a new barrier
        // target points at live J0 instead of dead J1.
        assert_eq!(q.last_submitted, Some(j0_end));
        assert_eq!(q.free_slots(), (MAX_JOB_SLOTS - 1) as usize);
        assert!(q.published_event_seq < j1_ev + 1);
        assert_eq!(q.wait_target(false), Some((j0_end, j0_ev + 1)));
        assert_eq!(q.wait_target(true), None);
    }

    #[test]
    fn uncommitted_drop_and_partial_commit_uncommit_reset_cleanly() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        // Uncommitted job fails before commit() and drops: event resets cleanly.
        let (start, cmd, ev) = q.new_job();
        assert_eq!((start, cmd, ev), (BASE, 0, 0));
        assert!(q.release_job(true));
        assert_eq!(q.tail_value, None);

        // Partial commit: tail uncommit restores state cleanly; non-tail refuses.
        q.attach_event(BASE);
        let (j1_s, j1_c, j1_e) = q.new_job();
        let j1_end = j1_s.next();
        assert_eq!(q.commit(j1_s, j1_end, 2, 1), Ok(()));
        assert!(q.uncommit(j1_s, j1_end, j1_c, 2, j1_e, 1));
        assert_eq!(q.tail_value, Some(BASE));
        assert_eq!(q.commit_seq, 0);
        assert_eq!(q.event_seq, 0);
        assert!(q.release_job(true));

        // Non-tail uncommit is refused once a later job has committed.
        q.attach_event(BASE);
        let (a_s, a_c, a_e) = q.new_job();
        let a_end = a_s.next();
        assert_eq!(q.commit(a_s, a_end, 2, 1), Ok(()));
        let (b_s, _b_c, _b_e) = q.new_job();
        let b_end = b_s.next();
        assert_eq!(q.commit(b_s, b_end, 2, 1), Ok(()));
        assert!(!q.uncommit(a_s, a_end, a_c, 2, a_e, 1));
        assert_eq!(q.tail_value, Some(b_end));
    }

    #[test]
    fn fifo_abort_cancels_dependent_consumer_before_later_independent_publish() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        // Producer J1 commits (event_seq = 1), followed by dependent consumer J2
        // capturing J1's tail wait target, followed by independent producer J3
        // (event_seq = 2) committed on the same FIFO queue.
        let (j1_s, j1_c, j1_e) = q.new_job();
        let j1_end = j1_s.next();
        assert_eq!(q.commit(j1_s, j1_end, 2, 1), Ok(()));
        let (j2_wait_stamp, j2_wait_seq) = q.wait_target(true).unwrap();
        assert_eq!((j2_wait_stamp, j2_wait_seq), (j1_end, j1_e + 1));

        let (j3_s, j3_c, j3_e) = q.new_job();
        let j3_end = j3_s.next();
        assert_eq!(q.commit(j3_s, j3_end, 2, 1), Ok(()));

        // FIFO execution: J1 aborts before publishing, so the event J2 waits for never
        // reaches the firmware.
        assert!(q.abort_committed(j1_c, 2));
        assert!(!q.release_job(true));
        assert!(q.published_event_seq < j2_wait_seq);

        // Next in FIFO order, independent J3 publishes cleanly and a subsequent
        // consumer J4 captures J3's live tail rather than J1's aborted sequence.
        assert_eq!(q.submit_seq, j3_c);
        q.publish(2, j3_end, j3_e + 1);
        assert_eq!(q.published_event_seq, j3_e + 1);
        assert_eq!(q.wait_target(false), Some((j3_end, j3_e + 1)));
    }

    #[test]
    fn preallocated_pending_ring_fills_without_realloc() -> kernel::error::Result {
        const RING_SIZE: usize = 0x500;
        let mut pending: kernel::alloc::KVec<u32> =
            kernel::alloc::KVec::with_capacity(RING_SIZE, kernel::alloc::flags::GFP_KERNEL)?;
        let cap = pending.capacity();
        assert!(cap >= RING_SIZE);

        let signalling = kernel::dma_fence::SignallingGuard::new();
        // Push up to the full `free_space()` bound (RING_SIZE - 1) in multi-command
        // batches (> 8, exceeding the old initial capacity) without reallocating.
        let mut next: u32 = 0;
        while RING_SIZE - pending.len() - 1 > 0 {
            let free_space = RING_SIZE - pending.len() - 1;
            let batch = core::cmp::min(16, free_space);
            assert!(pending.capacity() - pending.len() >= batch);
            for _ in 0..batch {
                assert!(pending.push_within_capacity(next).is_ok());
                next += 1;
            }
        }
        assert_eq!(pending.len(), RING_SIZE - 1);
        assert_eq!(pending.capacity(), cap);

        // Drain half and refill across wrap-around, still with zero reallocations.
        let _ = pending.drain(..640);
        for _ in 0..640 {
            assert!(pending.push_within_capacity(next).is_ok());
            next += 1;
        }
        assert_eq!(pending.len(), RING_SIZE - 1);
        assert_eq!(pending.capacity(), cap);
        drop(signalling);
        Ok(())
    }

    #[test]
    fn signal_stamp_rollback_preserves_last_completed_and_free_slots() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        let (s1, _c1, e1) = q.new_job();
        let v1 = s1.next();
        assert_eq!(q.commit(s1, v1, 2, 1), Ok(()));
        q.publish(2, v1, e1 + 1);

        let (s2, _c2, e2) = q.new_job();
        let v2 = s2.next();
        assert_eq!(q.commit(s2, v2, 2, 1), Ok(()));
        q.publish(2, v2, e2 + 1);

        // Advance last_completed to v1: one job (v2) remains in flight.
        assert!(accept_completed_stamp(&mut q, v1));
        assert_eq!(q.last_completed, Some(v1));
        assert_eq!(q.free_slots(), (MAX_JOB_SLOTS - 1) as usize);

        // A rolled-back stamp (BASE < v1) must be rejected without clobbering last_completed.
        assert!(!accept_completed_stamp(&mut q, BASE));
        assert_eq!(q.last_completed, Some(v1));
        assert_eq!(q.free_slots(), (MAX_JOB_SLOTS - 1) as usize);

        // Equal and newer stamps are accepted normally.
        assert!(accept_completed_stamp(&mut q, v1));
        assert_eq!(q.last_completed, Some(v1));
        assert!(accept_completed_stamp(&mut q, v2));
        assert_eq!(q.last_completed, Some(v2));
        assert_eq!(q.free_slots(), MAX_JOB_SLOTS as usize);
    }

    #[test]
    fn drain_abort_tail_and_empty_fail_all_preserve_pending_capacity() -> kernel::error::Result {
        const RING_SIZE: usize = 0x500;
        let mut pending: kernel::alloc::KVec<u32> =
            kernel::alloc::KVec::with_capacity(RING_SIZE, kernel::alloc::flags::GFP_KERNEL)?;
        let cap = pending.capacity();

        // Pushing 3 items and draining the tail of 2 preserves capacity and leaves item 0.
        for v in [10u32, 20, 30] {
            assert!(pending.push_within_capacity(v).is_ok());
        }
        let mut deferred = [0u32; 2];
        for (dst, item) in deferred.iter_mut().zip(pending.drain(1..)) {
            *dst = item;
        }
        assert_eq!(deferred, [20, 30]);
        assert_eq!(pending.as_slice(), &[10]);
        assert_eq!(pending.capacity(), cap);

        // Emptying pending and skipping swap on empty preserves preallocated capacity.
        let _ = pending.drain(..);
        let mut cmds: kernel::alloc::KVec<u32> = kernel::alloc::KVec::new();
        if !pending.is_empty() {
            core::mem::swap(&mut pending, &mut cmds);
        }
        assert!(cmds.is_empty());
        assert_eq!(pending.capacity(), cap);
        Ok(())
    }

    #[test]
    fn failed_pipe_send_preserves_is_new_wptr_and_fails_commands() {
        let mut q = WorkQueueOrder::default();
        q.attach_event(BASE);

        let (j1_s, j1_c, j1_e) = q.new_job();
        let j1_end = j1_s.next();
        assert_eq!(q.commit(j1_s, j1_end, 2, 1), Ok(()));

        let mut wptr = 0u32;
        let mut is_new = true;
        let mut published = false;
        let mut aborted_err = None;

        // Timeout on a new queue must preserve is_new=true and wptr=0, avoid
        // publishing commands, and report WorkError::Timeout to the abort callback.
        let res = apply_job_send_outcome(
            Err(ETIMEDOUT),
            &mut wptr,
            2,
            &mut is_new,
            &mut q,
            |order| {
                published = true;
                order.publish(2, j1_end, j1_e + 1);
            },
            |order, err| {
                aborted_err = Some(err);
                assert!(order.abort_committed(j1_c, 2));
            },
        );
        assert_eq!(res.err(), Some(ETIMEDOUT));
        assert!(is_new);
        assert_eq!(wptr, 0);
        assert!(!published);
        assert_eq!(aborted_err, Some(WorkError::Timeout));
        assert_eq!(q.last_submitted, Some(BASE));
        assert_eq!(q.published_event_seq, 0);
        assert_eq!(q.submit_seq, 2);

        // Out-of-range firmware rptr (EIO) maps to WorkError::NoDevice and also
        // keeps is_new and wptr intact.
        let (j2_s, j2_c, j2_e) = q.new_job();
        let j2_end = j2_s.next();
        assert_eq!(q.commit(j2_s, j2_end, 1, 1), Ok(()));
        aborted_err = None;

        let res = apply_job_send_outcome(
            Err(EIO),
            &mut wptr,
            1,
            &mut is_new,
            &mut q,
            |order| {
                published = true;
                order.publish(1, j2_end, j2_e + 1);
            },
            |order, err| {
                aborted_err = Some(err);
                assert!(order.abort_committed(j2_c, 1));
            },
        );
        assert_eq!(res.err(), Some(EIO));
        assert!(is_new);
        assert_eq!(wptr, 0);
        assert!(!published);
        assert_eq!(aborted_err, Some(WorkError::NoDevice));
        assert_eq!(q.last_submitted, Some(BASE));
        assert_eq!(q.submit_seq, 3);

        // A later successful send observes is_new=true, advances wptr, clears
        // is_new, and publishes cleanly.
        let (j3_s, _j3_c, j3_e) = q.new_job();
        let j3_end = j3_s.next();
        assert_eq!(q.commit(j3_s, j3_end, 2, 1), Ok(()));
        aborted_err = None;

        let res = apply_job_send_outcome(
            Ok(()),
            &mut wptr,
            2,
            &mut is_new,
            &mut q,
            |order| {
                published = true;
                order.publish(2, j3_end, j3_e + 1);
            },
            |_order, err| aborted_err = Some(err),
        );
        assert!(res.is_ok());
        assert!(!is_new);
        assert_eq!(wptr, 2);
        assert!(published);
        assert_eq!(aborted_err, None);
        assert_eq!(q.last_submitted, Some(j3_end));
        assert_eq!(q.published_event_seq, j3_e + 1);
    }

    #[test]
    fn retired_work_list_preserves_batch_fifo_and_drops_iteratively() -> kernel::error::Result {
        let dropped = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let order = Arc::pin_init(
            new_spinlock!(KVec::with_capacity(4, GFP_KERNEL)?, "test_retire_order"),
            GFP_KERNEL,
        )?;
        let mut batch = RetiredWorkList::default();
        for id in [1u32, 2, 3, 4] {
            batch.push(TestRetiredWork::new_boxed(
                id,
                dropped.clone(),
                Some(order.clone()),
            )?);
        }
        let mut shared = RetiredWorkList::default();
        shared.append_reversed(batch);
        assert_eq!(dropped.load(Ordering::Acquire), 0);
        drop(shared);
        assert_eq!(dropped.load(Ordering::Acquire), 4);
        assert_eq!(order.lock().as_slice(), &[1, 2, 3, 4]);

        // Dropping a deep list iteratively must not recurse on the kernel stack.
        const DEEP: u32 = 2048;
        let deep_dropped = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let mut deep = RetiredWorkList::default();
        for id in 0..DEEP {
            deep.push(TestRetiredWork::new_boxed(id, deep_dropped.clone(), None)?);
        }
        drop(deep);
        assert_eq!(deep_dropped.load(Ordering::Acquire), DEEP);
        Ok(())
    }

    #[test]
    fn retire_queue_drains_coalesced_batches_on_drop() -> kernel::error::Result {
        let dropped = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let rq = RetireQueue::new()?;

        // Retiring an empty batch is a no-op.
        rq.retire(RetiredWorkList::default());

        // Retire multiple batches, including inside dma_fence::SignallingGuard
        // (matching JobSubmission::drop abort paths).
        const BATCHES: u32 = 8;
        const PER_BATCH: u32 = 16;
        for b in 0..BATCHES {
            let mut batch = RetiredWorkList::default();
            for i in 0..PER_BATCH {
                batch.push(TestRetiredWork::new_boxed(
                    b * PER_BATCH + i,
                    dropped.clone(),
                    None,
                )?);
            }
            let signalling = kernel::dma_fence::SignallingGuard::new();
            rq.retire(batch);
            drop(signalling);
        }

        // Dropping RetireQueue destroys its workqueue and waits for every
        // retired command to be dropped cleanly.
        drop(rq);
        assert_eq!(dropped.load(Ordering::Acquire), BATCHES * PER_BATCH);
        Ok(())
    }
}
