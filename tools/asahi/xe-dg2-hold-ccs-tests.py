#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Test drm/xe DG2 Wa_14014475959 CCS hold-switchout ring emission."""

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


def extract_defines(xe):
    mi_h = (xe / "instructions/xe_mi_commands.h").read_text()
    lrc_h = (xe / "xe_lrc.h").read_text()
    ops_h = (xe / "xe_ring_ops_types.h").read_text()

    mi_block_s = mi_h.index("#define MI_ATOMIC")
    mi_block_e = mi_h.index("MI_ATOMIC_INLINE_DATA)", mi_block_s) + len("MI_ATOMIC_INLINE_DATA)")
    mi_block = mi_h[mi_block_s:mi_block_e]

    sem_s = mi_h.index("#define MI_SEMAPHORE_WAIT")
    sem_e = mi_h.index("COMPARE_OP_##OP)", sem_s) + len("COMPARE_OP_##OP)")
    sem_block = mi_h[sem_s:sem_e]

    m_off = re.search(r'^#define\s+LRC_PPHWSP_CCS_SEMAPHORE_OFFSET\s+.+$', lrc_h, re.M)
    m_max = re.search(r'^#define\s+MAX_JOB_SIZE_DW\s+.+$', ops_h, re.M)
    assert m_off and m_max
    return "\n".join((mi_block, sem_block, m_off.group(0), m_max.group(0))) + "\n"


def check_wiring(xe, mutation):
    ring_c = (xe / "xe_ring_ops.c").read_text()
    guc_c = (xe / "xe_guc.c").read_text()
    rules = (xe / "xe_wa_oob.rules").read_text()

    emit_rc = extract_func(xe / "xe_ring_ops.c",
                           "static void __emit_job_gen12_render_compute(")
    if mutation == "drop-ccs-gate":
        emit_rc = emit_rc.replace(
            "&& job->q->class == XE_ENGINE_CLASS_COMPUTE",
            "",
            1,
        )
    if mutation == "drop-ring-call":
        emit_rc = emit_rc.replace(
            "i = emit_ccs_hold_switchout(lrc, dw, i);",
            "",
            1,
        )

    call_ok = int(bool(re.search(
        r'if\s*\(\s*XE_GT_WA\(gt,\s*14014475959\)\s*&&\s*'
        r'job->q->class\s*==\s*XE_ENGINE_CLASS_COMPUTE\s*\)\s*'
        r'i\s*=\s*emit_ccs_hold_switchout\(lrc,\s*dw,\s*i\);',
        emit_rc,
    )))
    after_intr_ok = int(
        "emit_user_interrupt(dw, i)" in emit_rc
        and "emit_ccs_hold_switchout(lrc, dw, i)" in emit_rc
        and emit_rc.index("emit_user_interrupt(dw, i)")
        < emit_rc.index("emit_ccs_hold_switchout(lrc, dw, i)")
    )
    guc_wa_ok = int(bool(re.search(
        r'if\s*\(\s*XE_GT_WA\(gt,\s*14014475959\)\s*\)\s*'
        r'flags\s*\|=\s*GUC_WA_HOLD_CCS_SWITCHOUT;',
        guc_c,
    )))
    rule_ok = int(bool(re.search(r'^14014475959\s+PLATFORM\(DG2\)$', rules, re.M)))
    return (
        f"#define RING_CALL_OK {call_ok}\n"
        f"#define AFTER_USER_INTR_OK {after_intr_ok}\n"
        f"#define GUC_WA_OK {guc_wa_ok}\n"
        f"#define WA_RULE_OK {rule_ok}\n"
    )


def mutate_code(code, name):
    if name in ("drop-ccs-gate", "drop-ring-call"):
        return code
    if name == "wrong-pphwsp-offset":
        old = "0x540"
        assert old in code
        return code.replace(old, "0x500", 1)
    if name == "drop-atomic-cs-stall":
        old = "MI_ATOMIC_CS_STALL | "
        assert old in code
        return code.replace(old, "", 1)
    if name == "wrong-sem-compare-val":
        old = "dw[i++] = 0;\n\tdw[i++] = addr;"
        assert old in code
        return code.replace(old, "dw[i++] = 1;\n\tdw[i++] = addr;", 1)
    if name == "small-max-job-size":
        old = "#define MAX_JOB_SIZE_DW 92"
        assert old in code
        return code.replace(old, "#define MAX_JOB_SIZE_DW 74", 1)
    raise ValueError(f"unknown mutation: {name}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=(
        "drop-ccs-gate",
        "drop-ring-call",
        "wrong-pphwsp-offset",
        "drop-atomic-cs-stall",
        "wrong-sem-compare-val",
        "small-max-job-size",
    ))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    xe = ROOT / "drivers/gpu/drm/xe"
    wiring = check_wiring(xe, args.mutation)
    defines = extract_defines(xe)
    fn = extract_func(xe / "xe_ring_ops.c", "static int emit_ccs_hold_switchout(")

    code = "\n".join((wiring, defines, fn)) + "\n"
    if args.mutation:
        code = mutate_code(code, args.mutation)
    (args.out / "extracted.h").write_text(code)

    binary = args.out / "xe-dg2-hold-ccs"
    fixture = Path(__file__).with_name("xe-dg2-hold-ccs") / "fixture.c"
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra",
                    "-Wno-unused-parameter", "-Werror",
                    "-I", str(args.out), str(fixture), "-o", str(binary)],
                   check=True)
    res = subprocess.run([str(binary)], check=False)
    sys.exit(res.returncode)


if __name__ == "__main__":
    main()
