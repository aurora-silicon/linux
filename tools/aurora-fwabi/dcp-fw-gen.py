#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the DCP method size table from drivers/gpu/drm/apple/dcp-fw-facts.json.

The facts give, per firmware interface version, every host-to-firmware
method tag with its input and output payload sizes. The generator prints a
C table of them:

    static const struct dcp_method_shape dcp_v27_2_shapes[] = {
            { "A000", 0x.., 0x.. },
            ...
    };

--check FILE checks the driver's method table for that interface (in FILE,
e.g. iomfb_v27.c's dcp_methods_27_2) against the facts: every tag the
driver calls must be a method of that firmware interface. Sizes are not
compared yet: the driver takes them from its payload structs, which a later
phase checks against these shapes.

Usage: tools/aurora-fwabi/dcp-fw-gen.py [--facts JSON] [--interface 27.2]
       [--check FILE [--table dcp_methods_27_2]]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCP = ROOT / 'drivers/gpu/drm/apple'


def load(path, interface):
    facts = json.loads(Path(path).read_text())
    assert facts.get('kind') == 'dcp', f"{path}: not a DCP facts file (kind {facts.get('kind')!r})"
    methods = facts['interfaces'][interface]['methods']
    out = {}
    for tag, size_in, size_out in methods:
        assert re.fullmatch(r'A\d{3}', tag), f'{tag}: not a method tag'
        assert tag not in out, f'{tag}: listed twice'
        out[tag] = (size_in, size_out)
    return out


def emit(methods, interface):
    name = 'dcp_v' + re.sub(r'[^0-9A-Za-z]', '_', interface) + '_shapes'
    # A method whose payload the scan could not bound (null sizes) has no shape.
    rows = ''.join(f'\t{{ "{t}", {i:#x}, {o:#x} }},\n' for t, (i, o) in sorted(methods.items())
                   if i is not None and o is not None)
    return f'static const struct dcp_method_shape {name}[] = {{\n{rows}}};\n'


def driver_tags(source, table):
    m = re.search(rf'{table}\[\w+\]\s*=\s*\{{(.*?)\n\}};', source, re.S)
    assert m, f'{table}: no such method table'
    return re.findall(r'IOMFB_METHOD\("(A\d{3})"', m[1])


def check(methods, source, table):
    used = driver_tags(source, table)
    assert used, f'{table}: no methods'
    missing = [t for t in used if t not in methods]
    assert not missing, f'{table}: tags not in the firmware interface: {", ".join(missing)}'
    print(f'{table}: all {len(used)} driver tags are methods of the firmware interface ({len(methods)} methods)')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', default=str(DCP / 'dcp-fw-facts.json'))
    ap.add_argument('--interface', default='27.2')
    ap.add_argument('--check', metavar='FILE')
    ap.add_argument('--table', default='dcp_methods_27_2')
    a = ap.parse_args()
    methods = load(a.facts, a.interface)
    if a.check:
        check(methods, Path(a.check).read_text(), a.table)
    else:
        sys.stdout.write(emit(methods, a.interface))


if __name__ == '__main__':
    main()
