#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe ioctl unplug -ENODEV ordering and runtime PM ref balance."""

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
    entry = "\tif (drm_dev_is_unplugged(&xe->drm))\n\t\treturn -ENODEV;\n"
    race = "\tif (ret < 0)\n\t\treturn drm_dev_is_unplugged(&xe->drm) ? -ENODEV : ret;\n"

    if name == "drop-ioctl-unplug-entry":
        assert code.count(entry) == 2
        return code.replace(entry, "", 1)
    if name == "drop-compat-unplug-entry":
        assert code.count(entry) == 2
        idx = code.rindex(entry)
        return code[:idx] + code[idx + len(entry):]
    if name == "drop-ioctl-unplug-race":
        assert code.count(race) == 2
        return code.replace(race, "\tif (ret < 0)\n\t\treturn ret;\n", 1)
    if name == "drop-compat-unplug-race":
        assert code.count(race) == 2
        idx = code.rindex(race)
        return code[:idx] + "\tif (ret < 0)\n\t\treturn ret;\n" + code[idx + len(race):]
    if name == "revert-pm-get-sync":
        old = "return pm_runtime_resume_and_get(xe->drm.dev);"
        new = "return pm_runtime_get_sync(xe->drm.dev);"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-ioctl-unplug-entry",
        "drop-compat-unplug-entry",
        "drop-ioctl-unplug-race",
        "drop-compat-unplug-race",
        "revert-pm-get-sync",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe = ROOT / "drivers/gpu/drm/xe"
    pm_get = extract_func(xe / "xe_pm.c", "int xe_pm_runtime_get_ioctl(")
    ioctl_fn = extract_func(xe / "xe_device.c", "static long xe_drm_ioctl(")
    compat_fn = extract_func(xe / "xe_device.c", "static long xe_drm_compat_ioctl(")

    code = pm_get + "\n\n" + ioctl_fn + "\n\n" + compat_fn + "\n"
    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "xe-unplug-ioctl"
    fixture = Path(__file__).with_name("xe-unplug-ioctl") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
