#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for the Tier 3 GPU busy edges reported to the PMP memory floor.

Extracts the submit, retire and busy-edge functions of drivers/gpu/drm/aurora/fw.rs
and runs them against a host model of the Tier 3 runtime. The model calls a hook
right before and right after it publishes a command, so each case places one
completion interrupt at a fixed point of a submission. A lock taken twice panics,
as the hook runs where the interrupt could.

Every case and every mutation is deterministic; no GPU or kernel is involved.
"""
import argparse
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FW = ROOT / 'drivers/gpu/drm/aurora/fw.rs'

ITEMS = (
    'pub(crate) struct ActiveSlotMask {',
    'impl ActiveSlotMask {',
    'pub(crate) struct ActiveSlotSnap {',
    'pub(crate) struct ActiveSlotIter {',
    'impl ActiveSlotSnap {',
    'impl Iterator for ActiveSlotIter {',
)
METHODS = (
    'pub(crate) fn submit_tier3_compute(',
    'pub(crate) fn submit_tier3_render(',
    'pub(crate) fn note_slot_active(',
    'pub(crate) fn clear_slot_if_idle(',
    'fn any_active_in_flight_locked(',
    'fn retire_tier3_slots_values(',
    'fn retire_tier3_slots_hardirq(',
    'fn any_work_in_flight(',
    'pub(crate) fn note_pmp_gpu_busy(',
    'pub(crate) fn maybe_clear_pmp_gpu_busy(',
)
NOTE = METHODS[-2]
REPORT = 'self.note_pmp_gpu_busy();'
CLEAR = 'self.maybe_clear_pmp_gpu_busy();'

MODEL = r'''
#![allow(dead_code)]
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;

type KBox<T> = Box<T>;
type Result<T = ()> = std::result::Result<T, i32>;
const ENODEV: i32 = -19;
const EBUSY: i32 = -16;
const MAX_QIDS: u32 = 128;
const ACTIVE_SLOT_WORDS: usize = (MAX_QIDS as usize).div_ceil(64);

mod shim { pub fn timer_counter() -> u64 { 1 } }
mod fence {
    pub struct TsDropNode;
    pub fn now_ns() -> u64 { 1 }
}
mod vm { pub struct Vm; }
mod ring { pub struct DecodedCmd; }

/// What the PMP memory floor last heard, and how many edges it saw.
mod bindings {
    use std::cell::Cell;
    thread_local! {
        pub static PMP: Cell<(bool, u32)> = const { Cell::new((false, 0)) };
    }
    pub unsafe fn apple_pmp_floor_gpu_activity(busy: bool) {
        PMP.with(|p| {
            assert_ne!(p.get().0, busy, "repeated edge");
            p.set((busy, p.get().1 + 1));
        });
    }
}
fn pmp_busy() -> bool { bindings::PMP.with(|p| p.get().0) }

/// An interrupt-safe lock on one CPU: taking it twice is a deadlock, so it panics.
struct Lock<T>(std::cell::RefCell<T>);
impl<T> Lock<T> {
    fn new(v: T) -> Self { Self(std::cell::RefCell::new(v)) }
    fn lock(&self) -> std::cell::RefMut<'_, T> { self.0.borrow_mut() }
}

#[derive(Default)]
pub struct StampSlot { issued: AtomicU64, retired: AtomicU64 }
impl StampSlot {
    fn in_flight(&self) -> usize {
        (self.issued.load(Ordering::SeqCst) - self.retired.load(Ordering::SeqCst)) as usize
    }
    fn push(&self) { self.issued.fetch_add(1, Ordering::SeqCst); }
    fn rollback(&self) { self.issued.fetch_sub(1, Ordering::SeqCst); }
    fn retire_hardirq_with_feed(&self, stamp: u64, _ts: u64, mut feed: impl FnMut(u64, u64)) -> u32 {
        let old = self.retired.swap(stamp, Ordering::SeqCst);
        for _ in old..stamp { feed(0, 1); }
        (stamp - old) as u32
    }
}

mod v27_2_rt {
    use super::*;
    pub const COMP_QUEUES: usize = 4;
    pub const COMP_EVENT_SLOTS: [u32; COMP_QUEUES] = [0, 3, 4, 5];
    pub const FS_EVENT_SLOT: u32 = 2;
    pub struct Tier3HwWaits;
    pub enum Tier3Submit { Submitted(()), Retry }

    type Hook = Lock<Option<Box<dyn FnOnce()>>>;
    pub struct Tier3Runtime {
        pub comp: [Arc<StampSlot>; COMP_QUEUES],
        pub render: Arc<StampSlot>,
        /// Completion stamps the firmware has written: four compute queues, then render.
        pub done: [AtomicU64; COMP_QUEUES + 1],
        pub before_publish: Hook,
        pub after_publish: Hook,
        /// Refuse the next command before its stamp is in flight.
        pub refuse: AtomicBool,
        /// Fail the next command after that, and roll its stamp back.
        pub fail: AtomicBool,
    }
    impl Tier3Runtime {
        pub fn pick_comp_queue(&self, id: u32, sticky: Option<usize>) -> usize {
            sticky.unwrap_or(id as usize % COMP_QUEUES)
        }
        pub fn comp_slot(&self, qi: usize) -> Arc<StampSlot> { self.comp[qi].clone() }
        pub fn render_slot(&self) -> Arc<StampSlot> { self.render.clone() }
        pub fn completed_compute_stamps(&self) -> ([u64; COMP_QUEUES], bool) {
            (std::array::from_fn(|i| self.done[i].load(Ordering::SeqCst)), false)
        }
        pub fn completed_render_stamp(&self) -> (u64, bool) {
            (self.done[COMP_QUEUES].load(Ordering::SeqCst), false)
        }
        fn publish(&self, slot: &StampSlot) -> Result<Tier3Submit> {
            let refuse = self.refuse.swap(false, Ordering::SeqCst);
            let hook = self.before_publish.lock().take();
            if let Some(irq) = hook { irq(); }
            if refuse { return Ok(Tier3Submit::Retry); }
            slot.push();
            let hook = self.after_publish.lock().take();
            if let Some(irq) = hook { irq(); }
            if self.fail.swap(false, Ordering::SeqCst) {
                slot.rollback();
                return Err(EBUSY);
            }
            Ok(Tier3Submit::Submitted(()))
        }
        pub fn submit_compute(
            &self, qi: usize, _: &Arc<crate::vm::Vm>, _: u64, _: &crate::ring::DecodedCmd,
            _: &mut Option<KBox<crate::fence::TsDropNode>>, _: &mut u8, _: &Tier3HwWaits,
        ) -> Result<Tier3Submit> { self.publish(&self.comp[qi]) }
        pub fn submit_render(
            &self, _: &Arc<crate::vm::Vm>, _: u64, _: &crate::ring::DecodedCmd,
            _: &mut Option<KBox<crate::fence::TsDropNode>>, _: &mut u8, _: bool,
            _: &Tier3HwWaits, _: &Tier3HwWaits,
        ) -> Result<Tier3Submit> { self.publish(&self.render) }
    }
}
use v27_2_rt::{Tier3HwWaits, Tier3Runtime, Tier3Submit, COMP_EVENT_SLOTS, COMP_QUEUES, FS_EVENT_SLOT};

struct SlotEntry { slot: Arc<StampSlot>, asid: u32 }
struct Feed;
impl Feed { fn note(&self, _: u32, _: u64, _: u64, _: u64) {} }
struct Progress;
impl Progress { fn notify(&self) {} }

struct Firmware {
    slots: Lock<[Option<SlotEntry>; MAX_QIDS as usize]>,
    active_slots: ActiveSlotMask,
    pmp_floor_busy: Lock<bool>,
    tier3: Lock<Option<Arc<Tier3Runtime>>>,
    healthy: AtomicBool,
    feed: Feed,
    progress: Progress,
}

/// The two kinds of Tier 3 work. Compute goes to queue 1.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Kind { Compute, Render }
use Kind::*;
const KINDS: [Kind; 2] = [Compute, Render];
impl Kind {
    fn other(self) -> Self { if self == Compute { Render } else { Compute } }
    fn lane(self) -> usize { if self == Compute { 1 } else { COMP_QUEUES } }
}

impl Firmware {
    fn new() -> Arc<Self> {
        bindings::PMP.with(|p| p.set((false, 0)));
        let rt = Arc::new(Tier3Runtime {
            comp: Default::default(), render: Default::default(), done: Default::default(),
            before_publish: Lock::new(None), after_publish: Lock::new(None),
            refuse: AtomicBool::new(false), fail: AtomicBool::new(false),
        });
        let mut slots = [const { None }; MAX_QIDS as usize];
        for qi in 0..COMP_QUEUES {
            slots[COMP_EVENT_SLOTS[qi] as usize] = Some(SlotEntry { slot: rt.comp_slot(qi), asid: 0 });
        }
        slots[FS_EVENT_SLOT as usize] = Some(SlotEntry { slot: rt.render_slot(), asid: 0 });
        Arc::new(Self {
            slots: Lock::new(slots), active_slots: ActiveSlotMask::new(),
            pmp_floor_busy: Lock::new(false), tier3: Lock::new(Some(rt)),
            healthy: AtomicBool::new(true), feed: Feed, progress: Progress,
        })
    }
    fn is_healthy(&self) -> bool { self.healthy.load(Ordering::SeqCst) }
    fn rt(&self) -> Arc<Tier3Runtime> { self.tier3.lock().clone().unwrap() }
    /// Submits one command and says whether it was published.
    fn submit(&self, kind: Kind) -> bool {
        let (vm, cmd, w) = (Arc::new(vm::Vm), ring::DecodedCmd, Tier3HwWaits);
        let r = match kind {
            Compute => self.submit_tier3_compute(1, &mut None, &vm, 0, &cmd, &mut None, &mut 0, &w),
            Render => self.submit_tier3_render(&vm, 0, &cmd, &mut None, &mut 0, true, &w, &w),
        };
        matches!(r, Ok(Tier3Submit::Submitted(_)))
    }
    /// The firmware finishes one command and its interrupt retires it.
    fn complete(&self, kind: Kind) {
        let rt = self.rt();
        rt.done[kind.lane()].fetch_add(1, Ordering::SeqCst);
        assert_eq!(self.retire_tier3_slots_hardirq(&rt), 1);
    }
}
fn before_publish(fw: &Arc<Firmware>, irq: impl FnOnce(&Firmware) + 'static) {
    let f = fw.clone();
    *fw.rt().before_publish.lock() = Some(Box::new(move || irq(&f)));
}
fn after_publish(fw: &Arc<Firmware>, irq: impl FnOnce(&Firmware) + 'static) {
    let f = fw.clone();
    *fw.rt().after_publish.lock() = Some(Box::new(move || irq(&f)));
}

/// Nothing interferes: one busy edge, one idle edge.
#[test]
fn plain_submission_reports_both_edges() {
    for kind in KINDS {
        let fw = Firmware::new();
        assert!(fw.submit(kind) && pmp_busy());
        fw.complete(kind);
        assert_eq!(bindings::PMP.with(|p| p.get()), (false, 2), "{kind:?}");
    }
}

/// The last older command retires during a submission, before the new one is in flight.
#[test]
fn older_work_retiring_before_publication_keeps_the_floor() {
    for kind in KINDS {
        for older in KINDS {
            let fw = Firmware::new();
            assert!(fw.submit(older));
            before_publish(&fw, move |fw| fw.complete(older));
            assert!(fw.submit(kind));
            assert!(pmp_busy(), "{kind:?} in flight after {older:?} retired, but the PMP was told idle");
            fw.complete(kind);
            assert!(!pmp_busy());
        }
    }
}

/// A submission on another queue is refused in the same window.
#[test]
fn refused_submission_elsewhere_keeps_the_floor() {
    for kind in KINDS {
        let fw = Firmware::new();
        before_publish(&fw, move |fw| {
            fw.rt().refuse.store(true, Ordering::SeqCst);
            assert!(!fw.submit(kind.other()));
        });
        assert!(fw.submit(kind));
        assert!(pmp_busy(), "{kind:?} in flight, but the PMP was told idle");
        fw.complete(kind);
        assert!(!pmp_busy());
    }
}

/// The older and the new command both retire before the submission returns.
/// Nothing is left to clear a busy edge reported now, so none may be reported.
#[test]
fn work_retired_before_return_does_not_stick_busy() {
    for kind in KINDS {
        let fw = Firmware::new();
        assert!(fw.submit(kind));
        before_publish(&fw, move |fw| fw.complete(kind));
        after_publish(&fw, move |fw| fw.complete(kind));
        assert!(fw.submit(kind));
        assert!(!pmp_busy(), "{kind:?} retired, but the PMP is still told busy");
    }
}

/// A refused submission puts no work on the GPU, so the PMP hears nothing.
#[test]
fn refused_submission_reports_no_edge() {
    for kind in KINDS {
        let fw = Firmware::new();
        fw.rt().refuse.store(true, Ordering::SeqCst);
        assert!(!fw.submit(kind));
        assert_eq!(bindings::PMP.with(|p| p.get()), (false, 0), "{kind:?}");
    }
}

/// The last older command retires while the new stamp is in flight, so its interrupt leaves the
/// edge up. The submission then fails and rolls the stamp back: only it can drop the edge.
#[test]
fn failed_submission_does_not_stick_busy() {
    for kind in KINDS {
        for older in KINDS {
            let fw = Firmware::new();
            assert!(fw.submit(older));
            fw.rt().fail.store(true, Ordering::SeqCst);
            after_publish(&fw, move |fw| fw.complete(older));
            assert!(!fw.submit(kind));
            assert!(!pmp_busy(), "{kind:?} failed after {older:?} retired, but the PMP is still told busy");
        }
    }
}

/// The GPU stopped during the submission: fail-stop dropped the edge for good.
#[test]
fn stopped_gpu_reports_no_new_edge() {
    for kind in KINDS {
        let fw = Firmware::new();
        assert!(fw.submit(kind));
        before_publish(&fw, move |fw| {
            fw.complete(kind);
            fw.healthy.store(false, Ordering::SeqCst);
        });
        assert!(fw.submit(kind));
        assert!(!pmp_busy(), "{kind:?}: busy edge after the GPU stopped");
    }
}
'''


def item(source, signature):
    assert source.count(signature) == 1, f'{source.count(signature)} matches for {signature!r}'
    start = source.index(signature)
    at = source.index('{', start)
    depth, end = 1, at + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def replace(source, old, new):
    assert source.count(old) == 1, f'{source.count(old)} matches for {old!r}'
    return source.replace(old, new)


def mutate(methods, name):
    compute, render = METHODS[0], METHODS[1]
    if name == 'drop-compute-report':
        methods[compute] = replace(methods[compute], REPORT, '')
    elif name == 'drop-render-report':
        methods[render] = replace(methods[render], REPORT, '')
    elif name == 'drop-compute-clear':
        methods[compute] = replace(methods[compute], CLEAR, '')
    elif name == 'drop-render-clear':
        methods[render] = replace(methods[render], CLEAR, '')
    elif name == 'report-without-work':
        methods[NOTE] = replace(methods[NOTE], ' && self.any_work_in_flight()', '')
    elif name == 'report-when-stopped':
        methods[NOTE] = replace(methods[NOTE], ' && self.is_healthy()', '')


MUTATIONS = ('drop-compute-report', 'drop-render-report', 'drop-compute-clear', 'drop-render-clear',
             'report-without-work', 'report-when-stopped')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--out', type=Path)
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    source = FW.read_text()
    methods = {m: item(source, m) for m in METHODS}
    if args.mutation:
        mutate(methods, args.mutation)
    code = '\n'.join([MODEL, '#[derive(Clone, Copy)]', item(source, ITEMS[2]),
                      *(item(source, i) for i in ITEMS if i != ITEMS[2]),
                      'impl Firmware {', *methods.values(), '}'])

    with tempfile.TemporaryDirectory() as tmp:
        out = args.out or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        src, exe = out / 'tier3_pmp_busy.rs', out / 'tier3_pmp_busy'
        src.write_text(code)
        subprocess.run(['rustc', '--edition=2021', '--test', '--cfg', 'CONFIG_APPLE_PMP_REPORT',
                        '-Dwarnings', '-o', str(exe), str(src)], check=True, timeout=120)
        return subprocess.run([str(exe)], timeout=60).returncode


if __name__ == '__main__':
    sys.exit(main())
