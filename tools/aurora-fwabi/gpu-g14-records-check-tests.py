#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The G14G 27.2 compute stream records must match what the macOS driver writes.

Control: tools/aurora-fwabi/gpu-g14-records-check.py passes on this tree.
Mutations prove each path is read: a changed StartCompute opcode, a changed
FinishCompute size, a misplaced StartCompute word, a misplaced FinishCompute
literal write, a facts cursor advance that moved, and a dropped facts field
must each fail.

Usage: tools/aurora-fwabi/gpu-g14-records-check-tests.py [--mutation NAME]
"""
import argparse
import copy
import importlib.util
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('chk', ROOT / 'tools/aurora-fwabi/gpu-g14-records-check.py')
chk = importlib.util.module_from_spec(spec)
spec.loader.exec_module(chk)


def sub_const(text, name, value):
    new, n = re.subn(r'(const ' + name + r': (?:usize|u32) = )(?:0x[0-9a-fA-F_]+|\d+);', rf'\g<1>{value};', text)
    assert n == 1, name
    return new


def rec(facts, name):
    return facts['builds'][0]['records'][name]


FACT_MUTATIONS = {
    'fact-advance': lambda f: rec(f, 'timestamp').__setitem__('advance', '0x50'),
    'fact-field': lambda f: rec(f, 'start_compute').__setitem__(
        'fields', [x for x in rec(f, 'start_compute')['fields'] if x[0] != '0x158']),
}
DRIVER_MUTATIONS = {
    'hand-opcode': lambda t: sub_const(t, 'START_COMPUTE', '13'),
    'hand-size': lambda t: sub_const(t, 'FINISH_COMPUTE_BYTES', '0x88'),
    'hand-field': lambda t: sub_const(t, 'START_SLOT', '0x32'),
    'hand-literal': lambda t: t.replace('put32(stream, finish + 0x5c,', 'put32(stream, finish + 0x5e,', 1),
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=sorted(FACT_MUTATIONS | DRIVER_MUTATIONS))
    a = ap.parse_args()
    facts = json.loads(chk.FACTS.read_text())
    text = chk.SOURCE.read_text()
    if a.mutation in FACT_MUTATIONS:
        facts = copy.deepcopy(facts)
        FACT_MUTATIONS[a.mutation](facts)
    if a.mutation in DRIVER_MUTATIONS:
        new = DRIVER_MUTATIONS[a.mutation](text)
        assert new != text, f'mutation {a.mutation} did not apply'
        text = new
    errors = chk.check(text, facts)
    print('\n'.join(errors))
    assert not errors, 'the G14G stream records differ from the builder records'
    lits = chk.literal_writes(chk.fn_body(text, chk.ENCODER))
    assert len(lits) >= 18, f'only {len(lits)} literal writes parsed'
    assert ('g14_v27_2_abi.rs', 'START_SEQUENCE') in chk.BINDINGS
    print(f'PASS: {len(chk.BINDINGS)} G14G stream constants bound, {len(lits)} literal writes checked')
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
