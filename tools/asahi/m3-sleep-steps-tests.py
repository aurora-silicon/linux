#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for the M3 deep-sleep stop: each completed step is undone on an aborted suspend."""
import argparse
from pathlib import Path
import subprocess

# Negative controls: each reintroduces a way to reopen submission on stopped firmware.
MUTATIONS = {
    # Restart only after a complete stop (the behaviour before step tracking).
    'restart-only-full-stop': (
        'restart: steps & (MAILBOX_OFF | ASC_STOPPED | PMP_RELEASED | PS_LOWERED) != 0,',
        'restart: steps & PS_LOWERED != 0,',
    ),
    # Record the ASC stop only once the PMP release has also succeeded.
    'late-asc-mark': (
        '    ops.stop_asc()?;\n    steps.mark(ASC_STOPPED);\n    ops.release_pmp()?;\n    steps.mark(PMP_RELEASED);',
        '    ops.stop_asc()?;\n    ops.release_pmp()?;\n    steps.mark(ASC_STOPPED);\n    steps.mark(PMP_RELEASED);',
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
