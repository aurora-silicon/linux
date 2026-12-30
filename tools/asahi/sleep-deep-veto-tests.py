#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Build and run a deep sleep that a driver vetoes before it starts: "mem" goes to s2idle."""
from pathlib import Path
import argparse
import re
import resource
import subprocess
import sys
import tempfile

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import function, structure  # noqa: E402

MUTATIONS = {
    # The PM core takes deep sleep whatever the platform says.
    "core-ignores-veto": ("pm_suspend", "state = PM_SUSPEND_TO_IDLE;", ";"),
    # Only the sleep driver's own check counts, no driver's veto.
    "drivers-ignored": ("apple_sleep_driver_vetoes_deep", "veto->vetoes(veto->dev)", "false"),
    # Lost S2R mailbox after cold hibernate restore is not vetoed before .begin.
    "mbox-lost-ignored": ("apple_sleep_deep_vetoed", "READ_ONCE(s->mbox_lost)", "false"),
    # SoCs that require apple_sep skip the pre-freeze deep veto while unbound.
    "enclave-missing-ignored": ("sleep_enclave_missing_for", "!bound", "false"),
    # An internal panel that was not handed over goes dark in a deep sleep all the same.
    "panel-ignored": ("sleep_panel_refuses", "apple_sleep_panel_not_handed_over()", "false"),
    # An unbound running must_stop coprocessor is not vetoed before tasks freeze.
    "unbound-coproc-ignored": ("apple_sleep_deep_vetoed", "sleep_gate_unbound_running(s)", "NULL"),
    # Cold hibernation restore leaves stale enclave_bound set until async rebind.
    "cold-restore-keeps-enclave": ("sep_pm_notify", "apple_sleep_enclave_bound(false);", ";"),
    # A restore over a kernel whose buffers the enclave holds.
    "restore-over-enclave": ("sep_pm_notify", "return notifier_from_errno(-EBUSY);", "return NOTIFY_OK;"),
    "restore-over-unloaded": (
        "aura_hibernate_pm_notify",
        "return notifier_from_errno(-EBUSY);",
        "return NOTIFY_OK;",
    ),
    # A stale resume= device never clears pm_hibernate_resume_pending(); blocking
    # on it would strand apple_sep for the whole boot.
    "claim-blocked-while-pending": (
        "aura_hibernate_claim_sep",
        "if (pm_hibernate_is_loading())",
        "if (pm_hibernate_is_loading() || pm_hibernate_resume_pending())",
    ),
    "claim-while-loading": (
        "aura_hibernate_claim_sep",
        "pm_hibernate_is_loading()",
        "(0 && pm_hibernate_is_loading())",
    ),
    # The driver failed to bind after its DART was taken over.
    "claim-not-recorded": ("aura_hibernate_claim_sep", "WRITE_ONCE(aura_sep_claimed, true);", ";"),
    "restore-over-claimed": ("aura_hibernate_pm_notify", "READ_ONCE(aura_sep_claimed)", "false"),
    # An image the next boot will refuse to restore.
    "hibernate-keystore-only": ("sep_pm_notify", "if (sep_keystore_only())", "if (0 && sep_keystore_only())"),
    # An enclave that no longer answers is told to sleep all the same.
    "enclave-silent-ignored": ("sep_pm_deep_vetoed", "sep_pm_silent()", "false"),
    # A failed M1 PMP recovery is known before tasks freeze.
    "pmp-error-ignored": ("t8103_pmp_sleep_error", "READ_ONCE(p->error)", "0"),
    "pmp-stopped-ignored": ("t8103_pmp_sleep_error", "? 0 : -EIO", "? 0 : 0"),
    # A port whose PCIe functions can't be removed doesn't say so.
    "acio-silent": ("apple_cio_deep_vetoed", "return ret;", "return false;"),
}

parser = argparse.ArgumentParser()
parser.add_argument("--mutation", choices=sorted(MUTATIONS))
args = parser.parse_args()

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
root = Path(__file__).resolve().parents[2]
sleep = (root / "drivers/soc/apple/sleep.c").read_text()
pm_shim = (root / "drivers/soc/apple/pm_shim.c").read_text()
pmp = (root / "drivers/soc/apple/pmp-t8103.c").read_text()
core = (root / "kernel/power/suspend.c").read_text()
acio = (root / "drivers/thunderbolt/apple.c").read_text()

functions = {name: function(core, name) for name in
             ("suspend_set_managed_mem", "enter_managed_mem", "pm_suspend")}
functions |= {
    name: function(sleep, name)
    for name in (
        "sleep_apcie_ports_orphaned",
        "apple_sleep_apcie_ports_owned",
        "sleep_enclave_missing_for",
        "sleep_enclave_missing",
        "apple_sleep_enclave_bound",
        "apple_sleep_deep_veto_drop",
        "devm_apple_sleep_deep_veto",
        "apple_sleep_driver_vetoes_deep",
        "sleep_panel_refuses",
        "apple_sleep_deep_vetoed",
    )
}
functions |= {
    name: function(pm_shim, name)
    for name in (
        "sep_pm_notify",
        "sep_pm_register",
        "sep_pm_unregister",
        "sep_pm_deep_vetoed",
        "sep_pm_veto_register",
        "sep_pm_veto_unregister",
    )
}
aura = (root / "drivers/soc/apple/aura-hibernate.c").read_text()
for name in ("aura_hibernate_pm_notify", "aura_hibernate_claim_sep"):
    functions[name] = function(aura, name)
functions["apple_cio_deep_vetoed"] = function(acio, "apple_cio_deep_vetoed")
for name in ("t8103_pmp_sleep_error", "t8103_pmp_deep_vetoed"):
    functions[name] = function(pmp, name)

assert "devm_apple_sleep_deep_veto(dev, t8103_pmp_deep_vetoed)" in function(pmp, "t8103_pmp_probe")

if args.mutation:
    name, old, new = MUTATIONS[args.mutation]
    assert functions[name].count(old) == 1, args.mutation
    functions[name] = functions[name].replace(old, new)

# The module claims the enclave before it enables the DART, and cannot be built
# into a kernel with hibernation enabled.
sep = (root / "drivers/soc/apple/sep.rs").read_text()
init = sep[sep.index("impl kernel::InPlaceModule for SepModule") :]
assert 0 < init.index("pm::claim()?;") < init.index("dt::enable_sep_and_dart(")
assert "aura_hibernate_claim_sep()" in function(pm_shim, "sep_pm_claim")
kconfig = (root / "drivers/soc/apple/Kconfig").read_text()
sep_kconfig = kconfig[kconfig.index("config APPLE_SEP\n") : kconfig.index("config APPLE_SEP_KUNIT_TEST\n")]
assert "depends on m || !HIBERNATION" in sep_kconfig

# Both of the sleep driver's tables answer the PM core.
for table in ("apple_sleep_ops", "apple_sleep_early_ops"):
    body = re.search(
        r"^static const struct platform_suspend_ops " + table + r" = \{(.*?)^\};",
        sleep,
        re.M | re.S,
    )
    assert body and ".deep_vetoed = apple_sleep_deep_vetoed," in body[1], table

# The M4 Max has a table of its own, which asks the same drivers.
t6041 = (root / "drivers/soc/apple/t6041-sleep.c").read_text()
body = re.search(
    r"^static const struct platform_suspend_ops t6041_sleep_ops = \{(.*?)^\};", t6041, re.M | re.S
)
assert body and ".deep_vetoed = t6041_sleep_deep_vetoed," in body[1], "t6041_sleep_ops"
assert "return apple_sleep_driver_vetoes_deep(" in function(t6041, "t6041_sleep_deep_vetoed")
# It asks for the panel too, and again for a sleep that doesn't go through pm_suspend().
for name in ("t6041_sleep_deep_vetoed", "t6041_sleep_begin"):
    assert "if (apple_sleep_panel_not_handed_over()) {" in function(t6041, name), name

# Only a port that a deep sleep takes down, and whose own driver stops it, asks.
assert re.search(
    r"if \(acio->hw->sleep_removes_domains && !acio->hw->strict_power_cycle\) \{\s*"
    r"ret = devm_apple_sleep_deep_veto\(dev, apple_cio_deep_vetoed\);",
    function(acio, "apple_cio_probe"),
)

# These SoCs require apple_sep for deep sleep.
for soc in ("t6040", "t8103"):
    desc = re.search(
        r"^static const struct apple_sleep_soc " + soc + r"_sleep_soc = \{(.*?)^\};",
        (root / f"drivers/soc/apple/sleep-{soc}.h").read_text(),
        re.M | re.S,
    )
    assert desc and ".require_enclave = true," in desc[1], soc + "_sleep_soc"

fixture = Path(__file__).with_suffix(".c").read_text()
actual = structure(sleep, "apple_sleep_deep_veto") + "".join(functions.values())
with tempfile.TemporaryDirectory(prefix="sleep-deep-veto-") as tmp:
    c, exe = Path(tmp) / "test.c", Path(tmp) / "test"
    c.write_text(fixture.replace("/* ACTUAL_FUNCTIONS */", actual))
    subprocess.run(
        ["cc", "-std=gnu11", "-Wall", "-Werror", str(c), "-o", str(exe)],
        check=True,
    )
    # A failed check prints its line; the exit status says it failed.
    sys.exit(1 if subprocess.run([str(exe)]).returncode else 0)
