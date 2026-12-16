// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extensible Firmware Interface
 *
 * Based on Extensible Firmware Interface Specification version 2.4
 *
 * Copyright (C) 2013, 2014 Linaro Ltd.
 */

#include <linux/efi.h>
#include <linux/init.h>
#include <linux/kmemleak.h>
#include <linux/kthread.h>
#include <linux/screen_info.h>
#include <linux/vmalloc.h>

#include <asm/apple_sprr.h>
#include <asm/ctxr_execmem.h>
#include <asm/efi.h>
#include <asm/pgtable-hooks.h>
#include <asm/stacktrace.h>
#include <asm/text-protect.h>
#include <asm/vmap_stack.h>
#include <asm/vmsa_ops.h>

static bool region_is_misaligned(const efi_memory_desc_t *md)
{
	if (PAGE_SIZE == EFI_PAGE_SIZE)
		return false;
	return !PAGE_ALIGNED(md->phys_addr) ||
	       !PAGE_ALIGNED(md->num_pages << EFI_PAGE_SHIFT);
}

static bool __init efi_strict_wx(void)
{
	return arm64_pgtable_write_hooks_enabled() ||
	       arm64_text_protect_enabled();
}

/*
 * Only regions of type EFI_RUNTIME_SERVICES_CODE need to be
 * executable, everything else can be mapped with the XN bits
 * set. Also take the new (optional) RO/XP bits into account.
 *
 * Under a page-table or text-protect backend that enforces strict W^X on
 * kernel-privileged mappings, never produce a writable+executable protection,
 * not even transiently before efi_set_mapping_permissions(). Regions covered
 * by an EFI Memory Attributes Table start RO NX and are finalized in
 * efi_set_mapping_permissions(); regions with no usable W^X attributes return
 * -EACCES so runtime services are skipped cleanly.
 */
static int __init create_mapping_protection(efi_memory_desc_t *md,
					    ptval_t *prot_out)
{
	u64 attr = md->attribute;
	u32 type = md->type;
	u64 size = md->num_pages << EFI_PAGE_SHIFT;

	if (type == EFI_MEMORY_MAPPED_IO) {
		pgprot_t prot = __pgprot(PROT_DEVICE_nGnRE);

		if (arm64_is_protected_mmio(md->phys_addr, size))
			prot = pgprot_encrypted(prot);
		else
			prot = pgprot_decrypted(prot);
		*prot_out = pgprot_val(prot);
		return 0;
	}

	if (region_is_misaligned(md)) {
		static bool __initdata code_is_misaligned;

		/*
		 * Regions that are not aligned to the OS page size cannot be
		 * mapped with strict permissions, as those might interfere
		 * with the permissions that are needed by the adjacent
		 * region's mapping. However, if we haven't encountered any
		 * misaligned runtime code regions so far, we can safely use
		 * non-executable permissions for non-code regions.
		 */
		code_is_misaligned |= (type == EFI_RUNTIME_SERVICES_CODE);

		if (code_is_misaligned) {
			if (efi_strict_wx()) {
				pr_warn("EFI runtime services disabled: misaligned region %pa+%#llx would require RWX mapping\n",
					&md->phys_addr, size);
				return -EACCES;
			}
			*prot_out = pgprot_val(PAGE_KERNEL_EXEC);
			return 0;
		}

		*prot_out = pgprot_val(PAGE_KERNEL);
		return 0;
	}

	/* R-- */
	if ((attr & (EFI_MEMORY_XP | EFI_MEMORY_RO)) ==
	    (EFI_MEMORY_XP | EFI_MEMORY_RO)) {
		*prot_out = pgprot_val(PAGE_KERNEL_RO);
		return 0;
	}

	/* R-X */
	if (attr & EFI_MEMORY_RO) {
		*prot_out = pgprot_val(PAGE_KERNEL_ROX);
		return 0;
	}

	/* RW- */
	if (((attr & (EFI_MEMORY_RP | EFI_MEMORY_WP | EFI_MEMORY_XP)) ==
	     EFI_MEMORY_XP) ||
	    type != EFI_RUNTIME_SERVICES_CODE) {
		*prot_out = pgprot_val(PAGE_KERNEL);
		return 0;
	}

	/*
	 * EFI_RUNTIME_SERVICES_CODE with neither RO nor XP in the memory map.
	 * Under strict W^X, defer final RX / RW-NX permissions to the Memory
	 * Attributes Table (starting RO NX) or reject if no table is present.
	 */
	if (efi_strict_wx()) {
		if (efi_enabled(EFI_MEM_ATTR)) {
			*prot_out = pgprot_val(PAGE_KERNEL_RO);
			return 0;
		}
		pr_warn("EFI runtime services disabled: region %pa+%#llx has no W^X attributes (attr=%#llx) and would require RWX mapping\n",
			&md->phys_addr, size, attr);
		return -EACCES;
	}

	/* RWX */
	*prot_out = pgprot_val(PAGE_KERNEL_EXEC);
	return 0;
}

int __init efi_create_mapping(struct mm_struct *mm, efi_memory_desc_t *md)
{
	u64 size = md->num_pages << EFI_PAGE_SHIFT;
	ptval_t prot_val = 0;
	bool page_mappings_only = (md->type == EFI_RUNTIME_SERVICES_CODE ||
				   md->type == EFI_RUNTIME_SERVICES_DATA);
	int ret;

	ret = create_mapping_protection(md, &prot_val);
	if (ret)
		return ret;

	if (!(prot_val & PTE_PXN) && arm64_text_protect_enabled()) {
		ret = arm64_text_protect_check_exec_phys(md->phys_addr, size);
		if (ret < 0) {
			pr_warn("EFI runtime services disabled: text-protect refused executable region %pa+%#llx (%d)\n",
				&md->phys_addr, size, ret);
			return ret;
		}
	}

	/*
	 * If this region is not aligned to the page size used by the OS, the
	 * mapping will be rounded outwards, and may end up sharing a page
	 * frame with an adjacent runtime memory region. Given that the page
	 * table descriptor covering the shared page will be rewritten when the
	 * adjacent region gets mapped, we must avoid block mappings here so we
	 * don't have to worry about splitting them when that happens.
	 */
	if (region_is_misaligned(md))
		page_mappings_only = true;

	create_pgd_mapping(mm, md->phys_addr, md->virt_addr, size,
			   __pgprot(prot_val | PTE_NG), page_mappings_only);
	return 0;
}

struct set_perm_data {
	const efi_memory_desc_t	*md;
	bool			has_bti;
	bool			strict_wx;
};

static int __init set_permissions(pte_t *ptep, unsigned long addr, void *data)
{
	struct set_perm_data *spd = data;
	const efi_memory_desc_t *md = spd->md;
	pte_t pte = __ptep_get(ptep);

	if (spd->strict_wx) {
		if (md->attribute & EFI_MEMORY_RO) {
			pte = clear_pte_bit(pte, __pgprot(PTE_WRITE));
			pte = set_pte_bit(pte, __pgprot(PTE_RDONLY));
		} else {
			pte = clear_pte_bit(pte, __pgprot(PTE_RDONLY));
			pte = set_pte_bit(pte, __pgprot(PTE_WRITE));
		}

		if (md->attribute & EFI_MEMORY_XP) {
			pte = clear_pte_bit(pte, __pgprot(PTE_GP));
			pte = set_pte_bit(pte, __pgprot(PTE_PXN));
		} else {
			pte = clear_pte_bit(pte, __pgprot(PTE_PXN));
			if (system_supports_bti_kernel() && spd->has_bti)
				pte = set_pte_bit(pte, __pgprot(PTE_GP));
		}
	} else {
		if (md->attribute & EFI_MEMORY_RO) {
			pte = clear_pte_bit(pte, __pgprot(PTE_WRITE));
			pte = set_pte_bit(pte, __pgprot(PTE_RDONLY));
		}
		if (md->attribute & EFI_MEMORY_XP)
			pte = set_pte_bit(pte, __pgprot(PTE_PXN));
		else if (system_supports_bti_kernel() && spd->has_bti)
			pte = set_pte_bit(pte, __pgprot(PTE_GP));
	}
	__set_pte(ptep, pte);
	return 0;
}

int __init efi_set_mapping_permissions(struct mm_struct *mm,
				       efi_memory_desc_t *md,
				       bool has_bti)
{
	bool strict = efi_strict_wx();
	u64 size = md->num_pages << EFI_PAGE_SHIFT;
	struct set_perm_data data = { md, has_bti, strict };

	BUG_ON(md->type != EFI_RUNTIME_SERVICES_CODE &&
	       md->type != EFI_RUNTIME_SERVICES_DATA);

	if (region_is_misaligned(md)) {
		if (strict) {
			pr_warn("EFI runtime services disabled: misaligned memattr region %pa+%#llx\n",
				&md->phys_addr, size);
			return -EACCES;
		}
		return 0;
	}

	if (strict) {
		if (!(md->attribute & (EFI_MEMORY_RO | EFI_MEMORY_XP))) {
			pr_warn("EFI runtime services disabled: memattr region %pa+%#llx has no W^X attributes (attr=%#llx)\n",
				&md->phys_addr, size, md->attribute);
			return -EACCES;
		}
		if (!(md->attribute & EFI_MEMORY_XP) &&
		    arm64_text_protect_enabled()) {
			int ret = arm64_text_protect_check_exec_phys(md->phys_addr,
								     size);

			if (ret < 0) {
				pr_warn("EFI runtime services disabled: text-protect refused executable memattr region %pa+%#llx (%d)\n",
					&md->phys_addr, size, ret);
				return ret;
			}
		}
	}

	/*
	 * Calling apply_to_page_range() is only safe on regions that are
	 * guaranteed to be mapped down to pages. Since we are only called
	 * for regions that have been mapped using efi_create_mapping() above
	 * (and this is checked by the generic Memory Attributes table parsing
	 * routines), there is no need to check that again here.
	 */
	return apply_to_page_range(mm, md->virt_addr, size,
				   set_permissions, &data);
}

/*
 * UpdateCapsule() depends on the system being shutdown via
 * ResetSystem().
 */
bool efi_poweroff_required(void)
{
	return efi_enabled(EFI_RUNTIME_SERVICES);
}

asmlinkage efi_status_t efi_handle_corrupted_x18(efi_status_t s, const char *f)
{
	pr_err_ratelimited(FW_BUG "register x18 corrupted by EFI %s\n", f);
	return s;
}

void arch_efi_call_virt_setup(void)
{
	efi_runtime_assert_lock_held();

	if (preemptible() && (current->flags & PF_KTHREAD)) {
		/*
		 * Disable migration to ensure that a preempted EFI runtime
		 * service call will be resumed on the same CPU. This avoids
		 * potential issues with EFI runtime calls that are preempted
		 * while polling for an asynchronous completion of a secure
		 * firmware call, which may not permit the CPU to change.
		 */
		migrate_disable();
		kthread_use_mm(&efi_mm);
	} else {
		efi_virtmap_load();
	}

	__efi_fpsimd_begin();

	/*
	 * Enable access to the valid TTBR0_EL1 and invoke the errata
	 * workaround directly since there is no return from exception when
	 * invoking the EFI run-time services.
	 */
	uaccess_ttbr0_enable();
	post_ttbr_update_workaround();
}

void arch_efi_call_virt_teardown(void)
{
	__efi_fpsimd_end();

	/*
	 * Defer the switch to the current thread's TTBR0_EL1 until
	 * uaccess_enable(). Do so before efi_virtmap_unload() updates the
	 * saved TTBR0 value, so the userland page tables are not activated
	 * inadvertently over the back of an exception.
	 */
	uaccess_ttbr0_disable();

	if (preemptible() && (current->flags & PF_KTHREAD)) {
		kthread_unuse_mm(&efi_mm);
		migrate_enable();
	} else {
		efi_virtmap_unload();
	}
}

asmlinkage u64 *efi_rt_stack_top __ro_after_init;

asmlinkage efi_status_t __efi_rt_asm_recover(void);

bool efi_runtime_fixup_exception(struct pt_regs *regs, const char *msg)
{
	 /* Check whether the exception occurred while running the firmware */
	if (!current_in_efi() || regs->pc >= TASK_SIZE_64)
		return false;

	pr_err(FW_BUG "Unable to handle %s in EFI runtime service\n", msg);
	add_taint(TAINT_FIRMWARE_WORKAROUND, LOCKDEP_STILL_OK);
	clear_bit(EFI_RUNTIME_SERVICES, &efi.flags);

	regs->regs[0]	= EFI_ABORTED;
	regs->regs[30]	= efi_rt_stack_top[-1];
	regs->pc	= (u64)__efi_rt_asm_recover;

	if (IS_ENABLED(CONFIG_SHADOW_CALL_STACK))
		regs->regs[18] = efi_rt_stack_top[-2];

	return true;
}

/* EFI requires 8 KiB of stack space for runtime services */
static_assert(THREAD_SIZE >= SZ_8K);

static int __init sprr_check_efi_pte(pte_t *ptep, unsigned long addr, void *data)
{
	pteval_t val = pte_val(__ptep_get(ptep));

	/* SPRR makes a privileged RWX mapping executable but read-only. */
	return (val & (PTE_PXN | PTE_RDONLY)) ? 0 : -EACCES;
}

static bool __init sprr_efi_runtime_ok(void)
{
	efi_memory_desc_t *md;

	if (!apple_sprr_active)
		return true;

	/*
	 * Check the final mappings after applying the memory attributes
	 * table. Firmware may mix mutable data and code on the same page.
	 * The EL0 JIT fault path cannot resolve writes from firmware.
	 */
	for_each_efi_memory_desc(md) {
		unsigned long start, end;
		int err;

		if (!(md->attribute & EFI_MEMORY_RUNTIME) ||
		    (md->type != EFI_RUNTIME_SERVICES_CODE &&
		     md->type != EFI_RUNTIME_SERVICES_DATA))
			continue;

		start = md->virt_addr & PAGE_MASK;
		end = PAGE_ALIGN(md->virt_addr + (md->num_pages << EFI_PAGE_SHIFT));
		err = apply_to_existing_page_range(&efi_mm, start, end - start,
						   sprr_check_efi_pte, NULL);
		if (err) {
			pr_warn("SPRR: EFI runtime services disabled, cannot verify W^X (%d)\n",
				err);
			return false;
		}
	}

	return true;
}

static int __init text_protect_efi_has_exec_pte(pte_t *ptep, unsigned long addr,
						void *data)
{
	pteval_t val = pte_val(__ptep_get(ptep));
	bool *has_exec = data;

	if ((val & PTE_VALID) && !(val & PTE_PXN))
		*has_exec = true;
	return 0;
}

static bool __init text_protect_efi_runtime_ok(void)
{
	efi_memory_desc_t *md;

	if (!arm64_text_protect_enabled())
		return true;

	for_each_efi_memory_desc(md) {
		unsigned long start, end;
		bool has_exec = false;
		size_t size;
		int err;

		if (!(md->attribute & EFI_MEMORY_RUNTIME) ||
		    (md->type != EFI_RUNTIME_SERVICES_CODE &&
		     md->type != EFI_RUNTIME_SERVICES_DATA))
			continue;

		size = md->num_pages << EFI_PAGE_SHIFT;
		start = md->virt_addr & PAGE_MASK;
		end = PAGE_ALIGN(md->virt_addr + size);
		err = apply_to_existing_page_range(&efi_mm, start, end - start,
						   text_protect_efi_has_exec_pte,
						   &has_exec);
		if (err) {
			pr_warn("arm64_text_protect: EFI runtime services disabled, cannot inspect PTEs (%d)\n",
				err);
			return false;
		}
		if (!has_exec)
			continue;

		err = arm64_text_protect_check_exec_phys(md->phys_addr, size);
		if (err < 0) {
			pr_warn("arm64_text_protect: EFI runtime services disabled (%d)\n",
				err);
			return false;
		}
	}

	return true;
}

static int __init arm64_efi_rt_init(void)
{
	void *p;

	if (!efi_enabled(EFI_RUNTIME_SERVICES))
		return 0;

	if (arm64_vmsa_has_cap(ARM64_VMSA_CAP_NO_EFI_RUNTIME)) {
		pr_info("EFI runtime services disabled by active VMSA ops backend.\n");
		clear_bit(EFI_RUNTIME_SERVICES, &efi.flags);
		return 0;
	}

	if (!ctxr_exec_efi_runtime_ok() || !sprr_efi_runtime_ok() ||
	    !text_protect_efi_runtime_ok()) {
		clear_bit(EFI_RUNTIME_SERVICES, &efi.flags);
		return 0;
	}

	p = arch_alloc_vmap_stack(THREAD_SIZE, NUMA_NO_NODE);
	if (!p) {
		pr_warn("Failed to allocate EFI runtime stack\n");
		clear_bit(EFI_RUNTIME_SERVICES, &efi.flags);
		return -ENOMEM;
	}

	kmemleak_not_leak(p);
	efi_rt_stack_top = p + THREAD_SIZE;
	return 0;
}
core_initcall(arm64_efi_rt_init);
