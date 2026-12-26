#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Every Mac whose device tree enables a sleep controller names its SMC's wake reasons.

The SMC driver has no table of its own: without apple,wake-reasons no wake is recognised, so a
lid that closes or a port that changes during a sleep wakes the Mac fully.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
SLEEP = re.compile(r"apple,t\d+(-\w+)?-sleep")
MUTATED = "t6050-j716c"
MUTATIONS = {
    "drop-table": "/delete-property/ apple,wake-reasons; /delete-property/ apple,wake-reason-names;",
    "drop-name": 'apple,wake-reason-names = "pwrbtn", "lid";',
    "repeat-bit": "apple,wake-reasons = <0 8 8 11 13 35 40 41 42 43 44 45 48>;",
    "board-policy": 'apple,dark-wake-reasons = "wifibt";',
}


def nodes(blob):
    """Yield the properties of every node of a flattened device tree."""
    _, _, struct_off, strings_off = struct.unpack_from(">4I", blob)
    pos, stack = struct_off, []
    while True:
        token, = struct.unpack_from(">I", blob, pos)
        pos += 4
        if token == 1:      # FDT_BEGIN_NODE
            pos = (blob.index(b"\0", pos) + 4) & ~3
            stack.append({})
        elif token == 2:    # FDT_END_NODE
            yield stack.pop()
        elif token == 3:    # FDT_PROP
            size, name = struct.unpack_from(">2I", blob, pos)
            name += strings_off
            stack[-1][blob[name:blob.index(b"\0", name)].decode()] = blob[pos + 8:pos + 8 + size]
            pos = (pos + 8 + size + 3) & ~3
        elif token == 9:    # FDT_END
            return


def strings(value):
    return value.decode().rstrip("\0").split("\0") if value else []


def compile_dtb(source, dtc, mutation):
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__", "-I", str(ROOT / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source)])
    if mutation and source.stem == MUTATED:
        text += f"\n&smc {{ {MUTATIONS[mutation]} }};\n".encode()
    return subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb"], input=text,
                          stdout=subprocess.PIPE, check=True).stdout


def check(source, dtc, mutation):
    """Return whether the board sleeps; raise AssertionError if its table is missing or wrong."""
    smc, sleeps = None, False
    for node in nodes(compile_dtb(source, dtc, mutation)):
        compatible = strings(node.get("compatible"))
        if any(name.endswith("-smc") for name in compatible):
            smc = node
        if any(SLEEP.fullmatch(name) for name in compatible):
            sleeps |= strings(node.get("status", b"okay\0")) == ["okay"]
    if smc is None:
        assert not sleeps, f"{source.stem}: a sleep controller without an SMC"
        return False
    assert "apple,dark-wake-reasons" not in smc, \
        f"{source.stem}: which wakes are dark is the driver's rule, not the board's"
    raw = smc.get("apple,wake-reasons", b"")
    bits = struct.unpack(f">{len(raw) // 4}I", raw)
    names = strings(smc.get("apple,wake-reason-names"))
    assert bits or not sleeps, f"{source.stem}: sleeps without apple,wake-reasons"
    assert len(bits) == len(names), f"{source.stem}: {len(bits)} wake reasons, {len(names)} names"
    assert len(set(bits)) == len(bits) and len(set(names)) == len(names), \
        f"{source.stem}: a wake reason twice"
    return sleeps


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--mutation", choices=MUTATIONS)
    args = parser.parse_args()
    boards = sorted((ROOT / "arch/arm64/boot/dts/apple").glob("t[68]*.dts"))

    try:
        with ThreadPoolExecutor(min(8, os.cpu_count() or 1)) as pool:
            sleeping = sum(pool.map(lambda board: check(board, args.dtc, args.mutation), boards))
        assert sleeping, "no board with a sleep controller found"
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        return 1
    print(f"{sleeping} sleeping Macs of {len(boards)} boards name their SMC's wake reasons: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
