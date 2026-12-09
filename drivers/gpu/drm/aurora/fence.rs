// SPDX-License-Identifier: GPL-2.0-only

//! Lock-minimal per-QID hard-IRQ stamp-to-fence retirement ring and
//! avoid-ID hardware flush slot allocator.

use core::sync::atomic::Ordering;
use kernel::dma_fence::{Fence, FenceContexts, FenceObject, FenceOps, RawDmaFence};
use kernel::drm::gem::{BaseObject, IntoGEMObject};
use kernel::prelude::*;
use kernel::sync::aref::ARef;
use kernel::sync::{new_spinlock_irq, SpinLockIrq};
use kernel::uapi;

use crate::gem::AuroraBo;
use crate::shim;

/// Pinned kernel vmap of a user timestamp/query BO cell written in hard-IRQ
/// before completion fence signaling and unmapped lazily in task context.
pub(crate) struct TimestampWrite {
    bo: ARef<AuroraBo>,
    cookie: *mut shim::GemVmapCookie,
    cpu: *mut u8,
    offset: usize,
    is_wb: bool,
}

// SAFETY: `TimestampWrite` holds an `ARef<AuroraBo>` and an active `drm_gem_shmem_vmap`
// until `Drop` (which runs strictly in task context via `drain_retired_timestamps`).
unsafe impl Send for TimestampWrite {}

impl TimestampWrite {
    pub(crate) fn new(bo: ARef<AuroraBo>, offset: usize) -> Result<Self> {
        if offset.checked_add(8).is_none_or(|e| e > bo.size()) {
            return Err(EINVAL);
        }
        let is_wb = (bo.flags & uapi::drm_aurora_gem_flags_DRM_AURORA_GEM_WRITEBACK) != 0;
        let (cpu, cookie) = shim::gem_vmap(bo.as_raw()).ok_or(ENOMEM)?;
        Ok(Self {
            bo,
            cookie,
            cpu,
            offset,
            is_wb,
        })
    }

    #[inline]
    pub(crate) fn write_hardirq(&self, ts: u64) {
        let val = ts.max(1).to_le();
        // SAFETY: `offset + 8 <= bo.size()` was verified in `new()` and `cpu` is vmapped.
        unsafe {
            let p = self.cpu.add(self.offset);
            if ((p as usize) & 7) == 0 {
                core::ptr::write_volatile(p.cast::<u64>(), val);
            } else {
                for (i, b) in val.to_ne_bytes().iter().enumerate() {
                    core::ptr::write_volatile(p.add(i), *b);
                }
            }
            if self.is_wb {
                shim::clean_range(p, 8);
            }
        }
    }
}

impl Drop for TimestampWrite {
    fn drop(&mut self) {
        if !self.cookie.is_null() {
            shim::gem_vunmap(self.bo.as_raw(), self.cookie);
            self.cookie = core::ptr::null_mut();
        }
    }
}

pub(crate) const STAMP_RING_SIZE: usize = 64;
const STAMP_RING_MASK: usize = STAMP_RING_SIZE - 1;

pub(crate) struct AuroraFenceData {
    pub(crate) is_compute: bool,
}

#[vtable]
impl FenceOps for AuroraFenceData {
    fn get_driver_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        c"aurora"
    }

    fn get_timeline_name<'a>(self: &'a FenceObject<Self>) -> &'a CStr {
        if self.is_compute {
            c"aurora-compute"
        } else {
            c"aurora-render"
        }
    }
}

struct StampEntry {
    stamp_value: u64,
    user_seq: u64,
    fence: Option<Fence>,
    is_compute: bool,
    /// Firmware reported this command failed and stores no stamp for it (`fail_entry`).
    failed: Option<Error>,
    progress_ptr: *mut uapi::drm_aurora_queue_progress,
    timestamps: Option<KVec<TimestampWrite>>,
}

impl StampEntry {
    const fn empty() -> Self {
        Self {
            stamp_value: 0,
            user_seq: 0,
            fence: None,
            is_compute: false,
            failed: None,
            progress_ptr: core::ptr::null_mut(),
            timestamps: None,
        }
    }
}

struct StampSlotInner {
    next_stamp: u64,
    retired_stamp: u64,
    head: usize,
    tail: usize,
    ring: [StampEntry; STAMP_RING_SIZE],
    retired_ts: [Option<KVec<TimestampWrite>>; STAMP_RING_SIZE],
    retired_ts_len: usize,
    progress_ptr: *mut uapi::drm_aurora_queue_progress,
    vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
}

// SAFETY: `progress_ptr` and `vm_status_ptr` point to pinned shmem vmaps detached under `SpinLockIrq` before drop.
unsafe impl Send for StampSlotInner {}

/// Per-QID O(1) retirement state.
///
/// Locked strictly by a leaf `SpinLockIrq` — NEVER acquires VM, GEM, or
/// control-plane locks, so raw hard-IRQ retirement runs in <1 us with zero
/// contention against unrelated queues.
#[pin_data]
pub(crate) struct StampSlot {
    qid: u32,
    fence_ctx: FenceContexts,
    #[pin]
    inner: SpinLockIrq<StampSlotInner>,
}

// SAFETY: All interior state is synchronized by `SpinLockIrq`.
unsafe impl Sync for StampSlot {}
// SAFETY: Owned by a queue or device slot table.
unsafe impl Send for StampSlot {}

impl StampSlot {
    pub(crate) fn new(
        qid: u32,
        progress_ptr: *mut uapi::drm_aurora_queue_progress,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        Self::new_with_base(qid, 0, progress_ptr, vm_status_ptr)
    }

    pub(crate) fn new_with_base(
        qid: u32,
        base_stamp: u64,
        progress_ptr: *mut uapi::drm_aurora_queue_progress,
        vm_status_ptr: *mut uapi::drm_aurora_vm_status_page,
    ) -> impl PinInit<Self, Error> {
        try_pin_init!(Self {
            qid,
            fence_ctx: FenceContexts::new(1, c"aurora-qid", kernel::static_lock_class!())?,
            inner <- new_spinlock_irq!(StampSlotInner {
                next_stamp: base_stamp,
                retired_stamp: base_stamp,
                head: 0,
                tail: 0,
                ring: [const { StampEntry::empty() }; STAMP_RING_SIZE],
                retired_ts: [const { None }; STAMP_RING_SIZE],
                retired_ts_len: 0,
                progress_ptr,
                vm_status_ptr,
            }),
        })
    }

    /// A fence of this slot's context that has already ended with `err`.
    pub(crate) fn ended_fence(&self, err: Error) -> Result<Fence> {
        let fobj = self
            .fence_ctx
            .new_fence(0, AuroraFenceData { is_compute: true })?;
        let fence = Fence::from_fence(&fobj);
        fence.set_error(err);
        fence.signal();
        Ok(fence)
    }

    #[inline]
    pub(crate) fn current_stamp(&self) -> u64 {
        self.inner.lock().next_stamp
    }

    #[inline]
    pub(crate) fn retired_stamp(&self) -> u64 {
        self.inner.lock().retired_stamp
    }

    /// Synchronize with hard-IRQ handlers and detach pinned status/progress page pointers before drop.
    pub(crate) fn detach_pages(&self) {
        let mut g = self.inner.lock();
        g.progress_ptr = core::ptr::null_mut();
        g.vm_status_ptr = core::ptr::null_mut();
        for e in g.ring.iter_mut() {
            e.progress_ptr = core::ptr::null_mut();
        }
    }

    #[inline]
    pub(crate) fn set_base(&self, base_stamp: u64) {
        let mut g = self.inner.lock();
        if g.head == g.tail && base_stamp > g.next_stamp {
            g.next_stamp = base_stamp;
            g.retired_stamp = base_stamp;
        }
    }

    /// Detach a single queue's progress page pointer from any pending entries on a shared slot.
    pub(crate) fn detach_progress_ptr(&self, ptr: *mut uapi::drm_aurora_queue_progress) {
        if ptr.is_null() {
            return;
        }
        let mut g = self.inner.lock();
        if g.progress_ptr == ptr {
            g.progress_ptr = core::ptr::null_mut();
        }
        for e in g.ring.iter_mut() {
            if e.progress_ptr == ptr {
                e.progress_ptr = core::ptr::null_mut();
            }
        }
    }

    /// Record a GPU fault or device loss directly into RO user status pages in hard-IRQ context.
    pub(crate) fn note_fault_hardirq(
        &self,
        vm_status: u32,
        fault_va: u64,
        unit: u32,
        flags: u32,
        reset_gen: u64,
    ) {
        let g = self.inner.lock();
        if !g.vm_status_ptr.is_null() {
            let ptr = g.vm_status_ptr;
            // SAFETY: `vm_status_ptr` is valid while attached under `SpinLockIrq`.
            unsafe {
                let prev = core::ptr::read_volatile(&raw const (*ptr).fault_count);
                core::ptr::write_volatile(&raw mut (*ptr).fault_count, prev.wrapping_add(1));
                core::ptr::write_volatile(&raw mut (*ptr).last_fault_va, fault_va);
                core::ptr::write_volatile(&raw mut (*ptr).last_fault_unit, unit);
                core::ptr::write_volatile(&raw mut (*ptr).last_fault_flags, flags);
                core::ptr::write_volatile(&raw mut (*ptr).reset_generation, reset_gen);
                core::sync::atomic::fence(Ordering::Release);
                core::ptr::write_volatile(&raw mut (*ptr).status, vm_status);
            }
        }
        if !g.progress_ptr.is_null() {
            let prog = g.progress_ptr;
            // SAFETY: `progress_ptr` is valid while attached under `SpinLockIrq`.
            unsafe {
                core::sync::atomic::fence(Ordering::Release);
                core::ptr::write_volatile(&raw mut (*prog).status, vm_status);
            }
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn push(&self, user_seq: u64, is_compute: bool) -> Result<(Fence, u64)> {
        self.push_full(user_seq, is_compute, core::ptr::null_mut(), None)
    }

    pub(crate) fn push_full(
        &self,
        user_seq: u64,
        is_compute: bool,
        progress_ptr: *mut uapi::drm_aurora_queue_progress,
        timestamps: Option<KVec<TimestampWrite>>,
    ) -> Result<(Fence, u64)> {
        /* Allocate dma_fence BEFORE taking SpinLockIrq (new_fence uses GFP_KERNEL). */
        let fobj = self
            .fence_ctx
            .new_fence(0, AuroraFenceData { is_compute })?;
        let fence = Fence::from_fence(&fobj);
        let mut g = self.inner.lock();
        if g.head.wrapping_sub(g.tail) >= STAMP_RING_SIZE {
            return Err(ENOSPC);
        }
        g.next_stamp = g.next_stamp.wrapping_add(1);
        let stamp = g.next_stamp;
        let idx = g.head & STAMP_RING_MASK;
        /* A retired entry can still hold timestamp vmaps (the retired list was full when it
         * retired): release them after unlocking, since vunmap may sleep. */
        let old = core::mem::replace(
            &mut g.ring[idx],
            StampEntry {
                stamp_value: stamp,
                user_seq,
                fence: Some(fence.clone()),
                is_compute,
                failed: None,
                progress_ptr,
                timestamps,
            },
        );
        g.head = g.head.wrapping_add(1);
        drop(g);
        drop(old);
        Ok((fence, stamp))
    }

    /// Undo the `push_full()` that returned `stamp` when its work never reached firmware, so the
    /// next submission reuses the stamp instead of this entry later retiring as a success. The
    /// entry's fence is signaled with `err`. Does nothing, and returns false, unless `stamp` is
    /// still the newest pending entry (for example after `abort_all()` took it).
    pub(crate) fn rollback(&self, stamp: u64, err: Error) -> bool {
        let (fence, timestamps) = {
            let mut g = self.inner.lock();
            if g.head == g.tail || g.next_stamp != stamp {
                return false;
            }
            let idx = g.head.wrapping_sub(1) & STAMP_RING_MASK;
            if g.ring[idx].stamp_value != stamp {
                return false;
            }
            let fence = g.ring[idx].fence.take();
            let timestamps = g.ring[idx].timestamps.take();
            g.ring[idx].progress_ptr = core::ptr::null_mut();
            g.head = g.head.wrapping_sub(1);
            g.next_stamp = g.next_stamp.wrapping_sub(1);
            (fence, timestamps)
        };
        /* Task context: the timestamp vmaps may be released here. */
        drop(timestamps);
        if let Some(f) = fence {
            f.set_error(err);
            f.signal();
        }
        true
    }

    /// Release retired timestamp BO vmaps strictly in sleepable task context.
    pub(crate) fn drain_retired_timestamps(&self) {
        let mut to_drop: [Option<KVec<TimestampWrite>>; STAMP_RING_SIZE] =
            [const { None }; STAMP_RING_SIZE];
        let count = {
            let mut g = self.inner.lock();
            let n = g.retired_ts_len;
            for i in 0..n {
                to_drop[i] = g.retired_ts[i].take();
            }
            g.retired_ts_len = 0;
            n
        };
        for item in to_drop[..count].iter_mut() {
            let _ = item.take();
        }
    }

    pub(crate) fn in_flight(&self) -> usize {
        let g = self.inner.lock();
        g.head.wrapping_sub(g.tail)
    }

    pub(crate) fn oldest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.tail & STAMP_RING_MASK].fence.clone()
    }

    pub(crate) fn latest_pending(&self) -> Option<Fence> {
        let g = self.inner.lock();
        if g.head == g.tail {
            return None;
        }
        g.ring[g.head.wrapping_sub(1) & STAMP_RING_MASK]
            .fence
            .clone()
    }

    /// Retire every pending entry up to the 24-bit hardware stamp `hw_stamp` (`raw / 0x100`),
    /// in any context. Returns the number of fences retired.
    pub(crate) fn retire_hardirq(&self, hw_stamp: u64, gpu_ts: u64) -> u32 {
        self.retire_to(Some(hw_stamp), gpu_ts)
    }

    /// The command whose 24-bit hardware stamp would be `hw_stamp` failed with `err`: firmware
    /// stores no stamp for it (stock g17/fw/channels.rs `ComputeFault`/`ChannelError`). Its fence
    /// ends with `err` once every earlier entry has retired, now or when their stamps arrive;
    /// nothing earlier is retired here, as it may still run (a tiling error while the previous
    /// fragment pass runs). Any context. Returns whether the command was pending.
    pub(crate) fn fail_entry(&self, hw_stamp: u64, err: Error) -> bool {
        {
            let mut g = self.inner.lock();
            let delta = (hw_stamp as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
            if delta == 0 || delta >= 0x0080_0000 {
                return false;
            }
            let target = g.retired_stamp.wrapping_add(u64::from(delta));
            let mut i = g.tail;
            loop {
                if i == g.head {
                    return false;
                }
                let idx = i & STAMP_RING_MASK;
                if g.ring[idx].stamp_value == target {
                    g.ring[idx].failed = Some(err);
                    break;
                }
                i = i.wrapping_add(1);
            }
        }
        self.retire_to(None, 0);
        true
    }

    fn retire_to(&self, hw_stamp: Option<u64>, gpu_ts: u64) -> u32 {
        let mut retired = 0u32;
        let mut to_signal: [Option<Fence>; STAMP_RING_SIZE] = [const { None }; STAMP_RING_SIZE];

        {
            let mut g = self.inner.lock();
            /* Extend 24-bit hardware stamp (`raw / 0x100`) monotonically across wraps. */
            if let Some(hw) = hw_stamp {
                let delta = (hw as u32).wrapping_sub(g.retired_stamp as u32) & 0x00ff_ffff;
                if delta != 0 && delta < 0x0080_0000 {
                    g.retired_stamp = g.retired_stamp.wrapping_add(u64::from(delta));
                }
            }
            let prog = g.progress_ptr;

            /* In order: an entry retires once its stamp was reached, or, failed, once every
             * entry before it retired. */
            while g.tail != g.head {
                let idx = g.tail & STAMP_RING_MASK;
                let failed = g.ring[idx].failed.take();
                let stamp = g.ring[idx].stamp_value;
                if failed.is_none() && stamp > g.retired_stamp {
                    break;
                }
                if stamp > g.retired_stamp {
                    g.retired_stamp = stamp;
                }
                let seq = g.ring[idx].user_seq;
                let is_cl = g.ring[idx].is_compute;
                let entry_prog = g.ring[idx].progress_ptr;
                g.ring[idx].progress_ptr = core::ptr::null_mut();
                if let Some(ts_list) = g.ring[idx].timestamps.take() {
                    if failed.is_none() {
                        let ts_val = if gpu_ts != 0 { gpu_ts } else { 1 };
                        for tw in ts_list.iter() {
                            tw.write_hardirq(ts_val);
                        }
                    }
                    if g.retired_ts_len < STAMP_RING_SIZE {
                        let ridx = g.retired_ts_len;
                        g.retired_ts[ridx] = Some(ts_list);
                        g.retired_ts_len = ridx + 1;
                    } else {
                        /* Keep attached to avoid vunmap in hard-IRQ; will drain in task context. */
                        g.ring[idx].timestamps = Some(ts_list);
                    }
                }
                let fence = g.ring[idx].fence.take();
                if let (Some(f), Some(err)) = (fence.as_ref(), failed) {
                    f.set_error(err);
                }
                to_signal[retired as usize] = fence;
                g.tail = g.tail.wrapping_add(1);
                retired += 1;

                let dst_prog = if !entry_prog.is_null() {
                    entry_prog
                } else {
                    prog
                };
                if !dst_prog.is_null() {
                    // SAFETY: `dst_prog` is a valid pinned 16 KiB RO-to-user progress page.
                    unsafe {
                        core::ptr::write_volatile(&raw mut (*dst_prog).completed_seq, seq);
                        if is_cl {
                            core::ptr::write_volatile(
                                &raw mut (*dst_prog).completed_compute_seq,
                                seq,
                            );
                        } else {
                            core::ptr::write_volatile(
                                &raw mut (*dst_prog).completed_render_seq,
                                seq,
                            );
                        }
                        if gpu_ts != 0 {
                            core::ptr::write_volatile(
                                &raw mut (*dst_prog).last_gpu_timestamp,
                                gpu_ts,
                            );
                        }
                    }
                }
            }
        }

        /* Signal dma_fences outside our leaf lock */
        for f in to_signal[..retired as usize].iter_mut() {
            if let Some(fence) = f.take() {
                fence.signal();
            }
        }
        retired
    }

    pub(crate) fn abort_all(&self, err: Error) {
        let mut count = 0usize;
        let mut to_signal: [Option<Fence>; STAMP_RING_SIZE] = [const { None }; STAMP_RING_SIZE];
        {
            let mut g = self.inner.lock();
            while g.tail != g.head {
                let idx = g.tail & STAMP_RING_MASK;
                if let Some(ts_list) = g.ring[idx].timestamps.take() {
                    if g.retired_ts_len < STAMP_RING_SIZE {
                        let ridx = g.retired_ts_len;
                        g.retired_ts[ridx] = Some(ts_list);
                        g.retired_ts_len = ridx + 1;
                    } else {
                        g.ring[idx].timestamps = Some(ts_list);
                    }
                }
                /* A command firmware reported failed keeps its own error. */
                let e = g.ring[idx].failed.take().unwrap_or(err);
                if let Some(f) = g.ring[idx].fence.take() {
                    f.set_error(e);
                    to_signal[count] = Some(f);
                }
                g.tail = g.tail.wrapping_add(1);
                count += 1;
            }
        }
        for f in to_signal[..count].iter_mut() {
            if let Some(fence) = f.take() {
                fence.signal();
            }
        }
    }
}
