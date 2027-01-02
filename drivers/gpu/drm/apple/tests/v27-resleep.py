#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the post-A500 suspend decision with scripted firmware replies on a host."""
import argparse
from pathlib import Path
import os
import subprocess
import tempfile

source = (Path(__file__).resolve().parents[1] / "dcp-v27-sleep.c").read_text()
start = source.index("int dcp_v27_early_suspend(struct apple_dcp *dcp)\n{")
body = source[source.index("\n\tunsigned int busy;", start):source.index("\nundo:", start)]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--mutation", choices=("skip-dark-drain", "skip-restart"))
args = parser.parse_args()

# Change only the extracted driver decision, never the source file.
mutations = {
    "skip-dark-drain": ("if (busy && pm_dark_wake_window()) {", "if (0) {"),
    "skip-restart": ("if (ret || recover) {", "if (ret || (recover && 0)) {"),
}
if args.mutation:
    old, new = mutations[args.mutation]
    assert body.count(old) == 1, args.mutation
    body = body.replace(old, new)

# Skip the hardware-specific preconditions. The DCP is closed and A500 succeeded.
body = body[:body.index("\n\t/*")] + body[body.index("\n\t/* What the firmware sends"):]
test = r"""
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define V27_EARLY_PANEL_CALL_MS 500
#define dev_info(...) ((void)0)
#define dev_warn(...) ((void)0)
#define usleep_range(...) ((void)0)
#define read_poll_timeout(fn, v, cond, ...) ((v) = true, (v) ? 0 : -1)
#define flush_workqueue(...) ((void)0)
#define dcp_v27_early_services_flush(...) ((void)0)
#define dcp_v27_early_step(e, name, result) (result)
#define apple_rtkit_idle(...) (++idles, idle_error)
#define apple_rtkit_poll(...) ((void)0)
#define apple_rtkit_ap_power(...) 0
#define apple_rtkit_wake(...) 0
#define msleep(...) ((void)0)
#define device_set_wakeup_path(...) (++armed)
#define dcp_v27_early_stop(d, e) (++stops, (e)->stopped = true, 0)
#define dcp_v27_early_restart(...) (++restarts)
#define pm_dark_wake_window() dark
static int dark, pending, waits, idles, idle_error, stops, restarts, armed, undos;
static int endpoints(int ms)
{
        if (ms != (waits ? 500 : 250) || ++waits > 2)
                abort();
        return waits <= pending ? 0x27 : 0;
}
#define dcp_v27_early_endpoints_busy(d, ms) endpoints(ms)
static int suspend_panel(void)
{
        struct { int panelav_wq; } panel = {1}, *dcp = &panel;
        struct { bool stopped; } state = {0}, *e = &state;
""" + body + r"""
undo:
        undos++;
        return -EBUSY;
}
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); return 1; } } while (0)
int main(void)
{
        dark = 1;
        pending = 1;
        CHECK(suspend_panel() == -EBUSY);
        CHECK(waits == 2 && stops == 1 && restarts == 1 && !undos && !armed);
        waits = pending = dark = 0;
        CHECK(suspend_panel() == 0 && waits == 1 && armed == 1);
        waits = idles = stops = restarts = armed = 0;
        pending = 2;
        CHECK(suspend_panel() == -EBUSY && waits == 1 && undos == 1);
        waits = 0;
        dark = 1;
        CHECK(suspend_panel() == -EBUSY && waits == 2 && undos == 2);
        CHECK(!idles && !stops && !restarts && !armed);
        waits = 0;
        pending = 1;
        idle_error = -EIO;
        CHECK(suspend_panel() == -EBUSY && idles == 2 && undos == 3);
        CHECK(!stops && !restarts && !armed);
        puts("PASS late reply, next suspend, ordinary refusal, stuck endpoint, idle failure");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    binary = Path(tmp) / "resleep"
    subprocess.run([os.getenv("HOSTCC", "cc"), "-Wall", "-Werror", "-x", "c",
                    "-", "-o", binary], input=test, text=True, check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
