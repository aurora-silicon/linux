#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the page-table link snapshot and restore of a hibernation, actual bodies, on model memory.

The harness compiles from drivers/gpu/drm/asahi/pgtable.rs the ReservedTables lookup, with_table(),
snapshot_reserved_links() and restore_reserved_links(). They run on a root and an L2 table in model
memory, either in a reserved region or in RAM the model page allocator knows.

What it shows:
- the links to the driver's own tables come back into the tables a cold boot built again;
- an L2 table outside the reserved regions is refused with EIO by both, although it is RAM with a
  struct page, and restore writes neither to that page nor to the root;
- a page table without reserved regions is refused with EINVAL by both, and restore writes nothing;
- a slot that holds another value fails the restore before anything is written.

Not shown: kernel or GPU execution, cache maintenance, or what the firmware builds.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/pgtable.rs'

CONFINE = '        reserved.confine(l2_phys)?;\n'
# What takes the regions as given, and the same body for a page table that may have none.
UNRESERVED = (
    ('self.reserved.as_deref().ok_or(EINVAL)?;', 'self.reserved.as_deref();'),
    (CONFINE, '        if let Some(reserved) = reserved {\n            reserved.confine(l2_phys)?;\n        }\n'),
)
SIGNATURES = {
    'snapshot': 'pub(crate) fn snapshot_reserved_links(',
    'restore': 'pub(crate) fn restore_reserved_links(',
}
MUTATIONS = ('snapshot-unconfined', 'restore-unconfined', 'snapshot-unreserved', 'restore-unreserved', 'confine-any',
             'write-before-check')


def item(source, signature):
    start = source.index(signature)
    opening = source.index('{', start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def change(body, old, new):
    if body.count(old) != 1:
        raise SystemExit(f'mutation target found {body.count(old)} times: {old!r}')
    return body.replace(old, new)


PRELUDE = r'''
#![allow(dead_code, unused_unsafe)]
use std::cell::RefCell;
use std::collections::HashMap;
use std::mem::size_of;
use std::sync::atomic::{AtomicU64, Ordering};
type Error = i32;
type Result<T = (), E = Error> = std::result::Result<T, E>;
const EIO: Error = -5;
const EINVAL: Error = -22;
type PhysicalAddr = u64;
const GFP_KERNEL: u32 = 1;
const UAT_PGBIT: usize = 14;
const UAT_PGSZ: usize = 1 << UAT_PGBIT;
const UAT_PGMSK: usize = UAT_PGSZ - 1;
type Pte = AtomicU64;
const UAT_NPTE: usize = UAT_PGSZ / size_of::<Pte>();
const PTE_TYPE_BITS: u64 = 3;
const PTE_TYPE_LEAF_TABLE: u64 = 3;
fn clean_poc(_: *const u8, _: usize) {}
fn poc_barrier() {}
mod mem { pub fn sync() {} pub fn tlbi_all() {} }
struct KVec<T>(Vec<T>);
impl<T: PartialEq> KVec<T> {
    fn new() -> Self { Self(Vec::new()) }
    fn push(&mut self, v: T, _: u32) -> Result { self.0.push(v); Ok(()) }
    fn contains(&self, v: &T) -> bool { self.0.contains(v) }
}
impl<T> std::ops::Deref for KVec<T> { type Target = [T]; fn deref(&self) -> &[T] { &self.0 } }
#[repr(C, align(16384))]
struct Frame([u8; UAT_PGSZ]);
fn frame() -> Box<Frame> { Box::new(Frame([0; UAT_PGSZ])) }
/// One page of a reserved region.
struct Mem(RefCell<Box<Frame>>);
impl Mem {
    fn ptr(&self) -> *mut u8 { self.0.borrow_mut().0.as_mut_ptr() }
    fn size(&self) -> usize { UAT_PGSZ }
}
thread_local! {
    /// RAM with a struct page.
    static RAM: RefCell<HashMap<u64, Box<Frame>>> = Default::default();
}
struct Page(u64);
impl Page {
    unsafe fn borrow_phys(phys: &u64) -> Option<Page> {
        RAM.with(|r| r.borrow().contains_key(phys)).then_some(Page(*phys))
    }
    unsafe fn borrow_phys_unchecked(phys: &u64) -> Page { Page(*phys) }
    fn with_pointer_into_page<T>(&self, offset: usize, len: usize,
                                 f: impl FnOnce(*mut u8) -> Result<T>) -> Result<T> {
        assert!(offset + len <= UAT_PGSZ);
        let p = RAM.with(|r| r.borrow_mut().get_mut(&self.0).expect("RAM page").0.as_mut_ptr());
        f(unsafe { p.add(offset) })
    }
}
struct ReservedTables { regions: KVec<Mem>, starts: KVec<PhysicalAddr> }
struct ReservedLinkSnapshot { l1_entries: KVec<(usize, u64)>, l2_entries: KVec<(usize, u64)> }
struct UatPageTable {
    ttb: PhysicalAddr,
    oas_mask: u64,
    reserved: Option<Box<ReservedTables>>,
    driver_tables: Option<KVec<PhysicalAddr>>,
}
'''

MAIN = r'''
const ROOT: u64 = 0x100_0000_0000;
const L2: u64 = ROOT + UAT_PGSZ as u64;
const RAM_L2: u64 = 0x8_0000_0000;
const OWN: [u64; 2] = [0x9_0000_0000, 0x9_0000_4000];
const KERN: usize = 2;
const TABLE: u64 = PTE_TYPE_LEAF_TABLE;

impl UatPageTable {
    fn cleans_poc(&self) -> bool { true }
    fn pte(&self, table: u64, idx: usize) -> &AtomicU64 {
        let base = match self.reserved.as_deref().and_then(|r| r.lookup(table)) {
            Some(p) => p,
            None => RAM.with(|r| r.borrow_mut().get_mut(&table).unwrap().0.as_mut_ptr()),
        };
        unsafe { &*base.cast::<AtomicU64>().add(idx) }
    }
    fn get(&self, table: u64, idx: usize) -> u64 { self.pte(table, idx).load(Ordering::Relaxed) }
    fn set(&self, table: u64, idx: usize, v: u64) { self.pte(table, idx).store(v, Ordering::Relaxed) }
    /// What a boot of the firmware leaves: a root that names the kernel window's L2 table.
    fn cold_boot(&self, l2: u64) {
        for idx in 0..UAT_NPTE { self.set(ROOT, idx, 0); self.set(l2, idx, 0); }
        self.set(ROOT, KERN, l2 | TABLE);
        self.set(l2, 0, 0xa_0000_0000 | TABLE);
    }
    /// The links the driver adds.
    fn link(&self, l2: u64) {
        self.set(ROOT, KERN + 3, OWN[0] | TABLE);
        self.set(l2, 7, OWN[1] | TABLE);
    }
}

fn table(reserved: bool) -> UatPageTable {
    RAM.with(|r| {
        let mut r = r.borrow_mut();
        r.clear();
        r.insert(RAM_L2, frame());
        if !reserved { r.insert(ROOT, frame()); r.insert(L2, frame()); }
    });
    let regions = || Box::new(ReservedTables {
        regions: KVec(vec![Mem(RefCell::new(frame())), Mem(RefCell::new(frame()))]),
        starts: KVec(vec![ROOT, L2]),
    });
    UatPageTable {
        ttb: ROOT,
        oas_mask: (1 << 42) - 1,
        reserved: reserved.then(regions),
        driver_tables: Some(KVec(OWN.to_vec())),
    }
}

fn main() {
    let t = table(true);
    t.cold_boot(L2);
    t.link(L2);
    let snap = t.snapshot_reserved_links(KERN).expect("snapshot");
    assert_eq!((snap.l1_entries.len(), snap.l2_entries.len()), (1, 1));
    t.cold_boot(L2);
    assert_eq!(t.restore_reserved_links(KERN, &snap), Ok(2));
    assert_eq!(t.get(ROOT, KERN + 3), OWN[0] | TABLE);
    assert_eq!(t.get(L2, 7), OWN[1] | TABLE);
    assert_eq!(t.restore_reserved_links(KERN, &snap), Ok(0), "the same links again");
    println!("PASS links come back");

    for l2 in [L2, RAM_L2] {
        let t = table(false);
        t.cold_boot(l2);
        t.link(l2);
        assert!(matches!(t.snapshot_reserved_links(KERN), Err(EINVAL)), "snapshot without regions");
        t.cold_boot(l2);
        assert_eq!(t.restore_reserved_links(KERN, &snap), Err(EINVAL), "restore without regions");
        assert_eq!((t.get(ROOT, KERN + 3), t.get(l2, 7)), (0, 0), "wrote without regions");
    }
    println!("PASS a page table without reserved regions is refused");

    let t = table(true);
    t.cold_boot(RAM_L2);
    t.link(RAM_L2);
    assert!(matches!(t.snapshot_reserved_links(KERN), Err(EIO)), "snapshot of a table in RAM");
    println!("PASS snapshot refuses an L2 table outside the regions");

    let t = table(true);
    t.cold_boot(L2);
    t.link(L2);
    let snap = t.snapshot_reserved_links(KERN).expect("snapshot");
    t.cold_boot(RAM_L2);
    assert_eq!(t.restore_reserved_links(KERN, &snap), Err(EIO), "restore into a table in RAM");
    assert_eq!(t.get(RAM_L2, 7), 0, "wrote into RAM the firmware named");
    assert_eq!(t.get(ROOT, KERN + 3), 0, "wrote the root of a refused restore");
    println!("PASS restore refuses an L2 table outside the regions");

    t.cold_boot(L2);
    t.set(L2, 7, 0xb_0000_0000 | TABLE);
    assert_eq!(t.restore_reserved_links(KERN, &snap), Err(EIO), "a taken slot");
    assert_eq!(t.get(L2, 7), 0xb_0000_0000 | TABLE);
    assert_eq!(t.get(ROOT, KERN + 3), 0, "wrote the root of a refused restore");
    println!("PASS a taken slot stops the restore");
}
'''


def build(mutation):
    source = SOURCE.read_text()
    bodies = {name: item(source, sig) for name, sig in SIGNATURES.items()}
    reserved = [item(source, sig) for sig in ('fn lookup(&self, phys: PhysicalAddr)',
                                              'fn confine(&self, phys: PhysicalAddr)',
                                              'pub(crate) fn contains(&self, phys: PhysicalAddr)')]
    with_table = item(source, 'unsafe fn with_table<T>(')
    if mutation in ('snapshot-unconfined', 'restore-unconfined'):
        name = mutation.split('-')[0]
        bodies[name] = change(bodies[name], CONFINE, '')
    elif mutation in ('snapshot-unreserved', 'restore-unreserved'):
        name = mutation.split('-')[0]
        for old, new in UNRESERVED:
            bodies[name] = change(bodies[name], old, new)
        bodies[name] = bodies[name].replace('with_table(Some(reserved),', 'with_table(reserved,')
    elif mutation == 'confine-any':
        reserved[1] = change(reserved[1], 'self.contains(phys).then_some(phys).ok_or(EIO)', 'Ok(phys)')
    elif mutation == 'write-before-check':
        old = 'free_or_same(ptes, &snap.l2_entries)?;'
        bodies['restore'] = change(bodies['restore'], old, '')
    return '\n'.join([PRELUDE, 'impl ReservedTables {', *reserved, '}', with_table,
                      'impl UatPageTable {', *bodies.values(), '}', MAIN])


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        out = args.out or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        (out / 'links.rs').write_text(build(args.mutation))
        subprocess.run(['rustc', '--edition=2021', '-O', '-C', 'debug-assertions=on',
                        '-o', out / 'links', out / 'links.rs'], check=True)
        raise SystemExit(subprocess.run([out / 'links']).returncode)


if __name__ == '__main__':
    main()
