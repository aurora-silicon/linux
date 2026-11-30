// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright The Asahi Linux Contributors
 *
 * CPU idle support for Apple SoCs
 */

#include <linux/init.h>
#include <linux/cpuidle.h>
#include <linux/cpu_pm.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <linux/soc/apple/cpuidle.h>
#include <linux/srcu.h>
#include <asm/cpuidle.h>

enum idle_state {
	STATE_WFI,
	STATE_PWRDOWN,
	STATE_PWRDOWN_PARK,
	STATE_COUNT
};

/*
 * Cluster parking, see <linux/soc/apple/cpuidle.h>.
 *
 * The parking states call the hooks inside an SRCU read-side section that
 * also covers the time the CPU spends idle, unlike RCU, which does not watch
 * an idle CPU: apple_cpuidle_clear_park_ops() waits with it for every CPU
 * that entered with the old hooks to have left with them. apple_park_lock
 * serialises the hooks with the probe and the parking state's numbers.
 */
DEFINE_STATIC_SRCU(apple_park_srcu);
static const struct apple_cpuidle_park_ops __rcu *apple_park_ops;
static u32 apple_park_latency_ns;
static DEFINE_MUTEX(apple_park_lock);
/* The parking state, once the probe has picked the table; 0 until then. */
static int apple_park_index;
static bool apple_idle_registered;

/*
 * Parking costs two cluster transitions. Below a millisecond of idle the
 * saving at the slowest state is small against them, so the parking states
 * ask for at least that much: a policy choice, like the governors' other
 * thresholds, not a measured break-even.
 */
#define APPLE_PARK_MIN_RESIDENCY_US	1000

static __always_inline int apple_park_begin(unsigned int cpu,
					    const struct apple_cpuidle_park_ops **ops)
{
	int srcu;

	instrumentation_begin();
	srcu = srcu_read_lock(&apple_park_srcu);
	*ops = srcu_dereference(apple_park_ops, &apple_park_srcu);
	if (*ops)
		(*ops)->enter(cpu);
	instrumentation_end();
	return srcu;
}

static __always_inline void apple_park_end(unsigned int cpu,
					   const struct apple_cpuidle_park_ops *ops,
					   int srcu)
{
	instrumentation_begin();
	if (ops)
		ops->exit(cpu);
	srcu_read_unlock(&apple_park_srcu, srcu);
	instrumentation_end();
}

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

/* WFI; the cluster is parked once all of its CPUs idle in a parking state. */
static __cpuidle int apple_enter_wfi_park(struct cpuidle_device *dev,
					  struct cpuidle_driver *drv, int index)
{
	const struct apple_cpuidle_park_ops *ops;
	int srcu = apple_park_begin(dev->cpu, &ops);

	ct_cpuidle_enter();
	cpu_do_idle();
	ct_cpuidle_exit();

	apple_park_end(dev->cpu, ops, srcu);
	return index;
}

static __cpuidle int apple_enter_idle(struct cpuidle_device *dev, struct cpuidle_driver *drv, int index)
{
	const struct apple_cpuidle_park_ops *ops = NULL;
	int srcu = 0;

	/*
	 * Deep WFI will clobber FP state, among other things.
	 * The CPU PM notifier will take care of saving that and anything else
	 * that needs to be notified of the CPU powering down.
	 */
	if (cpu_pm_enter())
		return -1;

	if (index == STATE_PWRDOWN_PARK)
		srcu = apple_park_begin(dev->cpu, &ops);

	ct_cpuidle_enter();

	switch(index) {
	case STATE_PWRDOWN:
	case STATE_PWRDOWN_PARK:
		apple_cpu_deep_wfi();
		break;
	default:
		WARN_ON(1);
		break;
	}

	ct_cpuidle_exit();

	if (index == STATE_PWRDOWN_PARK)
		apple_park_end(dev->cpu, ops, srcu);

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
		 * CPU PD with the cluster parked, see apple_cpuidle_park_update(),
		 * which sets its numbers. Of no use without the hooks, so it
		 * stays disabled until they are set.
		 */
		[STATE_PWRDOWN_PARK] = {
			.enter			= apple_enter_idle,
			.enter_s2idle		= apple_enter_idle,
			.exit_latency		= 30,
			.target_residency	= 100,
			.power_usage            = 0,
			.name			= "CPU PD-park",
			.desc			= "CPU PD, cluster at its slowest",
			.flags			= CPUIDLE_FLAG_RCU_IDLE | CPUIDLE_FLAG_UNUSABLE,
		},
	},
	.safe_state_index = STATE_WFI,
	.state_count = STATE_COUNT,
};

/*
 * The parking state from M4 on, after the plain WFI copy: WFI, parking the
 * cluster, see apple_cpuidle_park_update(). Disabled until the hooks are set,
 * as CPU PD-park.
 */
static const struct cpuidle_state apple_wfi_park_state = {
	.enter			= apple_enter_wfi_park,
	.enter_s2idle		= apple_enter_wfi_park,
	.exit_latency		= 1,
	.target_residency	= 1,
	.power_usage            = UINT_MAX,
	.name			= "WFI-park",
	.desc			= "WFI, cluster at its slowest",
	.flags			= CPUIDLE_FLAG_RCU_IDLE | CPUIDLE_FLAG_UNUSABLE,
};

/*
 * Sets the numbers of the parking state from those of the state below it,
 * which it idles like. With the hooks, its exit latency adds the cluster's
 * return to its requested state, see <linux/soc/apple/cpuidle.h>, and its
 * target residency is at least APPLE_PARK_MIN_RESIDENCY_US and that exit
 * latency. Without them, it is the state below it again. Keeping the
 * latencies and residencies rising with the index keeps both the
 * governors' search and the s2idle selector, find_deepest_state(), from
 * stopping at the parking state before a deeper state that would fit.
 *
 * Before registration it also sets whether the parking state is usable;
 * apple_cpuidle_park_apply() switches it later. Called with apple_park_lock
 * held and, once the driver is registered, cpuidle paused.
 */
static void apple_cpuidle_park_update(void)
{
	struct cpuidle_state *park, *base;
	bool hooks = rcu_access_pointer(apple_park_ops);

	if (!apple_park_index)
		return;

	park = &apple_idle_driver.states[apple_park_index];
	base = &apple_idle_driver.states[apple_park_index - 1];
	park->exit_latency = base->exit_latency;
	park->target_residency = base->target_residency;
	if (hooks) {
		park->exit_latency += DIV_ROUND_UP(apple_park_latency_ns, NSEC_PER_USEC);
		park->target_residency = max3(park->target_residency,
					      (unsigned int)APPLE_PARK_MIN_RESIDENCY_US,
					      park->exit_latency);
	}
	park->exit_latency_ns = (u64)park->exit_latency * NSEC_PER_USEC;
	park->target_residency_ns = (u64)park->target_residency * NSEC_PER_USEC;

	if (!apple_idle_registered) {
		if (hooks)
			park->flags &= ~CPUIDLE_FLAG_UNUSABLE;
		else
			park->flags |= CPUIDLE_FLAG_UNUSABLE;
	}
}

/* Installs @ops, or none, and the parking state to match. */
static void apple_cpuidle_park_apply(const struct apple_cpuidle_park_ops *ops,
				     u32 latency_ns)
{
	bool registered = apple_idle_registered;

	lockdep_assert_held(&apple_park_lock);

	if (registered && !ops)
		cpuidle_driver_state_disabled(&apple_idle_driver, apple_park_index, true);
	if (registered)
		cpuidle_pause_and_lock();
	rcu_assign_pointer(apple_park_ops, ops);
	apple_park_latency_ns = latency_ns;
	apple_cpuidle_park_update();
	if (registered)
		cpuidle_resume_and_unlock();
	if (registered && ops)
		cpuidle_driver_state_disabled(&apple_idle_driver, apple_park_index, false);
}

/**
 * apple_cpuidle_set_park_ops - set the cluster parking hooks
 * @ops: the hooks, see <linux/soc/apple/cpuidle.h>
 * @latency_ns: the longest a cluster takes to return to its requested state
 *	after the first CPU has woken
 *
 * Return: 0, or -EBUSY if hooks are set already.
 */
int apple_cpuidle_set_park_ops(const struct apple_cpuidle_park_ops *ops,
			       u32 latency_ns)
{
	int ret = 0;

	mutex_lock(&apple_park_lock);
	if (rcu_access_pointer(apple_park_ops))
		ret = -EBUSY;
	else
		apple_cpuidle_park_apply(ops, latency_ns);
	mutex_unlock(&apple_park_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_cpuidle_set_park_ops);

/**
 * apple_cpuidle_clear_park_ops - clear the cluster parking hooks
 * @ops: the hooks given to apple_cpuidle_set_park_ops()
 *
 * Returns once no CPU is between the two hooks of @ops, and none calls them
 * again.
 */
void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	mutex_lock(&apple_park_lock);
	if (rcu_access_pointer(apple_park_ops) != ops) {
		mutex_unlock(&apple_park_lock);
		return;
	}
	apple_cpuidle_park_apply(NULL, 0);
	mutex_unlock(&apple_park_lock);

	/*
	 * A CPU that read @ops wakes from its WFI, or finds the interrupt
	 * pending before it, and calls the exit hook.
	 */
	wake_up_all_idle_cpus();
	synchronize_srcu(&apple_park_srcu);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_clear_park_ops);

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

	mutex_lock(&apple_park_lock);
	/*
	 * CPU PD writes CYC_OVRD, which only M1 to M3 let the OS write. From
	 * M4 on it is locked and the write is undefined, and WFI already
	 * power-gates an idle core, so the second entry is WFI too, and the
	 * parking state after it is WFI-park. Keep a plain WFI at index 1:
	 * the generic s2idle selector skips fallback index 0, otherwise
	 * tick_freeze() and timekeeping suspension are never reached, and the
	 * parking state's exit latency may be above a system wakeup latency
	 * limit that plain WFI meets.
	 */
	if (!of_machine_compatible_match(apple_cyc_ovrd_machines)) {
		apple_idle_driver.states[STATE_PWRDOWN] = apple_idle_driver.states[STATE_WFI];
		apple_idle_driver.states[STATE_PWRDOWN_PARK] = apple_wfi_park_state;
	}
	apple_park_index = STATE_PWRDOWN_PARK;
	apple_cpuidle_park_update();

	ret = cpuidle_register(&apple_idle_driver, NULL);
	apple_idle_registered = !ret;
	mutex_unlock(&apple_park_lock);
	return ret;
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
	    !of_machine_is_compatible("apple,t8142"))
		return 0;

	/*
	 * T8142 under aura's PSCI monitor idles through cpuidle-psci
	 * (t8142-j813-psci-idle.dtsi). Raw aura has no /psci node and would
	 * otherwise have no cpuidle driver, so s2idle never freezes the tick.
	 */
	if (of_machine_is_compatible("apple,t8142")) {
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
