#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Test sampling intervals using a regular file and one bounded fake sleep."""
import os
from pathlib import Path
import subprocess
import tempfile

WATCH = Path(__file__).with_name('g17-capacity-watch.sh')


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        capacity = root / 'capacity fixture'
        capacity.write_text('fixture pressure=0\n')
        sleeps = root / 'sleeps'
        sleeper = root / 'sleep'
        # Stop the script after one sample; no real sleeps or debugfs reads.
        sleeper.write_text('#!/bin/sh\nprintf "%s\\n" "$1" >> "$SLEEPS"\nexit 7\n')
        sleeper.chmod(0o755)
        env = {**os.environ, 'PATH': f'{root}:{os.environ["PATH"]}', 'SLEEPS': str(sleeps)}

        def run(args):
            sleeps.unlink(missing_ok=True)
            return subprocess.run(['sh', WATCH, capacity, *args], env=env,
                                  capture_output=True, text=True, timeout=5)

        for arg in ('', '0', '00', '00000', '-1', '+1', '1.5', '1s', ' 1', '1 '):
            result = run([arg])
            assert result.returncode == 2, (arg, result)
            assert result.stdout == '' and not sleeps.exists(), (arg, result)
            assert 'interval must be positive integer seconds' in result.stderr, (arg, result)

        for args, interval in (([], '5'), (['1'], '1'), (['05'], '05'), (['0008'], '0008')):
            result = run(args)
            assert result.returncode == 7, (args, result)
            lines = result.stdout.splitlines()
            assert lines[0].startswith('sample_begin utc='), result
            assert lines[1:] == ['fixture pressure=0', 'sample_end'], result
            assert sleeps.read_text().splitlines() == [interval], result

        print('PASS: capacity watcher positive decimal sampling intervals')


if __name__ == '__main__':
    main()
