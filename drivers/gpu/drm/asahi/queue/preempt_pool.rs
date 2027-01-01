// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Reuse policy for the compute preemption buffers of a queue.
//!
//! Every compute command needs an all-zero preemption buffer. Allocating and zeroing a fresh one
//! in the submit path costs more than the rest of the submission on GPUs with a large buffer, so a
//! queue keeps a few buffers of retired commands instead. A buffer comes back here only once its
//! command has retired and the firmware is done with it (see `compute::PreemptBuf`). It is zeroed
//! on the way in, outside the pool lock, so a buffer taken from the pool is always all-zero.
//!
//! A failed command, or the teardown of the queue, closes the pool: its buffers are freed and every
//! later one is freed on return as well.

use core::ops::DerefMut;

/// How many retired preemption buffers a queue keeps. Further ones are freed.
pub(crate) const DEPTH: usize = 4;

/// Maximum combined byte size of a retired render scene scratch set kept in the pool.
/// Oversized high-resolution or multi-layer scenes are freed on retirement without closing the
/// pool, bounding per-queue retained scene memory to `DEPTH * MAX_POOLED_SCENE_BYTES`.
pub(crate) const MAX_POOLED_SCENE_BYTES: usize = 2 * 1024 * 1024;

/// How long a queue stays idle before its cached scratch and preemption buffers are released
/// (30 s, matching the idle render pool timeout of `drm/aurora`).
pub(crate) const IDLE_TRIM_NS: u64 = 30_000_000_000;
/// Idle timeout in milliseconds for delayed-work scheduling.
pub(crate) const IDLE_TRIM_MS: u32 = 30_000;
/// Shorter idle grace period under memory pressure or `drop_caches` (5 s).
pub(crate) const PRESSURE_IDLE_NS: u64 = 5_000_000_000;

/// Next action for a queue's idle pool reclaimer work item.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum IdleTrimDecision {
    /// Queue is closed or has no cached buffers left; stop scheduling until future activity.
    Done,
    /// Activity was recent or commands are still in flight; recheck after this many nanoseconds.
    Reschedule(u64),
    /// Queue has been idle for at least `idle_ns` with cached buffers; drain them now.
    Trim,
}

/// Decides whether an idle pool reclaimer should trim now, wait for the remaining idle window,
/// or stop running with zero wakeups.
pub(crate) fn idle_trim_decision(
    closed: bool,
    in_flight: bool,
    has_cached: bool,
    now_ns: u64,
    last_active_ns: u64,
    idle_ns: u64,
) -> IdleTrimDecision {
    if closed {
        return IdleTrimDecision::Done;
    }
    if in_flight {
        return IdleTrimDecision::Reschedule(idle_ns);
    }
    if !has_cached {
        return IdleTrimDecision::Done;
    }
    let elapsed = now_ns.saturating_sub(last_active_ns);
    if elapsed >= idle_ns {
        IdleTrimDecision::Trim
    } else {
        IdleTrimDecision::Reschedule(idle_ns - elapsed)
    }
}

/// Whether the memory-pressure shrinker may kick a queue's reclaimer right now.
pub(crate) fn pressure_reclaim_eligible(
    closed: bool,
    in_flight: bool,
    has_cached: bool,
    now_ns: u64,
    last_active_ns: u64,
) -> bool {
    !closed && !in_flight && has_cached && now_ns.saturating_sub(last_active_ns) >= PRESSURE_IDLE_NS
}

/// Decides the workqueue action for a queue's reclaimer when an async memory-pressure kick may
/// have shortened the trim threshold from `idle_ns` (30 s) to `pressure_idle_ns` (5 s).
#[allow(clippy::too_many_arguments)]
pub(crate) fn reclaim_work_decision(
    closed: bool,
    in_flight: bool,
    has_cached: bool,
    pressure: bool,
    now_ns: u64,
    last_active_ns: u64,
    idle_ns: u64,
    pressure_idle_ns: u64,
) -> IdleTrimDecision {
    if pressure
        && !closed
        && !in_flight
        && has_cached
        && now_ns.saturating_sub(last_active_ns) >= pressure_idle_ns
    {
        return IdleTrimDecision::Trim;
    }
    idle_trim_decision(
        closed,
        in_flight,
        has_cached,
        now_ns,
        last_active_ns,
        idle_ns,
    )
}

/// Required byte lengths of the GPU-mapped scratch buffers of a render scene.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct SceneLayout {
    pub(crate) user_buffer: usize,
    pub(crate) tvb_heapmeta: usize,
    pub(crate) tvb_tilemap: usize,
    pub(crate) preempt_buf: usize,
    pub(crate) clustering: Option<(usize, usize)>,
}

impl SceneLayout {
    /// Total GPU-mapped bytes across all scratch buffers in this scene layout.
    #[cfg(test)]
    pub(crate) const fn total_bytes(&self) -> usize {
        let mut total = self.user_buffer + self.tvb_heapmeta + self.tvb_tilemap + self.preempt_buf;
        if let Some((tilemaps, meta)) = self.clustering {
            total += tilemaps + meta;
        }
        total
    }
}

/// Policy decision for resizing an existing buffer slot in place.
///
/// If `slot` already has length `size`, leaves it untouched and returns `Ok(None)`. Otherwise
/// allocates a fresh buffer of `size` bytes, swaps it into `slot`, and returns `Ok(Some(old))`
/// so the caller can drop `old` outside locks.
pub(crate) fn replace_if_resized<B, E>(
    slot: &mut B,
    size: usize,
    len: impl Fn(&B) -> usize,
    alloc: impl FnOnce(usize) -> Result<B, E>,
) -> Result<Option<B>, E> {
    if len(slot) == size {
        return Ok(None);
    }
    let fresh = alloc(size)?;
    Ok(Some(core::mem::replace(slot, fresh)))
}

/// A buffer that can be restored to its freshly allocated state.
pub(crate) trait Scrub {
    /// Zeroes the buffer and resets any per-command state.
    fn scrub(&mut self);
}

/// How the command that used a buffer ended.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum Outcome {
    /// The command completed without error.
    Completed,
    /// The command failed (GPU fault, timeout, firmware crash).
    Failed,
}

/// Bounded LIFO of scrubbed buffers. Kept under the owner's lock.
pub(crate) struct Recycler<T, const N: usize> {
    free: [Option<T>; N],
    len: usize,
    closed: bool,
}

impl<T, const N: usize> Recycler<T, N> {
    /// An empty, open pool.
    pub(crate) const fn new() -> Self {
        Self {
            free: [const { None }; N],
            len: 0,
            closed: false,
        }
    }

    /// Takes the most recently returned buffer. It was scrubbed when it was returned.
    pub(crate) fn take(&mut self) -> Option<T> {
        if self.len == 0 {
            return None;
        }
        self.len -= 1;
        self.free[self.len].take()
    }

    fn has_room(&self) -> bool {
        !self.closed && self.len < N
    }

    /// Keeps `item`, or hands it back when the pool is full or closed.
    fn put(&mut self, item: T) -> Option<T> {
        if !self.has_room() {
            return Some(item);
        }
        self.free[self.len] = Some(item);
        self.len += 1;
        None
    }

    /// Returns whether the pool currently holds no cached buffers.
    pub(crate) fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// Iterates over the currently cached buffers (for shrinker byte accounting).
    pub(crate) fn iter(&self) -> impl Iterator<Item = &T> {
        self.free[..self.len].iter().flatten()
    }

    /// Hands back all kept buffers to be freed outside the lock without closing the pool, so a
    /// queue that wakes up after an idle period can populate and reuse the pool again.
    pub(crate) fn drain(&mut self) -> [Option<T>; N] {
        self.len = 0;
        core::mem::replace(&mut self.free, [const { None }; N])
    }

    /// Stops reuse for good and hands back the kept buffers, to be freed outside the lock.
    pub(crate) fn close(&mut self) -> [Option<T>; N] {
        self.closed = true;
        self.drain()
    }
}

/// Returns the buffer of a retired command to the pool behind `lock`, or frees it.
///
/// The buffer is scrubbed without holding the lock, and everything freed here is freed after the
/// lock is released. Returns `true` if the buffer was retained in the pool.
pub(crate) fn give_back<T, const N: usize, G>(
    lock: impl Fn() -> G,
    mut item: T,
    outcome: Outcome,
) -> bool
where
    T: Scrub,
    G: DerefMut<Target = Recycler<T, N>>,
{
    if outcome == Outcome::Failed {
        let kept = lock().close();
        drop(kept);
        drop(item);
        return false;
    }
    if !lock().has_room() {
        drop(item);
        return false;
    }
    item.scrub();
    // The pool may have filled up or closed meanwhile.
    let rejected = lock().put(item);
    let kept = rejected.is_none();
    drop(rejected);
    kept
}

/// Like [`give_back`], except a completed buffer with `keep == false` (for example an oversized
/// render scene) is freed without scrubbing and without closing the pool. Failed commands still
/// close the pool regardless of `keep`. Returns `true` if the buffer was retained.
pub(crate) fn give_back_if<T, const N: usize, G>(
    lock: impl Fn() -> G,
    item: T,
    outcome: Outcome,
    keep: bool,
) -> bool
where
    T: Scrub,
    G: DerefMut<Target = Recycler<T, N>>,
{
    if outcome == Outcome::Completed && !keep {
        drop(item);
        return false;
    }
    give_back(lock, item, outcome)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::Cell;
    use std::ops::Deref;
    use std::rc::Rc;

    thread_local! {
        static LOCKED: Cell<bool> = const { Cell::new(false) };
    }

    struct Pool(std::cell::RefCell<Recycler<Buf, DEPTH>>);

    struct Guard<'a>(std::cell::RefMut<'a, Recycler<Buf, DEPTH>>);

    impl Deref for Guard<'_> {
        type Target = Recycler<Buf, DEPTH>;
        fn deref(&self) -> &Self::Target {
            &self.0
        }
    }

    impl DerefMut for Guard<'_> {
        fn deref_mut(&mut self) -> &mut Self::Target {
            &mut self.0
        }
    }

    impl Drop for Guard<'_> {
        fn drop(&mut self) {
            LOCKED.with(|l| l.set(false));
        }
    }

    impl Pool {
        fn new() -> Self {
            Pool(std::cell::RefCell::new(Recycler::new()))
        }
        fn lock(&self) -> Guard<'_> {
            LOCKED.with(|l| {
                assert!(!l.get(), "pool lock taken twice");
                l.set(true);
            });
            Guard(self.0.borrow_mut())
        }
        fn give(&self, item: Buf, outcome: Outcome) {
            give_back(|| self.lock(), item, outcome);
        }
        fn take(&self) -> Option<Buf> {
            self.lock().take()
        }
    }

    /// A stand-in for a preemption buffer: an id, contents, and a count of frees.
    struct Buf {
        id: u32,
        data: Vec<u8>,
        freed: Rc<Cell<u32>>,
    }

    impl Buf {
        fn new(id: u32, freed: &Rc<Cell<u32>>) -> Self {
            Buf {
                id,
                data: vec![0; 64],
                freed: freed.clone(),
            }
        }
        /// What the firmware leaves behind after a preemption.
        fn dirty(mut self) -> Self {
            self.data.fill(0xa5);
            self
        }
    }

    impl Scrub for Buf {
        fn scrub(&mut self) {
            assert!(!LOCKED.with(|l| l.get()), "scrubbed under the pool lock");
            self.data.fill(0);
        }
    }

    impl Drop for Buf {
        fn drop(&mut self) {
            assert!(!LOCKED.with(|l| l.get()), "freed under the pool lock");
            self.freed.set(self.freed.get() + 1);
        }
    }

    #[test]
    fn returned_buffers_come_back_zeroed_newest_first() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        assert!(pool.take().is_none());
        for id in 0..3 {
            pool.give(Buf::new(id, &freed).dirty(), Outcome::Completed);
        }
        for id in (0..3).rev() {
            let buf = pool.take().unwrap();
            assert_eq!(buf.id, id);
            assert!(buf.data.iter().all(|&b| b == 0));
        }
        assert!(pool.take().is_none());
        assert_eq!(freed.get(), 3);
    }

    #[test]
    fn pool_is_bounded_and_frees_the_rest() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        for id in 0..(DEPTH as u32 + 3) {
            pool.give(Buf::new(id, &freed).dirty(), Outcome::Completed);
        }
        assert_eq!(freed.get(), 3);
        let mut kept = 0;
        while let Some(buf) = pool.take() {
            assert!(buf.id < DEPTH as u32);
            kept += 1;
        }
        assert_eq!(kept, DEPTH);
    }

    #[test]
    fn failed_command_frees_its_buffer_and_closes_the_pool() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        pool.give(Buf::new(0, &freed), Outcome::Completed);
        pool.give(Buf::new(1, &freed), Outcome::Completed);
        pool.give(Buf::new(2, &freed).dirty(), Outcome::Failed);
        assert_eq!(freed.get(), 3);
        assert!(pool.take().is_none());
        // Buffers of commands that retire after the failure are not kept either.
        pool.give(Buf::new(3, &freed), Outcome::Completed);
        assert_eq!(freed.get(), 4);
        assert!(pool.take().is_none());
    }

    #[test]
    fn teardown_frees_kept_and_late_buffers() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        pool.give(Buf::new(0, &freed), Outcome::Completed);
        pool.give(Buf::new(1, &freed), Outcome::Completed);
        let kept = pool.lock().close();
        drop(kept);
        assert_eq!(freed.get(), 2);
        // A command still in flight at teardown retires later.
        pool.give(Buf::new(2, &freed), Outcome::Completed);
        assert_eq!(freed.get(), 3);
        assert!(pool.take().is_none());
    }

    #[test]
    fn buffer_is_not_scrubbed_when_it_will_be_freed() {
        struct NoScrub;
        impl Scrub for NoScrub {
            fn scrub(&mut self) {
                panic!("scrubbed a buffer that is freed");
            }
        }
        let pool = std::cell::RefCell::new(Recycler::<NoScrub, 1>::new());
        pool.borrow_mut().put(NoScrub);
        give_back(|| pool.borrow_mut(), NoScrub, Outcome::Completed);
        give_back(|| pool.borrow_mut(), NoScrub, Outcome::Failed);
    }

    #[test]
    fn oversized_completed_buffer_is_freed_without_scrub_or_closing_pool() {
        struct NoScrub {
            freed: Rc<Cell<u32>>,
        }
        impl Scrub for NoScrub {
            fn scrub(&mut self) {
                panic!("scrubbed an oversized buffer that will not be pooled");
            }
        }
        impl Drop for NoScrub {
            fn drop(&mut self) {
                self.freed.set(self.freed.get() + 1);
            }
        }
        let freed = Rc::new(Cell::new(0));
        let pool = std::cell::RefCell::new(Recycler::<NoScrub, DEPTH>::new());
        give_back_if(
            || pool.borrow_mut(),
            NoScrub {
                freed: freed.clone(),
            },
            Outcome::Completed,
            false,
        );
        assert_eq!(freed.get(), 1);
        assert!(pool.borrow().has_room());
        assert!(pool.borrow_mut().take().is_none());
    }

    #[test]
    fn oversized_failed_buffer_still_closes_pool() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        pool.give(Buf::new(0, &freed), Outcome::Completed);
        give_back_if(
            || pool.lock(),
            Buf::new(1, &freed).dirty(),
            Outcome::Failed,
            false,
        );
        assert_eq!(freed.get(), 2);
        assert!(pool.take().is_none());
        pool.give(Buf::new(2, &freed), Outcome::Completed);
        assert_eq!(freed.get(), 3);
    }

    #[test]
    fn scene_layout_total_bytes_and_reuse_buf() {
        let single = SceneLayout {
            user_buffer: 0x80,
            tvb_heapmeta: 0x200,
            tvb_tilemap: 0x500,
            preempt_buf: 0x7e0,
            clustering: None,
        };
        assert_eq!(single.total_bytes(), 0x80 + 0x200 + 0x500 + 0x7e0);

        let multi = SceneLayout {
            user_buffer: 0x10080,
            tvb_heapmeta: 0x200,
            tvb_tilemap: 0x500,
            preempt_buf: 0x7e0,
            clustering: Some((0x5000, 0x1d80)),
        };
        assert_eq!(
            multi.total_bytes(),
            0x10080 + 0x200 + 0x500 + 0x7e0 + 0x5000 + 0x1d80
        );
        assert!(multi.total_bytes() <= MAX_POOLED_SCENE_BYTES);

        let mut allocs = 0usize;
        let mut slot = vec![0u8; 64];
        let old = replace_if_resized(&mut slot, 64, Vec::len, |n| -> Result<Vec<u8>, ()> {
            allocs += 1;
            Ok(vec![0u8; n])
        })
        .unwrap();
        assert_eq!(allocs, 0);
        assert_eq!(slot.len(), 64);
        assert!(old.is_none());

        let replaced = replace_if_resized(&mut slot, 128, Vec::len, |n| -> Result<Vec<u8>, ()> {
            allocs += 1;
            Ok(vec![0u8; n])
        })
        .unwrap();
        assert_eq!(allocs, 1);
        assert_eq!(slot.len(), 128);
        assert_eq!(replaced.unwrap().len(), 64);
    }

    #[test]
    fn drain_frees_cached_outside_lock_and_keeps_pool_open() {
        let freed = Rc::new(Cell::new(0));
        let pool = Pool::new();
        assert!(pool.lock().is_empty());

        pool.give(Buf::new(0, &freed).dirty(), Outcome::Completed);
        pool.give(Buf::new(1, &freed).dirty(), Outcome::Completed);
        assert_eq!(pool.lock().iter().count(), 2);

        let kept = pool.lock().drain();
        assert!(pool.lock().is_empty());
        assert_eq!(freed.get(), 0);
        drop(kept);
        assert_eq!(freed.get(), 2);

        // Pool remains open after drain and caches new completed buffers normally.
        assert!(give_back(
            || pool.lock(),
            Buf::new(2, &freed).dirty(),
            Outcome::Completed
        ));
        assert_eq!(pool.lock().iter().count(), 1);
        let reused = pool.take().unwrap();
        assert_eq!(reused.id, 2);
        assert!(reused.data.iter().all(|&b| b == 0));
    }

    #[test]
    fn idle_trim_and_pressure_decisions() {
        assert_eq!(u64::from(IDLE_TRIM_MS) * 1_000_000, IDLE_TRIM_NS);
        let base = 100_000_000_000u64;

        // Closed queue always stops scheduling.
        assert_eq!(
            idle_trim_decision(true, true, true, base + IDLE_TRIM_NS, base, IDLE_TRIM_NS),
            IdleTrimDecision::Done
        );

        // Active in-flight work defers trimming for a full idle interval even if pool is empty.
        assert_eq!(
            idle_trim_decision(false, true, false, base + IDLE_TRIM_NS, base, IDLE_TRIM_NS),
            IdleTrimDecision::Reschedule(IDLE_TRIM_NS)
        );
        assert!(!pressure_reclaim_eligible(
            false,
            true,
            true,
            base + IDLE_TRIM_NS,
            base
        ));

        // Empty idle queue stops with zero wakeups.
        assert_eq!(
            idle_trim_decision(false, false, false, base + IDLE_TRIM_NS, base, IDLE_TRIM_NS),
            IdleTrimDecision::Done
        );
        assert!(!pressure_reclaim_eligible(
            false,
            false,
            false,
            base + IDLE_TRIM_NS,
            base
        ));

        // Recently active queue reschedules for the remaining idle window.
        assert_eq!(
            idle_trim_decision(
                false,
                false,
                true,
                base + 10_000_000_000,
                base,
                IDLE_TRIM_NS
            ),
            IdleTrimDecision::Reschedule(IDLE_TRIM_NS - 10_000_000_000)
        );

        // Boundary: exactly IDLE_TRIM_NS trims immediately.
        assert_eq!(
            idle_trim_decision(false, false, true, base + IDLE_TRIM_NS, base, IDLE_TRIM_NS),
            IdleTrimDecision::Trim
        );

        // Memory-pressure threshold: ineligible before 5 s, eligible at and after 5 s.
        assert!(!pressure_reclaim_eligible(
            false,
            false,
            true,
            base + PRESSURE_IDLE_NS - 1,
            base
        ));
        assert!(pressure_reclaim_eligible(
            false,
            false,
            true,
            base + PRESSURE_IDLE_NS,
            base
        ));
        assert!(!pressure_reclaim_eligible(
            true,
            false,
            true,
            base + IDLE_TRIM_NS,
            base
        ));

        // Async pressure kick trims once >= 5 s idle, but falls back to the 30 s schedule if the
        // queue became active again or has in-flight work.
        assert_eq!(
            reclaim_work_decision(
                false,
                false,
                true,
                true,
                base + PRESSURE_IDLE_NS,
                base,
                IDLE_TRIM_NS,
                PRESSURE_IDLE_NS
            ),
            IdleTrimDecision::Trim
        );
        assert_eq!(
            reclaim_work_decision(
                false,
                false,
                true,
                true,
                base + PRESSURE_IDLE_NS - 1,
                base,
                IDLE_TRIM_NS,
                PRESSURE_IDLE_NS
            ),
            IdleTrimDecision::Reschedule(IDLE_TRIM_NS - (PRESSURE_IDLE_NS - 1))
        );
        assert_eq!(
            reclaim_work_decision(
                false,
                true,
                true,
                true,
                base + IDLE_TRIM_NS,
                base,
                IDLE_TRIM_NS,
                PRESSURE_IDLE_NS
            ),
            IdleTrimDecision::Reschedule(IDLE_TRIM_NS)
        );
        assert_eq!(
            reclaim_work_decision(
                true,
                false,
                true,
                true,
                base + IDLE_TRIM_NS,
                base,
                IDLE_TRIM_NS,
                PRESSURE_IDLE_NS
            ),
            IdleTrimDecision::Done
        );
        assert_eq!(
            reclaim_work_decision(
                false,
                false,
                true,
                false,
                base + PRESSURE_IDLE_NS,
                base,
                IDLE_TRIM_NS,
                PRESSURE_IDLE_NS
            ),
            IdleTrimDecision::Reschedule(IDLE_TRIM_NS - PRESSURE_IDLE_NS)
        );
    }
}
