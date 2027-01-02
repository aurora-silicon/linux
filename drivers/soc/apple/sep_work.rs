// SPDX-License-Identifier: GPL-2.0-only OR MIT
// Copyright 2026 Dj
// Copyright 2026 Ryan Murray

//! Work-item identifiers, safe `Arc`-backed work cancellation, slot
//! publication, `WorkItem` dispatchers for [`SepData`], and teardown KUnit
//! tests.

use kernel::{
    prelude::*,
    sync::{
        atomic::{Atomic, Relaxed},
        Arc, Mutex,
    },
    workqueue::WorkItem,
};

use crate::SepData;

pub(crate) const SETTLE_WORK_ID: u64 = 1;

pub(crate) const ENROL_WORK_ID: u64 = 2;
static_assert!(ENROL_WORK_ID != SETTLE_WORK_ID && ENROL_WORK_ID != 0);
pub(crate) const VERIFY_WORK_ID: u64 = 3;
static_assert!(VERIFY_WORK_ID != ENROL_WORK_ID && VERIFY_WORK_ID != SETTLE_WORK_ID);
static_assert!(VERIFY_WORK_ID != 0);
pub(crate) const LATE_ATTACH_WORK_ID: u64 = 4;
static_assert!(LATE_ATTACH_WORK_ID != VERIFY_WORK_ID && LATE_ATTACH_WORK_ID != ENROL_WORK_ID);
static_assert!(LATE_ATTACH_WORK_ID != SETTLE_WORK_ID && LATE_ATTACH_WORK_ID != 0);
/// The trusted-accessory power-state report; see `stac`.
pub(crate) const STAC_WORK_ID: u64 = 5;
static_assert!(STAC_WORK_ID != LATE_ATTACH_WORK_ID && STAC_WORK_ID != VERIFY_WORK_ID);
static_assert!(STAC_WORK_ID != ENROL_WORK_ID && STAC_WORK_ID != SETTLE_WORK_ID);
static_assert!(STAC_WORK_ID != 0);
/// The boot-policy digest read; see `pnon`.
pub(crate) const PNON_WORK_ID: u64 = 6;
static_assert!(PNON_WORK_ID != STAC_WORK_ID && PNON_WORK_ID != LATE_ATTACH_WORK_ID);
static_assert!(PNON_WORK_ID != VERIFY_WORK_ID && PNON_WORK_ID != ENROL_WORK_ID);
static_assert!(PNON_WORK_ID != SETTLE_WORK_ID && PNON_WORK_ID != 0);
/// Deferred SCRD context deletes queued while an earlier request was unanswered.
pub(crate) const SCRD_CLEANUP_WORK_ID: u64 = 7;
static_assert!(SCRD_CLEANUP_WORK_ID != PNON_WORK_ID && SCRD_CLEANUP_WORK_ID != STAC_WORK_ID);
static_assert!(
    SCRD_CLEANUP_WORK_ID != LATE_ATTACH_WORK_ID && SCRD_CLEANUP_WORK_ID != VERIFY_WORK_ID
);
static_assert!(SCRD_CLEANUP_WORK_ID != ENROL_WORK_ID && SCRD_CLEANUP_WORK_ID != SETTLE_WORK_ID);
static_assert!(SCRD_CLEANUP_WORK_ID != 0);

extern "C" {
    fn sep_cancel_work_sync(work: *mut c_void) -> bool;
    fn sep_cancel_delayed_work_sync(work: *mut c_void) -> bool;
}

/// Publishes a registration into `slot` outside `slot`'s lock, dropping it
/// immediately if `slot` is already occupied or `shutting_down` is set.
pub(crate) fn publish_slot<T>(
    slot: &Mutex<Option<T>>,
    shutting_down: &Atomic<bool>,
    register: impl FnOnce() -> Result<T>,
) -> Result<bool> {
    if slot.lock().is_some() || shutting_down.load(Relaxed) {
        return Ok(false);
    }
    let dev = register()?;
    let mut guard = slot.lock();
    if guard.is_some() || shutting_down.load(Relaxed) {
        drop(guard);
        drop(dev);
        return Ok(false);
    }
    *guard = Some(dev);
    Ok(true)
}

/// Cancels and permanently disables an `Arc<T>`-owned `Work<T, ID>`, reclaiming
/// the `Arc<T>` transferred by `RawWorkItem::__enqueue` whenever a pending work
/// item was cancelled before `WorkItemPointer::run()` could execute.
///
/// # Safety
/// - `owner` must point to a live `T` kept alive across this call by another
///   `Arc<T>` (so dropping one cancelled reference cannot free `T` here).
/// - `work` must point to a pinned `Work<T, ID>` inside `owner` that is only
///   ever enqueued with `Arc<T>`.
pub(crate) unsafe fn cancel_arc_work<T>(owner: *const T, work: *mut c_void) -> bool {
    // SAFETY: caller guarantees `work` points to a valid `struct work_struct`.
    let cancelled = unsafe { sep_cancel_work_sync(work) };
    if cancelled {
        // SAFETY: `disable_work_sync()` returned `true`, so a pending work
        // item carrying one `Arc::into_raw(owner)` reference was cancelled
        // before `WorkItemPointer::run()` could reclaim it.
        drop(unsafe { Arc::from_raw(owner) });
    }
    cancelled
}

/// Same as [`cancel_arc_work`], for a `DelayedWork<T, ID>` field.
///
/// # Safety
/// Same as [`cancel_arc_work`], with `work` pointing to the embedded
/// `struct work_struct` at offset 0 of a pinned `DelayedWork<T, ID>`.
pub(crate) unsafe fn cancel_arc_delayed_work<T>(owner: *const T, work: *mut c_void) -> bool {
    // SAFETY: caller guarantees `work` points to a valid `struct delayed_work`.
    let cancelled = unsafe { sep_cancel_delayed_work_sync(work) };
    if cancelled {
        // SAFETY: matches the `Arc::into_raw` from `RawWorkItem::__enqueue`
        // for the cancelled pending delayed work item.
        drop(unsafe { Arc::from_raw(owner) });
    }
    cancelled
}

impl WorkItem for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        if this.drain() > 0 {
            SepData::arm_settle(&this);
        }
    }
}

impl WorkItem<SCRD_CLEANUP_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        this.scrd_drain_pending_deletes();
    }
}

impl WorkItem<SETTLE_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        if this.shutting_down.load(Relaxed) {
            return;
        }
        SepData::settle_tick(&this);
    }
}

impl WorkItem<LATE_ATTACH_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        SepData::run_late_attach(&this);
    }
}

impl WorkItem<PNON_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        this.run_pnon_digest();
    }
}

impl WorkItem<STAC_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        this.run_stac_online();
        // The enclave's account of the LocalPolicy that admitted this boot,
        // read once. Not at the same time as the report above: both register
        // their buffers and send their first request right after the bring-up,
        // and the digest read went unanswered at some starts
        // (https://github.com/aurora-silicon/linux/issues/7193).
        SepData::queue_pnon_digest(this);
    }
}

impl WorkItem<ENROL_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        // Serialize saves before joining the suspend drain.
        let _writer = this.catacomb_writer.lock();
        let epoch = this.capture_epoch.load(Relaxed);
        if !this.shutting_down.load(Relaxed) && this.capture_begin() {
            this.run_enrolment();
            this.capture_end();
        }
        this.capture_worker_stopped(epoch);
    }
}

impl WorkItem<VERIFY_WORK_ID> for SepData {
    type Pointer = Arc<SepData>;

    fn run(this: Arc<SepData>) {
        // Serialize saves before joining the suspend drain.
        let _writer = this.catacomb_writer.lock();
        let epoch = this.capture_epoch.load(Relaxed);
        if !this.shutting_down.load(Relaxed) && this.capture_begin() {
            this.run_verify();
            this.capture_end();
        }
        this.capture_worker_stopped(epoch);
    }
}

#[cfg(CONFIG_APPLE_SEP_KUNIT_TEST)]
#[::kernel::macros::kunit_tests(apple_sep_teardown)]
mod teardown_tests {
    use super::*;
    use kernel::{
        new_mutex,
        sync::{new_condvar, Arc, CondVar},
        time,
        types::ScopeGuard,
        workqueue::{
            self, impl_has_delayed_work, impl_has_work, new_delayed_work, new_work, DelayedWork,
            Work,
        },
    };

    #[pin_data(PinnedDrop)]
    struct WorkCancelFixture {
        drops: Arc<Atomic<u32>>,
        ran: Atomic<u32>,
        #[pin]
        work: Work<WorkCancelFixture, 0>,
        #[pin]
        dwork: DelayedWork<WorkCancelFixture, 1>,
    }

    impl_has_work! {
        impl HasWork<Self, 0> for WorkCancelFixture { self.work }
    }

    impl_has_delayed_work! {
        impl HasDelayedWork<Self, 1> for WorkCancelFixture { self.dwork }
    }

    impl WorkItem<0> for WorkCancelFixture {
        type Pointer = Arc<WorkCancelFixture>;

        fn run(this: Arc<WorkCancelFixture>) {
            this.ran
                .store(this.ran.load(Relaxed).wrapping_add(1), Relaxed);
        }
    }

    impl WorkItem<1> for WorkCancelFixture {
        type Pointer = Arc<WorkCancelFixture>;

        fn run(this: Arc<WorkCancelFixture>) {
            this.ran
                .store(this.ran.load(Relaxed).wrapping_add(1), Relaxed);
        }
    }

    #[pinned_drop]
    impl PinnedDrop for WorkCancelFixture {
        fn drop(self: Pin<&mut Self>) {
            self.drops
                .store(self.drops.load(Relaxed).wrapping_add(1), Relaxed);
        }
    }

    impl WorkCancelFixture {
        fn new(drops: Arc<Atomic<u32>>) -> Result<Arc<Self>> {
            Arc::pin_init(
                pin_init!(Self {
                    drops,
                    ran: Atomic::new(0),
                    work <- new_work!("WorkCancelFixture::work"),
                    dwork <- new_delayed_work!("WorkCancelFixture::dwork"),
                }),
                GFP_KERNEL,
            )
        }
    }

    #[pin_data]
    struct BlockerWork {
        #[pin]
        state: Mutex<(bool, bool)>,
        #[pin]
        started_wq: CondVar,
        #[pin]
        release_wq: CondVar,
        #[pin]
        work: Work<BlockerWork, 0>,
    }

    impl_has_work! {
        impl HasWork<Self, 0> for BlockerWork { self.work }
    }

    impl WorkItem<0> for BlockerWork {
        type Pointer = Arc<BlockerWork>;

        fn run(this: Arc<BlockerWork>) {
            let mut guard = this.state.lock();
            guard.0 = true;
            this.started_wq.notify_all();
            while !guard.1 {
                let _ = this.release_wq.wait_interruptible(&mut guard);
            }
        }
    }

    impl BlockerWork {
        fn new() -> Result<Arc<Self>> {
            Arc::pin_init(
                pin_init!(Self {
                    state <- new_mutex!((false, false)),
                    started_wq <- new_condvar!("BlockerWork::started_wq"),
                    release_wq <- new_condvar!("BlockerWork::release_wq"),
                    work <- new_work!("BlockerWork::work"),
                }),
                GFP_KERNEL,
            )
        }

        fn wait_started(&self) {
            let mut guard = self.state.lock();
            while !guard.0 {
                let _ = self.started_wq.wait_interruptible(&mut guard);
            }
        }

        fn release(&self) {
            let mut guard = self.state.lock();
            guard.1 = true;
            self.release_wq.notify_all();
        }
    }

    #[test]
    fn cancelled_delayed_work_reclaims_arc_and_disables_requeue() {
        let drops = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        let fixture = WorkCancelFixture::new(drops.clone()).unwrap();
        let delay = time::msecs_to_jiffies(60_000);

        assert!(workqueue::system_dfl()
            .enqueue_delayed::<Arc<WorkCancelFixture>, 1>(fixture.clone(), delay)
            .is_ok());

        let owner = core::ptr::from_ref(&*fixture);
        // SAFETY: `fixture` stays alive across the call and `dwork` is only
        // enqueued with `Arc<WorkCancelFixture>`.
        let cancelled = unsafe {
            cancel_arc_delayed_work(
                owner,
                DelayedWork::raw_as_work(core::ptr::addr_of!(fixture.dwork)).cast(),
            )
        };
        assert!(cancelled);
        assert_eq!(fixture.ran.load(Relaxed), 0);

        // Disabled work refuses re-enqueue and hands the Arc back cleanly.
        assert!(workqueue::system_dfl()
            .enqueue_delayed::<Arc<WorkCancelFixture>, 1>(fixture.clone(), delay)
            .is_err());

        // A second cancel on an idle disabled work must return false (no double drop).
        // SAFETY: same as above.
        let cancelled_again = unsafe {
            cancel_arc_delayed_work(
                owner,
                DelayedWork::raw_as_work(core::ptr::addr_of!(fixture.dwork)).cast(),
            )
        };
        assert!(!cancelled_again);
        assert_eq!(drops.load(Relaxed), 0);

        drop(fixture);
        assert_eq!(drops.load(Relaxed), 1);
    }

    #[test]
    fn cancelled_work_reclaims_arc_and_completed_work_does_not_double_drop() {
        let queue = workqueue::OwnedQueue::new_ordered(c"sep_work_test").unwrap();

        // Pending work cancelled behind an active barrier reclaims its Arc.
        let blocker = BlockerWork::new().unwrap();
        assert!(queue.enqueue::<Arc<BlockerWork>, 0>(blocker.clone()).is_ok());
        blocker.wait_started();

        let drops_pending = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        let pending = WorkCancelFixture::new(drops_pending.clone()).unwrap();
        assert!(queue
            .enqueue::<Arc<WorkCancelFixture>, 0>(pending.clone())
            .is_ok());

        let pending_owner = core::ptr::from_ref(&*pending);
        // SAFETY: `pending` stays alive across the call and `work` is only
        // enqueued with `Arc<WorkCancelFixture>`.
        let cancelled = unsafe {
            cancel_arc_work(
                pending_owner,
                Work::raw_get(core::ptr::addr_of!(pending.work)).cast(),
            )
        };
        assert!(cancelled);
        assert_eq!(pending.ran.load(Relaxed), 0);
        assert!(queue
            .enqueue::<Arc<WorkCancelFixture>, 0>(pending.clone())
            .is_err());

        blocker.release();
        queue.drain();

        drop(pending);
        assert_eq!(drops_pending.load(Relaxed), 1);

        // Work that ran to completion already dropped its Arc in `run()`;
        // cancelling afterwards must return false and not double-drop.
        let drops_ran = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        let ran = WorkCancelFixture::new(drops_ran.clone()).unwrap();
        assert!(queue
            .enqueue::<Arc<WorkCancelFixture>, 0>(ran.clone())
            .is_ok());
        queue.drain();
        assert_eq!(ran.ran.load(Relaxed), 1);

        let ran_owner = core::ptr::from_ref(&*ran);
        // SAFETY: `ran` stays alive across the call.
        let cancelled_after_run = unsafe {
            cancel_arc_work(
                ran_owner,
                Work::raw_get(core::ptr::addr_of!(ran.work)).cast(),
            )
        };
        assert!(!cancelled_after_run);
        assert_eq!(drops_ran.load(Relaxed), 0);

        drop(ran);
        assert_eq!(drops_ran.load(Relaxed), 1);
    }

    struct DropCount(Arc<Atomic<u32>>);

    impl Drop for DropCount {
        fn drop(&mut self) {
            self.0.store(self.0.load(Relaxed).wrapping_add(1), Relaxed);
        }
    }

    #[pin_data]
    struct SlotBox {
        #[pin]
        dev_slot: Mutex<Option<DropCount>>,
        shutting_down: Atomic<bool>,
    }

    #[pin_data(PinnedDrop)]
    struct CycleFixture {
        drops: Arc<Atomic<u32>>,
        #[pin]
        mbox: Mutex<Option<Arc<CycleFixture>>>,
    }

    #[pinned_drop]
    impl PinnedDrop for CycleFixture {
        fn drop(self: Pin<&mut Self>) {
            self.drops
                .store(self.drops.load(Relaxed).wrapping_add(1), Relaxed);
        }
    }

    impl CycleFixture {
        fn new(drops: Arc<Atomic<u32>>) -> Result<Arc<Self>> {
            Arc::pin_init(
                pin_init!(Self {
                    drops,
                    mbox <- new_mutex!(None),
                }),
                GFP_KERNEL,
            )
        }

        fn remove(&self) {
            *self.mbox.lock() = None;
        }
    }

    #[test]
    fn publish_slot_rejects_after_shutdown_and_duplicate() {
        let box_ = Arc::pin_init(
            pin_init!(SlotBox {
                dev_slot <- new_mutex!(None),
                shutting_down: Atomic::new(false),
            }),
            GFP_KERNEL,
        )
        .unwrap();

        let dropped = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        let mut reg_calls = 0u32;

        // First publish succeeds.
        assert_eq!(
            publish_slot(&box_.dev_slot, &box_.shutting_down, || {
                reg_calls += 1;
                Ok(DropCount(dropped.clone()))
            }),
            Ok(true)
        );
        assert_eq!(reg_calls, 1);
        assert!(box_.dev_slot.lock().is_some());

        // Duplicate publish is a no-op without calling register again.
        assert_eq!(
            publish_slot(&box_.dev_slot, &box_.shutting_down, || {
                reg_calls += 1;
                Ok(DropCount(dropped.clone()))
            }),
            Ok(false)
        );
        assert_eq!(reg_calls, 1);

        // Clear slot, then race shutdown flipping during registration:
        // the newly registered device must be dropped immediately.
        let prev = box_.dev_slot.lock().take();
        drop(prev);
        assert_eq!(dropped.load(Relaxed), 1);

        assert_eq!(
            publish_slot(&box_.dev_slot, &box_.shutting_down, || {
                reg_calls += 1;
                box_.shutting_down.store(true, Relaxed);
                Ok(DropCount(dropped.clone()))
            }),
            Ok(false)
        );
        assert_eq!(reg_calls, 2);
        assert!(box_.dev_slot.lock().is_none());
        assert_eq!(dropped.load(Relaxed), 2);

        // Once shutting_down is set, publish does not even invoke register.
        assert_eq!(
            publish_slot(&box_.dev_slot, &box_.shutting_down, || {
                reg_calls += 1;
                Ok(DropCount(dropped.clone()))
            }),
            Ok(false)
        );
        assert_eq!(reg_calls, 2);
        assert!(box_.dev_slot.lock().is_none());
    }

    #[test]
    fn probe_guard_breaks_arc_cycle_on_attach_error_and_dismisses_on_ok() {
        fn simulated_probe(
            drops: Arc<Atomic<u32>>,
            fail_attach: bool,
        ) -> Result<Arc<CycleFixture>> {
            let data = CycleFixture::new(drops)?;
            *data.mbox.lock() = Some(data.clone());
            let probe_guard = ScopeGuard::new_with_data(data.clone(), |d| d.remove());
            if fail_attach {
                return Err(EIO);
            }
            probe_guard.dismiss();
            Ok(data)
        }

        // Attach failure must break the Arc <-> mailbox cycle via ScopeGuard.
        let drops_err = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        assert_eq!(simulated_probe(drops_err.clone(), true).err(), Some(EIO));
        assert_eq!(drops_err.load(Relaxed), 1);

        // Attach success dismisses the guard; cycle stays intact until remove().
        let drops_ok = Arc::new(Atomic::new(0), GFP_KERNEL).unwrap();
        let live = simulated_probe(drops_ok.clone(), false).unwrap();
        assert_eq!(drops_ok.load(Relaxed), 0);
        live.remove();
        drop(live);
        assert_eq!(drops_ok.load(Relaxed), 1);
    }
}
