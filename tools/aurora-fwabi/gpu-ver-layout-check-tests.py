#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The classic GPU firmware structs' #[ver] fields must match the kext facts.

Control: gpu-ver-layout-check.py passes on the tree, binds fw/workqueue.rs and needs
QueueInfo's unk_84_0 gate. Mutations prove it reads both sides: a narrower gate, a gate removed,
a wider field, an access no field starts, a kext access to the listed tail field, and a missing
instantiated combination must each fail.

Usage: tools/aurora-fwabi/gpu-ver-layout-check-tests.py [--mutation NAME]
"""
import argparse
import importlib.util
import json
import shutil
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('chk', ROOT / 'tools/aurora-fwabi/gpu-ver-layout-check.py')
chk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chk)

WQ = 'drivers/gpu/drm/asahi/fw/workqueue.rs'
GATE = '        #[ver(V >= V13_2 && G < G14X)]\n        pub(crate) unk_84_0: u32,\n'
# name -> (file, old, new)
SOURCE_MUTATIONS = {
    'hand-gate': (WQ, GATE, GATE.replace('G < G14X', 'G < G14')),
    'hand-no-gate': (WQ, GATE, '        pub(crate) unk_84_0: u32,\n'),
    'hand-width': (WQ, '        pub(crate) unk_8c: u32,\n', '        pub(crate) unk_8c: u64,\n'),
}


def access(facts, combo, off, width):
    facts['objects']['QueueInfo'][combo]['access'].append([hex(off), width, 'st'])


FACT_MUTATIONS = {
    'fact-access': lambda f: access(f, 'G13 V12_3', 0x3, 4),
    'fact-tail-stored': lambda f: access(f, 'G13 V13_5', 0xb4, 4),
    'fact-combo': lambda f: f.__setitem__('combos', [c for c in f['combos'] if c['gen'] != 'G14X']),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=sorted(SOURCE_MUTATIONS | FACT_MUTATIONS))
    a = ap.parse_args()
    facts = json.loads((ROOT / chk.FACTS).read_text())
    root, tmp = ROOT, None
    if a.mutation in FACT_MUTATIONS:
        FACT_MUTATIONS[a.mutation](facts)
    if a.mutation in SOURCE_MUTATIONS:
        rel, old, new = SOURCE_MUTATIONS[a.mutation]
        tmp = tempfile.TemporaryDirectory()
        root = Path(tmp.name)
        shutil.copytree(ROOT / chk.FW, root / chk.FW)
        (root / chk.MACRO).parent.mkdir(parents=True)
        shutil.copy(ROOT / chk.MACRO, root / chk.MACRO)
        path = root / rel
        text = path.read_text()
        assert text.count(old) == 1, f'mutation {a.mutation} did not apply'
        path.write_text(text.replace(old, new))
    errors, n, proven = chk.check(root, facts)
    print('\n'.join(errors))
    assert not errors, 'the classic GPU firmware structs differ from the kext facts'
    assert n >= 65, f'only {n} kext accesses checked'
    assert proven >= 1, 'no #[ver] gate needed by the facts'
    assert ('fw/workqueue.rs', '#[ver(') in chk.BINDINGS, chk.BINDINGS
    gens, vers, combos = chk.agx_versions(ROOT)
    assert len(combos) == 5 and ('G14X', 'V13_5') in combos, combos
    print(f'PASS: {n} kext accesses, {proven} gates needed; {len(chk.BINDINGS)} files bound')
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
