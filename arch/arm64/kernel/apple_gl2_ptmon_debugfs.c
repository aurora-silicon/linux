// SPDX-License-Identifier: GPL-2.0-only
/*
 * Debugfs diagnostics for the Apple Silicon GL2 monitor backend.
 *
 * Exposes /sys/kernel/debug/apple_gl2_ptmon/ with:
 *   - info:          monitor active state, mode, ABI version, features, masks
 *   - kernel_stats:  kernel-side per-op call counts and totals
 *   - monitor_stats: monitor-side per-op call counts read from RO_VIEW
 *   - last_refused:  last refused call from both kernel and monitor views
 */

#include <linux/bitfield.h>
#include <linux/cpumask.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/minmax.h>
#include <linux/seq_file.h>
#include <linux/string.h>
#include <linux/uaccess.h>

#include <asm/apple_gl2_ptmon.h>
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/time64.h>
#include <asm/arch_timer.h>
#endif
#include <asm/pgtable-hooks.h>
#include <asm/pgtable-hwdef.h>

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static u64 ptmon_ticks_to_ns(u64 ticks, u32 freq)
{
	if (!freq)
		return 0;
	return (ticks / freq) * NSEC_PER_SEC +
	       ((ticks % freq) * NSEC_PER_SEC) / freq;
}

static u64 ptmon_ticks_to_us(u64 ticks, u32 freq)
{
	return ptmon_ticks_to_ns(ticks, freq) / NSEC_PER_USEC;
}
#endif

static const char *ptmon_mode_str(u32 mode)
{
	switch (mode) {
	case GL2_PT_MODE_OFF:
		return "off";
	case GL2_PT_MODE_REGS:
		return "regs";
	case GL2_PT_MODE_FULL:
		return "full";
	default:
		return "unknown";
	}
}

static const char *ptmon_op_name_for_code(u64 op)
{
	if (op >= GL2_PT_OP_BASE) {
		const char *name = apple_gl2_ptmon_op_name((u32)(op - GL2_PT_OP_BASE));

		if (name)
			return name;
	}
	return "unknown";
}

static void ptmon_info_show_crash(struct seq_file *m,
				  const struct gl2_pt_crash_record *cr)
{
	u32 magic, cpu_slot, check_failed, vec_slot, flags;
	u64 seq, op;

	if (!cr)
		return;

	magic = READ_ONCE(cr->magic);
	seq = READ_ONCE(cr->seq);
	if (magic != GL2_PT_CRASH_MAGIC || !seq) {
		seq_puts(m, "crash_record: none\n");
		return;
	}

	cpu_slot = READ_ONCE(cr->cpu_slot);
	check_failed = READ_ONCE(cr->check_failed);
	vec_slot = READ_ONCE(cr->vector_slot);
	flags = READ_ONCE(cr->flags);
	op = READ_ONCE(cr->op);

	seq_printf(m, "crash.seq: %llu (ver=%u cpu_slot=%u)\n",
		   seq, READ_ONCE(cr->version), cpu_slot);
	seq_printf(m, "crash.vector: %#x (%s) check_failed=%u (%s) flags=%#x\n",
		   vec_slot, apple_gl2_ptmon_vec_name(vec_slot),
		   check_failed, apple_gl2_ptmon_abort_name(check_failed),
		   flags);
	seq_printf(m, "crash.op: %#llx (%s) arg0=%#llx arg1=%#llx\n",
		   op, ptmon_op_name_for_code(op),
		   READ_ONCE(cr->arg0), READ_ONCE(cr->arg1));
	seq_printf(m, "crash.esr_gl1: %#llx\n", READ_ONCE(cr->esr_gl1));
	seq_printf(m, "crash.elr_gl1: %#llx\n", READ_ONCE(cr->elr_gl1));
	seq_printf(m, "crash.far_gl1: %#llx\n", READ_ONCE(cr->far_gl1));
	seq_printf(m, "crash.spsr_gl1: %#llx\n", READ_ONCE(cr->spsr_gl1));
	seq_printf(m, "crash.aspsr_gl1: %#llx\n", READ_ONCE(cr->aspsr_gl1));
	seq_printf(m, "crash.sp_at_abort: %#llx\n", READ_ONCE(cr->sp_at_abort));
	seq_printf(m, "crash.orig_elr_gl1: %#llx\n", READ_ONCE(cr->orig_elr_gl1));
	seq_printf(m, "crash.orig_spsr_gl1: %#llx\n", READ_ONCE(cr->orig_spsr_gl1));
	seq_printf(m, "crash.tcr_at_abort: %#llx\n", READ_ONCE(cr->tcr_at_abort));
}

static void ptmon_info_show_breadcrumbs(struct seq_file *m,
					const struct gl2_pt_diag_view *dv)
{
	u32 max_cpus, cpu;

	if (!dv || READ_ONCE(dv->magic) != GL2_PT_DIAG_MAGIC)
		return;

	max_cpus = min_t(u32, READ_ONCE(dv->max_cpus), GL2_PT_MAX_CPUS);
	for (cpu = 0; cpu < max_cpus; cpu++) {
		const struct gl2_pt_cpu_diag *cd = &dv->cpus[cpu];
		u64 ent = READ_ONCE(cd->last_op_entered);
		u64 cmp = READ_ONCE(cd->last_op_completed);
		u64 ent_op = ent & GL2_PT_BREADCRUMB_OP_MASK;
		u64 cmp_op = cmp & GL2_PT_BREADCRUMB_OP_MASK;

		if (!ent && !cmp)
			continue;

		seq_printf(m, "cpu%u.breadcrumbs: entered=seq:%llu/%#llx(%s) completed=seq:%llu/%#llx(%s)%s\n",
			   cpu,
			   ent >> GL2_PT_BREADCRUMB_SEQ_SHIFT, ent_op,
			   ptmon_op_name_for_code(ent_op),
			   cmp >> GL2_PT_BREADCRUMB_SEQ_SHIFT, cmp_op,
			   ptmon_op_name_for_code(cmp_op),
			   ent != cmp ? " IN_FLIGHT" : "");
	}
}

static void ptmon_info_show_cpu_reset(struct seq_file *m,
				      const struct gl2_pt_diag_view *dv)
{
	u32 max_cpus, cpu;
	bool any = false;

	if (!apple_gl2_ptmon_has_reset_diag() ||
	    READ_ONCE(dv->magic) != GL2_PT_DIAG_MAGIC)
		return;

	max_cpus = min_t(u32, READ_ONCE(dv->max_cpus), GL2_PT_MAX_CPUS);
	for (cpu = 0; cpu < max_cpus; cpu++) {
		u64 status = READ_ONCE(dv->cpu_reset[cpu].status);
		u64 mpidr = READ_ONCE(dv->cpu_reset[cpu].mpidr);
		u32 st_byte, reason;
		u64 detail;

		if (!status && !mpidr)
			continue;

		any = true;
		st_byte = (u32)(status & GL2_PT_RESET_ST_MASK);
		reason = (u32)((status >> GL2_PT_RESET_REASON_SHIFT) & 0xFFULL);
		detail = status >> GL2_PT_RESET_DETAIL_SHIFT;

		seq_printf(m, "cpu%u.reset: status=%#llx stage=%s%s reason=%u(%s) detail=%#llx mpidr=%#llx\n",
			   cpu, status,
			   apple_gl2_ptmon_reset_st_name(st_byte),
			   (st_byte & GL2_PT_RESET_ST_FAILED) ? "+FAILED" : "",
			   reason,
			   reason ? apple_gl2_ptmon_abort_name(reason) : "none",
			   detail, mpidr);
	}
	if (!any)
		seq_puts(m, "cpu_reset: none\n");
}

static int ptmon_info_show(struct seq_file *m, void *v)
{
	u32 ver = apple_gl2_ptmon_abi_version();
	u32 mode = apple_gl2_ptmon_mode();
	const struct gl2_pt_diag_view *dv = apple_gl2_ptmon_diag_view();
	const struct gl2_pt_crash_record *cr = apple_gl2_ptmon_crash_record();
	const struct apple_gl2_ptmon_trace *tr = apple_gl2_ptmon_get_trace();
	const struct apple_gl2_ptmon_selfcheck *sc = &tr->selfcheck;
	unsigned int i;

	seq_printf(m, "active: %d\n", apple_gl2_ptmon_active() ? 1 : 0);
	seq_printf(m, "adopted: %d\n", apple_gl2_pgtable_is_adopted() ? 1 : 0);
	seq_printf(m, "reached_stage: %s\n",
		   apple_gl2_ptmon_stage_name(tr->reached));
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	seq_printf(m, "debug_stop_stage: %s\n",
		   apple_gl2_ptmon_stop_stage_name());
	seq_printf(m, "debug_arm_mode: %s\n",
		   apple_gl2_ptmon_arm_mode_name());
	seq_printf(m, "debug_adopt_mode: %s\n",
		   apple_gl2_ptmon_adopt_mode_name());
	seq_printf(m, "debug_on_refuse: %s\n",
		   apple_gl2_ptmon_on_refuse_name());
	if (apple_gl2_ptmon_max_secondaries() >= 0)
		seq_printf(m, "debug_max_secondaries: %d\n",
			   apple_gl2_ptmon_max_secondaries());
	else
		seq_puts(m, "debug_max_secondaries: unlimited\n");
	seq_printf(m, "debug_ttbr0_mismatches: %llu\n",
		   apple_gl2_ptmon_ttbr0_mismatches());
	seq_printf(m, "debug_tcr_mismatches: %llu\n",
		   apple_gl2_ptmon_tcr_mismatches());
#endif
	if (tr->stop_reason)
		seq_printf(m, "stop_reason: %s\n", tr->stop_reason);
	if (tr->boot_refusal.valid) {
		const struct apple_gl2_ptmon_boot_refusal *br = &tr->boot_refusal;

		seq_printf(m, "refused.step: %s\n", br->step ? br->step : "unknown");
		seq_printf(m, "refused.rc: %lld\n", br->rc);
		seq_printf(m, "refused.detail: %#llx\n", br->detail);
		if (br->has_mon_err)
			seq_printf(m, "refused.mon_err: %lld op=%#llx (%s) arg0=%#llx arg1=%#llx\n",
				   br->mon_err, br->mon_op,
				   ptmon_op_name_for_code(br->mon_op),
				   br->mon_arg0, br->mon_arg1);
		if (br->has_adopt_diag) {
			if (br->adopt_reason == GL2_PT_ADOPT_REASON_DMA)
				seq_printf(m, "refused.adopt: reason=%u(dma) subcode=%u iommu_pa=%#llx pd_count=%u pd_states=%#010x\n",
					   br->adopt_reason, br->adopt_rule,
					   br->adopt_pa,
					   (u32)((br->adopt_va >> 32) & 0xFFU),
					   (u32)(br->adopt_va & 0xFFFFFFFFU));
			else
				seq_printf(m, "refused.adopt: reason=%u(%s) level=%u rule=%u pa=%#llx va=%#llx insn=%#08x pte=%#llx\n",
					   br->adopt_reason,
					   apple_gl2_ptmon_adopt_reason_name(br->adopt_reason),
					   br->adopt_level, br->adopt_rule,
					   br->adopt_pa, br->adopt_va,
					   br->adopt_insn, br->adopt_pte);
		}
	}
	seq_printf(m, "mode: %s (%u)\n", ptmon_mode_str(mode), mode);
	seq_printf(m, "abi_version: %u.%u (%#08x)\n",
		   ver >> 16, ver & 0xffff, ver);
	seq_printf(m, "features: %#llx\n", apple_gl2_ptmon_features());
	seq_printf(m, "hw_root_flags: %#llx\n", apple_gl2_ptmon_hw_root_flags());
	seq_printf(m, "hib_snap_max_pages: %llu\n",
		   apple_gl2_ptmon_hib_snap_max_pages());
	seq_printf(m, "gxf_sticky_lock: %d\n",
		   apple_gl2_ptmon_gxf_sticky_lock() ? 1 : 0);
	seq_printf(m, "sep_mbox_mediated: %d\n",
		   apple_gl2_ptmon_sep_mbox_mediated() ? 1 : 0);
	seq_printf(m, "ftpm_nv_seq: %llu\n", apple_gl2_ptmon_ftpm_nv_seq());
	seq_printf(m, "sep_rev_floor: %llu\n", apple_gl2_ptmon_sep_rev_floor());
	seq_printf(m, "mon_asid: %#llx\n", apple_gl2_ptmon_mon_asid());
	seq_printf(m, "tcr_mutable_mask: %#llx\n",
		   apple_gl2_ptmon_tcr_mutable_mask());
	seq_printf(m, "tcr_set_only_mask: %#llx\n",
		   apple_gl2_ptmon_tcr_set_only_mask());
	seq_printf(m, "sctlr_mutable_mask: %#llx\n",
		   apple_gl2_ptmon_sctlr_mutable_mask());
	seq_printf(m, "sctlr_clr_only_mask: %#llx\n",
		   apple_gl2_ptmon_sctlr_clr_only_mask());
	seq_printf(m, "monitor_diag_view: %s\n", dv ? "present" : "absent");
	seq_printf(m, "monitor_reset_diag: %s\n",
		   apple_gl2_ptmon_has_reset_diag() ? "present" : "absent");
	seq_printf(m, "monitor_crash_record: %s\n", cr ? "present" : "absent");

	for (i = 0; i < PTMON_STEP_COUNT; i++) {
		if (!tr->steps[i].done)
			continue;
		seq_printf(m, "step.%s: rc=%lld val=%#llx ns=%llu\n",
			   apple_gl2_ptmon_step_name(i),
			   tr->steps[i].rc, tr->steps[i].val,
			   tr->steps[i].ns);
	}

	if (sc->valid) {
		seq_printf(m, "selfcheck.changed_mask: %#x\n", sc->changed_mask);
		seq_printf(m, "selfcheck.gxf_config: %#llx\n", sc->gxf_config);
		seq_printf(m, "selfcheck.sprr_config: %#llx\n", sc->sprr_config);
		seq_printf(m, "selfcheck.sprr_kernel: %#llx\n", sc->sprr_kernel);
		seq_printf(m, "selfcheck.sprr_user: %#llx\n", sc->sprr_user);
		seq_printf(m, "selfcheck.sctlr_el1: %#llx\n", sc->sctlr_el1);
		seq_printf(m, "selfcheck.tcr_el1: %#llx\n", sc->tcr_el1);
		seq_printf(m, "selfcheck.ttbr0_el1: %#llx\n", sc->ttbr0_el1);
		seq_printf(m, "selfcheck.ttbr1_el1: %#llx\n", sc->ttbr1_el1);
		seq_printf(m, "selfcheck.mair_el1: %#llx\n", sc->mair_el1);
		seq_printf(m, "selfcheck.hcr_el2: %#llx\n", sc->hcr_el2);
		if (sc->has_hcrx)
			seq_printf(m, "selfcheck.hcrx_el2: %#llx\n", sc->hcrx_el2);
		seq_printf(m, "selfcheck.vbar_el1: %#llx\n", sc->vbar_el1);
		seq_printf(m, "selfcheck.mon_calls: rc=%lld val=%llu\n",
			   sc->stats_calls_rc, sc->stats_calls);
		seq_printf(m, "selfcheck.mon_errs: rc=%lld val=%llu\n",
			   sc->stats_errs_rc, sc->stats_errs);
		seq_printf(m, "selfcheck.mon_last_err: rc=%lld summary=%#llx\n",
			   sc->last_err_rc, sc->last_err_summary);
	}

	ptmon_info_show_crash(m, cr);
	ptmon_info_show_breadcrumbs(m, dv);
	ptmon_info_show_cpu_reset(m, dv);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_info);

static int ptmon_kernel_stats_show(struct seq_file *m, void *v)
{
	struct apple_gl2_ptmon_kstats total;
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	u32 freq = arch_timer_get_cntfrq();
#endif
	u32 i;

	apple_gl2_ptmon_read_kstats(&total);

	seq_printf(m, "total_calls: %llu\n", total.total_calls);
	seq_printf(m, "total_errors: %llu\n", total.total_errors);
	seq_printf(m, "dma_eagain_retries: %llu\n", total.dma_eagain_retries);
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	seq_printf(m, "cntfrq_hz: %u\n", freq);
	seq_printf(m, "total_time_us: %llu\n",
		   ptmon_ticks_to_us(total.total_ticks, freq));
#endif
	for (i = 0; i < GL2_PT_DIAG_OP_SLOTS; i++) {
		const char *name = apple_gl2_ptmon_op_name(i);

		if (!name && !total.op_counts[i] && !total.op_errors[i])
			continue;
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
		{
			u64 total_ns = ptmon_ticks_to_ns(total.op_ticks[i], freq);
			u64 avg_ns = total.op_counts[i] ?
				     total_ns / total.op_counts[i] : 0;
			u64 max_ns = ptmon_ticks_to_ns(total.op_max_ticks[i], freq);

			seq_printf(m, "0x%04llx %-18s calls=%llu errors=%llu total_us=%llu avg_ns=%llu max_ns=%llu\n",
				   GL2_PT_OP_BASE + i,
				   name ? name : "UNKNOWN",
				   total.op_counts[i],
				   total.op_errors[i],
				   total_ns / NSEC_PER_USEC,
				   avg_ns, max_ns);
		}
#else
		seq_printf(m, "0x%04llx %-18s calls=%llu errors=%llu\n",
			   GL2_PT_OP_BASE + i,
			   name ? name : "UNKNOWN",
			   total.op_counts[i],
			   total.op_errors[i]);
#endif
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_kernel_stats);

static int ptmon_monitor_stats_show(struct seq_file *m, void *v)
{
	const struct gl2_pt_diag_view *dv = apple_gl2_ptmon_diag_view();
	u64 op_totals[GL2_PT_DIAG_OP_SLOTS] = { };
	u64 total_calls = 0, total_errors = 0;
	u32 max_cpus, slots, cpu, i;

	if (!dv || READ_ONCE(dv->magic) != GL2_PT_DIAG_MAGIC) {
		seq_puts(m, "unavailable\n");
		return 0;
	}

	max_cpus = min_t(u32, READ_ONCE(dv->max_cpus), GL2_PT_MAX_CPUS);
	slots = min_t(u32, READ_ONCE(dv->op_slots), GL2_PT_DIAG_OP_SLOTS);

	for (cpu = 0; cpu < max_cpus; cpu++) {
		const struct gl2_pt_cpu_diag *cd = &dv->cpus[cpu];

		total_calls += READ_ONCE(cd->total_calls);
		total_errors += READ_ONCE(cd->last_err_seq);
		for (i = 0; i < slots; i++)
			op_totals[i] += READ_ONCE(cd->op_counts[i]);
	}

	seq_printf(m, "abi_version: %u.%u\n",
		   READ_ONCE(dv->abi_version) >> 16,
		   READ_ONCE(dv->abi_version) & 0xffff);
	seq_printf(m, "mode: %s (%u)\n",
		   ptmon_mode_str(READ_ONCE(dv->mode)), READ_ONCE(dv->mode));
	seq_printf(m, "total_calls: %llu\n", total_calls);
	seq_printf(m, "total_errors: %llu\n", total_errors);

	for (i = 0; i < slots; i++) {
		const char *name = apple_gl2_ptmon_op_name(i);

		if (!name && !op_totals[i])
			continue;
		seq_printf(m, "0x%04llx %-18s %llu\n",
			   GL2_PT_OP_BASE + i,
			   name ? name : "UNKNOWN",
			   op_totals[i]);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_monitor_stats);

static const char *ptmon_uat_role_str(u8 role)
{
	switch (role) {
	case GL2_PT_UAT_ROLE_TTBAT:
		return "TTBAT";
	case GL2_PT_UAT_ROLE_FW_ROOT:
		return "FW_ROOT";
	case GL2_PT_UAT_ROLE_RES_TABLE:
		return "RES_TABLE";
	default:
		return "UNKNOWN";
	}
}

static const char *ptmon_frame_type_str(u8 ftype)
{
	switch (ftype) {
	case GL2_PT_FRAME_ORDINARY:
		return "ORDINARY";
	case GL2_PT_FRAME_PT:
		return "PT";
	case GL2_PT_FRAME_KERNEL_EXEC:
		return "KERNEL_EXEC";
	case GL2_PT_FRAME_MONITOR:
		return "MONITOR";
	case GL2_PT_FRAME_S2_PT:
		return "S2_PT";
	case GL2_PT_FRAME_USER_4K_PT:
		return "USER_4K_PT";
	case GL2_PT_FRAME_USER_64K_PT:
		return "USER_64K_PT";
	case GL2_PT_FRAME_DART_PT:
		return "DART_PT";
	case GL2_PT_FRAME_GPU_UAT_PT:
		return "GPU_UAT_PT";
	case GL2_PT_FRAME_NVMMU_TCB:
		return "NVMMU_TCB";
	case 0xff:
		return "NA";
	default:
		return "UNKNOWN";
	}
}

static const char *ptmon_uat_scan_err_str(u8 reason)
{
	switch (reason) {
	case GL2_PT_UAT_SCAN_ERR_NONE:
		return "none";
	case GL2_PT_UAT_SCAN_ERR_BAD_DESC:
		return "bad_desc";
	case GL2_PT_UAT_SCAN_ERR_BAD_HI_BITS:
		return "bad_hi_bits";
	case GL2_PT_UAT_SCAN_ERR_CHILD_NOT_RAM:
		return "child_not_ram";
	case GL2_PT_UAT_SCAN_ERR_ROOT_CYCLE:
		return "root_cycle";
	case GL2_PT_UAT_SCAN_ERR_CHILD_TYPE:
		return "child_type";
	case GL2_PT_UAT_SCAN_ERR_CHILD_UNRES:
		return "child_unreserved";
	case GL2_PT_UAT_SCAN_ERR_CHILD_LEVEL:
		return "child_level";
	case GL2_PT_UAT_SCAN_ERR_CHILD_UNREF:
		return "child_unref";
	case GL2_PT_UAT_SCAN_ERR_ROLE_CONFLICT:
		return "role_conflict";
	case GL2_PT_UAT_SCAN_ERR_LEAF_NOT_ORD:
		return "leaf_not_ordinary";
	case GL2_PT_UAT_SCAN_ERR_LEAF_FROZEN:
		return "leaf_frozen";
	case GL2_PT_UAT_SCAN_ERR_LEAF_MMIO:
		return "leaf_mmio_not_allowed";
	case GL2_PT_UAT_SCAN_ERR_SEC_ROOT:
		return "sec_root";
	case GL2_PT_UAT_SCAN_ERR_LEAF_NOT_FW_MEM:
		return "leaf_not_fw_mem";
	case GL2_PT_UAT_SCAN_ERR_CHILD_UNOWNED:
		return "child_unowned";
	default:
		return "unknown";
	}
}

static void ptmon_print_uat_scan_fields(struct seq_file *m,
					u8 reason, u8 role, u8 page_idx,
					u64 table_pa, u8 level, u16 entry_idx,
					u64 pte, u64 target_pa,
					u8 target_type, u8 flags)
{
	seq_printf(m,
		   "reason=%u (%s) role=%u (%s) page=%u table_pa=%#llx level=%u idx=%u pte=%#llx target_pa=%#llx target_type=%u (%s) target_level=%u flags=%#x%s%s%s\n",
		   reason, ptmon_uat_scan_err_str(reason),
		   role, ptmon_uat_role_str(role),
		   page_idx, table_pa, level, entry_idx,
		   pte, target_pa, target_type, ptmon_frame_type_str(target_type),
		   (flags >> GL2_PT_UAT_SCAN_F_TGT_LVL_SHIFT) & 0x3U,
		   flags,
		   (flags & GL2_PT_UAT_SCAN_F_IN_ADOPT) ? " in_adopt" : "",
		   (flags & GL2_PT_UAT_SCAN_F_SEC_ROOT) ? " sec_root" : "",
		   (flags & GL2_PT_UAT_SCAN_F_FROZEN) ? " frozen" : "");
}

static u64 ptmon_show_uat_scan_fail(struct seq_file *m, bool always)
{
	const struct gl2_pt_uat_scan_diag *ud = apple_gl2_ptmon_uat_scan_diag();
	u64 seq, pte, target_pa, table_pa;
	u16 entry_idx;
	u8 role, page_idx, level, reason, target_type, flags;

	if (!ud) {
		if (always)
			seq_puts(m, "uat_scan_fail: unavailable\n");
		return 0;
	}
	seq = smp_load_acquire(&ud->seq);
	if (!seq) {
		if (always)
			seq_puts(m, "uat_scan_fail: none\n");
		return 0;
	}
	pte = READ_ONCE(ud->pte);
	target_pa = READ_ONCE(ud->target_pa);
	table_pa = READ_ONCE(ud->table_pa);
	entry_idx = READ_ONCE(ud->entry_idx);
	role = READ_ONCE(ud->region_role);
	page_idx = READ_ONCE(ud->page_idx);
	level = READ_ONCE(ud->level);
	reason = READ_ONCE(ud->reason);
	target_type = READ_ONCE(ud->target_type);
	flags = READ_ONCE(ud->flags);

	seq_printf(m, "uat_scan_fail: seq=%llu ", seq);
	ptmon_print_uat_scan_fields(m, reason, role, page_idx, table_pa, level,
				    entry_idx, pte, target_pa, target_type,
				    flags);
	return seq;
}

static int ptmon_uat_show(struct seq_file *m, void *v)
{
	const struct gl2_pt_uat_scan_log *log;
	u64 seq = ptmon_show_uat_scan_fail(m, true);
	u32 total, rec, i;

	if (!seq)
		return 0;
	log = apple_gl2_ptmon_uat_scan_log();
	if (!log || smp_load_acquire(&log->seq) != seq)
		return 0;
	total = READ_ONCE(log->total_count);
	rec = READ_ONCE(log->recorded);
	if (rec > GL2_PT_UAT_SCAN_LOG_MAX)
		rec = GL2_PT_UAT_SCAN_LOG_MAX;

	seq_printf(m, "uat_scan_summary: seq=%llu total=%u recorded=%u reasons=",
		   seq, total, rec);
	for (i = 0; i < GL2_PT_UAT_SCAN_ERR_COUNT; i++) {
		u32 cnt = READ_ONCE(log->reason_counts[i]);

		if (cnt)
			seq_printf(m, "%s=%u ", ptmon_uat_scan_err_str(i), cnt);
	}
	seq_putc(m, '\n');

	for (i = 0; i < rec; i++) {
		const struct gl2_pt_uat_scan_entry *e = &log->entries[i];

		seq_printf(m, "uat_scan_entry[%u]: ", i);
		ptmon_print_uat_scan_fields(m, READ_ONCE(e->reason),
					    READ_ONCE(e->region_role),
					    READ_ONCE(e->page_idx),
					    READ_ONCE(e->table_pa),
					    READ_ONCE(e->level),
					    READ_ONCE(e->entry_idx),
					    READ_ONCE(e->pte),
					    READ_ONCE(e->target_pa),
					    READ_ONCE(e->target_type),
					    READ_ONCE(e->flags));
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_uat);

static int ptmon_last_refused_show(struct seq_file *m, void *v)
{
	const struct gl2_pt_diag_view *dv = apple_gl2_ptmon_diag_view();
	struct apple_gl2_ptmon_refusal kref;

	apple_gl2_ptmon_read_last_refusal(&kref);
	if (!kref.seq) {
		seq_puts(m, "kernel: none\n");
	} else {
		u32 slot = (kref.op >= GL2_PT_OP_BASE) ?
			   (u32)(kref.op - GL2_PT_OP_BASE) :
			   GL2_PT_DIAG_OP_SLOTS;
		const char *name = apple_gl2_ptmon_op_name(slot);

		seq_printf(m, "kernel: seq=%llu cpu=%d op=%#llx (%s) rc=%lld arg0=%#llx arg1=%#llx arg2=%#llx\n",
			   kref.seq, kref.cpu, kref.op,
			   name ? name : "UNKNOWN",
			   kref.rc, kref.arg0, kref.arg1, kref.arg2);
	}

	if (!dv || READ_ONCE(dv->magic) != GL2_PT_DIAG_MAGIC) {
		seq_puts(m, "monitor: unavailable\n");
		return 0;
	}

	{
		u32 max_cpus = min_t(u32, READ_ONCE(dv->max_cpus), GL2_PT_MAX_CPUS);
		bool any = false;
		u32 cpu;

		for (cpu = 0; cpu < max_cpus; cpu++) {
			const struct gl2_pt_cpu_diag *cd = &dv->cpus[cpu];
			u64 seq = READ_ONCE(cd->last_err_seq);
			u64 op, arg0, arg1;
			s64 rc;
			u32 slot;
			const char *name;

			if (!seq)
				continue;

			any = true;
			op = READ_ONCE(cd->last_err_op);
			rc = READ_ONCE(cd->last_err);
			arg0 = READ_ONCE(cd->last_err_arg0);
			arg1 = READ_ONCE(cd->last_err_arg1);
			slot = (op >= GL2_PT_OP_BASE) ?
			       (u32)(op - GL2_PT_OP_BASE) :
			       GL2_PT_DIAG_OP_SLOTS;
			name = apple_gl2_ptmon_op_name(slot);

			seq_printf(m, "monitor cpu%u: seq=%llu op=%#llx (%s) rc=%lld arg0=%#llx arg1=%#llx\n",
				   cpu, seq, op, name ? name : "UNKNOWN",
				   rc, arg0, arg1);
		}
		if (!any)
			seq_puts(m, "monitor: none\n");
	}
	ptmon_show_uat_scan_fail(m, false);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_last_refused);

static const char *ptmon_tg0_str(u64 tcr)
{
	switch (tcr & TCR_EL1_TG0_MASK) {
	case TCR_TG0_4K:
		return "4K";
	case TCR_TG0_16K:
		return "16K";
	case TCR_TG0_64K:
		return "64K";
	default:
		return "res";
	}
}

static unsigned int ptmon_tg0_shift(u64 tcr)
{
	switch (tcr & TCR_EL1_TG0_MASK) {
	case TCR_TG0_4K:
		return 12;
	case TCR_TG0_16K:
		return 14;
	case TCR_TG0_64K:
		return 16;
	default:
		return 0;
	}
}

static int ptmon_cpu_vmsa_show(struct seq_file *m, void *v)
{
	unsigned int cpu;

	for_each_online_cpu(cpu) {
		struct apple_gl2_ptmon_cpu_vmsa_sample s = {};
		u64 hw_asid, hw_baddr, mm_ttbr0;
		bool tcr_bad, ttbr0_bad, gran_bad;
		int rc;

		rc = apple_gl2_ptmon_sample_cpu_vmsa(cpu, &s);
		if (rc) {
			seq_printf(m, "cpu%u: sample failed (%d)\n", cpu, rc);
			continue;
		}

		hw_asid = (s.hw_tcr & TCR_A1) ?
			  FIELD_GET(TTBRx_EL1_ASID_MASK, s.hw_ttbr1) :
			  FIELD_GET(TTBRx_EL1_ASID_MASK, s.hw_ttbr0);
		hw_baddr = s.hw_ttbr0 & GENMASK_ULL(47, 1);
		mm_ttbr0 = (s.hw_tcr & TCR_A1) ? s.mm_pgd_pa :
			   (FIELD_PREP(TTBRx_EL1_ASID_MASK, s.mm_asid) |
			    s.mm_pgd_pa);

		gran_bad = !s.mm_is_init &&
			   ptmon_tg0_shift(s.hw_tcr) != s.mm_page_shift;
		tcr_bad = s.exp_valid && s.hw_tcr != s.exp_tcr;
		ttbr0_bad = s.exp_valid && s.hw_ttbr0 != s.exp_ttbr0;

		seq_printf(m, "cpu%u: hw_tcr=%#llx(tg0=%s t0sz=%llu epd0=%u ha=%u hd=%u) exp_tcr=%#llx(tg0=%s valid=%u) mm_gran=%uK%s%s | hw_ttbr0=%#llx(asid=%#llx baddr=%#llx cnp=%u) exp_ttbr0=%#llx mm_ttbr0=%#llx%s\n",
			   cpu, s.hw_tcr, ptmon_tg0_str(s.hw_tcr),
			   s.hw_tcr & TCR_T0SZ_MASK,
			   !!(s.hw_tcr & TCR_EPD0_MASK),
			   !!(s.hw_tcr & TCR_HA),
			   !!(s.hw_tcr & TCR_HD),
			   s.exp_tcr, ptmon_tg0_str(s.exp_tcr),
			   s.exp_valid ? 1 : 0,
			   1U << (s.mm_page_shift - 10),
			   gran_bad ? " [GRANULE_MISMATCH]" : "",
			   tcr_bad ? " [TCR_MISMATCH]" : "",
			   s.hw_ttbr0, hw_asid, hw_baddr,
			   !!(s.hw_ttbr0 & TTBRx_EL1_CnP),
			   s.exp_ttbr0, mm_ttbr0,
			   ttbr0_bad ? " [TTBR0_MISMATCH]" : "");
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_cpu_vmsa);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static struct arm64_pgtable_cache_stats ptmon_tc_baseline;

static u64 ptmon_delta_u64(u64 cur, u64 base)
{
	return cur >= base ? cur - base : 0;
}

static void ptmon_tc_apply_baseline(struct arm64_pgtable_cache_stats *cs)
{
	unsigned int i;

	cs->hits = ptmon_delta_u64(cs->hits, ptmon_tc_baseline.hits);
	cs->misses = ptmon_delta_u64(cs->misses, ptmon_tc_baseline.misses);
	cs->frees_cached = ptmon_delta_u64(cs->frees_cached,
					   ptmon_tc_baseline.frees_cached);
	cs->evicts = ptmon_delta_u64(cs->evicts, ptmon_tc_baseline.evicts);
	cs->shrunk = ptmon_delta_u64(cs->shrunk, ptmon_tc_baseline.shrunk);
	cs->shared_refills = ptmon_delta_u64(cs->shared_refills,
					     ptmon_tc_baseline.shared_refills);
	cs->shared_spills = ptmon_delta_u64(cs->shared_spills,
					    ptmon_tc_baseline.shared_spills);
	for (i = 0; i < ARM64_PTCACHE_NR_KINDS; i++) {
		cs->bucket_hits[i] = ptmon_delta_u64(cs->bucket_hits[i],
						     ptmon_tc_baseline.bucket_hits[i]);
		cs->bucket_misses[i] = ptmon_delta_u64(cs->bucket_misses[i],
						       ptmon_tc_baseline.bucket_misses[i]);
	}
}
#endif

static int ptmon_pgtable_stats_show(struct seq_file *m, void *v)
{
	struct apple_gl2_pgtable_stats s;
	struct arm64_pgtable_cache_stats cs;

	apple_gl2_pgtable_read_stats(&s);
	arm64_pgtable_cache_read_stats(&cs);
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	ptmon_tc_apply_baseline(&cs);
#endif
	seq_printf(m, "adopted: %d\n", apple_gl2_pgtable_is_adopted() ? 1 : 0);
	seq_printf(m, "write_entry_calls: %llu\n", s.write_entry_calls);
	seq_printf(m, "xchg_entry_calls: %llu\n", s.xchg_entry_calls);
	seq_printf(m, "cmpxchg_entry_calls: %llu\n", s.cmpxchg_entry_calls);
	seq_printf(m, "write_range_calls: %llu (entries=%llu)\n",
		   s.write_range_calls, s.write_range_entries);
	seq_printf(m, "clear_range_calls: %llu (entries=%llu)\n",
		   s.clear_range_calls, s.clear_range_entries);
	seq_printf(m, "wrprotect_range_calls: %llu (entries=%llu)\n",
		   s.wrprotect_range_calls, s.wrprotect_range_entries);
	seq_printf(m, "write_batch_calls: %llu (entries=%llu range_coalesced=%llu mon_batches=%llu)\n",
		   s.write_batch_calls, s.write_batch_entries,
		   s.write_batch_range_coalesced, s.write_batch_mon_batches);
	seq_printf(m, "clear_batch_calls: %llu (entries=%llu range_calls=%llu xchg_fallbacks=%llu)\n",
		   s.clear_batch_calls, s.clear_batch_entries,
		   s.clear_batch_range_calls, s.clear_batch_xchg_fallbacks);
	seq_printf(m, "table_alloc_calls: %llu\n", s.table_alloc_calls);
	seq_printf(m, "table_free_calls: %llu\n", s.table_free_calls);
	seq_printf(m, "table_cache: hits=%llu misses=%llu frees_cached=%llu evicts=%llu shrunk=%llu shared_refills=%llu shared_spills=%llu\n",
		   cs.hits, cs.misses, cs.frees_cached, cs.evicts, cs.shrunk,
		   cs.shared_refills, cs.shared_spills);
	seq_printf(m, "table_cache_buckets: pte=%llu/%llu pmd=%llu/%llu pud=%llu/%llu pgd=%llu/%llu\n",
		   cs.bucket_hits[ARM64_PTCACHE_PTE - 1],
		   cs.bucket_misses[ARM64_PTCACHE_PTE - 1],
		   cs.bucket_hits[ARM64_PTCACHE_PMD - 1],
		   cs.bucket_misses[ARM64_PTCACHE_PMD - 1],
		   cs.bucket_hits[ARM64_PTCACHE_PUD - 1],
		   cs.bucket_misses[ARM64_PTCACHE_PUD - 1],
		   cs.bucket_hits[ARM64_PTCACHE_PGD - 1],
		   cs.bucket_misses[ARM64_PTCACHE_PGD - 1]);
	seq_printf(m, "approve_exec_calls: %llu (pages=%llu)\n",
		   s.approve_exec_calls, s.approve_exec_pages);
	seq_printf(m, "revoke_exec_calls: %llu (pages=%llu)\n",
		   s.revoke_exec_calls, s.revoke_exec_pages);
	seq_printf(m, "patch_exec_calls: %llu (words=%llu)\n",
		   s.patch_exec_calls, s.patch_exec_words);
	seq_printf(m, "nx_skipped_patches: %llu\n", s.nx_skipped_patches);
	seq_printf(m, "unformed_rw_nx_patches: %llu\n",
		   s.unformed_rw_nx_patches);
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	{
		u32 freq = arch_timer_get_cntfrq();
		u64 wb_setup = (s.write_batch_total_ticks > s.write_batch_mon_ticks) ?
			       (s.write_batch_total_ticks - s.write_batch_mon_ticks) : 0;
		u64 cb_setup = (s.clear_batch_total_ticks > s.clear_batch_mon_ticks) ?
			       (s.clear_batch_total_ticks - s.clear_batch_mon_ticks) : 0;
		u64 tlbi_ns = ptmon_ticks_to_ns(s.lin_tlbi_ticks, freq);

		seq_printf(m, "overhead.lin_prot: walk_us=%llu mon_us=%llu tlbi_us=%llu tlbi_calls=%llu tlbi_avg_ns=%llu\n",
			   ptmon_ticks_to_us(s.lin_prot_walk_ticks, freq),
			   ptmon_ticks_to_us(s.lin_prot_mon_ticks, freq),
			   tlbi_ns / NSEC_PER_USEC,
			   s.lin_tlbi_calls,
			   s.lin_tlbi_calls ? tlbi_ns / s.lin_tlbi_calls : 0);
		seq_printf(m, "overhead.retype: alloc_us=%llu free_us=%llu\n",
			   ptmon_ticks_to_us(s.table_alloc_retype_ticks, freq),
			   ptmon_ticks_to_us(s.table_free_retype_ticks, freq));
		seq_printf(m, "overhead.write_batch: total_us=%llu mon_us=%llu setup_us=%llu\n",
			   ptmon_ticks_to_us(s.write_batch_total_ticks, freq),
			   ptmon_ticks_to_us(s.write_batch_mon_ticks, freq),
			   ptmon_ticks_to_us(wb_setup, freq));
		seq_printf(m, "overhead.clear_batch: total_us=%llu mon_us=%llu setup_us=%llu\n",
			   ptmon_ticks_to_us(s.clear_batch_total_ticks, freq),
			   ptmon_ticks_to_us(s.clear_batch_mon_ticks, freq),
			   ptmon_ticks_to_us(cb_setup, freq));
	}
#endif
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_pgtable_stats);

static int ptmon_sleep_stats_show(struct seq_file *m, void *v)
{
	u64 tot_entries = 0, tot_wakes = 0;
	unsigned int cpu;

	for_each_possible_cpu(cpu) {
		struct apple_gl2_ptmon_sleep_stats st;

		if (cpu >= GL2_PT_MAX_CPUS)
			continue;
		apple_gl2_ptmon_read_sleep_stats(cpu, &st);
		tot_entries += st.entries;
		tot_wakes += st.wakes;
	}

	seq_printf(m, "total_entries: %llu\n", tot_entries);
	seq_printf(m, "total_wakes: %llu\n", tot_wakes);

	for_each_possible_cpu(cpu) {
		struct apple_gl2_ptmon_sleep_stats st;
		u32 st_byte, reason;
		u64 detail;

		if (cpu >= GL2_PT_MAX_CPUS)
			continue;
		apple_gl2_ptmon_read_sleep_stats(cpu, &st);
		st_byte = (u32)(st.last_wake_reset_status & GL2_PT_RESET_ST_MASK);
		reason = (u32)((st.last_wake_reset_status >> GL2_PT_RESET_REASON_SHIFT) & 0xFFULL);
		detail = st.last_wake_reset_status >> GL2_PT_RESET_DETAIL_SHIFT;

		seq_printf(m, "cpu%u: entries=%llu wakes=%llu rearm_failed=%d last_sleep_rc=%lld last_ping=%#llx wake_reset=%#llx(%s%s reason=%u(%s) detail=%#llx mpidr=%#llx)\n",
			   cpu, st.entries, st.wakes,
			   st.wake_rearm_failed ? 1 : 0,
			   st.last_sleep_rc,
			   st.last_wake_ping_rc,
			   st.last_wake_reset_status,
			   apple_gl2_ptmon_reset_st_name(st_byte),
			   (st_byte & GL2_PT_RESET_ST_FAILED) ? "+FAILED" : "",
			   reason,
			   reason ? apple_gl2_ptmon_abort_name(reason) : "none",
			   detail, st.last_wake_mpidr);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_sleep_stats);

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static ssize_t ptmon_arm_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	char buf[16];
	size_t len = min(count, sizeof(buf) - 1);
	int rc;

	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	if (!sysfs_streq(buf, "1") && !sysfs_streq(buf, "arm"))
		return -EINVAL;

	rc = apple_gl2_ptmon_late_arm();
	if (rc)
		return rc;
	return count;
}

static const struct file_operations ptmon_arm_fops = {
	.write	= ptmon_arm_write,
	.llseek	= noop_llseek,
};

static ssize_t ptmon_reset_stats_write(struct file *file,
				       const char __user *ubuf,
				       size_t count, loff_t *ppos)
{
	char buf[16];
	size_t len = min(count, sizeof(buf) - 1);

	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = '\0';

	if (!sysfs_streq(buf, "1") && !sysfs_streq(buf, "reset"))
		return -EINVAL;

	apple_gl2_ptmon_reset_kstats();
	apple_gl2_pgtable_reset_stats();
	arm64_pgtable_cache_read_stats(&ptmon_tc_baseline);
	return count;
}

static const struct file_operations ptmon_reset_stats_fops = {
	.write	= ptmon_reset_stats_write,
	.llseek	= noop_llseek,
};

#define PTMON_WE_SNAPSHOT_CAP	512U

static const char *ptmon_we_kind_name(u8 kind)
{
	switch (kind) {
	case PTMON_WE_DIRECT:
		return "DIRECT";
	case PTMON_WE_BATCH1:
		return "BATCH1";
	case PTMON_WE_LIN_RO:
		return "LIN_RO";
	case PTMON_WE_LIN_RW:
		return "LIN_RW";
	default:
		return "OTHER";
	}
}

static int ptmon_we_site_cmp(const void *a, const void *b)
{
	const struct apple_gl2_ptmon_we_site *sa = a;
	const struct apple_gl2_ptmon_we_site *sb = b;

	if (sa->calls != sb->calls)
		return sa->calls > sb->calls ? -1 : 1;
	if (sa->ticks != sb->ticks)
		return sa->ticks > sb->ticks ? -1 : 1;
	return 0;
}

static int ptmon_write_entry_sites_show(struct seq_file *m, void *v)
{
	struct apple_gl2_ptmon_we_snapshot snap = {};
	u32 freq = arch_timer_get_cntfrq();
	unsigned int i;

	snap.sites = kcalloc(PTMON_WE_SNAPSHOT_CAP, sizeof(*snap.sites),
			     GFP_KERNEL);
	if (!snap.sites)
		return -ENOMEM;
	snap.cap = PTMON_WE_SNAPSHOT_CAP;

	apple_gl2_pgtable_read_we_sites(&snap);
	if (snap.nr > 1)
		sort(snap.sites, snap.nr, sizeof(*snap.sites),
		     ptmon_we_site_cmp, NULL);

	seq_printf(m, "total_write_entry: calls=%llu total_us=%llu overflow_calls=%llu overflow_us=%llu sites=%u\n",
		   snap.total_calls, ptmon_ticks_to_us(snap.total_ticks, freq),
		   snap.overflow_calls,
		   ptmon_ticks_to_us(snap.overflow_ticks, freq),
		   snap.nr);
	seq_printf(m, "by_kind: direct=%llu(%lluus) batch1=%llu(%lluus) lin_ro=%llu(%lluus) lin_rw=%llu(%lluus)\n",
		   snap.kind_calls[PTMON_WE_DIRECT],
		   ptmon_ticks_to_us(snap.kind_ticks[PTMON_WE_DIRECT], freq),
		   snap.kind_calls[PTMON_WE_BATCH1],
		   ptmon_ticks_to_us(snap.kind_ticks[PTMON_WE_BATCH1], freq),
		   snap.kind_calls[PTMON_WE_LIN_RO],
		   ptmon_ticks_to_us(snap.kind_ticks[PTMON_WE_LIN_RO], freq),
		   snap.kind_calls[PTMON_WE_LIN_RW],
		   ptmon_ticks_to_us(snap.kind_ticks[PTMON_WE_LIN_RW], freq));
	seq_puts(m, "     calls    pct   total_us  avg_ns  lvl  kind    site\n");

	for (i = 0; i < snap.nr; i++) {
		const struct apple_gl2_ptmon_we_site *s = &snap.sites[i];
		u64 total_ns = ptmon_ticks_to_ns(s->ticks, freq);
		u64 avg_ns = s->calls ? total_ns / s->calls : 0;
		u64 permille = snap.total_calls ?
			       (s->calls * 1000ULL) / snap.total_calls : 0;

		seq_printf(m, "%10llu %4llu.%u%% %10llu %7llu  L%-2d %-6s  %pS\n",
			   s->calls, permille / 10, (unsigned int)(permille % 10),
			   total_ns / NSEC_PER_USEC, avg_ns,
			   (int)s->level, ptmon_we_kind_name(s->kind),
			   (void *)s->ip);
	}

	kfree(snap.sites);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_write_entry_sites);
#endif

static const char *ptmon_dma_reason_str(u8 reason)
{
	switch (reason) {
	case GL2_DMA_INV_REASON_MEDIATED:
		return "mediated";
	case GL2_DMA_INV_REASON_MEDIATED_QUIESCED:
		return "quiesced";
	case GL2_DMA_INV_REASON_UNMED_COMPAT:
		return "compat";
	case GL2_DMA_INV_REASON_UNMED_GEOMETRY:
		return "geometry";
	case GL2_DMA_INV_REASON_UNMED_DT_PROP:
		return "dt-prop";
	case GL2_DMA_INV_REASON_UNMED_CONSUMER:
		return "exempt-consumer";
	case GL2_DMA_INV_REASON_UNMED_LOCKED:
		return "hw-locked";
	case GL2_DMA_INV_REASON_UNMED_LIVE_USB:
		return "live-usb";
	case GL2_DMA_INV_REASON_UNMED_POWER_FAIL:
		return "power-fail";
	case GL2_DMA_INV_REASON_UNMED_FAULT:
		return "fault";
	case GL2_DMA_INV_REASON_UNMED_LOCKED_CLAIM:
		return "hw-locked-claim";
	case GL2_DMA_INV_REASON_RO_SEALED:
		return "ro-sealed";
	case GL2_DMA_INV_REASON_UNMED_MISSING_OAS:
		return "missing-oas";
	case GL2_DMA_INV_REASON_RESET_VECTOR:
		return "reset-vector";
	case GL2_DMA_INV_REASON_SEP_MBOX:
		return "sep-mbox";
	default:
		return "unknown";
	}
}

static int ptmon_dma_inv_show(struct seq_file *m, void *v)
{
	const struct gl2_pt_dma_inv_view *iv = apple_gl2_ptmon_dma_inv();
	u32 cnt, i;

	if (!iv || READ_ONCE(iv->magic) != GL2_PT_DMA_INV_MAGIC) {
		u32 bad_ver = apple_gl2_ptmon_dma_inv_bad_version();

		if (bad_ver)
			seq_printf(m, "unsupported version=%u (expected %u)\n",
				   bad_ver, GL2_PT_DMA_INV_VERSION);
		else
			seq_puts(m, "unavailable\n");
		return 0;
	}
	if (READ_ONCE(iv->version) != GL2_PT_DMA_INV_VERSION) {
		seq_printf(m, "unsupported version=%u (expected %u)\n",
			   READ_ONCE(iv->version), GL2_PT_DMA_INV_VERSION);
		return 0;
	}

	cnt = min_t(u32, READ_ONCE(iv->count), GL2_PT_DMA_INV_MAX_ENTRIES);
	seq_printf(m, "count=%u version=%u tunables=%u overflow=%u\n",
		   cnt, READ_ONCE(iv->version),
		   READ_ONCE(iv->tunable_total),
		   READ_ONCE(iv->tunable_overflow));
	seq_puts(m, "idx kind pa         size     flags state mode       reason          tun pflags pre_ps pd\n");

	for (i = 0; i < cnt; i++) {
		const struct gl2_pt_dma_inv_entry *e = &iv->entries[i];
		/* Pairs with release store after updating reason in GL2. */
		u16 st = smp_load_acquire(&e->state);
		u8 rsn = READ_ONCE(e->reason);
		u8 pf = READ_ONCE(e->probe_flags);
		u8 pps = READ_ONCE(e->pre_ps);
		u8 pdc = READ_ONCE(e->pd_count);
		const char *kind = (e->kind == GL2_DMA_INV_KIND_SART) ? "sart" :
				   (e->kind == GL2_DMA_INV_KIND_NVMMU) ? "nvmmu" :
				   (e->kind == GL2_DMA_INV_KIND_CPU_RESET) ? "cpu-reset" :
				   (e->kind == GL2_DMA_INV_KIND_SEP_MBOX) ? "sep-mbox" :
				   "dart";
		const char *mode = (st & GL2_DMA_INV_S_UNMEDIATED) ? "unmediated" :
				   (st & GL2_DMA_INV_S_RO_ONLY) ? "ro-sealed" :
				   (st & GL2_DMA_INV_S_FAULTED) ? "faulted" :
				   (st & GL2_DMA_INV_S_READY) ? "mediated*" : "mediated";
		char ps_str[8];

		if (pps == GL2_DMA_PRE_PS_NONE || pdc == 0)
			strscpy(ps_str, "none", sizeof(ps_str));
		else if ((pps & 0xFU) == (pps >> 4))
			snprintf(ps_str, sizeof(ps_str), "0x%x", pps & 0xFU);
		else
			snprintf(ps_str, sizeof(ps_str), "0x%x..%x",
				 pps & 0xFU, pps >> 4);

		seq_printf(m, "%3u %-4s 0x%08llx 0x%06x 0x%03x 0x%03x %-10s %-15s(%u) %3u 0x%02x   %-6s %u\n",
			   i, kind, (unsigned long long)e->pa_base, e->size,
			   e->flags, st, mode, ptmon_dma_reason_str(rsn),
			   (unsigned int)rsn, (unsigned int)e->tun_count,
			   (unsigned int)pf, ps_str, (unsigned int)pdc);
	}
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_dma_inv);

static int ptmon_dma_leaf_show(struct seq_file *m, void *v)
{
	const struct gl2_pt_dma_leaf_view *lv = apple_gl2_ptmon_dma_leaf();
	u32 cnt, i;

	if (!lv || READ_ONCE(lv->magic) != GL2_PT_DMA_LEAF_MAGIC) {
		seq_puts(m, "unavailable\n");
		return 0;
	}
	if (READ_ONCE(lv->version) != GL2_PT_DMA_LEAF_VERSION) {
		seq_printf(m, "unsupported version=%u (expected %u)\n",
			   READ_ONCE(lv->version), GL2_PT_DMA_LEAF_VERSION);
		return 0;
	}

	cnt = min_t(u32, READ_ONCE(lv->count), GL2_PT_DMA_LEAF_MAX_ENTRIES);
	seq_printf(m, "count=%u version=%u\n", cnt, READ_ONCE(lv->version));
	for (i = 0; i < cnt; i++)
		seq_printf(m, "%3u 0x%010llx+0x%llx\n", i,
			   (unsigned long long)lv->entries[i].pa_base,
			   (unsigned long long)lv->entries[i].size);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(ptmon_dma_leaf);

static int __init apple_gl2_ptmon_debugfs_init(void)
{
	struct dentry *dir;

	dir = debugfs_create_dir("apple_gl2_ptmon", NULL);
	if (IS_ERR(dir))
		return 0;

	debugfs_create_file("info", 0444, dir, NULL, &ptmon_info_fops);
	debugfs_create_file("kernel_stats", 0444, dir, NULL,
			    &ptmon_kernel_stats_fops);
	debugfs_create_file("monitor_stats", 0444, dir, NULL,
			    &ptmon_monitor_stats_fops);
	debugfs_create_file("last_refused", 0444, dir, NULL,
			    &ptmon_last_refused_fops);
	debugfs_create_file("cpu_vmsa", 0444, dir, NULL,
			    &ptmon_cpu_vmsa_fops);
	debugfs_create_file("pgtable_stats", 0444, dir, NULL,
			    &ptmon_pgtable_stats_fops);
	debugfs_create_file("sleep_stats", 0444, dir, NULL,
			    &ptmon_sleep_stats_fops);
	debugfs_create_file("dma_inventory", 0444, dir, NULL,
			    &ptmon_dma_inv_fops);
	debugfs_create_file("dma_leaf_mmio", 0444, dir, NULL,
			    &ptmon_dma_leaf_fops);
	debugfs_create_file("uat", 0444, dir, NULL, &ptmon_uat_fops);
#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
	debugfs_create_file("arm", 0200, dir, NULL, &ptmon_arm_fops);
	debugfs_create_file("reset_stats", 0200, dir, NULL,
			    &ptmon_reset_stats_fops);
	debugfs_create_file("write_entry_sites", 0444, dir, NULL,
			    &ptmon_write_entry_sites_fops);
#endif
	return 0;
}
late_initcall(apple_gl2_ptmon_debugfs_init);
