#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe DGFX SMEM leaf PTE PAT coherency promotion."""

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
    if name == "drop-dgfx-guard":
        old = "if (IS_DGFX(xe) && !is_null_or_purged && !is_vram &&"
        new = "if (!is_null_or_purged && !is_vram &&"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-null-guard":
        old = "if (IS_DGFX(xe) && !is_null_or_purged && !is_vram &&"
        new = "if (IS_DGFX(xe) && (!is_null_or_purged || true) && !is_vram &&"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-vram-guard":
        old = "if (IS_DGFX(xe) && !is_null_or_purged && !is_vram &&"
        new = "if (IS_DGFX(xe) && !is_null_or_purged && (!is_vram || true) &&"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-caching-guard":
        old = "bo && bo->ttm.ttm && bo->ttm.ttm->caching == ttm_cached &&"
        new = "bo && bo->ttm.ttm &&"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-coh-guard":
        old = "\t    xe_pat_index_get_coh_mode(xe, pat_index) == XE_COH_NONE)\n"
        new = "\t    true)\n"
        assert old in code
        return code.replace(old, new, 1)
    if name == "bypass-effective-pat":
        old = "\t\t\t\t\t\t\t effective_pat, level);"
        new = "\t\t\t\t\t\t\t ((void)effective_pat, pat_index), level);"
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-dgfx-guard",
        "drop-null-guard",
        "drop-vram-guard",
        "drop-caching-guard",
        "drop-coh-guard",
        "bypass-effective-pat",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe_pt = ROOT / "drivers/gpu/drm/xe/xe_pt.c"
    helper = extract_func(xe_pt, "static u16 xe_pt_effective_pat_index(")
    lines = xe_pt.read_text().splitlines(keepends=True)
    idx, = (i for i, l in enumerate(lines)
            if l.startswith("xe_pt_stage_bind_entry("))
    s = idx - 1
    assert lines[s] == "static int\n"
    e = next(i for i in range(idx + 1, len(lines)) if lines[i] == "}\n")
    stage = "".join(lines[s:e + 1])

    code = helper + "\n\n" + stage + "\n"
    if args.mutation:
        code = mutate(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "xe-dgfx-smem-pat"
    fixture = Path(__file__).with_name("xe-dgfx-smem-pat") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
