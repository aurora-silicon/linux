#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe GGTT invalidation also invalidates GT engine TLBs."""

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
    if name == "drop-ggtt-engine-inval":
        old = "err = xe_tlb_inval_ggtt_full(&gt->tlb_inval);"
        new = "err = 0;"
        assert old in code
        return code.replace(old, new, 1)
    if name == "engine-inval-guc-only":
        old = "MAKE_INVAL_OP(XE_GUC_TLB_INVAL_FULL),"
        new = "MAKE_INVAL_OP(XE_GUC_TLB_INVAL_GUC),"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-submission-guard":
        old = "\tif (!guc->submission_state.enabled)\n\t\treturn -ECANCELED;\n"
        new = ""
        assert old in code
        return code.replace(old, new, 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    guc_tlb = ROOT / "drivers/gpu/drm/xe/xe_guc_tlb_inval.c"
    ggtt = ROOT / "drivers/gpu/drm/xe/xe_ggtt.c"

    extracted = "\n".join([
        extract_func(guc_tlb, "static int send_tlb_inval_ggtt_full("),
        extract_func(ggtt, "static void ggtt_invalidate_gt_tlb("),
    ])

    if args.mutation:
        extracted = mutate(extracted, args.mutation)

    (out / "extracted.c").write_text(extracted)
    fixture = ROOT / "tools/asahi/xe-ggtt-tlb/fixture.c"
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
