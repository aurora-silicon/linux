#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the macOS 27 AVE command layouts against drivers/media/platform/apple/ave/ave-command-facts.json.

The facts give, per macOS build and codec, the size of the Start and Process
commands the macOS driver builds and the words it reads or writes in them.
Each `.bytes` of ave_layout_26a428 and ave_layout_26b123 must be such a size.
Each offset of AVE_LAYOUT_26A428_FIELDS must be a word of both builds: a word
starts there, or a word of 8 bytes or more covers it. Both codecs' Process
commands end in the same picture block, so each picture offset must sit at the
same place in it.

OPEN lists the offsets no macOS driver word shows, because the driver only
copies them in bulk from user space. The list must be exact.

Usage: tools/aurora-fwabi/ave-command-check.py
"""
import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LAYOUT = 'drivers/media/platform/apple/ave/ave-layout.c'
FACTS = 'drivers/media/platform/apple/ave/ave-command-facts.json'
BUILDS = {'26A428': 'ave_layout_26a428', '26B123': 'ave_layout_26b123'}
CODECS = ('AVC', 'HEVC')
COMMANDS = ('Start', 'Process')
OPEN = {
    'AVC Start': {'codec'},
    'HEVC Start': {'codec', 'hevc_pad', 'hevc_compat_a', 'hevc_compat_b', 'hevc_width_ctb', 'hevc_height_ctb',
                   'hevc_dpb_minus1', 'hevc_vui'},
    'AVC Process': {'fps_int', 'limits', 'limit_bytes', 'limit_secs', 'force_key', 'extra', 'frame_buf', 'frame_size'},
    'HEVC Process': {'fps_int', 'limits', 'limit_bytes', 'limit_secs', 'force_key', 'extra'},
}


def fail(msg):
    raise AssertionError(msg)


def strip(text):
    return re.sub(r'/\*.*?\*/', ' ', text, flags=re.S)


def section(text, key):
    """The balanced braces after `.key = {`."""
    at = text.find(f'.{key} = {{')
    if at < 0:
        fail(f'{LAYOUT}: no .{key}')
    start = text.index('{', at)
    depth = 0
    for i in range(start, len(text)):
        depth += {'{': 1, '}': -1}.get(text[i], 0)
        if not depth:
            return text[start + 1:i]
    fail(f'{LAYOUT}: .{key} does not end')


def codec_body(text, n):
    m = re.search(rf'\[{n}\] = \{{', text)
    if not m:
        fail(f'{LAYOUT}: no codec {n}')
    return section('.x = {' + text[m.end():], 'x')


def offsets(body):
    """(name, offset) of every offset in one codec's initializer."""
    out = []
    for m in re.finditer(r'\.(\w+) = (\{[^{}]*\}|[^,{}]+(?:\([^()]*\))?)', body):
        name, value = m[1], m[2]
        if name == 'numerator':
            continue
        # AVE_SURFACE(offset, stride): the stride is no offset. A condition's other arm is 0 (not written).
        value = re.sub(r'(AVE_SURFACE\(\s*\w+),\s*\w+\)', r'\1)', value)
        found = [int(x, 16) for x in re.findall(r'\b0x[0-9a-fA-F]+\b', value)]
        out += [(name, x) for x in found]
    return out


def words(facts, build, key):
    entry = facts['builds'][build][key]
    if isinstance(entry, str):
        entry = facts['builds'][entry][key]
    return int(entry['size'], 16), {int(w[0], 16): w[1:] for w in entry['words']}


def known(acc, off):
    return any(a == off or off < a + size for a in range(off - 15, off + 1) for size in acc.get(a, ())
               if a == off or size >= 8)


def check(facts, text):
    text = strip(text)
    m = re.search(r'#define AVE_LAYOUT_26A428_FIELDS\((.*?)\)(.*?)\n(?!.*\\\n)', text, re.S)
    if not m:
        fail(f'{LAYOUT}: no AVE_LAYOUT_26A428_FIELDS')
    fields = text[m.end(1):text.index('const struct ave_fw_layout ave_layout_26a428')]
    n = 0
    for build, name in BUILDS.items():
        m = re.search(rf'struct ave_fw_layout {name} = \{{(.*?)\n\}};', text, re.S)
        if not m:
            fail(f'{LAYOUT}: no {name}')
        size = re.search(r'\.bytes = \{ \{ (\w+), (\w+) \}, \{ (\w+), (\w+) \} \}', m[1])
        if not size or 'AVE_LAYOUT_26A428_FIELDS(' not in m[1]:
            fail(f'{name}: no .bytes or fields')
        for i, (codec, command) in enumerate((c, k) for c in CODECS for k in COMMANDS):
            want, _ = words(facts, build, f'{codec} {command}')
            if int(size[i + 1], 16) != want:
                fail(f'{name}: {codec} {command} is {size[i + 1]} bytes, the macOS driver\'s is {want:#x}')
            n += 1
    proc = {}
    for command, key in zip(COMMANDS, ('start', 'process')):
        body = section(fields, key)
        for i, codec in enumerate(CODECS):
            label = f'{codec} {command}'
            got = offsets(codec_body(body, i))
            if len(got) < 20:
                fail(f'{LAYOUT}: only {len(got)} {label} offsets read')
            if command == 'Process':
                base = dict(got)['first_frame']
                proc[codec] = {a: b - base for a, b in got if b >= base}
            for build in BUILDS:
                limit, acc = words(facts, build, label)
                bad = {a for a, b in got if not known(acc, b)}
                over = [a for a, b in got if b >= limit]
                if over:
                    fail(f'{label}: {over} past the end of the {build} command')
                if bad - OPEN[label]:
                    fail(f'{label}: the {build} macOS driver has no word at {sorted(bad - OPEN[label])}')
                if OPEN[label] - bad:
                    fail(f'{label}: {sorted(OPEN[label] - bad)} is open but the {build} macOS driver has it')
            n += len(got) - sum(a in OPEN[label] for a, _ in got)
    for name in proc['AVC'].keys() & proc['HEVC'].keys():
        if proc['AVC'][name] != proc['HEVC'][name]:
            fail(f'Process {name}: {proc["AVC"][name]:#x} in the AVC picture block, {proc["HEVC"][name]:#x} in the HEVC one')
        n += 1
    return n


def main():
    n = check(json.loads((ROOT / FACTS).read_text()), (ROOT / LAYOUT).read_text())
    print(f'PASS: {n} AVE command sizes and offsets match, {sum(map(len, OPEN.values()))} open')


if __name__ == '__main__':
    try:
        sys.exit(main())
    except AssertionError as e:
        sys.exit(f'FAIL: {e}')
