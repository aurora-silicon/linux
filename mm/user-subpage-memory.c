// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fault, fork, zap and mapping paths for mms whose user mapping granule differs
 * from the native page size. mm/memory.c dispatches here; the backing slots
 * themselves are managed in mm/user-subpage.c.
 */
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/delayacct.h>
#include <linux/export.h>
#include <linux/highmem.h>
#include <linux/huge_mm.h>
#include <linux/kmsan.h>
#include <linux/khugepaged.h>
#include <linux/ksm.h>
#include <linux/leafops.h>
#include <linux/memcontrol.h>
#include <linux/mm_inline.h>
#include <linux/mm_subpage.h>
#include <linux/mmu_notifier.h>
#include <linux/oom.h>
#include <linux/overflow.h>
#include <linux/pagemap.h>
#include <linux/pgalloc.h>
#include <linux/rmap.h>
#include <linux/shmem_fs.h>
#include <linux/slab.h>
#include <linux/swap.h>
#include <linux/swap_ops.h>
#include <linux/userfaultfd_k.h>
#include <linux/vmstat.h>

#include <asm/tlb.h>
#include <asm/tlbflush.h>

#include "internal.h"
#include "swap.h"
#include "swap_table.h"
#include "user-subpage-internal.h"
#include "user-subpage-memory.h"

/* One new native folio may publish several independently locked user leaves. */
static void subpage_add_new_lru(struct folio *folio, struct vm_area_struct *vma,
			      unsigned int mapped)
{
	folio_add_lru_vma(folio, vma);
	if (vma_test(vma, VMA_LOCKED_BIT))
		while (--mapped)
			mlock_folio(folio);
}

/* Destination allocation, folio locking and rmap preflight precede both PTLs. */
static int copy_pinned_subpage(struct vm_area_struct *dst_vma, pte_t *dst_pte,
		pte_t source_pte, unsigned long addr, int *rss,
		struct mm_subpage *source, struct mm_subpage **prealloc)
{
	struct mm_subpage *dest = *prealloc;
	struct folio *new;
	pte_t pte;
	bool fresh;
	int ret;

	if (!dest)
		return -EAGAIN;
	new = mm_subpage_folio(dest);
	VM_BUG_ON_FOLIO(!folio_test_locked(new), new);
	ret = copy_user_subpage_range(mm_subpage_page(dest), mm_subpage_offset(dest),
				mm_subpage_page(source), mm_subpage_offset(source),
				mm_subpage_size(source));
	if (ret)
		return ret;
	fresh = !mm_subpage_anon_root(dest);

	mm_subpage_set_exclusive(dest);
	ret = fresh ? mm_subpage_add_new_anon_rmap(dest, dst_vma, addr) :
		mm_subpage_add_anon_rmap(dest, dst_vma, addr);
	if (!ret) {
		if (fresh)
			subpage_add_new_lru(new, dst_vma, 1);
		rss[MM_ANONPAGES]++;
		pte = phys_pte_mm(dst_vma->vm_mm, mm_subpage_phys(dest), dst_vma->vm_page_prot);
		pte = maybe_mkwrite(pte_mkdirty(pte), dst_vma);
		if (userfaultfd_pte_wp(dst_vma, source_pte))
			pte = pte_mkuffd(pte);
		set_pte_at(dst_vma->vm_mm, addr, dst_pte, pte);
		*prealloc = NULL;
		folio_unlock(new);
	}
	/* An unconsumed reservation remains locked until the caller drops PTLs. */
	return ret;
}

#define SUBPAGE_PTE_BATCH_MAX 16

int copy_present_subpage_batch(struct vm_area_struct *dst_vma,
		struct vm_area_struct *src_vma, struct folio *folio,
		pte_t *src_pte, pte_t *ptentp, unsigned long addr, int max_nr,
		int *rss)
{
	struct mm_subpage *slots[SUBPAGE_PTE_BATCH_MAX];
	struct mm_struct *src_mm = src_vma->vm_mm;
	unsigned long page_size = mm_page_size(src_mm);
	pte_t pte = *ptentp;
	phys_addr_t base_phys = pte_phys_mm(src_mm, pte);
	fpb_t flags = FPB_MERGE_WRITE;
	unsigned int batch_max, nr, i, j;

	if (!(src_vma->vm_flags & VM_SHARED))
		flags |= FPB_RESPECT_DIRTY;
	if (vma_soft_dirty_enabled(src_vma))
		flags |= FPB_RESPECT_SOFT_DIRTY;

	batch_max = min_t(unsigned int, max_nr, SUBPAGE_PTE_BATCH_MAX);
	nr = folio_subpage_pte_batch_flags(src_vma, folio, src_pte, &pte,
					   batch_max, flags);
	if (nr <= 1)
		return 0;

	for (i = 0; i < nr; i++) {
		slots[i] = mm_subpage_get_from_phys(base_phys + i * page_size);
		if (!slots[i] || mm_subpage_pincount(slots[i])) {
			if (slots[i])
				mm_subpage_put(slots[i]);
			while (i--)
				mm_subpage_put(slots[i]);
			return 0;
		}
	}

	for (i = 0; i < nr; i++) {
		if (mm_subpage_dup_anon_rmap(slots[i], dst_vma, src_vma,
					     addr + i * page_size)) {
			for (j = 0; j < i; j++)
				mm_subpage_remove_anon_rmap(slots[j], dst_vma);
			for (j = 0; j < nr; j++)
				mm_subpage_put(slots[j]);
			return 0;
		}
	}

	/* Each lookup reference becomes the child's PTE reference. */
	rss[MM_ANONPAGES] += nr;
	*ptentp = pte;
	return nr;
}

/*
 * Out-of-line slow path for copy_present_anon_subpages(): handles pinned-slot
 * copy (-EBUSY) and drops the lookup reference on any rmap error.
 */
int copy_present_anon_subpage_slow(struct vm_area_struct *dst_vma,
		pte_t *dst_pte, pte_t ptent, unsigned long addr, int *rss,
		struct mm_subpage *slot, struct mm_subpage **prealloc, int err)
{
	if (err == -EBUSY)
		err = copy_pinned_subpage(dst_vma, dst_pte, ptent, addr, rss,
					  slot, prealloc);
	mm_subpage_put(slot);
	return err;
}

/* Skipping a busy owner must not trigger an avoidable global or memcg OOM. */
static struct folio *cow_subpage_speculative_folio(struct mm_struct *mm,
		struct vm_area_struct *vma, unsigned long addr)
{
	gfp_t alloc_gfp = GFP_HIGHUSER_MOVABLE | __GFP_NORETRY | __GFP_NOWARN;
	gfp_t charge_gfp = GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN;
	unsigned int order = max_t(unsigned int, mm_page_shift(mm), PAGE_SHIFT) - PAGE_SHIFT;
	struct folio *folio = vma_alloc_folio(alloc_gfp, order, vma, addr);

	if (!folio)
		return NULL;
	if (mem_cgroup_charge(folio, mm, charge_gfp)) {
		folio_put(folio);
		return NULL;
	}
	folio_throttle_swaprate(folio, charge_gfp);
	return folio;
}

/* The returned initialized slot owns a reference and has its folio locked. */
static struct mm_subpage *cow_subpage_prealloc(struct mm_struct *mm,
		struct vm_area_struct *vma, unsigned long addr,
		struct mm_subpage *source, bool force_private, bool *pooled,
		struct mm_struct *charge_mm)
{
	struct mm_subpage_pool *pool;
	struct mm_subpage *slot;
	struct folio *folio;
	unsigned int offset = vma_page_offset_at(vma, addr).offset;
	unsigned int retired_retries = 0;
	int err;

retry_private:
	pool = force_private ? NULL :
		mm_subpage_cow_pool_get_charged(mm, charge_mm, vma, addr);
	*pooled = pool != NULL;
	if (!pool)
		pool = mm_subpage_pool_create_granule(GFP_KERNEL, mm_page_shift(mm));
	if (!pool)
		return ERR_PTR(-ENOMEM);
	for (;;) {
		if (*pooled)
			slot = source ? mm_subpage_copy_locked(pool, source) :
				mm_subpage_alloc_locked(pool);
		else
			slot = source ? mm_subpage_copy_at_locked(pool, source, offset) :
				mm_subpage_alloc_at_locked(pool, offset);
		if (!IS_ERR(slot) || PTR_ERR(slot) != -EAGAIN)
			break;
		folio = NULL;
		if (*pooled) {
			folio = cow_subpage_speculative_folio(charge_mm, vma, addr);
			if (!folio && mm_subpage_cow_wait_busy(pool)) {
				cond_resched();
				continue;
			}
		}
		/* No reusable owner exists after speculative allocation failed.
		 * Ordinary allocation/charge semantics are now appropriate.
		 */
		if (!folio)
			folio = folio_prealloc(charge_mm, vma, addr, false);
		if (!folio) {
			slot = ERR_PTR(-ENOMEM);
			break;
		}
		/* A concurrent cgroup move may change the fresh folio's charge. */
		if (*pooled && !mm_subpage_cow_folio_matches(pool, folio)) {
			folio_put(folio);
			mm_subpage_pool_put(pool);
			force_private = true;
			goto retry_private;
		}
		err = *pooled ? mm_subpage_pool_add_folio(pool, folio,
				GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN) :
			mm_subpage_pool_add_folio_at(pool, folio, offset, GFP_KERNEL);
		if (*pooled && err == -ENOMEM) {
			if (mm_subpage_cow_wait_busy(pool)) {
				folio_put(folio);
				cond_resched();
				continue;
			}
			err = mm_subpage_pool_add_folio(pool, folio, GFP_KERNEL);
		}
		if (err) {
			folio_put(folio);
			if (err == -EEXIST) {
				cond_resched();
				continue;
			}
			slot = ERR_PTR(err);
			break;
		}
	}
	if (!*pooled)
		mm_subpage_pool_close(pool);
	mm_subpage_pool_put(pool);
	if (*pooled && IS_ERR(slot) && PTR_ERR(slot) == -ESHUTDOWN) {
		if (++retired_retries > 1)
			force_private = true;
		goto retry_private;
	}
	return slot;
}

/* The child owns the pool; fork retains the source mm allocation charge. */
struct mm_subpage *fork_subpage_prealloc(struct vm_area_struct *dst_vma,
		struct mm_struct *src_mm, unsigned long addr)
{
	struct mm_subpage *slot;
	bool pooled, force_private = false;
	int err;

	for (;;) {
		slot = cow_subpage_prealloc(dst_vma->vm_mm, dst_vma, addr,
					    NULL, force_private, &pooled, src_mm);
		if (IS_ERR(slot))
			return slot;
		err = mm_subpage_prepare_anon_rmap(slot, dst_vma, addr);
		if (!err)
			return slot;
		folio_unlock(mm_subpage_folio(slot));
		mm_subpage_put(slot);
		if (!pooled || err != -ENOMEM)
			return ERR_PTR(err);
		force_private = true;
	}
}

static struct mm_subpage *anon_subpage_prealloc(struct mm_struct *mm,
		struct vm_area_struct *vma, unsigned long addr)
{
	struct mm_subpage_pool *pool = mm_subpage_pool_create_granule(GFP_KERNEL, mm_page_shift(mm));
	struct mm_subpage *slot = ERR_PTR(-ENOMEM);
	struct folio *folio;
	int ret;

	if (!pool)
		return slot;
	folio = folio_prealloc(mm, vma, addr, false);
	if (!folio)
		goto out;
	ret = mm_subpage_pool_add_folio(pool, folio, GFP_KERNEL);
	if (ret) {
		folio_put(folio);
		slot = ERR_PTR(ret);
		goto out;
	}
	slot = mm_subpage_alloc_at(pool, vma_page_offset_at(vma, addr).offset);
out:
	mm_subpage_pool_close(pool);
	mm_subpage_pool_put(pool);
	return slot;
}

static void zap_present_subpage(struct mmu_gather *tlb,
		struct vm_area_struct *vma, pte_t *pte, pte_t ptent,
		unsigned long addr, struct zap_details *details, int *rss,
		bool *force_flush, bool *force_break, bool *any_skipped)
{
	struct mm_subpage *slot = mm_subpage_get_from_phys(pte_phys_mm(tlb->mm, ptent));

	/* All small-granule anonymous PTEs must carry slot ownership. */
	if (WARN_ON_ONCE(!slot)) {
		*any_skipped = true;
		return;
	}
	ptep_get_and_clear_full(tlb->mm, addr, pte, tlb->fullmm);
	arch_check_zapped_pte(vma, ptent);
	tlb_remove_tlb_entry(tlb, pte, addr);
	if (unlikely(userfaultfd_pte_wp(vma, ptent)) &&
	    (!details || !(details->zap_flags & ZAP_FLAG_DROP_MARKER)) &&
	    cond_install_uffd_wp_ptes(vma, addr, pte, ptent, 1))
		*any_skipped = true;
	mm_subpage_remove_anon_rmap(slot, vma);
	rss[MM_ANONPAGES]--;
	/* Drop the lookup ref, then transfer the PTE ref to the TLB batch. */
	mm_subpage_put(slot);
	if (__tlb_remove_subpage(tlb, slot)) {
		*force_flush = true;
		*force_break = true;
	}
}

static int zap_present_subpage_batch(struct mmu_gather *tlb,
		struct vm_area_struct *vma, struct folio *folio, pte_t *pte,
		pte_t ptent, unsigned int max_nr, unsigned long addr,
		struct zap_details *details, int *rss, bool *force_flush,
		bool *force_break, bool *any_skipped)
{
	struct mm_subpage *slots[SUBPAGE_PTE_BATCH_MAX];
	struct mm_struct *mm = tlb->mm;
	unsigned long page_size = mm_page_size(mm);
	phys_addr_t base_phys = pte_phys_mm(mm, ptent);
	unsigned int batch_max, nr, i;

	batch_max = min_t(unsigned int, max_nr, SUBPAGE_PTE_BATCH_MAX);
	nr = folio_subpage_pte_batch(vma, folio, pte, ptent, batch_max, 0);
	nr = tlb_subpage_room(tlb, nr);
	if (nr <= 1) {
		zap_present_subpage(tlb, vma, pte, ptent, addr, details, rss,
				    force_flush, force_break, any_skipped);
		return 1;
	}

	for (i = 0; i < nr; i++) {
		slots[i] = mm_subpage_get_from_phys(base_phys + i * page_size);
		if (WARN_ON_ONCE(!slots[i])) {
			while (i--)
				mm_subpage_put(slots[i]);
			zap_present_subpage(tlb, vma, pte, ptent, addr,
					    details, rss, force_flush,
					    force_break, any_skipped);
			return 1;
		}
	}

	clear_full_ptes(mm, addr, pte, nr, tlb->fullmm);
	arch_check_zapped_pte(vma, ptent);
	tlb_remove_tlb_entries(tlb, pte, nr, addr);
	rss[MM_ANONPAGES] -= nr;
	for (i = 0; i < nr; i++) {
		mm_subpage_remove_anon_rmap(slots[i], vma);
		/* Drop the lookup ref, then transfer the PTE ref to the TLB batch. */
		mm_subpage_put(slots[i]);
		if (__tlb_remove_subpage(tlb, slots[i])) {
			*force_flush = true;
			*force_break = true;
			VM_WARN_ON_ONCE(i + 1 < nr);
		}
	}
	return nr;
}

int zap_present_anon_subpages(struct mmu_gather *tlb, struct vm_area_struct *vma,
		struct folio *folio, pte_t *pte, pte_t ptent, unsigned int max_nr,
		unsigned long addr, struct zap_details *details, int *rss,
		bool *force_flush, bool *force_break, bool *any_skipped)
{
	if (unlikely(folio_test_large(folio) && max_nr > 1 &&
		     !userfaultfd_pte_wp(vma, ptent)))
		return zap_present_subpage_batch(tlb, vma, folio, pte, ptent,
						 max_nr, addr, details, rss,
						 force_flush, force_break,
						 any_skipped);
	zap_present_subpage(tlb, vma, pte, ptent, addr, details, rss,
			    force_flush, force_break, any_skipped);
	return 1;
}

/* End of @nr_pages native pages at @addr, checked against the mm's granule. */
bool mm_insert_range_end(const struct mm_struct *mm, unsigned long addr,
		unsigned long nr_pages, unsigned long *end)
{
	unsigned long length;

	return IS_ALIGNED(addr, mm_page_size(mm)) &&
		!check_mul_overflow(nr_pages, PAGE_SIZE, &length) &&
		!check_add_overflow(addr, length, end);
}

int insert_pages_by_granule(struct vm_area_struct *vma, unsigned long addr,
		struct page **pages, unsigned long *num, pgprot_t prot)
{
	unsigned long length;
	int ret;

	if (check_mul_overflow(*num, PAGE_SIZE, &length))
		return -EOVERFLOW;
	ret = insert_page_range(vma, addr, pages, 0, &length, prot);
	/* A partially inserted native page is still an incomplete input page. */
	*num = DIV_ROUND_UP(length, PAGE_SIZE);
	return ret;
}

/* Explicit physical offset; the VMA and supplied page retain native ownership. */
vm_fault_t vmf_insert_page_offset(struct vm_area_struct *vma, unsigned long addr,
		struct page *page, unsigned int offset)
{
	struct mm_struct *mm = vma->vm_mm;
	unsigned long size = mm_page_size(mm);
	int err;

	if (!(vma->vm_flags & VM_MIXEDMAP) || (vma->vm_flags & VM_PFNMAP) ||
	    (addr & (size - 1)) || (offset & (size - 1)) ||
	    offset > PAGE_SIZE - size || addr < vma->vm_start ||
	    addr >= vma->vm_end || vma->vm_end - addr < size)
		return VM_FAULT_SIGBUS;
	err = insert_page(vma, addr, page, vma->vm_page_prot, false, offset);
	if (err == -ENOMEM)
		return VM_FAULT_OOM;
	if (err < 0 && err != -EBUSY)
		return VM_FAULT_SIGBUS;
	return VM_FAULT_NOPAGE;
}
EXPORT_SYMBOL_GPL(vmf_insert_page_offset);

int vm_map_pages_by_granule(struct vm_area_struct *vma, struct page **pages,
		unsigned long num, unsigned long offset, unsigned int subpage_offset)
{
	unsigned long bytes, available;

	if (offset >= num ||
	    check_mul_overflow(num - offset, PAGE_SIZE, &available) ||
	    subpage_offset >= PAGE_SIZE ||
	    check_mul_overflow(offset, PAGE_SIZE, &bytes) ||
	    check_add_overflow(bytes, (unsigned long)subpage_offset, &bytes))
		return -ENXIO;
	if (vma->vm_end - vma->vm_start >
	    available - subpage_offset)
		return -ENXIO;
	return vm_insert_pages_range(vma, vma->vm_start, pages, num, bytes,
				     vma->vm_end - vma->vm_start);
}

static int simple_ioremap_prep_granule(struct mm_struct *mm, unsigned long vm_len,
				       struct vm_page_offset pos,
				       phys_addr_t start_phys, unsigned long size,
				       struct vm_page_offset *physical)
{
	unsigned long granule = mm_page_size(mm);
	unsigned long offset, bias = start_phys & (granule - 1);

	/* Check that the physical memory area passed in looks valid */
	if (start_phys + size < start_phys)
		return -EINVAL;
	/*
	 * Preserve the historical allowance for unaligned I/O resources, using
	 * the target MM's granule for the prefix and final partial mapping.
	 */
	if (check_add_overflow(size, bias, &size) || size > ULONG_MAX - (granule - 1))
		return -EINVAL;
	size = ALIGN(size, granule);
	start_phys -= bias;
	if (start_phys + size < start_phys)
		return -EINVAL;
	if (pos.offset >= PAGE_SIZE || !IS_ALIGNED(pos.offset, granule) ||
	    check_mul_overflow(pos.index, PAGE_SIZE, &offset) ||
	    check_add_overflow(offset, (unsigned long)pos.offset, &offset))
		return -EINVAL;

	if (offset > size || vm_len > size - offset)
		return -EINVAL;

	start_phys += offset;
	physical->index = PHYS_PFN(start_phys);
	physical->offset = offset_in_page(start_phys);
	if (PFN_PHYS(physical->index) + physical->offset != start_phys)
		return -EINVAL;
	return 0;
}

int simple_ioremap_prepare_by_granule(struct vm_area_desc *desc)
{
	struct mmap_action *action = &desc->action;
	const phys_addr_t start = action->simple_ioremap.start_phys_addr;
	const unsigned long size = action->simple_ioremap.size;
	struct vm_page_offset physical, pos = { .index = desc->pgoff };
	int err;

	pos.offset = desc->subpage_offset;
	err = simple_ioremap_prep_granule(desc->mm, vma_desc_size(desc), pos,
					  start, size, &physical);
	if (err)
		return err;

	/* The I/O remap logic does the heavy lifting. */
	mmap_action_ioremap_full(desc, physical.index);
	action->remap.offset = physical.offset;
	return io_remap_pfn_range_prepare(desc);
}

int vm_iomap_memory_by_granule(struct vm_area_struct *vma, phys_addr_t start,
		unsigned long len)
{
	const unsigned long vm_start = vma->vm_start;
	const unsigned long vm_len = vma->vm_end - vm_start;
	struct vm_page_offset physical;
	int err;

	err = simple_ioremap_prep_granule(vma->vm_mm, vm_len,
					  vma_page_offset_at(vma, vm_start),
					  start, len, &physical);
	if (err)
		return err;

	/* Ok, let it rip */
	return io_remap_pfn_range_offset(vma, vm_start, physical.index, physical.offset,
					vm_len, vma->vm_page_prot);
}

/* Enter with the original PTE locked; a slot, not its native folio, is copied. */
vm_fault_t wp_subpage_copy(struct vm_fault *vmf)
	__releases(vmf->ptl)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct mm_subpage *source = NULL, *dest = NULL;
	struct folio *old = vmf->page ? page_folio(vmf->page) : NULL;
	struct folio *new = NULL;
	struct mmu_notifier_range range;
	bool copied = false, unshare = vmf->flags & FAULT_FLAG_UNSHARE;
	bool force_private = false, pooled, fresh, retry_private = false;
	vm_fault_t ret = VM_FAULT_SIGBUS;
	pte_t entry;
	int err;

	if (old && folio_test_anon(old)) {
		source = mm_subpage_get_from_phys(pte_phys_mm(mm, vmf->orig_pte));
		if (WARN_ON_ONCE(!source)) {
			pte_unmap_unlock(vmf->pte, vmf->ptl);
			return VM_FAULT_SIGBUS;
		}
		if (!mm_subpage_is_exclusive(source) && mm_subpage_mapcount(source) == 1 &&
		    folio_trylock(old)) {
			bool reusable = true;

			if (folio_test_swapcache(old)) {
				swp_entry_t entry = folio_page_swap_entry(old, &old->page);

				reusable = !swap_subpage_count(entry, mm_subpage_offset(source)) &&
					!(folio_test_writeback(old) &&
					  data_race(__swap_entry_to_info(old->swap)->flags &
						    SWP_STABLE_WRITES));
			}
			if (reusable)
				mm_subpage_try_reuse_anon(source);
			folio_unlock(old);
		}
		if (mm_subpage_is_exclusive(source)) {
			if (unshare) {
				pte_unmap_unlock(vmf->pte, vmf->ptl);
			} else {
				folio_xchg_last_cpupid(old, (1 << LAST_CPUPID_SHIFT) - 1);
				/* Exclusivity belongs to the slot, not PageAnonExclusive. */
				wp_page_reuse(vmf, NULL);
			}
			mm_subpage_put(source);
			return 0;
		}
	} else if (old) {
		folio_get(old);
	} else if (!is_zero_pfn(pte_pfn(vmf->orig_pte))) {
		/* Private device/PFN mappings need their own subpage contract. */
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		return VM_FAULT_SIGBUS;
	}
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
	delayacct_wpcopy_start();
	ret = vmf_anon_prepare(vmf);
	if (ret)
		goto out;
	ret = VM_FAULT_OOM;
retry_copy:
	dest = cow_subpage_prealloc(mm, vma, vmf->address, source, force_private,
				    &pooled, mm);
	if (IS_ERR(dest)) {
		if (PTR_ERR(dest) == -EHWPOISON)
			ret = VM_FAULT_HWPOISON;
		dest = NULL;
		goto out;
	}
	new = mm_subpage_folio(dest);
	if (old && !source) {
		err = copy_user_subpage_range(&new->page, mm_subpage_offset(dest), vmf->page,
					pte_phys_mm(mm, vmf->orig_pte) & ~PAGE_MASK,
					mm_page_size(mm));
		if (err) {
			folio_unlock(new);
			ret = VM_FAULT_HWPOISON;
			goto out;
		}
	}
	/* Initialisation is complete; the slot reference prevents migration/free.
	 * Do not carry a folio lock through MMU notifier callbacks.
	 */
	folio_unlock(new);
	mmu_notifier_range_init(&range, MMU_NOTIFY_CLEAR, 0, mm,
				vmf->address, vmf->address + mm_page_size(mm));
	mmu_notifier_invalidate_range_start(&range);
	/* Keep the folio alive after a concurrent zap can consume its PTE ref. */
	folio_get(new);
	folio_lock(new);
	ret = 0;
	/* A different fault may publish this owner's first PTE while we wait.
	 * Only the first publisher establishes folio rmap/LRU. Preflight nonlinear
	 * slot identity before taking PTL, with a fresh-folio fallback on ENOMEM.
	 */
	fresh = !mm_subpage_anon_root(dest);
	err = mm_subpage_prepare_anon_rmap(dest, vma, vmf->address);
	if (err) {
		ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
		retry_private = pooled && err == -ENOMEM;
		goto unlock_folio;
	}
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!vmf->pte)
		goto unlock_folio;
	if (!pte_same(ptep_get(vmf->pte), vmf->orig_pte)) {
		update_mmu_tlb(vma, vmf->address, vmf->pte);
		goto unlock_pte;
	}
	mm_subpage_set_exclusive(dest);
	err = fresh ? mm_subpage_add_new_anon_rmap(dest, vma, vmf->address) :
		mm_subpage_add_anon_rmap(dest, vma, vmf->address);
	if (WARN_ON_ONCE(err)) {
		ret = VM_FAULT_SIGBUS;
		goto unlock_pte;
	}
	entry = pte_sw_mkyoung(phys_pte_mm(mm, mm_subpage_phys(dest), vma->vm_page_prot));
	if (unshare) {
		if (pte_soft_dirty(vmf->orig_pte))
			entry = pte_mksoft_dirty(entry);
		if (pte_uffd(vmf->orig_pte))
			entry = pte_mkuffd(entry);
	} else {
		entry = maybe_mkwrite(pte_mkdirty(entry), vma);
	}
	BUG_ON(unshare && pte_write(entry));
	flush_cache_page(vma, vmf->address, pte_pfn(vmf->orig_pte));
	/* Break-before-make also orders removal of the old slot's rmap. */
	ptep_clear_flush(vma, vmf->address, vmf->pte);
	if (fresh)
		subpage_add_new_lru(new, vma, 1);
	set_pte_at(mm, vmf->address, vmf->pte, entry);
	update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
	if (source) {
		mm_subpage_remove_anon_rmap(source, vma);
	} else if (old) {
		mm_subpage_file_map_del(vma, pte_phys_mm(mm, vmf->orig_pte));
		folio_remove_rmap_pte(old, vmf->page, vma);
		dec_mm_counter(mm, mm_counter_file(old));
		inc_mm_counter(mm, MM_ANONPAGES);
	} else {
		ksm_might_unmap_zero_page(mm, vmf->orig_pte);
		inc_mm_counter(mm, MM_ANONPAGES);
	}
	dest = NULL; /* The new PTE owns the reference. */
	copied = true;
unlock_pte:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
unlock_folio:
	folio_unlock(new);
	folio_put(new);
	mmu_notifier_invalidate_range_end(&range);
	if (retry_private) {
		mm_subpage_put(dest);
		dest = NULL;
		force_private = true;
		retry_private = false;
		ret = VM_FAULT_OOM;
		goto retry_copy;
	}
out:
	if (dest)
		mm_subpage_put(dest);
	if (source) {
		if (copied)
			mm_subpage_put(source); /* Retired PTE reference, after TLBI. */
		mm_subpage_put(source); /* Source stabilisation reference. */
	} else if (old) {
		if (copied)
			folio_put(old);
		folio_put(old);
	}
	delayacct_wpcopy_end();
	return ret;
}

/* Widen or narrow one VMA's native-index invalidation to its own granule. */
void unmap_mapping_granule_range(struct vm_area_struct *vma, pgoff_t first_index,
		pgoff_t last_index, unsigned long *startp, unsigned long *sizep)
{
	unsigned long start = *startp, end;

	if (mm_page_size(vma->vm_mm) < PAGE_SIZE) {
		end = vma->vm_end;
		start = vma_filebacked_address(vma, first_index,
					       last_index - first_index + 1);
		/* The interval tree guarantees a nonempty intersection. */
		VM_BUG_ON_VMA(IS_ERR_VALUE(start), vma);
		if (last_index < vma_last_pgoff(vma))
			end = vma_address_at_offset(vma, (struct vm_page_offset) {
				.index = last_index + 1,
			});
	} else {
		unsigned long granule = mm_page_size(vma->vm_mm);

		end = min(start + *sizep, vma->vm_end);
		/* A native-page invalidation removes every overlapping leaf. */
		start = max(round_down(start, granule), vma->vm_start);
		end = min(round_up(end, granule), vma->vm_end);
	}
	*startp = start;
	*sizep = end - start;
}

/* Unmap affected user leaves, including coarse aliases; preserve private COW. */
void unmap_mapping_subpage_hole(struct address_space *mapping, loff_t first, u64 last)
{
	struct vm_area_struct *vma;
	struct zap_details details = { .skip_cows = true };

	i_mmap_lock_read(mapping);
	mapping_rmap_tree_foreach(vma, mapping,
				  first >> PAGE_SHIFT, (last - 1) >> PAGE_SHIFT) {
		unsigned long start, end, granule = mm_page_size(vma->vm_mm);
		u64 low = round_down((u64)first, granule), high = round_up(last, granule);
		struct vm_page_offset begin = { low >> PAGE_SHIFT, low & ~PAGE_MASK };
		struct vm_page_offset finish = { high >> PAGE_SHIFT, high & ~PAGE_MASK };
		struct vm_page_offset vbegin = vma_page_offset_at(vma, vma->vm_start);
		struct vm_page_offset vend = vma_page_offset_at(vma, vma->vm_end);
		struct mmu_gather tlb;

		if (begin.index < vbegin.index ||
		    (begin.index == vbegin.index && begin.offset <= vbegin.offset))
			start = vma->vm_start;
		else
			start = vma_address_at_offset(vma, begin);
		if (finish.index > vend.index ||
		    (finish.index == vend.index && finish.offset >= vend.offset))
			end = vma->vm_end;
		else
			end = vma_address_at_offset(vma, finish);
		if (IS_ERR_VALUE(start) || IS_ERR_VALUE(end) || start >= end)
			continue;
		tlb_gather_mmu(&tlb, vma->vm_mm);
		zap_vma_range_batched(&tlb, vma, start, end - start, &details);
		tlb_finish_mmu(&tlb);
	}
	i_mmap_unlock_read(mapping);
}

/*
 * Native truncation keeps its final partial page. Smaller-granule mms must
 * additionally discard complete granules in that native page, including
 * private COW copies. Call on both sides of cache truncation, as for the
 * ordinary unmap_mapping_range() calls.
 */
void unmap_mapping_subpage_tail(struct address_space *mapping, loff_t newsize)
{
	struct vm_area_struct *vma;
	struct zap_details details = { };
	pgoff_t index = newsize >> PAGE_SHIFT;
	unsigned int offset = newsize & ~PAGE_MASK;

	if (!offset)
		return;
	i_mmap_lock_read(mapping);
	mapping_rmap_tree_foreach(vma, mapping, index, index) {
		unsigned long start, end, granule = mm_page_size(vma->vm_mm);
		struct vm_page_offset pos = { .index = index, .offset = round_up(offset, granule) };
		struct vm_page_offset vpos = vma_page_offset_at(vma, vma->vm_start);
		struct mmu_gather tlb;

		if (pos.offset >= PAGE_SIZE)
			continue;
		if (pos.index < vpos.index ||
		    (pos.index == vpos.index && pos.offset < vpos.offset))
			start = vma->vm_start;
		else
			start = vma_address_at_offset(vma, pos);
		if (IS_ERR_VALUE(start))
			continue;
		end = vma->vm_end;
		if (index < vma_last_pgoff(vma))
			end = vma_address_at_offset(vma, (struct vm_page_offset) {
				.index = index + 1,
			});
		tlb_gather_mmu(&tlb, vma->vm_mm);
		zap_vma_range_batched(&tlb, vma, start, end - start, &details);
		tlb_finish_mmu(&tlb);
	}
	i_mmap_unlock_read(mapping);
}

/* The swap-cache index remains native-sized; the PTE retains its slot offset. */
vm_fault_t do_swap_subpage(struct vm_fault *vmf, swp_entry_t entry)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct swap_info_struct *si;
	struct mm_subpage *slot = NULL;
	struct folio *folio;
	unsigned int offset = pte_swp_subpage_offset(vmf->orig_pte);
	vm_fault_t ret;
	pte_t pte;
	int err;

	ret = vmf_anon_prepare(vmf);
	if (ret)
		return ret;
	/* Swap encodes the physical slot, independent of its virtual position. */
	if (offset >= PAGE_SIZE || !IS_ALIGNED(offset, mm_page_size(mm)))
		return VM_FAULT_SIGBUS;
	si = get_swap_device(entry);
	if (IS_ERR_OR_NULL(si))
		return IS_ERR(si) ? VM_FAULT_SIGBUS : 0;
	folio = swap_cache_get_folio(entry);
	if (folio) {
		swap_update_readahead(folio, vma, vmf->address);
	} else {
		folio = swapin_readahead(entry, GFP_HIGHUSER_MOVABLE, vmf);
		if (!folio) {
			vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
			if (vmf->pte) {
				if (pte_same(ptep_get(vmf->pte), vmf->orig_pte))
					ret = VM_FAULT_OOM;
				pte_unmap_unlock(vmf->pte, vmf->ptl);
				vmf->pte = NULL;
			}
			goto out_device;
		}
		ret = VM_FAULT_MAJOR;
		count_vm_event(PGMAJFAULT);
		count_memcg_event_mm(mm, PGMAJFAULT);
	}
	ret |= folio_lock_or_retry(folio, vmf);
	if (ret & VM_FAULT_RETRY)
		goto out_folio;
	if (!folio_matches_swap_entry(folio, entry))
		goto unlock_folio;
	if (folio_order(folio) || !folio_test_uptodate(folio) || folio_test_ksm(folio)) {
		ret = VM_FAULT_SIGBUS;
		goto unlock_folio;
	}
	if (PageHWPoison(&folio->page)) {
		ret = VM_FAULT_HWPOISON;
		goto unlock_folio;
	}
	arch_swap_restore(folio_swap(entry, folio), folio);
	slot = mm_subpage_restore_granule(folio, offset, mm_page_shift(mm), GFP_KERNEL);
	if (IS_ERR(slot)) {
		err = PTR_ERR(slot);
		slot = NULL;
		if (err != -EAGAIN)
			ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
		goto unlock_folio;
	}
	err = mm_subpage_prepare_anon_rmap(slot, vma, vmf->address);
	if (err) {
		ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
		goto unlock_folio;
	}
	folio_throttle_swaprate(folio, GFP_KERNEL);
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!vmf->pte)
		goto unlock_folio;
	if (!pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		goto unlock_pte;
	err = mm_subpage_add_anon_rmap(slot, vma, vmf->address);
	if (err) {
		ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
		goto unlock_pte;
	}
	/*
	 * A carried marker proves exclusivity directly. After the last fork
	 * sharer exits, recover it only with one swap reference to this exact
	 * quarter and no other mapping or escaped slot reference. Dropping a
	 * nonpresent PTE in zap flushes pending reclaim TLB invalidations first.
	 * Stable-write backends must still finish writeback before reuse.
	 */
	if (!(folio_test_writeback(folio) && data_race(si->flags & SWP_STABLE_WRITES))) {
		if (pte_swp_exclusive(vmf->orig_pte))
			mm_subpage_set_exclusive(slot);
		else if (swap_subpage_count(entry, offset) == 1)
			mm_subpage_try_reuse_swap(slot);
	}
	pte = pte_sw_mkyoung(phys_pte_mm(mm, mm_subpage_phys(slot), vma->vm_page_prot));
	if (pte_swp_soft_dirty(vmf->orig_pte))
		pte = pte_mksoft_dirty(pte);
	if (pte_swp_uffd(vmf->orig_pte))
		pte = pte_mkuffd(pte);
	inc_mm_counter(mm, MM_ANONPAGES);
	dec_mm_counter(mm, MM_SWAPENTS);
	swap_subpage_put(entry, offset, false);
	set_pte_at(mm, vmf->address, vmf->pte, pte);
	arch_do_swap_page_nr(mm, vma, vmf->address, pte, pte, 1);
	slot = NULL; /* The restored PTE owns the slot reference. */
	vmf->orig_pte = pte;
	if (should_try_to_free_swap(si, folio, vma, 2, vmf->flags))
		folio_free_swap(folio);
	folio_unlock(folio);
	folio_put(folio); /* Drop the cache lookup, not the PTE reference. */
	put_swap_device(si);
	if (vmf->flags & FAULT_FLAG_WRITE) {
		ret |= do_wp_page(vmf);
		return ret & VM_FAULT_ERROR ? ret & VM_FAULT_ERROR : ret;
	}
	update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
	return ret;
unlock_pte:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
unlock_folio:
	if (slot)
		mm_subpage_put(slot);
	folio_unlock(folio);
out_folio:
	folio_put(folio);
out_device:
	put_swap_device(si);
	return ret;
}

#ifdef CONFIG_SWAP
/* 7.2 charges swapin against the cgroup id recorded in the swap table. */
static unsigned short swap_coarse_memcg_id(swp_entry_t entry)
{
	struct swap_cluster_info *ci;
	unsigned short id;

	ci = swap_cluster_lock(__swap_entry_to_info(entry), swp_offset(entry));
	id = __swap_cgroup_get(ci, swp_cluster_offset(entry));
	swap_cluster_unlock(ci);
	return id;
}

/* One coarse PTE owns a naturally aligned group of native swap entries. */
static vm_fault_t __do_swap_coarse_page(struct vm_fault *vmf, bool unuse)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	/* Arm64's largest base user page is 64K, its smallest native page 4K. */
	struct folio *cache[SZ_64K / PAGE_SIZE];
	unsigned int nr = mm_pte_native_pages(mm), covered = 0, count = 0, i;
	unsigned int unfetched_start = nr;
	swp_entry_t entry = softleaf_from_pte(vmf->orig_pte), next;
	struct swap_info_struct *si;
	struct folio *backing = NULL;
	struct page *page, *poison_page = NULL;
	unsigned int start;
	bool copied = false, exclusive, mapped = false, freed_swap = false;
	vm_fault_t ret = 0;
	pte_t pte;

	vmf->pte = NULL;
	if (WARN_ON_ONCE(nr <= 1 || nr > ARRAY_SIZE(cache) ||
			 !IS_ALIGNED(swp_offset(entry), nr)))
		return VM_FAULT_SIGBUS;
	si = get_swap_device(entry);
	if (IS_ERR_OR_NULL(si))
		return IS_ERR(si) ? VM_FAULT_SIGBUS : 0;

	while (covered < nr) {
		struct folio *folio;
		unsigned int take;
		vm_fault_t wait;

		next = entry;
		next.val += covered;
		folio = swap_cache_get_folio(next);
		if (!folio) {
			struct swap_io_ctx ctx = {};

			folio = read_swap_cache_async(&ctx, next, GFP_HIGHUSER_MOVABLE, vma,
						     vmf->address + covered * PAGE_SIZE);
			/* Submit now: the folio lock below waits for this read. */
			swap_read_submit(&ctx);
			if (!(ret & VM_FAULT_MAJOR)) {
				ret |= VM_FAULT_MAJOR;
				count_vm_event(PGMAJFAULT);
				count_memcg_event_mm(mm, PGMAJFAULT);
			}
		}
		if (!folio)
			goto oom;
		if (!count) {
			wait = folio_lock_or_retry(folio, vmf);
			if (wait & VM_FAULT_RETRY) {
				folio_put(folio);
				ret |= wait;
				goto out;
			}
		} else if (!folio_trylock(folio)) {
			/* Drop earlier cache locks before waiting for this I/O or owner. */
			for (i = 0; i < count; i++) {
				folio_unlock(cache[i]);
				folio_put(cache[i]);
			}
			count = 0;
			covered = 0;
			wait = folio_lock_or_retry(folio, vmf);
			if (wait & VM_FAULT_RETRY) {
				folio_put(folio);
				ret |= wait;
				goto out;
			}
			folio_unlock(folio);
			folio_put(folio);
			cond_resched();
			continue;
		}
		if (unuse && folio_test_writeback(folio)) {
			if (!count) {
				folio_wait_writeback(folio);
			} else {
				for (i = 0; i < count; i++) {
					folio_unlock(cache[i]);
					folio_put(cache[i]);
				}
				count = 0;
				covered = 0;
				folio_wait_writeback(folio);
				folio_unlock(folio);
				folio_put(folio);
				cond_resched();
				continue;
			}
		}
		cache[count++] = folio;
		if (!folio_matches_swap_entry(folio, next))
			goto out;
		start = swp_offset(next) - swp_offset(folio->swap);
		take = min(nr - covered, folio_nr_pages(folio) - start);
		if (!folio_test_uptodate(folio)) {
			if (!unuse) {
				ret = VM_FAULT_SIGBUS;
				goto out;
			}
			poison_page = NULL;
			goto unuse_poison;
		}
		for (i = 0; i < take; i++) {
			if (PageHWPoison(folio_page(folio, start + i))) {
				if (!unuse) {
					ret = VM_FAULT_HWPOISON;
					goto out;
				}
				poison_page = folio_page(folio, start + i);
				goto unuse_poison;
			}
		}
		arch_swap_restore(folio_swap(next, folio), folio);
		covered += take;
	}

	start = swp_offset(entry) - swp_offset(cache[0]->swap);
	if (count == 1 && IS_ALIGNED(start, nr) &&
	    (folio_test_anon(cache[0]) || folio_nr_pages(cache[0]) == nr)) {
		backing = cache[0];
		page = folio_page(backing, start);
	} else {
		backing = vma_alloc_folio(GFP_HIGHUSER_MOVABLE, ilog2(nr), vma, vmf->address);
		if (!backing)
			goto oom;
		copied = true;
		if (mem_cgroup_swapin_charge_folio(backing, swap_coarse_memcg_id(entry),
						   mm, GFP_KERNEL))
			goto oom;
		covered = 0;
		for (i = 0; i < count; i++) {
			unsigned int j, take;

			start = swp_offset(entry) + covered - swp_offset(cache[i]->swap);
			take = min(nr - covered, folio_nr_pages(cache[i]) - start);
			for (j = 0; j < take; j++) {
				struct page *dst = folio_page(backing, covered + j);
				struct page *src = folio_page(cache[i], start + j);

				if (copy_mc_user_highpage(dst, src,
						vmf->address + (covered + j) * PAGE_SIZE, vma)) {
					if (!unuse) {
						ret = VM_FAULT_HWPOISON;
						goto out;
					}
					poison_page = src;
					goto unuse_poison;
				}
				kmsan_copy_page_meta(dst, src);
			}
			covered += take;
		}
		folio_set_dirty(backing);
		__folio_mark_uptodate(backing);
		page = &backing->page;
	}

	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!vmf->pte || !pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		goto out;
	exclusive = copied || pte_swp_exclusive(vmf->orig_pte);
	if (!copied && exclusive) {
		check_swap_exclusive(backing, entry, nr);
		if (folio_test_writeback(backing) && data_race(si->flags & SWP_STABLE_WRITES))
			exclusive = false;
	}
	pte = mk_pte(page, vma->vm_page_prot);
	if (unuse)
		pte = pte_mkold(pte);
	if (pte_swp_soft_dirty(vmf->orig_pte))
		pte = pte_mksoft_dirty(pte);
	if (pte_swp_uffd(vmf->orig_pte))
		pte = pte_mkuffd(pte);
	if (!unuse && exclusive && (vma->vm_flags & VM_WRITE) &&
	    !userfaultfd_pte_wp(vma, pte) && !pte_needs_soft_dirty_wp(vma, pte)) {
		pte = pte_mkwrite(pte, vma);
		if (vmf->flags & FAULT_FLAG_WRITE) {
			pte = pte_mkdirty(pte);
			vmf->flags &= ~FAULT_FLAG_WRITE;
		}
	}
	folio_ref_add(backing, nr - copied);
	if (!folio_test_anon(backing))
		folio_add_new_anon_rmap(backing, vma, vmf->address,
					exclusive ? RMAP_EXCLUSIVE : RMAP_NONE);
	else
		folio_add_anon_rmap_pte(backing, page, vma, vmf->address,
					exclusive ? RMAP_EXCLUSIVE : RMAP_NONE);
	if (copied)
		folio_add_lru_vma(backing, vma);
	inc_mm_counter(mm, MM_ANONPAGES);
	dec_mm_counter(mm, MM_SWAPENTS);
	flush_icache_pages(vma, page, nr);
	vmf->orig_pte = pte;
	set_pte_at(mm, vmf->address, vmf->pte, pte);
	arch_do_swap_page_nr(mm, vma, vmf->address, pte, pte, 1);
	mapped = true;
	freed_swap = true;
	covered = 0;
	for (i = 0; i < count; i++) {
		unsigned int take;

		start = swp_offset(entry) + covered - swp_offset(cache[i]->swap);
		take = min(nr - covered, folio_nr_pages(cache[i]) - start);
		folio_put_swap_range(cache[i], folio_page(cache[i], start), take);
		covered += take;
	}
	goto out;

unuse_poison:
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!vmf->pte || !pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		goto out;
	pte = swp_entry_to_pte((poison_page && IS_ENABLED(CONFIG_MEMORY_FAILURE)) ?
			       make_hwpoison_entry(poison_page) :
			       make_poisoned_swp_entry());
	dec_mm_counter(mm, MM_SWAPENTS);
	set_pte_at(mm, vmf->address, vmf->pte, pte);
	freed_swap = true;
	covered = 0;
	for (i = 0; i < count; i++) {
		unsigned int take;

		start = swp_offset(entry) + covered - swp_offset(cache[i]->swap);
		take = min(nr - covered, folio_nr_pages(cache[i]) - start);
		folio_put_swap_range(cache[i], folio_page(cache[i], start), take);
		covered += take;
	}
	unfetched_start = covered;
	goto out;

oom:
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (vmf->pte && pte_same(ptep_get(vmf->pte), vmf->orig_pte))
		ret |= VM_FAULT_OOM;
out:
	if (copied && !mapped)
		folio_put(backing);
	for (i = 0; i < count; i++) {
		if (freed_swap)
			folio_free_swap(cache[i]);
		folio_unlock(cache[i]);
		folio_put(cache[i]);
	}
	if (mapped && (vmf->flags & FAULT_FLAG_WRITE)) {
		ret |= do_wp_page(vmf);
		vmf->pte = NULL; /* do_wp_page drops the PT lock. */
	} else if (mapped) {
		update_mmu_cache(vma, vmf->address, vmf->pte);
	}
	if (vmf->pte)
		pte_unmap_unlock(vmf->pte, vmf->ptl);
	if (freed_swap && unfetched_start < nr) {
		swp_entry_t rem = entry;

		rem.val += unfetched_start;
		swap_put_entries_direct(rem, nr - unfetched_start);
	}
	put_swap_device(si);
	if (!freed_swap && !(ret & (VM_FAULT_ERROR | VM_FAULT_RETRY)))
		cond_resched();
	return ret;
}

vm_fault_t do_swap_coarse_page(struct vm_fault *vmf)
{
	return __do_swap_coarse_page(vmf, false);
}

vm_fault_t do_swap_coarse_page_unuse(struct vm_fault *vmf)
{
	return __do_swap_coarse_page(vmf, true);
}
#endif /* CONFIG_SWAP */

/* One native-window batch, initialized and locked before PTE publication. */
static int anon_subpage_prealloc_mask(struct mm_struct *mm,
				      struct vm_area_struct *vma, unsigned long addr,
				      unsigned long mask, bool use_pool, bool any_offset,
				      bool *pooled, struct mm_subpage **slots)
{
	struct mm_subpage_pool *pool;
	struct folio *folio;
	unsigned int count = hweight_long(mask);
	unsigned int retired_retries = 0;
	bool arbitrary;
	int err;

retry_private:
	pool = use_pool ? mm_subpage_cow_pool_get(mm, vma, addr) : NULL;
	*pooled = pool != NULL;
	arbitrary = *pooled && any_offset;
	if (!pool)
		pool = mm_subpage_pool_create_granule(GFP_KERNEL, mm_page_shift(mm));
	if (!pool)
		return -ENOMEM;
	for (;;) {
		err = arbitrary ? mm_subpage_alloc_any_mask_locked(pool, mask, slots) :
			mm_subpage_alloc_mask_locked(pool, mask, slots);
		if (err != -EAGAIN)
			break;
		folio = NULL;
		if (*pooled) {
			folio = cow_subpage_speculative_folio(mm, vma, addr);
			if (!folio && (arbitrary ? mm_subpage_cow_wait_busy_count(pool, count) :
			     mm_subpage_cow_wait_busy_mask(pool, mask))) {
				cond_resched();
				continue;
			}
		}
		if (!folio)
			folio = folio_prealloc(mm, vma, addr, false);
		if (!folio) {
			err = -ENOMEM;
			break;
		}
		if (*pooled && !mm_subpage_cow_folio_matches(pool, folio)) {
			folio_put(folio);
			mm_subpage_pool_put(pool);
			use_pool = false;
			goto retry_private;
		}
		err = arbitrary ? mm_subpage_pool_add_folio_count(pool, folio, count,
					 GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN) :
			mm_subpage_pool_add_folio_mask(pool, folio, mask,
			*pooled ? GFP_KERNEL | __GFP_NORETRY | __GFP_NOWARN : GFP_KERNEL);
		if (*pooled && err == -ENOMEM) {
			if (arbitrary ? mm_subpage_cow_wait_busy_count(pool, count) :
			    mm_subpage_cow_wait_busy_mask(pool, mask)) {
				folio_put(folio);
				cond_resched();
				continue;
			}
			err = arbitrary ?
				mm_subpage_pool_add_folio_count(pool, folio, count, GFP_KERNEL) :
				mm_subpage_pool_add_folio_mask(pool, folio, mask, GFP_KERNEL);
		}
		if (err) {
			folio_put(folio);
			if (err == -EEXIST) {
				cond_resched();
				continue;
			}
			break;
		}
	}
	if (!*pooled)
		mm_subpage_pool_close(pool);
	mm_subpage_pool_put(pool);
	if (*pooled && err == -ESHUTDOWN) {
		if (++retired_retries > 1)
			use_pool = false;
		goto retry_private;
	}
	return err;
}

/* Exactly a uffd-wp marker: a poison or guard marker must keep faulting as such. */
static bool pte_is_only_uffd_wp_marker(pte_t pte)
{
	const softleaf_t entry = softleaf_from_pte(pte);

	return softleaf_is_marker(entry) && softleaf_to_marker(entry) == PTE_MARKER_UFFD_WP;
}

/*
 * A uffd-wp marker in a registered VMA is unpopulated memory that remembers its
 * protection: populate it like a none neighbour, then protect it (see below).
 * Otherwise every first write under WP_UNPOPULATED takes a native page of its own.
 */
static unsigned long anon_subpage_missing_mask(pte_t *first, unsigned int nr,
					       unsigned int target, unsigned int offset,
					       bool uffd_wp)
{
	unsigned long mask = 0;
	unsigned int i;

	for (i = 0; i < nr; i++) {
		pte_t pte = ptep_get(first + i);

		if (i == target || pte_none(pte) || (uffd_wp && pte_is_only_uffd_wp_marker(pte)))
			mask |= BIT(offset + i);
	}
	return mask;
}

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
#ifdef CONFIG_MM_SUBPAGE_PMD
static bool subpage_pmd_pte_table_empty_nolock(struct mm_struct *mm,
					       pmd_t *pmd, unsigned long addr,
					       unsigned long fault_addr,
					       unsigned int slots)
{
	unsigned int fault_idx = (fault_addr - addr) >> mm_page_shift(mm);
	pte_t *start_pte;
	spinlock_t *ptl; /* PTE table lock pointer returned by helper */
	unsigned int i;
	bool empty = true;

	start_pte = pte_offset_map_ro_nolock(mm, pmd, addr, &ptl);
	if (!start_pte)
		return false;
	/*
	 * Probe the faulting slot, its immediate neighbours, and table
	 * boundary/midpoint slots first so CoW, sequential, stack, and sparse
	 * populated 4K tables reject in O(1) before scanning all 512 entries.
	 */
	if (!pte_none(ptep_get_lockless(start_pte + fault_idx)) ||
	    !pte_none(ptep_get_lockless(start_pte + ((fault_idx - 1) & (slots - 1)))) ||
	    !pte_none(ptep_get_lockless(start_pte + ((fault_idx + 1) & (slots - 1)))) ||
	    !pte_none(ptep_get_lockless(start_pte)) ||
	    !pte_none(ptep_get_lockless(start_pte + (slots >> 1))) ||
	    !pte_none(ptep_get_lockless(start_pte + slots - 1))) {
		empty = false;
		goto out;
	}
	for (i = 0; i < slots; i++) {
		if (!pte_none(ptep_get_lockless(start_pte + i))) {
			empty = false;
			break;
		}
	}
out:
	pte_unmap(start_pte);
	return empty;
}

/*
 * Caller holds pmd_lock(mm, vmf->pmd) in vmf->ptl. If *vmf->pmd is a present
 * PTE table whose entries are all pte_none(), clear the PMD, flush walk caches
 * for BBM before the caller installs a block descriptor, update nr_ptes, and
 * return the detached table in *old_table for deferred RCU freeing outside locks.
 */
static bool subpage_pmd_reclaim_empty_pte_locked(struct vm_fault *vmf,
						 unsigned long addr,
						 unsigned int slots,
						 pgtable_t *old_table)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	pmd_t old_pmd = pmdp_get(vmf->pmd);
	pmd_t pmdval;
	pte_t *start_pte;
	spinlock_t *ptl; /* nested PTE lock under vmf->ptl */
	unsigned int i;

	if (pmd_none(old_pmd))
		return true;
	if (!pmd_present(old_pmd) || pmd_trans_huge(old_pmd))
		return false;

	start_pte = pte_offset_map_rw_nolock(mm, vmf->pmd, addr, &pmdval, &ptl);
	if (!start_pte)
		return false;
	if (!pmd_same(pmdval, old_pmd)) {
		pte_unmap(start_pte);
		return false;
	}
	if (ptl != vmf->ptl)
		spin_lock_nested(ptl, SINGLE_DEPTH_NESTING);
	for (i = 0; i < slots; i++) {
		if (!pte_none(ptep_get(start_pte + i))) {
			if (ptl != vmf->ptl)
				spin_unlock(ptl);
			pte_unmap(start_pte);
			return false;
		}
	}
	pte_unmap(start_pte);
	pmd_clear(vmf->pmd);
	flush_tlb_range(vma, addr, addr + pmd_size_mm(mm));
	pmdp_get_lockless_sync();
	if (ptl != vmf->ptl)
		spin_unlock(ptl);
	*old_table = pmd_pgtable(old_pmd);
	mm_dec_nr_ptes(mm);
	return true;
}

/*
 * A block is always writable, private and anonymous. @addr is block aligned.
 * Shared by the fault and collapse paths.
 */
bool subpage_pmd_suitable(struct vm_area_struct *vma, unsigned long addr)
{
	return (vma->vm_flags & VM_WRITE) && vma_is_anonymous(vma) &&
	       !(vma->vm_flags & (VM_SHARED | VM_DROPPABLE)) &&
	       !userfaultfd_armed(vma) &&
	       thp_vma_suitable_order(vma, addr, get_order(SZ_2M)) &&
	       !vma_anon_page_offset_at(vma, addr).offset;
}

/*
 * A private block can keep all 512 logical PTE mappings intact until the
 * first operation needing finer granularity. Also reclaim an existing PTE
 * table if every one of its 512 entries is pte_none() (verified under
 * pmd_lock + pte_lock) so 2 MiB blocks survive purge/refault cycles without
 * permanently degrading to 4K PTEs.
 *
 * A read may fault in a block too. There is no zero page at this granule, so
 * a read already allocates writable memory, and the table it would leave
 * behind keeps later writes from getting a block.
 * Called for a none or table PMD in an mm where subpage_pmd_mm() is true.
 */
vm_fault_t do_anonymous_subpage_pmd(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	unsigned long addr = vmf->address & pmd_mask_mm(mm);
	const unsigned int order = get_order(SZ_2M);
	const unsigned int nr = SZ_2M / PAGE_SIZE;
	const unsigned int slots = SZ_2M / SZ_4K;
	struct mm_subpage_owner **owners;
	struct folio *folio;
	pgtable_t old_table = NULL;
	pgtable_t table;
	vm_fault_t ret;
	pmd_t orig_pmd = vmf->orig_pmd;
	gfp_t gfp;
	pte_t entry;

	if (!thp_vma_allowable_order(vma, vma->vm_flags, TVA_PAGEFAULT, order) ||
	    !subpage_pmd_suitable(vma, addr))
		return VM_FAULT_FALLBACK;

	if (!pmd_none(orig_pmd) &&
	    (!pmd_present(orig_pmd) || pmd_trans_huge(orig_pmd) ||
	     !subpage_pmd_pte_table_empty_nolock(mm, vmf->pmd, addr, vmf->address, slots)))
		return VM_FAULT_FALLBACK;

	ret = vmf_anon_prepare(vmf);
	if (ret)
		return ret;
	khugepaged_enter_vma(vma, vma->vm_flags);
	ret = VM_FAULT_FALLBACK;
	table = pte_alloc_one(mm);
	if (!table)
		goto fallback;
	owners = kmalloc_array(nr, sizeof(*owners), GFP_KERNEL);
	if (!owners)
		goto free_table;
	gfp = vma_thp_gfp_mask(vma);
	folio = vma_alloc_folio(gfp, order, vma, addr);
	if (!folio)
		goto free_owners;
	if (mem_cgroup_charge(folio, mm, gfp)) {
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK_CHARGE);
		goto put;
	}
	if (folio_memcg_alloc_deferred(folio))
		goto put;
	folio_throttle_swaprate(folio, gfp);
	if (user_alloc_needs_zeroing())
		folio_zero_user(folio, vmf->address);
	__folio_mark_uptodate(folio);
	if (mm_subpage_alloc_large_owners(folio, mm_page_shift(mm), GFP_KERNEL, owners))
		goto put;

	vmf->ptl = pmd_lock(mm, vmf->pmd);
	ret = check_stable_address_space(mm);
	if (ret || !subpage_pmd_reclaim_empty_pte_locked(vmf, addr, slots, &old_table)) {
		spin_unlock(vmf->ptl);
		mm_subpage_free_large_owners(folio, owners, nr);
		goto put;
	}
	mm_subpage_add_new_anon_rmap_large(folio, owners, nr, vma, addr);
	add_mm_counter(mm, MM_ANONPAGES, slots);
	mm_inc_nr_ptes(mm);
	entry = phys_pte_mm(mm, PFN_PHYS(folio_pfn(folio)), vma->vm_page_prot);
	entry = pte_mkwrite(pte_mkdirty(pte_sw_mkyoung(entry)), vma);
	/* Charge page-table-check once at the logical 4K granularity. */
	set_ptes(mm, addr, table, entry, slots);
	mm_subpage_deposit(owners[0], table);
	/* Publish the backing data and complete fragment before the block. */
	smp_wmb();
	set_pmd(vmf->pmd, pmd_mkhuge(pte_pmd(entry)));
	folio_add_lru_vma(folio, vma);
	spin_unlock(vmf->ptl);
	if (old_table)
		pte_free_defer(mm, old_table);
	kfree(owners);
	count_mthp_stat(order, MTHP_STAT_ANON_FAULT_ALLOC);
	return 0;
put:
	folio_put(folio);
free_owners:
	kfree(owners);
free_table:
	pte_free(mm, table);
fallback:
	if (ret == VM_FAULT_FALLBACK)
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK);
	return ret;
}

/* A racing writer can arrive after the first fault won. */
void subpage_pmd_set_accessed(struct vm_fault *vmf)
{
	struct mm_struct *mm = vmf->vma->vm_mm;

	vmf->ptl = pmd_lock(mm, vmf->pmd);
	vmf->orig_pmd = pmdp_get(vmf->pmd);
	if (pmd_trans_huge(vmf->orig_pmd) && !pmd_young(vmf->orig_pmd))
		set_pmd(vmf->pmd, pmd_mkyoung(vmf->orig_pmd));
	spin_unlock(vmf->ptl);
}
#endif

#define MM_SUBPAGE_LARGE_MAX_ORDER 4

static vm_fault_t do_anonymous_subpage_large(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	unsigned int order = mm_subpage_contpte_order(mm);
	struct mm_subpage_owner *owners[1U << MM_SUBPAGE_LARGE_MAX_ORDER];
	unsigned long size, haddr;
	unsigned int nr_owners, nr_ptes;
	struct folio *folio;
	vm_fault_t ret;
	pte_t entry;
	gfp_t gfp;
	bool empty;
	int err;

	if (!order || order > MM_SUBPAGE_LARGE_MAX_ORDER ||
	    userfaultfd_missing(vma) || userfaultfd_wp(vma))
		return VM_FAULT_FALLBACK;
	if (!thp_vma_allowable_orders(vma, vma->vm_flags, TVA_PAGEFAULT,
				      BIT(order)))
		return VM_FAULT_FALLBACK;

	size = PAGE_SIZE << order;
	haddr = ALIGN_DOWN(vmf->address, size);
	if (haddr < vma->vm_start || haddr + size > vma->vm_end)
		return VM_FAULT_FALLBACK;
	if (vma_anon_page_offset_at(vma, haddr).offset != 0)
		return VM_FAULT_FALLBACK;

	nr_owners = 1U << order;
	nr_ptes = size >> mm_page_shift(mm);

	vmf->pte = pte_offset_map_mm(mm, vmf->pmd, haddr);
	if (!vmf->pte)
		return 0;
	empty = pte_range_none(vmf->pte, nr_ptes);
	pte_unmap(vmf->pte);
	vmf->pte = NULL;
	if (!empty)
		return VM_FAULT_FALLBACK;

	gfp = vma_thp_gfp_mask(vma);
	folio = vma_alloc_folio(gfp, order, vma, haddr);
	if (!folio) {
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK);
		return VM_FAULT_FALLBACK;
	}
	if (mem_cgroup_charge(folio, mm, gfp)) {
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK_CHARGE);
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK);
		folio_put(folio);
		return VM_FAULT_FALLBACK;
	}
	if (order > 1 && folio_memcg_alloc_deferred(folio)) {
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK);
		folio_put(folio);
		return VM_FAULT_FALLBACK;
	}
	folio_throttle_swaprate(folio, gfp);
	if (user_alloc_needs_zeroing())
		folio_zero_user(folio, vmf->address);
	__folio_mark_uptodate(folio);

	err = mm_subpage_alloc_large_owners(folio, mm_page_shift(mm),
					    GFP_KERNEL, owners);
	if (err) {
		count_mthp_stat(order, MTHP_STAT_ANON_FAULT_FALLBACK);
		folio_put(folio);
		return VM_FAULT_FALLBACK;
	}

	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, haddr, &vmf->ptl);
	if (!vmf->pte) {
		mm_subpage_free_large_owners(folio, owners, nr_owners);
		folio_put(folio);
		return 0;
	}
	if (!pte_range_none(vmf->pte, nr_ptes)) {
		update_mmu_tlb_range(vma, haddr, vmf->pte, nr_ptes);
		ret = VM_FAULT_FALLBACK;
		goto unlock_abort;
	}
	ret = check_stable_address_space(mm);
	if (ret)
		goto unlock_abort;
	if (userfaultfd_missing(vma)) {
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		vmf->pte = NULL;
		mm_subpage_free_large_owners(folio, owners, nr_owners);
		folio_put(folio);
		return handle_userfault(vmf, VM_UFFD_MISSING);
	}

	mm_subpage_add_new_anon_rmap_large(folio, owners, nr_owners, vma, haddr);
	folio_add_lru_vma(folio, vma);
	add_mm_counter(mm, MM_ANONPAGES, nr_ptes);
	entry = phys_pte_mm(mm, PFN_PHYS(folio_pfn(folio)), vma->vm_page_prot);
	entry = pte_sw_mkyoung(entry);
	if (vma->vm_flags & VM_WRITE)
		entry = pte_mkwrite(pte_mkdirty(entry), vma);
	set_ptes(mm, haddr, vmf->pte, entry, nr_ptes);
	update_mmu_cache_range(vmf, vma, haddr, vmf->pte, nr_ptes);
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
	count_mthp_stat(order, MTHP_STAT_ANON_FAULT_ALLOC);
	return 0;

unlock_abort:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
	mm_subpage_free_large_owners(folio, owners, nr_owners);
	folio_put(folio);
	return ret;
}
#endif

vm_fault_t do_anonymous_subpage(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct mm_subpage *slots[PAGE_SIZE / MM_SUBPAGE_SIZE] = {};
	struct vm_page_offset pos = vma_page_offset_at(vma, vmf->address);
	struct folio *folio;
	unsigned long start, end, lower, mask, current_mask, window_mask;
	unsigned int first_offset, nr, target, i, index, mapped;
	bool pooled, fresh, force_private = false, retry_private;
	bool uffd_wp = userfaultfd_wp(vma);
	vm_fault_t ret;
	pte_t *first;
	int err;

#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	ret = do_anonymous_subpage_large(vmf);
	if (ret != VM_FAULT_FALLBACK)
		return ret;
#endif

	/* One native linear index, clipped to the VMA and this PTE table. */
	lower = max(vma->vm_start, vmf->address & pmd_mask_mm(mm));
	start = vmf->address - min_t(unsigned long, pos.offset, vmf->address - lower);
	end = vmf->address + min(PAGE_SIZE - pos.offset,
		pmd_addr_end_mm(mm, vmf->address, vma->vm_end) - vmf->address);
	first_offset = (pos.offset - (vmf->address - start)) >> mm_page_shift(mm);
	nr = (end - start) >> mm_page_shift(mm);
	target = (vmf->address - start) >> mm_page_shift(mm);
	window_mask = GENMASK(first_offset + nr - 1, first_offset);
retry:
	/* This optimistic snapshot only selects backing; PTL revalidates it.
	 * Initial dense faults retain one-folio, whole-window faultaround.
	 */
	vmf->pte = pte_offset_map_mm(mm, vmf->pmd, vmf->address);
	if (!vmf->pte)
		return 0;
	mask = anon_subpage_missing_mask(vmf->pte - target, nr, target, first_offset,
					 uffd_wp);
	pte_unmap(vmf->pte);
	vmf->pte = NULL;
	err = anon_subpage_prealloc_mask(mm, vma, vmf->address, mask,
		(mask != window_mask || nr < (PAGE_SIZE >> mm_page_shift(mm))) &&
		!force_private && !userfaultfd_armed(vma),
		nr < (PAGE_SIZE >> mm_page_shift(mm)), &pooled, slots);
	if (err)
		return VM_FAULT_OOM;
	folio = mm_subpage_folio(slots[__ffs(mask)]);
	/* PTE references may disappear as soon as we drop the PTL. */
	folio_get(folio);
	fresh = !mm_subpage_anon_root(slots[__ffs(mask)]);
	mapped = 0;
	retry_private = false;
	ret = 0;
	/* Existing owners may need nonlinear identities. Allocate metadata before
	 * PTL and keep the established fresh-folio fallback on metadata ENOMEM.
	 */
	for_each_set_bit(index, &mask, ARRAY_SIZE(slots)) {
		unsigned long address = start +
			((index - first_offset) << mm_page_shift(mm));

		err = mm_subpage_prepare_anon_rmap(slots[index], vma, address);
		if (err) {
			ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
			retry_private = pooled && err == -ENOMEM;
			goto unlock_folio;
		}
	}
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	if (!vmf->pte)
		goto unlock_folio;
	if (vmf_pte_changed(vmf)) {
		update_mmu_tlb(vma, vmf->address, vmf->pte);
		goto unlock_pte;
	}
	ret = check_stable_address_space(mm);
	if (ret)
		goto unlock_pte;
	if (userfaultfd_missing(vma)) {
		pte_unmap_unlock(vmf->pte, vmf->ptl);
		vmf->pte = NULL;
		folio_unlock(folio);
		folio_put(folio);
		ret = handle_userfault(vmf, VM_UFFD_MISSING);
		goto release;
	}

	first = vmf->pte - target;
	current_mask = anon_subpage_missing_mask(first, nr, target, first_offset,
						 uffd_wp);
	/* Do not lose newly missing neighbors or publish sparse dense-path supply.
	 * Return to the fault handler on a racing mask change instead of spinning
	 * under repeated zaps. No mapping has been published yet.
	 */
	if ((current_mask & ~mask) ||
	    (mask == window_mask && current_mask != mask &&
	     !force_private && !userfaultfd_armed(vma)))
		goto unlock_pte;
	for (i = 0; i < nr; i++) {
		unsigned long address = start + i * mm_page_size(mm);
		pte_t entry;

		index = first_offset + i;
		if (!(current_mask & BIT(index)))
			continue;
		mm_subpage_set_exclusive(slots[index]);
		err = fresh ? mm_subpage_add_new_anon_rmap(slots[index], vma, address) :
			mm_subpage_add_anon_rmap(slots[index], vma, address);
		if (WARN_ON_ONCE(err)) {
			ret = VM_FAULT_SIGBUS;
			break;
		}
		entry = phys_pte_mm(mm, mm_subpage_phys(slots[index]), vma->vm_page_prot);
		entry = pte_sw_mkyoung(entry);
		if (vma->vm_flags & VM_WRITE)
			entry = pte_mkwrite(pte_mkdirty(entry), vma);
		if (i == target ? vmf_orig_pte_uffd_wp(vmf) :
		    pte_is_only_uffd_wp_marker(ptep_get(first + i)))
			entry = pte_mkuffd(entry);
		set_pte_at(mm, address, first + i, entry);
		update_mmu_cache(vma, address, first + i);
		slots[index] = NULL; /* The PTE now owns the reference. */
		mapped++;
	}
	if (mapped) {
		if (fresh)
			subpage_add_new_lru(folio, vma, mapped);
		add_mm_counter(mm, MM_ANONPAGES, mapped);
		count_mthp_stat(0, MTHP_STAT_ANON_FAULT_ALLOC);
	}
unlock_pte:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
	vmf->pte = NULL;
unlock_folio:
	folio_unlock(folio);
	folio_put(folio);
release:
	for (i = 0; i < ARRAY_SIZE(slots); i++) {
		if (slots[i]) {
			mm_subpage_put(slots[i]);
			slots[i] = NULL;
		}
	}
	if (retry_private) {
		force_private = true;
		goto retry;
	}
	return ret;
}

static bool folio_user_range_valid(struct folio *folio, unsigned long offset,
				 unsigned long size)
{
	return offset <= folio_size(folio) && size <= folio_size(folio) - offset &&
		IS_ALIGNED(page_to_phys(&folio->page) + offset, size);
}

/*
 * Map the intersection of a locked cache folio, file-index range, VMA and
 * the fault's PTE table. vmf->pte points at vmf->address and its lock is held.
 * Each PTE owns a reference per covered native page (one for a subpage).
 * The caller's reference is untouched, including when no PTE is installed.
 */
vm_fault_t map_file_user_pages(struct vm_fault *vmf, struct folio *folio,
		pgoff_t first, pgoff_t last, bool fault)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	unsigned long addr, end, table_start = vmf->address & pmd_mask_mm(mm);
	unsigned long size = mm_page_size(mm);
	loff_t file_size = i_size_read(vma->vm_file->f_mapping->host);
	vm_fault_t ret = 0;
	unsigned int mapped = 0;

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	first = max(first, folio->index);
	last = min(last, folio_next_index(folio) - 1);
	if (first > last)
		return 0;
	addr = vma_filebacked_address(vma, first, last - first + 1);
	if (IS_ERR_VALUE(addr))
		return 0;
	addr = ALIGN(max(addr, table_start), size);
	end = pmd_addr_end_mm(mm, vmf->address, vma->vm_end);
	if (userfaultfd_armed(vma)) {
		addr = max(addr, vmf->address);
		end = min(end, vmf->address + size);
	}
	for (; addr < end; addr += size) {
		struct vm_page_offset pos = vma_page_offset_at(vma, addr);
		struct page *page;
		unsigned long offset;
		unsigned int i, nr = mm_pte_native_pages(mm);
		bool poisoned = false;
		pte_t entry, *ptep;

		if (pos.index > last || !vma_file_offset_valid(vma, addr, file_size))
			break;
		offset = ((pos.index - folio->index) << PAGE_SHIFT) + pos.offset;
		/*
		 * A coarse leaf cannot span separate cache folios or a partial
		 * requested index range, even if neighboring PFNs happen to match.
		 */
		if (nr - 1 > last - pos.index ||
		    !folio_user_range_valid(folio, offset, size))
			continue;
		/* A native cache folio can contain independently missing leaves. */
		if (userfaultfd_missing(vma) &&
		    shmem_uffd_range_missing(folio, pos.index, pos.offset, size))
			continue;
		page = folio_file_page(folio, pos.index);
		ptep = vmf->pte + ((long)(addr - vmf->address) >> mm_page_shift(mm));
		for (i = 0; i < nr; i++)
			poisoned |= PageHWPoison(page + i);
		if (poisoned)
			continue;
		if (!pte_none(ptep_get(ptep)) &&
		    !(fault && addr == vmf->address && !vmf_pte_changed(vmf)))
			continue;
		flush_icache_pages(vma, page, nr);
		entry = phys_pte_mm(mm, page_to_phys(page) + pos.offset, vma->vm_page_prot);
		if (addr != vmf->address && arch_wants_old_prefaulted_pte())
			entry = pte_mkold(entry);
		else
			entry = pte_sw_mkyoung(entry);
		if (vmf->flags & FAULT_FLAG_WRITE)
			entry = maybe_mkwrite(pte_mkdirty(entry), vma);
		else if (pte_write(entry) && folio_test_dirty(folio))
			entry = pte_mkdirty(entry);
		if (fault && addr == vmf->address && vmf_orig_pte_uffd_wp(vmf))
			entry = pte_mkuffd(entry);
		folio_ref_add(folio, nr);
		mm_subpage_file_map_add(vma, pte_phys_mm(vma->vm_mm, entry));
		shmem_uffd_mark_mapped(folio,
			((pos.index - folio->index) << PAGE_SHIFT) + pos.offset, size);
		folio_add_file_rmap_pte(folio, page, vma);
		set_pte_at(mm, addr, ptep, entry);
		update_mmu_cache_range(vmf, vma, addr, ptep, 1);
		mapped++;
		if (addr == vmf->address)
			ret = VM_FAULT_NOPAGE;
	}
	add_mm_counter(mm, mm_counter_file(folio), mapped);
	return ret;
}

/*
 * A non-page-cache fault callback supplies one native page, not a cache-indexed
 * folio. In particular, VVAR callbacks may reorder native pages. Only map
 * quarters of this supplied page; never infer adjacent pages from its folio.
 */
static vm_fault_t map_special_subpages(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct page *page = vmf->page;
	struct folio *folio = page_folio(page);
	unsigned int offset = vma_page_offset_at(vma, vmf->address).offset;
	unsigned long size = mm_page_size(mm), addr, end;
	vm_fault_t ret = 0;
	unsigned int mapped = 0;

	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	if (PageHWPoison(page))
		return 0;
	addr = offset > vmf->address ? vma->vm_start :
		max(vma->vm_start, vmf->address - offset);
	addr = max(addr, vmf->address & pmd_mask_mm(mm));
	end = min(vmf->address + PAGE_SIZE - offset,
		  pmd_addr_end_mm(mm, vmf->address, vma->vm_end));
	if (userfaultfd_armed(vma)) {
		addr = vmf->address;
		end = vmf->address + size;
	}
	flush_icache_pages(vma, page, 1);
	for (; addr < end; addr += size) {
		unsigned int physical_offset = addr < vmf->address ?
			offset - (vmf->address - addr) : offset + (addr - vmf->address);
		pte_t *ptep = vmf->pte + ((long)(addr - vmf->address) >> mm_page_shift(mm));
		pte_t entry;

		if (!pte_none(ptep_get(ptep)) &&
		    !(addr == vmf->address && !vmf_pte_changed(vmf)))
			continue;
		entry = phys_pte_mm(mm, page_to_phys(page) + physical_offset, vma->vm_page_prot);
		entry = pte_sw_mkyoung(entry);
		if (vmf->flags & FAULT_FLAG_WRITE)
			entry = maybe_mkwrite(pte_mkdirty(entry), vma);
		if (addr == vmf->address && vmf_orig_pte_uffd_wp(vmf))
			entry = pte_mkuffd(entry);
		folio_get(folio);
		mm_subpage_file_map_add(vma, pte_phys_mm(vma->vm_mm, entry));
		folio_add_file_rmap_pte(folio, page, vma);
		set_pte_at(mm, addr, ptep, entry);
		update_mmu_cache_range(vmf, vma, addr, ptep, 1);
		mapped++;
		if (addr == vmf->address)
			ret = VM_FAULT_NOPAGE;
	}
	add_mm_counter(mm, mm_counter_file(folio), mapped);
	return ret;
}

vm_fault_t finish_user_page_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct mm_subpage *slot = vmf->cow_subpage;
	bool is_cow = (vmf->flags & FAULT_FLAG_WRITE) && !(vma->vm_flags & VM_SHARED);
	struct folio *folio = page_folio(is_cow ? vmf->cow_page : vmf->page);
	bool fresh = false;
	vm_fault_t ret;
	int err;
	pte_t entry;

	if (!(vma->vm_flags & VM_SHARED)) {
		ret = check_stable_address_space(mm);
		if (ret)
			return ret;
	}
	if (pmd_none(*vmf->pmd)) {
		if (vmf->prealloc_pte)
			pmd_install(mm, vmf->pmd, &vmf->prealloc_pte);
		else if (pte_alloc(mm, vmf->pmd))
			return VM_FAULT_OOM;
	}
	/* A reserved destination slot is private; sibling slots may be published. */
	if (is_cow) {
		folio_get(folio);
		folio_lock(folio);
		if (slot) {
			fresh = !mm_subpage_anon_root(slot);
			err = mm_subpage_prepare_anon_rmap(slot, vma, vmf->address);
			if (err) {
				ret = err == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_SIGBUS;
				goto unlock_folio;
			}
		}
	}
	vmf->pte = pte_offset_map_lock(mm, vmf->pmd, vmf->address, &vmf->ptl);
	ret = VM_FAULT_NOPAGE;
	if (!vmf->pte)
		goto unlock_folio;
	if (vmf_pte_changed(vmf)) {
		update_mmu_tlb(vma, vmf->address, vmf->pte);
		goto unlock;
	}
	if (slot) {
		mm_subpage_set_exclusive(slot);
		err = fresh ? mm_subpage_add_new_anon_rmap(slot, vma, vmf->address) :
			mm_subpage_add_anon_rmap(slot, vma, vmf->address);
		if (WARN_ON_ONCE(err)) {
			ret = VM_FAULT_SIGBUS;
			goto unlock;
		}
		entry = phys_pte_mm(mm, mm_subpage_phys(slot), vma->vm_page_prot);
		entry = maybe_mkwrite(pte_mkdirty(pte_sw_mkyoung(entry)), vma);
		if (vmf_orig_pte_uffd_wp(vmf))
			entry = pte_mkuffd(entry);
		if (fresh)
			subpage_add_new_lru(folio, vma, 1);
		set_pte_at(mm, vmf->address, vmf->pte, entry);
		update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
		inc_mm_counter(mm, MM_ANONPAGES);
		vmf->cow_subpage = NULL;
		ret = 0;
	} else if (is_cow) {
		if (!folio_user_range_valid(folio, 0, mm_page_size(mm))) {
			ret = VM_FAULT_SIGBUS;
			goto unlock;
		}
		entry = phys_pte_mm(mm, page_to_phys(&folio->page), vma->vm_page_prot);
		entry = maybe_mkwrite(pte_mkdirty(pte_sw_mkyoung(entry)), vma);
		if (vmf_orig_pte_uffd_wp(vmf))
			entry = pte_mkuffd(entry);
		folio_ref_add(folio, mm_pte_native_pages(mm) - 1);
		folio_add_new_anon_rmap(folio, vma, vmf->address, RMAP_EXCLUSIVE);
		folio_add_lru_vma(folio, vma);
		set_pte_at(mm, vmf->address, vmf->pte, entry);
		update_mmu_cache_range(vmf, vma, vmf->address, vmf->pte, 1);
		inc_mm_counter(mm, MM_ANONPAGES);
		ret = 0;
	} else if (unlikely(folio_ref_count_over_limit(folio))) {
		ret = VM_FAULT_SIGBUS;
	} else {
		if (vma->vm_file && folio_mapping(folio) == vma->vm_file->f_mapping)
			ret = map_file_user_pages(vmf, folio, folio->index,
						folio_next_index(folio) - 1, true);
		else if (mm_page_size(mm) < PAGE_SIZE)
			ret = map_special_subpages(vmf);
		else
			ret = VM_FAULT_SIGBUS;
		if (ret & VM_FAULT_NOPAGE) {
			folio_put(folio); /* Consume the fault callback's reference. */
			ret = 0;
		} else {
			ret = VM_FAULT_SIGBUS;
		}
	}
unlock:
	pte_unmap_unlock(vmf->pte, vmf->ptl);
unlock_folio:
	if (is_cow) {
		folio_unlock(folio);
		folio_put(folio);
	}
	return ret;
}

/* Fault-around for a non-native granule, clamped to one PTE table. */
vm_fault_t do_user_fault_around(struct vm_fault *vmf, unsigned long configured_bytes)
{
	struct vm_area_struct *vma = vmf->vma;
	unsigned long bytes = min(configured_bytes, pmd_size_mm(vma->vm_mm));
	unsigned long start = max(ALIGN_DOWN(vmf->address, bytes), vma->vm_start);
	unsigned long end = min(ALIGN_DOWN(vmf->address, bytes) + bytes, vma->vm_end);
	vm_fault_t ret;

	if (pmd_none(*vmf->pmd)) {
		vmf->prealloc_pte = pte_alloc_one(vma->vm_mm);
		if (!vmf->prealloc_pte)
			return VM_FAULT_OOM;
	}
	rcu_read_lock();
	ret = vma->vm_ops->map_pages(vmf, vma_page_offset_at(vma, start).index,
				    vma_page_offset_at(vma, end - 1).index);
	rcu_read_unlock();
	return ret;
}

/* do_cow_fault() for an mm whose granule differs from the native page. */
vm_fault_t do_user_cow_fault(struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct folio *folio;
	vm_fault_t ret;
	bool pooled = false, force_private = false;
	vm_fault_t earlier = 0;

	ret = vmf_can_call_fault(vmf);
	if (!ret)
		ret = vmf_anon_prepare(vmf);
	if (ret)
		return ret;

retry_subpage:
	if (mm_page_size(vma->vm_mm) < PAGE_SIZE) {
		/* Known callbacks only supply a locked source page for the core.
		 * Custom/DAX callbacks may fill a native cow_page or finish COW.
		 */
		if (!force_private && !userfaultfd_armed(vma) &&
		    (vma->vm_ops->fault == filemap_fault || vma_is_shmem(vma))) {
			vmf->cow_subpage = cow_subpage_prealloc(vma->vm_mm, vma,
					vmf->address, NULL, false, &pooled, vma->vm_mm);
			if (!IS_ERR(vmf->cow_subpage))
				folio_unlock(mm_subpage_folio(vmf->cow_subpage));
		} else {
			pooled = false;
			vmf->cow_subpage = anon_subpage_prealloc(vma->vm_mm, vma, vmf->address);
		}
		if (IS_ERR(vmf->cow_subpage)) {
			vmf->cow_subpage = NULL;
			return earlier | VM_FAULT_OOM;
		}
		folio = mm_subpage_folio(vmf->cow_subpage);
		goto allocated;
	}

	folio = folio_prealloc(vma->vm_mm, vma, vmf->address, false);
	if (!folio)
		return VM_FAULT_OOM;

allocated:
	vmf->cow_page = &folio->page;

	ret = __do_fault(vmf);
	if (unlikely(ret & (VM_FAULT_ERROR | VM_FAULT_NOPAGE | VM_FAULT_RETRY)))
		goto uncharge_out;
	if (ret & VM_FAULT_DONE_COW)
		return ret;

	if (vmf->cow_subpage) {
		int err;

		/* No destination lock crosses the source fault callback or retry. */
		if (pooled)
			folio_lock(folio);
		err = copy_user_subpage_range(vmf->cow_page, mm_subpage_offset(vmf->cow_subpage),
				vmf->page, vma_page_offset_at(vma, vmf->address).offset,
				mm_page_size(vma->vm_mm));
		if (pooled)
			folio_unlock(folio);
		if (err) {
			ret = VM_FAULT_HWPOISON;
			goto unlock;
		}
		/* Preserve concurrent sibling lock/LRU/waiter flag updates. */
		folio_mark_uptodate(folio);
		goto copied;
	}

	if (mm_page_size(vma->vm_mm) > PAGE_SIZE &&
	    !folio_user_range_valid(page_folio(vmf->page),
			folio_page_idx(page_folio(vmf->page), vmf->page) << PAGE_SHIFT,
			mm_page_size(vma->vm_mm))) {
		ret = VM_FAULT_SIGBUS;
		goto unlock;
	}
	for (unsigned int i = 0; i < mm_pte_native_pages(vma->vm_mm); i++) {
		if (copy_mc_user_highpage(vmf->cow_page + i, vmf->page + i,
					 vmf->address + i * PAGE_SIZE, vma)) {
			ret = VM_FAULT_HWPOISON;
			goto unlock;
		}
	}
	__folio_mark_uptodate(folio);
copied:
	ret |= finish_fault(vmf);
unlock:
	unlock_page(vmf->page);
	put_page(vmf->page);
	vmf->page = NULL;
	/* Publication OOM left the PTE untouched. Retry with private metadata,
	 * outside the source lock; never loop internally on callback RETRY.
	 */
	if (pooled && (ret & VM_FAULT_OOM)) {
		mm_subpage_put(vmf->cow_subpage);
		vmf->cow_subpage = NULL;
		vmf->cow_page = NULL;
		earlier |= ret & VM_FAULT_MAJOR;
		force_private = true;
		goto retry_subpage;
	}
	ret |= earlier;
	if (unlikely(ret & (VM_FAULT_ERROR | VM_FAULT_NOPAGE | VM_FAULT_RETRY)))
		goto uncharge_out;
	return ret;
uncharge_out:
	ret |= earlier;
	if (vmf->cow_subpage) {
		mm_subpage_put(vmf->cow_subpage);
		vmf->cow_subpage = NULL;
		return ret;
	}
	folio_put(folio);
	return ret;
}

/*
 * Clamp a physical access to the leaf containing @addr. Returns 0 for an empty
 * request and -EINVAL outside the VMA.
 */
int access_phys_leaf_len(struct vm_area_struct *vma, unsigned long addr, int len)
{
	if (len <= 0)
		return 0;
	if (addr < vma->vm_start || addr >= vma->vm_end)
		return -EINVAL;
	/* Each following leaf needs its own translation and permission check. */
	len = min_t(unsigned long, len, vma->vm_end - addr);
	return min_t(unsigned long, len, mm_page_size(vma->vm_mm) -
			(addr & ~mm_page_mask(vma->vm_mm)));
}

/* get_user_page_vma_remote() for one fragment; release it when done. */
struct page *get_user_fragment_page_remote(struct mm_struct *mm, unsigned long addr,
		int len, unsigned int gup_flags, struct user_page_fragment *fragment,
		struct vm_area_struct **vma)
{
	int got = get_user_fragment_vma_remote(mm, addr, len, gup_flags, fragment, vma);

	return got > 0 ? folio_page(fragment->folio, fragment->offset >> PAGE_SHIFT) :
		ERR_PTR(got ?: -EFAULT);
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST) && IS_ENABLED(CONFIG_USERFAULTFD)
#include "user-subpage-zap-test.c"
#endif
