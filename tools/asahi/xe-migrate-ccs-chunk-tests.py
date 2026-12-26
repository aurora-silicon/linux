#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe migrate CCS minimum chunk sizing across 4 KiB and 16 KiB host pages."""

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
    if name == "use-sz-4k":
        old = "(u64)PAGE_SIZE * SZ_64K"
        new = "SZ_4K * SZ_64K"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-ccs-branch":
        old = "if (xe_migrate_needs_ccs_emit(xe))"
        new = "if (0)"
        assert old in code
        return code.replace(old, new, 1)
    if name == "wrong-nonccs-fallback":
        old = "chunk = SZ_64K;"
        new = "chunk = SZ_4K;"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-roundup":
        old = "return roundup_pow_of_two(chunk);"
        new = "return chunk;"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "use-sz-4k",
        "drop-ccs-branch",
        "wrong-nonccs-fallback",
        "drop-roundup",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    mig = ROOT / "drivers/gpu/drm/xe/xe_migrate.c"
    code = (
        extract_func(mig, "static u64 xe_migrate_min_chunk_size(") + "\n\n" +
        extract_func(mig, "static u64 max_mem_transfer_per_pass(") + "\n\n" +
        extract_func(mig, "static u64 xe_migrate_res_sizes(") + "\n"
    )
    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    fixture = Path(__file__).with_name("xe-migrate-ccs-chunk") / "fixture.c"
    for page_size in (4096, 16384):
        binary = args.out / f"xe-migrate-ccs-chunk-{page_size}"
        subprocess.run(
            ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             f"-DTEST_PAGE_SIZE={page_size}UL",
             "-I", str(args.out), str(fixture), "-o", str(binary)],
            check=True,
        )
        res = subprocess.run([str(binary)], check=False)
        if res.returncode != 0:
            sys.exit(res.returncode)

    sys.exit(0)


if __name__ == "__main__":
    main()
