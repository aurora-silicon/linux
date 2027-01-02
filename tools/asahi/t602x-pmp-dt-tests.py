#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Build the M2 Pro/Max/Ultra DTBs and check the PMP and its report entries.

GPU firmware 27.2 waits for the PMP to grant the GPU clusters, and both GPU
drivers refuse to start without an available PMP. Every enabled report entry
is a request bit: the zero-based index of its record in the soc-device table
of the ADT's iop-pmp-nub, not the device's ID.

With --soc-device BOARD=FILE the names of the requested records are checked
too. FILE is that Mac's own table, as the boot loader passes it:
/proc/device-tree/soc*/pmp@*/apple,tunable-soc-device
"""
import argparse
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
RECORD = 0x7c
# The records die 1's report entries of the M2 Ultra must name
DIE1 = {
    'pmp-dispext0_die1': 'DISPEXT4',
    'pmp-dispext1_die1': 'DISPEXT5',
    'pmp-avd-sys_die1': 'AVD1',
}

MUTATIONS = {
    'no-alias': '/ { aliases { /delete-property/ pmp; }; };',
    'shared-bit': '&pmp_report_avd_sys_die1 { reg = <0x2d>; };',
    'disabled-entry': '&pmp_report_dispext0_die1 { status = "disabled"; };',
    'display-waits': '&pmp_report_dispext1_die1 { /delete-property/ apple,no-ack; };',
    'die0-waits': '&pmp_report_dispext0 { /delete-property/ apple,no-ack; };',
}


def boards(tree):
    # Leave out the overlays' and firmware variants' trees: same SoC files.
    dts = tree / 'arch/arm64/boot/dts/apple'
    return sorted(p for p in dts.glob('t602[012]-j*.dts') if p.stem.count('-') == 1)


def nodes(dtb, path='/'):
    yield path
    children = subprocess.check_output(['fdtget', '-l', dtb, path], text=True)
    for name in children.splitlines():
        yield from nodes(dtb, f'{path.rstrip("/")}/{name}')


def get(dtb, node, prop, fmt='x', default=None):
    run = subprocess.run(['fdtget', '-t', fmt, dtb, node, prop], text=True,
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
    return run.stdout.strip() if run.returncode == 0 else default


def available(dtb, node):
    return get(dtb, node, 'status', 's', 'okay') in ('ok', 'okay')


def check(dtb, board, table):
    # The tree leaves the PMP disabled; the boot loader fills in its values and
    # enables the PMP it finds by this alias, together with its report.
    pmp = get(dtb, '/aliases', 'pmp', 's')
    if not pmp:
        raise AssertionError(f'{board}: no pmp alias, the boot loader leaves the PMP off')
    if get(dtb, pmp, 'compatible', 's', '').split()[:1] != ['apple,t6020-pmp-v2']:
        raise AssertionError(f'{board}: the pmp alias names {pmp}')
    soc = pmp.rsplit('/', 1)[0]
    children = subprocess.check_output(['fdtget', '-l', dtb, soc], text=True).splitlines()
    report = [f'{soc}/{n}' for n in children if n.startswith('pmp_report@')]
    if len(report) != 1:
        raise AssertionError(f'{board}: PMP reports {report}')

    seen = {}
    for entry in list(nodes(dtb, report[0]))[1:]:
        if not available(dtb, entry):
            continue
        label = get(dtb, entry, 'label', 's')
        index = int(get(dtb, entry, 'reg'), 16)
        if index in seen:
            raise AssertionError(f'{board}: {label} and {seen[index]} share bit {index:#x}')
        if index > 63:
            raise AssertionError(f'{board}: {label} has bit {index:#x}, the report has 64')
        seen[index] = label
        # Everything but the GPU must start on an Ultra even if the PMP never answers
        if board.startswith('t6022') and label != 'pmp-gfx' and \
                get(dtb, entry, 'apple,no-ack', 's') is None:
            raise AssertionError(f'{board}: {label} waits for the PMP')
    if board.startswith('t6022') and not set(DIE1) <= set(seen.values()):
        raise AssertionError(f'{board}: die 1 lacks {sorted(set(DIE1) - set(seen.values()))}')

    if table:
        if len(table) % RECORD:
            raise AssertionError(f'{board}: soc-device is not a list of records')
        names = [table[i + 0x74:i + RECORD].rstrip(b'\0').decode()
                 for i in range(0, len(table), RECORD)]
        for index, label in seen.items():
            want = DIE1.get(label)
            if index >= len(names) or (want and names[index] != want):
                name = names[index] if index < len(names) else 'no record'
                raise AssertionError(f'{board}: {label} asks for {name}')
    print(f'{board}: PMP handed to the boot loader, {len(seen)} requests'
          + (', records verified' if table else ''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--tree', type=Path, default=ROOT)
    parser.add_argument('--dtc', default='dtc')
    parser.add_argument('--soc-device', action='append', default=[],
                        metavar='BOARD=FILE')
    parser.add_argument('--mutation', choices=MUTATIONS,
                        help='Break the M2 Ultra as a negative control')
    args = parser.parse_args()
    tables = {b: Path(f).read_bytes() for b, f in
              (item.split('=', 1) for item in args.soc_device)}
    tree = args.tree.resolve()
    found = boards(tree)
    if not any(p.stem.startswith('t6022') for p in found):
        raise AssertionError('no M2 Ultra device tree found')
    if set(tables) - {p.stem for p in found}:
        raise AssertionError('--soc-device names an unknown board')
    with tempfile.TemporaryDirectory() as output:
        for source in found:
            dtb = Path(output) / f'{source.stem}.dtb'
            dts = subprocess.check_output([
                'cpp', '-nostdinc', '-undef', '-D__DTS__', '-I', tree / 'include',
                '-x', 'assembler-with-cpp', source])
            if args.mutation and source.stem.startswith('t6022'):
                dts += f'\n{MUTATIONS[args.mutation]}\n'.encode()
            subprocess.run([args.dtc, '-q', '-I', 'dts', '-O', 'dtb', '-o', dtb],
                           input=dts, check=True)
            check(dtb, source.stem, tables.get(source.stem))


if __name__ == '__main__':
    try:
        main()
    except AssertionError as exc:
        raise SystemExit(f'Assertion failed: {exc}') from exc
