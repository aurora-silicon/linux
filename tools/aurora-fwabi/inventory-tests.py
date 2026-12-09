#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The inventory must see every generator binding and every rule must match.

Control: tools/aurora-fwabi/inventory.py over this tree marks every GPU
binding, every AVE facts entry and the DCP 27.2 table GENERATED, every
kernel rule finds at least one site, no PLANNED row lacks an owner, every rule names
its input (ipsw, kdk or live; live exactly for CANNOT), and no source line is
claimed by two rules (a site counted twice skews the coverage totals).
With a synthetic aura tree, aura_generated() takes the fw_versions rows whose
release aura's own check binds to a restore image, and none at all when that
check reports an error.
"""
import importlib.util
import json
import sys
import tempfile
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location('inv', ROOT / 'tools/aurora-fwabi/inventory.py')
inv = importlib.util.module_from_spec(spec)
spec.loader.exec_module(inv)


AURA_GEN = '''
import json, re
from pathlib import Path
FAIL = {fail}
def load(path):
    return json.loads(Path(path).read_text())
def rows(source):
    return re.findall(r'\\[(V\\w+)\\]\\s*=\\s*\\{{\\s*V\\w+\\s*,\\s*"([^"]+)"', source), [], []
def check(facts, source):
    return (['row differs'] if FAIL else []), 0, 0
'''


def aura_binding():
    for fail in (False, True):
        aura = Path(tempfile.mkdtemp(prefix='inv-aura-'))
        (aura / 'tools/fwabi').mkdir(parents=True)
        (aura / 'src').mkdir()
        (aura / 'tools/fwabi/aura_fw_gen.py').write_text(AURA_GEN.format(fail=fail))
        (aura / 'tools/fwabi/firmware-facts.json').write_text(json.dumps(
            {'os_releases': [{'release': '1.0', 'build': '1A1', 'iboot': 'iBoot-1'}]}))
        (aura / 'src/firmware.c').write_text('[V1_0] = {V1_0, "1.0"}, [V1_1] = {V1_1, "1.1"},\n')
        got = inv.aura_generated(aura)
        want = set() if fail else {('src/firmware.c', 'V1_0')}
        assert got == want, f'aura_generated with a {"failing" if fail else "passing"} check: {got}'


def main():
    aura_binding()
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
