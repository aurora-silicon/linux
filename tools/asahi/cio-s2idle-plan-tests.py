#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the T8132 suspend-to-idle CIO sleep plan's lifecycle with the actual bodies.

linux#5299/#5332: a suspend-to-idle with a PCIe tunnel up takes the port's CIO sleep. The plan
is made at PM_SUSPEND_PREPARE, ahead of the USB controller's notifier, and ends at
PM_POST_SUSPEND, or with the NHI if the NHI goes first (an unplug, a port restart, an
s2idle_teardown inside the chain).

The PM notifier chain is modeled with its rwsem: a lock that a notifier takes inside the chain
must never be held while a notifier is (un)registered (that waits for the rwsem for write), and
nothing (un)registers a notifier from inside the chain. A trylock does not wait, so it adds no
such order. The PCIe-C drivers behind the port (un)register their notifiers under the port's lock
and the tunnel lock. The port's lock, the tunnel lock, the NHI's device lock and the PHY's lock
are tracked; the NHI's PHY handle must be held while the plan is written.

Another task can hold any of the port's, the tunnel's and the NHI's locks: the plan step then
refuses the sleep with -EBUSY, and the end step leaves the plan's end to the port's work. Waiting
for such a lock inside the chain is a failure.

The actual bodies: apple_cio_s2idle_pm_notify(), its deferral and work, and the probe/remove
registration (apple.c), apple_nhi_cio_s2idle_wanted/plan/drop() and apple_nhi_cio_bind_owner()
(apple-cio-sleep.c).

  --old-ref REV  run the same lifecycle on REV's per-NHI notifier and expect it to fail
                 (7f674cf7: the NHI's notifier takes acio->lock in the chain while the NHI
                 (un)registers it under acio->lock: an ABBA against the chain's rwsem)
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from sleep_test_utils import enumeration, function  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
ACIO = 'drivers/thunderbolt/apple.c'
SLEEP = 'drivers/thunderbolt/apple-cio-sleep.c'

FIXTURE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NOTIFY_DONE 0
#define NOTIFY_OK 1
#define NOTIFY_STOP_MASK 0x8000
#define notifier_from_errno(err) (NOTIFY_STOP_MASK | (NOTIFY_OK - (err)))
#define notifier_to_errno(ret) (NOTIFY_OK - ((ret) & ~NOTIFY_STOP_MASK))
#define BIT(n) (1UL << (n))
#define PM_HIBERNATION_PREPARE 1
#define PM_POST_HIBERNATION 2
#define PM_SUSPEND_PREPARE 3
#define PM_POST_SUSPEND 4
#define EBUSY 16
#define EINVAL 22
#define EOPNOTSUPP 95
#define EPROBE_DEFER 517
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define IS_ERR(p) ((unsigned long)(p) > (unsigned long)-4096L)
#define PTR_ERR(p) ((long)(p))
#define dev_info(dev, ...) ((void)(dev), plan_logs++)

/* The locks one task takes here, each a bit. */
enum { L_ACIO, L_TUNNEL, L_NHI_DEV, L_PHY };
struct mutex { int id; };
/* @contended: held by another task. */
static unsigned held, contended, chain_taken, registration_held, chain_port_locks;
static int chain_depth;
static unsigned plan_logs;

static void check_order(void)
{
	/* Held at a (un)registration, taken inside the chain: ABBA against the chain's rwsem. */
	if (chain_taken & registration_held) {
		fprintf(stderr, "FAIL line %d: lock mask %#x taken inside the PM chain and held while a PM notifier is (un)registered\n",
			__LINE__, chain_taken & registration_held);
		abort();
	}
}

static void mutex_lock(struct mutex *m)
{
	assert(!(held & 1u << m->id));
	if (contended & 1u << m->id) {
		fprintf(stderr, "FAIL line %d: waits for lock %d of another task%s\n", __LINE__,
			m->id, chain_depth ? " inside the PM notifier chain" : "");
		abort();
	}
	held |= 1u << m->id;
	if (chain_depth)
		chain_taken |= 1u << m->id;
	chain_port_locks += chain_depth && m->id == L_ACIO;
	check_order();
}

/* Never waits: no order against the chain's rwsem. */
static bool mutex_trylock(struct mutex *m)
{
	chain_port_locks += chain_depth && m->id == L_ACIO;
	if ((held | contended) & 1u << m->id)
		return false;
	held |= 1u << m->id;
	return true;
}

static void mutex_unlock(struct mutex *m)
{
	assert(held & 1u << m->id);
	held &= ~(1u << m->id);
}

static struct mutex *guard_lock(struct mutex *m)
{
	mutex_lock(m);
	return m;
}

static void guard_unlock(struct mutex **m)
{
	if (*m)
		mutex_unlock(*m);
}

#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define guard(type) struct mutex *CAT(_guard, __COUNTER__) __attribute__((cleanup(guard_unlock))) = guard_lock
#define scoped_guard(type, m) \
	for (struct mutex *_sg __attribute__((cleanup(guard_unlock))) = guard_lock(m), \
	     *_once = (struct mutex *)1; _once; _once = NULL)
#define cond_guard_mutex_try(m) (mutex_trylock(m) ? (m) : NULL)
#define scoped_cond_guard(type, fail, m) _scoped_cond_guard(type, fail, CAT(_label, __COUNTER__), m)
#define _scoped_cond_guard(type, fail, label, m) \
	for (struct mutex *_scg __attribute__((cleanup(guard_unlock))) = cond_guard_##type(m); \
	     true; ({ goto label; })) \
		if (!_scg) { \
			fail; \
label: \
			break; \
		} else
#define lockdep_assert_held(m) assert(held & 1u << (m)->id)

/* Works: queued, and run by the test outside the chain. */
struct work_struct { bool pending; };
struct delayed_work { struct work_struct work; };
typedef struct { unsigned long v; } atomic_long_t;
#define atomic_long_read(a) ((a)->v)
#define atomic_long_or(bits, a) ((void)((a)->v |= (bits)))
static unsigned long atomic_long_xchg(atomic_long_t *a, unsigned long v)
{
	unsigned long old = a->v;

	a->v = v;
	return old;
}
static int system_dfl_wq __attribute__((unused));
static bool work_busy(struct work_struct *work) { return work->pending; }
static bool queue_work(int wq, struct work_struct *work)
{
	bool queued = !work->pending;

	(void)wq;
	work->pending = true;
	return queued;
}

/* The PM notifier chain, called in priority order (equal priorities in registration order). */
struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long event, void *data);
	int priority;
};
static struct notifier_block *chain[8];
static unsigned chain_len;

static void registration(void)
{
	/* From inside the chain this waits for the chain's own rwsem. */
	if (chain_depth) {
		fprintf(stderr, "FAIL line %d: PM notifier (un)registered inside the PM notifier chain\n", __LINE__);
		abort();
	}
	registration_held |= held;
	check_order();
}

static int register_pm_notifier(struct notifier_block *nb)
{
	unsigned i = 0;

	registration();
	while (i < chain_len && chain[i]->priority >= nb->priority)
		i++;
	assert(chain_len < 8);
	memmove(&chain[i + 1], &chain[i], (chain_len - i) * sizeof(*chain));
	chain[i] = nb;
	chain_len++;
	return 0;
}

static int unregister_pm_notifier(struct notifier_block *nb)
{
	registration();
	for (unsigned i = 0; i < chain_len; i++) {
		if (chain[i] != nb)
			continue;
		memmove(&chain[i], &chain[i + 1], (chain_len - i - 1) * sizeof(*chain));
		chain_len--;
		return 0;
	}
	return -2;
}

/* A refused PM_SUSPEND_PREPARE ends the sleep for the notifiers called before, as the core does. */
static int call_chain(unsigned long event)
{
	int ret = 0;

	chain_depth++;
	for (unsigned i = 0; i < chain_len; i++) {
		int stop = chain[i]->notifier_call(chain[i], event, NULL);

		if (!(stop & NOTIFY_STOP_MASK))
			continue;
		assert(event == PM_SUSPEND_PREPARE);
		ret = notifier_to_errno(stop);
		while (i--)
			chain[i]->notifier_call(chain[i], PM_POST_SUSPEND, NULL);
		break;
	}
	chain_depth--;
	assert(!held);
	return ret;
}

/* Devices, with their lock and devres actions (released in reverse, under the lock). */
struct device {
	struct mutex mutex;
	const void *driver;
	void *drvdata;
	struct { void (*fn)(void *data); void *data; } res[8];
	unsigned nres;
};
struct platform_device { struct device dev; };
struct device_node { int unused; };
struct of_phandle_args { struct device_node *np; };
struct dev_pm_domain_list { unsigned num_pds; };

static void device_lock(struct device *dev) { mutex_lock(&dev->mutex); }
static bool device_trylock(struct device *dev) { return mutex_trylock(&dev->mutex); }
static void device_unlock(struct device *dev) { mutex_unlock(&dev->mutex); }
static void *platform_get_drvdata(struct platform_device *pdev) { return pdev->dev.drvdata; }
static void put_device(struct device *dev) { (void)dev; }
static void of_node_put(struct device_node *np) { (void)np; }

static int devm_add_action_or_reset(struct device *dev, void (*fn)(void *), void *data)
{
	assert(dev->nres < 8);
	dev->res[dev->nres].fn = fn;
	dev->res[dev->nres].data = data;
	dev->nres++;
	return 0;
}

static void devres_release_all(struct device *dev)
{
	lockdep_assert_held(&dev->mutex);
	while (dev->nres) {
		dev->nres--;
		dev->res[dev->nres].fn(dev->res[dev->nres].data);
	}
}

/* The NHI's device: its driver data is the NHI. */
static struct platform_device nhi_pdev;

/* The port's PHY: one per port, a reference per NHI handle. */
struct phy { unsigned refs, sets; bool planned; };
static struct phy port_phy;
static bool calibrated = true;
static bool apple_atcphy_cio_sleep_supported(struct phy *phy)
{
	assert(phy == &port_phy && phy->refs);
	return calibrated;
}
static struct mutex phy_lock = { L_PHY };

static void phy_put_action(void *data)
{
	struct phy *phy = data;

	assert(phy->refs);
	phy->refs--;
}

static struct phy *devm_of_phy_get(struct device *dev, struct device_node *np, const char *name)
{
	(void)np;
	assert(!strcmp(name, "cio"));
	port_phy.refs++;
	devm_add_action_or_reset(dev, phy_put_action, &port_phy);
	return &port_phy;
}

static void apple_atcphy_cio_sleep_plan(struct phy *phy, bool planned)
{
	/* The NHI's handle: only while the NHI holds it, under the NHI's device lock. */
	assert(phy == &port_phy && phy->refs);
	lockdep_assert_held(&nhi_pdev.dev.mutex);
	mutex_lock(&phy_lock);
	phy->planned = planned;
	phy->sets += planned;
	mutex_unlock(&phy_lock);
}

/* The NHI's DART: bound once per NHI. */
static struct platform_device dart_pdev;
static int dart_cio, bind_error;
static int of_parse_phandle_with_args(struct device_node *np, const char *list, const char *cells,
				      int index, struct of_phandle_args *args)
{
	(void)np; (void)list; (void)cells; (void)index;
	args->np = NULL;
	return 0;
}
static struct platform_device *of_find_device_by_node(struct device_node *np)
{
	(void)np;
	return &dart_pdev;
}
static int apple_dart_cio_bind(struct device *dev, struct device *dart, void **cio)
{
	(void)dev; (void)dart;
	assert(calibrated);
	if (bind_error)
		return bind_error;
	*cio = &dart_cio;
	return 0;
}

struct tb_nhi { int unused; };
struct apple_cio_hw { int unused; };
static const struct apple_cio_hw apple_cio_t8132_hw, apple_cio_other_hw;
struct apple_cio {
	const struct apple_cio_hw *hw;
	struct device_node *np;
	struct dev_pm_domain_list *pd_list;
	struct mutex lock, pcie_tunnel_lock;
	bool removing, resume_recovery_failed, wake_restart_owed;
	unsigned current_cable_info;
	struct platform_device *nhi_pdev;
	struct notifier_block pm_notifier_s2idle;
	bool s2idle_asked;
	bool sleep_hibernation;
	struct work_struct pm_post_work, sleep_dp_undo_work;
	struct delayed_work sleep_restart_work;
	atomic_long_t pm_post_pending;
	bool tunnel_up;	/* model: a PCIe-C tunnel populated */
};
struct apple_nhi {
	struct device *dev;
	struct device_node *np;
	struct apple_cio *acio;
	void *tb;
	void *cio_dart;
	struct phy *cio_phy;
	struct {
		int (*router_sleep)(struct tb_nhi *nhi);
		int (*router_wake)(struct tb_nhi *nhi);
		int (*router_sleep_save)(struct tb_nhi *nhi);
		int (*router_sleep_restore)(struct tb_nhi *nhi);
		void (*router_sleep_discard)(struct tb_nhi *nhi);
	} ops;
	bool cio_cycles, cio_s2idle;
	struct notifier_block cio_pm_nb;	/* the per-NHI notifier (--old-ref) */
};

static int apple_nhi_cio_router_sleep(struct tb_nhi *nhi) { (void)nhi; return 0; }
static int apple_nhi_cio_router_wake(struct tb_nhi *nhi) { (void)nhi; return 0; }
static int apple_nhi_cio_router_sleep_save(struct tb_nhi *nhi) { (void)nhi; return 0; }
static int apple_nhi_cio_router_sleep_restore(struct tb_nhi *nhi) { (void)nhi; return 0; }
static void apple_nhi_cio_router_sleep_discard(struct tb_nhi *nhi) { (void)nhi; }
static bool tb_cio_wake_aborted(void *tb) { (void)tb; return false; }

static bool no_platform, s2idle_teardown;
static bool pm_suspend_no_platform(void) { return no_platform; }
static bool apple_cio_sleep_tears_down(struct apple_cio *acio) { (void)acio; return no_platform && s2idle_teardown; }

static struct platform_device pcie_pdev;
static struct platform_device *apple_cio_find_pcie_tunnel(struct apple_cio *acio)
{
	lockdep_assert_held(&acio->pcie_tunnel_lock);
	return acio->tunnel_up ? &pcie_pdev : NULL;
}

/* The other PM_POST_* steps the port's work can owe: this notifier defers none of them. */
#define APPLE_CIO_SLEEP_RESTART_FALLBACK_MS 10000
#define msecs_to_jiffies(ms) (ms)
static void not_deferred_here(void)
{
	fprintf(stderr, "FAIL line %d: another notifier's PM_POST step run for the s2idle plan\n", __LINE__);
	abort();
}
static bool apple_cio_sleep_dp_exit_locked(struct apple_cio *acio, bool *paused)
{
	(void)acio; (void)paused;
	not_deferred_here();
	return false;
}
static void apple_cio_sleep_dp_reopen(struct apple_cio *acio) { (void)acio; not_deferred_here(); }
static void apple_cio_pm_post_suspend_locked(struct apple_cio *acio, bool *owed, bool *early,
					     unsigned *delay)
{
	(void)acio; (void)owed; (void)early; (void)delay;
	not_deferred_here();
}
static void queue_delayed_work(int wq, struct delayed_work *dw, unsigned long delay)
{
	(void)wq; (void)dw; (void)delay;
	not_deferred_here();
}

/* For the negative control whose NHI registers a notifier: it does nothing. */
static int nhi_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	(void)nb; (void)event; (void)data;
	return NOTIFY_DONE;
}

/* ACTUAL */

static struct apple_cio acio_port;
static struct apple_nhi *nhi;
static bool dwc3_stops_host;

/* DWC3 (default priority): stops the host for a planned suspend-to-idle. */
static int dwc3_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	(void)nb; (void)data;
	if (event == PM_SUSPEND_PREPARE)
		dwc3_stops_host = port_phy.planned;
	return NOTIFY_DONE;
}
static struct notifier_block dwc3_nb = { dwc3_notify, 0 };

/* NHI probe and removal, under acio->lock from a cable start and stop, as apple_cio_start/stop. */
static void cable_start(void)
{
	static struct apple_nhi nhis[4];
	static unsigned n;

	guard(mutex)(&acio_port.lock);
	acio_port.current_cable_info = 0x10;
	assert(n < 4);
	nhi = &nhis[n++];
	memset(nhi, 0, sizeof(*nhi));
	nhi->dev = &nhi_pdev.dev;
	nhi->acio = &acio_port;
	device_lock(&nhi_pdev.dev);
	nhi_pdev.dev.driver = "thunderbolt-apple-nhi";
	nhi_pdev.dev.drvdata = nhi;
	assert(!apple_nhi_cio_bind_owner(nhi));
	acio_port.nhi_pdev = &nhi_pdev;
	device_unlock(&nhi_pdev.dev);
}

static void nhi_remove_locked(void)
{
	lockdep_assert_held(&acio_port.lock);
	device_lock(&nhi_pdev.dev);
	acio_port.nhi_pdev = NULL;
	devres_release_all(&nhi_pdev.dev);
	nhi_pdev.dev.driver = NULL;
	nhi_pdev.dev.drvdata = NULL;
	device_unlock(&nhi_pdev.dev);
	acio_port.current_cable_info = 0;
}

static void cable_stop(void)
{
	guard(mutex)(&acio_port.lock);
	nhi_remove_locked();
}

/* A PCIe-C driver behind the port: probed under the tunnel lock, removed by a stop of the port. */
static void pcie_function_cycle(void)
{
	static struct notifier_block pcie_nb = { nhi_notify, 0 };

	scoped_guard(mutex, &acio_port.pcie_tunnel_lock)
		register_pm_notifier(&pcie_nb);
	scoped_guard(mutex, &acio_port.lock) {
		guard(mutex)(&acio_port.pcie_tunnel_lock);
		unregister_pm_notifier(&pcie_nb);
	}
}

/*
 * The port's own notifier at 40: s2idle_teardown tears the NHI down inside the chain. It never
 * waits for the port's lock there either.
 */
static int teardown_notify(struct notifier_block *nb, unsigned long event, void *data)
{
	(void)nb; (void)data;
	if (event == PM_SUSPEND_PREPARE && apple_cio_sleep_tears_down(&acio_port) &&
	    acio_port.nhi_pdev) {
		if (!mutex_trylock(&acio_port.lock))
			return notifier_from_errno(-EBUSY);
		nhi_remove_locked();
		mutex_unlock(&acio_port.lock);
	}
	return NOTIFY_DONE;
}
static struct notifier_block teardown_nb = { teardown_notify, 40 };

static void acio_probe(struct apple_cio *acio)
{
	/* ACTUAL_PROBE */
	(void)acio;
}

static void acio_remove(struct apple_cio *acio)
{
	/* ACTUAL_REMOVE */
	(void)acio;
}

static int try_sleep_prepare(void)
{
	dwc3_stops_host = false;
	return call_chain(PM_SUSPEND_PREPARE);
}

static void sleep_prepare(void)
{
	int ret = try_sleep_prepare();

	assert(!ret);
}

static void sleep_post(void)
{
	call_chain(PM_POST_SUSPEND);
}

#ifndef OLD_REF
/* The port's deferred work, once the other task let go. */
static void run_pm_post_work(void)
{
	assert(acio_port.pm_post_work.pending && !contended);
	acio_port.pm_post_work.pending = false;
	apple_cio_pm_post_work(&acio_port.pm_post_work);
	assert(!held && !acio_port.pm_post_pending.v);
}

/* The locks of a suspend-to-idle's plan, each held by another task. */
static unsigned check_contended(void)
{
	static const int locks[] = { L_ACIO, L_NHI_DEV, L_TUNNEL };
	unsigned cases = 0;

	/* At PM_SUSPEND_PREPARE: refused, with nothing planned and nothing owed. */
	for (unsigned i = 0; i < 3; i++) {
		contended = 1u << locks[i];
		assert(try_sleep_prepare() == -EBUSY);
		contended = 0;
		assert(!nhi->cio_s2idle && !port_phy.planned && !dwc3_stops_host);
		assert(!acio_port.s2idle_asked && !acio_port.pm_post_work.pending);
		cases++;
	}

	/* At PM_POST_SUSPEND: the plan stays, no new sleep starts, and the work ends the plan. */
	for (unsigned i = 0; i < 2; i++) {
		sleep_prepare();
		assert(nhi->cio_s2idle && port_phy.planned && dwc3_stops_host);
		contended = 1u << locks[i];
		sleep_post();
		assert(nhi->cio_s2idle && port_phy.planned && acio_port.pm_post_work.pending);
		contended = 0;
		assert(try_sleep_prepare() == -EBUSY);
		no_platform = false;
		assert(try_sleep_prepare() == -EBUSY);
		no_platform = true;
		run_pm_post_work();
		assert(!nhi->cio_s2idle && !port_phy.planned && !acio_port.s2idle_asked);
		sleep_prepare();
		assert(nhi->cio_s2idle && port_phy.planned && dwc3_stops_host);
		sleep_post();
		assert(!port_phy.planned && !acio_port.pm_post_work.pending);
		cases++;
	}

	/* The end of the plan needs no tunnel lock. */
	sleep_prepare();
	contended = 1u << L_TUNNEL;
	sleep_post();
	contended = 0;
	assert(!port_phy.planned && !acio_port.pm_post_work.pending);
	cases++;

	/* The NHI goes, its plan with it, before the work: nothing is left to end. */
	sleep_prepare();
	contended = 1u << L_ACIO;
	sleep_post();
	contended = 0;
	cable_stop();
	assert(!port_phy.planned && !port_phy.refs);
	run_pm_post_work();
	assert(!port_phy.planned && !acio_port.s2idle_asked);
	return cases + 1;
}
#endif

static void check_unbound(bool phy_ready, int dart_error, int expected)
{
	struct apple_nhi port = { .dev = &nhi_pdev.dev, .acio = &acio_port };

	calibrated = phy_ready;
	bind_error = dart_error;
	device_lock(port.dev);
	assert(apple_nhi_cio_bind_owner(&port) == expected);
	assert(!port.cio_dart && !port.cio_cycles && !port.cio_phy);
	assert(!port.ops.router_sleep && !port.ops.router_wake);
	devres_release_all(port.dev);
	device_unlock(port.dev);
	assert(!port_phy.refs);
	calibrated = true;
	bind_error = 0;
}

int main(void)
{
	static struct dev_pm_domain_list pds = { 4 };
	unsigned cases = 0, sets, locks;

	acio_port.hw = &apple_cio_t8132_hw;
	acio_port.pd_list = &pds;
	acio_port.lock.id = L_ACIO;
	acio_port.pcie_tunnel_lock.id = L_TUNNEL;
	nhi_pdev.dev.mutex.id = L_NHI_DEV;
	register_pm_notifier(&dwc3_nb);
	register_pm_notifier(&teardown_nb);
	acio_probe(&acio_port);

#ifndef OLD_REF
	/* A partial port must not install sleep callbacks or plan a PHY cycle. */
	check_unbound(false, 0, -EOPNOTSUPP);
	check_unbound(true, -EOPNOTSUPP, -EOPNOTSUPP);
	check_unbound(true, -EPROBE_DEFER, -EPROBE_DEFER);
	cases += 3;
#endif
	cable_start();
#ifndef OLD_REF
	/* Not for the old notifier, which has to fail on the NHI's own registration. */
	pcie_function_cycle();
#endif

	/* A suspend-to-idle with a PCIe tunnel up: planned ahead of DWC3, ended after the wake. */
	acio_port.tunnel_up = true;
	no_platform = true;
	sleep_prepare();
	assert(nhi->cio_s2idle && port_phy.planned && dwc3_stops_host && plan_logs == 1);
	sleep_post();
	assert(!nhi->cio_s2idle && !port_phy.planned);
	cases++;

	/* A deep sleep takes the CIO sleep without a plan, and this notifier takes no port lock. */
	no_platform = false;
	locks = chain_port_locks;
	sleep_prepare();
	assert(!nhi->cio_s2idle && !port_phy.planned && !dwc3_stops_host);
	sleep_post();
	assert(chain_port_locks == locks);
	cases++;

	/* No PCIe tunnel, a port being removed or failed: the link stays up as before. */
	no_platform = true;
	for (unsigned bad = 0; bad < 3; bad++) {
		acio_port.tunnel_up = bad != 0;
		acio_port.removing = bad == 1;
		acio_port.resume_recovery_failed = bad == 2;
		sleep_prepare();
		assert(!nhi->cio_s2idle && !port_phy.planned && !dwc3_stops_host);
		sleep_post();
		cases++;
	}
	acio_port.removing = acio_port.resume_recovery_failed = false;

	/* The NHI goes before PM_POST_SUSPEND (an unplug handled after the wake): so does the plan. */
	acio_port.tunnel_up = true;
	sleep_prepare();
	assert(port_phy.planned);
	cable_stop();
	assert(!port_phy.planned && !port_phy.refs);
	sleep_post();
	assert(!port_phy.planned);
	cable_start();
	acio_port.tunnel_up = false;
	sleep_prepare();
	assert(!nhi->cio_s2idle && !port_phy.planned && !dwc3_stops_host);
	sleep_post();
	cases++;

	/* s2idle_teardown: the port tears its NHI down inside the chain; no plan is made for it. */
	acio_port.tunnel_up = true;
	s2idle_teardown = true;
	sets = port_phy.sets;
	sleep_prepare();
	assert(!acio_port.nhi_pdev && port_phy.sets == sets && !port_phy.planned && !dwc3_stops_host);
	sleep_post();
	s2idle_teardown = false;
	cable_start();
	sleep_prepare();
	assert(nhi->cio_s2idle && port_phy.planned && dwc3_stops_host);
	sleep_post();
	assert(!port_phy.planned);
	cases++;

	/* Another port generation registers nothing. */
	{
		unsigned len = chain_len;
		struct apple_cio other = { .hw = &apple_cio_other_hw };

		acio_probe(&other);
		assert(chain_len == len);
		acio_remove(&other);
		assert(chain_len == len);
		cases++;
	}

#ifndef OLD_REF
	cases += check_contended();
#else
	cable_stop();
#endif

	/* Port removal: the cable has stopped, the notifier goes with no lock held. */
	acio_remove(&acio_port);
	assert(chain_len == 2);
	check_order();
	cases++;
	printf("PASS %u CIO s2idle plan lifecycle cases\n", cases);
	return 0;
}
'''

PROBE = re.compile(r'\tif \(acio->hw == &apple_cio_t8132_hw\) \{\n'
                   r'\t\tacio->pm_notifier_s2idle\.notifier_call = [^\n]+\n'
                   r'\t\tacio->pm_notifier_s2idle\.priority = [^\n]+\n'
                   r'\t\tregister_pm_notifier\(&acio->pm_notifier_s2idle\);\n\t\}\n')
REMOVE = re.compile(r'\tif \(acio->hw == &apple_cio_t8132_hw\)\n'
                    r'\t\tunregister_pm_notifier\(&acio->pm_notifier_s2idle\);\n')

POST = '\t\tif (!READ_ONCE(acio->s2idle_asked))\n\t\t\treturn NOTIFY_DONE;\n\t\tplan = false;\n'
MUTATIONS = {
    # The plan stays on the PHY when the NHI goes before PM_POST_SUSPEND.
    'keep-plan-past-nhi': ('\tWRITE_ONCE(anhi->cio_s2idle, false);\n\tapple_atcphy_cio_sleep_plan(anhi->cio_phy, false);\n}',
                           '\tWRITE_ONCE(anhi->cio_s2idle, false);\n}'),
    # The plan read without the port's lock.
    'plan-without-port-lock': ('\tif (!mutex_trylock(&acio->lock)) {\n\t\tif (plan)\n', '\tif (false) {\n\t\tif (plan)\n'),
    # The plan written without the NHI held.
    'plan-without-nhi-lock': ('if (!device_trylock(&pdev->dev)) {', 'if (false) {'),
    # Waiting for a lock inside the chain again: the port's lock (an ABBA against the PCIe-C
    # drivers' registrations), the NHI's device lock and the tunnel lock.
    'port-lock-waits': ('\tif (!mutex_trylock(&acio->lock)) {\n\t\tif (plan)\n',
                        '\tmutex_lock(&acio->lock);\n\tif (false) {\n\t\tif (plan)\n'),
    'nhi-lock-waits': ('\t\tif (!device_trylock(&pdev->dev)) {\n',
                       '\t\tdevice_lock(&pdev->dev);\n\t\tif (false) {\n'),
    'tunnel-lock-waits': ('scoped_cond_guard(mutex_try, return -EBUSY, &acio->pcie_tunnel_lock)',
                          'scoped_guard(mutex, &acio->pcie_tunnel_lock)'),
    # A sleep let through without its plan because the tunnel lock was taken.
    'contended-tunnel-unplanned': ('scoped_cond_guard(mutex_try, return -EBUSY, &acio->pcie_tunnel_lock)',
                                   'scoped_cond_guard(mutex_try, return 0, &acio->pcie_tunnel_lock)'),
    # The end of the plan lost to a taken port lock, or NHI lock.
    'port-lock-loses-end': ('\t\t\treturn notifier_from_errno(-EBUSY);\n'
                            '\t\tapple_cio_defer_pm_post(acio, BIT(APPLE_CIO_PM_POST_S2IDLE));\n',
                            '\t\t\treturn notifier_from_errno(-EBUSY);\n'),
    'nhi-lock-loses-end': ('\t\t\t\treturn notifier_from_errno(-EBUSY);\n'
                           '\t\t\tapple_cio_defer_pm_post(acio, BIT(APPLE_CIO_PM_POST_S2IDLE));\n',
                           '\t\t\t\treturn notifier_from_errno(-EBUSY);\n'),
    # A new sleep started ahead of the deferred end, which would then end the new plan.
    'sleep-ahead-of-deferred-end': ('\t\tif (apple_cio_pm_post_busy(acio))\n'
                                    '\t\t\treturn notifier_from_errno(-EBUSY);\n', ''),
    # A plan made for a port torn down for the sleep.
    'plan-for-teardown': ('!pm_suspend_no_platform() || apple_cio_sleep_tears_down(acio)',
                          '!pm_suspend_no_platform()'),
    # The plan not ended after the wake.
    'plan-kept-after-wake': (POST, '\t\treturn NOTIFY_DONE;\n'),
    # Ended only if it was asked for at entry: forgetting that keeps the plan.
    'forget-asked': ('WRITE_ONCE(acio->s2idle_asked, plan);', '(void)0;'),
    # A deep sleep's entry or end waits for the port's lock (a port restart) in this notifier.
    'deep-entry-takes-port-lock': ('\t\tif (!pm_suspend_no_platform() || apple_cio_sleep_tears_down(acio))\n\t\t\treturn NOTIFY_DONE;\n\t\tplan = true;\n',
                                   '\t\tplan = pm_suspend_no_platform() && !apple_cio_sleep_tears_down(acio);\n'),
    'deep-end-takes-port-lock': (POST, '\t\tplan = false;\n'),
    # Behind DWC3's notifier, which then keeps the host.
    'plan-after-dwc3': ('acio->pm_notifier_s2idle.priority = 120;', 'acio->pm_notifier_s2idle.priority = -1;'),
    # Registered by the NHI again, under the port's lock.
    'nhi-registers-notifier': ('\t/* Planned for a suspend-to-idle by the port\'s notifier, see above. */\n\tanhi->cio_cycles = true;\n',
                               '\tanhi->cio_cycles = true;\n\tanhi->cio_pm_nb.notifier_call = nhi_notify;\n'
                               '\tregister_pm_notifier(&anhi->cio_pm_nb);\n'),
}


def show(ref, path):
    return subprocess.run(['git', '-C', str(ROOT), 'show', f'{ref}:{path}'], check=True,
                          capture_output=True, text=True).stdout


def fixture(acio, sleep):
    if 'apple_cio_s2idle_pm_notify' in acio:
        names = ((sleep, 'apple_nhi_cio_s2idle_wanted'), (sleep, 'apple_nhi_cio_s2idle_plan'),
                 (sleep, 'apple_nhi_cio_s2idle_drop'), (sleep, 'apple_nhi_cio_bind_owner'),
                 (acio, 'apple_cio_pm_post_busy'), (acio, 'apple_cio_defer_pm_post'),
                 (acio, 'apple_cio_s2idle_pm_notify'), (acio, 'apple_cio_pm_post_work'))
        enum = enumeration(acio, 'APPLE_CIO_PM_POST_S2IDLE')
        probe, remove = PROBE.search(acio), REMOVE.search(acio)
        assert probe and remove, 'the port registers and unregisters its s2idle notifier'
        probe, remove = probe.group(), remove.group()
    else:
        # The per-NHI notifier: registered by the NHI's bind, unregistered by its devres.
        names = ((sleep, 'apple_nhi_cio_s2idle_wanted'), (sleep, 'apple_nhi_cio_pm_notify'),
                 (sleep, 'apple_nhi_cio_pm_unregister'), (sleep, 'apple_nhi_cio_bind_owner'))
        probe = remove = enum = ''
    actual = enum + '\n'.join(function(src, name) for src, name in names)
    return (FIXTURE.replace('/* ACTUAL */', actual)
            .replace('\t/* ACTUAL_PROBE */\n', probe)
            .replace('\t/* ACTUAL_REMOVE */\n', remove))


def build_run(out, name, text):
    unit, binary = out / (name + '.c'), out / name
    unit.write_text(text)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                    '-Wno-unused-parameter', '-g', '-fsanitize=address,undefined',
                    str(unit), '-o', str(binary)], check=True)
    run = subprocess.run([str(binary)], capture_output=True, text=True, timeout=20)
    return {'exit': run.returncode, 'stdout': run.stdout, 'stderr': run.stderr}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--old-ref')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='cio-s2idle-plan-') as tmp:
        out = args.output or Path(tmp)
        out.mkdir(parents=True, exist_ok=True)
        if args.old_ref:
            old = fixture(show(args.old_ref, ACIO), show(args.old_ref, SLEEP))
            result = build_run(out, 'old', '#define OLD_REF\n' + old)
            print(json.dumps({'old': result}, indent=2))
            return 1 if result['exit'] else 0
        acio, sleep = (ROOT / ACIO).read_text(), (ROOT / SLEEP).read_text()
        # The NHI comes and goes with the cable under the port's lock: it registers no PM notifier.
        assert not re.search(r'\b(un)?register_pm_notifier\(', sleep), \
            'apple-cio-sleep.c (the NHI) must not (un)register a PM notifier'
        real = fixture(acio, sleep)
        results = {'real': build_run(out, 'real', real)}
        assert results['real']['exit'] == 0, results['real']
        print(results['real']['stdout'], end='')
        for name, (old, new) in MUTATIONS.items():
            assert real.count(old) == 1, name
            results[name] = build_run(out, name, real.replace(old, new))
            assert results[name]['exit'] != 0, (name, results[name])
        (out / 'receipt.json').write_text(json.dumps(results, indent=2) + '\n')
        print(f'PASS {len(MUTATIONS)} negative controls')
    return 0


if __name__ == '__main__':
    sys.exit(main())
