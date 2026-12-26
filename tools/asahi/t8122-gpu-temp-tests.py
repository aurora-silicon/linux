#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the GPU placeholder policy and CPU sensor indices on every M3 DT."""
from pathlib import Path
from subprocess import check_output

root = Path(__file__).resolve().parents[2]
apple = root / 'arch/arm64/boot/dts/apple'
boards = sorted(apple.glob('t8122-*.dts'))
assert boards
for board in boards:
    src = check_output(['cpp', '-nostdinc', '-undef', '-D__DTS__', '-x',
                        'assembler-with-cpp', '-I', root / 'include', board])
    blob = check_output(['dtc', '-q', '-@', '-I', 'dts', '-O', 'dtb'], input=src)

    def get(node, prop, kind='s'):
        return check_output(['fdtget', '-t', kind, '-', node, prop],
                            input=blob).decode().strip()

    hwmon = get('/__symbols__', 'smc_hwmon')
    keys = get(hwmon, 'apple,soc-die-keys').split()
    gpu = ['Tg0' + suffix for suffix in 'DPXbjv']
    assert sorted(k for k in keys if k.startswith('Tg')) == gpu, board
    children = check_output(['fdtget', '-l', '-', hwmon], input=blob).decode().split()
    temps = [hwmon + '/' + n for n in children if n.startswith('temperature-')]
    ids = [get(n, 'apple,key-id') for n in temps]
    assert ids[:6] == ['Te05', 'Te0P', 'Tp05', 'Tp0L', 'Tp0b', 'Tp0r'], board
    for key in gpu:
        assert ids.count(key) == 1, (board, key)
        assert get(temps[ids.index(key)], 'apple,no-data-below-millicelsius', 'i') == '10000'
    print(board.stem, 'ok')
