#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T6021 MacBook Pro (J414c, J416c) macsmc manual fan temperature guard."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
LAPTOP_BOARDS = ("t6021-j414c", "t6021-j416c")
ALL_BOARDS = ("t6021-j414c", "t6021-j416c", "t6021-j475c")
GUARD_KEYS = (
    "TCMz",
    "Tg0X",
    "Tg0f",
    "Tg0j",
    "Tg1h",
    "Tg1l",
    "Tg2X",
    "Tg2f",
    "Tg3Z",
)
GUARD_LIMIT_MC = 100000
GUARD_HYST_MC = 10000


def fdtget(dtb, node, prop, kind="s"):
    result = subprocess.run(
        ["fdtget", "-t", kind, str(dtb), node, prop],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}/{prop}: {result.stderr.strip()}")
    return result.stdout.split()


def list_children(dtb, node):
    result = subprocess.run(
        ["fdtget", "-l", str(dtb), node],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: list {node}: {result.stderr.strip()}")
    return [line.strip() for line in result.stdout.splitlines() if line.strip()]


def has_prop(dtb, node, prop):
    result = subprocess.run(
        ["fdtget", "-p", str(dtb), node],
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}: {result.stderr.strip()}")
    return prop in result.stdout.splitlines()


def symbol(dtb, name):
    path, = fdtget(dtb, "/__symbols__", name)
    return path


def compile_dtb(tree, output, dtc, board, mutation):
    source = tree / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation == "drop-j414c-guard-keys" and board == "t6021-j414c":
        text += "\n&smc_hwmon { /delete-property/ apple,fan-guard-keys; };\n"
    elif mutation == "drop-j414c-guard-limit" and board == "t6021-j414c":
        text += "\n&smc_hwmon { /delete-property/ apple,fan-guard-millicelsius; };\n"
    elif mutation == "drop-j414c-guard-hyst" and board == "t6021-j414c":
        text += "\n&smc_hwmon { /delete-property/ apple,fan-guard-hysteresis-millicelsius; };\n"
    elif mutation == "wrong-j414c-guard-hyst" and board == "t6021-j414c":
        text += "\n&smc_hwmon { apple,fan-guard-hysteresis-millicelsius = <100000>; };\n"
    elif mutation == "bad-j414c-guard-key" and board == "t6021-j414c":
        text += '\n&smc_hwmon { apple,fan-guard-keys = "TCMz", "Tg99"; };\n'
    elif mutation == "drop-j414c-manual-control" and board == "t6021-j414c":
        text += "\n&smc_hwmon { fan-f1ac { /delete-property/ apple,fan-manual-control; }; };\n"
    elif mutation == "spill-j475c" and board == "t6021-j475c":
        text += '\n&smc_hwmon { apple,fan-guard-keys = "TCMz"; };\n'

    subprocess.run(
        [dtc, "-@", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
        input=text.encode("utf-8"),
        check=True,
        stderr=subprocess.PIPE,
    )
    return dtb


def check_laptop(dtb):
    smc_hwmon = symbol(dtb, "smc_hwmon")
    keys = tuple(fdtget(dtb, smc_hwmon, "apple,fan-guard-keys", "s"))
    if keys != GUARD_KEYS:
        raise AssertionError(
            f"{dtb.name}: apple,fan-guard-keys={keys}, expected {GUARD_KEYS}"
        )

    limit_str, = fdtget(dtb, smc_hwmon, "apple,fan-guard-millicelsius", "u")
    hyst_str, = fdtget(dtb, smc_hwmon, "apple,fan-guard-hysteresis-millicelsius", "u")
    limit = int(limit_str)
    hyst = int(hyst_str)
    if limit != GUARD_LIMIT_MC:
        raise AssertionError(
            f"{dtb.name}: apple,fan-guard-millicelsius={limit}, expected {GUARD_LIMIT_MC}"
        )
    if hyst != GUARD_HYST_MC or hyst >= limit:
        raise AssertionError(
            f"{dtb.name}: apple,fan-guard-hysteresis-millicelsius={hyst}, expected {GUARD_HYST_MC}"
        )

    for fan in ("fan-f0ac", "fan-f1ac"):
        fan_node = f"{smc_hwmon}/{fan}"
        if not has_prop(dtb, fan_node, "apple,fan-manual-control"):
            raise AssertionError(f"{dtb.name}: {fan_node} missing apple,fan-manual-control")

    sensor_nodes = {}
    for child in list_children(dtb, smc_hwmon):
        if not child.startswith("temperature-"):
            continue
        child_path = f"{smc_hwmon}/{child}"
        key_id, = fdtget(dtb, child_path, "apple,key-id", "s")
        sensor_nodes[key_id] = child_path

    for key in keys:
        if key not in sensor_nodes:
            raise AssertionError(f"{dtb.name}: guard key {key} has no temperature child")
        if key.startswith("Tg") and not has_prop(
            dtb, sensor_nodes[key], "apple,no-data-below-millicelsius"
        ):
            raise AssertionError(
                f"{dtb.name}: GPU guard key {key} missing apple,no-data-below-millicelsius"
            )


def check_j475c(dtb):
    smc_hwmon = symbol(dtb, "smc_hwmon")
    for prop in (
        "apple,fan-guard-keys",
        "apple,fan-guard-millicelsius",
        "apple,fan-guard-hysteresis-millicelsius",
    ):
        if has_prop(dtb, smc_hwmon, prop):
            raise AssertionError(f"{dtb.name}: unexpected {prop} on {smc_hwmon}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--mutation",
        choices=(
            "drop-j414c-guard-keys",
            "drop-j414c-guard-limit",
            "drop-j414c-guard-hyst",
            "wrong-j414c-guard-hyst",
            "bad-j414c-guard-key",
            "drop-j414c-manual-control",
            "spill-j475c",
        ),
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    tree = args.tree.resolve()

    try:
        for board in ALL_BOARDS:
            dtb = compile_dtb(tree, args.output, args.dtc, board, args.mutation)
            if board in LAPTOP_BOARDS:
                check_laptop(dtb)
            else:
                check_j475c(dtb)
            print(f"{board}: fan guard DT checks PASS", flush=True)
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
