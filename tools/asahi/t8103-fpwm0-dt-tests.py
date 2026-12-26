#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T8103 fpwm0 DT wiring, PMGR parent chain, and fpwm1 separation."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ALL_BOARDS = ("t8103-j274", "t8103-j293", "t8103-j313", "t8103-j456", "t8103-j457")
LAPTOP_BOARDS = {"t8103-j293", "t8103-j313"}
BINDING = "Documentation/devicetree/bindings/pwm/apple,s5l-fpwm.yaml"
EXPECTED_FPWM0_REG = (0x2, 0x35040000, 0x0, 0x4000)
EXPECTED_FPWM1_REG = (0x2, 0x35044000, 0x0, 0x4000)
EXPECTED_FPWM0_IRQ = (0, 632, 4)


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


def is_enabled(dtb, node):
    if not has_prop(dtb, node, "status"):
        return True
    status, = fdtget(dtb, node, "status")
    return status == "okay"


def phandle(dtb, node):
    val, = (int(w) for w in fdtget(dtb, node, "phandle", "u"))
    return val


def compile_dtb(tree, output, dtc, board, mutation):
    source = tree / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation == "wrong-compat":
        text += '\n&fpwm0 { compatible = "apple,t8103-pwm", "apple,pwm"; };\n'
    elif mutation == "drop-clocks":
        text += "\n&fpwm0 { /delete-property/ clocks; };\n"
    elif mutation == "drop-pwm-cells":
        text += "\n&fpwm0 { /delete-property/ #pwm-cells; };\n"
    elif mutation == "disable-fpwm0":
        text += '\n&fpwm0 { status = "disabled"; };\n'
    elif mutation == "disable-ps-fpwm0":
        text += '\n&ps_fpwm0 { status = "disabled"; };\n'
    elif mutation == "collide-fpwm1":
        text += "\n&fpwm0 { reg = <0x2 0x35044000 0x0 0x4000>; };\n"

    subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text.encode("utf-8"), check=True)
    return dtb


def check_binding(tree):
    text = (tree / BINDING).read_text(encoding="utf-8")
    if "- apple,t8103-fpwm" not in text:
        raise AssertionError(f"{BINDING}: missing apple,t8103-fpwm")
    if "const: apple,s5l-fpwm" not in text:
        raise AssertionError(f"{BINDING}: missing const apple,s5l-fpwm")


def check_board(dtb, board):
    fpwm0 = symbol(dtb, "fpwm0")
    fpwm1 = symbol(dtb, "fpwm1")
    ps_fpwm0 = symbol(dtb, "ps_fpwm0")
    ps_fpwm1 = symbol(dtb, "ps_fpwm1")
    ps_sio = symbol(dtb, "ps_sio")
    clkref = symbol(dtb, "clkref")
    aic = symbol(dtb, "aic")

    if fpwm0 != "/soc/pwm@235040000":
        raise AssertionError(f"{board}: fpwm0={fpwm0}, expected /soc/pwm@235040000")
    if not is_enabled(dtb, fpwm0):
        raise AssertionError(f"{board}: {fpwm0} is disabled")

    compat = fdtget(dtb, fpwm0, "compatible", "s")
    if compat != ["apple,t8103-fpwm", "apple,s5l-fpwm"]:
        raise AssertionError(f"{board}: compatible={compat}")

    reg0 = tuple(int(w) for w in fdtget(dtb, fpwm0, "reg", "u"))
    if reg0 != EXPECTED_FPWM0_REG:
        raise AssertionError(f"{board}: fpwm0 reg={reg0}, expected {EXPECTED_FPWM0_REG}")

    clks = tuple(int(w) for w in fdtget(dtb, fpwm0, "clocks", "u"))
    if clks != (phandle(dtb, clkref),):
        raise AssertionError(f"{board}: fpwm0 clocks={clks}, expected clkref")

    cells = tuple(int(w) for w in fdtget(dtb, fpwm0, "#pwm-cells", "u"))
    if cells != (2,):
        raise AssertionError(f"{board}: fpwm0 #pwm-cells={cells}, expected (2,)")

    irq_parent = tuple(int(w) for w in fdtget(dtb, fpwm0, "interrupt-parent", "u"))
    if irq_parent != (phandle(dtb, aic),):
        raise AssertionError(f"{board}: fpwm0 interrupt-parent={irq_parent}, expected aic")

    irqs = tuple(int(w) for w in fdtget(dtb, fpwm0, "interrupts", "u"))
    if irqs != EXPECTED_FPWM0_IRQ:
        raise AssertionError(f"{board}: fpwm0 interrupts={irqs}, expected {EXPECTED_FPWM0_IRQ}")

    pds0 = tuple(int(w) for w in fdtget(dtb, fpwm0, "power-domains", "u"))
    if pds0 != (phandle(dtb, ps_fpwm0),):
        raise AssertionError(f"{board}: fpwm0 power-domains={pds0}, expected ps_fpwm0")

    for name, node in (("ps_fpwm0", ps_fpwm0), ("ps_sio", ps_sio)):
        if not is_enabled(dtb, node):
            raise AssertionError(f"{board}: {name} ({node}) is disabled")

    ps0_parents = tuple(int(w) for w in fdtget(dtb, ps_fpwm0, "power-domains", "u"))
    if phandle(dtb, ps_sio) not in ps0_parents:
        raise AssertionError(f"{board}: ps_fpwm0 parent={ps0_parents}, expected ps_sio")

    # Ensure fpwm1 stays cleanly separated and retains per-board enablement.
    if fpwm1 != "/soc/pwm@235044000":
        raise AssertionError(f"{board}: fpwm1={fpwm1}, expected /soc/pwm@235044000")
    reg1 = tuple(int(w) for w in fdtget(dtb, fpwm1, "reg", "u"))
    if reg1 != EXPECTED_FPWM1_REG or reg0[:2] == reg1[:2]:
        raise AssertionError(f"{board}: fpwm1 reg={reg1} conflicts with fpwm0 {reg0}")
    pds1 = tuple(int(w) for w in fdtget(dtb, fpwm1, "power-domains", "u"))
    if pds1 != (phandle(dtb, ps_fpwm1),):
        raise AssertionError(f"{board}: fpwm1 power-domains={pds1}, expected ps_fpwm1")
    want_fpwm1 = board in LAPTOP_BOARDS
    if is_enabled(dtb, fpwm1) != want_fpwm1:
        raise AssertionError(f"{board}: fpwm1 enabled={is_enabled(dtb, fpwm1)}, expected {want_fpwm1}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", default="dtc", help="Path to dtc binary")
    parser.add_argument("--output", required=True, type=Path,
                        help="Directory for compiled temporary DTBs")
    parser.add_argument(
        "--mutation",
        choices=(
            "wrong-compat",
            "drop-clocks",
            "drop-pwm-cells",
            "disable-fpwm0",
            "disable-ps-fpwm0",
            "collide-fpwm1",
        ),
        help="Inject a single broken DT mutation (negative control)",
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = args.tree.resolve()

    check_binding(tree)
    for board in ALL_BOARDS:
        dtb = compile_dtb(tree, args.output, args.dtc, board, args.mutation)
        check_board(dtb, board)

    print(f"PASS: T8103 fpwm0 DT checks ({len(ALL_BOARDS)} boards)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
