#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Validate M3 DRAM reporting and the rate consumed by Aura SMBIOS Type 17."""
from pathlib import Path
from subprocess import check_output

root = Path(__file__).resolve().parents[2]
boards = sorted((root / 'arch/arm64/boot/dts/apple').glob('t8122-*.dts'))
assert boards
for board in boards:
    src = check_output(['cpp', '-nostdinc', '-undef', '-D__DTS__', '-x',
                        'assembler-with-cpp', '-I', root / 'include', board])
    blob = check_output(['dtc', '-q', '-@', '-I', 'dts', '-O', 'dtb'], input=src)

    def get(node, prop, kind='u'):
        return check_output(['fdtget', '-t', kind, '-', node, prop],
                            input=blob).decode().strip()

    def u64(node, prop):
        hi, lo = map(int, get(node, prop).split())
        return hi << 32 | lo

    report = get('/__symbols__', 'pmp_report', 's')
    table = '/opp-table-dram'
    assert get(table, 'compatible', 's') == 'operating-points-v2-apple-dram'
    assert get(report, 'operating-points-v2') == get(table, 'phandle')
    assert get(report, 'apple,dram-type', 's') == 'lpddr5'
    assert get(report, 'apple,dcs-state-count') == '5'
    for i in range(5):
        opp = f'{table}/opp-{i}'
        assert int(get(opp, 'opp-level')) == i
    rate = u64(opp, 'apple,data-rate')
    assert (rate + 500000) // 1000000 == 6400
    assert u64(opp, 'opp-hz') * 2 == rate
    width = int(get(report, 'apple,data-bus-width'))
    assert width == 128
    assert u64(report, 'apple,peak-bandwidth-bytes-per-second') == rate * width // 8
    print(board.stem, 'ok')
