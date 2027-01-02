// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright The Asahi Linux Contributors
 *
 * CPU idle support for Apple SoCs
 */

#include <linux/init.h>
#include <linux/cpuidle.h>
#include <linux/cpu_pm.h>
#include <linux/lockdep.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <linux/soc/apple/cpuidle.h>
#include <asm/cpuidle.h>

enum idle_state {
	STATE_WFI,
	STATE_PWRDOWN,
	STATE_PARK,	/* M1 to M3 */
	STATE_COUNT
};

static struct cpuidle_driver apple_idle_driver;

asm(
	".pushsection .cpuidle.text, \"ax\"\n"
	".type apple_cpu_deep_wfi, @function\n"
	"apple_cpu_deep_wfi:\n"
		"str x30, [sp, #-16]!\n"
		"stp x28, x29, [sp, #-16]!\n"
		"stp x26, x27, [sp, #-16]!\n"
		"stp x24, x25, [sp, #-16]!\n"
		"stp x22, x23, [sp, #-16]!\n"
		"stp x20, x21, [sp, #-16]!\n"
		"stp x18, x19, [sp, #-16]!\n"

		"mrs x0, s3_5_c15_c5_0\n"
		"orr x0, x0, #(3L << 24)\n"
		"msr s3_5_c15_c5_0, x0\n"

	"1:\n"
		"dsb sy\n"
		"wfi\n"

		"mrs x0, ISR_EL1\n"
		"cbz x0, 1b\n"

		"mrs x0, s3_5_c15_c5_0\n"
		"bic x0, x0, #(1L << 24)\n"
		"msr s3_5_c15_c5_0, x0\n"

		"ldp x18, x19, [sp], #16\n"
		"ldp x20, x21, [sp], #16\n"
		"ldp x22, x23, [sp], #16\n"
		"ldp x24, x25, [sp], #16\n"
		"ldp x26, x27, [sp], #16\n"
		"ldp x28, x29, [sp], #16\n"
		"ldr x30, [sp], #16\n"

		"ret\n"
	".popsection\n"
);

void apple_cpu_deep_wfi(void);

static __cpuidle int apple_enter_wfi(struct cpuidle_device *dev, struct cpuidle_driver *drv, int index)
{
	cpu_do_idle();
	return index;
}

/* WFI in a state with CPUIDLE_FLAG_RCU_IDLE. */
static __cpuidle int apple_enter_wfi_rcu(struct cpuidle_device *dev,
					 struct cpuidle_driver *drv, int index)
{
	ct_cpuidle_enter();
	cpu_do_idle();
	ct_cpuidle_exit();
	return index;
}

/*
 * Cluster parking hooks, see <linux/soc/apple/cpuidle.h>. They belong to the
 * cpufreq driver, which may be a module. A CPU runs @enter, its WFI and @exit
 * with interrupts off from start to end, so a CPU that takes an interrupt is
 * outside the hooks, and reads anything stored before it was sent the next
 * time it idles: apple_cpuidle_park_sync() waits for that.
 */
static const struct apple_cpuidle_park_ops *apple_park_ops;
static bool apple_cpuidle_registered;
static DEFINE_MUTEX(apple_park_lock);

/*
 * This CPU is about to idle: call the @enter hook if installed and return its
 * cookie alongside the ops snapshot so @exit reaches the same hooks even if
 * they are cleared while the CPU sleeps.
 */
static __cpuidle void *apple_park_enter(struct cpuidle_device *dev,
					const struct apple_cpuidle_park_ops **pops)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie = NULL;

	instrumentation_begin();
	/* Pairs with the release in apple_cpuidle_set_park_ops(). */
	ops = smp_load_acquire(&apple_park_ops);
	if (ops)
		cookie = ops->enter(dev->cpu, READ_ONCE(dev->next_hrtimer),
				    cpuidle_governor_latency_req(dev->cpu));
	instrumentation_end();

	*pops = ops;
	return cookie;
}

static __cpuidle void apple_park_exit(const struct apple_cpuidle_park_ops *ops,
				      void *cookie)
{
	if (cookie) {
		instrumentation_begin();
		ops->exit(cookie);
		instrumentation_end();
	}
}

/* WFI, calling the parking hooks around it. */
static __cpuidle int apple_enter_wfi_park(struct cpuidle_device *dev,
					  struct cpuidle_driver *drv, int index)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie = apple_park_enter(dev, &ops);

	apple_enter_wfi_rcu(dev, drv, index);
	apple_park_exit(ops, cookie);

	return index;
}

/* STATE_PARK is useful only while parking hooks are registered. */
static void apple_cpuidle_update_park_state(void)
{
	lockdep_assert_held(&apple_park_lock);

	if (apple_cpuidle_registered &&
	    apple_idle_driver.state_count > STATE_PARK)
		cpuidle_driver_state_disabled(&apple_idle_driver, STATE_PARK,
					      !apple_park_ops);
}

/**
 * apple_cpuidle_set_park_ops - set the cluster parking hooks
 * @ops: the hooks, see <linux/soc/apple/cpuidle.h>
 *
 * Return: 0, or -EBUSY if hooks are set already.
 */
int apple_cpuidle_set_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	guard(mutex)(&apple_park_lock);
	if (apple_park_ops)
		return -EBUSY;
	/* Pairs with the acquire in apple_park_enter(). */
	smp_store_release(&apple_park_ops, ops);
	apple_cpuidle_update_park_state();
	return 0;
}
EXPORT_SYMBOL_GPL(apple_cpuidle_set_park_ops);

static void apple_cpuidle_park_nop(void *info)
{
}

/**
 * apple_cpuidle_park_sync - wait for some CPUs to leave the parking hooks
 * @cpus: the CPUs to wait for
 *
 * Interrupts each online CPU of @cpus and returns once it has taken the
 * interrupt. A CPU between the hooks takes it only once it has called @exit,
 * and the next time it idles, its @enter reads what the caller stored before
 * the call. A CPU in WFI wakes for it, so the wait is bounded. Offline CPUs
 * are outside the hooks; the caller keeps them from coming online, or stores
 * before they do.
 */
void apple_cpuidle_park_sync(const struct cpumask *cpus)
{
	on_each_cpu_mask(cpus, apple_cpuidle_park_nop, NULL, true);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_park_sync);

/**
 * apple_cpuidle_clear_park_ops - clear the cluster parking hooks
 * @ops: the hooks given to apple_cpuidle_set_park_ops()
 *
 * Returns once no CPU is between the two hooks of @ops, and none calls them
 * again.
 */
void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	scoped_guard(mutex, &apple_park_lock) {
		if (apple_park_ops != ops)
			return;
		WRITE_ONCE(apple_park_ops, NULL);
		apple_cpuidle_update_park_state();
	}
	apple_cpuidle_park_sync(cpu_possible_mask);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_clear_park_ops);

static __cpuidle int apple_enter_idle(struct cpuidle_device *dev, struct cpuidle_driver *drv, int index)
{
	/*
	 * Deep WFI will clobber FP state, among other things.
	 * The CPU PM notifier will take care of saving that and anything else
	 * that needs to be notified of the CPU powering down.
	 */
	if (cpu_pm_enter())
		return -1;

	ct_cpuidle_enter();

	switch (index) {
	case STATE_PWRDOWN:
	case STATE_PARK:
		apple_cpu_deep_wfi();
		break;
	default:
		WARN_ON(1);
		break;
	}

	ct_cpuidle_exit();

	cpu_pm_exit();

	return index;
}

/*
 * CPU PD, calling the parking hooks around it. The s2idle entry stays
 * apple_enter_idle(): cpufreq has already drained parking and set the
 * slowest state before entering suspend.
 */
static __cpuidle int apple_enter_idle_park(struct cpuidle_device *dev,
					   struct cpuidle_driver *drv,
					   int index)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie;

	if (cpu_pm_enter())
		return -1;

	cookie = apple_park_enter(dev, &ops);

	ct_cpuidle_enter();
	apple_cpu_deep_wfi();
	ct_cpuidle_exit();

	apple_park_exit(ops, cookie);

	cpu_pm_exit();

	return index;
}

static struct cpuidle_driver apple_idle_driver = {
	.name = "apple_idle",
	.owner = THIS_MODULE,
	.states = {
		[STATE_WFI] = {
			.enter			= apple_enter_wfi,
			.enter_s2idle		= apple_enter_wfi,
			.exit_latency		= 1,
			.target_residency	= 1,
			.power_usage            = UINT_MAX,
			.name			= "WFI",
			.desc			= "CPU clock-gated",
			.flags			= 0,
		},
		/*
		 * The cluster only grants its top P-states while few of its
		 * cores are out of this state: a core idling in WFI counts as
		 * active. With a 10 ms residency the governor almost never
		 * picked CPU PD on busy systems, so a single busy M2 P core saw
		 * 2-3 "active" WFI siblings and was held at 2208-2724 MHz
		 * instead of 3204 MHz. 100 us is where the grant and the idle
		 * cluster power stop improving on T8112; shorter only adds
		 * wake latency.
		 *
		 * The exit latency is the measured cost of waking from this
		 * state over WFI: on T8112 the cyclictest p99 delta was 13-17 us
		 * on a P core and 18-26 us on an E core. PM QoS and the
		 * governor's latency limit compare against it.
		 */
		[STATE_PWRDOWN] = {
			.enter			= apple_enter_idle,
			.enter_s2idle		= apple_enter_idle,
			.exit_latency		= 30,
			.target_residency	= 100,
			.power_usage            = 0,
			.name			= "CPU PD",
			.desc			= "CPU/cluster powered down",
			.flags			= CPUIDLE_FLAG_RCU_IDLE,
		},
		/*
		 * CPU PD for longer sleeps on M1 to M3. Cores in CPU PD leave
		 * their cluster at its last performance state and voltage; once
		 * every core of a cluster enters this state, the cpufreq hooks
		 * park the cluster at its slowest state. Keep this separate
		 * from short CPU PD (100 us) at 1 ms so the governor keeps
		 * short device/GPU waits in plain CPU PD without paying park
		 * and restore transition overhead.
		 *
		 * Exit latency adds a typical DVFS transition (~50 us) to CPU
		 * PD (30 us). Disabled until a cpufreq driver installs hooks.
		 */
		[STATE_PARK] = {
			.enter			= apple_enter_idle_park,
			.enter_s2idle		= apple_enter_idle,
			.exit_latency		= 80,
			.target_residency	= 1000,
			.power_usage		= 0,
			.name			= "CPU PD+park",
			.desc			= "CPU off, idle cluster slowed",
			.flags			= CPUIDLE_FLAG_RCU_IDLE |
						  CPUIDLE_FLAG_UNUSABLE,
		},
	},
	.safe_state_index = STATE_WFI,
	.state_count = STATE_COUNT,
};

/* SoCs whose CYC_OVRD the OS can write: M1 to M3. */
static const char *const apple_cyc_ovrd_machines[] = {
	"apple,t8103", "apple,t6000", "apple,t6001", "apple,t6002",
	"apple,t8112", "apple,t6020", "apple,t6021", "apple,t6022",
	"apple,t8122", "apple,t6030", "apple,t6031", "apple,t6032",
	"apple,t6034",
	NULL
};

static int apple_cpuidle_probe(struct platform_device *pdev)
{
	int ret;

	/*
	 * CPU PD writes CYC_OVRD, which only M1 to M3 let the OS write. From
	 * M4 on it is locked and the write is undefined, and WFI already
	 * power-gates an idle core, so both entries use WFI. Keep index 1:
	 * the generic s2idle selector skips fallback index 0, otherwise
	 * tick_freeze() and timekeeping suspension are never reached.
	 *
	 * Index 1 calls the cluster parking hooks, which need RCU watching:
	 * it leaves RCU itself, and its s2idle entry is plain WFI.
	 *
	 * Give index 1 a 15 us target residency, matching the governors'
	 * RESIDENCY_THRESHOLD_NS. With a lower value, TEO can skip
	 * tick_nohz_get_sleep_length() and retain the tick even with index 1
	 * selected: under a 1-7 us PM QoS latency limit, or when short idles
	 * dominate. sleep_length_ns then stays KTIME_MAX, so timer wakeups are
	 * miscounted as intercepts. At 15 us, the QoS, cold start and sub-15 us
	 * timer (bin 0 hits) cases get the real sleep length. Bursts of short
	 * non-timer wakeups still select index 0 and retain the tick. Keep
	 * exit_latency at 1 us so both WFI entries stay equal for s2idle
	 * latency limits, CFS idle-CPU selection, and cluster parking.
	 */
	if (!of_machine_compatible_match(apple_cyc_ovrd_machines)) {
		struct cpuidle_state *state = &apple_idle_driver.states[STATE_PWRDOWN];

		*state = apple_idle_driver.states[STATE_WFI];
		state->enter = apple_enter_wfi_park;
		state->enter_s2idle = apple_enter_wfi_rcu;
		state->target_residency = 15;
		state->flags = CPUIDLE_FLAG_RCU_IDLE;
		apple_idle_driver.state_count = STATE_PARK;
	}

	ret = cpuidle_register(&apple_idle_driver, NULL);
	if (ret)
		return ret;

	/* Parking hooks may have been registered before this driver probed. */
	guard(mutex)(&apple_park_lock);
	apple_cpuidle_registered = true;
	apple_cpuidle_update_park_state();
	return 0;
}

static const struct of_device_id apple_cpuidle_of_match[] = {
	{ .compatible = "apple,t6041-cpuidle" },
	{ .compatible = "apple,t8132-cpuidle" },
	{ .compatible = "apple,t8140-cpuidle" },
	{ }
};

static struct platform_driver apple_cpuidle_driver = {
	.driver = {
		.name = "cpuidle-apple",
		.of_match_table = apple_cpuidle_of_match,
	},
	.probe = apple_cpuidle_probe,
};

static int __init apple_cpuidle_init(void)
{
	struct platform_device *pdev;
	struct device_node *np;
	int ret;

	ret = platform_driver_register(&apple_cpuidle_driver);
	if (ret)
		return ret;

	/* DT-described systems are populated by the OF platform code. */
	np = of_find_matching_node(NULL, apple_cpuidle_of_match);
	if (np) {
		of_node_put(np);
		return 0;
	}

	if (!of_machine_is_compatible("apple,arm-platform"))
		return 0;

	/*
	 * The M1 to M3 machines (CPU PD) plus the M4-and-later ones that load
	 * the driver for its WFI state. The device-tree parts above are matched
	 * by their cpuidle node instead.
	 */
	if (!of_machine_compatible_match(apple_cyc_ovrd_machines) &&
	    !of_machine_is_compatible("apple,t6050") &&
	    !of_machine_is_compatible("apple,t8140") &&
	    !of_machine_is_compatible("apple,t8142") &&
	    !of_machine_is_compatible("apple,t8152"))
		return 0;

	/*
	 * T8142 and T8152 under aura's PSCI monitor idle through cpuidle-psci.
	 * Raw aura has no /psci node and would otherwise have no cpuidle
	 * driver, leaving idle cluster parking inactive and preventing s2idle
	 * from freezing the tick.
	 */
	if (of_machine_is_compatible("apple,t8142") ||
	    of_machine_is_compatible("apple,t8152")) {
		np = of_find_node_by_path("/psci");
		if (np) {
			of_node_put(np);
			return 0;
		}
	}

	pdev = platform_device_register_simple("cpuidle-apple", -1, NULL, 0);
	if (IS_ERR(pdev)) {
		platform_driver_unregister(&apple_cpuidle_driver);
		return PTR_ERR(pdev);
	}

	return 0;
}
device_initcall(apple_cpuidle_init);
