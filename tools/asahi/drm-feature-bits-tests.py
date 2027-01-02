#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that every GPU UAPI feature bit has exactly one meaning per driver.

The headers put the low bits in an enum and the high bits in macros. Git
can merge two different names assigned the same bit without a conflict.
Check both forms together, separately for Aurora and Asahi. Fail closed
on a declaration that stops using an explicit single-bit shift.
"""
import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HEADERS = {
    'aurora': ('drm_aurora_feat_compat_flags', 'DRM_AURORA_FEAT_'),
    'asahi': ('drm_asahi_feature', 'DRM_ASAHI_FEATURE_'),
}


def feature_bits(text, enum_name, prefix):
    # Remove comments, not just lines: both enums contain multiline comments.
    text = re.sub(r'/\*.*?\*/|//[^\n]*', ' ', text, flags=re.S)
    text = re.sub(r'\\\n', '', text)
    enums = re.findall(r'\benum\s+' + enum_name + r'\s*\{([^}]+)\}\s*;', text, re.S)
    if len(enums) != 1:
        raise ValueError(f'expected exactly one enum {enum_name}')
    entries = []
    for entry in enums[0].split(','):
        if not entry.strip():
            continue
        match = re.fullmatch(r'\s*(' + prefix + r'\w+)\s*=\s*(.+?)\s*', entry, re.S)
        if not match:
            raise ValueError(f'unrecognised {enum_name} declaration: {entry.strip()}')
        entries.append(match.groups())
    macros = re.findall(r'^\s*#\s*define\s+(' + prefix + r'\w+)\b([^\n]*)', text, re.M)
    entries.extend(macros)
    if not entries or not macros:
        raise ValueError(f'no enum/macro feature declarations in {enum_name}')

    names = set()
    bits = {}
    for name, expr in entries:
        if name in names:
            raise ValueError(f'duplicate name {name}')
        names.add(name)
        # The headers use 1ULL << n (Aurora) and (1UL) << n / ((1ULL) << n)
        # (Asahi). Whitespace and parentheses do not change a single shift.
        expr = re.sub(r'[\s()]', '', expr)
        match = re.fullmatch(r'1(?:U(?:LL?)?|LL?U?)?<<(0[0-7]*|[1-9][0-9]*)', expr.upper())
        if not match:
            raise ValueError(f'{name}: expected an explicit one-bit shift, got {expr}')
        # C treats a leading zero as octal, not decimal. Use the value
        # the UAPI compiler sees so the collision check cannot disagree.
        literal = match.group(1)
        bit = int(literal, 8 if literal.startswith('0') else 10)
        if bit >= 64:
            raise ValueError(f'{name}: bit {bit} exceeds the 64-bit feature field')
        if bit in bits:
            raise ValueError(f'bit {bit} shared by {bits[bit]} and {name}')
        bits[bit] = name
    return bits


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation', choices=('aurora-bit33-collision', 'asahi-enum-macro-collision',
                                               'out-of-range', 'nonsingle-bit', 'octal-collision', 'invalid-octal'))
    args = parser.parse_args()
    for driver, (enum_name, prefix) in HEADERS.items():
        text = (ROOT / 'include/uapi/drm' / f'{driver}_drm.h').read_text()
        # For Aurora use the exact definition that collided with bit 33 when
        # #8747 was combined with #9047; replace it if it has since landed.
        if driver == 'aurora' and args.mutation == 'aurora-bit33-collision':
            name = prefix + 'END_TIMESTAMP_COPIES'
            text = re.sub(r'^\s*#\s*define\s+' + name + r'\b[^\n]*', '', text, flags=re.M)
            text += f'\n#define {name} (1ULL << 33)\n'
        if driver == 'asahi' and args.mutation == 'asahi-enum-macro-collision':
            text += f'\n#define {prefix}TEST_COLLISION ((1ULL) << 31)\n'
        if driver == 'aurora' and args.mutation == 'out-of-range':
            text += f'\n#define {prefix}TEST_RANGE (1ULL << 64)\n'
        if driver == 'aurora' and args.mutation == 'nonsingle-bit':
            text += f'\n#define {prefix}TEST_MASK (3ULL << 36)\n'
        if driver == 'aurora' and args.mutation == 'octal-collision':
            # 011 is bit 9 in C, already assigned; decimal 11 is free.
            text += f'\n#define {prefix}TEST_OCTAL (1ULL << 011)\n'
        if driver == 'aurora' and args.mutation == 'invalid-octal':
            text += f'\n#define {prefix}TEST_OCTAL (1ULL << 038)\n'
        try:
            bits = feature_bits(text, enum_name, prefix)
        except ValueError as exc:
            print(f'FAIL line {sys._getframe().f_lineno}: {driver}: {exc}', file=sys.stderr)
            return 1
        print(f'PASS {driver}: {len(bits)} unique feature bits')
    return 0


if __name__ == '__main__':
    sys.exit(main())
