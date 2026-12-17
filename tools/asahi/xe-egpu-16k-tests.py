#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test remaining drm/xe 16 KiB, non-posted dumb-BO, and DG2 auto-bind fixes."""

import argparse
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_func(path, declaration):
    lines = path.read_text().splitlines(keepends=True)
    s, = (i for i, l in enumerate(lines) if l.startswith(declaration))
    e = next(i for i in range(s + 1, len(lines)) if lines[i] == "}\n")
    return "".join(lines[s:e + 1])


def extract_desc_force_probe(path, desc_name):
    text = path.read_text()
    m = re.search(
        rf"static const struct xe_device_desc {re.escape(desc_name)} = \{{(.*?)\n\}};",
        text,
        re.S,
    )
    if not m:
        raise RuntimeError(f"missing {desc_name} in {path}")
    m2 = re.search(r"\.require_force_probe\s*=\s*([^,\n]+),", m.group(1))
    if not m2:
        raise RuntimeError(f"missing .require_force_probe in {desc_name}")
    expr = m2.group(1).strip()
    return expr


def mutate(code, name):
    if name == "remapped-align-page-size":
        old = "view->gtt.remapped.plane_alignment = SZ_2M / SZ_4K;"
        new = "view->gtt.remapped.plane_alignment = SZ_2M / PAGE_SIZE;"
        assert old in code
        return code.replace(old, new, 1)
    if name == "mem-pool-short-alloc":
        old = "pool->cpu_addr = kvzalloc(xe_bo_size(bo), GFP_KERNEL);"
        new = "pool->cpu_addr = kvzalloc(size, GFP_KERNEL);"
        assert old in code
        return code.replace(old, new, 1)
    if name == "drop-dumb-nonposted-sys":
        old = "flags |= XE_BO_FLAG_SYSTEM;"
        new = "; /* mutated: drop system fallback */"
        assert old in code
        return code.replace(old, new, 1)
    if name == "dg2-force-probe-always":
        old = "static bool dg2_require_force_probe(bool i915_en)\n{\n\treturn (i915_en);\n}"
        new = "static bool dg2_require_force_probe(bool i915_en)\n{\n\t(void)i915_en;\n\treturn true;\n}"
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

    intel_fb = ROOT / "drivers/gpu/drm/i915/display/intel_fb.c"
    xe_mem_pool = ROOT / "drivers/gpu/drm/xe/xe_mem_pool.c"
    xe_bo = ROOT / "drivers/gpu/drm/xe/xe_bo.c"
    xe_pci = ROOT / "drivers/gpu/drm/xe/xe_pci.c"

    def wrap_desc(fn_name, desc_name):
        expr = extract_desc_force_probe(xe_pci, desc_name)
        expr_c = expr.replace("IS_ENABLED(CONFIG_DRM_I915)", "(i915_en)")
        return f"static bool {fn_name}(bool i915_en)\n{{\n\treturn {expr_c};\n}}\n"

    extracted = "\n".join([
        extract_func(intel_fb, "static void intel_fb_view_init("),
        extract_func(xe_mem_pool, "struct xe_mem_pool *xe_mem_pool_init("),
        extract_func(xe_bo, "int xe_bo_dumb_create("),
        wrap_desc("dg1_require_force_probe", "dg1_desc"),
        wrap_desc("ats_m_require_force_probe", "ats_m_desc"),
        wrap_desc("dg2_require_force_probe", "dg2_desc"),
    ])

    if args.mutation:
        extracted = mutate(extracted, args.mutation)

    (out / "extracted.c").write_text(extracted)
    fixture = ROOT / "tools/asahi/xe-egpu-16k/fixture.c"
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
