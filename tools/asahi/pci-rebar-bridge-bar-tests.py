#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test releasing unclaimed downstream bridge BARs during PCI BAR resize."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_func(path, declaration):
    lines = path.read_text().splitlines(keepends=True)
    s, = (i for i, l in enumerate(lines) if l.startswith(declaration))
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


def mutate(code, name):
    if name == "drop-bridge-bar-release":
        old = "for (i = 0; i <= PCI_BRIDGE_RESOURCE_END; i++) {"
        new = "for (i = PCI_BRIDGE_RESOURCES; i <= PCI_BRIDGE_RESOURCE_END; i++) {"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-active-sibling-guard":
        old = ("if ((res->flags & IORESOURCE_MEM_64) && !dev->mmio_always_on &&\n"
               "\t    pbus_has_active_mem_devices(dev->subordinate, resize_dev))")
        new = "(void)resize_dev; (void)pbus_has_active_mem_devices; if (0)"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-driver-name-guard":
        old = 'if (drv && strcmp(drv->name, "pcieport"))'
        new = "if (0 && drv)"
        # Replace in pdev_bridge_bar_is_releasable (second occurrence)
        parts = code.split(old)
        assert len(parts) == 3
        return parts[0] + old + parts[1] + new + parts[2]
    if name == "drop-restore-bridge-win-guard":
        old = "} else if (dev->subordinate && pci_resource_is_bridge_win(i)) {"
        new = "}\n\t\tif (dev->subordinate) {"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-success-bridge-win-guard":
        old = "if (!dev->subordinate || !pci_resource_is_bridge_win(idx))"
        new = "(void)idx;\n\t\tif (!dev->subordinate)"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-bridge-bar-release",
        "drop-active-sibling-guard",
        "drop-driver-name-guard",
        "drop-restore-bridge-win-guard",
        "drop-success-bridge-win-guard",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    setup_bus = ROOT / "drivers/pci/setup-bus.c"
    funcs = [
        "static struct pci_dev *pbus_find_bridge_for_resource(",
        "static bool pbus_has_active_mem_devices(",
        "static bool pdev_bridge_bar_is_releasable(",
        "static bool pbus_window_children_releasable(",
        "static int pbus_release_child_resources(",
        "static int pbus_reassign_bridge_resources(",
        "int pci_do_resource_release_and_resize(",
    ]
    code = "\n\n".join(extract_func(setup_bus, decl) for decl in funcs) + "\n"
    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "pci-rebar-bridge-bar"
    fixture = Path(__file__).with_name("pci-rebar-bridge-bar") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
