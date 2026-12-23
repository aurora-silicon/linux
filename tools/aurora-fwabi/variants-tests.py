#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check variants.py on this tree, on small device trees, and with a variant broken on purpose."""
import argparse
import copy
import importlib.util
import json
import struct
import sys
import tempfile
from pathlib import Path

spec = importlib.util.spec_from_file_location('variants', Path(__file__).with_name('variants.py'))
var = importlib.util.module_from_spec(spec)
spec.loader.exec_module(var)


def fdt(cores, mapped=None):
    """A device tree with /cpus/cpu@<reg> for each reg, and cpu-map entries for `mapped`"""
    strings = b'reg\0phandle\0cpu\0'

    def begin(name):
        raw = name.encode() + b'\0'
        return struct.pack('>I', 1) + raw + b'\0' * (-len(raw) % 4)

    def prop(off, data):
        return struct.pack('>3I', 3, len(data), off) + data
    end = struct.pack('>I', 2)
    body = begin('') + begin('cpus')
    for i, reg in enumerate(cores):
        body += begin(f'cpu@{reg:x}') + prop(0, struct.pack('>Q', reg)) + prop(4, struct.pack('>I', i + 1)) + end
    body += begin('cpu-map')
    for i in range(len(cores)) if mapped is None else mapped:
        body += begin(f'core{i}') + prop(12, struct.pack('>I', i + 1)) + end
    body += end + end + end + struct.pack('>I', 9)
    head = struct.pack('>10I', 0xd00dfeed, 40 + len(body) + len(strings), 40, 40 + len(body), 0, 17, 16, 0,
                       len(strings), len(body))
    return head + body + strings


def cpus(cores, want, mapped=None):
    return var.check_cpus(*var.dt_cpus(var.fdt_nodes(fdt(cores, mapped))), {'cpu': want})


MUTATIONS = {
    # more GPU cores than the driver has slots for
    'gpu-cores': lambda f: f['socs']['t6050-pro']['boards']['j714s'][0].update(gpu=21),
    # a chip no driver has
    'new-chip': lambda f: f['socs']['t8132'].update(chip_id='0x8199'),
    # a board without a device tree
    'no-tree': lambda f: f['socs']['t6030']['boards'].update(j999=f['socs']['t6030']['boards']['j514s']),
    # a device tree without an entry
    'no-entry': lambda f: f['socs']['t6034']['boards'].pop('j514m'),
    # a part with fewer memory controllers than the driver's fixed mask
    'controllers': lambda f: f['socs']['t6050-ultra']['boards']['j775d'][0].update(memory_gbs=900) or
    f['socs']['t6050-ultra']['boards']['j775d'][1].update(memory_gbs=1200),
}


def errors(facts):
    return [r for r in var.check(facts) if r[4] and (r[0], r[2], r[3]) not in var.KNOWN_GAPS]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--mutation', choices=[*MUTATIONS, 'stale-gap'])
    arg = ap.parse_args().mutation
    facts = json.loads(var.FACTS.read_text())
    if arg in MUTATIONS:
        MUTATIONS[arg](facts)
    bad = errors(facts)
    hit = {(r[0], r[2], r[3]) for r in var.check(facts) if r[4]}
    gaps = set(var.KNOWN_GAPS) | ({('t8103', '8c-8g', 'gpu')} if arg == 'stale-gap' else set())
    bad += [f'stale known gap {g}' for g in gaps - hit]
    print(*bad, sep='\n')
    assert not bad, 'a variant is not covered'

    # Enabled cores fit the chip, on every row, and the ids of one board differ
    ids = {}
    for name, soc, board, v in var.rows(facts):
        assert len(v['cpu']) == len(var.slots(soc)), (name, board)
        assert all(0 < n <= m for n, m in zip(v['cpu'], var.slots(soc))), (name, board)
        assert 0 < v['gpu'] <= soc['gpu_slots'], (name, board)
        assert v['source'], (name, board)
        ids.setdefault((name, board), []).append(var.variant_id(v))
    assert all(len(x) == len(set(x)) for x in ids.values())
    for s in facts['seen_running']:
        assert any(s['board'] == b and s['variant'] in x for (_, b), x in ids.items()), s
    assert len(var.as_json(facts)) == sum(map(len, ids.values()))
    small = next(x for x in var.as_json(facts) if x['board'] == 'k114s' and x['cpu']['enabled'] == 15)
    assert small['variant'] == 'm5pro-15c-16g' and small['cpu']['full'] == 18 and small['seen_running']

    # The device tree side: a smaller part needs only the first cores of each cluster
    full = [0, 1, 0x100, 0x101, 0x10200, 0x10201]
    assert cpus(full, [2, 2, 2]) is None
    assert cpus(full, [1, 2, 1]) is None
    assert 'cluster 1' in cpus([0, 1, 0x100, 0x10200, 0x10201], [2, 2, 2])
    assert 'cluster 0' in cpus([0, 2, 0x100, 0x101], [2, 2])  # a hole
    assert 'clusters' in cpus(full, [2, 2])
    assert 'cpu-map' in cpus(full, [2, 2, 2], range(5))

    # aura's M6 start code refuses fewer cores; the same code with the limit lifted does not
    small, whole = facts['socs']['t8152']['boards']['j833ct']
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'src'
        src.mkdir()
        code = ('#define SECONDARY_STACKS 36\nstatic int smp_init_t8152(void)\n{\n'
                '    if (present != 0xfff || boot_cpu < 0)\n        return -1;\n}\n')
        (src / 'smp.c').write_text(code)
        assert 'without exactly 12' in var.check_aura(Path(tmp), 't8152', None, small)
        assert var.check_aura(Path(tmp), 't8152', None, whole) is None
        (src / 'smp.c').write_text(code.replace('present != 0xfff || ', ''))
        assert var.check_aura(Path(tmp), 't8152', None, small) is None
        ultra = copy.deepcopy(facts['socs']['t6050-ultra']['boards']['j775d'][1])
        (src / 'smp.c').write_text(code.replace('36', '32'))
        assert 'stacks' in var.check_aura(Path(tmp), 't6050-ultra', None, ultra)
    print(f'PASS: {sum(map(len, ids.values()))} board variants')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        tb = e.__traceback__
        while tb.tb_next:
            tb = tb.tb_next
        print(f'FAIL line {tb.tb_lineno} ({Path(tb.tb_frame.f_code.co_filename).name}): {e}')
        sys.exit(1)
