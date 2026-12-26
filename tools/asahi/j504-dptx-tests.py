#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check J504 probe inputs and the J575d fallback match."""
from pathlib import Path
import re
from subprocess import check_output

root = Path(__file__).resolve().parents[2]


def compile_dtb(name):
    board = root / 'arch/arm64/boot/dts/apple' / name
    src = check_output(['cpp', '-nostdinc', '-undef', '-D__DTS__', '-x',
                        'assembler-with-cpp', '-I', root / 'include', board])
    return check_output(['dtc', '-q', '-@', '-I', 'dts', '-O', 'dtb'], input=src)


def get(node, prop, kind='s'):
    return check_output(['fdtget', '-t', kind, '-', node, prop],
                        input=dtb).decode().strip()


dtb = compile_dtb('t8122-j504.dts')
phy = get('/__symbols__', 'dptx_phy')
dcp = get('/__symbols__', 'dcpext')
assert get(phy, 'status') == 'disabled'
assert get(phy, 'reg-names') == 'core dptx'
assert get(phy, 'reg', 'x') == '2 c7500000 0 4000 2 c7540000 0 10000'
driver = (root / 'drivers/phy/apple/dptx.c').read_text()
table = driver.split('dptx_phy_match[] = {')[1].split('};')[0]
matches = dict(re.findall(r'\.compatible = "([^"]+)", \.data = &(\w+)', table))
compat = get(phy, 'compatible').split()[0]
assert matches.get(compat) == 'apple_dptx_hw_t6050', compat
assert int(get(phy, 'apple,ufp-endpoint', 'u')) + 1 == int(get(dcp, 'apple,dcp-index', 'u'))
print('J504 DPTX probe inputs ok')

# The die 1 PHY also matches T8122 but has no input routing yet.
dtb = compile_dtb('t6032-j575d.dts')
phy = get('/__symbols__', 'lpdptx_phy1_die1')
assert compat in get(phy, 'compatible').split()
assert get(phy, 'status') == 'disabled'
print('J575d DPTX fallback disabled')
