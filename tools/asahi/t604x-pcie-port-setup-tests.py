#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and run the T604x PCIe port setup's save and restore against a register model."""
import argparse
from pathlib import Path
import re
import resource
import subprocess
import sys
import tempfile

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from pcie_apple_source import pcie_source  # noqa: E402
from sleep_test_utils import function  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
PCIE = "pcie-apple"
SLEEP = "drivers/soc/apple/sleep.c"
T6040 = "drivers/soc/apple/sleep-t6040.h"
TUNABLE = "drivers/soc/apple/tunable.c"

RESTORE = "\t\tint ret = apple_pcie_s2r_restore_rc(port);\n"
WORDS = "\t\t\twritel(s->gp_words_saved[i][w], port + t6040_gp_port_words[w]);\n"
MUTATIONS = {
    "skip-restore": (PCIE, RESTORE, "\t\tint ret = 0;\n"),
    "ignore-busy": (PCIE, "!(val & PORT_LINKSTS_BUSY), 100, NEO_RC_POLL_US);\n\tif (ret)\n",
                    "!(val & PORT_LINKSTS_BUSY), 100, NEO_RC_POLL_US);\n\tif (0)\n"),
    "accept-missing-table": (PCIE, "\t\tif (!port->sleep_tables[i])\n\t\t\treturn;\n", ""),
    "leave-writes-open": (PCIE, "\trmw_clear(NEO_DBI_RO_WR_EN, dbi + NEO_DBI_RO_WR);\n}\n\n/*", "}\n\n/*"),
    "drop-port-table": (PCIE, "\tapple_tunable_apply(port->base, port->sleep_tables[0]);\n"
                        "\tapple_pcie_t8132_port_limits(port);\n",
                        "\tapple_pcie_t8132_port_limits(port);\n"),
    "drop-port-words": (T6040, WORDS, "\t\t\t;\n"),
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = parser.parse_args()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    src = {name: (ROOT / name).read_text() for name in (SLEEP, T6040, TUNABLE)}
    src[PCIE] = pcie_source()
    if args.mutation:
        name, old, new = MUTATIONS[args.mutation]
        assert src[name].count(old) == 1, f"mutation target {args.mutation} not found"
        src[name] = src[name].replace(old, new)

    pcie, t6040 = src[PCIE], src[T6040]
    defines = re.findall(r"^#define +(?:PORT|NEO_DBI|NEO_RC|PHY_LANE)_\w+\t.*$", pcie, re.M)
    defines += re.findall(r"^#define APCIE_(?:PORT|PHY)_\w+\t.*$", src[SLEEP] + t6040, re.M)
    words = re.search(r"^static const u16 t6040_gp_port_words\[\].*?^\};", t6040, re.M | re.S)
    assert words, "no port word table"
    actual = [function(src[TUNABLE], "apple_tunable_apply")]
    actual += [
        function(pcie, name)
        for name in (
            "apple_pcie_t8132_dbi",
            "apple_pcie_t8132_port_limits",
            "apple_pcie_s2r_keep_rc_setup",
            "apple_pcie_table_holds",
            "apple_pcie_s2r_restore_rc",
            "apple_pcie_hib_radio_usable",
            "apple_pcie_hib_port_start",
        )
    ]
    actual += [
        function(t6040, name)
        for name in (
            "t6040_gp_port_active",
            "t6040_gp_port_expect_ready",
            "t6040_gp_port_stop",
            "t6040_gp_pcie_clk",
        )
    ]

    code = Path(__file__).with_suffix(".c").read_text()
    code = code.replace("/* ACTUAL_DEFINES */", "\n".join(defines))
    code = code.replace("/* ACTUAL_WORDS */", words.group())
    code = code.replace("/* ACTUAL_FUNCTIONS */", "\n".join(actual))
    with tempfile.TemporaryDirectory(prefix="t604x-pcie-") as tmp:
        c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
        c.write_text(code)
        flags = ["-Wno-unused-function", "-Wno-unused-variable"] if args.mutation else []
        subprocess.run(
            ["cc", "-std=gnu11", "-Wall", "-Werror", *flags, str(c), "-o", str(exe)], check=True
        )
        # The failed assertion is the result; a traceback here would read as a broken test.
        sys.exit(1 if subprocess.run([str(exe)]).returncode else 0)


if __name__ == "__main__":
    main()
