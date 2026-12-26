// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust output fences, timelines, backlogs, and progress fences.

use core::alloc::Layout;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicI32, AtomicPtr, AtomicU64, Ordering};

use kernel::alloc::allocator::Kmalloc;
use kernel::alloc::flags::{GFP_KERNEL, GFP_NOWAIT, __GFP_ZERO};
use kernel::alloc::{Allocator, Flags, NumaNode};
use kernel::bindings;
use kernel::cpumask::CpumaskVar;
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::error::from_err_ptr;
use kernel::prelude::*;
use kernel::sync::{new_mutex, static_lock_class, Arc, Mutex};
use kernel::time::{ClockId, Monotonic};

extern "C" {
    fn aurora_max_capacity_cpus(mask: *mut bindings::cpumask) -> bool;
}

#[inline]
pub(super) fn kzalloc_raw<T>(flags: Flags) -> *mut T {
    let layout = Layout::new::<T>();
    match <Kmalloc as Allocator>::alloc(layout, flags | __GFP_ZERO, NumaNode::NO_NODE) {
        Ok(ptr) => ptr.as_ptr().cast::<T>(),
        Err(_) => core::ptr::null_mut(),
    }
}

/// # Safety
/// `lock` must point to valid uninitialized `bindings::spinlock_t` storage.
#[inline]
unsafe fn spin_lock_init(
    lock: *mut bindings::spinlock_t,
    name: &'static CStr,
    key: core::pin::Pin<&'static kernel::sync::LockClassKey>,
) {
    // SAFETY: `lock` points to valid uninitialized `spinlock_t` memory, `name` is NUL-terminated,
    // and `key` is a pinned static lockdep class key.
    unsafe { bindings::__spin_lock_init(lock, name.as_char_ptr(), key.as_ptr()) };
}

#[inline]
pub(crate) fn fence_is_signaled(fence: *mut bindings::dma_fence) -> bool {
    if fence.is_null() {
        return false;
    }
    // SAFETY: caller holds a reference to `fence`.
    if !unsafe { bindings::dma_fence_is_signaled(fence) } {
        return false;
    }
    // Pair with setting SIGNALED_BIT before the caller reads `fence->error`.
    // SAFETY: architectural read memory barrier.
    unsafe { bindings::smp_rmb() };
    true
}

/// # Safety
/// `dma_fence_ops::get_driver_name` callback; `_fence` is a valid `dma_fence` pointer.
unsafe extern "C" fn aurora_driver_name(_fence: *mut bindings::dma_fence) -> *const c_char {
    c"aurora-agx".as_char_ptr()
}

/// # Safety
/// `dma_fence_ops::get_timeline_name` callback; `_fence` is a valid `dma_fence` pointer.
unsafe extern "C" fn aurora_progress_timeline_name(
    _fence: *mut bindings::dma_fence,
) -> *const c_char {
    c"aurora-progress".as_char_ptr()
}

static AURORA_PROGRESS_OPS: bindings::dma_fence_ops = bindings::dma_fence_ops {
    get_driver_name: Some(aurora_driver_name),
    get_timeline_name: Some(aurora_progress_timeline_name),
    enable_signaling: None,
    signaled: None,
    wait: None,
    release: None,
    set_deadline: None,
};

#[repr(C)]
struct AuroraProgress {
    lock: bindings::spinlock_t,
    // The fence the next pass signals, with a reference; NULL without waiters.
    fence: AtomicPtr<bindings::dma_fence>,
    passes: AtomicU64,
    context: u64,
    seqno: u64,
    timer: bindings::hrtimer,
}

#[repr(C)]
struct AuroraProgressFence {
    // First: `dma_fence_free()` frees the whole object via `kfree_rcu()`.
    base: bindings::dma_fence,
    lock: bindings::spinlock_t,
}

static_assert!(core::mem::offset_of!(AuroraProgressFence, base) == 0);

/// # Safety
/// `p` must point to a live, initialized `AuroraProgress`.
unsafe fn progress_signal(p: *mut AuroraProgress) {
    // SAFETY: `p` is a live `AuroraProgress` with initialized `lock`.
    let flags = unsafe { bindings::spin_lock_irqsave(&raw mut (*p).lock) };
    // SAFETY: `lock` is held.
    let fence = unsafe { (*p).fence.load(Ordering::Relaxed) };
    // SAFETY: `lock` is held; mirrors `WRITE_ONCE(p->fence, NULL)`.
    unsafe { (*p).fence.store(core::ptr::null_mut(), Ordering::Relaxed) };
    if !fence.is_null() {
        // SAFETY: `p` held a reference to `fence` until this handoff.
        unsafe { bindings::dma_fence_signal(fence) };
    }
    // SAFETY: pairs with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(&raw mut (*p).lock, flags) };
    if !fence.is_null() {
        // SAFETY: releases the reference owned by `p->fence`.
        unsafe { bindings::dma_fence_put(fence) };
    }
}

/// Bounded timeout wake for submission backpressure / ring-room waits (strictly
/// admission timeout enforcement, never fence completion or event retirement).
///
/// # Safety
/// `timer` must be the embedded `AuroraProgress::timer` field of a live `AuroraProgress`.
unsafe extern "C" fn aurora_progress_timer(
    timer: *mut bindings::hrtimer,
) -> bindings::hrtimer_restart {
    // SAFETY: `timer` is the embedded `AuroraProgress::timer` field.
    let p = unsafe { kernel::container_of!(timer, AuroraProgress, timer) };
    // SAFETY: `p` stays live until `hrtimer_cancel` completes in `Progress::drop`.
    unsafe { progress_signal(p) };
    bindings::hrtimer_restart::HRTIMER_NORESTART
}

pub(crate) struct Progress(NonNull<AuroraProgress>);

// SAFETY: `Progress` synchronizes all mutable fields with `AuroraProgress::lock` and atomics.
unsafe impl Send for Progress {}
// SAFETY: `Progress` synchronizes all mutable fields with `AuroraProgress::lock` and atomics.
unsafe impl Sync for Progress {}

impl Progress {
    pub(crate) fn new() -> Result<Self> {
        let p = kzalloc_raw::<AuroraProgress>(GFP_KERNEL);
        let nn = NonNull::new(p).ok_or(ENOMEM)?;
        // SAFETY: `p` is a freshly allocated, zeroed `AuroraProgress`.
        unsafe {
            spin_lock_init(
                &raw mut (*p).lock,
                c"aurora_progress->lock",
                static_lock_class!(),
            );
            (*p).context = bindings::dma_fence_context_alloc(1);
            // Not `_HARD`: the callback signals a fence under `spinlock_t` locks.
            bindings::hrtimer_setup(
                &raw mut (*p).timer,
                Some(aurora_progress_timer),
                <Monotonic as ClockId>::ID,
                bindings::hrtimer_mode_HRTIMER_MODE_REL,
            );
        }
        Ok(Self(nn))
    }

    pub(crate) fn observe(&self) -> u64 {
        // SAFETY: `self.0` is live for the duration of `&self`.
        unsafe { (*self.0.as_ptr()).passes.load(Ordering::Acquire) }
    }

    pub(crate) fn wait(&self, observed: u64, slice_ns: u64) -> Result<Option<Fence>> {
        let p = self.0.as_ptr();
        let mut nf: *mut AuroraProgressFence = core::ptr::null_mut();
        let fence: *mut bindings::dma_fence;

        loop {
            // SAFETY: `p` is live for `&self`.
            if unsafe { (*p).passes.load(Ordering::Relaxed) } != observed {
                if !nf.is_null() {
                    // SAFETY: `nf` was never initialized or published.
                    unsafe { bindings::kfree(nf.cast()) };
                }
                return Ok(None);
            }

            // SAFETY: `p->lock` is initialized and live.
            let flags = unsafe { bindings::spin_lock_irqsave(&raw mut (*p).lock) };
            // SAFETY: `p->lock` is held.
            let mut cur = unsafe { (*p).fence.load(Ordering::Relaxed) };
            if cur.is_null() && !nf.is_null() {
                // SAFETY: `nf` is a newly allocated, uninitialized `AuroraProgressFence`.
                unsafe {
                    spin_lock_init(
                        &raw mut (*nf).lock,
                        c"aurora_progress_fence->lock",
                        static_lock_class!(),
                    );
                    (*p).seqno = (*p).seqno.wrapping_add(1);
                    bindings::dma_fence_init(
                        &raw mut (*nf).base,
                        &raw const AURORA_PROGRESS_OPS,
                        &raw mut (*nf).lock,
                        (*p).context,
                        (*p).seqno,
                    );
                    // `p` holds the reference `dma_fence_init` took, until it signals.
                    cur = &raw mut (*nf).base;
                    (*p).fence.store(cur, Ordering::Relaxed);
                    nf = core::ptr::null_mut();
                    bindings::hrtimer_start_range_ns(
                        &raw mut (*p).timer,
                        slice_ns as i64,
                        0,
                        bindings::hrtimer_mode_HRTIMER_MODE_REL,
                    );
                }
            }
            if !cur.is_null() {
                // SAFETY: `cur` is held live by `p->fence` under `p->lock`.
                unsafe { bindings::dma_fence_get(cur) };
            }
            // SAFETY: pairs with `spin_lock_irqsave` above.
            unsafe { bindings::spin_unlock_irqrestore(&raw mut (*p).lock, flags) };

            if !cur.is_null() {
                if !nf.is_null() {
                    // SAFETY: `nf` was never initialized or published.
                    unsafe { bindings::kfree(nf.cast()) };
                }
                fence = cur;
                break;
            }

            nf = kzalloc_raw::<AuroraProgressFence>(GFP_NOWAIT);
            if nf.is_null() {
                return Err(ENOMEM);
            }
        }

        // Pairs with `Progress::notify()`.
        core::sync::atomic::fence(Ordering::SeqCst);
        // SAFETY: `p` is live for `&self`.
        if unsafe { (*p).passes.load(Ordering::Relaxed) } != observed {
            // SAFETY: releases the reference taken under `p->lock` above.
            unsafe { bindings::dma_fence_put(fence) };
            return Ok(None);
        }
        // SAFETY: `fence` is a live `dma_fence` with an owned reference taken above.
        Ok(Some(unsafe { Fence::from_raw(fence) }))
    }

    pub(crate) fn notify(&self) {
        let p = self.0.as_ptr();
        // SAFETY: `p` is live for `&self`.
        unsafe {
            (*p).passes.fetch_add(1, Ordering::Relaxed);
            // Pairs with the barrier in `Progress::wait()`.
            core::sync::atomic::fence(Ordering::SeqCst);
            if (*p).fence.load(Ordering::Relaxed).is_null() {
                return;
            }
            bindings::hrtimer_try_to_cancel(&raw mut (*p).timer);
            progress_signal(p);
        }
    }
}

impl Drop for Progress {
    fn drop(&mut self) {
        let p = self.0.as_ptr();
        // SAFETY: `p` is owned exclusively; cancel timer before signaling and freeing.
        unsafe {
            bindings::hrtimer_cancel(&raw mut (*p).timer);
            progress_signal(p);
            bindings::kfree(p.cast());
        }
    }
}

const AURORA_BACKLOG_POOL_MAX: usize = 16;

#[derive(Clone, Copy)]
struct BacklogPoolEntry {
    worker: *mut bindings::kthread_worker,
    util_min: u32,
}

impl BacklogPoolEntry {
    const EMPTY: Self = Self {
        worker: core::ptr::null_mut(),
        util_min: 0,
    };
}

struct BacklogPoolState {
    entries: [BacklogPoolEntry; AURORA_BACKLOG_POOL_MAX],
    count: usize,
    draining: bool,
}

pub(crate) struct BacklogPool(Pin<KBox<Mutex<BacklogPoolState>>>);

// SAFETY: `BacklogPool` serializes all pool worker entries under its internal `Mutex`.
unsafe impl Send for BacklogPool {}
// SAFETY: `BacklogPool` serializes all pool worker entries under its internal `Mutex`.
unsafe impl Sync for BacklogPool {}

impl BacklogPool {
    pub(crate) fn new() -> Result<Self> {
        let inner = KBox::pin_init(
            new_mutex!(
                BacklogPoolState {
                    entries: [BacklogPoolEntry::EMPTY; AURORA_BACKLOG_POOL_MAX],
                    count: 0,
                    draining: false,
                },
                "aurora_backlog_pool->lock"
            ),
            GFP_KERNEL,
        )?;
        Ok(Self(inner))
    }
}

impl Drop for BacklogPool {
    fn drop(&mut self) {
        let mut to_destroy = [core::ptr::null_mut::<bindings::kthread_worker>(); AURORA_BACKLOG_POOL_MAX];
        let n = {
            let mut st = self.0.lock();
            st.draining = true;
            let n = st.count;
            for (dst, entry) in to_destroy.iter_mut().zip(st.entries.iter()).take(n) {
                *dst = entry.worker;
            }
            st.count = 0;
            n
        };
        for &worker in &to_destroy[..n] {
            // SAFETY: every pooled worker was removed from the pool above and is idle.
            unsafe { bindings::kthread_destroy_worker(worker) };
        }
    }
}

/// A fence the backlog's function runs after (`Backlog::arm`).
#[repr(C)]
struct AuroraBacklogWait {
    cb: bindings::dma_fence_cb,
    // The fence the callback was added to, with a reference; NULL for none.
    fence: *mut bindings::dma_fence,
    fired: AtomicI32,
    b: *mut AuroraBacklog,
}

#[repr(C)]
struct AuroraBacklog {
    work: bindings::kthread_work,
    // The worker; NULL once stopping.
    worker: *mut bindings::kthread_worker,
    util_min: u32,
    lock: bindings::spinlock_t,
    stopping: bool,
    // One per lane of the queue's backlog, each waiting for its oldest kept part.
    wait: [AuroraBacklogWait; 2],
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
}

/// # Safety
/// `work` must be the embedded `AuroraBacklog::work` field of a live `AuroraBacklog`.
unsafe extern "C" fn aurora_backlog_work(work: *mut bindings::kthread_work) {
    // SAFETY: `work` is the embedded `AuroraBacklog::work` field.
    let b = unsafe { kernel::container_of!(work, AuroraBacklog, work) };
    // SAFETY: `b->fn_cb` and `b->ctx` stay valid until `kthread_cancel_work_sync` in `Drop`.
    unsafe { ((*b).fn_cb)((*b).ctx) };
}

/// Queue `b`'s work unless it is stopping. Safe in hard-IRQ context.
///
/// # Safety
/// `b` must point to a live, initialized `AuroraBacklog`.
#[inline]
unsafe fn backlog_queue(b: *mut AuroraBacklog) {
    // SAFETY: `b->lock` is initialized and `b` is live per caller contract.
    let flags = unsafe { bindings::spin_lock_irqsave(&raw mut (*b).lock) };
    // SAFETY: `b->lock` is held.
    if unsafe { !(*b).stopping } {
        // SAFETY: `b->worker` is live while `!b->stopping`.
        unsafe { bindings::kthread_queue_work((*b).worker, &raw mut (*b).work) };
    }
    // SAFETY: pairs with `spin_lock_irqsave` above.
    unsafe { bindings::spin_unlock_irqrestore(&raw mut (*b).lock, flags) };
}

/// # Safety
/// `cb` must be the embedded `AuroraBacklogWait::cb` field of a live `AuroraBacklog`.
unsafe extern "C" fn aurora_backlog_cb(
    _fence: *mut bindings::dma_fence,
    cb: *mut bindings::dma_fence_cb,
) {
    // SAFETY: `cb` is the embedded `AuroraBacklogWait::cb` field.
    let w = unsafe { kernel::container_of!(cb, AuroraBacklogWait, cb) };
    // SAFETY: `w->b` stays live until `Backlog::drop` removes this callback.
    unsafe {
        backlog_queue((*w).b);
        (*w).fired.store(1, Ordering::Release);
    }
}

pub(crate) struct Backlog {
    raw: NonNull<AuroraBacklog>,
    _pool: Option<Arc<BacklogPool>>,
}

// SAFETY: `Backlog` serializes worker queueing with `AuroraBacklog::lock`; callers serialize `arm`.
unsafe impl Send for Backlog {}
// SAFETY: `Backlog` serializes worker queueing with `AuroraBacklog::lock`; callers serialize `arm`.
unsafe impl Sync for Backlog {}

impl Backlog {
    fn alloc_inner(
        pool: Option<&Arc<BacklogPool>>,
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
        util_min: u32,
    ) -> Option<Self> {
        let b = kzalloc_raw::<AuroraBacklog>(GFP_KERNEL);
        let raw = NonNull::new(b)?;
        // SAFETY: `b` is a newly allocated, zeroed `AuroraBacklog`.
        unsafe {
            spin_lock_init(&raw mut (*b).lock, c"aurora_backlog->lock", static_lock_class!());
            (*b).wait[0].b = b;
            (*b).wait[1].b = b;
            bindings::INIT_LIST_HEAD(&raw mut (*b).work.node);
            (*b).work.func = Some(aurora_backlog_work);
            (*b).fn_cb = fn_cb;
            (*b).ctx = ctx;
            (*b).util_min = util_min;
        }

        let mut worker: *mut bindings::kthread_worker = core::ptr::null_mut();
        let mut cur_util = 0u32;
        if let Some(pool) = pool {
            let mut st = pool.0.lock();
            if !st.draining && st.count > 0 {
                st.count -= 1;
                worker = st.entries[st.count].worker;
                cur_util = st.entries[st.count].util_min;
            }
        }

        if !worker.is_null() {
            // SAFETY: `worker` is a live pooled `kthread_worker` with a running task.
            unsafe {
                (*b).worker = worker;
                if cur_util != util_min {
                    bindings::sched_set_fifo_uclamp_min((*worker).task, util_min);
                }
            }
            return Some(Self {
                raw,
                _pool: pool.cloned(),
            });
        }

        // SAFETY: allocates a new kthread worker named `"aurora_backlog"`.
        let worker = unsafe { bindings::kthread_create_worker(0, c"aurora_backlog".as_char_ptr()) };
        if worker.is_null() || from_err_ptr(worker).is_err() {
            // SAFETY: `b` was never published.
            unsafe { bindings::kfree(b.cast()) };
            return None;
        }
        // SAFETY: `worker` is a valid newly created `kthread_worker`.
        unsafe {
            (*b).worker = worker;
            bindings::sched_set_fifo_low((*worker).task);
            if let Ok(max_cpus) = CpumaskVar::new_zero(GFP_KERNEL) {
                if aurora_max_capacity_cpus(max_cpus.as_raw())
                    && bindings::cpumask_intersects(
                        max_cpus.as_raw(),
                        bindings::cpu_online_mask(),
                    )
                {
                    bindings::set_cpus_allowed_ptr((*worker).task, max_cpus.as_raw());
                }
            }
            if util_min > 0 {
                bindings::sched_set_fifo_uclamp_min((*worker).task, util_min);
            }
            // `kthread_create_worker()` leaves the task unstarted in
            // TASK_UNINTERRUPTIBLE until its first wakeup; wake it now so an
            // idle or pooled worker enters `kthread_worker_fn()` and parks in
            // TASK_INTERRUPTIBLE instead of tripping hung_task.
            bindings::wake_up_process((*worker).task);
        }
        Some(Self {
            raw,
            _pool: pool.cloned(),
        })
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new(fn_cb: unsafe extern "C" fn(*mut c_void), ctx: *mut c_void) -> Option<Self> {
        Self::new_with_util_min(fn_cb, ctx, 0)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new_with_util_min(
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
        util_min: u32,
    ) -> Option<Self> {
        Self::alloc_inner(None, fn_cb, ctx, util_min)
    }

    pub(crate) fn new_pooled(
        pool: &Arc<BacklogPool>,
        fn_cb: unsafe extern "C" fn(*mut c_void),
        ctx: *mut c_void,
        util_min: u32,
    ) -> Option<Self> {
        Self::alloc_inner(Some(pool), fn_cb, ctx, util_min)
    }

    pub(crate) fn kick(&self) {
        // SAFETY: `self.raw` is a live `AuroraBacklog`.
        unsafe { backlog_queue(self.raw.as_ptr()) };
    }

    pub(crate) fn as_raw(&self) -> *mut c_void {
        self.raw.as_ptr().cast()
    }

    pub(crate) fn arm(&self, slot: u32, fence: &Fence) -> bool {
        let b = self.raw.as_ptr();
        let raw_fence = RawDmaFence::raw(fence);
        // SAFETY: `b` is live and `slot & 1` is in `0..2`.
        let w = unsafe { &raw mut (*b).wait[(slot & 1) as usize] };
        // SAFETY: caller serializes `arm` per lane and holds a reference to `fence`.
        unsafe {
            if !(*w).fence.is_null() {
                if (*w).fired.load(Ordering::Acquire) == 0 {
                    if (*w).fence == raw_fence {
                        return true;
                    }
                    // If the fence signalled, its callback has returned:
                    // the signaller holds the fence lock across it. The
                    // pass it queued may be this one, so arm `fence` too.
                    bindings::dma_fence_remove_callback((*w).fence, &raw mut (*w).cb);
                }
                bindings::dma_fence_put((*w).fence);
                (*w).fence = core::ptr::null_mut();
            }
            (*w).fired.store(0, Ordering::Relaxed);
            bindings::dma_fence_get(raw_fence);
            (*w).fence = raw_fence;
            if bindings::dma_fence_add_callback(
                raw_fence,
                &raw mut (*w).cb,
                Some(aurora_backlog_cb),
            ) != 0
            {
                bindings::dma_fence_put((*w).fence);
                (*w).fence = core::ptr::null_mut();
                return false;
            }
            true
        }
    }
}

impl Drop for Backlog {
    fn drop(&mut self) {
        let b = self.raw.as_ptr();
        // SAFETY: `b` is owned exclusively; `_pool` drops after `Drop::drop` finishes,
        // keeping the pool alive across worker recycling.
        unsafe {
            let flags = bindings::spin_lock_irqsave(&raw mut (*b).lock);
            (*b).stopping = true;
            let worker = (*b).worker;
            (*b).worker = core::ptr::null_mut();
            bindings::spin_unlock_irqrestore(&raw mut (*b).lock, flags);

            for i in 0..(*b).wait.len() {
                let w = &raw mut (*b).wait[i];
                if !(*w).fence.is_null() {
                    bindings::dma_fence_remove_callback((*w).fence, &raw mut (*w).cb);
                    bindings::dma_fence_put((*w).fence);
                    (*w).fence = core::ptr::null_mut();
                }
            }

            if !worker.is_null() {
                let mut recycled = false;
                bindings::kthread_cancel_work_sync(&raw mut (*b).work);
                if let Some(pool) = &self._pool {
                    let mut st = pool.0.lock();
                    if !st.draining && st.count < AURORA_BACKLOG_POOL_MAX {
                        let idx = st.count;
                        st.entries[idx] = BacklogPoolEntry {
                            worker,
                            util_min: (*b).util_min,
                        };
                        st.count = idx + 1;
                        recycled = true;
                    }
                }
                if !recycled {
                    bindings::kthread_destroy_worker(worker);
                }
            }

            bindings::kfree(b.cast());
        }
    }
}

/// # Safety
///
/// `raw` is a live backlog object: its owner clears every copy of it before it stops it.
#[inline]
pub(crate) unsafe fn backlog_kick_raw(raw: *mut c_void) {
    // SAFETY: caller guarantees `raw` is a live `AuroraBacklog`.
    unsafe { backlog_queue(raw.cast::<AuroraBacklog>()) };
}

#[cfg(CONFIG_KUNIT = "y")]
#[repr(C)]
struct BacklogProbe {
    done: bindings::completion,
    cpus: i32,
    online: i32,
    policy: i32,
    prio: i32,
}

/// # Safety
/// `ctx` must point to a live `BacklogProbe` that outlives the owning `Backlog`.
#[cfg(CONFIG_KUNIT = "y")]
unsafe extern "C" fn aurora_backlog_probe_fn(ctx: *mut c_void) {
    let p = ctx.cast::<BacklogProbe>();
    // SAFETY: `p` lives on the caller's stack until `Backlog::drop` completes.
    unsafe {
        bindings::cpus_read_lock();
        let cur = bindings::get_current();
        let online_mask = bindings::cpu_online_mask();
        (*p).cpus = bindings::cpumask_weight_and((*cur).cpus_ptr, online_mask) as i32;
        (*p).online = bindings::num_online_cpus() as i32;
        if let Ok(max_cpus) = CpumaskVar::new_zero(GFP_KERNEL) {
            if aurora_max_capacity_cpus(max_cpus.as_raw())
                && bindings::cpumask_intersects(max_cpus.as_raw(), online_mask)
            {
                (*p).online =
                    bindings::cpumask_weight_and(max_cpus.as_raw(), online_mask) as i32;
            }
        }
        bindings::cpus_read_unlock();
        (*p).policy = (*cur).policy as i32;
        (*p).prio = (*cur).rt_priority as i32;
        bindings::complete(&raw mut (*p).done);
    }
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn backlog_selftest() -> Result<(i32, i32, i32, i32)> {
    let mut p = BacklogProbe {
        // SAFETY: `completion` is initialized via `init_completion` below before any use.
        done: unsafe { core::mem::zeroed() },
        cpus: 0,
        online: 0,
        policy: -1,
        prio: -1,
    };
    // SAFETY: `p.done` is a valid uninitialized `struct completion`.
    unsafe { bindings::init_completion(&raw mut p.done) };

    let b = Backlog::new(aurora_backlog_probe_fn, (&raw mut p).cast()).ok_or(ENOMEM)?;
    b.kick();
    // SAFETY: `p.done` is initialized and `p` outlives `b`.
    let waited = unsafe {
        bindings::wait_for_completion_timeout(&raw mut p.done, bindings::__msecs_to_jiffies(1000))
    };
    drop(b);
    if waited == 0 {
        return Err(ETIMEDOUT);
    }
    Ok((p.cpus, p.policy, p.prio, p.online))
}

#[kernel::macros::kunit_tests(aurora_backlog)]
mod backlog_tests {
    use super::*;

    #[repr(C)]
    struct TestFence {
        base: bindings::dma_fence,
        lock: bindings::spinlock_t,
    }

    /// # Safety
    /// `dma_fence_ops` name callback; `_fence` is a valid `dma_fence` pointer.
    unsafe extern "C" fn test_fence_name(_fence: *mut bindings::dma_fence) -> *const c_char {
        c"aurora-backlog-test".as_char_ptr()
    }

    static TEST_FENCE_OPS: bindings::dma_fence_ops = bindings::dma_fence_ops {
        get_driver_name: Some(test_fence_name),
        get_timeline_name: Some(test_fence_name),
        enable_signaling: None,
        signaled: None,
        wait: None,
        release: None,
        set_deadline: None,
    };

    fn make_test_fence(seqno: u64) -> Result<Fence> {
        let f = kzalloc_raw::<TestFence>(GFP_KERNEL);
        if f.is_null() {
            return Err(ENOMEM);
        }
        // SAFETY: `f` is a newly allocated zeroed `TestFence` freed via `dma_fence_free`.
        unsafe {
            spin_lock_init(
                &raw mut (*f).lock,
                c"aurora_backlog_test_lock",
                static_lock_class!(),
            );
            bindings::dma_fence_init(
                &raw mut (*f).base,
                &raw const TEST_FENCE_OPS,
                &raw mut (*f).lock,
                1,
                seqno,
            );
            Ok(Fence::from_raw(&raw mut (*f).base))
        }
    }

    /// # Safety
    /// `ctx` must point to a live initialized `bindings::completion`.
    unsafe extern "C" fn test_fn(ctx: *mut c_void) {
        // SAFETY: `ctx` points to the live stack `bindings::completion` until `Backlog::drop`.
        unsafe { bindings::complete(ctx.cast::<bindings::completion>()) };
    }

    #[test]
    fn aurora_backlog_arm_signalled_test() -> Result {
        // SAFETY: initialized via `init_completion` before use.
        let mut ran: bindings::completion = unsafe { core::mem::zeroed() };
        // SAFETY: `ran` is a valid stack `completion`.
        unsafe { bindings::init_completion(&raw mut ran) };

        let first = make_test_fence(1)?;
        let second = make_test_fence(2)?;
        let b = Backlog::new(test_fn, (&raw mut ran).cast()).ok_or(ENOMEM)?;

        let armed_first = b.arm(0, &first);
        first.signal();
        // SAFETY: `ran` is initialized.
        let waited_first = unsafe {
            bindings::wait_for_completion_timeout(&raw mut ran, bindings::__msecs_to_jiffies(1000))
        };
        // SAFETY: `ran` is initialized and idle.
        unsafe { bindings::reinit_completion(&raw mut ran) };

        // The pass runs before the callback that queued it stores this.
        // SAFETY: `b.raw` is live; mirrors clearing `b->wait[0].fired`.
        unsafe { (*b.raw.as_ptr()).wait[0].fired.store(0, Ordering::Relaxed) };
        let armed_second = b.arm(0, &second);
        // SAFETY: `b.raw` is live.
        let slot_fence = unsafe { (*b.raw.as_ptr()).wait[0].fence };
        second.signal();
        // SAFETY: `ran` is initialized.
        let waited_second = unsafe {
            bindings::wait_for_completion_timeout(&raw mut ran, bindings::__msecs_to_jiffies(1000))
        };

        // Stop and free `b` unconditionally before any KUnit assertion can return early,
        // so the kthread never outlives stack-local `ran`.
        drop(b);
        let second_raw = RawDmaFence::raw(&second);
        drop(second);
        drop(first);

        assert!(armed_first);
        assert!(waited_first != 0);
        assert!(armed_second);
        assert_eq!(slot_fence, second_raw);
        assert!(waited_second != 0);
        Ok(())
    }
}
