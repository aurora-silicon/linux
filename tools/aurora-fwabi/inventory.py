#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""List every firmware-version-dependent table in the kernel (and aura) with its status.

Each rule below names where a kind of firmware-dependent value is defined
and how it is (or is not) produced:

  GENERATED  a generator's --check in this directory binds it to a facts file
             (the value is proven equal to what fwabi computes)
  COMPUTED   fwabi computes it from the restore image, but the driver still
             carries a hand copy (no generator binds it yet)
  PLANNED    no fwabi stage yet; the owner column says who builds it
  CANNOT     not derivable from a restore image; the reason column says why

Each rule also names the input its facts come from: 'ipsw' (the restore image
alone: kernelcaches, firmware images, ADT), 'kdk' (also needs that build's
debug kit for kext symbols) or 'live' (only a running machine has it). The
summary counts the rows that an IPSW alone covers.

GENERATED is never asserted by hand: it comes from the generators' own
bindings (gpu-fw-gen.py BINDINGS, the AVE/ANE facts files, the DCP method
tables of dcp-fw-gen.py BINDINGS, the ANE staged-loader pins ane-pin-check.py binds, the sleep power-state lists of
sleep-dt-check.py and sleep-adt-check.py BINDINGS, and the named power-state
words sleep-dt-check.py and sleep-adt-check.py bind). With --aura, the aura
release rows that aura's tools/fwabi/aura_fw_gen.py checks against a restore
image's iBoot string are GENERATED too.

A rule whose symbol group is empty counts the lines it matches as one row per
file; a line a symbol rule already claimed is not counted again there.

Usage: tools/aurora-fwabi/inventory.py [--aura DIR] [--out FILE]
"""
import argparse
import importlib.util
import json
import re
import subprocess
import sys
from collections import defaultdict
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
OWNER = 'FW-ABI-COMPUTE'


def module(name):
    spec = importlib.util.spec_from_file_location(name.replace('-', '_'), HERE / f'{name}.py')
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m


def generated():
    """Symbols a generator's --check proves, as (path, symbol) pairs or whole paths."""
    syms, paths = set(), set()
    gpu = module('gpu-fw-gen')
    for path, name, *_ in gpu.BINDINGS:
        syms.add((f'drivers/gpu/drm/asahi/{path}', name))
    ave = json.loads((ROOT / 'drivers/media/platform/apple/ave/ave-fw-facts.json').read_text())
    for e in ave['builds']:
        syms.add(('drivers/media/platform/apple/ave/ave.h',
                  f"AVE_FW_TEXT_CRC_{e['soc'].upper()}_{e['build'].upper()}"))
    for source, table, _ in module('dcp-fw-gen').BINDINGS:
        syms.add((f'drivers/gpu/drm/apple/{source}', table))
    isp = module('isp-fw-gen')
    rules = isp.version_rules((ROOT / 'drivers/media/platform/apple/isp/isp-drv.c').read_text())
    for r in json.loads((ROOT / 'drivers/media/platform/apple/isp/isp-fw-facts.json').read_text())['set_file_load']:
        e = isp.admitted(rules, r['release'])
        if e:
            syms.add(('drivers/media/platform/apple/isp/isp-drv.h', e))
    paths.add('drivers/accel/ane/ane_fw_platform.c')
    for name in module('ane-pin-check').check(ROOT)[1]:
        syms.add(('drivers/accel/ane/ane_fw_validate.h', name))
    for check in ('sleep-dt-check', 'sleep-adt-check'):
        for header, name, *_ in module(check).BINDINGS:
            syms.add((f'drivers/soc/apple/{header}', name))
    for check in ('sleep-dt-check', 'sleep-adt-check'):
        for header, name in module(check).named(ROOT)[1]:
            syms.add((f'drivers/soc/apple/{header}', name))
    return syms, paths


# (area, root, path regex, line regex (group 1 = symbol), status for an unbound match, owner/reason, input).
RULES = [
    ('GPU table model: allocation sizes, version words, secondary kind', 'linux',
     r'drivers/gpu/drm/asahi/.*\.rs$',
     r'const (\w*(?:ALLOCATION_SIZES|VERSION_WORD|SECONDARY_KIND|INTERFACE_VERSION)\w*)\b',
     'COMPUTED', f'{OWNER}: add the build to gpu-fw-facts.json (kernelcache scan, no debug kit)', 'ipsw'),
    ('GPU struct model: InitData layout version words', 'linux',
     r'drivers/gpu/drm/asahi/g16/fw/initdata\.rs$', r'^pub\(crate\) const (\w+): Layout = Layout \{',
     'COMPUTED', f"{OWNER}: add the GPU's root version word to gpu-fw-facts.json (struct model, kernelcache scan)",
     'ipsw'),
    ('GPU table model: fixed-size firmware objects', 'linux',
     r'drivers/gpu/drm/asahi/g17/fw/initdata/v\w+\.rs$',
     r'(?:struct (\w+)\(pub\(crate\) \[u8; 0x|static_assert!\(size_of::<(\w+)>\(\) == 0x)',
     'PLANNED', f'{OWNER}: struct stage; these are field layouts inside HW_DATA, POLICY and REGION_C, '
     'not allocation sizes', 'ipsw'),
    ('GPU struct model: per-version fields (#[ver])', 'linux',
     r'drivers/gpu/drm/asahi/.*\.rs$', r'(#\[ver\()',
     'PLANNED', f'{OWNER}: struct stage (shift runs) -> generated field layouts', 'ipsw'),
    ('GPU identity: qualified firmware builds', 'linux',
     r'drivers/gpu/drm/asahi/(hw/t\d{4}\.rs|g1\d/hw\.rs)$',
     r'"(?:Apple GFX )?(\d\d[A-Z]\d+\w* (?:for T\d{4}|G1\d[A-Z] \(|\()[^"]*)"',
     'COMPUTED', f'{OWNER}: identity stage emits the key; admitting it is a hardware-row call', 'ipsw'),
    ('GPU classic (g16) loaded-image behaviour per build (segment flags, start, PPL words, power byte)', 'linux',
     r'drivers/gpu/drm/asahi/g16/hw\.rs$', r'const (\w+): FwLayout = FwLayout \{',
     'PLANNED', f'{OWNER}: the sizes and segment VAs are bound by gpu-image-check.py (own rows); the rest is '
     'firmware behaviour, from the image\'s start path', 'ipsw'),
    ('DCP / PMP firmware image UUIDs', 'linux',
     r'(include/linux/soc/apple/display\.h|drivers/soc/apple/display-gate\.c|drivers/gpu/drm/apple/.*\.[ch])$',
     r'#define (\w*UUID\w*)\s+"',
     'COMPUTED', f'{OWNER}: identity stage emits the key; admitting it is a hardware-row call', 'ipsw'),
    ('DCP method tables', 'linux', r'drivers/gpu/drm/apple/[\w-]+\.(?:c|h|inc)$',
     r'static const struct dcp_method_entry (\w+)\[',
     'COMPUTED', f'{OWNER}: DCP stage on that release\'s kernelcache, then add the interface to dcp-fw-facts.json', 'ipsw'),
    ('DCP firmware interface versions', 'linux', r'drivers/gpu/drm/apple/version_utils\.h$',
     r'\b(DCP_FIRMWARE_V_\w+)\b\s*[,=]',
     'COMPUTED', f'{OWNER}: DCP stage maps each release\'s compat string to an interface', 'ipsw'),
    ('AVE firmware build keys', 'linux', r'drivers/media/platform/apple/ave/ave\.h$',
     r'#define (AVE_FW_TEXT_CRC_\w+)\b',
     'COMPUTED', f'{OWNER}: add the build to ave-fw-facts.json', 'ipsw'),
    ('AVE command layouts', 'linux', r'drivers/media/platform/apple/ave/ave-layout\.c$',
     r'(?:static )?const struct \w+ (\w+)\s*=',
     'PLANNED', f'{OWNER}: AVE field-offset stage on the encoder kext as shipped in the kernelcache', 'ipsw'),
    ('ANE code pins and preload windows', 'linux', r'drivers/accel/ane/ane_fw_platform\.c$',
     r'static const u8 (ane_\w+_code_\w+)\[\]',
     'COMPUTED', f'{OWNER}: add the build to ane-fw-facts.json', 'ipsw'),
    ('ANE staged-loader image pins (13.5 stub)', 'linux', r'drivers/accel/ane/ane_fw_validate\.h$',
     r'static const struct ane_fw_image (\w+)\s*=',
     'COMPUTED', f'{OWNER}: add the image to ane-legacy-facts.json (ane-pin-check.py)', 'ipsw'),
    ('ISP firmware interface versions', 'linux', r'drivers/media/platform/apple/isp/isp-drv\.h$',
     r'\b(ISP_FIRMWARE_V_\w+)\b\s*[,=]',
     'COMPUTED', f'{OWNER}: add the release to isp-fw-facts.json (its camera driver\'s set-file-load size)', 'ipsw'),
    ('GPU firmware 27.2 register tables', 'linux', r'drivers/gpu/drm/asahi/hw/t\w+\.rs$',
     r'const (REGISTERS_V27_2\w*): &\[RegisterV27_2\]',
     'COMPUTED', f'{OWNER}: SGX-relative slots bound by gpu-regslot-check.py; the SoC windows (Physical) '
     'are still hand-placed (physical-slot stage next)', 'ipsw'),
    ('PMP SRAM keep windows', 'linux', r'drivers/soc/apple/pmp\.rs$',
     r'(sram_backup)\s*:',
     'COMPUTED', f'{OWNER}: pmp stage (__DATA window per image); generator not written', 'ipsw'),
    ('Sleep: PMGR power-state lists', 'linux', r'drivers/soc/apple/sleep(?:-t\d+[\w-]*)?\.[ch]$',
     r'^static const u32 (t\d+\w*_ps\w*_all)\[\]',
     'PLANNED', f'{OWNER}: bind in sleep-adt-check.py (add the SoC\'s boards to sleep-adt.json) or sleep-dt-check.py',
     'ipsw'),
    ('Sleep: named PMGR power-state words', 'linux', r'drivers/soc/apple/sleep-t\d+\w*\.h$',
     r'^#define (T\d+_(?:PS[A-Z]?|AON)_[A-Z0-9_]+)[ \t]+0x[0-9a-fA-F]+[ \t]*$',
     'PLANNED', f'{OWNER}: bind in sleep-dt-check.py NAMED (DT label ps_<name>), or in sleep-adt-check.py NAMED '
     '(restore-image ADT /arm-io/pmgr devices by name) where the DT has no node', 'ipsw'),
    ('Sleep / PMGR restore values', 'linux', r'drivers/soc/apple/sleep-t\d+\w*\.h$',
     r'^(?:static const(?! u32 t\d+\w*_ps\w*_all\[)|#define)()',
     'CANNOT', 'register values captured from a running macOS; not in the restore image', 'live'),
    ('aura: OS firmware version table', 'aura', r'src/firmware\.c$',
     r'\b(V\d+_\d+(?:_\d+)?)\b',
     'COMPUTED', f'{OWNER}: add the release to aura tools/fwabi/firmware-facts.json (its restore image\'s '
     'iBoot string); betas have no public restore image in the sweep', 'ipsw'),
    ('aura: GPU / display handoffs', 'aura',
     r'(src/kboot_gpu\.c|src/kboot_display_handoff\.c|src/kboot\.c|rust/src/gpu/initdata\.rs)$',
     r'\b(V\d+_\d+(?:_\d+)?|\d\dG\d+|2\d[A-C]\d{3,4})\b',
     'PLANNED', f'{OWNER}: aura handoff generator, emitting the per-build values aura hands the kernel; '
     'GPU layouts come from the struct stage',
     'ipsw'),
]


IMAGE_AREA = 'GPU loaded-image sizes and segment VAs (per driver block)'


def image_rows():
    """One row per driver block with a hand-written text_size; GENERATED when gpu-image-check.py binds it."""
    chk = module('gpu-image-check')
    bound = {(p, l) for p, l, *_ in chk.BINDINGS}
    rows = []
    asahi = ROOT / 'drivers/gpu/drm/asahi'
    for path, locs, line in chk.sites(asahi):
        if any((path, l) in chk.IGNORE for l in locs):
            continue
        done = any((path, l) in bound for l in locs)
        loc = locs[-1]
        rows.append({'area': IMAGE_AREA, 'repo': 'linux', 'path': f'drivers/gpu/drm/asahi/{path}',
                     'symbol': loc.strip('"'), 'lines': [line],
                     'status': 'GENERATED' if done else 'COMPUTED', 'input': 'ipsw',
                     'note': 'bound by a generator --check' if done else
                     f'{OWNER}: bind it in gpu-image-check.py (gpu-fw-images.json has every image)'})
    return rows


def files(root):
    out = subprocess.run(['git', '-C', str(root), 'ls-files'], capture_output=True, text=True, check=True).stdout
    return out.split()


def aura_generated(aura):
    """(path, enum symbol) of each aura fw_versions row whose release aura_fw_gen.py checks against a
    restore image: the row's release is in firmware-facts.json, so its iBoot string must equal the image's."""
    gen, facts = aura / 'tools/fwabi/aura_fw_gen.py', aura / 'tools/fwabi/firmware-facts.json'
    if not gen.exists() or not facts.exists():
        return set()
    spec = importlib.util.spec_from_file_location('aura_fw_gen', gen)
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    source = (aura / 'src/firmware.c').read_text()
    data = m.load(facts)
    vers, _, _ = m.rows(source)
    errors, _, _ = m.check(data, source)
    if errors:
        return set()
    released = {r['release'] for r in data['os_releases']}
    enums = {sym for sym, name, *_ in vers if name in released}
    return {('src/firmware.c', sym) for sym in enums}


def scan(roots):
    syms, paths = generated()
    aura_syms = aura_generated(roots['aura']) if roots.get('aura') else set()
    rows = []
    listing = {k: files(v) for k, v in roots.items() if v}
    claimed = set()
    for area, which, path_re, line_re, status, owner, source in RULES:
        if which not in listing:
            continue
        hits = defaultdict(list)
        for path in listing[which]:
            if not re.search(path_re, path):
                continue
            try:
                text = (roots[which] / path).read_text(errors='replace')
            except (IsADirectoryError, FileNotFoundError):
                continue
            for n, line in enumerate(text.splitlines(), 1):
                for m in re.finditer(line_re, line):
                    sym = next((g for g in m.groups() if g is not None), '')
                    if not sym and (which, path, n) in claimed:
                        continue
                    if sym:
                        claimed.add((which, path, n))
                    hits[(path, sym)].append(n)
        for (path, sym), lines in sorted(hits.items()):
            sym = sym or f'{len(lines)} values'
            done = ((which == 'linux' and ((path, sym) in syms or path in paths))
                    or (which == 'aura' and (path, sym) in aura_syms))
            rows.append({'area': area, 'repo': which, 'path': path, 'symbol': sym, 'lines': lines,
                         'status': 'GENERATED' if done else status, 'input': source,
                         'note': 'bound by a generator --check' if done else owner})
    if 'linux' in listing:
        rows += image_rows()
    return rows


def render(rows, refs):
    out = ['# Firmware-version-dependent tables: inventory', '',
           'Generated by `tools/aurora-fwabi/inventory.py` on ' + ', '.join(f'{k} {v}' for k, v in refs.items()) + '.',
           'GENERATED = a generator --check proves it equal to the computed facts; COMPUTED = fwabi computes it, '
           'the driver still carries a hand copy; PLANNED = no stage yet (owner given); CANNOT = not in a '
           'restore image (reason given).', '']
    total = defaultdict(int)
    for r in rows:
        total[r['status']] += 1
    out.append('| status | entries |')
    out.append('|---|---|')
    for s in ('GENERATED', 'COMPUTED', 'PLANNED', 'CANNOT'):
        out.append(f'| {s} | {total[s]} |')
    out.append('')
    inputs = defaultdict(int)
    for r in rows:
        inputs[r['input']] += 1
    out += ['| input | entries |', '|---|---|',
            f"| restore image alone (ipsw) | {inputs['ipsw']} |",
            f"| needs the build's debug kit (kdk) | {inputs['kdk']} |",
            f"| running machine only (live) | {inputs['live']} |", '',
            f"Coverage: generated {total['GENERATED']}/{len(rows)}, IPSW-only {inputs['ipsw']}/{len(rows)}.", '']
    by_area = defaultdict(list)
    for r in rows:
        by_area[r['area']].append(r)
    for area, rs in by_area.items():
        out += [f'## {area}', '', '| where | symbol | status | owner / reason |', '|---|---|---|---|']
        for r in rs:
            ln = r['lines']
            where = f"{r['repo']}:{r['path']}:{ln[0]}" + (f' (+{len(ln) - 1})' if len(ln) > 1 else '')
            out.append(f"| `{where}` | `{r['symbol']}` | {r['status']} | {r['note']} |")
        out.append('')
    return '\n'.join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--aura', type=Path, help='an aura checkout (adds the aura rows)')
    ap.add_argument('--out', type=Path)
    a = ap.parse_args()
    roots = {'linux': ROOT, 'aura': a.aura}
    refs = {k: subprocess.run(['git', '-C', str(v), 'rev-parse', '--short=12', 'HEAD'],
                              capture_output=True, text=True).stdout.strip() for k, v in roots.items() if v}
    text = render(scan(roots), refs)
    if a.out:
        a.out.write_text(text + '\n')
    else:
        print(text)
    return 0


if __name__ == '__main__':
    sys.exit(main())
