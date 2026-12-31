#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the J775d sleep resources and repeated local IDs on the two CPU dies."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
STRIDE = 0x4000000000
SLEEP = "/sleep-controller@280688000"
GATE = "/soc@200000000/power-gate@28062c000"
MUTATIONS = {
    "alias-peripheral": ("<&pmgr1_die1>", "<&pmgr1>"),
    "alias-gates": ("<0x42 0x80920000", "<0x02 0x80920000"),
    "wrong-display": ("<&dcpext0_die1>", "<&dcpext0>"),
    "wrong-pmic": ("<&nub_spmi0_die1>", "<&nub_spmi0>"),
    "alias-cpu": ("<0x42 0x80688000", "<0x02 0x80688000"),
    "disable-sleep": ('&sleep { status = "disabled"; };',),
    "enable-pmic": ('&nub_spmi0_die1 { status = "okay"; };',),
    "drop-rtc": ("73 74 76 122", "73 74 122"),
}


def compile_dtb(args):
    source = args.tree / "arch/arm64/boot/dts/apple/t6050-j775d.dts"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__", "-P",
        "-I", str(args.tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ], text=True)
    if args.mutation:
        change = MUTATIONS[args.mutation]
        if len(change) == 1:
            text += "\n" + change[0] + "\n"
        else:
            old, new = change
            start = text.index("sleep-controller@280688000")
            if text[start:].count(old) != 1:
                raise ValueError(f"mutation target not unique: {old}")
            text = text[:start] + text[start:].replace(old, new)
    args.output.mkdir(parents=True, exist_ok=True)
    dtb = args.output / f"t6050-j775d-{args.mutation or 'sleep'}.dtb"
    # Sort so libfdt resolves /soc before the similarly named /soc@... buses.
    subprocess.run([args.dtc, "-s", "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text, text=True, check=True)
    return dtb


def check(actual, expected, label):
    if actual != expected:
        raise AssertionError(f"{label}: expected {expected}, got {actual}")


def inventory(dtb):
    def get(node, prop, kind="s"):
        result = subprocess.run(["fdtget", "-t", kind, str(dtb), node, prop],
                                capture_output=True, text=True)
        if result.returncode:
            raise AssertionError(f"{node}/{prop}: {result.stderr.strip()}")
        return result.stdout.split()

    def cells(node, prop):
        return [int(v) for v in get(node, prop, "u")]

    def ranges(node):
        words = cells(node, "reg")
        check(len(words) % 4, 0, f"{node} register cells")
        return [(a << 32 | b, c << 32 | d) for a, b, c, d in zip(*[iter(words)] * 4)]

    def group(prop, labels):
        nodes = [get("/__symbols__", label)[0] for label in labels]
        check(cells(SLEEP, prop), [cells(node, "phandle")[0] for node in nodes], prop)
        return nodes

    check(get(SLEEP, "compatible"), ["apple,t6050-ultra-sleep"], "compatible")
    for node in (SLEEP, GATE):
        check(get(node, "status"), ["okay"], node)
    check(ranges(GATE), [(0x28062c000, 4)], "boot CPU gate")
    # The two dies repeat the same three clusters of six CPUs.
    cpus = subprocess.check_output(["fdtget", "-l", str(dtb), "/cpus"], text=True)
    ids = []
    for name in cpus.split():
        if name.startswith("cpu@"):
            hi, lo = cells("/cpus/" + name, "reg")
            ids.append(hi << 32 | lo)
    check(sorted(ids), sorted(base + die * 0x1000 + core for base in (0x40000, 0x40100, 0x10200)
                              for die in range(2) for core in range(6)), "CPU MPIDRs")

    bases = {"cpu-start": 0x280688000, "cluster": 0x280620000, "pwrgate": 0x28062c000,
             "wake": 0x288004000, "wake-gfx": 0x2388004000, "ptd": 0x284240000,
             "pmp-asc": 0x284e00000, "gapf": 0x2803f0000,
             "peripheral-gates": 0x280920000}
    names, regs = [], []
    for name, base in bases.items():
        size = 0x20000 if name == "ptd" else 0x4000
        names.extend([name, name + "-die1"])
        regs.extend([(base, size), (base + STRIDE, size)])
    check(get(SLEEP, "reg-names"), names, "register names")
    check(ranges(SLEEP), regs, "register banks")
    check(cells(SLEEP, "apple,wake-enable"),
          [16, 18, 28, 30, 38, 39, 62, 65, 69, 71, 72, 73, 74, 76, 122, 127,
           147, 148, 149, 150, 151, 152, 153, 154, 171, 183, 290], "AP wake sources")
    check(cells(SLEEP, "apple,wake-enable-gfx"), [1], "graphics wake sources")

    for kind, label, base, size in (("display", "pmgr0", 0x280600000, 0x4000),
                                    ("peripheral", "pmgr1", 0x280900000, 0x4000),
                                    ("memory", "pmgr4", 0x2380600000, 0xc000)):
        for die, node in enumerate(group(f"apple,{kind}-pmgrs", [label, label + "_die1"])):
            check(ranges(node), [(base + die * STRIDE, size)], node)

    pmics = [f"nub_spmi{i}" for i in range(5)]
    labels = pmics + ["nub_spmi_a0", "nub_spmi_a2", "aop_spmi0"]
    buses = group("apple,spmi-controllers", labels + [name + "_die1" for name in pmics])
    for i, node in enumerate(buses[8:]):
        base = 0x428a000000 + i * 0x40000
        check(ranges(node), [(base + off, 0x4000) for off in (0x14000, 0x4000, 0)], node)
        check(get(node, "status"), ["disabled"], node)
        check(cells(node, "interrupts"), [0, 1, 726 + 5 * i, 4], node)

    # HDMI shares a local slot with the first rear USB-C engine on the other die.
    labels = [f"dcpext{i}" for i in range(8)]
    labels[4] = "dcpext0_die1"
    for i, node in enumerate(group("apple,display-coprocessors", labels)):
        die, slot = divmod(i, 4)
        check(cells(node, "apple,dcp-index"), [slot + 1], node)
        index = get(node, "reg-names").index("coproc")
        base = (0x2b2e00000, 0x392e00000, 0x302e00000, 0x306e00000)[slot]
        check(ranges(node)[index], (base + die * STRIDE, 0x4000), node)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--mutation", choices=MUTATIONS)
    try:
        inventory(compile_dtb(parser.parse_args()))
    except AssertionError as exc:
        sys.exit(f"Assertion failed: {exc}")
    print("PASS: 36 CPUs, both power and wake banks, 13 SPMI buses and eight external displays")
