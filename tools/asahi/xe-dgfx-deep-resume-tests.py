#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe D3cold/PERST# deep resume fixes."""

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


def mutate(parts, name):
    if name == "drop-state-saved-guard":
        old = "\tif (pdev->state_saved)\n\t\tpci_restore_state(pdev);\n"
        new = "\tpci_restore_state(pdev);\n"
        assert old in parts["pci"]
        parts["pci"] = parts["pci"].replace(old, new, 1)
    elif name == "drop-rpm-state-saved-guard":
        old = "\tif (pdev->state_saved)\n\t\tpci_restore_state(pdev);\n"
        new = "\tpci_restore_state(pdev);\n"
        assert old in parts["pci_rpm"]
        parts["pci_rpm"] = parts["pci_rpm"].replace(old, new, 1)
    elif name == "skip-log-memset":
        old = "\txe_map_memset(xe, &log->bo->vmap, 0, 0, xe_bo_size(log->bo));\n"
        new = "\t(void)xe;\n"
        assert old in parts["guc_log"]
        parts["guc_log"] = parts["guc_log"].replace(old, new, 1)
    elif name == "skip-log-stats-reset":
        old = "\t\tlog->stats[i].sampled_overflow = 0;\n"
        new = "\t\t(void)i;\n"
        assert old in parts["guc_log"]
        parts["guc_log"] = parts["guc_log"].replace(old, new, 1)
    elif name == "drop-gt-resume-log-reset":
        old = "\txe_guc_log_reset(&gt->uc.guc.log);\n"
        new = ""
        assert old in parts["gt"]
        parts["gt"] = parts["gt"].replace(old, new, 1)
    elif name == "swap-mcr-pat-order":
        old = "\txe_gt_mcr_set_implicit_defaults(gt);\n\txe_pat_init(gt);\n"
        new = "\txe_pat_init(gt);\n\txe_gt_mcr_set_implicit_defaults(gt);\n"
        assert old in parts["gt"]
        parts["gt"] = parts["gt"].replace(old, new, 1)
    elif name == "mocs-after-guc-load":
        old = "\txe_mocs_init(gt);\n\n\tfor_each_hw_engine(hwe, gt, id)\n\t\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n\n\t/* Get CCS mode in sync between sw/hw */\n\txe_gt_apply_ccs_mode(gt);\n\n\terr = xe_uc_load_hw(&gt->uc);\n\tif (err)\n\t\treturn err;\n"
        new = "\terr = xe_uc_load_hw(&gt->uc);\n\tif (err)\n\t\treturn err;\n\n\txe_mocs_init(gt);\n\n\tfor_each_hw_engine(hwe, gt, id)\n\t\txe_reg_sr_apply_mmio(&hwe->reg_sr, gt);\n\n\t/* Get CCS mode in sync between sw/hw */\n\txe_gt_apply_ccs_mode(gt);\n"
        assert old in parts["gt"]
        parts["gt"] = parts["gt"].replace(old, new, 1)
    elif name == "drop-pm-lmem-wait":
        old = "\terr = xe_device_wait_for_lmem_ready(xe);\n\tif (err)\n\t\tgoto err;\n"
        new = ""
        assert old in parts["pm_sys"]
        parts["pm_sys"] = parts["pm_sys"].replace(old, new, 1)
    elif name == "drop-pm-ggtt-clear":
        old = "\t\txe_ggtt_clear_holes(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_sys"]
        parts["pm_sys"] = parts["pm_sys"].replace(old, new, 1)
    elif name == "drop-pm-pre-gt-inval":
        old = "\t\txe_device_wmb(xe);\n\t\txe_ggtt_invalidate_tlb(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_sys"]
        parts["pm_sys"] = parts["pm_sys"].replace(old, new, 1)
    elif name == "drop-pm-ggtt-inval":
        old = "\tfor_each_tile(tile, xe, id)\n\t\txe_ggtt_invalidate_tlb(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_sys"]
        parts["pm_sys"] = parts["pm_sys"].replace(old, new, 1)
    elif name == "drop-rpm-lmem-wait":
        old = "\t\terr = xe_device_wait_for_lmem_ready(xe);\n\t\tif (err)\n\t\t\tgoto out;\n"
        new = ""
        assert old in parts["pm_rpm"]
        parts["pm_rpm"] = parts["pm_rpm"].replace(old, new, 1)
    elif name == "drop-rpm-ggtt-clear":
        old = "\t\t\txe_ggtt_clear_holes(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_rpm"]
        parts["pm_rpm"] = parts["pm_rpm"].replace(old, new, 1)
    elif name == "drop-rpm-pre-gt-inval":
        old = "\t\t\txe_device_wmb(xe);\n\t\t\txe_ggtt_invalidate_tlb(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_rpm"]
        parts["pm_rpm"] = parts["pm_rpm"].replace(old, new, 1)
    elif name == "drop-rpm-ggtt-inval":
        old = "\t\tfor_each_tile(tile, xe, id)\n\t\t\txe_ggtt_invalidate_tlb(tile->mem.ggtt);\n"
        new = ""
        assert old in parts["pm_rpm"]
        parts["pm_rpm"] = parts["pm_rpm"].replace(old, new, 1)
    else:
        raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-state-saved-guard",
        "drop-rpm-state-saved-guard",
        "skip-log-memset",
        "skip-log-stats-reset",
        "drop-gt-resume-log-reset",
        "swap-mcr-pat-order",
        "mocs-after-guc-load",
        "drop-pm-lmem-wait",
        "drop-pm-ggtt-clear",
        "drop-pm-pre-gt-inval",
        "drop-pm-ggtt-inval",
        "drop-rpm-lmem-wait",
        "drop-rpm-ggtt-clear",
        "drop-rpm-pre-gt-inval",
        "drop-rpm-ggtt-inval",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe = ROOT / "drivers/gpu/drm/xe"
    parts = {
        "guc_log": extract_func(xe / "xe_guc_log.c", "void xe_guc_log_reset("),
        "gt": (extract_func(xe / "xe_gt.c", "static int do_gt_restart(")
               + "\n"
               + extract_func(xe / "xe_gt.c", "int xe_gt_resume(")),
        "pci": extract_func(xe / "xe_pci.c", "static int xe_pci_resume("),
        "pci_rpm": extract_func(xe / "xe_pci.c", "static int xe_pci_runtime_resume("),
        "pm_sys": extract_func(xe / "xe_pm.c", "int xe_pm_resume(").replace(
            "int xe_pm_resume(", "static int xe_pm_resume_real(", 1),
        "pm_rpm": extract_func(xe / "xe_pm.c", "int xe_pm_runtime_resume(").replace(
            "int xe_pm_runtime_resume(", "static int xe_pm_runtime_resume_real(", 1),
    }

    if args.mutation:
        mutate(parts, args.mutation)

    (args.out / "extracted_guc_log.h").write_text(parts["guc_log"] + "\n")
    (args.out / "extracted_gt.h").write_text(parts["gt"] + "\n")
    (args.out / "extracted_pci.h").write_text(
        parts["pci"] + "\n\n" + parts["pci_rpm"] + "\n"
    )
    (args.out / "extracted_pm.h").write_text(
        parts["pm_sys"] + "\n\n" + parts["pm_rpm"] + "\n"
    )

    binary = args.out / "xe-dgfx-deep-resume"
    fixture = Path(__file__).with_name("xe-dgfx-deep-resume") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
