#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test guc_exec_queue_start() ring head/tail reset handling in drm/xe."""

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
    replacements = {
        "drop-pending-ring-head": (
            "xe_lrc_set_ring_head(lrc, ring_head);",
            "; /* mutated: drop pending ring_head update */",
        ),
        "skip-first-job-preamble": (
            "ring_head = 0;",
            "; /* mutated: skip preamble */",
        ),
        "ignore-ring-head-for-preamble": (
            "if (!xe_lrc_ring_head(lrc) &&",
            "if (true &&",
        ),
        "ignore-seqno-for-preamble": (
            "xe_lrc_seqno(lrc) == XE_FENCE_INITIAL_SEQNO - 1)",
            "true)",
        ),
        "drop-idle-ring-head": (
            "xe_lrc_set_ring_head(lrc, lrc->ring.tail);",
            "; /* mutated: drop idle ring_head update */",
        ),
        "advance-fresh-idle-preamble": (
            "if (xe_lrc_seqno(lrc) != XE_FENCE_INITIAL_SEQNO - 1 ||",
            "if (true ||",
        ),
        "drop-idle-null-lrc-guard": (
            "if (!lrc)",
            "if (false)",
        ),
        "drop-idle-lrc-put": (
            "xe_lrc_put(lrc);",
            "; /* mutated: leak lrc ref */",
        ),
    }
    if name not in replacements:
        raise ValueError(f"unknown mutation {name}")
    old, new = replacements[name]
    assert old in code, f"pattern not found for {name}: {old}"
    return code.replace(old, new, 1)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", required=True)
    ap.add_argument("--mutation", default=None)
    args = ap.parse_args()

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)

    guc_submit = ROOT / "drivers/gpu/drm/xe/xe_guc_submit.c"
    extracted = extract_func(guc_submit, "static void guc_exec_queue_start(")

    if args.mutation:
        extracted = mutate(extracted, args.mutation)

    (out / "extracted.c").write_text(extracted)
    fixture = ROOT / "tools/asahi/xe-guc-resubmit/fixture.c"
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
