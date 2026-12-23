#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fail when a Mac's device tree lacks a part that its type of Mac needs.

apple-sibling-drift.py compares properties of nodes that every board of an SoC has,
and only warns. A board that lacks a whole table passes it: the 16-inch M5 Pro
(t6050-j716s) had no GPU operating points, and with them no GPU driver.

This check knows what a laptop, an all-in-one and a desktop need (RULES) and which
boards lack a part today, with the reason (KNOWN). It fails when

  - a board lacks a part and KNOWN doesn't say so: include the part's .dtsi, or add
    the board to KNOWN with the reason;
  - KNOWN lists a part that the board has by now: remove the entry.

A part the boot loader enables counts although it is "disabled". Only whether a part
is described is checked, not its values. Only board trees of Apple silicon Macs
(<soc>-<board>.dtb) are read; variants such as t8112-j413-fw27 are left out.

Install python3-libfdt (or pylibfdt) to read DTBs.
"""

import argparse
from pathlib import Path
import re
import sys

try:
    import libfdt
except ImportError:
    sys.exit("apple-board-parts: needs python3-libfdt (pylibfdt)")

BOARD = re.compile(r"^(t(?:60\d\d|8103|8112|8[12][2-9]\d))-([jk]\d+[a-z]*)\.dtb$")
FANLESS = {"j313", "j413", "j415", "j613", "j615", "j700", "j713", "j715", "j813", "j815"}
SCREEN = {"laptop", "all-in-one"}
WIRED = {"desktop", "all-in-one", "server"}

# (part, SoC or board) -> why it is missing. A board's own entry goes before its SoC's.
KNOWN = {
    ("gpu-tables", "t8132"): "the GPU driver has this chip's operating points",
    ("gpu-tables", "t8152"): "the GPU driver has this chip's operating points",
    ("gpu-tables", "j775d"): "the GPU driver has the Ultra's operating points",
    ("gpu-tables", "k114c"): "the GPU driver has the Max's operating points",
    ("gpu-tables", "k116c"): "the GPU driver has the Max's operating points",
    ("gpu", "j833ct"): "not described yet, linux#4122",
    ("sound-card", "j804"): "its audio processor does not answer yet, linux#7927",
    ("sound-card", "j833ct"): "its audio processor does not answer yet",
    ("speakers", "j456"): "no speaker support on the iMacs yet",
    ("speakers", "j457"): "no speaker support on the iMacs yet",
    ("speakers", "j433"): "no speaker support on the iMacs yet",
    ("speakers", "j434"): "no speaker support on the iMacs yet",
    ("speakers", "j623"): "no speaker support on the iMacs yet",
    ("speakers", "j624"): "no speaker support on the iMacs yet",
    ("speakers", "j833ct"): "no speaker support on the iMacs yet",
    ("speakers", "j773s"): "described, but switched off until its protection is ready",
    ("speakers", "j873s"): "not described yet",
    ("speakers", "j700"): "has a plain amplifier, described as audio-amplifier",
    ("speakers", "j804"): "not described yet, linux#7927",
    ("camera", "j804"): "not described yet, linux#7927",
    ("camera", "j833ct"): "not described yet, linux#4122",
    ("fans", "j180d"): "not described yet",
    ("fans", "j833ct"): "not described yet, linux#4122",
    ("cpu-cooling", "t8132"): "the power processor's driver limits the CPU",
    ("cpu-cooling", "j415"): "needs this Mac's own limits, see linux#2260",
    ("keyboard-light", "j700"): "this Mac has none",
    ("video-decoder", "j833ct"): "switched off until the board has been started",
    ("deep-sleep", "j416c"): "switched off, light sleep only",
    ("deep-sleep", "j514c"): "switched off, light sleep only",
    ("deep-sleep", "j514m"): "switched off, light sleep only",
    ("deep-sleep", "j516m"): "switched off, light sleep only",
    ("deep-sleep", "j716s"): "not described yet, light sleep only",
    ("deep-sleep", "k114c"): "not described yet, light sleep only",
    ("deep-sleep", "k116c"): "not described yet, light sleep only",
}


class Tree:
    def __init__(self, path):
        self.fdt = libfdt.Fdt(path.read_bytes())
        self.nodes = []
        self.walk(0, "/", True)
        root = self.nodes[0][2]
        self.chassis = root.get("chassis-type", b"").rstrip(b"\0").decode()

    def walk(self, offset, name, enabled):
        props = {}
        prop = self.fdt.first_property_offset(offset, libfdt.QUIET_NOTFOUND)
        while prop >= 0:
            value = self.fdt.get_property_by_offset(prop)
            props[value.name] = bytes(value)
            prop = self.fdt.next_property_offset(prop, libfdt.QUIET_NOTFOUND)
        enabled = enabled and props.get("status", b"okay\0") in (b"okay\0", b"ok\0")
        self.nodes.append((name, enabled, props))
        child = self.fdt.first_subnode(offset, libfdt.QUIET_NOTFOUND)
        while child >= 0:
            self.walk(child, name.rstrip("/") + "/" + self.fdt.get_name(child), enabled)
            child = self.fdt.next_subnode(child, libfdt.QUIET_NOTFOUND)

    def having(self, pattern, off_too=False):
        """Properties of the nodes with a compatible that matches."""
        return [props for _, enabled, props in self.nodes if (enabled or off_too)
                and any(re.search(pattern, c) for c in
                        props.get("compatible", b"").decode(errors="replace").split("\0"))]

    def named(self, pattern, off_too=False):
        return [name for name, enabled, _ in self.nodes if (enabled or off_too)
                and re.search(pattern, name)]


GPU = r"^apple,agx-(t\d+|g\d+)"
# part: (which Macs need it, how to see that it is described)
RULES = {
    "gpu": (lambda b, c: True, lambda t: t.having(GPU, True)),
    "gpu-tables": (lambda b, c: True, lambda t: not t.having(GPU, True) or any(
        "operating-points-v2" in props for props in t.having(GPU, True))),
    "video-decoder": (lambda b, c: True, lambda t: t.having(r"-avd$")),
    "ssd": (lambda b, c: True, lambda t: t.having(r"-nvme-ans", True)),
    "sensors": (lambda b, c: True, lambda t: t.having(r"^apple,smc-hwmon$|-smc-hwmon$")),
    "wifi": (lambda b, c: True, lambda t: t.named(r"/(wifi|network|wlan)@", True)),
    "ethernet": (lambda b, c: c in WIRED, lambda t: t.named(r"/ethernet@", True)),
    "sound-card": (lambda b, c: True, lambda t: t.having(r"macaudio")),
    "speakers": (lambda b, c: True, lambda t: t.having(r"^ti,(tas27\d\d|tas5770l|sn012776)$")),
    "camera": (lambda b, c: c in SCREEN, lambda t: t.having(r"-isp$", True)),
    "keyboard": (lambda b, c: c == "laptop", lambda t: t.having(r"hid|-mtp$", True)),
    "keyboard-light": (lambda b, c: c == "laptop", lambda t: t.having(r"^pwm-leds$")),
    "deep-sleep": (lambda b, c: c == "laptop", lambda t: t.having(r"^apple,t\d+-sleep$")),
    "fans": (lambda b, c: b not in FANLESS, lambda t: t.named(r"/fan[^/]*$")),
    "cpu-cooling": (lambda b, c: b in FANLESS,
                    lambda t: t.named(r"^/thermal-zones/[^/]+/cooling-maps/")),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--dtb-dir", required=True, type=Path)
    parser.add_argument("--report", action="store_true", help="list the known gaps too")
    args = parser.parse_args()

    errors, used, boards = [], set(), {}
    for path in sorted(args.dtb_dir.glob("*.dtb")):
        match = BOARD.match(path.name)
        if match:
            boards[match.group(2)] = (match.group(1), Tree(path))
    if not boards:
        sys.exit("apple-board-parts: no Mac's DTB in " + str(args.dtb_dir))
    for board, (soc, tree) in boards.items():
        if tree.chassis not in SCREEN | WIRED:
            errors.append(f"{soc}-{board}: chassis-type is '{tree.chassis}', expected one of "
                          + ", ".join(sorted(SCREEN | WIRED)))
            continue
        for part, (needs, has) in RULES.items():
            if not needs(board, tree.chassis):
                continue
            key = next((k for k in ((part, board), (part, soc)) if k in KNOWN), None)
            if has(tree):
                continue
            if key:
                used.add(key)
                if args.report:
                    print(f"{soc}-{board}: no '{part}': {KNOWN[key]}")
            else:
                errors.append(f"{soc}-{board} ({tree.chassis}) has no '{part}': include it, or "
                              "add the board to KNOWN with the reason")
    read = set(boards) | {soc for soc, _ in boards.values()}
    for part, name in sorted(set(KNOWN) - used):
        if name in read:
            errors.append(f"{name} no longer lacks '{part}': remove it from KNOWN")
    for error in errors:
        print(f"::error file=scripts/dtc/apple-board-parts.py,title=Missing part::{error}")
    print(f"apple-board-parts: {len(boards)} Macs, {len(errors)} errors, "
          f"{len(used)} known gaps", file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
