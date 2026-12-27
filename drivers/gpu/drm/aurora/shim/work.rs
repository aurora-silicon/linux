// SPDX-License-Identifier: GPL-2.0-only

//! Pure-Rust work items, RT kthread workers, delayed work, high-resolution timers,
//! lockdep raw-lock nesting override, and CPU capacity selection.

use core::ffi::{c_int, c_void};
#[cfg(CONFIG_KUNIT = "y")]
use core::ffi::c_ulong;
use core::ptr::null_mut;

use kernel::bindings;
use kernel::cpu::nr_cpu_ids;
use kernel::cpumask::CpumaskVar;
use kernel::error::from_err_ptr;
use kernel::prelude::*;
use kernel::sync::{new_spinlock_irq, static_lock_class, SpinLockIrq};
use kernel::time::msecs_to_jiffies;
use kernel::types::Opaque;

/// Opaque handle to a real-time `struct kthread_worker`.
#[repr(transparent)]
pub(crate) struct RtWorkerCtx(Opaque<bindings::kthread_worker>);

/// Work item scheduled either on `system_percpu_wq` or on an RT `kthread_worker`.
#[pin_data]
pub(crate) struct WorkCtx {
    #[pin]
    work: Opaque<bindings::work_struct>,
    #[pin]
    kwork: Opaque<bindings::kthread_work>,
    rt_worker: *mut bindings::kthread_worker,
    /// Serializes `rt_disabled` with `kthread_queue_work` for RT work items.
    #[pin]
    rt_disabled: SpinLockIrq<bool>,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
}

impl WorkCtx {
    /// Projects a raw pointer to `self.work` while preserving whole-object provenance for
    /// `work_trampoline`'s `container_of!`.
    ///
    /// # Safety
    ///
    /// `this` must point to a valid [`WorkCtx`].
    #[inline]
    unsafe fn raw_work(this: *const Self) -> *mut bindings::work_struct {
        // SAFETY: `this` points to a valid `WorkCtx`; `&raw const` projects without creating a
        // field-narrowed reference.
        Opaque::cast_into(unsafe { &raw const (*this).work })
    }

    /// Projects a raw pointer to `self.kwork` while preserving whole-object provenance for
    /// `rt_work_trampoline`'s `container_of!`.
    ///
    /// # Safety
    ///
    /// `this` must point to a valid [`WorkCtx`].
    #[inline]
    unsafe fn raw_kwork(this: *const Self) -> *mut bindings::kthread_work {
        // SAFETY: `this` points to a valid `WorkCtx`; `&raw const` projects without creating a
        // field-narrowed reference.
        Opaque::cast_into(unsafe { &raw const (*this).kwork })
    }
}

/// Delayed work item scheduled on `system_dfl_wq`.
#[pin_data]
pub(crate) struct DelayedWorkCtx {
    #[pin]
    dwork: Opaque<bindings::delayed_work>,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
}

impl DelayedWorkCtx {
    /// Projects a raw pointer to `self.dwork` while preserving whole-object provenance for
    /// `dwork_trampoline`'s `container_of!`.
    ///
    /// # Safety
    ///
    /// `this` must point to a valid [`DelayedWorkCtx`].
    #[inline]
    unsafe fn raw_dwork(this: *const Self) -> *mut bindings::delayed_work {
        // SAFETY: `this` points to a valid `DelayedWorkCtx`; `&raw const` projects without
        // creating a field-narrowed reference.
        Opaque::cast_into(unsafe { &raw const (*this).dwork })
    }
}

struct HrtimerState {
    rearm_ns: u64,
    in_cb: bool,
    disabled: bool,
}

/// Relative `CLOCK_MONOTONIC` high-resolution timer with concurrent re-arm serialization.
#[pin_data]
pub(crate) struct HrtimerCtx {
    #[pin]
    timer: Opaque<bindings::hrtimer>,
    #[pin]
    state: SpinLockIrq<HrtimerState>,
    fn_cb: unsafe extern "C" fn(*mut c_void) -> u64,
    ctx: *mut c_void,
}

impl HrtimerCtx {
    /// Projects a raw pointer to `self.timer` while preserving whole-object provenance for
    /// `hrtimer_trampoline`'s `container_of!`.
    ///
    /// # Safety
    ///
    /// `this` must point to a valid [`HrtimerCtx`].
    #[inline]
    unsafe fn raw_timer(this: *const Self) -> *mut bindings::hrtimer {
        // SAFETY: `this` points to a valid `HrtimerCtx`; `&raw const` projects without creating a
        // field-narrowed reference.
        Opaque::cast_into(unsafe { &raw const (*this).timer })
    }
}

#[inline]
fn possible_mask() -> *const bindings::cpumask {
    // SAFETY: `cpu_possible_mask` is a kernel global valid for the lifetime of the kernel.
    unsafe { bindings::cpu_possible_mask() }
}

#[inline]
fn online_mask() -> *const bindings::cpumask {
    // SAFETY: `cpu_online_mask` is a kernel global valid for the lifetime of the kernel.
    unsafe { bindings::cpu_online_mask() }
}

#[inline]
fn cpu_capacity(cpu: u32) -> usize {
    // SAFETY: `cpu` is a valid CPU ID (`< nr_cpu_ids()`).
    unsafe { bindings::arch_scale_cpu_capacity(cpu as c_int) }
}

#[inline]
fn for_each_cpu(mask: *const bindings::cpumask, mut f: impl FnMut(u32)) {
    let nr = nr_cpu_ids();
    let mut cpu: c_int = -1;
    loop {
        // SAFETY: `mask` is a valid kernel cpumask and `cpu` is `-1` or `< nr_cpu_ids()`.
        let next = unsafe { bindings::cpumask_next(cpu, mask) };
        if next >= nr {
            break;
        }
        f(next);
        cpu = next as c_int;
    }
}

/// Sets `mask` to the possible CPUs of the highest capacity. Returns whether that is a strict,
/// non-empty subset of the possible CPUs: false where every CPU has the same capacity.
///
/// Exposed with C linkage for the remaining C shim (`shim_fence.c`).
///
/// # Safety
///
/// `mask` must point to a valid, writable `struct cpumask`.
#[no_mangle]
pub(crate) unsafe extern "C" fn aurora_max_capacity_cpus(mask: *mut bindings::cpumask) -> bool {
    let possible = possible_mask();
    let mut top: usize = 0;

    for_each_cpu(possible, |cpu| {
        top = top.max(cpu_capacity(cpu));
    });
    // SAFETY: `mask` is valid for writes per function safety contract.
    unsafe { bindings::cpumask_clear(mask) };
    for_each_cpu(possible, |cpu| {
        if cpu_capacity(cpu) == top {
            // SAFETY: `mask` is valid for writes and `cpu` is a possible CPU ID.
            unsafe { bindings::cpumask_set_cpu(cpu, mask) };
        }
    });
    // SAFETY: `mask` and `possible` are valid `struct cpumask` pointers.
    unsafe { !bindings::cpumask_empty(mask) && !bindings::cpumask_equal(mask, possible) }
}

pub(crate) fn rt_worker_alloc() -> *mut RtWorkerCtx {
    // SAFETY: `c"aurora_rt_ev"` is a valid NUL-terminated string.
    let worker = unsafe { bindings::kthread_create_worker(0, c"aurora_rt_ev".as_char_ptr()) };
    if worker.is_null() || from_err_ptr(worker).is_err() {
        return null_mut();
    }
    // SAFETY: `worker` is a valid newly-created `kthread_worker` with a live `task`.
    let task = unsafe { (*worker).task };
    // SAFETY: `task` is the worker's live `task_struct`.
    unsafe { bindings::sched_set_fifo_low(task) };
    // Event retirement runs on the highest-capacity CPUs where the SoC has smaller ones too,
    // so a wakeup does not land on an efficiency core while the performance cores are busy.
    // A preferred affinity (unlike a bound one) follows CPU hotplug and isolation: with none
    // of these CPUs online the worker runs on the housekeeping CPUs. Without the mask the
    // worker keeps the default affinity.
    if let Ok(top_cpus) = CpumaskVar::new_zero(GFP_KERNEL) {
        let raw_mask = top_cpus.as_raw();
        // SAFETY: `raw_mask` points to a valid allocated `cpumask`; `online_mask()` and `task`
        // are valid.
        unsafe {
            if aurora_max_capacity_cpus(raw_mask)
                && bindings::cpumask_intersects(raw_mask, online_mask())
            {
                bindings::kthread_affine_preferred(task, raw_mask);
            }
        }
    }
    // SAFETY: `task` is the worker's live `task_struct`.
    unsafe { bindings::wake_up_process(task) };
    worker.cast::<RtWorkerCtx>()
}

pub(crate) fn rt_worker_destroy(rt_worker: *mut RtWorkerCtx) {
    if !rt_worker.is_null() {
        // SAFETY: `rt_worker` came from `rt_worker_alloc` and is destroyed once after all
        // `WorkCtx` items referencing it have been destroyed.
        unsafe { bindings::kthread_destroy_worker(rt_worker.cast::<bindings::kthread_worker>()) };
    }
}

/// Workqueue callback trampoline for [`WorkCtx`].
///
/// # Safety
///
/// `w` must point to the `work` field of a live [`WorkCtx`] allocated by [`work_alloc`], with
/// provenance over the enclosing [`WorkCtx`].
unsafe extern "C" fn work_trampoline(w: *mut bindings::work_struct) {
    // SAFETY: `w` is the `work` field of a live `WorkCtx` allocated in `work_alloc`.
    let item = unsafe {
        &*kernel::container_of!(w.cast::<Opaque<bindings::work_struct>>(), WorkCtx, work)
    };
    // SAFETY: caller of `work_alloc` guarantees `fn_cb(ctx)` is valid until `work_destroy`.
    unsafe { (item.fn_cb)(item.ctx) };
}

/// RT `kthread_worker` callback trampoline for [`WorkCtx`].
///
/// # Safety
///
/// `w` must point to the `kwork` field of a live [`WorkCtx`] allocated by [`work_alloc_rt`], with
/// provenance over the enclosing [`WorkCtx`].
unsafe extern "C" fn rt_work_trampoline(w: *mut bindings::kthread_work) {
    // SAFETY: `w` is the `kwork` field of a live `WorkCtx` allocated in `work_alloc_rt`.
    let item = unsafe {
        &*kernel::container_of!(w.cast::<Opaque<bindings::kthread_work>>(), WorkCtx, kwork)
    };
    // SAFETY: caller of `work_alloc_rt` guarantees `fn_cb(ctx)` is valid until `work_destroy`.
    unsafe { (item.fn_cb)(item.ctx) };
}

fn work_alloc_common(
    rt_worker: *mut bindings::kthread_worker,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut WorkCtx {
    let is_rt = !rt_worker.is_null();
    let init = pin_init!(WorkCtx {
        work <- Opaque::ffi_init(move |slot: *mut bindings::work_struct| {
            // SAFETY: `slot` is valid for writes; zero then initialize when in workqueue mode.
            unsafe {
                core::ptr::write_bytes(slot, 0, 1);
                if !is_rt {
                    bindings::init_work_with_key(
                        slot,
                        Some(work_trampoline),
                        false,
                        c"aurora_work".as_char_ptr(),
                        static_lock_class!().as_ptr(),
                    );
                }
            }
        }),
        kwork <- Opaque::ffi_init(move |slot: *mut bindings::kthread_work| {
            // SAFETY: `slot` is valid for writes; zero then initialize when in RT mode.
            unsafe {
                core::ptr::write_bytes(slot, 0, 1);
                if is_rt {
                    bindings::kthread_init_work(slot, Some(rt_work_trampoline));
                }
            }
        }),
        rt_worker,
        rt_disabled <- new_spinlock_irq!(false, "aurora_work_rt_lock"),
        fn_cb,
        ctx,
    });
    match KBox::pin_init(init, GFP_KERNEL) {
        Ok(boxed) => {
            // SAFETY: `WorkCtx` remains pinned at this heap address until `work_destroy`
            // cancels/disables synchronously and drops it.
            KBox::into_raw(unsafe { Pin::into_inner_unchecked(boxed) })
        }
        Err(_) => null_mut(),
    }
}

#[inline]
pub(crate) fn work_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut WorkCtx {
    work_alloc_common(null_mut(), fn_cb, ctx)
}

#[inline]
pub(crate) fn work_alloc_rt(
    rt_worker: *mut RtWorkerCtx,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut WorkCtx {
    if rt_worker.is_null() {
        return null_mut();
    }
    work_alloc_common(rt_worker.cast::<bindings::kthread_worker>(), fn_cb, ctx)
}

/// Pick an online CPU of the highest capacity for event/completion work so a
/// submission or IRQ passing through an efficiency core does not pin work there.
/// Returns `cur` if it already has maximum capacity (fast path on P-cores and
/// uniform topologies) or `-1` if no max-capacity CPU is online.
fn pick_max_cap_online_cpu(cur: c_int) -> c_int {
    let mut max_cap: usize = 0;
    for_each_cpu(possible_mask(), |cpu| {
        max_cap = max_cap.max(cpu_capacity(cpu));
    });
    if cur >= 0 && cpu_capacity(cur as u32) == max_cap {
        return cur;
    }
    let nr = nr_cpu_ids();
    let online = online_mask();
    let mut cpu: c_int = -1;
    let mut best: c_int = -1;
    loop {
        // SAFETY: `online` is `cpu_online_mask` and `cpu` is `-1` or `< nr_cpu_ids()`.
        let next = unsafe { bindings::cpumask_next(cpu, online) };
        if next >= nr {
            break;
        }
        if cpu_capacity(next) == max_cap {
            best = next as c_int;
            if best >= cur {
                break;
            }
        }
        cpu = next as c_int;
    }
    best
}

pub(crate) fn work_queue(work_ctx: *mut WorkCtx) -> bool {
    if work_ctx.is_null() {
        return false;
    }
    // SAFETY: `work_ctx` is non-null and live per caller contract until `work_destroy`.
    let item = unsafe { &*work_ctx };
    if !item.rt_worker.is_null() {
        let disabled = item.rt_disabled.lock();
        if !*disabled {
            // SAFETY: `work_ctx` is non-null and live; `item.rt_worker` is live; `raw_kwork`
            // preserves whole-object provenance and `item.rt_disabled` serializes queueing.
            return unsafe {
                bindings::kthread_queue_work(item.rt_worker, WorkCtx::raw_kwork(work_ctx))
            };
        }
        return false;
    }
    // SAFETY: `get_cpu()` disables preemption and pairs with `put_cpu()` below.
    let cur = unsafe { bindings::get_cpu() };
    let target = pick_max_cap_online_cpu(cur);
    let cpu = if target >= 0 && target != cur {
        target
    } else {
        bindings::wq_misc_consts_WORK_CPU_UNBOUND as c_int
    };
    // SAFETY: `system_percpu_wq` is a global workqueue and `work_ctx` is initialized and live;
    // `raw_work` preserves whole-object provenance for `work_trampoline`.
    let queued = unsafe {
        bindings::queue_work_on(cpu, bindings::system_percpu_wq, WorkCtx::raw_work(work_ctx))
    };
    // SAFETY: pairs with `get_cpu()` above.
    unsafe { bindings::put_cpu() };
    queued
}

pub(crate) fn work_disable(work_ctx: *mut WorkCtx) {
    if work_ctx.is_null() {
        return;
    }
    // SAFETY: `work_ctx` is non-null and live per caller contract.
    let item = unsafe { &*work_ctx };
    if !item.rt_worker.is_null() {
        *item.rt_disabled.lock() = true;
        // SAFETY: `work_ctx` is initialized and live; lock dropped before sleeping cancel.
        unsafe { bindings::kthread_cancel_work_sync(WorkCtx::raw_kwork(work_ctx)) };
        return;
    }
    // SAFETY: `work_ctx` is initialized and live.
    unsafe { bindings::disable_work_sync(WorkCtx::raw_work(work_ctx)) };
}

pub(crate) fn work_flush(work_ctx: *mut WorkCtx) {
    if work_ctx.is_null() {
        return;
    }
    // SAFETY: `work_ctx` is non-null and live per caller contract.
    let item = unsafe { &*work_ctx };
    if !item.rt_worker.is_null() {
        // SAFETY: `work_ctx` is initialized and live.
        unsafe { bindings::kthread_flush_work(WorkCtx::raw_kwork(work_ctx)) };
        return;
    }
    // SAFETY: `work_ctx` is initialized and live.
    unsafe { bindings::flush_work(WorkCtx::raw_work(work_ctx)) };
}

pub(crate) fn work_enable(work_ctx: *mut WorkCtx) {
    if work_ctx.is_null() {
        return;
    }
    // SAFETY: `work_ctx` is non-null and live per caller contract.
    let item = unsafe { &*work_ctx };
    if !item.rt_worker.is_null() {
        *item.rt_disabled.lock() = false;
        return;
    }
    // SAFETY: `work_ctx` is initialized and live.
    unsafe { bindings::enable_work(WorkCtx::raw_work(work_ctx)) };
}

pub(crate) fn work_destroy(work_ctx: *mut WorkCtx) {
    if work_ctx.is_null() {
        return;
    }
    // SAFETY: `work_ctx` came from `work_alloc`/`work_alloc_rt` and is live until freed below.
    let is_rt = unsafe { !(*work_ctx).rt_worker.is_null() };
    if is_rt {
        work_disable(work_ctx);
    } else {
        // SAFETY: `work_ctx` is live and `work` is initialized; wait for any running callback
        // before freeing.
        unsafe { bindings::cancel_work_sync(WorkCtx::raw_work(work_ctx)) };
    }
    // SAFETY: no pending or running callback remains; `work_ctx` was allocated via `KBox`.
    drop(unsafe { KBox::from_raw(work_ctx) });
}

/// Delayed workqueue callback trampoline for [`DelayedWorkCtx`].
///
/// # Safety
///
/// `w` must point to the `work` field inside `dwork` of a live [`DelayedWorkCtx`] allocated by
/// [`delayed_work_alloc`], with provenance over the enclosing [`DelayedWorkCtx`].
unsafe extern "C" fn dwork_trampoline(w: *mut bindings::work_struct) {
    // SAFETY: `w` is the `work` field of `bindings::delayed_work` inside a live `DelayedWorkCtx`.
    let dw = unsafe { kernel::container_of!(w, bindings::delayed_work, work) };
    // SAFETY: `dw` is the `dwork` field of a live `DelayedWorkCtx`.
    let item = unsafe {
        &*kernel::container_of!(
            dw.cast::<Opaque<bindings::delayed_work>>(),
            DelayedWorkCtx,
            dwork
        )
    };
    // SAFETY: caller of `delayed_work_alloc` guarantees `fn_cb(ctx)` is valid until destroy.
    unsafe { (item.fn_cb)(item.ctx) };
}

#[inline]
pub(crate) fn delayed_work_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> *mut DelayedWorkCtx {
    let init = pin_init!(DelayedWorkCtx {
        dwork <- Opaque::ffi_init(|slot: *mut bindings::delayed_work| {
            // SAFETY: `slot` is valid for writes; zero then initialize work and irqsafe timer
            // matching `INIT_DELAYED_WORK`.
            unsafe {
                core::ptr::write_bytes(slot, 0, 1);
                bindings::init_work_with_key(
                    core::ptr::addr_of_mut!((*slot).work),
                    Some(dwork_trampoline),
                    false,
                    c"aurora_dwork".as_char_ptr(),
                    static_lock_class!().as_ptr(),
                );
                bindings::timer_init_key(
                    core::ptr::addr_of_mut!((*slot).timer),
                    Some(bindings::delayed_work_timer_fn),
                    bindings::TIMER_IRQSAFE,
                    c"aurora_dwork_timer".as_char_ptr(),
                    static_lock_class!().as_ptr(),
                );
            }
        }),
        fn_cb,
        ctx,
    });
    match KBox::pin_init(init, GFP_KERNEL) {
        Ok(boxed) => {
            // SAFETY: `DelayedWorkCtx` stays pinned at this heap address until
            // `delayed_work_destroy` cancels synchronously and drops it.
            KBox::into_raw(unsafe { Pin::into_inner_unchecked(boxed) })
        }
        Err(_) => null_mut(),
    }
}

pub(crate) fn delayed_work_arm(dwork_ctx: *mut DelayedWorkCtx, delay_ms: u32) -> bool {
    if dwork_ctx.is_null() {
        return false;
    }
    // SAFETY: `dwork_ctx` is non-null and initialized; `system_dfl_wq` is a global workqueue;
    // `raw_dwork` preserves whole-object provenance for `dwork_trampoline`.
    unsafe {
        bindings::queue_delayed_work_on(
            bindings::wq_misc_consts_WORK_CPU_UNBOUND as c_int,
            bindings::system_dfl_wq,
            DelayedWorkCtx::raw_dwork(dwork_ctx),
            msecs_to_jiffies(delay_ms),
        )
    }
}

pub(crate) fn delayed_work_mod(dwork_ctx: *mut DelayedWorkCtx, delay_ms: u32) -> bool {
    if dwork_ctx.is_null() {
        return false;
    }
    // SAFETY: `dwork_ctx` is non-null and initialized; `system_dfl_wq` is a global workqueue;
    // `raw_dwork` preserves whole-object provenance for `dwork_trampoline`.
    unsafe {
        bindings::mod_delayed_work_on(
            bindings::wq_misc_consts_WORK_CPU_UNBOUND as c_int,
            bindings::system_dfl_wq,
            DelayedWorkCtx::raw_dwork(dwork_ctx),
            msecs_to_jiffies(delay_ms),
        )
    }
}

/// Cancel a pending run and wait for a running one; a later arm queues it again.
pub(crate) fn delayed_work_cancel(dwork_ctx: *mut DelayedWorkCtx) {
    if !dwork_ctx.is_null() {
        // SAFETY: `dwork_ctx` is non-null and live per caller contract.
        unsafe { bindings::cancel_delayed_work_sync(DelayedWorkCtx::raw_dwork(dwork_ctx)) };
    }
}

pub(crate) fn delayed_work_destroy(dwork_ctx: *mut DelayedWorkCtx) {
    if dwork_ctx.is_null() {
        return;
    }
    // SAFETY: `dwork_ctx` is live; cancel pending timer/work and wait for any running callback.
    unsafe { bindings::cancel_delayed_work_sync(DelayedWorkCtx::raw_dwork(dwork_ctx)) };
    // SAFETY: no pending or running callback remains; `dwork_ctx` was allocated via `KBox`.
    drop(unsafe { KBox::from_raw(dwork_ctx) });
}

/// High-resolution timer callback trampoline for [`HrtimerCtx`].
///
/// # Safety
///
/// `t` must point to the `timer` field of a live [`HrtimerCtx`] allocated by [`hrtimer_alloc`],
/// with provenance over the enclosing [`HrtimerCtx`].
unsafe extern "C" fn hrtimer_trampoline(t: *mut bindings::hrtimer) -> bindings::hrtimer_restart {
    // SAFETY: `t` is the `timer` field of a live `HrtimerCtx` allocated in `hrtimer_alloc`.
    let item = unsafe {
        &*kernel::container_of!(t.cast::<Opaque<bindings::hrtimer>>(), HrtimerCtx, timer)
    };

    {
        let mut st = item.state.lock();
        let disabled = st.disabled;
        st.rearm_ns = 0;
        if disabled {
            return bindings::hrtimer_restart::HRTIMER_NORESTART;
        }
        st.in_cb = true;
    }

    // SAFETY: caller of `hrtimer_alloc` guarantees `fn_cb(ctx)` is valid until `hrtimer_destroy`.
    let mut next_ns = unsafe { (item.fn_cb)(item.ctx) };

    let mut st = item.state.lock();
    st.in_cb = false;
    if st.disabled {
        st.rearm_ns = 0;
        return bindings::hrtimer_restart::HRTIMER_NORESTART;
    }
    if st.rearm_ns != 0 {
        next_ns = if next_ns != 0 {
            next_ns.min(st.rearm_ns)
        } else {
            st.rearm_ns
        };
        st.rearm_ns = 0;
    }
    if next_ns == 0 {
        return bindings::hrtimer_restart::HRTIMER_NORESTART;
    }
    let rel: bindings::ktime_t = next_ns as bindings::ktime_t;
    // A concurrent `hrtimer_arm()` before trampoline entry locked `item.state` may have already
    // queued this timer.
    // SAFETY: `t` is the live initialized `hrtimer` of `item`.
    if unsafe { bindings::hrtimer_is_queued(t) } {
        // SAFETY: `t` is a live initialized `hrtimer`.
        if unsafe { bindings::hrtimer_expires_remaining(t) } > rel {
            // SAFETY: `t` is a live initialized `hrtimer`.
            unsafe {
                bindings::hrtimer_start_range_ns(
                    t,
                    rel,
                    0,
                    bindings::hrtimer_mode_HRTIMER_MODE_REL,
                );
            }
        }
        return bindings::hrtimer_restart::HRTIMER_NORESTART;
    }
    // SAFETY: `t` is a live initialized `hrtimer` executing its callback and not queued.
    unsafe { bindings::hrtimer_forward_now(t, rel) };
    bindings::hrtimer_restart::HRTIMER_RESTART
}

#[inline]
pub(crate) fn hrtimer_alloc(
    fn_cb: unsafe extern "C" fn(*mut c_void) -> u64,
    ctx: *mut c_void,
) -> *mut HrtimerCtx {
    let init = pin_init!(HrtimerCtx {
        timer <- Opaque::ffi_init(|slot: *mut bindings::hrtimer| {
            // SAFETY: `slot` is valid for writes; zero then setup `CLOCK_MONOTONIC`/`REL`.
            // Not `_HARD`: `fn_cb` and the trampoline take `spinlock_t` locks.
            unsafe {
                core::ptr::write_bytes(slot, 0, 1);
                bindings::hrtimer_setup(
                    slot,
                    Some(hrtimer_trampoline),
                    bindings::CLOCK_MONOTONIC as bindings::clockid_t,
                    bindings::hrtimer_mode_HRTIMER_MODE_REL,
                );
            }
        }),
        state <- new_spinlock_irq!(
            HrtimerState {
                rearm_ns: 0,
                in_cb: false,
                disabled: false,
            },
            "aurora_hrtimer_lock"
        ),
        fn_cb,
        ctx,
    });
    match KBox::pin_init(init, GFP_KERNEL) {
        Ok(boxed) => {
            // SAFETY: `HrtimerCtx` remains pinned at this heap address until `hrtimer_destroy`
            // disables, cancels synchronously, and drops it.
            KBox::into_raw(unsafe { Pin::into_inner_unchecked(boxed) })
        }
        Err(_) => null_mut(),
    }
}

pub(crate) fn hrtimer_arm(timer_ctx: *mut HrtimerCtx, delay_ns: u64) -> bool {
    if timer_ctx.is_null() || delay_ns == 0 {
        return false;
    }
    // SAFETY: `timer_ctx` is non-null and live per caller contract until `hrtimer_destroy`.
    let item = unsafe { &*timer_ctx };
    let mut st = item.state.lock();
    if st.disabled {
        return false;
    }
    // SAFETY: `timer_ctx` is live; `raw_timer` preserves whole-object provenance for
    // `hrtimer_trampoline`'s `container_of!`.
    let t = unsafe { HrtimerCtx::raw_timer(timer_ctx) };
    let rel: bindings::ktime_t = delay_ns as bindings::ktime_t;

    // SAFETY: `t` is an initialized `hrtimer` owned by `item`, live while `item` is alive.
    let active = unsafe { bindings::hrtimer_active(t) };
    if !active {
        st.rearm_ns = 0;
        // SAFETY: `t` is an initialized `hrtimer`.
        unsafe {
            bindings::hrtimer_start_range_ns(t, rel, 0, bindings::hrtimer_mode_HRTIMER_MODE_REL);
        }
    } else {
        // SAFETY: `t` is an initialized `hrtimer`.
        let queued = unsafe { bindings::hrtimer_is_queued(t) };
        if queued {
            // SAFETY: `t` is an initialized `hrtimer`.
            if unsafe { bindings::hrtimer_expires_remaining(t) } > rel {
                // SAFETY: `t` is an initialized `hrtimer`.
                if unsafe { bindings::hrtimer_try_to_cancel(t) } >= 0 {
                    st.rearm_ns = 0;
                    // SAFETY: `t` is an initialized `hrtimer`.
                    unsafe {
                        bindings::hrtimer_start_range_ns(
                            t,
                            rel,
                            0,
                            bindings::hrtimer_mode_HRTIMER_MODE_REL,
                        );
                    }
                } else if st.in_cb {
                    // Callback started racing with cancel: latch `rearm_ns`.
                    st.rearm_ns = if st.rearm_ns != 0 {
                        st.rearm_ns.min(delay_ns)
                    } else {
                        delay_ns
                    };
                } else {
                    // Callback is entering or exiting outside `item.state`:
                    // start directly so a NORESTART return cannot drop us.
                    st.rearm_ns = 0;
                    // SAFETY: `t` is an initialized `hrtimer`.
                    unsafe {
                        bindings::hrtimer_start_range_ns(
                            t,
                            rel,
                            0,
                            bindings::hrtimer_mode_HRTIMER_MODE_REL,
                        );
                    }
                }
            }
            // Else: already queued to fire within <= rel, strictly after the caller's state
            // publication; leave it untouched without latching an unnecessary extra `rearm_ns`.
        } else if st.in_cb {
            // Callback is currently running and may have already snapshotted before the caller
            // published new work: latch `rearm_ns` so returning NORESTART re-arms instead of
            // dropping the request.
            st.rearm_ns = if st.rearm_ns != 0 {
                st.rearm_ns.min(delay_ns)
            } else {
                delay_ns
            };
        } else {
            // Timer is active but outside `st.in_cb` (either entering before locking or returning
            // NORESTART/RESTART after unlocking): `rearm_ns` may already have been consumed, so
            // start directly.
            st.rearm_ns = 0;
            // SAFETY: `t` is an initialized `hrtimer`.
            unsafe {
                bindings::hrtimer_start_range_ns(
                    t,
                    rel,
                    0,
                    bindings::hrtimer_mode_HRTIMER_MODE_REL,
                );
            }
        }
    }
    true
}

pub(crate) fn hrtimer_cancel(timer_ctx: *mut HrtimerCtx) {
    if timer_ctx.is_null() {
        return;
    }
    // SAFETY: `timer_ctx` is non-null and live per caller contract.
    let item = unsafe { &*timer_ctx };
    item.state.lock().rearm_ns = 0;
    // SAFETY: `timer_ctx` is initialized and live; lock dropped before blocking cancel.
    unsafe { bindings::hrtimer_cancel(HrtimerCtx::raw_timer(timer_ctx)) };
}

pub(crate) fn hrtimer_disable(timer_ctx: *mut HrtimerCtx) {
    if timer_ctx.is_null() {
        return;
    }
    // SAFETY: `timer_ctx` is non-null and live per caller contract.
    let item = unsafe { &*timer_ctx };
    {
        let mut st = item.state.lock();
        st.disabled = true;
        st.rearm_ns = 0;
    }
    // SAFETY: `timer_ctx` is initialized and live; lock dropped before blocking cancel.
    unsafe { bindings::hrtimer_cancel(HrtimerCtx::raw_timer(timer_ctx)) };
}

pub(crate) fn hrtimer_destroy(timer_ctx: *mut HrtimerCtx) {
    if timer_ctx.is_null() {
        return;
    }
    hrtimer_disable(timer_ctx);
    // SAFETY: `hrtimer_disable` set `disabled = true` and waited for any running callback via
    // `hrtimer_cancel`, so no timer callback can access `timer_ctx`; it was allocated via `KBox`.
    drop(unsafe { KBox::from_raw(timer_ctx) });
}

// The mailbox passes firmware events on in its primary interrupt handler, with a
// `raw_spinlock_t` held (`APPLE_RTKIT_RECV_EARLY_RAW`). Handling them takes
// `spinlock_t` locks: those of the driver, and those of `dma_fence`, CLPC and the PMP
// floor. This violates lock nesting. It is not a problem without `PREEMPT_RT`, where
// a `spinlock_t` does not sleep. With `PREEMPT_RT` the driver does not set the flag,
// and the events come from the mailbox's interrupt thread. Therefore tell lockdep
// that a `spinlock_t` is valid here.
#[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
struct WaitOverrideMap(Opaque<bindings::lockdep_map>);

#[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
// SAFETY: `lockdep_map` is a global static descriptor synchronized internally by lockdep.
unsafe impl Sync for WaitOverrideMap {}

#[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
static RECV_EARLY_MAP: WaitOverrideMap = {
    // SAFETY: zero-initialized `lockdep_map` with wait-override fields matches
    // `DEFINE_WAIT_OVERRIDE_MAP(aurora_recv_early_map, LD_WAIT_CONFIG)`.
    let mut map: bindings::lockdep_map = unsafe { core::mem::zeroed() };
    map.name = kernel::str::as_char_ptr_in_const_context(c"aurora_recv_early_map-wait-type-override");
    map.wait_type_inner = bindings::lockdep_wait_type_LD_WAIT_CONFIG as u8;
    map.lock_type = bindings::lockdep_lock_type_LD_LOCK_WAIT_OVERRIDE as u8;
    WaitOverrideMap(Opaque::new(map))
};

#[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
struct RecvEarlyGuard;

#[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
impl Drop for RecvEarlyGuard {
    #[inline]
    fn drop(&mut self) {
        // SAFETY: pairs with `lock_map_acquire_try` in `allow_spinlocks`, in the same context.
        unsafe { bindings::lock_map_release(RECV_EARLY_MAP.0.get()) };
    }
}

/// Runs `f`, which handles a message in the mailbox's interrupt handler, and tells lockdep that the
/// `spinlock_t` locks it takes are valid there. Just calls `f` in a kernel without that check.
#[inline]
pub(crate) fn allow_spinlocks<R>(f: impl FnOnce() -> R) -> R {
    #[cfg(all(CONFIG_PROVE_RAW_LOCK_NESTING, not(CONFIG_PREEMPT_RT)))]
    let _guard = {
        // SAFETY: `RECV_EARLY_MAP` is a valid static wait-override `lockdep_map`; released on drop.
        unsafe { bindings::lock_map_acquire_try(RECV_EARLY_MAP.0.get()) };
        RecvEarlyGuard
    };
    f()
}

#[cfg(CONFIG_KUNIT = "y")]
#[repr(C)]
struct MboxIrqTest {
    work: Opaque<bindings::irq_work>,
    lock: Opaque<bindings::raw_spinlock_t>,
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
    hardirq: core::sync::atomic::AtomicBool,
}

/// Hard-IRQ `irq_work` trampoline for [`mbox_irq_selftest`].
///
/// # Safety
///
/// `work` must point to the `work` field of a live [`MboxIrqTest`] pinned on the caller's stack
/// until `irq_work_sync` returns, with provenance over the enclosing [`MboxIrqTest`].
#[cfg(CONFIG_KUNIT = "y")]
unsafe extern "C" fn mbox_irq_test_work(work: *mut bindings::irq_work) {
    // SAFETY: `work` is the `work` field of a stack-pinned `MboxIrqTest` live until
    // `irq_work_sync` returns.
    let t = unsafe {
        &*kernel::container_of!(work.cast::<Opaque<bindings::irq_work>>(), MboxIrqTest, work)
    };
    // SAFETY: `in_hardirq()` is always safe to call.
    t.hardirq.store(
        unsafe { bindings::in_hardirq() },
        core::sync::atomic::Ordering::Release,
    );
    // SAFETY: `t.lock` was initialized by `raw_spin_lock_init` before `irq_work_queue`.
    let flags = unsafe { bindings::raw_spin_lock_irqsave(t.lock.get()) };
    // SAFETY: caller of `mbox_irq_selftest` guarantees `fn_cb(ctx)` is valid and non-sleeping.
    unsafe { (t.fn_cb)(t.ctx) };
    // SAFETY: pairs with `raw_spin_lock_irqsave` above.
    unsafe { bindings::raw_spin_unlock_irqrestore(t.lock.get(), flags) };
}

/// Calls `fn_cb` as the mailbox calls its client: in hard interrupt context, with a
/// `raw_spinlock_t` held. Fails if lockdep reported a fault meanwhile.
///
/// # Safety
/// `fn_cb` may be called with `ctx`, and neither sleeps.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) unsafe fn mbox_irq_selftest(
    fn_cb: unsafe extern "C" fn(*mut c_void),
    ctx: *mut c_void,
) -> Result {
    let t = MboxIrqTest {
        work: Opaque::zeroed(),
        lock: Opaque::zeroed(),
        fn_cb,
        ctx,
        hardirq: core::sync::atomic::AtomicBool::new(false),
    };
    // SAFETY: `debug_locks` is a global kernel `int`; volatile read matches `READ_ONCE`.
    let lockdep = unsafe { core::ptr::read_volatile(&raw const bindings::debug_locks) };
    let t_ptr: *const MboxIrqTest = &raw const t;
    // SAFETY: `t_ptr` points to the live stack-local `MboxIrqTest`; projecting `work` and `lock`
    // via `&raw const` preserves whole-object provenance for `mbox_irq_test_work`'s
    // `container_of!`.
    let work_ptr = Opaque::cast_into(unsafe { &raw const (*t_ptr).work });
    // SAFETY: `t_ptr` points to the live stack-local `MboxIrqTest`.
    let lock_ptr = Opaque::cast_into(unsafe { &raw const (*t_ptr).lock });
    // SAFETY: `work_ptr` and `lock_ptr` point to valid local storage pinned on this stack frame
    // until `irq_work_sync` completes.
    unsafe {
        bindings::init_irq_work_hard(work_ptr, Some(mbox_irq_test_work));
        bindings::raw_spin_lock_init(
            lock_ptr,
            c"aurora_mbox_irq_test".as_char_ptr(),
            static_lock_class!().as_ptr(),
        );
        bindings::irq_work_queue(work_ptr);
        bindings::irq_work_sync(work_ptr);
    }
    if !t.hardirq.load(core::sync::atomic::Ordering::Acquire) {
        return Err(ENODEV);
    }
    // SAFETY: `debug_locks` is a global kernel `int`; volatile read matches `READ_ONCE`.
    if unsafe { core::ptr::read_volatile(&raw const bindings::debug_locks) } != lockdep {
        return Err(EDEADLK);
    }
    Ok(())
}

/// Pure helper shared by the KUnit test: returns `(strict_subset, mask)` where `mask` is the
/// bitmask of indices holding the highest capacity in `caps` and `strict_subset` is true iff
/// that is a strict, non-empty subset of all `caps.len()` CPUs.
#[cfg(CONFIG_KUNIT = "y")]
pub(crate) fn max_cap_selftest(caps: &[c_ulong]) -> (bool, u64) {
    if caps.is_empty() || caps.len() > 64 {
        return (false, 0);
    }
    let mut max_cap: c_ulong = 0;
    for &cap in caps {
        max_cap = max_cap.max(cap);
    }
    let mut mask = 0u64;
    let mut count = 0usize;
    for (i, &cap) in caps.iter().enumerate() {
        if cap == max_cap {
            mask |= 1u64 << i;
            count += 1;
        }
    }
    (count > 0 && count < caps.len(), mask)
}

pub(crate) fn cpu_capacity_bounds() -> (u32, u32) {
    let mut top: usize = 0;
    let mut non_top: usize = 0;
    let possible = possible_mask();

    for_each_cpu(possible, |cpu| {
        top = top.max(cpu_capacity(cpu));
    });
    for_each_cpu(possible, |cpu| {
        let cap = cpu_capacity(cpu);
        if cap < top {
            non_top = non_top.max(cap);
        }
    });
    let scale = bindings::SCHED_CAPACITY_SCALE as usize;
    (non_top.min(scale) as u32, top.min(scale) as u32)
}
