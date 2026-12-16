/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Architecture-level executable kernel text protection hooks for arm64.
 *
 * Runtime modifications to kernel text and transitions that make a kernel
 * memory range executable pass through the inline hooks below. When
 * CONFIG_ARM64_TEXT_PROTECT is disabled, every hook compiles away with no
 * generated code change. When enabled, a static key selects an out-of-line
 * backend (a hypervisor, a privileged monitor, or the built-in advisory
 * software instruction scanner).
 *
 * Advisory vs. enforcing backends:
 *   The built-in software scanner (arm64_text_protect_enable_scan()) is
 *   advisory only: it inspects the source buffer or target range before the
 *   kernel performs the write or PTE update, so the memory can still be
 *   modified afterwards through another mapping or directly by the kernel it
 *   runs in. True enforcement requires an out-of-kernel backend (hypervisor
 *   or privileged monitor) that performs the write or permission transition
 *   itself and returns ARM64_TEXT_PROTECT_HANDLED.
 *
 * Paths that create or alter kernel-executable mappings outside
 * arch/arm64/mm/pageattr.c (change_memory_common()) and
 * arch/arm64/kernel/patching.c:
 *   - Early boot image & idmap (arch/arm64/kernel/pi/map_kernel.c,
 *     arch/arm64/kernel/pi/map_range.c): maps kernel text and init idmap as
 *     PAGE_KERNEL_ROX (or PAGE_KERNEL_EXEC under rodata=off) before backends
 *     activate; an enforcing monitor must scan existing executable mappings
 *     once at activation and reject rodata=off RWX text.
 *   - Secondary idmap and KPTI trampoline (arch/arm64/mm/mmu.c: create_idmap()
 *     and map_entry_trampoline()): create_idmap() maps __idmap_text as
 *     PAGE_KERNEL_ROX in idmap_pg_dir during paging_init(); map_entry_trampoline()
 *     maps __entry_tramp_text into tramp_pg_dir and FIX_ENTRY_TRAMP_TEXT1 at
 *     core_initcall when KPTI is active, bypassing pageattr.c.
 *   - Boot-time and system-wide alternatives (arch/arm64/kernel/alternative.c:
 *     apply_boot_alternatives(), apply_alternatives_all()): patch kernel text
 *     via lm_alias() before pure_initcall; covered only by a monitor's
 *     activation scan.
 *   - mm/execmem.c fallback (__execmem_init() default PAGE_KERNEL_EXEC):
 *     unreachable on arm64 because arch/arm64/mm/init.c overrides
 *     execmem_arch_setup() and configures every range with PAGE_KERNEL (NX).
 *   - Downstream execmem confinement (mm/execmem_confine.c,
 *     arch/arm64/mm/ctxr_execmem.c): vmap_pages_range() inherits PAGE_KERNEL
 *     from execmem_arch_setup(), so pages become executable only later via
 *     set_memory_rox() -> change_memory_common().
 *   - vmap() / __vmalloc_node_range(): vmap() forces pgprot_nx(prot) in
 *     mm/vmalloc.c; no __vmalloc_node_range() caller on arm64 passes an
 *     executable pgprot.
 *   - update_mapping_prot() (arch/arm64/mm/mmu.c) and set_direct_map_*() /
 *     set_memory_valid() (arch/arm64/mm/pageattr.c): only tighten kernel
 *     mappings to PAGE_KERNEL_RO or toggle linear-map valid/RW bits on
 *     already-PXN mappings; never clear PTE_PXN.
 *   - Hibernate / kexec transitional tables (arch/arm64/mm/trans_pgd.c):
 *     trans_pgd_idmap_page() is hooked via arm64_text_protect_prepare_exec();
 *     trans_pgd_create_copy() clones init_mm executable PTEs and
 *     trans_pgd_copy_el2_vectors() copies __hyp_stub_vectors into a data page
 *     without going through pageattr.c or patching.c (will fail under a
 *     page-table-enforcing monitor unless mediated or disabled).
 *   - EFI runtime mappings (arch/arm64/kernel/efi.c): efi_create_mapping()
 *     and efi_set_mapping_permissions() populate efi_mm at early_initcall;
 *     arm64_efi_rt_init() validates executable EFI descriptors via
 *     arm64_text_protect_check_exec_phys() and disables EFI runtime services
 *     on failure.
 */
#ifndef __ASM_TEXT_PROTECT_H
#define __ASM_TEXT_PROTECT_H

#include <linux/jump_label.h>
#include <linux/types.h>

/**
 * ARM64_TEXT_PROTECT_HANDLED - Positive return indicating backend completion
 *
 * Text-protection hooks return:
 *   < 0 : operation refused (e.g. -EPERM)
 *   = 0 : operation approved (advisory); caller performs the write or PTE update
 *   > 0 : ARM64_TEXT_PROTECT_HANDLED; backend already performed the write or
 *         permission transition itself (required for real enforcement)
 */
#define ARM64_TEXT_PROTECT_HANDLED	1

struct arm64_insn_table;
struct arm64_text_protect_ops;

#ifdef CONFIG_ARM64_TEXT_PROTECT

/**
 * struct arm64_text_protect_ops - Backend callbacks for kernel text protection
 * @write_insn:        Validate or perform a 4-byte instruction write at @addr.
 * @write_literal_u64: Validate or perform an 8-byte literal write in text.
 * @copy_insn:         Validate or copy @len bytes from @src into RX @dst.
 * @set_insn:          Validate or fill @len bytes at RX @dst with @insn.
 * @check_patch_batch: Pre-validate @cnt (addr, insn) pairs before stop_machine.
 * @prepare_exec:      Validate or mark a kernel virtual range [@addr, +@len)
 *                     as kernel-executable.
 * @revoke_exec:       Optional callback invoked after executable permissions
 *                     have been removed and flushed for [@addr, +@len) so an
 *                     enforcing backend can demote pages back to ordinary RAM.
 * @check_exec_phys:   Validate a physical range [@phys, +@len) mapped
 *                     kernel-executable outside init_mm (e.g. EFI runtime).
 * @allow_refused_alternatives: If %true, a refused boot/system alternative
 *                     leaves the original instruction sequence intact and
 *                     masks that capability out of applied_alternatives
 *                     instead of panicking (intended for bring-up debug only).
 *
 * Only a backend that performs the write or permission change itself in a
 * more-privileged context and returns ARM64_TEXT_PROTECT_HANDLED enforces
 * text integrity; returning 0 is advisory because memory can still change
 * through another mapping or directly from the kernel.
 *
 * Callbacks invoked from arch/arm64/kernel/patching.c (@write_insn,
 * @write_literal_u64, @copy_insn, @set_insn, @check_patch_batch) may run in
 * non-preemptible or stop_machine context and must not sleep or take locks
 * that could deadlock with patch_lock.
 */
struct arm64_text_protect_ops {
	int (*write_insn)(void *addr, u32 insn);
	int (*write_literal_u64)(void *addr, u64 val);
	int (*copy_insn)(void *dst, const void *src, size_t len);
	int (*set_insn)(void *dst, u32 insn, size_t len);
	int (*check_patch_batch)(void *addrs[], const u32 insns[], int cnt);
	int (*prepare_exec)(unsigned long addr, size_t len);
	void (*revoke_exec)(unsigned long addr, size_t len);
	int (*check_exec_phys)(phys_addr_t phys, size_t len);
	bool allow_refused_alternatives;
};

DECLARE_STATIC_KEY_FALSE(arm64_text_protect_key);

int __arm64_text_protect_write_insn(void *addr, u32 insn);
int __arm64_text_protect_write_literal_u64(void *addr, u64 val);
int __arm64_text_protect_copy_insn(void *dst, const void *src, size_t len);
int __arm64_text_protect_set_insn(void *dst, u32 insn, size_t len);
int __arm64_text_protect_check_patch_batch(void *addrs[], const u32 insns[],
					   int cnt);
int __arm64_text_protect_prepare_exec(unsigned long addr, size_t len);
void __arm64_text_protect_revoke_exec(unsigned long addr, size_t len);
int __arm64_text_protect_check_exec_phys(phys_addr_t phys, size_t len);
bool arm64_text_protect_refusal_is_fatal(void);

/**
 * arm64_text_protect_register_ops - Install and activate a text-protect backend
 * @ops: Complete operations vector; every callback must be non-NULL.
 *
 * Registration is one-shot and synchronized with cmpxchg().
 *
 * Return: 0 on success, -EINVAL if @ops is incomplete, -EBUSY if a backend
 * is already installed.
 */
int arm64_text_protect_register_ops(const struct arm64_text_protect_ops *ops);

/**
 * arm64_text_protect_unregister_ops - Disable and remove a text-protect backend
 * @ops: Operations vector previously passed to arm64_text_protect_register_ops().
 *
 * Disables arm64_text_protect_key, waits for in-flight callers to complete,
 * and clears the active backend pointer. Intended for unwinding a failed
 * early backend activation before enforcement starts.
 */
void arm64_text_protect_unregister_ops(const struct arm64_text_protect_ops *ops);

/**
 * arm64_text_protect_enable_scan - Activate the advisory software scanner
 * @tables:       Array of @nr_tables classified instruction tables.
 * @nr_tables:    Number of entries in @tables.
 * @enforce_mask: ARM64_INSN_RULE_* class bitmask that causes refusal (-EPERM).
 * @report_mask:  ARM64_INSN_RULE_* class bitmask logged without refusal.
 *
 * Configures the built-in software instruction scanner with @tables and
 * enables arm64_text_protect_key. This backend is advisory only: it checks
 * the source buffer or target range before the kernel performs the write or
 * permission change, and does not prevent subsequent modification through
 * another mapping or by the kernel itself.
 *
 * Return: 0 on success, -EINVAL on invalid arguments, -EBUSY if another
 * backend has already been registered.
 */
int arm64_text_protect_enable_scan(const struct arm64_insn_table *const *tables,
				   size_t nr_tables, u32 enforce_mask,
				   u32 report_mask);

static __always_inline bool arm64_text_protect_enabled(void)
{
	return static_branch_unlikely(&arm64_text_protect_key);
}

static __always_inline int arm64_text_protect_write_insn(void *addr, u32 insn)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_write_insn(addr, insn);
	return 0;
}

static __always_inline int arm64_text_protect_write_literal_u64(void *addr,
								u64 val)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_write_literal_u64(addr, val);
	return 0;
}

static __always_inline int arm64_text_protect_copy_insn(void *dst,
							const void *src,
							size_t len)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_copy_insn(dst, src, len);
	return 0;
}

static __always_inline int arm64_text_protect_set_insn(void *dst, u32 insn,
						       size_t len)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_set_insn(dst, insn, len);
	return 0;
}

static __always_inline int
arm64_text_protect_check_patch_batch(void *addrs[], const u32 insns[], int cnt)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_check_patch_batch(addrs, insns, cnt);
	return 0;
}

static __always_inline int arm64_text_protect_prepare_exec(unsigned long addr,
							   size_t len)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_prepare_exec(addr, len);
	return 0;
}

static __always_inline void arm64_text_protect_revoke_exec(unsigned long addr,
							   size_t len)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		__arm64_text_protect_revoke_exec(addr, len);
}

static __always_inline int arm64_text_protect_check_exec_phys(phys_addr_t phys,
							      size_t len)
{
	if (static_branch_unlikely(&arm64_text_protect_key))
		return __arm64_text_protect_check_exec_phys(phys, len);
	return 0;
}

#else /* !CONFIG_ARM64_TEXT_PROTECT */

static __always_inline void
arm64_text_protect_unregister_ops(const struct arm64_text_protect_ops *ops)
{
}

static __always_inline bool arm64_text_protect_enabled(void)
{
	return false;
}

static __always_inline int arm64_text_protect_write_insn(void *addr, u32 insn)
{
	return 0;
}

static __always_inline int arm64_text_protect_write_literal_u64(void *addr,
								u64 val)
{
	return 0;
}

static __always_inline int arm64_text_protect_copy_insn(void *dst,
							const void *src,
							size_t len)
{
	return 0;
}

static __always_inline int arm64_text_protect_set_insn(void *dst, u32 insn,
						       size_t len)
{
	return 0;
}

static __always_inline int
arm64_text_protect_check_patch_batch(void *addrs[], const u32 insns[], int cnt)
{
	return 0;
}

static __always_inline int arm64_text_protect_prepare_exec(unsigned long addr,
							   size_t len)
{
	return 0;
}

static __always_inline void arm64_text_protect_revoke_exec(unsigned long addr,
							   size_t len)
{
}

static __always_inline int arm64_text_protect_check_exec_phys(phys_addr_t phys,
							      size_t len)
{
	return 0;
}

static __always_inline bool arm64_text_protect_refusal_is_fatal(void)
{
	return true;
}

#endif /* CONFIG_ARM64_TEXT_PROTECT */

#endif /* __ASM_TEXT_PROTECT_H */
