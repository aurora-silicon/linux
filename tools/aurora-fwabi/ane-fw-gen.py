#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the ANE firmware build table from drivers/accel/ane/ane-fw-facts.json.

Each fact entry (SoC, macOS build) gives what iBoot preloads (TEXT and DATA
sizes, TEXT IOVA; DATA follows TEXT), the TEXT sections the loader fills
(env) and the code pin (SHA-256 of TEXT with those sections zeroed). The
generator prints, per entry, the code-pin array and the platform fields:

    static const u8 ane_<soc>_code_<build>[] = { ... };
    .preload_dva = { TEXT, TEXT + text_size },
    .preload_size = { text_size, data_size },
    .text_code_pin = ane_<soc>_code_<build>,
    .text_env = { { off, len }, ... },

--check FILE compares every entry with the hand-written table in FILE
(ane_fw_platform.c): the pin bytes and the platform initializer that points
at the pin. Phase 1 of the move to generated tables: the facts must equal
what the driver carries today before any table is replaced.

Usage: tools/aurora-fwabi/ane-fw-gen.py [--facts JSON] [--check FILE]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def num(x):
    return int(x, 0) if isinstance(x, str) else x


def load(path):
    out = []
    facts = json.loads(Path(path).read_text())
    assert facts.get('kind') == 'ane', f"{path}: not an ANE facts file (kind {facts.get('kind')!r})"
    for e in facts['builds']:
        pin = bytes.fromhex(e['code_pin'])
        assert len(pin) == 32, f"{e['soc']} {e['build']}: code pin is not 32 bytes"
        text, data, dva = num(e['text_size']), num(e['data_size']), num(e['text_dva'])
        env = [(num(o), num(n)) for o, n in e['env']]
        for o, n in env:
            assert o + n <= text, f"{e['soc']} {e['build']}: env {o:#x}+{n:#x} past TEXT {text:#x}"
        out.append({'name': f"ane_{e['soc']}_code_{e['build']}", 'pin': pin, 'text': text, 'data': data,
                    'dva': (dva, dva + text), 'env': env})
    return out


def emit(b):
    rows = [', '.join(f'0x{x:02x}' for x in b['pin'][i:i + 8]) for i in range(0, 32, 8)]
    env = ', '.join(f'{{ {o:#x}, {n:#x} }}' for o, n in b['env'])
    return '\n'.join([f"static const u8 {b['name']}[] = {{"] + [f'\t{r},' for r in rows] + ['};', '',
                     f"\t.preload_dva = {{ {b['dva'][0]:#x}, {b['dva'][1]:#x} }},",
                     f"\t.preload_size = {{ {b['text']:#x}, {b['data']:#x} }},",
                     f"\t.text_code_pin = {b['name']},",
                     f'\t.text_env = {{ {env} }},', ''])


def hand(src, name):
    """The pin bytes and the fields of the initializer whose text_code_pin is @name."""
    m = re.search(rf'static const u8 {name}\[\]\s*=\s*\{{([^}}]*)\}}', src)
    assert m, f'{name}: no such pin array'
    pin = bytes(int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]{2})', m[1]))
    init = None
    for blk in re.finditer(r'struct ane_fw_platform \w+ = \{(.*?)\n\};', src, re.S):
        if re.search(rf'\.text_code_pin\s*=\s*{name}\s*,', blk[1]):
            init = blk[1]
    assert init, f'{name}: no platform uses it as text_code_pin'

    def pair(field):
        f = re.search(rf'\.{field}\s*=\s*\{{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\}}', init)
        assert f, f'{name}: no {field}'
        return int(f[1], 16), int(f[2], 16)

    env = re.search(r'\.text_env\s*=\s*\{((?:\s*\{[^{}]*\}\s*,?)*)\s*\}', init)
    assert env, f'{name}: no text_env'
    envs = [(int(o, 16), int(n, 16)) for o, n in re.findall(r'\{\s*(0x[0-9a-fA-F]+)\s*,\s*(0x[0-9a-fA-F]+)\s*\}', env[1])]
    return {'pin': pin, 'dva': pair('preload_dva'), 'size': pair('preload_size'), 'env': envs}


def check(builds, src):
    for b in builds:
        h = hand(src, b['name'])
        assert h['pin'] == b['pin'], f"{b['name']}: code pin differs"
        assert h['size'] == (b['text'], b['data']), f"{b['name']}: preload_size {h['size']} != facts"
        assert h['dva'] == b['dva'], f"{b['name']}: preload_dva {h['dva']} != facts"
        assert h['env'] == b['env'], f"{b['name']}: text_env {h['env']} != facts {b['env']}"
        print(f"{b['name']}: generated == hand (pin, preload_dva, preload_size, text_env)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', default=str(ROOT / 'drivers/accel/ane/ane-fw-facts.json'))
    ap.add_argument('--check', metavar='FILE')
    a = ap.parse_args()
    builds = load(a.facts)
    if a.check:
        check(builds, Path(a.check).read_text())
    else:
        sys.stdout.write('\n'.join(emit(b) for b in builds))


if __name__ == '__main__':
    main()
