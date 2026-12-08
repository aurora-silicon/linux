#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The tree's firmware constants must equal what the stored IPSW sweep computed.

Control: the real tree passes against tools/aurora-fwabi/ipsw-sweep.json with
no failure; a changed loaded-image digest and a constant the sweep has not
seen are warnings, not failures. Mutations prove each leg is read: a DCP UUID
edited in the tree, a swept UUID, a changed CRC spelled 0X, a changed GPU
version word in parentheses, a version word the check cannot read, a DCP method the firmware lacks, a GPU
allocation size and a GPU version word must each fail.

Usage: tools/aurora-fwabi/ipsw-sweep-check-tests.py [--work DIR] [--mutation NAME]
"""
import argparse
import copy
import importlib.util
import json
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('chk', ROOT / 'tools/aurora-fwabi/ipsw-sweep-check.py')
chk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chk)
SWEEP = json.loads((ROOT / 'tools/aurora-fwabi/ipsw-sweep.json').read_text())
DISPLAY = 'include/linux/soc/apple/display.h'


def swept_uuid(s):
    return next(e for e in s['identity'] if e['kind'] == 'uuid' and e['file'] == DISPLAY and e['verdict'] == 'MATCH')


def drop_method(s):
    t, builds = next((t, b) for t, b in s['tables'].items() if t.endswith('dcp_methods_27_2'))
    tag = chk.method_tables(ROOT, [t])[t][0]
    for b in builds:
        s['methods'][b].remove(tag)


def bump_sizes(s):
    for chips in s['gpu_abi'].values():
        for r in chips.values():
            r['sizes'][4] += 8


def bump_words(s):
    for chips in s['gpu_abi'].values():
        for r in chips.values():
            r['version_words'] = [w ^ 1 for w in r['version_words']]


SWEEP_MUTATIONS = {
    'swept-uuid': lambda s: swept_uuid(s).update(value='00000000-0000-0000-0000-000000000000'),
    'method': drop_method,
    'alloc-size': bump_sizes,
    'version-word': bump_words,
}
# Tree edits in another valid spelling: a changed value must still be read and compared, never dropped.
TREE_EDITS = {
    'crc-upper-0x': ('drivers/media/platform/apple/ave/ave.h',
                     '#define AVE_FW_TEXT_CRC_T6040_26B123 0x416564e5', '#define AVE_FW_TEXT_CRC_T6040_26B123 0X416564E4'),
    'crc-octal': ('drivers/media/platform/apple/ave/ave.h',
                  '#define AVE_FW_TEXT_CRC_T6040_26B123 0x416564e5', '#define AVE_FW_TEXT_CRC_T6040_26B123 010131262344'),
    'crc-bad-octal': ('drivers/media/platform/apple/ave/ave.h',
                      '#define AVE_FW_TEXT_CRC_T6040_26B123 0x416564e5', '#define AVE_FW_TEXT_CRC_T6040_26B123 089'),
    'word-parens': ('drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs',
                    'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c0;',
                    'COMMON26B123_INITDATA_VERSION_WORD: u64 = (0x0c8b_6339_83a0_04c1);'),
    'word-comment': ('drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs',
                     'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c0;',
                     'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c1 /* edited */;'),
    'word-unreadable': ('drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs',
                        'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c0;',
                        'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c0 | 0;'),
}
TREE_MUTATIONS = {'tree-uuid'} | set(TREE_EDITS)


def tree_with(work, rel, text):
    """A tree holding only @rel (with @text): every other swept constant is absent, which is not a failure."""
    d = Path(tempfile.mkdtemp(dir=work))
    (d / rel).parent.mkdir(parents=True)
    (d / rel).write_text(text)
    return d


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work')
    ap.add_argument('--mutation', choices=sorted(set(SWEEP_MUTATIONS) | TREE_MUTATIONS))
    a = ap.parse_args()
    sweep, tree = copy.deepcopy(SWEEP), ROOT
    with tempfile.TemporaryDirectory(dir=a.work) as work:
        if a.mutation in SWEEP_MUTATIONS:
            SWEEP_MUTATIONS[a.mutation](sweep)
        elif a.mutation == 'tree-uuid':
            e = swept_uuid(sweep)
            text = (ROOT / DISPLAY).read_text()
            assert e['value'] in text
            tree = tree_with(work, DISPLAY, text.replace(e['value'], e['value'][:-1] + ('0' if e['value'][-1] != '0' else '1')))
        elif a.mutation in TREE_EDITS:
            rel, old, new = TREE_EDITS[a.mutation]
            text = (ROOT / rel).read_text()
            assert old in text, f'{a.mutation}: {old} not in {rel}'
            tree = tree_with(work, rel, text.replace(old, new))
        fails, warns, n_id, n_tab, n_gpu = chk.check(tree, sweep)
        assert not fails, f'{len(fails)} failure(s), first: {fails[0]}'
        if a.mutation:
            print('mutation survived')
            return 0
        assert n_id >= 80 and n_tab >= 8 and n_gpu >= 10, f'too little checked: {n_id} {n_tab} {n_gpu}'
        assert not warns, f'warnings on the tree: {warns[0]}'
        # A loaded-image digest that changes is a warning (re-capture), not a failure.
        loaded = next(e for e in sweep['identity'] if e['verdict'].startswith('LOADED') and e['file'].endswith('.rs'))
        text = (ROOT / loaded['file']).read_text()
        old = ', '.join(f'0x{loaded["value"][i:i + 2]}' for i in range(0, 8, 2))
        assert old in text, 'loaded digest not found as written'
        t2 = tree_with(work, loaded['file'], text.replace(old, '0x00, 0x00, 0x00, 0x00', 1))
        f2, w2, _, _, _ = chk.check(t2, sweep)
        assert not f2 and any('loaded-image' in w for w in w2), 'changed loaded digest must warn, not fail'
        # A constant the sweep has not seen is a warning.
        text_new = (ROOT / DISPLAY).read_text() + '\n#define APPLE_T9999_DCP_99Z999_UUID "12345678-1234-1234-1234-123456789ABC"\n'
        t3 = tree_with(work, DISPLAY, text_new)
        f3, w3, _, _, _ = chk.check(t3, sweep)
        assert not f3 and any('not in the sweep' in w for w in w3), 'an unswept constant must warn'
        # Unchanged values with valid inline comments or C11 octal spelling must pass cleanly.
        m5_rel = 'drivers/gpu/drm/asahi/g17/fw/m5/initdata.rs'
        m5_old = 'COMMON26B123_INITDATA_VERSION_WORD: u64 = 0x0c8b_6339_83a0_04c0;'
        m5_text = (ROOT / m5_rel).read_text()
        assert m5_old in m5_text
        t4 = tree_with(
            work, m5_rel,
            m5_text.replace(
                m5_old,
                'COMMON26B123_INITDATA_VERSION_WORD: u64 = /* outer /* ; */ */ 0x0c8b_6339_83a0_04c0 /* unchanged */;',
            ),
        )
        f4, w4, _, _, n_gpu4 = chk.check(t4, sweep)
        assert not f4 and n_gpu4 >= 1 and not any('VERSION_WORD' in w or 'not readable' in w for w in w4), \
            f'unchanged Rust literal with comments must pass cleanly: {f4} {w4} n_gpu={n_gpu4}'
        ave_rel = 'drivers/media/platform/apple/ave/ave.h'
        ave_old = '#define AVE_FW_TEXT_CRC_T6040_26B123 0x416564e5'
        ave_text = (ROOT / ave_rel).read_text()
        assert ave_old in ave_text
        t5 = tree_with(work, ave_rel, ave_text.replace(ave_old, '#define AVE_FW_TEXT_CRC_T6040_26B123 010131262345U /* octal */'))
        f5, w5, n_id5, _, _ = chk.check(t5, sweep)
        assert not f5 and n_id5 >= 1 and not any('AVE_FW_TEXT_CRC' in w or 'not readable' in w for w in w5), \
            f'unchanged C11 octal literal must pass cleanly: {f5} {w5} n_id={n_id5}'
        # Invalid octal must fail cleanly as unreadable rather than raising ValueError.
        t6 = tree_with(work, ave_rel, ave_text.replace(ave_old, '#define AVE_FW_TEXT_CRC_T6040_26B123 089'))
        f6, _, _, _, _ = chk.check(t6, sweep)
        assert any('not readable' in f for f in f6), f'invalid C octal must report unreadable: {f6}'
    print(f'PASS: {n_id} identity constants, {n_tab} DCP method tables, {n_gpu} GPU ABI constants equal the '
          f'{len(sweep["builds"])}-build IPSW sweep; loaded-digest edit and new constant warn')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        tb = e.__traceback__
        while tb.tb_next:
            tb = tb.tb_next
        print(f'FAIL line {tb.tb_lineno} ({Path(tb.tb_frame.f_code.co_filename).name}): {e}')
        sys.exit(1)
