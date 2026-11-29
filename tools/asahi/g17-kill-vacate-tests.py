#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""No compute pool release while the pool's context has a kill the firmware has not acknowledged.

The production `Registry::vacate_idle_pools` (runtime.rs), the only publisher of a compute pool's
FreeListRelease, and the Queue predicates it reads (queue/compute.rs, queue/compute/exit.rs)
and the production kill state of a context and of its retained pages (context.rs), are
compiled against host stubs for the pool, the control ring and the scheduler page.
This is not GPU execution.

Checks:
- An idle, released queue of a context whose kill is published but not yet acknowledged is not
  vacated: no FreeListRelease, its pool stays populated. On the M4 Pro (2026-11-29, and every
  earlier crash of the same firmware path) such a queue's release went out within ~2 ms of
  the kill, and the firmware crashed handling the kill (NULL+8 in agx_scheduler).
- The same while the context's scheduler page already shows it killed: on the M4 Pro (m4.207,
  2026-11-29) the page's killed word read set 4 us after the kill was published, the firmware
  had not acknowledged that kill, the pool release went out and the firmware crashed 150 ms
  later. The page's word does not witness a particular kill.
- Once the kill is acknowledged, or for a context never killed, it is vacated as before.
- Source rule: every ContextKill the runtime publishes (compute exit, which carries exit,
  guilty and compute-exit kills, and the render-only kill) marks its context's kill published
  right after publication, so every kill route reaches this gate.
"""
from pathlib import Path
import argparse
import os
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'


def item(source, signature, after=None):
    if after is not None:
        source = source[source.index(after):]
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def fixture():
    compute = (ROOT / 'queue/compute.rs').read_text()
    runtime = (ROOT / 'runtime.rs').read_text()
    context = (ROOT / 'context.rs').read_text()
    kill = '\n'.join(item(context, name) for name in ['impl FirmwarePages {', 'fn kill_unfinished(published'])
    kill = kill.replace('super::queue::compute::exit::State::read_page', 'State::read_page')
    methods = '\n'.join(item(context, name, after='impl Context {') for name in [
        'pub(crate) fn note_kill_published(', 'pub(crate) fn kill_published(&self)',
        'pub(crate) fn kill_unfinished(&self)'])
    queue = '\n'.join(item(compute, name) for name in [
        'pub(crate) fn reusable(&self)', 'pub(crate) fn vacate_candidate(', 'pub(crate) fn recycled_pending(',
        'pub(crate) fn needs_fresh_backing(', 'pub(crate) fn released_at(', 'pub(crate) fn vacate('])
    vacate = item(runtime, 'pub(super) fn vacate_idle_pools(').replace('pub(super) ', '') \
        .replace('super::initdata::', 'initdata::')
    retry = [line for line in runtime.splitlines() if 'const POOL_RETRY_NS: u64' in line]
    assert len(retry) == 1
    return r'''
#![allow(dead_code, unused_imports, unused_variables)]
use std::cell::Cell;
use std::sync::Arc;
use std::sync::atomic::{fence, AtomicBool, AtomicU32, AtomicU64, Ordering};
type Result<T = ()> = std::result::Result<T, i32>;
const EIO: i32 = -5;
const EBUSY: i32 = -16;
const EAGAIN: i32 = -11;
const GFP_KERNEL: () = ();
struct KVec<T>(Vec<T>);
impl<T> KVec<T> {
    fn with_capacity(n: usize, _: ()) -> Result<Self> { Ok(Self(Vec::with_capacity(n))) }
    fn push(&mut self, v: T, _: ()) -> Result { self.0.push(v); Ok(()) }
}
impl<T> std::ops::Deref for KVec<T> { type Target = Vec<T>; fn deref(&self) -> &Vec<T> { &self.0 } }
impl<T> std::ops::DerefMut for KVec<T> { fn deref_mut(&mut self) -> &mut Vec<T> { &mut self.0 } }
pub mod initdata { pub struct InitData; }
mod crate_g17 { pub fn now_ns() -> u64 { 1 } }
pub mod g17 { pub fn now_ns() -> u64 { 1 } pub use super::initdata; }
macro_rules! crate_now { () => { 1 } }

/// The scheduler page: only its killed word (State 0x34).
pub struct SchedulerStorage { killed: Cell<u32> }
pub struct State { killed: u32 }
impl State {
    fn read_page(page: &SchedulerStorage) -> Result<Self> { Ok(Self { killed: page.killed.get() }) }
}
pub struct Context { kill_published: Arc<AtomicBool>, scheduler: Arc<SchedulerStorage> }
impl Context {
''' + methods + r'''
}
pub struct Binding { context: Arc<Context> }
/// The pages an exited owner leaves with its detached queue.
pub struct FirmwarePages { _scheduler: Arc<SchedulerStorage>, kill_published: Arc<AtomicBool> }
''' + kill + r'''
/// The firmware's side of the stub: its acknowledgement of the context's kill, and the page.
struct Killed { context: Arc<Context>, acknowledged: bool }
impl Killed {
    /// The kill is published (`note_kill_published`), and, `acknowledged`, the firmware
    /// acknowledged it and set the page's killed word.
    fn new(published: bool, acknowledged: bool) -> Self {
        let context = Arc::new(Context { kill_published: Arc::new(AtomicBool::new(false)),
            scheduler: Arc::new(SchedulerStorage { killed: Cell::new(0) }) });
        if published {
            context.note_kill_published();
        }
        if acknowledged {
            context.scheduler.killed.set(1);
        }
        Self { context, acknowledged }
    }
    /// The page shows the context killed, but not by this kill (set before it was published).
    fn page_already_killed(self) -> Self { self.context.scheduler.killed.set(1); self }
}
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PoolPhase { Populated, ReleaseSent(u32), Vacant }
pub struct Fifo { len: usize }
pub struct ReaderHint;
impl ReaderHint { fn has_readers(&self, count: &AtomicU32) -> bool { count.load(Ordering::Acquire) != 0 } }
pub struct Pool { pages: bool }
impl Pool {
    fn populated(&self) -> bool { self.pages }
    fn release_record(&self, _generation: u64) -> u64 { 0 }
}
pub enum ControlRecord { FreeListRelease(u64) }
thread_local! { static PUBLISHED: Cell<u32> = Cell::new(0); }
pub struct Rings;
impl Rings {
    fn publish_control(_: &initdata::InitData, _: &ControlRecord) -> Result<u32> {
        Ok(PUBLISHED.with(|p| { p.set(p.get() + 1); p.get() }))
    }
}
pub struct Queue {
    qid: u8, growing: bool, channel_error: bool, installed: bool, configuration: Option<()>,
    pool_phase: PoolPhase, needs_fresh_backing: bool, exit: Option<()>, owner: Option<u64>,
    released: bool, retirement_ready: bool, quarantined: bool, active: Fifo, replays: Fifo,
    previous: Option<()>, source_hint: ReaderHint, source_readers: AtomicU32, pool: Pool,
    binding: Option<Binding>, released_at: u64, free_list_generation: u64, release_sent_ns: Option<u64>,
    retained_owner: Option<FirmwarePages>,
}
mod crate_g17_now { }
impl Queue {
    fn qid(&self) -> u8 { self.qid }
    fn context(&self) -> Option<&Arc<Context>> { self.binding.as_ref().map(|binding| &binding.context) }
''' + queue.replace('crate::g17::now_ns()', 'g17::now_ns()') + r'''
}
pub struct Entry { queue: Option<Box<Queue>> }
pub struct Registry { compute: Vec<Option<Entry>> }
impl Registry {
''' + '\n'.join(retry) + '\n' + vacate + r'''
}

/// An idle queue whose owner closed, its pool still populated, bound to `context`.
fn released(qid: u8, context: &Arc<Context>) -> Queue {
    released_as(qid, context, false)
}

/// As `released`; `detached`: the owner exited and only its retained pages remain.
fn released_as(qid: u8, context: &Arc<Context>, detached: bool) -> Queue {
    Queue { qid, growing: false, channel_error: false, installed: true, configuration: None,
        pool_phase: PoolPhase::Populated, needs_fresh_backing: true, exit: None, owner: None,
        released: true, retirement_ready: true, quarantined: false, active: Fifo { len: 0 },
        replays: Fifo { len: 0 }, previous: None, source_hint: ReaderHint, source_readers: AtomicU32::new(0),
        pool: Pool { pages: true },
        binding: (!detached).then(|| Binding { context: context.clone() }),
        released_at: 0, free_list_generation: 0, release_sent_ns: None,
        retained_owner: detached.then(|| FirmwarePages { _scheduler: context.scheduler.clone(),
            kill_published: context.kill_published.clone() }) }
}

fn context(published: bool, acknowledged: bool) -> Arc<Context> {
    Killed::new(published, acknowledged).context
}

fn phase(registry: &Registry) -> PoolPhase {
    registry.compute[0].as_ref().unwrap().queue.as_ref().unwrap().pool_phase
}

fn main() {
    let init = initdata::InitData;
    // As before: a context never killed, or one whose kill the firmware acknowledged.
    for (published, acknowledged) in [(false, false), (true, true)] {
        let mut registry = Registry { compute: vec![Some(Entry { queue: Some(Box::new(released(64, &context(published, acknowledged)))) })] };
        assert_eq!(registry.vacate_idle_pools(&init, 0, 10, 5).unwrap().0, 1);
        assert!(matches!(phase(&registry), PoolPhase::ReleaseSent(_)));
    }
    println!("PASS reference: an idle pool of an unkilled context, or of an acknowledged kill, is released");
    // The crash: the context's kill is published, the firmware has not acknowledged it.
    let mut registry = Registry { compute: vec![Some(Entry { queue: Some(Box::new(released(64, &context(true, false)))) })] };
    let (published, _) = registry.vacate_idle_pools(&init, 0, 10, 5).unwrap();
    assert_eq!(published, 0, "a pool release went out while its context's kill was unacknowledged");
    assert_eq!(phase(&registry), PoolPhase::Populated);
    // As in the gpubench crash: the client exited and its queue is detached.
    let mut registry = Registry { compute: vec![Some(Entry { queue: Some(Box::new(released_as(64, &context(true, false), true))) })] };
    let (published, _) = registry.vacate_idle_pools(&init, 0, 10, 5).unwrap();
    assert_eq!(published, 0, "a detached queue's pool release went out while its context's kill was unacknowledged");
    let mut registry = Registry { compute: vec![Some(Entry { queue: Some(Box::new(released_as(64, &context(true, true), true))) })] };
    assert_eq!(registry.vacate_idle_pools(&init, 0, 10, 5).unwrap().0, 1, "an acknowledged kill holds a detached queue");
    println!("PASS kill outstanding: no pool release while the context's kill is unacknowledged, bound or detached");
    // m4.207: the page already shows the context killed, but the firmware has not acknowledged
    // this kill. Bound and detached.
    for detached in [false, true] {
        let killed = Killed::new(true, false).page_already_killed();
        let mut registry = Registry { compute: vec![Some(Entry { queue: Some(Box::new(released_as(64, &killed.context, detached))) })] };
        let (published, _) = registry.vacate_idle_pools(&init, 0, 10, 5).unwrap();
        assert_eq!(published, 0, "a pool release went out on the page's killed word before the kill's acknowledgement (detached {detached})");
    }
    println!("PASS page already killed: the scheduler page's killed word does not stand in for the kill's acknowledgement");
}
'''


# Each drops part of the gate; the run must then fail.
MUTATIONS = {
    # Only a bound owner's kill holds the pool: a detached queue (its owner exited) is released.
    'bound-only': ('            && !self.retained_owner.as_ref().is_some_and(|pages| pages.kill_unfinished())\n', ''),
    # No kill holds the pool.
    'no-gate': ('            && !self.context().is_some_and(|context| context.kill_unfinished())\n'
                '            && !self.retained_owner.as_ref().is_some_and(|pages| pages.kill_unfinished())\n', ''),
}


def source_rules():
    """Every ContextKill publication marks its context's kill published."""
    control = (ROOT / 'runtime/compute_exit.rs').read_text()
    sites = [m.start() for m in re.finditer(r'ControlRecord::ContextKill\(', control)]
    assert len(sites) >= 2, sites
    for at in sites:
        rest = control[at:]
        mark = rest.find('context.note_kill_published();')
        # The next publication site, if any, must come after this one's mark.
        later = rest.find('ControlRecord::ContextKill(', 1)
        assert mark != -1 and (later == -1 or mark < later), control[at:at + 300]
    print(f'PASS source: all {len(sites)} ContextKill publications mark the kill published')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()
    source_rules()
    code = fixture()
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert code.count(old) == 1, old
        code = code.replace(old, new)
    with tempfile.TemporaryDirectory(prefix='g17-kill-vacate-') as tmp:
        path = Path(tmp) / 'vacate.rs'
        path.write_text(code)
        binary = path.with_suffix('')
        built = subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-Awarnings', str(path),
                                '-o', str(binary)], capture_output=True, text=True)
        if built.returncode:
            print(built.stdout + built.stderr)
            print('kill-vacate harness did not compile')
            return 1
        ran = subprocess.run([str(binary)], capture_output=True, text=True)
        print(ran.stdout + ran.stderr, end='')
        return ran.returncode


if __name__ == '__main__':
    sys.exit(main())
