#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The inventory must see every generator binding and every rule must match.

Control: tools/aurora-fwabi/inventory.py over this tree marks every GPU
binding, every AVE facts entry and the DCP 27.2 table GENERATED, every
kernel rule finds at least one site, no PLANNED row lacks an owner, every rule names
its input (ipsw, kdk or live; live exactly for CANNOT), and no source line is
claimed by two rules (a site counted twice skews the coverage totals).
"""
import importlib.util
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('inv', ROOT / 'tools/aurora-fwabi/inventory.py')
inv = importlib.util.module_from_spec(spec)
spec.loader.exec_module(inv)


def main():
    rows = inv.scan({'linux': ROOT, 'aura': None})
    syms, _ = inv.generated()
    gen = {(r['path'], r['symbol']) for r in rows if r['status'] == 'GENERATED'}
    missing = syms - gen
    assert not missing, f'generator bindings the inventory does not see: {sorted(missing)}'
    areas = {r['area'] for r in rows}
    empty = [a for a, which, *_ in inv.RULES if which == 'linux' and a not in areas]
    assert not empty, f'rules that match nothing: {empty}'
    assert all(r['note'] for r in rows if r['status'] in ('PLANNED', 'CANNOT'))
    bad = [a for a, _, _, _, status, _, source in inv.RULES
           if source not in ('ipsw', 'kdk', 'live') or (status == 'CANNOT') != (source == 'live')]
    assert not bad, f'rules whose input is unknown or disagrees with CANNOT: {bad}'
    claims = defaultdict(set)
    for r in rows:
        for n in r['lines']:
            claims[(r['repo'], r['path'], n)].add(r['area'])
    twice = sorted((k, sorted(v)) for k, v in claims.items() if len(v) > 1)
    assert not twice, f'lines two rules count (each site belongs to one rule): {twice[:5]}'
    print(f'PASS: {len(rows)} inventory rows, {len(gen)} GENERATED, every kernel rule matches')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        print(f'FAIL: {e}')
        sys.exit(1)
