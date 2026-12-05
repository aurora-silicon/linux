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

    /// Stops reuse for good and hands back the kept buffers, to be freed outside the lock.
    pub(crate) fn close(&mut self) -> [Option<T>; N] {
        self.closed = true;
        self.len = 0;
        core::mem::replace(&mut self.free, [const { None }; N])
    }
}

/// Returns the buffer of a retired command to the pool behind `lock`, or frees it.
///
/// The buffer is scrubbed without holding the lock, and everything freed here is freed after the
/// lock is released.
pub(crate) fn give_back<T, const N: usize, G>(lock: impl Fn() -> G, mut item: T, outcome: Outcome)
where
    T: Scrub,
    G: DerefMut<Target = Recycler<T, N>>,
{
    if outcome == Outcome::Failed {
        let kept = lock().close();
        drop(kept);
        drop(item);
        return;
    }
    if !lock().has_room() {
        drop(item);
        return;
    }
    item.scrub();
    // The pool may have filled up or closed meanwhile.
    let rejected = lock().put(item);
    drop(rejected);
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
}
