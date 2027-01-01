#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Reject ambiguous GPU/fence matches without discarding unrelated timings."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile

TOOL = Path(__file__).with_name('m3-fence-latency.py')


def milestone(vm, tick, end):
    return (f'M3_BATCH_MILESTONE vm={vm} publication_tick={tick} draw=0 mixed=0 '
            f'render_start_tick={tick} render_end_tick={end} render_gpu_ns=0 '
            'fragment_sum_ns=0 fragment_host_tick=0 fragment_fw_tick=0 '
            'fragment_host_pending_tick=0 fragment_fw_pending_tick=0 '
            'pipes_idle_tick=0 counter_hz=24000000')


def packet(vm, tick, addr):
    return f'M3_BATCH_PACKET vm={vm} publication_tick={tick} packet={addr:#x} command=0'


def fence(vm, addr, before, after, status=0):
    return (f'M3_PACKET_FENCE vm={vm} packet={addr:#x} commands=1 '
            f'signal_before_tick={before} signal_after_tick={after} '
            f'status={status} counter_hz=24000000')


def sample(vm, tick, addr):
    end = tick + 300
    return [milestone(vm, tick, end), packet(vm, tick, addr),
            fence(vm, addr, end + 240, end + 264)]


def check(lines, valid, invalid, before=10, after=11):
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / 'trace.log'
        log.write_text('\n'.join(lines) + '\n')
        result = subprocess.run([sys.executable, TOOL, log], capture_output=True, text=True, timeout=10)
    assert (result.returncode == 0) == bool(valid), result
    report = json.loads(result.stdout)
    assert report['render_fences'] == valid, report
    assert report['invalid'] == invalid, report
    for name, value in [('gpu_end_to_signal_before_us', before),
                        ('gpu_end_to_signal_after_us', after)]:
        wanted = {str(p): value for p in (50, 95, 99, 100)} if valid else {}
        assert report[name] == wanted, report
    if not valid:
        assert 'No valid render fences' in result.stderr, result


def main():
    first = sample(1, 1000, 0x10)
    second = sample(1, 2000, 0x10)
    # The same packet pointer can be reused after the first completed fence.
    check(first + second, 2, {})
    # Same physical publication tick on another VM is a distinct key.
    check(first + sample(2, 1000, 0x10), 2, {})
    # Repeated packet rows naming the same publication are not ambiguous.
    check(first + [packet(1, 1000, 0x10)], 1, {})
    # Duplicate milestone with a different end must not bias the latency.
    for rows in (first + [milestone(1, 1000, 1500)],
                 [milestone(1, 1000, 1500)] + first):
        check(rows + second, 1, {'duplicate_milestone': 1, 'ambiguous_milestone': 1})
        check(rows, 0, {'duplicate_milestone': 1, 'ambiguous_milestone': 1})
    # Same packet in one fence interval, two distinct final publications.
    extra = [milestone(1, 1800, 1900), packet(1, 1800, 0x10)]
    check(first + extra + second, 1, {'ambiguous_final_command': 1})
    check(extra + second, 0, {'ambiguous_final_command': 1})
    # Error fences still delimit pointer lifetimes.
    bad = [milestone(1, 1000, 1300), packet(1, 1000, 0x10),
           fence(1, 0x10, 1540, 1564, -5)]
    check(bad + second, 1, {'error_fence': 1})
    print('PASS: M3 fence latency rejects ambiguous samples')


if __name__ == '__main__':
    main()
