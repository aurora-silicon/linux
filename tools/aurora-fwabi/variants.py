#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""List the variants of a chip and check that our device trees and GPU drivers cover each.

Apple sells most chips with different numbers of CPU and GPU cores under one
chip id, and often under one board. The restore image cannot tell them apart:
its device trees list the full chip. iBoot removes the CPU nodes of fused-off
cores at start, and the GPU's own core mask register names its enabled cores.
variants.json holds, per board, what the image says (cluster slots) and what
the specification pages say (cores enabled).

  variants.py t6050            the chip's variants and what differs between them
  variants.py all --json       one object per board and variant
  variants.py --check          exit 1 unless every variant is covered:

  tree          the board has a device tree, and every tree of these chips has an entry here
  cpu-nodes     its /cpus hold cores 0..n-1 of every cluster, each with a cpu-map entry
  sleep         the enabled controller profile has room for the CPU inventory at probe
                (not a check that every suspend mode is available on binned parts)
  gpu           a GPU driver has the chip, with at least this many core slots
  memory-controllers
                a controller mask that is fixed in the driver is right for this part's
                memory bandwidth (all controllers present at the chip's highest one)

KNOWN_GAPS are variants known not to be covered. The check prints them, and
fails when one is fixed but still listed.

  --dtb-dir DIR   compiled device trees; without it tree reads the .dts names and
                  cpu-nodes and sleep are not checked
  --adt DIR       adt-collection checkout: compare the clusters with extracted/27.2
                  and count the CPUs of live/
  --aura DIR      aura checkout: check that it has a stack for every CPU of each variant
"""
import argparse
import json
import re
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FACTS = Path(__file__).with_name('variants.json')
DTS = 'arch/arm64/boot/dts/apple'
AURORA = 'drivers/gpu/drm/aurora/chip.rs'
ASAHI = 'drivers/gpu/drm/asahi/hw'
SLEEP = 'drivers/soc/apple'

# M1 and later (T8103, T60xx); the phones' and iPads' trees are older chips
MAC_TREE = re.compile(r't(60|81(0[3-9]|[1-9])|8[2-9])\w*-')

# (chip entry, variant, check): why
KNOWN_GAPS = {
    ('t6050-max', '18c-32g', 'memory-controllers'):
        'the driver tells the GPU firmware that all eight memory cache controllers are there; '
        'the enable mask of the 460 GB/s part has not been read from a Mac',
}


def variant_id(v):
    extra = ''.join(f'-{"" if on else "no-"}{k.replace("_", "-")}' for k, on in v.get('extra', {}).items())
    return f'{sum(v["cpu"])}c-{v["gpu"]}g{extra}'


def rows(facts):
    """(chip entry name, chip, board, variant)"""
    for name, soc in facts['socs'].items():
        for board, variants in soc['boards'].items():
            for v in variants:
                yield name, soc, board, v


def slots(soc):
    return [n for _, n in soc['clusters']] * soc['dies']


def fdt_nodes(blob):
    """(path, {property: bytes}) of a flattened device tree"""
    magic, _, off, strings = struct.unpack_from('>4I', blob)
    if magic != 0xd00dfeed:
        raise ValueError('not a device tree')
    path, out = [], []
    while True:
        tag, = struct.unpack_from('>I', blob, off)
        off += 4
        if tag == 1:
            end = blob.index(b'\0', off)
            path.append(blob[off:end].decode())
            out.append(('/'.join(path) or '/', {}))
            stack = out[-1][1]
            off = (end + 4) & ~3
        elif tag == 2:
            path.pop()
        elif tag == 3:
            size, name = struct.unpack_from('>2I', blob, off)
            name = blob[strings + name:blob.index(b'\0', strings + name)].decode()
            stack[name] = blob[off + 8:off + 8 + size]
            off = (off + 8 + size + 3) & ~3
        elif tag == 9:
            return out
        elif tag != 4:
            raise ValueError(f'bad device tree tag {tag}')


def sleep_controller(nodes):
    """Return the enabled controller's properties, including its ordered compatibles."""
    return next((props for path, props in nodes if re.search(r'/sleep-controller(@|$)', path)
                 and props.get('status', b'okay\0') in (b'okay\0', b'ok\0')), None)


def dt_cpus(nodes):
    """{cluster (Aff1): {core (Aff0)}} of the /cpus nodes, and the cores missing in cpu-map"""
    clusters, handles, mapped = {}, {}, set()
    for path, props in nodes:
        if re.fullmatch(r'/cpus/cpu@[0-9a-f]+', path):
            reg = int.from_bytes(props['reg'], 'big')
            clusters.setdefault(reg >> 8 & 0xff, set()).add(reg & 0xff)
            handles[props.get('phandle', b'')] = path
        elif path.startswith('/cpus/cpu-map/') and 'cpu' in props:
            mapped.add(props['cpu'])
    return clusters, [p for h, p in handles.items() if h not in mapped]


def adt_cpus(text):
    """[CPUs per cluster] of a text dump of an Apple device tree"""
    count = {}
    for node in re.findall(r'^        cpu\d+ \{\n(.*?)^        \}', text, re.M | re.S):
        reg = int(re.search(r'^\s*reg = (\d+)$', node, re.M)[1])
        count[reg >> 8] = count.get(reg >> 8, 0) + 1
    return [count[k] for k in sorted(count)]


class Drivers:
    """What the drivers' sources say about each chip"""

    def __init__(self, root):
        self.root = root
        text = (root / AURORA).read_text()
        self.chips = {int(x, 16) for x in re.findall(
            r'(?:sksm_spec|classic\w*|tier3\w*|\w*spec\w*)\(\s*"[^"]+",\s*(0x[0-9a-f]{4}),', text)}
        self.boards = {}
        for body in re.findall(r'^pub\(crate\) static M5_\w+: M5Board = M5Board \{\n(.*?)^\};', text, re.M | re.S):
            field = dict(re.findall(r'^    (\w+): ([^\n]*?),$', body, re.M))
            mask = re.fullmatch(r'Some\((\w+)\)', field.get('mcc_mask', ''))
            self.boards[field['board'].strip('"')] = (
                int(field.get('gpu_cores', 0)), int(mask[1], 0).bit_count() if mask else None)
        self.asahi = {}
        for path in sorted((root / ASAHI).glob('*.rs')):
            text = path.read_text()
            cores = [int(n) for n in re.findall(r'max_num_cores: (\d+),', text)]
            for part in re.split(r'(?=\bchip_id: 0x)', text)[1:]:
                clusters = re.search(r'max_num_clusters: (\d+),', part)
                if clusters and cores:  # a chip without its own core count takes its Ultra's
                    self.asahi[int(part[9:15], 16)] = int(clusters[1]) * max(cores)

        # Match the same profile as of_device_get_match_data(). A single header
        # can describe both one- and two-die controllers with different limits.
        sleep = (root / SLEEP / 'sleep.c').read_text()
        table = sleep.split('apple_sleep_of_match[] = {', 1)[1].split('};', 1)[0]
        self.sleep_profiles = dict(re.findall(
            r'\.compatible\s*=\s*"([^"]+-sleep)",\s*\.data\s*=\s*&(\w+)', table))

    def gpu(self, soc, v):
        chip = int(soc['chip_id'], 16)
        if 'gpu_board' in soc:
            have, _ = self.boards.get(soc['gpu_board'], (0, None))
            if have < v['gpu']:
                return f'board {soc["gpu_board"]} of {AURORA} has {have} core slots'
        elif chip in self.asahi:
            if self.asahi[chip] < v['gpu']:
                return f'{ASAHI} allows {self.asahi[chip]} cores'
        elif chip not in self.chips:
            return f'no GPU driver has chip {chip:#x}'

    def controllers(self, soc, v):
        _, count = self.boards.get(soc.get('gpu_board'), (0, None))
        top = max((x.get('memory_gbs', 0) for b in soc['boards'].values() for x in b), default=0)
        if count and count > 1 and v.get('memory_gbs', top) < top:
            return (f'{count} controllers fixed in {AURORA}, but {v["memory_gbs"]} of '
                    f'{top} GB/s suggests fewer are present')

    def sleep(self, name, v, controller):
        path = self.root / SLEEP / f'sleep-{name.split("-")[0]}.h'
        text = path.read_text() if path.exists() else ''
        profiles = dict(re.findall(r'struct apple_sleep_soc (\w+) = \{(.*?)^\};', text, re.M | re.S))
        if not any('.check_cpu_inventory = true' in body for body in profiles.values()):
            return
        for compat in controller.get('compatible', b'').decode().split('\0'):
            profile = self.sleep_profiles.get(compat)
            if not profile:
                continue
            if profile not in profiles:
                return f'{path.name} has no profile {profile} for {compat}'
            body = profiles[profile]
            if '.check_cpu_inventory = true' in body:
                limit = re.search(r'\.cpu_count = (\d+)', body)
                if not limit:
                    return f'{profile} has no CPU count'
                if int(limit[1]) < sum(v['cpu']):
                    return f'{profile} takes at most {limit[1]} CPUs'
            return
        return f'no matching sleep profile in {path.name}'


def tree_name(name, board):
    return f'{name.split("-")[0]}-{board}'


def check_cpus(cpus, unmapped, v):
    if unmapped:
        return f'not in cpu-map: {", ".join(unmapped)}'
    have = [cpus[c] for c in sorted(cpus)]
    if len(have) != len(v['cpu']):
        return f'{len(have)} CPU clusters instead of {len(v["cpu"])}'
    for i, (cores, n) in enumerate(zip(have, v['cpu'])):
        if not set(range(n)) <= cores:
            return f'cluster {i} has cores {sorted(cores)}, this Mac has 0 to {n - 1}'


def check(facts, root=ROOT, dtb_dir=None, aura=None):
    """[(chip entry, board, variant id, check, why or None)]"""
    drv, out, trees = Drivers(root), [], {}
    for name, soc, board, v in rows(facts):
        def add(what, why):
            out.append((name, board, variant_id(v), what, why))
        tree = tree_name(name, board)
        dts = root / DTS / f'{tree}.dts'
        add('tree', None if dts.exists() else f'no {tree}.dts')
        if dtb_dir and dts.exists():
            dtb = Path(dtb_dir) / f'{tree}.dtb'
            if dtb.exists():
                nodes = trees[tree] = trees.get(tree) or fdt_nodes(dtb.read_bytes())
                add('cpu-nodes', check_cpus(*dt_cpus(nodes), v))
                controller = sleep_controller(nodes)
                if controller is not None:
                    add('sleep', drv.sleep(name, v, controller))
            else:
                add('cpu-nodes', f'{dtb} not built')
        add('gpu', drv.gpu(soc, v))
        add('memory-controllers', drv.controllers(soc, v))
        if aura:
            add('aura-cpu-start', check_aura(Path(aura), v))
    # Every tree of a chip in the table must have an entry
    known = {tree_name(n, b) for n, _, b, _ in rows(facts)}
    for dts in sorted((root / DTS).glob('*.dts')):
        chip, _, board = dts.stem.partition('-')  # t8112-j413-fw27: the same Mac
        if MAC_TREE.match(dts.stem) and f'{chip}-{board.split("-")[0]}' not in known:
            out.append((chip, board, '?', 'tree', 'no entry in variants.json'))
    return out


def check_aura(aura, v):
    smp = (aura / 'src/smp.c').read_text()
    stacks = re.search(r'#define SECONDARY_STACKS\s+(\d+)', smp + ''.join(
        (aura / 'src' / h).read_text() for h in ('smp.h', 'smp_asm.h') if (aura / 'src' / h).exists()))
    if stacks and int(stacks[1]) < sum(v['cpu']):
        return f'aura has {stacks[1]} CPU stacks'


def check_adt(facts, adt):
    """The clusters against the image's device trees; the CPUs of live ones against the variants"""
    bad, live = [], []
    for path in sorted(Path(adt).glob('extracted/27.2/*.txt')):
        chip, board = path.stem.split('-', 1)
        hits = [s for n, s, b, _ in rows(facts) if tree_name(n, b) == path.stem]
        if not hits:
            if int(chip[1:]) >= 6000:
                bad.append(f'{path.stem}: in the restore image, not in variants.json')
            continue
        have, want = adt_cpus(path.read_text()), slots(hits[0])
        # A T6050 image tree always lists both dies; iBoot drops the one that is not there.
        if have[:len(want)] != want or (len(have) != len(want) and chip != 't6050'):
            bad.append(f'{path.stem}: clusters {have} in the image, {want} in variants.json')
    for path in sorted(Path(adt).glob('live/*/*.txt')):
        found = [(b, v) for n, _, b, v in rows(facts) if tree_name(n, b) == path.stem]
        have = adt_cpus(path.read_text())
        ids = sorted({variant_id(v) for _, v in found if v['cpu'] == have})
        live.append((path.stem, path.parent.name, have, ids))
        if found and not ids:
            bad.append(f'{path.stem} live {path.parent.name}: CPUs {have} are no variant')
    return bad, live


def as_json(facts, results=()):
    seen = {}
    for s in facts['seen_running']:
        seen.setdefault((s['board'], s['variant']), []).append(s['source'])
    out = []
    for name, soc, board, v in rows(facts):
        ident = variant_id(v)
        types = [t for t, _ in soc['clusters']] * soc['dies']
        out.append({
            'board': board, 'soc': name, 'chip_id': soc['chip_id'],
            'board_id': None, 'mcc': None,  # not known from public data: see fields_source
            'variant': f'{soc["name"].replace(" ", "").lower()}-{ident}',
            'cpu': {'clusters': [{'type': t, 'enabled': n, 'full': m} for t, n, m in zip(types, v['cpu'], slots(soc))],
                    'enabled': sum(v['cpu']), 'full': sum(slots(soc))},
            'gpu': {'enabled': v['gpu'], 'full': soc['gpu_slots']}, 'dies': soc['dies'],
            'memory_gbs': v.get('memory_gbs'), 'extra': v.get('extra', {}),
            'tell_apart': 'CPU: device tree (iBoot removes the nodes of absent cores) | GPU: core mask register'
                          + ''.join(f' | {k}: SEP answer' for k in v.get('extra', {})),
            'fields_source': {'cpu.full': 'ipsw', 'cpu.enabled': 'spec-page', 'gpu.enabled': 'spec-page',
                              'memory_gbs': 'spec-page', 'board_id': 'zeroed in the public dumps',
                              'mcc': 'filled in by iBoot, zeroed in the public dumps'},
            'source': v['source'], 'seen_running': seen.get((board, ident), []),
            'checks': [{'stage': 'stage2' if c.startswith('aura') else 'kernel', 'check': c, 'ok': why is None,
                        'why': why or '', 'source': 'variants.py --check'}
                       for n, b, i, c, why in results if (n, b, i) == (name, board, ident)],
        })
    return out


def show(facts, want):
    seen = {(s['board'], s['variant']) for s in facts['seen_running']}
    for name, soc in facts['socs'].items():
        groups = {}
        for n, _, board, v in rows(facts):
            if n == name:
                groups.setdefault(variant_id(v), (v, []))[1].append(
                    board + ('*' if (board, variant_id(v)) in seen else ''))
        if want not in ('all', name, name.split('-')[0]):
            continue
        print(f'{name} ({soc["name"]}, chip {soc["chip_id"]}, {soc["dies"]} die(s)): {len(groups)} variant(s)')
        facts_of = {
            'CPU cores per cluster': (lambda v: ' + '.join(
                f'{n}{t}' for n, (t, _) in zip(v['cpu'], soc['clusters'] * soc['dies'])), 'specification page'),
            'GPU cores': (lambda v: f'{v["gpu"]} of {soc["gpu_slots"]} slots', 'specification page'),
            'memory bandwidth, GB/s': (lambda v: v.get('memory_gbs', '-'), 'specification page'),
            'extra': (lambda v: ', '.join(f'{k}: {x}' for k, x in v.get('extra', {}).items()) or '-', 'read at runtime'),
        }
        for ident, (_, boards) in groups.items():
            print(f'  {ident}: {", ".join(boards)}')
        for label, (get, source) in facts_of.items():
            values = [str(get(v)) for v, _ in groups.values()]
            if len(set(values)) > 1:
                print(f'  differs: {label}: {" | ".join(values)}   [{source}]')
        print('  which GPU cores are off: not in the restore image, read at runtime (core mask register)')
    print('* Linux has run on exactly this one, with a public report')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('soc', nargs='?', default='all')
    ap.add_argument('--json', action='store_true')
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--root', type=Path, default=ROOT)
    ap.add_argument('--facts', type=Path, default=FACTS)
    ap.add_argument('--dtb-dir', type=Path)
    ap.add_argument('--adt', type=Path)
    ap.add_argument('--aura', type=Path)
    args = ap.parse_args()
    facts = json.loads(args.facts.read_text())
    names = {n for n in facts['socs']} | {n.split('-')[0] for n in facts['socs']} | {'all'}
    if args.soc not in names:
        ap.error(f'unknown chip {args.soc}; one of {", ".join(sorted(names))}')
    results = check(facts, args.root, args.dtb_dir, args.aura) if args.check or args.json else []
    if args.json:
        print(json.dumps([x for x in as_json(facts, results)
                          if args.soc in ('all', x['soc'], x['soc'].split('-')[0])], indent=1))
    elif not args.check:
        show(facts, args.soc)
    bad = []
    if args.adt:
        bad, live = check_adt(facts, args.adt)
        for tree, os, have, ids in live:
            print(f'live {os} {tree}: {sum(have)} CPUs {have}: {" or ".join(ids) or "?"}', file=sys.stderr)
    if args.check:
        gaps = set()
        for name, board, ident, what, why in results:
            if not why:
                continue
            if (name, ident, what) in KNOWN_GAPS:
                gaps.add((name, ident, what))
                print(f'KNOWN GAP {name} {board} {ident}: {what}: {why}', file=sys.stderr)
            else:
                bad.append(f'{name} {board} {ident}: {what}: {why}')
        bad += [f'{" ".join(g)}: covered now, remove it from KNOWN_GAPS' for g in KNOWN_GAPS if g not in gaps]
        print(f'{len({r[:3] for r in results})} board variants, {len(results)} checks, '
              f'{len(gaps)} known gap(s), {len(bad)} error(s)', file=sys.stderr)
    for line in bad:
        print(f'NOT COVERED {line}', file=sys.stderr)
    return bool(bad)


if __name__ == '__main__':
    sys.exit(main())
