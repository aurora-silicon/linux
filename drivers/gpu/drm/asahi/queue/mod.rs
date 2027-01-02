// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Submission queue management
//!
//! This module implements the userspace view of submission queues and the logic to map userspace
//! submissions to firmware queues.

use kernel::dma_fence::*;
use kernel::prelude::*;
use kernel::{
    c_str,
    dma_fence,
    drm::sched,
    macros::versions,
    sync::{
        Arc,
        LockClassKey,
        Mutex, //
    },
    uapi,
    xarray, //
};

use crate::alloc::Allocator;
use crate::debug::*;
use crate::driver::{AsahiDevRef, AsahiDevice};
use crate::file::MAX_COMMANDS_PER_SUBMISSION;
use crate::fw::types::*;
use crate::gpu::{
    Gpu,
    GpuManager, //
};
use crate::inner_weak_ptr;
use crate::microseq;
use crate::module_parameters;
use crate::stats;
use crate::util::{
    AnyBitPattern,
    Reader, //
};
use crate::{
    alloc,
    buffer,
    channel,
    driver::AsahiRegData,
    event,
    file,
    fw,
    gpu,
    mmu,
    workqueue, //
};

use core::sync::atomic::{
    AtomicBool,
    AtomicU64,
    Ordering, //
};

const DEBUG_CLASS: DebugFlags = DebugFlags::Queue;

const WQ_SIZE: u32 = 0x500;

mod common;
mod compute;
pub(crate) mod preempt_pool;
mod render;

pub(crate) use compute::PreemptBuf;

fn can_submit_inline(dependencies_ready: bool, previous_status: Option<i32>) -> bool {
    dependencies_ready && previous_status.is_none_or(|status| status != 0)
}

/// Independent submission timeline classes for a legacy `Queue`.
///
/// Render-only, compute-only, and mixed submissions each complete in FIFO order
/// on their own subset of firmware workqueues (`q_vtx`+`q_frag`, `q_comp`, or
/// both), but a compute-only submission can overtake an earlier render-only
/// submission (and a single-engine submission can overtake an earlier mixed
/// submission). Giving each class its own hardware fence context and DRM
/// scheduler entity preserves `dma_fence` seqno monotonicity without
/// serializing independent render and compute work.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
enum SubmitKind {
    Render,
    Compute,
    Mixed,
}

const SUBMIT_KIND_COUNT: usize = 3;
const PUBLISH_FRAG_CTX: u32 = SUBMIT_KIND_COUNT as u32;
const PUBLISH_COMP_CTX: u32 = PUBLISH_FRAG_CTX + 1;
const FENCE_CTX_COUNT: u32 = PUBLISH_COMP_CTX + 1;

impl SubmitKind {
    fn from_counts(nr_render: u32, nr_compute: u32) -> Result<Self> {
        match (nr_render > 0, nr_compute > 0) {
            (true, false) => Ok(Self::Render),
            (false, true) => Ok(Self::Compute),
            (true, true) => Ok(Self::Mixed),
            (false, false) => Err(EINVAL),
        }
    }

    const fn index(self) -> usize {
        match self {
            Self::Render => 0,
            Self::Compute => 1,
            Self::Mixed => 2,
        }
    }

    const fn sched_name(self) -> &'static CStr {
        match self {
            Self::Render => c_str!("aurora_render"),
            Self::Compute => c_str!("aurora_compute"),
            Self::Mixed => c_str!("aurora_mixed"),
        }
    }

    const fn timeline_name(self) -> &'static CStr {
        match self {
            Self::Render => c_str!("queue_render"),
            Self::Compute => c_str!("queue_compute"),
            Self::Mixed => c_str!("queue_mixed"),
        }
    }
}

/// Aggregates prior finished-fence statuses across all submission timelines for
/// [`can_submit_inline`]: returns `Some(0)` if any timeline still has an
/// unsignalled submission, else the last observed non-zero status (or `None`).
fn aggregate_previous_status(statuses: impl IntoIterator<Item = Option<i32>>) -> Option<i32> {
    let mut last_done = None;
    for status in statuses.into_iter().flatten() {
        if status == 0 {
            return Some(0);
        }
        last_done = Some(status);
    }
    last_done
}

/// Internal publication gate for one submission's fragment or compute workqueue
/// entries.
///
/// Signalled once the owning job has either published its workqueue commands to
/// firmware (`published == true`) or aborted/dropped them (`published == false`)
/// and advanced `WorkQueue` `submit_seq`. Later jobs sharing that workqueue or
/// carrying an explicit barrier on its tail event depend on this fence so
/// `WorkQueue::submit()` order and exact producer-abort cancellation hold across
/// separate render, compute, and mixed scheduler entities without waiting for
/// GPU execution to finish.
struct PublishFence {
    is_frag: bool,
    event_seq: AtomicU64,
    published: AtomicBool,
}

impl PublishFence {
    fn new(contexts: &FenceContexts, is_frag: bool) -> Result<UserFence<Self>> {
        let ctx = if is_frag {
            PUBLISH_FRAG_CTX
        } else {
            PUBLISH_COMP_CTX
        };
        Ok(contexts
            .new_fence(
                ctx,
                Self {
                    is_frag,
                    event_seq: AtomicU64::new(0),
                    published: AtomicBool::new(false),
                },
            )?
            .into())
    }

    fn set_event_seq(&self, seq: u64) {
        self.event_seq.store(seq, Ordering::Release);
    }

    fn event_seq(&self) -> u64 {
        self.event_seq.load(Ordering::Acquire)
    }

    fn mark_published(&self) {
        self.published.store(true, Ordering::Release);
    }

    fn is_published(&self) -> bool {
        self.published.load(Ordering::Acquire)
    }
}

#[vtable]
impl dma_fence::FenceOps for PublishFence {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("aurora")
    }
    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        if self.is_frag {
            c_str!("publish_frag")
        } else {
            c_str!("publish_comp")
        }
    }
}

/// TVB state that a queue shares with its render jobs.
struct TvbShared {
    /// Sequence number of the last render job that carried a slot init and failed in `run()`
    /// before any of its commands reached the firmware, or 0.
    lost_init: AtomicU64,
}

/// What a render job knows about the TVB buffer it uses.
struct TvbJob {
    shared: Arc<TvbShared>,
    /// This job's render sequence number on its queue (from 1).
    seq: u64,
    /// Sequence number of the render job whose slot init this job relies on (`seq` if it carries
    /// the init itself), or 0 if no init was needed since the queue was created.
    init_seq: u64,
    /// Set by `run()` before the job's first command is published to the firmware.
    published: AtomicBool,
}

impl TvbJob {
    fn carries_init(&self) -> bool {
        self.init_seq != 0 && self.init_seq == self.seq
    }

    /// Whether the slot init this job relies on never reached the firmware.
    fn init_lost(&self) -> bool {
        init_was_lost(self.shared.lost_init.load(Ordering::Acquire), self.init_seq)
    }

    /// Called when `run()` fails or the job is dropped before running. An init
    /// carrier that published nothing lost its init; advance `lost_init`
    /// monotonically so deferred `QueueJob::drop()` of an older failed carrier
    /// cannot clobber a newer carrier's loss record.
    fn note_run_failed(&self) {
        if self.carries_init() && !self.published.load(Ordering::Acquire) {
            self.shared.lost_init.fetch_max(self.seq, Ordering::AcqRel);
        }
    }
}

/// Whether the init carried by render job `init_seq` is the one that `lost_init` reports lost.
fn init_was_lost(lost_init: u64, init_seq: u64) -> bool {
    init_seq != 0 && lost_init == init_seq
}

/// A render submission as the TVB grow sees it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum TvbUse {
    /// Its finished fence has not signalled.
    Pending,
    /// It completed without error: it and every render before it are done.
    Done,
    /// It failed in `run()` before any command reached the firmware.
    FailedUnpublished,
    /// It failed after some of its commands reached the firmware. Nothing signals when those
    /// retire (the job's other commands were rolled back), so only a later clean completion
    /// proves them done.
    FailedPublished,
}

impl TvbUse {
    fn from_status(status: i32, published: bool) -> Self {
        match status {
            0 => Self::Pending,
            1.. => Self::Done,
            _ if published => Self::FailedPublished,
            _ => Self::FailedUnpublished,
        }
    }
}

/// Drops the entries of `users` (oldest first, as classified by `seen`) that cannot hold the TVB
/// any more: a clean completion proves itself and every older entry done (renders complete in
/// order on the fragment queue), an entry that failed before reaching the firmware never held it.
/// Pending entries stay, and of the entries that failed after reaching the firmware the newest one
/// stays (it stands in for the older ones, since whatever proves it done proves them done too).
fn prune_tvb_uses<T>(users: &mut KVec<T>, seen: impl Fn(&T) -> TvbUse) {
    if let Some(done) = users.iter().rposition(|u| seen(u) == TvbUse::Done) {
        users.drain(..=done);
    }
    let newest_failed = users
        .iter()
        .rposition(|u| seen(u) == TvbUse::FailedPublished);
    let mut index = 0;
    users.retain(|u| {
        let keep = match seen(u) {
            TvbUse::Pending => true,
            TvbUse::FailedPublished => Some(index) == newest_failed,
            TvbUse::Done | TvbUse::FailedUnpublished => false,
        };
        index += 1;
        keep
    });
}

/// An entry of [`Queue::ver::tvb_users`].
struct TvbUser {
    /// Finished fence of the submission.
    fence: Fence,
    job: Arc<TvbJob>,
    /// The state last read by [`Queue::ver::prune_tvb_users`].
    seen: TvbUse,
}

/// What a submission to a full queue sleeps on until the queue has room ([`Queue::admission`]).
pub(crate) trait Room: Send + Sync {
    fn must_wait(&self) -> bool;
    fn close(&self);
    /// Sleeps, interruptibly, until the queue has room: ERESTARTSYS on a signal.
    fn wait(&self) -> Result;
}

/// Trait implemented by all versioned queues.
pub(crate) trait Queue: Send + Sync {
    /// Sets the watchdog allowance of the queue's compute commands to `requested_ms`
    /// (`drm_asahi_queue_create::compute_timeout_ms`, nonzero) and returns the allowance in
    /// effect. Only queues of GPUs that advertise DRM_ASAHI_FEATURE_COMPUTE_TIMEOUT take one.
    fn set_compute_timeout(&mut self, _requested_ms: u32) -> Result<u32> {
        Err(EINVAL)
    }

    /// Lets submissions with output syncs return once accepted
    /// (DRM_ASAHI_QUEUE_CREATE_ASYNC_SUBMIT). Only queues of GPUs that advertise
    /// DRM_ASAHI_FEATURE_ASYNC_SUBMIT take it.
    fn set_async_submit(&mut self) -> Result {
        Err(EINVAL)
    }

    /// The firmware booted afresh and kept this queue's VM, but nothing of the queue itself:
    /// the file builds it again, with the arguments it was created with, before its next
    /// submission.
    fn needs_rebuild(&self) -> bool {
        false
    }

    fn reserve_render_scs(&mut self, layouts: [u64; 2]) -> Result {
        if layouts != [0; 2] {
            return Err(EINVAL);
        }
        Ok(())
    }

    fn submit(
        &mut self,
        reg_data: &AsahiRegData<'_>,
        id: u64,
        syncs: KVVec<file::SyncItem>,
        in_sync_count: usize,
        cmdbuf_raw: &[u8],
        objects: Pin<&xarray::XArray<KBox<file::Object>>>,
    ) -> Result;

    /// The room a submitter waits for and queue destruction closes, taken from the live queue
    /// under its lock: a rebuild replaces it. Unbounded queues have none.
    fn admission(&self) -> Option<Arc<dyn Room>> {
        None
    }

    /// Fails a submission whose wait for [`Self::admission`] failed after its output syncobjs
    /// were resolved: they carry `error`, as for any failure past that point, unless it leaves
    /// them untouched (ERESTARTSYS). Queues without an admission never wait.
    fn fail_admission(&mut self, _syncs: KVVec<file::SyncItem>, _in_sync_count: usize, _error: Error) {}

    /// Waits for the work submitted so far to finish, before the mappings of a closing
    /// client go. Queues whose VMs keep user mappings for accepted jobs need not wait.
    fn drain(&mut self) {}
}

#[versions(AGX)]
struct SubQueue {
    wq: Arc<workqueue::WorkQueue::ver>,
}

#[versions(AGX)]
impl SubQueue::ver {
    fn new_job(
        &mut self,
        fence: dma_fence::Fence,
        vm_job: Arc<mmu::VmJobGuard>,
        vm_bind: Arc<mmu::VmBind>,
    ) -> SubQueueJob::ver {
        SubQueueJob::ver {
            wq: self.wq.clone(),
            vm_job,
            vm_bind,
            fence: Some(fence),
            job: None,
        }
    }
}

#[versions(AGX)]
struct SubQueueJob {
    wq: Arc<workqueue::WorkQueue::ver>,
    vm_job: Arc<mmu::VmJobGuard>,
    vm_bind: Arc<mmu::VmBind>,
    job: Option<workqueue::Job::ver>,
    fence: Option<dma_fence::Fence>,
}

#[versions(AGX)]
impl SubQueueJob::ver {
    fn get(&mut self) -> Result<&mut workqueue::Job::ver> {
        if self.job.is_none() {
            mod_pr_debug!("SubQueueJob: Creating {:?} job\n", self.wq.pipe_type());
            self.job.replace(
                self.wq.new_job(
                    self.fence.take().unwrap(),
                    self.vm_job.clone(),
                    self.vm_bind.clone(),
                )?,
            );
        }
        Ok(self.job.as_mut().expect("expected a Job"))
    }

    fn commit(&mut self) -> Result {
        match self.job.as_mut() {
            Some(job) => job.commit(),
            None => Ok(()),
        }
    }

    fn uncommit(&mut self) {
        if let Some(job) = self.job.as_mut() {
            job.uncommit();
        }
    }

    fn can_submit(&self) -> Option<Fence> {
        self.job.as_ref().and_then(|job| job.can_submit())
    }

    fn can_submit_inline(&self) -> bool {
        self.job.as_ref().is_none_or(|job| job.can_submit_inline())
    }

    fn fail_all(&self, error: workqueue::WorkError) {
        if workqueue::WorkQueue::fail_all(&*self.wq, error) {
            // Keep the queue and its ring until reboot; pinned commands retain
            // their VM guards and bindings because firmware DMA has not been
            // ruled out (mirrors `EventManager::fail_all`).
            core::mem::forget(self.wq.clone());
        }
    }
}

#[versions(AGX)]
pub(crate) struct Queue {
    dev: AsahiDevRef,
    // Drop entities before schedulers so every entity drains/kills pending jobs
    // before any scheduler finalizes, and drop all schedulers before workqueues
    // and the VM.
    entities: [sched::Entity<QueueJob::ver>; SUBMIT_KIND_COUNT],
    _scheds: [sched::Scheduler<QueueJob::ver>; SUBMIT_KIND_COUNT],
    vm: mmu::Vm,
    q_vtx: Option<SubQueue::ver>,
    q_frag: Option<SubQueue::ver>,
    q_comp: Option<SubQueue::ver>,
    fence_ctx: FenceContexts,
    inner: QueueInner::ver,
    stats: Arc<stats::StatsSnapshot>,
    /// Finished fence of the last submitted job per timeline, waited for when the queue goes away.
    last_out: [Option<Fence>; SUBMIT_KIND_COUNT],
    /// Publication gate of the last submitted render-carrying (`q_frag`) and compute-carrying
    /// (`q_comp`) job, used to preserve per-workqueue `submit_seq` order and exact explicit
    /// barrier abort detection across entities.
    last_frag_gate: Option<UserFence<PublishFence>>,
    last_comp_gate: Option<UserFence<PublishFence>>,
    /// The submissions with a render that may still use the TVB buffer: those after the newest one
    /// that completed without error. See [`Queue::ver::wait_tvb_idle`].
    tvb_users: KVec<TvbUser>,
    /// The TVB grew (or the render that re-initialised its slot never reached the firmware), so the
    /// next render must re-initialise the buffer slot. Cleared once a render with that init is
    /// pushed.
    tvb_init_pending: bool,
    /// Shared with this queue's render jobs: reports a slot init that never reached the firmware.
    tvb_shared: Arc<TvbShared>,
    /// Sequence number of the last render job pushed (0 before the first).
    tvb_seq: u64,
    /// Sequence number of the render job that carried the newest slot init, or 0.
    tvb_init_seq: u64,
    /// Firmware epoch this queue was created for (sampled from `vm`'s UAT).
    fw_epoch: u32,
    /// Lazy idle and memory-pressure reclaimer for this queue's scratch pools.
    pool_reclaimer: Arc<idle_pool::QueuePoolReclaimer>,
}

#[versions(AGX)]
pub(crate) struct QueueInner {
    dev: AsahiDevRef,
    ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
    preempt_pool: Arc<compute::PreemptPool>,
    aux_fb_pool: Arc<compute::PreemptPool>,
    scene_pool: Arc<buffer::SceneScratchPool>,
    buffer: buffer::Buffer::ver,
    gpu_context: Arc<workqueue::GpuContext>,
    notifier_list: Arc<GpuObject<fw::event::NotifierList>>,
    notifier: Arc<GpuObject<fw::event::Notifier::ver>>,
    usc_exec_base: u64,
    usage: Arc<crate::usage::Client>,
    id: u64,
    #[ver(V >= V13_0B4)]
    counter: AtomicU64,
}

/// Decrement a job fence pending counter without underflowing below zero.
///
/// Returns `Some(remaining)` on success, or `None` if the counter was already `0`.
fn decrement_pending(pending: &AtomicU64) -> Option<u64> {
    pending
        .fetch_update(Ordering::AcqRel, Ordering::Acquire, |cur| cur.checked_sub(1))
        .ok()
        .map(|prev| prev - 1)
}

#[versions(AGX)]
pub(crate) struct JobFence {
    id: u64,
    kind: SubmitKind,
    pending: AtomicU64,
    stats: Option<Arc<stats::StatsSnapshot>>,
    pmgr_guard: core::sync::atomic::AtomicPtr<gpu::PublishedPmgrGuard>,
}

#[versions(AGX)]
impl JobFence::ver {
    fn attach_pmgr_guard(&self, guard: KBox<gpu::PublishedPmgrGuard>) {
        let prev = self
            .pmgr_guard
            .swap(KBox::into_raw(guard), Ordering::AcqRel);
        if !prev.is_null() {
            // SAFETY: `prev` was allocated via `KBox::into_raw` in `attach_pmgr_guard`.
            drop(unsafe { KBox::from_raw(prev) });
        }
    }

    fn release_pmgr_guard(&self) {
        let ptr = self
            .pmgr_guard
            .swap(core::ptr::null_mut(), Ordering::AcqRel);
        if !ptr.is_null() {
            // SAFETY: `ptr` was allocated via `KBox::into_raw` in `attach_pmgr_guard`
            // and this swap uniquely claims ownership.
            drop(unsafe { KBox::from_raw(ptr) });
        }
    }

    fn add_command(self: &FenceObject<Self>) {
        self.pending.fetch_add(1, Ordering::Relaxed);
    }

    fn command_complete(self: &FenceObject<Self>) {
        let Some(remain) = decrement_pending(&self.pending) else {
            pr_warn!(
                "JobFence[{}]: command_complete called with pending == 0\n",
                self.id
            );
            return;
        };
        mod_pr_debug!(
            "JobFence[{}]: Command complete (remain: {})\n",
            self.id,
            remain
        );
        if remain == 0 {
            if let Some(stats) = &self.stats {
                stats.note_job();
            }
            // Release PMGR busy and sleep admission before signalling the scheduler fence
            // so `pending_submissions == 0` strictly happens-after `apple_pmgr_gpu_busy_put()`.
            self.release_pmgr_guard();
            mod_pr_debug!("JobFence[{}]: Signaling\n", self.id);
            self.signal();
        }
    }
}

#[versions(AGX)]
impl Drop for JobFence::ver {
    fn drop(&mut self) {
        self.release_pmgr_guard();
    }
}

#[versions(AGX)]
#[vtable]
impl dma_fence::FenceOps for JobFence::ver {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c_str!("aurora")
    }
    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        self.kind.timeline_name()
    }
}

#[versions(AGX)]
pub(crate) struct QueueJob {
    dev: AsahiDevRef,
    vm_bind: Arc<mmu::VmBind>,
    // Retain the VM when no sub-queue job exists; otherwise child jobs hold clones.
    _vm_job: Arc<mmu::VmJobGuard>,
    // Declared before `op_guard` so drop releases sleep admission before
    // `pending_submissions` drops to zero when a job aborts before publication.
    sleep_admit: Option<gpu::SleepAdmitGuard>,
    sj_vtx: Option<SubQueueJob::ver>,
    sj_frag: Option<SubQueueJob::ver>,
    sj_comp: Option<SubQueueJob::ver>,
    fence: UserFence<JobFence::ver>,
    notifier: Arc<GpuObject<fw::event::Notifier::ver>>,
    /// Pre-allocated storage for `PublishedPmgrGuard`, populated in `run()`
    /// via `KBox::write()` so the `drm_sched` run_job path never calls
    /// `GFP_KERNEL` while holding `WorkQueue::inner` or `SignallingGuard`.
    pmgr_guard_slot: Option<KBox<core::mem::MaybeUninit<gpu::PublishedPmgrGuard>>>,
    notification_count: u32,
    /// Zero until the ioctl tries publication, one for success, or a negative
    /// errno for a failed attempt. The scheduler consumes the recorded result.
    inline_result: i32,
    /// For a job with a render: the TVB slot init it relies on and whether it reached the firmware.
    tvb: Option<Arc<TvbJob>>,
    /// Buffer and render command count to credit once the job commits in `run()`.
    render_buffer: Option<(buffer::Buffer::ver, u32)>,
    /// Publication gates for this job's fragment and compute workqueue entries.
    frag_gate: Option<UserFence<PublishFence>>,
    comp_gate: Option<UserFence<PublishFence>>,
    /// Prior-submission fragment/compute publication gates that an explicit
    /// barrier in this job waits on. If that producer aborted before
    /// publishing, `run()` cancels this job instead of hanging on a stamp that
    /// will never be written.
    wait_frag_gate: Option<UserFence<PublishFence>>,
    wait_comp_gate: Option<UserFence<PublishFence>>,
    id: u64,
    // Keep the submission op guard and queued-job guard last so they drop only
    // after all subqueues, event references, fences, and `sleep_admit` are released.
    op_guard: Option<gpu::OpGuard>,
    _queued_job: gpu::QueuedJobGuard,
}

pub(crate) struct QueueTimeout {
    dev: AsahiDevRef,
    id: u64,
}

#[versions(AGX)]
impl QueueJob::ver {
    fn get_vtx(&mut self) -> Result<&mut workqueue::Job::ver> {
        self.sj_vtx
            .as_mut()
            .ok_or_else(|| {
                cls_pr_debug!(Errors, "No vertex queue\n");
                EINVAL
            })?
            .get()
    }
    fn get_frag(&mut self) -> Result<&mut workqueue::Job::ver> {
        self.sj_frag
            .as_mut()
            .ok_or_else(|| {
                cls_pr_debug!(Errors, "No fragment queue\n");
                EINVAL
            })?
            .get()
    }
    fn get_comp(&mut self) -> Result<&mut workqueue::Job::ver> {
        self.sj_comp
            .as_mut()
            .ok_or_else(|| {
                cls_pr_debug!(Errors, "No compute queue\n");
                EINVAL
            })?
            .get()
    }

    fn commit(&mut self) -> Result {
        mod_dev_dbg!(self.dev, "QueueJob {}: Committing\n", self.id);

        self.sj_vtx.as_mut().map(|a| a.commit()).unwrap_or(Ok(()))?;
        if let Err(err) = self.sj_frag.as_mut().map(|a| a.commit()).unwrap_or(Ok(())) {
            if let Some(sj) = self.sj_vtx.as_mut() {
                sj.uncommit();
            }
            return Err(err);
        }
        if let Err(err) = self.sj_comp.as_mut().map(|a| a.commit()).unwrap_or(Ok(())) {
            if let Some(sj) = self.sj_frag.as_mut() {
                sj.uncommit();
            }
            if let Some(sj) = self.sj_vtx.as_mut() {
                sj.uncommit();
            }
            return Err(err);
        }
        Ok(())
    }

    fn uncommit(&mut self) {
        if let Some(sj) = self.sj_comp.as_mut() {
            sj.uncommit();
        }
        if let Some(sj) = self.sj_frag.as_mut() {
            sj.uncommit();
        }
        if let Some(sj) = self.sj_vtx.as_mut() {
            sj.uncommit();
        }
    }

    fn barrier_dependency_lost(&self) -> bool {
        let frag_lost = self
            .wait_frag_gate
            .as_ref()
            .is_some_and(|gate| !gate.is_published());
        let comp_lost = self
            .wait_comp_gate
            .as_ref()
            .is_some_and(|gate| !gate.is_published());
        frag_lost || comp_lost
    }

    /// Synchronously drop every remaining subqueue job so their `submit_seq`
    /// counters advance together when `run()` aborts before publishing.
    fn abort_subqueues(&mut self) {
        let _ = self.sj_comp.as_mut().and_then(|sj| sj.job.take());
        let _ = self.sj_vtx.as_mut().and_then(|sj| sj.job.take());
        let _ = self.sj_frag.as_mut().and_then(|sj| sj.job.take());
    }

    /// Signal this job's publication gates once all subqueues have either
    /// published or rolled back `submit_seq`.
    fn complete_publish_gates(&mut self) {
        if let Some(gate) = self.frag_gate.take() {
            gate.signal();
        }
        if let Some(gate) = self.comp_gate.take() {
            gate.signal();
        }
    }

    fn can_submit_inline(&self) -> bool {
        self.sj_vtx
            .as_ref()
            .is_none_or(|job| job.can_submit_inline())
            && self
                .sj_frag
                .as_ref()
                .is_none_or(|job| job.can_submit_inline())
            && self
                .sj_comp
                .as_ref()
                .is_none_or(|job| job.can_submit_inline())
    }
}

/// Run every prepared subqueue after the commit point without short-circuiting.
///
/// `gpu.run_job()` publishes the workqueue ring entry before ringing the
/// doorbell, so an error on one subqueue must not skip the remaining subqueues
/// or their publication gates. Returns the first error observed, if any.
#[allow(clippy::too_many_arguments)]
fn run_committed_subqueues<F, V, C>(
    frag_sub: Option<F>,
    run_frag: impl FnOnce(F) -> Result,
    vtx_sub: Option<V>,
    run_vtx: impl FnOnce(V) -> Result,
    mark_frag_published: impl FnOnce(),
    comp_sub: Option<C>,
    run_comp: impl FnOnce(C) -> Result,
    mark_comp_published: impl FnOnce(),
) -> Option<Error> {
    let mut first_err = None;

    if let Some(sub) = frag_sub {
        if let Err(err) = run_frag(sub) {
            first_err.get_or_insert(err);
        }
    }

    if let Some(sub) = vtx_sub {
        if let Err(err) = run_vtx(sub) {
            first_err.get_or_insert(err);
        }
    }
    mark_frag_published();

    if let Some(sub) = comp_sub {
        if let Err(err) = run_comp(sub) {
            first_err.get_or_insert(err);
        }
    }
    mark_comp_published();

    first_err
}

#[versions(AGX)]
impl sched::JobImpl for QueueJob::ver {
    type TimeoutData = QueueTimeout;
    const MODULE: Option<&'static kernel::ThisModule> =
        Some(kernel::module::this_module::<crate::LocalModule>());

    fn timeout_data(&self) -> QueueTimeout {
        QueueTimeout {
            dev: self.dev.clone(),
            id: self.id,
        }
    }

    fn prepare(job: &mut Self) -> Option<Fence> {
        mod_dev_dbg!(job.dev, "QueueJob {}: Checking runnability\n", job.id);

        // Already-inline-submitted jobs (succeeded or failed) hold their own
        // completion/error state and must retire immediately without parking
        // behind the sleep gate fence during sleep drain.
        if job.inline_result != 0 {
            return None;
        }

        if let Some(sj) = job.sj_vtx.as_ref() {
            if let Some(fence) = sj.can_submit() {
                mod_dev_dbg!(
                    job.dev,
                    "QueueJob {}: Blocking due to vertex queue full\n",
                    job.id
                );
                return Some(fence);
            }
        }
        if let Some(sj) = job.sj_frag.as_ref() {
            if let Some(fence) = sj.can_submit() {
                mod_dev_dbg!(
                    job.dev,
                    "QueueJob {}: Blocking due to fragment queue full\n",
                    job.id
                );
                return Some(fence);
            }
        }
        if let Some(sj) = job.sj_comp.as_ref() {
            if let Some(fence) = sj.can_submit() {
                mod_dev_dbg!(
                    job.dev,
                    "QueueJob {}: Blocking due to compute queue full\n",
                    job.id
                );
                return Some(fence);
            }
        }

        // Admit the job atomically under `sleep_gate` as the final step of
        // `prepare()`, so a concurrent `sleep_pause()` either parks this job
        // behind `SleepGateFence` or waits for its full execution to drain.
        if job.sleep_admit.is_none() {
            if let Some(guard) = job.dev.registration_guard() {
                if let Some(fence) = guard.registration_data_with(|reg_data| {
                    let Ok(gpu) = reg_data
                        .gpu
                        .clone()
                        .arc_as_any()
                        .downcast::<gpu::GpuManager::ver>()
                    else {
                        return None;
                    };
                    match gpu.try_admit_for_sleep() {
                        Ok(admit) => {
                            job.sleep_admit = Some(admit);
                            None
                        }
                        Err(fence) => Some(fence),
                    }
                }) {
                    mod_dev_dbg!(job.dev, "QueueJob {}: Deferring while GPU sleeps\n", job.id);
                    return Some(fence);
                }
            }
        }

        None
    }

    #[allow(unused_assignments)]
    fn run(job: &mut Self) -> Result<Option<dma_fence::Fence>> {
        if job.inline_result != 0 {
            return if job.inline_result == 1 {
                Ok(Some(Fence::from_fence(&job.fence)))
            } else {
                Err(Error::from_errno(job.inline_result))
            };
        }

        // A render that relies on a slot init which never reached the firmware would tile with a
        // stale slot. Fail it before publishing anything; the next submission re-initialises.
        if job.tvb.as_ref().is_some_and(|tvb| tvb.init_lost()) {
            cls_pr_debug!(
                Errors,
                "QueueJob {}: Cancelled, its TVB slot init never reached the firmware\n",
                job.id
            );
            job.sleep_admit = None;
            job.abort_subqueues();
            job.complete_publish_gates();
            return Err(ECANCELED);
        }

        // A job whose explicit barrier waits on an earlier submission that aborted before
        // publishing would hang waiting on a firmware stamp that will never be written.
        if job.barrier_dependency_lost() {
            cls_pr_debug!(
                Errors,
                "QueueJob {}: Cancelled, an earlier command its barrier waits on never reached the firmware\n",
                job.id
            );
            job.sleep_admit = None;
            job.abort_subqueues();
            if let Some(tvb) = job.tvb.as_ref() {
                tvb.note_run_failed();
            }
            job.complete_publish_gates();
            return Err(ECANCELED);
        }

        mod_dev_dbg!(job.dev, "QueueJob {}: Running Job\n", job.id);

        // We can only increase the notifier threshold here, now that we are
        // actually running the job. We cannot increase it while queueing the
        // job without introducing subtle race conditions. Suppose we did, as
        // early versions of drm/asahi did:
        //
        // 1. When processing the ioctl submit, a job is queued to drm_sched.
        //    Incorrectly, the notifier threshold is increased, gating firmware
        //    events.
        // 2. When DRM schedules an event, the hardware is kicked.
        // 3. When the number of processed jobs equals the threshold, the
        //    firmware signals the complete event to the kernel
        // 4. When the kernel gets a complete event, we signal the out-syncs.
        //
        // Does that work? There are a few scenarios.
        //
        // 1. There is nothing else ioctl submitted before the job completes.
        //    The job is scheduled, completes, and signals immediately.
        //    Everything works.
        // 2. There is nontrivial sync across different queues. Since each queue
        //    has a separate own notifier threshold, submitting one does not
        //    block scheduling of the other. Everything works the way you'd
        //    expect. drm/sched handles the wait/signal ordering.
        // 3. Two ioctls are submitted back-to-back. The first signals a fence
        //    that the second waits on. Due to the notifier threshold increment,
        //    the first job's completion event is deferred. But in good
        //    conditions, drm/sched will schedule the second submit anyway
        //    because it kills the pointless intra-queue sync. Then both
        //    commands execute and are signalled together.
        // 4. Two ioctls are submitted back-to-back as above, but conditions are
        //    bad. Reporting completion of the first job is still masked by the
        //    notifier threshold, but the intra-queue fences are not optimized
        //    out in drm/sched... drm/sched doesn't schedule the second job
        //    until the first is signalled, but the first isn't signalled until
        //    the second is completed, but the second can't complete until it's
        //    scheduled. We hang!
        //
        // In good conditions, everything works properly and/or we win the race
        // to mask the issue. So the issue here is challenging to hit.
        // Nevertheless, we do need to get it right.
        //
        // The intention with drm/sched is that jobs that are not yet scheduled
        // are "invisible" to the firmware. Incrementing the notifier threshold
        // earlier than this violates that which leads to circles like the
        // above. Deferring the increment to submit solves the race.
        let dev = job.dev.clone();
        let Some(guard) = dev.registration_guard() else {
            job.sleep_admit = None;
            job.abort_subqueues();
            if let Some(tvb) = job.tvb.as_ref() {
                tvb.note_run_failed();
            }
            job.complete_publish_gates();
            return Err(ENODEV);
        };

        let mut published = false;
        let ret = guard.registration_data_with(|reg_data| {
            let gpu = match reg_data
                .gpu
                .clone()
                .arc_as_any()
                .downcast::<gpu::GpuManager::ver>()
            {
                Ok(gpu) => gpu,
                Err(_) => {
                    dev_crit!(job.dev.as_ref(), "GpuManager mismatched with QueueJob!\n");
                    return Err(EIO);
                }
            };

            if job.sleep_admit.is_none() {
                let admit = gpu.try_admit_for_sleep().map_err(|_| EAGAIN)?;
                job.sleep_admit = Some(admit);
            }

            // Take all subqueue jobs together before calling any fallible
            // submit(), so an early error aborts every subqueue synchronously
            // instead of splitting cleanup between run() and QueueJob::drop().
            let mut frag_job = job.sj_frag.as_mut().and_then(|sj| sj.job.take());
            let mut vtx_job = job.sj_vtx.as_mut().and_then(|sj| sj.job.take());
            let mut comp_job = job.sj_comp.as_mut().and_then(|sj| sj.job.take());
            let has_work = frag_job.is_some() || vtx_job.is_some() || comp_job.is_some();

            // Confirm display and non-tiered fabric/DCS rails, record GPU
            // activity in apple-pmgr-misc, and populate the pre-allocated fence
            // ownership slot BEFORE entering `SignallingGuard` or taking any
            // `WorkQueue::inner` lock. Reverse declaration drop order then
            // guarantees any rollback (including `submit()` error or
            // `gpu.is_crashed()`) releases workqueue locks and exits the
            // signalling scope before dropping `PublishedPmgrGuard`.
            let published_guard = if has_work {
                let busy = gpu.acquire_pmgr_busy()?;
                let slot = job.pmgr_guard_slot.take().ok_or(ENOMEM)?;
                Some(KBox::write(
                    slot,
                    gpu::PublishedPmgrGuard::new(busy, job.sleep_admit.take()),
                ))
            } else {
                job.sleep_admit = None;
                None
            };

            if job.op_guard.is_none() {
                job.op_guard = Some(gpu.start_op()?);
            }

            // Annotate the publication critical section identically across both
            // drm_sched worker and inline-submit callers so lockdep enforces the
            // `dma_fence_map -> WorkQueue::inner` order and forbids `GFP_KERNEL`
            // allocations while workqueue locks are held.
            let signalling = dma_fence::SignallingGuard::new();

            // First submit all the commands for each queue. This can fail.
            let frag_sub = if let Some(wqjob) = frag_job.as_mut() {
                mod_dev_dbg!(job.dev, "QueueJob {}: Submit fragment\n", job.id);
                Some(wqjob.submit()?)
            } else {
                None
            };

            let vtx_sub = if let Some(wqjob) = vtx_job.as_mut() {
                mod_dev_dbg!(job.dev, "QueueJob {}: Submit vertex\n", job.id);
                Some(wqjob.submit()?)
            } else {
                None
            };

            let comp_sub = if let Some(wqjob) = comp_job.as_mut() {
                mod_dev_dbg!(job.dev, "QueueJob {}: Submit compute\n", job.id);
                Some(wqjob.submit()?)
            } else {
                None
            };

            // Abort cleanly before modifying any firmware-visible state if a
            // concurrent firmware crash already raced with `submit()`.
            if gpu.is_crashed() {
                return Err(ENODEV);
            }

            // Prepared submissions still hold their workqueue locks and have not
            // published cpu_wptr. Only count them after every fallible submit()
            // succeeded and the GPU is still alive, before the first run_job
            // exposes commands to firmware.
            job.notifier.threshold.with(|raw, _inner| {
                raw.increase(job.notification_count);
            });
            if let Some((ref buffer, ref mut render_count)) = job.render_buffer {
                let count = core::mem::take(render_count);
                buffer.increment_by(count);
            }

            // Now we fully commit to running the job. From here on the firmware may see the
            // job's commands (`run_job()` publishes them before it rings the doorbell).
            // Transfer PMGR busy + sleep admission ownership to `job.fence` BEFORE the first
            // `gpu.run_job()` so a post-publication doorbell failure keeps PMGR busy alive
            // until firmware completion or recovery drains the published workqueue entries.
            if let Some(guard) = published_guard {
                job.fence.attach_pmgr_guard(guard);
            }
            published = true;
            if let Some(tvb) = job.tvb.as_ref() {
                tvb.published.store(true, Ordering::Release);
            }

            let had_frag = frag_sub.is_some();
            let had_vtx = vtx_sub.is_some();
            let had_comp = comp_sub.is_some();

            // Once committed, never short-circuit between subqueues or return
            // `Err` to drm_sched: every present subqueue must publish into its
            // ring and mark its gate published so firmware state, barriers, and
            // `job.fence` (which owns `published_guard`) stay consistent.
            let post_commit_err = run_committed_subqueues(
                frag_sub,
                |a| {
                    mod_dev_dbg!(job.dev, "QueueJob {}: Run fragment\n", job.id);
                    gpu.run_job(a)
                },
                vtx_sub,
                |a| {
                    mod_dev_dbg!(job.dev, "QueueJob {}: Run vertex\n", job.id);
                    gpu.run_job(a)
                },
                || {
                    if let Some(gate) = job.frag_gate.as_ref() {
                        gate.mark_published();
                    }
                },
                comp_sub,
                |a| {
                    mod_dev_dbg!(job.dev, "QueueJob {}: Run compute\n", job.id);
                    gpu.run_job(a)
                },
                || {
                    if let Some(gate) = job.comp_gate.as_ref() {
                        gate.mark_published();
                    }
                },
            );

            drop(signalling);

            mod_dev_dbg!(job.dev, "QueueJob {}: Drop compute job\n", job.id);
            core::mem::drop(comp_job);
            mod_dev_dbg!(job.dev, "QueueJob {}: Drop vertex job\n", job.id);
            core::mem::drop(vtx_job);
            mod_dev_dbg!(job.dev, "QueueJob {}: Drop fragment job\n", job.id);
            core::mem::drop(frag_job);

            if let Some(err) = post_commit_err {
                dev_err!(
                    job.dev.as_ref(),
                    "QueueJob {}: Post-commit submission failed: {:?}\n",
                    job.id,
                    err
                );
            }
            if gpu.is_crashed() {
                if post_commit_err.is_some() {
                    gpu.fail_all_workqueues();
                }
                if had_frag {
                    if let Some(sj) = job.sj_frag.as_ref() {
                        sj.fail_all(workqueue::WorkError::NoDevice);
                    }
                }
                if had_vtx {
                    if let Some(sj) = job.sj_vtx.as_ref() {
                        sj.fail_all(workqueue::WorkError::NoDevice);
                    }
                }
                if had_comp {
                    if let Some(sj) = job.sj_comp.as_ref() {
                        sj.fail_all(workqueue::WorkError::NoDevice);
                    }
                }
            }

            Ok(Some(Fence::from_fence(&job.fence)))
        });
        if ret.is_err() {
            if !published {
                job.sleep_admit = None;
            }
            job.abort_subqueues();
            if let Some(tvb) = job.tvb.as_ref() {
                tvb.note_run_failed();
            }
        }
        job.complete_publish_gates();
        ret
    }

    fn timed_out(job: &mut QueueTimeout, _finished: bool) -> sched::Status {
        // FIXME: Handle timeouts properly
        dev_err!(
            job.dev.as_ref(),
            "QueueJob {}: Job timed out on the DRM scheduler, things will probably break\n",
            job.id
        );
        sched::Status::NoDevice
    }

    fn cancel(job: &mut Self) {
        dev_info!(
            job.dev.as_ref(),
            "QueueJob {}: Job canceled on DRM scheduler teardown\n",
            job.id
        );
    }
}

#[versions(AGX)]
impl Drop for QueueJob::ver {
    fn drop(&mut self) {
        mod_dev_dbg!(self.dev, "QueueJob {}: Dropping\n", self.id);
        self.abort_subqueues();
        if let Some(tvb) = self.tvb.as_ref() {
            tvb.note_run_failed();
        }
        self.complete_publish_gates();
    }
}

static QUEUE_NAME: &CStr = c_str!("aurora_fence");
static QUEUE_CLASS_KEY: Pin<&LockClassKey> = kernel::static_lock_class!();

#[versions(AGX)]
impl Queue::ver {
    /// Create a new user queue.
    #[allow(clippy::too_many_arguments)]
    pub(crate) fn new(
        dev: AsahiDevice,
        gpu: &dyn GpuManager,
        vm: mmu::Vm,
        alloc: &mut gpu::KernelAllocators,
        ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
        ualloc_priv: Arc<Mutex<alloc::DefaultAllocator>>,
        event_manager: Arc<event::EventManager>,
        stats: Arc<stats::StatsSnapshot>,
        mgr: &buffer::BufferManager::ver,
        id: u64,
        priority: u32,
        usc_exec_base: u64,
        usage: Arc<crate::usage::Client>,
    ) -> Result<Queue::ver> {
        mod_dev_dbg!(dev, "[Queue {}] Creating queue\n", id);

        // Must be shared, no cache management on this one!
        let mut notifier_list = alloc.shared.new_default::<fw::event::NotifierList>()?;

        let self_ptr = notifier_list.weak_pointer();
        notifier_list.with_mut(|raw, _inner| {
            raw.list_head.next = Some(inner_weak_ptr!(self_ptr, list_head));
        });

        let threshold = alloc.shared.new_default::<fw::event::Threshold>()?;

        let notifier: Arc<GpuObject<fw::event::Notifier::ver>> = Arc::new(
            alloc.private.new_init(
                /*try_*/ init!(fw::event::Notifier::ver { threshold }),
                |inner, _p| {
                    try_init!(fw::event::raw::Notifier::ver {
                        threshold: inner.threshold.gpu_pointer(),
                        generation: AtomicU32::new(id as u32),
                        cur_count: AtomicU32::new(0),
                        unk_10: AtomicU32::new(0x50),
                        state: Default::default()
                    })
                },
            )?,
            GFP_KERNEL,
        )?;

        // Priorities are handled by the AGX scheduler, there is no meaning within a
        // per-queue scheduler. Use a single run queue with Kernel priority on each
        // independent timeline scheduler (render, compute, mixed), sharing one
        // ordered reclaim-safe submit workqueue so `QueueJob::run()` updates to the
        // shared firmware notifier threshold stay serialized while each timeline
        // keeps its own monotonic `drm_sched` fence context and pending list.
        let submit_wq = Arc::new(
            kernel::workqueue::OwnedQueue::new_ordered_reclaim(c_str!("aurora_sched"))?,
            GFP_KERNEL,
        )?;
        let sched_render = sched::Scheduler::new_with_queues(
            dev.as_ref().as_ref(),
            1,
            WQ_SIZE,
            0,
            100000,
            SubmitKind::Render.sched_name(),
            Some(submit_wq.clone()),
            None,
        )?;
        let sched_compute = sched::Scheduler::new_with_queues(
            dev.as_ref().as_ref(),
            1,
            WQ_SIZE,
            0,
            100000,
            SubmitKind::Compute.sched_name(),
            Some(submit_wq.clone()),
            None,
        )?;
        let sched_mixed = sched::Scheduler::new_with_queues(
            dev.as_ref().as_ref(),
            1,
            WQ_SIZE,
            0,
            100000,
            SubmitKind::Mixed.sched_name(),
            Some(submit_wq),
            None,
        )?;
        let entities = [
            sched::Entity::new(&sched_render, sched::Priority::Kernel)?,
            sched::Entity::new(&sched_compute, sched::Priority::Kernel)?,
            sched::Entity::new(&sched_mixed, sched::Priority::Kernel)?,
        ];
        let scheds = [sched_render, sched_compute, sched_mixed];

        let buffer = buffer::Buffer::ver::new(
            gpu, alloc, ualloc.clone(), ualloc_priv, mgr, buffer::ParameterListPlacement::VmPrivate,
        )?;

        let fw_epoch = vm.current_firmware_epoch();
        let gpu_context = Arc::new(
            workqueue::GpuContext::new(dev.clone(), alloc, buffer.any_ref(), fw_epoch)?,
            GFP_KERNEL,
        )?;
        // Every command of this queue points the firmware at the notifier, and the notifier links
        // into the notifier list of the work queues. Keep it as long as they are kept, until the
        // context is invalidated, instead of freeing it with the last command.
        gpu_context.retain(KBox::new(notifier.clone(), GFP_KERNEL)?)?;

        let pool_activity = idle_pool::PoolActivity::new()?;
        let preempt_pool = compute::PreemptPool::new_with_activity(Some(pool_activity.clone()))?;
        let aux_fb_pool = compute::PreemptPool::new_with_activity(Some(pool_activity.clone()))?;
        let scene_pool = buffer::SceneScratchPool::new_with_activity(Some(pool_activity.clone()))?;
        let pool_reclaimer = idle_pool::QueuePoolReclaimer::new(
            scene_pool.clone(),
            aux_fb_pool.clone(),
            preempt_pool.clone(),
            ualloc.clone(),
            pool_activity,
        )?;

        let mut ret = Queue::ver {
            dev: dev.clone(),
            entities,
            _scheds: scheds,
            vm,
            q_vtx: None,
            q_frag: None,
            q_comp: None,
            fence_ctx: FenceContexts::new(FENCE_CTX_COUNT, QUEUE_NAME, QUEUE_CLASS_KEY)?,
            stats,
            last_out: [const { None }; SUBMIT_KIND_COUNT],
            last_frag_gate: None,
            last_comp_gate: None,
            tvb_users: KVec::new(),
            tvb_init_pending: false,
            tvb_shared: Arc::new(
                TvbShared {
                    lost_init: AtomicU64::new(0),
                },
                GFP_KERNEL,
            )?,
            tvb_seq: 0,
            tvb_init_seq: 0,
            fw_epoch,
            pool_reclaimer,
            inner: QueueInner::ver {
                dev: dev.clone(),
                ualloc,
                preempt_pool,
                aux_fb_pool,
                scene_pool,
                gpu_context,
                buffer,
                notifier_list: Arc::new(notifier_list, GFP_KERNEL)?,
                notifier,
                usc_exec_base,
                usage,
                id,
                #[ver(V >= V13_0B4)]
                counter: AtomicU64::new(0),
            },
        };

        // Rendering structures
        let tvb_blocks = module_parameters::initial_tvb_size.value();

        ret.inner.buffer.ensure_blocks(tvb_blocks)?;

        ret.q_vtx = Some(SubQueue::ver {
            wq: workqueue::WorkQueue::ver::new(
                dev.clone(),
                gpu.get_cfg(),
                alloc,
                event_manager.clone(),
                ret.inner.gpu_context.clone(),
                ret.inner.notifier_list.clone(),
                channel::PipeType::Vertex,
                id,
                priority,
                WQ_SIZE,
            )?,
        });

        ret.q_frag = Some(SubQueue::ver {
            wq: workqueue::WorkQueue::ver::new(
                dev.clone(),
                gpu.get_cfg(),
                alloc,
                event_manager.clone(),
                ret.inner.gpu_context.clone(),
                ret.inner.notifier_list.clone(),
                channel::PipeType::Fragment,
                id,
                priority,
                WQ_SIZE,
            )?,
        });

        // Compute structures
        ret.q_comp = Some(SubQueue::ver {
            wq: workqueue::WorkQueue::ver::new(
                dev.clone(),
                gpu.get_cfg(),
                alloc,
                event_manager,
                ret.inner.gpu_context.clone(),
                ret.inner.notifier_list.clone(),
                channel::PipeType::Compute,
                id,
                priority,
                WQ_SIZE,
            )?,
        });

        ret.pool_reclaimer.register()?;

        mod_dev_dbg!(dev, "[Queue {}] Queue created\n", id);
        Ok(ret)
    }
}

const SQ_RENDER: usize = 0;
const SQ_COMPUTE: usize = 1;
const SQ_COUNT: usize = 2;

/// Bytes of a render command this queue implements. The fields from `ts_frag_end_copies` on
/// belong to other runtimes and must be zero here, as must any bytes beyond the kernel's
/// structure.
const RENDER_SUPPORTED_SIZE: usize =
    core::mem::offset_of!(uapi::drm_asahi_cmd_render, ts_frag_end_copies);
/// Bytes of a compute command this queue implements; see [`RENDER_SUPPORTED_SIZE`].
const COMPUTE_SUPPORTED_SIZE: usize =
    core::mem::offset_of!(uapi::drm_asahi_cmd_compute, ts_end_copies);

// SAFETY: All bit patterns are valid by construction.
unsafe impl AnyBitPattern for uapi::drm_asahi_cmd_header {}
// SAFETY: This UAPI record consists of integer fields and nested integer records.
unsafe impl AnyBitPattern for uapi::drm_asahi_cmd_render {}
// SAFETY: This UAPI record consists of integer fields and nested integer records.
unsafe impl AnyBitPattern for uapi::drm_asahi_cmd_compute {}
// SAFETY: This UAPI record consists of integer fields and nested integer records.
unsafe impl AnyBitPattern for uapi::drm_asahi_attachment {}

/// Returns the number of attachment records in a `SET_*_ATTACHMENTS` payload of `size` bytes.
///
/// The payload must hold whole records: both passes over the command buffer advance by the
/// header's size, so a remainder would be skipped by one and parsed as a header by the other.
fn attachment_count(size: usize) -> Result<usize> {
    const STRIDE: usize = core::mem::size_of::<uapi::drm_asahi_attachment>();

    if size % STRIDE != 0 {
        return Err(EINVAL);
    }

    let count = size / STRIDE;
    if count > microseq::MAX_ATTACHMENTS {
        return Err(EINVAL);
    }

    Ok(count)
}

fn build_attachments(reader: &mut Reader<'_>, size: usize) -> Result<microseq::Attachments> {
    let count = attachment_count(size)?;

    let mut attachments = microseq::Attachments {
        count: count as u32,
        ..Default::default()
    };

    for i in 0..count {
        let att: uapi::drm_asahi_attachment = reader.read()?;

        if att.flags != 0 || att.pad != 0 {
            return Err(EINVAL);
        }

        // Some kind of power-of-2 exponent related to attachment size, in
        // bounds [1, 6]? We don't know what this is exactly yet.
        let unk_e = 1;

        let cache_lines = att.size.div_ceil(128);
        attachments.list[i] = microseq::Attachment {
            address: U64(att.pointer),
            size: cache_lines.try_into()?,
            unk_c: 0x17,
            unk_e: unk_e as u16,
        };
    }

    Ok(attachments)
}

#[derive(Debug, Default, Copy, Clone, PartialEq, Eq)]
struct Pass1Summary {
    nr_commands: u32,
    last_compute: u32,
    last_render: u32,
    nr_render: u32,
    nr_compute: u32,
    max_tvb_blocks: usize,
}

fn command_allows_barriers(cmd_type: u32) -> bool {
    matches!(
        cmd_type,
        uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER
            | uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE
    )
}

fn header_has_barriers(header: &uapi::drm_asahi_cmd_header) -> bool {
    header.vdm_barrier != uapi::DRM_ASAHI_BARRIER_NONE as u16
        || header.cdm_barrier != uapi::DRM_ASAHI_BARRIER_NONE as u16
}

fn scan_pass1_commands<F>(cmdbuf: &mut Reader<'_>, mut render_tvb_blocks: F) -> Result<Pass1Summary>
where
    F: FnMut(&uapi::drm_asahi_cmd_render) -> Result<usize>,
{
    let mut out = Pass1Summary::default();

    while !cmdbuf.is_empty() {
        let header: uapi::drm_asahi_cmd_header = cmdbuf.read()?;
        let payload_size = header.size as usize;
        let cmd_type = u32::from(header.cmd_type);

        if !command_allows_barriers(cmd_type) && header_has_barriers(&header) {
            return Err(EINVAL);
        }

        match cmd_type {
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER => {
                let render: uapi::drm_asahi_cmd_render = cmdbuf
                    .read_supported(payload_size, RENDER_SUPPORTED_SIZE)
                    .inspect_err(|_| {
                        cls_pr_debug!(Errors, "Unsupported render command fields\n")
                    })?;
                out.max_tvb_blocks = out.max_tvb_blocks.max(render_tvb_blocks(&render)?);
            }
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE => {
                let _compute: uapi::drm_asahi_cmd_compute = cmdbuf
                    .read_supported(payload_size, COMPUTE_SUPPORTED_SIZE)
                    .inspect_err(|_| {
                        cls_pr_debug!(Errors, "Unsupported compute command fields\n")
                    })?;
            }
            uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_VERTEX_ATTACHMENTS
            | uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS
            | uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_COMPUTE_ATTACHMENTS => {
                let _ = build_attachments(cmdbuf, payload_size)?;
            }
            _ => {
                cls_pr_debug!(Errors, "Unknown command type {}\n", header.cmd_type);
                return Err(EINVAL);
            }
        }
        out.nr_commands += 1;

        match cmd_type {
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER => {
                out.last_render = out.nr_commands;
                out.nr_render += 1;
            }
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE => {
                out.last_compute = out.nr_commands;
                out.nr_compute += 1;
            }
            _ => {}
        }
    }

    Ok(out)
}

/// Status of `fence`: 0 while pending, 1 once signalled without error, a negative errno once
/// signalled with an error.
fn fence_status(fence: &dyn RawDmaFence) -> i32 {
    // SAFETY: `fence` owns a live dma_fence reference for the duration of the call.
    unsafe { kernel::bindings::dma_fence_get_status(fence.raw()) }
}

/// Waits for `fence` to signal. Returns `Ok(false)` if `timeout` (in jiffies) ran out first, and
/// `ERESTARTSYS` if `interruptible` and a signal arrived.
fn wait_fence(fence: &Fence, interruptible: bool, timeout: kernel::ffi::c_long) -> Result<bool> {
    // SAFETY: `fence` holds a reference for the duration of the call. The callers hold no lock
    // that its completion needs.
    let ret = unsafe { kernel::bindings::dma_fence_wait_timeout(fence.raw(), interruptible, timeout) };
    if ret < 0 {
        Err(Error::from_errno(ret as i32))
    } else {
        Ok(ret > 0)
    }
}

#[versions(AGX)]
impl Queue::ver {
    /// Add a barrier to `queue_job` that waits for `event`.
    fn add_explicit_barrier(
        dev: &AsahiDevRef,
        gpu: &gpu::GpuManager::ver,
        queue_job: &mut workqueue::Job::ver,
        event: &workqueue::QueueEventInfo::ver,
        vm_slot: u32,
        id: u64,
    ) -> Result {
        let mut alloc = gpu.alloc();
        mod_dev_dbg!(dev, "[Submission {}] Create Explicit Barrier\n", id);
        let barrier = alloc.private.new_init(
            pin_init::zeroed::<fw::workqueue::Barrier>(),
            |_inner, _p| {
                let queue_job = &*queue_job;
                try_init!(fw::workqueue::raw::Barrier {
                    tag: fw::workqueue::CommandType::Barrier,
                    wait_stamp: event.fw_stamp_pointer,
                    wait_value: event.value,
                    wait_slot: event.slot,
                    stamp_self: queue_job.event_info().value.next(),
                    uuid: 0xffffbbbb,
                    external_barrier: 0,
                    internal_barrier_type: 1,
                    padding: Default::default(),
                })
            },
        )?;
        mod_dev_dbg!(dev, "[Submission {}] Add Explicit Barrier\n", id);
        queue_job.add(barrier, vm_slot)
    }

    /// Waits, for at most [`QUEUE_CLOSE_WAIT_MS`] total across all submission
    /// timelines, for the last submitted job of each timeline to finish. Within
    /// each timeline jobs complete in order, so its latest finished fence covers
    /// every earlier job on that timeline.
    fn wait_submitted(&self) {
        let start = kernel::time::Instant::<kernel::time::Monotonic>::now();
        for fence in self.last_out.iter().flatten() {
            if fence_status(fence) != 0 {
                continue;
            }
            let elapsed_ms = start.elapsed().as_millis().max(0) as u64;
            let remaining_ms = u64::from(QUEUE_CLOSE_WAIT_MS).saturating_sub(elapsed_ms);
            let timeout =
                kernel::time::msecs_to_jiffies(remaining_ms as u32) as kernel::ffi::c_long;
            if let Ok(false) = wait_fence(fence, false, timeout) {
                dev_warn!(
                    self.dev.as_ref(),
                    "[Queue {}] Closing with work still running after {} ms\n",
                    self.inner.id,
                    QUEUE_CLOSE_WAIT_MS
                );
                break;
            }
        }
    }

    /// Drops the entries of [`Self::tvb_users`] that can no longer be using the TVB buffer (see
    /// [`prune_tvb_uses`]). Each entry's fence status is read once per call.
    fn prune_tvb_users(&mut self) {
        for user in self.tvb_users.iter_mut() {
            user.seen = TvbUse::from_status(
                fence_status(&user.fence),
                user.job.published.load(Ordering::Acquire),
            );
        }
        prune_tvb_uses(&mut self.tvb_users, |user| user.seen);
    }

    /// Waits until no earlier submission of this queue can still be using its TVB buffer.
    ///
    /// The wait is interruptible and has no time limit of its own: earlier work may legitimately
    /// run long (or wait on its own in-fences), and the scheduler's timeout covers a hung job. A
    /// signal returns `ERESTARTSYS`. Nothing of the current submission is published yet when this
    /// runs, so the ioctl restarts cleanly.
    ///
    /// If the newest such submission failed after some of its work reached the firmware, nothing
    /// will signal when that work retires, so the buffer cannot be proven idle and this returns
    /// `ECANCELED` (the submission that needs the growth fails, the buffer is left alone).
    fn wait_tvb_idle(&mut self) -> Result {
        loop {
            self.prune_tvb_users();
            let Some(user) = self.tvb_users.last() else {
                return Ok(());
            };
            if user.seen == TvbUse::FailedPublished {
                cls_pr_debug!(
                    Errors,
                    "submit: TVB cannot grow: render {} failed after reaching the firmware\n",
                    user.job.seq
                );
                return Err(ECANCELED);
            }
            let fence = user.fence.clone();
            wait_fence(&fence, true, kernel::task::MAX_SCHEDULE_TIMEOUT)?;
        }
    }
}

#[versions(AGX)]
impl Queue for Queue::ver {
    fn needs_rebuild(&self) -> bool {
        self.fw_epoch != self.vm.current_firmware_epoch()
    }

    fn drain(&mut self) {
        self.wait_submitted();
    }

    fn submit<'drm>(
        &mut self,
        reg_data: &AsahiRegData<'drm>,
        id: u64,
        mut syncs: KVVec<file::SyncItem>,
        in_sync_count: usize,
        cmdbuf_raw: &[u8],
        objects: Pin<&xarray::XArray<KBox<file::Object>>>,
    ) -> Result {
        let gpu = match reg_data
            .gpu
            .clone()
            .arc_as_any()
            .downcast::<gpu::GpuManager::ver>()
        {
            Ok(gpu) => gpu,
            Err(_) => {
                dev_crit!(self.dev.as_ref(), "GpuManager mismatched with JobImpl!\n");
                return Err(EIO);
            }
        };

        mod_dev_dbg!(self.dev, "[Submission {}] Submit job\n", id);

        if gpu.is_crashed() {
            dev_err!(
                self.dev.as_ref(),
                "[Submission {}] GPU is crashed, cannot submit\n",
                id
            );
            return Err(ENODEV);
        }

        let mut cmdbuf = Reader::new(cmdbuf_raw);

        // First, parse the headers to determine the number of compute/render
        // commands. This will be used to determine when to flush stamps.
        //
        // We also use it to determine how many notifications the job will
        // generate. We could calculate that in the second pass since we don't
        // need until much later, but it's convenient to gather everything at
        // the same time.
        let Pass1Summary {
            nr_commands: _,
            last_compute,
            last_render,
            nr_render,
            nr_compute,
            max_tvb_blocks,
        } = scan_pass1_commands(&mut cmdbuf, |render| {
            QueueInner::ver::render_min_tvb_blocks(&gpu, render)
        })?;

        // Validate the number of hardware commands, ignoring software commands
        let nr_hw_commands = nr_render + nr_compute;
        if nr_hw_commands == 0 || nr_hw_commands > MAX_COMMANDS_PER_SUBMISSION {
            cls_pr_debug!(
                Errors,
                "submit: Command count {} out of valid range [1, {}]\n",
                nr_hw_commands,
                MAX_COMMANDS_PER_SUBMISSION - 1
            );
            return Err(EINVAL);
        }

        // The firmware buffer manager owns a TVB buffer while scenes on it are in flight. Growing
        // it then (new blocks in its block list plus an InitBuffer of its bound slot) corrupts the
        // tiling of those scenes: on G13 clustered rendering the tiler writes to VA 0. So size the
        // buffer for every render of this submission before any of it is published, and only once
        // no earlier render of this queue (the only other user of the buffer) can still use it.
        // The size the overflow statistics ask for is folded in, so that growth from them also
        // happens on a busy queue, with one wait per growth step (3x each).
        if nr_render > 0 {
            // The render that carried the newest slot init failed before reaching the firmware,
            // and the renders after it that rely on that init fail in `run()` too. Nothing on the
            // firmware uses the slot since then, so this render initialises it again.
            if init_was_lost(
                self.tvb_shared.lost_init.load(Ordering::Acquire),
                self.tvb_init_seq,
            ) {
                self.tvb_init_pending = true;
            }
            let cur_blocks = self.inner.buffer.block_count() as usize;
            let stats_blocks = self.inner.buffer.stats_target_blocks();
            let want_blocks = max_tvb_blocks.max(stats_blocks.unwrap_or(0));
            if want_blocks > cur_blocks {
                self.wait_tvb_idle()?;
                if self.inner.buffer.ensure_blocks_idle(want_blocks)? {
                    self.tvb_init_pending = true;
                    if stats_blocks.is_some() {
                        self.inner.buffer.reset_stats();
                    }
                    cls_dev_dbg!(
                        TVBStats,
                        &self.dev,
                        "[Submission {}] TVB grew from {} to {} blocks ({} bytes): dimensions need {}, overflows ask {}\n",
                        id,
                        cur_blocks,
                        want_blocks,
                        want_blocks * buffer::BLOCK_SIZE,
                        max_tvb_blocks,
                        stats_blocks.unwrap_or(0),
                    );
                }
            }
            // Room for this submission's entry, so that recording it cannot fail once published.
            self.tvb_users.reserve(1, GFP_KERNEL)?;
        }

        // Restore any evicted user mappings and retain the VM's job guard
        // before `track_queued_job()` raises `queued_jobs`, so slow swap-in
        // cannot delay hibernation quiesce.
        let vm_job = Arc::new(self.vm.retain_first_job()?, GFP_KERNEL)?;

        // Track every queued scheduler job from submit until QueueJob drop
        // (before allocating workqueue events) so hibernation quiesce and cold
        // restart never race a queued job, while deferring `gpu.start_op()` to
        // `QueueJob::run()` so jobs waiting on external `in_sync` fences or
        // parked behind `SleepGateFence` never kick GPU firmware or hold
        // `pending_submissions` across s2idle/deep sleep.
        let queued_job = gpu.track_queued_job()?;

        let mut events: [KVec<Option<workqueue::QueueEventInfo::ver>>; SQ_COUNT] = [
            KVec::with_capacity(1 + nr_render as usize, GFP_KERNEL)?,
            KVec::with_capacity(1 + nr_compute as usize, GFP_KERNEL)?,
        ];

        events[SQ_RENDER].push(
            self.q_frag.as_ref().and_then(|a| a.wq.event_info()),
            GFP_KERNEL,
        )?;
        events[SQ_COMPUTE].push(
            self.q_comp.as_ref().and_then(|a| a.wq.event_info()),
            GFP_KERNEL,
        )?;

        let vm_bind = Arc::new(gpu.bind_vm(&self.vm)?, GFP_KERNEL)?;
        let vm_slot = vm_bind.slot();

        let kind = SubmitKind::from_counts(nr_render, nr_compute)?;

        mod_dev_dbg!(self.dev, "[Submission {}] Creating job ({:?})\n", id, kind);

        let fence: UserFence<JobFence::ver> = self
            .fence_ctx
            .new_fence::<JobFence::ver>(
                kind.index() as u32,
                JobFence::ver {
                    id,
                    kind,
                    pending: Default::default(),
                    stats: Some(self.stats.clone()),
                    pmgr_guard: Default::default(),
                },
            )?
            .into();

        let mut carried_init = false;
        let pmgr_guard_slot = Some(KBox::new_uninit(GFP_KERNEL)?);

        let mut job = self.entities[kind.index()].new_job(
            1,
            QueueJob::ver {
                dev: self.dev.clone(),
                vm_bind: vm_bind.clone(),
                _vm_job: vm_job.clone(),
                sleep_admit: None,
                sj_vtx: self
                    .q_vtx
                    .as_mut()
                    .map(|a| a.new_job(Fence::from_fence(&fence), vm_job.clone(), vm_bind.clone())),
                sj_frag: self
                    .q_frag
                    .as_mut()
                    .map(|a| a.new_job(Fence::from_fence(&fence), vm_job.clone(), vm_bind.clone())),
                sj_comp: self
                    .q_comp
                    .as_mut()
                    .map(|a| a.new_job(Fence::from_fence(&fence), vm_job.clone(), vm_bind.clone())),
                fence,
                notifier: self.inner.notifier.clone(),
                pmgr_guard_slot,

                // Each render command generates 2 notifications: 1 for the
                // vertex part, 1 for the fragment part. Each compute command
                // generates 1 notification. Sum up to calculate the total
                // notification count for the job.
                notification_count: (2 * nr_render) + nr_compute,

                inline_result: 0,

                tvb: None,
                render_buffer: None,
                frag_gate: None,
                comp_gate: None,
                wait_frag_gate: None,
                wait_comp_gate: None,

                id,
                op_guard: None,
                _queued_job: queued_job,
            },
        )?;

        mod_dev_dbg!(
            self.dev,
            "[Submission {}] Adding {} in_syncs\n",
            id,
            in_sync_count
        );
        let mut dependencies_ready = true;
        for sync in syncs.drain(0..in_sync_count) {
            if let Some(fence) = sync.fence {
                dependencies_ready &= fence_status(&fence) != 0;
                job.add_dependency(fence)?;
            }
        }

        // Preserve per-workqueue `submit_seq` ordering (and strict FIFO order of
        // internal publication gates even across entity teardown) whenever this
        // submission touches `q_vtx`/`q_frag` or `q_comp`. Because publish gates
        // signal when `QueueJob::run()` publishes rather than when the GPU
        // finishes, this never stalls execution behind earlier GPU work.
        let mut added_frag_gate = false;
        if nr_render > 0 {
            if let Some(prev_frag) = self.last_frag_gate.as_ref() {
                if fence_status(prev_frag) == 0 {
                    dependencies_ready = false;
                    job.add_dependency(Fence::from_fence(prev_frag))?;
                    added_frag_gate = true;
                }
            }
        }
        let mut added_comp_gate = false;
        if nr_compute > 0 {
            if let Some(prev_comp) = self.last_comp_gate.as_ref() {
                if fence_status(prev_comp) == 0 {
                    dependencies_ready = false;
                    job.add_dependency(Fence::from_fence(prev_comp))?;
                    added_comp_gate = true;
                }
            }
        }

        cmdbuf.rewind();

        // Pre-reserve sub-queue job pending vectors so per-command add()/add_cb()
        // calls do not trigger KVec reallocs.  Each render adds up to 2 entries
        // to the vertex job and 3 to the fragment job; each compute adds up to 2.
        if nr_render > 0 {
            job.get_vtx()?.reserve(2 * nr_render as usize)?;
            job.get_frag()?.reserve(3 * nr_render as usize)?;
        }
        if nr_compute > 0 {
            job.get_comp()?.reserve(2 * nr_compute as usize)?;
        }

        let mut command_index = 0;
        let mut vertex_attachments: microseq::Attachments = Default::default();
        let mut fragment_attachments: microseq::Attachments = Default::default();
        let mut compute_attachments: microseq::Attachments = Default::default();

        // Parse the full command buffer submitting as we go
        while !cmdbuf.is_empty() {
            let header: uapi::drm_asahi_cmd_header = cmdbuf.read()?;
            let header_size = header.size as usize;

            // Pre-increment command index to match last_compute/last_render
            command_index += 1;

            // A render's wait for earlier renders is added once its flags are
            // known: without DRM_ASAHI_RENDER_FRAGMENT_BARRIERS it goes on the
            // vertex queue; with it, it goes on the fragment queue, so the
            // vertex half can run beside the earlier fragment work. Each
            // fragment half also waits for its own vertex half.
            let is_render =
                u32::from(header.cmd_type) == uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER;
            let mut render_wait = None;
            for (queue_idx, index) in [header.vdm_barrier, header.cdm_barrier].iter().enumerate() {
                if *index == uapi::DRM_ASAHI_BARRIER_NONE as u16 {
                    continue;
                }
                if !command_allows_barriers(u32::from(header.cmd_type)) {
                    cls_pr_debug!(
                        Errors,
                        "Barriers are not allowed on command type {}\n",
                        header.cmd_type
                    );
                    return Err(EINVAL);
                }
                if let Some(event) = events[queue_idx].get(*index as usize).ok_or_else(|| {
                    cls_pr_debug!(Errors, "Invalid barrier #{}: {}\n", queue_idx, index);
                    EINVAL
                })? {
                    if is_render && queue_idx == SQ_RENDER {
                        render_wait = Some((*event, *index == 0));
                        continue;
                    }
                    let queue_job = match u32::from(header.cmd_type) {
                        uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER => job.get_vtx()?,
                        uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE => job.get_comp()?,
                        _ => return Err(EINVAL),
                    };
                    Self::add_explicit_barrier(&self.dev, &gpu, queue_job, event, vm_slot, id)?;
                    if *index == 0 {
                        match queue_idx {
                            SQ_RENDER => {
                                if let Some(prev_frag) = self.last_frag_gate.as_ref() {
                                    if prev_frag.event_seq() == event.event_seq {
                                        job.wait_frag_gate = Some(prev_frag.clone());
                                        if !added_frag_gate && fence_status(prev_frag) == 0 {
                                            dependencies_ready = false;
                                            job.add_dependency(Fence::from_fence(prev_frag))?;
                                            added_frag_gate = true;
                                        }
                                    }
                                }
                            }
                            SQ_COMPUTE => {
                                if let Some(prev_comp) = self.last_comp_gate.as_ref() {
                                    if prev_comp.event_seq() == event.event_seq {
                                        job.wait_comp_gate = Some(prev_comp.clone());
                                        if !added_comp_gate && fence_status(prev_comp) == 0 {
                                            dependencies_ready = false;
                                            job.add_dependency(Fence::from_fence(prev_comp))?;
                                            added_comp_gate = true;
                                        }
                                    }
                                }
                            }
                            _ => {}
                        }
                    }
                } else {
                    assert!(*index == 0);
                }
            }

            match u32::from(header.cmd_type) {
                uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER => {
                    let render: uapi::drm_asahi_cmd_render = cmdbuf
                        .read_supported(header_size, RENDER_SUPPORTED_SIZE)
                        .inspect_err(|_| {
                            cls_pr_debug!(Errors, "Unsupported render command fields\n")
                        })?;

                    // The wait names earlier fragment work of this queue (index 0 is its
                    // last fragment event, later indices are renders of this
                    // submission). The fragment workqueue runs that work first, but queue
                    // order alone does not make it finish first, so with FRAGMENT_BARRIERS
                    // the wait moves to the fragment half instead of being dropped.
                    let fragment_only = render.flags
                        & uapi::drm_asahi_render_flags_DRM_ASAHI_RENDER_FRAGMENT_BARRIERS
                        != 0;
                    if let Some((event, from_prev)) = render_wait.take() {
                        let queue_job = if fragment_only {
                            job.get_frag()?
                        } else {
                            job.get_vtx()?
                        };
                        Self::add_explicit_barrier(
                            &self.dev, &gpu, queue_job, &event, vm_slot, id,
                        )?;
                        if from_prev {
                            if let Some(prev_frag) = self.last_frag_gate.as_ref() {
                                if prev_frag.event_seq() == event.event_seq {
                                    job.wait_frag_gate = Some(prev_frag.clone());
                                    if !added_frag_gate && fence_status(prev_frag) == 0 {
                                        dependencies_ready = false;
                                        job.add_dependency(Fence::from_fence(prev_frag))?;
                                        added_frag_gate = true;
                                    }
                                }
                            }
                        }
                    }

                    let init_slot = !carried_init && self.tvb_init_pending;
                    if self.inner.submit_render(
                        &gpu,
                        &mut job,
                        &render,
                        &vertex_attachments,
                        &fragment_attachments,
                        objects,
                        id,
                        command_index == last_render,
                        init_slot,
                        &mut self.tvb_init_pending,
                    )? {
                        carried_init = true;
                    }
                    events[SQ_RENDER].push(
                        Some(
                            job.sj_frag
                                .as_ref()
                                .expect("No frag queue?")
                                .job
                                .as_ref()
                                .expect("No frag job?")
                                .event_info(),
                        ),
                        GFP_KERNEL,
                    )?;
                }
                uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE => {
                    let compute: uapi::drm_asahi_cmd_compute = cmdbuf
                        .read_supported(header_size, COMPUTE_SUPPORTED_SIZE)
                        .inspect_err(|_| {
                            cls_pr_debug!(Errors, "Unsupported compute command fields\n")
                        })?;

                    self.inner.submit_compute(
                        &gpu,
                        &mut job,
                        &compute,
                        &compute_attachments,
                        objects,
                        id,
                        command_index == last_compute,
                    )?;
                    events[SQ_COMPUTE].push(
                        Some(
                            job.sj_comp
                                .as_ref()
                                .expect("No comp queue?")
                                .job
                                .as_ref()
                                .expect("No comp job?")
                                .event_info(),
                        ),
                        GFP_KERNEL,
                    )?;
                }
                uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_VERTEX_ATTACHMENTS => {
                    vertex_attachments = build_attachments(&mut cmdbuf, header_size)?;
                }
                uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS => {
                    fragment_attachments = build_attachments(&mut cmdbuf, header_size)?;
                }
                uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_COMPUTE_ATTACHMENTS => {
                    compute_attachments = build_attachments(&mut cmdbuf, header_size)?;
                }
                _ => {
                    cls_pr_debug!(Errors, "Unknown command type {}\n", header.cmd_type);
                    return Err(EINVAL);
                }
            }
        }

        let tvb = if nr_render > 0 {
            let seq = self.tvb_seq + 1;
            let tvb = Arc::new(
                TvbJob {
                    shared: self.tvb_shared.clone(),
                    seq,
                    init_seq: if carried_init { seq } else { self.tvb_init_seq },
                    published: AtomicBool::new(false),
                },
                GFP_KERNEL,
            )?;
            Some(tvb)
        } else {
            None
        };

        mod_dev_dbg!(
            self.dev,
            "Queue {}: Committing job {}\n",
            self.inner.id,
            job.id
        );
        job.commit()?;

        // Allocate internal publication gates only after `job.commit()` succeeds
        // so failed submissions never consume or drop-signal a gate seqno. On
        // allocation failure, roll back the tail commits cleanly.
        let new_frag_gate = if nr_render > 0 {
            match PublishFence::new(&self.fence_ctx, true) {
                Ok(gate) => {
                    let seq = job
                        .sj_frag
                        .as_ref()
                        .and_then(|sj| sj.job.as_ref())
                        .map_or(0, |j| j.event_info().event_seq);
                    gate.set_event_seq(seq);
                    Some(gate)
                }
                Err(err) => {
                    job.uncommit();
                    return Err(err);
                }
            }
        } else {
            None
        };
        let new_comp_gate = if nr_compute > 0 {
            match PublishFence::new(&self.fence_ctx, false) {
                Ok(gate) => {
                    let seq = job
                        .sj_comp
                        .as_ref()
                        .and_then(|sj| sj.job.as_ref())
                        .map_or(0, |j| j.event_info().event_seq);
                    gate.set_event_seq(seq);
                    Some(gate)
                }
                Err(err) => {
                    job.uncommit();
                    return Err(err);
                }
            }
        } else {
            None
        };
        job.frag_gate = new_frag_gate.clone();
        job.comp_gate = new_comp_gate.clone();
        job.tvb = tvb.clone();
        job.render_buffer = (nr_render > 0).then(|| (self.inner.buffer.clone(), nr_render));

        mod_dev_dbg!(self.dev, "Queue {}: Arming job {}\n", self.inner.id, job.id);
        let mut job = job.arm();
        let out_fence = job.fences().finished();
        let previous_status = aggregate_previous_status(
            self.last_out
                .iter()
                .map(|f| f.as_ref().map(|f| fence_status(f))),
        );
        if module_parameters::legacy_inline_submit.value() != 0
            && can_submit_inline(dependencies_ready, previous_status)
            && job.can_submit_inline()
        {
            if let Ok(admit) = gpu.try_admit_for_sleep() {
                // All fallible construction and scheduler arming has completed.
                // Regardless of this result the scheduler takes ownership below,
                // preserving timeout, credit, error, and teardown bookkeeping.
                job.sleep_admit = Some(admit);
                let result = <QueueJob::ver as sched::JobImpl>::run(&mut job).map(|_| ());
                job.inline_result = result.map_or_else(|error| error.to_errno(), |()| 1);
            }
        }
        self.last_out[kind.index()] = Some(out_fence.clone());
        if let Some(gate) = new_frag_gate {
            self.last_frag_gate = Some(gate);
        }
        if let Some(gate) = new_comp_gate {
            self.last_comp_gate = Some(gate);
        }
        mod_dev_dbg!(
            self.dev,
            "Queue {}: Pushing job {}\n",
            self.inner.id,
            job.id
        );
        job.push();
        self.pool_reclaimer.note_submit();

        if let Some(tvb) = tvb {
            self.tvb_seq = tvb.seq;
            if tvb.carries_init() {
                // The first render of the job carries the slot init.
                self.tvb_init_pending = false;
                self.tvb_init_seq = tvb.seq;
            }
            self.prune_tvb_users();
            let user = TvbUser {
                fence: out_fence.clone(),
                job: tvb,
                seen: TvbUse::Pending,
            };
            if self.tvb_users.push_within_capacity(user).is_err() {
                // The space was reserved above and pruning only removes entries.
                unreachable!("push_within_capacity() failed after reserve()");
            }
        }

        mod_dev_dbg!(
            self.dev,
            "Queue {}: Adding {} out_syncs\n",
            self.inner.id,
            syncs.len()
        );
        for mut sync in syncs {
            if let Some(chain) = sync.chain_fence.take() {
                sync.syncobj
                    .add_point(chain, &out_fence, sync.timeline_value);
            } else {
                sync.syncobj.replace_fence(Some(&out_fence));
            }
        }

        Ok(())
    }
}

#[kunit_tests(asahi_legacy_inline_queue)]
mod tests {
    use super::{
        aggregate_previous_status, attachment_count, build_attachments, can_submit_inline,
        command_allows_barriers, decrement_pending, fence_status, init_was_lost, prune_tvb_uses,
        run_committed_subqueues, scan_pass1_commands, PublishFence, SubmitKind, TvbJob, TvbShared,
        TvbUse, FENCE_CTX_COUNT, RENDER_SUPPORTED_SIZE,
    };
    use crate::util::Reader;
    use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
    use kernel::dma_fence::{
        Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence, SignallingGuard, UserFence,
    };
    use kernel::drm::sched;
    use kernel::prelude::*;
    use kernel::sync::Arc;
    use kernel::time::{delay::fsleep, Delta};
    use kernel::{c_str, faux, uapi};

    use TvbUse::{Done, FailedPublished as FailPub, FailedUnpublished as FailUnpub, Pending};

    struct DummyHwFence(SubmitKind);

    #[vtable]
    impl FenceOps for DummyHwFence {
        fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
            c_str!("aurora")
        }
        fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
            self.0.timeline_name()
        }
    }

    struct DummyJob {
        hw: Fence,
        runs: Arc<AtomicU32>,
    }

    impl sched::JobImpl for DummyJob {
        type TimeoutData = ();

        fn timeout_data(&self) {}

        fn run(job: &mut Self) -> Result<Option<Fence>> {
            job.runs.fetch_add(1, Ordering::SeqCst);
            Ok(Some(job.hw.clone()))
        }

        fn timed_out(_data: &mut (), _finished: bool) -> sched::Status {
            sched::Status::NoHang
        }

        fn cancel(_job: &mut Self) {}
    }

    fn fence_ctx_seqno(fence: &dyn RawDmaFence) -> (u64, u64) {
        // SAFETY: `fence` owns a live dma_fence reference whose context and
        // seqno are immutable after initialization.
        unsafe { ((*fence.raw()).context, (*fence.raw()).seqno) }
    }

    fn wait_until(mut cond: impl FnMut() -> bool) -> bool {
        for _ in 0..2000 {
            if cond() {
                return true;
            }
            fsleep(Delta::from_millis(1));
        }
        cond()
    }

    fn pruned(uses: &[TvbUse]) -> KVec<TvbUse> {
        let mut v = KVec::new();
        for u in uses {
            v.push(*u, GFP_KERNEL).expect("alloc");
        }
        prune_tvb_uses(&mut v, |u| *u);
        v
    }

    const ATTACHMENT: usize = core::mem::size_of::<uapi::drm_asahi_attachment>();
    const ATT_PTR_OFF: usize = core::mem::offset_of!(uapi::drm_asahi_attachment, pointer);
    const ATT_SIZE_OFF: usize = core::mem::offset_of!(uapi::drm_asahi_attachment, size);

    fn attachment_record(pointer: u64, size: u64) -> [u8; ATTACHMENT] {
        let mut raw = [0u8; ATTACHMENT];
        raw[ATT_PTR_OFF..ATT_PTR_OFF + 8].copy_from_slice(&pointer.to_le_bytes());
        raw[ATT_SIZE_OFF..ATT_SIZE_OFF + 8].copy_from_slice(&size.to_le_bytes());
        raw
    }

    #[test]
    fn attachment_payload_must_hold_whole_records() {
        assert_eq!(attachment_count(0).ok(), Some(0));
        assert_eq!(attachment_count(2 * ATTACHMENT).ok(), Some(2));
        assert!(attachment_count(8).is_err());
        assert!(attachment_count(ATTACHMENT + 8).is_err());
        assert!(attachment_count(17 * ATTACHMENT).is_err());
    }

    #[test]
    fn attachment_parse_consumes_the_declared_size() {
        let raw = [0u8; 3 * ATTACHMENT];

        // A remainder after the last record is refused, not left for the next header.
        let mut reader = Reader::new(&raw);
        assert!(build_attachments(&mut reader, ATTACHMENT + 8).is_err());
        let mut reader = Reader::new(&raw);
        assert!(build_attachments(&mut reader, 8).is_err());

        // Whole records are consumed exactly, so the next header starts after them.
        let mut reader = Reader::new(&raw);
        let list = build_attachments(&mut reader, 2 * ATTACHMENT).expect("two records");
        assert_eq!(list.count, 2);
        reader.skip(ATTACHMENT);
        assert!(reader.is_empty());
    }

    #[test]
    fn attachment_size_rounds_up_without_overflow() {
        let max_valid = u64::from(u32::MAX) << 7;
        for (size, expected_lines) in [
            (0u64, 0u32),
            (1, 1),
            (127, 1),
            (128, 1),
            (129, 2),
            (max_valid, u32::MAX),
        ] {
            let raw = attachment_record(0x1234_5678_9abc_de00, size);
            let mut reader = Reader::new(&raw);
            let list = build_attachments(&mut reader, ATTACHMENT).expect("valid attachment size");
            assert_eq!(list.count, 1);
            assert_eq!(list.list[0].address.0, 0x1234_5678_9abc_de00);
            assert_eq!(list.list[0].size, expected_lines);
            assert!(reader.is_empty());
        }

        for size in [max_valid + 1, u64::MAX - 127, u64::MAX - 126, u64::MAX] {
            let raw = attachment_record(0x1000, size);
            let mut reader = Reader::new(&raw);
            assert_eq!(
                build_attachments(&mut reader, ATTACHMENT).err(),
                Some(EINVAL)
            );
        }
    }

    #[test]
    fn tvb_use_from_fence_status() {
        assert_eq!(TvbUse::from_status(0, false), Pending);
        assert_eq!(TvbUse::from_status(0, true), Pending);
        assert_eq!(TvbUse::from_status(1, true), Done);
        assert_eq!(TvbUse::from_status(-125, false), FailUnpub);
        assert_eq!(TvbUse::from_status(-22, true), FailPub);
    }

    #[test]
    fn tvb_clean_completion_proves_older_renders() {
        assert_eq!(&pruned(&[FailPub, Pending, Done, Pending])[..], &[Pending]);
        assert!(pruned(&[Pending, Done]).is_empty());
    }

    #[test]
    fn tvb_unpublished_failure_drops_only_itself() {
        assert_eq!(
            &pruned(&[Pending, FailUnpub, Pending])[..],
            &[Pending, Pending]
        );
        assert!(pruned(&[FailUnpub]).is_empty());
    }

    #[test]
    fn tvb_published_failure_stays_until_proven() {
        // Never dropped on its own, and the newest one stands in for the older ones.
        assert_eq!(&pruned(&[FailPub])[..], &[FailPub]);
        assert_eq!(
            &pruned(&[FailPub, Pending, FailPub, FailUnpub])[..],
            &[Pending, FailPub]
        );
        // A later clean completion proves it done.
        assert!(pruned(&[FailPub, Done]).is_empty());
    }

    #[test]
    fn tvb_lost_init_matches_only_its_carrier() {
        assert!(!init_was_lost(0, 0));
        assert!(!init_was_lost(5, 0));
        assert!(init_was_lost(5, 5));
        assert!(!init_was_lost(5, 7));
    }

    #[test]
    fn tvb_note_run_failed_is_monotonic_on_deferred_drop() -> Result {
        let shared = Arc::new(
            TvbShared {
                lost_init: AtomicU64::new(0),
            },
            GFP_KERNEL,
        )?;
        let r1 = TvbJob {
            shared: shared.clone(),
            seq: 1,
            init_seq: 1,
            published: AtomicBool::new(false),
        };
        let r2 = TvbJob {
            shared: shared.clone(),
            seq: 2,
            init_seq: 2,
            published: AtomicBool::new(false),
        };
        let r3 = TvbJob {
            shared,
            seq: 3,
            init_seq: 2,
            published: AtomicBool::new(false),
        };

        r1.note_run_failed();
        assert!(r1.init_lost());
        r2.note_run_failed();
        assert!(r3.init_lost());

        // Deferred QueueJob::drop() of older failed R1 must not roll lost_init back from 2 to 1.
        r1.note_run_failed();
        assert!(r3.init_lost());
        Ok(())
    }

    #[test]
    fn depth_192_only_publishes_the_idle_head_inline() {
        const DEPTH: usize = 192;
        let mut previous_status = None;
        let mut inline = 0;

        for _ in 0..DEPTH {
            if can_submit_inline(true, previous_status) {
                inline += 1;
            }
            // Every later ioctl sees the preceding logical queue fence. A
            // burst cannot publish around that unsignalled scheduler owner.
            previous_status = Some(0);
        }

        assert_eq!(inline, 1);
    }

    #[test]
    fn serial_round_trips_stay_eligible() {
        const SUBMITS: usize = 192;

        for index in 0..SUBMITS {
            let previous_status = (index != 0).then_some(1);
            assert!(can_submit_inline(true, previous_status));
        }
    }

    #[test]
    fn unsignalled_dependency_or_predecessor_falls_back() {
        assert!(!can_submit_inline(false, None));
        assert!(!can_submit_inline(true, Some(0)));
        assert!(can_submit_inline(true, Some(-5)));
    }

    #[test]
    fn submit_kind_classifies_render_compute_and_mixed() {
        assert_eq!(SubmitKind::from_counts(1, 0).ok(), Some(SubmitKind::Render));
        assert_eq!(SubmitKind::from_counts(3, 0).ok(), Some(SubmitKind::Render));
        assert_eq!(
            SubmitKind::from_counts(0, 1).ok(),
            Some(SubmitKind::Compute)
        );
        assert_eq!(
            SubmitKind::from_counts(0, 4).ok(),
            Some(SubmitKind::Compute)
        );
        assert_eq!(SubmitKind::from_counts(1, 1).ok(), Some(SubmitKind::Mixed));
        assert!(SubmitKind::from_counts(0, 0).is_err());

        assert_ne!(SubmitKind::Render.index(), SubmitKind::Compute.index());
        assert_ne!(SubmitKind::Render.index(), SubmitKind::Mixed.index());
        assert_ne!(SubmitKind::Compute.index(), SubmitKind::Mixed.index());
    }

    #[test]
    fn aggregate_previous_status_requires_every_timeline_idle() {
        assert_eq!(aggregate_previous_status([None, None, None]), None);
        assert!(can_submit_inline(
            true,
            aggregate_previous_status([Some(1), Some(-5), None])
        ));
        assert!(!can_submit_inline(
            true,
            aggregate_previous_status([Some(0), Some(1), None])
        ));
        assert!(!can_submit_inline(
            true,
            aggregate_previous_status([Some(1), Some(0), Some(1)])
        ));
        assert!(!can_submit_inline(
            true,
            aggregate_previous_status([None, Some(1), Some(0)])
        ));
    }

    #[test]
    fn publish_fence_tracks_exact_producer_across_later_publish() -> Result {
        let contexts = FenceContexts::new(
            FENCE_CTX_COUNT,
            c_str!("asahi_pub_kunit"),
            kernel::static_lock_class!(),
        )?;

        // Producer R1 commits event_seq = 1, then aborts before publishing.
        let r1 = PublishFence::new(&contexts, true)?;
        r1.set_event_seq(1);
        assert_eq!(r1.event_seq(), 1);
        assert!(!r1.is_published());
        r1.signal();
        assert_ne!(fence_status(&r1), 0);
        assert!(!r1.is_published());

        // Later independent producer R3 commits and publishes event_seq = 2.
        let r3 = PublishFence::new(&contexts, true)?;
        r3.set_event_seq(2);
        r3.mark_published();
        r3.signal();
        assert!(r3.is_published());

        // A consumer holding R1's gate still observes R1's abort even after R3 published.
        assert!(!r1.is_published());
        assert_eq!(fence_ctx_seqno(&r1).0, fence_ctx_seqno(&r3).0);
        assert!(fence_ctx_seqno(&r3).1 > fence_ctx_seqno(&r1).1);

        // Compute gates use a disjoint context from fragment gates.
        let c1 = PublishFence::new(&contexts, false)?;
        c1.set_event_seq(1);
        c1.mark_published();
        c1.signal();
        assert_ne!(fence_ctx_seqno(&r1).0, fence_ctx_seqno(&c1).0);
        Ok(())
    }

    #[test]
    fn separate_timelines_preserve_contexts_and_independent_progress() -> Result {
        let reg = faux::Registration::new(c_str!("asahi-queue-ctx-kunit"), None)?;
        let dev: &kernel::device::Device<kernel::device::Bound> = reg.as_ref().as_ref();
        let contexts = FenceContexts::new(
            FENCE_CTX_COUNT,
            c_str!("asahi_ctx_kunit"),
            kernel::static_lock_class!(),
        )?;
        let submit_wq = Arc::new(
            kernel::workqueue::OwnedQueue::new_ordered_reclaim(c_str!("asahi_kunit_sched"))?,
            GFP_KERNEL,
        )?;
        let sched_r = sched::Scheduler::new_with_queues(
            dev,
            1,
            16,
            0,
            5000,
            SubmitKind::Render.sched_name(),
            Some(submit_wq.clone()),
            None,
        )?;
        let sched_c = sched::Scheduler::new_with_queues(
            dev,
            1,
            16,
            0,
            5000,
            SubmitKind::Compute.sched_name(),
            Some(submit_wq.clone()),
            None,
        )?;
        let sched_m = sched::Scheduler::new_with_queues(
            dev,
            1,
            16,
            0,
            5000,
            SubmitKind::Mixed.sched_name(),
            Some(submit_wq),
            None,
        )?;
        let mut ent_r = sched::Entity::new(&sched_r, sched::Priority::Kernel)?;
        let mut ent_c = sched::Entity::new(&sched_c, sched::Priority::Kernel)?;
        let mut ent_m = sched::Entity::new(&sched_m, sched::Priority::Kernel)?;

        // External blocker holds Render #1 in drm_sched before run().
        let ext_ctx = FenceContexts::new(
            1,
            c_str!("asahi_ext_kunit"),
            kernel::static_lock_class!(),
        )?;
        let ext_blocker: UserFence<DummyHwFence> =
            ext_ctx.new_fence(0, DummyHwFence(SubmitKind::Render))?.into();

        // 1. Submit blocked Render #1.
        let r1_hw: UserFence<DummyHwFence> = contexts
            .new_fence(
                SubmitKind::Render.index() as u32,
                DummyHwFence(SubmitKind::Render),
            )?
            .into();
        let r1_runs = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let mut r1_job = ent_r.new_job(
            1,
            DummyJob {
                hw: Fence::from_fence(&r1_hw),
                runs: r1_runs.clone(),
            },
        )?;
        r1_job.add_dependency(Fence::from_fence(&ext_blocker))?;
        let mut r1_job = r1_job.arm();
        let r1_out = r1_job.fences().finished();
        r1_job.push();

        // 2. Submit independent Compute #1 (no barrier, no in_sync): must run and
        //    complete immediately while Render #1 is still blocked.
        let c1_hw: UserFence<DummyHwFence> = contexts
            .new_fence(
                SubmitKind::Compute.index() as u32,
                DummyHwFence(SubmitKind::Compute),
            )?
            .into();
        let c1_runs = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let mut c1_job = ent_c
            .new_job(
                1,
                DummyJob {
                    hw: Fence::from_fence(&c1_hw),
                    runs: c1_runs.clone(),
                },
            )?
            .arm();
        let c1_out = c1_job.fences().finished();
        c1_job.push();

        assert!(wait_until(|| c1_runs.load(Ordering::SeqCst) == 1));
        assert_eq!(r1_runs.load(Ordering::SeqCst), 0);
        c1_hw.signal();
        assert!(wait_until(|| fence_status(&c1_out) == 1));
        assert_eq!(fence_status(&r1_out), 0);

        // 3. Submit Compute #2 depending on Render #1's finished fence: cross-timeline
        //    in_sync must NOT be dropped or pipelined ahead of Render #1 completion.
        let c2_hw: UserFence<DummyHwFence> = contexts
            .new_fence(
                SubmitKind::Compute.index() as u32,
                DummyHwFence(SubmitKind::Compute),
            )?
            .into();
        let c2_runs = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let mut c2_job = ent_c.new_job(
            1,
            DummyJob {
                hw: Fence::from_fence(&c2_hw),
                runs: c2_runs.clone(),
            },
        )?;
        c2_job.add_dependency(r1_out.clone())?;
        let mut c2_job = c2_job.arm();
        let c2_out = c2_job.fences().finished();
        c2_job.push();

        // Unblock external fence: Render #1 starts running, but Compute #2 must
        // still wait until Render #1 finishes (not merely until it is scheduled).
        ext_blocker.signal();
        assert!(wait_until(|| r1_runs.load(Ordering::SeqCst) == 1));
        fsleep(Delta::from_millis(5));
        assert_eq!(c2_runs.load(Ordering::SeqCst), 0);

        // Finish Render #1: Compute #2 now runs and completes in strict seqno order
        // after Compute #1 on the compute timeline.
        r1_hw.signal();
        assert!(wait_until(|| fence_status(&r1_out) == 1));
        assert!(wait_until(|| c2_runs.load(Ordering::SeqCst) == 1));
        c2_hw.signal();
        assert!(wait_until(|| fence_status(&c2_out) == 1));

        // 4. Submit Mixed #1 and verify all three timelines have distinct hardware
        //    and scheduler-finished dma_fence contexts.
        let m1_hw: UserFence<DummyHwFence> = contexts
            .new_fence(
                SubmitKind::Mixed.index() as u32,
                DummyHwFence(SubmitKind::Mixed),
            )?
            .into();
        let m1_runs = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;
        let mut m1_job = ent_m
            .new_job(
                1,
                DummyJob {
                    hw: Fence::from_fence(&m1_hw),
                    runs: m1_runs.clone(),
                },
            )?
            .arm();
        let m1_out = m1_job.fences().finished();
        m1_job.push();
        assert!(wait_until(|| m1_runs.load(Ordering::SeqCst) == 1));
        m1_hw.signal();
        assert!(wait_until(|| fence_status(&m1_out) == 1));

        let (r_hw_ctx, _) = fence_ctx_seqno(&r1_hw);
        let (c1_hw_ctx, c1_hw_seq) = fence_ctx_seqno(&c1_hw);
        let (c2_hw_ctx, c2_hw_seq) = fence_ctx_seqno(&c2_hw);
        let (m_hw_ctx, _) = fence_ctx_seqno(&m1_hw);
        assert_ne!(r_hw_ctx, c1_hw_ctx);
        assert_ne!(r_hw_ctx, m_hw_ctx);
        assert_ne!(c1_hw_ctx, m_hw_ctx);
        assert_eq!(c1_hw_ctx, c2_hw_ctx);
        assert!(c2_hw_seq > c1_hw_seq);

        let (r_out_ctx, _) = fence_ctx_seqno(&r1_out);
        let (c1_out_ctx, c1_out_seq) = fence_ctx_seqno(&c1_out);
        let (c2_out_ctx, c2_out_seq) = fence_ctx_seqno(&c2_out);
        let (m_out_ctx, _) = fence_ctx_seqno(&m1_out);
        assert_ne!(r_out_ctx, c1_out_ctx);
        assert_ne!(r_out_ctx, m_out_ctx);
        assert_ne!(c1_out_ctx, m_out_ctx);
        assert_eq!(c1_out_ctx, c2_out_ctx);
        assert!(c2_out_seq > c1_out_seq);

        drop(ent_m);
        drop(ent_c);
        drop(ent_r);
        drop(sched_m);
        drop(sched_c);
        drop(sched_r);
        drop(reg);
        Ok(())
    }

    #[test]
    fn preallocated_guard_slot_populates_under_signalling_guard_without_alloc() -> Result {
        struct DropTracker(Arc<AtomicU32>);

        impl Drop for DropTracker {
            fn drop(&mut self) {
                self.0.fetch_add(1, Ordering::AcqRel);
            }
        }

        let drops = Arc::new(AtomicU32::new(0), GFP_KERNEL)?;

        // Dropping an unused pre-allocated slot (pre-publication abort) frees
        // the backing allocation without running the inner Drop impl.
        let unused_slot = KBox::<DropTracker>::new_uninit(GFP_KERNEL)?;
        drop(unused_slot);
        assert_eq!(drops.load(Ordering::Acquire), 0);

        // Pre-allocate before entering dma_fence::SignallingGuard, then populate
        // via KBox::write() inside the signalling critical section without any
        // GFP_KERNEL allocation, and hand off via into_raw/from_raw like JobFence.
        let slot = KBox::<DropTracker>::new_uninit(GFP_KERNEL)?;
        let ptr = {
            let _signalling = kernel::dma_fence::SignallingGuard::new();
            let initialized = KBox::write(slot, DropTracker(drops.clone()));
            KBox::into_raw(initialized)
        };
        assert_eq!(drops.load(Ordering::Acquire), 0);
        // SAFETY: `ptr` came from `KBox::into_raw(initialized)` above.
        drop(unsafe { KBox::from_raw(ptr) });
        assert_eq!(drops.load(Ordering::Acquire), 1);
        Ok(())
    }

    #[test]
    fn post_commit_frag_error_still_runs_vtx_comp_and_marks_gates() -> Result {
        let contexts = FenceContexts::new(
            FENCE_CTX_COUNT,
            c_str!("asahi_commit_frag_kunit"),
            kernel::static_lock_class!(),
        )?;
        let frag_gate = PublishFence::new(&contexts, true)?;
        let comp_gate = PublishFence::new(&contexts, false)?;
        let order = core::cell::RefCell::new(KVec::<u8>::new());

        let err = run_committed_subqueues(
            Some(1u8),
            |x| {
                let _ = order.borrow_mut().push(x, GFP_KERNEL);
                Err(ENODEV)
            },
            Some(2u8),
            |x| {
                let _ = order.borrow_mut().push(x, GFP_KERNEL);
                Err(EIO)
            },
            || {
                let _ = order.borrow_mut().push(3, GFP_KERNEL);
                frag_gate.mark_published();
            },
            Some(4u8),
            |x| {
                let _ = order.borrow_mut().push(x, GFP_KERNEL);
                Ok(())
            },
            || {
                let _ = order.borrow_mut().push(5, GFP_KERNEL);
                comp_gate.mark_published();
            },
        );

        // First doorbell error is preserved, yet every subqueue ran and both
        // publication gates were marked published in strict order.
        assert_eq!(err, Some(ENODEV));
        assert_eq!(&order.borrow()[..], &[1, 2, 3, 4, 5]);
        assert!(frag_gate.is_published());
        assert!(comp_gate.is_published());
        frag_gate.signal();
        comp_gate.signal();
        Ok(())
    }

    #[test]
    fn post_commit_vtx_error_still_marks_frag_and_runs_comp() -> Result {
        let contexts = FenceContexts::new(
            FENCE_CTX_COUNT,
            c_str!("asahi_commit_vtx_kunit"),
            kernel::static_lock_class!(),
        )?;
        let frag_gate = PublishFence::new(&contexts, true)?;
        let comp_gate = PublishFence::new(&contexts, false)?;
        let ran_comp = core::cell::Cell::new(false);

        let err = run_committed_subqueues(
            Some(()),
            |()| Ok(()),
            Some(()),
            |()| Err(EIO),
            || frag_gate.mark_published(),
            Some(()),
            |()| {
                ran_comp.set(true);
                Ok(())
            },
            || comp_gate.mark_published(),
        );

        assert_eq!(err, Some(EIO));
        assert!(frag_gate.is_published());
        assert!(ran_comp.get());
        assert!(comp_gate.is_published());
        frag_gate.signal();
        comp_gate.signal();
        Ok(())
    }

    #[test]
    fn post_commit_all_ok_returns_none() {
        let steps = core::cell::Cell::new(0u32);
        let err = run_committed_subqueues(
            Some(()),
            |()| {
                steps.set(steps.get() + 1);
                Ok(())
            },
            Some(()),
            |()| {
                steps.set(steps.get() + 10);
                Ok(())
            },
            || steps.set(steps.get() + 100),
            None::<()>,
            |()| -> Result {
                steps.set(steps.get() + 1000);
                Ok(())
            },
            || steps.set(steps.get() + 10_000),
        );
        assert_eq!(err, None);
        assert_eq!(steps.get(), 10_111);
    }

    #[test]
    fn decrement_pending_guards_zero_underflow() {
        let pending = AtomicU64::new(2);
        assert_eq!(decrement_pending(&pending), Some(1));
        assert_eq!(decrement_pending(&pending), Some(0));
        assert_eq!(decrement_pending(&pending), None);
        assert_eq!(pending.load(Ordering::Acquire), 0);
    }

    #[test]
    fn pass1_rejects_unknown_cmd_truncated_attachments_and_barriers() -> Result {
        fn push_bytes<T: Copy>(buf: &mut KVec<u8>, val: &T) -> Result {
            let ptr = core::ptr::from_ref(val).cast::<u8>();
            // SAFETY: `val` is a valid plain-old-data UAPI struct of `size_of::<T>()` bytes.
            let slice = unsafe { core::slice::from_raw_parts(ptr, core::mem::size_of::<T>()) };
            for &b in slice {
                buf.push(b, GFP_KERNEL)?;
            }
            Ok(())
        }

        let none = uapi::DRM_ASAHI_BARRIER_NONE as u16;

        // Unknown command type must be rejected in Pass 1 before any TVB side effects.
        let mut raw = KVec::new();
        let bad_cmd = uapi::drm_asahi_cmd_header {
            cmd_type: 99,
            size: 4,
            vdm_barrier: none,
            cdm_barrier: none,
        };
        push_bytes(&mut raw, &bad_cmd)?;
        for _ in 0..4 {
            raw.push(0, GFP_KERNEL)?;
        }
        let mut reader = Reader::new(&raw);
        assert_eq!(scan_pass1_commands(&mut reader, |_| Ok(1)), Err(EINVAL));

        // Truncated SET_FRAGMENT_ATTACHMENTS payload must fail in Pass 1 instead of
        // being skipped past EOF.
        let mut raw = KVec::new();
        let att_hdr = uapi::drm_asahi_cmd_header {
            cmd_type: uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS as u16,
            size: core::mem::size_of::<uapi::drm_asahi_attachment>() as u16,
            vdm_barrier: none,
            cdm_barrier: none,
        };
        push_bytes(&mut raw, &att_hdr)?;
        raw.push(0, GFP_KERNEL)?;
        let mut reader = Reader::new(&raw);
        assert_eq!(scan_pass1_commands(&mut reader, |_| Ok(1)), Err(EINVAL));

        // SET_*_ATTACHMENTS with a non-NONE barrier (including index 0) must be rejected.
        let mut raw = KVec::new();
        let att_bar_hdr = uapi::drm_asahi_cmd_header {
            cmd_type: uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_VERTEX_ATTACHMENTS as u16,
            size: 0,
            vdm_barrier: 0,
            cdm_barrier: none,
        };
        push_bytes(&mut raw, &att_bar_hdr)?;
        let mut reader = Reader::new(&raw);
        assert_eq!(scan_pass1_commands(&mut reader, |_| Ok(1)), Err(EINVAL));
        assert!(!command_allows_barriers(
            uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_VERTEX_ATTACHMENTS
        ));
        assert!(!command_allows_barriers(
            uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_FRAGMENT_ATTACHMENTS
        ));
        assert!(!command_allows_barriers(
            uapi::drm_asahi_cmd_type_DRM_ASAHI_SET_COMPUTE_ATTACHMENTS
        ));
        assert!(command_allows_barriers(
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER
        ));
        assert!(command_allows_barriers(
            uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_COMPUTE
        ));

        // Valid attachment record followed by a valid render command passes Pass 1.
        let mut raw = KVec::new();
        push_bytes(&mut raw, &att_hdr)?;
        let att = uapi::drm_asahi_attachment {
            pointer: 0x10000,
            size: 256,
            flags: 0,
            pad: 0,
        };
        push_bytes(&mut raw, &att)?;
        let render_hdr = uapi::drm_asahi_cmd_header {
            cmd_type: uapi::drm_asahi_cmd_type_DRM_ASAHI_CMD_RENDER as u16,
            size: RENDER_SUPPORTED_SIZE as u16,
            vdm_barrier: 0,
            cdm_barrier: none,
        };
        push_bytes(&mut raw, &render_hdr)?;
        for _ in 0..RENDER_SUPPORTED_SIZE {
            raw.push(0, GFP_KERNEL)?;
        }
        let mut reader = Reader::new(&raw);
        let summary = scan_pass1_commands(&mut reader, |_| Ok(4))?;
        assert_eq!(summary.nr_commands, 2);
        assert_eq!(summary.nr_render, 1);
        assert_eq!(summary.last_render, 2);
        assert_eq!(summary.nr_compute, 0);
        assert_eq!(summary.max_tvb_blocks, 4);

        Ok(())
    }

    #[test]
    fn published_guard_drops_outside_signalling_and_subqueue_locks() {
        struct DropRecorder<'a> {
            log: &'a core::cell::RefCell<[u8; 3]>,
            pos: &'a core::cell::Cell<usize>,
            tag: u8,
        }
        impl Drop for DropRecorder<'_> {
            fn drop(&mut self) {
                let idx = self.pos.get();
                self.log.borrow_mut()[idx] = self.tag;
                self.pos.set(idx + 1);
            }
        }

        let log = core::cell::RefCell::new([0u8; 3]);
        let pos = core::cell::Cell::new(0usize);
        let res: Result = (|| {
            let _published_guard = DropRecorder {
                log: &log,
                pos: &pos,
                tag: 3,
            };
            let _signalling_scope = DropRecorder {
                log: &log,
                pos: &pos,
                tag: 2,
            };
            let _signalling = SignallingGuard::new();
            let _wq_sub = DropRecorder {
                log: &log,
                pos: &pos,
                tag: 1,
            };
            Err(ENODEV)
        })();

        assert_eq!(res, Err(ENODEV));
        // WorkQueue lock (1) and SignallingGuard (2) drop strictly before PublishedPmgrGuard (3).
        assert_eq!(*log.borrow(), [1, 2, 3]);
    }
}

#[versions(AGX)]
impl Drop for Queue::ver {
    fn drop(&mut self) {
        mod_dev_dbg!(self.dev, "[Queue {}] Dropping queue\n", self.inner.id);
        // A client that exits or is killed drops its queues with jobs still queued or running
        // on the GPU, and its VMs right after (see `file::File`). Those VMs do not track jobs:
        // dropping one unmaps the user range at once, and the firmware then faults on the
        // next access of the running job and times out. Let the submitted work finish first.
        self.wait_submitted();
        self.pool_reclaimer.close();
    }
}

/// How long a closing queue waits for its submitted work to finish.
const QUEUE_CLOSE_WAIT_MS: u32 = 5000;

pub(crate) mod idle_pool {
    //! Idle and memory-pressure reclamation for per-queue scratch and preemption pools.
    //!
    //! Legacy G13/G14 render and compute queues cache retired GPU-mapped scratch buffers
    //! (`SceneScratchPool`, `aux_fb_pool`, `preempt_pool`) to avoid per-submission allocation and
    //! zeroing overhead. Without idle trimming, a client that drew once and sits idle retains those
    //! buffers and their backing VM heap blocks until its queues close.
    //!
    //! Each queue attaches a [`QueuePoolReclaimer`] that arms a one-shot delayed work lazily on
    //! submission and drains all cached pools plus unused `HeapAllocator` backing blocks once the
    //! queue has been idle for [`preempt_pool::IDLE_TRIM_NS`] (30 s). Once drained, the work stops
    //! with zero periodic wakeups until the queue submits again. Under memory pressure or
    //! `drop_caches`, a single module-wide shrinker expedites eligible queues' existing work items
    //! to run immediately with the [`preempt_pool::PRESSURE_IDLE_NS`] (5 s) grace period so all
    //! pool draining and VM backing unmaps happen asynchronously outside direct reclaim.

    use super::compute;
    use super::preempt_pool::{
        self,
        IdleTrimDecision,
        IDLE_TRIM_MS,
        IDLE_TRIM_NS,
        PRESSURE_IDLE_NS, //
    };
    use crate::alloc::{
        self,
        Allocator, //
    };
    use crate::buffer;
    use core::sync::atomic::{
        AtomicBool,
        AtomicU64,
        AtomicUsize,
        Ordering, //
    };
    use kernel::bindings;
    use kernel::page::PAGE_SIZE;
    use kernel::prelude::*;
    use kernel::sync::{
        Arc,
        Mutex, //
    };
    use kernel::time::{
        msecs_to_jiffies,
        ClockId,
        Jiffies,
        Monotonic, //
    };
    use kernel::workqueue::{
        self,
        DelayedWork,
        RawWorkItem,
        Work,
        WorkItem, //
    };
    use kernel::{
        c_str,
        impl_has_delayed_work,
        new_delayed_work, //
    };

    /// Linux `SHRINK_STOP` (`~0UL`): end this shrinker pass without synchronous progress.
    const SHRINK_STOP: kernel::ffi::c_ulong = kernel::ffi::c_ulong::MAX;

    /// Required GFP flags before tearing down shmem-backed GEM buffers via the shrinker.
    const GFP_FS_IO_MASK: bindings::gfp_t =
        ((1 as bindings::gfp_t) << bindings::___GFP_FS_BIT)
            | ((1 as bindings::gfp_t) << bindings::___GFP_IO_BIT);

    fn reclaim_allows_fs_io(gfp_mask: bindings::gfp_t) -> bool {
        (gfp_mask & GFP_FS_IO_MASK) == GFP_FS_IO_MASK
    }

    fn now_ns() -> u64 {
        <Monotonic as ClockId>::ktime_get() as u64
    }

    /// Lock-free activity tracker shared between a queue's pools and its [`QueuePoolReclaimer`].
    ///
    /// Pools hold only a reference to this counter (never back to [`QueuePoolReclaimer`]),
    /// avoiding `Arc` reference cycles. `in_flight` uses `SeqCst` so the Dekker handoff with
    /// `QueuePoolReclaimer::armed` cannot miss a concurrent submission or buffer return.
    pub(crate) struct PoolActivity {
        last_active_ns: AtomicU64,
        in_flight: AtomicUsize,
    }

    impl PoolActivity {
        pub(crate) fn new() -> Result<Arc<Self>> {
            Ok(Arc::new(
                Self {
                    last_active_ns: AtomicU64::new(now_ns()),
                    in_flight: AtomicUsize::new(0),
                },
                GFP_KERNEL,
            )?)
        }

        pub(crate) fn note_acquire(&self) {
            self.in_flight.fetch_add(1, Ordering::SeqCst);
            self.last_active_ns.store(now_ns(), Ordering::Release);
        }

        pub(crate) fn note_release(&self) {
            self.last_active_ns.store(now_ns(), Ordering::Release);
            let prev = self.in_flight.fetch_sub(1, Ordering::SeqCst);
            debug_assert!(prev > 0);
        }

        pub(crate) fn note_submit(&self) {
            self.last_active_ns.store(now_ns(), Ordering::Release);
        }

        pub(crate) fn in_flight(&self) -> usize {
            self.in_flight.load(Ordering::SeqCst)
        }

        pub(crate) fn last_active_ns(&self) -> u64 {
            self.last_active_ns.load(Ordering::Acquire)
        }
    }

    /// Operations on the pools and allocator owned by one queue.
    pub(crate) trait IdlePoolTarget: Send + Sync {
        /// Exact check for cached buffers (workqueue context, acquires pool locks).
        fn has_cached(&self) -> bool;
        /// Non-blocking check for cached buffers (shrinker callbacks, strictly `try_lock`).
        fn try_has_cached(&self) -> bool;
        /// Non-blocking estimate of cached bytes (safe for shrinker `count_objects`).
        fn cached_bytes(&self) -> usize;
        /// Drains cached pools and trims unused allocator backing blocks (workqueue context).
        fn trim_idle(&self) -> usize;
        /// Closes all pools permanently and trims unused backing blocks on queue teardown.
        fn close_pools(&self);
    }

    struct LegacyQueuePools {
        scene_pool: Arc<buffer::SceneScratchPool>,
        aux_fb_pool: Arc<compute::PreemptPool>,
        preempt_pool: Arc<compute::PreemptPool>,
        ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
    }

    impl IdlePoolTarget for LegacyQueuePools {
        fn has_cached(&self) -> bool {
            self.scene_pool.has_cached()
                || self.aux_fb_pool.has_cached()
                || self.preempt_pool.has_cached()
        }

        fn try_has_cached(&self) -> bool {
            self.scene_pool.try_has_cached()
                || self.aux_fb_pool.try_has_cached()
                || self.preempt_pool.try_has_cached()
        }

        fn cached_bytes(&self) -> usize {
            self.scene_pool
                .cached_bytes()
                .saturating_add(self.aux_fb_pool.cached_bytes())
                .saturating_add(self.preempt_pool.cached_bytes())
        }

        fn trim_idle(&self) -> usize {
            let drained = self
                .scene_pool
                .drain()
                .saturating_add(self.aux_fb_pool.drain())
                .saturating_add(self.preempt_pool.drain());
            let trimmed = self.ualloc.lock().trim_unused_blocks();
            trimmed.max(drained)
        }

        fn close_pools(&self) {
            self.preempt_pool.close();
            self.aux_fb_pool.close();
            self.scene_pool.close();
            self.ualloc.lock().trim_unused_blocks();
        }
    }

    kernel::sync::global_lock! {
        // SAFETY: Module initialization initializes this lock before registering platform adapters.
        unsafe(uninit) static IDLE_POOLS: Mutex<KVec<Arc<QueuePoolReclaimer>>> = KVec::new();
    }

    static IDLE_POOLS_READY: AtomicBool = AtomicBool::new(false);

    /// Initializes the global registry of queue pool reclaimers.
    ///
    /// # Safety
    ///
    /// Called exactly once per module instance, before any platform driver or queue is created.
    pub(crate) unsafe fn init() {
        // SAFETY: Single-call module initialization ordering established by `DriverModule::init`.
        unsafe { IDLE_POOLS.init() };
        IDLE_POOLS_READY.store(true, Ordering::Release);
    }

    fn next_registry_capacity(cap: usize) -> Result<usize> {
        if cap == 0 {
            Ok(4)
        } else {
            cap.checked_mul(2).ok_or(ENOMEM)
        }
    }

    /// Registers `pool` in `IDLE_POOLS` without allocating under `IDLE_POOLS`'s mutex.
    fn register_pool(pool: &Arc<QueuePoolReclaimer>) -> Result {
        if !IDLE_POOLS_READY.load(Ordering::Acquire) {
            return Ok(());
        }
        let mut need_cap = {
            let mut pools = IDLE_POOLS.lock();
            if pools.push_within_capacity(pool.clone()).is_ok() {
                return Ok(());
            }
            next_registry_capacity(pools.capacity())?
        };
        loop {
            let mut grown = KVec::with_capacity(need_cap, GFP_KERNEL)?;
            let (done, next, old) = {
                let mut pools = IDLE_POOLS.lock();
                if pools.len() < grown.capacity() {
                    let mut old = core::mem::take(&mut *pools);
                    for entry in old.drain_all() {
                        let res = grown.push_within_capacity(entry);
                        debug_assert!(res.is_ok());
                    }
                    let res = grown.push_within_capacity(pool.clone());
                    debug_assert!(res.is_ok());
                    *pools = grown;
                    (true, 0, Some(old))
                } else if pools.push_within_capacity(pool.clone()).is_ok() {
                    (true, 0, Some(grown))
                } else {
                    (false, next_registry_capacity(pools.capacity())?, Some(grown))
                }
            };
            drop(old);
            if done {
                return Ok(());
            }
            need_cap = next;
        }
    }

    fn unregister_pool(pool: &Arc<QueuePoolReclaimer>) {
        if !IDLE_POOLS_READY.load(Ordering::Acquire) {
            return;
        }
        let removed = {
            let mut pools = IDLE_POOLS.lock();
            pools
                .iter()
                .position(|entry| Arc::ptr_eq(entry, pool))
                .map(|idx| pools.swap_remove(idx))
        };
        drop(removed);
    }

    /// Per-queue lazy idle reclaimer for cached render/compute scratch pools.
    #[pin_data]
    pub(crate) struct QueuePoolReclaimer {
        target: KBox<dyn IdlePoolTarget>,
        activity: Arc<PoolActivity>,
        idle_ns: u64,
        pressure_idle_ns: u64,
        armed: AtomicBool,
        pressure_requested: AtomicBool,
        closed: AtomicBool,
        #[pin]
        work: DelayedWork<Self>,
    }

    impl_has_delayed_work! {
        impl HasDelayedWork<Self> for QueuePoolReclaimer { self.work }
    }

    impl WorkItem for QueuePoolReclaimer {
        type Pointer = Arc<Self>;

        fn run(this: Arc<Self>) {
            let pressure = this.pressure_requested.swap(false, Ordering::SeqCst);
            let closed = this.closed.load(Ordering::SeqCst);
            let in_flight = this.activity.in_flight() > 0;
            let has_cached = this.target.has_cached();
            let decision = preempt_pool::reclaim_work_decision(
                closed,
                in_flight,
                has_cached,
                pressure,
                now_ns(),
                this.activity.last_active_ns(),
                this.idle_ns,
                this.pressure_idle_ns,
            );

            match decision {
                IdleTrimDecision::Reschedule(rem_ns) => {
                    let delay_ms = rem_ns
                        .div_ceil(1_000_000)
                        .clamp(1, u64::from(IDLE_TRIM_MS)) as u32;
                    let delay = if this.pressure_requested.load(Ordering::SeqCst) {
                        0
                    } else {
                        msecs_to_jiffies(delay_ms)
                    };
                    // If `enqueue_delayed` returns `Err`, the work is either already pending
                    // (e.g., expedited concurrently by pressure reclaim) or disabled by `close()`.
                    let _ = workqueue::system_dfl().enqueue_delayed(this, delay);
                    return;
                }
                IdleTrimDecision::Trim => {
                    let _ = this.target.trim_idle();
                }
                IdleTrimDecision::Done => {}
            }

            // Release `armed` with SeqCst and recheck pressure/activity/cache so a concurrent
            // submit, buffer return, or pressure kick that saw `armed == true` never strands
            // cached buffers.
            this.armed.store(false, Ordering::SeqCst);
            if !this.closed.load(Ordering::SeqCst) {
                if this.pressure_requested.load(Ordering::SeqCst) {
                    this.arm_with_delay_jiffies(0);
                } else if this.activity.in_flight() > 0 || this.target.has_cached() {
                    this.arm_with_delay(this.idle_ms());
                }
            }
        }
    }

    impl QueuePoolReclaimer {
        /// Creates an unregistered reclaimer for a legacy queue's scratch pools.
        ///
        /// Call [`Self::register`] only once the owning queue is fully constructed so partial
        /// initialization errors cannot leak a registration in `IDLE_POOLS`.
        pub(crate) fn new(
            scene_pool: Arc<buffer::SceneScratchPool>,
            aux_fb_pool: Arc<compute::PreemptPool>,
            preempt_pool: Arc<compute::PreemptPool>,
            ualloc: Arc<Mutex<alloc::DefaultAllocator>>,
            activity: Arc<PoolActivity>,
        ) -> Result<Arc<Self>> {
            let target: KBox<dyn IdlePoolTarget> = KBox::new(
                LegacyQueuePools {
                    scene_pool,
                    aux_fb_pool,
                    preempt_pool,
                    ualloc,
                },
                GFP_KERNEL,
            )?;
            Self::new_with_target(target, activity, IDLE_TRIM_NS, PRESSURE_IDLE_NS)
        }

        fn new_with_target(
            target: KBox<dyn IdlePoolTarget>,
            activity: Arc<PoolActivity>,
            idle_ns: u64,
            pressure_idle_ns: u64,
        ) -> Result<Arc<Self>> {
            Ok(Arc::pin_init(
                pin_init!(Self {
                    target,
                    activity,
                    idle_ns,
                    pressure_idle_ns,
                    armed: AtomicBool::new(false),
                    pressure_requested: AtomicBool::new(false),
                    closed: AtomicBool::new(false),
                    work <- new_delayed_work!("QueuePoolReclaimer::work"),
                }),
                GFP_KERNEL,
            )?)
        }

        /// Registers this reclaimer with the module-wide memory-pressure shrinker.
        pub(crate) fn register(self: &Arc<Self>) -> Result {
            register_pool(self)
        }

        fn idle_ms(&self) -> u32 {
            self.idle_ns
                .div_ceil(1_000_000)
                .clamp(1, u64::from(u32::MAX)) as u32
        }

        fn arm_with_delay_jiffies(self: &Arc<Self>, delay: Jiffies) {
            if self.closed.load(Ordering::SeqCst) {
                return;
            }
            self.armed.store(true, Ordering::SeqCst);
            if self.closed.load(Ordering::SeqCst) {
                return;
            }
            let _ = workqueue::system_dfl().enqueue_delayed(self.clone(), delay);
        }

        fn arm_with_delay(self: &Arc<Self>, delay_ms: u32) {
            self.arm_with_delay_jiffies(msecs_to_jiffies(delay_ms));
        }

        /// Records a queue submission and lazily arms the one-shot idle trim work if not yet armed.
        pub(crate) fn note_submit(self: &Arc<Self>) {
            self.activity.note_submit();
            if !self.armed.load(Ordering::SeqCst) {
                self.arm_with_delay(self.idle_ms());
            }
        }

        fn pressure_reclaimable_pages(&self, now: u64) -> usize {
            if self.pressure_requested.load(Ordering::Acquire) {
                return 0;
            }
            if !preempt_pool::pressure_reclaim_eligible(
                self.closed.load(Ordering::Acquire),
                self.activity.in_flight() > 0,
                self.target.try_has_cached(),
                now,
                self.activity.last_active_ns(),
            ) {
                return 0;
            }
            self.target.cached_bytes().div_ceil(PAGE_SIZE)
        }

        /// Expedites this queue's delayed work item to run immediately on `system_dfl_wq` with
        /// the 5 s memory-pressure threshold.
        ///
        /// # Safety
        ///
        /// The caller must ensure `self.work` has not been disabled by `disable_delayed_work_sync`
        /// (e.g., by holding `IDLE_POOLS`, which mutually excludes `unregister_pool` in `close()`).
        unsafe fn request_pressure_trim(self: &Arc<Self>) -> bool {
            if self.closed.load(Ordering::SeqCst) {
                return false;
            }
            if self.pressure_requested.swap(true, Ordering::SeqCst) {
                return false;
            }
            self.armed.store(true, Ordering::SeqCst);
            // SAFETY: Caller guarantees `self.work` is not disabled here, so
            // `mod_delayed_work_on` returns `false` iff it newly queued `self.work` (consuming
            // the cloned `Arc`) and `true` iff `self.work` was already pending and only had its
            // timer moved to 0 (keeping the existing ref and dropping the temporary clone while
            // the caller still retains a live reference).
            let _ = unsafe {
                <Arc<Self> as RawWorkItem<0>>::__enqueue(self.clone(), |work| {
                    let dwork = kernel::container_of!(work, bindings::delayed_work, work);
                    !bindings::mod_delayed_work_on(
                        bindings::wq_misc_consts_WORK_CPU_UNBOUND as kernel::ffi::c_int,
                        bindings::system_dfl_wq,
                        dwork,
                        0,
                    )
                })
            };
            true
        }

        /// Unregisters from the shrinker, cancels and joins any pending idle work, closes all pools
        /// permanently, and trims unused allocator backing blocks.
        pub(crate) fn close(self: &Arc<Self>) {
            self.closed.store(true, Ordering::SeqCst);
            unregister_pool(self);
            // SAFETY: `self.work` is this pinned `Arc`'s initialized `DelayedWork` field.
            // `unregister_pool` completed above, so `ShrinkerOwner::scan` can no longer call
            // `mod_delayed_work_on` on this entry. `disable_delayed_work_sync` prevents future
            // enqueues, cancels any pending timer, and joins an in-flight callback.
            let cancelled = unsafe {
                let work = Work::raw_get(DelayedWork::raw_as_work(&self.work));
                let delayed = kernel::container_of!(work, bindings::delayed_work, work);
                bindings::disable_delayed_work_sync(delayed)
            };
            if cancelled {
                // SAFETY: The cancelled pending callback owned exactly one `Arc` reference
                // transferred by `enqueue_delayed`/`mod_delayed_work_on` that can no longer run.
                drop(unsafe { Arc::from_raw(Arc::as_ptr(self)) });
            }
            self.pressure_requested.store(false, Ordering::SeqCst);
            self.armed.store(false, Ordering::SeqCst);
            self.target.close_pools();
        }
    }

    /// Module-wide shrinker that kicks idle queue scratch pool reclaimers under memory pressure.
    pub(crate) struct ShrinkerOwner {
        raw: *mut bindings::shrinker,
    }

    // SAFETY: Shrinker registration lifetime is owned uniquely by `DriverModule` and drained
    // synchronously via `shrinker_free()` in `Drop`.
    unsafe impl Send for ShrinkerOwner {}
    // SAFETY: Callbacks use only lock-free/try_lock access to `IDLE_POOLS`.
    unsafe impl Sync for ShrinkerOwner {}

    impl ShrinkerOwner {
        pub(crate) fn new() -> Result<Self> {
            // SAFETY: Static NUL-terminated format string without format specifiers.
            let raw =
                unsafe {
                    bindings::shrinker_alloc(0, c_str!("aurora-idle-queue-pools").as_char_ptr())
                };
            if raw.is_null() {
                return Err(ENOMEM);
            }
            // SAFETY: Newly allocated, unregistered shrinker is exclusively owned here.
            unsafe {
                (*raw).count_objects = Some(Self::count);
                (*raw).scan_objects = Some(Self::scan);
                (*raw).seeks = 2;
                (*raw).batch = 0;
                bindings::shrinker_register(raw);
            }
            Ok(Self { raw })
        }

        unsafe extern "C" fn count(
            _raw: *mut bindings::shrinker,
            sc: *mut bindings::shrink_control,
        ) -> kernel::ffi::c_ulong {
            if !IDLE_POOLS_READY.load(Ordering::Acquire) {
                return 0;
            }
            // SAFETY: The shrinker core supplies a live initialized `shrink_control`.
            let gfp_mask = unsafe { (*sc).gfp_mask };
            if !reclaim_allows_fs_io(gfp_mask) {
                return 0;
            }
            let Some(pools) = IDLE_POOLS.try_lock() else {
                return 0;
            };
            let now = now_ns();
            let mut pages = 0usize;
            for pool in pools.iter() {
                pages = pages.saturating_add(pool.pressure_reclaimable_pages(now));
            }
            pages as kernel::ffi::c_ulong
        }

        unsafe extern "C" fn scan(
            _raw: *mut bindings::shrinker,
            sc: *mut bindings::shrink_control,
        ) -> kernel::ffi::c_ulong {
            if !IDLE_POOLS_READY.load(Ordering::Acquire) {
                return SHRINK_STOP;
            }
            // SAFETY: The shrinker core supplies a live initialized `shrink_control`.
            let (gfp_mask, target) = unsafe { ((*sc).gfp_mask, (*sc).nr_to_scan as usize) };
            if !reclaim_allows_fs_io(gfp_mask) {
                return SHRINK_STOP;
            }
            if target == 0 {
                return 0;
            }

            // Walk `IDLE_POOLS` in place without taking out-of-lock `Arc` clones or freeing
            // buffers synchronously inside direct reclaim: `IDLE_POOLS` keeps every entry alive
            // (so the final `Arc` can never drop here) and mutually excludes `unregister_pool` in
            // `close()` while we expedite eligible work items onto `system_dfl_wq`.
            let Some(pools) = IDLE_POOLS.try_lock() else {
                return SHRINK_STOP;
            };
            let now = now_ns();
            for pool in pools.iter() {
                if pool.pressure_reclaimable_pages(now) > 0 {
                    // SAFETY: Holding `IDLE_POOLS` prevents `unregister_pool` /
                    // `disable_delayed_work_sync` in `close()` from starting on `pool`.
                    unsafe { pool.request_pressure_trim() };
                }
            }

            // Zero pages were freed synchronously; the expedited workqueue items drain pools and
            // unmap backing blocks outside direct reclaim. Return `SHRINK_STOP` to end this pass.
            SHRINK_STOP
        }
    }

    impl Drop for ShrinkerOwner {
        fn drop(&mut self) {
            if !self.raw.is_null() {
                // SAFETY: Unregisters and drains all active callbacks before tearing down registry.
                unsafe { bindings::shrinker_free(self.raw) };
                self.raw = core::ptr::null_mut();
            }
            if IDLE_POOLS_READY.swap(false, Ordering::AcqRel) {
                let leftover = core::mem::take(&mut *IDLE_POOLS.lock());
                drop(leftover);
            }
        }
    }

    #[kernel::macros::kunit_tests(asahi_idle_pool)]
    mod tests {
        use super::*;
        use kernel::time::{
            delay::fsleep,
            Delta, //
        };

        struct MockState {
            cached_bytes: AtomicUsize,
            idle_trims: AtomicUsize,
            closed: AtomicBool,
            dropped: AtomicBool,
        }

        struct MockPools {
            state: Arc<MockState>,
        }

        impl IdlePoolTarget for MockPools {
            fn has_cached(&self) -> bool {
                self.state.cached_bytes.load(Ordering::Acquire) > 0
            }

            fn try_has_cached(&self) -> bool {
                self.has_cached()
            }

            fn cached_bytes(&self) -> usize {
                self.state.cached_bytes.load(Ordering::Acquire)
            }

            fn trim_idle(&self) -> usize {
                self.state.idle_trims.fetch_add(1, Ordering::AcqRel);
                self.state.cached_bytes.swap(0, Ordering::AcqRel)
            }

            fn close_pools(&self) {
                self.state.closed.store(true, Ordering::Release);
                self.state.cached_bytes.store(0, Ordering::Release);
            }
        }

        impl Drop for MockPools {
            fn drop(&mut self) {
                self.state.dropped.store(true, Ordering::Release);
            }
        }

        fn make_mock(
            idle_ns: u64,
            pressure_idle_ns: u64,
        ) -> Result<(Arc<QueuePoolReclaimer>, Arc<PoolActivity>, Arc<MockState>)> {
            let state = Arc::new(
                MockState {
                    cached_bytes: AtomicUsize::new(0),
                    idle_trims: AtomicUsize::new(0),
                    closed: AtomicBool::new(false),
                    dropped: AtomicBool::new(false),
                },
                GFP_KERNEL,
            )?;
            let activity = PoolActivity::new()?;
            let target: KBox<dyn IdlePoolTarget> = KBox::new(
                MockPools {
                    state: state.clone(),
                },
                GFP_KERNEL,
            )?;
            let reclaimer = QueuePoolReclaimer::new_with_target(
                target,
                activity.clone(),
                idle_ns,
                pressure_idle_ns,
            )?;
            Ok((reclaimer, activity, state))
        }

        #[test]
        fn idle_timer_trims_stops_and_rearms_after_wakeup() -> Result {
            let (reclaimer, activity, state) = make_mock(20_000_000, PRESSURE_IDLE_NS)?;

            // Simulate a submission that populates the cache and retires.
            activity.note_acquire();
            state.cached_bytes.store(512 * 1024, Ordering::Release);
            reclaimer.note_submit();
            assert!(reclaimer.armed.load(Ordering::SeqCst));

            // While in_flight > 0, the timer must defer trimming.
            fsleep(Delta::from_millis(50));
            assert_eq!(state.idle_trims.load(Ordering::Acquire), 0);
            assert_eq!(state.cached_bytes.load(Ordering::Acquire), 512 * 1024);

            // Once the command retires, the delayed work trims and disarms itself.
            activity.note_release();
            for _ in 0..40 {
                if state.idle_trims.load(Ordering::Acquire) > 0
                    && !reclaimer.armed.load(Ordering::SeqCst)
                {
                    break;
                }
                fsleep(Delta::from_millis(10));
            }
            assert_eq!(state.idle_trims.load(Ordering::Acquire), 1);
            assert_eq!(state.cached_bytes.load(Ordering::Acquire), 0);
            assert!(!reclaimer.armed.load(Ordering::SeqCst));

            // A later wakeup repopulates and trims cleanly a second time.
            activity.note_acquire();
            state.cached_bytes.store(256 * 1024, Ordering::Release);
            reclaimer.note_submit();
            activity.note_release();
            for _ in 0..40 {
                if state.idle_trims.load(Ordering::Acquire) >= 2
                    && !reclaimer.armed.load(Ordering::SeqCst)
                {
                    break;
                }
                fsleep(Delta::from_millis(10));
            }
            assert_eq!(state.idle_trims.load(Ordering::Acquire), 2);
            assert_eq!(state.cached_bytes.load(Ordering::Acquire), 0);
            assert!(!reclaimer.armed.load(Ordering::SeqCst));

            reclaimer.close();
            assert!(state.closed.load(Ordering::Acquire));
            drop(reclaimer);
            assert!(state.dropped.load(Ordering::Acquire));
            Ok(())
        }

        #[test]
        fn close_cancels_pending_work_without_leaking_arc() -> Result {
            // Long idle delay ensures work is still pending when close() runs.
            let (reclaimer, activity, state) = make_mock(IDLE_TRIM_NS, PRESSURE_IDLE_NS)?;
            activity.note_acquire();
            state.cached_bytes.store(512 * 1024, Ordering::Release);
            reclaimer.note_submit();
            activity.note_release();
            assert!(reclaimer.armed.load(Ordering::SeqCst));

            reclaimer.close();
            assert!(state.closed.load(Ordering::Acquire));
            assert!(!reclaimer.armed.load(Ordering::SeqCst));

            // If disable_delayed_work_sync failed to release the queued Arc ref, MockPools would
            // leak and `state.dropped` would stay false here.
            drop(reclaimer);
            assert!(state.dropped.load(Ordering::Acquire));
            Ok(())
        }

        #[test]
        fn pressure_kick_defers_trim_to_workqueue_and_respects_gfp_mask() -> Result {
            let gfp_fs = (1 as bindings::gfp_t) << bindings::___GFP_FS_BIT;
            let gfp_io = (1 as bindings::gfp_t) << bindings::___GFP_IO_BIT;
            assert!(reclaim_allows_fs_io(bindings::GFP_KERNEL));
            assert!(reclaim_allows_fs_io(gfp_fs | gfp_io));
            assert!(!reclaim_allows_fs_io(gfp_io));
            assert!(!reclaim_allows_fs_io(gfp_fs));
            assert!(!reclaim_allows_fs_io(bindings::GFP_NOWAIT));

            // 30 s normal idle timer, 20 ms pressure threshold so the async worker trims well
            // before the normal timer fires.
            let (reclaimer, activity, state) = make_mock(IDLE_TRIM_NS, 20_000_000)?;
            let t0 = activity.last_active_ns();
            state.cached_bytes.store(1024 * 1024, Ordering::Release);

            // Before 5 s shrinker accounting grace period: nothing countable.
            assert_eq!(
                reclaimer.pressure_reclaimable_pages(t0 + PRESSURE_IDLE_NS - 1),
                0
            );

            // While in_flight > 0: ineligible even past 5 s.
            activity.note_acquire();
            assert_eq!(reclaimer.pressure_reclaimable_pages(t0 + IDLE_TRIM_NS), 0);
            activity.note_release();

            // Past 5 s with in_flight == 0: counted cleanly.
            let t1 = activity.last_active_ns();
            let expected_pages = (1024 * 1024usize).div_ceil(PAGE_SIZE);
            assert_eq!(
                reclaimer.pressure_reclaimable_pages(t1 + PRESSURE_IDLE_NS),
                expected_pages
            );

            // Arm the 30 s idle timer, wait past the 20 ms mock pressure threshold, then kick via
            // `request_pressure_trim` (expediting the existing 30 s delayed work to delay 0).
            reclaimer.note_submit();
            assert!(reclaimer.armed.load(Ordering::SeqCst));
            fsleep(Delta::from_millis(30));
            assert_eq!(state.idle_trims.load(Ordering::Acquire), 0);

            // SAFETY: `reclaimer.close()` has not been called yet, so `work` is not disabled.
            assert!(unsafe { reclaimer.request_pressure_trim() });
            for _ in 0..40 {
                if state.idle_trims.load(Ordering::Acquire) > 0
                    && !reclaimer.armed.load(Ordering::SeqCst)
                {
                    break;
                }
                fsleep(Delta::from_millis(10));
            }
            assert_eq!(state.idle_trims.load(Ordering::Acquire), 1);
            assert_eq!(state.cached_bytes.load(Ordering::Acquire), 0);
            assert!(!reclaimer.pressure_requested.load(Ordering::SeqCst));
            assert!(!reclaimer.armed.load(Ordering::SeqCst));

            reclaimer.close();
            drop(reclaimer);
            assert!(state.dropped.load(Ordering::Acquire));
            Ok(())
        }

        #[test]
        fn unregistered_reclaimer_drops_cleanly_without_close() -> Result {
            // Simulates a partial Queue::ver::new() failure before QueuePoolReclaimer::register().
            let (reclaimer, _activity, state) = make_mock(IDLE_TRIM_NS, PRESSURE_IDLE_NS)?;
            drop(reclaimer);
            assert!(state.dropped.load(Ordering::Acquire));

            // Registered reclaimers are removed from IDLE_POOLS on close() without leaking.
            let (reg_reclaimer, _reg_activity, reg_state) =
                make_mock(IDLE_TRIM_NS, PRESSURE_IDLE_NS)?;
            reg_reclaimer.register()?;
            reg_reclaimer.close();
            drop(reg_reclaimer);
            assert!(reg_state.dropped.load(Ordering::Acquire));
            Ok(())
        }
    }
}
