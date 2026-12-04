#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test: a compute pool given back for another VM is reused, cleared, by the re-arm.

With every compute QID taken, a client that needs a channel takes another VM's
idle one: the queue's pool is given back (`require_fresh_backing`), released to
the firmware (`vacate`) and, once the release is consumed (`observe_vacancy`),
re-armed for the new VM. This test compiles the production code of
drivers/gpu/drm/asahi/g17 against host stubs and checks that:

- a pool given back for another VM keeps its storage, with the last owner's
  client alias, as the queue's spare; every other vacate (warm cap, idle
  expiry, a recycled killed queue) frees its storage as before, and a second
  give-back never replaces a spare no re-arm took;
- the spare goes only to the owner the vacant queue is reserved for (or any
  owner while none is), and `Vacated::into_pages` destroys the old alias
  before it hands the storage on, even while the event worker still holds the
  rest of the vacated queue's backing;
- `Pages::reuse_for` moves the charge to the new client first (a refusal leaves
  the storage as it was) and then leaves the storage exactly as fresh backing
  is, for the M5 layout (directory, block list, blocks) and the G17P layout
  (page and run tables, blocks), whatever the last client left in it;
- structurally, `rearm_vacant()` takes the spare, drops its alias, checks its
  size and charge, and only then falls back to fresh backing, and the event
  worker frees spares no re-arm took once no compute admission waits or the
  lower window is under pressure.

Each mutation drops one part of this and must fail an assertion.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / 'drivers/gpu/drm/asahi/g17'


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def ordered_ok(source, *parts):
    at = -1
    for part in parts:
        idx = source.find(part, at + 1)
        if idx < 0:
            return False
        at = idx
    return True


# name -> [(file, old, new)]: each must apply exactly once.
MUTATIONS = {
    # Every vacate keeps its storage, not only a give-back for another VM.
    'keep-every-vacate': [('queue', 'if core::mem::take(&mut self.keep_backing) && self.spare.is_none() {',
                           'if core::mem::replace(&mut self.keep_backing, false) | true && self.spare.is_none() {')],
    # A second give-back replaces a spare no re-arm took (the first one leaks out of reach).
    'replace-spare': [('queue', 'if core::mem::take(&mut self.keep_backing) && self.spare.is_none() {',
                       'if core::mem::take(&mut self.keep_backing) {')],
    # The old alias goes to the event worker's batch, not with the spare to the re-arm.
    'alias-to-worker': [('queue', '            self.spare = Some(Vacated {\n                _alias: alias,\n',
                         '            let worker_alias = alias;\n            self.spare = Some(Vacated {\n                _alias: None,\n'),
                        ('queue', '            return Ok(Some(Vacated {\n                _alias: None,\n',
                         '            return Ok(Some(Vacated {\n                _alias: worker_alias,\n')],
    # The spare goes to whoever asks, even while the queue is reserved for another owner.
    'take-ignores-reservation': [('queue', 'if !self.can_rearm() || !self.rearm_open(owner) {', 'if !self.can_rearm() {')],
    # A killed queue's give-back flag survives its recycling.
    'recycle-keeps': [('queue', '        // The backing killed work used is freed, not kept for reuse.\n        self.keep_backing = false;\n', '')],
    # The clear skips the M5 blocks.
    'no-block-clear': [('freelist', 'self.backing.bytes_mut().get_mut(tables..).ok_or(EINVAL)?.fill(0);', 'let _ = tables;')],
    # The G17P tables are not written again after the clear.
    'neo-no-tables': [('freelist', '                self.backing.bytes_mut().fill(0);\n                self.repopulate()?;\n',
                       '                self.backing.bytes_mut().fill(0);\n')],
    # The storage is cleared before the charge moves: a refused client leaves it changed.
    'clear-before-charge': [('freelist', '        if let (Some(charge), Some(client)) = (self.charge.as_mut(), client) {\n'
                             '            charge.transfer(client)?;\n        }\n        self.reset_for_client()\n',
                             '        self.reset_for_client()?;\n'
                             '        if let (Some(charge), Some(client)) = (self.charge.as_mut(), client) {\n'
                             '            charge.transfer(client)?;\n        }\n        Ok(())\n')],
    # Structural: the re-arm reuses a spare of any size; it never reuses; spares stay forever.
    'reuse-any-size': [('runtime', '                .filter(|pages| pages.fits_capacity(required))\n', '')],
    'never-reuse': [('runtime', '                .and_then(compute::Vacated::into_pages)\n', '                .and_then(|_| None)\n')],
    'spares-stay': [('runtime', '                if let Some(spare) = queue.drop_spare() {\n',
                     '                if let Some(spare) = None {\n')],
}


def build(mutation=None):
    files = {
        'runtime': (G17 / 'runtime.rs').read_text(),
        'queue': (G17 / 'queue/compute.rs').read_text(),
        'freelist': (G17 / 'freelist.rs').read_text(),
        'pool': (G17 / 'fw/m5/pool.rs').read_text(),
        'tables': (G17 / 'fw/freelist.rs').read_text(),
    }
    for name, old, new in MUTATIONS.get(mutation, []):
        assert files[name].count(old) == 1, (mutation, old)
        files[name] = files[name].replace(old, new)
    runtime, queue, freelist, pool, tables = (files[k] for k in ('runtime', 'queue', 'freelist', 'pool', 'tables'))

    queue_fns = '\n'.join(item(queue, signature) for signature in [
        'pub(crate) fn reusable(&self)', 'pub(crate) fn can_rearm(&self)', 'pub(crate) fn rearm_open(',
        'pub(crate) fn reserve_rearm(', 'pub(crate) fn require_fresh_backing(', 'pub(crate) fn take_spare(',
        'pub(crate) fn drop_spare(', 'pub(crate) fn recycled_pending(', 'pub(crate) fn vacate_candidate(',
        'pub(crate) fn vacate(&mut self', 'pub(crate) fn observe_vacancy(', 'pub(crate) fn rearm(\n',
        'fn recycle_settled(',
    ]).replace('pub(crate) ', 'pub ').replace('crate::g17::initdata::InitData', 'InitData')
    vacated = item(queue, 'impl Vacated {')
    pages_fns = '\n'.join(item(freelist, signature) for signature in [
        'fn populate_m5(', 'fn reset_for_client(', 'pub(crate) fn reuse_for(', '    fn repopulate(&self)',
        'pub(crate) fn page_list_va(&self) -> u64 { self.backing',
    ]).replace('pub(crate) ', 'pub ').replace('use super::fw::m5::pool;', 'use crate::pool;')
    pool_fns = '\n'.join(['#[derive(Clone, Copy, Debug, PartialEq, Eq)]\n' + item(pool, 'pub(crate) struct PoolGeometry'),
                          '#[derive(Clone, Copy, Debug, PartialEq, Eq)]\npub(crate) enum PoolError { Geometry, Address, Buffer }',
                          item(pool, 'impl PoolGeometry {')] + [item(pool, signature) for signature in [
        'fn round_page(', 'fn private_range(', 'fn validate_blocks(', 'pub(crate) fn encode_directory(',
        'pub(crate) fn encode_freelist(']])
    for_each = item(tables, 'pub(crate) fn for_each_word(')
    assert 'pub(crate) enum PoolError { Geometry, Address, Buffer }' in pool

    rearm_vacant = item(runtime, 'fn rearm_vacant(')
    service = item(runtime, 'pub(in crate::g17) fn service_compute_pools(')
    structure = {
        'the re-arm takes the spare, drops its alias, checks it, then falls back to fresh backing': ordered_ok(
            rearm_vacant, 'firmware.queues.take_compute_spare(qid, self.owner)', 'let built = (|| -> Result<_> {',
            '.and_then(compute::Vacated::into_pages)', '.filter(|pages| pages.fits_capacity(required))',
            'pages.reuse_for(client).is_ok()', 'None => crate::g17::freelist::Pages::for_compute(alloc, required, client)?',
            'compute::DescriptorRing::new(alloc, objects)', 'let mut state = self.shared.state.lock();',
            'firmware.queues.rearm_compute(qid, pages, ring)'),
        'the event worker frees spares when no admission waits or the lower window is short': ordered_ok(
            service, 'self.queues.observe_pool_releases(&self.init, deferred)', 'super::freelist::lower_pressure()',
            '|| self.primary.state.shared.compute_demand.load(Ordering::Acquire) == 0',
            'if !deferred.vacated_room() {', 'if let Some(spare) = queue.drop_spare() {',
            'deferred.defer_vacated(spare);'),
        'only the give-back helpers keep storage': runtime.count('require_fresh_backing()') == 2
            and queue.count('self.keep_backing = true;') == 1,
    }
    checks = '\n'.join(f'    assert!({str(ok).lower()}, "structure: {name}");' for name, ok in structure.items())
    return (TEMPLATE.replace('@@QUEUE@@', queue_fns).replace('@@VACATED@@', vacated)
            .replace('@@PAGES@@', pages_fns).replace('@@POOL@@', pool_fns).replace('@@FOR_EACH@@', for_each)
            .replace('@@STRUCTURE@@', checks))


TEMPLATE = r'''
#![allow(dead_code, unused_variables, unused_mut, unused_imports, unreachable_code, unused_assignments)]
use std::cell::RefCell;
use std::sync::Arc;
use std::sync::atomic::{fence, AtomicU32, AtomicUsize, Ordering};

const EIO: i32 = -5;
const EAGAIN: i32 = -11;
const ENOMEM: i32 = -12;
const EBUSY: i32 = -16;
const EINVAL: i32 = -22;
const EOVERFLOW: i32 = -75;
type Result<T = ()> = std::result::Result<T, i32>;
const GFP_KERNEL: () = ();
struct KVec<T>(Vec<T>);
impl<T> KVec<T> {
    fn with_capacity(n: usize, _: ()) -> Result<Self> { Ok(Self(Vec::with_capacity(n))) }
    fn push(&mut self, value: T, _: ()) -> Result { self.0.push(value); Ok(()) }
}
impl<T> std::ops::Deref for KVec<T> { type Target = Vec<T>; fn deref(&self) -> &Vec<T> { &self.0 } }

fn now_ns() -> u64 { 5_000_000_000 }

// Destruction order of client aliases, for the isolation checks.
thread_local!(static DROPPED: RefCell<Vec<u32>> = RefCell::new(Vec::new()));
fn dropped(id: u32) -> bool { DROPPED.with(|log| log.borrow().contains(&id)) }

/// A client view of pool storage; its destruction is logged.
#[derive(Debug)]
pub struct Alias(u32);
impl Drop for Alias { fn drop(&mut self) { DROPPED.with(|log| log.borrow_mut().push(self.0)); } }
mod mmu { pub type KernelMapping = super::Alias; }

// ---- G17P tables (fw/freelist.rs, fw/initdata.rs values) ----
const PAGE_LIST_SIZE: usize = 0x20_0000;
const RUN_LIST_SIZE: usize = 0x1_0000;
const TABLE_SIZE: usize = PAGE_LIST_SIZE + RUN_LIST_SIZE;
const FREE_LIST_BLOCK_PAGES: u32 = 0x100;
const FREE_LIST_BLOCK_SIZE: usize = 0x100 * 0x4000;
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum RunLayout { Render, Compute }
impl RunLayout { const fn words(self) -> usize { match self { Self::Render => 8, Self::Compute => 1 } } }
struct FreeListRunSlot { run: u64 }
impl FreeListRunSlot { fn new(address: u64) -> Self { Self { run: address | (1 << 63) } } }
struct PoolTables;
impl PoolTables {
@@FOR_EACH@@
}

// ---- M5 pool encoding (fw/m5/pool.rs) ----
mod pool {
    use std::sync::atomic::Ordering;
    const GPU_PAGE: usize = 0x4000;
    const PRIVATE_TOP: u64 = 1 << 42;
    const RING_MAX_PAGES: u64 = 0x3ff800;
    const BLOCK_BYTES: usize = 0x20_0000;
    static POOL_BYTES: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(1 << 24);
    pub fn render_block_bytes() -> usize { 0x10000 }
    pub fn j813_pools() -> bool { false }
@@POOL@@
}
use pool::PoolGeometry;

// ---- Charges and clients (memacct.rs) ----
mod memacct { pub struct Client { pub id: u32, pub refuses: bool } }
pub struct Charge { client: u32 }
impl Charge {
    fn transfer(&mut self, to: &Arc<memacct::Client>) -> Result {
        if to.refuses { return Err(ENOMEM); }
        self.client = to.id;
        Ok(())
    }
}

// ---- Storage (freelist.rs Pages over a host buffer) ----
pub struct Backing { bytes: Vec<u8>, va: u64 }
impl Backing {
    fn bytes_mut(&mut self) -> &mut [u8] { &mut self.bytes }
    fn gpu_va(&self) -> u64 { self.va }
    fn pointer(&self, offset: usize, length: usize) -> Result<*mut u8> {
        if offset.checked_add(length).ok_or(EINVAL)? > self.bytes.len() { return Err(EINVAL); }
        Ok(unsafe { (self.bytes.as_ptr() as *mut u8).add(offset) })
    }
}
#[derive(Clone, Copy, Debug)]
enum PageLayout { Neo { blocks: usize, runs: RunLayout }, M5(PoolGeometry) }
pub struct Pages { backing: Backing, layout: PageLayout, charge: Option<Charge>, cap: u32 }
impl Pages {
@@PAGES@@
    fn fits_capacity(&self, required: ComputeCapacity) -> bool { self.cap >= required.0 }
}
mod g17 {
    pub fn now_ns() -> u64 { super::now_ns() }
    pub mod freelist {
        pub use crate::Pages;
        /// The firmware consumed every control record up to `consumer`.
        pub fn control_consumed(consumer: u32, _producer: u32, cursor: u32) -> crate::Result<bool> { Ok(consumer >= cursor) }
    }
}

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct ComputeCapacity(u32);
pub struct DescriptorRing;
#[derive(Debug, PartialEq)]
pub struct PoolDescriptor(u16);
pub struct InitData { control_cursor: std::cell::Cell<u32> }
pub struct FreeListRelease;
enum ControlRecord { FreeListRelease(FreeListRelease) }
struct Rings;
impl Rings {
    fn publish_control(init: &InitData, _: &ControlRecord) -> Result<u32> {
        let cursor = init.control_cursor.get() + 1;
        init.control_cursor.set(cursor);
        Ok(cursor)
    }
}

pub struct Vacated {
    _alias: Option<mmu::KernelMapping>,
    _pages: Option<crate::g17::freelist::Pages>,
    _descriptors: Option<mmu::KernelMapping>,
    _ring: Option<DescriptorRing>,
}
@@VACATED@@

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum PoolPhase { Populated, ReleaseSent(u32), Vacant }
pub struct Fifo { len: usize }
pub struct SourceHint;
impl SourceHint { fn has_readers(&self, count: &AtomicU32) -> bool { count.load(Ordering::Acquire) != 0 } }
pub struct Graph { ring: Option<DescriptorRing> }
impl Graph {
    fn rearm_ring(&mut self, ring: DescriptorRing) -> Option<DescriptorRing> { self.ring.replace(ring) }
    fn vacate_ring(&mut self) -> Option<DescriptorRing> { self.ring.take() }
    fn reset_items(&mut self) -> Result { Ok(()) }
}
pub struct Kick;
impl Kick { fn clear_parent_after_recovery(&mut self) {} }
pub struct Binding { pool_alias: Option<mmu::KernelMapping>, descriptors: Option<mmu::KernelMapping> }
pub struct Pool { id: u16, client_vm: u32, pages: Option<Pages> }
impl Pool {
    fn populated(&self) -> bool { self.pages.is_some() }
    fn take_pages(&mut self) -> Option<Pages> { self.client_vm = 0; self.pages.take() }
    fn rearm(&mut self, pages: Pages) -> Result { if self.pages.is_some() { return Err(EBUSY); } self.pages = Some(pages); Ok(()) }
    fn descriptor(&self) -> Result<PoolDescriptor> { Ok(PoolDescriptor(self.id)) }
    fn release_record(&self, _generation: u64) -> FreeListRelease { FreeListRelease }
}

/// The pool give-back state of one physical compute queue, with the production field names.
pub struct Queue {
    growing: bool, channel_error: bool, installed: bool, configuration: Option<()>,
    pool_phase: PoolPhase, needs_fresh_backing: bool, keep_backing: bool, spare: Option<Vacated>,
    exit: Option<()>, owner: Option<u64>, released: bool, retirement_ready: bool, quarantined: bool,
    active: Fifo, replays: Fifo, previous: Option<()>, source_hint: SourceHint, source_readers: AtomicU32,
    rearm_for: Option<u64>, pool: Pool, graph: Graph, binding: Option<Binding>, release_sent_ns: Option<u64>,
    free_list_generation: u64, released_at: u64,
    config_cache: Option<()>, quarantine_error: Option<i32>, timed_out_at: u64, failure_status_pending: bool,
    retired_by_teardown: bool, spared_quarantine: bool, spared_deferred: bool, retire_pending: bool,
    awaiting_witness: bool, fault_stamp: Option<u32>, retirement_proved: bool, replay_retirement: bool,
    replay_error: Option<i32>, replay_prepared: bool, submitted: u32, kick: Kick,
}
impl Queue {
@@QUEUE@@
    fn clear_owner(&mut self, stamp: bool) { self.owner = None; if stamp { self.released_at = now_ns(); } }
    // The pool-reuse fixture does not publish a firmware kill.
    fn kill_unfinished(&self) -> bool { false }
}

/// G17P-sized storage at `va`, filled with what its last client left there.
fn neo_pages(va: u64, cap: u32, client: u32) -> Pages {
    let blocks = 2;
    Pages { backing: Backing { bytes: vec![0xa5; TABLE_SIZE + blocks * FREE_LIST_BLOCK_SIZE], va },
            layout: PageLayout::Neo { blocks, runs: RunLayout::Compute }, charge: Some(Charge { client }), cap }
}
fn m5_geometry() -> PoolGeometry { PoolGeometry::g17s_render(3, 4096).unwrap() }
fn m5_pages(va: u64, cap: u32, client: u32) -> Pages {
    let g = m5_geometry();
    let size = g.directory_bytes + g.freelist_bytes + g.blocks * g.block_bytes();
    Pages { backing: Backing { bytes: vec![0xa5; size], va }, layout: PageLayout::M5(g), charge: Some(Charge { client }), cap }
}

/// An idle queue whose owner released it; its pool's storage `pages` has the client view `alias`.
fn released(pages: Pages, alias: u32) -> Queue {
    Queue {
        growing: false, channel_error: false, installed: true, configuration: None,
        pool_phase: PoolPhase::Populated, needs_fresh_backing: false, keep_backing: false, spare: None,
        exit: None, owner: None, released: true, retirement_ready: true, quarantined: false,
        active: Fifo { len: 0 }, replays: Fifo { len: 0 }, previous: None, source_hint: SourceHint,
        source_readers: AtomicU32::new(0), rearm_for: None, pool: Pool { id: 9, client_vm: 100, pages: Some(pages) },
        graph: Graph { ring: Some(DescriptorRing) },
        binding: Some(Binding { pool_alias: Some(Alias(alias)), descriptors: Some(Alias(alias + 1000)) }),
        release_sent_ns: None, free_list_generation: 1, released_at: 0,
        config_cache: None, quarantine_error: None, timed_out_at: 0, failure_status_pending: false,
        retired_by_teardown: false, spared_quarantine: false, spared_deferred: false, retire_pending: false,
        awaiting_witness: false, fault_stamp: None, retirement_proved: false, replay_retirement: false,
        replay_error: None, replay_prepared: false, submitted: 0, kick: Kick,
    }
}

/// The event worker's release pass: publish the release, the firmware consumes it, observe.
fn release(queue: &mut Queue, init: &InitData) -> Vacated {
    assert!(queue.vacate_candidate(), "the idle pool can be released");
    queue.vacate(init).unwrap();
    assert!(queue.observe_vacancy(0, 0).unwrap().is_none(), "nothing before the firmware consumed the release");
    let consumed = init.control_cursor.get();
    let vacated = queue.observe_vacancy(consumed, consumed).unwrap().expect("the consumed release vacates");
    assert_eq!(queue.pool_phase, PoolPhase::Vacant);
    vacated
}

/// What fresh backing of this layout holds before any client used it.
fn fresh_bytes(layout: PageLayout, size: usize, va: u64) -> Vec<u8> {
    let mut fresh = Pages { backing: Backing { bytes: vec![0; size], va }, layout, charge: None, cap: 0 };
    match layout {
        PageLayout::M5(_) => fresh.populate_m5().unwrap(),
        PageLayout::Neo { .. } => fresh.repopulate().unwrap(),
    }
    fresh.backing.bytes
}

const A: u64 = 1;
const B: u64 = 2;

fn main() {
@@STRUCTURE@@

    let init = InitData { control_cursor: std::cell::Cell::new(0) };
    let req = ComputeCapacity(16);

    // A pool given back for another VM keeps its storage and the old alias as the spare; the
    // event worker's batch holds the rest (descriptor alias, ring), nothing of the storage.
    let mut q = released(m5_pages(0x10_0000_0000, 16, 100), 1);
    q.require_fresh_backing();
    let worker = release(&mut q, &init);
    assert!(worker._pages.is_none() && worker._alias.is_none(), "the worker's batch frees no kept storage");
    assert!(worker._descriptors.is_some() && worker._ring.is_some(), "the descriptor ring still goes");
    assert!(q.spare.as_ref().is_some_and(|spare| spare._pages.is_some()), "the storage is kept for the re-arm");
    assert!(q.can_rearm());

    // Reserved for B: A gets nothing; B gets the spare once.
    q.reserve_rearm(B);
    assert!(q.take_spare(A).is_none(), "the spare goes to the owner the queue is reserved for");
    let spare = q.take_spare(B).expect("the reserved owner takes the spare");
    assert!(q.take_spare(B).is_none(), "taken once");
    // Even while the worker still holds its batch, the old client view is gone before the storage
    // is handed on for clearing and reuse.
    assert!(!dropped(1));
    let mut pages = spare.into_pages().expect("storage");
    assert!(dropped(1), "the last owner's alias is destroyed before the storage is reused");
    drop(worker);
    let layout = pages.layout;
    let size = pages.backing.bytes.len();
    let fresh = fresh_bytes(layout, size, 0x10_0000_0000);
    assert!(pages.backing.bytes.iter().any(|b| *b == 0xa5));

    // A client over its limit: refused, the storage and charge as they were.
    let refusing = Arc::new(memacct::Client { id: 300, refuses: true });
    assert_eq!(pages.reuse_for(Some(&refusing)), Err(ENOMEM));
    assert!(pages.backing.bytes.iter().all(|b| *b == 0xa5), "a refused charge leaves the storage untouched");
    assert_eq!(pages.charge.as_ref().unwrap().client, 100);
    // The new client: charged, and the storage is exactly fresh backing.
    let client = Arc::new(memacct::Client { id: 200, refuses: false });
    pages.reuse_for(Some(&client)).unwrap();
    assert_eq!(pages.charge.as_ref().unwrap().client, 200, "the charge moves to the new client");
    assert!(pages.backing.bytes == fresh, "M5: reused storage is exactly fresh backing");
    let (descriptor, _) = q.rearm(pages, DescriptorRing).unwrap();
    assert_eq!(descriptor, PoolDescriptor(9));
    assert_eq!(q.pool_phase, PoolPhase::Populated);
    assert!(!q.needs_fresh_backing && !q.keep_backing && q.spare.is_none());

    // G17P storage: cleared and its tables written again, as fresh.
    let mut q = released(neo_pages(0x20_0000_0000, 16, 100), 2);
    q.require_fresh_backing();
    let _worker = release(&mut q, &init);
    let mut pages = q.take_spare(A).expect("unreserved: any owner").into_pages().unwrap();
    assert!(dropped(2));
    let fresh = fresh_bytes(pages.layout, pages.backing.bytes.len(), 0x20_0000_0000);
    pages.reuse_for(None).unwrap();
    assert!(pages.backing.bytes == fresh, "G17P: reused storage is exactly fresh backing");

    // A vacate for any other reason (warm cap, idle expiry) frees the storage as before.
    let mut q = released(m5_pages(0x30_0000_0000, 16, 100), 3);
    let vacated = release(&mut q, &init);
    assert!(vacated._pages.is_some() && vacated._alias.is_some(), "an idle pool's storage is freed");
    assert!(q.spare.is_none(), "nothing kept without a give-back");

    // A killed queue's backing is freed, even if it had been given back.
    let mut q = released(m5_pages(0x40_0000_0000, 16, 100), 4);
    q.require_fresh_backing();
    q.recycle_settled().unwrap();
    let vacated = release(&mut q, &init);
    assert!(vacated._pages.is_some() && q.spare.is_none(), "a recycled killed queue frees its storage");

    // A second give-back never replaces a spare no re-arm took: it is freed instead.
    let mut q = released(m5_pages(0x50_0000_0000, 16, 100), 5);
    q.require_fresh_backing();
    let _ = release(&mut q, &init);
    let kept = q.spare.as_ref().unwrap()._pages.as_ref().unwrap().backing.va;
    q.rearm(m5_pages(0x60_0000_0000, 16, 200), DescriptorRing).unwrap();
    q.binding = Some(Binding { pool_alias: Some(Alias(6)), descriptors: None });
    q.require_fresh_backing();
    let vacated = release(&mut q, &init);
    assert_eq!(vacated._pages.as_ref().map(|pages| pages.backing.va), Some(0x60_0000_0000), "the newer storage is freed");
    assert_eq!(q.spare.as_ref().unwrap()._pages.as_ref().unwrap().backing.va, kept, "the earlier spare stays");
    assert!(q.drop_spare().is_some() && q.spare.is_none());

    println!("PASS g17-compute-handover-reuse: a pool given back for another VM is kept, its old alias destroyed, cleared and reused; other pools are freed");
}
'''


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()
    source = build(args.mutation)
    with tempfile.TemporaryDirectory(prefix='g17-handover-reuse-') as tmp:
        path = Path(tmp) / 'reuse.rs'
        binary = path.with_suffix('')
        path.write_text(source)
        built = subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', str(path),
                                '-o', str(binary)], capture_output=True, text=True)
        if built.returncode:
            sys.stderr.write(built.stderr)
            return built.returncode
        run = subprocess.run([str(binary)], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
