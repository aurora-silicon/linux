#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Kernel objects a client's ioctls build for its queues are charged to that client.

The G17 code builds per-queue firmware objects through an `Allocator` that
names the client whose queue they are for. Two ioctls build them, where a
failure comes back from the ioctl, so their Allocators name the client and
their objects are charged to it:
- QUEUE_CREATE builds the context (scheduler storage, work state) in
  `Backend::new`;
- a compute SUBMIT builds its queue's compute backing (pool pages, descriptor
  ring) in `Backend::provision_backing`.

Everything else is built at publication, after SUBMIT accepted the job, or is
device memory: render pairs, rings, generations, tiler heaps, timestamps, and
the compute kit and shared compute objects, which outlive the client. A
failure at publication would cost the client its device, so these stay
uncharged (`client: None`, plain `KernelObject::backing`) until they are
built at QUEUE_CREATE or SUBMIT. That work then charges them and empties
PUBLICATION below. This test fails when the split moves:

- every `Allocator { .. }` literal sets `client`; exactly the two above name
  the client, and all others say None;
- `KernelObject::backing`, `KernelObject::new` and `gem::new_kernel_object*`
  appear only in object.rs, the global boot files and the PUBLICATION files.

--mutation drop-client / uncharged-backing / none-client / uncharged-compute /
charged-kit inject each fault and must be caught.
"""
import argparse
import re
import sys
from pathlib import Path

G17 = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'
GLOBAL = {'object.rs', 'initdata.rs', 'initdata/m5.rs', 'mod.rs'}
# Built at publication; uncharged until they are built at QUEUE_CREATE or SUBMIT.
PUBLICATION = {'buffer.rs', 'buffer/target.rs', 'completion.rs'}
UNCHARGED = re.compile(r'KernelObject::(backing|new)\(|gem::new_kernel_object(_wc)?\(')
LITERAL = re.compile(r'Allocator\s*\{(?P<body>[^{}]*)\}', re.S)


def sources(mutation):
    files = {str(p.relative_to(G17)): p.read_text() for p in sorted(G17.rglob('*.rs'))}
    if mutation == 'drop-client':
        k = 'runtime.rs'
        files[k] = files[k].replace('client: vm.memory_client(),', '', 1)
    elif mutation == 'uncharged-backing':
        k = 'queue/render/memory.rs'
        files[k] = files[k].replace('alloc.backing(size, CpuMap::WriteCombined)',
                                    'KernelObject::backing(alloc.dev, size, CpuMap::WriteCombined)', 1)
    elif mutation == 'none-client':
        k = 'runtime.rs'
        files[k] = files[k].replace('client: vm.memory_client(),', 'client: None,', 1)
    elif mutation == 'uncharged-compute':
        k = 'runtime.rs'
        files[k] = files[k].replace('let charged = super::object::Allocator { dev: &dev, uat: &uat, client };',
                                    'let charged = super::object::Allocator { dev: &dev, uat: &uat, client: None };', 1)
    elif mutation == 'charged-kit':
        k = 'runtime.rs'
        files[k] = files[k].replace('let device = super::object::Allocator { dev: &dev, uat: &uat, client: None };',
                                    'let device = super::object::Allocator { dev: &dev, uat: &uat, client };', 1)
    return files


def line(text, pos):
    return text.count('\n', 0, pos) + 1


def check(files):
    failures = []
    named = []
    literals = 0
    for name, text in files.items():
        code = '\n'.join(l.split('//')[0] for l in text.split('\n'))
        for m in LITERAL.finditer(code):
            body = m.group('body')
            if 'dev' not in body or 'uat' not in body:
                continue  # the struct definition or an unrelated type
            if name == 'object.rs' and 'pub(crate) dev' in body:
                continue
            literals += 1
            if 'client' not in body:
                failures.append(f'FAIL line {line(code, m.start())}: {name}: Allocator without a client')
            elif not re.search(r'client:\s*None', body):
                functions = re.findall(r'\bfn (\w+)\s*[<(]', code[:m.start()])
                named.append((name, functions[-1] if functions else ''))
        if name not in GLOBAL | PUBLICATION:
            for m in UNCHARGED.finditer(code):
                failures.append(f'FAIL line {line(code, m.start())}: {name}: uncharged kernel object '
                                f'{m.group(0)} outside the global boot and publication files')
    # QUEUE_CREATE's context and a compute SUBMIT's backing are the allocators that name a client.
    if sorted(named) != [('runtime.rs', 'new'), ('runtime.rs', 'provision_backing')]:
        failures.append(f'FAIL line 0: allocators naming a client {named}, expected only '
                        "QUEUE_CREATE's context (Backend::new) and SUBMIT's compute backing "
                        '(Backend::provision_backing)')
    if literals < 10:
        failures.append(f'FAIL line 0: only {literals} Allocator literals found; the scan is broken')
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=['drop-client', 'uncharged-backing', 'none-client',
                                               'uncharged-compute', 'charged-kit'])
    args = parser.parse_args()
    failures = check(sources(args.mutation))
    for f in failures:
        print(f)
    if failures:
        sys.exit(1)
    print("ok: QUEUE_CREATE's context and SUBMIT's compute backing are charged to the client, "
          "publication's objects and device memory are not")


if __name__ == '__main__':
    main()
