#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the G15 retire trailing-poll loop from poll.rs against scripted receipts on the host."""
import os
from pathlib import Path
import subprocess
import tempfile

G15 = Path(__file__).resolve().parents[6] / "drivers/gpu/drm/asahi/g15"


def item(text, marker):
    start = text.index(marker)
    depth = 0
    for end in range(text.index("{", start), len(text)):
        depth += (text[end] == "{") - (text[end] == "}")
        if not depth:
            return text[start:end + 1]
    raise ValueError(marker)


def main():
    here = Path(__file__).resolve().parent
    retire = item((G15 / "poll.rs").read_text(), "pub(crate) fn retire(")
    fixture = (here / "retire_tail_fixture.rs").read_text().replace("/* retire */", retire)
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "retire.rs"
        path.write_text(fixture)
        exe = path.with_suffix("")
        subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                        str(path), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
