#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""DRM_ASAHI_FEATURE_IDLE_VM_RECLAIM is reported exactly where idle reclaim runs.

A backend's user VMs reclaim idle backing when they carry a residency gate:
Vm::with_status() or Vm::with_idle_reclaim() gives them one, VM_CREATE then
registers their shrinkers, and a bind past the held-memory ceiling evicts
through them (evict_idle). Every backend whose new_vm reaches a residency gate
must report the feature from its get_params, through
mmu::idle_vm_reclaim_feature() (which reports it only while the ceiling is
set), and no other backend may report it.

--mutation drop-g16 / drop-g17 / drop-m5 / drop-legacy / report-g15 / leak-27-2
inject each fault and must be caught.
"""
import argparse
import sys
from pathlib import Path

ASAHI = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi'
REPORT = 'crate::mmu::idle_vm_reclaim_feature()'
LEGACY_IMPL = 'impl Gpu for GpuManager::ver'
V27_2_CLEAR = 'params.features &= !(uapi::DRM_ASAHI_FEATURE_IDLE_VM_RECLAIM as u64);'


def item(source, signature):
    start = source.index(signature)
    begin = source.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def backend_slice(name, text):
    # gpu.rs defines the Gpu trait before `impl Gpu for GpuManager::ver`.
    if name == 'gpu.rs' and LEGACY_IMPL in text:
        return text[text.index(LEGACY_IMPL):]
    return text


def backends(mutation):
    files = {}
    helpers = {}
    for path in sorted(ASAHI.rglob('*.rs')):
        rel = str(path.relative_to(ASAHI))
        text = path.read_text()
        helpers[rel] = text
        if 'fn get_params(&self, params: &mut uapi::drm_asahi_params_global)' in text and 'fn new_vm(' in text:
            files[rel] = backend_slice(rel, text)
    if mutation == 'drop-g16':
        helpers['g16/params.rs'] = helpers['g16/params.rs'].replace(
            '        | ' + REPORT + ';\n', ';\n', 1)
    elif mutation == 'drop-g17':
        files['g17/mod.rs'] = files['g17/mod.rs'].replace('                | ' + REPORT + '\n', '', 1)
    elif mutation == 'drop-m5':
        files['m5/drm.rs'] = files['m5/drm.rs'].replace('params.features |= ' + REPORT + ';', '', 1)
    elif mutation == 'drop-legacy':
        files['gpu.rs'] = files['gpu.rs'].replace('params.features |= ' + REPORT + ';', '', 1)
    elif mutation == 'report-g15':
        files['g15/mod.rs'] = files['g15/mod.rs'].replace(
            'fn get_params(&self, params: &mut uapi::drm_asahi_params_global) -> Result {',
            'fn get_params(&self, params: &mut uapi::drm_asahi_params_global) -> Result {\n'
            '        params.features |= ' + REPORT + ';', 1)
    elif mutation == 'leak-27-2':
        files['g14_v27_2.rs'] = files['g14_v27_2.rs'].replace(V27_2_CLEAR, '', 1)
    return files, helpers


def reclaims(name, text, helpers):
    vm = item(text, 'fn new_vm(')
    if '.with_status()' in vm or '.with_idle_reclaim()' in vm:
        return True
    # A backend may build its user VMs in a helper of its own directory.
    parent = str(Path(name).parent)
    for call, sig in (('new_user_vm(', 'fn new_user_vm('), ('vm::new_vm(', 'fn new_vm(')):
        if call in vm:
            for rel, src in helpers.items():
                if rel != name and str(Path(rel).parent) == parent and sig in src:
                    body = item(src, sig)
                    if '.with_status()' in body or '.with_idle_reclaim()' in body:
                        return True
    return False


def reports_feature(name, text, helpers):
    gp = item(text, 'fn get_params(&self, params: &mut uapi::drm_asahi_params_global)')
    if REPORT in gp:
        return True
    if '<GpuManagerG14V13_5 as gpu::Gpu>::get_params(' in gp:
        return V27_2_CLEAR not in gp
    if 'params::fill(' in gp:
        rel = str(Path(name).parent / 'params.rs')
        if rel in helpers and 'fn fill(' in helpers[rel]:
            return REPORT in item(helpers[rel], 'fn fill(')
    return False


def check(files, helpers):
    failures = []
    seen = 0
    for name, text in files.items():
        reports = reports_feature(name, text, helpers)
        if reclaims(name, text, helpers) != reports:
            failures.append(f'FAIL line 1: {name}: idle reclaim {reclaims(name, text, helpers)}, reported {reports}')
        seen += reports
    if seen < 4:
        failures.append(f'FAIL line 2: only {seen} backends report the feature; the scan is broken')
    v27 = files.get('g14_v27_2.rs', '')
    if v27:
        v27_flags = item(v27, 'fn backend_feature_flags(&self)')
        if 'DRM_ASAHI_FEATURE_SUBMIT_REFUSAL_UNTOUCHED' in v27_flags:
            failures.append('FAIL line 3: g14_v27_2.rs unexpectedly reports SUBMIT_REFUSAL_UNTOUCHED')
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        '--mutation',
        choices=['drop-g16', 'drop-g17', 'drop-m5', 'drop-legacy', 'report-g15', 'leak-27-2'],
    )
    args = parser.parse_args()
    files, helpers = backends(args.mutation)
    failures = check(files, helpers)
    for f in failures:
        print(f)
    if failures:
        sys.exit(1)
    print('ok: IDLE_VM_RECLAIM is reported exactly by the backends whose user VMs reclaim')


if __name__ == '__main__':
    main()
