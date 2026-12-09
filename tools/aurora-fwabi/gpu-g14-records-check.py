#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the G14G 27.2 compute stream records in drivers/gpu/drm/asahi/g14_v27_2_abi.rs
against drivers/gpu/drm/asahi/gpu-g14-stream-records.json.

The facts list, per build, the StartCompute, Timestamp and FinishCompute
records the macOS GPU driver writes into a compute stream: the opcode at +0,
how far it advances its stream cursor past the record, and the fields it
stores to. For every build with facts this check proves:

  OPCODES      START_COMPUTE and FINISH_COMPUTE equal the opcodes the driver
               stores at +0
  SIZES        START_COMPUTE_BYTES, TIMESTAMP_BYTES and FINISH_COMPUTE_BYTES
               equal the cursor advance, and each record's last field ends
               there
  FIELDS       each StartCompute word constant (G14G, no start shift) is a
               builder field of its width: a field starts there, or an
               8-byte word sits in either half of a 16-byte store
  LITERALS     every literal-offset write encode_compute makes into the
               Timestamp and FinishCompute records (`at + 0x..`,
               `finish + 0x..`) passes the same field test

Usage: tools/aurora-fwabi/gpu-g14-records-check.py [--facts JSON] [--source FILE]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'drivers/gpu/drm/asahi/g14_v27_2_abi.rs'
FACTS = ROOT / 'drivers/gpu/drm/asahi/gpu-g14-stream-records.json'
ENCODER = 'encode_compute'
OPCODES = [('START_COMPUTE', 'start_compute'), ('FINISH_COMPUTE', 'finish_compute')]
SIZES = [('START_COMPUTE_BYTES', 'start_compute'), ('TIMESTAMP_BYTES', 'timestamp'),
         ('FINISH_COMPUTE_BYTES', 'finish_compute')]
# (record, constant, width): the G14G StartCompute words encode_compute writes.
FIELDS = [
    ('start_compute', 'START_POINTEE', 8),
    ('start_compute', 'START_PARAMETERS', 8),
    ('start_compute', 'START_STATE', 8),
    ('start_compute', 'START_QUEUE', 8),
    ('start_compute', 'START_CONTEXT', 4),
    ('start_compute', 'START_UNK_28', 4),
    ('start_compute', 'START_SLOT', 4),
    ('start_compute', 'START_JOB_PARAMETERS2', 8),
    ('start_compute', 'START_FLAG', 8),
    ('start_compute', 'START_SEQUENCE', 8),
]
# encode_compute's record base variable -> record.
LITERAL_BASES = {'at': 'timestamp', 'finish': 'finish_compute'}
BINDINGS = sorted({('g14_v27_2_abi.rs', s) for s, _ in OPCODES + SIZES} |
                  {('g14_v27_2_abi.rs', f[1]) for f in FIELDS})


def consts(text):
    """{name: value} of `const NAME: usize|u32 = <int>;` lines."""
    return {m.group(1): int(m.group(2).replace('_', ''), 0) for m in
            re.finditer(r'^\s*(?:pub\(crate\) )?const (\w+): (?:usize|u32) = (0x[0-9a-fA-F_]+|\d[\d_]*);', text, re.M)}


def fn_body(text, name):
    m = re.search(r'\bfn ' + re.escape(name) + r'\s*\(', text)
    if not m:
        return None
    i = text.index('{', text.index(')', m.end()))
    depth = 0
    for j in range(i, len(text)):
        depth += {'{': 1, '}': -1}.get(text[j], 0)
        if depth == 0:
            return text[i:j + 1]
    return None


def literal_writes(body):
    """(record, offset, width) of each `put32/put64(stream, <base>[ + 0x..], ..)` with a known base."""
    out = []
    for m in re.finditer(r'put(32|64)\(\s*stream,\s*(\w+)(?:\s*\+\s*(0x[0-9a-fA-F]+))?\s*,', body):
        if m.group(2) in LITERAL_BASES:
            out.append((LITERAL_BASES[m.group(2)], int(m.group(3), 16) if m.group(3) else 0, int(m.group(1)) // 8))
    return out


def is_field(fields, off, width):
    """A field starts at off and holds width bytes, or an 8-byte word fills one half of a 16-byte store."""
    if any(o == off and z >= width for o, z in fields):
        return True
    return width <= 8 and any(z == 16 and off in (o, o + 8) for o, z in fields)


def check(text, facts):
    errs = []
    c = consts(text)
    body = fn_body(text, ENCODER)
    if body is None:
        return [f'{ENCODER} not found in {SOURCE.name}']
    lits = literal_writes(body)
    if not lits:
        errs.append(f'{ENCODER}: no Timestamp/FinishCompute literal writes found')
    for build in facts['builds']:
        where = f'{build["build"]} {build["gpu"]}'
        rec = build['records']
        fields = {k: [(int(o, 16), z) for o, z in v['fields']] for k, v in rec.items()}
        def val(sym):
            if sym not in c:
                errs.append(f'{sym}: not an integer constant in {SOURCE.name}')
            return c.get(sym)
        for sym, r in OPCODES:
            v = val(sym)
            if v is not None and v != rec[r]['opcode']:
                errs.append(f'{sym} = {v}, but the {where} driver stores opcode {rec[r]["opcode"]} at +0 of {r}')
        for sym, r in SIZES:
            v, adv = val(sym), int(rec[r]['advance'], 16)
            if v is not None and v != adv:
                errs.append(f'{sym} = {v:#x}, but the {where} driver advances its stream {adv:#x} past {r}')
            end = max(o + z for o, z in fields[r])
            if end != adv:
                errs.append(f'facts {where}: {r} fields end at {end:#x}, not at the advance {adv:#x}')
        for r, sym, width in FIELDS:
            v = val(sym)
            if v is not None and not is_field(fields[r], v, width):
                errs.append(f'{sym} = {v:#x} ({width} bytes) is not a field the {where} driver stores in {r}')
        for r, off, width in lits:
            if not is_field(fields[r], off, width):
                errs.append(f'{ENCODER} writes {r} +{off:#x} ({width} bytes), not a field the {where} driver stores')
    return errs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', type=Path, default=FACTS)
    ap.add_argument('--source', type=Path, default=SOURCE)
    a = ap.parse_args()
    text = a.source.read_text()
    errs = check(text, json.loads(a.facts.read_text()))
    for e in errs:
        print(f'FAIL: {e}')
    if errs:
        return 1
    lits = literal_writes(fn_body(text, ENCODER))
    print(f'PASS: {len(OPCODES)} opcodes, {len(SIZES)} record sizes, {len(FIELDS)} StartCompute words and '
          f'{len(lits)} Timestamp/FinishCompute literal writes match the builder records')
    return 0


if __name__ == '__main__':
    sys.exit(main())
