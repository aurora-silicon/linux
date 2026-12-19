#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe discrete GPU Driver-FLR on fini and hot-unplug presence guard."""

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
    if name == "drop-present-guard":
        old = "\tif (!pci_device_is_present(to_pci_dev(xe->drm.dev)))\n\t\treturn true;\n"
        assert old in code
        return code.replace(old, "", 1)
    if name == "drop-dgfx-flr-policy":
        old = "return IS_DGFX(xe) && !IS_SRIOV_VF(xe);"
        new = "return false && IS_DGFX(xe);"
        assert old in code
        return code.replace(old, new, 1)
    if name == "allow-igpu-flr-policy":
        old = "return IS_DGFX(xe) && !IS_SRIOV_VF(xe);"
        new = "return !IS_SRIOV_VF(xe);"
        assert old in code
        return code.replace(old, new, 1)
    if name == "allow-vf-flr-policy":
        old = "return IS_DGFX(xe) && !IS_SRIOV_VF(xe);"
        new = "return IS_DGFX(xe);"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-bios-flr-disable":
        old = "if (xe_mmio_read32(xe_root_tile_mmio(xe), GU_CNTL_PROTECTED) & DRIVERINT_FLR_DIS)"
        new = "if (0 && (xe_mmio_read32(xe_root_tile_mmio(xe), GU_CNTL_PROTECTED) & DRIVERINT_FLR_DIS))"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-present-guard",
        "drop-dgfx-flr-policy",
        "allow-igpu-flr-policy",
        "allow-vf-flr-policy",
        "drop-bios-flr-disable",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe_dev = ROOT / "drivers/gpu/drm/xe/xe_device.c"
    probe_text = xe_dev.read_text()
    assert "if (xe_device_needs_flr_on_fini(xe))\n\t\txe->needs_flr_on_fini = true;" in probe_text, \
        "xe_device_probe() must wire xe_device_needs_flr_on_fini()"

    code = "\n\n".join([
        extract_func(xe_dev, "static bool xe_driver_flr_disabled("),
        extract_func(xe_dev, "static void xe_driver_flr("),
        extract_func(xe_dev, "static bool xe_device_needs_flr_on_fini("),
        extract_func(xe_dev, "static void xe_driver_flr_fini("),
    ]) + "\n"

    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "xe-dgfx-flr-fini"
    fixture = Path(__file__).with_name("xe-dgfx-flr-fini") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
