// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust output fences, timelines, backlogs, and progress fences.

use core::alloc::Layout;
use core::ptr::NonNull;
use core::sync::atomic::{AtomicPtr, AtomicU64, Ordering};

use kernel::alloc::allocator::Kmalloc;
use kernel::alloc::flags::{GFP_KERNEL, GFP_NOWAIT, __GFP_ZERO};
use kernel::alloc::{Allocator, Flags, NumaNode};
use kernel::bindings;
use kernel::dma_fence::Fence;
use kernel::prelude::*;
use kernel::sync::static_lock_class;
use kernel::time::{ClockId, Monotonic};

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
