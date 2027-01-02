#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check every built-in V4L2 ENUM_FMT description fits its UAPI buffer."""

import argparse
from pathlib import Path
import re
import subprocess

ROOT = Path(__file__).resolve().parents[2]
IOCTL = ROOT / 'drivers/media/v4l2-core/v4l2-ioctl.c'
UAPI = ROOT / 'include/uapi/linux/videodev2.h'


def block(text, start, end):
    begin = text.index(start)
    finish = text.index(end, begin) + len(end)
    return text[begin:finish]


def macro(text, name):
    match = re.search(r'^#define\s+' + re.escape(name) + r'(?=\s|\()[^\n]*', text, re.M)
    if not match:
        raise ValueError(f'missing UAPI definition: {name}')
    # Retain all continuations of the exact definition.
    end = match.end()
    while text[end - 1] == '\\':
        end = text.index('\n', end + 1)
    return text[match.start():end]


HARNESS = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef uint32_t u32;
typedef uint32_t __u32;
typedef uint8_t __u8;

__DEFS__
__STRUCT__

static unsigned warnings;
static int strscpy(void *dst, const char *src, size_t size)
{
    size_t n = strlen(src);
    if (n >= size) {
        memcpy(dst, src, size - 1);
        ((char *)dst)[size - 1] = 0;
        return -E2BIG;
    }
    memcpy(dst, src, n + 1);
    return n;
}
#define WARN_ON(cond) do { if (cond) warnings++; } while (0)
#define WARN(cond, ...) WARN_ON(cond)

/* Unknown FourCC formatting is kernel-specific; known cases must not use it. */
static int unknown_fourcc(void *dst, size_t size, const char *format, ...)
{
    (void)dst;
    (void)size;
    (void)format;
    warnings++;
    return 0;
}
#define snprintf unknown_fourcc
__FUNCTION__
#undef snprintf

#define FORMAT(f) {f, #f}
static const struct { u32 fourcc; const char *name; } formats[] = {
__FORMATS__
};

int main(void)
{
    unsigned failures = 0;
    for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
        struct v4l2_fmtdesc fmt = {
            .type = !strncmp(formats[i].name, "V4L2_META_", 10) ?
                V4L2_BUF_TYPE_META_CAPTURE : V4L2_BUF_TYPE_VIDEO_CAPTURE,
            .pixelformat = formats[i].fourcc,
        };
        warnings = 0;
        v4l_fill_fmtdesc(&fmt);
        if (warnings || !fmt.description[0] ||
            !memchr(fmt.description, 0, sizeof(fmt.description))) {
            fprintf(stderr, "FAIL line %d: %s: invalid ENUM_FMT description (%u warnings)\n",
                    __LINE__, formats[i].name, warnings);
            failures++;
        }
    }
    printf("%zu V4L2 ENUM_FMT descriptions, %u failures\n",
           sizeof(formats) / sizeof(formats[0]), failures);
    return failures != 0;
}
"""


def build(ioctl, uapi, mutation):
    fn = block(ioctl, 'static void v4l_fill_fmtdesc(', '\n}\n')
    if mutation:
        old = 'descr = "8-bit RGB 3-3-2"'
        assert old in fn, 'overlong-description mutation target missing'
        # Replay the real 33-byte P030 description that overflowed ENUM_FMT.
        fn = fn.replace(old, 'descr = "10-bit Y/UV 4:2:0 (32-bit Packed)"', 1)

    names = list(dict.fromkeys(re.findall(r'\bcase\s+(V4L2_\w+)\s*:', fn)))
    if not names:
        raise ValueError('no built-in formats found')
    identifiers = set(re.findall(r'\bV4L2_\w+\b', fn))
    enum_names = {'V4L2_BUF_TYPE_META_CAPTURE', 'V4L2_BUF_TYPE_VIDEO_CAPTURE'}
    defs = [macro(uapi, name) for name in ('v4l2_fourcc', 'v4l2_fourcc_be')]
    for name in sorted(identifiers - enum_names):
        defs.append(macro(uapi, name))
    for name in sorted(enum_names):
        match = re.search(r'\b' + name + r'\s*=\s*(\d+)', uapi)
        if not match:
            raise ValueError(f'missing UAPI enum: {name}')
        defs.append(f'#define {name} {match[1]}')
    return (HARNESS.replace('__DEFS__', '\n'.join(defs))
            .replace('__STRUCT__', block(uapi, 'struct v4l2_fmtdesc {', '\n};'))
            .replace('__FUNCTION__', fn)
            .replace('__FORMATS__', '\n'.join(f'    FORMAT({name}),' for name in names)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--mutation', choices=['overlong-description'])
    parser.add_argument('--ioctl', type=Path, default=IOCTL)
    parser.add_argument('--uapi', type=Path, default=UAPI)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    src = args.out / 'v4l2-fmtdesc.c'
    exe = args.out / 'v4l2-fmtdesc'
    src.write_text(build(args.ioctl.read_text(), args.uapi.read_text(), args.mutation))
    subprocess.run(['cc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror',
                    str(src), '-o', str(exe)], check=True)
    return subprocess.run([str(exe)], check=False).returncode


if __name__ == '__main__':
    raise SystemExit(main())
