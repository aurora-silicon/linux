# SPDX-License-Identifier: GPL-2.0-only
"""The Apple PCIe driver's core source, for tests that build its production functions."""

import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
# Registers and structures, then the code that uses them.
FILES = ('drivers/pci/controller/pcie-apple-internal.h', 'drivers/pci/controller/pcie-apple-core.c')
# The one file they were before the driver was split.
OLD = 'drivers/pci/controller/pcie-apple.c'


def pcie_source(ref=None, root=ROOT):
    """The core of @root's driver, or of revision @ref, from before or after the split."""
    root = Path(root)
    if not ref:
        names = FILES if (root / FILES[1]).exists() else (OLD,)
        return ''.join((root / name).read_text() for name in names)
    git = ['git', '-C', str(root)]
    split = subprocess.check_output(git + ['ls-tree', '--name-only', ref, FILES[1]], text=True).strip()
    return ''.join(subprocess.check_output(git + ['show', f'{ref}:{name}'], text=True)
                   for name in (FILES if split else (OLD,)))
