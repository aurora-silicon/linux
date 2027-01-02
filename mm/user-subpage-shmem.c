// SPDX-License-Identifier: GPL-2.0-only
/*
 * User-subpage and non-native granule support for shmem.
 */

#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/huge_mm.h>
#include <linux/khugepaged.h>
#include <linux/memcontrol.h>
#include <linux/mm.h>
#include <linux/mm_subpage.h>
#include <linux/pagemap.h>
#include <linux/rcupdate_wait.h>
#include <linux/sched.h>
#include <linux/shmem_fs.h>
#include <linux/sizes.h>
#include <linux/userfaultfd_k.h>
#include <linux/xarray.h>

#include "internal.h"
#include "user-subpage-pagecache.h"

#ifdef CONFIG_USERFAULTFD
#define SHMEM_UFFD_ALL_UNITS GENMASK(PAGE_SIZE / SZ_4K - 1, 0)

/*
 * Resident masks live in page_ext, allowing partial truncate to update them
 * without allocation. All cache insertion/replacement paths initialize or
 * transfer them under the folio lock. The inode XArray persists masks only
 * for swapped indices. Its publication/removal additionally holds i_pages,
 * before taking uffd_missing's XArray lock.
 */
static void shmem_uffd_enable(struct inode *inode)
{
	struct shmem_inode_info *info = SHMEM_I(inode);

	spin_lock(&info->lock);
	info->flags |= SHMEM_F_UFFD_SUBPAGE;
	spin_unlock(&info->lock);
}

static unsigned long shmem_uffd_mask(unsigned int offset, unsigned long length)
{
	return GENMASK((offset + length - 1) / SZ_4K, offset / SZ_4K);
}

unsigned long shmem_uffd_missing_mask(struct folio *folio, pgoff_t index)
{
	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	VM_BUG_ON_FOLIO(!folio_contains(folio, index), folio);
	VM_BUG_ON_FOLIO(!folio_mapping(folio) || !shmem_mapping(folio_mapping(folio)), folio);
	return mm_subpage_shmem_missing(folio_page(folio, index - folio->index));
}

int shmem_uffd_set_missing(struct folio *folio, pgoff_t index,
			   unsigned long missing)
{
	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	if (!folio_mapping(folio) || !shmem_mapping(folio_mapping(folio)) ||
	    !folio_contains(folio, index) ||
	    !folio_test_uptodate(folio) || (missing & ~SHMEM_UFFD_ALL_UNITS))
		return -EINVAL;
	if (missing)
		shmem_uffd_enable(folio->mapping->host);
	mm_subpage_shmem_set_missing(folio_page(folio, index - folio->index), missing);
	return 0;
}

bool shmem_uffd_has_missing_native_page(struct folio *folio)
{
	struct address_space *mapping = folio_mapping(folio);
	unsigned long i;

	if (!mapping || !shmem_mapping(mapping) ||
	    !(READ_ONCE(SHMEM_I(mapping->host)->flags) & SHMEM_F_UFFD_SUBPAGE))
		return false;
	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	/* Native PMD exposure is allowed when every native leaf has some data. */
	for (i = 0; i < folio_nr_pages(folio); i++)
		if (mm_subpage_shmem_missing(folio_page(folio, i)) == SHMEM_UFFD_ALL_UNITS)
			return true;
	return false;
}

bool shmem_uffd_range_missing(struct folio *folio, pgoff_t index,
			      unsigned int offset, unsigned long length)
{
	struct address_space *mapping = folio_mapping(folio);

	if (!mapping || !shmem_mapping(mapping) || !length)
		return false;
	index += offset >> PAGE_SHIFT;
	offset &= ~PAGE_MASK;
	while (length) {
		unsigned long size = min(length, PAGE_SIZE - offset);
		unsigned long mask = shmem_uffd_mask(offset, size);

		if (!folio_contains(folio, index) ||
		    (shmem_uffd_missing_mask(folio, index) & mask) != mask)
			return false;
		index++;
		offset = 0;
		length -= size;
	}
	return true;
}

static unsigned long shmem_uffd_reason_for_missing(struct vm_area_struct *vma,
						   bool all_missing)
{
	if (all_missing)
		return userfaultfd_missing(vma) ? VM_UFFD_MISSING : 0;
	return userfaultfd_minor(vma) ? VM_UFFD_MINOR : 0;
}

/* A coarse alias with any populated units preserves them and exposes zero holes. */
static unsigned long shmem_uffd_reason(struct vm_fault *vmf, unsigned long missing)
{
	struct vm_area_struct *vma = vmf->vma;
	struct vm_page_offset pos = vma_page_offset_at(vma, vmf->address);
	unsigned long mask = shmem_uffd_mask(pos.offset, mm_page_size(vma->vm_mm));

	return shmem_uffd_reason_for_missing(vma, (missing & mask) == mask);
}

/*
 * Check whether every native index in [base, base + nr) is completely missing.
 * Resident sibling folios are always inspected under their folio lock so
 * subext->shmem_missing never races with shmem_uffd_prepare_folio(),
 * shmem_uffd_mark_present(), or shmem_uffd_partial_hole(). When @locked_folio
 * is already locked, use folio_trylock() on siblings and return -EAGAIN (with
 * an optional referenced *@wait_folio) instead of nesting folio locks.
 */
static int shmem_uffd_coarse_all_missing(struct inode *inode,
					 pgoff_t base,
					 unsigned int nr,
					 struct folio *locked_folio,
					 bool *all_missing,
					 struct folio **wait_folio)
{
	struct address_space *mapping = inode->i_mapping;
	struct xarray *uffd_xa = &SHMEM_I(inode)->uffd_missing;
	unsigned int i = 0;

	if (wait_folio)
		*wait_folio = NULL;
	while (i < nr) {
		pgoff_t idx = base + i;
		struct folio *other;
		void *entry;

		if (locked_folio && folio_contains(locked_folio, idx)) {
			if (shmem_uffd_missing_mask(locked_folio, idx) !=
			    SHMEM_UFFD_ALL_UNITS) {
				*all_missing = false;
				return 0;
			}
			i++;
			continue;
		}

		xa_lock_irq(&mapping->i_pages);
		entry = xa_load(&mapping->i_pages, idx);
		if (!entry || xa_is_internal(entry)) {
			xa_unlock_irq(&mapping->i_pages);
			i++;
			continue;
		}
		if (xa_is_value(entry)) {
			void *partial = xa_load(uffd_xa, idx);

			xa_unlock_irq(&mapping->i_pages);
			if (!partial ||
			    xa_to_value(partial) != SHMEM_UFFD_ALL_UNITS) {
				*all_missing = false;
				return 0;
			}
			i++;
			continue;
		}
		other = entry;
		if (!folio_try_get(other)) {
			xa_unlock_irq(&mapping->i_pages);
			continue;
		}
		xa_unlock_irq(&mapping->i_pages);

		if (locked_folio) {
			if (!folio_trylock(other)) {
				if (wait_folio)
					*wait_folio = other;
				else
					folio_put(other);
				return -EAGAIN;
			}
		} else {
			folio_lock(other);
		}

		if (unlikely(folio_mapping(other) != mapping ||
			     !folio_contains(other, idx))) {
			folio_unlock(other);
			folio_put(other);
			continue;
		}

		while (i < nr && folio_contains(other, base + i)) {
			if (shmem_uffd_missing_mask(other, base + i) !=
			    SHMEM_UFFD_ALL_UNITS) {
				folio_unlock(other);
				folio_put(other);
				*all_missing = false;
				return 0;
			}
			i++;
		}
		folio_unlock(other);
		folio_put(other);
	}
	*all_missing = true;
	return 0;
}

void shmem_uffd_mark_present(struct folio *folio, pgoff_t index,
			     unsigned long present)
{
	unsigned long missing = shmem_uffd_missing_mask(folio, index);

	if (missing & present)
		mm_subpage_shmem_set_missing(folio_page(folio, index - folio->index),
					     missing & ~present);
}

void shmem_uffd_mark_mapped(struct folio *folio, unsigned long offset,
			    unsigned long length)
{
	struct address_space *mapping = folio_mapping(folio);

	if (!mapping || !shmem_mapping(mapping) ||
	    !(READ_ONCE(SHMEM_I(mapping->host)->flags) & SHMEM_F_UFFD_SUBPAGE))
		return;
	VM_BUG_ON_FOLIO(!folio_test_locked(folio), folio);
	VM_BUG_ON_FOLIO(offset + length > folio_size(folio), folio);
	while (length) {
		unsigned int low = offset & ~PAGE_MASK;
		unsigned long size = min(length, PAGE_SIZE - low);
		unsigned long mask = GENMASK((low + size - 1) / SZ_4K, low / SZ_4K);

		shmem_uffd_mark_present(folio, folio->index + (offset >> PAGE_SHIFT), mask);
		offset += size;
		length -= size;
	}
}

void shmem_uffd_forget(struct address_space *mapping, pgoff_t start,
		       unsigned long nr)
{
	struct xarray *xa;
	unsigned long index;
	void *entry;

	if (!shmem_mapping(mapping))
		return;
	lockdep_assert_held(&mapping->i_pages.xa_lock);
	xa = &SHMEM_I(mapping->host)->uffd_missing;
	if (xa_empty(xa))
		return;
	xa_lock(xa);
	xa_for_each_range(xa, index, entry, start, start + nr - 1)
		__xa_erase(xa, index);
	xa_unlock(xa);
}

/* New cache identity or swap-in: initialize every native page before unlock. */
void shmem_uffd_cache_init(struct folio *folio, bool from_swap)
{
	struct address_space *mapping = folio->mapping;
	struct xarray *xa = &SHMEM_I(mapping->host)->uffd_missing;
	unsigned long i;

	lockdep_assert_held(&mapping->i_pages.xa_lock);
	for (i = 0; i < folio_nr_pages(folio); i++) {
		void *entry = from_swap ? xa_load(xa, folio->index + i) : NULL;

		mm_subpage_shmem_set_missing(folio_page(folio, i),
					     entry ? xa_to_value(entry) : 0);
	}
	shmem_uffd_forget(mapping, folio->index, folio_nr_pages(folio));
}

/*
 * Reserve persistence before committing swap. On failure the cache folio and
 * its resident mask stay intact; reclaim may retry once memory is available.
 */
int shmem_uffd_swap_prepare(struct folio *folio)
{
	struct address_space *mapping = folio->mapping;
	struct xarray *xa = &SHMEM_I(mapping->host)->uffd_missing;
	struct mem_cgroup *memcg, *saved;
	unsigned long i;
	int err = 0;

	if (!(READ_ONCE(SHMEM_I(mapping->host)->flags) & SHMEM_F_UFFD_SUBPAGE))
		return 0;
	/* Reclaim may run outside the backing folio's charge domain. */
	rcu_read_lock();
	do {
		memcg = folio_memcg(folio) ?: root_mem_cgroup;
	} while (memcg && !mem_cgroup_tryget(memcg));
	rcu_read_unlock();
	saved = set_active_memcg(memcg);
	for (i = 0; i < folio_nr_pages(folio); i++) {
		unsigned long mask = mm_subpage_shmem_missing(folio_page(folio, i));

		if (!mask)
			continue;
		err = xa_err(xa_store_irq(xa, folio->index + i, xa_mk_value(mask),
					  GFP_NOWAIT | __GFP_ACCOUNT | __GFP_NOWARN));
		if (err)
			break;
	}
	set_active_memcg(saved);
	mem_cgroup_put(memcg);
	if (err) {
		xa_lock_irq(&mapping->i_pages);
		shmem_uffd_forget(mapping, folio->index, folio_nr_pages(folio));
		xa_unlock_irq(&mapping->i_pages);
	}
	return err;
}

void shmem_uffd_swap_abort(struct address_space *mapping, struct folio *folio)
{
	if (!(READ_ONCE(SHMEM_I(mapping->host)->flags) & SHMEM_F_UFFD_SUBPAGE))
		return;
	/* Allocation failed: no swap entry owns the reserved inode metadata. */
	xa_lock_irq(&mapping->i_pages);
	shmem_uffd_forget(mapping, folio->index, folio_nr_pages(folio));
	xa_unlock_irq(&mapping->i_pages);
}

void shmem_uffd_copy_page(struct page *dst, struct page *src)
{
	mm_subpage_shmem_set_missing(dst, src ? mm_subpage_shmem_missing(src) : 0);
}

void shmem_uffd_migrate(struct folio *dst, struct folio *src)
{
	unsigned long i;

	if (!shmem_mapping(src->mapping))
		return;
	VM_BUG_ON_FOLIO(!folio_test_locked(src), src);
	VM_BUG_ON_FOLIO(!folio_test_locked(dst), dst);
	for (i = 0; i < folio_nr_pages(src); i++)
		shmem_uffd_copy_page(folio_page(dst, i), folio_page(src, i));
}

/* Only fully removed 4K units become holes; sub-unit edge bytes stay valid. */
void shmem_uffd_partial_hole(struct folio *folio, loff_t start, uoff_t end)
{
	loff_t first = max(start, folio_pos(folio));
	u64 last = min_t(u64, end, folio_next_pos(folio) - 1);
	unsigned long offset, length;
	bool pinned;

	if (first >= last ||
	    (first == folio_pos(folio) && last == folio_next_pos(folio) - 1))
		return;
	first = round_up(first, SZ_4K);
	last = round_down(last + 1, SZ_4K);
	if (first >= last)
		return;
	shmem_uffd_enable(folio->mapping->host);
	/* Revoke covering coarse aliases before their holes can be refilled. */
	unmap_mapping_subpage_hole(folio->mapping, first, last);
	/* Pair with fast GUP's pin-before-PTE-recheck barrier. */
	smp_mb();
	pinned = folio_maybe_dma_pinned(folio);
	offset = first - folio_pos(folio);
	length = last - first;
	while (length) {
		unsigned int low = offset & ~PAGE_MASK;
		unsigned long nr = min(length, PAGE_SIZE - low);
		struct page *page = folio_page(folio, offset >> PAGE_SHIFT);
		unsigned long mask = shmem_uffd_mask(low, nr);
		unsigned long missing = mm_subpage_shmem_missing(page);

		/*
		 * A pin survives PTE removal and can modify retained backing.
		 * Preserve native partial-hole semantics: zero it, but do not
		 * let a missing-page COPY overwrite a subsequent device write.
		 * Pins have folio granularity, so exposure is conservative when
		 * only a neighbouring range is pinned. Full-folio removal still
		 * detaches old pins from the file's new cache identity.
		 */
		mm_subpage_shmem_set_missing(page, pinned ? missing & ~mask : missing | mask);
		offset += nr;
		length -= nr;
	}
}

static int shmem_uffd_swap_reason(struct inode *inode, pgoff_t index,
				  void *expected, struct vm_fault *vmf,
				  unsigned long *reason)
{
	struct address_space *mapping = inode->i_mapping;
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;
	struct vm_page_offset pos;
	unsigned int nr;
	bool all_missing = false;
	void *partial;

	/* Cache identity and its persisted mask must describe the same entry. */
	xa_lock_irq(&mapping->i_pages);
	if (xa_load(&mapping->i_pages, index) != expected) {
		xa_unlock_irq(&mapping->i_pages);
		return -EAGAIN;
	}
	if (mm_page_size(mm) <= PAGE_SIZE) {
		partial = xa_load(&SHMEM_I(inode)->uffd_missing, index);
		*reason = shmem_uffd_reason(vmf, partial ? xa_to_value(partial) : 0);
		xa_unlock_irq(&mapping->i_pages);
		return 0;
	}
	xa_unlock_irq(&mapping->i_pages);

	pos = vma_page_offset_at(vma, vmf->address);
	nr = mm_pte_native_pages(mm);
	if (pos.offset || !IS_ALIGNED(pos.index, nr)) {
		*reason = 0;
		return 0;
	}
	shmem_uffd_coarse_all_missing(inode, pos.index, nr, NULL,
				      &all_missing, NULL);
	/* Re-verify the faulting swap entry did not change while scanning siblings. */
	xa_lock_irq(&mapping->i_pages);
	if (xa_load(&mapping->i_pages, index) != expected) {
		xa_unlock_irq(&mapping->i_pages);
		return -EAGAIN;
	}
	xa_unlock_irq(&mapping->i_pages);
	*reason = shmem_uffd_reason_for_missing(vma, all_missing);
	return 0;
}

int __shmem_uffd_fault_swap(struct inode *inode, pgoff_t index, void *folio,
			    struct vm_fault *vmf, vm_fault_t *fault_type)
{
	unsigned long reason = 0;
	int err;

	err = shmem_uffd_swap_reason(inode, index, folio, vmf, &reason);
	if (err)
		return err;
	if (reason) {
		*fault_type = handle_userfault(vmf, reason);
		return 1;
	}
	return 0;
}

static int shmem_uffd_folio_reason(struct folio *folio, pgoff_t index,
				   struct vm_fault *vmf, unsigned long *reason,
				   struct folio **wait_folio)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;

	if (wait_folio)
		*wait_folio = NULL;
	if (mm_page_size(mm) > PAGE_SIZE) {
		struct vm_page_offset pos = vma_page_offset_at(vma, vmf->address);
		unsigned int nr = mm_pte_native_pages(mm);
		bool all_missing;

		if (pos.offset || !IS_ALIGNED(pos.index, nr)) {
			*reason = 0;
			return 0;
		}
		if (folio_contains(folio, pos.index) &&
		    folio_contains(folio, pos.index + nr - 1)) {
			all_missing = shmem_uffd_range_missing(folio, pos.index,
							       0,
							       mm_page_size(mm));
		} else {
			struct address_space *mapping = folio_mapping(folio);
			int err;

			if (!mapping || !shmem_mapping(mapping)) {
				*reason = 0;
				return 0;
			}
			err = shmem_uffd_coarse_all_missing(mapping->host,
							    pos.index, nr,
							    folio, &all_missing,
							    wait_folio);
			if (err)
				return err;
		}
		*reason = shmem_uffd_reason_for_missing(vma, all_missing);
		return 0;
	}
	*reason = shmem_uffd_reason(vmf, shmem_uffd_missing_mask(folio, index));
	return 0;
}

int __shmem_uffd_fault_folio(struct folio *folio, pgoff_t index,
			     struct vm_fault *vmf, vm_fault_t *fault_type)
{
	struct folio *wait_folio = NULL;
	unsigned long reason = 0;
	int err;

	err = shmem_uffd_folio_reason(folio, index, vmf, &reason, &wait_folio);
	if (err) {
		folio_unlock(folio);
		folio_put(folio);
		if (wait_folio) {
			folio_wait_locked(wait_folio);
			folio_put(wait_folio);
		}
		return err;
	}
	if (reason) {
		folio_unlock(folio);
		folio_put(folio);
		*fault_type = handle_userfault(vmf, reason);
		return 1;
	}
	return 0;
}

static unsigned long shmem_uffd_hole_reason(struct inode *inode,
					    struct vm_fault *vmf)
{
	struct vm_area_struct *vma = vmf->vma;
	struct mm_struct *mm = vma->vm_mm;

	if (mm_page_size(mm) > PAGE_SIZE) {
		struct vm_page_offset pos = vma_page_offset_at(vma, vmf->address);
		unsigned int nr = mm_pte_native_pages(mm);
		bool all_missing = false;

		if (pos.offset || !IS_ALIGNED(pos.index, nr))
			return 0;
		shmem_uffd_coarse_all_missing(inode, pos.index, nr, NULL,
					      &all_missing, NULL);
		return shmem_uffd_reason_for_missing(vma, all_missing);
	}
	return userfaultfd_missing(vma) ? VM_UFFD_MISSING : 0;
}

bool __shmem_uffd_fault_hole(struct inode *inode, struct vm_fault *vmf,
			     vm_fault_t *fault_type)
{
	unsigned long reason = shmem_uffd_hole_reason(inode, vmf);

	if (reason) {
		*fault_type = handle_userfault(vmf, reason);
		return true;
	}
	return false;
}

struct folio *shmem_uffd_prepare_folio(struct vm_area_struct *vma,
				       unsigned long address, bool *new)
{
	const struct vm_uffd_ops *ops = vma->vm_ops ? vma->vm_ops->uffd_ops : NULL;
	struct inode *inode = file_inode(vma->vm_file);
	pgoff_t index = vma_page_offset_at(vma, address).index;
	struct folio *folio;
	int err;

	if (WARN_ON_ONCE(!ops))
		return ERR_PTR(-EOPNOTSUPP);
	*new = false;
	/* Must precede cache insertion: minor faults must wait for initialization. */
	shmem_uffd_enable(inode);
retry:
	err = shmem_get_folio(inode, index, 0, &folio, SGP_NOALLOC);
	if (!err)
		return folio;
	if (err != -ENOENT)
		return ERR_PTR(err);
	folio = ops->alloc_folio(vma, address);
	if (!folio)
		return ERR_PTR(-ENOMEM);
	clear_highpage(&folio->page);
	flush_dcache_folio(folio);
	__folio_mark_uptodate(folio);
	err = ops->filemap_add(folio, vma, address);
	if (err) {
		folio_put(folio);
		if (err == -EEXIST)
			goto retry;
		return ERR_PTR(err);
	}
	err = shmem_uffd_set_missing(folio, index, SHMEM_UFFD_ALL_UNITS);
	if (err) {
		ops->filemap_remove(folio, vma);
		folio_put(folio);
		return ERR_PTR(err);
	}
	*new = true;
	return folio;
}

void shmem_uffd_abort_folio(struct folio *folio, struct vm_area_struct *vma, bool new)
{
	if (new)
		vma->vm_ops->uffd_ops->filemap_remove(folio, vma);
	else
		folio_unlock(folio);
	folio_put(folio);
}
#endif /* CONFIG_USERFAULTFD */

/* Byte-clipped variant for mappings smaller than a native cache page. */
unsigned long shmem_partial_swap_usage_bytes(struct address_space *mapping,
					     u64 start, u64 end)
{
	XA_STATE(xas, &mapping->i_pages, start >> PAGE_SHIFT);
	void *entry;
	unsigned long swapped = 0, last;

	if (start >= end)
		return 0;
	last = (end - 1) >> PAGE_SHIFT;
	rcu_read_lock();
	xas_for_each(&xas, entry, last) {
		if (xas_retry(&xas, entry))
			continue;
		if (xa_is_value(entry)) {
			unsigned int order = xas_get_order(&xas);
			u64 first = ((u64)xas.xa_index & ~((1UL << order) - 1)) << PAGE_SHIFT;
			u64 stop = first + ((u64)PAGE_SIZE << order);

			swapped += min(stop, end) - max(first, start);
		}
		if (xas.xa_index == last)
			break;
		if (need_resched()) {
			xas_pause(&xas);
			cond_resched_rcu();
		}
	}
	rcu_read_unlock();
	return swapped;
}

/* Allocate unexposed promotion backing with the inode's zone/NUMA policy. */
struct folio *shmem_alloc_collapse_folio(struct mm_struct *mm, struct inode *inode,
					 pgoff_t index, unsigned int order)
{
	gfp_t gfp = thp_shmem_limit_gfp_mask(GFP_TRANSHUGE,
					     mapping_gfp_mask(inode->i_mapping));
	struct folio *folio;

	folio = shmem_subpage_alloc_folio(gfp, order, SHMEM_I(inode), index);
	if (!folio)
		return ERR_PTR(-ENOMEM);
	if (mem_cgroup_charge(folio, mm, gfp)) {
		folio_put(folio);
		return ERR_PTR(-ENOMEM);
	}
	return folio;
}

vm_fault_t shmem_subpage_fault(struct vm_fault *vmf)
{
	struct inode *inode = file_inode(vmf->vma->vm_file);
	unsigned long user_size = mm_page_size(vmf->vma->vm_mm);
	bool promoted = false;
	vm_fault_t ret = 0;

	/* Missing coarse PTEs require a blocking caller to prepare backing. */
	if (user_size > PAGE_SIZE && (vmf->flags & FAULT_FLAG_RETRY_NOWAIT))
		return VM_FAULT_RETRY;

	if (user_size < PAGE_SIZE &&
	    !vma_file_offset_valid(vmf->vma, vmf->address, i_size_read(inode)))
		return VM_FAULT_SIGBUS;

	for (;;) {
		vm_fault_t attempt = shmem_fault_native(vmf);
		struct folio *folio;

		if (!(attempt & VM_FAULT_LOCKED)) {
			if (attempt & VM_FAULT_ERROR)
				return attempt;
			return ret | attempt;
		}

		ret |= attempt & ~VM_FAULT_LOCKED;
		folio = page_folio(vmf->page);

		if (user_size < PAGE_SIZE &&
		    !vma_file_offset_valid(vmf->vma, vmf->address, i_size_read(inode))) {
			vmf->page = NULL;
			folio_unlock(folio);
			folio_put(folio);
			return VM_FAULT_SIGBUS;
		}

		if (user_size > PAGE_SIZE) {
			struct vm_page_offset pos = vma_page_offset_at(vmf->vma, vmf->address);
			unsigned long nr = user_size >> PAGE_SHIFT;

			if (pos.offset || !IS_ALIGNED(pos.index, nr)) {
				vmf->page = NULL;
				folio_unlock(folio);
				folio_put(folio);
				return VM_FAULT_SIGBUS;
			}
			if (folio_size(folio) < user_size) {
				int err;

				vmf->page = NULL;
				folio_unlock(folio);
				folio_put(folio);
				/* Bound work if splitting races a successful promotion. */
				if (promoted) {
					cond_resched();
					return ret | VM_FAULT_NOPAGE;
				}
				err = collapse_file_user_page(vmf->vma->vm_mm,
							      vmf->vma->vm_file,
							      pos.index);
				if (err == -EAGAIN) {
					cond_resched();
					return ret | VM_FAULT_NOPAGE;
				}
				if (err)
					return vmf_error(err);
				promoted = true;
				continue;
			}
		}

		return ret | VM_FAULT_LOCKED;
	}
}

#if IS_ENABLED(CONFIG_ARM64_USER4K_KUNIT_TEST) && IS_ENABLED(CONFIG_USERFAULTFD)
#include "user-subpage-shmem-test.c"
#endif
