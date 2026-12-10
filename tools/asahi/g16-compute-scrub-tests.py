#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Compile the G16 compute unit scrub with host mocks and check what a clean reuse clears.

A compute dispatch that a render preempts leaves its saved state in the unit's preemption
buffer and context store. The unit is handed out again round-robin, and a clean same-VM
reuse must not hand that saved state to the next dispatch: the firmware restores from it
and the shader cores read from stale or null bases.

`ComputeUnit::scrub` (g16/slots.rs) is copied from the tree and run against mock objects
filled with a marker. A clean reuse (`full == false`) must zero the timestamp pair, the
preemption buffer and the context store; a full scrub must zero every scratch area. The
test also checks that unit reuse still goes through `scrub` (g16/slots.rs).

--root reads another tree (main before this change keeps the saved state and fails).
--mutation runs a mutant that must fail.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
MUTATIONS = {
    'keep-context-store': ('self.context_store.fill(0, 0, 0x40000)?;\n', ''),
    'keep-preempt': ('self.preempt.fill(0, 0, 0x4000)?;\n', ''),
}


def item(source, signature):
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', type=Path, default=ROOT)
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()

    slots = (args.root / 'drivers/gpu/drm/asahi/g16/slots.rs').read_text()
    assert 'unit.scrub(full)' in slots, 'g16/slots.rs no longer reuses compute units through scrub'
    scrub = item(slots, '    fn scrub(&self, full: bool) -> Result {')
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert old in scrub, f'mutation site changed: {args.mutation}'
        scrub = scrub.replace(old, new, 1)

    src = r'''
#![allow(dead_code)]
use std::cell::RefCell;
type Result<T = ()> = std::result::Result<T, i32>;
const EINVAL: i32 = -22;
struct Obj(RefCell<Vec<u8>>);
impl Obj {
    fn new(len: usize) -> Self { Obj(RefCell::new(vec![0xa5; len])) }
    fn fill(&self, offset: usize, value: u8, len: usize) -> Result {
        let mut b = self.0.borrow_mut();
        if offset + len > b.len() { return Err(EINVAL); }
        b[offset..offset + len].fill(value);
        Ok(())
    }
    fn clear(&self) -> bool { self.0.borrow().iter().all(|&b| b == 0) }
}
struct Unit { its: Obj, seq: Obj, aux: Obj, context_store: Obj, preempt: Obj }
impl Unit {
    fn new() -> Self {
        Unit { its: Obj::new(16), seq: Obj::new(0x300), aux: Obj::new(0x4000),
               context_store: Obj::new(0x40000), preempt: Obj::new(0x4000) }
    }
''' + scrub + r'''
}
fn main() {
    let u = Unit::new();
    u.scrub(false).unwrap();
    assert!(u.its.clear(), "clean reuse must zero the timestamp pair");
    assert!(u.preempt.clear(), "clean reuse must zero the preemption buffer");
    assert!(u.context_store.clear(), "clean reuse must zero the context store");
    let u = Unit::new();
    u.scrub(true).unwrap();
    for (name, o) in [("its", &u.its), ("seq", &u.seq), ("aux", &u.aux),
                      ("context_store", &u.context_store), ("preempt", &u.preempt)] {
        assert!(o.clear(), "full scrub must zero {name}");
    }
    println!("ok: g16 compute scrub");
}
'''
    with tempfile.TemporaryDirectory() as td:
        path = Path(td) / 'test.rs'
        exe = Path(td) / 'test'
        path.write_text(src)
        subprocess.run(['rustc', '--edition=2021', '-O', str(path), '-o', str(exe)], check=True)
        return subprocess.run([str(exe)]).returncode


if __name__ == '__main__':
    sys.exit(main())
