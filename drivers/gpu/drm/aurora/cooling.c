// SPDX-License-Identifier: GPL-2.0-only
/*
 * Thermal cooling device and PMP / SoC thermal-zone backstop for Classic
 * Apple Silicon AGX GPUs in drm/aurora (ported from drm/asahi g16/glue.c).
 *
 * Thermal-framework callbacks only publish requests into atomics and never
 * acquire any GPU lock. Telemetry polling runs outside the GPU lock in a
 * freezable workqueue; sampling is IRQ-safe so ClassicPower's spinlock can
 * read the latest thermal ceiling before publishing GLOBALS p-state selectors.
 */

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/minmax.h>
#include <linux/of.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/pmp-cooling.h>
#include <linux/soc/apple/pmp-telemetry.h>

#include "../asahi/g16/power_actor.h"

struct aurora_cooling;

int aurora_cooling_register(struct device *dev, struct aurora_cooling **out);
int aurora_cooling_bind_cdev(struct aurora_cooling *cooling, struct device *dev,
			     const u32 *freqs_mhz, u32 rows);
void aurora_cooling_update_load(struct aurora_cooling *cooling, u32 pstate,
				u32 util_pct, bool active);
void aurora_cooling_clear_load(struct aurora_cooling *cooling);
void aurora_cooling_unregister(struct aurora_cooling *cooling);
bool aurora_cooling_has_pmp(const struct aurora_cooling *cooling);
bool aurora_cooling_arm_startup(struct aurora_cooling *cooling);
u32 aurora_cooling_startup_poll_ms(const struct aurora_cooling *cooling);
int aurora_cooling_sample(struct aurora_cooling *cooling, u64 now, bool idle,
			  s64 *temperature, u32 *governor, u32 *power,
			  u32 *backstop, u64 *zone_seq, s64 *release_mc,
			  s64 *hot_mc, s64 *critical_mc,
			  bool *limits_valid, bool *zone_reconfirm);

#if IS_REACHABLE(CONFIG_THERMAL) || IS_REACHABLE(CONFIG_APPLE_PMP)

#define AURORA_COOLING_MAX		8
#define AURORA_ZONE_POLL_FAST_MS	250
#define AURORA_ZONE_POLL_IDLE_MS	1000
#define AURORA_ZONE_STALE_NS		3000000000ULL

#if IS_REACHABLE(CONFIG_THERMAL)
static const char * const aurora_die_zones[] = {
	"macsmc_soc_die",
	"apple_pmp_hotspot",
};

struct aurora_zone_trips {
	long release_mc;
	long hot_mc;
	long critical_mc;
	long max_passive_mc;
	bool have_hot;
	bool have_critical;
};
#endif

struct aurora_cooling {
	atomic_t state;
	struct apple_pmp_gpu *pmp;
	struct device_node *pmp_node;
	struct apple_pmp_cooling policy;
	struct thermal_cooling_device *cdev;
	u64 valid_ns;
	long valid_mc;
	spinlock_t zone_lock;
	struct delayed_work zone_poll;
	atomic_t zone_active;
	atomic_t stopping;
	u64 zone_seq;
	u64 zone_ns;
	long zone_mc;
	long zone_release_mc;
	long zone_hot_mc;
	long zone_critical_mc;
	bool zone_limits_valid;
	bool zone_reconfirm;
	int zone_err;
	bool startup_sampling;
	/*
	 * Power model for the power_allocator governor (as drm/asahi g16,
	 * linux#4431): per-p-state power from the GPU OPP table, the published
	 * p-state and the governor's load, fed by aurora_cooling_update_load().
	 */
	u32 max_state;
	u32 top_pstate;
	bool has_power_model;
	u32 power_mw[ASAHI_G16_POWER_MAX_PSTATES + 1];
	atomic_t cur_pstate;
	atomic_t util_pct;
	atomic_t gpu_active;
	atomic64_t last_active_ns;
	spinlock_t sample_lock;
	struct asahi_g16_power_samples samples;
};

#if IS_REACHABLE(CONFIG_THERMAL)
static int aurora_cooling_max(struct thermal_cooling_device *cdev,
			      unsigned long *state)
{
	struct aurora_cooling *cooling = cdev->devdata;

	*state = cooling->max_state;
	return 0;
}

static int aurora_cooling_get(struct thermal_cooling_device *cdev,
			      unsigned long *state)
{
	struct aurora_cooling *cooling = cdev->devdata;

	*state = atomic_read(&cooling->state);
	return 0;
}

static int aurora_cooling_set(struct thermal_cooling_device *cdev,
			      unsigned long state)
{
	struct aurora_cooling *cooling = cdev->devdata;

	if (state > cooling->max_state)
		return -EINVAL;
	atomic_set(&cooling->state, state);
	return 0;
}

static u32 aurora_cooling_live_load(struct aurora_cooling *cooling)
{
	bool active = atomic_read(&cooling->gpu_active) != 0;
	u32 util_pct = atomic_read(&cooling->util_pct);
	u64 last_active_ns = atomic64_read(&cooling->last_active_ns);

	return asahi_g16_power_effective_load(active, util_pct, last_active_ns,
					      ktime_get_ns());
}

static int aurora_cooling_get_requested_power(struct thermal_cooling_device *cdev,
					      u32 *power)
{
	struct aurora_cooling *cooling = cdev->devdata;
	u32 cur_pstate = atomic_read(&cooling->cur_pstate);
	u32 load = aurora_cooling_live_load(cooling);

	spin_lock(&cooling->sample_lock);
	asahi_g16_power_sample_record(&cooling->samples, current, load);
	spin_unlock(&cooling->sample_lock);

	*power = asahi_g16_power_requested_mw(cooling->power_mw,
					      cooling->top_pstate, cur_pstate,
					      load);
	return 0;
}

static int aurora_cooling_state2power(struct thermal_cooling_device *cdev,
				      unsigned long state, u32 *power)
{
	struct aurora_cooling *cooling = cdev->devdata;
	u32 pstate;

	if (state > cooling->max_state)
		return -EINVAL;
	pstate = asahi_g16_power_cooling_pstate(cooling->top_pstate, state);
	*power = cooling->power_mw[pstate];
	return 0;
}

static int aurora_cooling_power2state(struct thermal_cooling_device *cdev,
				      u32 power, unsigned long *state)
{
	struct aurora_cooling *cooling = cdev->devdata;
	u32 load;
	bool have_sample;

	spin_lock(&cooling->sample_lock);
	have_sample = asahi_g16_power_sample_take(&cooling->samples, current,
						  &load);
	spin_unlock(&cooling->sample_lock);
	if (!have_sample)
		load = aurora_cooling_live_load(cooling);

	*state = asahi_g16_power_to_state(cooling->power_mw,
					  cooling->top_pstate, power, load);
	return 0;
}

static const struct thermal_cooling_device_ops aurora_cooling_ops = {
	.get_max_state = aurora_cooling_max,
	.get_cur_state = aurora_cooling_get,
	.set_cur_state = aurora_cooling_set,
};

static const struct thermal_cooling_device_ops aurora_power_cooling_ops = {
	.get_max_state = aurora_cooling_max,
	.get_cur_state = aurora_cooling_get,
	.set_cur_state = aurora_cooling_set,
	.get_requested_power = aurora_cooling_get_requested_power,
	.state2power = aurora_cooling_state2power,
	.power2state = aurora_cooling_power2state,
};

/*
 * Per-p-state power (mW) from the GPU's operating-points-v2 table, matched
 * by frequency: freqs_mhz[s] for s = 1..top, as drm/asahi g16 does.
 */
static bool aurora_cooling_load_opp_power(struct device *dev,
					  const u32 *freqs_mhz, u32 top,
					  u32 *power_mw)
{
	struct device_node *opp_np, *child;
	u32 s;

	if (!freqs_mhz || top < 2 || top > ASAHI_G16_POWER_MAX_PSTATES)
		return false;
	opp_np = of_parse_phandle(dev->of_node, "operating-points-v2", 0);
	if (!opp_np)
		return false;

	memset(power_mw, 0, (ASAHI_G16_POWER_MAX_PSTATES + 1) * sizeof(*power_mw));
	for_each_available_child_of_node(opp_np, child) {
		u64 hz = 0;
		u32 uw = 0, mw;

		if (of_property_read_u64(child, "opp-hz", &hz) || !hz)
			continue;
		if (of_property_read_u32(child, "opp-microwatt", &uw) || !uw)
			continue;
		mw = DIV_ROUND_UP(uw, 1000);
		for (s = 1; s <= top; s++) {
			if ((u64)freqs_mhz[s] * 1000000ULL == hz &&
			    mw > power_mw[s])
				power_mw[s] = mw;
		}
	}
	of_node_put(opp_np);

	return asahi_g16_power_table_valid(power_mw, top);
}

static int aurora_zone_trip_cb(struct thermal_trip *trip, void *data)
{
	struct aurora_zone_trips *t = data;
	long temp = trip->temperature;
	long hyst = trip->hysteresis;

	if (temp == THERMAL_TEMP_INVALID || temp <= 0)
		return 0;

	switch (trip->type) {
	case THERMAL_TRIP_PASSIVE:
		if (temp > t->max_passive_mc)
			t->max_passive_mc = temp;
		fallthrough;
	case THERMAL_TRIP_ACTIVE:
		if (!t->have_hot || temp < t->hot_mc) {
			t->hot_mc = temp;
			t->release_mc = (hyst >= 0 && hyst < temp) ?
					temp - hyst : 0;
			t->have_hot = true;
		}
		break;
	case THERMAL_TRIP_HOT:
	case THERMAL_TRIP_CRITICAL:
		if (!t->have_critical || temp < t->critical_mc) {
			t->critical_mc = temp;
			t->have_critical = true;
		}
		break;
	default:
		break;
	}
	return 0;
}

static bool aurora_zone_limits_valid(struct aurora_zone_trips *trips)
{
	if (!trips->have_critical && trips->have_hot &&
	    trips->max_passive_mc > trips->hot_mc) {
		trips->critical_mc = trips->max_passive_mc;
		trips->have_critical = true;
	}
	return trips->have_hot && trips->have_critical &&
	       trips->release_mc > 0 && trips->release_mc <= trips->hot_mc &&
	       trips->critical_mc > trips->hot_mc;
}

static void aurora_zone_poll_fn(struct work_struct *work)
{
	struct aurora_cooling *cooling =
		container_of(to_delayed_work(work), struct aurora_cooling,
			     zone_poll);
	unsigned long flags;
	long hottest = 0;
	long release_mc = 0;
	long hot_mc = 0;
	long critical_mc = 0;
	bool found = false;
	bool have_limits = false;
	bool limits_valid = true;
	int ret = -ENODEV;
	unsigned int i;
	unsigned int delay_ms;

	if (atomic_read(&cooling->stopping))
		return;

	for (i = 0; i < ARRAY_SIZE(aurora_die_zones); i++) {
		struct aurora_zone_trips trips = {};
		int temp, err;

		err = thermal_zone_get_temp_and_trips(aurora_die_zones[i],
						      &temp, aurora_zone_trip_cb,
						      &trips);
		if (!err) {
			if (!found || temp > hottest)
				hottest = temp;
			found = true;

			if (!aurora_zone_limits_valid(&trips)) {
				limits_valid = false;
			} else if (!have_limits) {
				release_mc = trips.release_mc;
				hot_mc = trips.hot_mc;
				critical_mc = trips.critical_mc;
				have_limits = true;
			} else {
				release_mc = min(release_mc, trips.release_mc);
				hot_mc = min(hot_mc, trips.hot_mc);
				critical_mc = min(critical_mc, trips.critical_mc);
			}
		} else if (err != -ENODEV) {
			ret = err;
			found = false;
			limits_valid = false;
			break;
		}
	}
	if (found)
		ret = 0;
	if (!found || !have_limits || !limits_valid || release_mc <= 0 ||
	    release_mc > hot_mc || critical_mc <= hot_mc)
		limits_valid = false;

	spin_lock_irqsave(&cooling->zone_lock, flags);
	cooling->zone_seq++;
	cooling->zone_ns = ktime_get_ns();
	cooling->zone_mc = found ? hottest : 0;
	cooling->zone_release_mc = limits_valid ? release_mc : 0;
	cooling->zone_hot_mc = limits_valid ? hot_mc : 0;
	cooling->zone_critical_mc = limits_valid ? critical_mc : 0;
	cooling->zone_limits_valid = limits_valid;
	cooling->zone_err = ret;
	/*
	 * Retain hard faults/trips across idle intervals so a later cool poll
	 * cannot erase a clamp before the GPU governor observes it.
	 */
	if (ret || !limits_valid || hottest <= 0 || hottest >= critical_mc)
		cooling->zone_reconfirm = true;
	spin_unlock_irqrestore(&cooling->zone_lock, flags);

	if (atomic_read(&cooling->stopping))
		return;

	delay_ms = (ret || !limits_valid || atomic_read(&cooling->zone_active) ||
		    hottest >= release_mc) ?
			   AURORA_ZONE_POLL_FAST_MS :
			   AURORA_ZONE_POLL_IDLE_MS;
	queue_delayed_work(system_freezable_wq, &cooling->zone_poll,
			   msecs_to_jiffies(delay_ms));
}
#endif

int aurora_cooling_register(struct device *dev, struct aurora_cooling **out)
{
	struct aurora_cooling *cooling;
#if IS_REACHABLE(CONFIG_APPLE_PMP)
	int ret;
#endif

	*out = NULL;
	if (!dev)
		return 0;

	cooling = kzalloc(sizeof(*cooling), GFP_KERNEL);
	if (!cooling)
		return -ENOMEM;

	apple_pmp_cooling_init(&cooling->policy);
	spin_lock_init(&cooling->zone_lock);
	spin_lock_init(&cooling->sample_lock);
	cooling->zone_err = -ENODATA;
	cooling->max_state = AURORA_COOLING_MAX;
	atomic_set(&cooling->cur_pstate, 1);

#if IS_REACHABLE(CONFIG_APPLE_PMP)
	cooling->pmp_node = of_parse_phandle(dev->of_node, "apple,pmp", 0);
	if (cooling->pmp_node && (!of_device_is_available(cooling->pmp_node) ||
				  !apple_pmp_telemetry_supported(cooling->pmp_node))) {
		of_node_put(cooling->pmp_node);
		cooling->pmp_node = NULL;
	}
	if (cooling->pmp_node) {
		cooling->pmp = apple_pmp_gpu_get(dev);
		if (PTR_ERR(cooling->pmp) == -ENODEV) {
			of_node_put(cooling->pmp_node);
			cooling->pmp_node = NULL;
			cooling->pmp = NULL;
		} else if (IS_ERR(cooling->pmp)) {
			ret = dev_err_probe(dev, PTR_ERR(cooling->pmp),
					    "PMP telemetry from %pOF unavailable\n",
					    cooling->pmp_node);
			of_node_put(cooling->pmp_node);
			kfree(cooling);
			return ret;
		}
	}
#endif

	/*
	 * Start governor state at 0; PMP hotspot backstop and PMP power-budget
	 * telemetry already fail closed until live telemetry confirms cool
	 * conditions, whereas leaving governor state at AURORA_COOLING_MAX
	 * would permanently clamp the GPU to S1 when CONFIG_THERMAL is absent
	 * or cooling-device registration fails.
	 */
	atomic_set(&cooling->state, 0);

#if IS_REACHABLE(CONFIG_THERMAL)
	INIT_DELAYED_WORK(&cooling->zone_poll, aurora_zone_poll_fn);
	if (!cooling->pmp_node) {
		atomic_set(&cooling->zone_active, 1);
		queue_delayed_work(system_freezable_wq, &cooling->zone_poll, 0);
	}
#else
	if (!cooling->pmp_node) {
		/* Neither PMP telemetry nor thermal zones are reachable: do not leave a
		 * non-polling ZoneBackstop permanently fail-closed at S1. */
		kfree(cooling);
		return 0;
	}
#endif

	*out = cooling;
	return 0;
}

int aurora_cooling_bind_cdev(struct aurora_cooling *cooling, struct device *dev,
			     const u32 *freqs_mhz, u32 rows)
{
#if IS_REACHABLE(CONFIG_THERMAL)
	const struct thermal_cooling_device_ops *ops = &aurora_cooling_ops;
	u32 top = rows > 1 ? min_t(u32, rows - 1, ASAHI_G16_POWER_MAX_PSTATES) : 0;

	if (!cooling || !dev || cooling->cdev)
		return 0;
	cooling->top_pstate = top;
	if (aurora_cooling_load_opp_power(dev, freqs_mhz, top, cooling->power_mw)) {
		/*
		 * State s caps the GPU at p-state top - s (cooling_ceiling() in
		 * power.rs), so the power model covers states 0..top - 1.
		 */
		cooling->max_state = asahi_g16_power_max_state(top);
		ops = &aurora_power_cooling_ops;
		WRITE_ONCE(cooling->has_power_model, true);
		dev_info(dev,
			 "Aurora GPU: cooling power actor active (%u states, %u..%u mW)\n",
			 cooling->max_state + 1, cooling->power_mw[1],
			 cooling->power_mw[top]);
	} else {
		cooling->max_state = AURORA_COOLING_MAX;
		dev_info(dev,
			 "Aurora GPU: no GPU power table for %u p-states; cooling device has no power model\n",
			 top);
	}
	cooling->cdev = thermal_of_cooling_device_register(dev->of_node, 0,
							   "aurora-gpu",
							   cooling, ops);
	if (IS_ERR(cooling->cdev)) {
		int ret = PTR_ERR(cooling->cdev);

		cooling->cdev = NULL;
		/* No cooling device: stop the load feed and report the plain state range. */
		WRITE_ONCE(cooling->has_power_model, false);
		cooling->max_state = AURORA_COOLING_MAX;
		return ret;
	}
#endif
	return 0;
}

void aurora_cooling_update_load(struct aurora_cooling *cooling, u32 pstate,
				u32 util_pct, bool active)
{
	if (!cooling || !READ_ONCE(cooling->has_power_model))
		return;
	atomic_set(&cooling->cur_pstate, pstate);
	atomic_set(&cooling->util_pct, min_t(u32, util_pct, 100));
	atomic_set(&cooling->gpu_active, active ? 1 : 0);
	if (active)
		atomic64_set(&cooling->last_active_ns, ktime_get_ns());
}

/* The GPU stopped (fail-stop): report no load, without the idle hold. */
void aurora_cooling_clear_load(struct aurora_cooling *cooling)
{
	if (!cooling || !READ_ONCE(cooling->has_power_model))
		return;
	atomic_set(&cooling->gpu_active, 0);
	atomic_set(&cooling->util_pct, 0);
	atomic64_set(&cooling->last_active_ns, 0);
}

void aurora_cooling_unregister(struct aurora_cooling *cooling)
{
	if (!cooling)
		return;
	atomic_set(&cooling->stopping, 1);
#if IS_REACHABLE(CONFIG_THERMAL)
	if (!cooling->pmp_node)
		cancel_delayed_work_sync(&cooling->zone_poll);
	if (cooling->cdev)
		thermal_cooling_device_unregister(cooling->cdev);
#endif
#if IS_REACHABLE(CONFIG_APPLE_PMP)
	if (cooling->pmp)
		apple_pmp_gpu_put(cooling->pmp);
#endif
	of_node_put(cooling->pmp_node);
	kfree(cooling);
}

bool aurora_cooling_has_pmp(const struct aurora_cooling *cooling)
{
	return cooling && cooling->pmp_node != NULL;
}

bool aurora_cooling_arm_startup(struct aurora_cooling *cooling)
{
	if (!cooling)
		return false;
	cooling->startup_sampling = !!cooling->pmp_node;
	return cooling->startup_sampling;
}

u32 aurora_cooling_startup_poll_ms(const struct aurora_cooling *cooling)
{
	return (cooling && cooling->startup_sampling) ?
	       AURORA_ZONE_POLL_FAST_MS : 0;
}

int aurora_cooling_sample(struct aurora_cooling *cooling, u64 now, bool idle,
			  s64 *temperature, u32 *governor, u32 *power,
			  u32 *backstop, u64 *zone_seq, s64 *release_mc,
			  s64 *hot_mc, s64 *critical_mc,
			  bool *limits_valid, bool *zone_reconfirm)
{
	int ret = -ENODATA;

	*temperature = 0;
	*governor = 0;
	*power = 0;
	*backstop = 0;
	*zone_seq = 0;
	*release_mc = 0;
	*hot_mc = 0;
	*critical_mc = 0;
	*limits_valid = false;
	*zone_reconfirm = false;

	if (!cooling)
		return 0;

	if (!cooling->pmp_node) {
#if IS_REACHABLE(CONFIG_THERMAL)
		unsigned long flags;
		u64 seq, zone_ns;
		long zone_mc, rel, hot, crit;
		bool valid;
		int zone_err;

		atomic_set(&cooling->zone_active, !idle);
		spin_lock_irqsave(&cooling->zone_lock, flags);
		seq = cooling->zone_seq;
		zone_ns = cooling->zone_ns;
		zone_mc = cooling->zone_mc;
		rel = cooling->zone_release_mc;
		hot = cooling->zone_hot_mc;
		crit = cooling->zone_critical_mc;
		valid = cooling->zone_limits_valid;
		zone_err = cooling->zone_err;
		*zone_reconfirm = cooling->zone_reconfirm;
		cooling->zone_reconfirm = false;
		spin_unlock_irqrestore(&cooling->zone_lock, flags);

		*zone_seq = seq;
		if (!zone_ns)
			ret = -ENODATA;
		else if (zone_err)
			ret = zone_err;
		else if (now > zone_ns && now - zone_ns > AURORA_ZONE_STALE_NS)
			ret = -ETIMEDOUT;
		else {
			*temperature = zone_mc;
			*release_mc = rel;
			*hot_mc = hot;
			*critical_mc = crit;
			*limits_valid = valid;
			ret = 0;
		}
		*governor = atomic_read(&cooling->state);
		*power = 0;
		*backstop = AURORA_COOLING_MAX;
		return ret;
#else
		return 0;
#endif
	}

#if IS_REACHABLE(CONFIG_APPLE_PMP)
	{
		long temp_mc = 0;

		ret = apple_pmp_telemetry_get_hotspot(cooling->pmp_node, &temp_mc);
		if (!ret) {
			cooling->valid_ns = now;
			cooling->valid_mc = temp_mc;
		} else if (ret == -ENODATA && !(idle && cooling->startup_sampling) &&
			   apple_pmp_hold_nodata(cooling->valid_ns,
						 cooling->valid_mc,
						 now, idle)) {
			temp_mc = cooling->valid_mc;
			if (idle && cooling->valid_mc < APPLE_PMP_GATED_HOLD_MC)
				cooling->valid_ns = now;
			ret = 0;
		} else {
			/*
			 * A failed read ends the hold. Require a fresh sample
			 * for recovery.
			 */
			cooling->valid_ns = 0;
		}
		*temperature = temp_mc;
		apple_pmp_cooling_sample(&cooling->policy, now, temp_mc, ret);
		*governor = atomic_read(&cooling->state);
		*power = cooling->pmp ? apple_pmp_gpu_power_state(cooling->pmp) : 0;
		apple_pmp_cooling_observe(&cooling->policy, now, *governor);
		*backstop = apple_pmp_cooling_level(&cooling->policy);
		if (cooling->startup_sampling &&
		    !apple_pmp_cooling_startup_pending(&cooling->policy,
						       temp_mc, ret,
						       *governor))
			cooling->startup_sampling = false;
	}
#endif
	return ret;
}

#else /* !IS_REACHABLE(CONFIG_THERMAL) && !IS_REACHABLE(CONFIG_APPLE_PMP) */

int aurora_cooling_register(struct device *dev, struct aurora_cooling **out)
{
	*out = NULL;
	return 0;
}

int aurora_cooling_bind_cdev(struct aurora_cooling *cooling, struct device *dev,
			     const u32 *freqs_mhz, u32 rows)
{
	return 0;
}

void aurora_cooling_update_load(struct aurora_cooling *cooling, u32 pstate,
				u32 util_pct, bool active)
{
}

void aurora_cooling_clear_load(struct aurora_cooling *cooling)
{
}

void aurora_cooling_unregister(struct aurora_cooling *cooling)
{
}

bool aurora_cooling_has_pmp(const struct aurora_cooling *cooling)
{
	return false;
}

bool aurora_cooling_arm_startup(struct aurora_cooling *cooling)
{
	return false;
}

u32 aurora_cooling_startup_poll_ms(const struct aurora_cooling *cooling)
{
	return 0;
}

int aurora_cooling_sample(struct aurora_cooling *cooling, u64 now, bool idle,
			  s64 *temperature, u32 *governor, u32 *power,
			  u32 *backstop, u64 *zone_seq, s64 *release_mc,
			  s64 *hot_mc, s64 *critical_mc,
			  bool *limits_valid, bool *zone_reconfirm)
{
	*temperature = 0;
	*governor = 0;
	*power = 0;
	*backstop = 0;
	*zone_seq = 0;
	*release_mc = 0;
	*hot_mc = 0;
	*critical_mc = 0;
	*limits_valid = false;
	*zone_reconfirm = false;
	return 0;
}

#endif
