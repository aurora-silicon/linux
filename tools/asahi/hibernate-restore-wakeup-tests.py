#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify pm_wakeup_pending() ignores wakeups while a hibernation image is loading."""
from pathlib import Path
import argparse
import resource
import subprocess
import sys
import tempfile

# python3 -I, as run-host-tests.py runs it, leaves this directory off sys.path.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import function  # noqa: E402

MUTATIONS = {
    "drop-loading-guard": (
        "pm_wakeup_pending",
        "if (pm_hibernate_is_loading())\n\t\treturn false;",
        "",
    ),
}

parser = argparse.ArgumentParser()
parser.add_argument("--mutation", choices=sorted(MUTATIONS))
args = parser.parse_args()

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
root = Path(__file__).resolve().parents[2]
wakeup_c = (root / "drivers/base/power/wakeup.c").read_text()
hibernate_c = (root / "kernel/power/hibernate.c").read_text()
pm_main_c = (root / "kernel/power/main.c").read_text()

# Verify all hibernation restore entry points set hibernate_loading.
assert "PM_RESTORE_PREPARE" in function(hibernate_c, "software_resume")
assert "hibernate_set_loading(true)" in function(hibernate_c, "hibernate")
assert "hibernate_set_loading(true)" in function(pm_main_c, "pm_notifier_call_chain_robust")
assert "hibernate_set_loading(false)" in function(pm_main_c, "pm_notifier_call_chain")

functions = {
    "__pm_wakeup_pending": function(wakeup_c, "__pm_wakeup_pending"),
    "pm_wakeup_pending": function(wakeup_c, "pm_wakeup_pending"),
}

if args.mutation:
    name, old, new = MUTATIONS[args.mutation]
    assert functions[name].count(old) == 1, args.mutation
    functions[name] = functions[name].replace(old, new, 1)

harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

typedef struct { int v; } atomic_t;
static int atomic_read(const atomic_t *a) { return a->v; }
static void atomic_set(atomic_t *a, int v) { a->v = v; }

static int events_lock;
#define raw_spin_lock_irqsave(lock, flags) do { (void)(lock); (flags) = 0; } while (0)
#define raw_spin_unlock_irqrestore(lock, flags) do { (void)(lock); (void)(flags); } while (0)
#define pm_pr_dbg(...) do {} while (0)

static bool pm_wakeup_held;
static bool events_check_enabled;
static unsigned int saved_count;
static unsigned int fake_cnt;
static unsigned int fake_inpr;
static atomic_t pm_abort_suspend;
static bool fake_hibernate_loading;

static void split_counters(unsigned int *cnt, unsigned int *inpr)
{
	*cnt = fake_cnt;
	*inpr = fake_inpr;
}

static void pm_print_active_wakeup_sources(void) {}

static bool __attribute__((unused)) pm_hibernate_is_loading(void)
{
	return fake_hibernate_loading;
}

__EXTRACTED__

int main(void)
{
	/* Normal sleep: pm_abort_suspend > 0 reports wakeup pending. */
	fake_hibernate_loading = false;
	pm_wakeup_held = false;
	events_check_enabled = false;
	atomic_set(&pm_abort_suspend, 1);
	assert(pm_wakeup_pending());

	/* Hibernation restore: pm_abort_suspend > 0 must NOT abort restore. */
	fake_hibernate_loading = true;
	assert(!pm_wakeup_pending());

	/* Hibernation restore: events_check_enabled counter delta must NOT abort or clear flag. */
	events_check_enabled = true;
	saved_count = 1;
	fake_cnt = 2;
	fake_inpr = 0;
	atomic_set(&pm_abort_suspend, 0);
	assert(!pm_wakeup_pending());
	assert(events_check_enabled);

	/* Once loading finishes, pending wakeups are reported normally again. */
	fake_hibernate_loading = false;
	assert(pm_wakeup_pending());
	assert(!events_check_enabled);

	/* Direct __pm_wakeup_pending(true) (pm_wakeup_hold(false)) still releases hold. */
	pm_wakeup_held = true;
	atomic_set(&pm_abort_suspend, 1);
	assert(__pm_wakeup_pending(true));
	assert(!pm_wakeup_held);

	printf("hibernate-restore-wakeup-tests: all assertions passed\n");
	return 0;
}
"""

code = harness.replace(
    "__EXTRACTED__",
    functions["__pm_wakeup_pending"] + "\n" + functions["pm_wakeup_pending"],
)

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "test.c"
    exe = Path(tmp) / "test"
    src.write_text(code)
    subprocess.run(
        ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)],
        check=True,
    )
    sys.exit(subprocess.run([str(exe)]).returncode)
