#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the native Centauri deep-sleep suspend with a mocked transport and AWDL.

Checks that a refused deep sleep leaves an active AWDL session alone, and that
AWDL is restarted when the sleep fails after it was stopped. It does not check
firmware sleep semantics. No kernel build or hardware is needed.
"""
import argparse
import os
from pathlib import Path
import re
import resource
import shlex
import signal
import subprocess
import tempfile


def block(source, name):
    match = re.search(r"^(?:static )?(?:int|void|bool) " + re.escape(name) + r"\(", source, re.M)
    if not match:
        raise RuntimeError(f"Production function {name} missing")
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[match.start():end]


PRELUDE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>

/* Linux's errno; macOS's <errno.h> has no EREMOTEIO. */
#ifndef EREMOTEIO
#define EREMOTEIO 121
#endif

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define lockdep_assert_held(l) assert(*(l))

struct device { int unused; };
struct pci_dev { struct device dev; };
struct net_device { int unused; };
struct centauri_awdl { int unused; };

struct centauri_alpha { unsigned char *bar; };

enum centauri_wowlan_trigger {
	CEN_WOWLAN_NONE,
	CEN_WOWLAN_DISCONNECT,
	CEN_WOWLAN_ANY,
};

struct centauri_wifi {
	int lock, fwlog_lock;
	bool transport_paused, connected, connecting, disconnect_pending, disconnect_event, stopping;
	bool pm_failed, configured, connect_abort;
	bool wowlan_armed, wowlan_sleep;
	enum centauri_wowlan_trigger wowlan_armed_trigger, wowlan_sleep_trigger;
	void *scan_request;
	bool host_sleep_sent, transport_sleep_sent;
	struct centauri_alpha a;
	struct net_device *netdev;
	int scan_work, connect_work, link_work, ps_work, ps_pending;
	struct { unsigned long last_unicast; } ps_rx, ps_tx;
	struct centauri_awdl *awdl;
};

struct centauri {
	struct centauri_wifi *wifi;
	struct pci_dev *pdev;
};

static struct pci_dev pdev;
static struct net_device netdev;
static struct centauri_awdl awdl;
static struct centauri_wifi wifi;
static struct centauri control = { .wifi = &wifi, .pdev = &pdev };
static unsigned int awdl_suspends, awdl_resumes, host_power_calls, resumes;
static unsigned int scan_cancels, recoveries, radio_wakes;
static unsigned int ps_cancels, ps_restarts;
static int host_power_ret, resume_ret;
static unsigned int connect_cancels;
/* Whether the transport was paused before AWDL was told to stop. */
static bool paused_for_awdl;
static bool deep = true, busy_while_awdl_stops, scan_sticks, can_restart = true;
/* Alpha's stage registers at BAR + 8 and + 0xc: 2 is the running stage. */
static unsigned int bar_words[4];

#define readl(p) (*(volatile unsigned int *)(p))

static bool pm_suspend_via_firmware(void) { return deep; }
static void mutex_lock(int *lock) { assert(!*lock); *lock = 1; }
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
static void netif_tx_disable(struct net_device *n) { (void)n; }
static void cancel_work_sync(int *w) { (void)w; assert(!wifi.lock); }
static void cancel_delayed_work_sync(int *w)
{
	assert(!wifi.lock);
	if (w == &wifi.ps_work)
		ps_cancels++;
}
static void atomic_set(int *v, int value) { *v = value; }
static void dev_err(struct device *d, const char *fmt, ...) { (void)d; (void)fmt; }

#define APPLE_SLEEP_RADIO_WAKE_WIFI 1
static void apple_sleep_radio_wake_set(unsigned int mask, bool armed)
{
	assert(mask == APPLE_SLEEP_RADIO_WAKE_WIFI && armed && !wifi.lock);
	radio_wakes++;
}

static void cancel_scan(struct centauri_wifi *w)
{
	assert(w == &wifi && !wifi.lock);
	scan_cancels++;
	if (!scan_sticks)
		w->scan_request = NULL;
}

/* Alpha's works have ended by then, and the join's result is still owed to cfg80211. */
static void cancel_connect_locked(struct centauri_wifi *w)
{
	assert(w == &wifi && w->lock && w->connect_abort);
	connect_cancels++;
	w->connecting = false;
}

/* The command ring is never full here. */
static bool centauri_wifi_stalled(struct centauri *c)
{
	return c->wifi->pm_failed || readl(c->wifi->a.bar + 8) != 2;
}

static bool centauri_can_restart(struct centauri *c)
{
	assert(c == &control);
	return can_restart;
}

static void centauri_recovery_request(struct centauri *c, const char *why)
{
	assert(c == &control && why && !wifi.lock);
	recoveries++;
}

static void centauri_awdl_suspend(struct centauri_awdl *a)
{
	assert(a == &awdl);
	/* Takes the Wi-Fi lock itself. */
	assert(!wifi.lock);
	awdl_suspends++;
	paused_for_awdl = wifi.transport_paused;
	if (busy_while_awdl_stops)
		wifi.connecting = true;
}

static void centauri_awdl_resume(struct centauri_awdl *a)
{
	assert(a == &awdl);
	assert(!wifi.lock);
	awdl_resumes++;
}

/* Puts ps_work back; AWDL is up again by then. */
static void ps_restart(struct centauri_wifi *w)
{
	assert(w == &wifi && !wifi.lock && ps_cancels == 1 && awdl_resumes == 1);
	ps_restarts++;
}

static void data_tx_reset(struct centauri_wifi *w)
{
	assert(w == &wifi && w->lock);
}

static int alpha_host_power(struct centauri_wifi *w, bool asleep, bool *posted)
{
	assert(w->lock && asleep && posted);
	host_power_calls++;
	*posted = true;
	return host_power_ret;
}

static int alpha_transport_state(struct centauri_wifi *w, bool asleep, bool *posted)
{
	assert(w->lock && asleep && posted);
	*posted = true;
	return 0;
}

static int alpha_resume_locked(struct centauri_wifi *w)
{
	assert(w->lock);
	resumes++;
	if (resume_ret)
		return resume_ret;
	w->transport_paused = false;
	return 0;
}
'''

TESTS = r'''
static void reset(void)
{
	bar_words[2] = bar_words[3] = 2;
	wifi = (struct centauri_wifi){ .netdev = &netdev, .awdl = &awdl, .configured = true,
				       .a.bar = (unsigned char *)bar_words };
	awdl_suspends = awdl_resumes = host_power_calls = resumes = 0;
	scan_cancels = recoveries = radio_wakes = 0;
	ps_cancels = ps_restarts = connect_cancels = 0;
	host_power_ret = resume_ret = 0;
	deep = can_restart = true;
	busy_while_awdl_stops = scan_sticks = false;
}

int main(void)
{
	/* Associated station: refused, and AWDL is never stopped. */
	reset();
	wifi.connected = true;
	assert(centauri_wifi_suspend(&control) == -EBUSY);
	assert(awdl_suspends == 0 && awdl_resumes == 0 && host_power_calls == 0);
	assert(!wifi.transport_paused && !wifi.lock);

	/* Every refusal reason keeps AWDL running. */
	reset();
	wifi.disconnect_pending = true;
	assert(centauri_wifi_suspend(&control) == -EBUSY);
	assert(awdl_suspends == 0 && awdl_resumes == 0);
	reset();
	wifi.pm_failed = true;
	assert(centauri_wifi_suspend(&control) == -EBUSY);
	assert(awdl_suspends == 0 && awdl_resumes == 0);

	/* A scan in flight is cancelled, and the sleep goes ahead. */
	reset();
	wifi.scan_request = &wifi;
	assert(centauri_wifi_suspend(&control) == 0);
	assert(scan_cancels == 1 && awdl_suspends == 1 && awdl_resumes == 0);
	assert(wifi.transport_paused && !wifi.lock);

	/* A scan that does not go away: refused, and AWDL comes back. */
	reset();
	wifi.scan_request = &wifi;
	scan_sticks = true;
	assert(centauri_wifi_suspend(&control) == -EBUSY);
	assert(awdl_suspends == 1 && awdl_resumes == 1 && host_power_calls == 0);
	assert(!wifi.transport_paused && !wifi.lock);

	/* Alpha not in its running stage: refused, AWDL comes back, recovery asked. */
	reset();
	bar_words[2] = 0;
	assert(centauri_wifi_suspend(&control) == -EIO);
	assert(awdl_suspends == 1 && awdl_resumes == 1 && host_power_calls == 0);
	assert(recoveries == 1 && !wifi.transport_paused && !wifi.lock);

	/* No restart will follow: the host side stops and the sleep goes ahead, every time. */
	reset();
	bar_words[2] = 3;
	can_restart = false;
	wifi.scan_request = &wifi;
	wifi.connecting = true;
	assert(centauri_wifi_suspend(&control) == 0);
	assert(awdl_suspends == 1 && awdl_resumes == 0 && scan_cancels == 1 && ps_cancels == 1);
	assert(paused_for_awdl && connect_cancels == 1 && !wifi.connecting);
	assert(host_power_calls == 0 && !wifi.host_sleep_sent && !wifi.transport_sleep_sent);
	assert(wifi.transport_paused && recoveries == 0 && radio_wakes == 0 && !wifi.lock);
	reset();
	can_restart = false;
	wifi.pm_failed = wifi.transport_paused = true;
	/* As the failed wake left them: there is no request left for the next wake to undo. */
	wifi.host_sleep_sent = wifi.transport_sleep_sent = true;
	assert(centauri_wifi_suspend(&control) == 0);
	assert(host_power_calls == 0 && wifi.transport_paused && !wifi.lock);
	assert(wifi.pm_failed && !wifi.host_sleep_sent && !wifi.transport_sleep_sent);

	/* Healthy firmware still gets its handshake once the restarts are used up. */
	reset();
	can_restart = false;
	assert(centauri_wifi_suspend(&control) == 0);
	assert(host_power_calls == 1 && wifi.host_sleep_sent && wifi.transport_sleep_sent);

	/* s2idle: nothing is touched. */
	reset();
	deep = false;
	assert(centauri_wifi_suspend(&control) == 0);
	assert(awdl_suspends == 0 && host_power_calls == 0);

	/* Idle station: AWDL stops, the transport pauses, the sleep goes ahead. */
	reset();
	assert(centauri_wifi_suspend(&control) == 0);
	assert(awdl_suspends == 1 && awdl_resumes == 0 && host_power_calls == 1);
	assert(!paused_for_awdl && connect_cancels == 0);
	assert(wifi.transport_paused && wifi.host_sleep_sent && wifi.transport_sleep_sent);
	/* Without WoWLAN, Wi-Fi is not registered as a wake source. */
	assert(radio_wakes == 0 && !wifi.lock);
	/* The power save work is stopped for the sleep, and stays so. */
	assert(ps_cancels == 1 && ps_restarts == 0);

	/* Busy by the time AWDL has stopped: refused, and AWDL comes back. */
	reset();
	busy_while_awdl_stops = true;
	assert(centauri_wifi_suspend(&control) == -EBUSY);
	assert(awdl_suspends == 1 && awdl_resumes == 1 && host_power_calls == 0);
	assert(!wifi.transport_paused);
	/* Refused before the power save work was stopped. */
	assert(ps_cancels == 0 && ps_restarts == 0);

	/* The firmware refuses the sleep: the transport and AWDL come back. */
	reset();
	host_power_ret = -EIO;
	assert(centauri_wifi_suspend(&control) == -EIO);
	assert(awdl_suspends == 1 && awdl_resumes == 1 && resumes == 1);
	assert(ps_cancels == 1 && ps_restarts == 1);
	assert(!wifi.transport_paused && !wifi.lock && !wifi.pm_failed && recoveries == 0);

	/* The unwind fails too: AWDL still comes back, later sleeps refuse, recovery asked. */
	reset();
	host_power_ret = -EIO;
	resume_ret = -ETIMEDOUT;
	assert(centauri_wifi_suspend(&control) == -EIO);
	assert(awdl_resumes == 1 && wifi.pm_failed && recoveries == 1 && !wifi.lock);

	puts("centauri awdl suspend: PASS");
	return 0;
}
'''

# name -> (production text, replacement, failing assertion)
MUTATIONS = {
    # The order before the fix: AWDL stopped before the refusal check.
    'awdl-before-refusal': (
        "\tif (busy)\n\t\treturn -EBUSY;\n", "\t(void)busy;\n", "awdl_suspends == 0"),
    'no-recheck': (
        "\tif (alpha_suspend_busy(wifi, wifi->wowlan_armed)) {\n"
        "\t\twifi->wowlan_armed = false;\n"
        "\t\twifi->wowlan_armed_trigger = CEN_WOWLAN_NONE;\n"
        "\t\tmutex_unlock(&wifi->lock);\n"
        "\t\tcentauri_awdl_resume(wifi->awdl);\n",
        "\tif (false) {\n"
        "\t\twifi->wowlan_armed = false;\n"
        "\t\twifi->wowlan_armed_trigger = CEN_WOWLAN_NONE;\n"
        "\t\tmutex_unlock(&wifi->lock);\n"
        "\t\tcentauri_awdl_resume(wifi->awdl);\n",
        "centauri_wifi_suspend(&control) == -EBUSY"),
    'no-restart-on-failure': (
        "\tif (ret)\n\t\tcentauri_awdl_resume(wifi->awdl);\n", "", "awdl_resumes == 1"),
    'no-ps-restart-on-failure': (
        "\tif (ret)\n\t\tps_restart(wifi);\n", "\tif (false)\n\t\tps_restart(wifi);\n",
        "ps_restarts == 1"),
    'ignore-disconnect-pending': (
        "wifi->disconnect_pending || ", "", "centauri_wifi_suspend(&control) == -EBUSY"),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    parser.add_argument('--source-root', type=Path)
    args = parser.parse_args()
    root = args.source_root or Path(__file__).resolve().parents[2]
    source = (root / "drivers/net/wireless/apple/centauri/centauri_wifi.c").read_text()
    production = "\n\n".join(block(source, name) for name in
                              ("alpha_suspend_busy", "alpha_pause_transport",
                               "alpha_pause_host", "alpha_suspend_stopped",
                               "centauri_wifi_suspend_alpha", "centauri_wifi_wowlan_sleeping",
                               "centauri_wifi_suspend"))
    if args.mutation:
        old, new, _ = MUTATIONS[args.mutation]
        if old not in production:
            raise RuntimeError(f"Production pattern for {args.mutation} changed")
        production = production.replace(old, new, 1)

    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    compiler = shlex.split(os.environ.get("CC", "cc"))
    with tempfile.TemporaryDirectory(prefix="centauri-awdl-suspend-") as directory:
        out = args.out or Path(directory)
        out.mkdir(parents=True, exist_ok=True)
        name = args.mutation or "production"
        harness, binary = out / (name + ".c"), out / name
        harness.write_text(PRELUDE + production + TESTS)
        subprocess.run(compiler + ["-std=gnu11", "-Wall", "-Wextra", "-Werror",
                                   "-Wno-unused-parameter", str(harness), "-o", str(binary)],
                       check=True)
        result = subprocess.run([str(binary)], capture_output=True, text=True)
        (out / (name + ".log")).write_text(result.stdout + result.stderr)
        print(result.stdout + result.stderr, end="")
        # A mutant must die on its own control; run-host-tests.py expects a
        # non-zero exit with the assertion in the log.
        if args.mutation:
            want = MUTATIONS[args.mutation][2]
            if result.returncode == -signal.SIGABRT and want in result.stderr:
                raise SystemExit(f"{name}: killed by its control")
            if result.returncode:
                raise SystemExit(f"{name}: died on another check (exit {result.returncode})")
            print(f"{name}: mutant survived")
        elif result.returncode:
            raise SystemExit(f"{name}: exit {result.returncode}")


if __name__ == "__main__":
    main()
