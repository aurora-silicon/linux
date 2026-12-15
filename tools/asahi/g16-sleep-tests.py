#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Execute the G16 sleep completion paths with mocked firmware and power operations."""

import argparse
from pathlib import Path
import subprocess


def function(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--mutation", choices=("hold-refused", "skip-refused-sram"))
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[2]
    source = (root / "drivers/gpu/drm/asahi/g16/sleep.rs").read_text()
    mutations = {
        "hold-refused": ("!woken && !held &&", "!woken &&"),
        "skip-refused-sram": ("(woken || held)", "woken"),
    }
    if args.mutation:
        old, new = mutations[args.mutation]
        assert old in source, "mutation target missing"
        source = source.replace(old, new, 1)
    fixture = Path(__file__).with_name("g16-sleep-fixture.rs").read_text()
    gpu = "\n".join(function(source, sig) for sig in (
        "fn sleep_complete(&self)", "fn sleep_dark_finish(&self)",
    ))
    up = function(source, "fn sleep_up(self:")
    args.out.mkdir(parents=True, exist_ok=True)
    entry = args.out / "sleep.rs"
    entry.write_text(fixture + f"\nimpl Gpu {{ {gpu} }}\nimpl Shared {{ {up} }}\n")
    binary = args.out.resolve() / "sleep-tests"
    subprocess.run(["rustc", "--test", "--edition=2021", str(entry), "-o", str(binary)],
                   check=True)
    return subprocess.run([str(binary)], check=False).returncode


if __name__ == "__main__":
    raise SystemExit(main())
