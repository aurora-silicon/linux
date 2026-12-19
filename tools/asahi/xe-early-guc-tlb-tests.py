#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe early GuC VRAM placement, LMEM wait, MCR/PAT order, TLB poll, and GuC reset."""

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
    if name == "uc-fw-smem-instead-of-vram":
        old = "\tstruct xe_tile *tile = gt_to_tile(uc_fw_to_gt(uc_fw));\n"
        assert old in parts["uc_fw_init"]
        parts["uc_fw_init"] = parts["uc_fw_init"].replace(old, "", 1)
        old2 = "\t\t\t XE_BO_FLAG_VRAM_IF_DGFX(tile) | XE_BO_FLAG_GGTT |\n"
        new2 = "\t\t\t XE_BO_FLAG_SYSTEM | XE_BO_FLAG_GGTT |\n"
        assert old2 in parts["uc_fw_init"]
        parts["uc_fw_init"] = parts["uc_fw_init"].replace(old2, new2, 1)
    elif name == "drop-uc-fw-post-copy-inval":
        old = "\tif (flags & XE_BO_FLAG_GGTT_INVALIDATE)\n\t\txe_tlb_inval_ggtt(&gt->tlb_inval);\n"
        new = ""
        assert old in parts["uc_fw_copy"]
        parts["uc_fw_copy"] = parts["uc_fw_copy"].replace(old, new, 1)
    elif name == "drop-reinit-vram-early-return":
        old = "\tif (xe_bo_is_vram(*src))\n\t\treturn 0;\n"
        new = ""
        assert old in parts["bo_reinit"]
        parts["bo_reinit"] = parts["bo_reinit"].replace(old, new, 1)
    elif name == "drop-lmem-ready-wait":
        old = "\terr = xe_mmio_wait32(xe_root_tile_mmio(xe), GU_CNTL, LMEM_INIT,\n\t\t\t     LMEM_INIT, lmem_timeout, &gu_cntl, false);\n"
        new = "\t(void)lmem_timeout; (void)gu_cntl; err = 0;\n"
        assert old in parts["lmem_wait"]
        parts["lmem_wait"] = parts["lmem_wait"].replace(old, new, 1)
    elif name == "drop-gt-early-mcr-defaults":
        old = "\txe_gt_mcr_set_implicit_defaults(gt);\n"
        new = ""
        assert old in parts["gt_early"]
        parts["gt_early"] = parts["gt_early"].replace(old, new, 1)
    elif name == "drop-tlb-fw-guard":
        old = "\t\tif (!fw_ref.domains)\n\t\t\treturn -ECANCELED;\n"
        new = "\t\t(void)fw_ref;\n"
        assert old in parts["tlb_inval"]
        parts["tlb_inval"] = parts["tlb_inval"].replace(old, new, 1)
    elif name == "drop-tlb-cr-poll":
        old = "\t\t\txe_mmio_wait32(mmio, GUC_TLB_INV_CR,\n\t\t\t\t       GUC_TLB_INV_CR_INVALIDATE, 0,\n\t\t\t\t       5000, NULL, false);\n"
        new = ""
        assert old in parts["tlb_inval"]
        parts["tlb_inval"] = parts["tlb_inval"].replace(old, new, 1)
    elif name == "drop-uc-init-guc-reset":
        old = "\t\tret = xe_guc_reset(&uc->guc);\n\t\tif (ret)\n\t\t\tgoto err;\n"
        new = ""
        assert old in parts["uc_init"]
        parts["uc_init"] = parts["uc_init"].replace(old, new, 1)
    elif name == "guc-log-smem-instead-of-vram":
        old = "\t\t\t\t\t  XE_BO_FLAG_VRAM_IF_DGFX(tile) |\n"
        new = "\t\t\t\t\t  XE_BO_FLAG_SYSTEM |\n"
        assert old in parts["guc_log_init"]
        parts["guc_log_init"] = parts["guc_log_init"].replace(old, new, 1)
    elif name == "guc-ads-smem-instead-of-vram":
        old = "\t\t\t\t\t  XE_BO_FLAG_VRAM_IF_DGFX(tile) |\n"
        new = "\t\t\t\t\t  XE_BO_FLAG_SYSTEM |\n"
        assert old in parts["guc_ads_init"]
        parts["guc_ads_init"] = parts["guc_ads_init"].replace(old, new, 1)
    elif name == "guc-ct-h2g-smem-instead-of-vram":
        old = "\tbo = xe_managed_bo_create_pin_map(xe, tile, guc_h2g_size(),\n\t\t\t\t\t  XE_BO_FLAG_VRAM_IF_DGFX(tile) |\n"
        new = "\tbo = xe_managed_bo_create_pin_map(xe, tile, guc_h2g_size(),\n\t\t\t\t\t  XE_BO_FLAG_SYSTEM |\n"
        assert old in parts["guc_ct_init"]
        parts["guc_ct_init"] = parts["guc_ct_init"].replace(old, new, 1)
    elif name == "guc-ct-g2h-smem-instead-of-vram":
        old = "\tbo = xe_managed_bo_create_pin_map(xe, tile, guc_g2h_size(),\n\t\t\t\t\t  XE_BO_FLAG_VRAM_IF_DGFX(tile) |\n"
        new = "\tbo = xe_managed_bo_create_pin_map(xe, tile, guc_g2h_size(),\n\t\t\t\t\t  XE_BO_FLAG_SYSTEM |\n"
        assert old in parts["guc_ct_init"]
        parts["guc_ct_init"] = parts["guc_ct_init"].replace(old, new, 1)
    elif name == "guc-hwconfig-smem-instead-of-vram":
        old = "\t\t\t\t\t  XE_BO_FLAG_VRAM_IF_DGFX(tile) |\n"
        new = "\t\t\t\t\t  XE_BO_FLAG_SYSTEM |\n"
        assert old in parts["guc_hwconfig_init"]
        parts["guc_hwconfig_init"] = parts["guc_hwconfig_init"].replace(old, new, 1)
    elif name == "drop-guc-upload-wmb":
        old = "\txe_device_wmb(guc_to_xe(guc));\n"
        new = ""
        assert old in parts["guc_upload"]
        parts["guc_upload"] = parts["guc_upload"].replace(old, new, 1)
    else:
        raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "uc-fw-smem-instead-of-vram",
        "drop-uc-fw-post-copy-inval",
        "drop-reinit-vram-early-return",
        "drop-lmem-ready-wait",
        "drop-gt-early-mcr-defaults",
        "drop-tlb-fw-guard",
        "drop-tlb-cr-poll",
        "drop-uc-init-guc-reset",
        "guc-log-smem-instead-of-vram",
        "guc-ads-smem-instead-of-vram",
        "guc-ct-h2g-smem-instead-of-vram",
        "guc-ct-g2h-smem-instead-of-vram",
        "guc-hwconfig-smem-instead-of-vram",
        "drop-guc-upload-wmb",
    ))
    args = parser.parse_args()

    xe = ROOT / "drivers/gpu/drm/xe"
    parts = {
        "uc_fw_copy": extract_func(xe / "xe_uc_fw.c", "static int uc_fw_copy("),
        "uc_fw_init": extract_func(xe / "xe_uc_fw.c", "int xe_uc_fw_init("),
        "bo_reinit": extract_func(xe / "xe_bo.c", "int xe_managed_bo_reinit_in_vram("),
        "lmem_wait": extract_func(xe / "xe_device.c", "static int wait_for_lmem_ready("),
        "gt_early": extract_func(xe / "xe_gt.c", "int xe_gt_init_early("),
        "tlb_inval": extract_func(xe / "xe_guc_tlb_inval.c", "static int send_tlb_inval_ggtt("),
        "uc_init": extract_func(xe / "xe_uc.c", "int xe_uc_init("),
        "guc_log_init": extract_func(xe / "xe_guc_log.c", "int xe_guc_log_init("),
        "guc_ads_init": extract_func(xe / "xe_guc_ads.c", "int xe_guc_ads_init("),
        "guc_ct_init": extract_func(xe / "xe_guc_ct.c", "int xe_guc_ct_init("),
        "guc_hwconfig_init": extract_func(xe / "xe_guc_hwconfig.c", "int xe_guc_hwconfig_init("),
        "guc_upload": extract_func(xe / "xe_guc.c", "static int __xe_guc_upload("),
    }

    if args.mutation:
        mutate(parts, args.mutation)

    args.out.mkdir(parents=True, exist_ok=True)
    extracted = args.out / "extracted.c"
    extracted.write_text("\n".join(parts.values()))

    fixture = ROOT / "tools/asahi/xe-early-guc-tlb/fixture.c"
    binary = args.out / "xe-early-guc-tlb-test"
    subprocess.run(
        ["cc", "-O2", "-Wall", "-Wextra", "-Werror",
         "-I", str(args.out), str(fixture), "-o", str(binary)],
        check=True,
    )
    res = subprocess.run([str(binary)])
    return res.returncode


if __name__ == "__main__":
    sys.exit(main())
