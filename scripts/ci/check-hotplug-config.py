#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""CI gate: fail when a kernel config drops an agreed hot-pluggable driver.

Usage:
    check-hotplug-config.py <manifest> <resolved-.config> [--kernel-version 7.3|7.4]

The manifest uses standard Kconfig syntax:
    CONFIG_FOO=m                    # required as a loadable module (not =y, not =n)
    CONFIG_BAR=y                    # required enabled (menu enabler or sub-feature bool)
    # CONFIG_USB_KBD is not set     # forbidden (must remain disabled)

Optional inline version filter in a trailing comment:
    CONFIG_NINTENDO_SWITCH2_USB=m  # only: 7.4
    CONFIG_HID_KYSONA=m            # only: 7.3

If --kernel-version is omitted, it is detected from the "# Linux/<arch> X.Y"
header of <resolved-.config>.
"""

import argparse
import re
import sys
from pathlib import Path


def detect_kernel_version(config_text: str) -> str | None:
    m = re.search(r"^# Linux/\S+\s+(\d+\.\d+)", config_text, re.M)
    return m.group(1) if m else None


def load_config(path: Path) -> tuple[dict[str, str], str | None]:
    text = path.read_text(encoding="utf-8", errors="replace")
    values: dict[str, str] = {}
    for line in text.splitlines():
        if m := re.match(r"^(CONFIG_[A-Za-z0-9_]+)=(.+)$", line):
            values[m.group(1)] = m.group(2).strip()
        elif m := re.match(r"^# (CONFIG_[A-Za-z0-9_]+) is not set$", line):
            values[m.group(1)] = "n"
    return values, detect_kernel_version(text)


def load_manifest(path: Path, kver: str | None) -> dict[str, str]:
    wanted: dict[str, str] = {}
    for lineno, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        # Check optional version filter in trailing comment: "# only: 7.4"
        only_ver = None
        if vm := re.search(r"#\s*only:\s*([0-9]+\.[0-9]+)\b", raw):
            only_ver = vm.group(1)

        if only_ver and kver and only_ver != kver:
            continue

        # Strip trailing comments from assignment lines
        if m := re.match(r"^(CONFIG_[A-Za-z0-9_]+)=([^\s#]+)", raw.strip()):
            wanted[m.group(1)] = m.group(2)
        elif m := re.match(r"^#\s*(CONFIG_[A-Za-z0-9_]+)\s+is not set\b", raw.strip()):
            wanted[m.group(1)] = "n"
        elif raw.strip() and not raw.strip().startswith("#"):
            raise ValueError(f"{path}:{lineno}: unparseable manifest line: {raw!r}")
    return wanted


def check(manifest_path: Path, config_path: Path, kver: str | None = None,
          allow_builtin: bool = False) -> list[str]:
    actual, detected = load_config(config_path)
    effective_ver = kver or detected
    wanted = load_manifest(manifest_path, effective_ver)
    errors: list[str] = []

    for sym, want in wanted.items():
        got = actual.get(sym, "n")
        if want == "m":
            if got == "m":
                continue
            if got == "y" and allow_builtin:
                continue
            if got == "y":
                errors.append(f"{sym}: wanted =m (must stay modular), got =y (built-in)")
            else:
                errors.append(f"{sym}: wanted =m, got {got}")
        elif want == "y":
            if got != "y":
                errors.append(f"{sym}: wanted =y, got {got}")
        elif want == "n":
            if got != "n":
                errors.append(f"{sym}: forbidden (must be off), got ={got}")
        else:
            if got != want:
                errors.append(f"{sym}: wanted {want}, got {got}")
    return errors


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=Path, help="Hotplug Kconfig manifest file")
    parser.add_argument("config", type=Path, help="Resolved kernel .config to check")
    parser.add_argument("--kernel-version", default=None,
                        help="Override kernel major.minor version (e.g. 7.3 or 7.4)")
    parser.add_argument("--allow-builtin", action="store_true",
                        help="Allow =y when manifest requests =m")
    args = parser.parse_args(argv)

    try:
        errors = check(args.manifest, args.config, args.kernel_version, args.allow_builtin)
    except (OSError, ValueError) as exc:
        print(f"::error::{exc}", file=sys.stderr)
        return 2

    if errors:
        print(f"::error::Hotplug kernel config check failed ({len(errors)} mismatch(es)):",
              file=sys.stderr)
        for line in errors:
            print(f"  {line}", file=sys.stderr)
        return 1

    actual, detected = load_config(args.config)
    ver = args.kernel_version or detected or "unknown"
    wanted = load_manifest(args.manifest, args.kernel_version or detected)
    print(f"OK: all {len(wanted)} hotplug config entries verified for Linux {ver} ({args.config.name})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
