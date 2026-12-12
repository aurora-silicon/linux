#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify the display handoff aliases, DARTs and local power domains on both dies."""

import argparse
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[2]


def build(board, args):
    source = subprocess.check_output([
        'cpp', '-nostdinc', '-undef', '-D__DTS__', '-x', 'assembler-with-cpp',
        '-I', ROOT / 'scripts/dtc/include-prefixes',
        ROOT / f'arch/arm64/boot/dts/apple/{board}.dts',
    ])
    dtb = args.output / f'{board}.dtb'
    subprocess.run([args.dtc, '-q', '-@', '-I', 'dts', '-O', 'dtb', '-o', dtb],
                   input=source, check=True)
    return dtb


def check(dtb, index):
    def read(node, key, fmt='s'):
        return subprocess.check_output(
            ['fdtget', '-t', fmt, '-d', '', dtb, node, key], text=True).strip()

    def symbol(name):
        path = read('/__symbols__', name + suffix)
        assert path, (dtb, name, suffix)
        return path

    def handle(node):
        value = read(node, 'phandle', 'x')
        assert value, (dtb, node)
        return value

    local = index % 4
    suffix = '_die1' if index >= 4 else ''
    ext = symbol(f'dcpext{local}')
    alias = f'dcpext{index}'
    assert read('/aliases', alias) == ext, (dtb, alias, ext)
    if dtb.stem == 't6032-j575d':
        bus = '/soc@2200000000/' if index >= 4 else '/soc@200000000/'
        assert ext.startswith(bus), (alias, ext)
    assert 'apple,t6031-dcpext' in read(ext, 'compatible').split()
    fe = symbol(f'ps_dispext{local}_fe')
    cpu = symbol(f'ps_dispext{local}_cpu')
    assert read(fe, 'power-domains', 'x') == handle(cpu)
    assert 'apple,t8103-pmgr-pwrstate' in read(fe, 'compatible').split()
    mbox = symbol(f'dcpext{local}_mbox')
    assert read(ext, 'mboxes', 'x') == handle(mbox)

    for node in (ext, mbox):
        assert read(node, 'resets', 'x') == handle(cpu), node
        assert read(node, 'status') == 'disabled', node
        assert read(node, 'power-domains', 'x') == handle(fe), node

    for client, prefix, stream in ((ext, 'dcpext', 5), (ext + '/piodma', 'dispext', 4)):
        dart = symbol(f'{prefix}{local}_dart')
        assert read(dart, 'status') == 'disabled', dart
        assert 'apple,t8110-dart' in read(dart, 'compatible').split()
        assert read(dart, 'power-domains', 'x') == handle(fe), dart
        assert read(dart, '#iommu-cells', 'x') == '1', dart
        assert read(client, 'iommus', 'x') == f'{handle(dart)} {stream}', client
        assert read(dart, 'apple,dma-range', 'x') == '100 0 10 0', dart


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--dtc', required=True)
    ap.add_argument('--output', type=Path, required=True)
    args = ap.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    check(build('t6031-j516c', args), 0)
    studio = build('t6032-j575d', args)
    for index in range(8):
        check(studio, index)
    print('PASS: J516c dcpext0 and J575d dcpext0..7')


if __name__ == '__main__':
    main()
