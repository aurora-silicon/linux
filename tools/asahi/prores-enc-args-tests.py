#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check ProRes encoder CLI parsing without opening a real video device."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

SOURCE = Path(__file__).with_name('prores-enc.c')


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        binary = root / 'prores-enc'
        subprocess.run([*shlex.split(os.environ.get('HOSTCC', 'cc')), '-std=gnu11',
                        '-Wall', '-Wextra', '-Werror', '-fsanitize=undefined',
                        '-fno-sanitize-recover=undefined', str(SOURCE), '-o', str(binary)], check=True)
        data = root / 'input.yuv'
        data.write_bytes(bytes(64))
        device = root / 'no-video-device'

        def run(args):
            return subprocess.run([binary, '-d', device, '-i', data, '-s', '2x2', *args],
                                  capture_output=True, text=True, timeout=5)

        bad = [
            (['-s', '0x2'], 'invalid size'),
            (['-s', '2x0'], 'invalid size'),
            (['-s', '2x'], 'invalid size'),
            (['-s', '2x2junk'], 'invalid size'),
            (['-s', '-1x2'], 'invalid size'),
            (['-s', '4294967296x2'], 'invalid size'),
            (['-s', '4294967295x4294967295'], 'frame size is too large'),
            (['-p', '6'], 'invalid profile'),
            (['-p', '-1'], 'invalid profile'),
            (['-p', '2junk'], 'invalid profile'),
            (['-n', '-1'], 'invalid frame count'),
            (['-n', '4294967296'], 'invalid frame count'),
            (['-n', '2junk'], 'invalid frame count'),
            (['-l', '0'], 'invalid loop count'),
            (['-l', '-1'], 'invalid loop count'),
            (['-l', '2junk'], 'invalid loop count'),
            (['-n', '2', '-l', '4294967295'], 'frame count times loops is too large'),
        ]
        for args, expected in bad:
            result = run(args)
            assert result.returncode == 2 and expected in result.stderr, (args, result)
            assert str(device) not in result.stderr, (args, result)

        for args in ([], ['-n', '0', '-p', '0'], ['-n', '2', '-l', '2', '-p', '5'],
                     ['-f', 'p216'], ['-f', 'nv24'], ['-f', 'p416']):
            result = run(args)
            assert result.returncode == 1 and str(device) in result.stderr, (args, result)
        data.write_bytes(bytes(7))
        result = run([])
        assert result.returncode == 1 and 'input shorter than one frame' in result.stderr, result
        assert str(device) not in result.stderr, result
        print('PASS: ProRes encoder argument checks (no video device)')


if __name__ == '__main__':
    main()
