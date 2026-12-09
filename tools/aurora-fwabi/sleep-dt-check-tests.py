#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The sleep power-state lists must equal the device tree.

Control: every binding of tools/aurora-fwabi/sleep-dt-check.py finds its list
and its PMGR instance and they are equal. Mutations run the check on a copy
of the files with one change and must fail: a word dropped from a list, a
power-controller added to the dtsi, a list word repeated, and two words
joined into one expression (the list must hold integer literals only), a
power-controller with a child node, and a node whose reg was renamed (every
power-controller must give a plain top-level reg).

Usage: tools/aurora-fwabi/sleep-dt-check-tests.py [--mutation NAME]
"""
import argparse
import importlib.util
import re
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('chk', ROOT / 'tools/aurora-fwabi/sleep-dt-check.py')
chk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chk)

H = Path(chk.SOC) / 'sleep-t8112.h'
D = Path(chk.DTS) / 't8112-pmgr.dtsi'


def drop_word(t):
    return re.sub(r'(t8112_ps_all\[\] = \{\s*)0x100, ', r'\1', t, count=1)


def repeat_word(t):
    return re.sub(r'(t8112_ps_aon_all\[\] = \{\s*)0x58, ', r'\g<1>0x58, 0x58, ', t, count=1)


def expression(t):
    return re.sub(r'(t8112_ps_all\[\] = \{\s*0x100), ', r'\1 + ', t, count=1)


def add_node(t):
    return t.replace('&pmgr {', '&pmgr {\n\tps_fwabi_test: power-controller@4ff8 {\n\t\treg = <0x4ff8 4>;\n\t};', 1)


def child_node(t):
    return t.replace('&pmgr {', '&pmgr {\n\tps_fwabi_test: power-controller@4ff8 {\n\t\treg = <0x4ff8 4>;\n'
                     '\t\tsub {\n\t\t\tx;\n\t\t};\n\t};', 1)


def renamed_reg(t):
    return re.sub(r'(power-controller@100 \{[^{}]*?)\breg = ', r'\1vendor,saved-reg = ', t, count=1)


MUTATIONS = {'drop-word': (H, drop_word), 'repeat-word': (H, repeat_word), 'expression': (H, expression),
             'add-node': (D, add_node), 'child-node': (D, child_node), 'renamed-reg': (D, renamed_reg)}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    a = ap.parse_args()
    root = ROOT
    if a.mutation:
        root = Path(tempfile.mkdtemp(prefix='sleep-dt-check-'))
        for rel in {Path(chk.SOC) / h for h, *_ in chk.BINDINGS} | {Path(chk.DTS) / d for _, _, d, _ in chk.BINDINGS}:
            (root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(ROOT / rel, root / rel)
        rel, fn = MUTATIONS[a.mutation]
        before = (root / rel).read_text()
        after = fn(before)
        assert after != before, f'mutation {a.mutation} did not apply'
        (root / rel).write_text(after)
    errors = chk.check(root)
    print('\n'.join(errors))
    assert not errors, 'a power-state list differs from the device tree'
    assert len(chk.BINDINGS) >= 3
    print(f'PASS: {len(chk.BINDINGS)} power-state lists equal their PMGR instance in the device tree')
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
