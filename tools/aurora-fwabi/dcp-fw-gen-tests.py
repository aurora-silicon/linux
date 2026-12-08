#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The DCP facts file must cover every method the 27.2 driver table calls.

Control: every IOMFB_METHOD tag in iomfb_v27.c's dcp_methods_27_2 is a
method of the 27.2 firmware interface in drivers/gpu/drm/apple/dcp-fw-facts.json,
and the generated shape table parses back to the facts. Mutations prove the
check reads the tags: dropping a method the driver calls, or renumbering
every method by one, must fail.

Usage: tools/aurora-fwabi/dcp-fw-gen-tests.py [--work DIR] [--mutation NAME]
"""
import argparse
import importlib.util
import json
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('gen', ROOT / 'tools/aurora-fwabi/dcp-fw-gen.py')
gen = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gen)
SOURCE = gen.DCP / 'iomfb_v27.c'
TABLE = 'dcp_methods_27_2'


def drop_used(methods):
    used = set(gen.driver_tags(SOURCE.read_text(), TABLE))
    gone = sorted(used)[len(used) // 2]
    return [m for m in methods if m[0] != gone]


MUTATIONS = {
    'drop-used': drop_used,
    'renumber': lambda methods: [[f'A{int(t[1:]) + 1:03d}', i, o] for t, i, o in methods],
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work')
    ap.add_argument('--mutation', choices=sorted(MUTATIONS))
    a = ap.parse_args()
    facts = json.loads((gen.DCP / 'dcp-fw-facts.json').read_text())
    iface = facts['interfaces']['27.2']
    if a.mutation:
        iface['methods'] = MUTATIONS[a.mutation](iface['methods'])
    with tempfile.TemporaryDirectory(dir=a.work) as d:
        p = Path(d) / 'facts.json'
        p.write_text(json.dumps(facts))
        methods = gen.load(p, '27.2')
    gen.check(methods, SOURCE.read_text(), TABLE)
    text = gen.emit(methods, '27.2')
    back = {t: (int(i, 16), int(o, 16)) for t, i, o in re.findall(r'\{ "(A\d{3})", (0x[0-9a-f]+), (0x[0-9a-f]+) \}', text)}
    assert back == methods, 'generated shape table does not parse back to the facts'
    print(f'PASS: {len(methods)} 27.2 methods cover the driver table and round-trip')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        tb = e.__traceback__
        while tb.tb_next:
            tb = tb.tb_next
        print(f'FAIL line {tb.tb_lineno} ({Path(tb.tb_frame.f_code.co_filename).name}): {e}')
        sys.exit(1)
