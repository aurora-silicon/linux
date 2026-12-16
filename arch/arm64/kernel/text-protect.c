// SPDX-License-Identifier: GPL-2.0-only
/*
 * Architecture-level executable kernel text protection funnel and built-in
 * advisory table-driven software scanner backend for arm64.
 */

#define pr_fmt(fmt) "arm64_text_protect: " fmt

#include <linux/array_size.h>
#include <linux/atomic.h>
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kprobes.h>
#include <linux/kstrtox.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <asm/byteorder.h>
#include <asm/insn_scan.h>
#include <asm/page.h>
#include <asm/text-protect.h>
#include <asm/virt.h>

#define ARM64_TEXT_PROTECT_MAX_TABLES	8

DEFINE_STATIC_KEY_FALSE(arm64_text_protect_key);

static DEFINE_MUTEX(scan_init_lock);
static const struct arm64_text_protect_ops *active_ops;
static const struct arm64_insn_table *scan_tables[ARM64_TEXT_PROTECT_MAX_TABLES];
static size_t scan_nr_tables;
static u32 scan_enforce_mask;
static u32 scan_report_mask;
static bool text_protect_scan_cmdline __initdata;

static int __init text_protect_parse_scan(char *str)
{
	if (!str)
		return -EINVAL;
	return kstrtobool(str, &text_protect_scan_cmdline);
}
early_param("arm64_text_protect_scan", text_protect_parse_scan);

static int notrace __kprobes sw_check_word(const char *op, const void *addr,
					   size_t offset, u32 insn)
{
	const struct arm64_insn_rule *rule;

	rule = arm64_insn_match_tables(insn, scan_tables, scan_nr_tables,
				       scan_enforce_mask | scan_report_mask);
	if (!rule)
		return 0;

	if (rule->flags & scan_enforce_mask) {
		pr_err_ratelimited("refused %s at %p+%#zx: %#010x (%s)\n",
				   op, addr, offset, insn, rule->name);
		return -EPERM;
	}

	pr_info_ratelimited("reported %s at %p+%#zx: %#010x (%s)\n",
			    op, addr, offset, insn, rule->name);
	return 0;
}

static int notrace __kprobes sw_scan_buffer(const char *op, const void *label,
					    const void *buf, size_t len)
{
	const u8 *bytes = buf;
	size_t pos = 0;
	u32 combined = scan_enforce_mask | scan_report_mask;

	while (pos + 4 <= len) {
		struct arm64_insn_scan_hit hit;

		if (!arm64_insn_scan_tables(bytes + pos, len - pos, scan_tables,
					    scan_nr_tables, combined, &hit))
			return 0;

		if (hit.rule->flags & scan_enforce_mask) {
			pr_err_ratelimited("refused %s at %p+%#zx: %#010x (%s)\n",
					   op, label, pos + hit.offset,
					   hit.insn, hit.rule->name);
			return -EPERM;
		}

		pr_info_ratelimited("reported %s at %p+%#zx: %#010x (%s)\n",
				    op, label, pos + hit.offset, hit.insn,
				    hit.rule->name);
		pos += hit.offset + 4;
	}

	return 0;
}

/*
 * Guard against partial-word writes (< 4 bytes or trailing len & 3 bytes)
 * combining with existing bytes in executable memory to form a matched
 * 32-bit instruction word.
 */
static int notrace __kprobes sw_check_partial_tail(const char *op, void *dst,
						   size_t aligned_len,
						   const void *tail_src,
						   size_t rem)
{
	u8 merged[4];
	u32 word;

	if (copy_from_kernel_nofault(merged, (const u8 *)dst + aligned_len,
				     sizeof(merged)))
		return -EFAULT;

	memcpy(merged, tail_src, rem);
	word = (u32)merged[0] | ((u32)merged[1] << 8) |
	       ((u32)merged[2] << 16) | ((u32)merged[3] << 24);
	return sw_check_word(op, dst, aligned_len, word);
}

static int notrace __kprobes sw_write_insn(void *addr, u32 insn)
{
	return sw_check_word("insn write", addr, 0, insn);
}

static int notrace __kprobes sw_write_literal_u64(void *addr, u64 val)
{
	__le64 le = cpu_to_le64(val);

	return sw_scan_buffer("u64 literal", addr, &le, sizeof(le));
}

static int notrace __kprobes sw_copy_insn(void *dst, const void *src, size_t len)
{
	size_t aligned_len = len & ~(size_t)3;
	size_t rem = len & (size_t)3;
	int ret;

	if (aligned_len) {
		ret = sw_scan_buffer("text copy", dst, src, aligned_len);
		if (ret)
			return ret;
	}

	if (rem)
		return sw_check_partial_tail("partial text copy", dst,
					     aligned_len,
					     (const u8 *)src + aligned_len,
					     rem);

	return 0;
}

static int notrace __kprobes sw_set_insn(void *dst, u32 insn, size_t len)
{
	size_t aligned_len = len & ~(size_t)3;
	size_t rem = len & (size_t)3;
	int ret;

	if (!len)
		return 0;

	if (aligned_len) {
		ret = sw_check_word("text fill", dst, 0, insn);
		if (ret)
			return ret;
	}

	if (rem) {
		__le32 le = cpu_to_le32(insn);

		return sw_check_partial_tail("partial text fill", dst,
					     aligned_len, &le, rem);
	}

	return 0;
}

static int notrace __kprobes sw_check_patch_batch(void *addrs[],
						  const u32 insns[], int cnt)
{
	int i, ret;

	for (i = 0; i < cnt; i++) {
		ret = sw_check_word("batch patch", addrs[i], 0, insns[i]);
		if (ret)
			return ret;
	}

	return 0;
}

static int sw_prepare_exec(unsigned long addr, size_t len)
{
	return sw_scan_buffer("exec mapping", (const void *)addr,
			      (const void *)addr, len);
}

static int sw_check_exec_phys(phys_addr_t phys, size_t len)
{
	void *vaddr;
	int ret;

	vaddr = memremap(phys, len, MEMREMAP_WB);
	if (!vaddr) {
		pr_err_ratelimited("cannot map phys %pa+%#zx to scan executable range\n",
				   &phys, len);
		return -ENOMEM;
	}

	ret = sw_scan_buffer("phys exec range", vaddr, vaddr, len);
	memunmap(vaddr);
	return ret;
}

static const struct arm64_text_protect_ops arm64_text_protect_sw_ops = {
	.write_insn		= sw_write_insn,
	.write_literal_u64	= sw_write_literal_u64,
	.copy_insn		= sw_copy_insn,
	.set_insn		= sw_set_insn,
	.check_patch_batch	= sw_check_patch_batch,
	.prepare_exec		= sw_prepare_exec,
	.check_exec_phys	= sw_check_exec_phys,
};

int arm64_text_protect_register_ops(const struct arm64_text_protect_ops *ops)
{
	if (!ops || !ops->write_insn || !ops->write_literal_u64 ||
	    !ops->copy_insn || !ops->set_insn || !ops->check_patch_batch ||
	    !ops->prepare_exec || !ops->check_exec_phys)
		return -EINVAL;

	if (cmpxchg(&active_ops, NULL, ops))
		return -EBUSY;

	static_branch_enable(&arm64_text_protect_key);
	return 0;
}

int arm64_text_protect_enable_scan(const struct arm64_insn_table *const *tables,
				   size_t nr_tables, u32 enforce_mask,
				   u32 report_mask)
{
	size_t i, total_rules = 0;
	int ret;

	if (!tables || !nr_tables || nr_tables > ARM64_TEXT_PROTECT_MAX_TABLES)
		return -EINVAL;
	if (!(enforce_mask | report_mask))
		return -EINVAL;

	mutex_lock(&scan_init_lock);
	if (READ_ONCE(active_ops)) {
		mutex_unlock(&scan_init_lock);
		return -EBUSY;
	}

	for (i = 0; i < nr_tables; i++) {
		if (!tables[i] || !tables[i]->rules || !tables[i]->count) {
			mutex_unlock(&scan_init_lock);
			return -EINVAL;
		}
		scan_tables[i] = tables[i];
		total_rules += tables[i]->count;
	}
	scan_nr_tables = nr_tables;
	scan_enforce_mask = enforce_mask;
	scan_report_mask = report_mask & ~enforce_mask;

	ret = arm64_text_protect_register_ops(&arm64_text_protect_sw_ops);
	mutex_unlock(&scan_init_lock);

	if (!ret)
		pr_info("advisory software instruction scanner active (%zu table(s), %zu rules, enforce=%#x report=%#x)\n",
			nr_tables, total_rules, enforce_mask,
			report_mask & ~enforce_mask);
	return ret;
}

int notrace __kprobes __arm64_text_protect_write_insn(void *addr, u32 insn)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->write_insn(addr, insn);
}

int notrace __kprobes __arm64_text_protect_write_literal_u64(void *addr,
							     u64 val)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->write_literal_u64(addr, val);
}

int notrace __kprobes __arm64_text_protect_copy_insn(void *dst, const void *src,
						     size_t len)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->copy_insn(dst, src, len);
}

int notrace __kprobes __arm64_text_protect_set_insn(void *dst, u32 insn,
						    size_t len)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->set_insn(dst, insn, len);
}

int notrace __kprobes __arm64_text_protect_check_patch_batch(void *addrs[],
							     const u32 insns[],
							     int cnt)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->check_patch_batch(addrs, insns, cnt);
}

int __arm64_text_protect_prepare_exec(unsigned long addr, size_t len)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->prepare_exec(addr, len);
}

int __arm64_text_protect_check_exec_phys(phys_addr_t phys, size_t len)
{
	const struct arm64_text_protect_ops *ops = READ_ONCE(active_ops);

	if (!ops)
		return 0;
	return ops->check_exec_phys(phys, len);
}

/*
 * Opt-in generic activation via arm64_text_protect_scan=1 after boot-time
 * and system-wide alternatives (apply_alternatives_all) have finished and
 * before core_initcall (EFI runtime checks, modules, BPF, kprobes).
 */
static int __init arm64_text_protect_init(void)
{
	static const struct arm64_insn_table *const vhe_tables[] = {
		&arm64_vhe_sysreg_forbidden_table,
	};

	if (!text_protect_scan_cmdline || READ_ONCE(active_ops))
		return 0;

	if (!is_kernel_in_hyp_mode()) {
		pr_warn("arm64_text_protect_scan=1 ignored: kernel is not running at VHE EL2\n");
		return 0;
	}

	arm64_text_protect_enable_scan(vhe_tables, ARRAY_SIZE(vhe_tables),
				       ARM64_INSN_RULE_FORBID, 0);
	return 0;
}
pure_initcall(arm64_text_protect_init);
