// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the arm64 table-driven forbidden-instruction scanner.
 */

#include <kunit/test.h>
#include <linux/string.h>

#include <asm/byteorder.h>
#include <asm/insn.h>
#include <asm/insn_scan.h>

#define KUNIT_MSR_ENC(op0, op1, crn, crm, op2, rt)			\
	(ARM64_MSR_VAL(op0, op1, crn, crm, op2) | ((u32)(rt) & 0x1fU))

#define KUNIT_MSRR_ENC(op0, op1, crn, crm, op2, rt)			\
	(ARM64_MSRR_VAL(op0, op1, crn, crm, op2) | ((u32)(rt) & 0x1fU))

static void insn_scan_test_vhe_table_entries(struct kunit *test)
{
	const struct arm64_insn_table *tab = &arm64_vhe_sysreg_forbidden_table;
	static const u32 regs[] = { 0, 1, 15, 30, 31 };
	__le32 buf[6];
	size_t i, r;

	KUNIT_ASSERT_GT(test, tab->count, (size_t)0);

	for (i = 0; i < tab->count; i++) {
		const struct arm64_insn_rule *rule = &tab->rules[i];

		KUNIT_EXPECT_NOT_NULL(test, rule->name);
		KUNIT_EXPECT_NE(test, rule->flags, 0U);
		KUNIT_EXPECT_EQ(test, rule->value & ~rule->mask, 0U);
		if (tab->fast_mask) {
			KUNIT_EXPECT_EQ(test, rule->mask & tab->fast_mask,
					tab->fast_mask);
			KUNIT_EXPECT_EQ(test, rule->value & tab->fast_mask,
					tab->fast_value);
		}

		for (r = 0; r < ARRAY_SIZE(regs); r++) {
			u32 insn = rule->value | (regs[r] & ~rule->mask);
			const struct arm64_insn_rule *matched;
			struct arm64_insn_scan_hit hit = { };

			matched = arm64_insn_match_table(insn, tab,
							 ARM64_INSN_RULE_FORBID);
			KUNIT_EXPECT_PTR_EQ_MSG(test, matched, rule,
						"rule %s rt=%u insn=%#010x",
						rule->name, regs[r], insn);
			KUNIT_EXPECT_NULL(test,
					  arm64_insn_match_table(insn, tab,
								 ARM64_INSN_RULE_REPORT));

			buf[0] = cpu_to_le32(aarch64_insn_gen_nop());
			buf[1] = cpu_to_le32(aarch64_insn_gen_nop());
			buf[2] = cpu_to_le32(aarch64_insn_gen_nop());
			buf[3] = cpu_to_le32(insn);
			buf[4] = cpu_to_le32(aarch64_insn_gen_nop());
			buf[5] = cpu_to_le32(aarch64_insn_gen_nop());

			KUNIT_EXPECT_TRUE(test,
					  arm64_insn_scan_table(buf,
								sizeof(buf),
								tab,
								ARM64_INSN_RULE_FORBID,
								&hit));
			KUNIT_EXPECT_EQ(test, hit.offset, (size_t)12);
			KUNIT_EXPECT_EQ(test, hit.insn, insn);
			KUNIT_EXPECT_PTR_EQ(test, hit.rule, rule);
		}
	}
}

static bool table_contains(const struct arm64_insn_table *tab, u32 insn)
{
	size_t i;

	for (i = 0; i < tab->count; i++) {
		if ((insn & tab->rules[i].mask) == tab->rules[i].value)
			return true;
	}
	return false;
}

static void insn_scan_test_vhe_near_misses(struct kunit *test)
{
	const struct arm64_insn_table *tab = &arm64_vhe_sysreg_forbidden_table;
	static const u32 allowed_insns[] = {
		/* _EL12 guest-bank aliases (op1 = 5): permitted under VHE */
		KUNIT_MSR_ENC(3, 5,  2, 0, 0, 0),  /* TTBR0_EL12 */
		KUNIT_MSR_ENC(3, 5,  2, 0, 1, 1),  /* TTBR1_EL12 */
		KUNIT_MSRR_ENC(3, 5, 2, 0, 0, 2),  /* MSRR TTBR0_EL12 */
		KUNIT_MSRR_ENC(3, 5, 2, 0, 1, 4),  /* MSRR TTBR1_EL12 */
		KUNIT_MSR_ENC(3, 5,  2, 0, 2, 3),  /* TCR_EL12 */
		KUNIT_MSR_ENC(3, 5,  2, 0, 3, 4),  /* TCR2_EL12 */
		KUNIT_MSR_ENC(3, 5,  1, 0, 0, 5),  /* SCTLR_EL12 */
		KUNIT_MSR_ENC(3, 5,  1, 0, 3, 6),  /* SCTLR2_EL12 */
		KUNIT_MSR_ENC(3, 5, 12, 0, 0, 7),  /* VBAR_EL12 */
		KUNIT_MSR_ENC(3, 5, 10, 2, 0, 8),  /* MAIR_EL12 */
		KUNIT_MSR_ENC(3, 5, 10, 3, 0, 9),  /* AMAIR_EL12 */
		KUNIT_MSR_ENC(3, 5, 10, 2, 2, 10), /* PIRE0_EL12 */
		KUNIT_MSR_ENC(3, 5, 10, 2, 3, 11), /* PIR_EL12 */

		/* MSR (immediate) PSTATE writes */
		0xd50041bfU, /* msr spsel, #1 */
		0xd50342dfU, /* msr daifset, #2 */
		0xd50342ffU, /* msr daifclr, #2 */
		0xd500419fU, /* msr pan, #1 */
		0xd500407fU, /* msr uao, #0 */
		0xd503413fU, /* msr ssbs, #1 */
		0xd503415fU, /* msr dit, #1 */
		0xd503419fU, /* msr tco, #1 */

		/* Safe SYS instructions (VA-checked/clean DC, IC, TLBI, AT) */
		KUNIT_MSR_ENC(1, 0, 7,  6, 1, 0),  /* dc ivac, x0 */
		KUNIT_MSR_ENC(1, 0, 7, 14, 2, 0),  /* dc cisw, x0 */
		KUNIT_MSR_ENC(1, 0, 7, 14, 1, 0),  /* dc civac, x0 */
		KUNIT_MSR_ENC(1, 0, 7, 10, 1, 0),  /* dc cvac, x0 */
		KUNIT_MSR_ENC(1, 3, 7,  4, 1, 0),  /* dc zva, x0 */
		KUNIT_MSR_ENC(1, 0, 7,  5, 0, 31), /* ic iallu */
		KUNIT_MSR_ENC(1, 0, 8,  3, 0, 31), /* tlbi vmalle1is */
		KUNIT_MSR_ENC(1, 0, 7,  8, 0, 0),  /* at s1e1r, x0 */

		/* Common non-system instructions */
		0xd503201fU, /* nop */
		0xd5033fdfU, /* isb */
		0xd5033f9fU, /* dsb sy */
	};
	size_t i;
	int bit;

	for (i = 0; i < ARRAY_SIZE(allowed_insns); i++)
		KUNIT_EXPECT_NULL_MSG(test,
				      arm64_insn_match_table(allowed_insns[i],
							     tab,
							     ARM64_INSN_RULE_ANY),
				      "allowed_insns[%zu]=%#010x matched",
				      i, allowed_insns[i]);

	for (i = 0; i < tab->count; i++) {
		u32 base = tab->rules[i].value;
		u32 read_form = base | BIT(21); /* MRS / MRRS / SYSL */

		KUNIT_EXPECT_NULL_MSG(test,
				      arm64_insn_match_table(read_form, tab,
							     ARM64_INSN_RULE_ANY),
				      "read form %#010x of %s matched",
				      read_form, tab->rules[i].name);

		for (bit = 5; bit < 32; bit++) {
			u32 mutated = base ^ BIT(bit);

			if (table_contains(tab, mutated))
				continue;
			KUNIT_EXPECT_NULL_MSG(test,
					      arm64_insn_match_table(mutated,
								     tab,
								     ARM64_INSN_RULE_ANY),
					      "mutated %#010x (bit %d of %s) matched",
					      mutated, bit,
					      tab->rules[i].name);
		}
	}
}

static void insn_scan_test_classes_and_multi_table(struct kunit *test)
{
	static const struct arm64_insn_rule custom_rules[] = {
		{
			.mask = 0xffe0001fU,
			.value = 0xd4000002U, /* HVC #imm16 */
			.flags = ARM64_INSN_RULE_REPORT,
			.name = "HVC",
		},
		{
			.mask = 0xffe0001fU,
			.value = 0xd4000003U, /* SMC #imm16 */
			.flags = ARM64_INSN_RULE_FORBID,
			.name = "SMC",
		},
	};
	static const struct arm64_insn_table custom_table = {
		.rules = custom_rules,
		.count = ARRAY_SIZE(custom_rules),
	};
	const struct arm64_insn_table *tables[] = {
		&arm64_vhe_sysreg_forbidden_table,
		&custom_table,
	};
	__le32 buf[4];
	struct arm64_insn_scan_hit hit = { };

	buf[0] = cpu_to_le32(aarch64_insn_gen_nop());
	buf[1] = cpu_to_le32(0xd4000022U); /* hvc #1 (REPORT) */
	buf[2] = cpu_to_le32(0xd4000023U); /* smc #1 (FORBID) */
	buf[3] = cpu_to_le32(arm64_vhe_sysreg_forbidden_table.rules[0].value);

	/* Selecting FORBID skips the REPORT-class HVC and hits SMC at offset 8. */
	KUNIT_EXPECT_TRUE(test,
			  arm64_insn_scan_tables(buf, sizeof(buf), tables,
						 ARRAY_SIZE(tables),
						 ARM64_INSN_RULE_FORBID, &hit));
	KUNIT_EXPECT_EQ(test, hit.offset, (size_t)8);
	KUNIT_EXPECT_PTR_EQ(test, hit.rule, &custom_rules[1]);

	/* Selecting REPORT hits HVC at offset 4. */
	KUNIT_EXPECT_TRUE(test,
			  arm64_insn_scan_tables(buf, sizeof(buf), tables,
						 ARRAY_SIZE(tables),
						 ARM64_INSN_RULE_REPORT, &hit));
	KUNIT_EXPECT_EQ(test, hit.offset, (size_t)4);
	KUNIT_EXPECT_PTR_EQ(test, hit.rule, &custom_rules[0]);

	/* Selecting ANY hits the earliest matching word (HVC at offset 4). */
	KUNIT_EXPECT_TRUE(test,
			  arm64_insn_scan_tables(buf, sizeof(buf), tables,
						 ARRAY_SIZE(tables),
						 ARM64_INSN_RULE_ANY, &hit));
	KUNIT_EXPECT_EQ(test, hit.offset, (size_t)4);
	KUNIT_EXPECT_PTR_EQ(test, hit.rule, &custom_rules[0]);

	/* Zero flag mask matches nothing. */
	KUNIT_EXPECT_FALSE(test,
			   arm64_insn_scan_tables(buf, sizeof(buf), tables,
						  ARRAY_SIZE(tables), 0, &hit));
}

static void insn_scan_test_unaligned_and_bounds(struct kunit *test)
{
	const struct arm64_insn_table *tab = &arm64_vhe_sysreg_forbidden_table;
	u32 forbidden = tab->rules[0].value | 3U;
	__le32 forbidden_le = cpu_to_le32(forbidden);
	u8 buf[16];
	size_t shift, len;
	__le32 multi[4];
	struct arm64_insn_scan_hit hit = { };

	for (shift = 1; shift <= 3; shift++) {
		memset(buf, 0, sizeof(buf));
		memcpy(buf + shift, &forbidden_le, sizeof(forbidden_le));
		KUNIT_EXPECT_FALSE_MSG(test,
				       arm64_insn_scan_table(buf, sizeof(buf),
							     tab,
							     ARM64_INSN_RULE_ANY,
							     &hit),
				       "unaligned shift=%zu matched", shift);
	}

	memset(buf, 0, sizeof(buf));
	memcpy(buf, &forbidden_le, sizeof(forbidden_le));
	for (len = 0; len < 4; len++)
		KUNIT_EXPECT_FALSE_MSG(test,
				       arm64_insn_scan_table(buf, len, tab,
							     ARM64_INSN_RULE_ANY,
							     &hit),
				       "truncated len=%zu matched", len);

	memset(buf, 0, sizeof(buf));
	memcpy(buf + 4, &forbidden_le, sizeof(forbidden_le));
	for (len = 4; len < 8; len++)
		KUNIT_EXPECT_FALSE_MSG(test,
				       arm64_insn_scan_table(buf, len, tab,
							     ARM64_INSN_RULE_ANY,
							     &hit),
				       "trailing truncated len=%zu matched", len);

	multi[0] = cpu_to_le32(aarch64_insn_gen_nop());
	multi[1] = cpu_to_le32(tab->rules[0].value | 1U);
	multi[2] = cpu_to_le32(tab->rules[1].value | 2U);
	multi[3] = cpu_to_le32(aarch64_insn_gen_nop());

	KUNIT_EXPECT_TRUE(test,
			  arm64_insn_scan_table(multi, sizeof(multi), tab,
						ARM64_INSN_RULE_ANY, &hit));
	KUNIT_EXPECT_EQ(test, hit.offset, (size_t)4);
	KUNIT_EXPECT_PTR_EQ(test, hit.rule, &tab->rules[0]);
	KUNIT_EXPECT_TRUE(test,
			  arm64_insn_scan_table(multi, sizeof(multi), tab,
						ARM64_INSN_RULE_ANY, NULL));
}

static struct kunit_case insn_scan_test_cases[] = {
	KUNIT_CASE(insn_scan_test_vhe_table_entries),
	KUNIT_CASE(insn_scan_test_vhe_near_misses),
	KUNIT_CASE(insn_scan_test_classes_and_multi_table),
	KUNIT_CASE(insn_scan_test_unaligned_and_bounds),
	{}
};

static struct kunit_suite insn_scan_test_suite = {
	.name = "arm64_insn_scan",
	.test_cases = insn_scan_test_cases,
};

kunit_test_suite(insn_scan_test_suite);
