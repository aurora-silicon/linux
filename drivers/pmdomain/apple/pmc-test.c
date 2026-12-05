// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple PMC voter interface: agent enables and the
 * AP's DCS vote, with memory standing in for the registers.
 *
 * Included by pmc.c.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/pm_runtime.h>

#define APPLE_PMC_TEST_RAILS_SIZE	0x4000

static struct apple_pmc *apple_pmc_test_alloc(struct kunit *test)
{
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8140;
	struct apple_pmc *pmc;

	pmc = kunit_kzalloc(test, sizeof(*pmc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pmc);
	pmc->dev = kunit_device_register(test, "apple-pmc-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pmc->dev);
	pmc->hw = hw;
	raw_spin_lock_init(&pmc->lock);
	pmc->voters = (void __iomem *)kunit_kzalloc(test,
						    hw->agents * hw->agent_stride,
						    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)pmc->voters);
	pmc->rails = (void __iomem *)kunit_kzalloc(test,
						   APPLE_PMC_TEST_RAILS_SIZE,
						   GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)pmc->rails);

	return pmc;
}

static void apple_pmc_test_set_dcs_vote(struct apple_pmc *pmc,
					unsigned int agent, unsigned int state)
{
	void __iomem *reg = pmc->voters + agent * pmc->hw->agent_stride;

	writel(state << APPLE_PMC_RAIL_SHIFT(pmc->hw->dcs_rail), reg);
}

/* Enabling and disabling an agent changes its bit on every rail only. */
static void apple_pmc_test_agent_enable(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	unsigned int rail;

	pmc->enable[0] = BIT(0);
	writel(BIT(0), pmc->rails + pmc->hw->rail_enable);

	KUNIT_ASSERT_EQ(test, apple_pmc_agent_enable(pmc, 1, true), 0);
	for (rail = 0; rail < pmc->hw->rails; rail++)
		KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, rail),
				BIT(1) | (rail ? 0 : BIT(0)));

	KUNIT_ASSERT_EQ(test, apple_pmc_agent_enable(pmc, 1, false), 0);
	for (rail = 0; rail < pmc->hw->rails; rail++)
		KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, rail),
				rail ? 0 : BIT(0));
}

/* A T6040 agent is enabled on the DCS and SOC rails only. */
static void apple_pmc_test_agent_rails(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	unsigned int rail;

	pmc->hw = &apple_pmc_hw_t6040;
	KUNIT_ASSERT_EQ(test, apple_pmc_agent_enable(pmc, 1, true), 0);
	for (rail = 0; rail < pmc->hw->rails; rail++)
		KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, rail),
				rail < 2 ? BIT(1) : 0);
}

/* Lifting a DCS limit gives the AP's agent back its own vote, not 0. */
static void apple_pmc_test_dcs_limit_restores_ap_vote(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = pmc->hw;

	apple_pmc_test_set_dcs_vote(pmc, hw->ap_agent, 2);
	apple_pmc_test_set_dcs_vote(pmc, 0, 4);
	pmc->enable[hw->dcs_rail] = BIT(0) | BIT(hw->ap_agent);
	pmc->ap_dcs_vote = apple_pmc_ap_dcs_read(pmc);
	KUNIT_ASSERT_EQ(test, pmc->ap_dcs_vote, 2);

	/* A limit of 3 lets the AP vote at most DCS 1 for the PMP's 4. */
	pmc->dcs_state = 3;
	apple_pmc_dcs_vote(pmc);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 1);

	pmc->dcs_state = 0;
	apple_pmc_dcs_vote(pmc);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 2);
}

struct apple_pmc_test_reject {
	unsigned int rail;
	u32 enable;
	bool rejected;
};

static u32 apple_pmc_test_reject_read(struct apple_pmc *pmc, unsigned int rail)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_pmc_test_reject *reject = test->priv;
	void __iomem *reg = pmc->rails + pmc->hw->rail_enable + 4 * rail;
	u32 val = readl(reg);

	if (rail == reject->rail && !reject->rejected && val != reject->enable) {
		reject->rejected = true;
		writel(reject->enable, reg);
		return reject->enable;
	}
	return val;
}

/* Genpd leaves a domain off after power_on() fails on an intermediate rail. */
static void apple_pmc_test_partial_enable(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_test_reject reject = { .rail = 1, .enable = BIT(0) };
	struct apple_pmc_domain domain = { .pmc = pmc, .agent = 1 };
	unsigned int rail;

	for (rail = 0; rail < pmc->hw->rails; rail++) {
		pmc->enable[rail] = BIT(0);
		writel(BIT(0), pmc->rails + pmc->hw->rail_enable + 4 * rail);
	}
	test->priv = &reject;
	kunit_activate_static_stub(test, apple_pmc_enable_read, apple_pmc_test_reject_read);
	KUNIT_EXPECT_EQ(test, apple_pmc_domain_power_on(&domain.genpd), -EIO);
	KUNIT_EXPECT_TRUE(test, reject.rejected);
	for (rail = 0; rail < pmc->hw->rails; rail++) {
		KUNIT_EXPECT_EQ(test, pmc->enable[rail], BIT(0));
		KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, rail), BIT(0));
	}
	kunit_deactivate_static_stub(test, apple_pmc_enable_read);
	test->priv = NULL;
}

/* Probe unwind must also restore a nonzero inherited AP DCS vote. */
static void apple_pmc_test_release_restores_ap_vote(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = pmc->hw;
	unsigned int rail;

	INIT_LIST_HEAD(&pmc->domains);
	INIT_DELAYED_WORK(&pmc->dcs_work, apple_pmc_dcs_work);
	apple_pmc_test_set_dcs_vote(pmc, hw->ap_agent, 2);
	pmc->ap_dcs_vote = apple_pmc_ap_dcs_read(pmc);
	apple_pmc_test_set_dcs_vote(pmc, 0, 4);
	pmc->enable[hw->dcs_rail] = BIT(0) | BIT(hw->ap_agent);
	pmc->dcs_state = 3;
	apple_pmc_dcs_vote(pmc);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 1);
	apple_pmc_release(pmc);
	KUNIT_EXPECT_EQ(test, pmc->dcs_state, 0UL);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 2);
	for (rail = 0; rail < hw->rails; rail++)
		KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, rail), pmc->saved_enable[rail]);
}

/* A busy T8132 agent must not have its in-flight command overwritten. */
static void apple_pmc_test_pending_floor(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct device dev = { .driver = &apple_pmc_driver.driver };
	struct device foreign = {};
	int dummy = 0x1234;
	void __iomem *reg;

	pmc->hw = &apple_pmc_hw_t8132;
	dev_set_drvdata(&dev, pmc);
	dev_set_drvdata(&foreign, &dummy);
	KUNIT_EXPECT_EQ(test, apple_pmc_rail_count(&foreign), 0U);
	KUNIT_EXPECT_EQ(test, apple_pmc_rail_count(&dev), pmc->hw->rails);
	reg = pmc->voters + pmc->hw->ap_agent * pmc->hw->agent_stride;
	writel(0xa500, reg);
	writel(BIT(pmc->hw->ap_agent), reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_update(&dev, 3, 0xff, 0x35), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, readl(reg), 0xa500U);
	writel(0, reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_update(&dev, 3, 0xff, 0x35), 0);
	KUNIT_EXPECT_EQ(test, readl(reg), 0xa535U);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_update(&dev, 4, 0xff, 0x35), -EINVAL);
}

static struct apple_pmc_domain *apple_pmc_test_floor(struct kunit *test,
						     struct apple_pmc *pmc,
						     unsigned int rail,
						     unsigned int level)
{
	struct apple_pmc_domain *dom = kunit_kzalloc(test, sizeof(*dom), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dom);
	dom->pmc = pmc;
	dom->floor = true;
	dom->rail = rail;
	dom->level = level;
	list_add_tail(&dom->list, &pmc->domains);
	return dom;
}

static u32 apple_pmc_test_ap_floor(struct apple_pmc *pmc)
{
	return readl(pmc->voters + pmc->hw->ap_agent * pmc->hw->agent_stride);
}

/*
 * Floors on one rail combine to the highest one held, leave other rails and
 * the AP's DCS vote alone, and are gone once the last one is released.
 */
static void apple_pmc_test_floor_aggregate(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain *mid, *max, *other;
	u32 soc = APPLE_PMC_RAIL_MASK(1);

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = &apple_pmc_hw_t6040;
	apple_pmc_test_set_dcs_vote(pmc, pmc->hw->ap_agent, 3);
	mid = apple_pmc_test_floor(test, pmc, 1, 1);
	max = apple_pmc_test_floor(test, pmc, 1, 2);
	other = apple_pmc_test_floor(test, pmc, 3, 1);

	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(mid, true), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & soc, 1U << 4);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(max, true), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & soc, 2U << 4);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(max, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & soc, 1U << 4);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(mid, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc), 3U);
	KUNIT_EXPECT_FALSE(test, other->on);
}

/* A floor that the PMC does not take back is not left marked as held. */
static void apple_pmc_test_floor_pending_timeout(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain *dom;
	void __iomem *reg;

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = &apple_pmc_hw_t8132;
	reg = pmc->voters + pmc->hw->ap_agent * pmc->hw->agent_stride;
	writel(BIT(pmc->hw->ap_agent), reg + 4);
	dom = apple_pmc_test_floor(test, pmc, 1, 2);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_set(dom, true), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, dom->on);
}

/*
 * A DCS floor raises the AP's DCS vote above its inherited vote while held,
 * yields to the DCS limit, and gives the inherited vote back when released.
 */
static void apple_pmc_test_dcs_floor(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = pmc->hw;
	struct apple_pmc_domain *dom;

	INIT_LIST_HEAD(&pmc->domains);
	apple_pmc_test_set_dcs_vote(pmc, hw->ap_agent, 1);
	pmc->ap_dcs_vote = apple_pmc_ap_dcs_read(pmc);
	pmc->enable[hw->dcs_rail] = BIT(1) | BIT(hw->ap_agent);
	dom = apple_pmc_test_floor(test, pmc, hw->dcs_rail, hw->dcs_max);

	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dom, true), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), hw->dcs_max);
	/* The limit caps the floor; the other agents ask for nothing. */
	pmc->dcs_state = 3;
	apple_pmc_dcs_vote(pmc);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), hw->dcs_max - 3);
	pmc->dcs_state = 0;
	apple_pmc_dcs_vote(pmc);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), hw->dcs_max);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dom, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 1);
	/* Other rails of the AP's floor word are untouched. */
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & ~APPLE_PMC_RAIL_MASK(hw->dcs_rail), 0U);
}

/*
 * A T8132 interface domain sets and clears its own BWR and boost enables
 * only: the internal display's boost enable, bit 0, stays set.
 */
static void apple_pmc_test_interface(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 3, .boost_bit = 1,
	};
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;

	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->boost_enable);

	KUNIT_ASSERT_EQ(test, apple_pmc_domain_power_on(&dom.genpd), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(3));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));
	KUNIT_ASSERT_EQ(test, apple_pmc_domain_power_off(&dom.genpd), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));
}

struct apple_pmc_test_stuck {
	u32 offset;
	u32 value;
};

/* The interface enable word at stuck->offset keeps stuck->value. */
static u32 apple_pmc_test_stuck_read(struct apple_pmc *pmc, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_pmc_test_stuck *stuck = test->priv;

	if (offset == stuck->offset)
		writel(stuck->value, pmc->rails + offset);
	return readl(pmc->rails + offset);
}

/*
 * If the BWR enable does not change, the boost enable goes back too, both
 * when the domain powers on and when it powers off.
 */
static void apple_pmc_test_interface_stuck(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 3, .boost_bit = 1,
	};
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_test_stuck stuck = { .offset = hw->bwr_enable };

	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->boost_enable);
	test->priv = &stuck;
	kunit_activate_static_stub(test, apple_pmc_interface_read,
				   apple_pmc_test_stuck_read);

	KUNIT_EXPECT_EQ(test, apple_pmc_domain_power_on(&dom.genpd), -EIO);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->boost_enable), BIT(0));

	stuck.value = BIT(3);
	writel(BIT(0) | BIT(1), pmc->rails + hw->boost_enable);
	KUNIT_EXPECT_EQ(test, apple_pmc_domain_power_off(&dom.genpd), -EIO);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->bwr_enable), BIT(3));
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->boost_enable),
			BIT(0) | BIT(1));

	kunit_deactivate_static_stub(test, apple_pmc_interface_read);
	test->priv = NULL;
}

/*
 * The internal display's consumer-switched interface (BWR and boost bit 0):
 * off clears its bits only, on gives back the values they had, whether the
 * boot loader left both set or only the boost enable.
 */
static void apple_pmc_test_interface_consumer(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 0, .boost_bit = 0,
		.consumer_switched = true,
	};
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;

	pmc->hw = hw;
	/* As Linux finds them: the boost enable only, next to dispext0's. */
	writel(BIT(0) | BIT(1), pmc->rails + hw->boost_enable);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), -EALREADY);
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(1));
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), -EALREADY);
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));

	/* As macOS keeps them while the display is on: both set. */
	writel(BIT(0), pmc->rails + hw->bwr_enable);
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(1));
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));
}

/* A BWR enable that does not clear: the boost enable goes back, still on. */
static void apple_pmc_test_interface_consumer_stuck(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 0, .boost_bit = 0,
		.consumer_switched = true,
	};
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_test_stuck stuck = { .offset = hw->bwr_enable, .value = BIT(0) };

	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->boost_enable);
	test->priv = &stuck;
	kunit_activate_static_stub(test, apple_pmc_interface_read, apple_pmc_test_stuck_read);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), -EIO);
	KUNIT_EXPECT_FALSE(test, dom.consumer_off);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->boost_enable), BIT(0));
	kunit_deactivate_static_stub(test, apple_pmc_interface_read);
	test->priv = NULL;
}

struct apple_pmc_test_consumer_on_stuck {
	u32 bwr_offset;
	u32 boost_offset;
	bool latch_boost;
	bool boost_latched;
};

static u32 apple_pmc_test_consumer_on_stuck_read(struct apple_pmc *pmc, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_pmc_test_consumer_on_stuck *stuck = test->priv;
	u32 val;

	if (offset == stuck->bwr_offset)
		writel(0, pmc->rails + offset);
	val = readl(pmc->rails + offset);
	if (offset == stuck->boost_offset && stuck->latch_boost) {
		if (stuck->boost_latched) {
			val |= BIT(0);
			writel(val, pmc->rails + offset);
		} else if (val & BIT(0)) {
			stuck->boost_latched = true;
		}
	}
	return val;
}

/*
 * On power-on, a BWR failure puts the boost enable back off; if that rollback
 * also fails, the state check must not report -EALREADY ("confirmed off").
 */
static void apple_pmc_test_interface_consumer_on_stuck(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 0, .boost_bit = 0,
		.consumer_switched = true,
	};
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_test_consumer_on_stuck stuck = {
		.bwr_offset = hw->bwr_enable,
		.boost_offset = hw->boost_enable,
	};

	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_state(&dom), -EALREADY);

	test->priv = &stuck;
	kunit_activate_static_stub(test, apple_pmc_interface_read,
				   apple_pmc_test_consumer_on_stuck_read);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), -EIO);
	KUNIT_EXPECT_TRUE(test, dom.consumer_off);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), 0U);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_state(&dom), -EALREADY);

	stuck.latch_boost = true;
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), -EIO);
	KUNIT_EXPECT_TRUE(test, dom.consumer_off);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_consumer_state(&dom), -EIO);
	kunit_deactivate_static_stub(test, apple_pmc_interface_read);
	test->priv = NULL;
}

static void apple_pmc_test_genpd_remove(void *genpd)
{
	pm_genpd_remove(genpd);
}

static void apple_pmc_test_genpd_detach(void *dev)
{
	pm_runtime_disable(dev);
	pm_genpd_remove_device(dev);
}

/* A genpd that is removed again when the test ends, children first. */
static struct generic_pm_domain *apple_pmc_test_genpd(struct kunit *test,
						      struct generic_pm_domain *genpd,
						      int ret)
{
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_pmc_test_genpd_remove,
							genpd), 0);
	return genpd;
}

static struct apple_pmc_domain *apple_pmc_test_interface_dom(struct kunit *test,
							     struct apple_pmc *pmc,
							     const char *name)
{
	struct apple_pmc_domain *dom = kunit_kzalloc(test, sizeof(*dom), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dom);
	dom->pmc = pmc;
	dom->interface = true;
	dom->bwr_bit = 3;
	dom->boost_bit = 1;
	dom->genpd.name = name;
	apple_pmc_test_genpd(test, &dom->genpd, apple_pmc_interface_init(pmc, dom));
	return dom;
}

/*
 * Link the interface domain as the PMGR driver does: under a SYS power
 * state, with an FE power state below both, all of them IRQ safe. Powering
 * FE through a device sets the enables after SYS is on, and powering it
 * off clears them.
 */
static void apple_pmc_test_interface_genpd(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct generic_pm_domain *sys, *fe;
	struct apple_pmc_domain *dom;
	struct device *dev;

	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->boost_enable);
	pmc->saved_boost = BIT(0);
	dev = kunit_device_register(test, "apple-pmc-test-fe");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	sys = kunit_kzalloc(test, sizeof(*sys), GFP_KERNEL);
	fe = kunit_kzalloc(test, sizeof(*fe), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sys);
	KUNIT_ASSERT_NOT_NULL(test, fe);
	sys->name = "apple-pmc-test-sys";
	sys->flags = GENPD_FLAG_IRQ_SAFE;
	fe->name = "apple-pmc-test-fe";
	fe->flags = GENPD_FLAG_IRQ_SAFE;
	apple_pmc_test_genpd(test, sys, pm_genpd_init(sys, NULL, false));
	dom = apple_pmc_test_interface_dom(test, pmc, "apple-pmc-test-interface");
	KUNIT_EXPECT_EQ(test, dom->genpd.status, GENPD_STATE_OFF);
	apple_pmc_test_genpd(test, fe, pm_genpd_init(fe, NULL, true));

	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(sys, &dom->genpd), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(sys, fe), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(&dom->genpd, fe), 0);

	KUNIT_ASSERT_EQ(test, pm_genpd_add_device(fe, dev), 0);
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_pmc_test_genpd_detach,
							dev), 0);

	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(dev), 0);
	KUNIT_EXPECT_EQ(test, dom->genpd.status, GENPD_STATE_ON);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(3));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));

	KUNIT_EXPECT_EQ(test, pm_runtime_put_sync_suspend(dev), 0);
	KUNIT_EXPECT_EQ(test, dom->genpd.status, GENPD_STATE_OFF);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));
}

/*
 * A pipe with both enables set at boot starts on. One with only its boost
 * enable set starts off, and a power on that fails on the BWR enable keeps
 * that boost enable instead of clearing it.
 */
static void apple_pmc_test_interface_boot_state(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_test_stuck stuck = { .offset = hw->bwr_enable };
	struct apple_pmc_domain *dom;

	pmc->hw = hw;
	pmc->saved_bwr = BIT(3);
	pmc->saved_boost = BIT(0) | BIT(1);
	dom = apple_pmc_test_interface_dom(test, pmc, "apple-pmc-test-on");
	KUNIT_EXPECT_EQ(test, dom->genpd.status, GENPD_STATE_ON);

	pmc->saved_bwr = 0;
	writel(BIT(0) | BIT(1), pmc->rails + hw->boost_enable);
	dom = apple_pmc_test_interface_dom(test, pmc, "apple-pmc-test-mixed");
	KUNIT_EXPECT_EQ(test, dom->genpd.status, GENPD_STATE_OFF);

	test->priv = &stuck;
	kunit_activate_static_stub(test, apple_pmc_interface_read,
				   apple_pmc_test_stuck_read);
	KUNIT_EXPECT_EQ(test, apple_pmc_domain_power_on(&dom->genpd), -EIO);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->boost_enable),
			BIT(0) | BIT(1));
	kunit_deactivate_static_stub(test, apple_pmc_interface_read);
	test->priv = NULL;

	KUNIT_EXPECT_EQ(test, apple_pmc_domain_power_on(&dom->genpd), 0);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(3));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));
}

/*
 * Deep sleep clears the display interface enables while genpd still tracks
 * powered domains as on. Restore puts back only powered genpd interface
 * domains, leaving off domains and consumer-switched interfaces alone.
 */
static void apple_pmc_test_interface_resume(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_domain *dom0, *dom1, *boot_on, *cons;
	unsigned long flags;

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = hw;
	writel(BIT(0), pmc->rails + hw->boost_enable);
	pmc->saved_boost = BIT(0);

	dom0 = apple_pmc_test_interface_dom(test, pmc, "apple-pmc-test-ext0");
	list_add_tail(&dom0->list, &pmc->domains);

	dom1 = kunit_kzalloc(test, sizeof(*dom1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dom1);
	dom1->pmc = pmc;
	dom1->interface = true;
	dom1->bwr_bit = 4;
	dom1->boost_bit = 2;
	dom1->genpd.name = "apple-pmc-test-ext1";
	apple_pmc_test_genpd(test, &dom1->genpd, apple_pmc_interface_init(pmc, dom1));
	list_add_tail(&dom1->list, &pmc->domains);

	cons = kunit_kzalloc(test, sizeof(*cons), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cons);
	cons->pmc = pmc;
	cons->interface = true;
	cons->bwr_bit = 0;
	cons->boost_bit = 0;
	cons->consumer_switched = true;
	cons->on = true;
	list_add_tail(&cons->list, &pmc->domains);

	KUNIT_ASSERT_EQ(test, apple_pmc_domain_power_on(&dom0->genpd), 0);
	KUNIT_EXPECT_TRUE(test, dom0->on);
	KUNIT_EXPECT_FALSE(test, dom1->on);

	/* Deep sleep wipes BWR to 0 and resets boost to BIT(0). */
	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);

	raw_spin_lock_irqsave(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_pmc_interfaces_restore(pmc), 0);
	raw_spin_unlock_irqrestore(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(3));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(1));

	/* A domain already on at boot is also tracked and restored. */
	pmc->saved_bwr = BIT(5);
	pmc->saved_boost = BIT(0) | BIT(6);
	boot_on = kunit_kzalloc(test, sizeof(*boot_on), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, boot_on);
	boot_on->pmc = pmc;
	boot_on->interface = true;
	boot_on->bwr_bit = 5;
	boot_on->boost_bit = 6;
	boot_on->genpd.name = "apple-pmc-test-boot-on";
	apple_pmc_test_genpd(test, &boot_on->genpd, apple_pmc_interface_init(pmc, boot_on));
	list_add_tail(&boot_on->list, &pmc->domains);
	KUNIT_EXPECT_TRUE(test, boot_on->on);

	KUNIT_ASSERT_EQ(test, apple_pmc_domain_power_off(&dom0->genpd), 0);
	KUNIT_EXPECT_FALSE(test, dom0->on);

	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);

	raw_spin_lock_irqsave(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_pmc_interfaces_restore(pmc), 0);
	raw_spin_unlock_irqrestore(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(5));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0) | BIT(6));
}

/*
 * The AP's DCS vote waits for the PMC to take the previous vote, as other
 * floor writes do, instead of writing over it.
 */
static void apple_pmc_test_dcs_floor_pending(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct apple_pmc_domain *dom;
	void __iomem *reg;

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = &apple_pmc_hw_t8132;
	reg = pmc->voters + pmc->hw->ap_agent * pmc->hw->agent_stride;
	writel(BIT(pmc->hw->ap_agent), reg + 4);
	dom = apple_pmc_test_floor(test, pmc, pmc->hw->dcs_rail, 2);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_set(dom, true), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, dom->on);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 0U);
	writel(0, reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_set(dom, true), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 2U);
}

/*
 * T8132: the CLPC votes through the AP agent and writes the whole word on
 * every sample. Floors held on the SoC and DCS rails survive its updates,
 * the DCS limit caps both floors and higher CLPC DCS requests through both
 * the CLPC update and periodic DCS vote while retaining the request for
 * release, and releasing the floors leaves the CLPC's vote.
 */
static void apple_pmc_test_t8132_floor_and_clpc(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	struct device dev = { .driver = &apple_pmc_driver.driver };
	struct apple_pmc_domain *soc, *dcs;
	unsigned int agent;

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = &apple_pmc_hw_t8132;
	agent = pmc->hw->ap_agent;
	dev_set_drvdata(&dev, pmc);
	soc = apple_pmc_test_floor(test, pmc, 1, 3);
	dcs = apple_pmc_test_floor(test, pmc, pmc->hw->dcs_rail, 5);

	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x01), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x01U);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(soc, true), 0);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dcs, true), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x35U);
	/* An idle sample asks for nothing; the floors stay. */
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x00), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x35U);
	/* Cooling limit caps the DCS rail to 3 (5 - 2) across both writers. */
	pmc->dcs_state = 2;
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x00), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x33U);
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x33U);
	/* A higher CLPC request while limited stays capped at 0x43, not 0x45. */
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x45), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x43U);
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x43U);
	/* Releasing the limit restores the retained 0x45 request. */
	pmc->dcs_state = 0;
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x45U);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(soc, false), 0);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dcs, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x45U);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x01), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x01U);
}

/*
 * T8132: under a DCS cooling limit, releasing held floors keeps a higher CLPC
 * request capped (not dropped to 0) across both writers and restores the full
 * request when the limit lifts; an idle CLPC write also preserves another
 * agent's proxied DCS demand, and a timed-out write does not alter ap_request.
 */
static void apple_pmc_test_t8132_clpc_dcs_limit(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct device dev = { .driver = &apple_pmc_driver.driver };
	struct apple_pmc_domain *soc, *dcs;
	unsigned int agent = hw->ap_agent;
	void __iomem *reg;

	INIT_LIST_HEAD(&pmc->domains);
	pmc->hw = hw;
	dev_set_drvdata(&dev, pmc);
	soc = apple_pmc_test_floor(test, pmc, 1, 3);
	dcs = apple_pmc_test_floor(test, pmc, hw->dcs_rail, 5);

	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(soc, true), 0);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dcs, true), 0);
	pmc->dcs_state = 2;
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x45), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x43U);

	/* Releasing both floors while limited still honours the capped CLPC request. */
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(soc, false), 0);
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_set(dcs, false), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x43U);
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x43U);

	/* Lifting the limit restores the retained CLPC DCS request without floors. */
	pmc->dcs_state = 0;
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x45U);

	/* Under a limit, an idle CLPC sample preserves another agent's DCS demand. */
	pmc->enable[hw->dcs_rail] = BIT(0) | BIT(agent);
	apple_pmc_test_set_dcs_vote(pmc, 0, 2);
	pmc->dcs_state = 2;
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x00), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x02U);
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x02U);

	/* A failed CLPC update must not leave ap_request updated. */
	pmc->dcs_state = 0;
	KUNIT_ASSERT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x01), 0);
	reg = pmc->voters + agent * hw->agent_stride;
	writel(BIT(agent), reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_floor_update(&dev, agent, 0xff, 0x45), -ETIMEDOUT);
	writel(0, reg + 4);
	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_vote(pmc), 0);
	KUNIT_EXPECT_EQ(test, apple_pmc_test_ap_floor(pmc) & 0xff, 0x01U);
}

/*
 * Leaving a DCS limit when the AP's vote is still pending rolls back the
 * rail enable so dcs_state and hardware stay in sync until a retry clears it.
 */
static void apple_pmc_test_dcs_limit_release_pending(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct thermal_cooling_device cdev = { .devdata = pmc };
	void __iomem *reg;

	pmc->hw = hw;
	INIT_DELAYED_WORK(&pmc->dcs_work, apple_pmc_dcs_work);
	apple_pmc_test_set_dcs_vote(pmc, hw->ap_agent, 1);
	apple_pmc_test_set_dcs_vote(pmc, 0, hw->dcs_max);
	pmc->ap_dcs_vote = apple_pmc_ap_dcs_read(pmc);
	pmc->enable[hw->dcs_rail] = BIT(0) | BIT(hw->ap_agent);
	writel(pmc->enable[hw->dcs_rail],
	       pmc->rails + hw->rail_enable + 4 * hw->dcs_rail);

	KUNIT_ASSERT_EQ(test, apple_pmc_dcs_set_cur_state(&cdev, 2), 0);
	KUNIT_EXPECT_EQ(test, pmc->dcs_state, 2UL);
	KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, hw->dcs_rail),
			BIT(hw->ap_agent));
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), hw->dcs_max - 2);

	reg = pmc->voters + hw->ap_agent * hw->agent_stride;
	writel(BIT(hw->ap_agent), reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_dcs_set_cur_state(&cdev, 0), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, pmc->dcs_state, 2UL);
	KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, hw->dcs_rail),
			BIT(hw->ap_agent));
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), hw->dcs_max - 2);

	writel(0, reg + 4);
	KUNIT_EXPECT_EQ(test, apple_pmc_dcs_set_cur_state(&cdev, 0), 0);
	KUNIT_EXPECT_EQ(test, pmc->dcs_state, 0UL);
	KUNIT_EXPECT_EQ(test, apple_pmc_enable_read(pmc, hw->dcs_rail),
			BIT(0) | BIT(hw->ap_agent));
	KUNIT_EXPECT_EQ(test, apple_pmc_ap_dcs_read(pmc), 1U);
	cancel_delayed_work_sync(&pmc->dcs_work);
}

/*
 * T8132 disp0 BWR probe init: sets bwr_enable BIT(0) when boost_enable BIT(0)
 * was handed over set, leaves saved_bwr untouched, preserves BWR across DPMS
 * consumer off/on, skips unpowered/non-T8132 pipes, and reports -EIO if stuck.
 */
static void apple_pmc_test_disp0_bwr_init_and_dpms(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 0, .boost_bit = 0,
		.consumer_switched = true,
	};
	struct apple_pmc_test_stuck stuck = { .offset = hw->bwr_enable, .value = 0 };

	INIT_LIST_HEAD(&pmc->domains);
	list_add_tail(&dom.list, &pmc->domains);
	pmc->hw = hw;
	pmc->saved_bwr = 0;
	pmc->saved_boost = BIT(0);
	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);

	KUNIT_ASSERT_EQ(test, apple_pmc_disp0_init_bwr(pmc), 0);
	KUNIT_EXPECT_TRUE(test, dom.disp0_bwr);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, pmc->saved_bwr, 0U);

	/* DPMS power-gate saves BWR=1 and power-ungate restores BWR=1. */
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), 0);
	KUNIT_EXPECT_TRUE(test, dom.consumer_off);
	KUNIT_EXPECT_TRUE(test, dom.consumer_bwr);
	KUNIT_EXPECT_TRUE(test, dom.consumer_boost);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), 0U);
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), 0);
	KUNIT_EXPECT_FALSE(test, dom.consumer_off);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));

	/* Unpowered internal pipe (saved_boost BIT(0) clear) is left untouched. */
	dom.disp0_bwr = false;
	pmc->saved_boost = 0;
	writel(0, pmc->rails + hw->bwr_enable);
	writel(0, pmc->rails + hw->boost_enable);
	KUNIT_ASSERT_EQ(test, apple_pmc_disp0_init_bwr(pmc), 0);
	KUNIT_EXPECT_FALSE(test, dom.disp0_bwr);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);

	/* Stuck BWR register reports -EIO without marking disp0_bwr or touching boost. */
	pmc->saved_boost = BIT(0);
	writel(BIT(0), pmc->rails + hw->boost_enable);
	test->priv = &stuck;
	kunit_activate_static_stub(test, apple_pmc_interface_read,
				   apple_pmc_test_stuck_read);
	KUNIT_EXPECT_EQ(test, apple_pmc_disp0_init_bwr(pmc), -EIO);
	KUNIT_EXPECT_FALSE(test, dom.disp0_bwr);
	KUNIT_EXPECT_EQ(test, apple_pmc_interface_read(pmc, hw->boost_enable), BIT(0));
	kunit_deactivate_static_stub(test, apple_pmc_interface_read);
	test->priv = NULL;

	/* Non-T8132 PMC without interface enable words is a no-op. */
	pmc->hw = &apple_pmc_hw_t8140;
	KUNIT_EXPECT_EQ(test, apple_pmc_disp0_init_bwr(pmc), 0);
	KUNIT_EXPECT_FALSE(test, dom.disp0_bwr);
}

/*
 * Deep-sleep resume restores disp0 bwr_enable BIT(0) when enabled at probe and
 * not consumer-gated, leaves BWR clear while consumer_off, and lets the later
 * consumer_on restore both bits.
 */
static void apple_pmc_test_disp0_bwr_resume(struct kunit *test)
{
	struct apple_pmc *pmc = apple_pmc_test_alloc(test);
	const struct apple_pmc_hw *hw = &apple_pmc_hw_t8132;
	struct apple_pmc_domain dom = {
		.pmc = pmc, .interface = true, .bwr_bit = 0, .boost_bit = 0,
		.consumer_switched = true,
	};
	unsigned long flags;

	INIT_LIST_HEAD(&pmc->domains);
	list_add_tail(&dom.list, &pmc->domains);
	pmc->hw = hw;
	pmc->saved_bwr = 0;
	pmc->saved_boost = BIT(0);
	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);

	KUNIT_ASSERT_EQ(test, apple_pmc_disp0_init_bwr(pmc), 0);
	KUNIT_EXPECT_TRUE(test, dom.disp0_bwr);

	/* Deep sleep clears BWR to 0 and resets boost to BIT(0). */
	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);
	raw_spin_lock_irqsave(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_pmc_interfaces_restore(pmc), 0);
	raw_spin_unlock_irqrestore(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));

	/* Consumer-gated before deep sleep: resume must not set BWR while gated. */
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, false), 0);
	KUNIT_EXPECT_TRUE(test, dom.consumer_off);
	writel(0, pmc->rails + hw->bwr_enable);
	writel(BIT(0), pmc->rails + hw->boost_enable);
	raw_spin_lock_irqsave(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, apple_pmc_interfaces_restore(pmc), 0);
	raw_spin_unlock_irqrestore(&pmc->lock, flags);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), 0U);

	/* Consumer wake restores both BWR and boost BIT(0). */
	KUNIT_ASSERT_EQ(test, apple_pmc_interface_consumer_set(&dom, true), 0);
	KUNIT_EXPECT_FALSE(test, dom.consumer_off);
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->bwr_enable), BIT(0));
	KUNIT_EXPECT_EQ(test, readl(pmc->rails + hw->boost_enable), BIT(0));
}

static struct kunit_case apple_pmc_test_cases[] = {
	KUNIT_CASE(apple_pmc_test_dcs_floor),
	KUNIT_CASE(apple_pmc_test_partial_enable),
	KUNIT_CASE(apple_pmc_test_release_restores_ap_vote),
	KUNIT_CASE(apple_pmc_test_pending_floor),
	KUNIT_CASE(apple_pmc_test_agent_enable),
	KUNIT_CASE(apple_pmc_test_agent_rails),
	KUNIT_CASE(apple_pmc_test_dcs_limit_restores_ap_vote),
	KUNIT_CASE(apple_pmc_test_floor_aggregate),
	KUNIT_CASE(apple_pmc_test_floor_pending_timeout),
	KUNIT_CASE(apple_pmc_test_dcs_floor_pending),
	KUNIT_CASE(apple_pmc_test_dcs_limit_release_pending),
	KUNIT_CASE(apple_pmc_test_t8132_floor_and_clpc),
	KUNIT_CASE(apple_pmc_test_t8132_clpc_dcs_limit),
	KUNIT_CASE(apple_pmc_test_interface),
	KUNIT_CASE(apple_pmc_test_interface_stuck),
	KUNIT_CASE(apple_pmc_test_interface_consumer),
	KUNIT_CASE(apple_pmc_test_interface_consumer_stuck),
	KUNIT_CASE(apple_pmc_test_interface_consumer_on_stuck),
	KUNIT_CASE(apple_pmc_test_interface_genpd),
	KUNIT_CASE(apple_pmc_test_interface_boot_state),
	KUNIT_CASE(apple_pmc_test_interface_resume),
	KUNIT_CASE(apple_pmc_test_disp0_bwr_init_and_dpms),
	KUNIT_CASE(apple_pmc_test_disp0_bwr_resume),
	{}
};

static struct kunit_suite apple_pmc_test_suite = {
	.name = "apple-pmc",
	.test_cases = apple_pmc_test_cases,
};

kunit_test_suite(apple_pmc_test_suite);
