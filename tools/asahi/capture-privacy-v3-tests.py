#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests and security-invariant mutation checks for capture-privacy v3.

Builds and executes both standalone userspace test suites verbatim from the tree:
  - drivers/misc/capture_privacy_sm_test.c (-DCAPTURE_PRIVACY_USERSPACE),
    exercising the v2 state machine and v3 pure theme/sprite validator;
  - drivers/gpu/drm/apple/dcp-indicator-test.c (-DDCP_IND_USERSPACE),
    exercising v2/v3 DCP geometry bounds, rounded-corner and cutout clearance,
    custom dot/sprite layout, min-surface padding, and CTM/LUT survival.

Supported negative-control mutations (--mutation) that MUST fail the suite:
  - drop-alpha-floor:      weakens CAPTURE_PRIVACY_MIN_ALPHA to 1
  - drop-contrast-check:   bypasses internal-contrast / chromatic check
  - drop-size-floor:       lowers CAPTURE_PRIVACY_MIN_SPRITE_DIM to 4
  - drop-bounds-check:     skips cutout and rounded-corner bounds checks
  - drop-sprite-ctm-check: short-circuits dcp_privacy_sprite_survives()
"""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]

MUTATIONS = {
    'drop-alpha-floor': (
        'drivers/misc/capture_privacy_theme.h',
        '\t\t\tif (alpha < CAPTURE_PRIVACY_MIN_ALPHA)\n\t\t\t\tcontinue;',
        '\t\t\tif (alpha < 1U)\n\t\t\t\tcontinue;',
    ),
    'drop-contrast-check': (
        'drivers/misc/capture_privacy_theme.h',
        '\tif (!internal_contrast && !chromatic_vis)\n\t\treturn -EINVAL;',
        '\tif (false && !internal_contrast && !chromatic_vis)\n\t\treturn -EINVAL;',
    ),
    'drop-size-floor': (
        'include/uapi/linux/capture_privacy.h',
        '#define CAPTURE_PRIVACY_MIN_SPRITE_DIM\t\t12',
        '#define CAPTURE_PRIVACY_MIN_SPRITE_DIM\t\t4',
    ),
    'drop-bounds-check': (
        'drivers/gpu/drm/apple/dcp-privacy-render.h',
        '\tif (cutout && !scanout_y && cutout->width > 0 && cutout->height > 0) {',
        '\tif (false && cutout && !scanout_y && cutout->width > 0 && cutout->height > 0) {',
    ),
    'drop-sprite-ctm-check': (
        'drivers/gpu/drm/apple/dcp-privacy-render.h',
        '\tif (!ctm && (!lut || !lut_len))\n\t\treturn true;',
        '\t(void)ctm; (void)lut; (void)lut_len; (void)lut_stride;\n\treturn true;',
    ),
}

STAGE_FILES = (
    'include/uapi/linux/capture_privacy.h',
    'drivers/misc/capture_privacy_sm.h',
    'drivers/misc/capture_privacy_theme.h',
    'drivers/misc/capture_privacy_sm_test.c',
    'drivers/gpu/drm/apple/dcp-indicator.h',
    'drivers/gpu/drm/apple/dcp-privacy-render.h',
    'drivers/gpu/drm/apple/dcp-indicator-test.c',
    'drivers/gpu/drm/apple/tests/kunit-shim.h',
)


def stage_tree(dst: Path, mutation: str | None) -> None:
    for rel in STAGE_FILES:
        src = ROOT / rel
        out = dst / rel
        out.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src, out)

    if mutation:
        rel, needle, repl = MUTATIONS[mutation]
        target = dst / rel
        text = target.read_text()
        if needle not in text:
            raise AssertionError(f'mutation {mutation}: pattern not found in {rel}')
        target.write_text(text.replace(needle, repl, 1))


def compile_and_run(cmd: list[str], binary: Path) -> int:
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(res.stdout)
        sys.stderr.write(res.stderr)
        return res.returncode
    run = subprocess.run([str(binary)], capture_output=True, text=True)
    sys.stdout.write(run.stdout)
    sys.stderr.write(run.stderr)
    if run.returncode != 0:
        print(f'Assertion failed: {binary.name} exited {run.returncode}',
              file=sys.stderr)
    return run.returncode


def run_suite(work: Path, mutation: str | None) -> int:
    stage = work / 'src'
    if stage.exists():
        shutil.rmtree(stage)
    stage_tree(stage, mutation)

    sm_bin = work / 'cp-sm-test'
    sm_cmd = [
        'gcc', '-Wall', '-Wextra', '-Werror',
        '-DCAPTURE_PRIVACY_USERSPACE',
        '-o', str(sm_bin),
        str(stage / 'drivers/misc/capture_privacy_sm_test.c'),
    ]
    rc_sm = compile_and_run(sm_cmd, sm_bin)

    ind_bin = work / 'dcp-ind-test'
    ind_cmd = [
        'gcc', '-Wall', '-Wextra', '-Werror',
        '-DDCP_IND_USERSPACE',
        '-I', str(stage / 'drivers/gpu/drm/apple'),
        '-o', str(ind_bin),
        str(stage / 'drivers/gpu/drm/apple/dcp-indicator-test.c'),
    ]
    rc_ind = compile_and_run(ind_cmd, ind_bin)

    return 1 if (rc_sm or rc_ind) else 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, default=None,
                        help='scratch directory for staged sources and binaries')
    parser.add_argument('--mutation', choices=sorted(MUTATIONS), default=None,
                        help='inject a security regression that must fail the tests')
    args = parser.parse_args()

    if args.out is not None:
        args.out.mkdir(parents=True, exist_ok=True)
        return run_suite(args.out, args.mutation)

    with tempfile.TemporaryDirectory(prefix='cp-v3-host-') as tmp:
        return run_suite(Path(tmp), args.mutation)


if __name__ == '__main__':
    sys.exit(main())
