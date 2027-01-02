#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T8103 J313 SMC hwmon rail channels, labels, uniqueness and isolation."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
OTHER_BOARDS = ("t8103-j274", "t8103-j293", "t8103-j456", "t8103-j457")

EXPECTED_NEW_RAILS = {
    # Voltages (26)
    "voltage-VP0R": ("VP0R", "PMU VP0R"),
    "voltage-VP0b": ("VP0b", "P-cluster VP0b"),
    "voltage-VP0l": ("VP0l", "PMU VP0l"),
    "voltage-VP1b": ("VP1b", "GPU VP1b"),
    "voltage-VP2b": ("VP2b", "SoC VP2b"),
    "voltage-VP3l": ("VP3l", "PMU VP3l"),
    "voltage-VP7b": ("VP7b", "PMU VP7b"),
    "voltage-VP7l": ("VP7l", "PMU VP7l"),
    "voltage-VP8b": ("VP8b", "PMU VP8b"),
    "voltage-VP9b": ("VP9b", "PMU VP9b"),
    "voltage-VP9l": ("VP9l", "PMU VP9l"),
    "voltage-VPbb": ("VPbb", "E-cluster VPbb"),
    "voltage-VPeb": ("VPeb", "PMU VPeb"),
    "voltage-VR4b": ("VR4b", "Memory VR4b"),
    "voltage-VR4l": ("VR4l", "Rail VR4l"),
    "voltage-VR5b": ("VR5b", "Rail VR5b"),
    "voltage-VR6b": ("VR6b", "Rail VR6b"),
    "voltage-VR8l": ("VR8l", "Rail VR8l"),
    "voltage-VRab": ("VRab", "Rail VRab"),
    "voltage-VRbl": ("VRbl", "Rail VRbl"),
    "voltage-VRcb": ("VRcb", "Rail VRcb"),
    "voltage-VRcl": ("VRcl", "Rail VRcl"),
    "voltage-VRdb": ("VRdb", "Rail VRdb"),
    "voltage-VRkl": ("VRkl", "Rail VRkl"),
    "voltage-Vb0f": ("Vb0f", "SMC Vb0f"),
    "voltage-Vb1f": ("Vb1f", "SMC Vb1f"),
    # Currents (19)
    "current-IMVC": ("IMVC", "SoC IMVC"),
    "current-IP0b": ("IP0b", "P-cluster IP0b"),
    "current-IP0l": ("IP0l", "PMU IP0l"),
    "current-IP1b": ("IP1b", "GPU IP1b"),
    "current-IP2b": ("IP2b", "SoC IP2b"),
    "current-IP7b": ("IP7b", "PMU IP7b"),
    "current-IP7l": ("IP7l", "PMU IP7l"),
    "current-IP8b": ("IP8b", "PMU IP8b"),
    "current-IPBR": ("IPBR", "PMU IPBR"),
    "current-IPbb": ("IPbb", "E-cluster IPbb"),
    "current-IR4b": ("IR4b", "Memory IR4b"),
    "current-IR4l": ("IR4l", "Rail IR4l"),
    "current-IR6b": ("IR6b", "Rail IR6b"),
    "current-IR8l": ("IR8l", "Rail IR8l"),
    "current-IRbl": ("IRbl", "Rail IRbl"),
    "current-IRcl": ("IRcl", "Rail IRcl"),
    "current-Ib0f": ("Ib0f", "SMC Ib0f"),
    "current-Ib4f": ("Ib4f", "SMC Ib4f"),
    "current-Ib8f": ("Ib8f", "SMC Ib8f"),
    # Powers (11)
    "power-PP0l": ("PP0l", "PMU PP0l"),
    "power-PP1b": ("PP1b", "GPU PP1b"),
    "power-PP2b": ("PP2b", "SoC PP2b"),
    "power-PP7l": ("PP7l", "PMU PP7l"),
    "power-PP8b": ("PP8b", "PMU PP8b"),
    "power-PR4b": ("PR4b", "Memory PR4b"),
    "power-PR4l": ("PR4l", "Rail PR4l"),
    "power-PR6b": ("PR6b", "Rail PR6b"),
    "power-PR8l": ("PR8l", "Rail PR8l"),
    "power-PRbl": ("PRbl", "Rail PRbl"),
    "power-PRcl": ("PRcl", "Rail PRcl"),
}

EXCLUDED_KEYS = {
    "PHPB", "PHPM", "PHPS", "PZl0",
    "VP3b", "IP3b", "PP3b", "IP3l", "PP3l",
    "IP9b", "PP9b", "IP9l", "PP9l", "IPeb", "PPeb",
    "IR5b", "PR5b", "IRab", "PRab", "IRcb", "PRcb", "IRdb", "PRdb", "IRkl", "PRkl",
    "IBLR", "PBLR", "IKBC", "PKBC", "IW3C", "PW3C", "IO3R", "PO3R", "IO5R", "PO5R", "PGDP",
}

BASE_POWER_PREFIX = ["PSTR", "PDTR", "PMVR", "PHPC", "PMVC", "PP0b", "PPbb", "PP7b", "PPBR", "Pb0f"]
BASE_VOLTAGE_PREFIX = ["VD0R", "SBAV"]
BASE_CURRENT_PREFIX = ["ID0R"]


def fdtget_str(dtb, node, prop):
    res = subprocess.run(["fdtget", "-t", "s", str(dtb), node, prop],
                         capture_output=True, text=True)
    if res.returncode != 0:
        raise AssertionError(f"{dtb.name}: {node}/{prop}: {res.stderr.strip()}")
    return res.stdout.strip()


def list_children(dtb, node):
    res = subprocess.run(["fdtget", "-l", str(dtb), node],
                         capture_output=True, text=True)
    if res.returncode != 0:
        raise AssertionError(f"{dtb.name}: list {node}: {res.stderr.strip()}")
    return [line.strip() for line in res.stdout.splitlines() if line.strip()]


def compile_dtb(tree, output, dtc, board, mutation):
    source = tree / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(tree / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation == "drop-gpu-rail" and board == "t8103-j313":
        text += "\n&smc_hwmon { /delete-node/ power-PP1b; };\n"
    elif mutation == "wrong-gpu-label" and board == "t8103-j313":
        text += '\n&smc_hwmon { power-PP1b { label = "PMU PP1b"; }; };\n'
    elif mutation == "drop-memory-rail" and board == "t8103-j313":
        text += "\n&smc_hwmon { /delete-node/ power-PR4b; };\n"
    elif mutation == "duplicate-key" and board == "t8103-j313":
        text += '\n&smc_hwmon { power-PP0b-dup { apple,key-id = "PP0b"; label = "Dup"; }; };\n'
    elif mutation == "include-static-budget" and board == "t8103-j313":
        text += '\n&smc_hwmon { power-PHPB { apple,key-id = "PHPB"; label = "Budget"; }; };\n'
    elif mutation == "spill-other-board" and board == "t8103-j293":
        text += '\n&smc_hwmon { power-PP1b { apple,key-id = "PP1b"; label = "GPU PP1b"; }; };\n'

    subprocess.run([dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
                   input=text.encode("utf-8"), check=True)
    return dtb


def check_j313(dtb):
    smc_hwmon = fdtget_str(dtb, "/__symbols__", "smc_hwmon")
    children = list_children(dtb, smc_hwmon)

    seen_keys = {}
    volts, currs, powers, temps = [], [], [], []
    for child in children:
        key = fdtget_str(dtb, f"{smc_hwmon}/{child}", "apple,key-id")
        label = fdtget_str(dtb, f"{smc_hwmon}/{child}", "label")
        if key in seen_keys:
            raise AssertionError(
                f"{dtb.name}: duplicate apple,key-id {key!r} on {seen_keys[key]} and {child}"
            )
        seen_keys[key] = child
        if key in EXCLUDED_KEYS:
            raise AssertionError(f"{dtb.name}: excluded static/zero key {key!r} present on {child}")
        if child.startswith("voltage-"):
            volts.append((child, key, label))
        elif child.startswith("current-"):
            currs.append((child, key, label))
        elif child.startswith("power-"):
            powers.append((child, key, label))
        elif child.startswith("temperature-"):
            temps.append((child, key, label))

    # Existing temperature index 4 must remain TCMb
    if len(temps) <= 4 or temps[4][0] != "temperature-TCMb" or temps[4][1] != "TCMb":
        raise AssertionError(f"{dtb.name}: temperature index 4 shifted: {temps[:6]}")

    # Existing base channel prefixes must stay at the start of each type
    if [k for _, k, _ in powers[:len(BASE_POWER_PREFIX)]] != BASE_POWER_PREFIX:
        raise AssertionError(f"{dtb.name}: power prefix shifted: {powers[:len(BASE_POWER_PREFIX)]}")
    if [k for _, k, _ in volts[:len(BASE_VOLTAGE_PREFIX)]] != BASE_VOLTAGE_PREFIX:
        raise AssertionError(f"{dtb.name}: voltage prefix shifted: {volts[:len(BASE_VOLTAGE_PREFIX)]}")
    if [k for _, k, _ in currs[:len(BASE_CURRENT_PREFIX)]] != BASE_CURRENT_PREFIX:
        raise AssertionError(f"{dtb.name}: current prefix shifted: {currs[:len(BASE_CURRENT_PREFIX)]}")

    by_node = {c: (k, l) for c, k, l in volts + currs + powers}
    for node, (exp_key, exp_label) in EXPECTED_NEW_RAILS.items():
        if node not in by_node:
            raise AssertionError(f"{dtb.name}: missing rail node {node}")
        got_key, got_label = by_node[node]
        if got_key != exp_key or got_label != exp_label:
            raise AssertionError(
                f"{dtb.name}: {node} got ({got_key!r}, {got_label!r}), expected ({exp_key!r}, {exp_label!r})"
            )


def check_other_board(dtb):
    smc_hwmon = fdtget_str(dtb, "/__symbols__", "smc_hwmon")
    children = set(list_children(dtb, smc_hwmon))
    leaked = sorted(children & set(EXPECTED_NEW_RAILS.keys()))
    if leaked:
        raise AssertionError(f"{dtb.name}: J313 rail nodes leaked onto other board: {leaked}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path, default=ROOT)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--mutation",
        choices=(
            "drop-gpu-rail",
            "wrong-gpu-label",
            "drop-memory-rail",
            "duplicate-key",
            "include-static-budget",
            "spill-other-board",
        ),
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    j313_dtb = compile_dtb(args.tree, args.output, args.dtc, "t8103-j313", args.mutation)
    check_j313(j313_dtb)

    for board in OTHER_BOARDS:
        other_dtb = compile_dtb(args.tree, args.output, args.dtc, board, args.mutation)
        check_other_board(other_dtb)

    print("PASS: T8103 J313 SMC hwmon rail channels verified (56 new rails, 0 duplicates, 0 spillover)")


if __name__ == "__main__":
    try:
        main()
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        sys.exit(1)
