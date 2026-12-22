// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Copyright The Asahi Linux Contributors
 *
 * CPU idle support for Apple SoCs
 */

#include <linux/init.h>
#include <linux/cpuidle.h>
#include <linux/cpu_pm.h>
#include <linux/irqflags.h>
#include <linux/jump_label.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/smp.h>
#include <linux/soc/apple/cpuidle.h>
#include <linux/tick.h>
#include <asm/cpuidle.h>

enum idle_state {
	STATE_WFI,
	STATE_PWRDOWN,
	STATE_COUNT
};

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
 * cpufreq driver, which may be a module. A CPU runs @enter, its WFI and @exit,
 * as well as @unpark on idle-loop exit, with interrupts off, so a CPU that
 * takes an interrupt is outside every hook and reads anything stored before
 * the interrupt was sent: apple_cpuidle_park_sync() waits for that.
 */
static const struct apple_cpuidle_park_ops *apple_park_ops;
static DEFINE_MUTEX(apple_park_lock);
DEFINE_STATIC_KEY_FALSE(apple_cpuidle_park_active);
static DEFINE_PER_CPU(bool, apple_park_pending);

/* WFI, calling the parking hooks around it. */
static __cpuidle int apple_enter_wfi_park(struct cpuidle_device *dev,
					  struct cpuidle_driver *drv, int index)
{
	const struct apple_cpuidle_park_ops *ops;
	void *cookie = NULL;

	instrumentation_begin();
	/* Pairs with the release in apple_cpuidle_set_park_ops(). */
	ops = smp_load_acquire(&apple_park_ops);
	if (ops) {
		if (!dev->states_usage[STATE_PWRDOWN].disable) {
			cookie = ops->enter(dev->cpu, READ_ONCE(dev->next_hrtimer),
					    cpuidle_governor_latency_req(dev->cpu));
		} else if (__this_cpu_read(apple_park_pending)) {
			__this_cpu_write(apple_park_pending, false);
			if (ops->unpark)
				ops->unpark(dev->cpu);
		}
	}
	if (cookie)
		__this_cpu_write(apple_park_pending, false);
	instrumentation_end();

	apple_enter_wfi_rcu(dev, drv, index);

	if (cookie) {
		instrumentation_begin();
		if (ops->exit(cookie))
			__this_cpu_write(apple_park_pending, true);
		instrumentation_end();
	}

	return index;
}

/*
 * Called from do_idle() once the idle loop exits for runnable work (after
 * interrupts were enabled and the wake-up interrupt set need_resched()), or
 * from handle_softirqs() when pending softirqs remain after the first pass
 * (before restarting inline or waking ksoftirqd). Runs with preemption (or
 * interrupts) disabled and disables interrupts around @unpark so
 * apple_cpuidle_park_sync() serialises policy/module teardown against it.
 */
void __apple_cpuidle_idle_exit(void)
{
	const struct apple_cpuidle_park_ops *ops;
	unsigned long flags;

	if (!__this_cpu_read(apple_park_pending))
		return;

	local_irq_save(flags);
	__this_cpu_write(apple_park_pending, false);
	/* Pairs with the release in apple_cpuidle_set_park_ops(). */
	ops = smp_load_acquire(&apple_park_ops);
	if (ops && ops->unpark)
		ops->unpark(smp_processor_id());
	local_irq_restore(flags);
}

#if IS_ENABLED(CONFIG_KUNIT)
void apple_cpuidle_kunit_set_park_pending(bool pending)
{
	__this_cpu_write(apple_park_pending, pending);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_kunit_set_park_pending);
#endif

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
	static_branch_enable(&apple_cpuidle_park_active);
	/* Pairs with the acquire in apple_enter_wfi_park() and idle exit. */
	smp_store_release(&apple_park_ops, ops);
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
 * interrupt. A CPU inside @enter/@exit or @unpark takes it only once it has
 * left the hook, and the next call reads what the caller stored before the
 * sync. A CPU in WFI wakes for it, so the wait is bounded. Offline CPUs are
 * outside the hooks; the caller keeps them from coming online, or stores
 * before they do.
 */
void apple_cpuidle_park_sync(const struct cpumask *cpus)
{
	on_each_cpu_mask(cpus, apple_cpuidle_park_nop, NULL, true);
}
EXPORT_SYMBOL_GPL(apple_cpuidle_park_sync);

/**
 * apple_cpuidle_next_hrtimer - return the local CPU's next timer expiry
 *
 * Called with interrupts disabled from the cluster parking enter hook after
 * cancelling a local hrtimer so the hook can observe the reprogrammed
 * clockevent expiry.
 */
ktime_t apple_cpuidle_next_hrtimer(void)
{
	return tick_nohz_get_next_hrtimer();
}
EXPORT_SYMBOL_GPL(apple_cpuidle_next_hrtimer);

/**
 * apple_cpuidle_clear_park_ops - clear the cluster parking hooks
 * @ops: the hooks given to apple_cpuidle_set_park_ops()
 *
 * Returns once no CPU is inside any hook of @ops, and none calls them again.
 */
void apple_cpuidle_clear_park_ops(const struct apple_cpuidle_park_ops *ops)
{
	guard(mutex)(&apple_park_lock);
	if (apple_park_ops != ops)
		return;
	WRITE_ONCE(apple_park_ops, NULL);
	apple_cpuidle_park_sync(cpu_possible_mask);
	static_branch_disable(&apple_cpuidle_park_active);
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

	switch(index) {
	case STATE_PWRDOWN:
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
	/*
	 * CPU PD writes CYC_OVRD, which only M1 to M3 let the OS write. From
	 * M4 on it is locked and the write is undefined, and WFI already
	 * power-gates an idle core, so both entries use WFI. Keep index 1:
	 * the generic s2idle selector skips fallback index 0, otherwise
	 * tick_freeze() and timekeeping suspension are never reached.
	 *
	 * Both states call the cluster parking hooks (gated on state 1 being
	 * enabled), which need RCU watching, so they leave RCU themselves,
	 * while s2idle stays plain WFI.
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
		struct cpuidle_state *wfi = &apple_idle_driver.states[STATE_WFI];
		struct cpuidle_state *park = &apple_idle_driver.states[STATE_PWRDOWN];

		wfi->enter = apple_enter_wfi_park;
		wfi->enter_s2idle = apple_enter_wfi_rcu;
		wfi->flags = CPUIDLE_FLAG_RCU_IDLE;

		*park = *wfi;
		park->target_residency = 15;
	}

	return cpuidle_register(&apple_idle_driver, NULL);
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
