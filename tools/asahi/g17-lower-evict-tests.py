#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Evict to fit: an eviction scan takes only idle lower windows, and their owners give up only
what nothing uses.

When no hole fits a window or the band's growth, `LowerLedger::evict_for` (mmu.rs) takes idle
windows, least recently used first, and the eviction pass (`Firmware::evict_lower_windows`) makes
their owners give up what is placed in them. Checked here:

- compiled: the production `Registry::evict_compute_windows` (runtime.rs) and
  `Registry::evict_render_windows` (runtime/render.rs) against host stubs: an evicted compute
  pool is released only if its queue is a vacate candidate (idle, unbound, not growing: the
  compute "pin") and its backing's owner has no compute claimed, else it keeps its window; a
  claimed owner's evicted spares are kept (they back an already provisioned SUBMIT), an
  unclaimed owner's are freed; an evicted render pool is vacated only once no command claims it
  and its final free-list release is consumed, and a claimed one keeps its window;
- the scan skips pinned windows (`WindowUse::evictable`); a placement refuses a window a scan
  took, after counting itself (`LowerWindow::place`); a render command's claim pins its
  context's window (`RenderPool::claim`), and `Context::live_render_window` holds a window
  before it checks that it is live;
- `provision_render_pool` keeps an armed pool where it is, and places its window before it
  enters the preparation lease (the eviction wait may take a second);
- the render storage is named to eviction passes while a backing is installed, and forgotten
  when the backing is vacated or the pool goes (else storage and window keep each other).

--mutation compute-busy-evicted / claimed-pool-evicted / claimed-spares-evicted /
render-claimed-evicted / render-unreleased-evicted / placement-unchecked / scan-takes-pinned /
claim-unpinned / pin-after-check / armed-pool-rewindowed / lease-held-while-evicting /
holder-not-set / holder-not-cleared-vacate / holder-not-cleared-drop inject each fault and must
be caught.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ASAHI = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi'
FILES = ['mmu.rs', 'g17/runtime.rs', 'g17/runtime/render.rs', 'g17/freelist.rs', 'g17/context.rs',
         'g17/runtime/render/prepare.rs']
MUTATIONS = {
    'compute-busy-evicted': ('g17/runtime.rs',
        '            if !queue.vacate_candidate() || claimed(queue.backing_owner()) {',
        '            if claimed(queue.backing_owner()) {'),
    'claimed-pool-evicted': ('g17/runtime.rs',
        '            if !queue.vacate_candidate() || claimed(queue.backing_owner()) {',
        '            if !queue.vacate_candidate() {'),
    'claimed-spares-evicted': ('g17/runtime.rs',
        '            if reserve.context.compute_claimed() {\n'
        '                spares.for_each_pages(|pages| if pages.window_evicting() { pages.keep_window() });\n'
        '                continue;\n'
        '            }\n', ''),
    'render-claimed-evicted': ('g17/runtime/render.rs',
        '            if holder.claimed() {\n                uat.keep_lower_window(window);\n                continue;\n            }\n',
        ''),
    'render-unreleased-evicted': ('g17/runtime/render.rs',
        '            if !self.render.pools.released(u32::from(holder.slot()), 0) {\n                continue;\n            }\n',
        ''),
    'placement-unchecked': ('mmu.rs',
        '        if self.0.closed() {\n            return Err(EAGAIN);\n        }\n        self.0.touch();\n        Ok(placement)',
        '        self.0.touch();\n        Ok(placement)'),
    'scan-takes-pinned': ('mmu.rs',
        '        self.closed() || self.pins.load(Ordering::Acquire) == 0',
        '        true'),
    'claim-unpinned': ('g17/freelist.rs',
        'RenderClaim { pool: Some(self.clone()), window: window.map(Window::pin) }',
        'RenderClaim { pool: Some(self.clone()), window: None }'),
    'pin-after-check': ('g17/context.rs',
        '            if let Some(window) = slot.clone() {\n',
        '            if let Some(window) = slot.clone() {\n'
        '                if window.live() {\n                    return Ok(window);\n                }\n'),
    'armed-pool-rewindowed': ('g17/runtime/render/prepare.rs',
        '        if claim.as_ref().and_then(RenderClaim::pool).is_some_and(|pool| !pool.vacant()) {\n'
        '            return Ok(claim);\n        }\n', ''),
    'lease-held-while-evicting': ('g17/runtime/render/prepare.rs',
        '        let uat = (*self.shared.state.lock()).as_deref().ok_or(ENODEV)?.uat.clone();\n',
        '        let early = self.enter_preparation(true)?;\n'
        '        let uat = (*self.shared.state.lock()).as_deref().ok_or(ENODEV)?.uat.clone();\n'),
    'holder-not-set': ('g17/freelist.rs',
        '        fresh.hold(Some(RenderHolder { storage: self.storage.clone(), slot: self.id.slot() }));\n', ''),
    'holder-not-cleared-vacate': ('g17/freelist.rs',
        '        vacated.hold(None);\n', ''),
    'holder-not-cleared-drop': ('g17/freelist.rs',
        '        if let Some(backing) = self.storage.backing.lock().as_ref() {\n            backing.hold(None);\n        }\n',
        ''),
}


def sources(mutation):
    files = {name: (ASAHI / name).read_text() for name in FILES}
    if mutation:
        name, old, new = MUTATIONS[mutation]
        assert files[name].count(old) == 1, (mutation, old)
        files[name] = files[name].replace(old, new, 1)
    return files


def item(text, signature):
    assert text.count(signature) == 1, signature
    start = text.index(signature)
    begin = text.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


def strip(text):
    return '\n'.join(line.split('//')[0] for line in text.split('\n'))


FIXTURE = r'''
#![allow(dead_code)]
use std::cell::{Cell, RefCell};
type Result<T = ()> = std::result::Result<T, i32>;
const EAGAIN: i32 = -11;
mod initdata { pub struct InitData; }
use initdata::InitData;
mod freelist {
    use std::cell::Cell;
    pub struct Pages { pub evicting: Cell<bool>, pub kept: Cell<bool> }
    impl Pages {
        pub fn window_evicting(&self) -> bool { self.evicting.get() }
        pub fn keep_window(&self) { self.evicting.set(false); self.kept.set(true); }
    }
}
use freelist::Pages;
mod compute {
    pub struct Vacated(pub Option<super::Pages>);
    impl Vacated {
        pub fn spares(pages: Option<super::Pages>, _: Option<()>, _: Option<()>) -> Self { Self(pages) }
    }
}
struct DeferredBatch { vacated: Vec<compute::Vacated>, render: Vec<u32> }
impl DeferredBatch {
    fn vacated_room(&self) -> bool { true }
    fn defer_vacated(&mut self, vacated: compute::Vacated) { self.vacated.push(vacated); }
    fn render_backing_room(&self) -> bool { true }
    fn defer_render_backing(&mut self, backing: u32) { self.render.push(backing); }
}
struct Queue { qid: u8, candidate: bool, owner: Option<u64>, pages: Pages, released: bool }
impl Queue {
    fn pool_evicting(&self) -> bool { self.pages.window_evicting() }
    fn vacate_candidate(&self) -> bool { self.candidate }
    fn backing_owner(&self) -> Option<u64> { self.owner }
    fn keep_pool_window(&self) { self.pages.keep_window(); }
    fn vacate(&mut self, _: &InitData) -> Result {
        assert!(self.candidate, "a busy queue's pool must not be released (qid {})", self.qid);
        self.released = true;
        Ok(())
    }
}
struct Entry { queue: Option<Box<Queue>> }
struct Context { claimed: bool }
impl Context { fn compute_claimed(&self) -> bool { self.claimed } }
struct Spares { pages: Vec<Option<Pages>> }
impl Spares {
    fn for_each_pages(&self, f: impl Fn(&Pages)) { self.pages.iter().flatten().for_each(f); }
    fn take_pages_where(&mut self, which: impl Fn(&Pages) -> bool) -> Option<Pages> {
        self.pages.iter_mut().find(|slot| slot.as_ref().is_some_and(&which))?.take()
    }
}
struct Reserve(RefCell<Spares>);
impl Reserve { fn lock(&self) -> std::cell::RefMut<'_, Spares> { self.0.borrow_mut() } }
struct OwnerReserve { owner: u64, context: Context, spares: Reserve }
// Render: the window and its holder.
struct Window { kept: Cell<bool> }
struct Holder { slot: u16, claims: u32, armed: Cell<bool> }
impl Holder {
    fn claimed(&self) -> bool { self.claims != 0 }
    fn slot(&self) -> u16 { self.slot }
    fn vacate(&self) -> Option<u32> {
        assert_eq!(self.claims, 0, "a claimed render pool must not be vacated");
        self.armed.replace(false).then_some(u32::from(self.slot))
    }
}
struct Uat { evicting: Vec<(Window, Holder)> }
impl Uat {
    fn evicting_render_windows(&self) -> Result<&Vec<(Window, Holder)>> { Ok(&self.evicting) }
    fn keep_lower_window(&self, window: &Window) { window.kept.set(true); }
}
struct Pools { released: Vec<u16> }
impl Pools {
    fn observe(&self, _: &InitData) -> Result { Ok(()) }
    fn released(&self, id: u32, _: u64) -> bool { self.released.iter().any(|&slot| u32::from(slot) == id) }
}
struct RenderState { pools: Pools }
struct Registry { compute: Vec<Option<Entry>>, reserves: Vec<Box<OwnerReserve>>, render: RenderState }
impl Registry {
@@COMPUTE@@
@@RENDER@@
}
fn pages(evicting: bool) -> Pages { Pages { evicting: Cell::new(evicting), kept: Cell::new(false) } }
fn queue(qid: u8, candidate: bool, owner: Option<u64>) -> Option<Entry> {
    Some(Entry { queue: Some(Box::new(Queue { qid, candidate, owner, pages: pages(true), released: false })) })
}
fn reserve(owner: u64, claimed: bool) -> Box<OwnerReserve> {
    Box::new(OwnerReserve { owner, context: Context { claimed },
        spares: Reserve(RefCell::new(Spares { pages: vec![Some(pages(true)), Some(pages(false))] })) })
}
fn main() {
    let init = InitData;
    // Compute: 10 idle and unclaimed, 11 busy (bound or growing), 12 idle but its owner 2 has a
    // claimed command; owner 1's spares are free to go, owner 2's back its SUBMIT.
    let mut registry = Registry {
        compute: vec![queue(10, true, Some(1)), queue(11, false, Some(1)), queue(12, true, Some(2))],
        reserves: vec![reserve(1, false), reserve(2, true)],
        render: RenderState { pools: Pools { released: vec![130, 132] } },
    };
    let mut deferred = DeferredBatch { vacated: vec![], render: vec![] };
    assert_eq!(registry.evict_compute_windows(&init, &mut deferred).unwrap(), 1);
    let q = |i: usize| registry.compute[i].as_ref().unwrap().queue.as_ref().unwrap();
    assert!(q(0).released, "an idle unclaimed queue's evicted pool is released");
    assert!(!q(1).released && q(1).pages.kept.get(), "a busy queue keeps its pool's window");
    assert!(!q(2).released && q(2).pages.kept.get(),
        "the pool of an owner with compute claimed keeps its window");
    assert_eq!(deferred.vacated.len(), 1, "only an unclaimed owner's evicted spare is freed");
    let spares = registry.reserves[1].spares.lock();
    assert!(spares.pages.iter().flatten().all(|pages| !pages.window_evicting()) && spares.pages[0].is_some(),
        "a claimed owner's evicted spare is kept for its SUBMIT");
    drop(spares);
    assert!(registry.reserves[0].spares.lock().pages[0].is_none());

    // Render: 130 idle and released, 131 claimed, 132 released but claimed, 133 not released.
    let window = || Window { kept: Cell::new(false) };
    let holder = |slot, claims| Holder { slot, claims, armed: Cell::new(true) };
    let uat = Uat { evicting: vec![(window(), holder(130, 0)), (window(), holder(131, 1)),
                                   (window(), holder(132, 1)), (window(), holder(133, 0))] };
    registry.evict_render_windows(&init, &uat, &mut deferred).unwrap();
    assert_eq!(deferred.render, vec![130], "only an unclaimed pool with its release consumed is vacated");
    assert!(uat.evicting[1].0.kept.get() && uat.evicting[2].0.kept.get(), "a claimed pool keeps its window");
    assert!(uat.evicting[3].1.armed.get() && !uat.evicting[3].0.kept.get(),
        "a pool whose release is pending waits for the next pass");
    println!("PASS eviction passes take only idle, unclaimed backing");
}
'''


def compiled(files):
    compute = item(files['g17/runtime.rs'], '    pub(super) fn evict_compute_windows(')
    compute = compute.replace('super::initdata::InitData', 'InitData').replace('super::freelist::', '')
    render = item(files['g17/runtime/render.rs'], '    pub(in crate::g17) fn evict_render_windows(')
    render = (render.replace('crate::g17::initdata::InitData', 'InitData').replace('crate::mmu::Uat', 'Uat')
              .replace('super::DeferredBatch', 'DeferredBatch').replace('pub(in crate::g17) ', ''))
    source = FIXTURE.replace('@@COMPUTE@@', compute.replace('pub(super) ', '')).replace('@@RENDER@@', render)
    with tempfile.TemporaryDirectory(prefix='g17-lower-evict-') as tmp:
        path = Path(tmp) / 'evict.rs'
        path.write_text(source)
        build = subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-Awarnings', str(path),
                                '-o', str(path.with_suffix(''))], capture_output=True, text=True)
        if build.returncode != 0:
            return [f'FAIL line 0: compiled eviction passes do not build:\n{build.stderr}']
        run = subprocess.run([str(path.with_suffix(''))], capture_output=True, text=True, timeout=30)
        if run.returncode != 0:
            return [f'FAIL line 0: compiled eviction passes: {run.stderr.strip()}']
        print(run.stdout.strip())
    return []


def structure(files):
    code = {name: strip(text) for name, text in files.items()}
    mmu, freelist = code['mmu.rs'], code['g17/freelist.rs']
    place = item(mmu, '    pub(crate) fn place(&self)')
    counted, refused = place.find('self.0.placed.fetch_add(1, Ordering::SeqCst)'), place.find('if self.0.closed()')
    evict_for = item(mmu, '    fn evict_for(')
    live = item(code['g17/context.rs'], '    pub(crate) fn live_render_window(')
    held, checked = live.find('claim.hold_window(&window)'), live.find('window.live()')
    provision = item(code['g17/runtime/render/prepare.rs'], '    pub(in crate::g17::runtime) fn provision_render_pool(')
    armed, placed = provision.find('!pool.vacant()) {\n            return Ok(claim);'), provision.find('self.place_lower(')
    lease = provision.find('self.enter_preparation(true)?')
    pool_drop = item(freelist, 'impl Drop for RenderPool {')
    checks = {
        'a placement refuses a window a scan took, after counting itself':
            0 <= counted < refused and 'return Err(EAGAIN);' in place[refused:],
        'the scan takes no pinned window':
            'self.pins.load(Ordering::Acquire) == 0' in item(mmu, '    fn evictable(&self)')
            and 'if node.evictable() {' in evict_for,
        'a render claim pins its context\'s window':
            'window: window.map(Window::pin)' in item(freelist, '    pub(crate) fn claim(self: &Arc<Self>'),
        'a window is held before it is checked live':
            0 <= held < checked and live.count('window.live()') == 1,
        'an armed pool is used where it is': 0 <= armed < placed,
        'the window is placed before the preparation lease': 0 <= placed < lease,
        'the storage is named to eviction passes at each install':
            'fresh.hold(Some(RenderHolder {' in item(freelist, '    fn install(&self'),
        'a vacated backing no longer names its storage':
            'vacated.hold(None);' in item(freelist, '    fn vacate(self: &Arc<Self>)'),
        'a dropped pool forgets its storage': 'backing.hold(None);' in pool_drop,
    }
    return [f'FAIL line 0: {name}' for name, ok in checks.items() if not ok]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()
    failures = structure(sources(args.mutation)) + compiled(sources(args.mutation))
    for f in failures:
        print(f)
    if failures:
        sys.exit(1)
    print('ok: evictions take only idle windows, and owners give up only unclaimed backing')


if __name__ == '__main__':
    main()
