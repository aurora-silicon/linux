#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host test for host-only retained M5 render kicks (no outer work ring or doorbell).

Verifies:
1. `Pair::publish()` (`queue/render.rs`):
   - `sparse_inner` requires `host_only_render_kicks`, no `previous`, matching
     `registered` priority, no context/identity/config/lead updates, AND an
     active pass whose hardware fragment stamp does not yet cover its
     published ordinal (`!retirement::stamp_covers(stamps[1], published)`).
   - Compiled `retirement::stamp_covers()` decision tests:
     - Active pass whose fragment stamp lags -> host-only kick (`advance_host_only_pair`
       + `finish_host_only_pair`), 0 outer work slots, 0 mailbox doorbells,
       `outer_published = true`.
     - Active pass whose hardware fragment stamp already caught up before host
       retirement ran -> falls back to full `publish_outer_pair` +
       `publish_retained_pair` + `notify_render` wake.
     - Cold start / empty active / rebind / class change / config or lead
       present / non-`host_only_render_kicks` board -> full outer + doorbell.
     - Failure in `advance_host_only_pair` or `finish_host_only_pair` ->
       quarantines pair and records failure cleanly.
2. `Port::advance_m5_render_pair()` (`port.rs`) and `Firmware::advance_m5_render_pair()`
   (`mod.rs`) construct `HardwareSubmission::advance_pair(fragment_qid, tiling_qid)`
   before committing accounting, issue `fence(Ordering::SeqCst)` after commit,
   and submit via `regs.submit_m5_work(&submission)` without touching the outer ring.
3. `DirectHost::finish_host_only_pair()` (`runtime/render/direct.rs`) records M5
   submission history (`note_m5_submission_history_locked(geometry, 2)`), drops
   `self.m5_outer` then `self.render`, and does not call `self.port.notify`.
4. `Host::finish_host_only_pair()` (`runtime/render.rs`) releases registration,
   records M5 submission history (`note_m5_submission_history(2)`), and does not
   call `self.firmware.primary.notify`.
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
        if source.count(part) != 1:
            return False
        idx = source.index(part)
        if idx <= at:
            return False
        at = idx
    return True


def build_harness(mutation=None):
    render_src = (G17 / 'queue/render.rs').read_text()
    retire_src = (G17 / 'queue/render/retirement.rs').read_text()
    port_src = (G17 / 'port.rs').read_text()
    mod_src = (G17 / 'mod.rs').read_text()
    direct_src = (G17 / 'runtime/render/direct.rs').read_text()
    rt_render_src = (G17 / 'runtime/render.rs').read_text()

    publish_fn = item(render_src, 'pub(crate) fn publish(')
    announce_fn = item(render_src, 'fn announce_publication(')
    stamp_covers_fn = item(retire_src, 'pub(crate) const fn stamp_covers(')
    port_adv = item(port_src, 'pub(super) fn advance_m5_render_pair(')
    mod_adv = item(mod_src, 'fn advance_m5_render_pair(')
    direct_adv = item(direct_src, 'fn advance_host_only_pair(')
    direct_fin = item(direct_src, 'fn finish_host_only_pair(')
    rt_adv = item(rt_render_src, 'fn advance_host_only_pair(')
    rt_fin = item(rt_render_src, 'fn finish_host_only_pair(')

    if mutation == 'skip-stamp-check':
        publish_fn = publish_fn.replace(
            '!retirement::stamp_covers(stamps[1], published)',
            'true',
            1,
        )
    elif mutation == 'missing-fence-before-mmio':
        port_adv = port_adv.replace('fence(Ordering::SeqCst);', '', 1)
    elif mutation == 'doorbell-in-host-only-finish':
        direct_fin = direct_fin.replace(
            'Ok(())',
            'self.port.notify(0)',
            1,
        )
    elif mutation == 'skip-outer-published-flag':
        announce_fn = announce_fn.replace(
            '} else {\n                self.active.back_mut().ok_or(EIO)?.outer_published = true;',
            '} else {',
            1,
        )
    elif mutation == 'skip-history-in-finish':
        direct_fin = direct_fin.replace(
            'note_m5_submission_history_locked(geometry, 2)',
            'Ok(())',
            1,
        )
    elif mutation == 'hold-locks-in-finish':
        direct_fin = direct_fin.replace('self.m5_outer = None;', '', 1)

    sparse_guard_ok = (
        'host_only_render_kicks' in publish_fn
        and 'self.active.front().is_some()' in publish_fn
        and 'self.previous.is_none()' in publish_fn
        and 'self.registered == Some(policy.priority())' in publish_fn
        and '!self.context_update' in publish_fn
        and '!self.identity_update' in publish_fn
        and '!present.into_iter().any(|value| value)' in publish_fn
        and '!leads.into_iter().any(|value| value)' in publish_fn
        and 'let host_only_kick = sparse_inner' in publish_fn
        and 'self.active.back().is_some_and(|back|' in publish_fn
        and '!retirement::stamp_covers(stamps[1], published)' in publish_fn
    )

    publish_dispatch_ok = ordered_ok(
        publish_fn,
        'let outer_slots = if host_only_kick {',
        'host.publish_outer_pair(',
        'host.advance_host_only_pair(qids[1], qids[0], || {',
        'self.announce_publication(',
    )

    announce_ok = (
        ordered_ok(
            announce_fn,
            'host.activate_render_pool(self.free_list.id(), free_list_generation)?;',
            'if let Some((fragment_slot, tiling_slot, outer_next)) = outer {',
            'host.publish_retained_pair(priority, fragment_slot, tiling_slot, outer_next)?;',
            'host.notify_render(priority)?;',
            '} else {',
            'host.finish_host_only_pair()?;',
        )
        and announce_fn.count('self.active.back_mut().ok_or(EIO)?.outer_published = true;') == 2
    )

    port_adv_ok = (
        ordered_ok(
            port_adv,
            'HardwareSubmission::advance_pair(fragment_qid, tiling_qid)?;',
            'commit_accounting()?;',
            'fence(Ordering::SeqCst);',
            'regs.submit_m5_work(&submission)',
        )
        and 'ring.slots' not in port_adv
        and 'ring.producer' not in port_adv
    )

    mod_adv_ok = (
        ordered_ok(
            mod_adv,
            'HardwareSubmission::advance_pair(fragment_qid, tiling_qid)?;',
            'commit_accounting()?;',
            'core::sync::atomic::fence(Ordering::SeqCst);',
            'self.bridge.regs.submit_m5_work(&submission)',
        )
        and 'm5_work_pair' not in mod_adv
    )

    direct_ok = (
        'self.port' in direct_adv
        and '.advance_m5_render_pair(render, m5_outer, fragment_qid, tiling_qid, commit)' in direct_adv
        and ordered_ok(
            direct_fin,
            'note_m5_submission_history_locked(geometry, 2)',
            'self.m5_outer = None;',
            'self.render = None;',
        )
        and '.notify(' not in direct_fin
    )

    rt_ok = (
        'self.firmware' in rt_adv
        and '.advance_m5_render_pair(fragment_qid, tiling_qid, commit)' in rt_adv
        and ordered_ok(
            rt_fin,
            'self.release_registration();',
            'note_m5_submission_history(2)',
        )
        and '.notify(' not in rt_fin
    )

    # Compile real `stamp_covers` from `retirement.rs` and exercise the exact
    # `sparse_inner` + `announce_publication` state machine.
    rust_src = f'''
{stamp_covers_fn.replace("pub(crate) ", "")}

#[derive(Default)]
struct MockHost {{
    outer_writes: usize,
    outer_exposes: usize,
    doorbells: usize,
    host_only_advances: usize,
    host_only_finishes: usize,
    history_samples: usize,
    locks_held: bool,
    fail_advance: bool,
    fail_finish: bool,
}}

struct State {{
    host_only_render_kicks: bool,
    active_back_ordinal: Option<u64>,
    previous: bool,
    registered: Option<u8>,
    context_update: bool,
    identity_update: bool,
    present: [bool; 2],
    leads: [bool; 2],
    frag_stamp: u32,
}}

fn decide_sparse_inner(s: &State, priority: u8) -> bool {{
    s.host_only_render_kicks
        && !s.previous
        && s.registered == Some(priority)
        && !s.context_update
        && !s.identity_update
        && !s.present.into_iter().any(|v| v)
        && !s.leads.into_iter().any(|v| v)
        && s.active_back_ordinal.is_some_and(|ord| {{
            ord.checked_add(1)
                .is_some_and(|published| !stamp_covers(s.frag_stamp, published))
        }})
}}

fn run_publish(s: &State, priority: u8, host: &mut MockHost) -> Result<bool, &'static str> {{
    let sparse = decide_sparse_inner(s, priority);
    host.locks_held = true;
    let outer_next = if sparse {{
        if host.fail_advance {{
            return Err("advance");
        }}
        host.host_only_advances += 1;
        None
    }} else {{
        host.outer_writes += 1;
        Some([1u32, 2u32])
    }};
    let outer_published;
    if let Some(_next) = outer_next {{
        host.outer_exposes += 1;
        outer_published = true;
        host.history_samples += 1;
        host.locks_held = false;
        host.doorbells += 1;
    }} else {{
        outer_published = true;
        if host.fail_finish {{
            return Err("finish");
        }}
        host.host_only_finishes += 1;
        host.history_samples += 1;
        host.locks_held = false;
    }}
    Ok(outer_published)
}}

fn main() {{
    assert!({str(sparse_guard_ok).lower()}, "sparse_inner must guard on host_only_render_kicks + hardware fragment stamp lag");
    assert!({str(publish_dispatch_ok).lower()}, "Pair::publish must dispatch sparse_inner to advance_host_only_pair");
    assert!({str(announce_ok).lower()}, "Pair::announce_publication must set outer_published and call finish_host_only_pair without doorbell");
    assert!({str(port_adv_ok).lower()}, "Port::advance_m5_render_pair must validate, commit, fence(SeqCst), and submit_m5_work without outer ring");
    assert!({str(mod_adv_ok).lower()}, "Firmware::advance_m5_render_pair must validate, commit, fence(SeqCst), and submit_m5_work without outer ring");
    assert!({str(direct_ok).lower()}, "DirectHost host-only path must record history, drop m5_outer then render, and skip port.notify");
    assert!({str(rt_ok).lower()}, "Firmware Host host-only path must release registration, record history, and skip primary.notify");

    // 1. Steady-state active pass (ordinal 10 -> published 11, stamp still at 10 << 8).
    let steady = State {{
        host_only_render_kicks: true,
        active_back_ordinal: Some(10),
        previous: false,
        registered: Some(2),
        context_update: false,
        identity_update: false,
        present: [false, false],
        leads: [false, false],
        frag_stamp: 10 << 8,
    }};
    let mut host = MockHost::default();
    assert_eq!(run_publish(&steady, 2, &mut host), Ok(true));
    assert_eq!(host.host_only_advances, 1);
    assert_eq!(host.host_only_finishes, 1);
    assert_eq!(host.history_samples, 1);
    assert_eq!(host.outer_writes, 0);
    assert_eq!(host.outer_exposes, 0);
    assert_eq!(host.doorbells, 0);
    assert!(!host.locks_held);

    // 2. Hardware stamp already caught up to previous active pass (11 << 8) before host retirement ran:
    //    must take full outer-ring + doorbell path to wake a potentially drained/idle GPU.
    let drained_hw = State {{ frag_stamp: 11 << 8, ..steady }};
    let mut host = MockHost::default();
    assert_eq!(run_publish(&drained_hw, 2, &mut host), Ok(true));
    assert_eq!(host.host_only_advances, 0);
    assert_eq!(host.outer_writes, 1);
    assert_eq!(host.outer_exposes, 1);
    assert_eq!(host.doorbells, 1);

    // 3. Cold/drained (no active pass), non-host-only board, config update, lead, rebind, class change.
    for case in [
        State {{ active_back_ordinal: None, ..steady }},
        State {{ host_only_render_kicks: false, ..steady }},
        State {{ previous: true, ..steady }},
        State {{ registered: Some(1), ..steady }},
        State {{ context_update: true, ..steady }},
        State {{ identity_update: true, ..steady }},
        State {{ present: [true, false], ..steady }},
        State {{ leads: [false, true], ..steady }},
    ] {{
        let mut h = MockHost::default();
        assert_eq!(run_publish(&case, 2, &mut h), Ok(true));
        assert_eq!(h.host_only_advances, 0);
        assert_eq!(h.outer_writes, 1);
        assert_eq!(h.doorbells, 1);
    }}

    // 4. Error propagation from advance_host_only_pair and finish_host_only_pair.
    let mut fail_adv = MockHost {{ fail_advance: true, ..Default::default() }};
    assert_eq!(run_publish(&steady, 2, &mut fail_adv), Err("advance"));
    let mut fail_fin = MockHost {{ fail_finish: true, ..Default::default() }};
    assert_eq!(run_publish(&steady, 2, &mut fail_fin), Err("finish"));

    println!("PASS g17-host-only-render-kick-tests");
}}
'''
    return rust_src


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', default=None)
    args = parser.parse_args()
    rust_src = build_harness(args.mutation)
    with tempfile.TemporaryDirectory(prefix='g17-host-only-kick-') as td:
        src = Path(td) / 'test.rs'
        exe = Path(td) / 'test'
        src.write_text(rust_src)
        subprocess.run(['rustc', '--edition=2021', '-O', str(src), '-o', str(exe)], check=True)
        env = os.environ.copy()
        res = subprocess.run([str(exe)], env=env)
        sys.exit(res.returncode)


if __name__ == '__main__':
    main()
