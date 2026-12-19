// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Per-queue cache of validated user spans.
//!
//! A queue keeps the page-aligned spans it has found mapped, with the access each was found
//! with, keyed by the VM's mapping epoch. Unmaps and remaps advance the epoch and drop every
//! proof; mappings of unmapped addresses keep it. A span covered by a proof of the same epoch
//! and at least the requested access skips the page-table walk.

use kernel::prelude::*;

use super::{hw, vm};
use crate::mmu;

/// Spans one queue retains.
const MAX_PROOFS: usize = 128;

const READ: u8 = 1;
const WRITE: u8 = 2;

/// Validated `(first, size, access)` spans of one mapping epoch.
pub(crate) struct ProofCache {
    epoch: Option<u64>,
    spans: [(u64, u64, u8); MAX_PROOFS],
    count: usize,
}

impl ProofCache {
    #[cfg(test)]
    pub(crate) const fn new() -> Self {
        Self {
            epoch: None,
            spans: [(0, 0, 0); MAX_PROOFS],
            count: 0,
        }
    }

    /// Allocates a cache on the heap without staging it on the kernel stack.
    #[cfg(not(test))]
    pub(crate) fn new_boxed() -> Result<KBox<Self>> {
        KBox::init(
            init!(Self {
                epoch: None,
                spans <- ::pin_init::init_array_from_fn(|_| (0, 0, 0)),
                count: 0,
            }),
            GFP_KERNEL,
        )
    }

    fn invalidate(&mut self) {
        self.epoch = None;
        self.count = 0;
    }

    /// Whether `outer` covers `inner` with at least its access.
    fn contains(outer: (u64, u64, u8), inner: (u64, u64, u8)) -> bool {
        outer.2 & inner.2 == inner.2 && inner.0 >= outer.0 && inner.0 + inner.1 <= outer.0 + outer.1
    }

    fn covers(&self, epoch: Option<u64>, span: (u64, u64, u8)) -> bool {
        epoch.is_some()
            && self.epoch == epoch
            && self.spans[..self.count]
                .iter()
                .any(|&proof| Self::contains(proof, span))
    }

    fn record(&mut self, epoch: Option<u64>, mut span: (u64, u64, u8)) {
        if epoch.is_none() {
            self.invalidate();
            return;
        }
        if self.epoch != epoch {
            self.epoch = epoch;
            self.count = 0;
        }
        // Merge only equal access, so a writable neighbour never widens a read-only proof.
        // A merge can join an earlier entry: restart the scan.
        let mut index = 0;
        while index < self.count {
            let proof = self.spans[index];
            let (end, proof_end) = (span.0 + span.1, proof.0 + proof.1);
            if Self::contains(span, proof)
                || (span.2 == proof.2 && span.0 <= proof_end && proof.0 <= end)
            {
                let start = span.0.min(proof.0);
                span = (start, end.max(proof_end) - start, span.2);
                self.count -= 1;
                self.spans[index] = self.spans[self.count];
                index = 0;
            } else {
                index += 1;
            }
        }
        // shortcut: a full cache starts over, enough for a queue's working set of spans.
        if self.count == MAX_PROOFS {
            self.count = 0;
        }
        self.spans[self.count] = span;
        self.count += 1;
    }
}

/// Checks that `[start, end)` (rounded out to pages) is user memory mapped with the requested
/// GPU access: a driver range ENOENT, outside the user range EINVAL, an unmapped page ENOENT, a
/// page without the access EACCES. A span `proofs` covers in the VM's current epoch is not
/// walked again.
pub(crate) fn cover(
    vm: &mut mmu::VmReadGuard<'_>,
    proofs: &mut ProofCache,
    start: u64,
    end: u64,
    read: bool,
    write: bool,
) -> Result {
    let mask = mmu::UAT_PGMSK as u64;
    if end <= start {
        return Err(EINVAL);
    }
    let first = start & !mask;
    let last = end.checked_add(mask).ok_or(EINVAL)? & !mask;
    // Every G15 driver mapping of a user VM is a client alias inside the fixed reserved ranges
    // (`vm::ClientAlias::check`), so testing those three ranges finds every driver range without
    // walking the alias mappings under the VM's lifetime lock on each span.
    if vm::reserved_ranges()
        .iter()
        .any(|reserved| first < reserved.end && reserved.start < last)
    {
        return Err(ENOENT);
    }
    let range = hw::USER_RANGE;
    if first < range.start || last > range.end {
        return Err(EINVAL);
    }
    let span = (
        first,
        last - first,
        if read { READ } else { 0 } | if write { WRITE } else { 0 },
    );
    let epoch = vm.epoch();
    if proofs.covers(epoch, span) {
        return Ok(());
    }
    if vm.covers_range(first, last - first, read, write) {
        proofs.record(epoch, span);
        Ok(())
    } else if vm.covers_range(first, last - first, false, false) {
        Err(EACCES)
    } else {
        Err(ENOENT)
    }
}
