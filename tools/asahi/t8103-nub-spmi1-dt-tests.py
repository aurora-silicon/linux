#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T8103 nub_spmi1 and bounded read-only Simetra PMIC DT wiring."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ALL_BOARDS = ("t8103-j274", "t8103-j293", "t8103-j313", "t8103-j456", "t8103-j457")
NVMEM_BINDING = "Documentation/devicetree/bindings/nvmem/apple,spmi-nvmem.yaml"
SPMI_BINDING = "Documentation/devicetree/bindings/spmi/apple,spmi.yaml"

EXPECTED_SPMI1_REG = (
    0x2, 0x3d0e1300, 0x0, 0x100,
    0x2, 0x3d0e0e00, 0x0, 0x100,
    0x2, 0x3d0e0400, 0x0, 0x78,
)
EXPECTED_SPMI1_IRQ = (0, 353, 4)
EXPECTED_SIMETRA_REG = (0xf, 0)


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


def subnodes(dtb, node):
    result = subprocess.run(["fdtget", "-l", str(dtb), node],
                            capture_output=True, text=True)
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node} subnodes: {result.stderr.strip()}")
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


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

    if mutation == "disable-bus":
        text += '\n&nub_spmi1 { status = "disabled"; };\n'
    elif mutation == "disable-simetra":
        text += '\n&simetra { status = "disabled"; };\n'
    elif mutation == "drop-read-only":
        text += "\n&simetra { /delete-property/ read-only; };\n"
    elif mutation == "wrong-response-vector":
        text += "\n&nub_spmi1 { apple,response-vector = <256>; };\n"
    elif mutation == "add-simetra-child":
        text += (
            "\n&simetra {\n"
            "\tnvmem-layout {\n"
            '\t\tcompatible = "fixed-layout";\n'
            "\t};\n"
            "};\n"
        )
    elif mutation == "wrong-simetra-compat":
        text += '\n&simetra { compatible = "apple,sera-pmic", "apple,spmi-nvmem"; };\n'

    subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text.encode("utf-8"), check=True)
    return dtb


def check_bindings(tree):
    nvmem_text = (tree / NVMEM_BINDING).read_text(encoding="utf-8")
    if "- apple,simetra-pmic" not in nvmem_text:
        raise AssertionError(f"{NVMEM_BINDING}: missing apple,simetra-pmic")
    if "- const: apple,spmi-nvmem" not in nvmem_text:
        raise AssertionError(f"{NVMEM_BINDING}: missing const apple,spmi-nvmem")
    spmi_text = (tree / SPMI_BINDING).read_text(encoding="utf-8")
    if "- apple,t8103-spmi" not in spmi_text:
        raise AssertionError(f"{SPMI_BINDING}: missing apple,t8103-spmi")


def check_board(dtb, board):
    spmi1 = symbol(dtb, "nub_spmi1")
    simetra = symbol(dtb, "simetra")
    aic = symbol(dtb, "aic")

    if spmi1 != "/soc/spmi@23d0e1300":
        raise AssertionError(f"{board}: nub_spmi1={spmi1}")
    if not is_enabled(dtb, spmi1):
        raise AssertionError(f"{board}: {spmi1} is disabled")

    spmi_compat = fdtget(dtb, spmi1, "compatible", "s")
    if spmi_compat != ["apple,t8103-spmi", "apple,spmi"]:
        raise AssertionError(f"{board}: nub_spmi1 compatible={spmi_compat}")

    spmi_reg = tuple(int(w) for w in fdtget(dtb, spmi1, "reg", "u"))
    if spmi_reg != EXPECTED_SPMI1_REG:
        raise AssertionError(f"{board}: nub_spmi1 reg={spmi_reg}")

    irq_parent = tuple(int(w) for w in fdtget(dtb, spmi1, "interrupt-parent", "u"))
    if irq_parent != (phandle(dtb, aic),):
        raise AssertionError(f"{board}: nub_spmi1 interrupt-parent={irq_parent}")

    irqs = tuple(int(w) for w in fdtget(dtb, spmi1, "interrupts", "u"))
    if irqs != EXPECTED_SPMI1_IRQ:
        raise AssertionError(f"{board}: nub_spmi1 interrupts={irqs}")

    resp_vec, = (int(w) for w in fdtget(dtb, spmi1, "apple,response-vector", "u"))
    if resp_vec != 192:
        raise AssertionError(f"{board}: nub_spmi1 apple,response-vector={resp_vec}")

    if not has_prop(dtb, spmi1, "interrupt-controller"):
        raise AssertionError(f"{board}: nub_spmi1 missing interrupt-controller")

    if simetra != "/soc/spmi@23d0e1300/pmic@f":
        raise AssertionError(f"{board}: simetra={simetra}")
    if not is_enabled(dtb, simetra):
        raise AssertionError(f"{board}: {simetra} is disabled")

    sim_compat = fdtget(dtb, simetra, "compatible", "s")
    if sim_compat != ["apple,simetra-pmic", "apple,spmi-nvmem"]:
        raise AssertionError(f"{board}: simetra compatible={sim_compat}")

    sim_reg = tuple(int(w) for w in fdtget(dtb, simetra, "reg", "u"))
    if sim_reg != EXPECTED_SIMETRA_REG:
        raise AssertionError(f"{board}: simetra reg={sim_reg}")

    # Must stay read-only and childless so apple-spmi-nvmem binds the 10-byte ID-only provider.
    if not has_prop(dtb, simetra, "read-only"):
        raise AssertionError(f"{board}: simetra missing read-only")

    children = subnodes(dtb, simetra)
    if children:
        raise AssertionError(f"{board}: simetra has unexpected children {children}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", default="dtc", help="Path to dtc binary")
    parser.add_argument("--output", required=True, type=Path,
                        help="Directory for compiled temporary DTBs")
    parser.add_argument(
        "--mutation",
        choices=(
            "disable-bus",
            "disable-simetra",
            "drop-read-only",
            "wrong-response-vector",
            "add-simetra-child",
            "wrong-simetra-compat",
        ),
        help="Inject a single broken DT mutation (negative control)",
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = args.tree.resolve()

    check_bindings(tree)
    for board in ALL_BOARDS:
        dtb = compile_dtb(tree, args.output, args.dtc, board, args.mutation)
        check_board(dtb, board)

    print(f"PASS: T8103 nub_spmi1 and Simetra PMIC DT checks ({len(ALL_BOARDS)} boards)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
