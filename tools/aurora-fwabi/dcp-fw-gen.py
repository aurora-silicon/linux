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
driver calls must be a method of that firmware interface. --all checks
every table in BINDINGS against its interface; a table in SHAPE_BASES (a
SoC's renumbering of another table) must also give each method the request
and reply sizes of the base table's tag for it. The pushed payload sizes are
dcp-push-sizes.py's check.

Usage: tools/aurora-fwabi/dcp-fw-gen.py [--facts JSON] [--interface 27.2]
       [--check FILE [--table dcp_methods_27_2] | --all]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCP = ROOT / 'drivers/gpu/drm/apple'

# Every driver method table and the firmware interface it speaks:
# (source in drivers/gpu/drm/apple, table, interface in dcp-fw-facts.json).
BINDINGS = [
    ('iomfb_v12_3.c', 'dcp_methods', '12.3'),
    ('iomfb_v13_3.c', 'dcp_methods', '13.5'),
    ('iomfb_v14_7_tpl.c', 'dcp_methods', '14.7'),
    ('iomfb_v26_6_desktop.c', 'dcp_methods', '26.6.2'),
    ('iomfb_h17p.c', 'dcp_methods', '26.6.2-h17p'),
    ('iomfb_v27.c', 'dcp_methods_27_0', '27.0'),
    ('iomfb_v27.c', 'dcp_methods_27_2', '27.2'),
    ('iomfb_v27.c', 'dcp_methods_27_2_h17p', '27.2-h17p'),
    ('iomfb_v27.c', 'dcp_methods_27_3', '27.3'),
]

# Tables that renumber another table for one SoC's interface:
# (source, table) -> (base table in the same source, base interface). Every
# method such a table names must have, in its interface, the request and reply
# sizes that the base table's tag for the same driver method has in the base
# interface, and the table must name every method the base table names.
SHAPE_BASES = {
    ('iomfb_v27.c', 'dcp_methods_27_2_h17p'): ('dcp_methods_27_2', '27.2'),
}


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


def driver_entries(source, table):
    """{driver method: tag} of a method table."""
    m = re.search(rf'{table}\[\w+\]\s*=\s*\{{(.*?)\n\}};', source, re.S)
    assert m, f'{table}: no such method table'
    return {fn: tag for tag, fn in re.findall(r'IOMFB_METHOD\("(A\d{3})",\s*(\w+)\)', m[1])}


def check_shapes(methods, base_methods, source, table, base_table):
    """A renumbered table: each method's sizes equal those of the base table's tag for it."""
    mine, base = driver_entries(source, table), driver_entries(source, base_table)
    assert set(mine) == set(base), \
        f'{table}: methods differ from {base_table}: {sorted(set(mine) ^ set(base))}'
    bad = [f'{fn} {base[fn]}{base_methods.get(base[fn])} -> {tag}{methods.get(tag)}'
           for fn, tag in sorted(mine.items())
           if None in (methods.get(tag) or (None,)) or methods.get(tag) != base_methods.get(base[fn])]
    assert not bad, f'{table}: sizes differ from {base_table}: {"; ".join(bad)}'
    moved = sum(mine[fn] != base[fn] for fn in mine)
    print(f'{table}: all {len(mine)} methods have the sizes of their {base_table} tag ({moved} renumbered)')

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
    ap.add_argument('--all', action='store_true', help='check every table in BINDINGS')
    a = ap.parse_args()
    if a.all:
        for source, table, interface in BINDINGS:
            check(load(a.facts, interface), (DCP / source).read_text(), table)
            if (source, table) in SHAPE_BASES:
                base_table, base_interface = SHAPE_BASES[(source, table)]
                check_shapes(load(a.facts, interface), load(a.facts, base_interface),
                             (DCP / source).read_text(), table, base_table)
        return
    methods = load(a.facts, a.interface)
    if a.check:
        check(methods, Path(a.check).read_text(), a.table)
    else:
        sys.stdout.write(emit(methods, a.interface))


if __name__ == '__main__':
    main()
