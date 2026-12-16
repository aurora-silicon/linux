// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon page-table monitor backend selection.
 *
 * Bridges the apple_ptmon= kernel parameter onto CONFIG_ARM64_PGTABLE_WRITE_HOOKS.
 * Currently supports apple_ptmon=audit via the generic arm64 audit backend; the
 * GL2 monitor backend will register its struct arm64_pgtable_write_ops here.
 */

#define pr_fmt(fmt) "apple_ptmon: " fmt

#include <linux/errno.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/string.h>

#include <asm/pgtable-hooks.h>

#define APPLE_PTMON_RESTRICTIONS	(ARM64_PGTABLE_NO_TABLE_ATTRS | \
					 ARM64_PGTABLE_NO_CONT_BIT | \
					 ARM64_PGTABLE_NO_PUD_BLOCK | \
					 ARM64_PGTABLE_PAGE_SIZED_PGD)

static int __init early_apple_ptmon(char *arg)
{
	if (!arg)
		return -EINVAL;

	if (!strcmp(arg, "audit")) {
		arm64_pgtable_audit_request();
		return 0;
	}

	if (!strcmp(arg, "audit-selftest") || !strcmp(arg, "audit_selftest")) {
		arm64_pgtable_audit_request_selftest();
		return 0;
	}

	if (!strcmp(arg, "audit-strict") || !strcmp(arg, "audit_strict")) {
		arm64_pgtable_write_hooks_restrict(APPLE_PTMON_RESTRICTIONS);
		arm64_pgtable_request_reserved_va(PMD_SIZE, PMD_SIZE);
		arm64_pgtable_audit_request();
		return 0;
	}

	if (!strcmp(arg, "audit-strict-selftest") ||
	    !strcmp(arg, "audit_strict_selftest")) {
		arm64_pgtable_write_hooks_restrict(APPLE_PTMON_RESTRICTIONS);
		arm64_pgtable_request_reserved_va(PMD_SIZE, PMD_SIZE);
		arm64_pgtable_audit_request_selftest();
		return 0;
	}

	if (!strcmp(arg, "off"))
		return 0;

	pr_warn("unknown mode '%s'\n", arg);
	return -EINVAL;
}
early_param("apple_ptmon", early_apple_ptmon);
