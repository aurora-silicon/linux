/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Prototypes for the C macro bridge in shim_mem.c. Nothing here is exported.
 * The Rust side declares these functions itself, in shim/mem.rs.
 */
#ifndef DRM_AURORA_SHIM_INTERNAL_H
#define DRM_AURORA_SHIM_INTERNAL_H

#include <linux/types.h>

struct mm_struct;
struct page;

/* shim_mem.c: minimal arch/config C-macro bridge for shim/mem.rs */
void *aurora_page_address(struct page *page);
struct page *aurora_virt_to_page(const void *cpu);
u64 aurora_virt_to_phys(const void *cpu);
void *aurora_vmap_pages(struct page **pages, unsigned int nr_pages, bool wc);
bool aurora_page_is_file_lru(struct page *page);
#ifdef CONFIG_MM_SUBPAGE
unsigned long aurora_mm_page_size(const struct mm_struct *mm);
#endif
void aurora_memcg_put(void *memcg);
void *aurora_memcg_enter(void *memcg);
void aurora_memcg_leave(void *old);
void *aurora_memcg_active(void);

#endif /* DRM_AURORA_SHIM_INTERNAL_H */
