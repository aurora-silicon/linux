// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Leaf tables needed by one locked VM_BIND preparation pass.

/// Sparse tiles often alternate between a writable address and its read-only shadow.
/// Remember both slots without allocating under the VM lock. Evicting a slot can only
/// cause another walk or an extra reservation. Never carry this across a lock drop.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct RecentLeafTables([Option<u64>; 2]);

impl RecentLeafTables {
    /// Return false only for a slot already accounted for during this pass.
    pub(crate) fn insert(&mut self, slot: u64) -> bool {
        if self.0.contains(&Some(slot)) {
            return false;
        }
        self.0 = [Some(slot), self.0[0]];
        true
    }
}
