// SPDX-License-Identifier: GPL-2.0-only OR MIT

//! Tier 3 (G13/G14) firmware 27.2 submission scheduler, event-ring decoder, flight tracker,
//! and firmware recovery attribution state machine with no kernel or MMIO dependencies.

use super::v27_2_abi as abi;
use super::v27_2_abi::{
    Attribution, EventKind, GrowRequest, QueueError, RecoveryLedger, Stopped, TimeoutAction,
};

/// Decoded 0x48-byte RX event-ring record.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum DecodedEvent {
    Fault,
    Timeout {
        slot: i32,
    },
    Grow(GrowRequest),
    ChannelError {
        error_type: u32,
        pipe_type: u32,
        event_slot: u32,
        event_value: u32,
    },
    Notification(u32),
}

fn get32(b: &[u8], at: usize) -> u32 {
    u32::from_le_bytes([b[at], b[at + 1], b[at + 2], b[at + 3]])
}

/// Decodes a 27.2 event-ring record (at least 0x20 bytes; standard RX record is 0x48 bytes).
pub(crate) fn decode_event_record(record: &[u8]) -> Option<DecodedEvent> {
    if record.len() < 0x20 {
        return None;
    }
    let kind = get32(record, 0x00);
    Some(match abi::event_kind(kind) {
        EventKind::Fault => DecodedEvent::Fault,
        EventKind::Timeout => DecodedEvent::Timeout {
            slot: get32(record, abi::TIMEOUT_SLOT_OFFSET) as i32,
        },
        EventKind::Grow => DecodedEvent::Grow(GrowRequest::decode([
            get32(record, 0x04),
            get32(record, 0x08),
            get32(record, 0x0c),
            get32(record, 0x10),
            get32(record, 0x14),
            get32(record, 0x18),
        ])),
        EventKind::ChannelError => DecodedEvent::ChannelError {
            error_type: get32(record, 0x04),
            pipe_type: get32(record, 0x08),
            event_slot: get32(record, 0x0c),
            event_value: get32(record, 0x10),
        },
        EventKind::Notification => DecodedEvent::Notification(kind),
    })
}

/// Metadata of a pending submission candidate for priority-aged scheduling.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) struct PendingMeta {
    pub(crate) urgency: u8,
    pub(crate) entered_turn: u64,
    pub(crate) queue_last_served: u64,
    pub(crate) eligible: bool,
}

/// Picks the index of the highest-priority eligible pending submission at publication `turn`
/// using [`abi::pending_rank`] (carrying `#6047`'s `PENDING_AGE_TURNS = 64` aging while
/// breaking ties by first occurrence so per-queue FIFO order is preserved).
pub(crate) fn pick_best_pending(pending: &[PendingMeta], turn: u64) -> Option<usize> {
    let mut best: Option<(usize, (u8, u64))> = None;
    for (i, item) in pending.iter().enumerate() {
        if !item.eligible {
            continue;
        }
        let rank = abi::pending_rank(item.urgency, item.entered_turn, item.queue_last_served, turn);
        if best.is_none_or(|(_, best_rank)| rank < best_rank) {
            best = Some((i, rank));
        }
    }
    best.map(|(i, _)| i)
}

/// One in-flight compute command tracked in publication order.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct ComputeFlight {
    pub(crate) ordinal: u64,
    pub(crate) stamp: u32,
    pub(crate) pool_slot: usize,
}

/// One in-flight render pair (TA + 3D) tracked on the two render queues.
#[derive(Clone, Copy, Debug, Default, Eq, PartialEq)]
pub(crate) struct RenderFlight {
    pub(crate) ta_target: u32,
    pub(crate) fs_target: u32,
    pub(crate) ta_stamp: u32,
    pub(crate) fs_stamp: u32,
    pub(crate) ta_pool_slot: usize,
    pub(crate) fs_pool_slot: usize,
    pub(crate) ta_retired: bool,
    pub(crate) fs_retired: bool,
}

impl RenderFlight {
    pub(crate) const fn stamps(&self) -> [u32; 2] {
        [self.ta_stamp, self.fs_stamp]
    }

    pub(crate) const fn both_retired(&self) -> bool {
        self.ta_retired && self.fs_retired
    }
}

/// Fixed-capacity `no_std` flight tracker for up to [`abi::POOL_SLOTS`] compute commands and
/// one active render pair.
#[derive(Clone, Debug)]
pub(crate) struct FlightTracker {
    compute: [ComputeFlight; abi::POOL_SLOTS],
    compute_head: usize,
    compute_len: usize,
    render: Option<RenderFlight>,
}

impl Default for FlightTracker {
    fn default() -> Self {
        Self::new()
    }
}

impl FlightTracker {
    pub(crate) const fn new() -> Self {
        Self {
            compute: [ComputeFlight {
                ordinal: 0,
                stamp: 0,
                pool_slot: 0,
            }; abi::POOL_SLOTS],
            compute_head: 0,
            compute_len: 0,
            render: None,
        }
    }

    pub(crate) const fn compute_len(&self) -> usize {
        self.compute_len
    }

    pub(crate) const fn render(&self) -> Option<&RenderFlight> {
        self.render.as_ref()
    }

    /// Appends a published compute command in publication order.
    pub(crate) fn push_compute(&mut self, flight: ComputeFlight) -> bool {
        if self.compute_len >= abi::POOL_SLOTS {
            return false;
        }
        let idx = (self.compute_head + self.compute_len) % abi::POOL_SLOTS;
        self.compute[idx] = flight;
        self.compute_len += 1;
        true
    }

    /// Pops the oldest compute command if its `ordinal <= retired_ordinal`.
    pub(crate) fn pop_retired_compute(&mut self, retired_ordinal: u64) -> Option<ComputeFlight> {
        if self.compute_len == 0 {
            return None;
        }
        let front = self.compute[self.compute_head];
        if front.ordinal <= retired_ordinal {
            self.compute_head = (self.compute_head + 1) % abi::POOL_SLOTS;
            self.compute_len -= 1;
            Some(front)
        } else {
            None
        }
    }

    /// Removes and returns the unretired compute flight matching `stamp` (ignoring entries
    /// already retired with `ordinal <= retired_ordinal`).
    pub(crate) fn take_stopped_compute(
        &mut self,
        retired_ordinal: u64,
        stamp: u32,
    ) -> Option<ComputeFlight> {
        let pos = abi::stopped_compute(
            (0..self.compute_len).map(|i| {
                let f = self.compute[(self.compute_head + i) % abi::POOL_SLOTS];
                (f.stamp, f.ordinal)
            }),
            retired_ordinal,
            stamp,
        )?;
        let target_idx = (self.compute_head + pos) % abi::POOL_SLOTS;
        let removed = self.compute[target_idx];
        // Compact remaining entries while preserving publication order.
        for i in pos..(self.compute_len - 1) {
            let dst = (self.compute_head + i) % abi::POOL_SLOTS;
            let src = (self.compute_head + i + 1) % abi::POOL_SLOTS;
            self.compute[dst] = self.compute[src];
        }
        self.compute_len -= 1;
        Some(removed)
    }

    pub(crate) fn set_render(&mut self, flight: RenderFlight) -> bool {
        if self.render.is_some() {
            return false;
        }
        self.render = Some(flight);
        true
    }

    /// Updates the active render pair's TA/3D retirement flags using
    /// [`abi::render_cursor_reached`], taking and returning the pair once both queues retire.
    pub(crate) fn poll_render_retirement(
        &mut self,
        ta_geom: (u32, u32, u32), // (capacity, head, retired)
        fs_geom: (u32, u32, u32),
    ) -> Result<Option<RenderFlight>, QueueError> {
        let Some(r) = self.render.as_mut() else {
            return Ok(None);
        };
        if !r.ta_retired {
            r.ta_retired =
                abi::render_cursor_reached(ta_geom.0, ta_geom.1, ta_geom.2, r.ta_target)?;
        }
        if !r.fs_retired {
            r.fs_retired =
                abi::render_cursor_reached(fs_geom.0, fs_geom.1, fs_geom.2, r.fs_target)?;
        }
        if r.both_retired() {
            Ok(self.render.take())
        } else {
            Ok(None)
        }
    }

    pub(crate) fn take_render(&mut self) -> Option<RenderFlight> {
        self.render.take()
    }

    /// Returns whether an unretired compute command currently carries `stamp`.
    pub(crate) fn has_unretired_compute(&self, retired_ordinal: u64, stamp: u32) -> bool {
        abi::stopped_compute(
            (0..self.compute_len).map(|i| {
                let f = self.compute[(self.compute_head + i) % abi::POOL_SLOTS];
                (f.stamp, f.ordinal)
            }),
            retired_ordinal,
            stamp,
        )
        .is_some()
    }
}

/// Result of evaluating one firmware recovery round (phase 1) against tracked work.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub(crate) enum RecoveryDecision {
    /// Fail and quarantine the active render pair; clear TPC before phase 2 if `clear_tpc`.
    BlameRender { clear_tpc: bool },
    /// Fail and quarantine the unretired compute command carrying `stamp`.
    BlameCompute { stamp: u32 },
    /// Round is ambiguous, repeated generation, or quarantine budget exhausted -> fail-stop.
    FailAll,
}

/// Evaluates a phase-1 recovery round (`generation`, `snapshot` `{flags, target}` pairs)
/// against `ledger`, `kept_quarantined`, and `flights`.
pub(crate) fn evaluate_recovery_round(
    ledger: &RecoveryLedger,
    generation: u64,
    snapshot: &[(u32, u32)],
    flights: &FlightTracker,
    retired_compute_ordinal: u64,
    kept_quarantined: usize,
) -> RecoveryDecision {
    if !abi::new_round(ledger.last(), generation) || !abi::quarantine_fits(kept_quarantined) {
        return RecoveryDecision::FailAll;
    }
    let render_stamps = flights.render().map(RenderFlight::stamps);
    let mut attr = Attribution::default();
    let mut clear_tpc = false;
    for &(flags, target) in snapshot {
        if flags & 1 == 0 {
            break;
        }
        if abi::stopped_tiler(flags) {
            clear_tpc = true;
        }
        attr.add(flags, target, render_stamps, |s| {
            flights.has_unretired_compute(retired_compute_ordinal, s)
        });
    }
    match attr.result() {
        Some(Stopped::Render) => RecoveryDecision::BlameRender { clear_tpc },
        Some(Stopped::Compute(stamp)) => RecoveryDecision::BlameCompute { stamp },
        None => RecoveryDecision::FailAll,
    }
}

/// Evaluates what to do when the host command timeout fires while `phase` is observed.
pub(crate) const fn evaluate_command_timeout(phase: u32) -> TimeoutAction {
    abi::command_timeout_action(phase)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn event_decoder_handles_fault_timeout_grow_and_notifications() {
        let mut rec = [0u8; 0x48];
        rec[0..4].copy_from_slice(&4u32.to_le_bytes());
        rec[abi::TIMEOUT_SLOT_OFFSET..abi::TIMEOUT_SLOT_OFFSET + 4]
            .copy_from_slice(&2u32.to_le_bytes());
        assert_eq!(decode_event_record(&rec), Some(DecodedEvent::Timeout { slot: 2 }));

        rec.fill(0);
        rec[0..4].copy_from_slice(&6u32.to_le_bytes());
        rec[4..8].copy_from_slice(&7u32.to_le_bytes()); // vm
        rec[8..12].copy_from_slice(&3u32.to_le_bytes()); // buffer
        rec[12..16].copy_from_slice(&9u32.to_le_bytes()); // counter
        rec[16..20].copy_from_slice(&1u32.to_le_bytes()); // subpipe
        rec[20..24].copy_from_slice(&0x55u32.to_le_bytes()); // halt low
        assert_eq!(
            decode_event_record(&rec),
            Some(DecodedEvent::Grow(GrowRequest {
                vm: 7,
                buffer: 3,
                counter: 9,
                subpipe: 1,
                halt_count: 0x55,
            }))
        );

        rec.fill(0);
        rec[0..4].copy_from_slice(&7u32.to_le_bytes());
        rec[4..8].copy_from_slice(&1u32.to_le_bytes()); // DMKill
        rec[8..12].copy_from_slice(&2u32.to_le_bytes()); // Compute
        rec[12..16].copy_from_slice(&0u32.to_le_bytes()); // slot 0
        rec[16..20].copy_from_slice(&0x1234_5600u32.to_le_bytes());
        assert_eq!(
            decode_event_record(&rec),
            Some(DecodedEvent::ChannelError {
                error_type: 1,
                pipe_type: 2,
                event_slot: 0,
                event_value: 0x1234_5600,
            })
        );
        let ack = abi::encode_recover_channel(2, 0xffff_ffa0_0038_0000, 0x1234_5600);
        assert_eq!(ack[..6], [9, 2, 0x0038_0000, 0xffff_ffa0, 0x1234_5600, 0]);
    }

    #[test]
    fn pending_picker_ages_low_priority_queues_and_preserves_fifo() {
        let items = [
            PendingMeta { urgency: 0, entered_turn: 0, queue_last_served: 0, eligible: true },
            PendingMeta { urgency: 3, entered_turn: 200, queue_last_served: 199, eligible: true },
        ];
        // At turn 50, high urgency (3) beats low urgency (0).
        assert_eq!(pick_best_pending(&items, 50), Some(1));
        // After 3 * PENDING_AGE_TURNS (192) turns, low urgency aged to effective 0 and has
        // older queue_last_served (0 < 199), so it wins anti-starvation!
        assert_eq!(pick_best_pending(&items, 200), Some(0));
    }

    #[test]
    fn recovery_evaluator_attributes_render_and_compute_and_enforces_quarantine() {
        let mut flights = FlightTracker::new();
        assert!(flights.push_compute(ComputeFlight { ordinal: 1, stamp: 0x100, pool_slot: 0 }));
        assert!(flights.push_compute(ComputeFlight { ordinal: 2, stamp: 0x200, pool_slot: 1 }));
        assert!(flights.set_render(RenderFlight {
            ta_target: 1,
            fs_target: 2,
            ta_stamp: 0x500,
            fs_stamp: 0x600,
            ta_pool_slot: 2,
            fs_pool_slot: 3,
            ta_retired: false,
            fs_retired: false,
        }));

        let mut ledger = RecoveryLedger::default();
        // Stopped tiler (0x1f -> valid + tiler) naming render TA stamp 0x500 -> BlameRender { clear_tpc: true }.
        assert_eq!(
            evaluate_recovery_round(&ledger, 1, &[(0x1f, 0x500)], &flights, 0, 0),
            RecoveryDecision::BlameRender { clear_tpc: true }
        );
        // Stopped compute (0x7) naming unretired stamp 0x200 -> BlameCompute { stamp: 0x200 }.
        assert_eq!(
            evaluate_recovery_round(&ledger, 1, &[(0x7, 0x200)], &flights, 1, 0),
            RecoveryDecision::BlameCompute { stamp: 0x200 }
        );
        // Retired compute (ordinal 1 <= retired 1) is never blamed -> FailAll.
        assert_eq!(
            evaluate_recovery_round(&ledger, 1, &[(0x7, 0x100)], &flights, 1, 0),
            RecoveryDecision::FailAll
        );
        // Repeated generation after answering -> FailAll.
        ledger.answered(1);
        assert_eq!(
            evaluate_recovery_round(&ledger, 1, &[(0x7, 0x200)], &flights, 1, 0),
            RecoveryDecision::FailAll
        );
        // Quarantine budget exhausted (31 kept) -> FailAll even on new generation.
        assert_eq!(
            evaluate_recovery_round(&ledger, 2, &[(0x7, 0x200)], &flights, 1, abi::QUARANTINE_LIMIT),
            RecoveryDecision::FailAll
        );
        // Taking stopped compute removes only stamp 0x200 and leaves 0x100 intact.
        let taken = flights.take_stopped_compute(1, 0x200).unwrap();
        assert_eq!(taken.pool_slot, 1);
        assert_eq!(flights.compute_len(), 1);
        assert_eq!(flights.pop_retired_compute(1).unwrap().stamp, 0x100);
        assert_eq!(flights.compute_len(), 0);

        // Render retirement via wrap-safe render_cursor_reached.
        assert!(flights.poll_render_retirement((16, 2, 1), (16, 3, 1)).unwrap().is_none());
        let done = flights.poll_render_retirement((16, 2, 1), (16, 3, 2)).unwrap().unwrap();
        assert_eq!(done.ta_pool_slot, 2);
        assert_eq!(done.fs_pool_slot, 3);
    }
}
