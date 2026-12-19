// SPDX-License-Identifier: GPL-2.0-only
// Host model of `Firmware::retire`: the body is pasted from poll.rs.
use std::cell::Cell;

type Result<T = ()> = std::result::Result<T, i32>;
const EIO: i32 = 5;

thread_local!(static SPINS: Cell<u32> = Cell::new(0));

struct Delta;
impl Delta {
    fn from_micros(us: u32) -> u32 {
        us
    }
}
mod delay {
    pub fn udelay(us: u32) {
        assert_eq!(us, 5);
        super::SPINS.with(|s| s.set(s.get() + 1));
    }
}
struct Lap;
impl Lap {
    fn start() -> Self {
        Lap
    }
    fn lap(&mut self, _: &mut u64) {}
}
#[derive(Default)]
struct Prof {
    drain_ns: u64,
}
#[derive(Default)]
struct Engine {
    /// Each flight's receipts land at this drain (1 = the first).
    flights: Vec<u32>,
    prof: Prof,
}
#[derive(Default)]
struct Recovery {
    receipt_fault: bool,
}
struct Completions;
#[derive(Default)]
struct Firmware {
    engine: Engine,
    recovery: Recovery,
    drains: u32,
    fault_at: Option<u32>,
    retired_order: Vec<u32>,
}
impl Firmware {
    fn drain_rings(&mut self) -> Result {
        self.drains += 1;
        Ok(())
    }
    fn retired(&self) -> Result<bool> {
        if self.fault_at.is_some_and(|d| self.drains >= d) {
            return Err(EIO);
        }
        Ok(self
            .engine
            .flights
            .first()
            .is_some_and(|&d| d <= self.drains))
    }
    fn retire_outcome(&self) {}
    fn retire_oldest(&mut self, _: (), _: &mut Completions) {
        let d = self.engine.flights.remove(0);
        self.retired_order.push(d);
    }
    /* retire */
}

/// Runs one pass: (drains, spins, retired flights, flights left, receipt fault).
fn pass(flights: &[u32], evented: bool, fault_at: Option<u32>) -> (u32, u32, usize, usize, bool) {
    SPINS.with(|s| s.set(0));
    let mut fw = Firmware {
        engine: Engine {
            flights: flights.to_vec(),
            ..Default::default()
        },
        fault_at,
        ..Default::default()
    };
    fw.retire(evented, &mut Completions).unwrap();
    let mut order = fw.retired_order.clone();
    order.sort();
    assert_eq!(order, fw.retired_order, "retirement is oldest first");
    let spins = SPINS.with(|s| s.get());
    (
        fw.drains,
        spins,
        fw.retired_order.len(),
        fw.engine.flights.len(),
        fw.recovery.receipt_fault,
    )
}

#[test]
fn a_retirement_ends_the_trailing_polls() {
    // Two flights, the oldest done at the event: no trailing spin, the second stays published.
    assert_eq!(pass(&[1, 99], true, None), (1, 0, 1, 1, false));
    // Everything already done in the first drain retires in that drain.
    assert_eq!(pass(&[1, 1, 1], true, None), (1, 0, 3, 0, false));
}

#[test]
fn late_receipts_still_get_the_trailing_polls() {
    // The oldest's receipts land at the third drain: two spins, then it retires and we stop.
    assert_eq!(pass(&[3, 99], true, None), (3, 2, 1, 1, false));
    // Receipts that land after all four spins wait for the re-arm, as before.
    assert_eq!(pass(&[6, 99], true, None), (5, 4, 0, 2, false));
    // The single last flight retires at the fifth drain, the last trailing poll.
    assert_eq!(pass(&[5], true, None), (5, 4, 1, 0, false));
}

#[test]
fn no_event_means_no_spin() {
    assert_eq!(pass(&[1, 99], false, None), (1, 0, 1, 1, false));
    assert_eq!(pass(&[2], false, None), (1, 0, 0, 1, false));
    assert_eq!(pass(&[], true, None), (1, 0, 0, 0, false));
}

#[test]
fn a_receipt_fault_stops_and_is_recorded() {
    assert_eq!(pass(&[99], true, Some(2)), (2, 1, 0, 1, true));
    assert_eq!(pass(&[1, 99], true, Some(1)), (1, 0, 0, 2, true));
}
