/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _MM_USER_SUBPAGE_VMA_H
#define _MM_USER_SUBPAGE_VMA_H

/*
 * Subpage VMA offset and merge helpers for mm/vma.c.
 * Note: mm/vma.c is also compiled by tools/testing/vma, so keep this header
 * limited to types already provided by vma_internal.h and vma.h.
 */

#ifdef CONFIG_MM_SUBPAGE
#define VMG_MMAP_SUBPAGE_STATE(map_) .subpage_offset = (map_)->offset.offset,
#else
#define VMG_MMAP_SUBPAGE_STATE(map_)
#endif

static inline struct vm_page_offset vm_page_offset_from_addr(unsigned long addr)
{
	return (struct vm_page_offset) {
		.index = addr >> PAGE_SHIFT,
		.offset = IS_ENABLED(CONFIG_MM_SUBPAGE) ? (addr & ~PAGE_MASK) : 0,
	};
}

static inline bool vmg_end_subpage_matches(const struct vma_merge_struct *vmg,
					   const struct vm_area_struct *vma)
{
	if (!IS_ENABLED(CONFIG_MM_SUBPAGE))
		return true;
	/* A smaller user granule can start within a native page. */
	return vmg_end_page_offset(vmg).offset == vma_subpage_offset(vma);
}

static inline void vma_add_byte_pgoff(struct vm_area_struct *vma,
				      unsigned long delta)
{
	if (IS_ENABLED(CONFIG_MM_SUBPAGE)) {
		const struct vm_page_offset pos = vm_page_offset_add(
			vma_page_offset_at(vma, vma->vm_start), delta);

		vma_add_pgoff(vma, pos.index - vma_start_pgoff(vma));
		vma_set_subpage_offset(vma, pos.offset);
	} else {
		vma_add_pgoff(vma, delta >> PAGE_SHIFT);
	}
}

static inline void vma_sub_byte_pgoff(struct vm_area_struct *vma,
				      unsigned long delta)
{
	if (IS_ENABLED(CONFIG_MM_SUBPAGE)) {
		const struct vm_page_offset pos = vm_page_offset_sub(
			vma_page_offset_at(vma, vma->vm_start), delta);

		vma_sub_pgoff(vma, vma_start_pgoff(vma) - pos.index);
		vma_set_subpage_offset(vma, pos.offset);
	} else {
		vma_sub_pgoff(vma, delta >> PAGE_SHIFT);
	}
}

static inline bool vma_can_sub_byte_pgoff(const struct vm_area_struct *vma,
					  unsigned long delta)
{
	if (IS_ENABLED(CONFIG_MM_SUBPAGE)) {
		const struct vm_page_offset pos = vm_page_offset_sub(
			vma_page_offset_at(vma, vma->vm_start), delta);

		return pos.index <= vma_start_pgoff(vma);
	}
	return (delta >> PAGE_SHIFT) <= vma_start_pgoff(vma);
}

static inline void vmg_set_pgoff_before(struct vma_merge_struct *vmg,
					const struct vm_area_struct *next,
					unsigned long len)
{
	if (IS_ENABLED(CONFIG_MM_SUBPAGE)) {
		const struct vm_page_offset pos = vm_page_offset_sub(
			vma_page_offset_at(next, next->vm_start), len);

		vmg->anon_pgoff = vma_start_anon_pgoff(next) -
			(vma_start_pgoff(next) - pos.index);
		vmg_set_page_offset(vmg, pos);
	} else {
		const pgoff_t pglen = len >> PAGE_SHIFT;

		vmg->pgoff = vma_start_pgoff(next) - pglen;
		vmg->anon_pgoff = vma_start_anon_pgoff(next) - pglen;
	}
}

static inline void desc_set_subpage_offset(struct vm_area_desc *desc,
					   unsigned int offset)
{
#ifdef CONFIG_MM_SUBPAGE
	desc->subpage_offset = offset;
#endif
}

static inline struct vm_page_offset desc_page_offset(const struct vm_area_desc *desc)
{
	return (struct vm_page_offset) {
		.index = desc->pgoff,
#ifdef CONFIG_MM_SUBPAGE
		.offset = desc->subpage_offset,
#endif
	};
}

static inline bool mm_subpage_offset_valid(const struct mm_struct *mm,
					   unsigned int offset)
{
	if (!IS_ENABLED(CONFIG_MM_SUBPAGE))
		return true;
	return offset < PAGE_SIZE && IS_ALIGNED(offset, mm_page_size(mm));
}

#endif /* _MM_USER_SUBPAGE_VMA_H */
