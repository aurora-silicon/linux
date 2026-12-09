#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the sleep profiles' power-state lists against the device tree.

Some suspend-to-RAM profiles (drivers/soc/apple/sleep-t*.h) carry "every
power-state word" lists: the entry saves and lowers every PMGR domain, and
the wake restores them. Those lists are not captured from a running machine.
They are the reg offsets of the power-controller nodes that the SoC's pmgr
dtsi gives under one PMGR instance, and the dtsi comes from the restore
image's ADT. Each binding below names the list and the instance it must
equal, as a set with no duplicates.

Usage: tools/aurora-fwabi/sleep-dt-check.py [--root DIR]
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOC = 'drivers/soc/apple'
DTS = 'arch/arm64/boot/dts/apple'

# (header under drivers/soc/apple, u32 array, pmgr dtsi, PMGR instance label in it)
BINDINGS = [
    ('sleep-t8112.h', 't8112_ps_all', 't8112-pmgr.dtsi', 'pmgr'),
    ('sleep-t8112.h', 't8112_ps_aon_all', 't8112-pmgr.dtsi', 'pmgr_mini'),
    ('sleep-t8122.h', 't8122_ps_all', 't8122-pmgr.dtsi', 'pmgr'),
    ('sleep-t8122.h', 't8122_ps_aon_all', 't8122-pmgr.dtsi', 'pmgr_mini'),
]


def strip_comments(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', ' ', text, flags=re.S)


def array(text, name):
    m = re.search(rf'static const u32 {re.escape(name)}\[\]\s*=\s*\{{(.*?)\}};', strip_comments(text), re.S)
    if not m:
        return None
    # Only plain integer literals, one per element: anything else (an expression, a macro) would make the
    # literals read here differ from the compiled array.
    items = [x.strip() for x in m[1].split(',')]
    if items and items[-1] == '':
        items.pop()
    for x in items:
        if not re.fullmatch(r'(0[xX][0-9a-fA-F]+|[1-9]\d*|0)[uU]?', x):
            raise ValueError(f'{name}: element {x!r} is not an integer literal')
    return [int(x.rstrip('uU'), 0) for x in items]


def instances(text):
    """PMGR instance label -> power-controller reg offsets, from the &label { ... }; blocks of a pmgr dtsi."""
    out = {}
    for m in re.finditer(r'^&(\w+)\s*\{(.*?)^\};', strip_comments(text), re.S | re.M):
        offs = out.setdefault(m[1], [])
        for n in re.finditer(r'power-controller@([0-9a-fA-F]+)\s*\{([^{}]*)\}', m[2]):
            r = re.search(r'\breg\s*=\s*<\s*(0x[0-9a-fA-F]+|\d+)\s+(0x[0-9a-fA-F]+|\d+)\s*>\s*;', n[2])
            if not r:
                raise ValueError(f'power-controller@{n[1]}: no plain <offset size> reg')
            unit, reg = int(n[1], 16), int(r[1], 0)
            if unit != reg:
                raise ValueError(f'power-controller@{n[1]}: unit address != reg {reg:#x}')
            offs.append(reg)
    return out


def check(root):
    errors = []
    for header, name, dtsi, inst in BINDINGS:
        try:
            have = array((root / SOC / header).read_text(), name)
        except ValueError as e:
            errors.append(f'{header}: {e}')
            continue
        if have is None:
            errors.append(f'{header}: {name} not found')
            continue
        try:
            want = instances((root / DTS / dtsi).read_text()).get(inst)
        except ValueError as e:
            errors.append(f'{dtsi}: {e}')
            continue
        if not want:
            errors.append(f'{dtsi}: no power-controller nodes under &{inst}')
            continue
        if len(set(have)) != len(have):
            errors.append(f'{header}: {name} lists a word twice')
        missing, extra = sorted(set(want) - set(have)), sorted(set(have) - set(want))
        if missing or extra:
            errors.append(f'{header}: {name} != {dtsi} &{inst}: missing {[hex(x) for x in missing]}, '
                          f'not in the DT {[hex(x) for x in extra]}')
    return errors


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', type=Path, default=ROOT)
    a = ap.parse_args()
    errors = check(a.root)
    for e in errors:
        print('MISMATCH', e)
    print(f'{len(BINDINGS) - len(errors)}/{len(BINDINGS)} power-state lists equal the device tree')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
