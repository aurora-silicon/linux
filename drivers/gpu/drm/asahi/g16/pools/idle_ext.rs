// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! When an idle VM's PB heap may grow again (pure functions).
//!
//! A grown heap is unmapped only after the VM has rendered with its base heap
//! ([`super::Pools::release_idle_heap`]). A desktop shell that wakes for a frame or two overlaps
//! those renders, which alone makes it grow, so without this hold it would go back to the large
//! heap each time and never release it. A VM that keeps rendering gets the heap back.

/// Renders a VM submits after an idle time before its PB heap may grow again: about half a
/// second of two-pass frames.
pub(crate) const HOLD_RENDERS: u32 = 64;

/// Renders left until the PB heap may grow. Zero (the default) does not hold it.
#[derive(Copy, Clone, Debug, Default, Eq, PartialEq)]
pub(crate) struct HeapHold(u32);

impl HeapHold {
    /// The idle VM let go of its grown heap.
    pub(crate) fn start(&mut self) {
        self.0 = HOLD_RENDERS;
    }
    /// The VM submits `count` renders, the first after an idle time if `idle`.
    pub(crate) fn note_renders(&mut self, count: u32, idle: bool) {
        if idle && self.active() {
            self.start();
        }
        self.0 = self.0.saturating_sub(count);
    }
    /// Whether the heap must not grow yet.
    pub(crate) fn active(&self) -> bool {
        self.0 != 0
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_new_vm_is_not_held() {
        let mut hold = HeapHold::default();
        assert!(!hold.active());
        hold.note_renders(1, false);
        hold.note_renders(1, true);
        assert!(!hold.active());
    }

    #[test]
    fn a_busy_vm_gets_its_heap_back() {
        let mut hold = HeapHold::default();
        hold.start();
        hold.note_renders(1, true);
        for _ in 0..HOLD_RENDERS - 2 {
            hold.note_renders(1, false);
        }
        assert!(hold.active());
        hold.note_renders(1, false);
        assert!(!hold.active());
        hold.start();
        hold.note_renders(u32::MAX, false);
        assert!(!hold.active());
    }

    #[test]
    fn short_wakeups_stay_held() {
        let mut hold = HeapHold::default();
        hold.start();
        for _ in 0..1000 {
            hold.note_renders(2, true);
            hold.note_renders(2, false);
            assert!(hold.active());
        }
    }
}
