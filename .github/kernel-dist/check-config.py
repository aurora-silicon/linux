#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Fail when Kconfig dropped or changed an option that a fragment sets.

Usage: check-config.py <resolved .config> <fragment>...
A later fragment wins over an earlier one.
"""
import re
import sys


def load(path):
    values = {}
    with open(path) as lines:
        for line in lines:
            if match := re.match(r'(CONFIG_\w+)=(.*)$', line):
                values[match[1]] = match[2]
            elif match := re.match(r'# (CONFIG_\w+) is not set$', line):
                values[match[1]] = 'n'
    return values


def mismatches(resolved, *fragments):
    wanted = {}
    for fragment in fragments:
        wanted.update(fragment)
    # An absent string option and an empty one mean the same.
    return [f'{name}: wanted {value}, got {resolved.get(name, "absent")}'
            for name, value in wanted.items()
            if resolved.get(name, '""' if value == '""' else 'n') != value]


if __name__ == '__main__':
    bad = mismatches(*map(load, sys.argv[1:]))
    if bad:
        sys.exit('::error::Kconfig did not keep these options:\n' + '\n'.join(bad))
    print('All fragment options are set as written.')
