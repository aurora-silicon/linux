#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Build both M4 Air DTBs and check the external DCP clock requests.

On a J713 or J715, also verify the display record indices against its
bootloader-supplied table by passing
--soc-device /proc/device-tree/soc/pmp@380500000/apple,tunable-soc-device
"""
import argparse
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
PMP = '/soc/pmp-report@3803c0000'
PIPES = ('/soc/dcp@286e00000', '/soc/dcp@48ae00000')


def check_records(path):
    # Each request bit is the zero-based record index, not the device ID.
    table = path.read_bytes()
    if not table or len(table) % 0x7c:
        raise ValueError('Invalid PMP soc-device table length')
    names = [table[i + 0x74:i + 0x7c] for i in range(0, len(table), 0x7c)]
    for index, name in enumerate((b'DISPEXT0', b'DISPEXT1'), start=16):
        if names.count(name) != 1 or names.index(name) != index:
            raise ValueError(f'Expected a unique {name.decode()} at record {index}')
    print('PMP display records verified')


def check_board(tree, output, board, dtc):
    dtb = output / f'{board}.dtb'
    source = tree / 'arch/arm64/boot/dts/apple' / f'{board}.dts'
    dts = subprocess.check_output([
        'cpp', '-nostdinc', '-undef', '-D__DTS__', '-I', tree / 'include',
        '-x', 'assembler-with-cpp', source,
    ])
    subprocess.run([dtc, '-q', '-I', 'dts', '-O', 'dtb', '-o', dtb],
                   input=dts, check=True)

    def get(node, prop, fmt='x'):
        return subprocess.check_output(
            ['fdtget', '-t', fmt, dtb, node, prop], text=True).strip()

    def props(node):
        return subprocess.check_output(
            ['fdtget', '-p', dtb, node], text=True).splitlines()

    for pipe, dcp in enumerate(PIPES):
        index = f'{16 + pipe:x}'
        entry = f'{PMP}/report@{index}'
        if (get(dcp, 'apple,pmp-report') != get(entry, 'phandle') or
                get(entry, 'compatible', 's') != 'apple,t6000-pmp-v2-report-entry' or
                get(entry, 'reg') != index or
                get(entry, 'power-domains') != get(dcp, 'power-domains') or
                'apple,always-on' not in props(entry) or
                'apple,no-ack' in props(entry)):
            raise AssertionError(f'{board} invalid PMP request for {dcp}')
    print(f'{board} both display requests verified')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=ROOT)
    parser.add_argument('--dtc', default='dtc')
    parser.add_argument('--soc-device', type=Path)
    args = parser.parse_args()
    if args.soc_device:
        check_records(args.soc_device)
    with tempfile.TemporaryDirectory() as output:
        for board in ('t8132-j713', 't8132-j715'):
            check_board(args.tree.resolve(), Path(output), board, args.dtc)


if __name__ == '__main__':
    main()
