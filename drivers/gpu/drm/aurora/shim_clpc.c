// SPDX-License-Identifier: GPL-2.0-only
/* CLPC, thermal zones, fans and CPU frequency floors. */

#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/lockdep.h>
#include <linux/mfd/macsmc.h>
#include <linux/platform_device.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/clpc.h>
#include <linux/soc/apple/pmgr-misc.h>

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
#include <kunit/test.h>
#endif

#include "shim_internal.h"

#define AURORA_CLPC_IDLE_MS 50
#define AURORA_CLPC_DRAIN_MS 2

struct aurora_clpc_ctx {
	struct apple_clpc_gpu *gpu;
	void *effort_ptr;
	struct mutex lock;
	/* Serializes active transitions and effort writes, inside lock when both are held. */
	spinlock_t state_lock;
	atomic64_t poke_seq;
	atomic64_t drained_seq;
	struct work_struct wake_work;
	struct delayed_work idle_work;
	atomic_t active;
	atomic_t dying;
	bool pmgr_tracked;
	bool pmgr_busy;
	bool demand_effort;
	u32 effort;
	unsigned long last_poke_jiffies;
};

/*
 * Active demand-effort M5 context for immediate compute-waiter lift from
 * aurora_out_enable_signaling().
 * Lock order: ctx->lock -> aurora_m5_effort_lock -> ctx->state_lock;
 *             dma_fence->lock -> aurora_m5_effort_lock -> ctx->state_lock.
 */
static DEFINE_SPINLOCK(aurora_m5_effort_lock);
static struct aurora_clpc_ctx *aurora_m5_effort_ctx;
atomic_t aurora_m5_below_full = ATOMIC_INIT(0);

static inline void aurora_clpc_write_effort(void *ptr, u32 val)
{
	u32 *p = ptr;

	if (!p)
		return;
	WRITE_ONCE(p[1], 0);
	WRITE_ONCE(p[0], val);
	aurora_clean_range(p, 2 * sizeof(*p));
}

static inline void aurora_m5_sync_below_full(const struct aurora_clpc_ctx *ctx)
{
	bool below = ctx->demand_effort && ctx->effort_ptr &&
		     !atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		     ctx->effort < 0x10000;

	if (ctx->demand_effort)
		atomic_set(&aurora_m5_below_full, below ? 1 : 0);
}

/* aurora_clpc_boost_for_waiter() after it found the effort below full. */
void __aurora_clpc_boost_for_waiter(void)
{
	struct aurora_clpc_ctx *ctx;
	unsigned long flags;

	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	ctx = aurora_m5_effort_ctx;
	if (ctx) {
		spin_lock(&ctx->state_lock);
		if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		    ctx->demand_effort && ctx->effort_ptr &&
		    ctx->effort < 0x10000) {
			ctx->effort = 0x10000;
			aurora_clpc_write_effort(ctx->effort_ptr, 0x10000);
			atomic_set(&aurora_m5_below_full, 0);
		}
		spin_unlock(&ctx->state_lock);
	}
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
}

static void aurora_clpc_wake_fn(struct work_struct *work)
{
	struct aurora_clpc_ctx *ctx =
		container_of(work, struct aurora_clpc_ctx, wake_work);

	mutex_lock(&ctx->lock);
	if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active)) {
		if (ctx->pmgr_tracked && !ctx->pmgr_busy &&
		    apple_pmgr_gpu_busy_get() == 0)
			smp_store_release(&ctx->pmgr_busy, true);
		if (ctx->gpu)
			apple_clpc_gpu_set_active(ctx->gpu, true);
	}
	mutex_unlock(&ctx->lock);
}

/*
 * Leave the busy share alone: power::ClpcBusyShare owns it and keeps it across
 * gaps shorter than CLPC_BUSY_IDLE_RESET_NS, which is longer than
 * AURORA_CLPC_IDLE_MS.
 */
static void aurora_clpc_clear_active(struct aurora_clpc_ctx *ctx, bool put_pmgr)
{
	lockdep_assert_held(&ctx->lock);
	if (ctx->gpu)
		apple_clpc_gpu_set_active(ctx->gpu, false);
	if (put_pmgr)
		apple_pmgr_gpu_busy_put();
}

void aurora_shim_clpc_quiesce(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;
	bool put_pmgr;

	if (!ctx)
		return;
	cancel_delayed_work_sync(&ctx->idle_work);
	cancel_work_sync(&ctx->wake_work);
	mutex_lock(&ctx->lock);
	spin_lock_irqsave(&ctx->state_lock, flags);
	atomic_set(&ctx->active, 0);
	ctx->effort = 0;
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	aurora_m5_sync_below_full(ctx);
	put_pmgr = ctx->pmgr_busy;
	WRITE_ONCE(ctx->pmgr_busy, false);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_clpc_clear_active(ctx, put_pmgr);
	if (ctx->gpu)
		apple_clpc_gpu_clear_busy(ctx->gpu);
	mutex_unlock(&ctx->lock);
}

static unsigned long aurora_clpc_idle_delay(const struct aurora_clpc_ctx *ctx, u64 seq)
{
	/* Only the exact publication observed idle may use the short timeout.
	 * A new submission or keepalive restores the normal in-flight lease.
	 */
	if (seq && atomic64_read(&ctx->drained_seq) == seq)
		return msecs_to_jiffies(AURORA_CLPC_DRAIN_MS);
	return msecs_to_jiffies(AURORA_CLPC_IDLE_MS);
}

static void aurora_clpc_idle_fn(struct work_struct *work)
{
	struct aurora_clpc_ctx *ctx =
		container_of(to_delayed_work(work), struct aurora_clpc_ctx, idle_work);
	u64 seq = atomic64_read(&ctx->poke_seq);
	unsigned long idle_jiffies = aurora_clpc_idle_delay(ctx, seq);
	unsigned long flags, last, elapsed;
	bool put_pmgr;

	/* Sample the sequence before testing the idle interval. */
	smp_rmb();
	last = READ_ONCE(ctx->last_poke_jiffies);
	elapsed = jiffies - last;

	if (atomic_read(&ctx->dying))
		return;

	if (elapsed < idle_jiffies) {
		mod_delayed_work(system_dfl_wq, &ctx->idle_work,
				 max_t(unsigned long, 1, idle_jiffies - elapsed));
		return;
	}

	mutex_lock(&ctx->lock);
	if (atomic_read(&ctx->dying)) {
		mutex_unlock(&ctx->lock);
		return;
	}
	spin_lock_irqsave(&ctx->state_lock, flags);
	if (atomic_read(&ctx->dying)) {
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		mutex_unlock(&ctx->lock);
		return;
	}
	atomic_set(&ctx->active, 0);
	smp_mb();
	if (atomic64_read(&ctx->poke_seq) != seq || READ_ONCE(ctx->last_poke_jiffies) != last) {
		u32 eff = ctx->demand_effort ? ctx->effort : 0x10000;

		atomic_set(&ctx->active, 1);
		aurora_clpc_write_effort(ctx->effort_ptr, eff);
		aurora_m5_sync_below_full(ctx);
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		mutex_unlock(&ctx->lock);
		if (ctx->gpu)
			queue_work(system_dfl_wq, &ctx->wake_work);
		mod_delayed_work(system_dfl_wq, &ctx->idle_work, idle_jiffies);
		return;
	}

	ctx->effort = 0;
	aurora_clpc_write_effort(ctx->effort_ptr, 0);
	aurora_m5_sync_below_full(ctx);
	put_pmgr = ctx->pmgr_busy;
	WRITE_ONCE(ctx->pmgr_busy, false);
	spin_unlock_irqrestore(&ctx->state_lock, flags);
	aurora_clpc_clear_active(ctx, put_pmgr);
	mutex_unlock(&ctx->lock);
}

int aurora_shim_clpc_get(struct device *dev, struct aurora_clpc_ctx **out)
{
	struct apple_clpc_gpu *gpu = NULL;
	struct aurora_clpc_ctx *ctx;
	int ret;

	*out = NULL;
	if (!dev)
		return 0;

	ret = apple_clpc_gpu_get(dev, &gpu);
	if (ret == -EPROBE_DEFER || ret == -ENOMEM)
		return ret;
	if (ret)
		gpu = NULL;

	if (!gpu && !IS_ENABLED(CONFIG_APPLE_PMGR_MISC))
		return 0;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		if (gpu)
			apple_clpc_gpu_put(gpu);
		return -ENOMEM;
	}
	ctx->gpu = gpu;
	mutex_init(&ctx->lock);
	spin_lock_init(&ctx->state_lock);
	atomic64_set(&ctx->poke_seq, 0);
	INIT_WORK(&ctx->wake_work, aurora_clpc_wake_fn);
	INIT_DELAYED_WORK(&ctx->idle_work, aurora_clpc_idle_fn);
	atomic_set(&ctx->active, 0);
	/* Only track PMGR GPU busy directly on chips without a CLPC GPU input. */
	if (!apple_clpc_gpu_has_demand(gpu) && IS_ENABLED(CONFIG_APPLE_PMGR_MISC)) {
		apple_pmgr_gpu_tracking_start();
		ctx->pmgr_tracked = true;
	}
	*out = ctx;
	return 0;
}

bool aurora_shim_clpc_has_gpu(const struct aurora_clpc_ctx *ctx)
{
	return ctx && ctx->gpu;
}

void aurora_shim_clpc_set_core_probe(struct aurora_clpc_ctx *ctx,
				     bool (*powered)(void *), void *data)
{
	if (ctx)
		apple_clpc_gpu_set_core_probe(ctx->gpu, powered, data);
}

u32 aurora_shim_clpc_power_cap_level(const struct aurora_clpc_ctx *ctx,
				     u32 *max_level)
{
	unsigned int max_lvl = 0;
	unsigned int lvl = 0;

	if (ctx && ctx->gpu)
		lvl = apple_clpc_gpu_power_cap_level(ctx->gpu, &max_lvl);
	if (max_level)
		*max_level = max_lvl;
	return lvl;
}

void aurora_shim_clpc_set_effort(struct aurora_clpc_ctx *ctx, void *effort_ptr,
				 bool demand_effort)
{
	unsigned long flags;

	if (!ctx)
		return;
	mutex_lock(&ctx->lock);
	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	spin_lock(&ctx->state_lock);
	ctx->effort_ptr = effort_ptr;
	ctx->demand_effort = demand_effort;
	if (effort_ptr && demand_effort && !atomic_read(&ctx->dying)) {
		aurora_m5_effort_ctx = ctx;
	} else if (aurora_m5_effort_ctx == ctx) {
		aurora_m5_effort_ctx = NULL;
		atomic_set(&aurora_m5_below_full, 0);
	}
	if (effort_ptr && atomic_read(&ctx->active) && !atomic_read(&ctx->dying)) {
		u32 eff = demand_effort ? ctx->effort : 0x10000;

		aurora_clpc_write_effort(effort_ptr, eff);
	}
	aurora_m5_sync_below_full(ctx);
	spin_unlock(&ctx->state_lock);
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
	mutex_unlock(&ctx->lock);
}

void aurora_shim_clpc_poke_effort(struct aurora_clpc_ctx *ctx, u32 effort,
				  u64 seen_compute_waits)
{
	unsigned long flags, now_jiffies;
	bool need_wake = false;

	if (!ctx || atomic_read(&ctx->dying))
		return;
	/* Publish kick-gate entry before a concurrent drain sees this poke. */
	atomic64_inc_return_release(&ctx->poke_seq);
	now_jiffies = jiffies;
	if (READ_ONCE(ctx->last_poke_jiffies) != now_jiffies)
		WRITE_ONCE(ctx->last_poke_jiffies, now_jiffies);
	/* Pair with the idle worker's barrier after clearing active. */
	smp_mb();
	if (unlikely(!atomic_read(&ctx->active) ||
		     READ_ONCE(ctx->effort) != effort)) {
		spin_lock_irqsave(&ctx->state_lock, flags);
		if (!atomic_read(&ctx->dying)) {
			bool was_active = atomic_read(&ctx->active) != 0;

			if (ctx->demand_effort && effort < 0x10000 &&
			    ctx->effort_ptr) {
				atomic_set(&aurora_m5_below_full, 1);
				/*
				 * Dekker pairing with aurora_out_enable_signaling():
				 * order below_full=1 before reading waiter counters.
				 */
				smp_mb();
				if (atomic_read(&aurora_out_compute_waiters) > 0 ||
				    (u64)atomic64_read(&aurora_out_compute_waits) !=
				    seen_compute_waits)
					effort = 0x10000;
			}
			if (!was_active) {
				atomic_set(&ctx->active, 1);
				need_wake = true;
			}
			if (!was_active || ctx->effort != effort) {
				ctx->effort = effort;
				aurora_clpc_write_effort(ctx->effort_ptr, effort);
			}
			aurora_m5_sync_below_full(ctx);
		}
		spin_unlock_irqrestore(&ctx->state_lock, flags);
		if (need_wake) {
			if (ctx->gpu)
				queue_work(system_dfl_wq, &ctx->wake_work);
			mod_delayed_work(system_dfl_wq, &ctx->idle_work,
					 msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
		}
	}
	if (ctx->gpu)
		apple_clpc_gpu_poke(ctx->gpu, 1);

	/*
	 * On chips without a CLPC GPU input, confirm apple-pmgr-misc fabric,
	 * DCS, and display rails synchronously before ringing the GPU doorbell
	 * and retry on the next poke if a prior call raced suspend (-EAGAIN).
	 * Checking need_wake || !smp_load_acquire(&ctx->pmgr_busy) serializes
	 * behind any in-progress idle/quiesce clear_active() under ctx->lock.
	 */
	if (ctx->pmgr_tracked &&
	    unlikely(need_wake || !smp_load_acquire(&ctx->pmgr_busy))) {
		mutex_lock(&ctx->lock);
		if (!atomic_read(&ctx->dying) && atomic_read(&ctx->active) &&
		    !ctx->pmgr_busy && apple_pmgr_gpu_busy_get() == 0) {
			smp_store_release(&ctx->pmgr_busy, true);
			mod_delayed_work(system_dfl_wq, &ctx->idle_work,
					 msecs_to_jiffies(AURORA_CLPC_IDLE_MS));
		}
		mutex_unlock(&ctx->lock);
	}
}

u64 aurora_shim_clpc_poke_seq(struct aurora_clpc_ctx *ctx)
{
	return atomic64_read_acquire(&ctx->poke_seq);
}

/* IRQ safe. The caller checked the kick gate and all active slots after
 * sampling seq. Reuse the idle worker and its locked sequence recheck.
 */
void aurora_shim_clpc_drained(struct aurora_clpc_ctx *ctx, u64 seq)
{
	if (!seq || atomic_read(&ctx->dying) || atomic64_read(&ctx->poke_seq) != seq)
		return;
	atomic64_set(&ctx->drained_seq, seq);
	mod_delayed_work(system_dfl_wq, &ctx->idle_work,
			 msecs_to_jiffies(AURORA_CLPC_DRAIN_MS));
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static void aurora_clpc_drain_test(struct kunit *test)
{
	struct aurora_clpc_ctx ctx = {};
	unsigned long normal = msecs_to_jiffies(AURORA_CLPC_IDLE_MS);
	u64 seq;

	KUNIT_EXPECT_EQ(test, aurora_clpc_idle_delay(&ctx, 0), normal);
	atomic64_set(&ctx.poke_seq, 1);
	seq = aurora_shim_clpc_poke_seq(&ctx);
	KUNIT_EXPECT_EQ(test, aurora_clpc_idle_delay(&ctx, seq), normal);
	atomic64_set(&ctx.drained_seq, seq);
	KUNIT_EXPECT_EQ(test, aurora_clpc_idle_delay(&ctx, seq),
			msecs_to_jiffies(AURORA_CLPC_DRAIN_MS));

	/* A second kick in the very same jiffy invalidates the drain. */
	atomic64_inc(&ctx.poke_seq);
	aurora_shim_clpc_drained(&ctx, seq);
	KUNIT_EXPECT_EQ(test, aurora_clpc_idle_delay(&ctx, aurora_shim_clpc_poke_seq(&ctx)),
			normal);
}

static struct kunit_case aurora_clpc_cases[] = {
	KUNIT_CASE(aurora_clpc_drain_test),
	{}
};

static struct kunit_suite aurora_clpc_suite = {
	.name = "aurora_clpc",
	.test_cases = aurora_clpc_cases,
};

kunit_test_suite(aurora_clpc_suite);
#endif

void aurora_shim_clpc_note_submissions(struct aurora_clpc_ctx *ctx, u32 count)
{
	if (!ctx || !ctx->gpu || !count || atomic_read(&ctx->dying))
		return;
	apple_clpc_gpu_note_submissions(ctx->gpu, count);
}

void aurora_shim_clpc_set_power_mw(struct aurora_clpc_ctx *ctx, u32 power_mw)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return;
	apple_clpc_gpu_set_power_mw(ctx->gpu, power_mw);
}

void aurora_shim_clpc_set_busy(struct aurora_clpc_ctx *ctx, u32 permille)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return;
	apple_clpc_gpu_set_busy(ctx->gpu, min(permille, 1000U));
}

void aurora_shim_clpc_clear_busy(struct aurora_clpc_ctx *ctx)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return;
	apple_clpc_gpu_clear_busy(ctx->gpu);
}

u32 aurora_shim_clpc_power_cap(struct aurora_clpc_ctx *ctx)
{
	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return 0;
	return apple_clpc_gpu_power_cap(ctx->gpu);
}

#define AURORA_CLPC_PROFILE_BALANCED	0U
#define AURORA_CLPC_PROFILE_LOW_POWER	1U
#define AURORA_CLPC_PROFILE_PERFORMANCE	2U

u32 aurora_shim_clpc_profile(const struct aurora_clpc_ctx *ctx)
{
	enum platform_profile_option prof;

	if (!ctx || !ctx->gpu || atomic_read(&ctx->dying))
		return AURORA_CLPC_PROFILE_BALANCED;
	prof = apple_clpc_gpu_profile(ctx->gpu);
	switch (prof) {
	case PLATFORM_PROFILE_LOW_POWER:
		return AURORA_CLPC_PROFILE_LOW_POWER;
	case PLATFORM_PROFILE_PERFORMANCE:
		return AURORA_CLPC_PROFILE_PERFORMANCE;
	default:
		return AURORA_CLPC_PROFILE_BALANCED;
	}
}

static struct device *aurora_macsmc_hwmon_lock(void)
{
	struct device *dev;

	dev = bus_find_device(&platform_bus_type, NULL, "macsmc-hwmon",
			      device_match_name);
	if (!dev)
		return NULL;
	device_lock(dev);
	if (!dev->driver) {
		device_unlock(dev);
		put_device(dev);
		return NULL;
	}
	return dev;
}

static void aurora_macsmc_hwmon_unlock(struct device *dev)
{
	device_unlock(dev);
	put_device(dev);
}

#if IS_ENABLED(CONFIG_THERMAL)
static int aurora_zone_passive_trip(struct thermal_trip *trip, void *data)
{
	int *temp = data;

	if (trip->type == THERMAL_TRIP_PASSIVE &&
	    (*temp == THERMAL_TEMP_INVALID || trip->temperature < *temp))
		*temp = trip->temperature;
	return 0;
}

static int aurora_zone_read(const char *name, int *temp, bool passive_trip)
{
	struct device *hwmon;
	struct thermal_zone_device *zone;
	int ret;

	if (!name || !temp)
		return -EINVAL;
	hwmon = aurora_macsmc_hwmon_lock();
	if (!hwmon)
		return -ENODEV;
	zone = thermal_zone_get_zone_by_name(name);
	if (IS_ERR_OR_NULL(zone)) {
		ret = zone ? PTR_ERR(zone) : -ENODEV;
	} else if (!passive_trip) {
		ret = thermal_zone_get_temp(zone, temp);
	} else {
		int passive = THERMAL_TEMP_INVALID;

		thermal_zone_for_each_trip(zone, aurora_zone_passive_trip, &passive);
		ret = passive == THERMAL_TEMP_INVALID ? -ENODATA : (*temp = passive, 0);
	}
	aurora_macsmc_hwmon_unlock(hwmon);
	return ret;
}

int aurora_shim_zone_temp(const char *name, int *temp)
{
	return aurora_zone_read(name, temp, false);
}

int aurora_shim_zone_passive(const char *name, int *temp)
{
	return aurora_zone_read(name, temp, true);
}
#else
int aurora_shim_zone_temp(const char *name, int *temp) { return -ENODEV; }
int aurora_shim_zone_passive(const char *name, int *temp) { return -ENODEV; }
#endif

int aurora_shim_fans_request(struct device *dev, unsigned int permille,
			     unsigned int min_step_rpm)
{
	struct device *hwmon = dev;
	int ret;

	if (!hwmon) {
		hwmon = aurora_macsmc_hwmon_lock();
		if (!hwmon)
			return permille ? -ENODEV : 0;
	}
	ret = macsmc_hwmon_fans_request(hwmon, permille, min_step_rpm);
	if (!dev)
		aurora_macsmc_hwmon_unlock(hwmon);
	return ret;
}

void aurora_shim_clpc_put(struct aurora_clpc_ctx *ctx)
{
	unsigned long flags;

	if (!ctx)
		return;
	spin_lock_irqsave(&aurora_m5_effort_lock, flags);
	spin_lock(&ctx->state_lock);
	atomic_set(&ctx->dying, 1);
	atomic_set(&ctx->active, 0);
	ctx->effort = 0;
	if (aurora_m5_effort_ctx == ctx) {
		aurora_m5_effort_ctx = NULL;
		atomic_set(&aurora_m5_below_full, 0);
	}
	spin_unlock(&ctx->state_lock);
	spin_unlock_irqrestore(&aurora_m5_effort_lock, flags);
	/* Disable idle_work BEFORE wake_work because idle_work can re-queue wake_work. */
	disable_delayed_work_sync(&ctx->idle_work);
	disable_work_sync(&ctx->wake_work);
	aurora_clpc_write_effort(READ_ONCE(ctx->effort_ptr), 0);
	WRITE_ONCE(ctx->effort_ptr, NULL);
	if (ctx->gpu) {
		apple_clpc_gpu_set_active(ctx->gpu, false);
		apple_clpc_gpu_clear_busy(ctx->gpu);
		apple_clpc_gpu_put(ctx->gpu);
	}
	if (READ_ONCE(ctx->pmgr_busy)) {
		apple_pmgr_gpu_busy_put();
		WRITE_ONCE(ctx->pmgr_busy, false);
	}
	if (ctx->pmgr_tracked) {
		apple_pmgr_gpu_tracking_stop();
		ctx->pmgr_tracked = false;
	}
	kfree(ctx);
}

#if IS_ENABLED(CONFIG_CPU_FREQ)
#define AURORA_FEED_MAX_POLICIES 8

struct aurora_feed_qos {
	struct mutex lock;
	struct notifier_block nb;
	struct cpufreq_policy *policies[AURORA_FEED_MAX_POLICIES];
	struct freq_qos_request reqs[AURORA_FEED_MAX_POLICIES];
	u32 maxima[AURORA_FEED_MAX_POLICIES];
	u32 applied[AURORA_FEED_MAX_POLICIES];
	unsigned int floor_pct;
	bool registered;
	bool wanted;
	atomic_t stopping;
};

static u32 aurora_feed_target_floor(u32 maximum, unsigned int floor_pct, bool enabled)
{
	if (enabled)
		return (u32)(((u64)maximum * floor_pct) / 100ULL);
	return FREQ_QOS_MIN_DEFAULT_VALUE;
}

static bool aurora_feed_apply_locked(struct aurora_feed_qos *q, bool enabled)
{
	bool active = enabled && !atomic_read(&q->stopping);
	bool applied_any = false;
	int i;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		u32 value;

		if (!q->policies[i])
			continue;
		value = aurora_feed_target_floor(q->maxima[i], q->floor_pct, active);
		if (q->applied[i] != value) {
			if (freq_qos_update_request(&q->reqs[i], (s32)value) >= 0)
				q->applied[i] = value;
		}
		if (q->applied[i] != FREQ_QOS_MIN_DEFAULT_VALUE)
			applied_any = true;
	}
	return applied_any;
}

static void aurora_feed_add_locked(struct aurora_feed_qos *q,
				   struct cpufreq_policy *policy)
{
	int i, slot = -1;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i] == policy)
			return;
		if (slot < 0 && !q->policies[i])
			slot = i;
	}
	if (slot < 0)
		return;
	if (freq_qos_add_request(&policy->constraints, &q->reqs[slot],
				 FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE) < 0)
		return;
	kobject_get(&policy->kobj);
	q->policies[slot] = policy;
	q->maxima[slot] = policy->cpuinfo.max_freq;
	q->applied[slot] = FREQ_QOS_MIN_DEFAULT_VALUE;
}

static void aurora_feed_remove_locked(struct aurora_feed_qos *q,
				      struct cpufreq_policy *policy)
{
	int i;

	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i] != policy)
			continue;
		freq_qos_remove_request(&q->reqs[i]);
		cpufreq_cpu_put(policy);
		q->policies[i] = NULL;
		q->maxima[i] = 0;
		q->applied[i] = FREQ_QOS_MIN_DEFAULT_VALUE;
		return;
	}
}

static int aurora_feed_policy_cb(struct notifier_block *nb,
				 unsigned long event, void *data)
{
	struct aurora_feed_qos *q = container_of(nb, struct aurora_feed_qos, nb);
	struct cpufreq_policy *policy = data;

	mutex_lock(&q->lock);
	if (event == CPUFREQ_REMOVE_POLICY) {
		aurora_feed_remove_locked(q, policy);
	} else if (event == CPUFREQ_CREATE_POLICY && !atomic_read(&q->stopping)) {
		aurora_feed_add_locked(q, policy);
	} else {
		mutex_unlock(&q->lock);
		return NOTIFY_DONE;
	}
	aurora_feed_apply_locked(q, q->wanted);
	mutex_unlock(&q->lock);
	return NOTIFY_OK;
}

void *aurora_shim_feed_qos_alloc(unsigned int floor_pct)
{
	struct aurora_feed_qos *q;
	unsigned int cpu;

	if (!floor_pct || floor_pct > 100)
		return NULL;
	q = kzalloc(sizeof(*q), GFP_KERNEL);
	if (!q)
		return NULL;
	mutex_init(&q->lock);
	q->floor_pct = floor_pct;
	q->nb.notifier_call = aurora_feed_policy_cb;

	if (cpufreq_register_notifier(&q->nb, CPUFREQ_POLICY_NOTIFIER) < 0) {
		kfree(q);
		return NULL;
	}
	q->registered = true;

	for (cpu = 0; cpu < nr_cpu_ids; cpu++) {
		struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
		struct cpufreq_policy *current_pol;

		if (!policy)
			continue;
		down_read(&policy->rwsem);
		mutex_lock(&q->lock);
		current_pol = cpufreq_cpu_get(cpu);
		if (current_pol == policy && policy->max_freq_req.qos)
			aurora_feed_add_locked(q, policy);
		if (current_pol)
			cpufreq_cpu_put(current_pol);
		mutex_unlock(&q->lock);
		up_read(&policy->rwsem);
		cpufreq_cpu_put(policy);
	}
	return q;
}

bool aurora_shim_feed_qos_apply(void *ctx, bool enabled)
{
	struct aurora_feed_qos *q = ctx;
	bool applied;

	if (!q)
		return false;
	mutex_lock(&q->lock);
	q->wanted = enabled;
	applied = aurora_feed_apply_locked(q, enabled);
	mutex_unlock(&q->lock);
	return applied;
}

void aurora_shim_feed_qos_begin_stop(void *ctx)
{
	struct aurora_feed_qos *q = ctx;

	if (q)
		atomic_set(&q->stopping, 1);
}

void aurora_shim_feed_qos_destroy(void *ctx)
{
	struct aurora_feed_qos *q = ctx;
	int i;

	if (!q)
		return;
	atomic_set(&q->stopping, 1);
	if (q->registered) {
		cpufreq_unregister_notifier(&q->nb, CPUFREQ_POLICY_NOTIFIER);
		q->registered = false;
	}
	mutex_lock(&q->lock);
	for (i = 0; i < AURORA_FEED_MAX_POLICIES; i++) {
		if (q->policies[i])
			aurora_feed_remove_locked(q, q->policies[i]);
	}
	mutex_unlock(&q->lock);
	kfree(q);
}
#else
void *aurora_shim_feed_qos_alloc(unsigned int floor_pct)
{
	return NULL;
}

bool aurora_shim_feed_qos_apply(void *ctx, bool enabled)
{
	return false;
}

void aurora_shim_feed_qos_begin_stop(void *ctx)
{
}

void aurora_shim_feed_qos_destroy(void *ctx)
{
}
#endif
