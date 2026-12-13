#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise G15 enqueue, completion, fail-stop and VM pruning with host jobs and locks.

The fixture denies growth after startup and gives the completion FIFO no
allocation API. It models fence callbacks, not kernel locking or GPU execution.
"""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
G15 = ROOT / "drivers/gpu/drm/asahi/g15"


def item(source, marker):
    start = source.index(marker)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


FIXTURE = r"""
use std::cell::{Cell, RefCell, RefMut};
use std::sync::{Arc, atomic::{AtomicBool, AtomicU32, Ordering}};

type Result = std::result::Result<(), i32>;
type Error = i32;
const EIO: Error = -5;
const ETIMEDOUT: Error = -110;
const EINVAL: Error = -22;
const ENOMEM: Error = -12;
mod sizes { pub const FLIGHTS: usize = 2; }
struct NoWait;
const GFP_NOWAIT: NoWait = NoWait;

thread_local! {
    static SIGNALLING: Cell<bool> = const { Cell::new(false) };
    static DEVICE_LOCK: Cell<bool> = const { Cell::new(false) };
    static COMPLETED: RefCell<Vec<(usize, Result)>> = const { RefCell::new(Vec::new()) };
}
mod kernel {
    pub mod dma_fence {
        pub struct SignallingGuard;
        impl SignallingGuard {
            pub fn new() -> Self {
                assert!(!crate::SIGNALLING.replace(true));
                Self
            }
        }
        impl Drop for SignallingGuard {
            fn drop(&mut self) { assert!(crate::SIGNALLING.replace(false)); }
        }
    }
}
struct Mutex<T>(RefCell<T>);
impl<T> Mutex<T> {
    fn lock(&self) -> RefMut<'_, T> { self.0.borrow_mut() }
}
struct Registry { vms: Mutex<Vec<Arc<VmState>>> }
impl Registry {
    // PRUNE
}
struct VmState { vm: Vm }
struct Vm { closed: bool, registry: std::sync::Weak<Registry> }
impl Vm { fn is_closed(&self) -> bool { self.closed } }
impl Drop for Vm {
    fn drop(&mut self) {
        if let Some(registry) = self.registry.upgrade() {
            assert!(registry.vms.0.try_borrow().is_ok(), "VM dropped under registry lock");
        }
    }
}
#[derive(Default)]
struct Progress { pending: AtomicBool }
impl Progress {
    fn count(&self) -> u32 { 1 }
    fn set_pending(&self, value: bool) { self.pending.store(value, Ordering::Relaxed); }
}
#[derive(Default)]
struct Queue { owned: [AtomicU32; 32], owned_index: AtomicU32 }
struct Job {
    id: usize,
    commands: [(); 1],
    queue: Arc<Queue>,
    progress: Progress,
    completion: Mutex<CompletionLink>,
}
impl Job {
    fn new(id: usize) -> Arc<Job> {
        Arc::new(Job {
            id, commands: [()], queue: Arc::default(), progress: Progress::default(),
            completion: Mutex(RefCell::new(CompletionLink::default())),
        })
    }
    fn complete(&self, result: Result) {
        assert!(SIGNALLING.get());
        assert!(!DEVICE_LOCK.get(), "callback under the device lock");
        assert!(self.completion.lock().next.is_none(), "completion retained its successor");
        COMPLETED.with(|log| log.borrow_mut().push((self.id, result)));
    }
}

// LINK
// FIFO
// FIFO_IMPL
// DRAIN
// COMPLETE

macro_rules! dev_err { ($($args:tt)*) => {{}}; }
struct Flight {
    job: Arc<Job>,
    group: Vec<Arc<Job>>,
}
struct Floor;
impl Floor { fn report(&self, busy: bool) { assert!(!busy); } }
#[derive(Default)]
struct Fixed(Vec<Arc<Job>>);
impl Fixed {
    fn push(&mut self, value: Arc<Job>, _: NoWait) -> Result {
        if self.0.len() == self.0.capacity() { return Err(ENOMEM); }
        self.0.push(value);
        Ok(())
    }
}
impl std::ops::Deref for Fixed {
    type Target = [Arc<Job>];
    fn deref(&self) -> &Self::Target { &self.0 }
}
struct Engine {
    pmp_floor: Floor,
    flights: Vec<Flight>,
    pending: Fixed,
    retained: Fixed,
}
impl Engine { fn queue_published(&self, _: &Arc<Job>) -> u32 { 0 } }
#[derive(Default)]
struct Recovery { failed: Option<Error>, failstops: u32 }
impl Recovery { fn failed(&self) -> Option<Error> { self.failed } }
struct Firmware { engine: Engine, recovery: Recovery }
impl Firmware {
    fn preempt_disarm(&self) {}
    fn fail_all_vms(&self, error: Error) { assert_eq!(error, EIO); }
    fn job_partly_published(&self, job: &Job) -> bool { matches!(job.id, 0 | 4) }
    fn reclaim_check(&mut self) {}
    fn note_idle(&mut self) {}
    // ENQUEUE
    // RETAIN
    // FAIL_FLIGHTS
    // FAIL_STOP
}

fn main() {
    // A closed last entry replaces another closed entry. Recheck its slot,
    // release the final reference off-lock and leave live VMs registered.
    let registry = Arc::new(Registry { vms: Mutex(RefCell::new(Vec::new())) });
    for closed in [true, false, true, false, true] {
        let vm = Vm { closed, registry: Arc::downgrade(&registry) };
        registry.vms.lock().push(Arc::new(VmState { vm }));
    }
    registry.prune();
    assert_eq!(registry.vms.lock().len(), 2);
    assert!(registry.vms.lock().iter().all(|state| !state.vm.is_closed()));

    let mut done = Completions::new();
    complete_all(Completions::new());
    let jobs: Vec<_> = (0..6).map(Job::new).collect();
    let mut firmware = Firmware {
        engine: Engine {
            pmp_floor: Floor,
            flights: vec![
                Flight { job: jobs[0].clone(), group: vec![] },
                Flight { job: jobs[0].clone(), group: vec![jobs[1].clone(), jobs[2].clone()] },
            ],
            pending: Fixed(Vec::with_capacity(3)),
            retained: Fixed::default(),
        },
        recovery: Recovery::default(),
    };
    DEVICE_LOCK.set(true);
    for index in [0, 3, 4] {
        firmware.enqueue(jobs[index].clone()).unwrap();
        assert!(jobs[index].progress.pending.load(Ordering::Relaxed));
    }
    // No scheduler credit left in the model. Refusing one job must leave
    // earlier jobs and the refused job's bookkeeping alone.
    let refused = Job::new(8);
    assert_eq!(firmware.enqueue(refused.clone()), Err(ENOMEM));
    assert!(!refused.progress.pending.load(Ordering::Relaxed));
    assert_eq!(refused.queue.owned_index.load(Ordering::Relaxed), 0);
    assert_eq!(firmware.engine.pending.len(), 3);
    // One poll retires a previous job, then fails two prefixes of the
    // same job, the second prefix's group, and all pending work.
    complete(&mut done, &jobs[5], Ok(()));
    firmware.fail_stop(ETIMEDOUT, &mut done);
    assert!(firmware.engine.flights.is_empty() && firmware.engine.pending.is_empty());
    assert_eq!(firmware.enqueue(refused), Err(EIO));
    assert!(firmware.engine.retained.is_empty(), "fixture must fail retention allocation");
    assert!(COMPLETED.with(|log| log.borrow().is_empty()));
    DEVICE_LOCK.set(false);

    // Another poll must not steal or relink a job before the first drain.
    let mut second = Completions::new();
    complete(&mut second, &jobs[0], Err(EIO));
    complete_all(second);
    assert!(COMPLETED.with(|log| log.borrow().is_empty()), "duplicate stole a completion");
    complete_all(done);
    COMPLETED.with(|log| assert_eq!(*log.borrow(), [
        (5, Ok(())), (0, Err(ETIMEDOUT)), (1, Err(ETIMEDOUT)),
        (2, Err(ETIMEDOUT)), (3, Err(EIO)), (4, Err(EIO)),
    ], "first result, exactly once, in FIFO order"));

    // Job 4 has sent an earlier prefix, but no flight still references it.
    // A failed retention allocation must still preserve this owner.
    assert!(Arc::strong_count(&jobs[4]) > 1, "published owner lost on retention failure");
    let mut third = Completions::new();
    for job in &jobs {
        complete(&mut third, job, Err(EIO));
    }
    complete_all(third);
    COMPLETED.with(|log| assert_eq!(log.borrow().len(), jobs.len(), "duplicate completion"));

    // Dropping every other job reference before completion must neither
    // lose the job nor leave the chain behind after the callback.
    let mut done = Completions::new();
    let first = Job::new(6);
    let last = Job::new(7);
    let weak = Arc::downgrade(&last);
    complete(&mut done, &first, Ok(()));
    complete(&mut done, &last, Ok(()));
    drop(last);
    assert!(weak.upgrade().is_some());
    complete_all(done);
    assert!(weak.upgrade().is_none());
    COMPLETED.with(|log| assert_eq!(log.borrow()[6..], [(6, Ok(())), (7, Ok(()))]));
    assert!(!SIGNALLING.get());
}
"""


MUTATIONS = (
    ("locked-prune", "drop(vms);", "", "VM dropped under registry lock"),
    ("lost-error", "link.result = Some(result);", "link.result = Some(result.or(Ok(())));",
     "first result, exactly once, in FIFO order"),
    ("duplicate", "if link.result.is_some() {", "if false {", "duplicate stole a completion"),
    ("stale-link", "done.head = link.next.take();", "done.head = link.next.as_mut().map(|next| next.clone());",
     "completion retained its successor"),
    ("lost-owner", "core::mem::forget(job.clone());", "drop(job.clone());",
     "published owner lost on retention failure"),
    ("lost-pending", "done.push(job, Err(EIO));", "let _ = job;",
     "first result, exactly once, in FIFO order"),
)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutations", action="store_true")
    args = parser.parse_args()
    job = (G15 / "job.rs").read_text()
    engine = (G15 / "engine.rs").read_text()
    recovery = (G15 / "recovery.rs").read_text()
    vm = (G15 / "vm.rs").read_text()
    source = FIXTURE
    for label, body in (
        ("PRUNE", item(vm, "fn prune(&self)")),
        ("LINK", item(job, "#[derive(Default)]\nstruct CompletionLink")),
        ("FIFO_IMPL", item(job, "impl Completions {")),
        ("FIFO", item(job, "pub(crate) struct Completions {")),
        ("DRAIN", item(job, "pub(crate) fn complete_all(")),
        ("COMPLETE", item(engine, "pub(crate) fn complete(")),
        ("ENQUEUE", item(engine, "pub(crate) fn enqueue(")),
        ("RETAIN", item(recovery, "pub(crate) fn retain(")),
        ("FAIL_FLIGHTS", item(recovery, "pub(crate) fn fail_flights(")),
        ("FAIL_STOP", item(recovery, "pub(crate) fn fail_stop(")),
    ):
        source = source.replace("// " + label, body)
    with tempfile.TemporaryDirectory(prefix="g15-fence-progress-") as tmp:
        def build(name, body):
            path = Path(tmp) / (name + ".rs")
            binary = path.with_suffix("")
            path.write_text(body)
            subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021",
                            str(path), "-o", str(binary)], check=True)
            return str(binary)

        control = build("completion", source)
        subprocess.run([control], check=True, timeout=10)
        if args.mutations:
            for name, old, new, expected in MUTATIONS:
                if source.count(old) != 1:
                    raise RuntimeError(f"{name} needs exactly one mutation site")
                binary = build(name, source.replace(old, new))
                ran = subprocess.run([binary], timeout=10, capture_output=True, text=True)
                if ran.returncode != 101 or expected not in ran.stderr:
                    raise RuntimeError(f"{name} missed the intended assertion: {ran.stderr}")
                print(f"{name} rejected at runtime")
            subprocess.run([control], check=True, timeout=10)
    print("PASS G15 enqueue pressure, completion FIFO, fail-stop and reference release")


if __name__ == "__main__":
    main()
