#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the production G17 queue-creation retry loops against a deterministic clock.

Two retries of logical-queue creation run again at once, without sleeping:

- `Backend::new` (g17/runtime.rs): after giving back one warmed render sibling, it retries when
  admission still needs another. On two-pair parts (G17C/G17D) owners claim siblings back
  between passes, so a creator can keep reclaiming here.
- `new_queue` (g17/mod.rs): a construction that ends in EAGAIN (the preparation epoch changed)
  is retried.

The fixture compiles both loops as they are in the tree and drives the sequence where the
retry condition never clears: every pass reclaims a sibling and admission still needs one, and
every construction ends in EAGAIN. The loops must end, hold no queue slot or preparation lease
afterwards, and let a signalled creator go. The normal paths (siblings run out, the reclaim
makes room, capacity returns while the creator sleeps) must behave as before. Mutations that
restore the unbounded retries must fail. This tests the retry schedule, not firmware.
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'


def statement(source, start, opener):
    """Text from `start` to the end of the braced block that `opener` opens, plus its `;`."""
    at = source.index(start)
    begin = source.index(opener, at) + len(opener) - 1
    assert source[begin] == '{', opener
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    assert source[end] == ';', source[end:end + 20]
    return source[at:end + 1]


def admission_loop(runtime):
    code = statement(runtime, 'const RETAINED_CONTEXT_WAIT_NS',
                     'let (lease, uat, pool, qos, execution, slot, share, render_id) = loop {')
    for old, new in [('super::capacity::', 'capacity::'), ('super::freelist::', 'freelist::'),
                     ('super::exec_share::', 'exec_share::'), ('super::channel::', 'channel::'),
                     ('crate::mmu::', 'mmu::'), ('crate::hw::t8140::queues::', 'queues_cfg::'),
                     ('kernel::current!()', 'current()')]:
        code = code.replace(old, new)
    return code


def create_loop(module):
    code = statement(module, 'let admission_started = now_ns();', 'let (backend, slot) = loop {')
    return code.replace('kernel::current!()', 'current()')


PRELUDE = r'''
#![allow(dead_code, unused_variables, unused_mut, unused_assignments, unused_imports)]
use std::cell::{Cell, RefCell, RefMut};
type Result<T = ()> = std::result::Result<T, i32>;
const ENOSPC: i32 = -28; const ENODEV: i32 = -19; const EIO: i32 = -5;
const EAGAIN: i32 = -11; const EBUSY: i32 = -16; const ERESTARTSYS: i32 = -512;
const WORK_RING_WAIT_NS: u64 = 2_000_000_000;
/// Fake CPU time of one creation attempt.
const ATTEMPT_NS: u64 = 20_000;
/// More attempts than this within one call is a spin.
const SPIN: u64 = 200_000;

#[derive(Clone, Copy, PartialEq, Debug)]
enum Mode {
    /// Two-pair owners claim siblings back between passes: every reclaim succeeds and
    /// admission still needs another warmed sibling.
    SiblingsReturn,
    /// The idle siblings run out after three passes.
    SiblingsRunOut,
    /// The third reclaim makes room: the creator is admitted.
    ReclaimFits,
    /// No queue fits; a slot returns 5 ms into the creator's sleep.
    SlotReturns,
}

thread_local! {
    static NOW: Cell<u64> = Cell::new(0);
    static GEN: Cell<u64> = Cell::new(0);
    static ATTEMPTS: Cell<u64> = Cell::new(0);
    static PASSES: Cell<u64> = Cell::new(0);
    static OPEN: Cell<u32> = Cell::new(0);
    static LEASES: Cell<i64> = Cell::new(0);
    static SIGNAL: Cell<bool> = Cell::new(false);
    static MODE: Cell<Mode> = Cell::new(Mode::SiblingsReturn);
    static LOGICAL: Cell<u64> = Cell::new(0);
}
fn now_ns() -> u64 { NOW.with(|n| n.get()) }
fn advance(ns: u64) { NOW.with(|n| n.set(n.get() + ns)); }
fn mode() -> Mode { MODE.with(|m| m.get()) }

struct Task;
impl Task { fn signal_pending(&self) -> bool { SIGNAL.with(|s| s.get()) } }
fn current() -> Task { Task }

mod capacity {
    #[derive(Debug)]
    pub enum Site { LogicalQueues, ExecutionContexts }
    pub fn refused(site: Site) -> i32 {
        if matches!(site, Site::LogicalQueues) { crate::LOGICAL.with(|c| c.set(c.get() + 1)); }
        crate::ENOSPC
    }
}
mod queues_cfg { pub const RENDER_SLOTS: usize = 64; }
mod mmu { pub const MAX_EXECUTION_CONTEXTS: u32 = 58; }
mod channel { pub fn control_witnessed() -> u64 { 0 } }
mod freelist {
    pub struct RenderId;
    impl RenderId { pub fn new(_: &super::RenderIds) -> super::Result<Self> { Ok(RenderId) } }
}
pub struct Vm;
pub struct Exec;
impl Exec { fn release(&self) {} }
pub struct Use;
mod exec_share {
    pub fn join(_: &super::Vm) -> Option<(super::Exec, super::Use)> { None }
    pub fn offer(_: &super::Vm, _: &super::Exec) -> super::Result<super::Use> { Ok(super::Use) }
}

/// The creators' wait domain: a sleep ends at the next notification or its timeout.
struct Domain;
impl Domain {
    fn observe(&self) -> u64 { GEN.with(|g| g.get()) }
    fn block(&self, observed: u64, ms: u32, _interruptible: bool) -> Result {
        assert!(ms >= 1);
        if GEN.with(|g| g.get()) != observed { return Ok(()); }
        let mut sleep = u64::from(ms) * 1_000_000;
        if mode() == Mode::SlotReturns && OPEN.with(|o| o.get()) >= 58 {
            sleep = sleep.min(5_000_000);
            OPEN.with(|o| o.set(o.get() - 1));
            GEN.with(|g| g.set(g.get() + 1));
        }
        advance(sleep);
        Ok(())
    }
}
struct Lease;
impl Drop for Lease { fn drop(&mut self) { LEASES.with(|l| l.set(l.get() - 1)); } }
struct Gate;
impl Gate {
    fn enter(&self, _interruptible: bool) -> Result<Lease> {
        let n = ATTEMPTS.with(|a| { a.set(a.get() + 1); a.get() });
        assert!(n <= SPIN, "queue creation retries without a bound ({} attempts)", n);
        advance(ATTEMPT_NS);
        LEASES.with(|l| l.set(l.get() + 1));
        Ok(Lease)
    }
}
pub struct QueueSlot;
impl Drop for QueueSlot {
    fn drop(&mut self) { OPEN.with(|o| o.set(o.get() - 1)); GEN.with(|g| g.set(g.get() + 1)); }
}
struct Admission;
impl Admission {
    fn has_room(&self) -> bool { OPEN.with(|o| o.get()) < 58 }
    fn render_demand(&self, extra: usize) -> usize { OPEN.with(|o| o.get()) as usize + extra }
    fn needs_warmed_sibling_reclaim(&self, _capacity: usize, _reclaimable: u64) -> bool {
        match mode() {
            Mode::SiblingsReturn | Mode::SiblingsRunOut => true,
            Mode::ReclaimFits => PASSES.with(|p| p.get()) < 3,
            Mode::SlotReturns => false,
        }
    }
    fn try_reserve_queue_reclaiming(&self, _c: usize, _r: u64, _i: u64) -> Result<QueueSlot> {
        if !self.has_room() { return Err(capacity::refused(capacity::Site::LogicalQueues)); }
        OPEN.with(|o| o.set(o.get() + 1));
        Ok(QueueSlot)
    }
    fn queues(&self) -> u32 { OPEN.with(|o| o.get()) }
}
struct Qids;
impl Qids {
    fn render_fits(&self, _queues: usize) -> bool { true }
    fn render_pair_capacity(&self) -> usize { 63 }
}
#[derive(Clone)]
struct QosIds;
impl QosIds { fn forget_released(&self, f: impl FnOnce(u64)) { f(0) } }
struct Spare;
struct Queues { admission: Admission, qids: Qids, qos_ids: QosIds }
impl Queues {
    fn reclaimable_render_slots(&self) -> Result<(u64, u64)> { Ok((0, 0)) }
    fn reclaim_unused_render_sibling(&mut self) -> Result<Option<Spare>> {
        let pass = PASSES.with(|p| { p.set(p.get() + 1); p.get() });
        Ok(match mode() {
            Mode::SiblingsRunOut if pass > 3 => None,
            _ => Some(Spare),
        })
    }
}
struct Port;
impl Port { fn qos_forget(&self, _ids: u64) {} }
#[derive(Clone)]
struct Uat;
impl Uat {
    fn execution_contexts_used(&self) -> u32 { 4 }
    fn new_execution_context(&self, _: &Vm, _: u64) -> Result<Exec> { Ok(Exec) }
}
#[derive(Clone)]
struct Pool;
struct RenderIds;
struct Firmware { queues: Queues, port: Port, uat: Uat, pool: Pool, render_ids: RenderIds }
struct Lock(RefCell<Option<Box<Firmware>>>);
impl Lock { fn lock(&self) -> RefMut<'_, Option<Box<Firmware>>> { self.0.borrow_mut() } }
struct Variant { render_id_at_create: bool }
struct Shared {
    queues: Domain,
    preparations: Gate,
    state: Lock,
    crashed: std::sync::atomic::AtomicBool,
    variant: Variant,
}
impl Shared { fn queue_events(&self) {} }

fn shared() -> Shared {
    Shared {
        queues: Domain,
        preparations: Gate,
        state: Lock(RefCell::new(Some(Box::new(Firmware {
            queues: Queues { admission: Admission, qids: Qids, qos_ids: QosIds },
            port: Port, uat: Uat, pool: Pool, render_ids: RenderIds,
        })))),
        crashed: std::sync::atomic::AtomicBool::new(false),
        variant: Variant { render_id_at_create: false },
    }
}

type Admitted = (Lease, Uat, Pool, QosIds, Exec, QueueSlot, Option<Use>, Option<freelist::RenderId>);

/// The production admission loop of `Backend::new`.
fn admit(shared: &Shared, vm: &Vm) -> Result<Admitted> {
@ADMISSION@
    Ok((lease, uat, pool, qos, execution, slot, share, render_id))
}

mod runtime {
    pub struct Backend;
    impl Backend {
        /// `Backend::new` whose construction always ends in EAGAIN (a recovery replaced the
        /// preparation epoch every time).
        pub fn new(shared: &super::Shared, _vm: &super::Vm, _owner: u64, _policy: u32)
            -> super::Result<(super::Backend, super::QueueSlot)> {
            let _lease = shared.preparations.enter(true)?;
            Err(super::EAGAIN)
        }
    }
}
mod job { pub const TIMEOUT_MS: u32 = 2000; }
pub struct Backend;
struct Gpu { shared: Shared }
impl Gpu {
    /// The production creation loop of `new_queue`.
    fn create(&self, vm: Vm, owner: u64, policy: u32) -> Result<(Backend, QueueSlot)> {
@CREATE@
        Ok((backend, slot))
    }
}

fn reset(m: Mode, open: u32) {
    NOW.with(|n| n.set(0)); GEN.with(|g| g.set(0)); ATTEMPTS.with(|a| a.set(0));
    PASSES.with(|p| p.set(0)); OPEN.with(|o| o.set(open)); LEASES.with(|l| l.set(0));
    SIGNAL.with(|s| s.set(false)); MODE.with(|x| x.set(m)); LOGICAL.with(|c| c.set(0));
}
fn attempts() -> u64 { ATTEMPTS.with(|a| a.get()) }
fn passes() -> u64 { PASSES.with(|p| p.get()) }
fn open() -> u32 { OPEN.with(|o| o.get()) }
fn leases() -> i64 { LEASES.with(|l| l.get()) }

fn main() {
    let s = shared();
    // Two-pair owners keep claiming siblings back: the creator gives up, holding nothing.
    reset(Mode::SiblingsReturn, 40);
    let r = admit(&s, &Vm);
    assert!(matches!(r, Err(ENOSPC)), "sibling storm must refuse");
    assert_eq!(open(), 40, "a refused creator holds no queue slot");
    assert_eq!(leases(), 0, "a refused creator holds no preparation lease");
    assert!(LOGICAL.with(|c| c.get()) == 1);
    assert!(passes() <= queues_cfg::RENDER_SLOTS as u64, "passes {}", passes());
    println!("sibling storm: LogicalQueues refusal after {} sibling passes, {} attempts, {} us", passes(), attempts(), now_ns() / 1000);
    // The normal paths are unchanged.
    reset(Mode::SiblingsRunOut, 40);
    assert!(matches!(admit(&s, &Vm), Err(ENOSPC)));
    assert_eq!((passes(), open(), leases()), (4, 40, 0));
    println!("siblings run out: refused at the fourth pass as before");
    reset(Mode::ReclaimFits, 40);
    let admitted = admit(&s, &Vm).expect("the third reclaim makes room");
    assert_eq!((passes(), open()), (3, 41));
    drop(admitted);
    assert_eq!((open(), leases()), (40, 0));
    println!("reclaim makes room: admitted after 3 passes");
    // A creator at the queue limit sleeps until a slot returns, then is admitted.
    reset(Mode::SlotReturns, 58);
    let g = Gpu { shared: shared() };
    // `new_queue`'s ENOSPC wait around the production admission loop.
    let mut tries = 0;
    let admitted = loop {
        let observed = g.shared.queues.observe();
        match admit(&g.shared, &Vm) {
            Err(ENOSPC) => { tries += 1; g.shared.queues.block(observed, 2000, true).unwrap(); }
            Ok(a) => break a,
            Err(e) => panic!("{}", e),
        }
    };
    assert_eq!((tries, open()), (1, 58));
    assert!(now_ns() < 6_000_000, "slot return seen at {} ns", now_ns());
    drop(admitted);
    println!("queue limit: admitted {:.1} ms after a slot returned", now_ns() as f64 / 1e6);
    // `new_queue`: a construction that always ends in EAGAIN.
    reset(Mode::SlotReturns, 0);
    let r = g.create(Vm, 1, 2);
    assert!(matches!(r, Err(EBUSY)), "EAGAIN retries end with the creation window");
    assert!(now_ns() >= 2_000_000_000 && now_ns() < 2_000_000_000 + 2 * ATTEMPT_NS);
    assert_eq!(leases(), 0);
    println!("EAGAIN storm: EBUSY at {:.3} s after {} attempts", now_ns() as f64 / 1e9, attempts());
    reset(Mode::SlotReturns, 0);
    SIGNAL.with(|x| x.set(true));
    assert!(matches!(g.create(Vm, 1, 2), Err(ERESTARTSYS)), "a signalled creator leaves");
    assert_eq!(attempts(), 1);
    println!("EAGAIN storm, signalled creator: ERESTARTSYS after 1 attempt");
    println!("PASS queue-creation retries: bounded and interruptible; normal admission unchanged");
}
'''


def fixture(runtime, module):
    return PRELUDE.replace('@ADMISSION@', admission_loop(runtime)).replace('@CREATE@', create_loop(module))


def main():
    runtime = (ROOT / 'runtime.rs').read_text()
    module = (ROOT / 'mod.rs').read_text()
    fixed = fixture(runtime, module)
    unbounded_siblings = fixed.replace('if refuse {', 'if false {')
    eagain_spins = fixed.replace(
        'if now_ns().saturating_sub(admission_started) >= limit {\n                        return Err(EBUSY);',
        'if false {\n                        return Err(EBUSY);').replace(
        'if current().signal_pending() {\n                        return Err(ERESTARTSYS);\n                    }\n                }\n                Err(error) if error == ENOSPC',
        'if false {\n                        return Err(ERESTARTSYS);\n                    }\n                }\n                Err(error) if error == ENOSPC')
    cases = [('fixed', fixed),
             ('unbounded-sibling-retry', unbounded_siblings),
             ('unbounded-eagain-retry', eagain_spins)]
    with tempfile.TemporaryDirectory(prefix='g17-queue-create-retry-') as tmp:
        for name, code in cases:
            assert name == 'fixed' or code != fixed, name
            path = Path(tmp) / (name.replace('-', '_') + '.rs')
            path.write_text(code)
            binary = path.with_suffix('')
            subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', str(path), '-o', str(binary)],
                           check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=60)
            if name == 'fixed':
                assert result.returncode == 0, result.stdout + result.stderr
                print(result.stdout.strip())
            else:
                assert result.returncode != 0, name
                assert 'without a bound' in result.stderr or 'must refuse' in result.stderr \
                    or 'creation window' in result.stderr or 'signalled' in result.stderr, result.stderr
                print('PASS negative control:', name)


if __name__ == '__main__':
    main()
