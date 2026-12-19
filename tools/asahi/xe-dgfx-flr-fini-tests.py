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


def extract_probe_flr_ggtt(probe_func):
    start_marker = "\terr = devm_add_action_or_reset(xe->drm.dev, xe_driver_flr_fini, xe);\n"
    end_marker = "\tif (xe_device_needs_flr_on_fini(xe))\n\t\txe->needs_flr_on_fini = true;\n"
    s = probe_func.find(start_marker)
    e = probe_func.find(end_marker)
    assert s != -1 and e != -1 and s < e, (
        "xe_device_probe() must register xe_driver_flr_fini before arming needs_flr_on_fini"
    )
    body = probe_func[s:e + len(end_marker)]
    assert "xe_ggtt_init_early(tile->mem.ggtt)" in body, (
        "xe_ggtt_init_early() must sit between xe_driver_flr_fini registration and arming"
    )
    return (
        "static int probe_flr_and_ggtt(struct xe_device *xe)\n{\n"
        "\tstruct xe_tile *tile;\n"
        "\tint err;\n"
        "\tu8 id;\n\n"
        + body
        + "\n\treturn 0;\n}\n"
    )


def mutate_probe(probe_wrapper, name):
    if name == "flr-registered-after-ggtt":
        reg_stmt = "\terr = devm_add_action_or_reset(xe->drm.dev, xe_driver_flr_fini, xe);\n\tif (err)\n\t\treturn err;\n"
        arm_stmt = "\tif (xe_device_needs_flr_on_fini(xe))\n\t\txe->needs_flr_on_fini = true;\n"
        assert reg_stmt in probe_wrapper and arm_stmt in probe_wrapper
        return probe_wrapper.replace(reg_stmt, "", 1).replace(
            arm_stmt, reg_stmt + "\n" + arm_stmt, 1
        )
    raise ValueError(f"unknown probe mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-present-guard",
        "drop-dgfx-flr-policy",
        "allow-igpu-flr-policy",
        "allow-vf-flr-policy",
        "drop-bios-flr-disable",
        "flr-registered-after-ggtt",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe_dev = ROOT / "drivers/gpu/drm/xe/xe_device.c"
    probe_func = extract_func(xe_dev, "int xe_device_probe(")
    probe_wrapper = extract_probe_flr_ggtt(probe_func)

    code = "\n\n".join([
        extract_func(xe_dev, "static bool xe_driver_flr_disabled("),
        extract_func(xe_dev, "static void xe_driver_flr("),
        extract_func(xe_dev, "static bool xe_device_needs_flr_on_fini("),
        extract_func(xe_dev, "static void xe_driver_flr_fini("),
    ]) + "\n\n"

    if args.mutation == "flr-registered-after-ggtt":
        probe_wrapper = mutate_probe(probe_wrapper, args.mutation)
    elif args.mutation:
        code = mutate(code, args.mutation)
    code += probe_wrapper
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
