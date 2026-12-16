// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple Silicon opt-in advisory text-protection backend.
 *
 * Supplies apple_gl2_policy_table to the generic arm64_text_protect
 * software scanner when explicitly enabled via apple_text_protect=1.
 *
 * Until a GL2 monitor backend replaces these callbacks and performs the
 * text writes and PTE permission updates itself (returning
 * ARM64_TEXT_PROTECT_HANDLED), this backend is advisory only and stays
 * disabled unless opted in on the kernel command line.
 */

#define pr_fmt(fmt) "apple_text_protect: " fmt

#include <linux/array_size.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kstrtox.h>
#include <linux/printk.h>

#include <asm/apple_insn_rules.h>
#include <asm/apple_sprr.h>
#include <asm/text-protect.h>
#include <asm/virt.h>

static bool apple_tp_enable __initdata;

static int __init apple_text_protect_parse(char *str)
{
	if (!str)
		return -EINVAL;
	return kstrtobool(str, &apple_tp_enable);
}
early_param("apple_text_protect", apple_text_protect_parse);

/*
 * Activate after boot-time and system-wide alternatives
 * (apply_alternatives_all) have finished and before core_initcall so
 * subsequent EFI runtime mappings, modules, BPF programs, and kprobes are
 * checked against the Apple GL2/SPRR policy table.
 */
static int __init apple_text_protect_init(void)
{
	static const struct arm64_insn_table *const tables[] = {
		&apple_gl2_policy_table,
	};
	int ret;

	if (!apple_tp_enable)
		return 0;

	if (!is_kernel_in_hyp_mode()) {
		pr_warn("apple_text_protect=1 ignored: kernel is not running at VHE EL2\n");
		return 0;
	}

	if (!apple_sprr_active) {
		pr_warn("apple_text_protect=1 ignored: Apple SPRR is not active\n");
		return 0;
	}

	ret = arm64_text_protect_enable_scan(tables, ARRAY_SIZE(tables),
					     ARM64_INSN_RULE_FORBID,
					     ARM64_INSN_RULE_REPORT);
	if (ret)
		pr_warn("failed to enable advisory Apple GL2/SPRR scanner: %d\n",
			ret);

	return 0;
}
pure_initcall(apple_text_protect_init);
