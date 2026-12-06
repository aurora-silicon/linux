#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Capacity waits reclaim idle compute pools, never another client's render pool.

Each render pool places its backing in its own window of lower VA, so giving
an idle render pool back frees nothing another client could use: neither
capacity wait reclaims render pools. Compute pools still give their windows
back with their pages, so both waits keep #4512's compute-pool reclaim:

- both hand the reclaim a batch with room for vacated compute pools
  (`DeferredBatch::reclaim()`), wake channel waiters, and count only backing
  that is freed as progress;
- compiled: the production `observe_pool_releases()` collects a consumed
  release into such a batch, and the production `wait_channels()` retries at
  once when the reclaim freed backing and sleeps otherwise.

Negative controls reclaim-zero-vacated and sleep-after-reclaim must fail.
"""
from pathlib import Path
import os
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'


def item(source, signature):
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def callers():
    """Both capacity waits give the reclaim a batch with room for vacated compute pools, reclaim
    no render pool, wake waiters and retry at once only when backing was freed."""
    runtime = (ROOT / 'runtime.rs').read_text()
    submit = (ROOT / 'runtime/render/submit.rs').read_text()
    room = item(runtime, '    fn reclaim() -> Result<Self>')
    assert 'batch.vacated = KVVec::with_capacity(QIDS' in room, room
    for text, signature in [(runtime, '    fn reclaim_capacity('), (submit, '    fn reclaim_render_capacity(')]:
        body = item(text, signature)
        assert 'reclaim_idle_render_pools(' not in body and 'lower_window_short(' not in body, signature
        assert 'DeferredBatch::reclaim()?' in body and 'DeferredBatch::publication()' not in body, signature
        assert 'observe_pool_releases(' in body and 'vacate_idle_pools(' in body, signature
        assert 'vacated.frees_backing()' in body, signature
        assert 'self.shared.channels.notify()' in body, signature
    assert 'self.vacated.len() < self.vacated.capacity()' in item(runtime, '    pub(super) fn vacated_room('), 'vacated room rule'
    wait = item(runtime, '    fn wait_channels(')
    assert 'if self.reclaim_capacity(' in wait and 'return Ok(());' in wait, wait
    print('PASS both capacity waits give the reclaim a batch with room for vacated compute pools, '
          'reclaim no render pool, and retry immediately only when backing is freed')


def reclaim_flow_fixture():
    runtime = (ROOT / 'runtime.rs').read_text()
    wait = item(runtime, '    fn wait_channels(')
    observe = item(runtime, '    pub(super) fn observe_pool_releases(').replace('pub(super) ', '')
    return r'''
#![allow(dead_code, unused_imports, unused_variables, unused_mut)]
use std::sync::{Mutex, atomic::{AtomicBool, AtomicUsize, Ordering}};
type Result<T=()> = std::result::Result<T, i32>;
const QIDS: usize = 128;
mod super_mod {
    pub mod initdata {
        use std::sync::atomic::AtomicU32;
        pub struct InitData { pub consumer: AtomicU32, pub producer: AtomicU32 }
        impl InitData {
            pub fn control_consumer(&self) -> crate::Result<&AtomicU32> { Ok(&self.consumer) }
            pub fn control_producer(&self) -> crate::Result<&AtomicU32> { Ok(&self.producer) }
        }
    }
    pub mod channel {
        pub fn observe_control(_consumer: u32, _producer: u32) {}
    }
}
fn fence(_: Ordering) {}
struct ComputeQueue { vacated: bool }
impl ComputeQueue {
    fn observe_vacancy(&mut self, _c: u32, _p: u32) -> Result<Option<u32>> {
        if self.vacated { self.vacated = false; Ok(Some(1)) } else { Ok(None) }
    }
}
struct ComputeEntry { queue: Option<Box<ComputeQueue>> }
struct Registry { compute: Vec<Option<ComputeEntry>>, reserves: () }
// What a vacated pool gives back goes to its owner's reserve; nothing is kept here.
fn keep_backing<R, V>(_: R, _: V) {}
struct DeferredBatch { vacated: Vec<u32>, vacated_cap: usize }
impl DeferredBatch {
    fn new(vacated_cap: usize) -> Self { Self { vacated: Vec::with_capacity(vacated_cap), vacated_cap } }
    fn vacated_room(&self) -> bool { self.vacated.len() < self.vacated_cap }
    fn defer_vacated(&mut self, v: u32) { assert!(self.vacated_room()); self.vacated.push(v); }
}
impl Registry {
''' + observe.replace('super::', 'super_mod::') + r'''
}
struct Shared {
    channels: (),
    reclaim_freed: AtomicBool,
    wait_calls: AtomicUsize,
}
struct Admission<'a>(&'a ());
struct Backend { shared: Shared }
impl Backend {
    fn reclaim_capacity(&self, _admission: &Admission<'_>, _reclaim_backing: bool) -> Result<bool> {
        Ok(self.shared.reclaim_freed.load(Ordering::Acquire))
    }
    fn wait_release(&self, _domain: &(), _observed: u64, _admission: &Admission<'_>) -> Result {
        self.shared.wait_calls.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
''' + wait + r'''
}
fn main() {
    // DeferredBatch::reclaim() must provide vacated room for observe_pool_releases().
    let init = super_mod::initdata::InitData { consumer: 1.into(), producer: 1.into() };
    let mut reg = Registry { compute: vec![Some(ComputeEntry { queue: Some(Box::new(ComputeQueue { vacated: true })) })], reserves: () };
    let mut batch = DeferredBatch::new(QIDS);
    let freed = reg.observe_pool_releases(&init, &mut batch).unwrap();
    assert_eq!(freed, 1, "reclaim batch must observe and collect vacated compute pools");
    assert_eq!(batch.vacated.len(), 1, "reclaim batch must defer vacated compute pools");

    // wait_channels must retry immediately when reclaim_capacity freed backing.
    let admission = Admission(&());
    let b = Backend { shared: Shared { channels: (), reclaim_freed: AtomicBool::new(true), wait_calls: AtomicUsize::new(0) } };
    b.wait_channels(0, &admission, true).unwrap();
    assert_eq!(b.shared.wait_calls.load(Ordering::SeqCst), 0, "must retry immediately when reclaim freed backing");
    b.shared.reclaim_freed.store(false, Ordering::Release);
    b.wait_channels(0, &admission, true).unwrap();
    assert_eq!(b.shared.wait_calls.load(Ordering::SeqCst), 1, "must wait when reclaim freed nothing");
    println!("PASS vacated compute pool reclaim, and immediate retry in wait_channels");
}
'''


def main():
    callers()
    flow = reclaim_flow_fixture()
    flow_mutations = [
        ('flow-fixed', flow, None),
        ('reclaim-zero-vacated', flow.replace('DeferredBatch::new(QIDS)', 'DeferredBatch::new(0)'),
         'reclaim batch must observe and collect vacated compute pools'),
        ('sleep-after-reclaim',
         flow.replace('if self.reclaim_capacity(admission, reclaim_backing)? {\n            return Ok(());\n        }',
                      'let _ = self.reclaim_capacity(admission, reclaim_backing)?;'),
         'must retry immediately when reclaim freed backing'),
    ]
    with tempfile.TemporaryDirectory(prefix='g17-shared-pools-') as tmp:
        for name, code, expected_err in flow_mutations:
            if expected_err is not None:
                assert code != flow, f'mutation {name} had no effect'
            path = Path(tmp) / (name + '.rs')
            binary = path.with_suffix('')
            path.write_text(code)
            subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', str(path), '-o', str(binary)], check=True)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            if expected_err is None:
                assert result.returncode == 0, result.stderr
                print(result.stdout.strip())
            else:
                assert result.returncode != 0 and expected_err in result.stderr, result.stderr
                print('PASS negative control:', name)


if __name__ == '__main__':
    main()
