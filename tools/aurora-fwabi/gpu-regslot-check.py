#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the GPU firmware 27.2 register tables' SGX windows against the facts.

The 27.2 GPU firmware addresses its MMIO windows through a 60-slot register
table that the host fills (REGISTERS_V27_2* in drivers/gpu/drm/asahi/hw/).
Part of each table is a list of windows at fixed offsets into the GPU's SGX
block. That list is per GPU class and firmware build, and it is in the
restore image: gpu-regslot-facts.json records it for each class. Each
binding below names a hand table and the class it must follow:

- every computed slot is in the hand table as Sgx(offset) with the computed
  size, and its relative address equals its offset;
- every hand Sgx entry with a non-zero relative address is a computed slot.

Hand Sgx entries with relative address 0 that the list does not carry (the
metrology sensors, the AFR clock generator) are SoC windows the host places
itself; they are listed, not failed.

Usage: tools/aurora-fwabi/gpu-regslot-check.py [--root DIR] [--facts FILE]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = 'drivers/gpu/drm/asahi'
FACTS = f'{ASAHI}/gpu-regslot-facts.json'

# (file under drivers/gpu/drm/asahi, table constant, firmware build, GPU class)
BINDINGS = [
    ('hw/t8103.rs', 'REGISTERS_V27_2', '26B123', 'G13G'),
    ('hw/t8112.rs', 'REGISTERS_V27_2', '26B123', 'G14G'),
    ('hw/t602x.rs', 'REGISTERS_V27_2_T6020', '26B123', 'G14X'),
]

INT = r'(?:0x[0-9a-fA-F_]+|\d[\d_]*)'
REG = re.compile(
    rf'reg\(\s*({INT})\s*,\s*(Sgx|Physical)\(\s*({INT})\s*\)\s*,\s*({INT})\s*,\s*({INT})\s*,'
    rf'\s*(None|Some\(\s*{INT}\s*\))\s*,?\s*\)')


def num(s):
    return int(s.replace('_', ''), 0)


def strip_comments(text):
    return re.sub(r'/\*.*?\*/|//[^\n]*', ' ', text, flags=re.S)


def table(text, name):
    """The reg(...) entries of `const NAME: &[RegisterV27_2] = { ... };`."""
    text = strip_comments(text)
    m = re.search(rf'const {re.escape(name)}: &\[RegisterV27_2\] = \{{', text)
    if not m:
        return None
    depth, i = 0, m.end() - 1
    for j in range(i, len(text)):
        if text[j] == '{':
            depth += 1
        elif text[j] == '}':
            depth -= 1
            if depth == 0:
                body = text[i + 1:j]
                break
    else:
        raise ValueError(f'{name}: unbalanced braces')
    inner = re.search(r'&\[(.*)\]', body, re.S)
    if not inner:
        raise ValueError(f'{name}: no entry list')
    entries = [e for e in re.split(r'(?<=\))\s*,\s*(?=reg\()', inner[1].strip().rstrip(',')) if e.strip()]
    rows = []
    for e in entries:
        r = REG.fullmatch(e.strip())
        if not r:
            raise ValueError(f'{name}: entry {e.strip()!r} is not reg(<int>, Sgx|Physical(<int>), <int>, <int>, ...)')
        rows.append((num(r[1]), r[2], num(r[3]), num(r[4]), num(r[5])))
    return rows


def load_facts(path):
    facts = json.loads(Path(path).read_text())
    if facts.get('kind') != 'gpu-regslots':
        raise ValueError(f'{path}: kind is not gpu-regslots')
    out = {}
    for b in facts['builds']:
        for cls, v in b['classes'].items():
            slots = {}
            for slot, off, size in v['sgx_relative']:
                if slot in slots:
                    raise ValueError(f'{path}: {b["build"]} {cls}: slot {slot} twice')
                slots[slot] = (int(off, 0), int(size, 0))
            out[(b['build'], cls)] = slots
    return out


def check(root, facts_path):
    facts = load_facts(facts_path)
    errors, notes, bound = [], [], 0
    for fname, const, build, cls in BINDINGS:
        where = f'{ASAHI}/{fname}:{const}'
        rows = table((Path(root) / ASAHI / fname).read_text(), const)
        if rows is None:
            errors.append(f'{where}: table not found')
            continue
        want = facts.get((build, cls))
        if want is None:
            errors.append(f'{where}: no facts for {build} {cls}')
            continue
        seen = {}
        for slot, base, off, size, rel in rows:
            if slot in seen:
                errors.append(f'{where}: slot {slot} twice')
            seen[slot] = (base, off, size, rel)
        for slot, (off, size) in sorted(want.items()):
            got = seen.get(slot)
            if got is None:
                errors.append(f'{where}: slot {slot} (Sgx {off:#x} + {size:#x}) missing; {build} {cls} has it')
            elif got != ('Sgx', off, size, off):
                errors.append(f'{where}: slot {slot} is {got[0]}({got[1]:#x}) size {got[2]:#x} relative {got[3]:#x}; '
                              f'{build} {cls} has Sgx({off:#x}) size {size:#x} relative {off:#x}')
        for slot, (base, off, size, rel) in sorted(seen.items()):
            if base != 'Sgx' or slot in want:
                continue
            if rel != 0:
                errors.append(f'{where}: slot {slot} Sgx({off:#x}) relative {rel:#x} is not an SGX-relative slot of {build} {cls}')
            else:
                notes.append(f'{where}: slot {slot} Sgx({off:#x}) placed by the host (not in the class list)')
        bound += 1
    return errors, notes, bound


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--root', default=ROOT)
    ap.add_argument('--facts')
    a = ap.parse_args()
    facts = a.facts or Path(a.root) / FACTS
    try:
        errors, notes, bound = check(a.root, facts)
    except (OSError, ValueError, KeyError) as e:
        print(f'FAIL: {e}')
        return 1
    for n in notes:
        print(f'note: {n}')
    for e in errors:
        print(f'FAIL: {e}')
    print(f'{bound}/{len(BINDINGS)} register tables bound, {len(errors)} errors')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
