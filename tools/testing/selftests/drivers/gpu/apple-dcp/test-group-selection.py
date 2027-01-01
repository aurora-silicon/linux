#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""The focused groups do not extract unrelated lifecycle controls."""
from pathlib import Path
from unittest.mock import patch
import run

root = Path('/unused-synthetic-source')
with (patch.object(run.transaction, 'controls', side_effect=AssertionError('unrelated transaction')),
      patch.object(run.accounting, 'controls', side_effect=AssertionError('unrelated accounting'))):
    for group in ('edid', 'rate', 'phy', 'boot', 'm4', 'display', 'audio'):
        assert run.transaction_controls(root, group) == [], group

for group in ('all', 'lifecycle', 'quiesce'):
    transaction = [('transaction-fixture', None, (), ())]
    accounting = [('accounting-fixture', None, (), ())]
    with (patch.object(run.transaction, 'controls', return_value=transaction) as t,
          patch.object(run.accounting, 'controls', return_value=accounting) as a):
        assert run.transaction_controls(root, group) == transaction + accounting, group
        t.assert_called_once_with(root)
        a.assert_called_once_with(root)
print('PASS: focused and lifecycle group extraction')
