#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify T6030 firmware-27 dcpext probes cleanly when deep sleep is unavailable."""
import argparse
from pathlib import Path
import resource
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import function  # noqa: E402

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
ROOT = Path(__file__).resolve().parents[2]


def extract_if_block(source: str, header: str) -> str:
    start = source.index(header)
    opening = source.index("{", start)
    depth, end = 1, opening + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end] + "\n"


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--mutation",
        choices=(
            "drop-has-node",
            "ignore-node-available",
            "drop-eopnotsupp-fallback",
            "swallow-defer",
        ),
    )
    args = parser.parse_args()

    sleep = (ROOT / "drivers/soc/apple/sleep.c").read_text()
    ext272 = (ROOT / "drivers/gpu/drm/apple/dcp-t6030-ext272.inc").read_text()
    dcp = (ROOT / "drivers/gpu/drm/apple/dcp.c").read_text()

    sleep_fns = "\n".join(
        function(sleep, name)
        for name in (
            "apple_sleep_has_mailbox",
            "apple_sleep_has_node",
            "apple_sleep_domain_check",
        )
    )
    ext272_fns = "\n".join(
        function(ext272, name)
        for name in (
            "dcp_ext272_map",
            "dcp_ext272_init_native",
        )
    )
    dcp_block = extract_if_block(
        dcp,
        '\tif (fw_compat == DCP_FIRMWARE_V_27_0 &&\n'
        '\t    of_device_is_compatible(dev->of_node, "apple,t6030-dcpext") &&\n'
        '\t    !dcp->external) {',
    )

    if args.mutation == "drop-has-node":
        old = (
            "if (READ_ONCE(apple_sleep_unavailable) || !apple_sleep_has_mailbox() ||\n"
            "\t\t    !apple_sleep_has_node())"
        )
        assert sleep_fns.count(old) == 1
        sleep_fns = sleep_fns.replace(
            old,
            "if (READ_ONCE(apple_sleep_unavailable) || !apple_sleep_has_mailbox())",
        )
    elif args.mutation == "ignore-node-available":
        old = "if (of_device_is_available(np)) {"
        assert sleep_fns.count(old) == 1
        sleep_fns = sleep_fns.replace(old, "if (true) {")
    elif args.mutation == "drop-eopnotsupp-fallback":
        old = (
            '\t\tif (ret == -EOPNOTSUPP)\n'
            '\t\t\tdev_info(dev, "ext272: deep sleep unavailable, continuing without external S2R\\n");\n'
            '\t\telse if (ret)\n'
            '\t\t\treturn ret;'
        )
        assert dcp_block.count(old) == 1
        dcp_block = dcp_block.replace(old, "\t\tif (ret)\n\t\t\treturn ret;")
    elif args.mutation == "swallow-defer":
        old = "if (ret == -EOPNOTSUPP)"
        assert dcp_block.count(old) == 1
        dcp_block = dcp_block.replace(
            old, "if (ret == -EOPNOTSUPP || ret == -EPROBE_DEFER)"
        )

    fixture = Path(__file__).with_suffix(".c").read_text()
    code = (
        fixture
        .replace("/* ACTUAL_SLEEP_FUNCTIONS */", sleep_fns)
        .replace("/* ACTUAL_EXT272_FUNCTIONS */", ext272_fns)
        .replace("/* ACTUAL_DCP_T6030_BLOCK */", dcp_block)
    )
    with tempfile.TemporaryDirectory(prefix="t6030-dcpext-optional-s2r-") as tmp:
        c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
        c.write_text(code)
        subprocess.run(
            [
                "cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-Wno-unused-parameter",
                str(c), "-o", str(exe),
            ],
            check=True,
        )
        run = subprocess.run([str(exe)])
        return run.returncode


if __name__ == "__main__":
    sys.exit(main())
