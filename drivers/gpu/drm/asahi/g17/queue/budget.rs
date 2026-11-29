// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! How much a userspace queue's pending commands may keep allocated.
//!
//! drm_sched credits bound only the commands on the firmware rings. Behind them a queue could keep
//! any number of commands waiting on a stalled job or a foreign fence, and each keeps its packet,
//! its fence vectors and its publication links, several of which grow with the number of other
//! pending commands it covers. So each queue has a budget of units: [`COMMAND_UNITS`] for a
//! command's own state and one for each fence reference or publication link it holds. A
//! submission waits, interruptibly, while the queue has used the whole budget, and the units come
//! back as that memory is freed ([`Charge`]).

use kernel::{
    new_condvar, new_mutex,
    prelude::*,
    sync::{Arc, CondVar, Mutex},
};
use core::sync::atomic::{AtomicUsize, Ordering};

/// One command's own state: its packet with the validated command, its completion and frontier
/// entries, about 2.5 KB, or 80 publication links (32 bytes, the largest reference), rounded up.
pub(crate) const COMMAND_UNITS: usize = 128;

/// The whole budget of one queue, a policy constant: about 32 MB of what its pending commands hold
/// however it is made up (as links), and one submission (sized by its own arguments) past it.
/// Cyberpunk 2077's busiest queue (an M4 Pro, 555 commands pending, about 430 references each)
/// peaked at about 311,000 units, so this leaves it more than 3 times that. A queue of commands
/// holding no references may keep 8192 pending (64 hardware credits' worth 128 times over).
pub(crate) const UNITS: usize = 1 << 20;

#[pin_data]
pub(crate) struct Budget {
    used: AtomicUsize,
    limit: usize,
    #[pin]
    wait: Mutex<()>,
    #[pin]
    freed: CondVar,
}

impl Budget {
    pub(crate) fn new() -> Result<Arc<Self>> {
        Self::with_limit(UNITS)
    }

    pub(crate) fn with_limit(limit: usize) -> Result<Arc<Self>> {
        Arc::pin_init(
            pin_init!(Self {
                used: AtomicUsize::new(0),
                limit,
                wait <- new_mutex!((), "g17::Budget::wait"),
                freed <- new_condvar!("g17::Budget::freed"),
            }),
            GFP_KERNEL,
        )
    }

    /// The queue has used its whole budget: a submission waits ([`Self::wait_for_room`]) before
    /// it is taken.
    pub(crate) fn full(&self) -> bool {
        self.used.load(Ordering::Acquire) >= self.limit
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn used(&self) -> usize {
        self.used.load(Ordering::Acquire)
    }

    /// Takes `units` until the returned charge drops. Never refused: a submission is admitted
    /// whole once the queue is below its budget, so it may end up to one submission past it.
    pub(crate) fn charge(self: &Arc<Self>, units: usize) -> Charge {
        self.used.fetch_add(units, Ordering::AcqRel);
        Charge { budget: self.clone(), units }
    }

    /// Sleeps, interruptibly, until the queue is below its budget. Called without the queue's
    /// lock: what frees the budget never takes it.
    pub(crate) fn wait_for_room(&self) -> Result {
        let mut guard = self.wait.lock();
        while self.full() {
            if self.freed.wait_interruptible(&mut guard) {
                return Err(ERESTARTSYS);
            }
        }
        Ok(())
    }
}

impl crate::queue::Room for Budget {
    fn wait(&self) -> Result {
        self.wait_for_room()
    }
}

/// Units of a [`Budget`] held by whatever owns the charged memory.
pub(crate) struct Charge {
    budget: Arc<Budget>,
    units: usize,
}

impl Drop for Charge {
    fn drop(&mut self) {
        let budget = &self.budget;
        let before = budget.used.fetch_sub(self.units, Ordering::AcqRel);
        // Only dropping below the budget can let a waiter in. Taking the lock orders this wake-up
        // after a waiter's check, so it cannot miss it.
        if before >= budget.limit && before - self.units < budget.limit {
            let _guard = budget.wait.lock();
            budget.freed.notify_all();
        }
    }
}

#[kernel::macros::kunit_tests(asahi_g17_queue_budget)]
mod tests {
    use super::*;

    #[test]
    fn charges_fill_the_budget_until_they_drop() {
        let budget = Budget::with_limit(10).unwrap();
        let first = budget.charge(4);
        let second = budget.charge(6);
        assert!(budget.full());
        drop(first);
        assert!(!budget.full());
        assert_eq!(budget.used(), 6);
        drop(second);
        assert_eq!(budget.used(), 0);
        // A submission is admitted whole below the budget, so a charge may pass it.
        let large = budget.charge(25);
        assert!(budget.full());
        drop(large);
        assert!(!budget.full());
    }

    #[test]
    fn a_waiter_wakes_once_a_charge_drops_elsewhere() {
        let budget = Budget::with_limit(1).unwrap();
        let charge = budget.charge(1);
        assert!(budget.full());
        // Dropped by another task, as the scheduler's free_job work or event work drops a
        // packet while the submitter sleeps.
        kernel::workqueue::system()
            .try_spawn(GFP_KERNEL, move || {
                kernel::time::delay::fsleep(kernel::time::Delta::from_millis(20));
                drop(charge);
            })
            .unwrap();
        assert_eq!(budget.wait_for_room(), Ok(()));
        assert!(!budget.full());
    }
}
