#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Regression tests for G15 post-publication allocation elimination (#5153).

1. Structural audit: verifies that no `GFP_KERNEL` allocation remains in G15's
   post-publication enqueue, publication, completion, recovery, or PB heap slot
   helpers, that `Job::_guard` uses `Deferred<mmu::VmJobGuard>`, that
   `Engine::prepare()` runs in `init_graphs()`, that `enqueue()` skips
   `free_backing()`, and that `Queue::submit_job()` pre-maps PB chunks before
   fence publication.
2. Behavioral checks compiled from production `g15/job.rs`:
   - `Completions::push` / `complete_all` preserves FIFO order across jobs with
     zero heap allocations (checked with a counting `GlobalAlloc`).
   - Fail-stop scenario (#5153): a job present in multiple flights and still
     pending is queued once, preserves its first errno, and completes once after
     unlocking without allocating.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G15 = ROOT / 'drivers/gpu/drm/asahi/g15'

MUTATIONS = [
    'enqueue-uses-gfp-kernel',
    'duplicate-push-overwrites-error',
    'pop-drops-tail-chain',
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
    engine = (G15 / 'engine.rs').read_text()
    recovery = (G15 / 'recovery.rs').read_text()
    job = (G15 / 'job.rs').read_text()
    vm = (G15 / 'vm.rs').read_text()
    pools = (G15 / 'pools.rs').read_text()
    queue = (G15 / 'queue.rs').read_text()
    graph = (G15 / 'graph.rs').read_text()

    no_gfp_kernel = [
        ('engine.rs:complete', item(engine, 'pub(crate) fn complete(')),
        ('engine.rs:enqueue', item(engine, '    pub(crate) fn enqueue(')),
        ('engine.rs:publish_prefix_into', item(engine, '    fn publish_prefix_into(')),
        ('recovery.rs:push_completion', item(recovery, 'pub(crate) fn push_completion(')),
        ('recovery.rs:retain', item(recovery, '    pub(crate) fn retain(')),
        ('vm.rs:map_one', item(vm, '    fn map_one(')),
        ('pools.rs:back_chunk', item(pools, '    fn back_chunk(')),
    ]

    for name, body in no_gfp_kernel:
        if mutation == 'enqueue-uses-gfp-kernel' and name == 'engine.rs:enqueue':
            body += '\n// GFP_KERNEL'
        assert 'GFP_KERNEL' not in body, f'{name} must not allocate with GFP_KERNEL'

    enq = item(engine, '    pub(crate) fn enqueue(')
    assert 'self.reclaim_check_enqueue();' in enq, 'enqueue must not free backing post-publication'

    assert '_guard: crate::cleanup::Deferred<mmu::VmJobGuard>,' in job, (
        'g15::Job::_guard must use Deferred<mmu::VmJobGuard>'
    )
    assert 'pub(crate) struct Completions {' in job, (
        'g15::Completions must be an intrusive FIFO struct, not KVec'
    )

    submit_job = item(queue, '    fn submit_job(')
    prep_pos = submit_job.index('self.shared.prepare_vm_pb(&self.vm)?;')
    new_pos = submit_job.index('let job = Job::new(')
    assert prep_pos < new_pos, 'submit_job must pre-map PB chunks before Job::new / fence publish'

    init_graphs = item(graph, '    pub(crate) fn init_graphs(')
    assert 'self.engine.prepare()?;' in init_graphs, (
        'init_graphs must pre-allocate Engine storage before probe completes'
    )


def build_harness(mutation=None):
    job_src = (G15 / 'job.rs').read_text()

    link_struct = item(job_src, 'struct CompletionLink {')
    link_impl = item(job_src, 'impl CompletionLink {')
    comp_struct = item(job_src, 'pub(crate) struct Completions {')
    comp_impl = item(job_src, 'impl Completions {')
    complete_all_fn = item(job_src, 'pub(crate) fn complete_all(')

    if mutation == 'duplicate-push-overwrites-error':
        comp_impl = comp_impl.replace(
            'if link.queued {\n                return;\n            }',
            'if link.queued {\n                link.result = result;\n                return;\n            }',
        )
    elif mutation == 'pop-drops-tail-chain':
        comp_impl = comp_impl.replace(
            'self.head = next;',
            'self.head = None;',
        )

    return f'''
use std::alloc::{{GlobalAlloc, Layout, System}};
use std::sync::atomic::{{AtomicBool, AtomicUsize, Ordering}};
use std::sync::{{Arc, Mutex}};

struct CountingAlloc;
static ALLOCS: AtomicUsize = AtomicUsize::new(0);
static COUNTING: AtomicBool = AtomicBool::new(false);

unsafe impl GlobalAlloc for CountingAlloc {{
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {{
        if COUNTING.load(Ordering::Relaxed) {{
            ALLOCS.fetch_add(1, Ordering::Relaxed);
        }}
        unsafe {{ System.alloc(layout) }}
    }}
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {{
        unsafe {{ System.dealloc(ptr, layout) }}
    }}
}}

#[global_allocator]
static A: CountingAlloc = CountingAlloc;

type Error = i32;
type Result<T = ()> = core::result::Result<T, Error>;
const EIO: Error = -5;
const ETIMEDOUT: Error = -110;
const ECANCELED: Error = -125;

struct KMutex<T>(Mutex<T>);
impl<T> KMutex<T> {{
    fn new(v: T) -> Self {{ Self(Mutex::new(v)) }}
    fn lock(&self) -> std::sync::MutexGuard<'_, T> {{ self.0.lock().unwrap() }}
}}

static LOG: Mutex<Vec<(u64, Result)>> = Mutex::new(Vec::new());

pub(crate) struct Job {{
    id: u64,
    completion: KMutex<CompletionLink>,
}}

impl Job {{
    fn new(id: u64) -> Arc<Self> {{
        Arc::new(Self {{
            id,
            completion: KMutex::new(CompletionLink::new()),
        }})
    }}

    pub(crate) fn complete(&self, result: Result) {{
        LOG.lock().unwrap().push((self.id, result));
    }}
}}

{link_struct}
{link_impl}
{comp_struct}
{comp_impl}
{complete_all_fn}

fn main() {{
    let j1 = Job::new(1);
    let j2 = Job::new(2);
    let j3 = Job::new(3);
    // Pre-reserve LOG capacity so recording completions in test harness does not allocate.
    LOG.lock().unwrap().reserve(16);

    let mut done = Completions::new();
    ALLOCS.store(0, Ordering::SeqCst);
    COUNTING.store(true, Ordering::SeqCst);

    // Fail-stop scenario: j1 appears in two flights and still pending; first errno must win.
    done.push(&j1, Err(ETIMEDOUT));
    done.push(&j2, Ok(()));
    done.push(&j1, Err(EIO));
    done.push(&j3, Err(ECANCELED));
    done.push(&j1, Err(ECANCELED));
    complete_all(done);

    COUNTING.store(false, Ordering::SeqCst);
    let allocs = ALLOCS.load(Ordering::SeqCst);
    assert_eq!(allocs, 0, "Completions push/drain must perform 0 heap allocations, saw {{allocs}}");

    let log = LOG.lock().unwrap().clone();
    assert_eq!(
        log,
        vec![(1, Err(ETIMEDOUT)), (2, Ok(())), (3, Err(ECANCELED))],
        "unexpected FIFO completion log: {{log:?}}"
    );

    println!("PASS g15-post-pub-alloc-tests (0 allocations, FIFO + first-error dedup verified)");
}}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    if args.mutation is None:
        structural()
        with tempfile.TemporaryDirectory(prefix='g15-post-pub-alloc-') as tmp:
            rs = Path(tmp) / 'harness.rs'
            exe = Path(tmp) / 'harness'
            rs.write_text(build_harness())
            subprocess.run(
                [os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', '-o', str(exe), str(rs)],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

        for mut in MUTATIONS:
            r = subprocess.run([sys.executable, __file__, '--mutation', mut], capture_output=True, text=True)
            assert r.returncode != 0, f'mutation {mut} unexpectedly passed'
            print(f'PASS negative control: {mut}')
        return 0

    if args.mutation == 'enqueue-uses-gfp-kernel':
        try:
            structural(args.mutation)
        except AssertionError as exc:
            sys.stderr.write(f'Assertion failed: {exc}\n')
            return 1
        return 0

    with tempfile.TemporaryDirectory(prefix='g15-post-pub-alloc-') as tmp:
        rs = Path(tmp) / 'harness.rs'
        exe = Path(tmp) / 'harness'
        rs.write_text(build_harness(args.mutation))
        subprocess.run(
            [os.environ.get('RUSTC', 'rustc'), '--edition=2021', '-O', '-o', str(exe), str(rs)],
            check=True,
        )
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(r.stderr)
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
