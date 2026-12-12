#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check stage ordering and the overflow partial-render waits of busy sibling pairs."""
from pathlib import Path
import argparse
import os
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi'
G17 = ROOT / 'g17'


def item(source, signature, attributes=False):
    """The item that starts at `signature`, through its closing brace."""
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    if attributes:
        while source[source.rfind('\n', 0, start - 1) + 1:start].strip().startswith('#['):
            start = source.rfind('\n', 0, start - 1) + 1
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def statement(source, pattern):
    found = re.findall(r'^ *((?:pub\(crate\) )?' + pattern + r'[^;]*;)', source, re.M)
    assert len(found) == 1, (pattern, found)
    return found[0]


def fixture():
    render = (G17 / 'queue/render.rs').read_text()
    pairs = (G17 / 'pairs.rs').read_text()
    kick = (G17 / 'fw/kick.rs').read_text()
    pairs_max = statement((ROOT / 'hw/t8140.rs').read_text(), 'const RENDER_PAIRS_MAX: usize =')
    publish = item(render, 'pub(crate) fn publish(')
    assert 'dependency_types: m5.then_some(' in publish
    calls = re.findall(r'let mut barriers =\s+(render_barriers\([^;]*\));\n', publish)
    assert len(calls) == 1
    call = calls[0]
    kicks = '\n'.join([
        statement(kick, 'const QID_MAX: u8 ='), statement(kick, 'const KICK_TIMESTAMP_BITS: u32 ='), statement(kick, 'const KICK_TIMESTAMP_MASK: u64 ='),
        '#[derive(Copy, Clone, Debug, PartialEq, Eq)]', statement(kick, r'struct KickTimestamp\(u64\)'),
        item(kick, 'pub(crate) struct KickDependency {', True),
        statement(kick, 'const KICK_TIMESTAMP_HALF: u64 ='),
        'impl KickTimestamp {', statement(kick, r'const ZERO: Self = Self\(0\)'),
        statement(kick, 'const FIRST: Self ='),
        item(kick, 'pub(crate) const fn is_later_than('), '}',
        item(kick, 'impl KickDependency {').replace('crate::g17::fw::kick::', '')])
    counts = '\n'.join([
        statement(pairs, 'const MULTI_PAIRS: u8 ='), statement(pairs, 'const COMPUTE_CHANNELS_MAX: usize ='),
        statement(pairs, 'static PAIRS:'), statement(pairs, 'static COMPUTE_CHANNELS:'),
        item(pairs, 'pub(crate) const fn pairs_for_clusters('),
        item(pairs, 'pub(crate) fn select_board('), item(pairs, 'pub(crate) fn per_owner(')])
    counts = counts.replace('crate::g17::fw::m5::initdata::Board', 'crate::Board')
    return r'''
#![allow(warnings)]
mod hw { pub(crate) mod t8140 { pub(crate) mod queues { ''' + pairs_max + r''' } } }
pub struct Board { clusters: u32 }
impl Board { fn compute_channels(&self) -> u8 { 1 } }
mod g17 {
    pub(crate) mod pairs {
        use core::sync::atomic::{AtomicU8, Ordering::Relaxed};
        use crate::hw::t8140::queues::RENDER_PAIRS_MAX;
''' + counts + r'''
    }
    pub(crate) mod hazard { ''' + statement((G17 / 'hazard.rs').read_text(), 'const PUBLICATION_BARRIERS: usize =') + r''' }
    pub(crate) mod fw {
        pub(crate) mod kick { ''' + statement(kick, 'const KICK_DEPENDENCIES: usize =') + ' ' + statement(
            kick, 'const KICK_BARRIERS_MAX: usize =') + r''' }
        pub(crate) mod m5 { pub(crate) mod compute {
        pub(crate) fn explicit_dependency(_: &crate::Board) -> u8 { 3 }
    } } }
}
const ENOSPC: i32 = -28;
type Result<T = ()> = std::result::Result<T, i32>;
''' + kicks + '\n' + statement(render, 'const RENDER_INPUT_SOURCES_MAX: usize =') + '\n' + '#[derive(Copy, Clone)]\n' + item(render, 'pub(crate) struct RenderDependencies {') + '\n' + item(
        render, 'impl RenderDependencies {') + '\n' + item(render, 'struct RenderBarriers {') + '\n' + item(
        render, 'fn render_barriers(') + r'''

struct Pass { fragment_barriers: bool, stage_prefixes: bool }
struct Variant { fragment_busy: bool, m5_commands: bool }
struct Pair { variant: Variant, board: Option<&'static Board> }
impl Pair {
    /// The barriers of a published render: `qids` are its pair's tiling and fragment queues.
    fn publish(&self, pass: &Pass, dependencies: &RenderDependencies, own_tiling: KickDependency,
        qids: [u8; 2]) -> RenderBarriers {
        let m5 = self.variant.m5_commands;
        ''' + call + r'''
    }
}

const TILING: u8 = 4;
const FRAGMENT: u8 = 5;
/// The queues a wait can name: the pair's own fragment queue, another pair's, and compute.
const OTHER_FRAGMENT: u8 = 7;
const OTHER_OWNER: u8 = 9;
const COMPUTE: u8 = 12;
const FRAGMENT_COMPUTE: u8 = 13;
fn kick(qid: u8) -> KickDependency { KickDependency::new(qid, KickTimestamp::FIRST).unwrap() }

/// The queue and class of every wait of the tiling kick, and the queue and class of each fragment wait.
fn waits(pair: &Pair, pass: &Pass, dependencies: &RenderDependencies) -> (Vec<(u8, u8)>, Vec<(u8, u8)>) {
    let barriers = pair.publish(pass, dependencies, kick(TILING), [TILING, FRAGMENT]);
    assert_eq!(barriers.tiling_types[barriers.tiling_count], 1, "the implicit parent's class follows");
    ((0..barriers.tiling_count).map(|i| (barriers.tiling[i].qid(), barriers.tiling_types[i])).collect(),
        (0..barriers.fragment_count).map(|i| (barriers.fragment[i].qid(), barriers.fragment_types[i])).collect())
}

/// A render behind an earlier one of its own pair that also waits for compute: `compute` before
/// tiling, `fragment_compute` before its fragment work only.
fn indirect() -> RenderDependencies {
    let mut waits = RenderDependencies::EMPTY;
    waits.render[0] = kick(FRAGMENT);
    waits.render_count = 1;
    waits.compute[0] = kick(COMPUTE);
    waits.compute_count = 1;
    waits.fragment_compute[0] = kick(FRAGMENT_COMPUTE);
    waits.fragment_compute_count = 1;
    waits
}

fn main() {
    static BOARDS: [Board; 4] = [Board { clusters: 1 }, Board { clusters: 2 }, Board { clusters: 4 }, Board { clusters: 8 }];
    let staged = Pass { fragment_barriers: false, stage_prefixes: true };
    let barriered = Pass { fragment_barriers: true, stage_prefixes: false };
    // The A18 Pro has no M5 board: its count stays as it starts.
    for board in std::iter::once(None).chain(BOARDS.iter().map(Some)) {
        if let Some(board) = board { g17::pairs::select_board(board); }
        let clusters = board.map(|board| board.clusters);
        let several = clusters.is_some_and(|clusters| clusters >= 4);
        assert_eq!(g17::pairs::per_owner() > 1, several, "{clusters:?} clusters");
        let typed = board.is_some();
        let class = if typed { 3 } else { 2 };
        let pair = Pair { variant: Variant { fragment_busy: true, m5_commands: typed }, board };
        let undrained = Pair { variant: Variant { fragment_busy: false, m5_commands: typed }, board };
        for pass in [&staged, &barriered] {
            // A fragment-only compute wait.
            let mut dependencies = indirect();
            let (tiling, fragment) = waits(&pair, pass, &dependencies);
            assert_eq!(fragment, [(TILING, 1), (FRAGMENT, 2), (FRAGMENT_COMPUTE, class)], "the fragment kick keeps every wait");
            // Untyped kicks (A18 Pro / V26A428) encode no class bits, so tiling keeps the
            // same-pair FRAGMENT wait. Typed M5 kicks use class 2 on fragment instead.
            let mut expected = if typed { vec![(COMPUTE, class)] } else { vec![(FRAGMENT, 2), (COMPUTE, class)] };
            if several { expected.push((FRAGMENT_COMPUTE, class)); }
            assert_eq!(tiling, expected, "fragment-only compute wait, {clusters:?} clusters");
            assert_eq!(waits(&undrained, pass, &dependencies).0, [(COMPUTE, class)]);
            // Same-pair and cross-pair attachment overlaps.
            let own_hazard = KickDependency::new(FRAGMENT, KickTimestamp(2)).unwrap();
            dependencies.hazards[0] = own_hazard;
            dependencies.hazards[1] = kick(OTHER_OWNER);
            dependencies.hazard_count = 2;
            let (tiling, fragment) = waits(&pair, pass, &dependencies);
            assert_eq!(fragment, [(TILING, 1), (FRAGMENT, 2), (FRAGMENT_COMPUTE, class), (FRAGMENT, 2), (OTHER_OWNER, 1)]);
            if several { expected.push((OTHER_OWNER, 2)); }
            assert_eq!(tiling, expected, "attachment overlap, {clusters:?} clusters");
            assert_eq!(waits(&undrained, pass, &dependencies).0, [(COMPUTE, class)]);
            if several {
                let untyped = Pair { variant: Variant { fragment_busy: true, m5_commands: false }, board };
                assert_eq!(
                    waits(&untyped, pass, &dependencies).0,
                    [(FRAGMENT, 2), (COMPUTE, class), (FRAGMENT_COMPUTE, class), (FRAGMENT, 2), (OTHER_OWNER, 2)],
                    "untyped multi-pair attachment overlap, {clusters:?} clusters",
                );
            }
            // A fragment wait that names a render of another pair: every count promotes it.
            dependencies.render[1] = kick(OTHER_FRAGMENT);
            dependencies.render_count = 2;
            let (tiling, fragment) = waits(&pair, pass, &dependencies);
            assert_eq!(fragment, [(TILING, 1), (FRAGMENT, 2), (OTHER_FRAGMENT, 1), (FRAGMENT_COMPUTE, class), (FRAGMENT, 2), (OTHER_OWNER, 1)]);
            expected.insert(usize::from(!typed), (OTHER_FRAGMENT, 2));
            assert_eq!(tiling, expected, "another pair's render, {clusters:?} clusters");
            assert_eq!(waits(&undrained, pass, &dependencies).0, [(COMPUTE, class)]);
            dependencies.sibling_in_flight = false;
            let idle = if typed {
                vec![(OTHER_FRAGMENT, 2), (COMPUTE, class)]
            } else {
                vec![(FRAGMENT, 2), (OTHER_FRAGMENT, 2), (COMPUTE, class)]
            };
            assert_eq!(waits(&pair, pass, &dependencies).0, idle);
        }
    }
    println!("PASS g17-render-partial-order");
}
'''


MUTATIONS = {
    'all-pairs-promoted': [
        ('ordered_partial && render_pairs > 1 && dependencies.sibling_in_flight;', 'ordered_partial;'),
    ],
    'indirect-dropped': [
        ('ordered_partial && render_pairs > 1 && dependencies.sibling_in_flight;', 'false;'),
    ],
    'cross-pair-dropped': [
        ('if ordered_partial && (!typed_kicks || dependency.qid() != own_fragment_qid) {', 'if false {'),
    ],
    'own-pair-promoted': [
        ('if ordered_partial && (!typed_kicks || dependency.qid() != own_fragment_qid) {', 'if ordered_partial {'),
    ],
    'untyped-own-pair-dropped': [
        ('if ordered_partial && (!typed_kicks || dependency.qid() != own_fragment_qid) {', 'if ordered_partial && dependency.qid() != own_fragment_qid {'),
    ],
    'own-pair-hazard-promoted': [
        ('if ordered_indirect && (!typed_kicks || hazard.qid() != own_fragment_qid) {', 'if ordered_indirect {'),
    ],
    'untyped-own-pair-hazard-dropped': [
        ('if ordered_indirect && (!typed_kicks || hazard.qid() != own_fragment_qid) {', 'if ordered_indirect && hazard.qid() != own_fragment_qid {'),
    ],
    'untyped-call-typed': [('            m5,', '            true,')],
    'undrained-promoted': [('            self.variant.fragment_busy,', '            true,')],
}


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n', 1)[0])
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = ap.parse_args()
    code = fixture()
    for old, new in MUTATIONS.get(args.mutation, []):
        assert code.count(old) == 1, (args.mutation, code.count(old), old)
        code = code.replace(old, new)
    with tempfile.TemporaryDirectory(prefix='g17-render-partial-') as tmp:
        path = Path(tmp) / 'partial.rs'
        binary = path.with_suffix('')
        path.write_text(code)
        subprocess.run([os.environ.get('RUSTC', 'rustc'), '--edition=2021', str(path), '-o', str(binary)], check=True)
        # A killed mutant exits with the failed assertion in its output.
        result = subprocess.run([str(binary)])
        if result.returncode:
            raise SystemExit(result.returncode)


if __name__ == '__main__':
    main()
