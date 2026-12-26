#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Check that G15 SUBMIT validation walks a shared compute attachment list once.

The validator of command.rs is compiled twice on the host: as is, and with the compute
list checked on every command (the previous behaviour). Both must accept and refuse the
same streams, and produce the same commands.
"""
import os
from pathlib import Path
import subprocess
import tempfile

G15 = Path(__file__).resolve().parents[6] / "drivers/gpu/drm/asahi/g15"
ONCE = "let unchecked: &[_] = if compute_checked { &[] } else { &compute };"
EVERY = "let unchecked: &[_] = &compute;"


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
    command = (G15 / "command.rs").read_text()
    markers = ("pub(crate) struct RenderCommand {", "pub(crate) struct ComputeCommand {",
               "pub(crate) enum Command {", "pub(crate) struct Submission {",
               "pub(crate) struct Context<'a> {", "struct CheckedContext<'a, 'b> {",
               "pub(crate) struct Prepared<'a> {", "fn check_attachments(", "fn copy_list(",
               "fn helper_is_empty(", "fn check_compute(", "impl Prepared<'_> {")
    items = "\n".join(item(command, marker) for marker in markers)
    assert items.count(ONCE) == 1
    fixture = (here / "attach_once_fixture.rs").read_text()
    fixture = fixture.replace("/* new */", items).replace("/* old */", items.replace(ONCE, EVERY))
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "attach.rs"
        path.write_text(fixture)
        exe = path.with_suffix("")
        subprocess.run([os.environ.get("HOSTRUSTC", "rustc"), "--edition=2021", "--test",
                        str(path), "-o", str(exe)], check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
