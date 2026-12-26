#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and run the T8132 APCIe ports' deep-sleep recovery against a register model."""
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

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
root = Path(__file__).resolve().parents[2]
src = pcie_source()

table = re.search(
    r"^const struct apple_pcie_reset_reg apple_pcie_t8132_port_regs.*?^\};",
    src,
    re.M | re.S,
)
assert table, "no T8132 port reset table"
define = re.search(r"^#define T8132_LINK_UP_US.*$", src, re.M)
assert define, "no link-up timeout"
actual = [table.group(), define.group()] + [
    function(src, name)
    for name in (
        "apple_pcie_t8132_link_failed",
        "apple_port_irq_mask",
        "apple_port_irq_unmask",
        "hwirq_is_intx",
        "apple_port_irq_ack",
        "apple_pcie_disable_device",
        "apple_pcie_t8132_port_lost",
        "apple_pcie_t8132_dbi",
        "apple_pcie_t8132_suspend_noirq",
        "apple_pcie_t8132_port_clock",
        "apple_pcie_t8132_port_limits",
        "apple_pcie_t8132_port_routes",
        "apple_pcie_t8132_port_restore_begin",
        "apple_pcie_t8132_port_failed",
        "apple_pcie_t8132_resume_noirq",
    )
]

sleep = (root / "drivers/soc/apple/sleep.c").read_text()
actual[:0] = [
    function(sleep, name)
    for name in (
        "apple_sleep_apcie_raise_failed",
        "sleep_apcie_ports_mark_down",
        "sleep_apcie_port_stop_once",
    )
]

# The wake's hook: in the host's resume, outside the adopted-link hosts' block.
resume = function(src, "apple_pcie_resume_noirq")
hook = resume.index("\tif (pcie->t8132_sleep_down)\n\t\treturn apple_pcie_t8132_resume_noirq(pcie);")
assert hook < resume.index("\tif (pcie->hw->adopt_link) {"), "resume hook out of reach"
suspend = function(src, "apple_pcie_suspend_noirq")
assert "\n\tif (pcie->t8132_sleep && pm_suspend_via_firmware())\n" in suspend

fixture = Path(__file__).with_suffix(".c").read_text()
gpio = (root / "drivers/pinctrl/pinctrl-apple-gpio.c").read_text()
pins = re.findall(r"^#define PIN_.*$", sleep, re.M)
pins.extend(function(sleep, name) for name in (
    "sleep_apcie_perst_index", "apple_sleep_apcie_owns_perst", "apple_sleep_restore_pins",
))
pins.append(function(gpio, "apple_gpio_pinctrl_resume_noirq"))
fixture = fixture.replace("/* PIN_FUNCTIONS */", "\n".join(pins))
with tempfile.TemporaryDirectory(prefix="t8132-apcie-") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(fixture.replace("/* ACTUAL_FUNCTIONS */", "\n".join(actual)))
    subprocess.run(
        ["cc", "-std=gnu11", "-Wall", "-Werror", str(c), "-o", str(exe)],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
