/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_USER_SUBPAGE_PAGECACHE_H
#define _MM_USER_SUBPAGE_PAGECACHE_H

#include <linux/gfp_types.h>
#include <linux/mm_types.h>
#include <linux/types.h>

struct address_space;
struct folio;
struct inode;
struct shmem_inode_info;
struct swap_cluster_info;
struct swap_info_struct;
struct vm_area_struct;
struct vm_fault;

#ifdef CONFIG_SHMEM
#include <linux/shmem_fs.h>
#include <linux/userfaultfd_k.h>
#include "internal.h"

#if defined(CONFIG_MM_SUBPAGE) && defined(CONFIG_USERFAULTFD)
void shmem_uffd_cache_init(struct folio *folio, bool from_swap);
int shmem_uffd_swap_prepare(struct folio *folio);
void shmem_uffd_swap_abort(struct address_space *mapping, struct folio *folio);
void shmem_uffd_partial_hole(struct folio *folio, loff_t start, uoff_t end);
int __shmem_uffd_fault_swap(struct inode *inode, pgoff_t index, void *folio,
			    struct vm_fault *vmf, vm_fault_t *fault_type);
bool __shmem_uffd_fault_folio(struct folio *folio, pgoff_t index,
			      struct vm_fault *vmf, vm_fault_t *fault_type);
bool __shmem_uffd_fault_hole(struct inode *inode, struct vm_fault *vmf,
			     vm_fault_t *fault_type);

static inline void shmem_uffd_inode_init(struct shmem_inode_info *info)
{
	xa_init_flags(&info->uffd_missing, XA_FLAGS_ACCOUNT);
}

static inline void shmem_uffd_inode_destroy(struct inode *inode)
{
	xa_destroy(&SHMEM_I(inode)->uffd_missing);
}

static inline bool shmem_uffd_subpage_active(struct inode *inode)
{
	return !!(READ_ONCE(SHMEM_I(inode)->flags) & SHMEM_F_UFFD_SUBPAGE);
}

static inline int shmem_uffd_fault_swap(struct inode *inode, pgoff_t index,
					void *folio, struct vm_fault *vmf,
					vm_fault_t *fault_type)
{
	if (unlikely(xa_is_value(folio) && vmf && vmf->vma &&
		     userfaultfd_armed(vmf->vma) &&
		     shmem_uffd_subpage_active(inode)))
		return __shmem_uffd_fault_swap(inode, index, folio, vmf,
					       fault_type);
	return 0;
}

static inline bool shmem_uffd_fault_folio(struct inode *inode, pgoff_t index,
					  struct folio *folio,
					  struct vm_fault *vmf,
					  vm_fault_t *fault_type)
{
	if (unlikely(vmf && vmf->vma && userfaultfd_armed(vmf->vma) &&
		     shmem_uffd_subpage_active(inode)))
		return __shmem_uffd_fault_folio(folio, index, vmf, fault_type);
	return false;
}

static inline bool shmem_uffd_fault_hole(struct inode *inode,
					 struct vm_fault *vmf,
					 vm_fault_t *fault_type)
{
	if (unlikely(vmf && vmf->vma && userfaultfd_armed(vmf->vma)))
		return __shmem_uffd_fault_hole(inode, vmf, fault_type);
	return false;
}
#else
static inline void shmem_uffd_inode_init(struct shmem_inode_info *info) { }
static inline void shmem_uffd_inode_destroy(struct inode *inode) { }
static inline bool shmem_uffd_subpage_active(struct inode *inode)
{
	return false;
}
static inline void shmem_uffd_cache_init(struct folio *folio, bool from_swap) { }
static inline int shmem_uffd_swap_prepare(struct folio *folio)
{
	return 0;
}
static inline void shmem_uffd_swap_abort(struct address_space *mapping,
					 struct folio *folio) { }
static inline void shmem_uffd_partial_hole(struct folio *folio, loff_t start,
					   uoff_t end) { }
static inline int shmem_uffd_fault_swap(struct inode *inode, pgoff_t index,
					void *folio, struct vm_fault *vmf,
					vm_fault_t *fault_type)
{
	return 0;
}
static inline bool shmem_uffd_fault_folio(struct inode *inode, pgoff_t index,
					  struct folio *folio,
					  struct vm_fault *vmf,
					  vm_fault_t *fault_type)
{
	return false;
}

static inline bool shmem_uffd_fault_hole(struct inode *inode,
					 struct vm_fault *vmf,
					 vm_fault_t *fault_type)
{
	if (vmf && vmf->vma && userfaultfd_missing(vmf->vma)) {
		*fault_type = handle_userfault(vmf, VM_UFFD_MISSING);
		return true;
	}
	return false;
}
#endif

static inline bool shmem_truncate_partial_folio(struct folio *folio,
						loff_t start, uoff_t end,
						pgoff_t *pstart, pgoff_t *pend)
{
	shmem_uffd_partial_hole(folio, start, end);
	return truncate_inode_partial_folio(folio, start, end, pstart, pend);
}

#ifdef CONFIG_MM_SUBPAGE
struct folio *shmem_subpage_alloc_folio(gfp_t gfp, int order,
					struct shmem_inode_info *info,
					pgoff_t index);
vm_fault_t shmem_fault_native(struct vm_fault *vmf);
vm_fault_t shmem_subpage_fault(struct vm_fault *vmf);

static inline unsigned long shmem_subpage_swap_usage(struct vm_area_struct *vma)
{
	u64 start = ((u64)vma->vm_pgoff << PAGE_SHIFT) + vma_subpage_offset(vma);

	return shmem_partial_swap_usage_bytes(vma->vm_file->f_mapping, start,
					      start + vma->vm_end - vma->vm_start);
}
#else
static inline vm_fault_t shmem_subpage_fault(struct vm_fault *vmf)
{
	return VM_FAULT_SIGBUS;
}

static inline unsigned long shmem_subpage_swap_usage(struct vm_area_struct *vma)
{
	return 0;
}
#endif /* CONFIG_MM_SUBPAGE */
#endif /* CONFIG_SHMEM */

#ifdef CONFIG_SWAP
#include "swap.h"

static inline bool swap_folio_alloc_allowed(struct swap_info_struct *si,
					    struct folio *folio, bool mandatory)
{
	unsigned int flags;

	if (!folio || !folio_order(folio))
		return true;
	flags = READ_ONCE(si->flags);
	if (flags & SWP_BLKDEV)
		return true;
	if (!IS_ENABLED(CONFIG_MM_SUBPAGE))
		return false;
	/* Filesystem swap_rw implementations retain their existing contract. */
	return si->bdev && si->ops == &swap_bdev_ops && mandatory;
}

#ifdef CONFIG_MM_SUBPAGE
void swap_subpage_cluster_free(struct swap_cluster_info *ci);
bool swap_subpage_cluster_put_locked(struct swap_cluster_info *ci,
				     unsigned int ci_off, int nr, int subpage);
int swap_subpage_cluster_dup_prepare_locked(struct swap_cluster_info *ci,
					    unsigned int ci_start, int nr,
					    int subpage);
void swap_subpage_cluster_dup_commit_locked(struct swap_cluster_info *ci,
					    unsigned int ci_start, int subpage);
void swap_alloc_required(struct folio *folio);
int swap_unuse_subpage(struct vm_area_struct *vma, pmd_t *pmd,
		       unsigned long addr, swp_entry_t entry,
		       struct folio *folio);
int swap_unuse_coarse_pte(struct vm_area_struct *vma, pmd_t *pmd,
			  unsigned long addr, pte_t ptent);

/* Bridges implemented in mm/swapfile.c for mm/user-subpage-swap.c. */
int swap_subpage_dup_cluster(swp_entry_t entry, unsigned int subpage);
void swap_subpage_put_cluster(struct swap_info_struct *si, pgoff_t offset,
			      bool reclaim_cache, unsigned int subpage);
unsigned int swap_subpage_avail_devices(struct swap_info_struct **devices);
bool swap_subpage_alloc_cluster_entries(struct swap_info_struct *si,
					struct swap_cluster_info *ci,
					struct folio *folio,
					unsigned int ci_off);
#else
static inline void swap_subpage_cluster_free(struct swap_cluster_info *ci) { }
static inline bool swap_subpage_cluster_put_locked(struct swap_cluster_info *ci,
						   unsigned int ci_off, int nr,
						   int subpage)
{
	return true;
}
static inline int swap_subpage_cluster_dup_prepare_locked(
		struct swap_cluster_info *ci, unsigned int ci_start, int nr,
		int subpage)
{
	return 0;
}
static inline void swap_subpage_cluster_dup_commit_locked(
		struct swap_cluster_info *ci, unsigned int ci_start,
		int subpage) { }
static inline void swap_alloc_required(struct folio *folio) { }
static inline int swap_unuse_subpage(struct vm_area_struct *vma, pmd_t *pmd,
				     unsigned long addr, swp_entry_t entry,
				     struct folio *folio)
{
	return -EOPNOTSUPP;
}
static inline int swap_unuse_coarse_pte(struct vm_area_struct *vma, pmd_t *pmd,
					unsigned long addr, pte_t ptent)
{
	return 0;
}
#endif /* CONFIG_MM_SUBPAGE */
#endif /* CONFIG_SWAP */

#endif /* _MM_USER_SUBPAGE_PAGECACHE_H */
