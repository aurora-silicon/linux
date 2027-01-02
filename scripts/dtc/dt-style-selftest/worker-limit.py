#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the multi-file planner without creating excess workers."""
from contextlib import redirect_stderr
from io import StringIO
import os
from pathlib import Path
import runpy
import sys
import tempfile
from unittest.mock import patch

main = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'dt-check-style'))['main']

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    files = [root / name for name in ('good.dts', 'bad.dts')]
    files[0].write_text('/dts-v1/;\n\n/ {\n};\n')
    files[1].write_text('/dts-v1/;  \n\n/ {\n};\n')

    def check(args, parallelism, want_workers):
        output = StringIO()
        with (patch.object(sys, 'argv', ['dt-check-style', *args, *map(str, files)]),
              patch.dict(os.environ, PARALLELISM=str(parallelism)),
              patch('concurrent.futures.ProcessPoolExecutor') as pool,
              redirect_stderr(output)):
            pool.return_value.__enter__.return_value.map.side_effect = (
                lambda fn, work, **kw: map(fn, work))
            status = main()
        if want_workers == 1:
            pool.assert_not_called()
        else:
            pool.assert_called_once_with(max_workers=want_workers)
        return status, output.getvalue()

    serial = check(['-j', '1'], 32, 1)
    assert serial[0] == 1 and 'trailing whitespace' in serial[1], serial
    for args, limit, expected in ((['-j', '8'], 32, 2),
                                  ([], 32, 2), ([], 2, 2),
                                  ([], 1, 1), ([], 0, 1), ([], -1, 1)):
        assert check(args, limit, expected) == serial, (args, limit)
