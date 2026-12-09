#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the G17P init-data root and main-configuration layout in
drivers/gpu/drm/asahi/g18/fw/initdata.rs against
drivers/gpu/drm/asahi/gpu-initdata-fields.json.

The facts list, per build and object, the fields ([offset, size]) the macOS
GPU driver stores to when it builds the init data. For the J700G17P profile
(firmware 25G83) this check proves:

  WRITES       every field the driver's root and main encoders write (the
               constant plus an addend, a width, the roles) lies wholly inside
               fields the macOS builder writes in that role's object
  UNWRITTEN    a field the driver deliberately leaves zero is one the builder
               never writes
  SIZES        each role's root size ends exactly at its last written field
  NOT_BUILT    fields the driver writes but the builder does not store to
               directly (written through computed addresses or measured at
               handoff), each with its reason; the check fails if the facts
               start to cover one (move it to WRITES)

Every put_u16/put_u32/put_u64(out, CONST[ + addend]) and out[CONST] in the two
encoders must be in WRITES, NOT_BUILT or OTHER_PROFILE (writes made only for
another profile), so a new driver write cannot go
unchecked. --list also prints the fields the builder writes that the driver
does not.

Usage: tools/aurora-fwabi/gpu-struct-check.py [--facts JSON] [--source FILE] [--list]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / 'drivers/gpu/drm/asahi/g18/fw/initdata.rs'
FACTS = ROOT / 'drivers/gpu/drm/asahi/gpu-initdata-fields.json'
PROFILE = 'J700G17P'
ENCODERS = ('encode_root_for_profile', 'encode_main_config_for_profile')
P, S, B = ('primary',), ('secondary',), ('primary', 'secondary')

# (object, symbol, addend, width, roles): one driver write.
WRITES = [
    ('root', 'ROOT_VERSION', 0, 8, B),
    ('root', 'ROOT_REGION_A', 0, 8, B),
    ('root', 'ROOT_MAIN_CONFIG', 0, 8, B),
    ('root', 'ROOT_REGION_C', 0, 8, B),
    ('root', 'ROOT_INSTANCE_KIND', 0, 4, B),
    ('root', 'ROOT_CONSTANT_2C', 0, 4, B),
    ('root', 'ROOT_PAGE_SIZE', 0, 2, B),
    ('root', 'ROOT_PAGE_BITS', 0, 1, B),
    ('root', 'ROOT_LEVEL_COUNT', 0, 1, B),
    ('root', 'ROOT_LEVELS', 0, 3 * 0x20, B),       # three UAT level descriptors (UAT_LEVEL_DESC_SIZE)
    ('root', 'ROOT_STATUS_A', 0, 8, B),
    ('root', 'ROOT_STATUS_B', 0, 8, P),            # zero for the secondary
    ('root', 'ROOT_SECONDARY_EXTRA_0', 0, 8, S),
    ('root', 'ROOT_SECONDARY_EXTRA_1', 0, 8, S),
    ('main', 'MAIN_FIRMWARE_LOG_ENABLE', 0, 4, B),
    ('main', 'MAIN_HW_DATA', 0, 8, B),
    ('main', 'MAIN_REPEATED_0', 0, 8, B),
    ('main', 'MAIN_REPEATED_1', 0, 8, B),
    ('main', 'MAIN_BUNDLE_VIEWS', 0, 5 * 8, P),    # five unaligned views into the bundle
    ('main', 'MAIN_REGION_VIEWS', 0, 8, P),
    ('main', 'MAIN_REGION_VIEWS', 0x08, 8, B),
    ('main', 'MAIN_REGION_VIEWS', 0x10, 8, P),
    ('main', 'MAIN_REGION_VIEWS', 0x18, 8, B),
    ('main', 'MAIN_REGION_VIEWS', 0x20, 8, P),
    ('main', 'MAIN_PRIMARY_MASK', 0, 4, P),
    ('main', 'MAIN_SECONDARY_KIND', 0, 4, S),
    ('main', 'MAIN_SECONDARY_EXTRA_PTR', 0, 8, S),
]
# (object, symbol, width, roles): left zero by the driver and never written by the builder.
UNWRITTEN = [('root', 'ROOT_ZERO_10', 8, B)]
# (role, symbol): the root size of that role.
SIZES = [('primary', 'ROOT_SIZE_PRIMARY'), ('secondary', 'ROOT_SIZE_SECONDARY')]
# (object, symbol, addend, width, roles, reason): driver writes the builder does not store to directly.
NOT_BUILT = [
    ('main', 'MAIN_CHANNEL_TABLE', 0, 0x20, B, 'channel-table entries are written per channel through a computed '
     'entry address, not by the builder\'s straight-line stores'),
    ('main', 'MAIN_CONTROL_RING', 0, 4, B, 'leading word of the device-control ring, staged at run time'),
    ('main', 'MAIN_PRIMARY_SCALAR_32C', 0, 4, P, 'J700-only scalar measured at handoff; no direct builder store'),
    ('main', 'MAIN_PRIMARY_SCALAR_344', 0, 4, P, 'J700-only scalar measured at handoff; no direct builder store'),
]
# (symbol, addend, reason): encoder writes made only for another profile, outside this check's facts.
OTHER_PROFILE = [
    ('G18G_26A428_MAIN_SECONDARY_POLICY_PTR', 0, 'G18G profiles only (the is_g18g() branch)'),
]
# The generated-inventory view: (file under drivers/gpu/drm/asahi, symbol) this check proves.
BINDINGS = sorted({('g18/fw/initdata.rs', w[1]) for w in WRITES + UNWRITTEN} |
                  {('g18/fw/initdata.rs', s) for _, s in SIZES})


def consts(text):
    """{name: value} of the integer `const NAME: usize = 0x..;` lines."""
    return {m.group(1): int(m.group(2), 16) for m in
            re.finditer(r'^\s*(?:pub\(crate\) )?const (\w+): usize = (0x[0-9a-fA-F_]+);', text, re.M)}


def fn_body(text, name):
    """The brace-balanced body of `fn name(`, or None."""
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


def encoder_writes(text):
    """(symbol, addend) of each constant-addressed write in the two encoders."""
    out = set()
    for name in ENCODERS:
        body = fn_body(text, name)
        if body is None:
            raise SystemExit(f'gpu-struct-check: {name} not found in {SOURCE.name}')
        for m in re.finditer(r'put_u(?:16|32|64)\(\s*out,\s*([A-Z][A-Z0-9_]+)(?:\s*\+\s*(0x[0-9a-fA-F]+))?\s*,', body):
            out.add((m.group(1), int(m.group(2), 16) if m.group(2) else 0))
        for m in re.finditer(r'\bout\[([A-Z][A-Z0-9_]+)\]\s*=', body):
            out.add((m.group(1), 0))
    return out


def covered(fields, start, width):
    """True when every byte of [start, start + width) is inside some field."""
    need = set(range(start, start + width))
    for o, z in fields:
        need -= set(range(o, o + z))
    return not need


def touched(fields, start, width):
    return any(o < start + width and start < o + z for o, z in fields)


def check(text, facts):
    """(errors, notes)."""
    errs, notes = [], []
    c = consts(text)
    build = next((b for b in facts['builds'] if b['profile'] == PROFILE), None)
    if build is None:
        return [f'no facts for profile {PROFILE}'], notes
    obj = {k: [(int(o, 16), z) for o, z in v] for k, v in build['objects'].items()}
    def fields(o, role):
        key = f'{o}_{role}'
        if key not in obj:
            errs.append(f'facts {build["build"]} {build["gpu"]} have no object {key}')
            return []
        return obj[key]
    def val(sym):
        if sym not in c:
            errs.append(f'{sym}: not an integer usize constant in {SOURCE.name}')
        return c.get(sym)
    where = f'{build["build"]} {build["gpu"]}'
    for o, sym, add, width, roles in WRITES:
        v = val(sym)
        if v is None:
            continue
        for role in roles:
            if not covered(fields(o, role), v + add, width):
                errs.append(f'{sym}{f" + {add:#x}" if add else ""} = {v + add:#x} ({width} bytes) is not a field the '
                            f'{where} builder writes in the {role} {o}')
    for o, sym, width, roles in UNWRITTEN:
        v = val(sym)
        if v is None:
            continue
        for role in roles:
            if touched(fields(o, role), v, width):
                errs.append(f'{sym} = {v:#x} is left zero by the driver but the {where} builder writes it ({role} {o})')
    for role, sym in SIZES:
        v = val(sym)
        f = fields('root', role)
        if v is not None and f and v != max(o + z for o, z in f):
            errs.append(f'{sym} = {v:#x}, but the {where} {role} root ends at {max(o + z for o, z in f):#x}')
    for o, sym, add, width, roles, why in NOT_BUILT:
        v = val(sym)
        if v is None:
            continue
        for role in roles:
            if covered(fields(o, role), v + add, width):
                errs.append(f'{sym} = {v + add:#x} is now a field the {where} builder writes ({role} {o}): '
                            f'move it from NOT_BUILT to WRITES')
    known = {(w[1], w[2]) for w in WRITES} | {(n[1], n[2]) for n in NOT_BUILT} | {(x[0], x[1]) for x in OTHER_PROFILE}
    for sym, add in sorted(encoder_writes(text) - known):
        errs.append(f'{sym}{f" + {add:#x}" if add else ""}: an encoder write this check does not classify '
                    f'(add it to WRITES or NOT_BUILT)')
    # builder fields the driver never writes (informational)
    for key, fl in sorted(obj.items()):
        o, role = key.rsplit('_', 1)
        mine = [(c[s] + a, w) for oo, s, a, w, rr in WRITES + [n[:5] for n in NOT_BUILT] if oo == o and role in rr
                and s in c]
        for f in fl:
            if not any(touched([f], s, w) for s, w in mine):
                notes.append(f'{key}: builder writes {f[0]:#x}/{f[1]}, the driver does not')
    return errs, notes


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', type=Path, default=FACTS)
    ap.add_argument('--source', type=Path, default=SOURCE)
    ap.add_argument('--list', action='store_true', help='also print builder fields the driver does not write')
    a = ap.parse_args()
    errs, notes = check(a.source.read_text(), json.loads(a.facts.read_text()))
    if a.list:
        print('\n'.join(notes))
    for e in errs:
        print(f'FAIL: {e}')
    if errs:
        return 1
    n = sum(len(w[4]) for w in WRITES)
    print(f'PASS: {n} driver writes ({len(WRITES)} entries), {len(UNWRITTEN)} zero field, {len(SIZES)} root sizes '
          f'match the {PROFILE} builder fields; {len(NOT_BUILT)} writes not built directly (reasons listed)')
    return 0


if __name__ == '__main__':
    sys.exit(main())
