// SPDX-License-Identifier: ISC
#include <kunit/test.h>
#include <linux/limits.h>

#include "pcie.h"

static void brcmf_pcie_wedge_budget_reopens(struct kunit *test)
{
	struct brcmf_pcie_recovery_budget wedge = {};
	bool fw_dead = false;
	unsigned long now = 1000;
	int i;

	for (i = 1; i <= BRCMF_PCIE_RECOVERY_MAX; i++) {
		now += 10 * HZ;
		KUNIT_EXPECT_EQ(test,
				brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
				i);
		KUNIT_EXPECT_TRUE(test, fw_dead);
		/* Simulate firmware reload completing. */
		fw_dead = false;
	}

	/* Sixth wedge inside the window skips reload without latching fw_dead. */
	now += 10 * HZ;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			-ENOSPC);
	KUNIT_EXPECT_FALSE(test, fw_dead);
	KUNIT_EXPECT_EQ(test, wedge.count, (u32)BRCMF_PCIE_RECOVERY_MAX);

	/* Once the ten-minute window expires, wedge reloads resume cleanly. */
	now += BRCMF_PCIE_RECOVERY_WINDOW_S * HZ;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			1);
	KUNIT_EXPECT_TRUE(test, fw_dead);
}

static void brcmf_pcie_wedge_does_not_starve_crash(struct kunit *test)
{
	struct brcmf_pcie_recovery_budget crash = {};
	struct brcmf_pcie_recovery_budget wedge = {};
	bool fw_dead = false;
	unsigned long now = 1000;
	int i;

	for (i = 1; i <= BRCMF_PCIE_RECOVERY_MAX; i++) {
		now += 10 * HZ;
		KUNIT_EXPECT_EQ(test,
				brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
				i);
		fw_dead = false;
	}

	/* Over-budget wedge leaves the running firmware alive and watched. */
	now += 10 * HZ;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			-ENOSPC);
	KUNIT_EXPECT_FALSE(test, fw_dead);

	/* A real crash on that still-running firmware still recovers. */
	now += HZ;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &crash, now, true),
			1);
	KUNIT_EXPECT_TRUE(test, fw_dead);
}

static void brcmf_pcie_fatal_budget_latches_dead(struct kunit *test)
{
	struct brcmf_pcie_recovery_budget crash = {};
	struct brcmf_pcie_recovery_budget wedge = {};
	bool fw_dead = false;
	unsigned long now = 1000;
	int i;

	for (i = 1; i <= BRCMF_PCIE_RECOVERY_MAX; i++) {
		now += 10 * HZ;
		KUNIT_EXPECT_EQ(test,
				brcmf_pcie_recovery_claim(&fw_dead, &crash, now, true),
				i);
		KUNIT_EXPECT_TRUE(test, fw_dead);
		/* Concurrent caller sees -EALREADY while reset is pending. */
		KUNIT_EXPECT_EQ(test,
				brcmf_pcie_recovery_claim(&fw_dead, &crash, now, true),
				-EALREADY);
		fw_dead = false;
	}

	/* Sixth fatal crash inside window gives up and latches fw_dead. */
	now += 10 * HZ;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &crash, now, true),
			-ENOSPC);
	KUNIT_EXPECT_TRUE(test, fw_dead);

	/* Further crash or wedge calls stay quiet once fw_dead is latched. */
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &crash, now, true),
			-EALREADY);
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			-EALREADY);
}

static void brcmf_pcie_recovery_jiffies_wrap(struct kunit *test)
{
	struct brcmf_pcie_recovery_budget wedge = {};
	bool fw_dead = false;
	unsigned long start = ULONG_MAX - 5 * HZ;
	unsigned long now = start;
	int i;

	for (i = 1; i <= BRCMF_PCIE_RECOVERY_MAX; i++) {
		KUNIT_EXPECT_EQ(test,
				brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
				i);
		fw_dead = false;
		now += HZ;
	}

	/* Still inside window across ULONG_MAX boundary. */
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			-ENOSPC);
	KUNIT_EXPECT_FALSE(test, fw_dead);

	/* Past window expiry after wraparound reopens cleanly. */
	now = start + BRCMF_PCIE_RECOVERY_WINDOW_S * HZ + 1;
	KUNIT_EXPECT_EQ(test,
			brcmf_pcie_recovery_claim(&fw_dead, &wedge, now, false),
			1);
	KUNIT_EXPECT_TRUE(test, fw_dead);
}

static struct kunit_case brcmf_pcie_recovery_cases[] = {
	KUNIT_CASE(brcmf_pcie_wedge_budget_reopens),
	KUNIT_CASE(brcmf_pcie_wedge_does_not_starve_crash),
	KUNIT_CASE(brcmf_pcie_fatal_budget_latches_dead),
	KUNIT_CASE(brcmf_pcie_recovery_jiffies_wrap),
	{}
};

static struct kunit_suite brcmf_pcie_recovery_suite = {
	.name = "brcmfmac-pcie-recovery",
	.test_cases = brcmf_pcie_recovery_cases,
};

kunit_test_suite(brcmf_pcie_recovery_suite);

MODULE_DESCRIPTION("KUnit tests for brcmfmac PCIe recovery budget");
MODULE_LICENSE("Dual BSD/GPL");
