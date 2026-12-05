#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test for incremental O(1) synchronization of render `Dependencies`.

Compiles production `Tracker<T>` (`queue/render/retirement.rs`) and production
`Predecessor`, `Dependencies`, and `Pair::sync_dependencies_into()`
(`queue/render/dependencies.rs`) with a clone/drop-counting `Arc<Packet>` stub,
and structurally inspects `queue/render.rs`, `runtime/render.rs`, and
`runtime/render/direct.rs` to verify:

1. Steady-state borrow sync performs 0 `Arc` clones and 0 `Arc` drops.
2. Publishing 1 new active group performs exactly 1 `Arc` clone and 0 drops.
3. Retiring 1 front group performs 0 clones and exactly 1 `Arc` drop.
4. Multi-pop + multi-push bursts across ring wrap synchronize in O(delta) and
   maintain exact parity with `Pair::collect_dependencies()` and
   `Pair::collect_tiling_dependencies()`.
5. Full drain clears `Dependencies` and drops all retained packet references.
6. Owner release updates `Dependencies::owner` with 0 clones and 0 drops.
7. Self-healing alignment check detects a distinct `Packet` sharing the same
   `published` id (e.g. a fresh `Pair` in the same slot) and rebuilds cleanly.
8. Structural checks: `Pair::host_growth_target()` borrows `memory_client()`
   without `.cloned()`, `lend_render()` prepares the render pool without
   cloning `Arc<RenderPool>`, `Entry::preparing` is `Option<()>`, and every
   `Pair::active` transition calls `sync_dependencies()` or
   `clear_dependencies()`.
"""
import argparse
import os
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / 'drivers/gpu/drm/asahi/g17'

MUTATIONS = {
    'always-rebuild': (
        'deps',
        '        let synced = out.entries.len();\n',
        '        out.entries.clear();\n        let synced = out.entries.len();\n',
    ),
    'drop-ptr-eq-check': (
        'deps',
        '                    && first.published == active_front.published\n                    && Arc::ptr_eq(&first.packet, &active_front.packet)\n                    && self.active.get(len - 1).is_some_and(|entry| {\n                        entry.published == last.published\n                            && Arc::ptr_eq(&entry.packet, &last.packet)\n                    })\n',
        '                    && first.published == active_front.published\n                    && self.active.get(len - 1).is_some_and(|entry| {\n                        entry.published == last.published\n                    })\n',
    ),
    'skip-pop-retired': (
        'deps',
        '        while out\n            .entries\n            .front()\n            .is_some_and(|entry| entry.published < active_front.published)\n        {\n            out.entries.pop();\n        }\n',
        '',
    ),
    'skip-owner-update': (
        'deps',
        '        out.owner = self.owner;\n',
        '',
    ),
    'skip-return-sync': (
        'render',
        '        entry.pair = pair.take();\n        entry.sync_dependencies();\n        entry.borrowed_replay = None;\n',
        '        entry.pair = pair.take();\n        entry.borrowed_replay = None;\n',
    ),
}


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def build_harness(mutation=None):
    files = {
        'retirement': (G17 / 'queue/render/retirement.rs').read_text(),
        'deps': (G17 / 'queue/render/dependencies.rs').read_text(),
        'queue': (G17 / 'queue/render.rs').read_text(),
        'render': (G17 / 'runtime/render.rs').read_text(),
        'direct': (G17 / 'runtime/render/direct.rs').read_text(),
        'submit': (G17 / 'runtime/render/submit.rs').read_text(),
        'teardown': (G17 / 'runtime/render/teardown.rs').read_text(),
    }
    if mutation is not None:
        key, old, new = MUTATIONS[mutation]
        assert files[key].count(old) == 1, (mutation, old)
        files[key] = files[key].replace(old, new, 1)

    tracker_struct = item(files['retirement'], 'pub(crate) struct Tracker<T>')
    tracker_impl = item(files['retirement'], 'impl<T> Tracker<T>')
    predecessor_struct = item(files['deps'], 'struct Predecessor')
    deps_struct = item(files['deps'], 'pub(crate) struct Dependencies')
    include_fn = item(files['deps'], 'fn include(')
    deps_impl = item(files['deps'], 'impl Dependencies')
    pair_deps_impl = item(files['deps'], 'impl Pair')

    def host(code):
        return (
            code.replace('pub(crate) ', '')
            .replace('KVec::with_capacity(capacity, GFP_KERNEL)?', 'Vec::with_capacity(capacity)')
            .replace('entries.push(None, GFP_KERNEL)?;', 'entries.push(None);')
            .replace('KVec<Option<T>>', 'Vec<Option<T>>')
            .replace('RENDER_DEPTH_MAX as usize', 'DEPTH_MAX')
            .replace('job::Order::contains', 'Order::contains')
        )

    host_growth_fn = item(files['queue'], 'pub(crate) fn host_growth_target(')
    unreusable_fn = item(files['queue'], 'pub(crate) fn unreusable_work(')
    published_fn = item(files['queue'], 'pub(crate) fn published_in_flight(')
    replay_polling_fn = item(files['queue'], 'pub(crate) fn replay_polling(')
    lend_fn = item(files['direct'], 'fn lend_render(')
    entry_struct = item(files['render'], 'struct Entry {')
    return_pair_fn = item(files['render'], 'fn return_pair(')
    with_render_at_fn = item(files['render'], 'fn with_render_at<R>(')
    retain_fn = item(files['render'], 'pub(in crate::g17) fn retain_render_completions(')
    apply_deferred_fn = item(files['submit'], 'pub(super) fn apply_render_deferred(')
    release_render_fn = item(files['teardown'], 'pub(in crate::g17::runtime) fn release_render(')

    structural = {
        'host_growth_target borrows memory_client without cloning Arc':
            'memory_client()' in host_growth_fn and '.cloned()' not in host_growth_fn,
        'unreusable_work checks front in O(1) without scanning active':
            '.front()' in unreusable_fn and '.iter()' not in unreusable_fn,
        'published_in_flight checks front in O(1) without scanning active':
            '.front()' in published_fn and '.iter()' not in published_fn,
        'replay_polling checks front in O(1) without scanning active':
            '.front()' in replay_polling_fn and '.iter()' not in replay_polling_fn,
        'retain_render_completions short-circuits zero masks and skips redundant writes':
            'if masks == [0, 0]' in retain_fn and 'if bit != 0' in retain_fn,
        'lend_render prepares pool via split borrow without cloning Arc<RenderPool>':
            'prepare_render_pool(slot, &self.init)' in lend_fn and 'pair.pool().clone()' not in lend_fn,
        'Entry::preparing is Option<()>':
            'preparing: Option<()>' in entry_struct,
        'return_pair syncs dependencies':
            'entry.sync_dependencies();' in return_pair_fn,
        'with_render_at syncs dependencies':
            'entry.sync_dependencies();' in with_render_at_fn,
        'apply_render_deferred syncs dependencies':
            'entry.sync_dependencies();' in apply_deferred_fn,
        'release_render syncs dependencies':
            'entry.sync_dependencies();' in release_render_fn,
    }
    structural_checks = '\n'.join(
        f'    assert!({str(ok).lower()}, "structural: {name}");'
        for name, ok in structural.items()
    )

    return f'''
#![allow(dead_code, unused_variables, unused_mut)]
use std::sync::atomic::{{AtomicUsize, Ordering}};
use std::sync::Arc as StdArc;

const DEPTH_MAX: usize = 32;
type Result<T = ()> = std::result::Result<T, i32>;

static CLONES: AtomicUsize = AtomicUsize::new(0);
static DROPS: AtomicUsize = AtomicUsize::new(0);

fn reset_counts() {{
    CLONES.store(0, Ordering::SeqCst);
    DROPS.store(0, Ordering::SeqCst);
}}

fn counts() -> (usize, usize) {{
    (CLONES.load(Ordering::SeqCst), DROPS.load(Ordering::SeqCst))
}}

struct Arc<T: 'static>(StdArc<T>);

impl<T: 'static> Arc<T> {{
    fn new(v: T) -> Self {{
        Self(StdArc::new(v))
    }}
    fn ptr_eq(a: &Self, b: &Self) -> bool {{
        StdArc::ptr_eq(&a.0, &b.0)
    }}
}}

impl<T: 'static> Clone for Arc<T> {{
    fn clone(&self) -> Self {{
        if std::any::TypeId::of::<T>() == std::any::TypeId::of::<Packet>() {{
            CLONES.fetch_add(1, Ordering::SeqCst);
        }}
        Self(StdArc::clone(&self.0))
    }}
}}

impl<T: 'static> Drop for Arc<T> {{
    fn drop(&mut self) {{
        if std::any::TypeId::of::<T>() == std::any::TypeId::of::<Packet>() {{
            DROPS.fetch_add(1, Ordering::SeqCst);
        }}
    }}
}}

impl<T: 'static> std::ops::Deref for Arc<T> {{
    type Target = T;
    fn deref(&self) -> &T {{
        &self.0
    }}
}}

struct VmStatus;

struct Completion {{
    status: Arc<VmStatus>,
    fence_status: i32,
}}
impl Completion {{
    fn status(&self) -> &Arc<VmStatus> {{ &self.status }}
    fn scheduler_fence_status(&self) -> i32 {{ self.fence_status }}
    fn note_firmware_consumer(&self) {{}}
}}

struct Order {{
    sequence: u64,
}}
impl Order {{
    fn contains(prefix: Option<u64>, sequence: u64) -> bool {{
        prefix.is_some_and(|p| sequence <= p)
    }}
}}

struct Packet {{
    completion: Completion,
    order: Order,
}}

#[derive(Debug, PartialEq, Eq)]
struct Frontier(Vec<(u64, i32, u64)>);
impl Frontier {{
    fn new() -> Self {{ Self(Vec::new()) }}
    fn include(&mut self, _prefix: Option<u64>, seq: u64, status: i32, word: u64) -> Result {{
        self.0.push((seq, status, word));
        Ok(())
    }}
}}

struct KickDependency(u64);
impl KickDependency {{
    fn new(qid: u8, kick: u32) -> Result<Self> {{
        Ok(Self((u64::from(qid) << 32) | u64::from(kick)))
    }}
    fn word(self) -> u64 {{ self.0 }}
}}

{host(tracker_struct)}
{host(tracker_impl)}

struct Active {{
    published: u64,
    packet: Arc<Packet>,
    kicks: [u32; 2],
}}

struct Pair {{
    owner: Option<u64>,
    qids: [u8; 2],
    active: Tracker<Active>,
}}

impl Pair {{
    fn qids(&self) -> [u8; 2] {{ self.qids }}
}}

{host(predecessor_struct)}
{host(deps_struct)}
{host(include_fn)}
{host(deps_impl)}
{host(pair_deps_impl)}

fn make_pkt(status: &Arc<VmStatus>, seq: u64) -> Arc<Packet> {{
    Arc::new(Packet {{
        completion: Completion {{ status: status.clone(), fence_status: 0 }},
        order: Order {{ sequence: seq }},
    }})
}}

fn assert_parity(pair: &Pair, deps: &Dependencies, owner: u64, status: &Arc<VmStatus>, prefix: Option<u64>) {{
    let mut pf = Frontier::new();
    let mut df = Frontier::new();
    pair.collect_dependencies(owner, status, prefix, &mut pf, false).unwrap();
    deps.collect(owner, status, prefix, &mut df, false).unwrap();
    assert_eq!(pf, df, "fragment dependency parity mismatch");

    let mut pt = Frontier::new();
    let mut dt = Frontier::new();
    pair.collect_tiling_dependencies(owner, status, prefix, &mut pt).unwrap();
    deps.collect_tiling(owner, status, prefix, &mut dt).unwrap();
    assert_eq!(pt, dt, "tiling dependency parity mismatch");
}}

fn main() {{
{structural_checks}

    let status = Arc::new(VmStatus);
    let mut pair = Pair {{
        owner: Some(7),
        qids: [10, 11],
        active: Tracker::with_capacity(DEPTH_MAX).unwrap(),
    }};
    let mut deps = Dependencies::new().unwrap();

    // Publish 8 groups one by one, verifying exactly 1 clone / 0 drops per publish
    // and 0 clones / 0 drops on repeated steady-state borrow syncs.
    let mut pkts = Vec::new();
    for i in 1..=8u64 {{
        let p = make_pkt(&status, i);
        pair.active.push(Active {{
            published: i,
            packet: p.clone(),
            kicks: [i as u32, (100 + i) as u32],
        }}).ok().unwrap();
        pkts.push(p);

        reset_counts();
        pair.sync_dependencies_into(&mut deps);
        assert_eq!(counts(), (1, 0), "single publish must clone once and drop zero");
        assert_parity(&pair, &deps, 7, &status, Some(i));

        reset_counts();
        pair.sync_dependencies_into(&mut deps);
        assert_eq!(counts(), (0, 0), "steady-state sync must perform zero clones and zero drops");
    }}
    assert!(deps.contains_packet(&pkts[0]));
    assert!(deps.contains_packet(&pkts[7]));

    // Retire front 1 by 1: 0 clones, 1 drop per retirement.
    for retired in 0..3usize {{
        let popped = pair.active.pop().unwrap();
        drop(popped);
        reset_counts();
        pair.sync_dependencies_into(&mut deps);
        assert_eq!(counts(), (0, 1), "single retire must perform zero clones and one drop");
        assert!(!deps.contains_packet(&pkts[retired]));
        assert_parity(&pair, &deps, 7, &status, Some(100));
    }}

    // Wrap the ring buffer past DEPTH_MAX with interleaved multi-pop + multi-push bursts.
    let mut next_pub = 9u64;
    for _round in 0..25 {{
        // Pop 2, push 3 (while keeping len <= DEPTH_MAX)
        let mut popped = 0usize;
        while popped < 2 && pair.active.len() > 2 {{
            drop(pair.active.pop());
            popped += 1;
        }}
        let mut pushed = 0usize;
        while pushed < 2 && pair.active.room() {{
            let p = make_pkt(&status, next_pub);
            pair.active.push(Active {{
                published: next_pub,
                packet: p,
                kicks: [next_pub as u32, (1000 + next_pub) as u32],
            }}).ok().unwrap();
            next_pub += 1;
            pushed += 1;
        }}
        reset_counts();
        pair.sync_dependencies_into(&mut deps);
        assert_eq!(counts(), (pushed, popped), "burst sync must be exact O(delta)");
        assert_parity(&pair, &deps, 7, &status, Some(next_pub));
    }}

    // Owner release: 0 clones, 0 drops, owner updates to None.
    pair.owner = None;
    reset_counts();
    pair.sync_dependencies_into(&mut deps);
    assert_eq!(counts(), (0, 0), "owner release must not clone or drop");
    assert_parity(&pair, &deps, 7, &status, Some(next_pub));
    let mut empty = Frontier::new();
    deps.collect(7, &status, Some(next_pub), &mut empty, false).unwrap();
    assert!(empty.0.is_empty(), "released owner must not match old owner");

    // Self-healing mismatch: new Pair reuses published ids with distinct Packet Arcs.
    let mut fresh_pair = Pair {{
        owner: Some(9),
        qids: [10, 11],
        active: Tracker::with_capacity(DEPTH_MAX).unwrap(),
    }};
    let existing_first = pair.active.front().unwrap().published;
    let existing_len = pair.active.len();
    let mut fresh_pkts = Vec::new();
    for offset in 0..existing_len {{
        let pub_id = existing_first + offset as u64;
        let p = make_pkt(&status, 500 + offset as u64);
        fresh_pair.active.push(Active {{
            published: pub_id,
            packet: p.clone(),
            kicks: [pub_id as u32, (2000 + pub_id) as u32],
        }}).ok().unwrap();
        fresh_pkts.push(p);
    }}
    fresh_pair.sync_dependencies_into(&mut deps);
    assert!(deps.contains_packet(&fresh_pkts[0]), "distinct packet with same published id must rebuild");
    assert_parity(&fresh_pair, &deps, 9, &status, Some(1000));

    // Full drain clears all retained references.
    let remaining = fresh_pair.active.len();
    fresh_pair.active.clear();
    reset_counts();
    fresh_pair.sync_dependencies_into(&mut deps);
    assert_eq!(counts(), (0, remaining), "full drain must drop every retained packet");
    assert!(!deps.contains_packet(&fresh_pkts[0]));

    println!("PASS g17 incremental render dependencies sync");
}}
'''


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()

    src = build_harness(args.mutation)
    with tempfile.TemporaryDirectory(prefix='g17-render-deps-sync-') as tmp:
        rs = os.path.join(tmp, 'harness.rs')
        bin_path = os.path.join(tmp, 'harness')
        Path(rs).write_text(src)
        c = subprocess.run(['rustc', '--edition=2021', '-O', rs, '-o', bin_path], capture_output=True, text=True)
        if c.returncode != 0:
            sys.stderr.write(c.stderr)
            return 2
        r = subprocess.run([bin_path], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        return r.returncode


if __name__ == '__main__':
    sys.exit(main())
