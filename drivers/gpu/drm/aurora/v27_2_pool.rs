// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 double-buffered command pool geometry and state machine
//! with no kernel or MMIO dependencies.
//!
//! Carries the pool-coherency invariants from G13/G14 27.2 bring-up (`linux#6154`):
//! - Every command pool slot double-buffers all five firmware-visible objects (`commands`,
//!   `streams`, `tracking`, `cursors`, and `stamps`), so encoding into the spare buffer
//!   never races with firmware/GPU reads of the previously published buffer.
//! - `cursors` and `stamps` use 128-byte strides (`CURSOR_STRIDE`, `STAMPS_STRIDE`) so no
//!   two `(slot, buffer)` pairs share a 128-byte Firestorm cache line.
//! - Slot allocation skips both `busy` and `unacked` masks so an unacknowledged or
//!   quarantined slot is never rewritten while the firmware may still inspect it.
//! - The backing pool allocations must live in CPU write-combined (`MT_NORMAL_NC`) and
//!   ASC-uncached memory (`alloc.shared`, or `alloc.gpu` when `commands_read_by_gpu()`).

use super::v27_2_abi as abi;

/// Number of double-buffered sides per command pool slot (0 and 1).
pub(crate) const POOL_BUFFERS: usize = 2;

/// Total byte size of each of the five double-buffered pool backing allocations for
/// [`abi::POOL_SLOTS`] slots.
pub(crate) const POOL_COMMANDS_BYTES: usize =
    abi::POOL_SLOTS * POOL_BUFFERS * abi::COMMAND_STRIDE;
pub(crate) const POOL_STREAMS_BYTES: usize =
    abi::POOL_SLOTS * POOL_BUFFERS * abi::STREAM_STRIDE;
pub(crate) const POOL_TRACKING_BYTES: usize =
    abi::POOL_SLOTS * POOL_BUFFERS * abi::TRACKING_STRIDE;
pub(crate) const POOL_CURSORS_BYTES: usize =
    abi::POOL_SLOTS * POOL_BUFFERS * abi::CURSOR_STRIDE;
pub(crate) const POOL_STAMPS_BYTES: usize =
    abi::POOL_SLOTS * POOL_BUFFERS * abi::STAMPS_STRIDE;

const _: () = assert!(abi::CURSOR_STRIDE >= 128 && abi::CURSOR_STRIDE % 128 == 0);
const _: () = assert!(abi::STAMPS_STRIDE >= 128 && abi::STAMPS_STRIDE % 128 == 0);
const _: () = assert!(abi::TRACKING_STRIDE >= 128 && abi::TRACKING_STRIDE % 128 == 0);
const _: () = assert!(abi::STREAM_STRIDE >= 128 && abi::STREAM_STRIDE % 128 == 0);
const _: () = assert!(abi::COMMAND_STRIDE >= 128 && abi::COMMAND_STRIDE % 128 == 0);
const _: () = assert!(abi::POOL_SLOTS <= 64);

/// Byte offsets within each of the five pool allocations for one `(slot, buf)` pair.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct SlotOffsets {
    pub(crate) slot: usize,
    pub(crate) buf: usize,
    pub(crate) command: usize,
    pub(crate) stream: usize,
    pub(crate) tracking: usize,
    pub(crate) cursor: usize,
    pub(crate) stamps: usize,
}

/// Computes the byte offsets of `(slot, buf)` inside the five double-buffered pool arrays,
/// returning `None` if `slot >= abi::POOL_SLOTS` or `buf >= POOL_BUFFERS`.
pub(crate) const fn slot_offsets(slot: usize, buf: usize) -> Option<SlotOffsets> {
    if slot >= abi::POOL_SLOTS || buf >= POOL_BUFFERS {
        return None;
    }
    let idx = slot * POOL_BUFFERS + buf;
    Some(SlotOffsets {
        slot,
        buf,
        command: idx * abi::COMMAND_STRIDE,
        stream: idx * abi::STREAM_STRIDE,
        tracking: idx * abi::TRACKING_STRIDE,
        cursor: idx * abi::CURSOR_STRIDE,
        stamps: idx * abi::STAMPS_STRIDE,
    })
}

/// Pure state machine tracking allocation, publication, retirement, and acknowledgment of
/// the [`abi::POOL_SLOTS`] double-buffered command slots.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct PoolState {
    /// Bitmask of slots currently owned by an in-flight submission (from `allocate` to `retire`).
    busy: u64,
    /// Bitmask of slots whose published buffer has not yet been acknowledged safe for reuse
    /// (e.g., pending firmware drain or recovery quarantine).
    unacked: u64,
    /// Per-slot published buffer side (bit `slot` is 0 or 1).
    published_bits: u64,
    /// Round-robin cursor for fair slot selection.
    next_slot: usize,
}

impl PoolState {
    pub(crate) const fn new() -> Self {
        Self {
            busy: 0,
            unacked: 0,
            published_bits: 0,
            next_slot: 0,
        }
    }

    /// Returns the currently published buffer side (`0` or `1`) of `slot`.
    ///
    /// `retire()`, `registered()`, and `describe()` must read this side, never the spare side.
    pub(crate) const fn published_buffer(&self, slot: usize) -> usize {
        if abi::published_buffer(self.published_bits, slot) {
            1
        } else {
            0
        }
    }

    /// Returns the spare buffer side (`1 - published_buffer(slot)`) that the next encode on
    /// `slot` writes into before calling [`Self::publish`].
    pub(crate) const fn spare_buffer(&self, slot: usize) -> usize {
        1 - self.published_buffer(slot)
    }

    /// Allocates a free slot that is neither `busy` nor `unacked`, marks it `busy`, and
    /// returns the [`SlotOffsets`] of its **spare** buffer side for encoding.
    ///
    /// The caller must zero the spare cursor (`cursors[cursor] = 0`) and encode the command,
    /// stream, tracking, and stamp records into the spare offsets, then call [`Self::publish`]
    /// only when actually publishing to the firmware queue.
    pub(crate) fn allocate(&mut self) -> Option<SlotOffsets> {
        let slot = abi::find_free_slot(self.busy, self.unacked, self.next_slot)?;
        self.allocate_slot(slot)
    }

    /// Claims a specific free slot that is neither `busy` nor `unacked`, marks it
    /// `busy`, advances `next_slot`, and returns its **spare** buffer [`SlotOffsets`].
    pub(crate) fn allocate_slot(&mut self, slot: usize) -> Option<SlotOffsets> {
        if slot >= abi::POOL_SLOTS || ((self.busy | self.unacked) & (1u64 << slot)) != 0 {
            return None;
        }
        self.busy |= 1u64 << slot;
        self.next_slot = (slot + 1) % abi::POOL_SLOTS;
        slot_offsets(slot, self.spare_buffer(slot))
    }

    pub(crate) const fn next_slot(&self) -> usize {
        self.next_slot
    }

    /// Commits a previously allocated slot's spare buffer as the newly published buffer,
    /// flipping `published_buffer(slot)` and returning the published [`SlotOffsets`].
    ///
    /// Returns `None` if `slot` is out of range or not currently `busy`.
    pub(crate) fn publish(&mut self, slot: usize) -> Option<SlotOffsets> {
        if slot >= abi::POOL_SLOTS || (self.busy & (1u64 << slot)) == 0 {
            return None;
        }
        self.published_bits ^= 1u64 << slot;
        slot_offsets(slot, self.published_buffer(slot))
    }

    /// Cancels an allocated slot before publication (leaving `published_bits` unchanged).
    pub(crate) fn cancel(&mut self, slot: usize) {
        if slot < abi::POOL_SLOTS {
            self.busy &= !(1u64 << slot);
        }
    }

    /// Retires a published slot, clearing its `busy` bit. If `keep_unacked` is true, marks the
    /// slot in `unacked` so it will not be reallocated until [`Self::ack`] is called.
    pub(crate) fn retire(&mut self, slot: usize, keep_unacked: bool) {
        if slot < abi::POOL_SLOTS {
            let bit = 1u64 << slot;
            self.busy &= !bit;
            if keep_unacked {
                self.unacked |= bit;
            }
        }
    }

    /// Marks an already-retired or live slot as unacknowledged until [`Self::ack`].
    pub(crate) fn mark_unacked(&mut self, slot: usize) {
        if slot < abi::POOL_SLOTS {
            self.unacked |= 1u64 << slot;
        }
    }

    /// Acknowledges that the firmware can no longer reference `slot`'s published buffer.
    pub(crate) fn ack(&mut self, slot: usize) {
        if slot < abi::POOL_SLOTS {
            self.unacked &= !(1u64 << slot);
        }
    }

    /// Returns the published [`SlotOffsets`] of `slot` for retirement/inspection.
    pub(crate) const fn published_offsets(&self, slot: usize) -> Option<SlotOffsets> {
        slot_offsets(slot, self.published_buffer(slot))
    }

    pub(crate) const fn busy_mask(&self) -> u64 {
        self.busy
    }

    pub(crate) const fn unacked_mask(&self) -> u64 {
        self.unacked
    }

    pub(crate) const fn free_count(&self) -> usize {
        abi::POOL_SLOTS - ((self.busy | self.unacked).count_ones() as usize)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn allocate_writes_spare_and_publish_flips_buffer() {
        let mut pool = PoolState::new();
        assert_eq!(pool.free_count(), abi::POOL_SLOTS);
        assert_eq!(pool.published_buffer(0), 0);

        // First allocate on slot 0 must encode into spare buffer 1, NOT published 0.
        let enc0 = pool.allocate().unwrap();
        assert_eq!(enc0.slot, 0);
        assert_eq!(enc0.buf, 1);
        assert_eq!(pool.published_buffer(0), 0);

        // Cancel without publishing keeps published_buffer(0) == 0.
        pool.cancel(0);
        assert_eq!(pool.published_buffer(0), 0);
        assert_eq!(pool.busy_mask(), 0);

        // Allocate and publish flips published_buffer to the encoded side.
        let enc1 = pool.allocate().unwrap();
        assert_eq!(enc1.slot, 1);
        assert_eq!(enc1.buf, 1);
        let pub1 = pool.publish(1).unwrap();
        assert_eq!(pub1, enc1);
        assert_eq!(pool.published_buffer(1), 1);
        assert_eq!(pool.published_offsets(1).unwrap(), pub1);

        // Retire slot 1, then wrap all the way back to slot 1 -> must encode into buffer 0!
        pool.retire(1, false);
        for _ in 0..(abi::POOL_SLOTS - 1) {
            let e = pool.allocate().unwrap();
            pool.publish(e.slot).unwrap();
            pool.retire(e.slot, false);
        }
        let enc1_again = pool.allocate().unwrap();
        assert_eq!(enc1_again.slot, 1);
        assert_eq!(enc1_again.buf, 0);
        assert_eq!(pool.published_buffer(1), 1);
        assert_ne!(enc1_again.command, pub1.command);
        assert_ne!(enc1_again.stream, pub1.stream);
        assert_ne!(enc1_again.tracking, pub1.tracking);
        assert_ne!(enc1_again.cursor, pub1.cursor);
        assert_ne!(enc1_again.stamps, pub1.stamps);
    }

    #[test]
    fn unacked_slot_is_never_reallocated_until_acked() {
        let mut pool = PoolState::new();
        let e0 = pool.allocate().unwrap();
        assert_eq!(e0.slot, 0);
        pool.publish(0).unwrap();
        pool.retire(0, true);
        assert_eq!(pool.busy_mask(), 0);
        assert_eq!(pool.unacked_mask(), 1);
        assert_eq!(pool.free_count(), abi::POOL_SLOTS - 1);

        // Allocate all remaining 47 slots -> slot 0 is skipped and pool exhausts at 47.
        for _ in 1..abi::POOL_SLOTS {
            let e = pool.allocate().unwrap();
            assert_ne!(e.slot, 0);
        }
        assert_eq!(pool.allocate(), None);

        // Acking slot 0 immediately makes it available again.
        pool.ack(0);
        assert_eq!(pool.free_count(), 1);
        let reused = pool.allocate().unwrap();
        assert_eq!(reused.slot, 0);
        assert_eq!(reused.buf, 0); // Spare of published buffer 1.
    }

    #[test]
    fn every_slot_and_buffer_is_128b_cacheline_isolated() {
        let mut prev_cursor = None;
        let mut prev_stamps = None;
        for slot in 0..abi::POOL_SLOTS {
            for buf in 0..POOL_BUFFERS {
                let o = slot_offsets(slot, buf).unwrap();
                assert_eq!(o.command % 128, 0);
                assert_eq!(o.stream % 128, 0);
                assert_eq!(o.tracking % 128, 0);
                assert_eq!(o.cursor % 128, 0);
                assert_eq!(o.stamps % 128, 0);
                assert!(o.command + abi::COMMAND_STRIDE <= POOL_COMMANDS_BYTES);
                assert!(o.stream + abi::STREAM_STRIDE <= POOL_STREAMS_BYTES);
                assert!(o.tracking + abi::TRACKING_STRIDE <= POOL_TRACKING_BYTES);
                assert!(o.cursor + abi::CURSOR_STRIDE <= POOL_CURSORS_BYTES);
                assert!(o.stamps + abi::STAMPS_STRIDE <= POOL_STAMPS_BYTES);
                if let Some(pc) = prev_cursor {
                    assert!(o.cursor >= pc + 128);
                }
                if let Some(ps) = prev_stamps {
                    assert!(o.stamps >= ps + 128);
                }
                prev_cursor = Some(o.cursor);
                prev_stamps = Some(o.stamps);
            }
        }
        assert_eq!(slot_offsets(abi::POOL_SLOTS, 0), None);
        assert_eq!(slot_offsets(0, POOL_BUFFERS), None);
    }
}
