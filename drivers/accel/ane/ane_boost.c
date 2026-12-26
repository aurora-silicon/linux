// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Engine-busy CPU cluster boost.
 *
 * Bandwidth-bound programs run at a speed set by the CPU cluster
 * p-states. On T8103, with a mostly-sleeping submitter at normal
 * priority, some submits run about twice as long as normal, while the
 * submitter's CPU time and run delay stay unchanged; with both clusters
 * pinned at their top p-state (performance governor, or SCHED_FIFO for
 * the submitter, which schedutil boosts the same way) the slow submits
 * disappear. A single long program slows down as well if the QoS
 * lapses before it completes, so the hold must last from submit start
 * to completion, and the idle delay counts from completion. The likely
 * mechanism is the second p-state field apple-soc-cpufreq writes with
 * the cluster p-state on T8103 only (DVFS_CMD PS2, has_ps2); the
 * memory-controller tuning its author named as unimplemented is still
 * absent from the tree. Whatever the field drives, the cure is the
 * cluster p-state, which cpufreq lets a driver request.
 *
 * So hold a min-frequency QoS at the top of every cpufreq policy while a
 * submit runs, and drop it boost_idle_ms after the last one completes.
 * The QoS goes through cpufreq's own constraint object, so it composes
 * with any governor and never touches the DVFS registers.
 */
#include <linux/cpufreq.h>
#include <linux/jiffies.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include "ane.h"

static unsigned int boost_idle_ms = 100;
module_param(boost_idle_ms, uint, 0644);
MODULE_PARM_DESC(boost_idle_ms,
		 "hold every CPU cluster at its top p-state while a submit runs and this long after the last one completes (0 = off)");

/* Lock held. */
static void ane_boost_apply_locked(struct ane_boost *b, bool on)
{
	int i;

	for (i = 0; i < b->nslots; i++) {
		struct ane_boost_slot *slot = &b->slots[i];

		if (!slot->policy)
			continue;
		freq_qos_update_request(&slot->req,
					on ? slot->max_freq :
					     FREQ_QOS_MIN_DEFAULT_VALUE);
	}
}

/* Lock held. */
static void ane_boost_add_locked(struct ane_boost *b,
				 struct cpufreq_policy *policy)
{
	int i, slot = -1;
	s32 target;

	for (i = 0; i < b->nslots; i++) {
		if (b->slots[i].policy == policy)
			return;
		if (slot < 0 && !b->slots[i].policy)
			slot = i;
	}
	if (slot < 0)
		return;
	target = b->on ? policy->cpuinfo.max_freq : FREQ_QOS_MIN_DEFAULT_VALUE;
	if (freq_qos_add_request(&policy->constraints, &b->slots[slot].req,
				 FREQ_QOS_MIN, target) < 0)
		return;
	kobject_get(&policy->kobj);
	b->slots[slot].policy = policy;
	b->slots[slot].max_freq = policy->cpuinfo.max_freq;
}

/* Lock held. */
static void ane_boost_remove_slot_locked(struct ane_boost_slot *slot)
{
	struct cpufreq_policy *policy = slot->policy;

	if (!policy)
		return;
	freq_qos_remove_request(&slot->req);
	kobject_put(&policy->kobj);
	slot->policy = NULL;
	slot->max_freq = 0;
}

/* Lock held. */
static void ane_boost_remove_locked(struct ane_boost *b,
				    struct cpufreq_policy *policy)
{
	int i;

	for (i = 0; i < b->nslots; i++) {
		if (b->slots[i].policy == policy) {
			ane_boost_remove_slot_locked(&b->slots[i]);
			return;
		}
	}
}

static int ane_boost_policy_cb(struct notifier_block *nb, unsigned long event,
			       void *data)
{
	struct ane_boost *b = container_of(nb, struct ane_boost, nb);
	struct cpufreq_policy *policy = data;

	mutex_lock(&b->lock);
	if (event == CPUFREQ_REMOVE_POLICY) {
		ane_boost_remove_locked(b, policy);
	} else if (event == CPUFREQ_CREATE_POLICY &&
		   !atomic_read(&b->stopping)) {
		ane_boost_add_locked(b, policy);
	} else {
		mutex_unlock(&b->lock);
		return NOTIFY_DONE;
	}
	mutex_unlock(&b->lock);
	return NOTIFY_OK;
}

static void ane_boost_off_work(struct work_struct *work)
{
	struct ane_device *ane =
		container_of(work, struct ane_device, boost.off.work);
	struct ane_boost *b = &ane->boost;
	unsigned long now, deadline;

	mutex_lock(&b->lock);
	/*
	 * A submit that began after this expiry was armed keeps the boost on
	 * until its own completion re-arms the drop. If boost_idle_ms grew or
	 * a later completion pushed b->last_end forward, re-arm for the
	 * remaining delay so the boost cannot stay pinned indefinitely.
	 */
	if (b->on && !b->busy) {
		now = jiffies;
		deadline = b->last_end +
			   msecs_to_jiffies(READ_ONCE(boost_idle_ms));
		if (time_after_eq(now, deadline)) {
			ane_boost_apply_locked(b, false);
			b->on = false;
		} else {
			mod_delayed_work(system_dfl_wq, &b->off,
					 deadline - now);
		}
	}
	mutex_unlock(&b->lock);
}

/* Engine lock held: submits never overlap, so busy is a flag. */
void ane_boost_begin(struct ane_device *ane)
{
	struct ane_boost *b = &ane->boost;

	if (!b->slots || !READ_ONCE(boost_idle_ms))
		return;
	mutex_lock(&b->lock);
	b->busy = true;
	if (!b->on) {
		ane_boost_apply_locked(b, true);
		b->on = true;
	}
	mutex_unlock(&b->lock);
}

void ane_boost_end(struct ane_device *ane)
{
	struct ane_boost *b = &ane->boost;

	if (!b->slots)
		return;
	mutex_lock(&b->lock);
	b->busy = false;
	b->last_end = jiffies;
	if (b->on)
		mod_delayed_work(system_dfl_wq, &b->off,
				 msecs_to_jiffies(READ_ONCE(boost_idle_ms)));
	mutex_unlock(&b->lock);
}

void ane_boost_suspend(struct ane_device *ane)
{
	struct ane_boost *b = &ane->boost;
	bool force = ane->recovering || ane->sleep_wedged;

	if (!b->slots)
		return;
	cancel_delayed_work_sync(&b->off);
	mutex_lock(&b->lock);
	if (force)
		b->busy = false;
	if (b->on && !b->busy) {
		ane_boost_apply_locked(b, false);
		b->on = false;
	}
	mutex_unlock(&b->lock);
}

int ane_boost_init(struct ane_device *ane)
{
	struct ane_boost *b = &ane->boost;
	int cpu, ret;

	mutex_init(&b->lock);
	INIT_DELAYED_WORK(&b->off, ane_boost_off_work);
	atomic_set(&b->stopping, 0);
	b->nb.notifier_call = ane_boost_policy_cb;
	b->nb_registered = false;
	b->busy = false;
	b->on = false;
	b->nslots = num_possible_cpus();
	b->slots = kcalloc(b->nslots, sizeof(*b->slots), GFP_KERNEL);
	if (!b->slots) {
		b->nslots = 0;
		return -ENOMEM;
	}

	ret = cpufreq_register_notifier(&b->nb, CPUFREQ_POLICY_NOTIFIER);
	if (ret) {
		kfree(b->slots);
		b->slots = NULL;
		b->nslots = 0;
		return ret;
	}
	b->nb_registered = true;

	/*
	 * Match the cpufreq notifier lock order (policy->rwsem -> b->lock) and
	 * recheck under b->lock so a concurrent CPUFREQ_REMOVE_POLICY cannot
	 * leave a dead policy tracked after teardown.
	 */
	for_each_possible_cpu(cpu) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct cpufreq_policy *current_pol;

		if (!policy)
			continue;
		down_read(&policy->rwsem);
		mutex_lock(&b->lock);
		current_pol = cpufreq_cpu_get(cpu);
		if (current_pol == policy &&
		    freq_qos_request_active(&policy->max_freq_req))
			ane_boost_add_locked(b, policy);
		if (current_pol)
			cpufreq_cpu_put(current_pol);
		mutex_unlock(&b->lock);
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
	return 0;
}

void ane_boost_exit(struct ane_device *ane)
{
	struct ane_boost *b = &ane->boost;
	int i;

	if (!b->slots)
		return;
	atomic_set(&b->stopping, 1);
	disable_delayed_work_sync(&b->off);
	if (b->nb_registered) {
		cpufreq_unregister_notifier(&b->nb, CPUFREQ_POLICY_NOTIFIER);
		b->nb_registered = false;
	}
	mutex_lock(&b->lock);
	for (i = 0; i < b->nslots; i++)
		ane_boost_remove_slot_locked(&b->slots[i]);
	b->on = false;
	b->busy = false;
	mutex_unlock(&b->lock);
	kfree(b->slots);
	b->slots = NULL;
	b->nslots = 0;
}

#if IS_ENABLED(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include "ane_boost_test.c"
#endif
