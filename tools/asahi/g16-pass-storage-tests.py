#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Compile the G16 render pass slot storage code with host mocks and switch a VM's storage.

A VM's two base pass slots start with 2 MiB of TPC and 1 MiB of tilemap each. Its first render
that does not fit has full-size storage (16 MiB / 8 MiB) backed for both, which every later job
of the VM uses. The displacement ledger and the last owner's lease stay per slot index, so a
slot's next claim may find the same VM as its last owner but in the other storage.

The production code that decides, looks up, picks, claims, holds and retires that storage
(g16/hw.rs `PassStorage`, g16/resources.rs `Cache::back_full_passes` and the `Prepared` pass
lookups, g16/slots.rs `pick_pass_in_for`, `pass_is_warm`, `claim_pass_in`, `hold_render_pass`,
and g16/pools/lifetime.rs) is copied from the tree and built with rustc against mocks. A pass
object is the byte range the last renders left in it, so a claim that skips a due scrub shows up
as stale bytes, or as a partial scene write over storage that has none.

--root reads another tree.
--mutations also runs the checks against each mutant below and expects every one to fail.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def item(source, signature):
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def mutate(text, old, new, name):
    if text.count(old) != 1:
        raise RuntimeError(f'mutation site changed: {name}')
    return text.replace(old, new)


# name: (source, old, new)
MUTATIONS = {
    'always-full': ('resources', 'if needed && ready.render_full.is_none() {',
                    'if ready.render_full.is_none() {'),
    'never-full': ('resources', 'if needed && ready.render_full.is_none() {', 'if false {'),
    'back-again': ('resources', 'if needed && ready.render_full.is_none() {', 'if needed {'),
    'slot-sized-full': ('resources', '''                0..BASE_RENDER_SLOTS,
                PassStorage::Full,''', '''                0..BASE_RENDER_SLOTS,
                PassStorage::Slot,'''),
    'ignore-full': ('resources', 'for tier in Iterator::chain(self.render_full.iter(), ext) {', 'for tier in ext {'),
    'warm-in-other-storage': ('slots', '.is_some_and(|arena| resources.pass_in(k, arena))', '.is_some()'),
    'pick-too-small': ('slots', '''                && geo.tpc_bytes <= p.tpc.size as u64
                && geo.tilemap_bytes <= p.tilemap.size as u64
            {''', '            {'),
}


def fixture(root, mutation):
    asahi = root / 'drivers/gpu/drm/asahi/g16'
    hw = (asahi / 'hw.rs').read_text()
    text = {name: (asahi / f'{name}.rs').read_text() for name in ('resources', 'slots')}
    resources = '\n'.join(item(text['resources'], s) for s in ('fn back_full_passes(',))
    prepared = '\n'.join(item(text['resources'], s) for s in (
        'fn render_ext_for(', 'pub(crate) fn render_passes(', 'pub(crate) fn render_pass(',
        'pub(crate) fn render_pass_dirty(', 'pub(crate) fn pass_owner_arena(', 'pub(crate) fn pass_in(',
        'pub(crate) fn render(&self)'))
    slots = '\n'.join(item(text['slots'], s) for s in (
        'pub(crate) fn pick_pass_in_for(', 'fn pass_is_warm(', 'pub(crate) fn claim_pass_in(',
        'pub(crate) fn hold_render_pass('))
    if mutation:
        where, old, new = MUTATIONS[mutation]
        if where == 'slots':
            slots = mutate(slots, old, new, mutation)
        elif old in resources:
            resources = mutate(resources, old, new, mutation)
        else:
            prepared = mutate(prepared, old, new, mutation)
    client = hw[hw.index('pub(crate) const FS_WORK_PAGE: u64'):]
    consts = '\n'.join(re.findall(
        r'pub\(crate\) const (?:FS_WORK_PAGE|WORK_STRIDE|PASS_STRIDE|EXT_PASS_STRIDE|EXT_PASS_BASE|TPC|TPC_SIZE|'
        r'TILEMAP_SIZE|TPC_SLOT_SIZE|TILEMAP_SLOT_SIZE|TILEMAP_SLOT_OFF|FULL_META_OFF|FULL_TPC_OFF|'
        r'FULL_TILEMAP_OFF): u64 =[^;]*;', client))
    client = consts + '''
        #[derive(Copy, Clone, PartialEq, Eq, Debug)]
        ''' + '\n'.join(item(client, s) for s in (
        'pub(crate) enum PassStorage', 'impl PassStorage', 'pub(crate) const fn pass_base(',
        'pub(crate) const fn pass_off('))
    sizes = '\n'.join(re.findall(r'pub\(crate\) const (?:BASE_RENDER_SLOTS|RENDER_SLOTS): usize = \d+;', hw))
    lifetime = (asahi / 'pools/lifetime.rs').read_text()
    strip = lambda s: s.replace('super::resources::', '').replace('super::vm::', '')
    return r'''
#![allow(dead_code, unused_imports, unused_variables)]
use std::cell::{Cell, RefCell};
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
type Error = i32;
type Result<T = ()> = std::result::Result<T, Error>;
const EINVAL: Error = -22;
const ENOMEM: Error = -12;
const EBUSY: Error = -16;
mod lifetime {
''' + '\n'.join(l for l in lifetime.splitlines() if not l.startswith('//!')) + r'''
}
use lifetime::Lifetime;
mod hw {
    pub(crate) mod sizes { ''' + sizes + r''' }
    pub(crate) mod client {
''' + client + r'''
    }
}
use hw::{client::PassStorage, sizes};
const BASE_RENDER_SLOTS: usize = sizes::BASE_RENDER_SLOTS;
const EXT_TIERS: usize = 4;
const MIB: u64 = 1 << 20;
#[derive(Default, Clone, Copy)] struct Flags;
thread_local! {
    static FAIL_ALLOC: Cell<bool> = Cell::new(false);
    static BACKED: Cell<u64> = Cell::new(0);
    static FULL_ARENAS: Cell<u32> = Cell::new(0);
}

/// A pass object: the byte range that still holds a render's data.
struct Obj { size: usize, stale: Cell<(u64, u64)> }
impl Obj {
    fn clear(&self, start: u64, len: u64) {
        let (from, to) = self.stale.get();
        let from = if start <= from { from.max(start + len) } else { from };
        self.stale.set(if from < to { (from, to) } else { (0, 0) })
    }
    fn write(&self, len: u64) { self.stale.set((0, self.stale.get().1.max(len))) }
    fn is_clear(&self, len: u64) -> bool { let (from, to) = self.stale.get(); from == to || from >= len }
}
struct PassSlot { tpc: Obj, tilemap: Obj, scene: Cell<bool> }
#[derive(Default)] struct SlotStats { full_scrubs: u32, clean_scrubs: u32 }
impl PassSlot {
    fn new(storage: PassStorage) -> Self {
        let obj = |size: u64| { BACKED.set(BACKED.get() + size); Obj { size: size as usize, stale: Cell::new((0, 0)) } };
        Self { tpc: obj(storage.tpc_size()), tilemap: obj(storage.tilemap_size()), scene: Cell::new(false) }
    }
    /// The contract of the driver's `scrub`: a clean one resets the given spans only and relies
    /// on the scene and work images of the slot's last render.
    fn scrub(&self, tpc: u64, start: u64, len: u64, heap: u64, _ct: u64, full: bool, stats: &mut SlotStats) -> Result {
        if full {
            stats.full_scrubs += 1;
            self.tpc.clear(0, tpc);
            assert!(self.tpc.is_clear(u64::MAX), "FAIL line 1: a full scrub left TPC bytes behind");
        } else {
            stats.clean_scrubs += 1;
            assert!(self.scene.get(), "FAIL line 2: a clean scrub in storage this slot did not last run in");
        }
        self.tilemap.clear(start, len);
        assert!(!full || self.tilemap.is_clear(u64::MAX), "FAIL line 1: a full scrub left tilemap bytes behind");
        Ok(())
    }
}
struct Counters([AtomicU64; sizes::RENDER_SLOTS]);
impl std::ops::Index<usize> for Counters { type Output = AtomicU64; fn index(&self, k: usize) -> &AtomicU64 { &self.0[k] } }
impl Counters { fn new() -> Self { Self([const { AtomicU64::new(0) }; sizes::RENDER_SLOTS]) } }
struct Arena {
    start: usize, passes: Vec<PassSlot>, tpc_dirty: Counters, tilemap_dirty: Counters, tilemap_last: Counters,
    tilemap_clean: Counters, heap_dirty: Counters, ct_meta_dirty: Counters,
}
impl Arena {
    fn of(slots: std::ops::Range<usize>, storage: PassStorage) -> Self {
        Self { start: slots.start, passes: slots.map(|_| PassSlot::new(storage)).collect(), tpc_dirty: Counters::new(),
               tilemap_dirty: Counters::new(), tilemap_last: Counters::new(), tilemap_clean: Counters::new(),
               heap_dirty: Counters::new(), ct_meta_dirty: Counters::new() }
    }
}
struct RenderArena(Arena);
impl std::ops::Deref for RenderArena { type Target = Arena; fn deref(&self) -> &Arena { &self.0 } }
struct RenderExtArena(Arena);
impl std::ops::Deref for RenderExtArena { type Target = Arena; fn deref(&self) -> &Arena { &self.0 } }
struct Factory; struct Bind; struct Live;
impl RenderExtArena {
    fn new(_: &Factory, _: &Bind, _: &Vm, _: &Live, slots: std::ops::Range<usize>, storage: PassStorage) -> Result<Arc<Self>> {
        assert!(storage == PassStorage::Slot || slots.end <= BASE_RENDER_SLOTS);
        if FAIL_ALLOC.get() { return Err(ENOMEM); }
        if slots.start == 0 { FULL_ARENAS.set(FULL_ARENAS.get() + 1); }
        Ok(Arc::new(Self(Arena::of(slots, storage))))
    }
}
#[derive(Clone)] enum PassOwnerArena { Base(Arc<RenderArena>), Ext(Arc<RenderExtArena>) }
#[derive(Copy, Clone)] struct PassDirty<'a> {
    tpc: &'a AtomicU64, tilemap: &'a AtomicU64, tilemap_last: &'a AtomicU64, tilemap_clean: &'a AtomicU64,
    heap: &'a AtomicU64, ct_meta: &'a AtomicU64,
}
struct Vm;
struct VmState { id: u64, vm: Vm }
struct Render { storage: PassStorage }
enum Command { Render(Render), Compute }
struct Ready { render: Arc<RenderArena>, render_full: Option<Arc<RenderExtArena>>, render_ext: [Option<Arc<RenderExtArena>>; EXT_TIERS] }
struct Cache { factory: Factory, bind: Bind, live: Live }
impl Cache {
''' + strip(resources) + r'''
}
struct Prepared { render: Option<Arc<RenderArena>>, render_full: Option<Arc<RenderExtArena>>, render_ext: [Option<Arc<RenderExtArena>>; EXT_TIERS] }
impl Prepared {
''' + strip(prepared) + r'''
}
struct ScrubState { waiter: AtomicBool, clean: Cell<u64> }
impl ScrubState {
    fn is_scrubbing(&self, _: usize) -> bool { false }
    fn is_clean(&self, k: usize) -> bool { self.clean.get() & (1 << k) != 0 }
    fn take_clean(&self, k: usize) -> bool { let was = self.is_clean(k); self.clean.set(self.clean.get() & !(1 << k)); was }
}
struct Owners {
    lifetime: Lifetime<{ sizes::RENDER_SLOTS }>,
    owner: [Option<Arc<VmState>>; sizes::RENDER_SLOTS], pending_owner: [Option<Arc<VmState>>; sizes::RENDER_SLOTS],
    arena: [Option<PassOwnerArena>; sizes::RENDER_SLOTS], pending_arena: [Option<PassOwnerArena>; sizes::RENDER_SLOTS],
    pending_retarget: [Option<()>; sizes::RENDER_SLOTS],
    scrub_full: [bool; sizes::RENDER_SLOTS], last_full: [bool; sizes::RENDER_SLOTS],
}
struct Geometry { tpc_bytes: u64, tilemap_bytes: u64 }
struct Slots { pass_busy: u64, pass_cursor: u32, stats: SlotStats, scrub: ScrubState, render: Owners }
impl Slots {
    fn new() -> Self {
        Self { pass_busy: 0, pass_cursor: 0, stats: SlotStats::default(),
               scrub: ScrubState { waiter: AtomicBool::new(false), clean: Cell::new(0) },
               render: Owners { lifetime: Lifetime::new(true).ordered().reserve(0), owner: [const { None }; sizes::RENDER_SLOTS],
                                pending_owner: [const { None }; sizes::RENDER_SLOTS], arena: [const { None }; sizes::RENDER_SLOTS],
                                pending_arena: [const { None }; sizes::RENDER_SLOTS], pending_retarget: [None; sizes::RENDER_SLOTS],
                                scrub_full: [true; sizes::RENDER_SLOTS], last_full: [true; sizes::RENDER_SLOTS] } }
    }
    fn fold_scrub_stats(&mut self) {}
    fn vm_retarget(_: usize, _: &VmState, _: &VmState) -> Option<()> { None }
''' + strip(slots) + r'''
}

const SMALL: Geometry = Geometry { tpc_bytes: 0x50000, tilemap_bytes: 0x32000 };
const LARGE: Geometry = Geometry { tpc_bytes: 8 * MIB, tilemap_bytes: 5 * MIB };
fn needs(geo: &Geometry) -> PassStorage {
    if geo.tpc_bytes <= PassStorage::Slot.tpc_size() && geo.tilemap_bytes <= PassStorage::Slot.tilemap_size() {
        PassStorage::Slot
    } else {
        PassStorage::Full
    }
}
struct Client { vm: Arc<VmState>, cache: Cache, ready: Ready }
fn client(id: u64) -> Client {
    Client { vm: Arc::new(VmState { id, vm: Vm }), cache: Cache { factory: Factory, bind: Bind, live: Live },
             ready: Ready { render: Arc::new(RenderArena(Arena::of(0..BASE_RENDER_SLOTS, PassStorage::Slot))),
                            render_full: None, render_ext: [const { None }; EXT_TIERS] } }
}
impl Client {
    /// `Cache::prepare`, as far as pass slots go.
    fn accept(&mut self, geo: &Geometry) -> Result<Prepared> {
        let commands = [Command::Compute, Command::Render(Render { storage: needs(geo) })];
        self.cache.back_full_passes(&mut self.ready, &self.vm, &commands)?;
        Ok(Prepared { render: Some(self.ready.render.clone()), render_full: self.ready.render_full.clone(),
                      render_ext: self.ready.render_ext.clone() })
    }
}
/// Runs one render of `job` through its slot's life; returns the slot, or `None` without one.
fn render(slots: &mut Slots, vm: &Arc<VmState>, job: &Prepared, geo: &Geometry) -> Option<usize> {
    let k = slots.pick_pass_in_for(job, geo, 0, Some(vm.id))?;
    slots.claim_pass_in(job, k, Some(vm.id), geo.tilemap_bytes).unwrap();
    slots.hold_render_pass(k, vm, job).unwrap();
    let p = job.render_pass(k).unwrap();
    assert!(geo.tpc_bytes <= p.tpc.size as u64 && geo.tilemap_bytes <= p.tilemap.size as u64,
            "FAIL line 3: a render in storage it does not fit");
    assert!(p.tilemap.is_clear(geo.tilemap_bytes), "FAIL line 4: a render over a stale tilemap");
    if slots.render.last_full[k] { p.scene.set(true) }
    assert!(p.scene.get(), "FAIL line 2: a partial scene write over storage this slot did not last run in");
    p.tpc.write(geo.tpc_bytes);
    p.tilemap.write(geo.tilemap_bytes);
    let d = job.render_pass_dirty(k).unwrap();
    d.tpc.fetch_max(geo.tpc_bytes, Ordering::Relaxed);
    d.tilemap.fetch_max(geo.tilemap_bytes, Ordering::Relaxed);
    d.tilemap_clean.store(0, Ordering::Relaxed);
    d.heap.fetch_max(0x200, Ordering::Relaxed);
    assert!(slots.render.lifetime.publish_on(k, 0) && slots.render.lifetime.retire(k));
    slots.render.owner[k] = slots.render.pending_owner[k].take();
    slots.render.arena[k] = slots.render.pending_arena[k].take();
    slots.render.scrub_full[k] = false;
    let held = slots.render.arena[k].as_ref().expect("a lease on the storage");
    let same = match held {
        PassOwnerArena::Base(a) => std::ptr::eq(&a.passes[k], p),
        PassOwnerArena::Ext(a) => std::ptr::eq(&a.passes[k - a.start], p),
    };
    assert!(same, "FAIL line 5: the lease is not on the storage the render ran in");
    Some(k)
}

fn main() {
    // 1. A VM whose renders fit never backs full-size storage, and warm slots stay warm.
    let mut slots = Slots::new();
    let mut a = client(1);
    for _ in 0..8 {
        let job = a.accept(&SMALL).unwrap();
        render(&mut slots, &a.vm, &job, &SMALL).unwrap();
    }
    assert_eq!(FULL_ARENAS.get(), 0, "FAIL line 6: full-size storage for renders that fit a slot");
    assert_eq!(BACKED.get(), 2 * 3 * MIB, "FAIL line 6");
    assert_eq!((slots.stats.full_scrubs, slots.stats.clean_scrubs), (2, 6), "only first uses take a full scrub");

    // 2. A large one gets it, once; a job accepted before that still runs in the slot-size one.
    let before = a.accept(&SMALL).unwrap();
    let large = a.accept(&LARGE).unwrap();
    assert_eq!(FULL_ARENAS.get(), 1, "FAIL line 7: no full-size storage for a render that needs it");
    assert!(slots.pick_pass_in_for(&before, &LARGE, 0, Some(1)).is_none(),
            "FAIL line 8: a large render folded behind a job with slot-size storage");
    for _ in 0..3 {
        render(&mut slots, &a.vm, &large, &LARGE).expect("FAIL line 7: a render no slot holds");
    }
    render(&mut slots, &a.vm, &before, &SMALL).unwrap();
    render(&mut slots, &a.vm, &large, &LARGE).unwrap();
    render(&mut slots, &a.vm, &before, &SMALL).unwrap();
    let after = a.accept(&SMALL).unwrap();
    assert!(after.render_pass(0).unwrap().tpc.size as u64 == 16 * MIB && after.render_passes() == Ok(2));
    let scrubs = slots.stats.full_scrubs;
    for _ in 0..8 {
        render(&mut slots, &a.vm, &after, &SMALL).unwrap();
    }
    assert!(slots.stats.full_scrubs <= scrubs + 2, "the VM's slots go warm again in the new storage");
    a.accept(&LARGE).unwrap();
    assert_eq!(FULL_ARENAS.get(), 1, "FAIL line 9: full-size storage backed twice");

    // 3. Extension slots keep their own storage beside the full-size base slots.
    a.ready.render_ext[0] = Some(RenderExtArena::new(&Factory, &Bind, &Vm, &Live, 2..8, PassStorage::Slot).unwrap());
    let job = a.accept(&SMALL).unwrap();
    assert_eq!(job.render_passes(), Ok(8));
    for k in 0..8 {
        let mib = if k < 2 { 16 } else { 2 };
        assert_eq!(job.render_pass(k).unwrap().tpc.size as u64, mib * MIB, "FAIL line 10: pass slot {k}");
    }
    assert!(job.render_pass(8).is_err() && job.render_pass_dirty(8).is_err() && job.pass_owner_arena(8).is_none());
    for _ in 0..24 {
        assert!(render(&mut slots, &a.vm, &job, &LARGE).unwrap() < 2);
        render(&mut slots, &a.vm, &job, &SMALL).unwrap();
    }

    // 4. Another VM on the same slot indices starts from a full scrub, in its own storage.
    let mut b = client(2);
    let job_b = b.accept(&SMALL).unwrap();
    for _ in 0..4 {
        render(&mut slots, &b.vm, &job_b, &SMALL).unwrap();
        render(&mut slots, &a.vm, &job, &LARGE).unwrap();
    }

    // 5. No memory for it: the submission fails, and the next one tries again.
    let mut c = client(3);
    FAIL_ALLOC.set(true);
    assert_eq!(c.accept(&LARGE).err(), Some(ENOMEM));
    assert!(c.accept(&SMALL).is_ok());
    FAIL_ALLOC.set(false);
    assert!(c.accept(&LARGE).unwrap().render_full.is_some());
    println!("ok");
}
'''


def run(root, mutation, work):
    name = mutation or 'control'
    src = Path(work) / f'{name}.rs'
    exe = Path(work) / name
    src.write_text(fixture(root, mutation))
    build = subprocess.run(['rustc', '--edition=2021', '-O', '-C', 'overflow-checks=on',
                            '-o', str(exe), str(src)], capture_output=True, text=True)
    if build.returncode:
        raise RuntimeError(f'{name} does not compile:\n{build.stderr}')
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    return result.returncode, result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutations', action='store_true')
    parser.add_argument('--root', type=Path, default=ROOT)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='g16-pass-storage-') as work:
        code, output = run(args.root, None, work)
        print(output.strip())
        if code:
            print('FAIL control')
            return 1
        print('PASS control')
        if not args.mutations:
            return 0
        killed = 0
        for name in MUTATIONS:
            code, output = run(args.root, name, work)
            if code and 'panicked at' in output:
                killed += 1
                lines = output.splitlines()
                print(f'KILLED {name}: ' + next((line for line in lines if 'FAIL line' in line),
                                                next(line for line in lines if 'panicked' in line)))
            else:
                print(f'SURVIVED {name}:\n{output}')
        print(f'{killed}/{len(MUTATIONS)} mutants killed')
        return 0 if killed == len(MUTATIONS) else 1


if __name__ == '__main__':
    raise SystemExit(main())
