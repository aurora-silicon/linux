// SPDX-License-Identifier: GPL-2.0-only
// Host model of when the G15 poll looks again: `Check`, `run_poll()`, `submit()`, `rearm()`,
// `stage_stamps()`, `executing()`, `next_check()` and `retire()` are pasted from poll.rs,
// `stamp_reached()` from recovery/logic.rs.
use std::cell::{Cell, RefCell, RefMut};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

type Result<T = ()> = std::result::Result<T, i32>;
const EIO: i32 = 5;
const ENODEV: i32 = 19;
const POLL_WORK: u64 = 0;
/// One jiffy at HZ=1000, us.
const JIFFY: u64 = 1000;

thread_local! {
    static SPINS: Cell<u32> = const { Cell::new(0) };
    static REPOLL_US: Cell<u32> = const { Cell::new(15) };
    /// The time, us, and when the re-poll timer and the poll work are due.
    static NOW: Cell<u64> = const { Cell::new(0) };
    static TIMER: Cell<Option<u64>> = const { Cell::new(None) };
    static WORK: Cell<Option<u64>> = const { Cell::new(None) };
}

fn msecs_to_jiffies(ms: u32) -> u64 {
    ms as u64
}

struct Delta;
impl Delta {
    fn from_micros(us: i64) -> i64 {
        us
    }
}
mod delay {
    pub fn udelay(us: i64) {
        assert_eq!(us, 5);
        super::SPINS.with(|s| s.set(s.get() + 1));
    }
}
#[allow(non_upper_case_globals)]
mod module_parameters {
    pub struct Repoll;
    impl Repoll {
        pub fn value(&self) -> u32 {
            super::REPOLL_US.with(|r| r.get())
        }
    }
    pub static g15_repoll_us: Repoll = Repoll;
}
mod params {
    pub fn repoll_us() -> u32 {
        super::REPOLL_US.with(|r| r.get())
    }
    pub fn resnap_us() -> u32 {
        100
    }
}
mod workqueue {
    pub struct Queue;
    impl Queue {
        /// Refused while the work is pending, however late that is due.
        pub fn enqueue_delayed<W, const ID: u64>(&self, w: W, jiffies: u64) -> Result<(), W> {
            if super::WORK.get().is_some() {
                return Err(w);
            }
            super::WORK.set(Some(super::NOW.get() + jiffies * super::JIFFY));
            Ok(())
        }
    }
    pub fn system_highpri() -> Queue {
        Queue
    }
}

struct Mutex<T>(RefCell<T>);
impl<T> Mutex<T> {
    fn lock(&self) -> RefMut<'_, T> {
        self.0.borrow_mut()
    }
}
/// The re-poll timer's handle: dropping it cancels the expiry.
struct Expiry;
impl Drop for Expiry {
    fn drop(&mut self) {
        TIMER.set(None);
    }
}
struct Shared {
    resnap_handle: Mutex<Option<Expiry>>,
    state: Mutex<Option<Box<Firmware>>>,
    evented: AtomicBool,
}
impl Shared {
    fn start(self: Arc<Self>, us: i64) -> Expiry {
        TIMER.set(Some(NOW.get() + us as u64));
        Expiry
    }
    fn mod_poll(self: &Arc<Self>, jiffies: u64) {
        WORK.set(Some(NOW.get() + jiffies * JIFFY));
    }
    fn fail_stop(&self, error: i32) {
        panic!("fail-stop {error}");
    }
    /* shared */
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
/* check */

/* stamp_reached */

/// A word the firmware wrote; None cannot be read.
type Word = Option<u32>;
struct Render {
    fw_stamp: [Word; 2],
}
struct Compute {
    fw_stamp: Word,
}
struct Graph {
    render: Render,
    compute: Compute,
}
struct Job {
    renders: u32,
    computes: u32,
}
mod job {
    pub fn complete_all(_: super::Completions) {}
}
struct Flight {
    computes: u32,
    renders: u32,
    target: u32,
    ta_target: u32,
    fs_target: u32,
}
#[derive(Default)]
struct Stats {
    checks: [u64; 3],
}
#[derive(Default)]
struct Prof {
    drain_ns: u64,
}
#[derive(Default)]
struct Engine {
    shared: Option<Arc<Shared>>,
    flights: Vec<Flight>,
    frozen: bool,
    chan_wait: bool,
    slot_wait: bool,
    target: u32,
    ta_target: u32,
    fs_target: u32,
    fired_seen: [u32; 3],
    stamps_seen: [u32; 3],
    early: bool,
    waiting: bool,
    reclaim_armed: bool,
    stats: Stats,
    prof: Prof,
}
impl Engine {
    fn oldest(&self) -> Option<&Flight> {
        self.flights.first()
    }
}
#[derive(Default)]
struct Recovery {
    armed: bool,
    receipt_fault: bool,
}
impl Recovery {
    fn needs_repoll(&self) -> bool {
        self.armed
    }
}
#[derive(Default)]
struct Events {
    fired: [u32; 3],
}
struct Lap;
impl Lap {
    fn start() -> Self {
        Lap
    }
    fn lap(&mut self, _: &mut u64) {}
}
struct Completions;
impl Completions {
    fn new() -> Self {
        Completions
    }
}

const TA: usize = 0;
const FS: usize = 1;
const CT: usize = 2;

struct Firmware {
    graph: Graph,
    engine: Engine,
    recovery: Recovery,
    events: Events,
    drains: u32,
    /// The drain that finds the oldest prefix's last receipts.
    receipts_at: u32,
    /// How long the engine has to idle before its PB reclaim, if there is one.
    reclaim_ns: Option<u64>,
}
impl Firmware {
    fn r32(word: &Word, _offset: usize) -> Result<u32> {
        word.ok_or(EIO)
    }
    fn drain_rings(&mut self) -> Result {
        self.drains += 1;
        Ok(())
    }
    fn retired(&self) -> Result<bool> {
        Ok(!self.engine.flights.is_empty() && !self.executing() && self.drains >= self.receipts_at)
    }
    fn retire_outcome(&self) {}
    fn retire_oldest(&mut self, _: (), _: &mut Completions) {
        self.engine.flights.remove(0);
    }
    fn reclaim_delay_ns(&self) -> Option<u64> {
        self.reclaim_ns
    }
    fn poll(&mut self, evented: bool, done: &mut Completions) -> Result<bool> {
        self.drains = 0;
        self.retire(evented, done)?;
        Ok(!self.engine.flights.is_empty())
    }
    fn enqueue(&mut self, job: Arc<Job>) -> Result {
        let e = &mut self.engine;
        e.ta_target += stamp(job.renders);
        e.fs_target += stamp(job.renders);
        e.target += stamp(job.computes);
        e.flights.push(Flight {
            renders: job.renders,
            computes: job.computes,
            ta_target: e.ta_target,
            fs_target: e.fs_target,
            target: e.target,
        });
        Ok(())
    }
    fn publish(&mut self, _: &mut Completions) -> Result {
        Ok(())
    }
    /* firmware */

    /// The firmware ends a stage: `fired` counts its events so far, and `stamp` is its new stamp
    /// unless that is still under way.
    fn end(&mut self, stage: usize, fired: u32, stamp: Option<u32>) {
        self.events.fired[stage] = fired;
        if stamp.is_some() {
            match stage {
                CT => self.graph.compute.fw_stamp = stamp,
                _ => self.graph.render.fw_stamp[stage] = stamp,
            }
        }
    }
}

/// Stamps advance by 0x100 per command.
fn stamp(n: u32) -> u32 {
    n << 8
}

/// Prefixes of (renders, computes) published one after the other, nothing ended yet.
fn published(prefixes: &[(u32, u32)]) -> Firmware {
    let (mut r, mut c) = (0, 0);
    let mut flights = Vec::new();
    for &(renders, computes) in prefixes {
        r += renders;
        c += computes;
        flights.push(Flight {
            renders,
            computes,
            ta_target: stamp(r),
            fs_target: stamp(r),
            target: stamp(c),
        });
    }
    Firmware {
        graph: Graph {
            render: Render {
                fw_stamp: [Some(0), Some(0)],
            },
            compute: Compute { fw_stamp: Some(0) },
        },
        engine: Engine {
            flights,
            ta_target: stamp(r),
            fs_target: stamp(r),
            target: stamp(c),
            ..Default::default()
        },
        recovery: Recovery::default(),
        events: Events::default(),
        drains: 0,
        receipts_at: 0,
        reclaim_ns: None,
    }
}

/// One poll pass's retirement: (5 us polls, prefixes left).
fn pass(fw: &mut Firmware, evented: bool) -> (u32, usize) {
    SPINS.with(|s| s.set(0));
    fw.drains = 0;
    fw.retire(evented, &mut Completions).unwrap();
    assert!(!fw.recovery.receipt_fault);
    (SPINS.with(|s| s.get()), fw.engine.flights.len())
}

#[test]
fn a_running_prefix_waits_for_its_event() {
    for (renders, computes) in [(1, 0), (0, 1), (1, 1), (3, 5)] {
        let mut fw = published(&[(renders, computes), (1, 1)]);
        assert_eq!(fw.next_check(true), Check::Event);
        assert!(fw.engine.waiting);
        // Nothing new: still waiting.
        assert_eq!(fw.next_check(true), Check::Event);
        assert_eq!(fw.engine.stats.checks, [0, 0, 2]);
    }
}

#[test]
fn every_stage_of_the_oldest_prefix_counts() {
    for last in [TA, FS, CT] {
        let mut fw = published(&[(1, 1)]);
        for stage in [TA, FS, CT] {
            if stage != last {
                fw.end(stage, 1, Some(stamp(1)));
                assert_eq!(fw.next_check(true), Check::Event);
            }
        }
        fw.end(last, 1, Some(stamp(1)));
        assert_eq!(fw.next_check(true), Check::Interval);
        assert!(!fw.engine.waiting);
    }
}

#[test]
fn an_ended_prefix_is_not_left_to_an_event() {
    // Every stage of the oldest prefix ended, its receipts are missing: no event announces them.
    let mut fw = published(&[(0, 1), (0, 1)]);
    fw.end(CT, 1, Some(stamp(1)));
    assert_eq!(fw.next_check(true), Check::Interval);
    // Once it retired, the next one is waited for.
    assert_eq!(pass(&mut fw, false), (0, 1));
    assert_eq!(fw.next_check(true), Check::Event);
}

#[test]
fn an_event_ahead_of_its_stamp_is_looked_at_again_soon() {
    for stage in [TA, FS, CT] {
        let mut fw = published(&[(1, 1)]);
        assert_eq!(fw.next_check(true), Check::Event);
        fw.end(stage, 1, None);
        assert_eq!(fw.next_check(true), Check::Soon);
        assert!(!fw.engine.waiting);
        // A submit or the pass of another event does not replace that look.
        assert_eq!(fw.next_check(false), Check::Soon);
        assert_eq!(fw.next_check(false), Check::Soon);
        // The same event does not count twice, whether its stamp has landed or not.
        assert_eq!(fw.next_check(true), Check::Event);
        fw.end(stage, 1, Some(stamp(1)));
        assert_eq!(fw.next_check(true), Check::Event);
    }
}

#[test]
fn each_event_is_compared_with_the_last_decision() {
    let mut fw = published(&[(0, 2)]);
    assert_eq!(fw.next_check(true), Check::Event);
    fw.end(CT, 1, Some(stamp(1)));
    assert_eq!(fw.next_check(true), Check::Event);
    // The next one is ahead of its stamp.
    fw.end(CT, 2, None);
    assert_eq!(fw.next_check(true), Check::Soon);
    fw.end(CT, 2, Some(stamp(2)));
    assert_eq!(fw.next_check(true), Check::Interval);
    // Two at once, the second one ahead of its stamp.
    let mut fw = published(&[(0, 2)]);
    fw.end(CT, 2, Some(stamp(1)));
    assert_eq!(fw.next_check(true), Check::Soon);
    // Two at once with their stamps.
    let mut fw = published(&[(0, 3)]);
    fw.end(CT, 2, Some(stamp(2)));
    assert_eq!(fw.next_check(true), Check::Event);
}

#[test]
fn what_changes_without_an_event_keeps_the_timer() {
    let set: [fn(&mut Firmware); 5] = [
        |fw| fw.engine.slot_wait = true,
        |fw| fw.engine.frozen = true,
        |fw| fw.engine.reclaim_armed = true,
        |fw| fw.recovery.armed = true,
        |fw| fw.engine.flights.clear(),
    ];
    for set in set {
        let mut fw = published(&[(1, 1)]);
        set(&mut fw);
        assert_eq!(fw.next_check(true), Check::Interval);
        assert!(!fw.engine.waiting);
    }
    // A record the firmware has yet to consume: before anything else.
    let mut fw = published(&[(1, 1)]);
    fw.engine.chan_wait = true;
    assert_eq!(fw.next_check(true), Check::Soon);
}

#[test]
fn unreadable_stamps_keep_the_timer() {
    let mut fw = published(&[(1, 0)]);
    fw.graph.compute.fw_stamp = None;
    assert_eq!(fw.next_check(true), Check::Interval);
}

#[test]
fn stamps_wrap() {
    let mut fw = published(&[(0, 1)]);
    fw.graph.compute.fw_stamp = Some(0xffff_ff00);
    fw.engine.stamps_seen[CT] = 0xffff_ff00;
    fw.engine.flights[0].target = 0;
    fw.engine.target = 0;
    assert_eq!(fw.next_check(true), Check::Event);
    fw.end(CT, 1, Some(0));
    assert_eq!(fw.next_check(true), Check::Interval);
}

#[test]
fn an_event_of_a_running_prefix_ends_the_pass() {
    // The vertex stage ended, the fragment stage runs: nothing to spin for.
    let mut fw = published(&[(1, 0)]);
    fw.end(TA, 1, Some(stamp(1)));
    assert_eq!(pass(&mut fw, true), (0, 1));
}

#[test]
fn late_receipts_keep_the_trailing_polls() {
    for (receipts_at, expect) in [(1, (0, 0)), (3, (2, 0)), (5, (4, 0)), (6, (4, 1))] {
        let mut fw = published(&[(0, 1)]);
        fw.end(CT, 1, Some(stamp(1)));
        fw.receipts_at = receipts_at;
        assert_eq!(pass(&mut fw, true), expect);
    }
    // No event: one look.
    let mut fw = published(&[(0, 1)]);
    fw.end(CT, 1, Some(stamp(1)));
    fw.receipts_at = 2;
    assert_eq!(pass(&mut fw, false), (0, 1));
}

#[test]
fn only_an_event_check_stops_the_timer() {
    let gpu = Gpu::new(None);
    for (repoll_us, check, expect) in [
        (15, Check::Interval, Some(100)),
        (15, Check::Event, None),
        (15, Check::Soon, Some(15)),
        (0, Check::Soon, Some(100)),
        (0, Check::Event, None),
    ] {
        REPOLL_US.set(repoll_us);
        WORK.set(None);
        gpu.shared.rearm(check);
        assert_eq!(TIMER.get(), expect);
        // The one-jiffy backup is always there, and leaves a poll queued to run now alone.
        assert_eq!(WORK.get(), Some(JIFFY));
        WORK.set(Some(0));
        gpu.shared.rearm(check);
        assert_eq!(WORK.get(), Some(0));
    }
}

/// The engine, its poll work and its timer, from idle, with prefixes of one command each.
struct Gpu {
    shared: Arc<Shared>,
    /// Commands submitted, ended by their stamps and announced by an event, per stage.
    submitted: [u32; 3],
    ended: [u32; 3],
    announced: [u32; 3],
    /// An event came ahead of its stamp, and only passes that events started have looked since.
    early: [bool; 3],
    /// An event got lost since the last pass. The next one passes for it: if that one is early,
    /// only the backup is left.
    lost: [bool; 3],
}
impl Gpu {
    fn new(reclaim_ns: Option<u64>) -> Self {
        NOW.set(0);
        TIMER.set(None);
        WORK.set(None);
        REPOLL_US.set(15);
        let mut fw = published(&[]);
        fw.reclaim_ns = reclaim_ns;
        let shared = Arc::new(Shared {
            resnap_handle: Mutex(RefCell::new(None)),
            state: Mutex(RefCell::new(Some(Box::new(fw)))),
            evented: AtomicBool::new(false),
        });
        shared.clone().run_poll();
        Self {
            shared,
            submitted: [0; 3],
            ended: [0; 3],
            announced: [0; 3],
            early: [false; 3],
            lost: [false; 3],
        }
    }
    fn firmware<T>(&self, f: impl FnOnce(&mut Firmware) -> T) -> T {
        f(self.shared.state.lock().as_deref_mut().unwrap())
    }
    fn submit(&mut self, renders: u32, computes: u32) {
        self.shared
            .submit(Arc::new(Job { renders, computes }))
            .unwrap();
        for (stage, commands) in [renders, renders, computes].into_iter().enumerate() {
            self.submitted[stage] += commands;
        }
    }
    /// Whether a stage has a command to end; a render's fragment stage follows its vertex stage.
    fn runs(&self, stage: usize) -> bool {
        let n = self.announced[stage];
        n == self.ended[stage]
            && n < self.submitted[stage]
            && (stage != FS || n < self.announced[TA])
    }
    /// The stamp of a stage's next command lands, its event comes, or both.
    fn end(&mut self, stage: usize, stamped: bool, evented: bool) {
        self.ended[stage] += stamped as u32;
        self.announced[stage] += evented as u32;
        let ended = stamp(self.ended[stage]);
        self.firmware(|fw| fw.end(stage, fw.events.fired[stage] + evented as u32, Some(ended)));
        if evented {
            self.early[stage] |= !stamped && !self.lost[stage];
            self.shared.evented.store(true, Ordering::Release);
            self.shared.mod_poll(0);
        }
    }
    /// The stamp lands, but the event never comes.
    fn lose_event(&mut self, stage: usize) {
        self.end(stage, true, false);
        self.announced[stage] += 1;
        self.lost[stage] = true;
    }
    /// How long until something looks at the prefixes.
    fn due(&self) -> Option<u64> {
        let at = [TIMER.get(), WORK.get()].into_iter().flatten().min()?;
        Some(at.saturating_sub(NOW.get()))
    }
    /// Waits for the next pass and runs it.
    fn pass(&mut self) {
        NOW.set(NOW.get() + self.due().unwrap());
        TIMER.set(TIMER.get().filter(|&at| at > NOW.get()));
        WORK.set(None);
        let evented = self.shared.evented.load(Ordering::Acquire);
        for stage in 0..3 {
            self.early[stage] &= evented && self.ended[stage] < self.announced[stage];
        }
        self.lost = [false; 3];
        self.shared.clone().run_poll();
        // The point of it all: a prefix that runs is left alone.
        if !evented && self.firmware(|fw| fw.executing()) {
            assert_eq!((TIMER.get(), self.due()), (None, Some(JIFFY)));
        }
    }
    /// Something looks in time, whatever happened.
    fn check(&self, steps: &[usize]) {
        if self.firmware(|fw| !fw.engine.flights.is_empty()) {
            let limit = if self.early.contains(&true) {
                15
            } else {
                JIFFY
            };
            assert!(
                self.due().is_some_and(|us| us <= limit),
                "{:?} after {steps:?}",
                self.due()
            );
        }
    }
}

#[test]
fn a_prefix_after_an_idle_time_has_its_backup() {
    // The poll work is queued for the PB reclaim, a second away.
    let mut gpu = Gpu::new(Some(1_000_000_000));
    assert_eq!(gpu.due(), Some(1001 * JIFFY));
    // The first prefix already runs: its end is not left to the event alone.
    gpu.submit(0, 1);
    gpu.submit(0, 1);
    assert_eq!(gpu.due(), Some(100));
    // The pass that the timer brings forward has the backup, and needs no timer any more.
    gpu.pass();
    assert_eq!((TIMER.get(), gpu.due()), (None, Some(JIFFY)));
}

#[test]
fn a_submit_leaves_an_early_repoll() {
    let mut gpu = Gpu::new(None);
    gpu.submit(1, 0);
    gpu.end(TA, false, true);
    gpu.pass();
    assert_eq!(gpu.due(), Some(15));
    gpu.submit(1, 0);
    assert_eq!(gpu.due(), Some(15));
    gpu.pass();
    assert_eq!(gpu.due(), Some(JIFFY));
}

#[test]
fn something_looks_in_time_whatever_the_order() {
    // Every order of five steps out of 15, with and without a PB reclaim that is due later.
    for (reclaim_ns, order) in [None, Some(1_000_000_000)]
        .into_iter()
        .flat_map(|ns| (0..15usize.pow(5)).map(move |order| (ns, order)))
    {
        let mut gpu = Gpu::new(reclaim_ns);
        let steps: [usize; 5] = std::array::from_fn(|i| order / 15usize.pow(i as u32) % 15);
        for (i, step) in steps.into_iter().enumerate() {
            NOW.set(NOW.get() + 1);
            let stage = step % 3;
            match step {
                0 => gpu.submit(1, 0),
                1 => gpu.submit(0, 1),
                2 if gpu.due().is_some() => gpu.pass(),
                3..=5 if gpu.runs(stage) => gpu.end(stage, true, true),
                // The event comes first, its stamp later.
                6..=8 if gpu.runs(stage) => gpu.end(stage, false, true),
                9..=11 if gpu.ended[stage] < gpu.announced[stage] => gpu.end(stage, true, false),
                12..=14 if gpu.runs(stage) => gpu.lose_event(stage),
                _ => continue,
            }
            gpu.check(&steps[..=i]);
        }
    }
}
