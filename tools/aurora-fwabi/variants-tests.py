#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check variants.py on this tree, on small device trees, and with a variant broken on purpose."""
import argparse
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

    # Only a disabled inventory can be present without a matching sleep profile.
    disabled = ('/sleep-controller@1000', {'status': b'disabled\0'})
    assert var.sleep_controller([disabled]) is None
    assert var.sleep_controller([('/sleep-controller', {})]) == {}
    for status in (b'okay\0', b'ok\0'):
        props = {'status': status}
        assert var.sleep_controller([disabled, ('/sleep-controller@2000', props)]) == props

    # The same header also has two 18-core profiles. Match by compatible,
    # never the first or largest CPU count in the file.
    drv = var.Drivers(var.ROOT)
    dual = {'compatible': b'apple,t6050-ultra-sleep\0'}
    single = {'compatible': b'apple,t6050-max-sleep\0apple,t6050-sleep\0'}
    for part in facts['socs']['t6050-ultra']['boards']['j775d']:
        assert drv.sleep('t6050-ultra', part, dual) is None
        assert 'at most 18' in drv.sleep('t6050-ultra', part, single)
    ordered = {'compatible': dual['compatible'] + single['compatible']}
    assert drv.sleep('t6050-ultra', {'cpu': [36]}, ordered) is None
    assert 'at most 36' in drv.sleep('t6050-ultra', {'cpu': [37]}, dual)
    assert drv.sleep('t6050', {'cpu': [18]}, single) is None
    assert drv.sleep('t6050', {'cpu': [18]}, {})

    # aura needs a stack for every CPU
    ultra = facts['socs']['t6050-ultra']['boards']['j775d'][1]
    with tempfile.TemporaryDirectory() as tmp:
        src = Path(tmp) / 'src'
        src.mkdir()
        (src / 'smp.c').write_text('#define SECONDARY_STACKS 36\n')
        assert var.check_aura(Path(tmp), ultra) is None
        (src / 'smp.c').write_text('#define SECONDARY_STACKS 32\n')
        assert 'stacks' in var.check_aura(Path(tmp), ultra)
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
