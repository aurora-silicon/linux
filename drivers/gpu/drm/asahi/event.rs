// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! GPU event manager
//!
//! The GPU firmware manages work completion by using event objects (Apple calls them "stamps"),
//! which are monotonically incrementing counters. There are a fixed number of objects, and
//! they are managed with a `SlotAllocator`.
//!
//! This module manages the set of available events and lets users compute expected values.
//! It also manages signaling owners when the GPU firmware reports that an event fired.

use crate::debug::*;
use crate::fw::types::*;
use crate::{
    gpu,
    slotalloc,
    workqueue, //
};
use core::cmp;
use core::sync::atomic::Ordering;
use kernel::prelude::*;
use kernel::sync::Arc;
use kernel::{
    c_str,
    static_lock_class, //
};

const DEBUG_CLASS: DebugFlags = DebugFlags::Event;

/// Number of events managed by the firmware.
const NUM_EVENTS: u32 = 128;

/// Inner data associated with a given event slot.
pub(crate) struct EventInner {
    /// CPU pointer to the driver notification event stamp
    stamp: *const AtomicU32,
    /// GPU pointer to the driver notification event stamp
    gpu_stamp: GpuWeakPointer<Stamp>,
    /// GPU pointer to the firmware-internal event stamp
    gpu_fw_stamp: GpuWeakPointer<FwStamp>,
    /// CPU pointer to the firmware-internal event stamp, read only for diagnostics
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    fw_stamp: *const AtomicU32,
}

/// SAFETY: The event slots are safe to send across threads.
unsafe impl Send for EventInner {}

/// Alias for an event token, which allows requesting the same event.
pub(crate) type Token = slotalloc::SlotToken;
/// Alias for an allocated `Event` that has a slot.
pub(crate) type Event = slotalloc::Guard<EventInner>;

/// Represents a given stamp value for an event.
#[derive(Eq, PartialEq, Copy, Clone, Debug)]
#[repr(transparent)]
pub(crate) struct EventValue(u32);

impl EventValue {
    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn from_raw(raw: u32) -> Self {
        EventValue(raw)
    }

    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    pub(crate) fn raw(self) -> u32 {
        self.0
    }

    /// Returns the `EventValue` that succeeds this one.
    pub(crate) fn next(&self) -> EventValue {
        EventValue(self.0.wrapping_add(0x100))
    }

    /// Increments this `EventValue` in place.
    pub(crate) fn increment(&mut self) {
        self.0 = self.0.wrapping_add(0x100);
    }

    /// Computes the delta between this event and another event, rounding up
    /// any positive sub-step low bits (`0x01..=0xff`) so partially-advanced
    /// firmware stamps never undercount in-flight command slots.
    pub(crate) fn delta(&self, other: &EventValue) -> i32 {
        let diff = i64::from(self.0.wrapping_sub(other.0) as i32);
        ((diff + 0xff) >> 8) as i32
    }
}

impl PartialOrd for EventValue {
    fn partial_cmp(&self, other: &Self) -> Option<cmp::Ordering> {
        Some(self.cmp(other))
    }
}

impl Ord for EventValue {
    fn cmp(&self, other: &Self) -> cmp::Ordering {
        (self.0.wrapping_sub(other.0) as i32).cmp(&0)
    }
}

impl EventInner {
    /// Returns the GPU pointer to the driver notification stamp
    pub(crate) fn stamp_pointer(&self) -> GpuWeakPointer<Stamp> {
        self.gpu_stamp
    }

    /// Returns the GPU pointer to the firmware internal stamp
    pub(crate) fn fw_stamp_pointer(&self) -> GpuWeakPointer<FwStamp> {
        self.gpu_fw_stamp
    }

    /// Fetches the current event value from shared memory
    pub(crate) fn current(&self) -> EventValue {
        // SAFETY: The pointer is always valid as constructed in
        // EventManager below, and outside users cannot construct
        // new EventInners, nor move or copy them, and Guards as
        // returned by the SlotAllocator hold a reference to the
        // SlotAllocator containing the EventManagerInner, which
        // keeps the GpuObject the stamp is contained within alive.
        EventValue(unsafe { &*self.stamp }.load(Ordering::Acquire))
    }

    /// Read a completion stamp written by an agent outside the CPU coherency domain.
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    pub(crate) fn current_noncoherent(&self) -> EventValue {
        crate::pgtable::clean_invalidate_poc(self.stamp.cast(), core::mem::size_of::<u32>());
        crate::pgtable::poc_barrier();
        self.current()
    }

    /// Read the firmware-internal stamp (what stamp barriers wait on), for diagnostics only.
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    pub(crate) fn current_fw_noncoherent(&self) -> EventValue {
        crate::pgtable::clean_invalidate_poc(self.fw_stamp.cast(), core::mem::size_of::<u32>());
        crate::pgtable::poc_barrier();
        // SAFETY: as for `current`: the pointer names this slot's word of the EventManager's
        // firmware stamp array, which the slot allocator's guard keeps alive.
        EventValue(unsafe { &*self.fw_stamp }.load(Ordering::Acquire))
    }
}

impl slotalloc::SlotItem for EventInner {
    type Data = EventManagerInner;

    fn release(&mut self, data: &mut Self::Data, slot: u32) {
        mod_pr_debug!("EventManager: Released slot {}\n", slot);
        data.owners[slot as usize] = None;
    }
}

/// Returns the owner registered for `slot`. Slot numbers come from firmware messages, so one
/// outside the table is treated like an empty slot instead of being trusted as an index.
pub(crate) fn slot_owner<T: Clone>(owners: &[Option<T>], slot: u32) -> Option<T> {
    owners.get(slot as usize).and_then(|owner| owner.as_ref().cloned())
}

/// Returns how many event slots currently have an active workqueue owner.
pub(crate) fn count_live_owners<T>(owners: &[Option<T>]) -> usize {
    owners.iter().filter(|owner| owner.is_some()).count()
}

/// Fails every live event owner by looking up each slot individually without
/// allocating while holding the table lock or inside a fence-signalling path.
fn fail_all_slots<T>(
    num_slots: u32,
    mut get_owner: impl FnMut(u32) -> Option<T>,
    mut fail_owner: impl FnMut(&T) -> bool,
) {
    for slot in 0..num_slots {
        if let Some(wq) = get_owner(slot) {
            if fail_owner(&wq) {
                // Keep the queue and its ring until reboot; pinned commands retain their
                // VM guards and bindings because firmware DMA has not been ruled out.
                core::mem::forget(wq);
            }
        }
    }
}

/// Inner data for the event manager, to be protected by the SlotAllocator lock.
pub(crate) struct EventManagerInner {
    stamps: GpuArray<Stamp>,
    fw_stamps: GpuArray<FwStamp>,
    // Note: Use dyn to avoid having to version this entire module.
    owners: KVec<Option<Arc<dyn workqueue::WorkQueue + Send + Sync>>>,
}

/// Top-level EventManager object.
pub(crate) struct EventManager {
    // Drop order: destroy the retirement workqueue first so all retired
    // commands drop cleanly before the allocator/stamps are torn down.
    retire_queue: workqueue::RetireQueue,
    alloc: slotalloc::SlotAllocator<EventInner>,
}

impl EventManager {
    /// Create a new EventManager.
    #[inline(never)]
    pub(crate) fn new(alloc: &mut gpu::KernelAllocators) -> Result<EventManager> {
        let retire_queue = workqueue::RetireQueue::new()?;
        let mut owners = KVec::new();
        for _i in 0..(NUM_EVENTS as usize) {
            owners.push(None, GFP_KERNEL)?;
        }
        let inner = EventManagerInner {
            stamps: alloc.shared.array_empty(NUM_EVENTS as usize)?,
            fw_stamps: alloc.private.array_empty(NUM_EVENTS as usize)?,
            owners,
        };

        for slot in 0..NUM_EVENTS {
            inner.stamps[slot as usize]
                .0
                .store(slot << 24, Ordering::Relaxed);
        }

        Ok(EventManager {
            retire_queue,
            alloc: slotalloc::SlotAllocator::new(
                NUM_EVENTS,
                inner,
                |inner: &mut EventManagerInner, slot| {
                    Some(EventInner {
                        stamp: &inner.stamps[slot as usize].0,
                        gpu_stamp: inner.stamps.weak_item_pointer(slot as usize),
                        gpu_fw_stamp: inner.fw_stamps.weak_item_pointer(slot as usize),
                        #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
                        fw_stamp: &inner.fw_stamps[slot as usize].0,
                    })
                },
                c_str!("EventManager::SlotAllocator"),
                static_lock_class!(),
                static_lock_class!(),
            )?,
        })
    }

    /// Hand off retired commands for coalesced local-CPU deferred drop.
    pub(crate) fn retire(&self, batch: workqueue::RetiredWorkList) {
        self.retire_queue.retire(batch);
    }

    /// Gets a free `Event`, optionally trying to reuse the last one allocated by this caller.
    pub(crate) fn get(
        &self,
        token: Option<Token>,
        owner: Arc<dyn workqueue::WorkQueue + Send + Sync>,
    ) -> Result<Event> {
        let ev = self.alloc.get_inner(token, |inner, ev| {
            mod_pr_debug!(
                "EventManager: Registered owner {:p} on slot {}\n",
                &*owner,
                ev.slot()
            );
            inner.owners[ev.slot() as usize] = Some(owner);
            Ok(())
        })?;
        Ok(ev)
    }

    /// Make freshly initialized stamps visible before a non-coherent firmware starts.
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    pub(crate) fn sync_initial_stamps(&self) {
        self.alloc.with_inner(|inner| {
            let stamps = inner.stamps.as_slice();
            let fw_stamps = inner.fw_stamps.as_slice();
            crate::pgtable::clean_poc(stamps.as_ptr().cast(), core::mem::size_of_val(stamps));
            crate::pgtable::clean_poc(fw_stamps.as_ptr().cast(), core::mem::size_of_val(fw_stamps));
        });
        crate::pgtable::poc_barrier();
    }

    /// Reserve the normal stamp pair for a kernel queue that polls its own completion.
    #[cfg(CONFIG_DRM_ASAHI_G14_V27_2)]
    pub(crate) fn try_get_polled(&self) -> Result<Event> {
        self.alloc.try_get(None)
    }

    /// Signals an event by slot, indicating completion (of one or more commands).
    pub(crate) fn signal(&self, slot: u32) {
        match self
            .alloc
            .with_inner(|inner| slot_owner(&inner.owners, slot))
        {
            Some(owner) => {
                owner.signal();
            }
            None => {
                mod_pr_debug!("EventManager: Received event for empty slot {}\n", slot);
            }
        }
    }

    /// Marks the owner of an event as having lost its work due to a GPU error.
    pub(crate) fn mark_error(&self, slot: u32, wait_value: u32, error: workqueue::WorkError) {
        match self
            .alloc
            .with_inner(|inner| slot_owner(&inner.owners, slot))
        {
            Some(owner) => {
                owner.mark_error(EventValue(wait_value), error);
            }
            None => {
                pr_err!("Received error for empty slot {}\n", slot);
            }
        }
    }

    /// Returns a reference to the workqueue owning an event.
    pub(crate) fn get_owner(
        &self,
        slot: u32,
    ) -> Option<Arc<dyn workqueue::WorkQueue + Send + Sync>> {
        self.alloc
            .with_inner(|inner| slot_owner(&inner.owners, slot))
    }

    /// Fail all commands, used when the GPU crashes.
    pub(crate) fn fail_all(&self, error: workqueue::WorkError) {
        fail_all_slots(
            NUM_EVENTS,
            |slot| self.get_owner(slot),
            |wq| wq.fail_all(error),
        );
    }

    /// Returns the number of event slots currently owned by active workqueues.
    pub(crate) fn live_slots(&self) -> usize {
        self.alloc.with_inner(|inner| count_live_owners(&inner.owners))
    }

    /// Resets all event stamps and owners before a cold firmware restart.
    pub(crate) fn reset_for_cold_restart(&self) {
        drain_slots_outside_lock(NUM_EVENTS as usize, |start, batch| {
            self.alloc.with_inner(|inner| {
                for (offset, dst) in batch.iter_mut().enumerate() {
                    let slot = start + offset;
                    inner.stamps[slot]
                        .0
                        .store((slot as u32) << 24, Ordering::Relaxed);
                    inner.fw_stamps[slot].0.store(0, Ordering::Relaxed);
                    *dst = inner.owners[slot].take();
                }
            });
        });
    }
}

/// Moves slot owners out of a locked table in fixed-size stack batches and drops
/// them after each lock release, preventing self-deadlock if dropping an owner
/// releases its `slotalloc::Guard`.
fn drain_slots_outside_lock<T>(
    total: usize,
    mut take_batch: impl FnMut(usize, &mut [Option<T>]),
) {
    const BATCH: usize = 16;
    let mut start = 0usize;

    while start < total {
        let len = cmp::min(BATCH, total - start);
        let mut dropped: [Option<T>; BATCH] = [const { None }; BATCH];
        take_batch(start, &mut dropped[..len]);
        drop(dropped);
        start += len;
    }
}

#[kunit_tests(asahi_event_slot_owner)]
mod tests {
    use super::{
        count_live_owners, drain_slots_outside_lock, fail_all_slots, slot_owner, EventValue,
        NUM_EVENTS,
    };
    use crate::slotalloc;
    use core::sync::atomic::{AtomicU32, Ordering};
    use kernel::{
        c_str,
        dma_fence::SignallingGuard,
        new_mutex,
        prelude::*,
        static_lock_class,
        sync::{Arc, Mutex},
    };

    #[test]
    fn firmware_slot_outside_the_table_has_no_owner() {
        let owners = [Some(7u32), None];
        assert_eq!(slot_owner(&owners, 0), Some(7));
        assert_eq!(slot_owner(&owners, 1), None);
        assert_eq!(slot_owner(&owners, 2), None);
        assert_eq!(slot_owner(&owners, u32::MAX), None);
    }

    #[test]
    fn count_live_owners_tracks_occupied_slots() {
        assert_eq!(count_live_owners::<u32>(&[None, None]), 0);
        assert_eq!(count_live_owners(&[Some(1u32), None, Some(2u32)]), 2);
    }

    #[test]
    fn fail_all_slots_forgets_only_pinned_owners() {
        struct PinProbe<'a> {
            slot: u32,
            pinned: bool,
            dropped: &'a AtomicU32,
        }

        impl Drop for PinProbe<'_> {
            fn drop(&mut self) {
                self.dropped.fetch_add(1, Ordering::Relaxed);
            }
        }

        let dropped_unpinned = AtomicU32::new(0);
        let dropped_pinned = AtomicU32::new(0);
        let mut visited = [u32::MAX; 4];
        let mut count = 0usize;

        fail_all_slots(
            5,
            |slot| match slot {
                0 => Some(PinProbe {
                    slot,
                    pinned: false,
                    dropped: &dropped_unpinned,
                }),
                2 => Some(PinProbe {
                    slot,
                    pinned: true,
                    dropped: &dropped_pinned,
                }),
                4 => Some(PinProbe {
                    slot,
                    pinned: false,
                    dropped: &dropped_unpinned,
                }),
                _ => None,
            },
            |probe| {
                visited[count] = probe.slot;
                count += 1;
                probe.pinned
            },
        );

        assert_eq!(count, 3);
        assert_eq!(&visited[..count], &[0, 2, 4]);
        assert_eq!(dropped_unpinned.load(Ordering::Relaxed), 2);
        assert_eq!(dropped_pinned.load(Ordering::Relaxed), 0);
    }

    #[test]
    fn fail_all_slots_runs_under_dma_fence_signalling_without_holding_slot_lock() {
        struct TestSlot;

        struct TestTable {
            owners: KVec<Option<Arc<TestWq>>>,
        }

        #[pin_data]
        struct TestWq {
            failed: AtomicU32,
            #[pin]
            guard: Mutex<Option<slotalloc::Guard<TestSlot>>>,
        }

        impl slotalloc::SlotItem for TestSlot {
            type Data = TestTable;

            fn release(&mut self, data: &mut Self::Data, slot: u32) {
                data.owners[slot as usize] = None;
            }
        }

        let mut owners = KVec::new();
        for _ in 0..(NUM_EVENTS as usize) {
            owners.push(None, GFP_KERNEL).unwrap();
        }
        let alloc = slotalloc::SlotAllocator::new(
            NUM_EVENTS,
            TestTable { owners },
            |_, _| Some(TestSlot),
            c_str!("EventManager::TestSlotAllocator"),
            static_lock_class!(),
            static_lock_class!(),
        )
        .unwrap();

        let make_wq = || {
            Arc::pin_init(
                pin_init!(TestWq {
                    failed: AtomicU32::new(0),
                    guard <- new_mutex!(None),
                }),
                GFP_KERNEL,
            )
            .unwrap()
        };

        let wq0 = make_wq();
        let wq1 = make_wq();
        let wq2 = make_wq();

        // Populate sparse slots, including a gap between occupied slots.
        let g0 = alloc
            .get_inner(None, |data, ev| {
                data.owners[ev.slot() as usize] = Some(wq0.clone());
                Ok(())
            })
            .unwrap();
        let gap = alloc.get(None).unwrap();
        let g1 = alloc
            .get_inner(None, |data, ev| {
                data.owners[ev.slot() as usize] = Some(wq1.clone());
                Ok(())
            })
            .unwrap();
        let g2 = alloc
            .get_inner(None, |data, ev| {
                data.owners[ev.slot() as usize] = Some(wq2.clone());
                Ok(())
            })
            .unwrap();
        drop(gap);

        *wq0.guard.lock() = Some(g0);
        *wq1.guard.lock() = Some(g1);
        *wq2.guard.lock() = Some(g2);

        assert_eq!(alloc.with_inner(|d| count_live_owners(&d.owners)), 3);

        // Execute fail_all_slots inside a dma_fence signalling critical section.
        // Releasing each guard re-acquires the SlotAllocator lock, proving the
        // lock is dropped before fail_owner runs and no GFP_KERNEL allocation occurs.
        {
            let _sig = SignallingGuard::new();
            fail_all_slots(
                NUM_EVENTS,
                |slot| alloc.with_inner(|d| slot_owner(&d.owners, slot)),
                |wq| {
                    wq.failed.fetch_add(1, Ordering::Relaxed);
                    let guard = wq.guard.lock().take();
                    drop(guard);
                    false
                },
            );
        }

        assert_eq!(wq0.failed.load(Ordering::Relaxed), 1);
        assert_eq!(wq1.failed.load(Ordering::Relaxed), 1);
        assert_eq!(wq2.failed.load(Ordering::Relaxed), 1);
        assert_eq!(alloc.with_inner(|d| count_live_owners(&d.owners)), 0);
    }

    #[test]
    fn event_value_ord_is_antisymmetric_across_low_bits_and_wrap() {
        let cmd = EventValue::from_raw(0x100);
        for low in [0x001u32, 0x07f, 0x0ff] {
            let fw = EventValue::from_raw(low);
            assert!(fw < cmd);
            assert!(cmd > fw);
            assert!(!(cmd <= fw));
            assert_ne!(cmd, fw);
            assert_eq!(cmd.cmp(&fw), core::cmp::Ordering::Greater);
            assert_eq!(fw.cmp(&cmd), core::cmp::Ordering::Less);
        }

        // Exact equality matches Eq.
        assert_eq!(
            cmd.cmp(&EventValue::from_raw(0x100)),
            core::cmp::Ordering::Equal
        );

        // Modular wrap-around across u32::MAX preserves strict ordering.
        let before = EventValue::from_raw(0xffff_ff00);
        let after = EventValue::from_raw(0x0000_0100);
        assert!(before < after);
        assert!(after > before);
        assert!(!(after <= before));
    }

    #[test]
    fn cold_restart_drops_owners_outside_slot_allocator_lock() {
        struct TestSlot;

        struct TestTable {
            owners: KVec<Option<Arc<TestWq>>>,
        }

        #[pin_data(PinnedDrop)]
        struct TestWq {
            dropped: Arc<AtomicU32>,
            #[pin]
            guard: Mutex<Option<slotalloc::Guard<TestSlot>>>,
        }

        #[pinned_drop]
        impl PinnedDrop for TestWq {
            fn drop(self: Pin<&mut Self>) {
                // Dropping the guard re-acquires the SlotAllocator mutex; if
                // drain_slots_outside_lock dropped us inside with_inner(), this
                // would self-deadlock under PROVE_LOCKING.
                let g = self.guard.lock().take();
                drop(g);
                self.dropped.fetch_add(1, Ordering::Relaxed);
            }
        }

        impl slotalloc::SlotItem for TestSlot {
            type Data = TestTable;

            fn release(&mut self, data: &mut Self::Data, slot: u32) {
                data.owners[slot as usize] = None;
            }
        }

        let mut owners = KVec::new();
        for _ in 0..(NUM_EVENTS as usize) {
            owners.push(None, GFP_KERNEL).unwrap();
        }
        let alloc = slotalloc::SlotAllocator::new(
            NUM_EVENTS,
            TestTable { owners },
            |_, _| Some(TestSlot),
            c_str!("EventManager::ColdResetTest"),
            static_lock_class!(),
            static_lock_class!(),
        )
        .unwrap();

        let dropped = Arc::new(AtomicU32::new(0), GFP_KERNEL).unwrap();
        for _ in 0..20 {
            let dropped_ref = dropped.clone();
            let wq = Arc::pin_init(
                pin_init!(TestWq {
                    dropped: dropped_ref,
                    guard <- new_mutex!(None),
                }),
                GFP_KERNEL,
            )
            .unwrap();
            let g = alloc
                .get_inner(None, |data, ev| {
                    data.owners[ev.slot() as usize] = Some(wq.clone());
                    Ok(())
                })
                .unwrap();
            *wq.guard.lock() = Some(g);
            // Drop local Arc so the owner table holds the last reference.
            drop(wq);
        }
        assert_eq!(alloc.with_inner(|d| count_live_owners(&d.owners)), 20);

        drain_slots_outside_lock(NUM_EVENTS as usize, |start, batch| {
            alloc.with_inner(|inner| {
                for (offset, dst) in batch.iter_mut().enumerate() {
                    *dst = inner.owners[start + offset].take();
                }
            });
        });

        assert_eq!(dropped.load(Ordering::Relaxed), 20);
        assert_eq!(alloc.with_inner(|d| count_live_owners(&d.owners)), 0);
    }

    #[test]
    fn event_value_delta_rounds_up_partial_sub_step_low_bits() {
        // Exact 0x100 step multiples remain unchanged.
        assert_eq!(EventValue::from_raw(0x000).delta(&EventValue::from_raw(0x000)), 0);
        assert_eq!(EventValue::from_raw(0x100).delta(&EventValue::from_raw(0x000)), 1);
        assert_eq!(EventValue::from_raw(0x7f00).delta(&EventValue::from_raw(0x000)), 127);

        // Positive partial sub-steps (0x01..=0xff) count as one in-flight slot
        // so MAX_JOB_SLOTS (127) headroom is never bypassed.
        assert_eq!(EventValue::from_raw(0x100).delta(&EventValue::from_raw(0x001)), 1);
        assert_eq!(EventValue::from_raw(0x100).delta(&EventValue::from_raw(0x07f)), 1);
        assert_eq!(EventValue::from_raw(0x100).delta(&EventValue::from_raw(0x0ff)), 1);
        assert_eq!(EventValue::from_raw(0x7e00).delta(&EventValue::from_raw(0x0ff)), 126);
        assert_eq!(EventValue::from_raw(0x7f00).delta(&EventValue::from_raw(0x0ff)), 127);

        // u32 wraparound across 0 with and without sub-step low bits.
        assert_eq!(
            EventValue::from_raw(0x0000_0000).delta(&EventValue::from_raw(0xffff_ffff)),
            1
        );
        assert_eq!(
            EventValue::from_raw(0x0000_0100).delta(&EventValue::from_raw(0xffff_ff00)),
            2
        );
        assert_eq!(
            EventValue::from_raw(0x0000_0100).delta(&EventValue::from_raw(0xffff_ffff)),
            2
        );

        // Past sub-steps (diff in -255..=-1) round up to 0; full negative steps
        // stay negative without overflow at i32::MAX / i32::MIN.
        assert_eq!(EventValue::from_raw(0x000).delta(&EventValue::from_raw(0x001)), 0);
        assert_eq!(EventValue::from_raw(0x000).delta(&EventValue::from_raw(0x0ff)), 0);
        assert_eq!(EventValue::from_raw(0x000).delta(&EventValue::from_raw(0x100)), -1);
        assert_eq!(
            EventValue::from_raw(i32::MAX as u32).delta(&EventValue::from_raw(0)),
            1 << 23
        );
        assert_eq!(
            EventValue::from_raw(i32::MIN as u32).delta(&EventValue::from_raw(0)),
            -(1 << 23)
        );
    }
}
