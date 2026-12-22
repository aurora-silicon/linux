#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T6040/T6041 dual-stream DP tunnel mux wiring and pinned policy."""

import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
BOARDS = {
    "t6040-j614s": (("dcpext0", "dcpext1", "dcpext2"), 3),
    "t6040-j616s": (("dcpext0", "dcpext1"), 3),
    "t6040-j773s": (("dcpext1", "dcpext2"), 3),
    "t6041-j614c": (("dcpext1", "dcpext2", "dcpext3"), 3),
    "t6041-j616c": (("dcpext1", "dcpext2", "dcpext3"), 3),
    "t6041-j575c": (("dcpext1", "dcpext2", "dcpext3"), 4),
}


def read(dtb, node, prop, kind="s"):
    result = subprocess.run(["fdtget", "-t", kind, str(dtb), node, prop],
                            capture_output=True, text=True)
    assert result.returncode == 0, f"{dtb.name}: {node}/{prop}: {result.stderr.strip()}"
    return result.stdout.split()


def symbol(dtb, name):
    path, = read(dtb, "/__symbols__", name)
    return path


def phandle(dtb, node):
    val, = read(dtb, node, "phandle", "u")
    return int(val)


def check_dcp_pinned_policy(mutation):
    text = (ROOT / "drivers/gpu/drm/apple/dcp.c").read_text(encoding="utf-8")
    match = re.search(
        r"static const struct apple_dcp_hw_data apple_dcp_hw_t6041_dcpext = \{(.*?)\n\};",
        text,
        re.S,
    )
    assert match, "apple_dcp_hw_t6041_dcpext not found in drivers/gpu/drm/apple/dcp.c"
    body = match.group(1)
    if mutation == "drop-pinned-dual-stream":
        body = body.replace("\t.pinned_dual_stream = true,\n", "")
    assert ".pinned_dual_stream = true," in body, (
        "apple_dcp_hw_t6041_dcpext must set .pinned_dual_stream = true"
    )


def check_board(dtb, dcps, nr_ports):
    xbar_phandles = [phandle(dtb, symbol(dtb, f"atcphy{i}_xbar")) for i in range(nr_ports)]

    for dcp_sym in dcps:
        dcp = symbol(dtb, dcp_sym)
        names = read(dtb, dcp, "mux-control-names")
        cells = [int(w) for w in read(dtb, dcp, "mux-controls", "u")]

        assert len(names) <= 13, (
            f"{dtb.name}: {dcp_sym} has {len(names)} mux-controls (binding maxItems is 13)"
        )
        assert len(cells) == 2 * len(names), (
            f"{dtb.name}: {dcp_sym} mux-controls length {len(cells)} != 2 * {len(names)}"
        )

        by_name = {
            name: (cells[2 * idx], cells[2 * idx + 1])
            for idx, name in enumerate(names)
        }
        for port in range(nr_ports):
            for suffix, expected_cell in (("", 0), ("-dpin0", 1), ("-dpin1", 2)):
                key = f"typec{port}{suffix}"
                assert key in by_name, (
                    f"{dtb.name}: {dcp_sym} missing mux-control {key}"
                )
                got_phandle, got_cell = by_name[key]
                assert got_phandle == xbar_phandles[port], (
                    f"{dtb.name}: {dcp_sym} {key} phandle {got_phandle} != atcphy{port}_xbar"
                )
                assert got_cell == expected_cell, (
                    f"{dtb.name}: {dcp_sym} {key} cell {got_cell} != {expected_cell}"
                )


def compile_dtb(dtc, output, board, mutation):
    source = ROOT / "arch/arm64/boot/dts/apple" / f"{board}.dts"
    suffix = f"-{mutation}" if mutation else ""
    dtb = output / f"{board}{suffix}.dtb"
    text = subprocess.check_output([
        "cpp", "-nostdinc", "-undef", "-D__DTS__",
        "-I", str(ROOT / "scripts/dtc/include-prefixes"),
        "-x", "assembler-with-cpp", str(source),
    ]).decode("utf-8")

    if mutation and board == "t6040-j614s":
        if mutation == "drop-dpin1":
            text += (
                "\n&dcpext1 {\n"
                "\tmux-controls = <&atcphy0_xbar 0>, <&atcphy1_xbar 0>, <&atcphy2_xbar 0>,\n"
                "\t\t       <&atcphy0_xbar 1>,\n"
                "\t\t       <&atcphy1_xbar 1>, <&atcphy1_xbar 2>,\n"
                "\t\t       <&atcphy2_xbar 1>, <&atcphy2_xbar 2>;\n"
                "\tmux-control-names = \"typec0\", \"typec1\", \"typec2\",\n"
                "\t\t\t    \"typec0-dpin0\",\n"
                "\t\t\t    \"typec1-dpin0\", \"typec1-dpin1\",\n"
                "\t\t\t    \"typec2-dpin0\", \"typec2-dpin1\";\n"
                "};\n"
            )
        elif mutation == "wrong-dpin1-cell":
            text += (
                "\n&dcpext1 {\n"
                "\tmux-controls = <&atcphy0_xbar 0>, <&atcphy1_xbar 0>, <&atcphy2_xbar 0>,\n"
                "\t\t       <&atcphy0_xbar 1>, <&atcphy0_xbar 1>,\n"
                "\t\t       <&atcphy1_xbar 1>, <&atcphy1_xbar 2>,\n"
                "\t\t       <&atcphy2_xbar 1>, <&atcphy2_xbar 2>;\n"
                "\tmux-control-names = \"typec0\", \"typec1\", \"typec2\",\n"
                "\t\t\t    \"typec0-dpin0\", \"typec0-dpin1\",\n"
                "\t\t\t    \"typec1-dpin0\", \"typec1-dpin1\",\n"
                "\t\t\t    \"typec2-dpin0\", \"typec2-dpin1\";\n"
                "};\n"
            )
        elif mutation != "drop-pinned-dual-stream":
            raise AssertionError(f"unknown mutation: {mutation}")

    subprocess.run(
        [dtc, "-@", "-q", "-I", "dts", "-O", "dtb", "-o", str(dtb)],
        input=text.encode("utf-8"),
        check=True,
    )
    return dtb


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dtc", required=True)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--mutation",
        choices=("drop-dpin1", "wrong-dpin1-cell", "drop-pinned-dual-stream"),
    )
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    check_dcp_pinned_policy(args.mutation)
    for board, (dcps, nr_ports) in BOARDS.items():
        dtb = compile_dtb(args.dtc, args.output, board, args.mutation)
        check_board(dtb, dcps, nr_ports)
        print(
            f"{board}: {len(dcps)} external DCPs wire typec0..{nr_ports - 1} + dpin0/dpin1",
            flush=True,
        )


if __name__ == "__main__":
    try:
        main()
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        raise SystemExit(1)
