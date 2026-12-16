/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_APPLE_GL2_PPL_BATCH_H
#define __ASM_APPLE_GL2_PPL_BATCH_H

#include <linux/types.h>
#include <asm/pgtable.h>

#ifndef GL2_PPL_OP_WRITE_PTE_BATCH
#define GL2_PPL_OP_WRITE_PTE_BATCH		44ULL
#define GL2_PPL_BATCH_MAX			128U
#define GL2_PPL_BATCH_MODE_WRITE		0U
#define GL2_PPL_BATCH_MODE_MODIFY_PROT		1U
#define GL2_PPL_BATCH_MODE_CLEAR		2U
#endif

#ifndef GL2_PPL_BATCH_ENTRY_DEFINED
#define GL2_PPL_BATCH_ENTRY_DEFINED
struct gl2_ppl_pte_batch_entry {
	u64 entry_va;
	u64 new_val;
};
#endif

#ifdef CONFIG_ARM64_APPLE_GL2_PPL
struct gl2_ppl_pte_batch_entry *apple_gl2_ppl_batch_buf(void);
void apple_gl2_ppl_batch_modify_prot_submit(struct gl2_ppl_pte_batch_entry *buf,
					    u32 count);
void apple_gl2_ppl_batch_write_ptes(pte_t *ptep, pte_t pte, unsigned int nr);
pte_t apple_gl2_ppl_batch_clear_ptes(pte_t *ptep, unsigned int nr);
#endif

#endif /* __ASM_APPLE_GL2_PPL_BATCH_H */
