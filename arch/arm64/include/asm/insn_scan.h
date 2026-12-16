/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Freestanding AArch64 table-driven instruction scanner.
 *
 * Shared between the Linux kernel, host build-time verification tools,
 * and freestanding hypervisor/monitor code. Keep this header free of
 * kernel-only dependencies when built outside __KERNEL__.
 */
#ifndef __ASM_INSN_SCAN_H
#define __ASM_INSN_SCAN_H

#ifdef __KERNEL__
#include <linux/types.h>
#else
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#endif

/**
 * ARM64_INSN_RULE_FORBID - Rule class for instructions that must never appear
 *                          in kernel-executable memory.
 * ARM64_INSN_RULE_REPORT - Rule class for instructions blocked by the platform
 *                          at run time; reported for audit or defence in depth
 *                          without refusing execution unless selected.
 * ARM64_INSN_RULE_ANY    - Selector matching any rule class.
 */
#define ARM64_INSN_RULE_FORBID		(1U << 0)
#define ARM64_INSN_RULE_REPORT		(1U << 1)
#define ARM64_INSN_RULE_ANY		(ARM64_INSN_RULE_FORBID |	\
					 ARM64_INSN_RULE_REPORT)

/*
 * AArch64 system instruction encodings (32-bit little-endian words):
 *
 *   MSR  (register): 1101 0101 00 0 op0[1:0] op1[2:0] CRn[3:0] CRm[3:0] op2[2:0] Rt[4:0]
 *   MSRR (128-bit):  1101 0101 01 0 op0[1:0] op1[2:0] CRn[3:0] CRm[3:0] op2[2:0] Rt[4:0]
 *   SYS  (op0 = 1):  1101 0101 00 0 01       op1[2:0] CRn[3:0] CRm[3:0] op2[2:0] Rt[4:0]
 *
 * Bits [4:0] (Rt) are masked out so writes from any register match.
 */
#define ARM64_INSN_SYS_MASK		0xffffffe0U

#define ARM64_MSR_VAL(op0, op1, crn, crm, op2)				\
	(0xd5000000U |							\
	 (((uint32_t)(op0) & 0x3U) << 19) |				\
	 (((uint32_t)(op1) & 0x7U) << 16) |				\
	 (((uint32_t)(crn) & 0xfU) << 12) |				\
	 (((uint32_t)(crm) & 0xfU) << 8)  |				\
	 (((uint32_t)(op2) & 0x7U) << 5))

#define ARM64_MSRR_VAL(op0, op1, crn, crm, op2)				\
	(0xd5400000U |							\
	 (((uint32_t)(op0) & 0x3U) << 19) |				\
	 (((uint32_t)(op1) & 0x7U) << 16) |				\
	 (((uint32_t)(crn) & 0xfU) << 12) |				\
	 (((uint32_t)(crm) & 0xfU) << 8)  |				\
	 (((uint32_t)(op2) & 0x7U) << 5))

#define ARM64_MSR_RULE_FLAGS(rname, rflags, op0, op1, crn, crm, op2)	\
	{								\
		.mask	= ARM64_INSN_SYS_MASK,				\
		.value	= ARM64_MSR_VAL(op0, op1, crn, crm, op2),	\
		.flags	= (rflags),					\
		.name	= (rname),					\
	}

#define ARM64_MSRR_RULE_FLAGS(rname, rflags, op0, op1, crn, crm, op2)	\
	{								\
		.mask	= ARM64_INSN_SYS_MASK,				\
		.value	= ARM64_MSRR_VAL(op0, op1, crn, crm, op2),	\
		.flags	= (rflags),					\
		.name	= (rname),					\
	}

#define ARM64_SYS_RULE_FLAGS(rname, rflags, op1, crn, crm, op2)		\
	ARM64_MSR_RULE_FLAGS(rname, rflags, 1, op1, crn, crm, op2)

#define ARM64_MSR_RULE(rname, op0, op1, crn, crm, op2)			\
	ARM64_MSR_RULE_FLAGS(rname, ARM64_INSN_RULE_FORBID,		\
			     op0, op1, crn, crm, op2)

#define ARM64_MSRR_RULE(rname, op0, op1, crn, crm, op2)			\
	ARM64_MSRR_RULE_FLAGS(rname, ARM64_INSN_RULE_FORBID,		\
			      op0, op1, crn, crm, op2)

#define ARM64_SYS_RULE(rname, op1, crn, crm, op2)			\
	ARM64_SYS_RULE_FLAGS(rname, ARM64_INSN_RULE_FORBID,		\
			     op1, crn, crm, op2)

/**
 * struct arm64_insn_rule - Mask/value rule matching a classified A64 instruction
 * @mask:  Bitmask applied to the 32-bit little-endian instruction word.
 * @value: Expected value of (insn & @mask) for a match; must satisfy
 *         (@value & ~@mask) == 0.
 * @flags: Bitmask of ARM64_INSN_RULE_* class flags for consumer selection.
 * @name:  Human-readable name of the matched instruction or system register.
 */
struct arm64_insn_rule {
	uint32_t mask;
	uint32_t value;
	uint32_t flags;
	const char *name;
};

/**
 * struct arm64_insn_table - Collection of classified instruction rules
 * @rules:      Pointer to an array of @count instruction rules.
 * @count:      Number of entries in @rules.
 * @fast_mask:  Optional coarse pre-filter mask common to every entry in @rules
 *              (0 disables pre-filtering). When non-zero, every rule must have
 *              (@rule->mask & @fast_mask) == @fast_mask and
 *              (@rule->value & @fast_mask) == @fast_value.
 * @fast_value: Expected value of (insn & @fast_mask) before scanning @rules.
 */
struct arm64_insn_table {
	const struct arm64_insn_rule *rules;
	size_t count;
	uint32_t fast_mask;
	uint32_t fast_value;
};

/**
 * struct arm64_insn_scan_hit - Details of a matched instruction
 * @offset: Byte offset from the start of the scanned buffer (4-byte aligned).
 * @insn:   Matching 32-bit A64 instruction word in host integer order.
 * @rule:   Pointer to the first rule in the table(s) that matched @insn.
 */
struct arm64_insn_scan_hit {
	size_t offset;
	uint32_t insn;
	const struct arm64_insn_rule *rule;
};

/*
 * Architectural Arm table of translation-control, vector-base, stage-2,
 * hypervisor-configuration, and unpermissioned set/way cache invalidation
 * writes reachable from EL2 with VHE (HCR_EL2.E2H == 1).
 */
extern const struct arm64_insn_table arm64_vhe_sysreg_forbidden_table;

/**
 * arm64_insn_match_table - Match a single A64 instruction against a table
 * @insn:      32-bit A64 instruction word in host integer order.
 * @table:     Table of classified instruction rules.
 * @flag_mask: Bitmask of ARM64_INSN_RULE_* classes to match against.
 *
 * Return: Pointer to the matching rule, or NULL if @insn is permitted.
 */
const struct arm64_insn_rule *
arm64_insn_match_table(uint32_t insn, const struct arm64_insn_table *table,
		       uint32_t flag_mask);

/**
 * arm64_insn_match_tables - Match a single A64 instruction against tables
 * @insn:      32-bit A64 instruction word in host integer order.
 * @tables:    Array of @nr_tables table pointers to consult in order.
 * @nr_tables: Number of table pointers in @tables.
 * @flag_mask: Bitmask of ARM64_INSN_RULE_* classes to match against.
 *
 * Return: Pointer to the first matching rule, or NULL if @insn is permitted.
 */
const struct arm64_insn_rule *
arm64_insn_match_tables(uint32_t insn,
			const struct arm64_insn_table *const *tables,
			size_t nr_tables, uint32_t flag_mask);

/**
 * arm64_insn_scan_table - Scan a byte range against one rule table
 * @buf:       Pointer to the start of the executable range to scan.
 * @len:       Length in bytes; only complete 4-byte aligned words are inspected.
 * @table:     Table of classified instruction rules.
 * @flag_mask: Bitmask of ARM64_INSN_RULE_* classes to match against.
 * @hit:       Optional output structure populated with the first match.
 *
 * Return: true if a matching instruction was found, false if clean.
 */
bool arm64_insn_scan_table(const void *buf, size_t len,
			   const struct arm64_insn_table *table,
			   uint32_t flag_mask,
			   struct arm64_insn_scan_hit *hit);

/**
 * arm64_insn_scan_tables - Scan a byte range against multiple rule tables
 * @buf:       Pointer to the start of the executable range to scan.
 * @len:       Length in bytes; only complete 4-byte aligned words are inspected.
 * @tables:    Array of @nr_tables table pointers checked at each 4-byte offset.
 * @nr_tables: Number of table pointers in @tables.
 * @flag_mask: Bitmask of ARM64_INSN_RULE_* classes to match against.
 * @hit:       Optional output structure populated with the first match.
 *
 * Return: true if a matching instruction was found, false if clean.
 */
bool arm64_insn_scan_tables(const void *buf, size_t len,
			    const struct arm64_insn_table *const *tables,
			    size_t nr_tables, uint32_t flag_mask,
			    struct arm64_insn_scan_hit *hit);

#endif /* __ASM_INSN_SCAN_H */
