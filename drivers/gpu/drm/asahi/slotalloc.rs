// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Generic slot allocator
//!
//! This is a simple allocator to manage fixed-size pools of GPU resources that are transiently
//! required during command execution. Each item resides in a "slot" at a given index. Users borrow
//! and return free items from the available pool.
//!
//! Allocations are "sticky", and return a token that callers can use to request the same slot
//! again later. This allows slots to be lazily invalidated, so that multiple uses by the same user
//! avoid any actual cleanup work.
//!
//! The allocation policy is currently a simple LRU mechanism, doing a full linear scan over the
//! slots when no token was previously provided. This is probably good enough, since in the absence
//! of serious system contention most allocation requests will be immediately fulfilled from the
//! previous slot without doing an LRU scan.

use core::num::NonZeroUsize;
use core::ops::{
    Deref,
    DerefMut, //
};
use kernel::{
    error::{
        code::*,
        Result, //
    },
    prelude::*,
    str::CStr,
    sync::{
        Arc,
        CondVar,
        LockClassKey,
        Mutex, //
    },
};

/// Trait representing a single item within a slot.
pub(crate) trait SlotItem {
    /// Arbitrary user data associated with the SlotAllocator.
    type Data;

    /// Called eagerly when this item is released back into the available pool.
    fn release(&mut self, _data: &mut Self::Data, _slot: u32) {}
}

/// Trivial implementation for users which do not require any slot data nor any allocator data.
impl SlotItem for () {
    type Data = ();
}

/// Represents a current or previous allocation of an item from a slot. Users keep `SlotToken`s
/// around across allocations to request that, if possible, the same slot be reused.
#[derive(Copy, Clone, Debug)]
pub(crate) struct SlotToken {
    time: u64,
    slot: u32,
}

impl SlotToken {
    /// Returns the slot index that this token represents a past assignment to.
    pub(crate) fn last_slot(&self) -> u32 {
        self.slot
    }
}

/// A guard representing active ownership of a slot.
pub(crate) struct Guard<T: SlotItem> {
    item: Option<T>,
    changed: bool,
    token: SlotToken,
    alloc: Arc<SlotAllocatorOuter<T>>,
}

impl<T: SlotItem> Guard<T> {
    /// Returns the active slot owned by this `Guard`.
    pub(crate) fn slot(&self) -> u32 {
        self.token.slot
    }

    /// Returns `true` if the slot changed since the last allocation (or no `SlotToken` was
    /// provided), or `false` if the previously allocated slot was successfully re-acquired with
    /// no other users in the interim.
    pub(crate) fn changed(&self) -> bool {
        self.changed
    }

    /// Returns a `SlotToken` that can be used to re-request the same slot at a later time, after
    /// this `Guard` is dropped.
    pub(crate) fn token(&self) -> SlotToken {
        self.token
    }
}

impl<T: SlotItem> Deref for Guard<T> {
    type Target = T;

    fn deref(&self) -> &Self::Target {
        self.item.as_ref().expect("SlotItem Guard lost our item!")
    }
}

impl<T: SlotItem> DerefMut for Guard<T> {
    fn deref_mut(&mut self) -> &mut Self::Target {
        self.item.as_mut().expect("SlotItem Guard lost our item!")
    }
}

/// A slot item that is currently free.
struct Entry<T: SlotItem> {
    item: T,
    get_time: u64,
    drop_time: u64,
}

/// Inner data for the `SlotAllocator`, protected by a `Mutex`.
struct SlotAllocatorInner<T: SlotItem> {
    data: T::Data,
    slots: KVec<Option<Entry<T>>>,
    get_count: u64,
    drop_count: u64,
    slot_limit: usize,
}

/// A single slot allocator instance.
#[pin_data]
struct SlotAllocatorOuter<T: SlotItem> {
    #[pin]
    inner: Mutex<SlotAllocatorInner<T>>,
    #[pin]
    cond: CondVar,
}

/// A shared reference to a slot allocator instance.
pub(crate) struct SlotAllocator<T: SlotItem>(Arc<SlotAllocatorOuter<T>>);

impl<T: SlotItem> SlotAllocator<T> {
    /// Creates a new `SlotAllocator`, with a fixed number of slots and arbitrary associated data.
    ///
    /// The caller provides a constructor callback which takes a reference to the `T::Data` and
    /// creates a single slot. This is called during construction to create all the initial
    /// items, which then live the lifetime of the `SlotAllocator`.
    pub(crate) fn new(
        num_slots: u32,
        mut data: T::Data,
        mut constructor: impl FnMut(&mut T::Data, u32) -> Option<T>,
        name: &'static CStr,
        lock_key1: Pin<&'static LockClassKey>,
        lock_key2: Pin<&'static LockClassKey>,
    ) -> Result<SlotAllocator<T>> {
        let mut slots = KVec::with_capacity(num_slots as usize, GFP_KERNEL)?;

        for i in 0..num_slots {
            slots
                .push(
                    constructor(&mut data, i).map(|item| Entry {
                        item,
                        get_time: 0,
                        drop_time: 0,
                    }),
                    GFP_KERNEL,
                )
                .expect("try_push() failed after reservation");
        }

        let inner = SlotAllocatorInner {
            data,
            slots,
            get_count: 0,
            drop_count: 0,
            slot_limit: usize::MAX,
        };

        let alloc = Arc::pin_init(
            pin_init!(SlotAllocatorOuter {
                // SAFETY: `mutex_init!` is called below.
                inner <- Mutex::new(inner, name, lock_key1),
                // SAFETY: `condvar_init!` is called below.
                cond <- CondVar::new(name, lock_key2),
            }),
            GFP_KERNEL,
        )?;

        Ok(SlotAllocator(alloc))
    }

    /// Calls a callback on the inner data associated with this allocator, taking the lock.
    pub(crate) fn with_inner<RetVal>(&self, cb: impl FnOnce(&mut T::Data) -> RetVal) -> RetVal {
        let mut inner = self.0.inner.lock();
        cb(&mut inner.data)
    }

    /// Set the slot limit for this allocator. New bindings will not use slots above
    /// this threshold.
    pub(crate) fn set_limit(&self, limit: Option<NonZeroUsize>) {
        let mut inner = self.0.inner.lock();
        let old_limit = inner.slot_limit;
        let new_limit = limit.unwrap_or(NonZeroUsize::MAX).get();
        inner.slot_limit = new_limit;
        if new_limit > old_limit {
            self.0.cond.notify_all();
        }
    }

    /// Gets a fresh slot, optionally reusing a previous allocation if a `SlotToken` is provided.
    ///
    /// Blocks if no slots are free.
    pub(crate) fn get(&self, token: Option<SlotToken>) -> Result<Guard<T>> {
        self.get_inner(token, |_a, _b| Ok(()))
    }

    /// Gets a fresh slot, optionally reusing a previous allocation if a `SlotToken` is provided.
    ///
    /// Blocks if no slots are free.
    ///
    /// This version allows the caller to pass in a callback that gets a mutable reference to the
    /// user data for the allocator and the freshly acquired slot, which is called before the
    /// allocator lock is released. This can be used to perform bookkeeping associated with
    /// specific slots (such as tracking their current owner).
    pub(crate) fn get_inner(
        &self,
        token: Option<SlotToken>,
        cb: impl FnOnce(&mut T::Data, &mut Guard<T>) -> Result<()>,
    ) -> Result<Guard<T>> {
        self.get_inner_impl(token, cb, true)
    }

    /// Gets a slot without waiting; returns ENOSPC when every slot is held.
    pub(crate) fn try_get(&self, token: Option<SlotToken>) -> Result<Guard<T>> {
        self.get_inner_impl(token, |_a, _b| Ok(()), false)
    }

    fn rollback_guard(
        inner: &mut SlotAllocatorInner<T>,
        cond: &CondVar,
        guard: &mut Guard<T>,
        orig_get_time: u64,
        orig_drop_time: u64,
    ) {
        let slot = guard.token.slot;
        let mut item = guard.item.take().expect("SlotItem Guard lost our item!");
        item.release(&mut inner.data, slot);
        inner.slots[slot as usize] = Some(Entry {
            item,
            get_time: orig_get_time,
            drop_time: orig_drop_time,
        });
        cond.notify_one();
    }

    fn get_inner_impl(
        &self,
        token: Option<SlotToken>,
        cb: impl FnOnce(&mut T::Data, &mut Guard<T>) -> Result<()>,
        wait: bool,
    ) -> Result<Guard<T>> {
        let mut inner = self.0.inner.lock();

        if let Some(token) = token {
            let idx = token.slot as usize;
            if idx < inner.slot_limit {
                let matches = inner
                    .slots
                    .get(idx)
                    .and_then(Option::as_ref)
                    .is_some_and(|entry| entry.get_time == token.time);
                if matches {
                    let entry = inner.slots[idx].take().unwrap();
                    let orig_get_time = entry.get_time;
                    let orig_drop_time = entry.drop_time;
                    let mut guard = Guard {
                        item: Some(entry.item),
                        token,
                        changed: false,
                        alloc: self.0.clone(),
                    };
                    if let Err(err) = cb(&mut inner.data, &mut guard) {
                        Self::rollback_guard(
                            &mut inner,
                            &self.0.cond,
                            &mut guard,
                            orig_get_time,
                            orig_drop_time,
                        );
                        return Err(err);
                    }
                    return Ok(guard);
                }
            }
        }

        let mut first = true;
        let slot = loop {
            let mut oldest_time = u64::MAX;
            let mut oldest_slot = 0u32;

            for (i, slot) in inner.slots.iter().enumerate() {
                if i >= inner.slot_limit {
                    break;
                }
                if let Some(slot) = slot.as_ref() {
                    if slot.drop_time < oldest_time {
                        oldest_slot = i as u32;
                        oldest_time = slot.drop_time;
                    }
                }
            }

            if oldest_time == u64::MAX {
                if !wait {
                    return Err(ENOSPC);
                }
                if first && inner.slot_limit == usize::MAX {
                    pr_warn!(
                        "{}: out of slots, blocking\n",
                        core::any::type_name::<Self>()
                    );
                }
                first = false;
                if self.0.cond.wait_interruptible(&mut inner) {
                    if inner
                        .slots
                        .iter()
                        .take(inner.slot_limit)
                        .any(Option::is_some)
                    {
                        self.0.cond.notify_one();
                    }
                    return Err(ERESTARTSYS);
                }
            } else {
                break oldest_slot;
            }
        };

        let new_time = inner.get_count + 1;
        let entry = inner.slots[slot as usize]
            .take()
            .expect("Someone stole our slot?");
        let orig_get_time = entry.get_time;
        let orig_drop_time = entry.drop_time;

        let mut guard = Guard {
            item: Some(entry.item),
            changed: true,
            token: SlotToken {
                time: new_time,
                slot,
            },
            alloc: self.0.clone(),
        };

        if let Err(err) = cb(&mut inner.data, &mut guard) {
            Self::rollback_guard(
                &mut inner,
                &self.0.cond,
                &mut guard,
                orig_get_time,
                orig_drop_time,
            );
            return Err(err);
        }

        inner.get_count = new_time;
        Ok(guard)
    }
}

impl<T: SlotItem> Clone for SlotAllocator<T> {
    fn clone(&self) -> Self {
        SlotAllocator(self.0.clone())
    }
}

impl<T: SlotItem> Drop for Guard<T> {
    fn drop(&mut self) {
        let Some(mut item) = self.item.take() else {
            return;
        };
        let mut inner = self.alloc.inner.lock();
        if inner.slots[self.token.slot as usize].is_some() {
            pr_crit!(
                "{}: tried to return an item into a full slot ({})\n",
                core::any::type_name::<Self>(),
                self.token.slot
            );
        } else {
            inner.drop_count += 1;
            item.release(&mut inner.data, self.token.slot);
            inner.slots[self.token.slot as usize] = Some(Entry {
                item,
                get_time: self.token.time,
                drop_time: inner.drop_count,
            });
            self.alloc.cond.notify_one();
        }
    }
}

#[::kernel::macros::kunit_tests(asahi_slotalloc)]
mod tests {
    use super::*;

    struct TestData {
        owner: Option<u32>,
        releases: u32,
    }

    struct TestItem;

    impl SlotItem for TestItem {
        type Data = TestData;

        fn release(&mut self, data: &mut Self::Data, _slot: u32) {
            data.owner = None;
            data.releases += 1;
        }
    }

    fn make_allocator(num_slots: u32) -> SlotAllocator<TestItem> {
        SlotAllocator::new(
            num_slots,
            TestData {
                owner: None,
                releases: 0,
            },
            |_data, _slot| Some(TestItem),
            c"asahi_slotalloc_test",
            kernel::static_lock_class!(),
            kernel::static_lock_class!(),
        )
        .unwrap()
    }

    #[test]
    fn test_get_inner_lru_cb_error_no_deadlock_and_restores_slot() {
        let alloc = make_allocator(1);

        let err = alloc.get_inner(None, |data, guard| {
            assert!(guard.changed());
            data.owner = Some(guard.slot());
            Err(ENOMEM)
        });
        assert!(err.is_err());

        // Rollback released the slot without deadlocking; it stays acquirable.
        let guard = alloc.try_get(None).unwrap();
        assert_eq!(guard.slot(), 0);
        assert!(guard.changed());
        drop(guard);

        let inner = alloc.0.inner.lock();
        assert_eq!(inner.data.owner, None);
        assert_eq!(inner.data.releases, 2);
    }

    #[test]
    fn test_get_inner_token_reuse_cb_error_no_deadlock_and_preserves_token() {
        let alloc = make_allocator(2);

        let first = alloc.get(None).unwrap();
        let token = first.token();
        drop(first);

        let err = alloc.get_inner(Some(token), |data, guard| {
            assert!(!guard.changed());
            assert_eq!(guard.slot(), token.last_slot());
            data.owner = Some(guard.slot());
            Err(ENOMEM)
        });
        assert!(err.is_err());

        // Original Entry get_time/drop_time are preserved so token reuse still hits.
        let reused = alloc.try_get(Some(token)).unwrap();
        assert!(!reused.changed());
        assert_eq!(reused.slot(), token.last_slot());
        drop(reused);

        let inner = alloc.0.inner.lock();
        assert_eq!(inner.data.owner, None);
        assert_eq!(inner.data.releases, 3);
    }

    #[test]
    fn test_get_inner_lru_cb_error_preserves_prior_token() {
        let alloc = make_allocator(1);

        let first = alloc.get(None).unwrap();
        let token = first.token();
        drop(first);

        // Fail an un-tokenized LRU acquire on the same slot.
        let err = alloc.get_inner(None, |data, guard| {
            assert!(guard.changed());
            data.owner = Some(guard.slot());
            Err(ENOMEM)
        });
        assert!(err.is_err());

        // Prior token still hits with changed == false because the failed acquire rolled back.
        let reused = alloc.try_get(Some(token)).unwrap();
        assert!(!reused.changed());
        assert_eq!(reused.slot(), token.last_slot());
    }

    #[test]
    fn test_get_inner_out_of_bounds_token_slot_no_panic() {
        let alloc = make_allocator(2);
        let oob_token = SlotToken { time: 1, slot: 99 };

        let guard = alloc.try_get(Some(oob_token)).unwrap();
        assert!(guard.changed());
        assert!(guard.slot() < 2);
        drop(guard);

        let empty_alloc = make_allocator(0);
        let zero_token = SlotToken { time: 1, slot: 0 };
        assert!(empty_alloc.try_get(Some(zero_token)).is_err());
    }

    #[test]
    fn test_set_limit_raise_wakes_blocked_waiter() -> Result {
        use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
        use kernel::time::{delay::fsleep, Delta};
        use kernel::workqueue;

        let alloc = make_allocator(2);
        alloc.set_limit(NonZeroUsize::new(1));

        // Hold slot 0 so slot 1 is the only free slot, initially excluded by slot_limit == 1.
        let held = alloc.get(None)?;
        assert_eq!(held.slot(), 0);
        assert!(alloc.try_get(None).is_err());

        let started = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let acquired = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let got_slot = Arc::new(AtomicU32::new(u32::MAX), GFP_KERNEL)?;

        let alloc_w = alloc.clone();
        let started_w = started.clone();
        let acquired_w = acquired.clone();
        let got_slot_w = got_slot.clone();

        workqueue::system_dfl()
            .try_spawn(GFP_KERNEL, move || {
                started_w.store(true, Ordering::Release);
                if let Ok(guard) = alloc_w.get(None) {
                    got_slot_w.store(guard.slot(), Ordering::Release);
                    drop(guard);
                    acquired_w.store(true, Ordering::Release);
                }
            })
            .map_err(|_| ENOMEM)?;

        // Wait until the worker has entered get() and parked on the condvar.
        let mut waited_ms = 0u32;
        while !started.load(Ordering::Acquire) && waited_ms < 500 {
            fsleep(Delta::from_millis(1));
            waited_ms += 1;
        }
        assert!(started.load(Ordering::Acquire));
        fsleep(Delta::from_millis(20));
        assert!(!acquired.load(Ordering::Acquire));

        // Raising slot_limit while slot 0 is still held must wake the waiter for slot 1.
        alloc.set_limit(None);

        waited_ms = 0;
        while !acquired.load(Ordering::Acquire) && waited_ms < 1000 {
            fsleep(Delta::from_millis(1));
            waited_ms += 1;
        }
        assert!(acquired.load(Ordering::Acquire));
        assert_eq!(got_slot.load(Ordering::Acquire), 1);

        drop(held);
        Ok(())
    }

    #[test]
    fn test_signal_exit_relays_wakeup_when_slot_available_within_limit() -> Result {
        use core::sync::atomic::{AtomicBool, AtomicU32, Ordering};
        use kernel::time::{delay::fsleep, Delta};
        use kernel::workqueue;

        struct CleanupGuard {
            alloc: SlotAllocator<TestItem>,
            held: Option<Guard<TestItem>>,
            held2: Option<Guard<TestItem>>,
            a_spawned: bool,
            a_done: Arc<AtomicBool>,
            b_spawned: bool,
            b_done: Arc<AtomicBool>,
        }

        impl Drop for CleanupGuard {
            fn drop(&mut self) {
                drop(self.held.take());
                drop(self.held2.take());
                self.alloc.0.cond.notify_all();

                let mut waited_ms = 0u32;
                while ((self.a_spawned && !self.a_done.load(Ordering::Acquire))
                    || (self.b_spawned && !self.b_done.load(Ordering::Acquire)))
                    && waited_ms < 2000
                {
                    fsleep(Delta::from_millis(1));
                    waited_ms += 1;
                }
            }
        }

        let alloc = make_allocator(2);
        alloc.set_limit(NonZeroUsize::new(1));

        // Hold slot 0: slot 1 is free, but outside slot_limit == 1 -> no relay.
        let held = alloc.get(None)?;
        assert_eq!(held.slot(), 0);
        {
            let inner = alloc.0.inner.lock();
            assert!(!inner
                .slots
                .iter()
                .take(inner.slot_limit)
                .any(Option::is_some));
        }

        // Raise slot_limit to 2: slot 1 is now free within limit -> relay applies.
        alloc.set_limit(None);
        {
            let inner = alloc.0.inner.lock();
            assert!(inner
                .slots
                .iter()
                .take(inner.slot_limit)
                .any(Option::is_some));
        }

        // Hold both slots so no slot is available.
        let held2 = alloc.get(None)?;
        assert_eq!(held2.slot(), 1);
        {
            let inner = alloc.0.inner.lock();
            assert!(!inner
                .slots
                .iter()
                .take(inner.slot_limit)
                .any(Option::is_some));
        }

        // Exclusive-wakeup handoff: park waiter A first, then waiter B in `get()`.
        // Dropping `held` emits a single `notify_one()` that wakes waiter A;
        // waiter A declines the slot (as on ERESTARTSYS) and relays `notify_one()`
        // because a slot is available within `slot_limit`, waking waiter B.
        let a_started = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let a_relayed = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let a_done = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let b_started = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let b_acquired = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let b_done = Arc::new(AtomicBool::new(false), GFP_KERNEL)?;
        let b_slot = Arc::new(AtomicU32::new(u32::MAX), GFP_KERNEL)?;

        let mut cleanup = CleanupGuard {
            alloc: alloc.clone(),
            held: Some(held),
            held2: Some(held2),
            a_spawned: false,
            a_done: a_done.clone(),
            b_spawned: false,
            b_done: b_done.clone(),
        };

        let alloc_a = alloc.clone();
        let a_started_w = a_started.clone();
        let a_relayed_w = a_relayed.clone();
        let a_done_w = a_done.clone();
        workqueue::system_dfl()
            .try_spawn(GFP_KERNEL, move || {
                {
                    let mut inner = alloc_a.0.inner.lock();
                    a_started_w.store(true, Ordering::Release);
                    while !inner
                        .slots
                        .iter()
                        .take(inner.slot_limit)
                        .any(Option::is_some)
                    {
                        if alloc_a.0.cond.wait_interruptible(&mut inner) {
                            break;
                        }
                    }
                    if inner
                        .slots
                        .iter()
                        .take(inner.slot_limit)
                        .any(Option::is_some)
                    {
                        a_relayed_w.store(true, Ordering::Release);
                        alloc_a.0.cond.notify_one();
                    }
                }
                a_done_w.store(true, Ordering::Release);
            })
            .map_err(|_| ENOMEM)?;
        cleanup.a_spawned = true;

        let mut waited_ms = 0u32;
        while !a_started.load(Ordering::Acquire) && waited_ms < 1000 {
            fsleep(Delta::from_millis(1));
            waited_ms += 1;
        }
        let a_started_ok = a_started.load(Ordering::Acquire);

        let mut b_started_ok = false;
        let mut b_not_acquired_early = false;
        if a_started_ok {
            // Waiter A sets `a_started` while holding `inner` and only drops
            // `inner` after `prepare_to_wait_exclusive()` enqueues it on `cond`.
            // Acquiring `inner` here guarantees waiter A is already queued
            // before waiter B is spawned.
            drop(alloc.0.inner.lock());

            let alloc_b = alloc.clone();
            let b_started_w = b_started.clone();
            let b_acquired_w = b_acquired.clone();
            let b_done_w = b_done.clone();
            let b_slot_w = b_slot.clone();
            workqueue::system_dfl()
                .try_spawn(GFP_KERNEL, move || {
                    b_started_w.store(true, Ordering::Release);
                    if let Ok(guard) = alloc_b.get(None) {
                        b_slot_w.store(guard.slot(), Ordering::Release);
                        drop(guard);
                        b_acquired_w.store(true, Ordering::Release);
                    }
                    b_done_w.store(true, Ordering::Release);
                })
                .map_err(|_| ENOMEM)?;
            cleanup.b_spawned = true;

            waited_ms = 0;
            while !b_started.load(Ordering::Acquire) && waited_ms < 1000 {
                fsleep(Delta::from_millis(1));
                waited_ms += 1;
            }
            b_started_ok = b_started.load(Ordering::Acquire);
            if b_started_ok {
                fsleep(Delta::from_millis(20));
                b_not_acquired_early = !b_acquired.load(Ordering::Acquire);
            }

            if b_not_acquired_early {
                // Release slot 0: wakes waiter A, whose relay wakes waiter B.
                drop(cleanup.held.take());

                waited_ms = 0;
                while (!b_acquired.load(Ordering::Acquire) || !a_done.load(Ordering::Acquire))
                    && waited_ms < 1000
                {
                    fsleep(Delta::from_millis(1));
                    waited_ms += 1;
                }
            }
        }

        let b_acquired_ok = b_acquired.load(Ordering::Acquire);
        let b_slot_val = b_slot.load(Ordering::Acquire);
        let a_relayed_ok = a_relayed.load(Ordering::Acquire);

        // Release any remaining slots, wake all waiters, and join both workers
        // before running assertions (KUnit `assert!` aborts without unwinding).
        drop(cleanup);

        assert!(a_started_ok);
        assert!(b_started_ok);
        assert!(b_not_acquired_early);
        assert!(b_acquired_ok);
        assert_eq!(b_slot_val, 0);
        assert!(a_relayed_ok);
        assert!(a_done.load(Ordering::Acquire));
        assert!(b_done.load(Ordering::Acquire));
        Ok(())
    }
}
