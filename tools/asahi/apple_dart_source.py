# SPDX-License-Identifier: GPL-2.0-only
"""The Apple DART driver's core source, for tests that build its production functions."""

import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# Registers and structures, then the code that uses them.
FILES = ('drivers/iommu/apple-dart-internal.h', 'drivers/iommu/apple-dart-core.c')
# The one file they were before the driver was split.
OLD = 'drivers/iommu/apple-dart.c'


def dart_source(ref=None, root=ROOT):
    """The core of @root's driver, or of revision @ref, from before or after the split."""
    if not ref:
        return ''.join((Path(root) / name).read_text() for name in FILES)
    git = ['git', '-C', str(root)]
    split = subprocess.check_output(git + ['ls-tree', '--name-only', ref, FILES[1]], text=True).strip()
    return ''.join(subprocess.check_output(git + ['show', f'{ref}:{name}'], text=True)
                   for name in (FILES if split else (OLD,)))
