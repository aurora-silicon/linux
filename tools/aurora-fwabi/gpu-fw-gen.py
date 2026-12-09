#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate the GPU InitData interface tables from drivers/gpu/drm/asahi/gpu-fw-facts.json.

Each fact entry (firmware build, GPU) gives the 24-entry InitData allocation
size table (indexed like the driver's ALLOC_* constants), the root version
word and the main secondary kind. A build may say "same_as" another: its
interface is unchanged.

Default: print, per entry, the Rust constants the driver would include:

    pub(crate) const FWABI_<GPU>_<BUILD>_ALLOCATION_SIZES: [usize; N] = [...];
    pub(crate) const FWABI_<GPU>_<BUILD>_VERSION_WORD: u64 = ...;
    pub(crate) const FWABI_<GPU>_<BUILD>_MAIN_SECONDARY_KIND: u32 = ...;

--check DIR compares the facts with the hand-written tables under DIR
(drivers/gpu/drm/asahi): every binding below names a driver constant, array,
u16 version array or fixed-size struct and the fact it must equal. Phase 1 of
the move to generated tables: the facts must equal what the driver carries
today. --coverage prints which facts no driver table carries yet.

Usage: tools/aurora-fwabi/gpu-fw-gen.py [--facts JSON] [--check DIR] [--coverage]
"""
import argparse
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
ASAHI = ROOT / 'drivers/gpu/drm/asahi'

# (file under drivers/gpu/drm/asahi, driver name, form, build, GPU, fact).
# fact: 'sizes' (whole table), 'word', 'kind', or an allocation index name.
BINDINGS = [
    ('g17/fw/m5/initdata.rs', 'ABI_ALLOCATION_SIZES_26B123', 'array', '26B123', 'G18G', 'sizes'),
    ('g18/fw/initdata.rs', 'KEXT_ALLOCATION_SIZES_26B123', 'array', '26B123', 'G18G', 'sizes'),
    ('g17/fw/m5/initdata.rs', 'ABI_ALLOCATION_SIZES_26B123_M5', 'array', '26B123', 'G17X', 'sizes'),
    ('g17/fw/m5/initdata.rs', 'COMMON26B123_INITDATA_VERSION_WORD', 'u64', '26B123', 'G18G', 'word'),
    # The G17G build takes the common interface (g17/fw/m5/initdata.rs RootProfile::J873G18G26B123).
    ('g17/fw/m5/initdata.rs', 'COMMON26B123_INITDATA_VERSION_WORD', 'u64', '26B123', 'G17G', 'word'),
    ('g18/fw/initdata.rs', 'G18G_26B123_INITDATA_VERSION_WORD', 'u64', '26B123', 'G18G', 'word'),
    ('g17/fw/m5/initdata.rs', 'M5_26B123_INITDATA_VERSION_WORD', 'u64', '26B123', 'G17X', 'word'),
    ('g17/fw/m5/initdata.rs', 'COMMON26_MAIN_SECONDARY_KIND', 'u32', '26B123', 'G18G', 'kind'),
    ('g17/fw/m5/initdata.rs', 'COMMON26_MAIN_SECONDARY_KIND', 'u32', '26B123', 'G17G', 'kind'),
    ('g17/fw/m5/initdata.rs', 'COMMON26_MAIN_SECONDARY_KIND', 'u32', '26B123', 'G17X', 'kind'),
    ('g17/fw/m5/initdata.rs', 'ABI_ALLOCATION_SIZES_26B123_G17P', 'array', '26B123', 'G17P', 'sizes'),
    ('g17/fw/m5/initdata.rs', 'G17P26B123_INITDATA_VERSION_WORD', 'u64', '26B123', 'G17P', 'word'),
    ('g17/fw/m5/initdata.rs', 'MAIN_SECONDARY_KIND_VALUE', 'u32', '26B123', 'G17P', 'kind'),
    ('g17/fw/initdata/v26b123.rs', 'INTERFACE_VERSION', 'u16x4', '26B123', 'G16X', 'word'),
    ('g17/fw/initdata/v26b123.rs', 'HardwareData', 'struct', '26B123', 'G16X', 'HW_DATA'),
    ('g17/fw/initdata/v26b123.rs', 'PowerConfig', 'struct', '26B123', 'G16X', 'POLICY'),
    ('g17/fw/initdata/v26b123.rs', 'MainConfig', 'struct', '26B123', 'G16X', 'MAIN_CONFIG'),
    ('g17/fw/initdata/v26b123.rs', 'PowerState', 'struct', '26B123', 'G16X', 'STATUS_CONFIG'),
    ('g17/fw/initdata/v26b123.rs', 'AonTable', 'struct', '26B123', 'G16X', 'AON_PTD'),
]

# Known, deliberate differences between a GPU's facts and the table the driver gives it.
NOTES = {
    ('26B123', 'G17G'): 'runs the common 26B123 table (G18G); its own POLICY is smaller (driver over-allocates)',
}


# Deliberate over-allocations: (build, GPU, allocation index name) where a bound
# table may give more than the fact (never less), and why. Every other entry of
# the table must equal the fact.
ALLOWANCES = {
    ('26B123', 'G17P', 'POLICY'): 'the G17P build sizes its policy at 0x71c8; the driver allocates the '
                                  'common table\'s 0x7860, the extent it encodes',
}


def allowed(index, build, gpu, have, want):
    """Whether a table that differs from the facts differs only by allowed over-allocations."""
    if not isinstance(want, list) or len(have) != len(want):
        return False
    return all(h == w or ((build, gpu, index[i]) in ALLOWANCES and h > w)
               for i, (h, w) in enumerate(zip(have, want)))

def num(v):
    return int(v.replace('_', ''), 16) if isinstance(v, str) else v


def load(path):
    facts = json.loads(Path(path).read_text())
    assert facts.get('kind') == 'gpu', f"{path}: not a GPU facts file (kind {facts.get('kind')!r})"
    index = facts['allocation_index']
    builds = {}
    for b in facts['builds']:
        if 'same_as' in b:
            continue
        chips = {}
        for gpu, e in b['chips'].items():
            sizes = [num(x) for x in e['allocation_sizes']]
            assert 0 < len(sizes) <= len(index), f'{gpu} {b["build"]}: {len(sizes)} sizes'
            chips[gpu] = {'sizes': sizes, 'word': num(e['version_word']), 'kind': e['main_secondary_kind']}
        builds[b['build']] = chips
    aliases = {}
    for b in facts['builds']:
        if 'same_as' in b:
            assert b['same_as'] in builds, f"{b['build']}: same_as unknown build {b['same_as']}"
            aliases[b['build']] = b['same_as']
    return index, builds, aliases


def emit(builds):
    out = []
    for build, chips in builds.items():
        for gpu, e in sorted(chips.items()):
            p = f'FWABI_{gpu}_{build}'
            body = ', '.join(f'{s:#06x}' for s in e['sizes'])
            out.append(f"pub(crate) const {p}_ALLOCATION_SIZES: [usize; {len(e['sizes'])}] = [{body}];")
            out.append(f"pub(crate) const {p}_VERSION_WORD: u64 = {e['word']:#018x};")
            out.append(f"pub(crate) const {p}_MAIN_SECONDARY_KIND: u32 = {e['kind']:#x};")
    return '\n'.join(out) + '\n'


def driver_value(src, name, form):
    n = re.escape(name)
    if form == 'array':
        m = re.search(rf'const {n}: \[usize; (\d+)\] = \[([^\]]*)\];', src)
        return m and [num(x) for x in re.findall(r'0x[0-9a-fA-F_]+', m[2])]
    if form in ('u64', 'u32'):
        m = re.search(rf'const {n}: {form} = (0x[0-9a-fA-F_]+|\d+);', src)
        return m and (num(m[1]) if m[1].startswith('0x') else int(m[1]))
    if form == 'u16x4':
        m = re.search(rf'const {n}: \[u16; 4\] = \[([^\]]*)\];', src)
        if not m:
            return None
        w = [num(x) for x in re.findall(r'0x[0-9a-fA-F_]+', m[1])]
        return w[0] | w[1] << 16 | w[2] << 32 | w[3] << 48
    if form == 'struct':
        m = re.search(rf'static_assert!\(size_of::<{n}>\(\) == (0x[0-9a-fA-F_]+)\);', src) or \
            re.search(rf'struct {n}\(pub\(crate\) \[u8; (0x[0-9a-fA-F_]+)\]\);', src)
        return m and num(m[1])
    raise ValueError(form)


def check(index, builds, root):
    errors, used = [], set()
    for path, name, form, build, gpu, fact in BINDINGS:
        src = (root / path).read_text()
        have = driver_value(src, name, form)
        if have is None:
            errors.append(f'{path}: {name} not found')
            continue
        e = builds[build][gpu]
        want = e['sizes'][index.index(fact)] if fact in index else e[fact]
        used.add((build, gpu))
        if have != want and not allowed(index, build, gpu, have, want):
            show = (lambda v: [hex(x) for x in v]) if isinstance(want, list) else hex
            errors.append(f'{path}: {name} = {show(have)} != facts {build} {gpu} {fact} {show(want)}')
    return errors, used


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--facts', default=ASAHI / 'gpu-fw-facts.json')
    ap.add_argument('--check', metavar='DIR')
    ap.add_argument('--coverage', action='store_true')
    a = ap.parse_args()
    index, builds, aliases = load(a.facts)
    if not a.check:
        sys.stdout.write(emit(builds))
        return 0
    errors, used = check(index, builds, Path(a.check))
    for e in errors:
        print('MISMATCH', e)
    if a.coverage:
        for build, same in aliases.items():
            print(f'{build}: same interface as {same} (every GPU)')
        for build, chips in builds.items():
            for gpu in sorted(chips):
                state = 'checked' if (build, gpu) in used else 'NOT IN DRIVER'
                note = NOTES.get((build, gpu))
                over = [f'{n} {why}' for (b, g, n), why in ALLOWANCES.items() if (b, g) == (build, gpu)]
                note = '; '.join(filter(None, [note] + [f'allowed over-allocation: {o}' for o in over])) or None
                print(f'{build} {gpu}: {state}' + (f' ({note})' if note else ''))
    print(f'{len(BINDINGS) - len(errors)}/{len(BINDINGS)} bindings equal the facts')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
