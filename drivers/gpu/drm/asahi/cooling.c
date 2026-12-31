// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Thermal cooling device and power-allocator actor for legacy (12.x/13.x)
 * Apple AGX GPUs.
 *
 * Thermal-framework callbacks only touch lockless atomics and the leaf
 * sample_lock; they never acquire GPU driver locks. The Rust GPU manager
 * applies the resulting P-state ceiling in update_globals().
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/ktime.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/thermal.h>

#include "cooling.h"

struct asahi_legacy_cooling {
	struct device *dev;
	struct device_node *np;
	struct mutex cdev_lock; /* serializes thermal cdev register/unregister */
	struct thermal_cooling_device *cdev;
	bool has_power_model;
	u32 base_pstate;
	u32 top_pstate;
	u32 max_state;
	u32 power_mw[ASAHI_LEGACY_COOLING_MAX_PSTATES];
	atomic_t state;
	atomic_t cur_pstate;
	atomic_t util_pct;
	atomic_t gpu_active;
	atomic64_t last_active_ns;
	spinlock_t sample_lock; /* protects per-caller power-actor samples */
	struct asahi_legacy_cooling_samples samples;
};

#if IS_ENABLED(CONFIG_THERMAL)
static int asahi_legacy_cooling_get_max(struct thermal_cooling_device *cdev,
					unsigned long *state)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;

	*state = cooling->max_state;
	return 0;
}

static int asahi_legacy_cooling_get_cur(struct thermal_cooling_device *cdev,
					unsigned long *state)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;

	*state = atomic_read(&cooling->state);
	return 0;
}

static int asahi_legacy_cooling_set_cur(struct thermal_cooling_device *cdev,
					unsigned long state)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;

	if (state > cooling->max_state)
		return -EINVAL;
	atomic_set(&cooling->state, state);
	return 0;
}

static u32
asahi_legacy_cooling_live_load(struct asahi_legacy_cooling *cooling)
{
	bool active = atomic_read(&cooling->gpu_active) != 0;
	u32 util_pct = atomic_read(&cooling->util_pct);
	u64 last_active_ns = atomic64_read(&cooling->last_active_ns);

	return asahi_legacy_cooling_effective_load(active, util_pct,
						   last_active_ns,
						   ktime_get_ns());
}

static int
asahi_legacy_cooling_get_requested_power(struct thermal_cooling_device *cdev,
					 u32 *power)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;
	u32 cur_pstate = atomic_read(&cooling->cur_pstate);
	u32 load = asahi_legacy_cooling_live_load(cooling);

	spin_lock(&cooling->sample_lock);
	asahi_legacy_cooling_sample_record(&cooling->samples, current, load);
	spin_unlock(&cooling->sample_lock);

	*power = asahi_legacy_cooling_requested_mw(cooling->power_mw,
						   cooling->base_pstate,
						   cooling->top_pstate,
						   cur_pstate, load);
	return 0;
}

static int asahi_legacy_cooling_state2power(struct thermal_cooling_device *cdev,
					    unsigned long state, u32 *power)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;
	u32 pstate;

	if (state > cooling->max_state)
		return -EINVAL;
	pstate = asahi_legacy_cooling_pstate(cooling->base_pstate,
					     cooling->top_pstate, state);
	*power = cooling->power_mw[pstate];
	return 0;
}

static int asahi_legacy_cooling_power2state(struct thermal_cooling_device *cdev,
					    u32 power, unsigned long *state)
{
	struct asahi_legacy_cooling *cooling = cdev->devdata;
	u32 load;
	bool have_sample;

	spin_lock(&cooling->sample_lock);
	have_sample = asahi_legacy_cooling_sample_take(&cooling->samples,
						       current, &load);
	spin_unlock(&cooling->sample_lock);
	if (!have_sample)
		load = asahi_legacy_cooling_live_load(cooling);

	*state = asahi_legacy_cooling_power_to_state(cooling->power_mw,
						     cooling->base_pstate,
						     cooling->top_pstate,
						     power, load);
	return 0;
}

static const struct thermal_cooling_device_ops asahi_legacy_cooling_ops = {
	.get_max_state = asahi_legacy_cooling_get_max,
	.get_cur_state = asahi_legacy_cooling_get_cur,
	.set_cur_state = asahi_legacy_cooling_set_cur,
};

static const struct thermal_cooling_device_ops asahi_legacy_power_cooling_ops = {
	.get_max_state = asahi_legacy_cooling_get_max,
	.get_cur_state = asahi_legacy_cooling_get_cur,
	.set_cur_state = asahi_legacy_cooling_set_cur,
	.get_requested_power = asahi_legacy_cooling_get_requested_power,
	.state2power = asahi_legacy_cooling_state2power,
	.power2state = asahi_legacy_cooling_power2state,
};
#endif

struct asahi_legacy_cooling *
asahi_legacy_cooling_create(struct device *dev, u32 base_pstate, u32 top_pstate,
			    const u32 *power_mw, u32 nr_pstates)
{
	struct asahi_legacy_cooling *cooling;
	u32 count;

	if (!IS_ENABLED(CONFIG_THERMAL) || !dev || !dev->of_node)
		return NULL;
	if (base_pstate < 1)
		base_pstate = 1;
	if (!nr_pstates || top_pstate >= nr_pstates ||
	    top_pstate >= ASAHI_LEGACY_COOLING_MAX_PSTATES ||
	    top_pstate <= base_pstate)
		return NULL;

	cooling = kzalloc_obj(*cooling, GFP_KERNEL);
	if (!cooling)
		return NULL;

	cooling->dev = dev;
	cooling->np = of_node_get(dev->of_node);
	mutex_init(&cooling->cdev_lock);
	spin_lock_init(&cooling->sample_lock);
	cooling->base_pstate = base_pstate;
	cooling->top_pstate = top_pstate;
	cooling->max_state = asahi_legacy_cooling_max_state(base_pstate,
							    top_pstate);
	count = min_t(u32, nr_pstates, ASAHI_LEGACY_COOLING_MAX_PSTATES);
	if (power_mw)
		memcpy(cooling->power_mw, power_mw, count * sizeof(*power_mw));
	cooling->has_power_model =
		asahi_legacy_cooling_table_valid(cooling->power_mw,
						 cooling->base_pstate,
						 cooling->top_pstate);
	atomic_set(&cooling->state, 0);
	atomic_set(&cooling->cur_pstate, base_pstate);
	atomic_set(&cooling->util_pct, 0);
	atomic_set(&cooling->gpu_active, 0);
	atomic64_set(&cooling->last_active_ns, 0);
	return cooling;
}

int asahi_legacy_cooling_register(struct asahi_legacy_cooling *cooling)
{
#if IS_ENABLED(CONFIG_THERMAL)
	const struct thermal_cooling_device_ops *ops;
	struct thermal_cooling_device *cdev;

	if (!cooling)
		return 0;

	mutex_lock(&cooling->cdev_lock);
	if (cooling->cdev) {
		mutex_unlock(&cooling->cdev_lock);
		return 0;
	}
	ops = cooling->has_power_model ? &asahi_legacy_power_cooling_ops :
					 &asahi_legacy_cooling_ops;
	cdev = thermal_of_cooling_device_register(cooling->np, 0, "asahi-gpu",
						  cooling, ops);
	if (IS_ERR(cdev)) {
		int ret = PTR_ERR(cdev);

		mutex_unlock(&cooling->cdev_lock);
		return ret;
	}
	cooling->cdev = cdev;
	mutex_unlock(&cooling->cdev_lock);

	if (cooling->has_power_model)
		dev_info(cooling->dev,
			 "cooling power actor active (%u states, P%u..P%u, %u..%u mW)\n",
			 cooling->max_state + 1, cooling->base_pstate,
			 cooling->top_pstate,
			 cooling->power_mw[cooling->base_pstate],
			 cooling->power_mw[cooling->top_pstate]);
	else
		dev_info(cooling->dev,
			 "cooling device active (%u states, P%u..P%u)\n",
			 cooling->max_state + 1, cooling->base_pstate,
			 cooling->top_pstate);
#else
	(void)cooling;
#endif
	return 0;
}

void asahi_legacy_cooling_unregister(struct asahi_legacy_cooling *cooling)
{
	struct thermal_cooling_device *cdev;

	if (!cooling)
		return;

	mutex_lock(&cooling->cdev_lock);
	cdev = cooling->cdev;
	cooling->cdev = NULL;
	mutex_unlock(&cooling->cdev_lock);

#if IS_ENABLED(CONFIG_THERMAL)
	if (cdev)
		thermal_cooling_device_unregister(cdev);
#else
	(void)cdev;
#endif
	atomic_set(&cooling->state, 0);
}

void asahi_legacy_cooling_free(struct asahi_legacy_cooling *cooling)
{
	if (!cooling)
		return;

	asahi_legacy_cooling_unregister(cooling);
	of_node_put(cooling->np);
	kfree(cooling);
}

u32 asahi_legacy_cooling_ceiling(const struct asahi_legacy_cooling *cooling)
{
	unsigned long state;

	if (!cooling)
		return 0;

	state = atomic_read(&cooling->state);
	return asahi_legacy_cooling_pstate(cooling->base_pstate,
					   cooling->top_pstate, state);
}

void asahi_legacy_cooling_set_active(struct asahi_legacy_cooling *cooling,
				     bool active)
{
	if (!cooling)
		return;

	atomic_set(&cooling->gpu_active, active ? 1 : 0);
	atomic64_set(&cooling->last_active_ns, ktime_get_ns());
}

void asahi_legacy_cooling_set_pstate(struct asahi_legacy_cooling *cooling,
				     u32 pstate)
{
	if (!cooling)
		return;

	pstate = clamp(pstate, cooling->base_pstate, cooling->top_pstate);
	atomic_set(&cooling->cur_pstate, pstate);
}

void asahi_legacy_cooling_set_util(struct asahi_legacy_cooling *cooling,
				   u32 util_pct)
{
	if (!cooling)
		return;

	util_pct = min_t(u32, util_pct, 100U);
	atomic_set(&cooling->util_pct, util_pct);
	if (util_pct && atomic_read(&cooling->gpu_active))
		atomic64_set(&cooling->last_active_ns, ktime_get_ns());
}

void asahi_legacy_cooling_clear_load(struct asahi_legacy_cooling *cooling)
{
	if (!cooling)
		return;

	atomic_set(&cooling->gpu_active, 0);
	atomic_set(&cooling->util_pct, 0);
	atomic_set(&cooling->cur_pstate, cooling->base_pstate);
	atomic64_set(&cooling->last_active_ns, 0);
}
