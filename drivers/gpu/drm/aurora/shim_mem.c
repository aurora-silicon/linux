// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal C-macro bridge for drivers/gpu/drm/aurora/shim/mem.rs.
 *
 * Only arch- or config-dependent C macros / per-CPU inline helpers that have
 * no exported kernel symbol or rust_helper_* wrapper live here. All logic,
 * pools, SG cursors, userptr pinning, TLBI/cache ops, and module parameters
 * live in shim/mem.rs.
 */

#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_subpage.h>
#include <linux/module.h>
#include <linux/page-flags.h>
#include <linux/percpu.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/vmalloc.h>

#include "shim_internal.h"

void *aurora_page_address(struct page *page)
{
	return page_address(page);
}

struct page *aurora_virt_to_page(const void *cpu)
{
	return virt_to_page(cpu);
}

u64 aurora_virt_to_phys(const void *cpu)
{
	return (u64)virt_to_phys(cpu);
}

void *aurora_vmap_pages(struct page **pages, unsigned int nr_pages, bool wc)
{
	return vmap(pages, nr_pages, VM_MAP,
		    wc ? pgprot_writecombine(PAGE_KERNEL) : PAGE_KERNEL);
}

bool aurora_page_is_file_lru(struct page *page)
{
	struct folio *folio = page_folio(page);

	return !folio_test_anon(folio) && !folio_test_swapbacked(folio) &&
	       !folio_test_unevictable(folio) && !folio_test_mlocked(folio);
}

#ifdef CONFIG_MM_SUBPAGE
unsigned long aurora_mm_page_size(const struct mm_struct *mm)
{
	return mm_page_size(mm);
}
#endif

void aurora_memcg_put(void *memcg)
{
	mem_cgroup_put(memcg);
}

void *aurora_memcg_enter(void *memcg)
{
	return set_active_memcg(memcg);
}

void aurora_memcg_leave(void *old)
{
	set_active_memcg(old);
}

void *aurora_memcg_active(void)
{
#ifdef CONFIG_MEMCG
	return in_task() ? current->active_memcg : this_cpu_read(int_active_memcg);
#else
	return NULL;
#endif
}

#if defined(CONFIG_KUNIT) && defined(CONFIG_CPU_FREQ)
/* Rust #[kunit_tests] in shim/clpc.rs calls freq_constraints_init(). */
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
#endif
