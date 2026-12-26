#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T6000/T6001/T6002 AVE CPU DART DAPF register windows across all boards."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
T6000_BOARDS = ("t6000-j314s", "t6000-j316s")
T6001_BOARDS = ("t6001-j314c", "t6001-j316c", "t6001-j375c")
T6002_BOARDS = ("t6002-j375d",)
ALL_BOARDS = T6000_BOARDS + T6001_BOARDS + T6002_BOARDS

AVE_INSTANCES = {
    "ave": {
        "dart0": "ave_dart0",
        "dart1": "ave_dart1",
        "dart0_reg": (0x4, 0x0d040000, 0x0, 0x4000, 0x4, 0x0d044000, 0x0, 0x4000),
        "dart1_reg": (0x4, 0x0d030000, 0x0, 0x4000),
        "irq": (0, 0, 1028, 4),
        "pd": "ps_venc_sys",
    },
    "ave1": {
        "dart0": "ave1_dart0",
        "dart1": "ave1_dart1",
        "dart0_reg": (0x5, 0x07040000, 0x0, 0x4000, 0x5, 0x07044000, 0x0, 0x4000),
        "dart1_reg": (0x5, 0x07030000, 0x0, 0x4000),
        "irq": (0, 0, 1038, 4),
        "pd": "ps_venc1_sys",
    },
    "ave2": {
        "dart0": "ave2_dart0",
        "dart1": "ave2_dart1",
        "dart0_reg": (0x4, 0x0d040000, 0x0, 0x4000, 0x4, 0x0d044000, 0x0, 0x4000),
        "dart1_reg": (0x4, 0x0d030000, 0x0, 0x4000),
        "irq": (0, 1, 1028, 4),
        "pd": "ps_venc_sys_die1",
    },
    "ave3": {
        "dart0": "ave3_dart0",
        "dart1": "ave3_dart1",
        "dart0_reg": (0x5, 0x07040000, 0x0, 0x4000, 0x5, 0x07044000, 0x0, 0x4000),
        "dart1_reg": (0x5, 0x07030000, 0x0, 0x4000),
        "irq": (0, 1, 1038, 4),
        "pd": "ps_venc1_sys_die1",
    },
}


def fdtget(dtb, node, prop, kind="s"):
    result = subprocess.run(["fdtget", "-t", kind, str(dtb), node, prop],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}/{prop}: {result.stderr.strip()}")
    return result.stdout.split()


def has_prop(dtb, node, prop):
    result = subprocess.run(["fdtget", "-p", str(dtb), node],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}: {result.stderr.strip()}")
    return prop in result.stdout.splitlines()


def symbol(dtb, name):
    path, = fdtget(dtb, "/__symbols__", name)
    return path


def phandle(dtb, node):
    val, = (int(w) for w in fdtget(dtb, node, "phandle", "u"))
    return val


def board_instances(board):
    if board in T6000_BOARDS:
        return ("ave",)
    if board in T6001_BOARDS:
        return ("ave", "ave1")
    return ("ave", "ave1", "ave2", "ave3")


def compile_dtb(tree, output, dtc, board, mutation):
    source = tree / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation and board in T6001_BOARDS + T6002_BOARDS:
        if mutation == "drop-dapf-reg":
            text += (
                "\n&ave1_dart0 {\n"
                "\treg = <0x5 0x07040000 0x0 0x4000>;\n"
                "\t/delete-property/ reg-names;\n"
                "};\n"
            )
        elif mutation == "drop-reg-names":
            text += "\n&ave1_dart0 { /delete-property/ reg-names; };\n"
        elif mutation == "wrong-reg-names":
            text += '\n&ave1_dart0 { reg-names = "dapf", "dart"; };\n'
        elif mutation == "wrong-dapf-addr":
            text += (
                "\n&ave1_dart0 {\n"
                "\treg = <0x5 0x07040000 0x0 0x4000>,\n"
                "\t      <0x5 0x07048000 0x0 0x4000>;\n"
                "};\n"
            )
        elif mutation == "add-dapf-ranges":
            text += (
                "\n&ave1_dart0 {\n"
                "\tapple,dapf-ranges = /bits/ 64 <0x507044000 0x507044063>;\n"
                "};\n"
            )
    if mutation == "drop-die1-dapf" and board in T6002_BOARDS:
        text += (
            "\n&ave3_dart0 {\n"
            "\treg = <0x5 0x07040000 0x0 0x4000>;\n"
            "\t/delete-property/ reg-names;\n"
            "};\n"
        )

    proc = subprocess.run(
        [dtc, "-@", "-I", "dts", "-O", "dtb", "-o", str(dtb), "-"],
        input=text.encode("utf-8"),
        capture_output=True,
    )
    if proc.returncode != 0:
        raise AssertionError(f"dtc failed for {board}: {proc.stderr.decode('utf-8', 'replace')}")
    return dtb


def check_instance(dtb, board, name):
    spec = AVE_INSTANCES[name]
    ave = symbol(dtb, name)
    dart0 = symbol(dtb, spec["dart0"])
    dart1 = symbol(dtb, spec["dart1"])
    aic = symbol(dtb, "aic")
    pd = symbol(dtb, spec["pd"])

    compat = fdtget(dtb, dart0, "compatible")
    if not compat or compat[0] != "apple,t6000-dart":
        raise AssertionError(f"{board}: {spec['dart0']} compatible={compat}")

    reg = tuple(int(w) for w in fdtget(dtb, dart0, "reg", "u"))
    if reg != spec["dart0_reg"]:
        raise AssertionError(f"{board}: {spec['dart0']} reg={reg}, expected {spec['dart0_reg']}")

    reg_names = tuple(fdtget(dtb, dart0, "reg-names"))
    if reg_names != ("dart", "dapf"):
        raise AssertionError(f"{board}: {spec['dart0']} reg-names={reg_names}")

    if has_prop(dtb, dart0, "apple,dapf-ranges"):
        raise AssertionError(
            f"{board}: {spec['dart0']} unexpectedly sets apple,dapf-ranges "
            "(T6000 DAPF must be read back from loader state at probe)"
        )

    irq_parent = tuple(int(w) for w in fdtget(dtb, dart0, "interrupt-parent", "u"))
    if irq_parent != (phandle(dtb, aic),):
        raise AssertionError(f"{board}: {spec['dart0']} interrupt-parent={irq_parent}")

    irqs = tuple(int(w) for w in fdtget(dtb, dart0, "interrupts", "u"))
    if irqs != spec["irq"]:
        raise AssertionError(f"{board}: {spec['dart0']} interrupts={irqs}")

    pds = tuple(int(w) for w in fdtget(dtb, dart0, "power-domains", "u"))
    if pds != (phandle(dtb, pd),):
        raise AssertionError(f"{board}: {spec['dart0']} power-domains={pds}")

    reg1 = tuple(int(w) for w in fdtget(dtb, dart1, "reg", "u"))
    if reg1 != spec["dart1_reg"]:
        raise AssertionError(f"{board}: {spec['dart1']} reg={reg1}, expected {spec['dart1_reg']}")
    if has_prop(dtb, dart1, "reg-names"):
        raise AssertionError(f"{board}: {spec['dart1']} unexpectedly defines reg-names")

    iommus = tuple(int(w) for w in fdtget(dtb, ave, "iommus", "u"))
    expected_iommus = (phandle(dtb, dart0), 0, phandle(dtb, dart1), 0)
    if iommus != expected_iommus:
        raise AssertionError(f"{board}: {name} iommus={iommus}, expected {expected_iommus}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", default="dtc", help="Path to dtc binary")
    parser.add_argument("--output", required=True, type=Path,
                        help="Directory for compiled temporary DTBs")
    parser.add_argument(
        "--mutation",
        choices=(
            "drop-dapf-reg",
            "drop-reg-names",
            "wrong-reg-names",
            "wrong-dapf-addr",
            "add-dapf-ranges",
            "drop-die1-dapf",
        ),
        help="Inject a single broken DT mutation (negative control)",
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = args.tree.resolve()

    for board in ALL_BOARDS:
        dtb = compile_dtb(tree, args.output, args.dtc, board, args.mutation)
        for inst in board_instances(board):
            check_instance(dtb, board, inst)

    print(f"PASS: T600x AVE CPU DART DAPF DT checks ({len(ALL_BOARDS)} boards)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
