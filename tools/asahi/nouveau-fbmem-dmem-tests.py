#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/nouveau non-posted devinit fbmem and 16 KiB dmem VRAM PFN encoding."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_block(path, start_marker):
    lines = path.read_text().splitlines(keepends=True)
    s = next(i for i, l in enumerate(lines) if start_marker in l)
    return "".join(lines[s:])


def extract_func(path, declaration):
    lines = path.read_text().splitlines(keepends=True)
    s, = (i for i, l in enumerate(lines) if l.startswith(declaration))
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


def mutate(code, name):
    if name == "drop-fbmem-nonposted":
        old = "if (nvkm_device_bar_nonposted(dev, NVKM_BAR1_FB)) {"
        new = "if (0 && nvkm_device_bar_nonposted(dev, NVKM_BAR1_FB)) {"
        assert old in code
        return code.replace(old, new, 1)
    if name == "dmem-pfn-page-shift":
        old = "(paddr & NVIF_VMM_PFNMAP_V0_ADDR);"
        new = "((paddr >> PAGE_SHIFT) << NVIF_VMM_PFNMAP_V0_ADDR_SHIFT);"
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

    fbmem = ROOT / "drivers/gpu/drm/nouveau/nvkm/subdev/devinit/fbmem.h"
    dmem = ROOT / "drivers/gpu/drm/nouveau/nouveau_dmem.c"

    extracted = "\n".join([
        extract_block(fbmem, "struct nvkm_fbmem {"),
        extract_func(dmem, "static unsigned long nouveau_dmem_migrate_copy_one("),
    ])

    if args.mutation:
        extracted = mutate(extracted, args.mutation)

    (out / "extracted.c").write_text(extracted)
    fixture = ROOT / "tools/asahi/nouveau-fbmem-dmem/fixture.c"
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
