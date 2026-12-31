// SPDX-License-Identifier: GPL-2.0-only

//! SKSM wait-notify (WN) slot table and lease tracking.

use super::*;

pub(crate) const SKSM_WN_COUNT: usize = 63;

#[derive(Clone, Copy)]
pub(crate) struct WnLease {
    pub(crate) slot: *const StampSlot,
    pub(crate) stamp: u64,
    pub(crate) comp: *const u32,
    pub(crate) min_comp: u32,
    pub(crate) open: bool,
}

impl WnLease {
    fn completed(&self) -> bool {
        if self.open {
            return false;
        }
        // SAFETY: a queue gives back its leases (`release_sksm_wns_of`) before its stamp slot
        unsafe {
            let slot = &*self.slot;
            slot.settled_unfinished(self.stamp)
                || (slot.retired_lockless() >= self.stamp
                    && u32::from_le(core::ptr::read_volatile(self.comp)) >= self.min_comp)
        }
    }
}

pub(crate) struct WnTable {
    claimed: u64,
    pub(super) lease: [Option<WnLease>; SKSM_WN_COUNT],
    words: [u32; SKSM_WN_COUNT],
    owners: [u64; SKSM_WN_COUNT],
    quarantined_qid: [u8; SKSM_WN_COUNT],
}

#[inline]
fn next_wn_word(word: u32) -> u32 {
    let next = word.wrapping_add(1);
    if next < 0x40 { 0x40 } else { next }
}

/// Number of `next_wn_word` steps from `tail` to `head` (skipping the reserved `0..0x40` band).
#[inline]
fn wn_distance(head: u32, tail: u32) -> u32 {
    let raw = head.wrapping_sub(tail);
    if head < tail { raw.wrapping_sub(0x40) } else { raw }
}

impl WnTable {
    pub(crate) const fn new() -> Self {
        Self {
            claimed: 0,
            lease: [None; SKSM_WN_COUNT],
            words: [0; SKSM_WN_COUNT],
            owners: [0; SKSM_WN_COUNT],
            quarantined_qid: [u8::MAX; SKSM_WN_COUNT],
        }
    }

    /// `Vm::claim_sksm_wn` on this table for context `owner` (linux#6056): keep each context's
    /// WorkNode allocation within the non-wrapping window `[next .. oldest_live + 64)` so a
    /// completed node linked behind an older live node on firmware's work list cannot be
    /// overwritten, and advance `wn_next` only on a successful claim.
    pub(crate) fn claim_for(&mut self, owner: u64, wn_next: &mut u32) -> Option<(usize, u32)> {
        let mut live = self.claimed;
        while live != 0 {
            let idx = live.trailing_zeros() as usize;
            live &= live - 1;
            if idx < SKSM_WN_COUNT && self.lease[idx].is_some_and(|l| l.completed()) {
                self.claimed &= !(1u64 << idx);
                self.lease[idx] = None;
            }
        }

        let start = *wn_next;
        let mut oldest: Option<u32> = None;
        let mut max_dist: u32 = 0;
        let mut rem = self.claimed;
        while rem != 0 {
            let idx = rem.trailing_zeros() as usize;
            rem &= rem - 1;
            if idx < SKSM_WN_COUNT && self.owners[idx] == owner {
                let w = self.words[idx];
                let d = wn_distance(start, w);
                if oldest.is_none() || d > max_dist {
                    oldest = Some(w);
                    max_dist = d;
                }
            }
        }

        let mut word = start;
        for _ in 0..64 {
            if let Some(old) = oldest {
                if wn_distance(word, old) >= 64 {
                    return None;
                }
            }
            let idx = (word & 63) as usize;
            if idx < SKSM_WN_COUNT {
                let bit = 1u64 << idx;
                if self.claimed & bit == 0 {
                    self.claimed |= bit;
                    self.words[idx] = word;
                    self.owners[idx] = owner;
                    *wn_next = next_wn_word(word);
                    return Some((idx, word));
                }
            }
            word = next_wn_word(word);
        }
        None
    }

    pub(crate) fn release(&mut self, idx: usize) {
        if idx < SKSM_WN_COUNT {
            self.claimed &= !(1u64 << idx);
            self.lease[idx] = None;
            self.quarantined_qid[idx] = u8::MAX;
        }
    }

    pub(crate) fn quarantine_of(&mut self, slot: *const StampSlot, qid: u32) {
        let tag = u8::try_from(qid).ok().filter(|&q| q != u8::MAX);
        for idx in 0..SKSM_WN_COUNT {
            if self.lease[idx].is_some_and(|l| core::ptr::eq(l.slot, slot)) {
                self.lease[idx] = None;
                if let Some(q) = tag {
                    self.quarantined_qid[idx] = q;
                } else {
                    self.claimed &= !(1u64 << idx);
                    self.quarantined_qid[idx] = u8::MAX;
                }
            }
        }
    }

    pub(crate) fn release_quarantined(&mut self, qid: u32) {
        let Ok(tag) = u8::try_from(qid) else { return; };
        if tag == u8::MAX {
            return;
        }
        for idx in 0..SKSM_WN_COUNT {
            if self.quarantined_qid[idx] == tag {
                self.quarantined_qid[idx] = u8::MAX;
                self.lease[idx] = None;
                self.claimed &= !(1u64 << idx);
            }
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn set_lease_for_test(&mut self, idx: usize, lease: WnLease) {
        if idx < SKSM_WN_COUNT {
            self.lease[idx] = Some(lease);
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn extend_lease_for_test(&mut self, idx: usize, stamp: u64, min_comp: u32) {
        if let Some(lease) = self.lease.get_mut(idx).and_then(Option::as_mut) {
            lease.stamp = stamp;
            lease.min_comp = min_comp;
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn close_lease_for_test(&mut self, idx: usize) {
        if let Some(lease) = self.lease.get_mut(idx).and_then(Option::as_mut) {
            lease.open = false;
        }
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) fn lease_open_for_test(&self, idx: usize) -> bool {
        self.lease
            .get(idx)
            .and_then(Option::as_ref)
            .is_some_and(|l| l.open)
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn claimed_count_for_test(&self) -> u32 {
        self.claimed.count_ones()
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn is_claimed_for_test(&self, idx: usize) -> bool {
        idx < SKSM_WN_COUNT && (self.claimed & (1u64 << idx)) != 0
    }

    #[cfg(CONFIG_KUNIT = "y")]
    pub(crate) const fn has_lease_for_test(&self, idx: usize) -> bool {
        idx < SKSM_WN_COUNT && self.lease[idx].is_some()
    }
}

// SAFETY: the leases' pointers stay valid while held (`WnLease::completed`); the table is only
unsafe impl Send for WnTable {}

impl Vm {
    pub(crate) fn claim_sksm_wn(&self, owner: u64, wn_next: &mut u32) -> Option<(usize, u32)> {
        self.sksm_wn.lock().claim_for(owner, wn_next)
    }

    pub(crate) fn release_sksm_wn(&self, idx: usize) {
        self.sksm_wn.lock().release(idx);
    }

    pub(crate) fn lease_sksm_wn(&self, idx: usize, lease: WnLease) {
        if idx < SKSM_WN_COUNT {
            self.sksm_wn.lock().lease[idx] = Some(lease);
        }
    }

    pub(crate) fn extend_sksm_wn(&self, idx: usize, stamp: u64, min_comp: u32) {
        if let Some(lease) = self
            .sksm_wn
            .lock()
            .lease
            .get_mut(idx)
            .and_then(Option::as_mut)
        {
            lease.stamp = stamp;
            lease.min_comp = min_comp;
        }
    }

    pub(crate) fn close_sksm_wn(&self, idx: usize) {
        if let Some(lease) = self
            .sksm_wn
            .lock()
            .lease
            .get_mut(idx)
            .and_then(Option::as_mut)
        {
            lease.open = false;
        }
    }

    pub(crate) fn sksm_wn_holder_fence(&self) -> Option<Fence> {
        let t = self.sksm_wn.lock();
        let ahead = |l: &WnLease| {
            // SAFETY: as in `WnLease::completed`.
            l.stamp
                .saturating_sub(unsafe { &*l.slot }.retired_lockless())
        };
        let lease = t
            .lease
            .iter()
            .flatten()
            .filter(|l| !l.open && !l.completed())
            .min_by_key(|l| ahead(l))?;
        // SAFETY: as in `WnLease::completed`.
        unsafe { &*lease.slot }.pending_fence(lease.stamp)
    }

    pub(crate) fn release_sksm_wns_of(&self, slot: &StampSlot) {
        let mut t = self.sksm_wn.lock();
        for idx in 0..SKSM_WN_COUNT {
            if t.lease[idx].is_some_and(|l| core::ptr::eq(l.slot, slot)) {
                t.lease[idx] = None;
                t.quarantined_qid[idx] = u8::MAX;
                t.claimed &= !(1u64 << idx);
            }
        }
    }

    /// Detach `slot`'s raw lease pointers when an undrained SKSM graph enters quarantine while
    /// keeping its work-node slots claimed until the graph leaves quarantine (`qid`).
    pub(crate) fn quarantine_sksm_wns_of(&self, slot: &StampSlot, qid: u32) {
        self.sksm_wn.lock().quarantine_of(slot, qid);
    }

    /// Release work-node slots held on behalf of quarantined queue `qid`.
    pub(crate) fn release_quarantined_sksm_wns(&self, qid: u32) {
        self.sksm_wn.lock().release_quarantined(qid);
    }
}
