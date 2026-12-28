#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T6040/T6041 USB4 router DP IN interrupt wiring in compiled DTBs."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
BOARDS = {
    "t6040-j614s": 3,
    "t6040-j616s": 3,
    "t6040-j773s": 3,
    "t6041-j614c": 3,
    "t6041-j616c": 3,
    "t6041-j575c": 4,
}

# (sram-parity, dpin0, dpin1) AIC IRQ numbers per ATC port (stride +48).
PORT_IRQS = (
    (1791, 1786, 1787),
    (1839, 1834, 1835),
    (1887, 1882, 1883),
    (1935, 1930, 1931),
)
DPIN_OFFSETS = (0x390000, 0x398000)


def read(dtb, node, prop, kind="s", default=None):
    options = ["-d", default] if default is not None else []
    result = subprocess.run(["fdtget", "-t", kind, *options, str(dtb), node, prop],
                            capture_output=True, text=True)
    assert result.returncode == 0, f"{dtb.name}: {node}/{prop}: {result.stderr.strip()}"
    return result.stdout.split()


def symbol(dtb, name):
    path, = read(dtb, "/__symbols__", name)
    return path


def reg_base(dtb, node):
    cells = [int(w, 16) for w in read(dtb, node, "reg", "x")]
    return (cells[0] << 32) | cells[1]


def check_board(dtb, nr_ports):
    for idx in range(nr_ports):
        router = symbol(dtb, f"usb4_{idx}_acio")
        dpin0 = symbol(dtb, f"atc{idx}_dpin0")
        dpin1 = symbol(dtb, f"atc{idx}_dpin1")

        if idx < 3:
            assert read(dtb, router, "status", default="okay") in (["okay"], ["ok"]), (
                f"{dtb.name}: {router} is disabled"
            )

        assert read(dtb, router, "interrupt-names") == ["sram-parity", "dpin0", "dpin1"], (
            f"{dtb.name}: {router} unexpected interrupt-names"
        )

        # AIC IRQ cell format on T6040/T6041: <type irq flags> (0, irq, 4).
        irqs = tuple(int(w) for w in read(dtb, router, "interrupts", "u"))
        expected = tuple(cell for irq in PORT_IRQS[idx] for cell in (0, irq, 4))
        assert irqs == expected, (
            f"{dtb.name}: {router} interrupts {irqs} != expected {expected}"
        )

        # Router dpin0/dpin1 IRQs must match the standalone inventory nodes.
        dpin0_irqs = tuple(int(w) for w in read(dtb, dpin0, "interrupts", "u"))
        dpin1_irqs = tuple(int(w) for w in read(dtb, dpin1, "interrupts", "u"))
        assert irqs[3:6] == dpin0_irqs, (
            f"{dtb.name}: {router} dpin0 IRQ {irqs[3:6]} != {dpin0} {dpin0_irqs}"
        )
        assert irqs[6:9] == dpin1_irqs, (
            f"{dtb.name}: {router} dpin1 IRQ {irqs[6:9]} != {dpin1} {dpin1_irqs}"
        )

        # Router rc + 0x390000 / 0x398000 must land on atcN_dpin0 / atcN_dpin1.
        rc_base = reg_base(dtb, router)
        assert rc_base + DPIN_OFFSETS[0] == reg_base(dtb, dpin0), (
            f"{dtb.name}: {router} rc + {DPIN_OFFSETS[0]:#x} != {dpin0}"
        )
        assert rc_base + DPIN_OFFSETS[1] == reg_base(dtb, dpin1), (
            f"{dtb.name}: {router} rc + {DPIN_OFFSETS[1]:#x} != {dpin1}"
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
        if mutation == "drop-dpin-irqs":
            text += (
                "\n&usb4_0_acio {\n"
                "\tinterrupts = <0 1791 4>;\n"
                "\tinterrupt-names = \"sram-parity\";\n"
                "};\n"
            )
        elif mutation == "swap-dpin-irqs":
            text += (
                "\n&usb4_0_acio {\n"
                "\tinterrupts = <0 1791 4>, <0 1787 4>, <0 1786 4>;\n"
                "\tinterrupt-names = \"sram-parity\", \"dpin0\", \"dpin1\";\n"
                "};\n"
            )
        else:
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
    parser.add_argument("--mutation", choices=("drop-dpin-irqs", "swap-dpin-irqs"))
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)

    for board, nr_ports in BOARDS.items():
        dtb = compile_dtb(args.dtc, args.output, board, args.mutation)
        check_board(dtb, nr_ports)
        print(f"{board}: {nr_ports} USB4 routers have sram-parity + dpin0/dpin1 IRQs",
              flush=True)


if __name__ == "__main__":
    try:
        main()
    except AssertionError as exc:
        print(f"Assertion failed: {exc}", file=sys.stderr)
        raise SystemExit(1)
