#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise the G17P placement loop with a virtual clock and busy pool owners."""
import os
from pathlib import Path
import subprocess
import tempfile

QUEUE = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/aurora/queue.rs'


def fixture(queue):
    start = queue.index('fn prepare_sksm_pool_unlocked(')
    start = queue.index('let obj = match GrownObj::new_g17p_pool(', start)
    end = queue.index('let pool = SksmPoolLayout::g17p_with_blocks(', start)
    wait = next(line for line in queue.splitlines() if 'const G17P_PRESSURE_WAIT_NS:' in line)
    return wait + '\n' + HARNESS.replace('/* placement */', queue[start:end])


HARNESS = r"""
use std::cell::Cell;
const ENOSPC: i32 = 28;
const ENOMEM: i32 = 12;

thread_local! {
    static NS: Cell<u64> = const { Cell::new(0) };
    static HELD: Cell<bool> = const { Cell::new(false) };
    static FATAL: Cell<bool> = const { Cell::new(false) };
}
mod fence { pub fn now_ns() -> u64 { super::NS.get() } }
mod shim { pub fn cond_resched_or_fatal() -> bool { super::FATAL.get() } }
struct Delta;
impl Delta { fn from_micros(us: u64) -> u64 { us * 1000 } }
fn fsleep(ns: u64) {
    assert!(!HELD.get());
    NS.set(NS.get() + ns);
}

struct Turn;
impl Drop for Turn { fn drop(&mut self) { assert!(HELD.replace(false)); } }
struct Firmware {
    // An owner can close by itself, or become idle and need an explicit release.
    close_at: u64, idle_at: u64, busy_until: u64, error: i32,
    released: Cell<bool>, attempts: Cell<u32>, compute: Cell<u32>, render: Cell<u32>,
    timeouts: Cell<u32>, healthy: bool, awake: bool,
}
impl Firmware {
    fn is_healthy(&self) -> bool { self.healthy }
    fn sksm_park_turn(&self) -> &Self { self }
    fn try_lock(&self) -> Option<Turn> {
        if NS.get() < self.busy_until { return None; }
        assert!(!HELD.replace(true));
        Some(Turn)
    }
    fn try_enter_kick_gate(&self) -> Option<()> { self.awake.then_some(()) }
    fn note_render_pool_pressure_timeout(&self) { self.timeouts.set(self.timeouts.get() + 1); }
    fn vacate(&self, count: &Cell<u32>) -> (usize,) {
        count.set(count.get() + 1);
        self.released.set(NS.get() >= self.idle_at);
        (usize::from(self.released.get()),)
    }
}
fn vacate_idle_open_g17p_compute_pools(f: &Firmware, me: Option<*const Queue>, _: bool)
    -> (usize,) {
    assert!(me.is_some());
    f.vacate(&f.compute)
}
fn vacate_open_g17p_render_pools(f: &Firmware, me: Option<*const Queue>, _: bool)
    -> (usize,) {
    assert!(HELD.get() && me.is_some());
    f.vacate(&f.render)
}
struct Vm(bool);
impl Vm { fn is_faulted(&self) -> bool { self.0 } }
struct GrownObj;
impl GrownObj {
    fn new_g17p_pool(_: (), f: &Firmware, _: &Vm, _: u64) -> Result<(), i32> {
        f.attempts.set(f.attempts.get() + 1);
        if NS.get() >= f.close_at || f.released.get() { Ok(()) } else { Err(f.error) }
    }
}
fn g17p_wide_render_pools(_: (), clusters: u32) -> bool { clusters > 2 }
struct Queue { fw: Firmware, vm: Vm, spec: (), num_clusters: u32 }
impl Queue {
    fn new(clusters: u32) -> Self {
        Self {
            spec: (), num_clusters: clusters, vm: Vm(false),
            fw: Firmware {
                close_at: u64::MAX, idle_at: u64::MAX, busy_until: 0, error: ENOSPC,
                released: Cell::new(false), attempts: Cell::new(0), compute: Cell::new(0),
                render: Cell::new(0), timeouts: Cell::new(0), healthy: true, awake: true,
            },
        }
    }
    fn wait_timeout_ms(&self) -> u32 { 10 }
    fn place(&self) -> Result<(), i32> {
        NS.set(0);
        let (ddev, bytes) = ((), 0);
        /* placement */
        assert!(!HELD.get());
        Ok(obj)
    }
}

#[test]
fn closing_owner() {
    let mut q = Queue::new(2);
    q.fw.close_at = 1_500_000;
    q.fw.busy_until = 2_000_000;
    assert_eq!(q.place(), Ok(()));
    assert_eq!((NS.get(), q.fw.attempts.get()), (1_500_000, 4));
    assert_eq!((q.fw.compute.get(), q.fw.render.get()), (1, 0));
}

#[test]
fn newly_idle_owner() {
    for clusters in [1, 2, 4] {
        let mut q = Queue::new(clusters);
        q.fw.idle_at = 500_000;
        assert_eq!(q.place(), Ok(()));
        let calls = (q.fw.compute.get(), q.fw.render.get());
        assert_eq!(calls, if clusters == 4 { (1, 2) } else { (3, 0) });
        assert_eq!(NS.get(), 500_000);
    }
}

#[test]
fn pressure_deadline() {
    for clusters in [2, 4] {
        let q = Queue::new(clusters);
        assert_eq!(q.place(), Err(ENOSPC));
        assert_eq!(NS.get(), G17P_PRESSURE_WAIT_NS);
        assert_eq!(q.fw.timeouts.get(), u32::from(clusters == 4));
        assert!(!HELD.get());
    }
}

#[test]
fn immediate_results() {
    let mut q = Queue::new(2);
    q.fw.error = ENOMEM;
    assert_eq!(q.place(), Err(ENOMEM));
    q.fw.close_at = 0;
    assert_eq!(q.place(), Ok(()));
    assert_eq!((q.fw.attempts.get(), q.fw.compute.get(), NS.get()), (2, 0, 0));
}

#[test]
fn stop_waiting() {
    for reason in 0..4 {
        let mut q = Queue::new(2);
        q.fw.healthy = reason != 0;
        q.vm.0 = reason == 1;
        q.fw.awake = reason != 2;
        FATAL.set(reason == 3);
        assert_eq!(q.place(), Err(ENOSPC));
        assert_eq!((NS.get(), q.fw.attempts.get()), (0, 1));
        assert_eq!(q.fw.compute.get(), if reason == 3 { 2 } else { 1 });
        assert!(!HELD.get());
    }
}
"""


def main():
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp) / 'pool.rs'
        source.write_text(fixture(QUEUE.read_text()))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '--test',
                        str(source), '-o', str(binary)], check=True)
        subprocess.run([str(binary)], timeout=15, check=True)


if __name__ == '__main__':
    main()
