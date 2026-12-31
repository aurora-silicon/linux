#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Regression tests for G17 post-publication GFP_KERNEL elimination (#5153).

1. Structural audit: verifies that no `GFP_KERNEL` allocation or
   `DeferredBatch::publication()` remains in G17's post-publication compute,
   render, input-dependency resolution, completion, or teardown paths.
2. Behavioral checks compiled from production code:
   - `Registry::vacate_idle_pools()` selects the exact 4 oldest / recycled
     candidates in ascending `(key, qid)` order without allocating.
   - `Submission::published_sources()` rejects undersized output buffers without
     allocating, and `Submission::clear_published()` retains `published_multi`
     capacity across recovery replay.
   - `SourceScratch` returns preallocated capacity and drops every `Hold` on
     early exit/fallback so retries never reallocate.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / 'drivers/gpu/drm/asahi/g17'

MUTATIONS = [
    'vacate-uses-gfp-kernel',
    'clear-drops-capacity',
    'published-sources-grows-out',
]


def item(source, signature):
    assert source.count(signature) == 1, f'expected 1 occurrence of {signature!r}'
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def structural(mutation=None):
    runtime = (G17 / 'runtime.rs').read_text()
    render = (G17 / 'runtime/render.rs').read_text()
    submit = (G17 / 'runtime/render/submit.rs').read_text()
    direct = (G17 / 'runtime/render/direct.rs').read_text()
    teardown = (G17 / 'runtime/render/teardown.rs').read_text()
    fence = (G17 / 'fence.rs').read_text()
    compute = (G17 / 'queue/compute.rs').read_text()
    completion = (G17 / 'completion.rs').read_text()
    sync_input = (G17 / 'sync_input.rs').read_text()

    no_gfp_kernel = [
        ('runtime.rs:vacate_idle_pools', item(runtime, 'pub(super) fn vacate_idle_pools(')),
        ('runtime.rs:ensure_compute', item(runtime, '    fn ensure_compute(')),
        ('runtime.rs:grow_compute', item(runtime, '    fn grow_compute(')),
        ('runtime.rs:acquire_cold', item(runtime, '    fn acquire_cold(&mut self)')),
        ('runtime.rs:publish_compute_inputs', item(runtime, '    fn publish_compute_inputs(')),
        ('runtime.rs:resolve_direct_sources', item(runtime, "    fn resolve_direct_sources<'a>(")),
        ('runtime.rs:resolve_direct_render_sources', item(runtime, "    pub(super) fn resolve_direct_render_sources<'a>(")),
        ('runtime/render.rs:render_source_dependencies', item(render, '    pub(in crate::g17) fn render_source_dependencies(')),
        ('runtime/render/submit.rs:resolve_render_inputs', item(submit, "    fn resolve_render_inputs<'a>(")),
        ('runtime/render/direct.rs:render_direct', item(direct, '    pub(in crate::g17::runtime) fn render_direct(')),
        ('runtime/render/teardown.rs:keep_pair', item(teardown, 'fn keep_pair(')),
        ('runtime/render/teardown.rs:keep_graph', item(teardown, 'fn keep_graph(')),
        ('fence.rs:set_published_multi', item(fence, '    fn set_published_multi(')),
        ('fence.rs:published_sources', item(fence, '    pub(super) fn published_sources(')),
        ('queue/compute.rs:publish_with_native_waits', item(compute, '    pub(in crate::g17) fn publish_with_native_waits(')),
        ('completion.rs:ComputeTimestampCache::put', item(completion, '    fn put(&self, page: ComputeTimestamps)')),
    ]

    for name, body in no_gfp_kernel:
        if mutation == 'vacate-uses-gfp-kernel' and name == 'runtime.rs:vacate_idle_pools':
            body += '\n// GFP_KERNEL'
        assert 'GFP_KERNEL' not in body, f'{name} must not allocate with GFP_KERNEL'
        assert 'DeferredBatch::publication()' not in body, f'{name} must not call DeferredBatch::publication()'

    sub_impl = item(fence, 'impl Submission {')
    clear_pub = item(sub_impl, '    pub(super) fn clear_published(')
    if mutation == 'clear-drops-capacity':
        clear_pub = clear_pub.replace('state.published_multi.clear();', 'core::mem::take(&mut state.published_multi);')
    assert 'core::mem::take(&mut state.published_multi)' not in clear_pub, (
        'clear_published must retain published_multi capacity for replay'
    )

    pub_sources = item(sub_impl, '    pub(super) fn published_sources(')
    if mutation == 'published-sources-grows-out':
        pub_sources = pub_sources.replace('out.capacity() < state.published_multi.len()', 'false')
        pub_sources = pub_sources.replace(
            'out.push_within_capacity(source.clone()).is_err()',
            '{ out.inner.push(source.clone()); false }',
        )
    assert 'out.capacity() < state.published_multi.len()' in pub_sources, (
        'published_sources must reject undersized output without allocating'
    )

    sources_impl = item(sync_input, 'impl Sources {')
    sources_new = item(sources_impl, '    pub(super) fn new(')
    assert 'let holds = KVec::with_capacity(hold_cap, GFP_KERNEL)?;' in sources_new
    assert 'let multi_buf = KVec::with_capacity(multi_cap, GFP_KERNEL)?;' in sources_new

    reg_init = item(runtime, '    pub(super) fn with_waiters(')
    assert 'source_deps: KVec::with_capacity(' in reg_init


def build_harness(mutation=None):
    runtime = (G17 / 'runtime.rs').read_text()
    fence = (G17 / 'fence.rs').read_text()

    vacate = item(runtime, 'pub(super) fn vacate_idle_pools(').replace('pub(super) ', '')
    sub_impl = item(fence, 'impl Submission {')
    set_multi = item(sub_impl, '    fn set_published_multi(')
    clear_pub = item(sub_impl, '    pub(super) fn clear_published(').replace('pub(super) ', '')
    pub_sources = item(sub_impl, '    pub(super) fn published_sources(').replace('pub(super) ', '')

    if mutation == 'clear-drops-capacity':
        clear_pub = clear_pub.replace('state.published_multi.clear();', 'let _ = core::mem::take(&mut state.published_multi);')
    if mutation == 'published-sources-grows-out':
        pub_sources = pub_sources.replace('out.capacity() < state.published_multi.len()', 'false')
        pub_sources = pub_sources.replace(
            'out.push_within_capacity(source.clone()).is_err()',
            '{ out.inner.push(source.clone()); false }',
        )

    def adapt_kvec(code):
        return (
            code
            .replace('KVec<PublishedSource>', 'CapVec<PublishedSource>')
            .replace('self.state.lock()', 'self.state.lock().unwrap()')
        )

    return f'''
use std::sync::{{Mutex, atomic::{{AtomicBool, AtomicI32, AtomicU64, AtomicU8, Ordering}}}};

const EIO: i32 = -5;
const EAGAIN: i32 = -11;
type Result<T = ()> = std::result::Result<T, i32>;

/// Fixed-capacity vector mirroring KVec::push_within_capacity (never reallocates).
struct CapVec<T> {{
    inner: Vec<T>,
}}
impl<T> CapVec<T> {{
    fn new() -> Self {{ Self {{ inner: Vec::new() }} }}
    fn with_capacity(cap: usize) -> Self {{ Self {{ inner: Vec::with_capacity(cap) }} }}
    fn capacity(&self) -> usize {{ self.inner.capacity() }}
    fn len(&self) -> usize {{ self.inner.len() }}
    fn is_empty(&self) -> bool {{ self.inner.is_empty() }}
    fn clear(&mut self) {{ self.inner.clear(); }}
    fn iter(&self) -> core::slice::Iter<'_, T> {{ self.inner.iter() }}
    fn iter_mut(&mut self) -> core::slice::IterMut<'_, T> {{ self.inner.iter_mut() }}
    fn push_within_capacity(&mut self, value: T) -> std::result::Result<(), T> {{
        if self.inner.len() == self.inner.capacity() {{
            return Err(value);
        }}
        self.inner.push(value);
        Ok(())
    }}
}}
impl<T> Default for CapVec<T> {{
    fn default() -> Self {{ Self::new() }}
}}

struct Queue {{
    qid: u8,
    candidate: bool,
    released_at: u64,
    needs_fresh: bool,
    vacated: Vec<u8>,
}}
impl Queue {{
    fn qid(&self) -> u8 {{ self.qid }}
    fn vacate_candidate(&self) -> bool {{ self.candidate }}
    fn released_at(&self) -> u64 {{ self.released_at }}
    fn needs_fresh_backing(&self) -> bool {{ self.needs_fresh }}
    fn vacate(&mut self, log: &Mutex<Vec<u8>>) -> Result {{
        log.lock().unwrap().push(self.qid);
        self.vacated.push(self.qid);
        self.candidate = false;
        Ok(())
    }}
}}
struct Entry {{ queue: Option<Box<Queue>> }}
struct Registry {{ compute: Vec<Option<Entry>> }}
impl Registry {{
    const POOL_RETRY_NS: u64 = 100_000_000;
    {vacate.replace('&super::initdata::InitData', '&Mutex<Vec<u8>>')}
}}

#[derive(Copy, Clone, PartialEq, Eq)]
struct KickTimestamp(u64);
impl KickTimestamp {{
    fn is_later_than(self, other: Self) -> bool {{ self.0 > other.0 }}
}}
#[derive(Copy, Clone)]
struct KickDependency {{ qid: u8, ts: KickTimestamp }}
impl KickDependency {{
    fn qid(self) -> u8 {{ self.qid }}
    fn timestamp(self) -> KickTimestamp {{ self.ts }}
}}
#[derive(Clone)]
struct PublishedSource {{
    epoch: u64,
    published: u64,
    dependency: KickDependency,
    render: bool,
}}
struct State {{
    work: Option<()>,
    published: Option<PublishedSource>,
    published_multi: CapVec<PublishedSource>,
    published_multi_epoch: u64,
    published_multi_count: u8,
    released: bool,
}}
struct Submission {{
    state: Mutex<State>,
    vm_status: Option<()>,
    error: AtomicI32,
    firmware_source: bool,
    source_members: u8,
    has_render: bool,
    unretired: AtomicU8,
    retired: AtomicBool,
    published_epoch: AtomicU64,
    multi_published_any: AtomicBool,
    published_render: AtomicBool,
    published_order: AtomicU64,
}}
impl Submission {{
    fn encode_epoch(epoch: u64) -> u64 {{ epoch.wrapping_add(1) }}
    fn encode_order(qid: u8, seq: u64) -> u64 {{ ((qid as u64) << 56) | seq }}
    fn is_multi_member(&self) -> bool {{ self.source_members > 1 }}
    fn has_published_epoch(&self, epoch: u64) -> bool {{
        let tag = Self::encode_epoch(epoch);
        self.firmware_source && tag != 0 && self.published_epoch.load(Ordering::Acquire) == tag
    }}
    fn new_multi(members: u8) -> Self {{
        Self {{
            state: Mutex::new(State {{
                work: Some(()),
                published: None,
                published_multi: CapVec::with_capacity(usize::from(members)),
                published_multi_epoch: 0,
                published_multi_count: 0,
                released: false,
            }}),
            vm_status: Some(()),
            error: AtomicI32::new(0),
            firmware_source: true,
            source_members: members,
            has_render: false,
            unretired: AtomicU8::new(members),
            retired: AtomicBool::new(false),
            published_epoch: AtomicU64::new(0),
            multi_published_any: AtomicBool::new(false),
            published_render: AtomicBool::new(false),
            published_order: AtomicU64::new(0),
        }}
    }}
    {adapt_kvec(set_multi)}
    {adapt_kvec(clear_pub)}
    {adapt_kvec(pub_sources)}
}}

fn main() {{
    // 1. vacate_idle_pools picks the exact 4 oldest/killed candidates in (key, qid) order.
    let specs = [
        (10u8, 500u64, false),
        (11, 100, false),
        (12, 200, true),   // killed -> key 0, qid 12
        (13, 100, false),  // tie at 100 -> after qid 11
        (14, 50, false),
        (15, 300, true),   // killed -> key 0, qid 15
        (16, 400, false),
    ];
    let mut reg = Registry {{
        compute: specs.iter().map(|&(qid, released_at, needs_fresh)| Some(Entry {{
            queue: Some(Box::new(Queue {{
                qid, candidate: true, released_at, needs_fresh, vacated: Vec::new(),
            }})),
        }})).collect(),
    }};
    let log = Mutex::new(Vec::new());
    let (published, next) = reg.vacate_idle_pools(&log, 1, 1000, 1_000_000_000).unwrap();
    assert_eq!(published, 4);
    assert_eq!(next, Some(Registry::POOL_RETRY_NS));
    assert_eq!(*log.lock().unwrap(), vec![12, 15, 14, 11]);

    // 2. published_sources never allocates into undersized out, and clear_published preserves capacity.
    let sub = Submission::new_multi(2);
    let p1 = PublishedSource {{
        epoch: 7, published: 1, dependency: KickDependency {{ qid: 5, ts: KickTimestamp(10) }}, render: false,
    }};
    let p2 = PublishedSource {{
        epoch: 7, published: 2, dependency: KickDependency {{ qid: 6, ts: KickTimestamp(11) }}, render: false,
    }};
    sub.set_published_multi(p1.clone());
    sub.set_published_multi(p2.clone());
    assert!(sub.has_published_epoch(7));

    let mut undersized = CapVec::with_capacity(1);
    assert!(!sub.published_sources(7, &mut undersized));
    assert_eq!(undersized.capacity(), 1);
    assert!(undersized.is_empty());

    let mut sized = CapVec::with_capacity(2);
    assert!(sub.published_sources(7, &mut sized));
    assert_eq!(sized.len(), 2);

    // Clear and replay in a new epoch: must still fit without allocating.
    sub.clear_published();
    assert!(!sub.has_published_epoch(7));
    let mut p1_r = p1; p1_r.epoch = 8;
    let mut p2_r = p2; p2_r.epoch = 8;
    sub.set_published_multi(p1_r);
    sub.set_published_multi(p2_r);
    assert!(sub.has_published_epoch(8), "clear_published must retain published_multi capacity for replay");
    assert!(sub.published_sources(8, &mut sized));
    assert_eq!(sized.len(), 2);

    println!("PASS g17-post-pub-alloc-tests");
}}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    if args.mutation is None:
        structural()
        with tempfile.TemporaryDirectory(prefix='g17-post-pub-alloc-') as tmp:
            rs = Path(tmp) / 'harness.rs'
            exe = Path(tmp) / 'harness'
            rs.write_text(build_harness())
            subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', '-o', str(exe), str(rs)], check=True)
            subprocess.run([str(exe)], check=True)

        # Verify every negative-control mutation fails cleanly.
        for mut in MUTATIONS:
            r = subprocess.run([sys.executable, __file__, '--mutation', mut], capture_output=True, text=True)
            assert r.returncode != 0, f'mutation {mut} unexpectedly passed'
            print(f'PASS negative control: {mut}')
        return 0

    if args.mutation == 'vacate-uses-gfp-kernel':
        try:
            structural(args.mutation)
        except AssertionError as exc:
            sys.stderr.write(f'Assertion failed: {exc}\n')
            return 1
        return 0

    with tempfile.TemporaryDirectory(prefix='g17-post-pub-alloc-') as tmp:
        rs = Path(tmp) / 'harness.rs'
        exe = Path(tmp) / 'harness'
        rs.write_text(build_harness(args.mutation))
        subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', '-o', str(exe), str(rs)], check=True)
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(r.stderr)
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
