#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test remaining non-posted ROM/VRAM paths in drm/radeon and drm/amdgpu."""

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
    if name == "drop-radeon-rom-np":
        old = "bios = ioremap_np(rom, romlen);"
        new = "bios = ioremap(rom, romlen);"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-virt-mm-table-bo-memset":
        old = "amdgpu_bo_memset(adev->virt.mm_table.bo,\n\t\t\t (void *)adev->virt.mm_table.cpu_addr, 0, PAGE_SIZE);"
        new = "memset((void *)adev->virt.mm_table.cpu_addr, 0, PAGE_SIZE);"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation {name}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    radeon_bios = ROOT / "drivers/gpu/drm/radeon/radeon_bios.c"
    amdgpu_virt = ROOT / "drivers/gpu/drm/amd/amdgpu/amdgpu_virt.c"

    extracted = "\n".join([
        extract_func(radeon_bios, "static bool radeon_read_platform_bios("),
        extract_func(amdgpu_virt, "int amdgpu_virt_alloc_mm_table("),
    ])

    if args.mutation:
        extracted = mutate(extracted, args.mutation)

    (out / "extracted.c").write_text(extracted)
    fixture = ROOT / "tools/asahi/amd-radeon-nonposted-remnants/fixture.c"
    binary = out / "test_bin"

    subprocess.run(
        ["cc", "-O2", "-Wall", "-Werror", "-I", str(out), str(fixture), "-o", str(binary)],
        check=True,
    )
    res = subprocess.run([str(binary)], capture_output=True, text=True)
    sys.stdout.write(res.stdout)
    sys.stderr.write(res.stderr)
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
