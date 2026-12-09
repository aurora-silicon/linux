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
    return [int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\b\d+\b', m[1])]


def instances(text):
    """PMGR instance label -> power-controller reg offsets, from the &label { ... }; blocks of a pmgr dtsi."""
    out = {}
    for m in re.finditer(r'^&(\w+)\s*\{(.*?)^\};', strip_comments(text), re.S | re.M):
        offs = out.setdefault(m[1], [])
        for n in re.finditer(r'power-controller@([0-9a-fA-F]+)\s*\{[^{}]*?reg\s*=\s*<\s*(0x[0-9a-fA-F]+|\d+)', m[2]):
            unit, reg = int(n[1], 16), int(n[2], 0)
            if unit != reg:
                raise ValueError(f'power-controller@{n[1]}: unit address != reg {reg:#x}')
            offs.append(reg)
    return out


def check(root):
    errors = []
    for header, name, dtsi, inst in BINDINGS:
        have = array((root / SOC / header).read_text(), name)
        if have is None:
            errors.append(f'{header}: {name} not found')
            continue
        want = instances((root / DTS / dtsi).read_text()).get(inst)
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
