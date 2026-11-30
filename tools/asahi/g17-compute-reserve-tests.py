#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A compute queue's objects are allocated apart from the QID they are bound to.

A fresh G17 compute queue is built for a QID that publication reserves from
firmware state. Its objects (the pool's control and state, the kick ring, the
graph's objects: `compute::Kit`; the pool pages and descriptor ring) are
allocated without one, and binding them to the QID only stores:

- `ComputePool::bind`, `kick::Queue::compute`, `Graph::new` and
  `Queue::new_channel` allocate no device memory;
- `Kit::new` allocates the kit through an Allocator.

--mutation allocating-bind / allocating-graph inject an allocation into a bind
step and must be caught.
"""
import argparse
import re
import sys
from pathlib import Path

G17 = Path(__file__).resolve().parents[2] / 'drivers/gpu/drm/asahi/g17'
# Calls that allocate device memory (or build an Allocator for it).
ALLOCATING = re.compile(r'\balloc\b|Allocator\s*\{|\.allocate\(|KernelObject::|for_compute\(|'
                        r'DescriptorRing::new\(|Kit::new\(|PoolObjects::new\(|ComputeRing::new\(|'
                        r'GraphObjects::new\(|ComputeShared::new\(|ComputeScheduler::new\(')


def item(text, signature):
    start = text.index(signature)
    begin = text.index('{', start)
    depth, end = 1, begin + 1
    while depth:
        depth += (text[end] == '{') - (text[end] == '}')
        end += 1
    return text[start:end]


def code(text):
    return '\n'.join(l.split('//')[0] for l in text.split('\n'))


def sources(mutation):
    files = {name: (G17 / name).read_text() for name in
             ['freelist.rs', 'kick.rs', 'queue/compute.rs', 'runtime.rs', 'runtime/backend.rs']}
    if mutation == 'allocating-bind':
        files['freelist.rs'] = files['freelist.rs'].replace(
            '        let PoolObjects { mut control, state } = objects;',
            '        let PoolObjects { mut control, state } = objects;\n'
            '        let _ = alloc.kernel(CONTROL_SIZE, 0, mmu::PROT_GPU_FW_SHARED_RW, CpuMap::WriteCombined);', 1)
    elif mutation == 'allocating-graph':
        files['queue/compute.rs'] = files['queue/compute.rs'].replace(
            '        let graph_va = graph.gpu_va();',
            '        let ring = DescriptorRing::new(alloc, objects)?;\n        let graph_va = graph.gpu_va();', 1)
    return files


# (file, signature, why it must not allocate)
BINDS = [
    ('freelist.rs', 'pub(crate) fn bind(objects: PoolObjects', 'binding pool objects to a QID'),
    ('kick.rs', 'pub(crate) fn compute(ring: ComputeRing', 'binding a kick ring to a QID'),
    ('queue/compute.rs', 'impl Graph {\n    /// Writes', "writing an owner's queue record"),
    ('queue/compute.rs', 'pub(crate) fn new_channel(', 'assembling a fresh queue'),
]


def check(files):
    failures = []
    for name, signature, why in BINDS:
        text = files[name]
        if signature not in text:
            failures.append(f'FAIL line 0: {name}: {signature!r} is missing')
            continue
        body = item(text, signature)
        if signature.startswith('impl Graph'):
            body = item(body, 'fn new(')
        for m in ALLOCATING.finditer(code(body)):
            line = text.count('\n', 0, text.index(signature)) + code(body).count('\n', 0, m.start()) + 1
            failures.append(f'FAIL line {line}: {name}: {why} allocates ({m.group(0)})')
    kit = files['queue/compute.rs']
    if 'impl Kit {' not in kit or 'GraphObjects::new(alloc' not in item(kit, 'impl Kit {'):
        failures.append('FAIL line 0: queue/compute.rs: Kit::new does not allocate the graph objects')
    return failures


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--mutation', choices=['allocating-bind', 'allocating-graph'])
    args = parser.parse_args()
    failures = check(sources(args.mutation))
    for f in failures:
        print(f)
    if failures:
        sys.exit(1)
    print('ok: compute queue objects are allocated apart from their QID, and binding only stores')


if __name__ == '__main__':
    main()
