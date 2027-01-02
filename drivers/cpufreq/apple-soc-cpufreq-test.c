// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Apple SoC CPU cluster performance state driver: the
 * per-SoC command and status register layouts, the waited-for and the lazily
 * verified request paths, idle parking, the fast die-temperature limit
 * arithmetic and its devicetree parsing, and the board thermal ownership cap.
 *
 * The cluster registers are a block of ordinary memory: the driver only uses
 * plain MMIO accessors on its base pointer, and no test maps a device. A
 * written request reads back as accepted, as on an idle cluster; a test sets
 * the busy bit or another state itself to play the hardware.
 *
 * Most tests run on a cpufreq policy that is not known to the cpufreq core.
 * The ->get() and thermal ownership tests need a policy of the core, so their
 * suite registers a cpufreq driver of its own, whose requests do nothing, and
 * is skipped where a cpufreq driver is already registered.
 *
 * Included by apple-soc-cpufreq.c.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/cpu_cooling.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irqflags.h>
#include <linux/kernfs.h>
#include <linux/kthread.h>
#include <linux/sched/clock.h>
#include <trace/events/power.h>

#define CFT_REGS_SIZE	0x100
#define CFT_NR_STATES	5

/* Frequencies in kHz and the P-state (OPP level) of each; made-up values. */
static const struct cpufreq_frequency_table cft_table[CFT_NR_STATES + 1] = {
	{ .driver_data = 1, .frequency = 600000 },
	{ .driver_data = 4, .frequency = 1200000 },
	{ .driver_data = 7, .frequency = 1800000 },
	{ .driver_data = 10, .frequency = 2400000 },
	{ .driver_data = 15, .frequency = 3000000 },
	{ .frequency = CPUFREQ_TABLE_END },
};

struct cft_ctx {
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv;
	struct cpufreq_frequency_table *table;
	u8 *regs;
};

static u64 cft_cmd(u8 *regs)
{
	return le64_to_cpup((__le64 *)(regs + APPLE_DVFS_CMD));
}

static void cft_set_cmd(u8 *regs, u64 val)
{
	*(__le64 *)(regs + APPLE_DVFS_CMD) = cpu_to_le64(val);
}

static void cft_set_status(u8 *regs, u32 val)
{
	*(__le32 *)(regs + APPLE_DVFS_STATUS) = cpu_to_le32(val);
}

static void cft_priv_init(struct apple_cpu_priv *priv, u8 *regs,
			  const struct apple_soc_cpufreq_info *info,
			  unsigned int pstate)
{
	/* As apple_soc_cpufreq_init() leaves it. */
	priv->reg_base = (void __iomem __force *)regs;
	priv->info = info;
	raw_spin_lock_init(&priv->lock);
	hrtimer_setup(&priv->verify_timer, apple_soc_cpufreq_verify,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	priv->pending_pstate = -1;
	priv->cap_pstate = info->max_pstate;
	priv->waited = true;
	priv->expected_pstate = pstate;
	cft_set_cmd(regs, pstate);
}

/*
 * The T6050 for the tests that leave a request busy: a virtual CPU may stall
 * for longer than the real timeout. A test that waits it out sets that again.
 */
static struct apple_soc_cpufreq_info cft_long_info;

static void cft_use_long_timeout(struct apple_cpu_priv *priv)
{
	cft_long_info = soc_t6050_info;
	cft_long_info.transition_timeout_us = 60 * USEC_PER_SEC;
	priv->info = &cft_long_info;
}

/* A cluster of @info that idles in @pstate, with the cft_table states. */
static struct cft_ctx *cft_setup(struct kunit *test,
				 const struct apple_soc_cpufreq_info *info,
				 unsigned int pstate)
{
	struct cft_ctx *prev = test->priv;
	struct cft_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->regs = kunit_kzalloc(test, CFT_REGS_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->regs);
	ctx->table = kunit_kzalloc(test, sizeof(cft_table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->table);
	memcpy(ctx->table, cft_table, sizeof(cft_table));
	ctx->policy = kunit_kzalloc(test, sizeof(*ctx->policy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->policy);
	ctx->priv = kunit_kzalloc(test, sizeof(*ctx->priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->priv);

	/* A test may set up one cluster after another, on the same device. */
	if (prev) {
		hrtimer_cancel(&prev->priv->verify_timer);
		ctx->priv->cpu_dev = prev->priv->cpu_dev;
	} else {
		static atomic_t device_id = ATOMIC_INIT(0);
		char name[32];

		/* The previous driver's kobject may still be awaiting release. */
		snprintf(name, sizeof(name), "apple-cpufreq-test-%u",
			 atomic_inc_return(&device_id));
		ctx->priv->cpu_dev = kunit_device_register(test, name);
	}
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctx->priv->cpu_dev);
	cft_priv_init(ctx->priv, ctx->regs, info, pstate);

	ctx->policy->freq_table = ctx->table;
	ctx->policy->freq_table_sorted = CPUFREQ_TABLE_SORTED_ASCENDING;
	ctx->policy->min = ctx->table[0].frequency;
	ctx->policy->max = ctx->table[CFT_NR_STATES - 1].frequency;
	ctx->policy->cur = ctx->table[0].frequency;
	ctx->policy->fast_switch_enabled = info->verify_transition;
	ctx->policy->driver_data = ctx->priv;
	ctx->priv->policy = ctx->policy;
	ctx->priv->unique_pstates = apple_soc_cpufreq_pstates_unique(ctx->table);

	test->priv = ctx;
	return ctx;
}

static void cft_exit(struct kunit *test)
{
	struct cft_ctx *ctx = test->priv;

	if (ctx && ctx->priv)
		hrtimer_cancel(&ctx->priv->verify_timer);
}

/*
 * The lazily verified paths arm the verify timer, a hard interrupt timer due
 * within a millisecond or less. A test calls them with interrupts off, so
 * that the timer cannot run, and ends the section here: this returns whether
 * the timer was armed, and cancels it. The test then runs the timer callback
 * itself, in the state it has prepared.
 */
static bool cft_thaw(struct cft_ctx *ctx, unsigned long flags)
{
	bool queued = hrtimer_is_queued(&ctx->priv->verify_timer);

	hrtimer_cancel(&ctx->priv->verify_timer);
	local_irq_restore(flags);
	return queued;
}

/* Runs the verify timer callback once, as cft_thaw() describes. */
static bool cft_verify(struct cft_ctx *ctx)
{
	unsigned long flags;

	local_irq_save(flags);
	apple_soc_cpufreq_verify(&ctx->priv->verify_timer);
	return cft_thaw(ctx, flags);
}

static bool cft_lazy_request(struct cft_ctx *ctx, unsigned int index,
			     unsigned int *freq)
{
	unsigned long flags;

	local_irq_save(flags);
	*freq = apple_soc_cpufreq_lazy_request(ctx->policy, index);
	return cft_thaw(ctx, flags);
}

static bool cft_lazy_cap(struct cft_ctx *ctx, unsigned int cap,
			 unsigned int freq, int *moved)
{
	unsigned long flags;

	local_irq_save(flags);
	*moved = apple_soc_cpufreq_lazy_cap(ctx->priv, cap, freq);
	return cft_thaw(ctx, flags);
}

/*
 * Register layouts
 */

struct cft_layout {
	const char *compatible;
	u64 ps1_mask;
	u64 cur_pstate_mask;
	u64 min_pstate;
	u64 max_pstate;
	bool has_ps2;
};

static const struct cft_layout cft_layouts[] = {
	{ "apple,s5l8960x-cluster-cpufreq", GENMASK(24, 22), GENMASK(5, 3), 0, 7, false },
	{ "apple,t8103-cluster-cpufreq", GENMASK(4, 0), GENMASK(7, 4), 0, 15, true },
	{ "apple,t6030-cluster-cpufreq", GENMASK(4, 0), GENMASK(9, 5), 1, 31, false },
	{ "apple,t6031-cluster-cpufreq", GENMASK(4, 0), GENMASK(9, 5), 1, 31, false },
	{ "apple,t8122-cluster-cpufreq", GENMASK(4, 0), GENMASK(9, 5), 1, 31, false },
	{ "apple,t6020-cluster-cpufreq", GENMASK(4, 0), GENMASK(9, 5), 0, 31, false },
	{ "apple,t8112-cluster-cpufreq", GENMASK(4, 0), GENMASK(9, 5), 0, 31, false },
	{ "apple,t8132-cluster-cpufreq", GENMASK(4, 0), 0, 1, 31, false },
	{ "apple,cluster-cpufreq", GENMASK(4, 0), 0, 0, 15, false },
	{ "apple,t8140-cluster-cpufreq", GENMASK(4, 0), 0, 1, 31, false },
	{ "apple,t6050-cluster-cpufreq", GENMASK(4, 0), 0, 0, 31, false },
	{ "apple,t8142-cluster-cpufreq", GENMASK(4, 0), 0, 1, 31, false },
	{ "apple,t8152-cluster-cpufreq", GENMASK(4, 0), 0, 2, 31, false },
};

static void cft_layout_desc(const struct cft_layout *l, char *desc)
{
	strscpy(desc, l->compatible, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(cft_layout, cft_layouts, cft_layout_desc);

static const struct apple_soc_cpufreq_info *cft_match(const char *compatible)
{
	const struct of_device_id *id;

	for (id = apple_soc_cpufreq_of_match; id->compatible[0]; id++)
		if (!strcmp(id->compatible, compatible))
			return id->data;
	return NULL;
}

/* Each compatible selects the layout of its SoC. */
static void cft_test_layout(struct kunit *test)
{
	const struct cft_layout *l = test->param_value;
	const struct apple_soc_cpufreq_info *info = cft_match(l->compatible);

	KUNIT_ASSERT_NOT_NULL(test, info);
	KUNIT_EXPECT_EQ(test, info->ps1_mask, l->ps1_mask);
	KUNIT_EXPECT_EQ(test, info->ps1_shift, __ffs64(l->ps1_mask));
	KUNIT_EXPECT_EQ(test, info->cur_pstate_mask, l->cur_pstate_mask);
	if (l->cur_pstate_mask)
		KUNIT_EXPECT_EQ(test, info->cur_pstate_shift,
				__ffs64(l->cur_pstate_mask));
	KUNIT_EXPECT_EQ(test, info->min_pstate, l->min_pstate);
	KUNIT_EXPECT_EQ(test, info->max_pstate, l->max_pstate);
	KUNIT_EXPECT_EQ(test, info->has_ps2, l->has_ps2);
}

/* What every layout must satisfy for the request and readback code to work. */
static void cft_test_layout_invariants(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_soc_cpufreq_of_match; id->compatible[0]; id++) {
		const struct apple_soc_cpufreq_info *info = id->data;

		KUNIT_ASSERT_NOT_NULL_MSG(test, info, "%s", id->compatible);
		KUNIT_ASSERT_NE_MSG(test, info->ps1_mask, 0, "%s", id->compatible);
		/* The request field holds every P-state. */
		KUNIT_EXPECT_EQ_MSG(test, info->ps1_shift, __ffs64(info->ps1_mask),
				    "%s", id->compatible);
		KUNIT_EXPECT_LE_MSG(test, info->min_pstate, info->max_pstate,
				    "%s", id->compatible);
		KUNIT_EXPECT_LE_MSG(test, info->max_pstate,
				    info->ps1_mask >> info->ps1_shift,
				    "%s", id->compatible);
		KUNIT_EXPECT_LE_MSG(test, info->max_unmanaged_pstate, info->max_pstate,
				    "%s", id->compatible);
		if (info->has_ps2)
			KUNIT_EXPECT_LE_MSG(test, info->max_pstate,
					    FIELD_MAX(APPLE_DVFS_CMD_PS2),
					    "%s", id->compatible);
		/* So does the status field, where the SoC has one. */
		if (info->cur_pstate_mask) {
			KUNIT_EXPECT_EQ_MSG(test, info->cur_pstate_shift,
					    __ffs64(info->cur_pstate_mask),
					    "%s", id->compatible);
			KUNIT_EXPECT_LE_MSG(test, info->max_pstate,
					    info->cur_pstate_mask >> info->cur_pstate_shift,
					    "%s", id->compatible);
		}
		/* Verification reads the request back as APPLE_DVFS_CMD_PS1. */
		if (info->verify_transition)
			KUNIT_EXPECT_EQ_MSG(test, info->ps1_mask, APPLE_DVFS_CMD_PS1,
					    "%s", id->compatible);
		if (info->pstate_alias_from || info->pstate_alias_to) {
			KUNIT_EXPECT_GE_MSG(test, info->pstate_alias_from,
					    info->min_pstate, "%s",
					    id->compatible);
			KUNIT_EXPECT_LE_MSG(test, info->pstate_alias_from,
					    info->max_pstate, "%s",
					    id->compatible);
			KUNIT_EXPECT_GE_MSG(test, info->pstate_alias_to,
					    info->min_pstate, "%s",
					    id->compatible);
			KUNIT_EXPECT_LE_MSG(test, info->pstate_alias_to,
					    info->max_pstate, "%s",
					    id->compatible);
			KUNIT_EXPECT_NE_MSG(test, info->pstate_alias_from,
					    info->pstate_alias_to, "%s",
					    id->compatible);
		}
	}
}

struct cft_write {
	const char *name;
	const struct apple_soc_cpufreq_info *info;
	u64 before;
	unsigned int pstate;
	u64 after;
};

static const struct cft_write cft_writes[] = {
	{ "t8103 sets PS1 and PS2", &soc_t8103_info, 0, 9,
	  BIT(25) | (9 << 12) | 9 },
	{ "t8103 replaces PS1 and PS2 only", &soc_t8103_info, ~0ULL, 9,
	  (~0ULL & ~(GENMASK_ULL(15, 12) | GENMASK_ULL(4, 0))) | (9 << 12) | 9 },
	{ "t8112 sets PS1", &soc_t8112_info, 0, 21, BIT(25) | 21 },
	{ "t8112 leaves the PS2 bits", &soc_t8112_info, ~0ULL, 21,
	  (~0ULL & ~GENMASK_ULL(4, 0)) | 21 },
	{ "s5l8960x sets bits 24:22", &soc_s5l8960x_info, 0, 5,
	  BIT(25) | (5 << 22) },
	{ "s5l8960x replaces bits 24:22 only", &soc_s5l8960x_info, ~0ULL, 5,
	  (~0ULL & ~GENMASK_ULL(24, 22)) | (5 << 22) },
	{ "t8140 highest state", &soc_t8140_info, 0, 31, BIT(25) | 31 },
	{ "t8132 lowest state", &soc_t8132_info, GENMASK_ULL(4, 0), 0, BIT(25) },
	{ "generic", &soc_default_info, 3, 12, BIT(25) | 12 },
};

static void cft_write_desc(const struct cft_write *w, char *desc)
{
	strscpy(desc, w->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(cft_write, cft_writes, cft_write_desc);

/* A request replaces the state fields of its SoC and sets the SET bit. */
static void cft_test_write(struct kunit *test)
{
	const struct cft_write *w = test->param_value;
	struct cft_ctx *ctx = cft_setup(test, w->info, 0);

	apple_soc_cpufreq_write(ctx->priv, w->before, w->pstate);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), w->after);
}

static void cft_test_timeout(struct kunit *test)
{
	static const struct apple_soc_cpufreq_info own = {
		.transition_timeout_us = 1234,
	};
	static const struct apple_soc_cpufreq_info none = {};

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_timeout(&own), 1234);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_timeout(&none),
			APPLE_DVFS_TRANSITION_TIMEOUT);
}

/*
 * Waited-for requests
 */

/* The frequency-table index selects the P-state, not the other way round. */
static void cft_test_request(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8103_info, 4);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 3), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | (10 << 12) | 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 0), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | (1 << 12) | 1);
}

/* A P-state outside the range of the SoC is refused before any write. */
static void cft_test_request_range(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8103_info, 4);

	ctx->table[4].driver_data = 16;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	ctx->table[4].driver_data = 15;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 4), 0);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15);

	/* The states of T8152 start at 2, those of T8140 at 1. */
	ctx = cft_setup(test, &soc_t8152_info, 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
	ctx->table[0].driver_data = 2;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 0), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 2);

	ctx = cft_setup(test, &soc_t8140_info, 4);
	ctx->table[0].driver_data = 0;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	ctx->table[0].driver_data = 1;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_request(ctx->policy, 0), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 1);
}

/* A SoC that does not verify drops a request to a busy cluster, no more. */
static void cft_test_set_pstate_busy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);

	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), -EIO);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);

	cft_set_cmd(ctx->regs, 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 10);
}

static void cft_test_set_pstate_verified(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 10);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 10);

	/* The accepted state is not requested again. */
	cft_set_cmd(ctx->regs, 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
}

/* A state nobody asked for stops all requests: someone else owns the cluster. */
static void cft_test_set_pstate_unexpected(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);

	cft_set_cmd(ctx->regs, 7);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), -EIO);
	KUNIT_EXPECT_TRUE(test, ctx->priv->transition_failed);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 7);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 4);

	/* Not even one that would now match. */
	cft_set_cmd(ctx->regs, 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), -EIO);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
}

static void cft_test_set_pstate_verified_busy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);

	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_pstate(ctx->priv, 10), -EIO);
	KUNIT_EXPECT_TRUE(test, ctx->priv->transition_failed);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 4);
}

/* ->fast_switch() of a SoC that does not verify: lowest state at or above. */
static void cft_test_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8103_info, 4);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_fast_switch(ctx->policy, 1300000),
			1800000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | (7 << 12) | 7);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_fast_switch(ctx->policy, 600000),
			600000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | (1 << 12) | 1);
	/* The policy limits clamp the target. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_fast_switch(ctx->policy, UINT_MAX),
			3000000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | (15 << 12) | 15);
	ctx->policy->max = 2400000;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_fast_switch(ctx->policy, 3000000),
			2400000);

	/* 0 tells the scheduler that nothing was requested. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_fast_switch(ctx->policy, 600000), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 10);
}

static void cft_test_pstate_freq(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 1), 600000);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 15), 3000000);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 5), 0);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 31), 0);
	/* An entry the core has marked invalid has no frequency. */
	ctx->table[2].frequency = CPUFREQ_ENTRY_INVALID;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 7), 0);
}

/*
 * The frequency of a state is that of its table entry. Only a state without
 * one takes that of the fast die-temperature limit, if it is the limit.
 */
static void cft_test_state_freq(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6031_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;

	priv->cap_pstate = 8;
	priv->cap_freq = 2000000;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 1), 600000);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 15), 3000000);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 8), 2000000);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 9), 0);
	/* No limit has been set yet: its frequency is not known either. */
	priv->cap_freq = 0;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 8), 0);

	/* The table goes first, also through the alias of an inherited state. */
	priv->cap_pstate = 7;
	priv->cap_freq = 2000000;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 7), 1800000);
	ctx->table[0].driver_data = 2;
	priv->cap_pstate = 1;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 1), 600000);

	/* An entry the core has marked invalid is no entry. */
	ctx->table[2].frequency = CPUFREQ_ENTRY_INVALID;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 7), 0);
	priv->cap_pstate = 7;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_state_freq(priv, 7), 2000000);
}

/* The pending request goes before the one last written, P-state 0 included. */
static void cft_test_requested_pstate(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_requested_pstate(ctx->priv), 4);
	ctx->priv->pending_pstate = 15;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_requested_pstate(ctx->priv), 15);
	ctx->priv->pending_pstate = 0;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_requested_pstate(ctx->priv), 0);
	ctx->priv->pending_pstate = -1;
	ctx->priv->expected_pstate = 0;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_requested_pstate(ctx->priv), 0);
}

/*
 * Lazily verified requests
 */

/* An idle cluster takes the request at once; the timer verifies it. */
static void cft_test_lazy_idle(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool queued;

	queued = cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_EQ(test, freq, 2400000);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 10);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_FALSE(test, priv->waited);
	KUNIT_EXPECT_EQ(test, ktime_us_delta(priv->verify_deadline, priv->write_time),
			APPLE_DVFS_TRANSITION_TIMEOUT);

	/* The cluster accepted it: the timer has nothing to say or do. */
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);

	/* The accepted state is not written again. */
	cft_set_cmd(ctx->regs, 10);
	queued = cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_EQ(test, freq, 2400000);
	KUNIT_EXPECT_FALSE(test, queued);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);
}

/* A busy cluster keeps the newest request pending; the timer writes it. */
static void cft_test_lazy_busy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool queued;

	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	queued = cft_lazy_request(ctx, 3, &freq);
	/* Committed all the same: schedutil does not ask twice. */
	KUNIT_EXPECT_EQ(test, freq, 2400000);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_NE(test, ktime_to_ns(priv->verify_deadline), 0);

	queued = cft_lazy_request(ctx, 2, &freq);
	KUNIT_EXPECT_EQ(test, freq, 1800000);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 7);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 4);

	/* Still busy, within the timeout: the timer looks again. */
	priv->verify_deadline = ktime_add_ms(ktime_get(), 60 * MSEC_PER_SEC);
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 7);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* The transition finished as expected: the pending request goes out. */
	cft_set_cmd(ctx->regs, 4);
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);

	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/* A pending request for the state the cluster settled in is not written. */
static void cft_test_lazy_pending_same(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);

	ctx->priv->pending_pstate = 4;
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, -1);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
}

/* An unexpected state fails the request; the timer reports it, once. */
static void cft_test_lazy_unexpected(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool queued;

	cft_set_cmd(ctx->regs, 9);
	queued = cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_EQ(test, freq, 0);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_TRUE(test, priv->failure_unreported);
	KUNIT_EXPECT_EQ(test, priv->failure_command, 9);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 9);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);

	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);

	/* No request after a failure, even one that would now match. */
	cft_set_cmd(ctx->regs, 4);
	queued = cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_EQ(test, freq, 0);
	KUNIT_EXPECT_FALSE(test, queued);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	priv->pending_pstate = 10;
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
}

/* The timer finds what a request did not: the last request of a burst. */
static void cft_test_lazy_verify_fails(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;

	/* The state changed under us. */
	cft_set_cmd(ctx->regs, 9);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);
	KUNIT_EXPECT_EQ(test, priv->failure_command, 9);

	/* Busy for longer than the timeout; the pending request is dropped. */
	ctx = cft_setup(test, &soc_t8140_info, 4);
	priv = ctx->priv;
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	priv->pending_pstate = 7;
	priv->verify_deadline = ktime_sub_us(ktime_get(), 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->failure_command, APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 4);
}

static void cft_test_lazy_range(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	unsigned int freq;
	bool queued;

	ctx->table[3].driver_data = 0;
	queued = cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_FALSE(test, queued);
	KUNIT_EXPECT_EQ(test, freq, 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	/* Not a fast-switch request at all: waited-for requests keep the cluster. */
	KUNIT_EXPECT_TRUE(test, ctx->priv->waited);
}

/* ->fast_switch() of a lazily verified SoC, with and without a limit. */
static void cft_test_lazy_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	unsigned int freq;
	bool queued;

	local_irq_save(flags);
	freq = apple_soc_cpufreq_fast_switch(ctx->policy, 1300000);
	queued = cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, freq, 1800000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);

	/* Above the limit: the limit is requested, and returned. */
	priv->cap_pstate = 4;
	priv->cap_freq = 1200000;
	local_irq_save(flags);
	freq = apple_soc_cpufreq_fast_switch(ctx->policy, 3000000);
	queued = cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, freq, 1200000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 4);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 15);

	/* At the limit: as asked. */
	local_irq_save(flags);
	freq = apple_soc_cpufreq_fast_switch(ctx->policy, 1200000);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_EQ(test, freq, 1200000);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 4);
}

/* ->fast_switch() with interrupts off, see cft_thaw(). */
static unsigned int cft_fast_switch(struct cft_ctx *ctx, unsigned int target)
{
	unsigned long flags;
	unsigned int freq;

	local_irq_save(flags);
	freq = apple_soc_cpufreq_fast_switch(ctx->policy, target);
	cft_thaw(ctx, flags);
	return freq;
}

/* Puts the cluster in @pstate, idle or busy, with no request pending. */
static void cft_reset_state(struct cft_ctx *ctx, unsigned int pstate, bool busy)
{
	const struct apple_soc_cpufreq_info *info = ctx->priv->info;

	ctx->priv->expected_pstate = pstate;
	ctx->priv->pending_pstate = -1;
	cft_set_cmd(ctx->regs, (busy ? APPLE_DVFS_CMD_BUSY : 0) |
			       ((u64)pstate << info->ps1_shift));
}

/*
 * ->target_index() and ->fast_switch() accept the same P-states on every SoC,
 * those from min_pstate to max_pstate, and write nothing for the others.
 */
static void cft_test_target_range(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_soc_cpufreq_of_match; id->compatible[0]; id++) {
		const struct apple_soc_cpufreq_info *info = id->data;
		struct cft_ctx *ctx = cft_setup(test, info, 4);
		unsigned int pstate;

		for (pstate = 0; pstate <= info->max_pstate + 2; pstate++) {
			bool valid = pstate >= info->min_pstate &&
				     pstate <= info->max_pstate;
			u64 before, written = valid ? pstate : 4;
			int ret;

			ctx->table[4].driver_data = pstate;

			cft_reset_state(ctx, 4, false);
			before = cft_cmd(ctx->regs);
			ret = apple_soc_cpufreq_set_target(ctx->policy, 4);
			KUNIT_EXPECT_EQ_MSG(test, ret, valid ? 0 : -EINVAL,
					    "%s P-state %u", id->compatible, pstate);
			KUNIT_EXPECT_EQ_MSG(test,
					    (cft_cmd(ctx->regs) & info->ps1_mask) >>
					    info->ps1_shift, written,
					    "%s P-state %u", id->compatible, pstate);
			if (!valid)
				KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), before);

			cft_reset_state(ctx, 4, false);
			KUNIT_EXPECT_EQ_MSG(test, cft_fast_switch(ctx, 3000000),
					    valid ? 3000000 : 0,
					    "%s P-state %u", id->compatible, pstate);
			KUNIT_EXPECT_EQ_MSG(test,
					    (cft_cmd(ctx->regs) & info->ps1_mask) >>
					    info->ps1_shift, written,
					    "%s P-state %u", id->compatible, pstate);
			if (!valid)
				KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), before);
		}
	}
}

/*
 * One fast switch to @target from table entry @start: table entry @want is
 * requested and reported, at once by an idle cluster, by the timer if busy.
 */
static void cft_check_target(struct kunit *test, struct cft_ctx *ctx,
			     unsigned int target, unsigned int start,
			     unsigned int want, bool busy)
{
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int from = cft_table[start].driver_data;
	unsigned int pstate = cft_table[want].driver_data;
	unsigned int freq;

	cft_reset_state(ctx, from, busy);
	freq = cft_fast_switch(ctx, target);
	KUNIT_EXPECT_EQ_MSG(test, freq, cft_table[want].frequency,
			    "target=%u min=%u max=%u cap=%u busy=%d", target,
			    ctx->policy->min, ctx->policy->max, priv->cap_pstate, busy);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, freq);
	if (busy) {
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, pstate);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | from);
		cft_set_cmd(ctx->regs, from);
		cft_verify(ctx);
		KUNIT_EXPECT_EQ(test, ctx->policy->cur, freq);
	}
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, pstate);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), pstate);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/* Targets at and next to each state, and beyond both ends of the table. */
static void cft_check_targets(struct kunit *test, struct cft_ctx *ctx,
			      unsigned int lo, unsigned int hi, unsigned int cap)
{
	unsigned int start = (lo + cap) % CFT_NR_STATES;
	unsigned int t, want;
	int delta;

	for (t = 0; t < CFT_NR_STATES; t++) {
		for (delta = -1; delta <= 1; delta++) {
			unsigned int target = cft_table[t].frequency + delta;

			/* Just above a state is the next one up. */
			want = min(clamp(t + (delta > 0), lo, hi), cap);
			cft_check_target(test, ctx, target, start, want, false);
			cft_check_target(test, ctx, target, start, want, true);
		}
	}
	cft_check_target(test, ctx, 0, start, min(lo, cap), false);
	cft_check_target(test, ctx, UINT_MAX, start, min(hi, cap), false);
}

/*
 * A fast switch selects the slowest state at or above the target within the
 * policy limits, or the fastest within them, and then at most the fast
 * die-temperature limit, which goes before the policy minimum.
 */
static void cft_test_target_bounds(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 1);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int lo, hi, cap;

	cft_use_long_timeout(priv);
	for (lo = 0; lo < CFT_NR_STATES; lo++) {
		for (hi = lo; hi < CFT_NR_STATES; hi++) {
			ctx->policy->min = cft_table[lo].frequency;
			ctx->policy->max = cft_table[hi].frequency;
			for (cap = 0; cap < CFT_NR_STATES; cap++) {
				priv->cap_pstate = cft_table[cap].driver_data;
				priv->cap_freq = cft_table[cap].frequency;
				cft_check_targets(test, ctx, lo, hi, cap);
			}
		}
	}
}

/*
 * A limit whose state has no table entry is requested, and reported with the
 * frequency of the limit, or if that is not known, the frequency asked for.
 */
static void cft_test_target_cap_no_opp(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	int moved;

	priv->cap_pstate = 8;
	priv->cap_freq = 2000000;
	KUNIT_EXPECT_EQ(test, cft_fast_switch(ctx, 3000000), 2000000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 8);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 15);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2000000);

	/* The same where a sample applies the limit. */
	cft_lazy_cap(ctx, 5, 1500000, &moved);
	KUNIT_EXPECT_EQ(test, moved, 5);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1500000);

	priv->cap_pstate = 8;
	priv->cap_freq = 0;
	KUNIT_EXPECT_EQ(test, cft_fast_switch(ctx, 3000000), 3000000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 8);

	/* Below the limit it plays no part. */
	KUNIT_EXPECT_EQ(test, cft_fast_switch(ctx, 1200000), 1200000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 4);
}

/* A new limit moves the cluster at once, down and back up. */
static void cft_test_lazy_cap(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool queued;
	int moved;

	cft_lazy_request(ctx, 4, &freq);
	KUNIT_ASSERT_EQ(test, freq, 3000000);
	KUNIT_ASSERT_EQ(test, priv->expected_pstate, 15);

	queued = cft_lazy_cap(ctx, 7, 1800000, &moved);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, moved, 7);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7);
	KUNIT_EXPECT_EQ(test, priv->cap_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->cap_freq, 1800000);
	/* What the scheduler asked for is remembered. */
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 15);

	/* Nothing to move when the limit is already applied. */
	cft_lazy_cap(ctx, 7, 1800000, &moved);
	KUNIT_EXPECT_EQ(test, moved, -1);

	/* A lower state than the limit stays where the scheduler put it. */
	cft_lazy_request(ctx, 1, &freq);
	KUNIT_EXPECT_EQ(test, freq, 1200000);
	cft_lazy_cap(ctx, 10, 2400000, &moved);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 4);

	/* The limit rises before schedutil saw it fall: the request is restored. */
	cft_lazy_request(ctx, 4, &freq);
	KUNIT_EXPECT_EQ(test, freq, 2400000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 10);
	cft_lazy_cap(ctx, 31, 3000000, &moved);
	KUNIT_EXPECT_EQ(test, moved, 15);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15);

	/* A busy cluster gets the limit as its pending request. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 15);
	queued = cft_lazy_cap(ctx, 4, 1200000, &moved);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, moved, 4);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 4);
	/* And is not asked again while that is pending. */
	cft_lazy_cap(ctx, 4, 1200000, &moved);
	KUNIT_EXPECT_EQ(test, moved, -1);
}

/* Waited-for requests own the cluster: the limit is recorded, no more. */
static void cft_test_lazy_cap_waited(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool queued;
	int moved;

	queued = cft_lazy_cap(ctx, 1, 600000, &moved);
	KUNIT_EXPECT_FALSE(test, queued);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);
	KUNIT_EXPECT_EQ(test, priv->cap_pstate, 1);
	KUNIT_EXPECT_EQ(test, priv->cap_freq, 600000);

	/* Nor is a cluster moved whose requests have stopped. */
	cft_lazy_request(ctx, 0, &freq);
	KUNIT_ASSERT_EQ(test, freq, 600000);
	priv->asked_pstate = 15;
	priv->transition_failed = true;
	cft_lazy_cap(ctx, 7, 1800000, &moved);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 1);
}

static void cft_test_drain(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;

	priv->waited = false;
	priv->pending_pstate = 7;
	priv->failure_unreported = true;
	priv->failure_command = APPLE_DVFS_CMD_BUSY | 4;
	hrtimer_start(&priv->verify_timer, ms_to_ktime(60 * MSEC_PER_SEC),
		      HRTIMER_MODE_REL_HARD);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_drain(priv), 7);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&priv->verify_timer));
	KUNIT_EXPECT_TRUE(test, priv->waited);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_drain(priv), -1);
}

/* ->target_index() replaces a pending request and waits for its own. */
static void cft_test_set_target_lazy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;

	priv->waited = false;
	priv->pending_pstate = 10;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_target(ctx->policy, 2), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_TRUE(test, priv->waited);
}

/* Suspend settles the cluster and records where as policy->cur. */
static void cft_test_suspend_lazy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;

	/* No suspend frequency: only the driver's own part runs. */
	ctx->policy->suspend_freq = 0;

	priv->waited = false;
	priv->pending_pstate = 10;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), BIT(25) | 10);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);

	/* Nothing pending: policy->cur follows the accepted state. */
	ctx->policy->cur = 600000;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);

	/* A cluster that does not settle fails the suspend. */
	ctx->policy->cur = 600000;
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 600000);
}

#ifdef CONFIG_SUSPEND
static void cft_restore_pm_flags(void *flags)
{
	pm_suspend_global_flags = *(unsigned int *)flags;
}
#endif

/* After a firmware-driven sleep the state the cluster woke in is adopted. */
static void cft_test_resume(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int *flags;

	/* Put the global flags back even if an assertion ends the case. */
	flags = kunit_kmalloc(test, sizeof(*flags), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flags);
	*flags = pm_suspend_global_flags;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_restore_pm_flags, flags), 0);

	pm_suspend_clear_flags();

	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, 9);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);

	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 9);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* A busy cluster has no state to adopt yet. */
	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 12);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 9);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);

	/* A SoC that does not verify expects nothing. */
	ctx = cft_setup(test, &soc_t8112_info, 4);
	cft_set_cmd(ctx->regs, 9);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 4);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

/*
 * Board thermal ownership cap
 */

static void cft_test_unmanaged_max(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8132_info, 4);
	unsigned int i;

	/* Highest state allowed without a thermal policy: 4. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_unmanaged_max(ctx->policy), 1200000);

	mutex_lock(&apple_soc_thermal_owner_lock);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_owner_cap(ctx->policy), 1200000);
	ctx->priv->thermal_owned = true;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_owner_cap(ctx->policy),
			FREQ_QOS_MAX_DEFAULT_VALUE);
	mutex_unlock(&apple_soc_thermal_owner_lock);

	ctx->table[1].frequency = CPUFREQ_ENTRY_INVALID;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_unmanaged_max(ctx->policy), 600000);

	/* No state is allowed: the slowest one has to do. */
	for (i = 0; i < CFT_NR_STATES; i++)
		ctx->table[i].driver_data = 5 + i;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_unmanaged_max(ctx->policy), 600000);

	ctx = cft_setup(test, &soc_t8152_info, 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_unmanaged_max(ctx->policy), 600000);
}

/*
 * Fast die-temperature limit
 */

static const unsigned long cft_power[CFT_NR_STATES] = { 100, 300, 500, 800, 1000 };

/* A limit that only knows its policy and the power of each state. */
static struct apple_fast_die *cft_fast_die(struct kunit *test, struct cft_ctx *ctx)
{
	struct apple_fast_die *fd;
	unsigned int i;

	fd = kunit_kzalloc(test, struct_size(fd, power, CFT_NR_STATES), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fd);
	fd->nr_states = CFT_NR_STATES;
	for (i = 0; i < CFT_NR_STATES; i++)
		fd->power[i] = cft_power[i];
	fd->policy = ctx->policy;
	fd->max = ctx->table[CFT_NR_STATES - 1].frequency;
	spin_lock_init(&fd->lock);
	return fd;
}

#ifdef CONFIG_SUSPEND
static bool cft_hib_restored_stub_val;
static int cft_hib_cold_stub_val;

static bool cft_stub_hibernate_is_restored(void)
{
	return cft_hib_restored_stub_val;
}

static int cft_stub_hibernate_restored_cold(void)
{
	return cft_hib_cold_stub_val;
}

static void cft_restore_hibernation_flag(void *saved)
{
	WRITE_ONCE(apple_soc_cpufreq_hibernation, *(bool *)saved);
}
#endif

/*
 * Sticky hibernation restore flags from an earlier boot-time restore must not
 * leak into subsequent non-hibernation resumes (such as s2idle), while an
 * active hibernation restore must still refresh fast_die and resync DVFS state
 * on cold restore (and fail-safe -ENODATA).
 */
static void cft_test_resume_hibernation_scope(struct kunit *test)
{
#ifdef CONFIG_SUSPEND
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	struct apple_fast_die *fd = cft_fast_die(test, ctx);
	unsigned long old_start = jiffies - 60 * HZ;
	unsigned long before;
	unsigned int *flags;
	bool *saved_hib;

	flags = kunit_kmalloc(test, sizeof(*flags), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flags);
	*flags = pm_suspend_global_flags;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_restore_pm_flags, flags), 0);

	saved_hib = kunit_kmalloc(test, sizeof(*saved_hib), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved_hib);
	*saved_hib = READ_ONCE(apple_soc_cpufreq_hibernation);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_restore_hibernation_flag,
							saved_hib), 0);

	priv->fast_die = fd;
	pm_suspend_clear_flags();

	kunit_activate_static_stub(test, apple_soc_cpufreq_hibernate_is_restored,
				   cft_stub_hibernate_is_restored);
	kunit_activate_static_stub(test, apple_soc_cpufreq_hibernate_restored_cold,
				   cft_stub_hibernate_restored_cold);

	/*
	 * 1. Active hibernation + cold restore: refresh fast_die grace timer
	 * and adopt hardware DVFS state.
	 */
	apple_soc_cpufreq_pm_notify(&apple_soc_cpufreq_pm_nb, PM_HIBERNATION_PREPARE, NULL);
	cft_hib_restored_stub_val = true;
	cft_hib_cold_stub_val = 1;
	fd->start = old_start;
	fd->warned = true;
	priv->expected_pstate = 4;
	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, 9);
	before = jiffies;

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_TRUE(test, time_after_eq(fd->start, before));
	KUNIT_EXPECT_FALSE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 9);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/*
	 * 2. Active hibernation + missing loader record (-ENODATA): fail-safe
	 * treated as cold restore.
	 */
	cft_hib_cold_stub_val = -ENODATA;
	fd->start = old_start;
	fd->warned = true;
	priv->expected_pstate = 4;
	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, 10);
	before = jiffies;

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_TRUE(test, time_after_eq(fd->start, before));
	KUNIT_EXPECT_FALSE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/*
	 * 3. Active hibernation + in-place test_resume (cold == 0): refresh
	 * fast_die grace timer, but do not adopt hardware DVFS state.
	 */
	cft_hib_cold_stub_val = 0;
	fd->start = old_start;
	fd->warned = true;
	priv->expected_pstate = 4;
	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, 9);
	before = jiffies;

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_TRUE(test, time_after_eq(fd->start, before));
	KUNIT_EXPECT_FALSE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);

	/*
	 * 4. Post-hibernation s2idle / refused firmware suspend: sticky
	 * hibernation flags stay set after PM_POST_HIBERNATION, but neither
	 * fast_die nor DVFS verification state may be disturbed.
	 */
	apple_soc_cpufreq_pm_notify(&apple_soc_cpufreq_pm_nb, PM_POST_HIBERNATION, NULL);
	cft_hib_restored_stub_val = true;
	cft_hib_cold_stub_val = 1;
	fd->start = old_start;
	fd->warned = true;
	priv->expected_pstate = 4;
	priv->transition_failed = true;
	cft_set_cmd(ctx->regs, 9);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, fd->start, old_start);
	KUNIT_EXPECT_TRUE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);

	/*
	 * 5. Post-hibernation real firmware sleep: fast_die stays untouched,
	 * while DVFS state is adopted via pm_resume_via_firmware().
	 */
	pm_set_resume_via_firmware();
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, fd->start, old_start);
	KUNIT_EXPECT_TRUE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 9);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
#else
	kunit_skip(test, "needs CONFIG_SUSPEND");
#endif
}

static bool cft_is_state(unsigned int freq)
{
	unsigned int i;

	for (i = 0; i < CFT_NR_STATES; i++)
		if (cft_table[i].frequency == freq)
			return true;
	return false;
}

static void cft_test_fast_die_fit(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);

	/* The slowest state when nothing fits. */
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 0), 600000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 99), 600000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 100), 600000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 299), 600000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 300), 1200000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 999), 2400000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, 1000), 3000000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_fit(fd, U64_MAX), 3000000);
}

static void cft_test_fast_die_limit(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);
	unsigned int effort, limit, last = UINT_MAX;

	/* No effort is no limit, whatever 1000 / 255 rounds to. */
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 0), 3000000);
	/* 204 / 255 of 1000 is 800, 203 / 255 is 796. */
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 1), 2400000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 51), 2400000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 52), 1800000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 128), 1200000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 255), 600000);

	for (effort = 0; effort <= APPLE_FAST_DIE_EFFORT_MAX; effort++) {
		limit = apple_fast_die_limit(fd, effort);
		KUNIT_EXPECT_LE_MSG(test, limit, last, "effort %u", effort);
		KUNIT_EXPECT_TRUE_MSG(test, cft_is_state(limit), "effort %u: %u",
				      effort, limit);
		last = limit;
	}

	/* Tens of watts, in microwatts: the budget needs more than 32 bits. */
	fd->power[CFT_NR_STATES - 1] = 50000000;
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 0), 3000000);
	KUNIT_EXPECT_EQ(test, apple_fast_die_limit(fd, 255), 600000);
}

static void cft_test_fast_die_interval(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);

	KUNIT_EXPECT_EQ(test, ktime_to_ms(apple_fast_die_interval(fd)), 5);
	/* Warned, but the PMP runs: back to the fast interval. */
	fd->warned = true;
	KUNIT_EXPECT_EQ(test, ktime_to_ms(apple_fast_die_interval(fd)), 5);
	fd->error = -EAGAIN;
	KUNIT_EXPECT_EQ(test, ktime_to_ms(apple_fast_die_interval(fd)), 1000);
	fd->warned = false;
	KUNIT_EXPECT_EQ(test, ktime_to_ms(apple_fast_die_interval(fd)), 100);
}

static void cft_test_fast_die_claim(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);
	unsigned long step = apple_fast_die_tick_jiffies();
	unsigned long base;

	KUNIT_EXPECT_GE(test, step, 1UL);
	KUNIT_EXPECT_TRUE(test, step == 1UL ||
			  step * MSEC_PER_SEC / HZ <= APPLE_FAST_DIE_POLL_MS);

	/* Deduplication across adjacent jiffies within a multi-jiffy window. */
	base = 1000;
	fd->last_poll = base - 5;
	KUNIT_EXPECT_TRUE(test, apple_fast_die_claim_sample(fd, base, 5));
	KUNIT_EXPECT_EQ(test, fd->last_poll, base);
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, base, 5));
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, base + 1, 5));
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, base + 4, 5));
	KUNIT_EXPECT_TRUE(test, apple_fast_die_claim_sample(fd, base + 5, 5));
	KUNIT_EXPECT_EQ(test, fd->last_poll, base + 5);

	/* Wrap-around across ULONG_MAX -> 0 (as after INITIAL_JIFFIES at boot). */
	base = ULONG_MAX - 2;
	fd->last_poll = base - 5;
	KUNIT_EXPECT_TRUE(test, apple_fast_die_claim_sample(fd, base, 5));
	KUNIT_EXPECT_EQ(test, fd->last_poll, base);
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, ULONG_MAX, 5));
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, 0, 5));
	KUNIT_EXPECT_FALSE(test, apple_fast_die_claim_sample(fd, 1, 5));
	KUNIT_EXPECT_TRUE(test, apple_fast_die_claim_sample(fd, 2, 5));
	KUNIT_EXPECT_EQ(test, fd->last_poll, 2UL);
}

/* The hrtimer samples only when the per-CPU timers do not. */
static void cft_test_fast_die_arm(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);

	hrtimer_setup(&fd->poll, apple_fast_die_poll, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL_SOFT);
	/* The slowest interval: the timer is cancelled long before it runs. */
	fd->error = -EAGAIN;
	fd->warned = true;

	spin_lock_bh(&fd->lock);
	fd->per_cpu = true;
	fd->limit = fd->max;
	apple_fast_die_arm(fd);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, fd->polling);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));

	spin_lock_bh(&fd->lock);
	fd->limit = fd->max - 1;
	fd->stopping = true;
	apple_fast_die_arm(fd);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, fd->polling);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));

	spin_lock_bh(&fd->lock);
	fd->stopping = false;
	apple_fast_die_arm(fd);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	hrtimer_cancel(&fd->poll);

	/* Already polling: not armed twice. */
	spin_lock_bh(&fd->lock);
	apple_fast_die_arm(fd);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));

	/* Without per-CPU timers the hrtimer samples at the maximum too. */
	spin_lock_bh(&fd->lock);
	fd->polling = false;
	fd->per_cpu = false;
	fd->limit = fd->max;
	apple_fast_die_arm(fd);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	hrtimer_cancel(&fd->poll);
}

/* A limit moves a lazily verified cluster and scaling_cur_freq with it. */
static void cft_test_fast_die_cap(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8140_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	unsigned int freq;
	bool queued;

	cft_lazy_request(ctx, 4, &freq);
	KUNIT_ASSERT_EQ(test, freq, 3000000);
	ctx->policy->cur = freq;

	/* The fastest state at or below the limit. */
	local_irq_save(flags);
	apple_fast_die_cap(fd, 2000000);
	queued = cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->cap_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->cap_freq, 1800000);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);

	/* A limit below every state changes nothing. */
	local_irq_save(flags);
	apple_fast_die_cap(fd, 599999);
	queued = cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->cap_pstate, 7);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7);

	/* A limit that is a state is that state. */
	local_irq_save(flags);
	apple_fast_die_cap(fd, 3000000);
	queued = cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->cap_pstate, 15);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 3000000);
}

/* A SoC whose requests the core limits is left to the core. */
static void cft_test_fast_die_cap_unverified(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 15);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);

	ctx->policy->cur = 3000000;
	apple_fast_die_cap(fd, 1800000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 15);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_pstate, soc_t8112_info.max_pstate);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 3000000);
}

static void cft_fast_die_exit(void *data)
{
	apple_fast_die_exit(data);
}

static void cft_free_cpus(void *data)
{
	struct cpufreq_policy *policy = data;

	free_cpumask_var(policy->cpus);
}

static void cft_remove_opps(void *data)
{
	dev_pm_opp_remove_all_dynamic(data);
}

/*
 * A cluster ready for apple_fast_die_init(): its CPU device has an OPP for
 * every state, without power, and its policy has QoS constraints and no CPU,
 * so that no per-CPU timer of the machine is touched.
 */
static struct cft_ctx *cft_fast_die_setup(struct kunit *test,
					  const struct apple_soc_cpufreq_info *info)
{
	struct cft_ctx *ctx = cft_setup(test, info, 4);
	unsigned int i;

	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&ctx->policy->cpus, GFP_KERNEL));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_free_cpus,
							ctx->policy), 0);
	freq_constraints_init(&ctx->policy->constraints);

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_remove_opps,
							ctx->priv->cpu_dev), 0);
	for (i = 0; i < CFT_NR_STATES; i++) {
		struct dev_pm_opp_data opp = {
			.level = ctx->table[i].driver_data,
			.freq = ctx->table[i].frequency * 1000UL,
			.u_volt = 800000,
		};

		KUNIT_ASSERT_EQ(test, dev_pm_opp_add_dynamic(ctx->priv->cpu_dev, &opp), 0);
	}

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_fast_die_exit,
							ctx->priv), 0);
	return ctx;
}

/* A cluster node with @value as its apple,fast-die-effort, or without one. */
static struct device_node *cft_cluster_node(struct kunit *test, __be32 *value,
					    unsigned int cells)
{
	struct device_node *np;
	struct property *prop;

	np = kunit_kzalloc(test, sizeof(*np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, np);
	np->name = "cpufreq";
	np->full_name = "cpufreq-test";
	if (!value)
		return np;

	prop = kunit_kzalloc(test, sizeof(*prop), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, prop);
	prop->name = "apple,fast-die-effort";
	prop->value = value;
	prop->length = cells * sizeof(*value);
	np->properties = prop;
	return np;
}

static s32 cft_qos_max(struct cft_ctx *ctx)
{
	return freq_qos_read_value(&ctx->policy->constraints, FREQ_QOS_MAX);
}

/* No limit described, none needed: nothing is set up. */
static void cft_test_fast_die_init_none(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8112_info);
	struct device_node *np = cft_cluster_node(test, NULL, 0);

	KUNIT_EXPECT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	KUNIT_EXPECT_NULL(test, ctx->priv->fast_die);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), FREQ_QOS_MAX_DEFAULT_VALUE);
}

static bool cft_report_enabled;

static bool cft_stub_fast_die_required(const struct apple_soc_cpufreq_info *info)
{
	return cft_report_enabled;
}

/* Only a board without any enabled PMP report can omit a T6050 lane. */
static void cft_test_fast_die_partial(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t6050_info);
	struct device_node *np = cft_cluster_node(test, NULL, 0);

	kunit_activate_static_stub(test, apple_fast_die_required, cft_stub_fast_die_required);
	cft_report_enabled = false;
	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	KUNIT_EXPECT_NULL(test, ctx->priv->fast_die);

	cft_report_enabled = true;
	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	KUNIT_ASSERT_NOT_NULL(test, ctx->priv->fast_die);
	KUNIT_EXPECT_EQ(test, ctx->priv->fast_die->error, -ENOENT);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 600000);
}

static void cft_test_fast_die_local_lane(struct kunit *test)
{
	static const u64 report[] = { 0x284240000, 0x4284240000 };
	static const u64 cpu[][3] = {
		{ 0x40000, 0x40100, 0x10200 },
		{ 0x41000, 0x41100, 0x11200 },
	};
	unsigned int die, lane;

	for (die = 0; die < ARRAY_SIZE(report); die++) {
		for (lane = 0; lane < ARRAY_SIZE(cpu[die]); lane++) {
			/* A nonzero core number, even if the first core is absent. */
			u64 mpidr = cpu[die][lane] + 3;

			KUNIT_EXPECT_TRUE(test, apple_fast_die_matches(mpidr, report[die], lane));
			KUNIT_EXPECT_FALSE(test, apple_fast_die_matches(mpidr, report[!die], lane));
			KUNIT_EXPECT_FALSE(test, apple_fast_die_matches(mpidr, report[die],
								       (lane + 1) % 3));
		}
	}
}

static int cft_effort;

static int cft_stub_fast_die_read(struct apple_fast_die *fd, u8 *effort)
{
	if (cft_effort < 0)
		return cft_effort;
	*effort = cft_effort;
	return 0;
}

static void cft_fast_die_sample(struct apple_fast_die *fd, int effort)
{
	cft_effort = effort;
	spin_lock_bh(&fd->lock);
	apple_fast_die_sample(fd);
	spin_unlock_bh(&fd->lock);
	flush_work(&fd->work);
}

/* A late report, feedback loss at peak effort and a restart after sleep. */
static void cft_test_fast_die_recovery(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8140_info);
	struct device_node *np = cft_cluster_node(test, NULL, 0);
	struct apple_fast_die *fd;

	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	fd = ctx->priv->fast_die;
	KUNIT_ASSERT_NOT_NULL(test, fd);
	apple_fast_die_suspend(fd);
	/* Drive the samples synchronously, without hrtimer callbacks. */
	fd->stopping = true;
	fd->report = of_node_get(of_root);
	KUNIT_ASSERT_NOT_NULL(test, fd->report);
	fd->fallback = 1200000;
	kunit_activate_static_stub(test, apple_fast_die_read, cft_stub_fast_die_read);
	cft_effort = -EPROBE_DEFER;
	apple_fast_die_resume(fd);
	flush_work(&fd->work);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 1200000);
	KUNIT_EXPECT_EQ(test, fd->effort, -1);

	cft_fast_die_sample(fd, 255);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 600000);

	cft_fast_die_sample(fd, -EAGAIN);
	KUNIT_EXPECT_EQ(test, fd->error, -EAGAIN);
	KUNIT_EXPECT_EQ(test, fd->effort, 255);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 600000);

	cft_fast_die_sample(fd, 0);
	cft_fast_die_sample(fd, 0);
	KUNIT_EXPECT_EQ(test, fd->error, 0);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 3000000);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 3000000);

	/* The first governor must see the new ceiling even without a worker. */
	apple_fast_die_suspend(fd);
	cft_effort = -EAGAIN;
	disable_work_sync(&fd->work);
	apple_soc_cpufreq_online(ctx->policy);
	enable_work(&fd->work);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 1200000);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 1200000);
}

/* A SoC that needs the limit is held at the fallback by an older devicetree. */
static void cft_test_fast_die_init_required(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8140_info);
	struct device_node *np = cft_cluster_node(test, NULL, 0);
	struct apple_fast_die *fd;
	unsigned int i;

	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	fd = ctx->priv->fast_die;
	KUNIT_ASSERT_NOT_NULL(test, fd);

	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_NULL(test, fd->report);
	KUNIT_EXPECT_TRUE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, fd->nr_states, CFT_NR_STATES);
	/* The OPPs describe no power: the frequency stands in. */
	for (i = 0; i < CFT_NR_STATES; i++)
		KUNIT_EXPECT_EQ(test, fd->power[i], ctx->table[i].frequency);
	KUNIT_EXPECT_EQ(test, fd->max, 3000000);
	/* The fastest state with at most a third of the fastest state's power. */
	KUNIT_EXPECT_EQ(test, fd->fallback, 600000);
	KUNIT_EXPECT_EQ(test, fd->limit, 600000);
	spin_unlock_bh(&fd->lock);

	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);
	/* Fast-switch requests are clamped from the start. */
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_pstate, 1);
	KUNIT_EXPECT_EQ(test, ctx->priv->cap_freq, 600000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 4);

	apple_fast_die_exit(ctx->priv);
	KUNIT_EXPECT_NULL(test, ctx->priv->fast_die);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), FREQ_QOS_MAX_DEFAULT_VALUE);
}

KUNIT_DEFINE_ACTION_WRAPPER(cft_put_report, of_node_put, struct device_node *);

/* The property names the PMP report node and the lane of the cluster. */
static void cft_test_fast_die_init_described(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8140_info);
	struct device_node *np, *report;
	struct apple_fast_die *fd;
	__be32 *value;
	int ret;

	/* Hold a reference to the first node that can stand in for the report. */
	for (report = of_find_all_nodes(NULL); report;
	     report = of_find_all_nodes(report)) {
		if (report->phandle)
			break;
	}
	if (!report)
		kunit_skip(test, "no devicetree node with a phandle");
	ret = kunit_add_action_or_reset(test, cft_put_report, report);
	KUNIT_ASSERT_EQ(test, ret, 0);

	value = kunit_kzalloc(test, 2 * sizeof(*value), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, value);
	value[0] = cpu_to_be32(report->phandle);
	value[1] = cpu_to_be32(3);
	np = cft_cluster_node(test, value, 2);

	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	fd = ctx->priv->fast_die;
	KUNIT_ASSERT_NOT_NULL(test, fd);

	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_PTR_EQ(test, fd->report, report);
	KUNIT_EXPECT_EQ(test, fd->lane, 3);
	KUNIT_EXPECT_FALSE(test, fd->warned);
	/* Held at the fallback until the PMP is found running. */
	KUNIT_EXPECT_EQ(test, fd->limit, 600000);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);

	apple_fast_die_exit(ctx->priv);
	KUNIT_EXPECT_NULL(test, ctx->priv->fast_die);
}

/* A misdescribed limit fails closed, also where none is required. */
static void cft_test_fast_die_init_invalid(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8112_info);
	struct apple_fast_die *fd;
	struct device_node *np;
	__be32 *value;

	/* A phandle without the lane cell. */
	value = kunit_kzalloc(test, sizeof(*value), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, value);
	value[0] = cpu_to_be32(1);
	np = cft_cluster_node(test, value, 1);

	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	fd = ctx->priv->fast_die;
	KUNIT_ASSERT_NOT_NULL(test, fd);

	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_NULL(test, fd->report);
	KUNIT_EXPECT_TRUE(test, fd->warned);
	KUNIT_EXPECT_EQ(test, fd->limit, 600000);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 600000);

	apple_fast_die_exit(ctx->priv);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), FREQ_QOS_MAX_DEFAULT_VALUE);
}

struct cft_wq_blocker {
	struct work_struct work;
	struct completion started;
	struct completion release;
};

static void cft_wq_blocker_fn(struct work_struct *work)
{
	struct cft_wq_blocker *b = container_of(work, struct cft_wq_blocker, work);

	complete(&b->started);
	wait_for_completion(&b->release);
}

/*
 * Suspend must cancel the non-deferrable fast-die hrtimer and keep it from
 * re-arming during s2idle/deep sleep, reset fd->limit if a pending QoS update
 * was cancelled so resume resyncs fd->req, roll back if suspend fails, and
 * resume polling cleanly once the policy wakes or comes back online.
 */
static void cft_test_fast_die_suspend_resume(struct kunit *test)
{
	struct cft_ctx *ctx = cft_fast_die_setup(test, &soc_t8140_info);
	struct device_node *np = cft_cluster_node(test, NULL, 0);
	struct workqueue_struct *wq;
	struct cft_wq_blocker blocker;
	struct apple_fast_die *fd;

	ctx->policy->suspend_freq = 0;
	KUNIT_ASSERT_EQ(test, apple_fast_die_init(ctx->policy, np), 0);
	fd = ctx->priv->fast_die;
	KUNIT_ASSERT_NOT_NULL(test, fd);

	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	/* Successful suspend cancels the timer and blocks re-arming. */
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, fd->polling);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));
	apple_fast_die_arm(fd);
	KUNIT_EXPECT_FALSE(test, fd->polling);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	/* Resume re-arms fast-die polling while limit < max. */
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	/*
	 * Cancelling a pending fd->work during suspend must reset fd->limit
	 * to 0 so resume re-arms polling (even with per_cpu && old limit == max)
	 * and the next sample resyncs fd->req.
	 */
	wq = alloc_ordered_workqueue("cft-fast-die-suspend", 0);
	KUNIT_ASSERT_NOT_NULL(test, wq);
	init_completion(&blocker.started);
	init_completion(&blocker.release);
	INIT_WORK_ONSTACK(&blocker.work, cft_wq_blocker_fn);
	queue_work(wq, &blocker.work);
	wait_for_completion(&blocker.started);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(&fd->req, 1200000), 0);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 1200000);
	spin_lock_bh(&fd->lock);
	fd->per_cpu = true;
	WRITE_ONCE(fd->limit, fd->max);
	KUNIT_ASSERT_TRUE(test, queue_work(wq, &fd->work));
	spin_unlock_bh(&fd->lock);

	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	complete(&blocker.release);
	destroy_workqueue(wq);
	destroy_work_on_stack(&blocker.work);

	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, fd->limit, 0U);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), 1200000);

	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	apple_fast_die_sample(fd);
	spin_unlock_bh(&fd->lock);
	flush_work(&fd->work);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, fd->limit, fd->fallback);
	spin_unlock_bh(&fd->lock);
	KUNIT_EXPECT_EQ(test, cft_qos_max(ctx), fd->fallback);

	/* Online clears suspended if a cluster was offline across cpufreq_resume(). */
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_online(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, fd->suspended);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	/* Offline pauses the limit as well, and online starts it again. */
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_offline(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->suspended);
	KUNIT_EXPECT_FALSE(test, fd->polling);
	KUNIT_EXPECT_FALSE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);
	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_online(ctx->policy), 0);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_FALSE(test, fd->suspended);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	/* Failed suspend must restore fast-die polling instead of leaving it paused. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), -EIO);
	spin_lock_bh(&fd->lock);
	KUNIT_EXPECT_TRUE(test, fd->polling);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&fd->poll));
	spin_unlock_bh(&fd->lock);

	apple_fast_die_exit(ctx->priv);
	KUNIT_EXPECT_NULL(test, ctx->priv->fast_die);
}

/*
 * The core neither suspends nor resumes a cluster that is offline. Offline must
 * leave nothing pending for it, and online must take requests again from the
 * state in which a deep sleep left it.
 */
static void cft_test_offline_online(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8132_info, 4);
	struct apple_cpu_priv *priv = ctx->priv;
	bool queued, active;
	unsigned long flags;
	unsigned int freq;
	int ret;

	/* A request that waits for a busy cluster is dropped, with its timer. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 4);
	local_irq_save(flags);
	apple_soc_cpufreq_lazy_request(ctx->policy, 4);
	queued = hrtimer_is_queued(&priv->verify_timer);
	ret = apple_soc_cpufreq_offline(ctx->policy);
	active = hrtimer_active(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);

	/* The register changed while the cluster was offline. */
	cft_set_cmd(ctx->regs, 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_online(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10U);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15ULL);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* Requests that had stopped start again. */
	priv->transition_failed = true;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_offline(ctx->policy), 0);
	cft_set_cmd(ctx->regs, 7);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_online(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7U);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* A cluster that stays busy comes online, but its state is not guessed. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_offline(ctx->policy), 0);
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_online(ctx->policy), 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7U);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	cft_set_cmd(ctx->regs, 10);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
}

/*
 * A deferred pending request and a lifted thermal cap must both respect a
 * newer policy->max, and losing fast-switch ownership must drop any pending
 * request instead of writing it under a non-fast-switch governor.
 */
static void cft_test_lazy_policy_limits_and_handoff(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6050_info, 1);
	unsigned int freq;
	int moved;

	/* Queue a high pending state while BUSY, then lower policy->max. */
	cft_set_cmd(ctx->regs, 1 | APPLE_DVFS_CMD_BUSY);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, 15);

	ctx->policy->max = 1800000;
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7ULL);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 7U);

	/* Thermal cap restore must also stay within the lowered policy->max. */
	KUNIT_EXPECT_TRUE(test, cft_lazy_cap(ctx, 4, 1200000, &moved));
	KUNIT_EXPECT_EQ(test, moved, 4);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 4ULL);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1200000U);
	KUNIT_EXPECT_TRUE(test, cft_lazy_cap(ctx, 15, 3000000, &moved));
	KUNIT_EXPECT_EQ(test, moved, 7);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7ULL);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000U);

	/*
	 * Once QoS publishes a higher policy->max after a cap lift, re-running
	 * lazy_cap restores asked_pstate even without a new schedutil request.
	 */
	ctx->policy->max = 3000000;
	KUNIT_EXPECT_TRUE(test, cft_lazy_cap(ctx, 15, 3000000, &moved));
	KUNIT_EXPECT_EQ(test, moved, 15);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15ULL);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 3000000U);

	/*
	 * Switching away from a fast-switch governor clears
	 * fast_switch_enabled: the timer must drop the pending state and
	 * restore policy->cur to expected_pstate, and thermal samples must
	 * leave hardware and policy->cur untouched.
	 */
	cft_set_cmd(ctx->regs, 7 | APPLE_DVFS_CMD_BUSY);
	ctx->priv->expected_pstate = 7;
	ctx->policy->cur = 1800000;
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 3000000U);

	ctx->policy->fast_switch_enabled = false;
	cft_set_cmd(ctx->regs, 7);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 7ULL);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000U);

	KUNIT_EXPECT_FALSE(test, cft_lazy_cap(ctx, 1, 600000, &moved));
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000U);

	/* Dropping a pending request while BUSY under !fast_switch_enabled also restores cur. */
	ctx->priv->cap_pstate = soc_t6050_info.max_pstate;
	ctx->policy->fast_switch_enabled = true;
	cft_set_cmd(ctx->regs, 7 | APPLE_DVFS_CMD_BUSY);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 3000000U);

	ctx->policy->fast_switch_enabled = false;
	ctx->priv->verify_deadline = ktime_add_ms(ktime_get(), 60 * MSEC_PER_SEC);
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_EQ(test, ctx->priv->pending_pstate, -1);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000U);
}

static void cft_test_t6030_lazy_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t6030_info, 1);
	unsigned int freq;

	KUNIT_EXPECT_PTR_EQ(test, cft_match("apple,t6030-cluster-cpufreq"),
			    &soc_t6030_info);
	KUNIT_EXPECT_PTR_EQ(test, cft_match("apple,t6031-cluster-cpufreq"),
			    &soc_t6031_info);
	KUNIT_EXPECT_PTR_EQ(test, cft_match("apple,t8122-cluster-cpufreq"),
			    &soc_t6030_info);
	KUNIT_EXPECT_TRUE(test, soc_t6030_info.verify_transition);
	KUNIT_EXPECT_EQ(test, soc_t6030_info.transition_timeout_us, 2000U);
	KUNIT_EXPECT_TRUE(test, soc_t6031_info.verify_transition);
	KUNIT_EXPECT_EQ(test, soc_t6031_info.transition_timeout_us, 2000U);
	KUNIT_EXPECT_EQ(test, soc_t6031_info.pstate_alias_from, 1U);
	KUNIT_EXPECT_EQ(test, soc_t6031_info.pstate_alias_to, 2U);

	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15ULL);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 15U);
}

/*
 * PS1 starts at 1 on both clusters. A thermal cap arriving while DVFS is
 * busy must replay the lowest real OPP and remember the original request.
 */
static void cft_test_t6031_busy_cap(struct kunit *test)
{
	struct cpufreq_frequency_table tables[][4] = {
		{
			{ .driver_data = 1, .frequency = 1020000 },
			{ .driver_data = 2, .frequency = 1320000 },
			{ .driver_data = 6, .frequency = 2568000 },
			{ .frequency = CPUFREQ_TABLE_END },
		}, {
			{ .driver_data = 2, .frequency = 1092000 },
			{ .driver_data = 3, .frequency = 1356000 },
			{ .driver_data = 21, .frequency = 4056000 },
			{ .frequency = CPUFREQ_TABLE_END },
		},
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		struct cft_ctx *ctx = cft_setup(test, &soc_t6031_info, 1);
		struct cpufreq_frequency_table *low = &tables[i][0];
		struct cpufreq_frequency_table *high = &tables[i][2];
		struct apple_cpu_priv *priv = ctx->priv;
		unsigned int freq;
		int moved;

		memcpy(ctx->table, tables[i], sizeof(tables[i]));
		ctx->policy->min = low->frequency;
		ctx->policy->max = high->frequency;
		ctx->policy->cur = apple_soc_cpufreq_pstate_freq(ctx->policy, 1);
		KUNIT_ASSERT_EQ(test, ctx->policy->cur, low->frequency);

		cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
		KUNIT_ASSERT_TRUE(test, cft_lazy_request(ctx, 2, &freq));
		KUNIT_EXPECT_EQ(test, freq, high->frequency);
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, high->driver_data);
		KUNIT_ASSERT_TRUE(test, cft_lazy_cap(ctx, low->driver_data, low->frequency,
						     &moved));
		KUNIT_EXPECT_EQ(test, moved, low->driver_data);
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, low->driver_data);
		KUNIT_EXPECT_EQ(test, priv->asked_pstate, high->driver_data);
		KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);

		/* Only Everest needs a write to move from the alias to level 2. */
		cft_set_cmd(ctx->regs, 1);
		KUNIT_EXPECT_EQ(test, cft_verify(ctx), low->driver_data != 1);
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
		KUNIT_EXPECT_EQ(test, priv->expected_pstate, low->driver_data);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs),
				low->driver_data == 1 ? 1ULL : APPLE_DVFS_CMD_SET | 2);
		KUNIT_EXPECT_EQ(test, ctx->policy->cur, low->frequency);

		KUNIT_ASSERT_TRUE(test, cft_lazy_cap(ctx, high->driver_data, high->frequency,
						     &moved));
		KUNIT_EXPECT_EQ(test, moved, high->driver_data);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | high->driver_data);
		KUNIT_EXPECT_EQ(test, ctx->policy->cur, high->frequency);
		KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
		KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	}
}

/*
 * T6031 Everest's OPP table starts at P-state 2 because hardware P-state 1 is
 * a dummy clone of P-state 2, while Sawtooth has OPP 1 directly. Inheriting
 * PS1 = 1 at init must preserve the policy on Everest while unknown states and
 * non-aliased SoCs still fail closed with -ERANGE.
 */
static void cft_test_t6031_inherited_pstate_alias(struct kunit *test)
{
	struct cpufreq_frequency_table everest[] = {
		{ .driver_data = 2, .frequency = 1092000 },
		{ .driver_data = 3, .frequency = 1284000 },
		{ .driver_data = 21, .frequency = 4056000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table sawtooth[] = {
		{ .driver_data = 1, .frequency = 744000 },
		{ .driver_data = 2, .frequency = 1056000 },
		{ .driver_data = 6, .frequency = 2748000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table no_target[] = {
		{ .driver_data = 3, .frequency = 1284000 },
		{ .driver_data = 21, .frequency = 4056000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cft_ctx *ctx = cft_setup(test, &soc_t6031_info, 1);
	unsigned int cur_freq = 0, expected = 0, freq;
	int ret;

	ctx->policy->freq_table = everest;

	/* Inherited PS1 = 1 on T6031 Everest maps to OPP 2 without touching CMD. */
	cft_set_cmd(ctx->regs, 1);
	ret = apple_soc_cpufreq_init_state(&soc_t6031_info, everest,
					   ctx->priv->reg_base,
					   ctx->priv->cpu_dev,
					   &cur_freq, &expected);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, cur_freq, 1092000U);
	KUNIT_EXPECT_EQ(test, expected, 1U);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 1ULL);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_pstate_freq(ctx->policy, 1),
			1092000U);

	/* First lazy transition from inherited PS1 = 1 to OPP 2 succeeds. */
	ctx->policy->cur = cur_freq;
	ctx->priv->expected_pstate = expected;
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 0, &freq));
	KUNIT_EXPECT_EQ(test, freq, 1092000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 2ULL);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 2U);

	/* Direct OPP matches on T6031 Everest. */
	cft_set_cmd(ctx->regs, 2);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   everest,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), 0);
	KUNIT_EXPECT_EQ(test, cur_freq, 1092000U);
	KUNIT_EXPECT_EQ(test, expected, 2U);

	cft_set_cmd(ctx->regs, 21);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   everest,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), 0);
	KUNIT_EXPECT_EQ(test, cur_freq, 4056000U);
	KUNIT_EXPECT_EQ(test, expected, 21U);

	/* Unknown states and tables missing the alias target still fail closed. */
	cft_set_cmd(ctx->regs, 0);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   everest,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), -ERANGE);
	cft_set_cmd(ctx->regs, 22);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   everest,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), -ERANGE);
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   no_target,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), -ERANGE);

	/* Sawtooth has OPP 1 directly; exact match takes precedence over alias. */
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6031_info,
							   sawtooth,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), 0);
	KUNIT_EXPECT_EQ(test, cur_freq, 744000U);
	KUNIT_EXPECT_EQ(test, expected, 1U);

	/* Non-aliased SoCs (T6030 / T8122) still reject PS1 = 1 when OPP 1 is absent. */
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_init_state(&soc_t6030_info,
							   everest,
							   ctx->priv->reg_base,
							   ctx->priv->cpu_dev,
							   &cur_freq, &expected), -ERANGE);
}

static void cft_test_t8132_lazy_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8132_info, 1);
	unsigned int freq;

	KUNIT_EXPECT_PTR_EQ(test, cft_match("apple,t8132-cluster-cpufreq"),
			    &soc_t8132_info);
	KUNIT_EXPECT_TRUE(test, soc_t8132_info.verify_transition);
	KUNIT_EXPECT_TRUE(test, soc_t8132_info.needs_thermal_owner);
	KUNIT_EXPECT_EQ(test, soc_t8132_info.transition_timeout_us, 2000U);

	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15ULL);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 15U);
}

static void cft_test_t8142_lazy_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8142_info, 1);
	unsigned int freq;

	KUNIT_EXPECT_TRUE(test, soc_t8142_info.verify_transition);
	KUNIT_EXPECT_EQ(test, soc_t8142_info.transition_timeout_us, 2000U);

	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 4, &freq));
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)), 15ULL);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 15U);
}

/*
 * Idle parking
 *
 * The tests play cpuidle: they call the idle path for CPUs 0 and 1, the CPUs
 * of a cluster of their own, with interrupts off as the idle path does. The
 * cluster is not handed to the idle hooks, so the machine's own idle CPUs
 * never see it, and the tests never see the machine's clusters; only the
 * withdraw tests use the hooks' pointers, where no cluster of the machine
 * parks. With one CPU (KUnit's default qemu guest), the tests skip: run them
 * with --qemu_args='-smp 2'.
 */

#define CFT_PARK_CMD	(APPLE_DVFS_CMD_SET | 1)

static void cft_park_free(void *data)
{
	struct apple_cpu_priv *priv = data;

	free_percpu(priv->park_next);
}

/* A cluster of @info and of CPUs @cpus at P-state 10, owned by fast switches. */
static struct cft_ctx *cft_park_setup_on(struct kunit *test,
					 const struct apple_soc_cpufreq_info *info,
					 const struct cpumask *cpus)
{
	struct apple_cpu_priv *slot0, *slot1;
	struct cft_ctx *ctx;

	if (nr_cpu_ids < 2 || !cpu_online(1))
		kunit_skip(test, "needs two CPUs");

	slot0 = READ_ONCE(per_cpu(apple_park_priv, 0));
	slot1 = READ_ONCE(per_cpu(apple_park_priv, 1));
	ctx = cft_setup(test, info, 10);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&ctx->policy->cpus, GFP_KERNEL));
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_free_cpus,
							ctx->policy), 0);
	cpumask_copy(ctx->policy->cpus, cpus);
	ctx->policy->cur = 2400000;
	ctx->priv->asked_pstate = 10;
	ctx->priv->waited = false;

	KUNIT_ASSERT_EQ(test, apple_soc_cpufreq_park_setup(ctx->priv), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_park_free,
							ctx->priv), 0);
	KUNIT_EXPECT_EQ(test, ctx->priv->park_pstate, 1);
	KUNIT_EXPECT_EQ(test, ctx->priv->park_nr_cpus, cpumask_weight(cpus));
	/* The idle hooks of the machine's CPUs are left alone. */
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(per_cpu(apple_park_priv, 0)), slot0);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(per_cpu(apple_park_priv, 1)), slot1);
	return ctx;
}

/* A T6050 cluster of CPUs 0 and 1. */
static struct cft_ctx *cft_park_setup(struct kunit *test)
{
	struct cpumask cpus;

	cpumask_clear(&cpus);
	cpumask_set_cpu(0, &cpus);
	cpumask_set_cpu(1, &cpus);
	return cft_park_setup_on(test, &soc_t6050_info, &cpus);
}

static bool cft_parked(struct cft_ctx *ctx)
{
	return ctx->priv->parked;
}

/* How many CPUs of the cluster idle in a parking state. */
static u64 cft_park_nr_idle(struct cft_ctx *ctx)
{
	return atomic64_read(&ctx->priv->park_idle) & APPLE_PARK_IDLE_CPUS;
}

/* CPU @cpu idles, its next timer due at @wake, with @latency allowed. */
static bool cft_park_enter(struct cft_ctx *ctx, unsigned int cpu, ktime_t wake,
			   s64 latency)
{
	unsigned long flags;
	bool counted;

	local_irq_save(flags);
	counted = apple_soc_cpufreq_park_idle(ctx->priv, cpu, wake, latency);
	cft_thaw(ctx, flags);
	return counted;
}

/* Both CPUs idle for long; returns whether the cluster parked. */
static bool cft_park_both(struct cft_ctx *ctx)
{
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	return cft_parked(ctx);
}

/* A counted CPU leaves WFI (IRQ-only wake); returns whether the cluster was parked. */
static bool cft_park_leave(struct cft_ctx *ctx, bool *armed)
{
	unsigned long flags;
	bool was_parked;

	local_irq_save(flags);
	was_parked = apple_soc_cpufreq_park_leave(ctx->priv);
	*armed = cft_thaw(ctx, flags);
	return was_parked;
}

/* A waking CPU exits the idle loop for runnable work; returns whether verify_timer armed. */
static bool cft_park_restore(struct cft_ctx *ctx)
{
	unsigned long flags;

	local_irq_save(flags);
	apple_soc_cpufreq_park_restore(ctx->priv);
	return cft_thaw(ctx, flags);
}

/* A counted CPU leaves idle to run a task. Interrupts must be off. */
static void cft_park_run(struct apple_cpu_priv *priv)
{
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
}

/* A counted CPU wakes to run a task; returns whether the verify timer was armed. */
static bool cft_park_wake(struct cft_ctx *ctx)
{
	unsigned long flags;

	local_irq_save(flags);
	cft_park_run(ctx->priv);
	return cft_thaw(ctx, flags);
}

/*
 * The driver compares these times with the clock. Put them a minute ahead, so
 * that a test which needs less than APPLE_PARK_MIN_IDLE_NS to have passed
 * doesn't depend on how fast it runs.
 */
static void cft_just_parked(struct apple_cpu_priv *priv)
{
	priv->park_time = ktime_add_ns(ktime_get(), 60ULL * NSEC_PER_SEC);
}

static void cft_just_restored(struct apple_cpu_priv *priv)
{
	priv->unpark_time = ktime_add_ns(ktime_get(), 60ULL * NSEC_PER_SEC);
}

static void cft_unpin(void *data)
{
	set_cpus_allowed_ptr(current, cpu_possible_mask);
}

/* Keeps the test on CPU 0, for a thread of its own on CPU 1. */
static void cft_pin_cpu0(struct kunit *test)
{
	KUNIT_ASSERT_EQ(test, set_cpus_allowed_ptr(current, cpumask_of(0)), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cft_unpin, NULL), 0);
	KUNIT_ASSERT_EQ(test, raw_smp_processor_id(), 0);
}

/* A thread on CPU 1, which the test waits for with cft_cpu1_join(). */
struct cft_cpu1 {
	struct cft_ctx *ctx;
	struct completion done;
	bool in_hooks;
	bool release;
	s64 wake_ns;
};

static void cft_cpu1_start(struct kunit *test, struct cft_cpu1 *t,
			   int (*fn)(void *))
{
	struct task_struct *task;

	init_completion(&t->done);
	task = kthread_create(fn, t, "cft-cpu1");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
	kthread_bind(task, 1);
	wake_up_process(task);
}

static void cft_cpu1_join(struct kunit *test, struct cft_cpu1 *t)
{
	WRITE_ONCE(t->release, true);
	KUNIT_ASSERT_GT(test, wait_for_completion_timeout(&t->done, 10 * HZ), 0);
}

/* The last CPU to idle parks; the first to wake restores cpufreq's request. */
static void cft_check_park_restore(struct kunit *test,
				   const struct apple_soc_cpufreq_info *info)
{
	struct cpumask cpus;
	struct cft_ctx *ctx;
	struct apple_cpu_priv *priv;

	cpumask_clear(&cpus);
	cpumask_set_cpu(0, &cpus);
	cpumask_set_cpu(1, &cpus);
	ctx = cft_park_setup_on(test, info, &cpus);
	priv = ctx->priv;

	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);

	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	/* cpufreq does not see it. */
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);

	/* The first CPU to wake writes the request again, to be verified. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, ktime_us_delta(priv->verify_deadline, priv->write_time),
			apple_soc_cpufreq_timeout(info));
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* The second has nothing to do. */
	KUNIT_EXPECT_FALSE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 0);

	/* And it parks again. */
	KUNIT_EXPECT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 2);
}

static void cft_test_park_restore(struct kunit *test)
{
	static const struct apple_soc_cpufreq_info *const park_socs[] = {
		&soc_t6050_info,
		&soc_t8140_info,
		&soc_t8142_info,
	};
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(park_socs); i++)
		cft_check_park_restore(test, park_socs[i]);
}

/* Both CPUs idle for long, and the cluster must not park, because of @why. */
static void cft_expect_no_park(struct kunit *test, struct cft_ctx *ctx,
			       const char *why)
{
	u64 cmd = cft_cmd(ctx->regs);

	KUNIT_EXPECT_FALSE_MSG(test, cft_park_both(ctx), "%s", why);
	KUNIT_EXPECT_EQ_MSG(test, cft_cmd(ctx->regs), cmd, "%s", why);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
}

/* What keeps a cluster from parking; each case alone. */
static void cft_test_park_conditions(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	bool parked;

	/* A CPU that is offline, or busy, never idles in a parking state. */
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	cft_park_wake(ctx);

	/* A timer due within APPLE_PARK_MIN_IDLE_NS on either CPU. */
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 1, ktime_add_us(ktime_get(), 100), S64_MAX);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 0, ktime_add_us(ktime_get(), 100), S64_MAX);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* A CPU latency limit below a transition: the CPU does not take part. */
	ctx->policy->cpuinfo.transition_latency = 100 * NSEC_PER_USEC;
	KUNIT_EXPECT_FALSE(test, cft_park_enter(ctx, 0, KTIME_MAX, 50 * NSEC_PER_USEC));
	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	cft_park_wake(ctx);
	ctx->policy->cpuinfo.transition_latency = 0;

	priv->waited = true;
	cft_expect_no_park(test, ctx, "waited-for requests own it");
	priv->waited = false;

	ctx->policy->fast_switch_enabled = false;
	cft_expect_no_park(test, ctx, "no fast switch");
	ctx->policy->fast_switch_enabled = true;

	priv->pending_pstate = 7;
	cft_expect_no_park(test, ctx, "a request pending");
	priv->pending_pstate = -1;

	priv->transition_failed = true;
	cft_expect_no_park(test, ctx, "requests stopped");
	priv->transition_failed = false;

	priv->park_failed = true;
	cft_expect_no_park(test, ctx, "parking stopped");
	priv->park_failed = false;

	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	cft_expect_no_park(test, ctx, "the last request still running");
	cft_set_cmd(ctx->regs, 10);

	cft_set_cmd(ctx->regs, 7);
	cft_expect_no_park(test, ctx, "the last request refused");
	cft_set_cmd(ctx->regs, 10);

	priv->expected_pstate = 1;
	cft_set_cmd(ctx->regs, 1);
	cft_expect_no_park(test, ctx, "already at the slowest state");
	priv->expected_pstate = 10;
	cft_set_cmd(ctx->regs, 10);

	/* A queued verify timer with a still-busy transition keeps it unparked. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 10);
	cft_set_cmd(ctx->regs, 10);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* A CPU woke between the last CPU's count and its lock. */
	atomic64_set(&priv->park_idle, 1);
	raw_spin_lock_irq(&priv->lock);
	apple_soc_cpufreq_park(priv, 2);
	raw_spin_unlock_irq(&priv->lock);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	atomic64_set(&priv->park_idle, 0);

	KUNIT_EXPECT_EQ(test, priv->parks, 0);
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 0);
	KUNIT_EXPECT_TRUE(test, cft_park_both(ctx));
}

/*
 * A CPU that woke and idled again since the last CPU counted itself in may
 * have a timer due sooner than the one the last CPU read: the park is called
 * off, though the count is full again and every timer read is far.
 */
static void cft_test_park_woken_since(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	u64 idle;

	/* Both CPUs count themselves in; the last stops before its lock. */
	priv->waited = true;
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	idle = atomic64_read(&priv->park_idle);
	KUNIT_EXPECT_EQ(test, idle & APPLE_PARK_IDLE_CPUS, 2);
	/* CPU 0 wakes and idles again. */
	cft_park_wake(ctx);
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 2);
	KUNIT_EXPECT_NE(test, atomic64_read(&priv->park_idle), idle);
	priv->waited = false;

	raw_spin_lock_irq(&priv->lock);
	apple_soc_cpufreq_park(priv, idle);
	KUNIT_EXPECT_FALSE(test, priv->parked);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);
	/* The count of the idle that is current parks. */
	apple_soc_cpufreq_park(priv, atomic64_read(&priv->park_idle));
	KUNIT_EXPECT_TRUE(test, priv->parked);
	raw_spin_unlock_irq(&priv->lock);
}

/* A fast switch supersedes parking, writing its own request. */
static void cft_test_park_fast_switch(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 2, &freq));
	KUNIT_EXPECT_EQ(test, freq, 1800000);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);

	/* The CPUs waking later find nothing to restore. */
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 7);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
}

/*
 * Unparking directly into the already-active park state writes nothing and
 * has no failed park to report, so it must not arm the verify timer.
 */
static void cft_test_park_noop_unpark(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	int moved;

	/* Fast switch down to park_pstate while parked: no write, no timer. */
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_FALSE(test, cft_lazy_request(ctx, 0, &freq));
	KUNIT_EXPECT_EQ(test, freq, 600000);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 600000);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* Cap lowered to park_pstate while parked, then CPU wakes: no timer. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_FALSE(test, cft_lazy_cap(ctx, 1, 600000, &moved));
	KUNIT_EXPECT_EQ(test, moved, 1);
	KUNIT_EXPECT_FALSE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	cft_park_wake(ctx);

	/* Refused park already at target still arms verify timer to report it. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, 10);
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_TRUE(test, priv->park_unreported);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->park_unreported);
	cft_park_wake(ctx);
}

/* A waited-for request supersedes parking, and parking stops until a fast switch. */
static void cft_test_park_set_target(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_target(ctx->policy, 1), 0);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 4);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_TRUE(test, cft_park_both(ctx));
}

static int cft_drain_waker(void *data)
{
	struct cft_cpu1 *t = data;
	struct apple_cpu_priv *priv = t->ctx->priv;
	ktime_t start = ktime_get();
	unsigned long flags;

	/* The waited-for request has started on CPU 0. */
	while (!READ_ONCE(priv->waited) && !READ_ONCE(t->release) &&
	       ktime_ms_delta(ktime_get(), start) < 5000)
		cpu_relax();

	local_irq_save(flags);
	start = ktime_get();
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	t->wake_ns = ktime_to_ns(ktime_sub(ktime_get(), start));
	local_irq_restore(flags);
	/* Then the park request finishes. */
	cft_set_cmd(t->ctx->regs, 1);
	/* The last use of @t, which is on the test's stack. */
	complete(&t->done);
	return 0;
}

/*
 * A waited-for request waits for a running park request without the lock
 * that the idle path takes: a CPU that wakes meanwhile goes on at once.
 * The park request may take its whole timeout, made a second here.
 */
static void cft_test_park_drain_unlocked(struct kunit *test)
{
	struct apple_soc_cpufreq_info *info;
	struct cft_cpu1 t = {};
	struct cft_ctx *ctx;
	struct cpumask cpus;
	int ret;

	info = kunit_kzalloc(test, sizeof(*info), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, info);
	*info = soc_t6050_info;
	info->transition_timeout_us = USEC_PER_SEC;
	cpumask_clear(&cpus);
	cpumask_set_cpu(0, &cpus);
	cpumask_set_cpu(1, &cpus);
	ctx = cft_park_setup_on(test, info, &cpus);
	cft_pin_cpu0(test);

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	t.ctx = ctx;
	cft_cpu1_start(test, &t, cft_drain_waker);

	ret = apple_soc_cpufreq_set_target(ctx->policy, 1);
	cft_cpu1_join(test, &t);
	hrtimer_cancel(&ctx->priv->verify_timer);

	KUNIT_EXPECT_LT(test, t.wake_ns, 100 * NSEC_PER_MSEC);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, ctx->priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 4);
	KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, 4);
}

/*
 * A new limit while parked becomes the pending request, which the restore
 * writes, and which is accepted only then.
 */
static void cft_test_park_limit(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	int moved;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_FALSE(test, cft_lazy_cap(ctx, 7, 1800000, &moved));
	KUNIT_EXPECT_EQ(test, moved, 7);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 7);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);

	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/*
 * A QoS ceiling published while parked, before the policy work has passed it
 * on, still bounds the restore.
 */
static void cft_test_park_restore_qos(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	struct freq_qos_request req = {};

	freq_constraints_init(&ctx->policy->constraints);
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_ASSERT_GE(test, freq_qos_add_request(&ctx->policy->constraints, &req,
						   FREQ_QOS_MAX, 1200000), 0);

	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 4);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1200000);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	freq_qos_remove_request(&req);
}

/*
 * A minimum frequency floor above the park state unparks an idle cluster
 * immediately, prevents parking while held, and lets an already-idle cluster
 * re-park once the floor drops back to the park state.
 */
static void cft_test_park_min_floor(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	unsigned int requested;
	int moved;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);

	/* Raising policy_min_freq above park_pstate unparks immediately. */
	local_irq_save(flags);
	priv->policy_min_freq = 1800000;
	priv->policy_max_freq = 2400000;
	priv->policy_bounds_valid = true;
	requested = priv->pending_pstate >= 0 ? priv->pending_pstate :
						priv->expected_pstate;
	moved = apple_soc_cpufreq_lazy_reconcile(priv, requested);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_EQ(test, moved, 10);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);

	/* While verify completes with the floor still held, the cluster stays unparked. */
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));

	/* A fresh idle entry also refuses to park while the floor is held. */
	cft_park_wake(ctx);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);

	/* Lowering the floor back while all CPUs remain idle re-parks at once. */
	local_irq_save(flags);
	priv->policy_min_freq = 600000;
	requested = priv->pending_pstate >= 0 ? priv->pending_pstate :
						priv->expected_pstate;
	moved = apple_soc_cpufreq_lazy_reconcile(priv, requested);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 2);

	/* Re-raise, drop before verify completes, and confirm verify() re-parks. */
	local_irq_save(flags);
	priv->policy_min_freq = 1800000;
	requested = priv->pending_pstate >= 0 ? priv->pending_pstate :
						priv->expected_pstate;
	cft_just_parked(priv);
	apple_soc_cpufreq_lazy_reconcile(priv, requested);
	cft_just_restored(priv);
	priv->policy_min_freq = 600000;
	apple_soc_cpufreq_lazy_reconcile(priv, priv->expected_pstate);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 3);
}

static int cft_arm_verify_cpu1(void *data)
{
	struct cft_cpu1 *t = data;
	ktime_t start = ktime_get();

	WRITE_ONCE(t->in_hooks, true);
	while (!READ_ONCE(t->release) && ktime_ms_delta(ktime_get(), start) < 2000)
		cpu_relax();
	hrtimer_start(&t->ctx->priv->verify_timer, ns_to_ktime(1000),
		      HRTIMER_MODE_REL_HARD);
	complete(&t->done);
	return 0;
}

/*
 * When the last transition has already settled in hardware, parking verifies it
 * inline, cancels the queued lazy verify timer, and parks immediately without
 * waiting for the 1-1.5 ms timer. Busy, refused, pending, short-idle, or
 * concurrently executing verify callbacks must not park or cancel the timer.
 */
static void cft_test_park_inline_verify(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	struct cft_cpu1 t = {};
	unsigned long flags;
	bool parked, active, running, from_restore;
	ktime_t start;

	/* 1. Settled transition with queued verify_timer: inline-verify and park. */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	/* Waking unparks cleanly and restores expected_pstate. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	cft_park_wake(ctx);

	/* 2. Still busy: must not park and must keep verify_timer queued. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 10);
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	cft_set_cmd(ctx->regs, 10);

	/* 3. Pending switch queued: must not park and must keep verify_timer queued. */
	priv->pending_pstate = 7;
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	priv->pending_pstate = -1;
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 4. Short idle (< APPLE_PARK_MIN_IDLE_NS): do not park or cancel timer. */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, ktime_add_us(ktime_get(), 100), S64_MAX);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 5. Refused state: keep verify_timer queued so verify() catches failure. */
	cft_set_cmd(ctx->regs, 7);
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);

	/* 6. Running verify callback on CPU 1: try_to_cancel returns -1, bails safely. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	cft_pin_cpu0(test);
	priv->waited = true;
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	priv->waited = false;

	t.ctx = ctx;
	cft_cpu1_start(test, &t, cft_arm_verify_cpu1);
	start = ktime_get();
	while (!READ_ONCE(t.in_hooks) && ktime_ms_delta(ktime_get(), start) < 2000)
		cpu_relax();
	KUNIT_ASSERT_TRUE(test, READ_ONCE(t.in_hooks));

	raw_spin_lock_irqsave(&priv->lock, flags);
	WRITE_ONCE(t.release, true);
	start = ktime_get();
	while (!(hrtimer_active(&priv->verify_timer) &&
		 !hrtimer_is_queued(&priv->verify_timer)) &&
	       ktime_ms_delta(ktime_get(), start) < 2000)
		cpu_relax();
	running = hrtimer_active(&priv->verify_timer) &&
		  !hrtimer_is_queued(&priv->verify_timer);
	apple_soc_cpufreq_park(priv, atomic64_read(&priv->park_idle));
	parked = priv->parked;
	raw_spin_unlock_irqrestore(&priv->lock, flags);

	cft_cpu1_join(test, &t);
	hrtimer_cancel(&priv->verify_timer);
	/* Inline park bailed while callback ran; verify() then parked on unlock. */
	KUNIT_ASSERT_TRUE(test, running);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/*
	 * 7. Floor drop immediately after unpark restore respects the restore
	 * dwell and keeps verify_timer queued; once APPLE_PARK_MIN_IDLE_NS has
	 * elapsed, a floor drop verifies inline, cancels the timer, and parks.
	 */
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	local_irq_save(flags);
	raw_spin_lock(&priv->lock);
	priv->policy_min_freq = 1800000;
	priv->policy_max_freq = 2400000;
	priv->policy_bounds_valid = true;
	cft_just_parked(priv);
	apple_soc_cpufreq_lazy_reconcile(priv, priv->expected_pstate);
	cft_just_restored(priv);
	parked = priv->parked;
	from_restore = priv->verify_from_restore;
	priv->policy_min_freq = 600000;
	apple_soc_cpufreq_lazy_reconcile(priv, priv->expected_pstate);
	active = hrtimer_is_queued(&priv->verify_timer);
	raw_spin_unlock(&priv->lock);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, from_restore);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(priv->parked));
	KUNIT_EXPECT_TRUE(test, active);

	raw_spin_lock(&priv->lock);
	priv->unpark_time = ktime_sub_ns(ktime_get(), APPLE_PARK_MIN_IDLE_NS);
	apple_soc_cpufreq_lazy_reconcile(priv, priv->expected_pstate);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	from_restore = priv->verify_from_restore;
	raw_spin_unlock(&priv->lock);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_FALSE(test, from_restore);
	KUNIT_EXPECT_EQ(test, priv->parks, 3);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/*
	 * 8. from_verify with a newly queued verify_timer must neither park
	 * nor clear verify_from_restore for the newly queued timer.
	 */
	priv->waited = true;
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX);
	priv->waited = false;
	local_irq_save(flags);
	raw_spin_lock(&priv->lock);
	priv->verify_from_restore = true;
	hrtimer_start(&priv->verify_timer, ms_to_ktime(1000), HRTIMER_MODE_REL_HARD);
	raw_spin_unlock(&priv->lock);
	apple_soc_cpufreq_verify(&priv->verify_timer);
	raw_spin_lock(&priv->lock);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	from_restore = priv->verify_from_restore;
	priv->verify_from_restore = false;
	raw_spin_unlock(&priv->lock);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	KUNIT_EXPECT_TRUE(test, from_restore);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
}

/*
 * Repeated rapid park/unpark cycles must not thrash: within
 * APPLE_PARK_MIN_IDLE_NS of an unpark restore, idle entries refuse inline-verify
 * re-parking and keep verify_timer armed (even across repeated wake/idle loops
 * or same-state fast switches). Once APPLE_PARK_MIN_IDLE_NS has elapsed, after
 * a normal fast-switch write to a new P-state, or when verify_timer fires,
 * parking proceeds immediately.
 */
static void cft_test_park_restore_dwell(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	unsigned int freq;
	bool parked, queued, active, from_restore;
	int i;

	/* Initial park and wake: unpark writes restore and arms verify_timer. */
	local_irq_save(flags);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	cft_just_parked(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	cft_just_restored(priv);
	queued = hrtimer_is_queued(&priv->verify_timer);
	from_restore = priv->verify_from_restore;
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, priv->parked);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_TRUE(test, from_restore);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);

	/*
	 * Repeated rapid idle/wake cycles (< 1 ms after unpark) must not
	 * re-park inline or cancel verify_timer, nor may a same-state
	 * fast_switch clear the restore dwell.
	 */
	for (i = 0; i < 5; i++) {
		if (i == 2) {
			freq = apple_soc_cpufreq_lazy_request(ctx->policy, 3);
			KUNIT_EXPECT_EQ(test, freq, 2400000);
		}
		apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
		apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
		KUNIT_EXPECT_FALSE(test, priv->parked);
		KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));
		KUNIT_EXPECT_TRUE(test, priv->verify_from_restore);
		KUNIT_EXPECT_EQ(test, priv->parks, 1);
		KUNIT_EXPECT_EQ(test, priv->restores, 1);
		if (apple_soc_cpufreq_park_leave(priv))
			apple_soc_cpufreq_park_restore(priv);
		if (apple_soc_cpufreq_park_leave(priv))
			apple_soc_cpufreq_park_restore(priv);
	}

	/*
	 * Once >= APPLE_PARK_MIN_IDLE_NS has elapsed since unpark while
	 * verify_timer is still queued, inline verify cancels it and parks.
	 */
	raw_spin_lock(&priv->lock);
	priv->unpark_time = ktime_sub_ns(ktime_get(), APPLE_PARK_MIN_IDLE_NS);
	raw_spin_unlock(&priv->lock);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_TRUE(test, priv->parked);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&priv->verify_timer));
	KUNIT_EXPECT_FALSE(test, priv->verify_from_restore);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 2);

	/*
	 * Unpark again (< 1 ms ago), then issue a normal fast_switch write to
	 * a new P-state (15): that clears verify_from_restore so the burst
	 * inline-verifies and parks immediately on idle.
	 */
	cft_just_parked(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	cft_just_restored(priv);
	KUNIT_EXPECT_FALSE(test, priv->parked);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));
	KUNIT_EXPECT_TRUE(test, priv->verify_from_restore);
	KUNIT_EXPECT_EQ(test, priv->restores, 2);

	freq = apple_soc_cpufreq_lazy_request(ctx->policy, 4);
	KUNIT_EXPECT_EQ(test, freq, 3000000);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 15);
	KUNIT_EXPECT_FALSE(test, priv->verify_from_restore);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));

	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_TRUE(test, priv->parked);
	KUNIT_EXPECT_FALSE(test, hrtimer_active(&priv->verify_timer));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 3);

	/*
	 * Unpark once more, go idle within < 1 ms (blocked by restore dwell),
	 * then let verify_timer fire: it clears verify_from_restore and parks.
	 */
	cft_just_parked(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	cft_just_restored(priv);
	KUNIT_EXPECT_EQ(test, priv->restores, 3);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_FALSE(test, priv->parked);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));

	hrtimer_cancel(&priv->verify_timer);
	apple_soc_cpufreq_verify(&priv->verify_timer);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	from_restore = priv->verify_from_restore;
	cft_thaw(ctx, flags);

	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_FALSE(test, from_restore);
	KUNIT_EXPECT_EQ(test, priv->parks, 4);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
}

/*
 * An isolated wake after being parked for at least APPLE_PARK_MIN_IDLE_NS does
 * not arm the 1 ms restore dwell: verify_from_restore stays false, the lazy
 * verify backstop is armed beyond one tick (TICK_NSEC + 1 ms) so cpuidle
 * governors can stop the scheduler tick on CONFIG_HZ <= 250 kernels, and an
 * immediate idle entry verifies inline, cancels verify_timer, and re-parks.
 */
static void cft_test_park_isolated_wake(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	bool parked, active, from_restore;
	u64 delay_isolated, delay_burst;

	local_irq_save(flags);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	KUNIT_ASSERT_TRUE(test, priv->parked);

	/* Simulate a cluster that was parked for 2 ms before waking. */
	raw_spin_lock(&priv->lock);
	priv->park_time = ktime_sub_ns(ktime_get(), 2 * APPLE_PARK_MIN_IDLE_NS);
	raw_spin_unlock(&priv->lock);

	cft_park_run(priv);
	cft_park_run(priv);
	from_restore = priv->verify_from_restore;
	delay_isolated = apple_soc_cpufreq_verify_delay_ns(priv);
	KUNIT_EXPECT_FALSE(test, priv->parked);
	KUNIT_EXPECT_FALSE(test, from_restore);
	KUNIT_EXPECT_GE(test, delay_isolated, (u64)TICK_NSEC + NSEC_PER_MSEC);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));

	/* Immediate idle re-entry must verify inline, cancel verify_timer, and park. */
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 2);

	/* Contrasting rapid wake (< 1 ms after park): dwell engages at 1 ms. */
	cft_just_parked(priv);
	cft_park_run(priv);
	cft_park_run(priv);
	from_restore = priv->verify_from_restore;
	delay_burst = apple_soc_cpufreq_verify_delay_ns(priv);
	cft_thaw(ctx, flags);

	KUNIT_EXPECT_TRUE(test, from_restore);
	KUNIT_EXPECT_EQ(test, delay_burst, (u64)APPLE_DVFS_VERIFY_LAZY_NS);
}

static void cft_test_fast_die_tick_skip(struct kunit *test)
{
	struct cft_ctx *ctx = cft_setup(test, &soc_t8112_info, 4);
	struct apple_fast_die *fd = cft_fast_die(test, ctx);
	struct apple_fast_die_timer ft = { .fd = fd };
	unsigned long base = jiffies - 10 * HZ;

	timer_setup(&ft.timer, apple_fast_die_tick,
		    TIMER_DEFERRABLE | TIMER_PINNED);

	/* Parked cluster: tick must re-arm without claiming or sampling. */
	fd->last_poll = base;
	WRITE_ONCE(ctx->priv->parked, true);
	WRITE_ONCE(fd->polling, false);
	apple_fast_die_tick(&ft.timer);
	KUNIT_EXPECT_EQ(test, fd->last_poll, base);
	timer_delete_sync(&ft.timer);

	/* Active non-deferrable hrtimer: tick must also skip claiming. */
	WRITE_ONCE(ctx->priv->parked, false);
	WRITE_ONCE(fd->polling, true);
	apple_fast_die_tick(&ft.timer);
	KUNIT_EXPECT_EQ(test, fd->last_poll, base);
	timer_delete_sync(&ft.timer);

	/* Active unparked cluster with !polling: tick claims the window. */
	WRITE_ONCE(fd->polling, false);
	fd->suspended = true;
	apple_fast_die_tick(&ft.timer);
	KUNIT_EXPECT_NE(test, fd->last_poll, base);
	timer_delete_sync(&ft.timer);
}

static int cft_arm_verify_remote_cpu1(void *data)
{
	struct cft_cpu1 *t = data;
	struct apple_cpu_priv *priv = t->ctx->priv;
	unsigned long flags;

	raw_spin_lock_irqsave(&priv->lock, flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(10 * MSEC_PER_SEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	raw_spin_unlock_irqrestore(&priv->lock, flags);
	complete(&t->done);
	return 0;
}

static ktime_t cft_next_hrtimer_stub_val;

static ktime_t cft_stub_next_hrtimer(void)
{
	return cft_next_hrtimer_stub_val;
}

/*
 * Cancelling a remote hrtimer does not reprogram the remote CPU's clockevent.
 * When another cluster CPU already has a wakeup due at or before verify_timer's
 * expiry (including verify_timer itself queued on that CPU), inline parking
 * must bail out and leave verify_timer queued. When verify_timer is on the
 * calling CPU or outside the cluster and all other cluster CPUs wake strictly
 * after verify_timer's expiry, inline parking cancels it and parks cleanly.
 */
static void cft_test_park_inline_remote_timer(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	struct cft_cpu1 t = {};
	unsigned long flags;
	bool parked, queued, active;
	ktime_t expires;

	cft_pin_cpu0(test);
	cft_next_hrtimer_stub_val = KTIME_MAX;
	kunit_activate_static_stub(test, apple_soc_cpufreq_next_hrtimer,
				   cft_stub_next_hrtimer);

	/*
	 * 1. verify_timer queued on CPU 1 with CPU 1's park_next == verify
	 * expiry; CPU 0 idles last: must not park and must keep timer queued.
	 */
	t.ctx = ctx;
	cft_cpu1_start(test, &t, cft_arm_verify_remote_cpu1);
	cft_cpu1_join(test, &t);

	local_irq_save(flags);
	expires = hrtimer_get_expires(&priv->verify_timer);
	apple_soc_cpufreq_park_idle(priv, 1, expires, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	queued = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->parks, 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/*
	 * 2. Other cluster CPU wakes strictly before verify_timer's expiry
	 * (still beyond APPLE_PARK_MIN_IDLE_NS): refuse inline parking.
	 */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(10 * MSEC_PER_SEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	apple_soc_cpufreq_park_idle(priv, 1, ktime_sub_ms(expires, 500), S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	queued = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, queued);
	KUNIT_EXPECT_EQ(test, priv->parks, 0);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/*
	 * 3. Contrasting: verify_timer on calling CPU 0 with CPU 0's own
	 * park_next == verify expiry and CPU 1 waking strictly later: inline
	 * park succeeds, cancels verify_timer, and clears CPU 0's park_next.
	 */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(10 * MSEC_PER_SEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	apple_soc_cpufreq_park_idle(priv, 1, ktime_add_ns(expires, 1), S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, READ_ONCE(*per_cpu_ptr(priv->park_next, 0)),
			KTIME_MAX);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	cft_park_wake(ctx);

	/*
	 * 4. After CPU 0 cancels verify_timer inline and stays asleep past the
	 * cancelled timer's old expiry, waking and re-idling CPU 1 must still
	 * park the cluster (CPU 0's renewed park_next must not stall later parks).
	 */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ms_to_ktime(200),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, READ_ONCE(*per_cpu_ptr(priv->park_next, 0)),
			KTIME_MAX);
	KUNIT_EXPECT_EQ(test, priv->parks, 2);

	/* Advance past the cancelled timer's old expiry while CPU 0 stays asleep. */
	msleep(210);
	KUNIT_EXPECT_GT(test, ktime_compare(ktime_get(), expires), 0);

	/* Only CPU 1 wakes, settles restore, and idles again: cluster parks again. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	local_irq_save(flags);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 3);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	cft_park_wake(ctx);

	/*
	 * 5. Contrasting: verify_timer queued on CPU 1 outside a single-CPU
	 * cluster {0}: no other cluster CPU wakes by expiry, so CPU 0 cancels
	 * verify_timer and parks cleanly.
	 */
	ctx = cft_park_setup_on(test, &soc_t6050_info, cpumask_of(0));
	priv = ctx->priv;
	memset(&t, 0, sizeof(t));
	t.ctx = ctx;
	cft_cpu1_start(test, &t, cft_arm_verify_remote_cpu1);
	cft_cpu1_join(test, &t);

	local_irq_save(flags);
	apple_soc_cpufreq_park_idle(priv, 0, KTIME_MAX, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
}

/*
 * Cancelling verify_timer at park_pstate and before the APPLE_PARK_MIN_IDLE_NS
 * gate:
 * - When expected_pstate is already park_pstate and hardware has settled, idle
 *   entry verifies inline and cancels verify_timer instead of leaving it armed
 *   to wake an idle CPU. Busy or refused states still keep verify_timer armed.
 * - When verify_timer itself is the calling CPU's earliest timer and expires
 *   within APPLE_PARK_MIN_IDLE_NS, idle entry cancels it first and re-checks
 *   APPLE_PARK_MIN_IDLE_NS against the reprogrammed next timer so verify_timer
 *   does not self-sabotage parking.
 * - If another local timer still expires within APPLE_PARK_MIN_IDLE_NS after
 *   cancelling verify_timer, or if an earlier local timer beats verify_timer,
 *   or if verify_from_restore dwell is active, the cluster does not park.
 * - A no-op unpark into park_pstate cancels a stale busy-park retry timer.
 */
static void cft_test_park_verify_timer_cancel(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	unsigned int freq;
	bool parked, active;
	ktime_t expires, next_after;

	cft_pin_cpu0(test);
	kunit_activate_static_stub(test, apple_soc_cpufreq_next_hrtimer,
				   cft_stub_next_hrtimer);

	/* 1. Already at park_pstate (settled): cancel verify_timer on idle. */
	local_irq_save(flags);
	freq = apple_soc_cpufreq_lazy_request(ctx->policy, 0);
	KUNIT_EXPECT_EQ(test, freq, 600000);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, priv->park_pstate);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));
	expires = hrtimer_get_expires(&priv->verify_timer);
	cft_next_hrtimer_stub_val = KTIME_MAX;
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	next_after = READ_ONCE(*per_cpu_ptr(priv->park_next, 0));
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 0);
	KUNIT_EXPECT_EQ(test, ktime_compare(next_after, KTIME_MAX), 0);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 2. At park_pstate but still BUSY: keep verify_timer queued. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ns_to_ktime(500 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	active = hrtimer_is_queued(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, active);
	cft_set_cmd(ctx->regs, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 3. verify_timer < APPLE_PARK_MIN_IDLE_NS on self; next timer far -> park. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ns_to_ktime(500 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	cft_next_hrtimer_stub_val = KTIME_MAX;
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	next_after = READ_ONCE(*per_cpu_ptr(priv->park_next, 0));
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, ktime_compare(next_after, KTIME_MAX), 0);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	cft_park_wake(ctx);

	/* 4. Another timer on self is still < 1 ms after cancel -> cancel, no park. */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ns_to_ktime(400 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	cft_next_hrtimer_stub_val = ktime_add_us(ktime_get(), 700);
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 5. Restore dwell (< 1 ms after unpark) still blocks pre-gate cancel/park. */
	local_irq_save(flags);
	priv->verify_from_restore = true;
	priv->unpark_time = ktime_get();
	hrtimer_start(&priv->verify_timer, ns_to_ktime(500 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	cft_next_hrtimer_stub_val = KTIME_MAX;
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_is_queued(&priv->verify_timer);
	priv->verify_from_restore = false;
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_TRUE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* 6. verify_timer >= APPLE_PARK_MIN_IDLE_NS on self still refreshes park_next. */
	local_irq_save(flags);
	hrtimer_start(&priv->verify_timer, ns_to_ktime(1400 * NSEC_PER_USEC),
		      HRTIMER_MODE_REL_PINNED_HARD);
	expires = hrtimer_get_expires(&priv->verify_timer);
	cft_next_hrtimer_stub_val = KTIME_MAX;
	apple_soc_cpufreq_park_idle(priv, 1, KTIME_MAX, S64_MAX);
	apple_soc_cpufreq_park_idle(priv, 0, expires, S64_MAX);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	next_after = READ_ONCE(*per_cpu_ptr(priv->park_next, 0));
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_TRUE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->parks, 2);
	KUNIT_EXPECT_EQ(test, ktime_compare(next_after, KTIME_MAX), 0);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	cft_park_wake(ctx);

	/* 7. No-op unpark into park_pstate cancels a stale busy-park retry timer. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	local_irq_save(flags);
	if (apple_soc_cpufreq_park_leave(priv))
		apple_soc_cpufreq_park_restore(priv);
	KUNIT_EXPECT_TRUE(test, priv->parked);
	KUNIT_EXPECT_TRUE(test, hrtimer_is_queued(&priv->verify_timer));
	cft_set_cmd(ctx->regs, 1);
	freq = apple_soc_cpufreq_lazy_request(ctx->policy, 0);
	parked = priv->parked;
	active = hrtimer_active(&priv->verify_timer);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_EQ(test, freq, 600000);
	KUNIT_EXPECT_FALSE(test, parked);
	KUNIT_EXPECT_FALSE(test, active);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	cft_park_wake(ctx);
}

/* A refused park stops parking; the request is written once all the same. */
static void cft_test_park_refused(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, 4);
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_TRUE(test, priv->park_failed);
	KUNIT_EXPECT_EQ(test, priv->park_failures, 1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);

	/* The timer reports it, and finds the request taken. */
	KUNIT_EXPECT_TRUE(test, priv->park_unreported);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->park_unreported);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);

	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* A cluster that stayed where it was needs no write. */
	ctx = cft_park_setup(test);
	priv = ctx->priv;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, 10);
	cft_park_wake(ctx);
	KUNIT_EXPECT_TRUE(test, priv->park_failed);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/*
 * A CPU that wakes while the park request runs does not wait for it: the
 * restore is owed, and the verify timer writes it once the request is done.
 * A fast switch meanwhile is pending, as on a busy cluster, until then.
 */
static void cft_test_park_busy(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;

	cft_use_long_timeout(priv);
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->park_failed);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	/* Nor does the second CPU, and a CPU idling again does not park again. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	cft_park_both(ctx);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);
	cft_park_wake(ctx);
	cft_park_wake(ctx);

	/* Still running: the timer comes back. */
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);

	/* A fast switch is pending, not accepted, and does not wait. */
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 2, &freq));
	KUNIT_EXPECT_EQ(test, freq, 1800000);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 7);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);

	/* Done: the timer writes the restore, and then verifies it. */
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_TRUE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->park_failed);
	KUNIT_EXPECT_TRUE(test, cft_park_both(ctx));
}

/*
 * A park request still running a transition timeout after it was written is
 * a transition failure like any other: requests stop, and nothing is written.
 * A fast switch pending behind it is dropped, and policy->cur with it.
 */
static void cft_test_park_timeout(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;

	cft_use_long_timeout(priv);
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 2, &freq));
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);

	priv->park_time = ktime_sub_us(ktime_get(),
				       priv->info->transition_timeout_us + 1);
	cft_verify(ctx);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_TRUE(test, priv->park_failed);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);
	KUNIT_EXPECT_FALSE(test, priv->park_unreported);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 2400000);

	cft_park_wake(ctx);
	cft_set_cmd(ctx->regs, 10);
	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
}

/*
 * A CPU that wakes while another one, the first to wake, has yet to restore
 * the cluster, restores it itself before it runs anything.
 */
static void cft_test_park_second_wake(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	/* CPU 0 counts itself out, and stops there. */
	atomic64_add(APPLE_PARK_LEAVE, &priv->park_idle);
	/* CPU 1 wakes after it. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 0);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/* Whether a cluster of the machine parks on CPU 0 or 1, or the hooks are set. */
static bool cft_park_hooks_busy(void)
{
	guard(mutex)(&apple_park_lock);
	return apple_park_hooked || per_cpu(apple_park_priv, 0) ||
	       per_cpu(apple_park_priv, 1);
}

/*
 * ->exit() takes a cluster back from the idle hooks while its CPUs may be
 * idle: a CPU that entered before keeps the cluster its enter hook returned,
 * and one that enters after takes no part. Uses the hooks' pointers of CPUs
 * 0 and 1, so only where no cluster of the machine parks.
 */
static void cft_test_park_withdraw(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned long flags;
	void *cookie;

	if (cft_park_hooks_busy())
		kunit_skip(test, "a cluster of the machine parks");
	apple_soc_cpufreq_park_publish(priv);

	local_irq_save(flags);
	cookie = apple_soc_cpufreq_park_enter(0, KTIME_MAX, S64_MAX);
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_PTR_EQ(test, cookie, (void *)priv);

	apple_soc_cpufreq_park_withdraw(priv);
	KUNIT_EXPECT_NULL(test, per_cpu(apple_park_priv, 0));
	KUNIT_EXPECT_NULL(test, per_cpu(apple_park_priv, 1));
	KUNIT_EXPECT_NULL(test, apple_soc_cpufreq_park_enter(1, KTIME_MAX, S64_MAX));

	local_irq_save(flags);
	KUNIT_EXPECT_FALSE(test, apple_soc_cpufreq_park_exit(cookie));
	cft_thaw(ctx, flags);
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 0);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));

	/* Unpark hook after withdrawal is a safe no-op. */
	local_irq_save(flags);
	apple_soc_cpufreq_park_unpark(0);
	cft_thaw(ctx, flags);
}

static int cft_other_cluster_idler(void *data)
{
	struct cft_cpu1 *t = data;
	ktime_t start = ktime_get();
	unsigned long flags;

	/* CPU 1 idles between the hooks of its own cluster, interrupts off. */
	local_irq_save(flags);
	apple_soc_cpufreq_park_idle(t->ctx->priv, 1, KTIME_MAX, S64_MAX);
	WRITE_ONCE(t->in_hooks, true);
	while (!READ_ONCE(t->release) && ktime_ms_delta(ktime_get(), start) < 2000)
		cpu_relax();
	apple_soc_cpufreq_park_leave(t->ctx->priv);
	WRITE_ONCE(t->in_hooks, false);
	local_irq_restore(flags);
	/* The last use of @t, which is on the test's stack. */
	complete(&t->done);
	return 0;
}

/*
 * Taking a cluster back waits for its own CPUs alone: a CPU of another
 * cluster between the hooks, which nothing wakes, does not hold it up.
 */
static void cft_test_park_withdraw_other(struct kunit *test)
{
	struct cft_ctx *ctx, *other;
	struct cft_cpu1 t = {};
	bool held;

	ctx = cft_park_setup_on(test, &soc_t6050_info, cpumask_of(0));
	if (cft_park_hooks_busy())
		kunit_skip(test, "a cluster of the machine parks");
	other = cft_park_setup_on(test, &soc_t6050_info, cpumask_of(1));
	/* Not to park, so that no timer of it runs. */
	other->priv->waited = true;
	cft_pin_cpu0(test);
	apple_soc_cpufreq_park_publish(ctx->priv);

	t.ctx = other;
	cft_cpu1_start(test, &t, cft_other_cluster_idler);
	while (!READ_ONCE(t.in_hooks) && !completion_done(&t.done))
		cpu_relax();

	apple_soc_cpufreq_park_withdraw(ctx->priv);
	held = READ_ONCE(t.in_hooks);
	cft_cpu1_join(test, &t);

	KUNIT_EXPECT_TRUE(test, held);
	KUNIT_EXPECT_NULL(test, per_cpu(apple_park_priv, 0));
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(other), 0);
}

/* A refused restore is a failed request like any other. */
static void cft_test_park_restore_refused(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_park_wake(ctx);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	cft_set_cmd(ctx->regs, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_FALSE(test, priv->failure_unreported);
	KUNIT_EXPECT_FALSE(test, priv->park_failed);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
}

/* No cluster stays parked while one of its CPUs runs. */
static void cft_test_park_hotplug_suspend(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;

	/* CPU 1 goes offline: it wakes from idle first, restoring. */
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	/* Offline, it never idles here: CPU 0 alone does not park. */
	cft_park_wake(ctx);
	cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	/* So CPU 1 comes online to a cluster that is not parked. */
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	cft_park_wake(ctx);

	/* Suspend restores a parked cluster and stops parking... */
	ctx->policy->suspend_freq = 0;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(ctx->policy), 0);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	/* ...through resume, until the governor's next fast switch. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(ctx->policy), 0);
	KUNIT_EXPECT_FALSE(test, cft_park_both(ctx));
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	cft_lazy_request(ctx, 3, &freq);
	KUNIT_EXPECT_TRUE(test, cft_park_both(ctx));
}

/* The debugfs line of a cluster. */
static void cft_test_park_debugfs(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	char buf[128] = {};
	struct seq_file m = { .buf = buf, .size = sizeof(buf) };

	apple_soc_cpufreq_park_show_one(&m, ctx->priv);
	KUNIT_EXPECT_STREQ(test, buf,
			   "cpus 0-1 parks 0 restores 0 failed 0 enabled 1\n");

	cft_park_both(ctx);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	cft_set_cmd(ctx->regs, 4);
	cft_park_wake(ctx);

	memset(buf, 0, sizeof(buf));
	m.count = 0;
	apple_soc_cpufreq_park_show_one(&m, ctx->priv);
	KUNIT_EXPECT_STREQ(test, buf,
			   "cpus 0-1 parks 2 restores 2 failed 1 enabled 0\n");
}

/*
 * An interrupt-only wake leaves WFI without exiting the idle loop: it counts
 * the CPU out of park_idle so no concurrent park starts, writes no DVFS
 * restore, arms no verify timer, and re-entering idle keeps the cluster
 * parked. Exiting the idle loop for runnable work restores immediately.
 */
static void cft_test_park_irq_only_wake(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int i;
	bool armed;

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);

	/* Repeated IRQ-only wakes and idle re-entries do zero DVFS work. */
	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
		KUNIT_EXPECT_FALSE(test, armed);
		KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
		KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 1);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
		KUNIT_EXPECT_EQ(test, priv->restores, 0);
		KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);

		KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX));
		KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
		KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 2);
		KUNIT_EXPECT_EQ(test, priv->parks, 1);
		KUNIT_EXPECT_EQ(test, priv->restores, 0);
		KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	}

	/* IRQ-only wake while hardware is still finishing the park stays silent. */
	cft_set_cmd(ctx->regs, APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_BUSY | 1);
	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	cft_set_cmd(ctx->regs, 1);

	/* Real task wake exits idle and restores expected_pstate immediately. */
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_park_restore(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
}

/*
 * While CPU 0 is in an IRQ-only wake (parked == true, park_idle < nr_cpus),
 * either a concurrent CPU exiting idle for a task or a fast_switch request
 * restores the cluster cleanly without duplicate transitions.
 */
static void cft_test_park_deferred_concurrent(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	unsigned int freq;
	bool armed;

	/* 1. CPU 0 in IRQ-only wake while CPU 1 wakes to run a task. */
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 1);

	/* CPU 1 leaves WFI and exits idle: restores immediately. */
	KUNIT_EXPECT_TRUE(test, cft_park_wake(ctx));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));

	/* CPU 0 finishes its IRQ-only wake and re-enters idle: CPU 1 still runs. */
	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 1);
	KUNIT_EXPECT_EQ(test, priv->parks, 1);

	/* CPU 1 idles again: cluster re-parks. */
	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX));
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 2);

	/* 2. fast_switch arrives while parked with park_idle < park_nr_cpus. */
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_park_nr_idle(ctx), 1);

	KUNIT_EXPECT_TRUE(test, cft_lazy_request(ctx, 2, &freq));
	KUNIT_EXPECT_EQ(test, freq, 1800000);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 7);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 7);
	KUNIT_EXPECT_EQ(test, ctx->policy->cur, 1800000);
	KUNIT_EXPECT_EQ(test, priv->restores, 2);

	/* CPU 0 then exiting idle sees cluster already unparked: no extra write. */
	KUNIT_EXPECT_FALSE(test, cft_park_restore(ctx));
	KUNIT_EXPECT_EQ(test, priv->restores, 2);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	cft_park_wake(ctx);
}

/*
 * Tightening the CPU latency limit below transition_latency while parked
 * restores the cluster on idle re-entry rather than staying parked.
 */
static void cft_test_park_deferred_latency(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	bool armed;

	ctx->policy->cpuinfo.transition_latency = 56 * NSEC_PER_USEC;
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);

	/* IRQ-only wake followed by re-entry under a strict 10 us QoS limit. */
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));

	KUNIT_EXPECT_FALSE(test, cft_park_enter(ctx, 0, KTIME_MAX, 10 * NSEC_PER_USEC));
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_FALSE(test, cft_verify(ctx));
	KUNIT_EXPECT_FALSE(test, priv->transition_failed);
	cft_park_wake(ctx);
}

static int cft_racing_park_aborter(void *data)
{
	struct cft_cpu1 *t = data;
	struct apple_cpu_priv *priv = t->ctx->priv;
	ktime_t start = ktime_get();
	unsigned long flags;

	/*
	 * Simulate an aborting parker in apple_soc_cpufreq_park_now() that
	 * has speculatively set priv->parked = true while holding priv->lock
	 * before discovering park_idle changed and clearing it.
	 */
	raw_spin_lock_irqsave(&priv->lock, flags);
	WRITE_ONCE(priv->parked, true);
	WRITE_ONCE(t->in_hooks, true);
	while ((atomic64_read(&priv->park_idle) & APPLE_PARK_IDLE_CPUS) <
	       priv->park_nr_cpus && ktime_ms_delta(ktime_get(), start) < 2000)
		cpu_relax();
	start = ktime_get();
	while (ktime_us_delta(ktime_get(), start) < 200)
		cpu_relax();
	WRITE_ONCE(priv->parked, false);
	raw_spin_unlock_irqrestore(&priv->lock, flags);
	complete(&t->done);
	return 0;
}

/*
 * A CPU re-entering idle as the last CPU while a racing parker has
 * speculatively set priv->parked before aborting must still acquire
 * priv->lock and park rather than skipping the lock on an unlocked read.
 */
static void cft_test_park_racing_abort(struct kunit *test)
{
	struct cft_ctx *ctx = cft_park_setup(test);
	struct apple_cpu_priv *priv = ctx->priv;
	struct cft_cpu1 t = {};

	cft_pin_cpu0(test);
	KUNIT_ASSERT_TRUE(test, cft_park_enter(ctx, 1, KTIME_MAX, S64_MAX));

	t.ctx = ctx;
	cft_cpu1_start(test, &t, cft_racing_park_aborter);
	while (!READ_ONCE(t.in_hooks) && !completion_done(&t.done))
		cpu_relax();

	KUNIT_EXPECT_TRUE(test, cft_park_enter(ctx, 0, KTIME_MAX, S64_MAX));
	cft_cpu1_join(test, &t);

	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->parks, 1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);
	cft_park_wake(ctx);
	cft_park_wake(ctx);
}

static void cft_park_withdraw_action(void *data)
{
	struct apple_cpu_priv *priv = data;

	hrtimer_cancel(&priv->verify_timer);
	apple_soc_cpufreq_park_withdraw(priv);
}

static void cft_park_clear_ops_action(void *data)
{
	unsigned long flags;

	local_irq_save(flags);
	apple_cpuidle_kunit_set_park_pending(false);
	local_irq_restore(flags);
	apple_cpuidle_clear_park_ops(&apple_soc_cpufreq_park_ops);
}

struct cft_softirq_ctx {
	struct tasklet_struct tasklet;
	struct apple_cpu_priv *priv;
	unsigned int runs;
	bool rearm;
	bool parked_pass0;
	bool parked_pass1;
};

static void cft_softirq_tasklet_fn(struct tasklet_struct *t)
{
	struct cft_softirq_ctx *sctx = from_tasklet(sctx, t, tasklet);

	if (sctx->runs == 0) {
		sctx->parked_pass0 = READ_ONCE(sctx->priv->parked);
		sctx->runs = 1;
		if (sctx->rearm)
			tasklet_schedule(&sctx->tasklet);
	} else {
		sctx->parked_pass1 = READ_ONCE(sctx->priv->parked);
		sctx->runs++;
	}
}

/*
 * A single-pass softirq keeps a parked cluster at its parked state, while a
 * multi-pass softirq burst that leaves pending work after its first pass calls
 * apple_cpuidle_idle_exit() and restores the cluster before the second pass
 * (whether handle_softirqs() restarts inline or hands off to ksoftirqd).
 */
static void cft_test_park_softirq_restart(struct kunit *test)
{
	struct cft_ctx *ctx;
	struct apple_cpu_priv *priv;
	struct cft_softirq_ctx sctx = {};
	unsigned long flags;
	bool armed;
	int ret;

	if (!IS_ENABLED(CONFIG_ARM_APPLE_CPUIDLE) ||
	    IS_ENABLED(CONFIG_PREEMPT_RT))
		kunit_skip(test, "requires built-in apple cpuidle without PREEMPT_RT");

	ctx = cft_park_setup(test);
	priv = ctx->priv;
	if (cft_park_hooks_busy())
		kunit_skip(test, "a cluster of the machine parks");

	cft_pin_cpu0(test);
	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));

	apple_soc_cpufreq_park_publish(priv);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							cft_park_withdraw_action,
							priv), 0);
	ret = apple_cpuidle_set_park_ops(&apple_soc_cpufreq_park_ops);
	if (ret == -EBUSY)
		kunit_skip(test, "cpuidle park ops already registered");
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							cft_park_clear_ops_action,
							NULL), 0);

	sctx.priv = priv;
	tasklet_setup(&sctx.tasklet, cft_softirq_tasklet_fn);

	/* Pass 1: single-pass softirq leaves the cluster parked. */
	sctx.rearm = false;
	cond_resched();
	local_bh_disable();
	apple_cpuidle_kunit_set_park_pending(true);
	tasklet_schedule(&sctx.tasklet);
	local_bh_enable();
	local_irq_save(flags);
	apple_cpuidle_kunit_set_park_pending(false);
	local_irq_restore(flags);
	tasklet_kill(&sctx.tasklet);

	KUNIT_EXPECT_EQ(test, sctx.runs, 1U);
	KUNIT_EXPECT_TRUE(test, sctx.parked_pass0);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->restores, 0);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), CFT_PARK_CMD);

	/* Pass 2: multi-pass softirq restores before the second pass runs. */
	sctx.runs = 0;
	sctx.parked_pass0 = false;
	sctx.parked_pass1 = true;
	sctx.rearm = true;
	cond_resched();
	local_bh_disable();
	apple_cpuidle_kunit_set_park_pending(true);
	tasklet_schedule(&sctx.tasklet);
	local_bh_enable();
	tasklet_kill(&sctx.tasklet);
	hrtimer_cancel(&priv->verify_timer);

	KUNIT_EXPECT_EQ(test, sctx.runs, 2U);
	KUNIT_EXPECT_TRUE(test, sctx.parked_pass0);
	KUNIT_EXPECT_FALSE(test, sctx.parked_pass1);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	cft_park_wake(ctx);
}

/*
 * Unregistering the cpuidle parking hooks restores any cluster still parked
 * so no CPU with a deferred unpark pending is left at the slowest state.
 */
static void cft_test_park_unregister_restores(struct kunit *test)
{
	struct cft_ctx *ctx;
	struct apple_cpu_priv *priv;
	bool armed;
	int ret;

	if (!IS_ENABLED(CONFIG_ARM_APPLE_CPUIDLE))
		kunit_skip(test, "requires built-in apple cpuidle");

	ctx = cft_park_setup(test);
	priv = ctx->priv;

	if (cft_park_hooks_busy() || apple_park_hooked)
		kunit_skip(test, "a cluster of the machine parks");

	KUNIT_ASSERT_TRUE(test, cft_park_both(ctx));
	KUNIT_EXPECT_TRUE(test, cft_park_leave(ctx, &armed));
	KUNIT_EXPECT_FALSE(test, armed);
	KUNIT_EXPECT_TRUE(test, cft_parked(ctx));

	apple_soc_cpufreq_park_publish(priv);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							cft_park_withdraw_action,
							priv), 0);
	ret = apple_cpuidle_set_park_ops(&apple_soc_cpufreq_park_ops);
	if (ret == -EBUSY)
		kunit_skip(test, "cpuidle park ops already registered");
	KUNIT_ASSERT_EQ(test, ret, 0);
	apple_park_hooked = true;

	apple_soc_cpufreq_park_unregister();
	hrtimer_cancel(&priv->verify_timer);

	KUNIT_EXPECT_FALSE(test, apple_park_hooked);
	KUNIT_EXPECT_FALSE(test, cft_parked(ctx));
	KUNIT_EXPECT_EQ(test, priv->restores, 1);
	KUNIT_EXPECT_EQ(test, cft_cmd(ctx->regs), APPLE_DVFS_CMD_SET | 10);
	cft_park_wake(ctx);
}

/*
 * Differential equivalence between the indexed fast-switch clamp fast path
 * and the full two-pass OPP scan across T6031 Everest (20 OPPs, levels 2..21)
 * and Sawtooth (6 OPPs, levels 1..6), out-of-range and inverted bounds,
 * active freq_qos constraints, disabled/boost OPPs, aliases, and thermal caps.
 */
static void cft_check_clamp_table(struct kunit *test, struct cft_ctx *ctx,
				  struct cpufreq_frequency_table *table,
				  unsigned int nr_entries)
{
	const unsigned int bounds[] = {
		0, 500000, table[0].frequency, table[0].frequency + 10000,
		table[nr_entries / 2].frequency,
		table[nr_entries - 1].frequency - 10000,
		table[nr_entries - 1].frequency, 5000000,
	};
	const unsigned int caps[] = { 1, 2, 10, 21, 31 };
	unsigned int i, j, k, c;

	ctx->policy->freq_table = table;
	ctx->priv->unique_pstates = apple_soc_cpufreq_pstates_unique(table);

	for (i = 0; i < ARRAY_SIZE(bounds); i++) {
		for (j = 0; j < ARRAY_SIZE(bounds); j++) {
			ctx->policy->min = bounds[i];
			ctx->policy->max = bounds[j];
			ctx->priv->policy_min_freq = bounds[i];
			ctx->priv->policy_max_freq = bounds[j];

			for (c = 0; c < ARRAY_SIZE(caps); c++) {
				ctx->priv->cap_pstate = caps[c];
				for (k = 0; k < nr_entries; k++) {
					unsigned int p = table[k].driver_data;
					unsigned int f = table[k].frequency;
					unsigned int slow, fast;

					ctx->priv->policy_bounds_valid = false;
					slow = apple_soc_cpufreq_clamp_pstate(ctx->priv, p);
					fast = apple_soc_cpufreq_clamp_pstate_freq(ctx->priv, p, f);
					KUNIT_EXPECT_EQ_MSG(test, fast, slow,
							    "min=%u max=%u cap=%u idx=%u p=%u f=%u",
							    bounds[i], bounds[j], caps[c], k, p, f);

					ctx->priv->policy_bounds_valid = true;
					slow = apple_soc_cpufreq_clamp_pstate(ctx->priv, p);
					fast = apple_soc_cpufreq_clamp_pstate_freq(ctx->priv, p, f);
					KUNIT_EXPECT_EQ_MSG(test, fast, slow,
							    "cached min=%u max=%u cap=%u idx=%u p=%u f=%u",
							    bounds[i], bounds[j], caps[c], k, p, f);
				}
			}
		}
	}
	ctx->priv->policy_bounds_valid = false;
	ctx->priv->cap_pstate = ctx->priv->info->max_pstate;
}

static void cft_test_clamp_fast_path_equivalence(struct kunit *test)
{
	struct cpufreq_frequency_table everest[] = {
		{ .driver_data = 2,  .frequency = 1092000 },
		{ .driver_data = 3,  .frequency = 1356000 },
		{ .driver_data = 4,  .frequency = 1596000 },
		{ .driver_data = 5,  .frequency = 1884000 },
		{ .driver_data = 6,  .frequency = 2172000 },
		{ .driver_data = 7,  .frequency = 2424000 },
		{ .driver_data = 8,  .frequency = 2616000 },
		{ .driver_data = 9,  .frequency = 2808000 },
		{ .driver_data = 10, .frequency = 2988000 },
		{ .driver_data = 11, .frequency = 3144000 },
		{ .driver_data = 12, .frequency = 3288000 },
		{ .driver_data = 13, .frequency = 3420000 },
		{ .driver_data = 14, .frequency = 3516000 },
		{ .driver_data = 15, .frequency = 3576000 },
		{ .driver_data = 16, .frequency = 3624000 },
		{ .driver_data = 17, .frequency = 3708000 },
		{ .driver_data = 18, .frequency = 3780000 },
		{ .driver_data = 19, .frequency = 3864000 },
		{ .driver_data = 20, .frequency = 3960000 },
		{ .driver_data = 21, .frequency = 4056000,
		  .flags = CPUFREQ_BOOST_FREQ },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table sawtooth[] = {
		{ .driver_data = 1, .frequency = 1020000 },
		{ .driver_data = 2, .frequency = 1320000 },
		{ .driver_data = 3, .frequency = 1704000 },
		{ .driver_data = 4, .frequency = 2088000 },
		{ .driver_data = 5, .frequency = 2484000 },
		{ .driver_data = 6, .frequency = 2568000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table dup[] = {
		{ .driver_data = 2, .frequency = 1092000 },
		{ .driver_data = 2, .frequency = 2172000 },
		{ .driver_data = 4, .frequency = 3288000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table zero_freq[] = {
		{ .driver_data = 2, .frequency = 0 },
		{ .driver_data = 3, .frequency = 1356000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cft_ctx *ctx = cft_setup(test, &soc_t6031_info, 2);
	struct freq_qos_request qos_min = {}, qos_max = {};
	unsigned int i, freq;

	/* Table uniqueness invariant checks. */
	KUNIT_EXPECT_TRUE(test, apple_soc_cpufreq_pstates_unique(everest));
	KUNIT_EXPECT_TRUE(test, apple_soc_cpufreq_pstates_unique(sawtooth));
	KUNIT_EXPECT_FALSE(test, apple_soc_cpufreq_pstates_unique(dup));
	KUNIT_EXPECT_FALSE(test, apple_soc_cpufreq_pstates_unique(zero_freq));

	/* Exhaustive differential check on T6031 Everest (20 OPPs) and Sawtooth (6 OPPs). */
	cft_check_clamp_table(test, ctx, everest, ARRAY_SIZE(everest) - 1);
	cft_check_clamp_table(test, ctx, sawtooth, ARRAY_SIZE(sawtooth) - 1);

	/* Disabled OPP (CPUFREQ_ENTRY_INVALID) and boost ceiling drop. */
	everest[10].frequency = CPUFREQ_ENTRY_INVALID;
	KUNIT_EXPECT_TRUE(test, apple_soc_cpufreq_pstates_unique(everest));
	cft_check_clamp_table(test, ctx, everest, ARRAY_SIZE(everest) - 1);
	everest[10].frequency = 3144000;

	/* Non-unique P-state table falls back to slow path cleanly. */
	cft_check_clamp_table(test, ctx, dup, ARRAY_SIZE(dup) - 1);

	/* Active freq_qos constraints, including inverted QoS bounds and cpuinfo caps. */
	ctx->policy->freq_table = everest;
	ctx->priv->unique_pstates = apple_soc_cpufreq_pstates_unique(everest);
	ctx->policy->cpuinfo.min_freq = 1356000;
	ctx->policy->cpuinfo.max_freq = 3960000; /* Boost OPP 21 excluded */
	freq_constraints_init(&ctx->policy->constraints);
	KUNIT_ASSERT_GE(test, freq_qos_add_request(&ctx->policy->constraints,
						   &qos_min, FREQ_QOS_MIN, 1884000), 0);
	KUNIT_ASSERT_GE(test, freq_qos_add_request(&ctx->policy->constraints,
						   &qos_max, FREQ_QOS_MAX, 4056000), 0);
	for (i = 0; i < ARRAY_SIZE(everest) - 1; i++) {
		unsigned int p = everest[i].driver_data;
		unsigned int f = everest[i].frequency;

		KUNIT_EXPECT_EQ(test,
				apple_soc_cpufreq_clamp_pstate_freq(ctx->priv, p, f),
				apple_soc_cpufreq_clamp_pstate(ctx->priv, p));
	}
	/* Boost OPP 21 (4056 MHz) clamps down to cpuinfo.max_freq (OPP 20, 3960 MHz). */
	KUNIT_EXPECT_EQ(test,
			apple_soc_cpufreq_clamp_pstate_freq(ctx->priv, 21, 4056000), 20U);
	/* Inverted QoS bounds (qos_min 3500 MHz > qos_max 2000 MHz): ceiling wins. */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(&qos_min, 3500000), 0);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(&qos_max, 2000000), 0);
	for (i = 0; i < ARRAY_SIZE(everest) - 1; i++) {
		unsigned int p = everest[i].driver_data;
		unsigned int f = everest[i].frequency;

		KUNIT_EXPECT_EQ(test,
				apple_soc_cpufreq_clamp_pstate_freq(ctx->priv, p, f),
				apple_soc_cpufreq_clamp_pstate(ctx->priv, p));
	}
	/* Inherited level-1 alias on Everest still resolves through slow path. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_clamp_pstate(ctx->priv, 1), 5U);
	freq_qos_remove_request(&qos_max);
	freq_qos_remove_request(&qos_min);

	/* End-to-end fast-switch lazy_request across all 20 Everest OPPs. */
	memset(&ctx->policy->constraints, 0, sizeof(ctx->policy->constraints));
	ctx->policy->min = 1092000;
	ctx->policy->max = 4056000;
	ctx->priv->cap_pstate = 18;
	ctx->priv->cap_freq = 3780000;
	for (i = 0; i < ARRAY_SIZE(everest) - 1; i++) {
		unsigned int expected_p = min_t(unsigned int, everest[i].driver_data, 18);
		unsigned int expected_f = expected_p == everest[i].driver_data ?
					  everest[i].frequency : 3780000;

		cft_lazy_request(ctx, i, &freq);
		KUNIT_EXPECT_EQ(test, freq, expected_f);
		KUNIT_EXPECT_EQ(test, ctx->priv->expected_pstate, expected_p);
		KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(ctx->regs)),
				(u64)expected_p);
	}
}

struct cft_opp_remove_capture {
	unsigned int calls;
	struct cpumask removed;
};

static struct cft_opp_remove_capture *cft_opp_capture;

static void cft_stub_remove_opp_table(const struct cpumask *cpumask)
{
	if (!cft_opp_capture)
		return;
	cft_opp_capture->calls++;
	cpumask_copy(&cft_opp_capture->removed, cpumask);
}

static void cft_restore_opp_capture(void *data)
{
	cft_opp_capture = NULL;
}

static void cft_free_policy_masks(void *data)
{
	struct cpufreq_policy *policy = data;

	free_cpumask_var(policy->related_cpus);
	free_cpumask_var(policy->cpus);
}

static struct apple_cpu_priv *cft_alloc_exit_priv(struct kunit *test,
						  struct cpufreq_policy *policy,
						  struct device *cpu_dev,
						  const struct cpumask *opp_cpus)
{
	struct apple_cpu_priv *priv;
	struct cpufreq_frequency_table *table;

	priv = kzalloc_obj(*priv);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	table = kcalloc(2, sizeof(*table), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);
	table[0].frequency = 1200000;
	table[1].frequency = CPUFREQ_TABLE_END;

	priv->policy = policy;
	priv->cpu_dev = cpu_dev;
	priv->info = &soc_t8103_info;
	raw_spin_lock_init(&priv->lock);
	hrtimer_setup(&priv->verify_timer, apple_soc_cpufreq_verify,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	priv->pending_pstate = -1;
	priv->waited = true;
	cpumask_copy(&priv->opp_cpus, opp_cpus);

	policy->driver_data = priv;
	policy->freq_table = table;
	return priv;
}

static void cft_test_exit_opp_cpus(struct kunit *test)
{
	struct cft_opp_remove_capture cap = {};
	struct cpufreq_policy *policy;
	struct cpumask expected;
	struct device *cpu_dev;
	unsigned int cpu;

	cpumask_clear(&expected);
	for_each_possible_cpu(cpu)
		cpumask_set_cpu(cpu, &expected);
	KUNIT_ASSERT_FALSE(test, cpumask_empty(&expected));

	cpu_dev = kunit_device_register(test, "apple-cpufreq-exit-opp");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cpu_dev);

	policy = kunit_kzalloc(test, sizeof(*policy), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, policy);
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&policy->cpus, GFP_KERNEL));
	KUNIT_ASSERT_TRUE(test, zalloc_cpumask_var(&policy->related_cpus, GFP_KERNEL));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cft_free_policy_masks, policy),
			0);

	cft_opp_capture = &cap;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cft_restore_opp_capture, NULL),
			0);
	kunit_activate_static_stub(test, apple_soc_cpufreq_remove_opp_table,
				   cft_stub_remove_opp_table);

	/*
	 * 1. Early ->exit() during cpufreq_online() failure (before
	 * cpumask_copy(policy->related_cpus, policy->cpus)): related_cpus is
	 * empty, so teardown must use the saved priv->opp_cpus mask.
	 */
	cpumask_copy(policy->cpus, &expected);
	cpumask_clear(policy->related_cpus);
	cft_alloc_exit_priv(test, policy, cpu_dev, &expected);

	apple_soc_cpufreq_exit(policy);
	KUNIT_EXPECT_EQ(test, cap.calls, 1U);
	KUNIT_EXPECT_TRUE(test, cpumask_equal(&cap.removed, &expected));
	KUNIT_EXPECT_PTR_EQ(test, policy->driver_data, NULL);
	KUNIT_EXPECT_PTR_EQ(test, policy->freq_table, NULL);

	/*
	 * 2. Normal ->exit() after the last CPU of a cluster goes offline:
	 * policy->cpus is empty, while priv->opp_cpus still holds the cluster.
	 */
	memset(&cap, 0, sizeof(cap));
	cpumask_clear(policy->cpus);
	cpumask_copy(policy->related_cpus, &expected);
	cft_alloc_exit_priv(test, policy, cpu_dev, &expected);

	apple_soc_cpufreq_exit(policy);
	KUNIT_EXPECT_EQ(test, cap.calls, 1U);
	KUNIT_EXPECT_TRUE(test, cpumask_equal(&cap.removed, &expected));
	KUNIT_EXPECT_PTR_EQ(test, policy->driver_data, NULL);
	KUNIT_EXPECT_PTR_EQ(test, policy->freq_table, NULL);
}

static struct kunit_case apple_soc_cpufreq_test_cases[] = {
	KUNIT_CASE(cft_test_lazy_policy_limits_and_handoff),
	KUNIT_CASE(cft_test_clamp_fast_path_equivalence),
	KUNIT_CASE(cft_test_t6030_lazy_fast_switch),
	KUNIT_CASE(cft_test_t6031_inherited_pstate_alias),
	KUNIT_CASE(cft_test_t6031_busy_cap),
	KUNIT_CASE(cft_test_t8132_lazy_fast_switch),
	KUNIT_CASE(cft_test_t8142_lazy_fast_switch),
	KUNIT_CASE_PARAM(cft_test_layout, cft_layout_gen_params),
	KUNIT_CASE(cft_test_layout_invariants),
	KUNIT_CASE_PARAM(cft_test_write, cft_write_gen_params),
	KUNIT_CASE(cft_test_timeout),
	KUNIT_CASE(cft_test_request),
	KUNIT_CASE(cft_test_request_range),
	KUNIT_CASE(cft_test_set_pstate_busy),
	KUNIT_CASE(cft_test_set_pstate_verified),
	KUNIT_CASE(cft_test_set_pstate_unexpected),
	KUNIT_CASE(cft_test_set_pstate_verified_busy),
	KUNIT_CASE(cft_test_fast_switch),
	KUNIT_CASE(cft_test_pstate_freq),
	KUNIT_CASE(cft_test_state_freq),
	KUNIT_CASE(cft_test_requested_pstate),
	KUNIT_CASE(cft_test_lazy_idle),
	KUNIT_CASE(cft_test_lazy_busy),
	KUNIT_CASE(cft_test_lazy_pending_same),
	KUNIT_CASE(cft_test_lazy_unexpected),
	KUNIT_CASE(cft_test_lazy_verify_fails),
	KUNIT_CASE(cft_test_lazy_range),
	KUNIT_CASE(cft_test_lazy_fast_switch),
	KUNIT_CASE(cft_test_target_range),
	KUNIT_CASE(cft_test_target_bounds),
	KUNIT_CASE(cft_test_target_cap_no_opp),
	KUNIT_CASE(cft_test_lazy_cap),
	KUNIT_CASE(cft_test_lazy_cap_waited),
	KUNIT_CASE(cft_test_drain),
	KUNIT_CASE(cft_test_set_target_lazy),
	KUNIT_CASE(cft_test_suspend_lazy),
	KUNIT_CASE(cft_test_resume),
	KUNIT_CASE(cft_test_resume_hibernation_scope),
	KUNIT_CASE(cft_test_park_restore),
	KUNIT_CASE(cft_test_park_conditions),
	KUNIT_CASE(cft_test_park_woken_since),
	KUNIT_CASE(cft_test_park_fast_switch),
	KUNIT_CASE(cft_test_park_noop_unpark),
	KUNIT_CASE(cft_test_park_set_target),
	KUNIT_CASE(cft_test_park_drain_unlocked),
	KUNIT_CASE(cft_test_park_limit),
	KUNIT_CASE(cft_test_park_restore_qos),
	KUNIT_CASE(cft_test_park_min_floor),
	KUNIT_CASE(cft_test_park_isolated_wake),
	KUNIT_CASE(cft_test_park_inline_verify),
	KUNIT_CASE(cft_test_park_restore_dwell),
	KUNIT_CASE(cft_test_park_inline_remote_timer),
	KUNIT_CASE(cft_test_park_verify_timer_cancel),
	KUNIT_CASE(cft_test_park_refused),
	KUNIT_CASE(cft_test_park_busy),
	KUNIT_CASE(cft_test_park_timeout),
	KUNIT_CASE(cft_test_park_second_wake),
	KUNIT_CASE(cft_test_park_withdraw),
	KUNIT_CASE(cft_test_park_withdraw_other),
	KUNIT_CASE(cft_test_park_restore_refused),
	KUNIT_CASE(cft_test_park_hotplug_suspend),
	KUNIT_CASE(cft_test_park_debugfs),
	KUNIT_CASE(cft_test_park_irq_only_wake),
	KUNIT_CASE(cft_test_park_deferred_concurrent),
	KUNIT_CASE(cft_test_park_deferred_latency),
	KUNIT_CASE(cft_test_park_racing_abort),
	KUNIT_CASE(cft_test_park_softirq_restart),
	KUNIT_CASE(cft_test_park_unregister_restores),
	KUNIT_CASE(cft_test_unmanaged_max),
	KUNIT_CASE(cft_test_fast_die_fit),
	KUNIT_CASE(cft_test_fast_die_limit),
	KUNIT_CASE(cft_test_fast_die_interval),
	KUNIT_CASE(cft_test_fast_die_claim),
	KUNIT_CASE(cft_test_fast_die_tick_skip),
	KUNIT_CASE(cft_test_fast_die_arm),
	KUNIT_CASE(cft_test_fast_die_cap),
	KUNIT_CASE(cft_test_fast_die_cap_unverified),
	KUNIT_CASE(cft_test_fast_die_init_none),
	KUNIT_CASE(cft_test_fast_die_partial),
	KUNIT_CASE(cft_test_fast_die_local_lane),
	KUNIT_CASE(cft_test_fast_die_recovery),
	KUNIT_CASE(cft_test_fast_die_init_required),
	KUNIT_CASE(cft_test_fast_die_init_described),
	KUNIT_CASE(cft_test_fast_die_init_invalid),
	KUNIT_CASE(cft_test_fast_die_suspend_resume),
	KUNIT_CASE(cft_test_offline_online),
	KUNIT_CASE(cft_test_exit_opp_cpus),
	{}
};

static struct kunit_suite apple_soc_cpufreq_test_suite = {
	.name = "apple_soc_cpufreq",
	.exit = cft_exit,
	.test_cases = apple_soc_cpufreq_test_cases,
};

/*
 * Tests on a policy of the cpufreq core
 *
 * ->get() finds its policy through the core, and the thermal ownership call
 * takes the policy lock and checks which driver is registered. The suite
 * registers a driver under this driver's name whose policies carry a cluster
 * as above; its ->target_index() does nothing, so that the governor of the
 * policy never touches the cluster the tests work on.
 */

static u8 *cft_live_regs;
static struct apple_cpu_priv *cft_live_priv;
static struct cpufreq_frequency_table cft_live_table[CFT_NR_STATES + 1];
static int cft_live_ret = -ENODEV;

static int cft_live_init(struct cpufreq_policy *policy)
{
	policy->driver_data = cft_live_priv;
	policy->freq_table = cft_live_table;
	policy->cur = cft_live_table[0].frequency;
	return 0;
}

static void cft_live_exit(struct cpufreq_policy *policy)
{
	policy->driver_data = NULL;
}

static int cft_live_target(struct cpufreq_policy *policy, unsigned int index)
{
	return 0;
}

static void (*cft_live_after_fast_switch)(struct cpufreq_policy *policy);

static unsigned int cft_live_fast_switch(struct cpufreq_policy *policy,
					 unsigned int target_freq)
{
	unsigned int freq = apple_soc_cpufreq_fast_switch(policy, target_freq);

	if (cft_live_after_fast_switch) {
		void (*hook)(struct cpufreq_policy *policy) = cft_live_after_fast_switch;

		cft_live_after_fast_switch = NULL;
		hook(policy);
	}
	return freq;
}

static struct cpufreq_driver cft_live_driver = {
	.name		= "apple-cpufreq",
	.flags		= CPUFREQ_HAVE_GOVERNOR_PER_POLICY |
			  CPUFREQ_NEED_UPDATE_LIMITS |
			  CPUFREQ_DRIVER_UPDATES_CUR,
	.verify		= apple_soc_cpufreq_verify_policy,
	.init		= cft_live_init,
	.exit		= cft_live_exit,
	.target_index	= cft_live_target,
	.fast_switch	= cft_live_fast_switch,
};

static int cft_live_suite_init(struct kunit_suite *suite)
{
	cft_live_regs = kzalloc(CFT_REGS_SIZE, GFP_KERNEL);
	cft_live_priv = kzalloc_obj(*cft_live_priv);
	if (!cft_live_regs || !cft_live_priv) {
		cft_live_ret = -ENOMEM;
		return 0;
	}

	memcpy(cft_live_table, cft_table, sizeof(cft_table));
	cft_live_priv->cpu_dev = get_cpu_device(cpumask_first(cpu_online_mask));
	cft_priv_init(cft_live_priv, cft_live_regs, &soc_default_info, 4);

	cft_live_ret = cpufreq_register_driver(&cft_live_driver);
	return 0;
}

static void cft_live_suite_exit(struct kunit_suite *suite)
{
	if (!cft_live_ret)
		cpufreq_unregister_driver(&cft_live_driver);
	cft_live_ret = -ENODEV;
	kfree(cft_live_priv);
	kfree(cft_live_regs);
	cft_live_priv = NULL;
	cft_live_regs = NULL;
}

static int cft_live_test_init(struct kunit *test)
{
	if (cft_live_ret == -EEXIST)
		kunit_skip(test, "a cpufreq driver is already registered");
	KUNIT_ASSERT_EQ(test, cft_live_ret, 0);
	KUNIT_ASSERT_STREQ(test, cft_live_driver.name, apple_soc_cpufreq_driver.name);
	return 0;
}

static void cft_live_test_exit(struct kunit *test)
{
	if (cft_live_ret)
		return;
	cft_live_after_fast_switch = NULL;
	cft_live_priv->info = &soc_default_info;
	cft_live_priv->parked = false;
	cft_live_priv->expected_pstate = 4;
	cft_live_priv->transition_failed = false;
	cft_live_priv->failure_unreported = false;
	cft_set_cmd(cft_live_regs, 4);
	cft_set_status(cft_live_regs, 0);
}

struct cft_get {
	const char *name;
	const struct apple_soc_cpufreq_info *info;
	u32 status;
	u64 cmd;
	unsigned int freq;
};

/*
 * The current state sits in the status register at a place that moved from
 * SoC to SoC; every other bit of the register is set, the target state next
 * to it included. Without a known status layout the last request stands in.
 */
static const struct cft_get cft_gets[] = {
	{ "s5l8960x status bits 5:3", &soc_s5l8960x_info,
	  ~(u32)GENMASK(5, 3) | (4 << 3), ~0ULL, 1200000 },
	{ "t8103 status bits 7:4", &soc_t8103_info,
	  ~(u32)GENMASK(7, 4) | (10 << 4), ~0ULL, 2400000 },
	{ "t8112 status bits 9:5", &soc_t8112_info,
	  ~(u32)GENMASK(9, 5) | (15 << 5), ~0ULL, 3000000 },
	{ "t8112 lowest state", &soc_t8112_info,
	  ~(u32)GENMASK(9, 5) | (1 << 5), ~0ULL, 600000 },
	{ "generic command state", &soc_default_info,
	  ~0U, ~GENMASK_ULL(4, 0) | 7, 1800000 },
	{ "t8132 command state", &soc_t8132_info,
	  0, ~GENMASK_ULL(4, 0) | 10, 2400000 },
	{ "t8140 command state", &soc_t8140_info,
	  ~0U, 15, 3000000 },
	/* States without a frequency-table entry have no frequency. */
	{ "t8103 unknown state", &soc_t8103_info,
	  ~(u32)GENMASK(7, 4) | (5 << 4), 4, 0 },
	{ "t8112 state beyond the table", &soc_t8112_info, ~0U, 4, 0 },
	{ "t8112 state 0", &soc_t8112_info, 0, 4, 0 },
	{ "generic state beyond the table", &soc_default_info, 4 << 4, ~0ULL, 0 },
};

static void cft_get_desc(const struct cft_get *g, char *desc)
{
	strscpy(desc, g->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(cft_get, cft_gets, cft_get_desc);

static void cft_test_get(struct kunit *test)
{
	const struct cft_get *g = test->param_value;

	cft_live_priv->info = g->info;
	cft_set_status(cft_live_regs, g->status);
	cft_set_cmd(cft_live_regs, g->cmd);
	KUNIT_EXPECT_EQ(test,
			apple_soc_cpufreq_get_rate(cpumask_first(cpu_online_mask)),
			g->freq);
}

/*
 * After a deep sleep the efficiency cores of T602x read back P-state 1, which
 * their table leaves out: it is a clone of 2. Performance cores have a real 1.
 */
static void cft_test_t6020_pstate1(struct kunit *test)
{
	struct cpufreq_frequency_table blizzard[] = {
		{ .driver_data = 2, .frequency = 912000 },
		{ .driver_data = 3, .frequency = 1284000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	struct cpufreq_frequency_table avalanche[] = {
		{ .driver_data = 1, .frequency = 702000 },
		{ .driver_data = 2, .frequency = 948000 },
		{ .frequency = CPUFREQ_TABLE_END },
	};
	const struct apple_soc_cpufreq_info *info =
		cft_match("apple,t6020-cluster-cpufreq");

	KUNIT_ASSERT_NOT_NULL(test, info);
	KUNIT_EXPECT_PTR_EQ(test, apple_soc_cpufreq_find_opp(info, blizzard, 1),
			    &blizzard[0]);
	KUNIT_EXPECT_PTR_EQ(test, apple_soc_cpufreq_find_opp(info, avalanche, 1),
			    &avalanche[0]);
	KUNIT_EXPECT_NULL(test, apple_soc_cpufreq_find_opp(info, blizzard, 4));
	/* The plain M2, whose data T602x used before, has no such clone. */
	KUNIT_EXPECT_NULL(test, apple_soc_cpufreq_find_opp(&soc_t8112_info, blizzard, 1));
}

/* A parked cluster reports the request it returns to. */
static void cft_test_get_parked(struct kunit *test)
{
	static const struct apple_soc_cpufreq_info *const park_socs[] = {
		&soc_t6050_info,
		&soc_t8132_info,
		&soc_t8142_info,
	};
	unsigned int cpu = cpumask_first(cpu_online_mask);
	struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
	bool prev_fast_switch;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, policy);
	prev_fast_switch = policy->fast_switch_enabled;
	/* A governor's fast switch would end the park and write a request. */
	scoped_guard(cpufreq_policy_write, policy)
		cpufreq_stop_governor(policy);
	policy->fast_switch_enabled = true;

	cft_live_priv->expected_pstate = 10;
	cft_set_cmd(cft_live_regs, 1);
	for (i = 0; i < ARRAY_SIZE(park_socs); i++) {
		cft_live_priv->info = park_socs[i];
		cft_live_priv->parked = true;
		KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_get_rate(cpu), 2400000);
		cft_live_priv->parked = false;
		KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_get_rate(cpu), 600000);
	}

	policy->fast_switch_enabled = prev_fast_switch;
	scoped_guard(cpufreq_policy_write, policy)
		cpufreq_start_governor(policy);
	cpufreq_cpu_put(policy);
}

/* The thermal driver takes the higher states and gives them back. */
static void cft_test_thermal_owner(struct kunit *test)
{
	struct apple_cpu_priv *priv = cft_live_priv;
	struct cpufreq_policy *policy;
	int ret;

	policy = cpufreq_cpu_get(cpumask_first(cpu_online_mask));
	KUNIT_ASSERT_NOT_NULL(test, policy);
	priv->info = &soc_t8132_info;

	/* A cluster that is not held back has nothing to hand over. */
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, true),
			-ENODEV);
	KUNIT_EXPECT_FALSE(test, priv->thermal_owned);

	/* As apple_soc_cpufreq_init() holds it back. */
	mutex_lock(&apple_soc_thermal_owner_lock);
	ret = freq_qos_add_request(&policy->constraints, &priv->unmanaged_cap,
				   FREQ_QOS_MAX, apple_soc_cpufreq_owner_cap(policy));
	mutex_unlock(&apple_soc_thermal_owner_lock);
	KUNIT_EXPECT_GE(test, ret, 0);
	if (ret < 0)
		goto out;
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX),
			1200000);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, true), 0);
	KUNIT_EXPECT_TRUE(test, priv->thermal_owned);
	KUNIT_EXPECT_GE(test, freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX),
			3000000);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, true), 0);
	KUNIT_EXPECT_TRUE(test, priv->thermal_owned);

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, false), 0);
	KUNIT_EXPECT_FALSE(test, priv->thermal_owned);
	KUNIT_EXPECT_EQ(test, freq_qos_read_value(&policy->constraints, FREQ_QOS_MAX),
			1200000);

	freq_qos_remove_request(&priv->unmanaged_cap);
out:
	priv->thermal_owned = false;
	cpufreq_cpu_put(policy);
}

/*
 * What the cpufreq core does when the last CPU of @policy goes offline: the
 * policy stays and has no CPU. @cpus keeps them for cft_live_online().
 */
static void cft_live_offline(struct cpufreq_policy *policy, struct cpumask *cpus)
{
	guard(cpufreq_policy_write)(policy);
	cpufreq_stop_governor(policy);
	cpumask_copy(cpus, policy->cpus);
	cpumask_clear(policy->cpus);
	apple_soc_cpufreq_offline(policy);
}

static void cft_live_online(struct cpufreq_policy *policy, const struct cpumask *cpus)
{
	guard(cpufreq_policy_write)(policy);
	cpumask_copy(policy->cpus, cpus);
	apple_soc_cpufreq_online(policy);
	cpufreq_start_governor(policy);
	refresh_frequency_limits(policy);
}

/* The governor restarts on system resume without a new cpufreq_init_policy(). */
static void cft_run_resume_qos(struct kunit *test, bool rolled_back)
{
	unsigned int cpu = cpumask_first(cpu_online_mask);
	struct apple_fast_die fd = {
		.report = of_root,
		.limit = 3000000,
		.fallback = 1200000,
		.effort = -1,
		.stopping = true, /* No polling during this test. */
		.suspended = !rolled_back,
	};
	struct cpufreq_policy *policy __free(put_cpufreq_policy) = cpufreq_cpu_get(cpu);

	KUNIT_ASSERT_NOT_NULL(test, policy);
	KUNIT_ASSERT_NOT_NULL(test, fd.report);
	fd.policy = policy;
	spin_lock_init(&fd.lock);
	kunit_activate_static_stub(test, apple_fast_die_read, cft_stub_fast_die_read);
	cft_effort = -EAGAIN;
	KUNIT_ASSERT_GE(test, freq_qos_add_request(&policy->constraints, &fd.req,
						  FREQ_QOS_MAX, fd.limit), 0);
	INIT_WORK_ONSTACK(&fd.work, apple_fast_die_work);
	hrtimer_setup_on_stack(&fd.poll, apple_fast_die_poll, CLOCK_MONOTONIC,
			       HRTIMER_MODE_REL_SOFT);
	disable_work_sync(&policy->update);
	cft_live_priv->fast_die = &fd;
	policy->suspended = true;
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_resume(policy), 0);
	KUNIT_EXPECT_EQ(test, policy->max, fd.fallback);
	policy->suspended = false;
	cft_live_priv->fast_die = NULL;
	cancel_work_sync(&fd.work);
	destroy_work_on_stack(&fd.work);
	destroy_hrtimer_on_stack(&fd.poll);
	enable_work(&policy->update);
	freq_qos_remove_request(&fd.req);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
}

static void cft_test_resume_qos(struct kunit *test)
{
	cft_run_resume_qos(test, false);
}

static void cft_test_resume_after_rollback(struct kunit *test)
{
	/* Failed driver suspend already restarted the sampler before sleep. */
	cft_run_resume_qos(test, true);
}

/* A cooling request made with no online CPUs must bind on return. */
static void cft_test_cooling_offline(struct kunit *test)
{
	unsigned int cpu = cpumask_first(cpu_online_mask);
	struct thermal_cooling_device *cdev;
	struct cpufreq_policy *policy;
	struct cpumask cpus;
	int ret;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_THERMAL))
		kunit_skip(test, "requires CPU frequency cooling");

	policy = cpufreq_cpu_get(cpu);
	KUNIT_ASSERT_NOT_NULL(test, policy);
	cdev = cpufreq_cooling_register(policy);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, cdev);
	if (IS_ERR_OR_NULL(cdev))
		goto out;

	cft_live_offline(policy, &cpus);
	ret = cdev->ops->set_cur_state(cdev, 2);
	cft_live_online(policy, &cpus);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, policy->max, cft_live_table[2].frequency);

	cpufreq_cooling_unregister(cdev);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, policy->cpuinfo.max_freq);
out:
	cpufreq_cpu_put(policy);
}

/*
 * The ownership of a T8152 cluster outlasts a time with all its CPUs offline.
 * If the thermal driver gives it back in that time, the cluster is held back
 * when it comes online.
 */
static void cft_test_thermal_owner_offline(struct kunit *test)
{
	const struct apple_soc_cpufreq_info *info = cft_match("apple,t8152-cluster-cpufreq");
	unsigned int cpu = cpumask_first(cpu_online_mask);
	struct apple_cpu_priv *priv = cft_live_priv;
	struct cpufreq_policy *policy;
	struct cpumask cpus;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, info);
	KUNIT_ASSERT_TRUE(test, info->needs_thermal_owner);
	policy = cpufreq_cpu_get(cpu);
	KUNIT_ASSERT_NOT_NULL(test, policy);
	priv->info = info;

	/* As apple_soc_cpufreq_init() holds it back. */
	mutex_lock(&apple_soc_thermal_owner_lock);
	ret = freq_qos_add_request(&policy->constraints, &priv->unmanaged_cap,
				   FREQ_QOS_MAX, apple_soc_cpufreq_owner_cap(policy));
	mutex_unlock(&apple_soc_thermal_owner_lock);
	KUNIT_EXPECT_GE(test, ret, 0);
	if (ret < 0)
		goto out;

	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, true), 0);
	cft_live_offline(policy, &cpus);
	cft_live_online(policy, &cpus);
	KUNIT_EXPECT_TRUE(test, priv->thermal_owned);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);

	/* macsmc-hwmon looks the policy up by CPU: only the second way finds it. */
	cft_live_offline(policy, &cpus);
	KUNIT_EXPECT_NULL(test, cpufreq_cpu_get_raw(cpu));
	KUNIT_EXPECT_PTR_EQ(test, cpufreq_cpu_policy(cpu), policy);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_set_thermal_owner(policy, false), 0);
	cft_live_online(policy, &cpus);
	KUNIT_EXPECT_FALSE(test, priv->thermal_owned);
	KUNIT_EXPECT_EQ(test, policy->max, 600000U);

	freq_qos_remove_request(&priv->unmanaged_cap);
	flush_work(&policy->update);
out:
	priv->thermal_owned = false;
	cpufreq_cpu_put(policy);
}

struct cft_cap_lift_ctx {
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv;
	bool gov_stopped;
};

static void cft_cap_lift_cleanup(void *data)
{
	struct cft_cap_lift_ctx *ctx = data;
	struct cpufreq_policy *policy = ctx->policy;
	struct apple_cpu_priv *priv = ctx->priv;

	hrtimer_cancel(&priv->verify_timer);
	scoped_guard(cpufreq_policy_write, policy) {
		policy->suspend_freq = 0;
		policy->fast_switch_enabled = false;
		priv->policy = NULL;
		priv->policy_bounds_valid = false;
		priv->waited = true;
		if (ctx->gov_stopped)
			cpufreq_start_governor(policy);
	}
	cpufreq_cpu_put(policy);
}

static void cft_remove_qos_req(void *data)
{
	struct freq_qos_request *req = data;

	if (freq_qos_request_active(req))
		freq_qos_remove_request(req);
}

static struct cpufreq_policy *cft_live_policy_setup(struct kunit *test)
{
	unsigned int cpu = cpumask_first(cpu_online_mask);
	struct cpufreq_policy *policy = cpufreq_cpu_get(cpu);
	struct apple_cpu_priv *priv = cft_live_priv;
	struct cft_cap_lift_ctx *ctx;

	KUNIT_ASSERT_NOT_NULL(test, policy);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx) {
		cpufreq_cpu_put(policy);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate test context");
	}
	ctx->policy = policy;
	ctx->priv = priv;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cft_cap_lift_cleanup,
						  ctx),
			0);
	/*
	 * Stop the live governor before enabling fast_switch_enabled on the
	 * shared policy so scheduler utilization callbacks cannot race this
	 * test over cft_live_regs or priv state.
	 */
	scoped_guard(cpufreq_policy_write, policy) {
		cpufreq_stop_governor(policy);
		ctx->gov_stopped = true;
	}
	return policy;
}

static void cft_live_add_qos(struct kunit *test, struct cpufreq_policy *policy,
			     struct freq_qos_request **req_out,
			     enum freq_qos_req_type type, s32 value)
{
	struct freq_qos_request *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_ASSERT_GE(test, freq_qos_add_request(&policy->constraints, req,
						   type, value),
			0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, cft_remove_qos_req, req),
			0);
	*req_out = req;
}

static void cft_live_reset_t6050(struct cpufreq_policy *policy)
{
	struct apple_cpu_priv *priv = cft_live_priv;
	unsigned long max_freq = arch_scale_freq_ref(policy->cpu) ?:
				 policy->cpuinfo.max_freq;

	cft_use_long_timeout(priv);
	priv->verify_deadline = 0;
	priv->policy = policy;
	priv->policy_bounds_valid = false;
	priv->cap_pstate = soc_t6050_info.max_pstate;
	priv->expected_pstate = 1;
	priv->pending_pstate = -1;
	priv->transition_failed = false;
	priv->failure_unreported = false;
	priv->waited = true;
	cft_set_cmd(cft_live_regs, 1);

	policy->min = cft_live_table[0].frequency;
	policy->max = cft_live_table[CFT_NR_STATES - 1].frequency;
	policy->cur = cft_live_table[0].frequency;
	cpufreq_stats_record_transition(policy, policy->cur);
	if (max_freq && cpumask_available(policy->related_cpus) &&
	    !cpumask_empty(policy->related_cpus))
		arch_set_freq_scale(policy->related_cpus, policy->cur, max_freq);
	policy->fast_switch_enabled = true;
}

/*
 * A QoS ceiling drop below a high accepted P-state must clamp immediately when
 * the policy worker runs, even with no pending request and no scheduler
 * utilization callback.
 */
static void cft_test_verify_policy_ceiling_drop(struct kunit *test)
{
	struct cpufreq_policy *policy = cft_live_policy_setup(test);
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	unsigned int freq;

	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 15U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	cft_set_cmd(cft_live_regs, 15);

	/* Lower the QoS ceiling and flush policy->update without any fast_switch(). */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1200000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 1200000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);

	/* Dropping the ceiling to 0 clamps the accepted P-state to the lowest OPP. */
	cft_set_cmd(cft_live_regs, 4);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 0), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 600000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 1ULL);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, policy->cur, 600000U);

	/* Lifting the ceiling again leaves the cluster until the governor requests higher. */
	cft_set_cmd(cft_live_regs, 1);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 1ULL);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
}

static void cft_test_verify_policy_cap_lift(struct kunit *test)
{
	struct cpufreq_policy *policy = cft_live_policy_setup(test);
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *thermal_req, *user_req, *min_req;
	unsigned long flags;
	unsigned int freq;
	int moved;

	KUNIT_EXPECT_TRUE(test,
			  apple_soc_cpufreq_driver.flags & CPUFREQ_NEED_UPDATE_LIMITS);
	cft_live_add_qos(test, policy, &thermal_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	/* Schedutil asks for 3 GHz (pstate 15) through the core fast-switch wrapper. */
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 15ULL);

	/*
	 * Fast-die drops to 1.2 GHz while a separate userspace ceiling stays at
	 * 1.8 GHz. Before policy->update runs, policy->max still reads 3 GHz:
	 * a core fast-switch for 3 GHz is clamped to 1.2 GHz by the live QoS
	 * aggregate while asked_pstate stays at 15.
	 */
	scoped_guard(cpufreq_policy_write, policy) {
		KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1800000), 0);
		KUNIT_ASSERT_GE(test, freq_qos_update_request(thermal_req, 1200000), 0);
		KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
		local_irq_save(flags);
		moved = apple_soc_cpufreq_lazy_cap(priv, 4, 1200000);
		hrtimer_cancel(&priv->verify_timer);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, moved, 4);
		KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);

		freq = cpufreq_driver_fast_switch(policy, 3000000);
		hrtimer_cancel(&priv->verify_timer);
		KUNIT_EXPECT_EQ(test, freq, 1200000U);
		KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
		KUNIT_EXPECT_EQ(test, priv->asked_pstate, 15U);
	}
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 1200000U);

	/*
	 * On a tickless cluster where no fast_switch() ran after policy->max
	 * reconciled, lifting the thermal cap restores immediately to the
	 * 1.8 GHz userspace ceiling (pstate 7) once the QoS request lifts,
	 * even while policy->max still reads 1.2 GHz.
	 */
	scoped_guard(cpufreq_policy_write, policy) {
		KUNIT_ASSERT_GE(test, freq_qos_update_request(thermal_req, 3000000), 0);
		KUNIT_EXPECT_EQ(test, policy->max, 1200000U);
		local_irq_save(flags);
		moved = apple_soc_cpufreq_lazy_cap(priv, 15, 3000000);
		hrtimer_cancel(&priv->verify_timer);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, moved, 7);
		KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 7ULL);
		KUNIT_EXPECT_EQ(test, policy->cur, 1800000U);
	}
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 1800000U);

	/*
	 * Once policy->max has reconciled to 1.2 GHz, a core fast-switch for
	 * 3 GHz passes 1.2 GHz to the driver and overwrites asked_pstate to 4,
	 * so lifting the thermal cap stays at 1.2 GHz until schedutil runs
	 * after policy->update reconciles policy->max back to 1.8 GHz.
	 */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 15U);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1800000), 0);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(thermal_req, 1200000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 1200000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);

	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, priv->asked_pstate, 4U);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(thermal_req, 3000000), 0);
	local_irq_save(flags);
	moved = apple_soc_cpufreq_lazy_cap(priv, 15, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 1800000U);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1800000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 7ULL);

	/*
	 * Maximum-first OPP resolution: QoS min=max=1.5 GHz resolves max down
	 * to 1.2 GHz (pstate 4) instead of promoting 1.2 GHz up to 1.8 GHz,
	 * and a ceiling below the lowest OPP clamps to the lowest OPP (600 MHz).
	 */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1500000), 0);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(min_req, 1500000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	raw_spin_lock_irqsave(&priv->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_clamp_pstate(priv, 4), 4U);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_clamp_pstate(priv, 15), 4U);
	raw_spin_unlock_irqrestore(&priv->lock, flags);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(min_req, 600000), 0);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 400000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	raw_spin_lock_irqsave(&priv->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_clamp_pstate(priv, 15), 1U);
	raw_spin_unlock_irqrestore(&priv->lock, flags);

	/* Lifting the userspace ceiling restores full 3 GHz on the next fast-switch. */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 15ULL);

	/*
	 * Dropping the QoS ceiling to 0 (as store_scaling_max_freq("0") does)
	 * must clamp a queued pending fast request to the lowest valid OPP and
	 * publish policy->cur when the verify timer replays it, so policy->cur
	 * is already 600 MHz after policy->update runs with no further
	 * fast_switch().
	 */
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	priv->expected_pstate = 4;
	policy->cur = 1200000;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);

	scoped_guard(cpufreq_policy_write, policy) {
		KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 0), 0);
		KUNIT_EXPECT_EQ(test, policy->max, 3000000U);
		cft_set_cmd(cft_live_regs, 4);
		local_irq_save(flags);
		KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
				HRTIMER_NORESTART);
		hrtimer_cancel(&priv->verify_timer);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
		KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
		KUNIT_EXPECT_EQ(test,
				FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)),
				1ULL);
		KUNIT_EXPECT_EQ(test, policy->cur, 600000U);
	}
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 600000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 600000U);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);

	/* Same replay when hardware was already at P-state 1: cur must still drop. */
	cft_set_cmd(cft_live_regs, 1 | APPLE_DVFS_CMD_BUSY);
	priv->expected_pstate = 1;
	policy->cur = 600000;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);

	scoped_guard(cpufreq_policy_write, policy) {
		KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 0), 0);
		cft_set_cmd(cft_live_regs, 1);
		local_irq_save(flags);
		KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
				HRTIMER_NORESTART);
		hrtimer_cancel(&priv->verify_timer);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
		KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
		KUNIT_EXPECT_EQ(test, policy->cur, 600000U);
	}
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->max, 600000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 600000U);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	KUNIT_EXPECT_EQ(test, policy->max, 3000000U);

	/*
	 * Suspend must enforce the live ceiling even when suspend_freq is set
	 * and policy->min is still stale at 3 GHz.
	 */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(thermal_req, 1200000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	policy->min = 3000000;
	policy->suspend_freq = 3000000;
	priv->pending_pstate = 15;
	priv->cap_pstate = 4;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(policy), 0);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
}

static struct {
	struct kunit *test;
	struct freq_qos_request *user_req;
} cft_race_ctx;

static void cft_race_verify_after_unlock(struct cpufreq_policy *policy)
{
	struct apple_cpu_priv *priv = policy->driver_data;

	KUNIT_EXPECT_EQ(cft_race_ctx.test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(cft_race_ctx.test, priv->expected_pstate, 15U);
	cft_set_cmd(cft_live_regs, 15);
	KUNIT_ASSERT_GE(cft_race_ctx.test,
			freq_qos_update_request(cft_race_ctx.user_req, 1200000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(cft_race_ctx.test, policy->cur, 1200000U);
}

static void cft_race_cap_after_unlock(struct cpufreq_policy *policy)
{
	struct apple_cpu_priv *priv = policy->driver_data;
	unsigned long flags;
	int moved;

	KUNIT_EXPECT_EQ(cft_race_ctx.test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(cft_race_ctx.test, priv->expected_pstate, 15U);
	cft_set_cmd(cft_live_regs, 15);
	local_irq_save(flags);
	moved = apple_soc_cpufreq_lazy_cap(priv, 4, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(cft_race_ctx.test, moved, 4);
	KUNIT_EXPECT_EQ(cft_race_ctx.test, policy->cur, 1200000U);
}

/*
 * Reconciliation (from policy->update or lazy_cap) running after ->fast_switch()
 * drops priv->lock and before cpufreq_driver_fast_switch() finishes must not
 * have its lower policy->cur overwritten by the stale fast-switch return value.
 */
static void cft_test_fast_switch_reconcile_race(struct kunit *test)
{
	struct cpufreq_policy *policy = cft_live_policy_setup(test);
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	unsigned int freq;

	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	cft_race_ctx.test = test;
	cft_race_ctx.user_req = user_req;
	cft_live_after_fast_switch = cft_race_verify_after_unlock;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->max, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	cft_set_cmd(cft_live_regs, 4);
	cft_live_after_fast_switch = cft_race_cap_after_unlock;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 4ULL);
}

static void cft_read_stats_attr(struct kunit *test, struct cpufreq_policy *policy,
				const char *name, char *buf)
{
	struct kernfs_node *stats_kn, *attr_kn;
	ssize_t len;

	stats_kn = kernfs_find_and_get(policy->kobj.sd, "stats");
	KUNIT_ASSERT_NOT_NULL(test, stats_kn);
	attr_kn = kernfs_find_and_get(stats_kn, name);
	kernfs_put(stats_kn);
	KUNIT_ASSERT_NOT_NULL(test, attr_kn);
	KUNIT_ASSERT_NOT_NULL(test, policy->kobj.ktype);
	KUNIT_ASSERT_NOT_NULL(test, policy->kobj.ktype->sysfs_ops);
	KUNIT_ASSERT_NOT_NULL(test, policy->kobj.ktype->sysfs_ops->show);

	len = policy->kobj.ktype->sysfs_ops->show(&policy->kobj, attr_kn->priv, buf);
	kernfs_put(attr_kn);
	KUNIT_ASSERT_GT(test, len, 0);
}

static unsigned int cft_stats_total_trans(struct kunit *test,
					  struct cpufreq_policy *policy)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	unsigned int total;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	cft_read_stats_attr(test, policy, "total_trans", buf);
	ret = kstrtouint(strim(buf), 10, &total);
	KUNIT_ASSERT_EQ(test, ret, 0);
	return total;
}

static unsigned int cft_stats_trans_count(struct kunit *test,
					  struct cpufreq_policy *policy,
					  unsigned int from_freq,
					  unsigned int to_freq)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	char *p, *line;
	int to_col = -1;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	cft_read_stats_attr(test, policy, "trans_table", buf);

	p = buf;
	while ((line = strsep(&p, "\n")) != NULL) {
		char *colon = strchr(line, ':');
		char *s;
		unsigned int row_freq;
		int col = 0;

		if (!colon)
			continue;
		*colon = '\0';
		s = skip_spaces(line);
		if (!*s) {
			s = colon + 1;
			while (*(s = skip_spaces(s))) {
				char *tok = strsep(&s, " ");
				unsigned int col_freq;
				int ret;

				ret = kstrtouint(tok, 10, &col_freq);
				KUNIT_ASSERT_EQ(test, ret, 0);
				if (col_freq == to_freq)
					to_col = col;
				col++;
				if (!s)
					break;
			}
			continue;
		}

		if (kstrtouint(strim(s), 10, &row_freq) || row_freq != from_freq)
			continue;

		KUNIT_ASSERT_GE(test, to_col, 0);
		s = colon + 1;
		while (*(s = skip_spaces(s))) {
			char *tok = strsep(&s, " ");
			unsigned int count;
			int ret;

			ret = kstrtouint(tok, 10, &count);
			KUNIT_ASSERT_EQ(test, ret, 0);
			if (col == to_col)
				return count;
			col++;
			if (!s)
				break;
		}
		KUNIT_FAIL(test, "missing column %d for %u->%u", to_col,
			   from_freq, to_freq);
		return 0;
	}

	KUNIT_FAIL(test, "missing row %u in trans_table", from_freq);
	return 0;
}

static u64 cft_stats_time_in_state(struct kunit *test,
				   struct cpufreq_policy *policy,
				   unsigned int freq)
{
	char *buf = kunit_kzalloc(test, PAGE_SIZE, GFP_KERNEL);
	char *p, *line;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	cft_read_stats_attr(test, policy, "time_in_state", buf);

	p = buf;
	while ((line = strsep(&p, "\n")) != NULL) {
		unsigned int row_freq;
		u64 ticks;

		if (!*line)
			continue;
		if (sscanf(line, "%u %llu", &row_freq, &ticks) == 2 &&
		    row_freq == freq)
			return ticks;
	}

	KUNIT_FAIL(test, "missing %u in time_in_state", freq);
	return 0;
}

/*
 * Sleeps for more than two of the 10 ms ticks of time_in_state, on the clock
 * that counts them: jiffies catch up in one go after a stall, and msleep()
 * then returns early.
 */
static void cft_stats_sleep(void)
{
	u64 start = local_clock();

	do {
		msleep(25);
	} while (local_clock() - start < 25 * NSEC_PER_MSEC);
}

static void cft_expect_freq_scale(struct kunit *test,
				  struct cpufreq_policy *policy,
				  unsigned int freq)
{
#ifdef arch_scale_freq_capacity
	unsigned long max_freq = arch_scale_freq_ref(policy->cpu) ?:
				 policy->cpuinfo.max_freq;

	if (max_freq)
		KUNIT_EXPECT_EQ(test,
				arch_scale_freq_capacity(policy->cpu),
				((unsigned long)freq << SCHED_CAPACITY_SHIFT) /
				max_freq);
#endif
}

/*
 * Standalone QoS clamps, pending-request replays, and lazy_cap() updates must
 * record cpufreq_stats transitions, residency, and frequency-invariance scale
 * immediately, and an older fast_switch() completing after a concurrent clamp
 * must not overwrite stats or scheduler freq scale.
 */
static void cft_test_stats_clamp_and_race(struct kunit *test)
{
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	unsigned int total, c_600_3000, c_3000_1200, c_1200_3000, c_1200_600;
	unsigned int c_3000_600;
	unsigned long flags;
	unsigned int freq;
	u64 t3000_before, t3000_after, t1200_before, t1200_after;
	int moved;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_STAT))
		kunit_skip(test, "CONFIG_CPU_FREQ_STAT is disabled");

	policy = cft_live_policy_setup(test);
	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	/* Standalone QoS ceiling drop (3 GHz -> 1.2 GHz) updates stats and residency. */
	total = cft_stats_total_trans(test, policy);
	c_600_3000 = cft_stats_trans_count(test, policy, 600000, 3000000);
	c_3000_1200 = cft_stats_trans_count(test, policy, 3000000, 1200000);

	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	cft_expect_freq_scale(test, policy, 3000000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 600000, 3000000),
			c_600_3000 + 1);
	cft_set_cmd(cft_live_regs, 15);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1200000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 2);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 1200000),
			c_3000_1200 + 1);

	t3000_before = cft_stats_time_in_state(test, policy, 3000000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	cft_stats_sleep();
	t3000_after = cft_stats_time_in_state(test, policy, 3000000);
	t1200_after = cft_stats_time_in_state(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, t3000_after, t3000_before);
	KUNIT_EXPECT_GT(test, t1200_after, t1200_before);

	/*
	 * Busy request defers stats until hardware accepts the clamped replay:
	 * queueing 3 GHz behind busy 1.2 GHz leaves stats on 1.2 GHz, and
	 * clamped replay to 600 MHz records 1.2 GHz -> 600 MHz.
	 */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	priv->expected_pstate = 4;
	total = cft_stats_total_trans(test, policy);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);
	c_1200_600 = cft_stats_trans_count(test, policy, 1200000, 600000);
	c_3000_600 = cft_stats_trans_count(test, policy, 3000000, 600000);

	freq = cpufreq_driver_fast_switch(policy, 3000000);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);

	scoped_guard(cpufreq_policy_write, policy) {
		KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 0), 0);
		cft_set_cmd(cft_live_regs, 4);
		local_irq_save(flags);
		KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
				HRTIMER_NORESTART);
		hrtimer_cancel(&priv->verify_timer);
		local_irq_restore(flags);
		KUNIT_EXPECT_EQ(test, policy->cur, 600000U);
		cft_expect_freq_scale(test, policy, 600000);
	}
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 600000),
			c_1200_600 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 600000),
			c_3000_600);

	/* Standalone lazy_cap() clamp (3 GHz -> 1.2 GHz) records transition. */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	cft_set_cmd(cft_live_regs, 15);
	total = cft_stats_total_trans(test, policy);
	c_3000_1200 = cft_stats_trans_count(test, policy, 3000000, 1200000);

	local_irq_save(flags);
	moved = apple_soc_cpufreq_lazy_cap(priv, 4, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, moved, 4);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 1200000),
			c_3000_1200 + 1);
	priv->cap_pstate = soc_t6050_info.max_pstate;

	/*
	 * Concurrent policy->update or lazy_cap() clamp after priv->lock unlock
	 * must not have its stats overwritten by the older fast_switch().
	 */
	freq = cpufreq_driver_fast_switch(policy, 600000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 600000U);
	cft_set_cmd(cft_live_regs, 1);

	total = cft_stats_total_trans(test, policy);
	c_600_3000 = cft_stats_trans_count(test, policy, 600000, 3000000);
	c_3000_1200 = cft_stats_trans_count(test, policy, 3000000, 1200000);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);

	cft_race_ctx.test = test;
	cft_race_ctx.user_req = user_req;
	cft_live_after_fast_switch = cft_race_verify_after_unlock;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 2);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 600000, 3000000),
			c_600_3000 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 1200000),
			c_3000_1200 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);

	t3000_before = cft_stats_time_in_state(test, policy, 3000000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 3000000),
			t3000_before);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	freq = cpufreq_driver_fast_switch(policy, 600000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 600000U);
	cft_set_cmd(cft_live_regs, 1);

	total = cft_stats_total_trans(test, policy);
	c_600_3000 = cft_stats_trans_count(test, policy, 600000, 3000000);
	c_3000_1200 = cft_stats_trans_count(test, policy, 3000000, 1200000);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);

	cft_live_after_fast_switch = cft_race_cap_after_unlock;
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 2);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 600000, 3000000),
			c_600_3000 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 1200000),
			c_3000_1200 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);
}

/*
 * Busy DVFS during fast_switch(), policy->update, or lazy_cap() must not
 * record cpufreq_stats until hardware accepts the P-state; if busy persists
 * past the verify deadline and drops the pending request, stats must remain on
 * the frequency hardware actually entered.
 */
static void cft_test_stats_busy_then_discard(struct kunit *test)
{
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	unsigned int total, c_1200_3000, c_1200_1800, c_1200_600;
	u64 t1200_before, t1800_before, t3000_before, t600_before;
	unsigned long flags;
	unsigned int freq;
	int moved;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_STAT))
		kunit_skip(test, "CONFIG_CPU_FREQ_STAT is disabled");

	policy = cft_live_policy_setup(test);
	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	/* Put hardware cleanly at 1.2 GHz (pstate 4). */
	freq = cpufreq_driver_fast_switch(policy, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	cft_set_cmd(cft_live_regs, 4);

	/*
	 * Busy during fast_switch() and policy->update clamp, then deadline
	 * expiry drops the queued request: stats stay on 1.2 GHz.
	 */
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	total = cft_stats_total_trans(test, policy);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);
	c_1200_1800 = cft_stats_trans_count(test, policy, 1200000, 1800000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	t1800_before = cft_stats_time_in_state(test, policy, 1800000);
	t3000_before = cft_stats_time_in_state(test, policy, 3000000);

	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);

	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1800000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 7);
	KUNIT_EXPECT_EQ(test, policy->cur, 1800000U);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 1800000),
			c_1200_1800);

	priv->verify_deadline = ktime_sub_us(ktime_get(), 1);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
			HRTIMER_NORESTART);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);

	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 1800000),
			c_1200_1800);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 1800000),
			t1800_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 3000000),
			t3000_before);

	/*
	 * Busy during lazy_cap(), then deadline expiry drops the pending cap:
	 * stats also stay on 1.2 GHz and never charge 600 MHz.
	 */
	cft_live_reset_t6050(policy);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	freq = cpufreq_driver_fast_switch(policy, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);

	total = cft_stats_total_trans(test, policy);
	c_1200_600 = cft_stats_trans_count(test, policy, 1200000, 600000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	t600_before = cft_stats_time_in_state(test, policy, 600000);

	local_irq_save(flags);
	moved = apple_soc_cpufreq_lazy_cap(priv, 1, 600000);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, moved, 1);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 1);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 600000),
			c_1200_600);

	priv->verify_deadline = ktime_sub_us(ktime_get(), 1);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
			HRTIMER_NORESTART);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);

	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 600000),
			c_1200_600);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 600000),
			t600_before);

	/*
	 * When DVFS clears BUSY and the timer replay writes 3 GHz, stats
	 * record 1.2 GHz -> 3 GHz and start charging 3 GHz residency then.
	 */
	cft_live_reset_t6050(policy);
	freq = cpufreq_driver_fast_switch(policy, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);

	total = cft_stats_total_trans(test, policy);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);

	cft_set_cmd(cft_live_regs, 4);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
			HRTIMER_NORESTART);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 15U);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000 + 1);

	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	t3000_before = cft_stats_time_in_state(test, policy, 3000000);
	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 3000000),
			t3000_before);
	cft_expect_freq_scale(test, policy, 3000000);
}

struct cft_freq_trace {
	unsigned int cpu;
	unsigned int count;
	unsigned int last_freq;
};

static void cft_trace_cpu_freq(void *data, unsigned int freq,
			       unsigned int cpu_id)
{
	struct cft_freq_trace *t = data;

	if (cpu_id != t->cpu)
		return;
	t->last_freq = freq;
	t->count++;
}

static void cft_unregister_freq_trace(void *data)
{
	unregister_trace_cpu_frequency(cft_trace_cpu_freq, data);
	tracepoint_synchronize_unregister();
}

/*
 * Queueing a fast-switch request behind BUSY and then hitting a failed suspend
 * toward suspend_freq must restore policy->cur to the accepted hardware state
 * and keep cpufreq_stats residency/transitions, FIE scale, and trace events
 * strictly on that state; a subsequent successful suspend must update
 * policy->cur, stats, FIE scale, and emit power:cpu_frequency once.
 */
static void cft_test_stats_busy_suspend_fail(struct kunit *test)
{
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	struct cft_freq_trace *trace_ctx;
	unsigned int total, c_1200_3000, c_1200_600, c_600_3000, c_600_1200;
	unsigned int c_3000_600;
	u64 t1200_before, t3000_before, t600_before;
	unsigned int freq;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_STAT))
		kunit_skip(test, "CONFIG_CPU_FREQ_STAT is disabled");

	policy = cft_live_policy_setup(test);
	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);
	cft_live_reset_t6050(policy);

	trace_ctx = kunit_kzalloc(test, sizeof(*trace_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace_ctx);
	if (IS_ENABLED(CONFIG_TRACEPOINTS)) {
		trace_ctx->cpu = policy->cpu;
		KUNIT_ASSERT_EQ(test,
				register_trace_cpu_frequency(cft_trace_cpu_freq,
							     trace_ctx),
				0);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test,
							  cft_unregister_freq_trace,
							  trace_ctx),
				0);
	}

	/* Put hardware cleanly at 1.2 GHz (pstate 4). */
	freq = cpufreq_driver_fast_switch(policy, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	cft_set_cmd(cft_live_regs, 4);

	total = cft_stats_total_trans(test, policy);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);
	c_1200_600 = cft_stats_trans_count(test, policy, 1200000, 600000);
	c_600_3000 = cft_stats_trans_count(test, policy, 600000, 3000000);
	c_600_1200 = cft_stats_trans_count(test, policy, 600000, 1200000);
	c_3000_600 = cft_stats_trans_count(test, policy, 3000000, 600000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	t3000_before = cft_stats_time_in_state(test, policy, 3000000);
	t600_before = cft_stats_time_in_state(test, policy, 600000);

	/* Queue 3 GHz behind BUSY; policy->cur is optimistic while stats stay at 1.2 GHz. */
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	cft_expect_freq_scale(test, policy, 1200000);

	/*
	 * Suspend toward 600 MHz while BUSY persists: suspend fails without
	 * charging 3 GHz or 600 MHz or emitting power:cpu_frequency.
	 */
	trace_ctx->count = 0;
	trace_ctx->last_freq = 0;
	policy->suspend_freq = 600000;
	cft_long_info.transition_timeout_us = soc_t6050_info.transition_timeout_us;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(policy), -EIO);
	cft_long_info.transition_timeout_us = 60 * USEC_PER_SEC;
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	if (IS_ENABLED(CONFIG_TRACEPOINTS))
		KUNIT_EXPECT_EQ(test, trace_ctx->count, 0U);

	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 600000),
			c_1200_600);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 600000, 3000000),
			c_600_3000);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 600000, 1200000),
			c_600_1200);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 600000),
			c_3000_600);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 3000000),
			t3000_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 600000),
			t600_before);

	/*
	 * When DVFS clears BUSY before suspend runs, suspend drops the queued
	 * 3 GHz request and transitions directly from 1.2 GHz to 600 MHz,
	 * emitting power:cpu_frequency once.
	 */
	priv->transition_failed = false;
	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);

	trace_ctx->count = 0;
	trace_ctx->last_freq = 0;
	cft_set_cmd(cft_live_regs, 4);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(policy), 0);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_DVFS_CMD_PS1, cft_cmd(cft_live_regs)), 1ULL);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 1U);
	KUNIT_EXPECT_EQ(test, policy->cur, 600000U);
	cft_expect_freq_scale(test, policy, 600000);
	if (IS_ENABLED(CONFIG_TRACEPOINTS)) {
		KUNIT_EXPECT_EQ(test, trace_ctx->count, 1U);
		KUNIT_EXPECT_EQ(test, trace_ctx->last_freq, 600000U);
	}
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 600000),
			c_1200_600 + 1);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 3000000, 600000),
			c_3000_600);

	/* Suspending at the already-settled frequency emits no extra trace or transition. */
	trace_ctx->count = 0;
	trace_ctx->last_freq = 0;
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_suspend(policy), 0);
	if (IS_ENABLED(CONFIG_TRACEPOINTS))
		KUNIT_EXPECT_EQ(test, trace_ctx->count, 0U);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total + 1);
}

static void cft_live_queue_3g_at_1200(struct kunit *test,
				      struct cpufreq_policy *policy)
{
	struct apple_cpu_priv *priv = cft_live_priv;
	unsigned int freq;

	cft_live_reset_t6050(policy);
	freq = cpufreq_driver_fast_switch(policy, 1200000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 1200000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);

	cft_set_cmd(cft_live_regs, 4 | APPLE_DVFS_CMD_BUSY);
	freq = cpufreq_driver_fast_switch(policy, 3000000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 3000000U);
	KUNIT_EXPECT_EQ(test, policy->cur, 3000000U);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, 15);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
}

/*
 * Queueing a fast-switch request behind BUSY and then hitting an idle register
 * with an unexpected P-state on fast_switch(), lazy_cap(), policy->update, or
 * timer replay must restore policy->cur to expected_pstate and keep
 * cpufreq_stats and scheduler freq_scale strictly on that accepted state.
 */
static void cft_test_stats_idle_mismatch_discard(struct kunit *test)
{
	struct cpufreq_policy *policy;
	struct apple_cpu_priv *priv = cft_live_priv;
	struct freq_qos_request *user_req, *min_req;
	unsigned int total, c_1200_3000, c_1200_1800;
	u64 t1200_before, t1800_before, t3000_before;
	unsigned long flags;
	unsigned int freq;
	int moved;

	if (!IS_ENABLED(CONFIG_CPU_FREQ_STAT))
		kunit_skip(test, "CONFIG_CPU_FREQ_STAT is disabled");

	policy = cft_live_policy_setup(test);
	cft_live_add_qos(test, policy, &user_req, FREQ_QOS_MAX, 3000000);
	cft_live_add_qos(test, policy, &min_req, FREQ_QOS_MIN, 600000);
	flush_work(&policy->update);

	/* 1. Idle mismatch on follow-up fast_switch() after queueing 3 GHz. */
	cft_live_queue_3g_at_1200(test, policy);
	total = cft_stats_total_trans(test, policy);
	c_1200_3000 = cft_stats_trans_count(test, policy, 1200000, 3000000);
	c_1200_1800 = cft_stats_trans_count(test, policy, 1200000, 1800000);
	t1200_before = cft_stats_time_in_state(test, policy, 1200000);
	t1800_before = cft_stats_time_in_state(test, policy, 1800000);
	t3000_before = cft_stats_time_in_state(test, policy, 3000000);

	cft_set_cmd(cft_live_regs, 9);
	freq = cpufreq_driver_fast_switch(policy, 1800000);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_EQ(test, freq, 0U);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);

	cft_stats_sleep();
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 3000000),
			c_1200_3000);
	KUNIT_EXPECT_EQ(test, cft_stats_trans_count(test, policy, 1200000, 1800000),
			c_1200_1800);
	KUNIT_EXPECT_GT(test, cft_stats_time_in_state(test, policy, 1200000),
			t1200_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 1800000),
			t1800_before);
	KUNIT_EXPECT_EQ(test, cft_stats_time_in_state(test, policy, 3000000),
			t3000_before);

	/* 2. Idle mismatch on lazy_cap() after queueing 3 GHz. */
	cft_live_queue_3g_at_1200(test, policy);
	total = cft_stats_total_trans(test, policy);
	cft_set_cmd(cft_live_regs, 9);
	local_irq_save(flags);
	moved = apple_soc_cpufreq_lazy_cap(priv, 7, 1800000);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, moved, -1);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);

	/* 3. Idle mismatch on policy->update ceiling drop after queueing 3 GHz. */
	cft_live_queue_3g_at_1200(test, policy);
	total = cft_stats_total_trans(test, policy);
	cft_set_cmd(cft_live_regs, 9);
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 1800000), 0);
	flush_work(&policy->update);
	hrtimer_cancel(&priv->verify_timer);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);

	/* 4. Idle mismatch on verify timer replay after queueing 3 GHz. */
	KUNIT_ASSERT_GE(test, freq_qos_update_request(user_req, 3000000), 0);
	flush_work(&policy->update);
	cft_live_queue_3g_at_1200(test, policy);
	total = cft_stats_total_trans(test, policy);
	cft_set_cmd(cft_live_regs, 9);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_soc_cpufreq_verify(&priv->verify_timer),
			HRTIMER_NORESTART);
	hrtimer_cancel(&priv->verify_timer);
	local_irq_restore(flags);
	KUNIT_EXPECT_TRUE(test, priv->transition_failed);
	KUNIT_EXPECT_EQ(test, priv->pending_pstate, -1);
	KUNIT_EXPECT_EQ(test, priv->expected_pstate, 4U);
	KUNIT_EXPECT_EQ(test, policy->cur, 1200000U);
	cft_expect_freq_scale(test, policy, 1200000);
	KUNIT_EXPECT_EQ(test, cft_stats_total_trans(test, policy), total);
}

static struct kunit_case apple_soc_cpufreq_policy_test_cases[] = {
	KUNIT_CASE_PARAM(cft_test_get, cft_get_gen_params),
	KUNIT_CASE(cft_test_t6020_pstate1),
	KUNIT_CASE(cft_test_get_parked),
	KUNIT_CASE(cft_test_thermal_owner),
	KUNIT_CASE(cft_test_thermal_owner_offline),
	KUNIT_CASE(cft_test_cooling_offline),
	KUNIT_CASE(cft_test_resume_qos),
	KUNIT_CASE(cft_test_resume_after_rollback),
	KUNIT_CASE(cft_test_verify_policy_ceiling_drop),
	KUNIT_CASE(cft_test_verify_policy_cap_lift),
	KUNIT_CASE(cft_test_fast_switch_reconcile_race),
	KUNIT_CASE(cft_test_stats_clamp_and_race),
	KUNIT_CASE(cft_test_stats_busy_then_discard),
	KUNIT_CASE(cft_test_stats_busy_suspend_fail),
	KUNIT_CASE(cft_test_stats_idle_mismatch_discard),
	{}
};

static struct kunit_suite apple_soc_cpufreq_policy_test_suite = {
	.name = "apple_soc_cpufreq_policy",
	.suite_init = cft_live_suite_init,
	.suite_exit = cft_live_suite_exit,
	.init = cft_live_test_init,
	.exit = cft_live_test_exit,
	.test_cases = apple_soc_cpufreq_policy_test_cases,
};

kunit_test_suites(&apple_soc_cpufreq_test_suite,
		  &apple_soc_cpufreq_policy_test_suite);
