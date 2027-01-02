#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""A crashed PMP turns a deep sleep into a light one, or refuses it when it's too late.

A two-die SoC has one PMP per die: their registrations and sleeps are separate, a crash
of either counts for both.

The crash hook, the veto, its registration, the late suspend callback and the last
check are extracted from pmp-export.c; the sleep driver, the firmware and the
locks are stubs. Each mutation must fail the same checks.
"""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / "drivers/soc/apple/pmp-export.c").read_text()


def function(signature):
    start = SOURCE.index(signature)
    end = SOURCE.index("{", start) + 1
    depth = 1
    while depth:
        depth += (SOURCE[end] == "{") - (SOURCE[end] == "}")
        end += 1
    return SOURCE[start:end] + "\n"


STATE = ("struct notifier_block { int (*notifier_call)(struct notifier_block *, unsigned long, void *); int priority; };\n" +
         "struct apple_pmp_commit_stop { size_t count; };\n" +
         "struct device { int unused; };\n" +
         SOURCE[SOURCE.index("#define APPLE_PMP_MAX"):SOURCE.index("\n", SOURCE.index("#define APPLE_PMP_MAX")) + 1] +
         function("struct apple_pmp_bridge").rstrip() + ";\n" +
         "static struct apple_pmp_bridge pmp_bridges[APPLE_PMP_MAX];\n")

STUBS = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
typedef uint32_t u32;
__STATE__
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define guard(x) (void)
#define scoped_guard(...)
#define dev_warn(dev, ...) ((void)(dev))
#define dev_err(dev, ...) ((void)(dev))
#define dev_info(dev, ...) ((void)(dev))
#define dev_err_probe(dev, e, ...) ((void)(dev), (e))
static int idled, notifiers, veto_ret;
static bool via_firmware = true, managed, stops_coprocs = true, commit_stop = true;
static struct device pmp, pmp1, pmp2;
static int apple_pmp_pm_notify(struct notifier_block *nb, unsigned long a, void *u)
{ (void)nb; (void)a; (void)u; return 0; }
static bool (*vetoes)(struct device *dev);
static int devm_apple_sleep_deep_veto(struct device *d, bool (*v)(struct device *dev))
{ (void)d; if (veto_ret) return veto_ret; vetoes = v; return 0; }
static void register_pm_notifier(struct notifier_block *nb) { assert(nb->notifier_call); notifiers++; }
static void unregister_pm_notifier(struct notifier_block *nb) { (void)nb; notifiers--; }
static bool pmp_crashed;
static int pmp_lock;
static bool pm_suspend_via_firmware(void) { return via_firmware; }
static void apple_pmp_report_wake(struct device *d, bool l) { (void)d; (void)l; }
static void apple_pmp_report_sleep(struct device *d, bool c) { (void)d; (void)c; }
static bool apple_pmp_stop_late(struct device *d) { (void)d; return false; }
static bool apple_sleep_dry_run(void) { return false; }
static bool apple_sleep_commit_stops_coprocs(void) { return stops_coprocs; }
static bool apple_sleep_managed_device_pm(void) { return managed; }
static bool apple_pmp_commit_available(struct apple_pmp_bridge *b) { (void)b; return commit_stop; }
static int apple_pmp_commit_prepare(struct apple_pmp_bridge *b) { (void)b; idled++; return 0; }
static int apple_pmp_sleep(const void *d) { (void)d; idled++; return 0; }
static int apple_pmp_sleep_prepare(const void *d, struct apple_pmp_commit_stop *c)
{ (void)d; (void)c; return 0; }
"""

CHECKS = r"""
int main(void)
{
	struct apple_pmp_bridge *b0 = &pmp_bridges[0], *b1 = &pmp_bridges[1];

	/* No veto, no PMP: the probe fails, and nothing is left registered. */
	veto_ret = -ENOMEM;
	assert(apple_pmp_register(&pmp, &pmp) == -ENOMEM && !b0->data && !b0->dev && !notifiers);
	veto_ret = 0;
	assert(apple_pmp_register(&pmp, &pmp) == 0 && b0->data && b0->dev && notifiers == 1);

	/* Die 1's PMP fails, then registers, without touching die 0's. No SoC has a third. */
	veto_ret = -ENOMEM;
	assert(apple_pmp_register(&pmp1, &pmp1) == -ENOMEM && !b1->dev && b0->data == &pmp);
	veto_ret = 0;
	assert(apple_pmp_register(&pmp1, &pmp1) == 0 && b1->dev == &pmp1 && notifiers == 2);
	assert(apple_pmp_register(&pmp, &pmp) == -EBUSY);
	assert(apple_pmp_register(&pmp2, &pmp2) == -EBUSY && notifiers == 2);

	/* Healthy: deep sleep is allowed, and each PMP idles for it by itself. */
	assert(vetoes && !vetoes(&pmp) && !vetoes(&pmp1));
	assert(apple_pmp_suspend_late(&pmp) == 0 && idled == 1 && b0->asleep && !b1->asleep);
	assert(apple_pmp_suspend_late(&pmp1) == 0 && idled == 2 && b1->asleep);
	b0->asleep = b1->asleep = false;

	/* Die 0's goes away: die 1's still idles, and the slot can be taken again. */
	apple_pmp_unregister(&pmp);
	assert(!b0->data && !b0->dev && b1->data == &pmp1 && notifiers == 1);
	assert(apple_pmp_suspend_late(&pmp1) == 0 && idled == 3 && b1->asleep);
	b1->asleep = false;
	assert(apple_pmp_register(&pmp, &pmp) == 0 && notifiers == 2);
	idled = 0;

	/* Healthy at the last check too. */
	assert(!apple_pmp_commit_check(b0) && !apple_pmp_commit_check(b1));

	/* Crashed in the dark wake: the veto isn't asked again, the late callback refuses. */
	apple_pmp_firmware_crashed();
	/* A crash on either die refuses the final commit for both. */
	assert(apple_pmp_commit_check(b0) == -EIO && apple_pmp_commit_check(b1) == -EIO);
	assert(apple_pmp_suspend_late(&pmp) == -EIO && !idled && !b0->asleep);
	assert(apple_pmp_suspend_late(&pmp1) == -EIO && !idled && !b1->asleep);

	/* Every later deep sleep is vetoed, and the light one in its place goes through. */
	assert(vetoes(&pmp) && vetoes(&pmp) && vetoes(&pmp1));
	via_firmware = false;
	assert(apple_pmp_suspend_late(&pmp) == 0 && !idled);

	/* The M5 Ultra's deep sleep, on suspend-to-idle, is refused too. */
	managed = true;
	stops_coprocs = false;
	assert(apple_pmp_suspend_late(&pmp) == -EIO && !idled);

	/* Healthy, it takes both PMPs, and only with a stop at the commit. */
	pmp_crashed = false;
	commit_stop = false;
	assert(apple_pmp_suspend_late(&pmp) == -EBUSY && !idled && !b0->asleep);
	commit_stop = true;
	assert(apple_pmp_suspend_late(&pmp) == 0 && idled == 1 && b0->asleep);
	assert(apple_pmp_suspend_late(&pmp1) == 0 && idled == 2 && b1->asleep);
	b0->asleep = b1->asleep = false;
	managed = false;
	pmp_crashed = true;

	/* Crashed between its start and the registration: still known. */
	apple_pmp_unregister(&pmp);
	assert(apple_pmp_register(&pmp, &pmp) == 0 && vetoes(&pmp));
	return 0;
}
"""

MUTATIONS = {
    "crash not recorded": ("WRITE_ONCE(pmp_crashed, true)", "(void)0"),
    "veto never given": ("return READ_ONCE(pmp_crashed);", "return false;"),
    "veto always given": ("return READ_ONCE(pmp_crashed);", "return true;"),
    "veto not registered": ("devm_apple_sleep_deep_veto(dev, apple_pmp_vetoes_deep)", "0"),
    "a die's PMP looked up as the other's": ("pmp_bridges[i].data && pmp_bridges[i].dev == dev", "pmp_bridges[i].data"),
    "failed registration left behind": ("b->dev = NULL;", ""),
    "crash forgotten at registration": ("b->data = data;", "b->data = data; pmp_crashed = false;"),
    "last check passes a crash": ("return READ_ONCE(pmp_crashed) ? -EIO : 0", "return 0"),
    "last check refuses a healthy PMP": ("return READ_ONCE(pmp_crashed) ? -EIO : 0", "return -EIO"),
    "late callback doesn't check": ("if (READ_ONCE(pmp_crashed))", "if (0)"),
    "light sleep refused too": ("if (!pm_suspend_via_firmware() && !managed)\n\t\treturn 0;", ""),
    "PMP left running in the M5 Ultra's deep sleep": ("if (!pm_suspend_via_firmware() && !managed)", "if (!pm_suspend_via_firmware())"),
    "PMP idled early in the M5 Ultra's deep sleep": ("(managed || apple_sleep_commit_stops_coprocs())", "apple_sleep_commit_stops_coprocs()"),
}


def passes(code, tmp):
    (tmp / "t.c").write_text(STUBS.replace("__STATE__", STATE) + code + CHECKS)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused",
                    "-fsanitize=address,undefined", "-o", tmp / "t", tmp / "t.c"], check=True)
    return subprocess.run([tmp / "t"], capture_output=True).returncode == 0


def main():
    code = (function("static struct apple_pmp_bridge *apple_pmp_bridge_of(") +
            function("static void apple_pmp_bridge_put(") +
            function("void apple_pmp_firmware_crashed(") +
            function("static bool apple_pmp_vetoes_deep(") +
            function("static int apple_pmp_commit_check(") +
            function("int apple_pmp_register(") +
            function("void apple_pmp_unregister(") +
            function("static int apple_pmp_suspend_late("))
    with tempfile.TemporaryDirectory(prefix="pmp-crashed-") as directory:
        tmp = Path(directory)
        assert passes(code, tmp), "production code fails its checks"
        for name, (old, new) in MUTATIONS.items():
            assert code.count(old) == 1, f"{name}: {old!r} found {code.count(old)} times"
            assert not passes(code.replace(old, new), tmp), f"not caught: {name}"
    print(f"ok: 1 production run, {len(MUTATIONS)} mutations caught")


if __name__ == "__main__":
    main()
