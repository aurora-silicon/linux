#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T8103 primary_spmi_monitor DT wiring and pmic1 decoupling."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
ALL_BOARDS = ("t8103-j274", "t8103-j293", "t8103-j313", "t8103-j456", "t8103-j457")
BINDING = "Documentation/devicetree/bindings/spmi/apple,spmi-monitor.yaml"

EXPECTED_MONITOR_REG = (
    0x2, 0x3d0d8e00, 0x0, 0x100,
    0x2, 0x3d0d8400, 0x0, 0x78,
)
EXPECTED_MONITOR_IRQ = (0, 343, 4)
EXPECTED_RTC_IRQ = (2, 1)
EXPECTED_BATT_MON_IRQ = (62, 0)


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

    if mutation == "disable-monitor":
        text += '\n&primary_spmi_monitor { status = "disabled"; };\n'
    elif mutation == "restore-pmic1-irq":
        text += (
            "\n&pmic1 {\n"
            "\tinterrupt-parent = <&primary_spmi_monitor>;\n"
            "\tinterrupts = <2 0>;\n"
            "};\n"
        )
    elif mutation == "wrong-compat":
        text += (
            '\n&primary_spmi_monitor {\n'
            '\tcompatible = "apple,t6000-spmi-monitor", "apple,spmi-monitor";\n'
            '};\n'
        )
    elif mutation == "short-counter-reg":
        text += (
            "\n&primary_spmi_monitor {\n"
            "\treg = <0x2 0x3d0d8e00 0x0 0x100>,\n"
            "\t      <0x2 0x3d0d8400 0x0 0x74>;\n"
            "};\n"
        )
    elif mutation == "drop-battery-monitor":
        text += "\n&pmic1 { /delete-node/ battery-monitor; };\n"

    subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text.encode("utf-8"), check=True)
    return dtb


def check_binding(tree):
    text = (tree / BINDING).read_text(encoding="utf-8")
    if "- apple,t8103-spmi-monitor" not in text:
        raise AssertionError(f"{BINDING}: missing apple,t8103-spmi-monitor")
    if "- const: apple,spmi-monitor" not in text:
        raise AssertionError(f"{BINDING}: missing const apple,spmi-monitor")


def check_board(dtb, board):
    mon = symbol(dtb, "primary_spmi_monitor")
    pmic1 = symbol(dtb, "pmic1")
    pmu_rtc = symbol(dtb, "pmu_rtc")
    nub_spmi = symbol(dtb, "nub_spmi")
    aic = symbol(dtb, "aic")

    if mon != "/soc/spmi-monitor@23d0d8e00":
        raise AssertionError(f"{board}: primary_spmi_monitor={mon}")
    if not is_enabled(dtb, mon):
        raise AssertionError(f"{board}: {mon} is disabled")

    compat = fdtget(dtb, mon, "compatible", "s")
    if compat != ["apple,t8103-spmi-monitor", "apple,spmi-monitor"]:
        raise AssertionError(f"{board}: compatible={compat}")

    reg = tuple(int(w) for w in fdtget(dtb, mon, "reg", "u"))
    if reg != EXPECTED_MONITOR_REG:
        raise AssertionError(f"{board}: reg={reg}, expected {EXPECTED_MONITOR_REG}")

    irq_parent = tuple(int(w) for w in fdtget(dtb, mon, "interrupt-parent", "u"))
    if irq_parent != (phandle(dtb, aic),):
        raise AssertionError(f"{board}: interrupt-parent={irq_parent}")

    irqs = tuple(int(w) for w in fdtget(dtb, mon, "interrupts", "u"))
    if irqs != EXPECTED_MONITOR_IRQ:
        raise AssertionError(f"{board}: interrupts={irqs}")

    ctrl = tuple(int(w) for w in fdtget(dtb, mon, "apple,controller", "u"))
    if ctrl != (phandle(dtb, nub_spmi),):
        raise AssertionError(f"{board}: apple,controller={ctrl}")

    # pmic1 must not depend on primary_spmi_monitor via fw_devlink.
    if has_prop(dtb, pmic1, "interrupt-parent"):
        raise AssertionError(f"{board}: pmic1 still has interrupt-parent")
    if has_prop(dtb, pmic1, "interrupts"):
        raise AssertionError(f"{board}: pmic1 still has interrupts")

    # pmu_rtc keeps its alarm interrupt on nub_spmi.
    rtc_parent = tuple(int(w) for w in fdtget(dtb, pmu_rtc, "interrupt-parent", "u"))
    if rtc_parent != (phandle(dtb, nub_spmi),):
        raise AssertionError(f"{board}: pmu_rtc interrupt-parent={rtc_parent}")
    rtc_irqs = tuple(int(w) for w in fdtget(dtb, pmu_rtc, "interrupts", "u"))
    if rtc_irqs != EXPECTED_RTC_IRQ:
        raise AssertionError(f"{board}: pmu_rtc interrupts={rtc_irqs}")

    # battery_monitor remains under pmic1, matching t6000-aux-spmi.dtsi.
    batt = f"{pmic1}/battery-monitor"
    batt_compat = fdtget(dtb, batt, "compatible", "s")
    if batt_compat != ["apple,t8103-battery-monitor", "apple,battery-monitor"]:
        raise AssertionError(f"{board}: battery_monitor compatible={batt_compat}")
    batt_parent = tuple(int(w) for w in fdtget(dtb, batt, "interrupt-parent", "u"))
    if batt_parent != (phandle(dtb, mon),):
        raise AssertionError(f"{board}: battery_monitor interrupt-parent={batt_parent}")
    batt_irqs = tuple(int(w) for w in fdtget(dtb, batt, "interrupts", "u"))
    if batt_irqs != EXPECTED_BATT_MON_IRQ:
        raise AssertionError(f"{board}: battery_monitor interrupts={batt_irqs}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", default="dtc", help="Path to dtc binary")
    parser.add_argument("--output", required=True, type=Path,
                        help="Directory for compiled temporary DTBs")
    parser.add_argument(
        "--mutation",
        choices=(
            "disable-monitor",
            "restore-pmic1-irq",
            "wrong-compat",
            "short-counter-reg",
            "drop-battery-monitor",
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

    print(f"PASS: T8103 primary_spmi_monitor DT checks ({len(ALL_BOARDS)} boards)")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
