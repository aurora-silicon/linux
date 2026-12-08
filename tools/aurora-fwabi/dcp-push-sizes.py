#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check the payload sizes the DCP driver pushes against dcp-fw-facts.json.

dcp-fw-gen.py --check proves the 27.2 method table names only real methods.
This is the size half: every dcp_push()/dcp_push_try() call compiled into
iomfb_v27.o passes an input and an output length, and for a method of the
27.2 table those must equal the firmware's (input, output) sizes in the facts.

The call sites are found by the compiler, not by reading the source: the tool
preprocesses iomfb_v27.c with the kernel's own command line (from the .cmd
file of an existing build), wraps each call in a static record of its method
handle, its constant lengths and its source line, compiles that, and reads
the records back from the object. Lengths that are not compile-time constants
are reported as '?' and not compared.

A build directory that has compiled drivers/gpu/drm/apple/iomfb_v27.o for
arm64 (CONFIG_DRM_APPLE) is needed, e.g.

    make ARCH=arm64 LLVM=1 O=BUILD drivers/gpu/drm/apple/iomfb_v27.o

Usage: tools/aurora-fwabi/dcp-push-sizes.py BUILD [--interface 27.2]
       [--table dcp_methods_27_2] [--work DIR]
Exit status 1 if a call site of the table disagrees with the facts.
"""
import argparse
import json
import re
import shlex
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
DCP = ROOT / 'drivers/gpu/drm/apple'
OBJ = 'drivers/gpu/drm/apple/iomfb_v27.o'
REC = struct.Struct('<96sqqi64s4x')
CALL = re.compile(r'\b(dcp_push|dcp_push_try)\s*\(')
MARK = re.compile(r'^# (\d+) "([^"]+)"', re.M)


def kernel_cmd(build):
    cmd = (Path(build) / OBJ).with_name('.iomfb_v27.o.cmd').read_text()
    m = re.search(r'^savedcmd_\S+ := (.*)$', cmd, re.M)
    assert m, f'{build}: no compile command for {OBJ} (build it first)'
    argv = shlex.split(m[1])
    out, skip = [], False
    for a in argv[1:]:
        if skip:
            skip = False
        elif a in ('-o', '-include'):
            skip = True
        elif not (a.startswith('-Wp,-MMD') or a == '-c' or a.endswith('iomfb_v27.c')):
            out.append(a)
    return argv, out


def call_args(src, j):
    depth, parts, cur = 1, [], []
    while depth:
        c = src[j]
        if c in '([{':
            depth += 1
        elif c in ')]}':
            depth -= 1
        if depth == 1 and c == ',':
            parts.append(''.join(cur))
            cur = []
        elif depth:
            cur.append(c)
        j += 1
    parts.append(''.join(cur))
    return parts, j


def instrument(src):
    """Wrap every call (not declaration) in a statement expression that also
    emits a record into section .fwabi_push."""
    out = ['struct fwabi_rec { char m[96]; long in, out; int line; char file[64]; };\n']
    marks = [(m.start(), m.end(), int(m[1]), m[2]) for m in MARK.finditer(src)]
    pos, n, k = 0, 0, 0
    for m in CALL.finditer(src):
        if m.start() < pos:
            continue
        parts, end = call_args(src, m.end())
        if len(parts) < 5 or parts[0].strip().startswith('struct'):
            continue
        while k + 1 < len(marks) and marks[k + 1][0] < m.start():
            k += 1
        line, fname = 0, '?'
        if marks and marks[k][0] < m.start():
            line = marks[k][2] + src.count('\n', marks[k][1], m.start()) - 1
            fname = Path(marks[k][3]).name[:63]
        h = re.search(r'\b(dcpep_\w+|iomfbep_\w+)', parts[2])
        handle = h[1] if h else '?'
        const = lambda x: f'__builtin_choose_expr(__builtin_constant_p({x}), (long)({x}), -1L)'
        rec = (f'({{ static const struct fwabi_rec __fwabi{n} '
               f'__attribute__((section(".fwabi_push"), used, aligned(8))) = '
               f'{{ "{handle}", {const(parts[3])}, {const(parts[4])}, {line}, "{fname}" }}; '
               f'(void)&__fwabi{n}; ')
        out.append(src[pos:m.start()] + rec + src[m.start():end] + '; })')
        pos, n = end, n + 1
    out.append(src[pos:])
    return ''.join(out), n


def records(build, work):
    argv, flags = kernel_cmd(build)
    cc, src = argv[0], next(a for a in argv if a.endswith('iomfb_v27.c'))
    inc = [argv[i + 1] for i, a in enumerate(argv) if a == '-include']
    w = Path(work)
    pre = w / 'iomfb_v27.i'
    subprocess.run([cc, *flags, *sum((['-include', i] for i in inc), []), '-E', src, '-o', pre],
                   cwd=build, check=True)
    text, n = instrument(pre.read_text())
    assert n, 'no dcp_push call sites found'
    probe, obj, raw = w / 'probe.c', w / 'probe.o', w / 'records.bin'
    probe.write_text(text)
    # Preprocessed kernel code trips warnings that macro locations normally hide.
    subprocess.run([cc, *flags, '-w', '-Wno-error', '-c', '-x', 'c', probe, '-o', obj], cwd=build, check=True)
    objcopy = 'llvm-objcopy' if 'clang' in Path(cc).name else 'objcopy'
    subprocess.run([objcopy, '-O', 'binary', '--only-section=.fwabi_push', obj, raw], check=True)
    blob = raw.read_bytes()
    out = []
    for off in range(0, len(blob), REC.size):
        h, i, o, line, f = REC.unpack_from(blob, off)
        out.append((h.split(b'\0')[0].decode(), i, o, f.split(b'\0')[0].decode(), line))
    assert len(out) == n, f'{n} call sites instrumented, {len(out)} records read back'
    return out


def compare(recs, table_src, facts):
    h2t = dict((h, t) for t, h in re.findall(r'IOMFB_METHOD\("(A\d{3})",\s*(\w+)\)', table_src))
    bad = 0
    for h, i, o, f, line in sorted(recs, key=lambda r: (r[3], r[4])):
        tag = h2t.get(h)
        fw = facts.get(tag)
        drv = tuple('?' if v < 0 else v for v in (i, o))
        if tag is None:
            st = 'not-in-table'
        elif fw is None:
            st = 'no-fact'
        elif all(d == '?' or d == w for d, w in zip(drv, fw)):
            st = 'ok'
        else:
            st, bad = 'MISMATCH', bad + 1
        print(f'{st:12} {f}:{line:<5} {h:42} {tag or "-":5} driver {drv} firmware {fw}')
    return bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build')
    ap.add_argument('--interface', default='27.2')
    ap.add_argument('--table', default='dcp_methods_27_2')
    ap.add_argument('--facts', default=str(DCP / 'dcp-fw-facts.json'))
    ap.add_argument('--work')
    a = ap.parse_args()
    facts = json.loads(Path(a.facts).read_text())
    assert facts.get('kind') == 'dcp', f'{a.facts}: not a DCP facts file'
    fw = {t: (i, o) for t, i, o in facts['interfaces'][a.interface]['methods']}
    src = (DCP / 'iomfb_v27.c').read_text()
    m = re.search(rf'{a.table}\[\w+\]\s*=\s*\{{(.*?)\n\}};', src, re.S)
    assert m, f'{a.table}: no such method table'
    with tempfile.TemporaryDirectory(dir=a.work) as d:
        recs = records(Path(a.build).resolve(), d)
    bad = compare(recs, m[1], fw)
    print(f'{len(recs)} call sites, {bad} disagree with the {a.interface} firmware sizes')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
