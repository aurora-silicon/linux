// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the Apple Silicon GL2/SPRR instruction policy table.
 */

#include <kunit/test.h>
#include <linux/array_size.h>
#include <linux/string.h>

#include <asm/apple_insn_rules.h>
#include <asm/insn_scan.h>

static void apple_insn_rules_all_entries_test(struct kunit *test)
{
	const struct arm64_insn_table *tbl = &apple_gl2_policy_table;
	size_t i, forbid_cnt = 0, report_cnt = 0;

	KUNIT_ASSERT_GT(test, tbl->count, (size_t)0);

	for (i = 0; i < tbl->count; i++) {
		const struct arm64_insn_rule *rule = &tbl->rules[i];
		const struct arm64_insn_rule *matched;
		u32 rt;

		KUNIT_EXPECT_NOT_NULL(test, rule->name);
		KUNIT_EXPECT_EQ(test, rule->value & ~rule->mask, 0U);
		KUNIT_EXPECT_NE(test, rule->flags & ARM64_INSN_RULE_ANY, 0U);
		KUNIT_EXPECT_EQ(test, rule->flags & ~ARM64_INSN_RULE_ANY, 0U);

		if (tbl->fast_mask) {
			KUNIT_EXPECT_EQ(test, rule->mask & tbl->fast_mask,
					tbl->fast_mask);
			KUNIT_EXPECT_EQ(test, rule->value & tbl->fast_mask,
					tbl->fast_value);
		}

		if (rule->flags & ARM64_INSN_RULE_FORBID)
			forbid_cnt++;
		if (rule->flags & ARM64_INSN_RULE_REPORT)
			report_cnt++;

		for (rt = 0; rt < 32; rt++) {
			u32 insn = rule->value | rt;

			matched = arm64_insn_match_table(insn, tbl,
							 ARM64_INSN_RULE_ANY);
			KUNIT_ASSERT_NOT_NULL_MSG(test, matched,
						  "missed %s with Rt=%u",
						  rule->name, rt);
			KUNIT_EXPECT_PTR_EQ(test, matched, rule);
		}
	}

	KUNIT_EXPECT_GT(test, forbid_cnt, (size_t)0);
	KUNIT_EXPECT_GT(test, report_cnt, (size_t)0);
}

static void apple_insn_rules_vhe_coverage_test(struct kunit *test)
{
	const struct arm64_insn_table *vhe = &arm64_vhe_sysreg_forbidden_table;
	const struct arm64_insn_table *apple = &apple_gl2_policy_table;
	size_t i;

	/* Every architectural VHE rule must appear in the Apple policy table. */
	for (i = 0; i < vhe->count; i++) {
		const struct arm64_insn_rule *vr = &vhe->rules[i];
		const struct arm64_insn_rule *matched;

		matched = arm64_insn_match_table(vr->value, apple,
						 ARM64_INSN_RULE_ANY);
		KUNIT_ASSERT_NOT_NULL_MSG(test, matched,
					  "VHE rule %s missing from Apple table",
					  vr->name);
		KUNIT_EXPECT_STREQ(test, matched->name, vr->name);
	}
}

static void apple_insn_rules_class_split_test(struct kunit *test)
{
	const struct arm64_insn_table *tbl = &apple_gl2_policy_table;
	const struct arm64_insn_rule *matched;
	/* Unblocked SPRR user write and VBAR_EL1 must be FORBID. */
	u32 sprr_user = ARM64_MSR_VAL(3, 6, 15, 1, 5) | 1U;
	u32 sprr_umask0 = ARM64_MSR_VAL(3, 6, 15, 3, 0) | 2U;
	u32 vbar_el1 = ARM64_MSR_VAL(3, 0, 12, 0, 0) | 3U;
	u32 gxf_enter = ARM64_MSR_VAL(3, 6, 15, 8, 1) | 4U;
	/* Hardware-blocked/locked writes must be REPORT, not FORBID. */
	u32 ttbr0_el1 = ARM64_MSR_VAL(3, 0, 2, 0, 0) | 5U;
	u32 hcr_el2 = ARM64_MSR_VAL(3, 4, 1, 1, 0) | 6U;
	u32 hcrx_el2 = ARM64_MSR_VAL(3, 4, 1, 2, 2) | 9U;
	u32 sprr_cfg = ARM64_MSR_VAL(3, 6, 15, 1, 0) | 7U;
	u32 sprr_kern = ARM64_MSR_VAL(3, 6, 15, 1, 6) | 8U;

	matched = arm64_insn_match_table(sprr_user, tbl, ARM64_INSN_RULE_FORBID);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "SYS_APPLE_SPRR_USER");

	matched = arm64_insn_match_table(sprr_umask0, tbl, ARM64_INSN_RULE_FORBID);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "SYS_APPLE_SPRR_UMASK0");

	matched = arm64_insn_match_table(vbar_el1, tbl, ARM64_INSN_RULE_FORBID);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "VBAR_EL1");

	matched = arm64_insn_match_table(gxf_enter, tbl, ARM64_INSN_RULE_FORBID);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "SYS_APPLE_GXF_ENTER");

	KUNIT_EXPECT_NULL(test, arm64_insn_match_table(ttbr0_el1, tbl,
						       ARM64_INSN_RULE_FORBID));
	matched = arm64_insn_match_table(ttbr0_el1, tbl, ARM64_INSN_RULE_REPORT);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "TTBR0_EL1");

	KUNIT_EXPECT_NULL(test, arm64_insn_match_table(hcr_el2, tbl,
						       ARM64_INSN_RULE_FORBID));
	KUNIT_EXPECT_NOT_NULL(test, arm64_insn_match_table(hcr_el2, tbl,
							   ARM64_INSN_RULE_REPORT));

	KUNIT_EXPECT_NULL(test, arm64_insn_match_table(hcrx_el2, tbl,
						       ARM64_INSN_RULE_FORBID));
	matched = arm64_insn_match_table(hcrx_el2, tbl, ARM64_INSN_RULE_REPORT);
	KUNIT_ASSERT_NOT_NULL(test, matched);
	KUNIT_EXPECT_STREQ(test, matched->name, "HCRX_EL2");

	KUNIT_EXPECT_NULL(test, arm64_insn_match_table(sprr_cfg, tbl,
						       ARM64_INSN_RULE_FORBID));
	KUNIT_EXPECT_NOT_NULL(test, arm64_insn_match_table(sprr_cfg, tbl,
							   ARM64_INSN_RULE_REPORT));

	KUNIT_EXPECT_NULL(test, arm64_insn_match_table(sprr_kern, tbl,
						       ARM64_INSN_RULE_FORBID));
	KUNIT_EXPECT_NOT_NULL(test, arm64_insn_match_table(sprr_kern, tbl,
							   ARM64_INSN_RULE_REPORT));
}

static void apple_insn_rules_near_misses_test(struct kunit *test)
{
	const struct arm64_insn_table *tbl = &apple_gl2_policy_table;
	static const u32 allowed[] = {
		/* genter #0 (entering GL2 monitor must remain permitted) */
		0x00201420U,
		/* MRS from Apple SPRR/GXF registers (reads are permitted) */
		ARM64_MSR_VAL(3, 6, 15, 1, 0) | BIT(21) | 0U,
		ARM64_MSR_VAL(3, 6, 15, 1, 2) | BIT(21) | 1U,
		ARM64_MSR_VAL(3, 6, 15, 1, 5) | BIT(21) | 2U,
		ARM64_MSR_VAL(3, 6, 15, 1, 6) | BIT(21) | 3U,
		ARM64_MSR_VAL(3, 6, 15, 3, 0) | BIT(21) | 4U,
		ARM64_MSR_VAL(3, 6, 15, 8, 0) | BIT(21) | 5U,
		ARM64_MSR_VAL(3, 6, 15, 8, 1) | BIT(21) | 6U,
		ARM64_MSR_VAL(3, 6, 15, 8, 2) | BIT(21) | 7U,
		ARM64_MSR_VAL(3, 6, 15, 10, 2) | BIT(21) | 8U,
		/* Adjacent op2/CRm encodings that are not SPRR/GXF */
		ARM64_MSR_VAL(3, 6, 15, 1, 1) | 0U,
		ARM64_MSR_VAL(3, 6, 15, 1, 3) | 0U,
		ARM64_MSR_VAL(3, 6, 15, 1, 4) | 0U,
		ARM64_MSR_VAL(3, 6, 15, 8, 3) | 0U,
		/* _EL12 aliases (guest EL1 bank, not host EL2) */
		ARM64_MSR_VAL(3, 5, 2, 0, 0) | 0U,
		ARM64_MSR_VAL(3, 5, 1, 0, 0) | 0U,
		ARM64_MSR_VAL(3, 5, 12, 0, 0) | 0U,
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(allowed); i++)
		KUNIT_EXPECT_NULL_MSG(test,
				      arm64_insn_match_table(allowed[i], tbl,
							     ARM64_INSN_RULE_ANY),
				      "unexpected match for allowed[%zu]=%#010x",
				      i, allowed[i]);
}

static struct kunit_case apple_insn_rules_test_cases[] = {
	KUNIT_CASE(apple_insn_rules_all_entries_test),
	KUNIT_CASE(apple_insn_rules_vhe_coverage_test),
	KUNIT_CASE(apple_insn_rules_class_split_test),
	KUNIT_CASE(apple_insn_rules_near_misses_test),
	{}
};

static struct kunit_suite apple_insn_rules_test_suite = {
	.name = "arm64-apple-insn-rules",
	.test_cases = apple_insn_rules_test_cases,
};

kunit_test_suite(apple_insn_rules_test_suite);
