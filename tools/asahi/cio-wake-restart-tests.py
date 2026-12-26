#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Verify that a port restart owed by an aborted CIO wake survives quick re-suspend.

Extracts the actual production bodies of apple_nhi_suspend_noirq(),
apple_nhi_resume_noirq(), apple_cio_stop(), apple_cio_check_connection(),
apple_cio_link_lost_work(), apple_cio_wake_restart_eligible(),
apple_cio_defer_sleep_for_wake_restart(), apple_cio_prepare(), and
apple_cio_pm_notify() from drivers/thunderbolt/apple.c plus
apple_nhi_cio_s2idle_wanted() from drivers/thunderbolt/apple-cio-sleep.c, and
exercises them with ASan/UBSan and mutation negative controls.

The port's own notifiers (apple_cio_pm_notify() with the port's power-off for the
sleep, and apple_cio_dp_pm_notify()) are also run with their locks held by another
task: a prepare step refuses the sleep with -EBUSY without waiting, and a post step
leaves its part to apple_cio_pm_post_work(), which does it once the lock is free.
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import enumeration  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
ACIO = 'drivers/thunderbolt/apple.c'
SLEEP = 'drivers/thunderbolt/apple-cio-sleep.c'


def function(source, name):
    m = re.search(r'^(?:static )?(?:int|void|bool) ' + re.escape(name) +
                  r'\([^;]+?\{.*?\n\}', source, re.M | re.S)
    assert m, f'function not found: {name}'
    return m.group()


FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t u64;
typedef struct { int v; } atomic_t;
typedef struct { uint64_t v; } atomic64_t;
typedef struct { unsigned long v; } atomic_long_t;
typedef long long ktime_t;

#define atomic_read(a) ((a)->v)
#define atomic64_read(a) ((a)->v)
#define atomic_long_read(a) ((a)->v)
#define atomic_long_or(bits, a) ((void)((a)->v |= (bits)))
static unsigned long atomic_long_xchg(atomic_long_t *a, unsigned long v)
{
	unsigned long old = a->v;

	a->v = v;
	return old;
}
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define container_of(p, t, m) ((t *)((char *)(p) - __builtin_offsetof(t, m)))
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
#define BIT(n) (1UL << (n))
#define fallthrough __attribute__((fallthrough))

#define EBUSY 16
#define ENODEV 19
#define EAGAIN 11
#define ENOLINK 67
#define EOPNOTSUPP 95

#define QUIRK_NO_SYSTEM_SLEEP BIT(0)
#define QUIRK_KEEP_TUNNELS BIT(1)

#define NOTIFY_DONE 0x0000
#define NOTIFY_STOP_MASK 0x8000
#define notifier_from_errno(err) (NOTIFY_STOP_MASK | ((-(err)) << 1))

#define PM_HIBERNATION_PREPARE 0x0001
#define PM_POST_HIBERNATION 0x0002
#define PM_SUSPEND_PREPARE 0x0003
#define PM_POST_SUSPEND 0x0004
#define PM_RESTORE_PREPARE 0x0005
#define PM_POST_RESTORE 0x0006

#define HZ 100
#define msecs_to_jiffies(ms) (ms)
#define APPLE_CIO_SLEEP_RESTART_FALLBACK_MS 10000
#define APPLE_CIO_LINK_LOST_MS 3000
#define APPLE_CIO_WAKE_RESTART_RETRY_MS 50
#define APPLE_CIO_RESUME_LINK_WAIT_MS 5000
#define APPLE_CIO_LINK_LOST_CYCLES 3
#define APPLE_CIO_LINK_LOST_INTERVAL (60 * HZ)

#define APPLE_CIO_M3_CTRL 0
#define APPLE_CIO_LSTX_CTRL_LEVEL BIT(0)

enum apple_cio_awake {
	APPLE_CIO_AWAKE_KEEP,
	APPLE_CIO_AWAKE_HOLD,
	APPLE_CIO_AWAKE_FORCE,
};

struct mutex { int held; };
struct work_struct { bool pending; bool running; };
struct delayed_work {
	struct work_struct work;
	bool pending;
	int delay;
	int mod_calls;
	int queue_calls;
	int cancel_calls;
};
struct ratelimit_state { int unused; };
struct notifier_block { int unused; };
struct device { void *drvdata; void *driver; };
struct platform_device { struct device dev; };
struct typec_thunderbolt_switch_dev { void *drvdata; };
struct tb { atomic64_t remote_activity; };
struct tb_nhi { unsigned int quirks; };

struct apple_cio_hw {
	bool strict_power_cycle;
	bool sleep_router_on_stop;
	bool lstx_after_boot;
	bool restart_on_wake;
	bool sleep_displays_first;
};
static const struct apple_cio_hw apple_cio_t6050_hw = {};

struct apple_cio {
	const struct apple_cio_hw *hw;
	struct device *dev;
	struct mutex lock;
	struct mutex pcie_tunnel_lock;
	bool removing;
	struct delayed_work resume_link_work;
	unsigned int resume_link_failures;
	u64 resume_activity;
	bool resume_had_peer;
	bool resume_recovery_active;
	bool resume_recovery_failed;
	bool resume_link_failed;
	bool resume_link_pending;
	struct delayed_work link_lost_work;
	unsigned int start_gen;
	unsigned int link_lost_gen;
	unsigned int link_lost_cycles;
	struct ratelimit_state link_lost_limit;
	u64 link_lost_cycle_activity;
	bool link_lost_restart;
	bool link_lost_recheck;
	struct notifier_block pm_notifier;
	struct notifier_block pm_notifier_dp;
	struct work_struct pm_post_work;
	atomic_long_t pm_post_pending;
	bool s2idle_asked;
	bool sleep_in_place;
	struct work_struct sleep_dp_undo_work;
	bool sleep_dp_undo;
	bool sleep_dp_paused;
	int sleep_dp_released;
	struct mutex pcie_req_lock;
	bool sleep_peer_wanted;
	struct delayed_work sleep_restart_work;
	enum {
		APPLE_CIO_SLEEP_OPEN,
		APPLE_CIO_SLEEP_CLOSED,
		APPLE_CIO_SLEEP_RESUMED,
	} sleep_phase;
	bool sleep_restart_owed;
	bool wake_restart_owed;
	bool wake_restart_refused;
	bool wake_restart_degraded;
	bool sleep_t6050;
	atomic_t fw_dead_end;
	bool sleep_aborted_early;
	bool sleep_hibernation;
	u32 current_cable_info;
	u32 target_cable_info;
	struct platform_device *nhi_pdev;
	struct typec_thunderbolt_switch_dev *tbt_switch;
	bool pcie_tunnel_stopping;
	bool pcie_pm_prepared;
	bool pcie_quiesce_pending;
	int pcie_tunnel_holds;
	bool pcie_tunnel_requested;
	bool pcie_resume_expected;
	bool pcie_tunnel_populated;
	int pcie_bind_retries;
	void *rtk;
	bool rtk_off;
	void *lstx_gpio;
	bool lstx_high;
	char *rc_base;
	void *t6040_phy;
};

struct apple_nhi {
	struct apple_cio *acio;
	void *cio_dart;
	struct tb *tb;
	struct tb_nhi nhi;
	bool cio_prepared;
	bool cio_aborted_sleep;
};

static struct apple_cio *active_acio;
static int mutex_lock_calls;
static bool forbid_blocking_lock;

static void mutex_lock(struct mutex *m)
{
	assert(!forbid_blocking_lock);
	assert(!m->held);
	m->held = 1;
	mutex_lock_calls++;
}
static void mutex_unlock(struct mutex *m)
{
	assert(m->held);
	m->held = 0;
}
static bool mutex_trylock(struct mutex *m)
{
	if (m->held)
		return false;
	m->held = 1;
	return true;
}
static struct mutex *g_mutex_lock(struct mutex *m)
{
	mutex_lock(m);
	return m;
}
static void g_mutex_unlock(struct mutex **m)
{
	if (*m)
		mutex_unlock(*m);
}
#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)
#define guard(type) struct mutex *CAT(_g, __COUNTER__) __attribute__((unused, cleanup(g_mutex_unlock))) = g_mutex_lock
#define scoped_guard(type, m) \
	for (struct mutex *CAT(_sg, __LINE__) __attribute__((cleanup(g_mutex_unlock))) = g_mutex_lock(m), \
	     *_once = (struct mutex *)1; _once; _once = NULL)
#define scoped_cond_guard(how, fail, m) \
	for (struct mutex *_cg __attribute__((cleanup(g_mutex_unlock))) = mutex_trylock(m) ? (m) : NULL, \
	     *_once = (struct mutex *)1; _once || 0; _once = NULL) \
		if (!_cg) { fail; } else
#define lockdep_assert_held(m) assert((m)->held)

static int warn_logs, degraded_logs;
/* The arguments stay used, as with the real one. */
static void log_args(const char *fmt, ...) { (void)fmt; }
#define dev_info(dev, ...) ((void)(dev), log_args(__VA_ARGS__))
#define dev_dbg(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_warn(dev, fmt, ...) do { \
	(void)(dev); \
	warn_logs++; \
	if (strstr((fmt), "degraded")) \
		degraded_logs++; \
} while (0)

static void *dev_get_drvdata(struct device *d) { return d->drvdata; }
static void put_device(struct device *d) { (void)d; }
static int readl_calls, poweroff_calls, lstx_hold_calls;
static bool lstx_hold_last_high;
static u32 readl(const void *p) { (void)p; readl_calls++; return 0; }

static int system_freezable_wq, system_dfl_wq;
static bool s2idle_teardown, router_sleep, resume_recovery, ratelimit_allow, peer_present, tears_down_flag;
static bool pcie_present, expect_unlocked_on_mod, domain_aborted;
static bool removes_domains, t6050_sleeping;
static bool t6050_sleep_dp_first = true, t6050_sleep_dp_all_first = true, t6050_sleep_lstx_low;
static int t6050_sleep_pcie, release_displays_ret, displays_released, admission_reopened;
static int t6050_sleep_restart_ms, fault_notifies, restore_notifies;
static int domain_suspend_calls, domain_resume_calls;
static struct platform_device pcie_pdev;

static bool __ratelimit(struct ratelimit_state *rs) { (void)rs; return ratelimit_allow; }
static void cancel_delayed_work_sync(struct delayed_work *dw)
{
	dw->cancel_calls++;
	dw->pending = false;
}
/* Never waits: a running instance goes on. */
static bool cancel_delayed_work(struct delayed_work *dw)
{
	bool pending = dw->pending;

	dw->cancel_calls++;
	dw->pending = false;
	return pending;
}
static bool work_busy(struct work_struct *work) { return work->pending || work->running; }
static bool queue_work(int wq, struct work_struct *work)
{
	bool queued = !work->pending;

	(void)wq;
	work->pending = true;
	return queued;
}
static bool mod_delayed_work(int wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq;
	if (expect_unlocked_on_mod && active_acio && dw == &active_acio->link_lost_work)
		assert(!active_acio->lock.held);
	dw->mod_calls++;
	dw->pending = true;
	dw->delay = (int)delay;
	return true;
}
static bool queue_delayed_work(int wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq;
	dw->queue_calls++;
	if (!dw->pending) {
		dw->pending = true;
		dw->delay = (int)delay;
	}
	return true;
}
static void typec_thunderbolt_switch_notify(struct typec_thunderbolt_switch_dev *sw)
{
	(void)sw;
	fault_notifies++;
}
static void typec_thunderbolt_switch_notify_restore(struct typec_thunderbolt_switch_dev *sw)
{
	(void)sw;
	restore_notifies++;
}
static struct platform_device *apple_cio_find_pcie_tunnel(struct apple_cio *acio)
{
	lockdep_assert_held(&acio->pcie_tunnel_lock);
	return pcie_present ? &pcie_pdev : NULL;
}
static int apple_pcie_tunnel_check_state(struct device *d) { (void)d; return 0; }
static bool apple_rtkit_is_crashed(void *rtk) { (void)rtk; return false; }
static bool apple_cio_has_peer(struct apple_cio *acio, u64 *activity)
{
	(void)acio;
	*activity = 0;
	return peer_present;
}
static int apple_cio_remove_children(struct apple_cio *acio, enum apple_cio_awake a)
{
	(void)acio; (void)a;
	return 0;
}
static int apple_rtkit_poweroff(void *rtk) { (void)rtk; poweroff_calls++; return 0; }
static void apple_rtkit_mailbox_off(void *rtk) { (void)rtk; }
static void apple_rtkit_free(void *rtk) { (void)rtk; }
static void apple_cio_cpu_halt(struct apple_cio *acio) { (void)acio; }
static void apple_cio_lstx_hold(struct apple_cio *acio, bool h)
{
	(void)acio;
	lstx_hold_calls++;
	lstx_hold_last_high = h;
}
static void apple_cio_power_down(struct apple_cio *acio) { (void)acio; }
static void apple_t6040_cio_router_stopped(void *p) { (void)p; }
static bool apple_cio_sleep_tears_down(struct apple_cio *acio) { (void)acio; return tears_down_flag; }
static bool apple_cio_sleep_removes_domains(struct apple_cio *acio) { (void)acio; return removes_domains; }
static bool apple_cio_t6050_sleep(struct apple_cio *acio) { (void)acio; return t6050_sleeping; }
static bool pm_suspend_no_platform(void) { return false; }
static void pm_set_suspend_fallback_s2idle(void) { }
static int apple_pcie_tunnel_remove_orderly(struct device *d, bool force) { (void)d; (void)force; return 0; }
static void gpiod_set_value_cansleep(void *gpio, int value) { (void)gpio; (void)value; }
static ktime_t ktime_get(void) { return 0; }
static long long ktime_ms_delta(ktime_t a, ktime_t b) { return a - b; }
static int apple_cio_sleep_release_displays(struct apple_cio *acio, bool pause)
{
	lockdep_assert_held(&acio->lock);
	if (pause)
		acio->sleep_dp_paused = true;
	displays_released++;
	return release_displays_ret;
}
static int apple_cio_sleep_close_admission(struct apple_cio *acio)
{
	lockdep_assert_held(&acio->lock);
	acio->sleep_dp_paused = true;
	return 0;
}
static void apple_cio_sleep_dp_reopen(struct apple_cio *acio)
{
	assert(!acio->lock.held);
	admission_reopened++;
}
/* The plan's end has its own test, cio-s2idle-plan-tests.py: it is not deferred here. */
static void device_lock(struct device *d) { (void)d; assert(!"s2idle plan ended"); }
static void device_unlock(struct device *d) { (void)d; }
static void *platform_get_drvdata(struct platform_device *pdev) { return pdev->dev.drvdata; }
static int apple_nhi_cio_s2idle_plan(struct apple_nhi *anhi, bool plan) { (void)anhi; (void)plan; return 0; }
static int apple_nhi_cio_suspend(struct apple_nhi *anhi) { (void)anhi; return 0; }
static int apple_nhi_cio_resume(struct apple_nhi *anhi) { (void)anhi; return 0; }
static bool apple_nhi_pcie_link_kept(struct apple_cio *acio) { (void)acio; return false; }
static bool tb_has_apple_host_dp_tunnel(struct tb *tb) { (void)tb; return false; }
static bool apple_nhi_has_pcie_tunnel(struct apple_cio *acio) { (void)acio; return false; }
static int tb_domain_suspend_noirq(struct tb *tb) { (void)tb; domain_suspend_calls++; return 0; }
static int tb_domain_resume_noirq(struct tb *tb) { (void)tb; domain_resume_calls++; return 0; }
static bool tb_cio_wake_aborted(struct tb *tb) { (void)tb; return domain_aborted; }

/* ACTUAL_CODE */

static struct tb dummy_tb;

static void reset_env(struct apple_cio *acio, struct apple_nhi *anhi,
		      struct device *dev, struct platform_device *nhi_pdev,
		      struct typec_thunderbolt_switch_dev *sw,
		      const struct apple_cio_hw *hw)
{
	static int dummy_dart;

	*acio = (struct apple_cio){
		.hw = hw,
		.dev = dev,
		.sleep_phase = APPLE_CIO_SLEEP_OPEN,
		.start_gen = 5,
		.link_lost_gen = 2,
		.current_cable_info = 1,
		.target_cable_info = 1,
		.nhi_pdev = nhi_pdev,
		.tbt_switch = sw,
		.rtk = &dummy_dart,
		.link_lost_work = { .delay = -1 },
		.resume_link_work = { .delay = -1 },
		.sleep_restart_work = { .delay = -1 },
	};
	*anhi = (struct apple_nhi){
		.acio = acio,
		.cio_dart = &dummy_dart,
		.tb = &dummy_tb,
	};
	dev->drvdata = acio;
	nhi_pdev->dev.drvdata = anhi;
	sw->drvdata = acio;
	active_acio = acio;
	mutex_lock_calls = 0;
	forbid_blocking_lock = false;
	s2idle_teardown = false;
	router_sleep = false;
	resume_recovery = false;
	ratelimit_allow = true;
	peer_present = false;
	tears_down_flag = false;
	pcie_present = true;
	removes_domains = false;
	t6050_sleeping = false;
	release_displays_ret = 0;
	displays_released = 0;
	admission_reopened = 0;
	expect_unlocked_on_mod = false;
	domain_aborted = false;
	warn_logs = 0;
	degraded_logs = 0;
	fault_notifies = 0;
	restore_notifies = 0;
	domain_suspend_calls = 0;
	domain_resume_calls = 0;
	readl_calls = 0;
	poweroff_calls = 0;
	lstx_hold_calls = 0;
	lstx_hold_last_high = false;
}

/* The port's deferred work, once the other task let go of the lock. */
static void run_pm_post_work(struct apple_cio *acio)
{
	assert(acio->pm_post_work.pending && acio->pm_post_pending.v && !acio->lock.held);
	forbid_blocking_lock = false;
	acio->pm_post_work.pending = false;
	acio->pm_post_work.running = true;
	apple_cio_pm_post_work(&acio->pm_post_work);
	acio->pm_post_work.running = false;
	assert(!acio->pm_post_pending.v && !acio->lock.held);
}

int main(void)
{
	static const struct apple_cio_hw t8132 = { .strict_power_cycle = false };
	struct apple_cio acio;
	struct apple_nhi anhi;
	struct device dev;
	struct platform_device nhi_pdev;
	struct typec_thunderbolt_switch_dev sw;
	unsigned int cases = 0;

	/* 1. Healthy port: s2idle wanted, pm_notify/prepare allow suspend, domain suspends. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	scoped_guard(mutex, &acio.lock)
		assert(apple_nhi_cio_s2idle_wanted(&anhi));
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(apple_cio_prepare(&dev) == 0);
	assert(!acio.link_lost_work.mod_calls && !acio.link_lost_work.pending);
	assert(apple_nhi_suspend_noirq(&nhi_pdev.dev) == 0 && domain_suspend_calls == 1);
	assert(apple_nhi_resume_noirq(&nhi_pdev.dev) == 0 && domain_resume_calls == 1);
	cases++;

	/*
	 * 2. Aborted wake owed: s2idle plan skipped; 1st PM_SUSPEND_PREPARE refuses -EBUSY,
	 * never calls blocking mutex_lock, and queues link_lost_work at 0 AFTER unlocking.
	 * 2nd attempt lets sleep through degraded and logs once; 3rd does not log again.
	 */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	domain_aborted = true;
	scoped_guard(mutex, &acio.lock)
		assert(!apple_nhi_cio_s2idle_wanted(&anhi));
	forbid_blocking_lock = true;
	expect_unlocked_on_mod = true;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(!acio.lock.held && acio.wake_restart_refused && !degraded_logs);
	assert(acio.link_lost_work.mod_calls == 1 && acio.link_lost_work.pending &&
	       acio.link_lost_work.delay == 0 && acio.link_lost_gen == acio.start_gen);
	/* 2nd PM_SUSPEND_PREPARE: allowed degraded, logged once, no extra re-arm. */
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(degraded_logs == 1 && acio.link_lost_work.mod_calls == 1);
	/* 3rd PM_SUSPEND_PREPARE: allowed without duplicate degraded log. */
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(degraded_logs == 1);
	forbid_blocking_lock = false;
	/* Subsequent prepare and degraded s2idle noirq skip dead domain without panicking. */
	assert(apple_cio_prepare(&dev) == 0 && acio.link_lost_work.mod_calls == 1);
	/* Even if wake_restart_owed was cleared, domain_aborted still suppresses suspend/plan. */
	acio.wake_restart_owed = false;
	scoped_guard(mutex, &acio.lock)
		assert(!apple_nhi_cio_s2idle_wanted(&anhi));
	assert(apple_nhi_suspend_noirq(&nhi_pdev.dev) == 0 && !domain_suspend_calls &&
	       anhi.cio_aborted_sleep);
	assert(apple_nhi_resume_noirq(&nhi_pdev.dev) == 0 && !domain_resume_calls &&
	       !anhi.cio_aborted_sleep && !acio.resume_link_pending);
	cases++;

	/*
	 * 3. PM_SUSPEND_PREPARE trylock contention (e.g. apple_cio_stop() holding acio->lock):
	 * does not block, refuses once with -EBUSY while queueing link_lost_work at 0,
	 * then allows degraded on 2nd attempt.
	 */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.lock.held = 1;
	forbid_blocking_lock = true;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(acio.wake_restart_refused && !degraded_logs);
	assert(acio.link_lost_work.mod_calls == 1 && acio.link_lost_work.pending &&
	       acio.link_lost_work.delay == 0);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(degraded_logs == 1 && acio.link_lost_work.mod_calls == 1);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(degraded_logs == 1);
	acio.lock.held = 0;
	forbid_blocking_lock = false;
	cases++;

	/*
	 * 4. Direct apple_cio_prepare() (dark-wake re-entry / hibernation freeze):
	 * cancels link_lost_work, refuses -EBUSY once, re-arms at 0 after unlocking,
	 * and check_connection still returns -ENOLINK with link_lost_restart cleared.
	 */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.link_lost_restart = true;
	acio.link_lost_work.pending = true;
	expect_unlocked_on_mod = true;
	assert(apple_cio_prepare(&dev) == -EBUSY);
	assert(!acio.lock.held && !acio.link_lost_restart);
	assert(acio.link_lost_work.cancel_calls == 1 && acio.link_lost_work.mod_calls == 1 &&
	       acio.link_lost_work.delay == 0 && acio.link_lost_gen == acio.start_gen);
	scoped_guard(mutex, &acio.lock)
		assert(apple_cio_check_connection(&acio) == -ENOLINK);
	/* 2nd prepare allows through degraded; complete re-arms link_lost_work at 0 unlocked. */
	assert(apple_cio_prepare(&dev) == 0 && degraded_logs == 1);
	assert(!acio.link_lost_work.pending);
	acio.link_lost_gen = acio.start_gen - 1;
	apple_cio_complete(&dev);
	assert(!acio.lock.held && acio.link_lost_work.pending &&
	       acio.link_lost_work.delay == 0 && acio.link_lost_work.mod_calls == 2 &&
	       acio.link_lost_gen == acio.start_gen);
	cases++;

	/* 5. Ineligible states (no target_cable_info / resume_recovery_failed): never refuse, clear flag. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.target_cable_info = 0;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(!acio.wake_restart_owed && !acio.link_lost_work.mod_calls);
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.resume_recovery_failed = true;
	assert(apple_cio_prepare(&dev) == 0);
	assert(!acio.wake_restart_owed && !acio.link_lost_work.mod_calls);
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.sleep_phase = APPLE_CIO_SLEEP_CLOSED;
	assert(apple_cio_prepare(&dev) == 0);
	assert(acio.wake_restart_owed && !acio.link_lost_work.mod_calls);
	cases++;

	/* 6. Worker bypasses exhausted budget and ratelimit for owed wake, uses restore notify. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.link_lost_gen = acio.start_gen;
	acio.link_lost_cycles = APPLE_CIO_LINK_LOST_CYCLES;
	ratelimit_allow = false;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(restore_notifies == 1 && !fault_notifies);
	assert(acio.link_lost_cycles == APPLE_CIO_LINK_LOST_CYCLES && acio.link_lost_restart);
	cases++;

	/* 7. Worker declines (peer present / NHI unbound, or stale gen) -> clears flag, no refusal. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.link_lost_gen = acio.start_gen;
	peer_present = true;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(!acio.wake_restart_owed && !restore_notifies && !fault_notifies);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.link_lost_gen = acio.start_gen - 1;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(!acio.wake_restart_owed && !restore_notifies && !fault_notifies);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	cases++;

	/*
	 * 11. apple_cio_stop() skips apple_rtkit_poweroff() when rtk_off is set,
	 * clears rtk_off, and reuses lstx_high without reading M3_CTRL when
	 * lstx_gpio is already held (driving low if target_cable_info is 0).
	 */
	{
		static const struct apple_cio_hw lstx_hw = { .lstx_after_boot = true };
		int dummy_gpio = 1;

		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &lstx_hw);
		acio.rtk_off = true;
		acio.lstx_gpio = &dummy_gpio;
		acio.lstx_high = true;
		scoped_guard(mutex, &acio.lock)
			assert(apple_cio_stop(&acio, APPLE_CIO_AWAKE_KEEP) == 0);
		assert(!poweroff_calls && !acio.rtk_off && !readl_calls &&
		       lstx_hold_calls == 1 && lstx_hold_last_high);

		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &lstx_hw);
		acio.rtk_off = true;
		acio.lstx_gpio = &dummy_gpio;
		acio.lstx_high = true;
		acio.target_cable_info = 0;
		scoped_guard(mutex, &acio.lock)
			assert(apple_cio_stop(&acio, APPLE_CIO_AWAKE_KEEP) == 0);
		assert(!poweroff_calls && !readl_calls &&
		       lstx_hold_calls == 1 && !lstx_hold_last_high);

		/* Without rtk_off or lstx_gpio, normal poweroff and M3_CTRL read run. */
		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &lstx_hw);
		scoped_guard(mutex, &acio.lock)
			assert(apple_cio_stop(&acio, APPLE_CIO_AWAKE_KEEP) == 0);
		assert(poweroff_calls == 1 && readl_calls == 1 &&
		       lstx_hold_calls == 1 && !lstx_hold_last_high);
	}
	cases++;

	/* 8. Worker trylock contention uses short 50 ms retry when owed, 3000 ms otherwise. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.lock.held = 1;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(acio.link_lost_work.pending &&
	       acio.link_lost_work.delay == APPLE_CIO_WAKE_RESTART_RETRY_MS);
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.lock.held = 1;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(acio.link_lost_work.pending &&
	       acio.link_lost_work.delay == APPLE_CIO_LINK_LOST_MS);
	acio.lock.held = 0;
	cases++;

	/* 9. Worker still obeys budget when wake_restart_owed is false. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.link_lost_gen = acio.start_gen;
	acio.link_lost_cycles = APPLE_CIO_LINK_LOST_CYCLES;
	apple_cio_link_lost_work(&acio.link_lost_work.work);
	assert(!restore_notifies && !fault_notifies);
	cases++;

	/* 10. apple_cio_stop() clears all three wake-restart flags so next suspend proceeds. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.wake_restart_owed = true;
	acio.wake_restart_refused = true;
	acio.wake_restart_degraded = true;
	scoped_guard(mutex, &acio.lock)
		assert(apple_cio_stop(&acio, APPLE_CIO_AWAKE_KEEP) == 0);
	assert(!acio.wake_restart_owed && !acio.wake_restart_refused &&
	       !acio.wake_restart_degraded);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	cases++;

	/*
	 * 12. A deep sleep with a restart still owed and the port's lock, or the tunnel lock,
	 * held by another task: refused without waiting, the port untouched and the restart
	 * still queued. Once both are free the port is powered off and the restart waits.
	 */
	for (int tunnel = 0; tunnel < 2; tunnel++) {
		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
		tears_down_flag = removes_domains = true;
		acio.sleep_restart_owed = true;
		acio.sleep_restart_work.pending = true;
		(tunnel ? &acio.pcie_tunnel_lock : &acio.lock)->held = 1;
		forbid_blocking_lock = true;
		assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) ==
		       notifier_from_errno(-EBUSY));
		assert(acio.sleep_restart_work.pending && acio.lock.held == !tunnel);
		assert(acio.current_cable_info && !poweroff_calls && !acio.pcie_tunnel_stopping);
		assert(acio.sleep_phase == APPLE_CIO_SLEEP_OPEN && !acio.pm_post_work.pending);
		forbid_blocking_lock = false;
		acio.lock.held = acio.pcie_tunnel_lock.held = 0;
		assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
		assert(!acio.sleep_restart_work.pending && !acio.lock.held && !acio.pcie_tunnel_lock.held);
		assert(!acio.current_cable_info && poweroff_calls == 1);
		assert(acio.sleep_phase == APPLE_CIO_SLEEP_CLOSED && acio.sleep_restart_owed);
		cases++;
	}

	/* 13. The restart or the link check is running, waiting for the port's lock: not waited for. */
	for (int link = 0; link < 2; link++) {
		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
		tears_down_flag = removes_domains = true;
		(link ? &acio.resume_link_work : &acio.sleep_restart_work)->work.running = true;
		forbid_blocking_lock = true;
		assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) ==
		       notifier_from_errno(-EBUSY));
		assert(!acio.lock.held && acio.current_cable_info && !poweroff_calls);
		cases++;
	}

	/*
	 * 14. PM_POST_SUSPEND of a sleep given up early, with the lock taken: the work asks for the
	 * restart, at once. No sleep starts, and no hibernation, until it has run.
	 */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.current_cable_info = 0;
	acio.sleep_restart_owed = true;
	acio.sleep_phase = APPLE_CIO_SLEEP_CLOSED;
	acio.lock.held = 1;
	forbid_blocking_lock = true;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_POST_SUSPEND, NULL) == NOTIFY_DONE);
	assert(acio.pm_post_work.pending && !acio.sleep_restart_work.pending);
	assert(acio.sleep_phase == APPLE_CIO_SLEEP_CLOSED);
	acio.lock.held = 0;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_HIBERNATION_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	run_pm_post_work(&acio);
	assert(acio.sleep_phase == APPLE_CIO_SLEEP_RESUMED && acio.sleep_aborted_early);
	assert(acio.sleep_restart_work.pending && acio.sleep_restart_work.delay == 0);
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_SUSPEND_PREPARE, NULL) == NOTIFY_DONE);
	assert(acio.sleep_phase == APPLE_CIO_SLEEP_CLOSED && !acio.sleep_restart_work.pending);
	cases++;

	/* 15. The end of a T6040 hibernation, with the lock taken: the port stays closed until the work. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &t8132);
	acio.t6040_phy = &dummy_tb;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_HIBERNATION_PREPARE, NULL) == NOTIFY_DONE);
	assert(!acio.current_cable_info && acio.sleep_hibernation && acio.sleep_restart_owed);
	acio.lock.held = 1;
	forbid_blocking_lock = true;
	assert(apple_cio_pm_notify(&acio.pm_notifier, PM_POST_HIBERNATION, NULL) == NOTIFY_DONE);
	assert(acio.sleep_hibernation && acio.pm_post_work.pending && !acio.sleep_restart_work.pending);
	acio.lock.held = 0;
	run_pm_post_work(&acio);
	assert(!acio.sleep_hibernation && acio.sleep_phase == APPLE_CIO_SLEEP_RESUMED);
	assert(acio.sleep_restart_work.pending && acio.sleep_restart_work.delay == 0);
	cases++;

	/* 16. T6050 displays, at the entry with the lock taken: refused, nothing released or undone. */
	reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &apple_cio_t6050_hw);
	tears_down_flag = t6050_sleeping = true;
	acio.lock.held = 1;
	forbid_blocking_lock = true;
	assert(apple_cio_dp_pm_notify(&acio.pm_notifier_dp, PM_SUSPEND_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(!displays_released && !admission_reopened && !acio.sleep_dp_undo_work.pending);
	cases++;

	/*
	 * 17. T6050 displays, at the end of a sleep given up with the lock taken: the work restarts
	 * a port whose displays were released, and only opens the admission of one with none.
	 */
	for (int released = 0; released < 2; released++) {
		reset_env(&acio, &anhi, &dev, &nhi_pdev, &sw, &apple_cio_t6050_hw);
		tears_down_flag = t6050_sleeping = true;
		release_displays_ret = released;
		assert(apple_cio_dp_pm_notify(&acio.pm_notifier_dp, PM_SUSPEND_PREPARE, NULL) ==
		       NOTIFY_DONE);
		assert(displays_released == 1 && acio.sleep_dp_paused && acio.sleep_dp_released == released);
		acio.lock.held = 1;
		forbid_blocking_lock = true;
		assert(apple_cio_dp_pm_notify(&acio.pm_notifier_dp, PM_POST_SUSPEND, NULL) == NOTIFY_DONE);
		assert(acio.sleep_dp_paused && !admission_reopened && !acio.sleep_dp_undo_work.pending);
		acio.lock.held = 0;
		assert(apple_cio_dp_pm_notify(&acio.pm_notifier_dp, PM_SUSPEND_PREPARE, NULL) ==
		       notifier_from_errno(-EBUSY));
		assert(displays_released == 1);
		run_pm_post_work(&acio);
		assert(!acio.sleep_dp_paused && !acio.sleep_dp_released);
		assert(acio.sleep_dp_undo == released && acio.sleep_dp_undo_work.pending == released);
		assert(admission_reopened == !released);
		cases++;
	}

	printf("PASS %u CIO wake-restart cases\n", cases);
	return 0;
}
'''

MUTATIONS = {
    's2idle-plans-while-owed': (
        'READ_ONCE(acio->wake_restart_owed) || tb_cio_wake_aborted(anhi->tb) ||',
        'false ||',
    ),
    's2idle-plans-while-domain-aborted': (
        'READ_ONCE(acio->wake_restart_owed) || tb_cio_wake_aborted(anhi->tb) ||',
        'READ_ONCE(acio->wake_restart_owed) ||',
    ),
    'pm-notify-ignores-owed': (
        'if (event == PM_SUSPEND_PREPARE &&\n\t\t    apple_cio_defer_sleep_for_wake_restart(acio, true))',
        'if (false)',
    ),
    'pm-notify-blocks-on-lock': (
        'apple_cio_defer_sleep_for_wake_restart(acio, true)',
        'apple_cio_defer_sleep_for_wake_restart(acio, false)',
    ),
    'defer-unbounded-refusal': (
        'if (!READ_ONCE(acio->wake_restart_refused)) {\n\t\t\tWRITE_ONCE(acio->wake_restart_refused, true);\n\t\t\tWRITE_ONCE(acio->link_lost_gen, acio->start_gen);',
        'if (true) {\n\t\t\tWRITE_ONCE(acio->wake_restart_refused, true);\n\t\t\tWRITE_ONCE(acio->link_lost_gen, acio->start_gen);',
    ),
    'defer-contended-unbounded': (
        'if (!READ_ONCE(acio->wake_restart_refused)) {\n\t\t\t\tWRITE_ONCE(acio->wake_restart_refused, true);',
        'if (true) {\n\t\t\t\tWRITE_ONCE(acio->wake_restart_refused, true);',
    ),
    'defer-contended-skips-queue': (
        'mod_delayed_work(system_freezable_wq,\n\t\t\t\t\t\t &acio->link_lost_work, 0);\n\t\t\t\treturn true;',
        'return true;',
    ),
    'defer-queues-under-lock': (
        '\tmutex_unlock(&acio->lock);\n\n\tif (queue) {\n\t\tdev_info(acio->dev,\n\t\t\t "refusing system sleep: port restart after aborted CIO wake is pending\\n");\n\t\tmod_delayed_work(system_freezable_wq, &acio->link_lost_work, 0);',
        '\tif (queue) {\n\t\tdev_info(acio->dev,\n\t\t\t "refusing system sleep: port restart after aborted CIO wake is pending\\n");\n\t\tmod_delayed_work(system_freezable_wq, &acio->link_lost_work, 0);\n\t}\n\tmutex_unlock(&acio->lock);\n\tif (false) {',
    ),
    'defer-refuses-without-target': (
        'acio->current_cable_info && acio->target_cable_info &&',
        'acio->current_cable_info &&',
    ),
    'defer-refuses-in-closed-phase': (
        'acio->sleep_phase == APPLE_CIO_SLEEP_OPEN &&\n\t       !acio->resume_recovery_failed;',
        '!acio->resume_recovery_failed;',
    ),
    'prepare-ignores-owed': (
        'if (apple_cio_defer_sleep_for_wake_restart(acio, false))\n\t\treturn -EBUSY;',
        'if (false)\n\t\treturn -EBUSY;',
    ),
    'complete-skips-wake-restart': (
        'if (apple_cio_wake_restart_eligible(acio)) {\n\t\t\tWRITE_ONCE(acio->link_lost_gen, acio->start_gen);\n\t\t\tqueue_wake_restart = true;\n\t\t}',
        'if (false) {\n\t\t\tqueue_wake_restart = true;\n\t\t}',
    ),
    'check-conn-ignores-owed': (
        'acio->link_lost_restart ||\n\t    READ_ONCE(acio->wake_restart_owed)',
        'acio->link_lost_restart',
    ),
    'worker-blocks-on-budget': (
        'if (!wake_owed &&\n\t\t    acio->link_lost_cycles >= APPLE_CIO_LINK_LOST_CYCLES)',
        'if (acio->link_lost_cycles >= APPLE_CIO_LINK_LOST_CYCLES)',
    ),
    'worker-blocks-on-ratelimit': (
        'if (!wake_owed && !__ratelimit(&acio->link_lost_limit))',
        'if (!__ratelimit(&acio->link_lost_limit))',
    ),
    'worker-uses-fault-notify': (
        'typec_thunderbolt_switch_notify_restore(acio->tbt_switch);',
        'typec_thunderbolt_switch_notify(acio->tbt_switch);',
    ),
    'worker-keeps-owed-on-peer': (
        '\t\t\tacio->link_lost_cycles = 0;\n\t\t\tWRITE_ONCE(acio->wake_restart_owed, false);\n\t\t\treturn;',
        '\t\t\tacio->link_lost_cycles = 0;\n\t\t\treturn;',
    ),
    'worker-keeps-owed-on-stale-gen': (
        '\t\t\tif (acio->sleep_phase == APPLE_CIO_SLEEP_OPEN)\n\t\t\t\tWRITE_ONCE(acio->wake_restart_owed, false);\n\t\t\treturn;',
        '\t\t\treturn;',
    ),
    'worker-slow-retry-when-owed': (
        'READ_ONCE(acio->wake_restart_owed) ?\n\t\t\t\t\t    APPLE_CIO_WAKE_RESTART_RETRY_MS :\n\t\t\t\t\t    APPLE_CIO_LINK_LOST_MS',
        'APPLE_CIO_LINK_LOST_MS',
    ),
    'rearm-skips-gen': (
        'WRITE_ONCE(acio->link_lost_gen, acio->start_gen);\n\t\t\tqueue = true;',
        'queue = true;',
    ),
    'stop-keeps-owed': (
        '\tacio->current_cable_info = 0;\n\tWRITE_ONCE(acio->wake_restart_owed, false);',
        '\tacio->current_cable_info = 0;',
    ),
    'nhi-suspends-dead-domain': (
        'if (tb_cio_wake_aborted(anhi->tb)) {\n\t\tanhi->cio_aborted_sleep = true;\n\t\treturn 0;\n\t}',
        'if (false) {\n\t\tanhi->cio_aborted_sleep = true;\n\t\treturn 0;\n\t}',
    ),
    'nhi-resumes-dead-domain': (
        'if (anhi->cio_aborted_sleep) {\n\t\tanhi->cio_aborted_sleep = false;\n\t\treturn 0;\n\t}',
        'if (false) {\n\t\tanhi->cio_aborted_sleep = false;\n\t\treturn 0;\n\t}',
    ),
    'stop-poweroffs-when-rtk-off': (
        'if (!READ_ONCE(acio->rtk_off)) {\n\t\tret = apple_rtkit_poweroff(acio->rtk);',
        'if (true) {\n\t\tret = apple_rtkit_poweroff(acio->rtk);',
    ),
    'stop-keeps-rtk-off': (
        '\tacio->rtk = NULL;\n\tWRITE_ONCE(acio->rtk_off, false);',
        '\tacio->rtk = NULL;',
    ),
    'stop-reads-m3-ctrl-when-lstx-held': (
        '(acio->lstx_gpio ? acio->lstx_high :',
        '(false ? acio->lstx_high :',
    ),
    'pm-notify-waits-for-port': (
        'if (!mutex_trylock(&acio->lock))\n\t\t\treturn notifier_from_errno(-EBUSY);',
        'mutex_lock(&acio->lock);',
    ),
    'teardown-waits-for-tunnel': (
        'if (!mutex_trylock(&acio->pcie_tunnel_lock))\n\t\t\treturn -EBUSY;',
        'mutex_lock(&acio->pcie_tunnel_lock);',
    ),
    'refused-teardown-loses-restart': (
        'if (restart_cancelled)',
        'if (false && restart_cancelled)',
    ),
    'running-restart-ignored': (
        'if (work_busy(&acio->sleep_restart_work.work))',
        'if (false)',
    ),
    'running-link-check-ignored': (
        'if (work_busy(&acio->resume_link_work.work))',
        'if (false)',
    ),
    'sleep-ahead-of-deferred-post': (
        'return atomic_long_read(&acio->pm_post_pending) ||\n\t       work_busy(&acio->pm_post_work);',
        'return false;',
    ),
    'contended-post-suspend-lost': (
        'apple_cio_defer_pm_post(acio, BIT(APPLE_CIO_PM_POST_SUSPEND));',
        '(void)0;',
    ),
    'contended-post-hibernation-lost': (
        'apple_cio_defer_pm_post(acio, post);',
        '(void)post;',
    ),
    'post-hibernation-restart-lost': (
        'post |= BIT(APPLE_CIO_PM_POST_SUSPEND);',
        '(void)0;',
    ),
    'dp-entry-waits-for-port': (
        'scoped_cond_guard(mutex_try, return -EBUSY, &acio->lock) {\n\t\t/*\n\t\t * A restart owed',
        'scoped_guard(mutex, &acio->lock) {\n\t\t/*\n\t\t * A restart owed',
    ),
    'contended-dp-exit-lost': (
        'apple_cio_defer_pm_post(acio, BIT(APPLE_CIO_PM_POST_DP));',
        '(void)0;',
    ),
}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path)
    args = parser.parse_args()
    acio_src = (ROOT / ACIO).read_text()
    sleep_src = (ROOT / SLEEP).read_text()
    bodies = [
        function(acio_src, 'apple_nhi_suspend_noirq'),
        function(acio_src, 'apple_nhi_resume_noirq'),
        function(acio_src, 'apple_cio_stop'),
        function(acio_src, 'apple_cio_check_connection'),
        function(acio_src, 'apple_cio_link_lost_work'),
        function(sleep_src, 'apple_nhi_cio_s2idle_wanted'),
        function(acio_src, 'apple_cio_wake_restart_eligible'),
        function(acio_src, 'apple_cio_defer_sleep_for_wake_restart'),
        function(acio_src, 'apple_cio_prepare'),
        function(acio_src, 'apple_cio_complete'),
        enumeration(acio_src, 'APPLE_CIO_PM_POST_S2IDLE'),
        function(acio_src, 'apple_cio_pm_post_busy'),
        function(acio_src, 'apple_cio_defer_pm_post'),
        function(acio_src, 'apple_cio_sleep_quiesce_pcie_locked'),
        function(acio_src, 'apple_cio_sleep_teardown_locked'),
        function(acio_src, 'apple_cio_sleep_close_owed_locked'),
        function(acio_src, 'apple_cio_pm_post_suspend_locked'),
        function(acio_src, 'apple_cio_pm_notify'),
        function(acio_src, 'apple_cio_sleep_dp_entry'),
        function(acio_src, 'apple_cio_sleep_dp_exit_locked'),
        function(acio_src, 'apple_cio_pm_post_work'),
        function(acio_src, 'apple_cio_dp_pm_notify'),
    ]
    base = FIXTURE.replace('/* ACTUAL_CODE */', '\n'.join(bodies))
    variants = {'real': base}
    for name, (old, new) in MUTATIONS.items():
        assert base.count(old) == 1, f'mutation target mismatch ({base.count(old)}): {name}'
        variants[name] = base.replace(old, new)
    with tempfile.TemporaryDirectory(prefix='cio-wake-restart-') as tmp:
        out = args.output or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        results = {}
        for name, text in variants.items():
            unit, binary = out / (name + '.c'), out / name
            unit.write_text(text)
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-function', '-Wno-unused-parameter',
                            '-Wno-misleading-indentation', '-g',
                            '-fsanitize=address,undefined',
                            str(unit), '-o', str(binary)], check=True)
            run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
            results[name] = {'exit': run.returncode, 'stdout': run.stdout, 'stderr': run.stderr}
            assert (run.returncode == 0) == (name == 'real'), (name, results[name])
            if name == 'real':
                print(run.stdout, end='')
        (out / 'receipt.json').write_text(json.dumps({
            'sha256': {
                ACIO: hashlib.sha256(acio_src.encode()).hexdigest(),
                SLEEP: hashlib.sha256(sleep_src.encode()).hexdigest(),
            },
            'results': results,
        }, indent=2) + '\n')
        print(f'PASS {len(MUTATIONS)} negative controls')


if __name__ == '__main__':
    main()
