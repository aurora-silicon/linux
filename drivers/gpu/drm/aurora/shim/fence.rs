// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust output fences, timelines, backlogs, and progress fences.

use core::alloc::Layout;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicI64, AtomicPtr, AtomicU64, Ordering};

use kernel::alloc::allocator::Kmalloc;
use kernel::alloc::flags::{GFP_KERNEL, GFP_NOWAIT, __GFP_ZERO};
use kernel::alloc::{Allocator, Flags, NumaNode};
use kernel::bindings;
use kernel::cpumask::CpumaskVar;
use kernel::dma_fence::{Fence, RawDmaFence};
use kernel::drm::syncobj::SyncObj;
use kernel::error::from_err_ptr;
use kernel::prelude::*;
use kernel::sync::{new_mutex, static_lock_class, Arc, Mutex};
use kernel::time::{ClockId, Monotonic};

extern "C" {
    // Set while the active context runs below full effort, in `shim/clpc.rs`.
    static aurora_m5_below_full: AtomicI32;
    fn __aurora_clpc_boost_for_waiter();
    fn aurora_max_capacity_cpus(mask: *mut bindings::cpumask) -> bool;
}

// Host waiters on output fences. `shim/clpc.rs` reads these with a barrier
// that pairs with `aurora_out_enable_signaling()`.
static_assert!(core::mem::size_of::<AtomicI32>() == core::mem::size_of::<bindings::atomic_t>());
static_assert!(core::mem::align_of::<AtomicI32>() == core::mem::align_of::<bindings::atomic_t>());
static_assert!(core::mem::size_of::<AtomicI64>() == core::mem::size_of::<bindings::atomic64_t>());
static_assert!(core::mem::align_of::<AtomicI64>() == core::mem::align_of::<bindings::atomic64_t>());

#[export_name = "aurora_out_waiters"]
static AURORA_OUT_WAITERS: AtomicI32 = AtomicI32::new(0);
#[export_name = "aurora_out_waits"]
static AURORA_OUT_WAITS: AtomicI64 = AtomicI64::new(0);
static AURORA_OUT_COMPUTE_WAITERS: AtomicI32 = AtomicI32::new(0);
static AURORA_OUT_COMPUTE_WAITS: AtomicI64 = AtomicI64::new(0);

/// # Safety
/// Caller holds `dma_fence->lock` matching `shim/clpc.rs` lock ordering.
#[cold]
#[inline(never)]
unsafe fn clpc_boost_slow() {
    // SAFETY: lock order matches `aurora_out_enable_signaling`: `dma_fence->lock` -> `aurora_m5_effort_lock`.
    unsafe { __aurora_clpc_boost_for_waiter() };
}

/// Runs under `dma_fence->lock` for each new waiter, so the usual case is inline.
///
/// # Safety
/// Caller holds `dma_fence->lock` matching `shim/clpc.rs` lock ordering.
#[inline(always)]
unsafe fn clpc_boost_for_waiter() {
    // SAFETY: `aurora_m5_below_full` is a static `atomic_t` (`AtomicI32`) defined in `shim/clpc.rs`.
    if unsafe { aurora_m5_below_full.load(Ordering::Relaxed) } == 0 {
        return;
    }
    // SAFETY: caller holds `dma_fence->lock`.
    unsafe { clpc_boost_slow() };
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

    #[test]
    fn aurora_timeline_node_opt_test() -> Result {
        let no_chain_node = TimelineNode::new_opt(false).ok_or(ENOMEM)?;
        // SAFETY: `no_chain_node` is exclusively owned and unarmed.
        assert!(unsafe { (*no_chain_node.0.as_ptr()).inner_chain_node.is_null() });

        let no_chain_node2 = TimelineNode::new_opt(false).ok_or(ENOMEM)?;
        // SAFETY: `no_chain_node2` is exclusively owned and unarmed.
        assert!(unsafe { (*no_chain_node2.0.as_ptr()).inner_chain_node.is_null() });

        let chain_node = TimelineNode::new_opt(true).ok_or(ENOMEM)?;
        // SAFETY: `chain_node` is exclusively owned and unarmed.
        assert!(!unsafe { (*chain_node.0.as_ptr()).inner_chain_node.is_null() });

        let mut completed_no_chain = 0u64;
        let mut completed_chain = 0u64;
        // SAFETY: `completed_no_chain` outlives `ptl1` until `detach()`.
        let ptl1 = unsafe { ProgressTimeline::new(&raw mut completed_no_chain) }.ok_or(ENOMEM)?;
        // SAFETY: `completed_chain` outlives `ptl2` until `detach()`.
        let ptl2 = unsafe { ProgressTimeline::new(&raw mut completed_chain) }.ok_or(ENOMEM)?;

        let f1 = make_test_fence(10)?;
        let f1b = make_test_fence(11)?;
        let f2 = make_test_fence(20)?;

        // SAFETY: `dma_fence_chain_alloc` returns a fresh chain node or null.
        let chain1 = unsafe { bindings::dma_fence_chain_alloc() };
        let chain1b = unsafe { bindings::dma_fence_chain_alloc() };
        let chain2 = unsafe { bindings::dma_fence_chain_alloc() };
        if chain1.is_null() || chain1b.is_null() || chain2.is_null() {
            // SAFETY: null-safe cleanup of partial allocations.
            unsafe {
                bindings::dma_fence_chain_free(chain1);
                bindings::dma_fence_chain_free(chain1b);
                bindings::dma_fence_chain_free(chain2);
            }
            ptl2.detach();
            ptl1.detach();
            return Err(ENOMEM);
        }

        // SAFETY: initializes valid chain nodes with fresh fence references.
        unsafe {
            let f1_raw = RawDmaFence::raw(&f1);
            let f1b_raw = RawDmaFence::raw(&f1b);
            let f2_raw = RawDmaFence::raw(&f2);
            let c1_base = &raw mut (*chain1).base;
            bindings::dma_fence_get(f1_raw);
            bindings::dma_fence_chain_init(chain1, core::ptr::null_mut(), f1_raw, 1);
            bindings::dma_fence_get(c1_base);
            bindings::dma_fence_get(f1b_raw);
            bindings::dma_fence_chain_init(chain1b, c1_base, f1b_raw, 2);
            bindings::dma_fence_get(f2_raw);
            bindings::dma_fence_chain_init(chain2, core::ptr::null_mut(), f2_raw, 1);
        }

        let tl1 = ptl1.0.load(Ordering::Acquire);
        let tl2 = ptl2.0.load(Ordering::Acquire);
        let raw_no_chain1 = no_chain_node.0.as_ptr();
        core::mem::forget(no_chain_node);
        let raw_no_chain2 = no_chain_node2.0.as_ptr();
        core::mem::forget(no_chain_node2);
        let raw_chain = chain_node.0.as_ptr();
        core::mem::forget(chain_node);

        // SAFETY: `tl1` is live; ownership of `raw_no_chain1` and `chain1` transfers.
        unsafe {
            timeline_arm_inner(
                tl1,
                raw_no_chain1,
                RawDmaFence::raw(&f1),
                core::ptr::null_mut(),
                &raw mut (*chain1).base,
                1,
            );
        }
        // SAFETY: `tl1` is live and single-threaded in this KUnit test.
        assert!(unsafe { (*tl1).inner_chain.is_null() });
        // SAFETY: `chain1` is held by `tl1->last_chain`; borrow via `dma_fence_get`.
        let c1_fence = unsafe {
            let p = &raw mut (*chain1).base;
            bindings::dma_fence_get(p);
            Fence::from_raw(p)
        };
        assert!(ptl1.scope_prev(&c1_fence).is_none());
        drop(c1_fence);

        // Steady-state point where prev == last_chain still skips inner_chain.
        // SAFETY: `tl1` is live; ownership of `raw_no_chain2`, `prev`, and `chain1b` transfers.
        unsafe {
            let prev = &raw mut (*chain1).base;
            bindings::dma_fence_get(prev);
            timeline_arm_inner(
                tl1,
                raw_no_chain2,
                RawDmaFence::raw(&f1b),
                prev,
                &raw mut (*chain1b).base,
                2,
            );
        }
        // SAFETY: `tl1` is live.
        assert!(unsafe { (*tl1).inner_chain.is_null() });
        // SAFETY: `chain1b` is held by `tl1->last_chain`.
        let c1b_fence = unsafe {
            let p = &raw mut (*chain1b).base;
            bindings::dma_fence_get(p);
            Fence::from_raw(p)
        };
        assert!(ptl1.scope_prev(&c1b_fence).is_none());
        drop(c1b_fence);

        // SAFETY: `tl2` is live; ownership of `raw_chain` and `chain2` transfers.
        unsafe {
            timeline_arm_inner(
                tl2,
                raw_chain,
                RawDmaFence::raw(&f2),
                core::ptr::null_mut(),
                &raw mut (*chain2).base,
                1,
            );
        }
        // SAFETY: `tl2` is live.
        assert!(!unsafe { (*tl2).inner_chain.is_null() });
        // SAFETY: `chain2` is held by `tl2->last_chain`.
        let c2_fence = unsafe {
            let p = &raw mut (*chain2).base;
            bindings::dma_fence_get(p);
            Fence::from_raw(p)
        };
        assert!(ptl2.scope_prev(&c2_fence).is_some());
        drop(c2_fence);

        f1b.signal();
        // Point 2 cannot advance completed until point 1 also signals.
        // SAFETY: pairs with `Release` store in `timeline_mark_done()`.
        let c_mid = unsafe {
            (*(&raw const completed_no_chain).cast::<core::sync::atomic::AtomicU64>())
                .load(Ordering::Acquire)
        };
        assert_eq!(c_mid, 0);

        f1.signal();
        f2.signal();
        // SAFETY: pairs with `Release` store in `timeline_mark_done()`.
        let c_no_chain = unsafe {
            (*(&raw const completed_no_chain).cast::<core::sync::atomic::AtomicU64>())
                .load(Ordering::Acquire)
        };
        let c_chain = unsafe {
            (*(&raw const completed_chain).cast::<core::sync::atomic::AtomicU64>())
                .load(Ordering::Acquire)
        };
        assert_eq!(c_no_chain, 2);
        assert_eq!(c_chain, 1);

        drop(f2);
        drop(f1b);
        drop(f1);
        ptl2.detach();
        ptl1.detach();
        Ok(())
    }
}

const AURORA_OUT_CHILDREN: usize = 8;
/// Output fences one completion pass completes itself; more go to `irq_work`.
const AURORA_OUT_BATCH: usize = 64;
/// `base.error` while no child reported one.
const AURORA_OUT_NO_ERROR: i32 = 1;

#[repr(C)]
struct LlistHead {
    first: AtomicPtr<LlistNode>,
}

#[repr(C)]
struct LlistNode {
    next: *mut LlistNode,
}

impl LlistHead {
    const fn new() -> Self {
        Self {
            first: AtomicPtr::new(core::ptr::null_mut()),
        }
    }

    /// # Safety
    /// `new` must be a valid, unlinked `LlistNode` owned exclusively by the caller.
    #[inline]
    unsafe fn add(&self, new: *mut LlistNode) {
        let mut first = self.first.load(Ordering::Relaxed);
        loop {
            // SAFETY: `new` is exclusively owned until linked into `self`.
            unsafe { (*new).next = first };
            match self.first.compare_exchange_weak(
                first,
                new,
                Ordering::AcqRel,
                Ordering::Relaxed,
            ) {
                Ok(_) => break,
                Err(cur) => first = cur,
            }
        }
    }

    #[inline]
    fn del_all(&self) -> *mut LlistNode {
        self.first.swap(core::ptr::null_mut(), Ordering::AcqRel)
    }
}

#[repr(C)]
struct OutPerCpu {
    chaining: AtomicI32,
    active: AtomicPtr<LlistHead>,
}

static OUT_PER_CPU: AtomicPtr<c_void> = AtomicPtr::new(core::ptr::null_mut());

#[cold]
#[inline(never)]
fn init_out_percpu() -> *mut c_void {
    // SAFETY: allocates zero-initialized dynamic kernel per-CPU `OutPerCpu` storage
    // (sized to actual possible CPUs, not `NR_CPUS`) in process context.
    let p = unsafe {
        bindings::alloc_percpu_gfp(
            core::mem::size_of::<OutPerCpu>(),
            core::mem::align_of::<OutPerCpu>(),
            bindings::GFP_KERNEL,
        )
    };
    if p.is_null() {
        return core::ptr::null_mut();
    }
    match OUT_PER_CPU.compare_exchange(
        core::ptr::null_mut(),
        p,
        Ordering::Release,
        Ordering::Acquire,
    ) {
        Ok(_) => p,
        Err(existing) => {
            // SAFETY: lost the one-time init race; free our duplicate per-CPU allocation.
            unsafe { bindings::free_percpu(p) };
            existing
        }
    }
}

#[inline]
fn ensure_out_percpu() -> bool {
    if !OUT_PER_CPU.load(Ordering::Acquire).is_null() {
        return true;
    }
    !init_out_percpu().is_null()
}

/// # Safety
/// Preemption (or IRQs) must be disabled for the lifetime of the returned reference.
#[inline(always)]
unsafe fn this_cpu_out() -> Option<&'static OutPerCpu> {
    let base = OUT_PER_CPU.load(Ordering::Acquire);
    if base.is_null() {
        return None;
    }
    // SAFETY: caller has preemption (or IRQs) disabled and `base` is a live `alloc_percpu_gfp`
    // pointer to `OutPerCpu`.
    let ptr = unsafe { bindings::this_cpu_ptr(base) }.cast::<OutPerCpu>();
    // SAFETY: `ptr` points to this CPU's initialized `OutPerCpu` slot.
    Some(unsafe { &*ptr })
}

/// # Safety
/// `fence` must point to a live `bindings::dma_fence`.
#[inline(always)]
unsafe fn fence_error_read(fence: *const bindings::dma_fence) -> i32 {
    // SAFETY: `fence` is live; mirrors `READ_ONCE(fence->error)`.
    unsafe { core::ptr::read_volatile(&raw const (*fence).error) }
}

/// # Safety
/// `fence` must point to a live `bindings::dma_fence`.
#[inline(always)]
unsafe fn fence_error_cmpxchg(fence: *mut bindings::dma_fence, old: i32, new: i32) {
    // SAFETY: `fence->error` is a properly aligned `c_int` (`i32`) field of a live `dma_fence`.
    let _ = unsafe { AtomicI32::from_ptr(&raw mut (*fence).error) }.compare_exchange(
        old,
        new,
        Ordering::SeqCst,
        Ordering::Relaxed,
    );
}

/// # Safety
/// `fence` must point to a live `bindings::dma_fence`.
#[inline(always)]
unsafe fn is_aurora_out(fence: *const bindings::dma_fence) -> bool {
    // SAFETY: mirrors `rcu_access_pointer(fence->ops) == &aurora_out_ops`.
    unsafe { core::ptr::read_volatile(&raw const (*fence).ops) == &raw const AURORA_OUT_OPS }
}

#[repr(C)]
struct AuroraOutCb {
    cb: bindings::dma_fence_cb,
    out: *mut AuroraOut,
}

#[repr(C)]
struct AuroraOut {
    // First: `dma_fence_free()` frees the whole object via `kfree_rcu()`.
    base: bindings::dma_fence,
    lock: bindings::spinlock_t,
    // Children not ended yet, plus the arming guard.
    pending: AtomicI32,
    children: [*mut bindings::dma_fence; AURORA_OUT_CHILDREN],
    cbs: [AuroraOutCb; AURORA_OUT_CHILDREN],
    work: bindings::irq_work,
    ready: LlistNode,
    kept: bool,
    resolved: bool,
    exported: bool,
    compute_only: bool,
    waited: bool,
    compute_waited: bool,
    published_vm: u32,
    backlog: u64,
    backlog_lanes: u8,
    backlog_seq: u64,
    published: bindings::dma_fence,
}

static_assert!(core::mem::offset_of!(AuroraOut, base) == 0);

/// # Safety
/// `dma_fence_ops::get_timeline_name` callback; `_fence` is a valid `dma_fence` pointer.
unsafe extern "C" fn aurora_out_timeline_name(_fence: *mut bindings::dma_fence) -> *const c_char {
    c"aurora-kick".as_char_ptr()
}

/// # Safety
/// `fence` must be the embedded `AuroraOut::base` field of a live `AuroraOut`.
unsafe extern "C" fn aurora_out_signaled(fence: *mut bindings::dma_fence) -> bool {
    // SAFETY: `fence` is `AuroraOut::base`.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, base) };
    // SAFETY: `out` is live while `fence` is referenced.
    if unsafe { (*out).pending.load(Ordering::Acquire) } != 0 {
        return false;
    }
    // SAFETY: `fence` is live.
    unsafe { fence_error_cmpxchg(fence, AURORA_OUT_NO_ERROR, 0) };
    true
}

/// # Safety
/// `out` must point to a live `AuroraOut` whose `out->lock` is held by the caller.
#[inline]
unsafe fn aurora_out_unwait_locked(out: *mut AuroraOut) {
    // SAFETY: caller holds `out->lock`.
    unsafe {
        if (*out).waited {
            (*out).waited = false;
            AURORA_OUT_WAITERS.fetch_sub(1, Ordering::Relaxed);
        }
        if (*out).compute_waited {
            (*out).compute_waited = false;
            AURORA_OUT_COMPUTE_WAITERS.fetch_sub(1, Ordering::Relaxed);
        }
    }
}

/// # Safety
/// `fence` must be `AuroraOut::base` of a live `AuroraOut`, invoked with `out->lock` held.
unsafe extern "C" fn aurora_out_enable_signaling(fence: *mut bindings::dma_fence) -> bool {
    // SAFETY: `fence` is `AuroraOut::base` and `dma_fence->lock` (`out->lock`) is held.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, base) };
    // The children's callbacks went in with the fence.
    // SAFETY: `fence` is live.
    if unsafe { aurora_out_signaled(fence) } {
        return false;
    }
    // SAFETY: `out->lock` is held with IRQs disabled (so preemption is disabled).
    unsafe {
        let chaining = this_cpu_out().map_or(0, |slot| slot.chaining.load(Ordering::Relaxed));
        if (*out).exported && chaining == 0 && !(*out).waited {
            (*out).waited = true;
            AURORA_OUT_WAITERS.fetch_add(1, Ordering::Relaxed);
            AURORA_OUT_WAITS.fetch_add(1, Ordering::Relaxed);
            if (*out).compute_only {
                (*out).compute_waited = true;
                AURORA_OUT_COMPUTE_WAITERS.fetch_add(1, Ordering::Relaxed);
                AURORA_OUT_COMPUTE_WAITS.fetch_add(1, Ordering::Relaxed);
            }
            // Pair with `aurora_shim_clpc_poke_effort()`: order the waiter
            // counter increments before reading `aurora_m5_below_full`.
            core::sync::atomic::fence(Ordering::SeqCst);
            clpc_boost_for_waiter();
        }
    }
    true
}

/// # Safety
/// `fence` must be `AuroraOut::base` invoked on the final `dma_fence_put`.
unsafe extern "C" fn aurora_out_release(fence: *mut bindings::dma_fence) {
    // SAFETY: `fence` is `AuroraOut::base`.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, base) };
    // SAFETY: last reference to `out`; release any waiter state and remaining children.
    unsafe {
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        aurora_out_unwait_locked(out);
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);

        for i in 0..AURORA_OUT_CHILDREN {
            bindings::dma_fence_put((*out).children[i]);
        }
        bindings::dma_fence_free(fence);
    }
}

static AURORA_OUT_OPS: bindings::dma_fence_ops = bindings::dma_fence_ops {
    get_driver_name: Some(aurora_driver_name),
    get_timeline_name: Some(aurora_out_timeline_name),
    enable_signaling: Some(aurora_out_enable_signaling),
    signaled: Some(aurora_out_signaled),
    wait: None,
    release: Some(aurora_out_release),
    set_deadline: None,
};

/// # Safety
/// `dma_fence_ops::get_timeline_name` callback; `_fence` is a valid `dma_fence` pointer.
unsafe extern "C" fn aurora_out_published_name(_fence: *mut bindings::dma_fence) -> *const c_char {
    c"aurora-publish".as_char_ptr()
}

/// The published fence holds a reference on its output fence, which embeds it.
///
/// # Safety
/// `fence` must be `AuroraOut::published` invoked on its final `dma_fence_put`.
unsafe extern "C" fn aurora_out_published_release(fence: *mut bindings::dma_fence) {
    // SAFETY: `fence` is `AuroraOut::published`.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, published) };
    // SAFETY: drops the reference taken in `out_keep_lanes`.
    unsafe { bindings::dma_fence_put(&raw mut (*out).base) };
}

static AURORA_OUT_PUBLISHED_OPS: bindings::dma_fence_ops = bindings::dma_fence_ops {
    get_driver_name: Some(aurora_driver_name),
    get_timeline_name: Some(aurora_out_published_name),
    enable_signaling: None,
    signaled: None,
    wait: None,
    release: Some(aurora_out_published_release),
    set_deadline: None,
};

/// Signal `out`, whose children all ended, and put the reference completing it held.
///
/// A signalled output fence needs its children no more. Put them here and not when it is
/// released: a child can be an output fence too, and releasing one inside the release of
/// another nests on the stack. Each output fence completes after its children, so none of
/// them has children of its own left here.
///
/// # Safety
/// Caller transfers one owned reference on `out->base` for completion.
unsafe fn aurora_out_complete(out: *mut AuroraOut) {
    let mut children = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_OUT_CHILDREN];
    // SAFETY: caller holds the completion reference on `out->base`.
    unsafe {
        fence_error_cmpxchg(&raw mut (*out).base, AURORA_OUT_NO_ERROR, 0);
        bindings::dma_fence_signal(&raw mut (*out).base);
        // `aurora_out_expand()` takes its references under the lock.
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        aurora_out_unwait_locked(out);
        for (dst, slot) in children.iter_mut().zip((*out).children.iter_mut()) {
            *dst = *slot;
            *slot = core::ptr::null_mut();
        }
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);
        for &child in &children {
            bindings::dma_fence_put(child);
        }
        bindings::dma_fence_put(&raw mut (*out).base);
    }
}

/// # Safety
/// `work` must be `AuroraOut::work` queued with an owned reference on `out->base`.
unsafe extern "C" fn aurora_out_work(work: *mut bindings::irq_work) {
    // SAFETY: `work` is `AuroraOut::work`.
    let out = unsafe { kernel::container_of!(work, AuroraOut, work) };
    // SAFETY: `aurora_out_arrived()` took a reference before queuing `work`.
    unsafe { aurora_out_complete(out) };
}

/// A child of `out` ended with `error`. The last one queues its completion.
///
/// # Safety
/// Caller holds a live reference to `out->base` for the duration of this call.
unsafe fn aurora_out_arrived(out: *mut AuroraOut, error: i32) {
    // SAFETY: caller holds a reference to `out->base`.
    unsafe {
        if error < 0 {
            fence_error_cmpxchg(&raw mut (*out).base, AURORA_OUT_NO_ERROR, error);
        }
        if (*out).pending.fetch_sub(1, Ordering::AcqRel) != 1 {
            return;
        }
        bindings::dma_fence_get(&raw mut (*out).base);
        bindings::preempt_disable();
        let ready = this_cpu_out()
            .map_or(core::ptr::null_mut(), |slot| slot.active.load(Ordering::Relaxed));
        // Pairs with the `Release` compiler fence in `signal_draining_raw()` before
        // accessing `ready->first` from a same-CPU hard-IRQ handler.
        core::sync::atomic::compiler_fence(Ordering::Acquire);
        if !ready.is_null() {
            (*ready).add(&raw mut (*out).ready);
        }
        bindings::preempt_enable();
        // No completion pass runs here to complete it.
        if ready.is_null() {
            bindings::irq_work_queue(&raw mut (*out).work);
        }
    }
}

/// # Safety
/// `child` is the signalled child fence; `cb` is `AuroraOutCb::cb` holding a ref on `out->base`.
unsafe extern "C" fn aurora_out_callback(
    child: *mut bindings::dma_fence,
    cb: *mut bindings::dma_fence_cb,
) {
    // SAFETY: `cb` is `AuroraOutCb::cb`, initialized in `out_resolve`.
    let out = unsafe { (*kernel::container_of!(cb, AuroraOutCb, cb)).out };
    // SAFETY: `out_resolve` took a reference on `out->base` for this callback.
    unsafe {
        aurora_out_arrived(out, (*child).error);
        bindings::dma_fence_put(&raw mut (*out).base);
    }
}

/// # Safety
/// `prealloc` must be a valid, unarmed `AuroraOut` with initialized `lock` and `work`.
unsafe fn out_init_raw(prealloc: *mut AuroraOut, error: c_int) -> *mut bindings::dma_fence {
    // SAFETY: `prealloc` is a newly allocated, unarmed `AuroraOut` with initialized `lock`/`work`.
    unsafe {
        bindings::dma_fence_init(
            &raw mut (*prealloc).base,
            &raw const AURORA_OUT_OPS,
            &raw mut (*prealloc).lock,
            bindings::dma_fence_context_alloc(1),
            1,
        );
        (*prealloc).base.error = if error != 0 {
            error
        } else {
            AURORA_OUT_NO_ERROR
        };
        (*prealloc).kept = false;
        (*prealloc).resolved = false;
        (*prealloc).exported = false;
        (*prealloc).compute_only = false;
        (*prealloc).waited = false;
        (*prealloc).compute_waited = false;
        (*prealloc).backlog = 0;
        (*prealloc).backlog_lanes = 0;
        (*prealloc).backlog_seq = 0;
        // The guard keeps it pending until it is resolved.
        (*prealloc).pending.store(1, Ordering::Relaxed);
        &raw mut (*prealloc).base
    }
}

/// # Safety
/// `f` must be null or a live referenced `bindings::dma_fence`.
unsafe fn aurora_out_collect_nonexported(
    f: *mut bindings::dma_fence,
    dst: &mut [*mut bindings::dma_fence; AURORA_OUT_CHILDREN],
    n: &mut usize,
    reserve: usize,
    err_out: &mut i32,
    depth: u32,
) {
    if f.is_null() || reserve >= AURORA_OUT_CHILDREN {
        return;
    }
    let limit = AURORA_OUT_CHILDREN - reserve;
    if *n >= limit {
        return;
    }
    // SAFETY: `f` is a live referenced fence.
    if depth < 4 && unsafe { is_aurora_out(f) } {
        // SAFETY: `f` has `AURORA_OUT_OPS` and is `AuroraOut::base`.
        let sub = unsafe { kernel::container_of!(f, AuroraOut, base) };
        let mut sub_ch = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_OUT_CHILDREN];
        let mut sub_n = 0usize;
        let mut unwrap = false;
        let mut sub_err = 0i32;

        // SAFETY: `sub->lock` is initialized and `sub` is live.
        unsafe {
            let flags = bindings::spin_lock_irqsave(&raw mut (*sub).lock);
            if (*sub).exported && (*sub).resolved {
                unwrap = true;
                sub_err = fence_error_read(&raw const (*sub).base);
                for &child in &(*sub).children {
                    if !child.is_null() {
                        bindings::dma_fence_get(child);
                        sub_ch[sub_n] = child;
                        sub_n += 1;
                    }
                }
            }
            bindings::spin_unlock_irqrestore(&raw mut (*sub).lock, flags);
        }

        if unwrap {
            if sub_err < 0 && *err_out >= 0 {
                *err_out = sub_err;
            }
            if *n + sub_n <= limit {
                for (i, &child) in sub_ch.iter().enumerate().take(sub_n) {
                    let rem = reserve + (sub_n - 1 - i);
                    // SAFETY: `child` holds a reference taken above.
                    unsafe {
                        aurora_out_collect_nonexported(child, dst, n, rem, err_out, depth + 1);
                        bindings::dma_fence_put(child);
                    }
                }
                return;
            }
            for &child in &sub_ch[..sub_n] {
                // SAFETY: releases the reference taken above.
                unsafe { bindings::dma_fence_put(child) };
            }
        }
    }
    // SAFETY: `f` is live and `*n < limit <= AURORA_OUT_CHILDREN`.
    unsafe { bindings::dma_fence_get(f) };
    dst[*n] = f;
    *n += 1;
}

/// # Safety
/// `fence` must be an unresolved `AuroraOut::base` and every non-null element of `in_fences` live.
unsafe fn out_resolve_raw(
    fence: *mut bindings::dma_fence,
    in_fences: &[*mut bindings::dma_fence],
    error: c_int,
) {
    // SAFETY: `fence` is `AuroraOut::base` from `OutFence::defer`/`out_init_raw`.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, base) };
    let mut non_null = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_OUT_CHILDREN];
    let mut resolved = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_OUT_CHILDREN];
    let mut valid = 0usize;
    let mut n = 0usize;
    let mut eff_err = error;

    // Unwrap exported `AuroraOut` inputs to their non-exported children
    // before locking `out->lock`, so internal scope chaining never sets
    // `DMA_FENCE_FLAG_ENABLE_SIGNAL_BIT` on an exported fence. Reserve one
    // slot per remaining sibling input so unwrapping can never drop a
    // sibling fence when `AURORA_OUT_CHILDREN` fills up.
    for &f in in_fences {
        if valid >= AURORA_OUT_CHILDREN {
            break;
        }
        if !f.is_null() {
            non_null[valid] = f;
            valid += 1;
        }
    }
    for (i, &f) in non_null.iter().enumerate().take(valid) {
        // SAFETY: caller passes live referenced input fences.
        unsafe {
            aurora_out_collect_nonexported(f, &mut resolved, &mut n, valid - 1 - i, &mut eff_err, 0);
        }
    }

    // SAFETY: `out` is live and resolved once.
    unsafe {
        if eff_err < 0 {
            fence_error_cmpxchg(&raw mut (*out).base, AURORA_OUT_NO_ERROR, eff_err);
        }
        // `aurora_out_expand()` reads them under the lock.
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        for (dst, &src) in (*out).children.iter_mut().zip(resolved.iter()).take(n) {
            *dst = src;
        }
        (*out).resolved = true;
        let kept = (*out).kept;
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);

        // Its children are set: a waiter on the published fence finds them.
        if kept {
            if eff_err < 0 {
                bindings::dma_fence_set_error(&raw mut (*out).published, eff_err);
            }
            bindings::dma_fence_signal(&raw mut (*out).published);
            bindings::dma_fence_put(&raw mut (*out).published);
        }

        (*out).pending.fetch_add(n as i32, Ordering::Relaxed);
        bindings::preempt_disable();
        let slot = this_cpu_out();
        if let Some(slot) = slot {
            slot.chaining.fetch_add(1, Ordering::Relaxed);
        }
        for i in 0..n {
            (*out).cbs[i].out = out;
            bindings::dma_fence_get(&raw mut (*out).base);
            let child = (*out).children[i];
            if bindings::dma_fence_add_callback(
                child,
                &raw mut (*out).cbs[i].cb,
                Some(aurora_out_callback),
            ) != 0
            {
                aurora_out_arrived(out, (*child).error);
                bindings::dma_fence_put(&raw mut (*out).base);
            }
        }
        if let Some(slot) = slot {
            slot.chaining.fetch_sub(1, Ordering::Relaxed);
        }
        bindings::preempt_enable();

        if (*out).pending.fetch_sub(1, Ordering::AcqRel) == 1 {
            // Every child had ended: nothing else completes it.
            bindings::dma_fence_get(&raw mut (*out).base);
            aurora_out_complete(out);
        }
    }
}

pub(crate) struct OutFence(NonNull<AuroraOut>);

// SAFETY: an unarmed output fence is plain kmalloc memory owned by this handle.
unsafe impl Send for OutFence {}

impl OutFence {
    pub(crate) fn new() -> Option<Self> {
        if !ensure_out_percpu() {
            return None;
        }
        let out = kzalloc_raw::<AuroraOut>(GFP_KERNEL);
        let nn = NonNull::new(out)?;
        // SAFETY: `out` is a freshly allocated, zeroed `AuroraOut`.
        unsafe {
            spin_lock_init(&raw mut (*out).lock, c"aurora_out->lock", static_lock_class!());
            bindings::init_irq_work(&raw mut (*out).work, Some(aurora_out_work));
        }
        Some(Self(nn))
    }

    pub(crate) fn into_raw(self) -> *mut c_void {
        let p = self.0.as_ptr().cast();
        core::mem::forget(self);
        p
    }

    /// # Safety
    /// `p` came from `into_raw` and is not owned by anything else.
    pub(crate) unsafe fn from_raw(p: *mut c_void) -> Option<Self> {
        NonNull::new(p.cast::<AuroraOut>()).map(Self)
    }

    pub(crate) fn arm(self, fences: &[*mut bindings::dma_fence], error: Option<Error>) -> Fence {
        let out = self.into_raw().cast::<AuroraOut>();
        let error = error.map_or(0, |e| e.to_errno());
        // SAFETY: `out` is an unarmed `AuroraOut` whose ownership moves into the returned `Fence`.
        unsafe {
            let fence = out_init_raw(out, error);
            out_resolve_raw(fence, fences, 0);
            Fence::from_raw(fence)
        }
    }

    pub(crate) fn arm_exported(
        self,
        fences: &[*mut bindings::dma_fence],
        error: Option<Error>,
        compute_only: bool,
    ) -> Fence {
        let out = self.into_raw().cast::<AuroraOut>();
        let error = error.map_or(0, |e| e.to_errno());
        // SAFETY: `out` is an unarmed `AuroraOut` whose ownership moves into the returned `Fence`.
        unsafe {
            let fence = out_init_raw(out, error);
            (*out).exported = true;
            (*out).compute_only = compute_only;
            out_resolve_raw(fence, fences, 0);
            Fence::from_raw(fence)
        }
    }

    pub(crate) fn defer(self) -> Fence {
        let out = self.into_raw().cast::<AuroraOut>();
        // SAFETY: `out` is an unarmed `AuroraOut` whose ownership moves into the returned `Fence`.
        unsafe { Fence::from_raw(out_init_raw(out, 0)) }
    }
}

impl Drop for OutFence {
    fn drop(&mut self) {
        // SAFETY: an unarmed output fence owned exclusively by this handle.
        unsafe { bindings::kfree(self.0.as_ptr().cast()) };
    }
}

pub(crate) fn out_mark_exported(fence: &Fence, compute_only: bool) {
    let raw = RawDmaFence::raw(fence);
    if raw.is_null() {
        return;
    }
    // SAFETY: `raw` is a live `dma_fence` reference.
    if !unsafe { is_aurora_out(raw) } {
        return;
    }
    // SAFETY: `raw` has `AURORA_OUT_OPS` and is `AuroraOut::base`.
    let out = unsafe { kernel::container_of!(raw, AuroraOut, base) };
    // SAFETY: `out->lock` is initialized and `out` is live.
    unsafe {
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        (*out).exported = true;
        (*out).compute_only = compute_only;
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);
    }
}

pub(crate) fn out_waiters() -> (u32, u64) {
    let waiters = AURORA_OUT_WAITERS.load(Ordering::Acquire).max(0) as u32;
    let waits = AURORA_OUT_WAITS.load(Ordering::Acquire) as u64;
    (waiters, waits)
}

pub(crate) fn out_compute_waiters() -> (u32, u64) {
    let waiters = AURORA_OUT_COMPUTE_WAITERS.load(Ordering::Acquire).max(0) as u32;
    let waits = AURORA_OUT_COMPUTE_WAITS.load(Ordering::Acquire) as u64;
    (waiters, waits)
}

pub(crate) fn out_resolve(fence: &Fence, fences: &[*mut bindings::dma_fence], error: Option<Error>) {
    let error = error.map_or(0, |e| e.to_errno());
    // SAFETY: `fence` came from `OutFence::defer` and is resolved once.
    unsafe { out_resolve_raw(RawDmaFence::raw(fence), fences, error) };
}

#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn out_keep(fence: &Fence, vm: u32, backlog: u64, seq: u64) {
    out_keep_lanes(fence, vm, backlog, 0, seq);
}

pub(crate) fn out_keep_lanes(fence: &Fence, vm: u32, backlog: u64, lanes: u8, seq: u64) {
    let raw = RawDmaFence::raw(fence);
    // SAFETY: `fence` came from `OutFence::defer` and is not resolved yet.
    let out = unsafe { kernel::container_of!(raw, AuroraOut, base) };
    // SAFETY: initializes `out->published` once before `out_resolve`.
    unsafe {
        bindings::dma_fence_init(
            &raw mut (*out).published,
            &raw const AURORA_OUT_PUBLISHED_OPS,
            &raw mut (*out).lock,
            bindings::dma_fence_context_alloc(1),
            1,
        );
        // Put by the published fence's release.
        bindings::dma_fence_get(&raw mut (*out).base);
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        (*out).published_vm = vm;
        (*out).backlog = backlog;
        (*out).backlog_lanes = lanes & 0x3;
        (*out).backlog_seq = seq;
        (*out).kept = true;
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);
    }
}

pub(crate) fn out_published(fence: &Fence, vm: u32) -> Option<Fence> {
    let raw = RawDmaFence::raw(fence);
    // SAFETY: `raw` is a live `dma_fence` reference.
    if !unsafe { is_aurora_out(raw) } {
        return None;
    }
    // SAFETY: `raw` has `AURORA_OUT_OPS` and is `AuroraOut::base`.
    let out = unsafe { kernel::container_of!(raw, AuroraOut, base) };
    let mut p = core::ptr::null_mut::<bindings::dma_fence>();
    // SAFETY: `out->lock` is initialized and `out` is live.
    unsafe {
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        if (*out).kept && !(*out).resolved && (*out).published_vm == vm {
            p = &raw mut (*out).published;
            bindings::dma_fence_get(p);
        }
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);
    }
    // SAFETY: a non-null `p` carries a reference taken above.
    (!p.is_null()).then(|| unsafe { Fence::from_raw(p) })
}

/// # Safety
/// Every element of `fences` must be a live, referenced `bindings::dma_fence`.
unsafe fn signal_draining_raw(fences: &[*mut bindings::dma_fence]) {
    let mut ready = LlistHead::new();
    let mut completed = 0usize;

    // SAFETY: disables preemption across per-CPU `active` registration and drain.
    unsafe {
        bindings::preempt_disable();
        let Some(slot) = this_cpu_out() else {
            for &f in fences {
                bindings::dma_fence_signal(f);
            }
            bindings::preempt_enable();
            return;
        };
        if !slot.active.load(Ordering::Relaxed).is_null() {
            for &f in fences {
                bindings::dma_fence_signal(f);
            }
            bindings::preempt_enable();
            return;
        }
        // Order `ready.first = null` initialization before publishing `&raw mut ready` to
        // a same-CPU hard-IRQ running `aurora_out_arrived()`.
        core::sync::atomic::compiler_fence(Ordering::Release);
        slot.active.store(&raw mut ready, Ordering::Relaxed);
        // Prevent LTO from reordering the `slot.active` publish past `dma_fence_signal()`.
        core::sync::atomic::compiler_fence(Ordering::SeqCst);
        for &f in fences {
            bindings::dma_fence_signal(f);
        }
        loop {
            // An interrupt must not add to the list after its last empty check.
            let flags = bindings::local_irq_save();
            let nodes = ready.del_all();
            if nodes.is_null() {
                slot.active.store(core::ptr::null_mut(), Ordering::Relaxed);
            }
            bindings::local_irq_restore(flags);
            if nodes.is_null() {
                break;
            }
            let mut node = nodes;
            while !node.is_null() {
                let next = (*node).next;
                let out = kernel::container_of!(node, AuroraOut, ready);
                if completed == AURORA_OUT_BATCH {
                    bindings::irq_work_queue(&raw mut (*out).work);
                } else {
                    aurora_out_complete(out);
                    completed += 1;
                }
                node = next;
            }
        }
        bindings::preempt_enable();
    }
}

pub(crate) fn signal_draining(fences: &mut [Option<Fence>]) {
    let mut raw = [core::ptr::null_mut::<bindings::dma_fence>(); 64];
    for chunk in fences.chunks_mut(raw.len()) {
        let mut n = 0usize;
        for f in chunk.iter().flatten() {
            raw[n] = RawDmaFence::raw(f);
            n += 1;
        }
        // SAFETY: each of the `n` pointers is a fence `chunk` holds a reference to.
        unsafe { signal_draining_raw(&raw[..n]) };
        for f in chunk.iter_mut() {
            drop(f.take());
        }
    }
}

/// # Safety
/// `head` must point to valid `bindings::list_head` storage.
#[inline]
unsafe fn list_init(head: *mut bindings::list_head) {
    // SAFETY: `head` points to a valid `list_head`.
    unsafe {
        (*head).next = head;
        (*head).prev = head;
    }
}

/// # Safety
/// `head` must point to an initialized `bindings::list_head`.
#[inline]
unsafe fn list_empty(head: *const bindings::list_head) -> bool {
    // SAFETY: `head` is an initialized `list_head`.
    unsafe { (*head).next == head.cast_mut() }
}

/// # Safety
/// `new` must be unlinked and `head` must be an initialized circular `list_head`.
#[inline]
unsafe fn list_add_tail(new: *mut bindings::list_head, head: *mut bindings::list_head) {
    // SAFETY: `new` is unlinked and `head` is an initialized circular list.
    unsafe {
        let prev = (*head).prev;
        (*head).prev = new;
        (*new).next = head;
        (*new).prev = prev;
        (*prev).next = new;
    }
}

/// # Safety
/// `entry` must currently be linked in a circular `list_head` list.
#[inline]
unsafe fn list_del(entry: *mut bindings::list_head) {
    // SAFETY: `entry` is linked in a circular list.
    unsafe {
        let prev = (*entry).prev;
        let next = (*entry).next;
        (*next).prev = prev;
        (*prev).next = next;
        (*entry).next = core::ptr::null_mut();
        (*entry).prev = core::ptr::null_mut();
    }
}

/// # Safety
/// `entry` must be linked in a list and `head` must be an initialized circular `list_head`.
#[inline]
unsafe fn list_move_tail(entry: *mut bindings::list_head, head: *mut bindings::list_head) {
    // SAFETY: `entry` is linked and `head` is initialized.
    unsafe {
        list_del(entry);
        list_add_tail(entry, head);
    }
}

/// # Safety
/// `fence` must be null or a live `bindings::dma_fence`.
#[inline]
unsafe fn to_dma_fence_chain(fence: *mut bindings::dma_fence) -> *mut bindings::dma_fence_chain {
    // SAFETY: `fence` is null or a live `dma_fence`.
    if fence.is_null() || !unsafe { bindings::dma_fence_is_chain(fence) } {
        return core::ptr::null_mut();
    }
    // SAFETY: `fence` has `dma_fence_chain_ops`, so it is `dma_fence_chain::base`.
    unsafe { kernel::container_of!(fence, bindings::dma_fence_chain, base) }
}

/// Periodic fallback interval for walking `inner_chain` when no Aurora node has
/// completed yet (e.g. an external non-Aurora prev fence signaled). Normal
/// completions advance `done_seq` and trigger GC on the very next arm.
const AURORA_TIMELINE_GC_INTERVAL: u32 = 32;

#[repr(C)]
struct AuroraTimeline {
    lock: bindings::spinlock_t,
    refcount: bindings::refcount_t,
    completed_ptr: *mut u64,
    completed: u64,
    done_seq: u64,
    last_gc_seq: u64,
    arms_since_gc: u32,
    last_chain: *mut bindings::dma_fence,
    // Non-exported mirror chain of inner hardware fences for scope chaining.
    inner_chain: *mut bindings::dma_fence,
    pending: bindings::list_head,
}

#[repr(C)]
struct AuroraTimelineNode {
    link: bindings::list_head,
    cb: bindings::dma_fence_cb,
    prev_cb: bindings::dma_fence_cb,
    prev_fence: *mut bindings::dma_fence,
    inner_chain_node: *mut bindings::dma_fence_chain,
    tl: *mut AuroraTimeline,
    point: u64,
    remaining: AtomicI32,
    done: bool,
}

/// # Safety
/// Caller transfers one owned reference count on `tl`.
#[inline]
unsafe fn timeline_put(tl: *mut AuroraTimeline) {
    // SAFETY: caller owns one refcount on `tl`.
    if unsafe { bindings::refcount_dec_and_test(&raw mut (*tl).refcount) } {
        // SAFETY: last reference dropped; release remaining chains and free `tl`.
        unsafe {
            bindings::dma_fence_put((*tl).last_chain);
            bindings::dma_fence_put((*tl).inner_chain);
            bindings::kfree(tl.cast());
        }
    }
}

/// # Safety
/// `node` must be null or an exclusively owned, unarmed `AuroraTimelineNode`.
#[inline]
unsafe fn timeline_node_free_raw(node: *mut AuroraTimelineNode) {
    if node.is_null() {
        return;
    }
    // SAFETY: unarmed node owned exclusively by caller.
    unsafe {
        bindings::dma_fence_chain_free((*node).inner_chain_node);
        bindings::kfree(node.cast());
    }
}

/// # Safety
/// `node` must be an armed `AuroraTimelineNode` whose final dependency just completed.
unsafe fn timeline_mark_done(node: *mut AuroraTimelineNode) {
    // SAFETY: `node` holds a reference on `node->tl` until freed below.
    let tl = unsafe { (*node).tl };
    let mut freed = bindings::list_head {
        next: core::ptr::null_mut(),
        prev: core::ptr::null_mut(),
    };
    // SAFETY: initializes local stack list head `freed`.
    unsafe { list_init(&raw mut freed) };

    // SAFETY: `tl->lock` is initialized and `tl` is live via `node`'s refcount.
    unsafe {
        let flags = bindings::spin_lock_irqsave(&raw mut (*tl).lock);
        (*node).done = true;
        (*tl).done_seq = (*tl).done_seq.wrapping_add(1);
        let head = &raw mut (*tl).pending;
        let mut cur = (*head).next;
        while cur != head {
            let next = (*cur).next;
            let cur_node = kernel::container_of!(cur, AuroraTimelineNode, link);
            if !(*cur_node).done {
                break;
            }
            if (*cur_node).point > (*tl).completed {
                (*tl).completed = (*cur_node).point;
            }
            list_move_tail(cur, &raw mut freed);
            cur = next;
        }
        if !(*tl).completed_ptr.is_null() {
            AtomicU64::from_ptr((*tl).completed_ptr).store((*tl).completed, Ordering::Release);
        }
        bindings::spin_unlock_irqrestore(&raw mut (*tl).lock, flags);

        let fhead = &raw mut freed;
        let mut cur = (*fhead).next;
        while cur != fhead {
            let next = (*cur).next;
            let cur_node = kernel::container_of!(cur, AuroraTimelineNode, link);
            list_del(cur);
            bindings::dma_fence_put((*cur_node).prev_fence);
            bindings::kfree(cur_node.cast());
            timeline_put(tl);
            cur = next;
        }
    }
}

/// # Safety
/// `node` must be an armed `AuroraTimelineNode` with a live `remaining` count.
#[inline]
unsafe fn timeline_part_done(node: *mut AuroraTimelineNode) {
    // SAFETY: `node` stays live until the last `remaining` decrements to 0.
    if unsafe { (*node).remaining.fetch_sub(1, Ordering::AcqRel) } == 1 {
        // SAFETY: this was the final callback/completion for `node`.
        unsafe { timeline_mark_done(node) };
    }
}

/// # Safety
/// `cb` must be the embedded `AuroraTimelineNode::cb` field of an armed node.
unsafe extern "C" fn aurora_timeline_cb(
    _fence: *mut bindings::dma_fence,
    cb: *mut bindings::dma_fence_cb,
) {
    // SAFETY: `cb` is `AuroraTimelineNode::cb`.
    let node = unsafe { kernel::container_of!(cb, AuroraTimelineNode, cb) };
    // SAFETY: `node` is armed and live.
    unsafe { timeline_part_done(node) };
}

/// # Safety
/// `cb` must be the embedded `AuroraTimelineNode::prev_cb` field of an armed node.
unsafe extern "C" fn aurora_timeline_prev_cb(
    _fence: *mut bindings::dma_fence,
    cb: *mut bindings::dma_fence_cb,
) {
    // SAFETY: `cb` is `AuroraTimelineNode::prev_cb`.
    let node = unsafe { kernel::container_of!(cb, AuroraTimelineNode, prev_cb) };
    // SAFETY: `node` is armed and live.
    unsafe { timeline_part_done(node) };
}

/// # Safety
/// `tl` is null or live; ownership of `node`, `prev`, and `chain_ref` transfers here; `fence` is live.
unsafe fn timeline_arm_inner(
    tl: *mut AuroraTimeline,
    node: *mut AuroraTimelineNode,
    fence: *mut bindings::dma_fence,
    prev: *mut bindings::dma_fence,
    chain_ref: *mut bindings::dma_fence,
    point: u64,
) {
    if tl.is_null() || node.is_null() || fence.is_null() || point == 0 {
        // SAFETY: releases any owned arguments on early abort.
        unsafe {
            bindings::dma_fence_put(prev);
            bindings::dma_fence_put(chain_ref);
            timeline_node_free_raw(node);
        }
        return;
    }

    let mut drop_prev: *mut bindings::dma_fence = core::ptr::null_mut();
    let mut arm_prev: *mut bindings::dma_fence = core::ptr::null_mut();
    let mut drop_ic: *mut bindings::dma_fence_chain = core::ptr::null_mut();
    let mut do_gc = false;

    // SAFETY: `tl` and `node` are valid; `fence` is live; `prev`/`chain_ref` are owned refs.
    unsafe {
        (*node).tl = tl;
        (*node).point = point;
        (*node).done = false;
        (*node).prev_fence = core::ptr::null_mut();

        let flags = bindings::spin_lock_irqsave(&raw mut (*tl).lock);
        let stale = point <= (*tl).completed
            || (!list_empty(&raw const (*tl).pending) && {
                let last = kernel::container_of!((*tl).pending.prev, AuroraTimelineNode, link);
                point <= (*last).point
            });
        if stale {
            bindings::spin_unlock_irqrestore(&raw mut (*tl).lock, flags);
            bindings::dma_fence_put(prev);
            bindings::dma_fence_put(chain_ref);
            timeline_node_free_raw(node);
            return;
        }

        if !prev.is_null() && prev != (*tl).last_chain {
            arm_prev = prev;
            (*node).prev_fence = prev;
            (*node).remaining.store(2, Ordering::Relaxed);
        } else {
            drop_prev = prev;
            (*node).remaining.store(1, Ordering::Relaxed);
        }

        let old_inner = (*tl).inner_chain;
        if !chain_ref.is_null() && !(*node).inner_chain_node.is_null() {
            let ic = (*node).inner_chain_node;
            (*node).inner_chain_node = core::ptr::null_mut();
            let prev_inner = if !prev.is_null() && prev == (*tl).last_chain && !old_inner.is_null()
            {
                bindings::dma_fence_get(old_inner);
                old_inner
            } else if !prev.is_null() {
                bindings::dma_fence_get(prev);
                prev
            } else {
                core::ptr::null_mut()
            };
            bindings::dma_fence_get(fence);
            bindings::dma_fence_chain_init(ic, prev_inner, fence, point);
            (*tl).inner_chain = &raw mut (*ic).base;
        } else {
            drop_ic = (*node).inner_chain_node;
            (*node).inner_chain_node = core::ptr::null_mut();
            (*tl).inner_chain = core::ptr::null_mut();
        }

        let old_chain = (*tl).last_chain;
        (*tl).last_chain = chain_ref;
        if !old_inner.is_null() {
            let mut gc_due = (*tl).done_seq != (*tl).last_gc_seq;
            if !gc_due {
                (*tl).arms_since_gc = (*tl).arms_since_gc.wrapping_add(1);
                gc_due = (*tl).arms_since_gc >= AURORA_TIMELINE_GC_INTERVAL;
            }
            if gc_due {
                (*tl).last_gc_seq = (*tl).done_seq;
                (*tl).arms_since_gc = 0;
                do_gc = true;
            }
        }
        bindings::refcount_inc(&raw mut (*tl).refcount);
        list_add_tail(&raw mut (*node).link, &raw mut (*tl).pending);
        bindings::spin_unlock_irqrestore(&raw mut (*tl).lock, flags);

        if do_gc {
            // Walk the chain once to trigger garbage collection.
            bindings::dma_fence_get(old_inner);
            let mut iter = old_inner;
            while !iter.is_null() {
                iter = bindings::dma_fence_chain_walk(iter);
            }
        }

        bindings::dma_fence_put(old_chain);
        bindings::dma_fence_put(old_inner);
        bindings::dma_fence_put(drop_prev);
        bindings::dma_fence_chain_free(drop_ic);

        if !arm_prev.is_null() {
            bindings::preempt_disable();
            let slot = this_cpu_out();
            if let Some(slot) = slot {
                slot.chaining.fetch_add(1, Ordering::Relaxed);
            }
            let done = bindings::dma_fence_add_callback(
                arm_prev,
                &raw mut (*node).prev_cb,
                Some(aurora_timeline_prev_cb),
            ) != 0;
            if let Some(slot) = slot {
                slot.chaining.fetch_sub(1, Ordering::Relaxed);
            }
            bindings::preempt_enable();
            if done {
                timeline_part_done(node);
            }
        }

        if bindings::dma_fence_add_callback(fence, &raw mut (*node).cb, Some(aurora_timeline_cb))
            != 0
        {
            timeline_part_done(node);
        }
    }
}

pub(crate) struct TimelineNode(NonNull<AuroraTimelineNode>);

// SAFETY: an unarmed node is plain kmalloc memory owned by this handle.
unsafe impl Send for TimelineNode {}

impl TimelineNode {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn new() -> Option<Self> {
        Self::new_opt(true)
    }

    /// Only [`ProgressTimeline::scope_prev`] callers need `inner_chain_node`; passing `false`
    /// leaves `tl->inner_chain` null so `scope_prev()` safely returns `None` and callers fall back.
    pub(crate) fn new_opt(inner_chain: bool) -> Option<Self> {
        let node = kzalloc_raw::<AuroraTimelineNode>(GFP_KERNEL);
        let nn = NonNull::new(node)?;
        if inner_chain {
            // SAFETY: allocates a standalone `dma_fence_chain` node for the inner mirror chain.
            let ic = unsafe { bindings::dma_fence_chain_alloc() };
            if ic.is_null() {
                // SAFETY: `node` was not published.
                unsafe { bindings::kfree(node.cast()) };
                return None;
            }
            // SAFETY: `node` is exclusively owned.
            unsafe { (*node).inner_chain_node = ic };
        }
        Some(Self(nn))
    }
}

impl Drop for TimelineNode {
    fn drop(&mut self) {
        // SAFETY: unarmed node owned exclusively by this handle.
        unsafe { timeline_node_free_raw(self.0.as_ptr()) };
    }
}

pub(crate) struct ProgressTimeline(AtomicPtr<AuroraTimeline>);

// SAFETY: `ProgressTimeline` synchronizes all mutable state with `AuroraTimeline::lock` and atomics.
unsafe impl Send for ProgressTimeline {}
// SAFETY: `ProgressTimeline` synchronizes all mutable state with `AuroraTimeline::lock` and atomics.
unsafe impl Sync for ProgressTimeline {}

impl ProgressTimeline {
    /// # Safety
    /// `completed_ptr` must remain valid until [`Self::detach`] or [`Drop`] completes.
    pub(crate) unsafe fn new(completed_ptr: *mut u64) -> Option<Self> {
        if !ensure_out_percpu() {
            return None;
        }
        let tl = kzalloc_raw::<AuroraTimeline>(GFP_KERNEL);
        if tl.is_null() {
            return None;
        }
        // SAFETY: initializes freshly allocated `AuroraTimeline`.
        unsafe {
            spin_lock_init(
                &raw mut (*tl).lock,
                c"aurora_timeline->lock",
                static_lock_class!(),
            );
            bindings::refcount_set(&raw mut (*tl).refcount, 1);
            (*tl).completed_ptr = completed_ptr;
            list_init(&raw mut (*tl).pending);
        }
        Some(Self(AtomicPtr::new(tl)))
    }

    pub(crate) fn arm_syncobj(
        &self,
        node: TimelineNode,
        obj: &SyncObj,
        chain_fence: &Fence,
        cb_fence: &Fence,
        point: u64,
    ) {
        let tl = self.0.load(Ordering::Acquire);
        if tl.is_null() {
            return;
        }
        let raw_node = node.0.as_ptr();
        core::mem::forget(node);
        let raw_chain_fence = RawDmaFence::raw(chain_fence);
        let raw_cb_fence = RawDmaFence::raw(cb_fence);

        let mut chain_ref: *mut bindings::dma_fence = core::ptr::null_mut();
        let mut prev: *mut bindings::dma_fence = core::ptr::null_mut();
        // SAFETY: `obj` is a live `drm_syncobj`.
        let head = unsafe { bindings::drm_syncobj_fence_get(obj.as_raw()) };
        if !head.is_null() {
            let mut found = head;
            // SAFETY: `found` holds an owned reference.
            unsafe {
                let c = to_dma_fence_chain(found);
                if !c.is_null() && (*c).base.seqno == point && (*c).fence == raw_chain_fence {
                    chain_ref = found;
                } else if bindings::dma_fence_chain_find_seqno(&raw mut found, point) == 0
                    && !found.is_null()
                {
                    let c = to_dma_fence_chain(found);
                    if !c.is_null() && (*c).base.seqno == point && (*c).fence == raw_chain_fence {
                        chain_ref = found;
                    } else {
                        prev = found;
                    }
                } else {
                    bindings::dma_fence_put(found);
                }
                if !chain_ref.is_null() {
                    let c = to_dma_fence_chain(chain_ref);
                    bindings::rcu_read_lock();
                    prev = bindings::dma_fence_get_rcu_safe(&raw mut (*c).prev);
                    bindings::rcu_read_unlock();
                }
            }
        }

        // SAFETY: `tl` is live until `detach()`, ownership of `raw_node`/`prev`/`chain_ref` transfers.
        unsafe { timeline_arm_inner(tl, raw_node, raw_cb_fence, prev, chain_ref, point) };
    }

    pub(crate) fn scope_prev(&self, prev: &Fence) -> Option<Fence> {
        let tl = self.0.load(Ordering::Acquire);
        let raw_prev = RawDmaFence::raw(prev);
        if tl.is_null() || raw_prev.is_null() {
            return None;
        }
        let mut res: *mut bindings::dma_fence = core::ptr::null_mut();
        // SAFETY: `tl` is live until `detach()` and `tl->lock` is initialized.
        unsafe {
            let flags = bindings::spin_lock_irqsave(&raw mut (*tl).lock);
            if raw_prev == (*tl).last_chain && !(*tl).inner_chain.is_null() {
                res = (*tl).inner_chain;
                bindings::dma_fence_get(res);
            }
            bindings::spin_unlock_irqrestore(&raw mut (*tl).lock, flags);
        }
        // SAFETY: non-null `res` carries an owned reference taken above.
        (!res.is_null()).then(|| unsafe { Fence::from_raw(res) })
    }

    pub(crate) fn detach(&self) {
        let tl = self.0.swap(core::ptr::null_mut(), Ordering::AcqRel);
        if tl.is_null() {
            return;
        }
        // SAFETY: owns the queue's reference to `tl`.
        unsafe {
            let flags = bindings::spin_lock_irqsave(&raw mut (*tl).lock);
            (*tl).completed_ptr = core::ptr::null_mut();
            let old_chain = (*tl).last_chain;
            (*tl).last_chain = core::ptr::null_mut();
            let old_inner = (*tl).inner_chain;
            (*tl).inner_chain = core::ptr::null_mut();
            bindings::spin_unlock_irqrestore(&raw mut (*tl).lock, flags);
            bindings::dma_fence_put(old_chain);
            bindings::dma_fence_put(old_inner);
            timeline_put(tl);
        }
    }
}

impl Drop for ProgressTimeline {
    fn drop(&mut self) {
        self.detach();
    }
}

/// The most leaves `fence_leaves()` returns.
const AURORA_FENCE_LEAVES_MAX: usize = 8;

/// Bounds for iterative nested container unwrapping in `fence_leaves()`.
const AURORA_FENCE_STACK_MAX: usize = 32;
const AURORA_FENCE_OUT_WORK_MAX: usize = 16;
const AURORA_FENCE_OUT_STEPS_MAX: usize = 32;
const AURORA_FENCE_SEEN_MAX: usize = 64;
const AURORA_FENCE_VISITS_MAX: usize = 256;

/// # Safety
/// `fence` must be a live referenced `bindings::dma_fence`.
unsafe fn aurora_out_expand(
    fence: *mut bindings::dma_fence,
    children: &mut [*mut bindings::dma_fence; AURORA_OUT_CHILDREN],
) -> (usize, u64, u8, u64) {
    // SAFETY: `fence` is live.
    if !unsafe { is_aurora_out(fence) } {
        return (0, 0, 0, 0);
    }
    // Set once (`out_resolve`), cleared once it signalled (`aurora_out_complete`).
    // SAFETY: `fence` has `AURORA_OUT_OPS` and is `AuroraOut::base`.
    let out = unsafe { kernel::container_of!(fence, AuroraOut, base) };
    let mut n = 0usize;
    let mut backlog = 0u64;
    let mut lanes = 0u8;
    let mut seq = 0u64;
    // SAFETY: `out->lock` is initialized and `out` is live.
    unsafe {
        let flags = bindings::spin_lock_irqsave(&raw mut (*out).lock);
        for &child in &(*out).children {
            if !child.is_null() {
                bindings::dma_fence_get(child);
                children[n] = child;
                n += 1;
            }
        }
        if (*out).kept && !(*out).resolved {
            backlog = (*out).backlog;
            lanes = (*out).backlog_lanes;
            seq = (*out).backlog_seq;
        }
        bindings::spin_unlock_irqrestore(&raw mut (*out).lock, flags);
    }
    (n, backlog, lanes, seq)
}

/// Returns true when an unresolved kept fence `(qb, lb, sb)` strictly dominates
/// `(qa, la, sa)` in publication order on the same queue backlog.
#[inline]
pub(crate) const fn kept_backlog_dominates(
    qa: u64,
    la: u8,
    sa: u64,
    qb: u64,
    lb: u8,
    sb: u64,
) -> bool {
    if qa == 0 || qa != qb || sb <= sa {
        return false;
    }
    if la == 0 || lb == 0 {
        la == lb
    } else {
        (la & lb) == la
    }
}

/// Returns true when an unresolved two-lane kept fence `(q, 0x3, seq)` is jointly
/// covered by newer single-lane kept fences (0x1 and 0x2) on the same queue.
#[inline]
fn kept_backlog_pair_covered(
    q: u64,
    lanes: u8,
    seq: u64,
    backlog: &[u64],
    bl_lanes: &[u8],
    bl_seq: &[u64],
) -> bool {
    if q == 0 || lanes != 0x3 {
        return false;
    }
    let mut covered = 0u8;
    for ((&bq, &bl), &bs) in backlog.iter().zip(bl_lanes).zip(bl_seq) {
        if bq == q && bl != 0 && bs > seq {
            covered |= bl;
            if covered == 0x3 {
                return true;
            }
        }
    }
    false
}

/// # Safety
/// `chain` must be a live referenced `bindings::dma_fence`.
unsafe fn aurora_fence_seen_chain(
    seen: &mut [*mut bindings::dma_fence; AURORA_FENCE_SEEN_MAX],
    n_seen: &mut usize,
    chain: *mut bindings::dma_fence,
) -> bool {
    for &entry in &seen[..*n_seen] {
        if entry == chain {
            return true;
        }
    }
    if *n_seen < AURORA_FENCE_SEEN_MAX {
        // SAFETY: `chain` is live; `seen` takes a reference released on exit.
        unsafe { bindings::dma_fence_get(chain) };
        seen[*n_seen] = chain;
        *n_seen += 1;
    }
    false
}

/// # Safety
/// `head` must be a live referenced `bindings::dma_fence`.
unsafe fn fence_leaves_raw(
    head: *mut bindings::dma_fence,
    out: &mut [*mut bindings::dma_fence; AURORA_FENCE_LEAVES_MAX],
    mut capacity: usize,
) -> Option<usize> {
    static WARNED: AtomicBool = AtomicBool::new(false);
    if capacity > AURORA_FENCE_LEAVES_MAX {
        if !WARNED.swap(true, Ordering::Relaxed) {
            let _ = kernel::warn_on!(true);
        }
        capacity = AURORA_FENCE_LEAVES_MAX;
    }
    // SAFETY: `head` is live.
    if unsafe { fence_error_read(head) } < 0 {
        return None;
    }

    let mut stack = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_FENCE_STACK_MAX];
    let mut out_work = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_FENCE_OUT_WORK_MAX];
    let mut seen = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_FENCE_SEEN_MAX];
    let mut sub = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_OUT_CHILDREN];
    // The backlog, lane mask, and sequence of each kept output fence in `out`, 0 for others.
    let mut backlog = [0u64; AURORA_FENCE_LEAVES_MAX];
    let mut bl_lanes = [0u8; AURORA_FENCE_LEAVES_MAX];
    let mut seq = [0u64; AURORA_FENCE_LEAVES_MAX];
    let mut sp = 0usize;
    let mut n_seen = 0usize;
    let mut visits = 0usize;
    let mut n = 0usize;

    let cleanup = |stack: &mut [*mut bindings::dma_fence],
                       sp: usize,
                       seen: &mut [*mut bindings::dma_fence],
                       n_seen: usize,
                       out: &mut [*mut bindings::dma_fence],
                       n: usize| {
        for &f in stack[..sp].iter().rev() {
            // SAFETY: releases owned reference.
            unsafe { bindings::dma_fence_put(f) };
        }
        for &f in seen[..n_seen].iter().rev() {
            // SAFETY: releases owned reference.
            unsafe { bindings::dma_fence_put(f) };
        }
        for &f in out[..n].iter().rev() {
            // SAFETY: releases owned reference.
            unsafe { bindings::dma_fence_put(f) };
        }
    };

    // SAFETY: `head` is live; push an owned reference onto `stack`.
    unsafe { bindings::dma_fence_get(head) };
    stack[sp] = head;
    sp += 1;

    while sp > 0 {
        sp -= 1;
        let cur = stack[sp];
        let mut last_chain: *mut bindings::dma_fence = core::ptr::null_mut();
        let mut iter = bindings::dma_fence_unwrap {
            chain: core::ptr::null_mut(),
            array: core::ptr::null_mut(),
            index: 0,
        };

        // SAFETY: `cur` holds an owned reference popped from `stack`.
        if unsafe { fence_error_read(cur) } < 0 {
            // SAFETY: releases `cur`.
            unsafe { bindings::dma_fence_put(cur) };
            cleanup(&mut stack, sp, &mut seen, n_seen, out, n);
            return None;
        }

        // SAFETY: `cur` is live for the duration of the unwrap loop.
        let mut f = unsafe { bindings::dma_fence_unwrap_first(cur, &raw mut iter) };
        while !f.is_null() {
            if !iter.chain.is_null() && iter.chain != last_chain {
                // SAFETY: `iter.chain` is live while `iter` holds it.
                if unsafe { fence_error_read(iter.chain) } < 0 {
                    // SAFETY: releases `iter.chain` and `cur`.
                    unsafe {
                        bindings::dma_fence_put(iter.chain);
                        bindings::dma_fence_put(cur);
                    }
                    cleanup(&mut stack, sp, &mut seen, n_seen, out, n);
                    return None;
                }
                // SAFETY: `iter.chain` is live.
                if unsafe {
                    bindings::dma_fence_is_chain(iter.chain)
                        && aurora_fence_seen_chain(&mut seen, &mut n_seen, iter.chain)
                } {
                    // SAFETY: early break out of `dma_fence_unwrap` drops `iter.chain`.
                    unsafe { bindings::dma_fence_put(iter.chain) };
                    break;
                }
                last_chain = iter.chain;
            }

            visits += 1;
            if visits > AURORA_FENCE_VISITS_MAX {
                // SAFETY: releases `iter.chain` and `cur`.
                unsafe {
                    bindings::dma_fence_put(iter.chain);
                    bindings::dma_fence_put(cur);
                }
                cleanup(&mut stack, sp, &mut seen, n_seen, out, n);
                return None;
            }

            // The signaled callback may itself publish an error.
            let signaled = fence_is_signaled(f);
            // SAFETY: `f` is live during unwrap iteration.
            if unsafe { fence_error_read(f) } < 0 {
                // SAFETY: releases `iter.chain` and `cur`.
                unsafe {
                    bindings::dma_fence_put(iter.chain);
                    bindings::dma_fence_put(cur);
                }
                cleanup(&mut stack, sp, &mut seen, n_seen, out, n);
                return None;
            }
            if signaled {
                // SAFETY: advances `iter`.
                f = unsafe { bindings::dma_fence_unwrap_next(&raw mut iter) };
                continue;
            }

            // Unwrap nested `AuroraOut` wrappers depth-first inline so a long
            // cumulative `dma_fence_chain` of wrapped outputs never grows the
            // outer container stack.
            // SAFETY: `f` is live while `iter` holds it; `out_work` takes a reference.
            unsafe { bindings::dma_fence_get(f) };
            out_work[0] = f;
            let mut out_sp = 1usize;
            let mut out_steps = 0usize;

            // Breaks with true to abort the walk, once it dropped the entry it popped.
            let abort = 'walk: loop {
                if out_sp == 0 {
                    break false;
                }
                out_sp -= 1;
                let mut cur_out = out_work[out_sp];

                if cur_out != f {
                    // SAFETY: `cur_out` holds an owned reference.
                    if unsafe {
                        bindings::dma_fence_is_chain(cur_out)
                            || bindings::dma_fence_is_array(cur_out)
                    } {
                        // A signaled chain can still contain a failed member.
                        // SAFETY: `cur_out` is live.
                        if unsafe { fence_error_read(cur_out) } < 0 || sp >= AURORA_FENCE_STACK_MAX
                        {
                            // SAFETY: releases `cur_out`.
                            unsafe { bindings::dma_fence_put(cur_out) };
                            break true;
                        }
                        stack[sp] = cur_out;
                        sp += 1;
                        continue;
                    }

                    let sub_signaled = fence_is_signaled(cur_out);
                    // SAFETY: `cur_out` is live.
                    let failed = unsafe { fence_error_read(cur_out) } < 0;
                    if failed || sub_signaled {
                        // SAFETY: releases `cur_out`.
                        unsafe { bindings::dma_fence_put(cur_out) };
                        if failed {
                            break true;
                        }
                        continue;
                    }
                }

                // `b` is non-zero only for an unresolved kept `AuroraOut`.
                // SAFETY: `cur_out` is live.
                let (m, b, l, s) = unsafe { aurora_out_expand(cur_out, &mut sub) };
                if m > 0 {
                    // Resolve can publish an error with otherwise healthy children.
                    // Check again after taking the snapshot under the output lock.
                    // SAFETY: `cur_out` is live.
                    let failed = unsafe { fence_error_read(cur_out) } < 0;
                    // SAFETY: releases `cur_out`; `sub` holds its own references.
                    unsafe { bindings::dma_fence_put(cur_out) };
                    out_steps += 1;
                    if failed
                        || out_steps > AURORA_FENCE_OUT_STEPS_MAX
                        || out_sp + m > AURORA_FENCE_OUT_WORK_MAX
                    {
                        for &ch in sub[..m].iter().rev() {
                            // SAFETY: releases snapshot references from `aurora_out_expand`.
                            unsafe { bindings::dma_fence_put(ch) };
                        }
                        break true;
                    }
                    for &ch in sub[..m].iter().rev() {
                        out_work[out_sp] = ch;
                        out_sp += 1;
                    }
                    continue;
                }

                // Leaf or unresolved kept `AuroraOut`: re-check signaled/error.
                if b == 0 {
                    let sig_now = fence_is_signaled(cur_out);
                    // SAFETY: `cur_out` is live.
                    let failed = unsafe { fence_error_read(cur_out) } < 0;
                    if failed || sig_now {
                        // SAFETY: releases `cur_out`.
                        unsafe { bindings::dma_fence_put(cur_out) };
                        if failed {
                            break true;
                        }
                        continue;
                    }
                }

                let mut merged = false;
                for j in 0..n {
                    if out[j] == cur_out {
                        merged = true;
                        break;
                    }
                    if b != 0 && kept_backlog_dominates(b, l, s, backlog[j], bl_lanes[j], seq[j]) {
                        merged = true;
                        break;
                    }
                    // SAFETY: `cur_out` and `out[j]` are live referenced fences.
                    if b == 0
                        && backlog[j] == 0
                        && unsafe {
                            (*cur_out).context != 0 && (*out[j]).context == (*cur_out).context
                        }
                    {
                        // SAFETY: both fences share a non-zero context and are live.
                        if unsafe { bindings::dma_fence_is_later(cur_out, out[j]) } {
                            core::mem::swap(&mut out[j], &mut cur_out);
                        }
                        merged = true;
                        break;
                    }
                }
                if merged
                    || (b != 0
                        && kept_backlog_pair_covered(
                            b,
                            l,
                            s,
                            &backlog[..n],
                            &bl_lanes[..n],
                            &seq[..n],
                        ))
                {
                    // SAFETY: drops redundant/replaced reference.
                    unsafe { bindings::dma_fence_put(cur_out) };
                    continue;
                }

                if b != 0 {
                    // Replace every older leaf this one dominates, keeping the rest packed.
                    let mut dst = 0usize;
                    let mut replaced = false;
                    for j in 0..n {
                        if kept_backlog_dominates(backlog[j], bl_lanes[j], seq[j], b, l, s) {
                            // SAFETY: drops the dominated leaf's reference.
                            unsafe { bindings::dma_fence_put(out[j]) };
                            if !replaced {
                                out[dst] = cur_out;
                                backlog[dst] = b;
                                bl_lanes[dst] = l;
                                seq[dst] = s;
                                dst += 1;
                                replaced = true;
                            }
                        } else {
                            if dst != j {
                                out[dst] = out[j];
                                backlog[dst] = backlog[j];
                                bl_lanes[dst] = bl_lanes[j];
                                seq[dst] = seq[j];
                            }
                            dst += 1;
                        }
                    }
                    n = dst;
                    if replaced {
                        continue;
                    }

                    // With a newer leaf on the other lane, replace an older two-lane leaf.
                    if l == 0x1 || l == 0x2 {
                        let other = l ^ 0x3;
                        for j in 0..n {
                            if backlog[j] != b || bl_lanes[j] != 0x3 || seq[j] >= s {
                                continue;
                            }
                            let has_other = (0..n).any(|k| {
                                backlog[k] == b && bl_lanes[k] == other && seq[k] > seq[j]
                            });
                            if has_other {
                                // SAFETY: drops the covered leaf's reference.
                                unsafe { bindings::dma_fence_put(out[j]) };
                                out[j] = cur_out;
                                backlog[j] = b;
                                bl_lanes[j] = l;
                                seq[j] = s;
                                continue 'walk;
                            }
                        }
                    }
                }

                if n == capacity {
                    // SAFETY: releases `cur_out`.
                    unsafe { bindings::dma_fence_put(cur_out) };
                    break true;
                }
                backlog[n] = b;
                bl_lanes[n] = l;
                seq[n] = s;
                out[n] = cur_out;
                n += 1;
            };
            if abort {
                for &rem in out_work[..out_sp].iter().rev() {
                    // SAFETY: releases remaining owned references in `out_work`.
                    unsafe { bindings::dma_fence_put(rem) };
                }
                // SAFETY: releases `iter.chain` and `cur`.
                unsafe {
                    bindings::dma_fence_put(iter.chain);
                    bindings::dma_fence_put(cur);
                }
                cleanup(&mut stack, sp, &mut seen, n_seen, out, n);
                return None;
            }

            // SAFETY: advances `iter`.
            f = unsafe { bindings::dma_fence_unwrap_next(&raw mut iter) };
        }

        // SAFETY: releases `cur` popped from `stack`.
        unsafe { bindings::dma_fence_put(cur) };
    }

    for &f in seen[..n_seen].iter().rev() {
        // SAFETY: releases references held in `seen`.
        unsafe { bindings::dma_fence_put(f) };
    }
    Some(n)
}

pub(crate) fn fence_leaves(head: &Fence, out: &mut [Option<Fence>]) -> Option<usize> {
    let mut raw = [core::ptr::null_mut::<bindings::dma_fence>(); AURORA_FENCE_LEAVES_MAX];
    let cap = out.len().min(raw.len());
    // SAFETY: `head` holds a reference; `fence_leaves_raw` writes at most `cap` owned refs to `raw`.
    let n = unsafe { fence_leaves_raw(RawDmaFence::raw(head), &mut raw, cap) }?;
    for (slot, &f) in out.iter_mut().zip(raw[..n].iter()) {
        // SAFETY: each entry in `raw[..n]` carries an owned reference.
        *slot = Some(unsafe { Fence::from_raw(f) });
    }
    Some(n)
}
