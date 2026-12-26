#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test: finished M5 compute work is found without its stamp event.

M5 retires compute on its completion stamp alone and does not poll before the
stamp covers the front command, so the stamp's event is what leads to a pass.
The real polling predicates (queue/compute.rs), stamp comparison
(queue/compute/retirement.rs) and both timer arming blocks of
`runtime_event_turn()` (runtime/events.rs) run in a small model of the event
worker. A command whose event is taken before its stamp is visible, or whose
event never comes, must retire within two housekeeping intervals instead of at
the scheduler watchdog, without the 20 kHz polling of a pending stamp and
without a change on the graphs that poll from the completion record on.
--mutation removes one part of that and must fail.
"""
import argparse
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
G17 = ROOT / 'drivers/gpu/drm/asahi/g17'
RESCAN = re.compile(r'\s*\.or_else\(\|\| \{?\s*compute_rescan_delay\([^{}]*?\)\s*\}?\)(?=\s*\{)')
MUTATIONS = ['no-rescan', 'fast-path-only', 'slow-path-only', 'every-graph', 'fast-polling']


def item(source, signature):
    assert source.count(signature) == 1, signature
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def arming_blocks(turn):
    """The two statements that arm the housekeeping timer: fast path, slow path."""
    blocks = []
    for call in re.finditer(r'deferred_housekeeping_delay\(', turn):
        start = turn.rindex('if let Some(delay)', 0, call.start())
        end = turn.index('}', turn.index('self.queue_housekeeping(delay);', start)) + 1
        blocks.append(turn[start:end])
    assert len(blocks) == 2, len(blocks)
    return blocks


def harness(mutation):
    events = (G17 / 'runtime/events.rs').read_text()
    compute = (G17 / 'queue/compute.rs').read_text()
    retirement = (G17 / 'queue/compute/retirement.rs').read_text()
    timeout = (G17 / 'timeout.rs').read_text()
    fast, slow = arming_blocks(item(events, 'fn runtime_event_turn('))
    consts = '\n'.join(re.findall(r'^const (?:HOUSEKEEPING|COMPUTE_RESCAN)_NS: u64 = .*;$',
                                  events, re.M))
    # Absent before the rescan existed: the model then shows the stall.
    rescan = item(events, 'fn compute_rescan_delay(') if 'fn compute_rescan_delay(' in events else ''

    def change(text, old, new):
        assert old in text, (mutation, old)
        return text.replace(old, new, 1)

    if mutation == 'no-rescan':
        rescan = change(rescan, 'stamp_only && compute_in_flight', 'false')
    elif mutation == 'every-graph':
        rescan = change(rescan, 'stamp_only && compute_in_flight', 'compute_in_flight')
    elif mutation == 'fast-polling':
        consts = change(consts, 'COMPUTE_RESCAN_NS: u64 = HOUSEKEEPING_NS',
                        'COMPUTE_RESCAN_NS: u64 = 50_000')
    elif mutation == 'fast-path-only':
        slow, count = RESCAN.subn('', slow)
        assert count == 1
    elif mutation == 'slow-path-only':
        fast, count = RESCAN.subn('', fast)
        assert count == 1

    return f'''
#![allow(dead_code, unused_variables)]
use std::cell::Cell;
{consts}
{re.search(r"pub.crate. const POLL_MS: u32 = .*;", timeout).group(0)}
{item(events, 'fn deferred_housekeeping_delay(')}
{rescan}
mod retirement {{ {item(retirement, 'pub(crate) const fn stamp_covers(')} }}

const KICK: u64 = 10;
struct Cursors(bool);
impl Cursors {{ fn consumed(&self, _: u32, _: u32) -> Result<bool, ()> {{ Ok(self.0) }} }}
struct Graph {{ m5: bool, stamp: u32, consumed: bool }}
impl Graph {{
    fn stamp(&self) -> Result<u32, ()> {{ Ok(self.stamp) }}
    fn cursors(&self) -> Result<Cursors, ()> {{ Ok(Cursors(self.consumed)) }}
}}
#[derive(Clone, Copy)]
struct Ticket {{ kick: u64, item_producer: u32, item_count: u32 }}
struct Active {{ observed: Option<u8>, ticket: Option<Ticket> }}
struct Ring(Active);
impl Ring {{ fn front(&self) -> Option<&Active> {{ Some(&self.0) }} }}
struct Queue {{
    configuration: Option<u8>, quarantined: bool, retire_pending: bool, graph: Graph, active: Ring,
}}
impl Queue {{
    {item(compute, 'pub(crate) fn retirement_polling(&self) -> bool')}
    {item(compute, 'fn front_finished(&self) -> bool')}
}}

struct Init(bool);
impl Init {{ fn is_m5(&self) -> bool {{ self.0 }} }}
struct Firmware {{ init: Init }}
struct Scan {{ in_flight: bool }}
struct Direct {{ publishing: bool }}
#[derive(Default)]
struct Shared {{ now: Cell<u64>, timer: Cell<Option<u64>> }}
impl Shared {{
    // A delayed work that is already pending keeps its expiry.
    fn queue_housekeeping(&self, delay: u64) {{
        if self.timer.get().is_none() {{ self.timer.set(Some(self.now.get() + delay)); }}
    }}
    fn fast(&self, firmware: &Firmware, in_flight: bool, last_hk: u64) {{
        let (scan, direct, now) = (Scan {{ in_flight }}, Direct {{ publishing: false }}, self.now.get());
        {fast}
    }}
    fn slow(&self, firmware: &Firmware, in_flight: bool, housekeeping: bool, last_hk: u64) {{
        let (compute, direct, now) = (in_flight, Direct {{ publishing: false }}, self.now.get());
        {slow}
    }}
}}

struct Outcome {{ retired: u64, passes: u32, timer: bool }}

/// One command stays in flight after a pass at time 0, with the GPU saturated so that the idle
/// check arms nothing. Its record, stamp and event (if any) come at the given times (ns).
fn run(m5: bool, slow: bool, record: u64, stamp: u64, event: Option<u64>) -> Outcome {{
    let shared = Shared::default();
    let firmware = Firmware {{ init: Init(m5) }};
    let mut queue = Queue {{
        configuration: None, quarantined: false, retire_pending: false,
        graph: Graph {{ m5, stamp: ((KICK - 1) as u32) << 8, consumed: false }},
        active: Ring(Active {{ observed: None,
            ticket: Some(Ticket {{ kick: KICK, item_producer: 1, item_count: 64 }}) }}),
    }};
    let watchdog = u64::from(POLL_MS) * 1_000_000;
    let (mut event, mut poll, mut passes, mut armed) = (event, None, 0, false);
    loop {{
        let now = shared.now.get();
        passes += 1;
        if now >= record {{
            queue.active.0.observed = Some(1);
            queue.graph.consumed = true;
        }}
        if now >= stamp {{ return Outcome {{ retired: now, passes, timer: armed }}; }}
        queue.retire_pending = queue.front_finished();
        if queue.retirement_polling() {{ poll = Some(now + 50_000); }}
        if slow {{ shared.slow(&firmware, true, true, now) }} else {{ shared.fast(&firmware, true, now) }}
        armed |= shared.timer.get().is_some();
        let next = [event, poll, shared.timer.get(), Some(watchdog)].into_iter().flatten().min().unwrap();
        for wake in [&mut event, &mut poll] {{ if *wake == Some(next) {{ *wake = None; }} }}
        if shared.timer.get() == Some(next) {{ shared.timer.set(None); }}
        shared.now.set(next);
    }}
}}

fn main() {{
    const US: u64 = 1_000;
    let bound = 2 * HOUSEKEEPING_NS;
    for slow in [false, true] {{
        // The usual order: the event's own pass retires the command.
        let usual = run(true, slow, 30 * US, 36 * US, Some(37 * US));
        assert_eq!((usual.retired, usual.passes), (37 * US, 2));
        // The event's pass runs before the stamp is visible.
        let early = run(true, slow, 30 * US, 40 * US, Some(36 * US));
        assert!(early.retired <= bound, "slow={{slow}}: early event retired after {{}} us", early.retired / US);
        // The event never comes.
        let lost = run(true, slow, 30 * US, 40 * US, None);
        assert!(lost.retired <= bound, "slow={{slow}}: lost event retired after {{}} us", lost.retired / US);
        // A stamp held back for long is not polled for at a high rate.
        let held = run(true, slow, 30 * US, 40_000 * US, Some(40_001 * US));
        assert!(held.passes <= 12, "slow={{slow}}: {{}} passes for one pending stamp", held.passes);
        // Other graphs poll from the record on and arm no timer.
        let other = run(false, slow, 30 * US, 40 * US, Some(36 * US));
        assert!(other.retired <= 100 * US && !other.timer);
        // Nothing in flight: the housekeeping delay is unchanged.
        let idle = Shared::default();
        idle.now.set(1_000_000);
        let firmware = Firmware {{ init: Init(true) }};
        if slow {{ idle.slow(&firmware, false, true, 0) }} else {{ idle.fast(&firmware, false, 0) }}
        assert_eq!(idle.timer.get(), (!slow).then_some(HOUSEKEEPING_NS));
    }}
    println!("PASS g17-m5-compute-rescan-tests");
}}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=MUTATIONS)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='g17-m5-compute-rescan-') as td:
        source, binary = Path(td) / 'test.rs', Path(td) / 'test'
        source.write_text(harness(args.mutation))
        subprocess.run([os.environ.get('HOSTRUSTC', 'rustc'), '--edition=2021', '-O',
                        '-o', str(binary), str(source)], check=True)
        sys.exit(subprocess.run([str(binary)]).returncode)


if __name__ == '__main__':
    main()
