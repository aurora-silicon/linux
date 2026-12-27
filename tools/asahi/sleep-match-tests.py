#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise deep sleep's power-domain match and undo across an automatic transition."""

import argparse
import re
import resource
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import function, structure  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=["resample", "lower-idle"])
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    root = Path(__file__).resolve().parents[2]
    source = (root / "drivers/soc/apple/sleep.c").read_text()
    decls = re.findall(
        r"^#define (?:PS_(?:AUTO_ENABLE|ACTUAL|TARGET|FLAGS|BUSY|RESET|UNLATCH|DEV_DISABLE|"
        r"AUTO_STATE|PARENT_MISSING)|T8132_PS_AON_ON_STATE)\s+.*$",
        source, re.M,
    )
    decls.extend(structure(source, name) for name in ("apple_sleep_words", "apple_sleep_ps_keep"))
    match = function(source, "apple_sleep_match")
    if args.mutation == "resample":
        saved = "FIELD_GET(PS_ACTUAL, s->ps_off_saved[i])"
        assert match.count(saved) == 1
        match = match.replace(saved, "sleep_ps_on(s, offset)")

    functions = [function(source, name) for name in (
        "sleep_ps_lower_finish", "sleep_ps_wait_on", "sleep_ps_lower",
        "sleep_ps_raise_start", "sleep_ps_raise_finish", "sleep_ps_raise",
        "sleep_ps_wait_off", "sleep_ps_on", "sleep_ps_find", "sleep_ps_kept", "sleep_ps_restore",
    )]
    undo = function(source, "apple_sleep_match_undo")
    if args.mutation == "lower-idle":
        guard = "if (!actual && (val & PS_AUTO_ENABLE)"
        assert undo.count(guard) == 1
        undo = undo.replace(guard, "if (false && (val & PS_AUTO_ENABLE)")
    functions.extend((match, undo))
    fixture = Path(__file__).with_suffix(".c").read_text()
    code = fixture.replace("/* DECLARATIONS */", "\n".join(decls))
    code = code.replace("/* FUNCTIONS */", "\n".join(functions))
    with tempfile.TemporaryDirectory(prefix="sleep-match-") as tmp:
        c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
        c.write_text(code)
        subprocess.run(
            ["cc", "-std=gnu11", "-Wall", "-Werror", str(c), "-o", str(exe)], check=True
        )
        return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    sys.exit(main())
