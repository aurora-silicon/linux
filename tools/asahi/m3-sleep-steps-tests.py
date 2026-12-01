#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for the M3 deep-sleep stop: aborted stops stay held until a real firmware wake."""
import argparse
from pathlib import Path
import subprocess

# Negative controls: each reintroduces a bug in aborted-suspend tracking or recovery.
MUTATIONS = {
    # Reopen submission when a stop failed before PS_GFX lowered (original #3504 bug).
    'reopen-on-partial-stop': (
        'let any = steps & (MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED | PS_LOWERED) != 0;',
        'let any = steps & PS_LOWERED != 0;',
    ),
    # Record the ASC stop only once the PMP release has also succeeded.
    'late-asc-mark': (
        '    if steps.get() & ASC_STOPPED == 0 {\n'
        '        ops.stop_asc()?;\n'
        '        steps.mark(ASC_STOPPED);\n'
        '    }\n'
        '    if steps.get() & PMP_RELEASED == 0 {\n'
        '        ops.release_pmp()?;\n'
        '        steps.mark(PMP_RELEASED);\n'
        '    }',
        '    if steps.get() & ASC_STOPPED == 0 {\n'
        '        ops.stop_asc()?;\n'
        '    }\n'
        '    if steps.get() & PMP_RELEASED == 0 {\n'
        '        ops.release_pmp()?;\n'
        '        steps.mark(ASC_STOPPED);\n'
        '        steps.mark(PMP_RELEASED);\n'
        '    }',
    ),
    # Try to warm-restart firmware on an aborted suspend (!real_wake) instead of holding.
    'restart-on-aborted-wake': (
        '    if !real_wake {\n'
        '        return Plan::Hold { raise_ps: ps_lowered };\n'
        '    }',
        '    let _ = real_wake;',
    ),
    # Forget to re-raise PS_GFX when holding after a later device aborted post-lower_ps.
    'skip-hold-raise-ps': (
        '        return Plan::Hold { raise_ps: ps_lowered };',
        '        return Plan::Hold { raise_ps: false };',
    ),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--mutate', choices=sorted(MUTATIONS), help='run one negative control')
    args = parser.parse_args()
    repo = Path(__file__).resolve().parents[2]
    src = repo / 'drivers/gpu/drm/asahi/m3/m3_sleep_steps.rs'
    args.out.mkdir(parents=True, exist_ok=True)
    if args.mutate:
        text = src.read_text()
        target, replacement = MUTATIONS[args.mutate]
        if text.count(target) != 1:
            raise RuntimeError(f'mutation target for {args.mutate} missing in {src.name}')
        src = args.out / f'm3_sleep_steps_{args.mutate}.rs'
        src.write_text(text.replace(target, replacement))
    binary = args.out.resolve() / 'tests'
    subprocess.run(['rustc', '--test', '--edition=2021', str(src), '-o', str(binary)], check=True)
    return subprocess.run([str(binary)], check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
