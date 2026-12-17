#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe CPU cache sync on DMA map for non-coherent hosts."""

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
    if name == "skip-sync-always":
        old = ("dev_is_dma_coherent(xe->drm.dev) ?\n"
               "\t\t\t      DMA_ATTR_SKIP_CPU_SYNC : 0")
        new = "DMA_ATTR_SKIP_CPU_SYNC"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=("skip-sync-always",))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe_bo = ROOT / "drivers/gpu/drm/xe/xe_bo.c"
    code = extract_func(xe_bo, "static int xe_tt_map_sg(") + "\n"
    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "xe-noncoherent-dma"
    fixture = Path(__file__).with_name("xe-noncoherent-dma") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
