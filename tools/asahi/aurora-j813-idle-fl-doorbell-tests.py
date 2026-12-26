#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for J813 idle freelist release wait and render split-doorbell rules.

Compiles production `IdleFlEntry`, `IdleFlSlot`, `IdleFlClaim`, `IdleFlTable`
(`drivers/gpu/drm/aurora/fw.rs`) and `DoorbellKey`, `sksm_render_doorbell_dm`,
`sksm_render_cfg_identity_update`, `may_defer_doorbell`,
`next_shares_split_doorbell`, `sksm_render_may_defer_doorbell`,
`next_freelist_gen`, `finish_claimed_idle_fl_release`
(`drivers/gpu/drm/aurora/queue.rs`) against host stubs, alongside structural
ordering checks on `Queue::submit_sksm_render()`,
`SksmRenderGraph::await_idle_fl_release()`,
`SksmRenderGraph::release_freelist_if_needed()`, and
`Firmware::restore_posted_idle_fl_slot()`.
"""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
AURORA = ROOT / 'drivers/gpu/drm/aurora'

MUTATIONS = (
    'drop-wait-before-commit',
    'drop-devctl-wait',
    'drop-db-flush',
    'drop-needs-reconfig',
    'drop-restore-posted',
    'drop-poison-on-timeout',
    'drop-j813-split-doorbell',
    'break-hal400-shared-doorbell',
)


def item(source: str, signature: str) -> str:
    if source.count(signature) != 1:
        print(f'FAIL line 40: expected 1 match for {signature!r}, got {source.count(signature)}',
              file=sys.stderr)
        sys.exit(1)
    start = source.index(signature)
    opening = source.index('{', start)
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def check(cond: bool, line: int, msg: str) -> None:
    if not cond:
        print(f'FAIL line {line}: {msg}', file=sys.stderr)
        sys.exit(1)


def ordered_ok(source: str, *parts: str) -> bool:
    pos = -1
    for part in parts:
        idx = source.find(part, pos + 1)
        if idx < 0:
            return False
        pos = idx
    return True


def build_harness(mutation: str | None) -> str:
    fw_src = (AURORA / 'fw.rs').read_text()
    queue_src = (AURORA / 'queue.rs').read_text()

    idle_entry = '#[derive(Copy, Clone, Debug, PartialEq, Eq)]\n' + item(
        fw_src, 'pub(crate) struct IdleFlEntry'
    )
    idle_slot = '#[derive(Copy, Clone, Debug, PartialEq, Eq)]\n' + item(
        fw_src, 'pub(crate) enum IdleFlSlot'
    )
    idle_claim = '#[derive(Copy, Clone, Debug, PartialEq, Eq)]\n' + item(
        fw_src, 'pub(crate) enum IdleFlClaim'
    )
    idle_table = item(fw_src, 'pub(crate) struct IdleFlTable')
    idle_impl = item(fw_src, 'impl IdleFlTable {').replace('#[cfg(CONFIG_KUNIT = "y")]\n', '')

    doorbell_key = '#[derive(Copy, Clone, Debug, PartialEq, Eq)]\n' + item(
        queue_src, 'pub(crate) struct DoorbellKey'
    )
    doorbell_key_impl = item(queue_src, 'impl DoorbellKey {')
    render_dm = item(queue_src, 'pub(crate) const fn sksm_render_doorbell_dm(')
    cfg_update = item(queue_src, 'pub(crate) const fn sksm_render_cfg_identity_update(')
    may_defer = item(queue_src, 'pub(crate) fn may_defer_doorbell(')
    next_shares = item(queue_src, 'pub(crate) fn next_shares_split_doorbell(')
    render_defer = item(queue_src, 'pub(crate) fn sksm_render_may_defer_doorbell(')
    next_fl_gen = item(queue_src, 'pub(crate) const fn next_freelist_gen(')
    finish_idle_fl = item(queue_src, 'pub(crate) fn finish_claimed_idle_fl_release(')

    await_fn = item(queue_src, '    fn await_idle_fl_release(')
    release_fn = item(queue_src, '    fn release_freelist_if_needed(')
    submit_fn = item(queue_src, '    fn submit_sksm_render<\'a>(')
    restore_fn = item(fw_src, '    pub(crate) fn restore_posted_idle_fl_slot(')

    if mutation == 'drop-wait-before-commit':
        old = (
            '        if crate::fw::sksm_idle_render_freelist_release(self.spec) {\n'
            '            sr.await_idle_fl_release(db)?;\n'
            '        }\n'
            '        rollback.commit();'
        )
        new = (
            '        rollback.commit();\n'
            '        if crate::fw::sksm_idle_render_freelist_release(self.spec) {\n'
            '            sr.await_idle_fl_release(db)?;\n'
            '        }'
        )
        check(old in submit_fn, 114, 'vacuous mutation: drop-wait-before-commit')
        submit_fn = submit_fn.replace(old, new, 1)
    elif mutation == 'drop-devctl-wait':
        needle = 'let consumed = self.fw.wait_sksm_devctl_seq_consumed(posted_seq);'
        check(needle in await_fn, 118, 'vacuous mutation: drop-devctl-wait')
        await_fn = await_fn.replace(needle, 'let consumed = true;', 1)
    elif mutation == 'drop-db-flush':
        needle = '            db.flush();\n'
        check(needle in await_fn, 122, 'vacuous mutation: drop-db-flush')
        await_fn = await_fn.replace(needle, '', 1)
    elif mutation == 'drop-needs-reconfig':
        needle = '    *needs_reconfig = true;\n'
        check(needle in finish_idle_fl, 126, 'vacuous mutation: drop-needs-reconfig')
        finish_idle_fl = finish_idle_fl.replace(needle, '', 1)
    elif mutation == 'drop-restore-posted':
        needle = '                self.fw.restore_posted_idle_fl_slot(self.slot_id, posted_seq);\n'
        check(needle in await_fn, 130, 'vacuous mutation: drop-restore-posted')
        await_fn = await_fn.replace(needle, '', 1)
    elif mutation == 'drop-poison-on-timeout':
        needle = '                self.ctx.poison();\n'
        check(needle in await_fn, 134, 'vacuous mutation: drop-poison-on-timeout')
        await_fn = await_fn.replace(needle, '', 1)
    elif mutation == 'drop-j813-split-doorbell':
        needle = 'let busy = rend_busy && (dm == 2 || next_shares_split_doorbell(false, next));'
        check(needle in render_defer, 138, 'vacuous mutation: drop-j813-split-doorbell')
        render_defer = render_defer.replace(needle, 'let busy = rend_busy;', 1)
    elif mutation == 'break-hal400-shared-doorbell':
        needle = 'let busy = rend_busy && (dm == 2 || next_shares_split_doorbell(false, next));'
        check(needle in render_defer, 142, 'vacuous mutation: break-hal400-shared-doorbell')
        render_defer = render_defer.replace(
            needle, 'let busy = rend_busy && next_shares_split_doorbell(false, next);', 1
        )

    check(
        ordered_ok(
            submit_fn,
            'if crate::fw::sksm_idle_render_freelist_release(self.spec) {',
            'sr.await_idle_fl_release(db)?;',
            'rollback.commit();',
            'let cfg_update = sksm_render_cfg_identity_update(is_first, sr.needs_reconfig);',
        ),
        154,
        'submit_sksm_render must await idle freelist release before rollback.commit() and cfg_update',
    )
    check(
        ordered_ok(
            await_fn,
            'if let Some(posted_seq) = self.fw.claim_idle_fl_slot(self.slot_id) {',
            'db.flush();',
            'let consumed = self.fw.wait_sksm_devctl_seq_consumed(posted_seq);',
            'finish_claimed_idle_fl_release(',
            'self.fw.restore_posted_idle_fl_slot(self.slot_id, posted_seq);',
            'self.ctx.poison();',
            'return Err(EIO);',
        ),
        167,
        'await_idle_fl_release must flush db, wait devctl consumption, restore Posted and poison on failure',
    )
    check(
        ordered_ok(
            release_fn,
            'if let Some(posted_seq) = self.fw.claim_idle_fl_slot(self.slot_id) {',
            'let released = self.fw.wait_sksm_devctl_seq_consumed(posted_seq);',
            'self.fw.restore_posted_idle_fl_slot(self.slot_id, posted_seq);',
            'self.ctx.poison();',
        ),
        177,
        'release_freelist_if_needed must restore Posted and poison on unconsumed wait',
    )
    check(
        ordered_ok(
            restore_fn,
            'let mut tbl = self.idle_fl.lock();',
            'if self.is_healthy() && !self.sksm_parked.load(Ordering::Acquire) {',
            'tbl.restore_posted(slot_id, posted_seq);',
        ),
        186,
        'restore_posted_idle_fl_slot must bind lock and gate on healthy & unparked',
    )
    check(
        ordered_ok(
            submit_fn,
            '} else if j813 {',
            'let dm = sksm_render_doorbell_dm(true, !is_hal400);',
            'let next = cmds.get(ci + 1);',
            'db.publish(',
            'DoorbellKey { compute: false, dm, prio },',
            'sksm_render_may_defer_doorbell(dm, rend_busy, next, false),',
        ),
        198,
        'submit_sksm_render J813 branch must route deferral through sksm_render_may_defer_doorbell',
    )

    code = '\n\n'.join([
        idle_entry,
        idle_slot,
        idle_claim,
        idle_table,
        idle_impl,
        doorbell_key,
        doorbell_key_impl,
        render_dm,
        cfg_update,
        may_defer,
        next_shares,
        render_defer,
        next_fl_gen,
        finish_idle_fl,
    ])
    code = code.replace('pub(crate) ', 'pub ')

    return f'''
#![allow(dead_code, non_upper_case_globals)]
type Error = i32;
type Result<T = ()> = std::result::Result<T, Error>;
const EIO: Error = -5;
const SKSM_RENDER_GRAPH_SLOTS: usize = 32;

mod uapi {{
    pub const drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE: u32 = 1;
    pub const drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER: u32 = 2;
}}

#[derive(Copy, Clone, Debug)]
pub struct DecodedCmd {{
    pub pkt_type: u16,
    pub has_timestamps: bool,
}}

{code}

#[cfg(test)]
mod tests {{
    use super::*;

    fn cmd(pkt_type: u32, has_timestamps: bool) -> DecodedCmd {{
        DecodedCmd {{ pkt_type: pkt_type as u16, has_timestamps }}
    }}

    #[test]
    fn idle_fl_finish_updates_gen_and_reconfig() {{
        let mut fl_gen = 7u64;
        let mut needs_reconfig = false;
        let mut plan_pool_used = true;

        assert_eq!(
            finish_claimed_idle_fl_release(&mut fl_gen, &mut needs_reconfig, &mut plan_pool_used, false),
            Err(EIO),
        );
        assert_eq!((fl_gen, needs_reconfig, plan_pool_used), (7, false, true));
        assert!(!sksm_render_cfg_identity_update(false, needs_reconfig));

        assert_eq!(
            finish_claimed_idle_fl_release(&mut fl_gen, &mut needs_reconfig, &mut plan_pool_used, true),
            Ok(()),
        );
        assert_eq!((fl_gen, needs_reconfig, plan_pool_used), (8, true, false));
        assert!(sksm_render_cfg_identity_update(false, needs_reconfig));

        let mut wrap = u64::MAX;
        assert_eq!(
            finish_claimed_idle_fl_release(&mut wrap, &mut needs_reconfig, &mut plan_pool_used, true),
            Ok(()),
        );
        assert_eq!(wrap, 1);
    }}

    #[test]
    fn idle_fl_restore_posted_preserves_pending_release() {{
        let mut tbl = IdleFlTable::new();
        let entry = IdleFlEntry {{
            ta_qid: 0, fs_qid: 1, fl_gen: 7, fl_slot: 3, ta_prod: 6, fs_prod: 6,
        }};
        tbl.arm(2, entry);
        assert!(tbl.queue_armed_if(|q| q == 1));
        assert_eq!(tbl.begin_next_queued(), Some((2, entry)));
        tbl.finish_posting(2, Some(42));
        assert_eq!(tbl.claim_fast(2), IdleFlClaim::Released(42));
        assert_eq!(tbl.slot(2), IdleFlSlot::Inactive);

        tbl.restore_posted(2, 42);
        assert!(!tbl.has_pending());
        assert_eq!(tbl.slot(2), IdleFlSlot::Posted {{ posted_seq: 42 }});
        assert_eq!(tbl.claim_fast(2), IdleFlClaim::Released(42));

        tbl.arm(3, entry);
        tbl.restore_posted(3, 99);
        assert_eq!(tbl.slot(3), IdleFlSlot::Armed(entry));
    }}

    #[test]
    fn j813_and_g17p_render_split_doorbell_never_defers_into_compute() {{
        let rc = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, false);
        let rc_ts = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, true);
        let cc = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE, false);

        for dm in [sksm_render_doorbell_dm(true, true), sksm_render_doorbell_dm(false, false)] {{
            assert_eq!(dm, 0);
            assert!(sksm_render_may_defer_doorbell(dm, true, Some(&rc), false));
            assert!(!sksm_render_may_defer_doorbell(dm, true, Some(&cc), false));
            assert!(!sksm_render_may_defer_doorbell(dm, true, Some(&rc_ts), false));
            assert!(!sksm_render_may_defer_doorbell(dm, false, Some(&rc), false));
            assert!(!sksm_render_may_defer_doorbell(dm, true, None, false));
        }}

        let j813_rend = DoorbellKey {{ compute: false, dm: sksm_render_doorbell_dm(true, true), prio: 1 }};
        let comp = DoorbellKey {{ compute: true, dm: 2, prio: 1 }};
        assert!(!j813_rend.same_message(&comp));
    }}

    #[test]
    fn hal400_render_shared_doorbell_coalesces_into_compute() {{
        let rc = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, false);
        let rc_ts = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_RENDER, true);
        let cc = cmd(uapi::drm_aurora_pkt_type_DRM_AURORA_PKT_COMPUTE, false);
        let dm = sksm_render_doorbell_dm(true, false);
        assert_eq!(dm, 2);
        assert!(sksm_render_may_defer_doorbell(dm, true, Some(&rc), false));
        assert!(sksm_render_may_defer_doorbell(dm, true, Some(&cc), false));
        assert!(!sksm_render_may_defer_doorbell(dm, true, Some(&rc_ts), false));
        assert!(!sksm_render_may_defer_doorbell(dm, false, Some(&cc), false));
        assert!(!sksm_render_may_defer_doorbell(dm, true, None, false));

        let hal400_rend = DoorbellKey {{ compute: false, dm, prio: 1 }};
        let comp = DoorbellKey {{ compute: true, dm: 2, prio: 1 }};
        assert!(hal400_rend.same_message(&comp));
    }}
}}
'''


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('--mutation', choices=MUTATIONS)
    args = ap.parse_args()

    src = build_harness(args.mutation)
    with tempfile.TemporaryDirectory(prefix='aurora-j813-idle-fl-') as td:
        rs = Path(td) / 'test.rs'
        exe = Path(td) / 'test'
        rs.write_text(src)
        rustc = os.environ.get('HOSTRUSTC') or os.environ.get('RUSTC') or 'rustc'
        cp = subprocess.run(
            [rustc, '--edition=2021', '--test', str(rs), '-o', str(exe)],
            capture_output=True, text=True,
        )
        if cp.returncode != 0:
            sys.stderr.write(cp.stdout + cp.stderr)
            return cp.returncode
        run = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stdout.write(run.stdout)
        sys.stderr.write(run.stderr)
        return run.returncode


if __name__ == '__main__':
    sys.exit(main())
