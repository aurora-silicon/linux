/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __ASM_APPLE_GL2_PPL_H
#define __ASM_APPLE_GL2_PPL_H

#ifndef __ASSEMBLER__

#include <linux/atomic.h>
#include <linux/jump_label.h>
#include <linux/types.h>

#if defined(CONFIG_ARM64_APPLE_GL2_PPL) && \
	!defined(__KVM_NVHE_HYPERVISOR__) && !defined(__DISABLE_EXPORTS)

struct ptdesc;

static __always_inline bool apple_gl2_ppl_on_stack(const void *p, unsigned long sz)
{
	unsigned long sp;

	asm("mov %0, sp" : "=r"(sp));
	return ((unsigned long)p ^ sp) < sz;
}

DECLARE_STATIC_KEY_FALSE(apple_gl2_ppl_active);
DECLARE_STATIC_KEY_FALSE(apple_gl2_gxf_locked);
DECLARE_STATIC_KEY_FALSE(apple_gl2_ppl_pt_promote_active);
DECLARE_STATIC_KEY_FALSE(apple_gl2_ppl_mmio_locked);
extern u32 apple_gl2_gxf_locked_flag;
extern atomic64_t apple_gl2_ppl_last_el2_esr;

void __apple_gl2_ppl_write_entry(u64 *entryp, u64 val, u32 level);
u64 __apple_gl2_ppl_cmpxchg_entry(u64 *entryp, u64 old_val, u64 new_val);
u64 __apple_gl2_ppl_xchg_entry(u64 *entryp, u64 new_val);
void apple_gl2_ppl_write_s2_pte(u64 *entryp, u64 val, u32 level);
u64 apple_gl2_ppl_cmpxchg_s2_pte(u64 *entryp, u64 old_val, u64 new_val, u32 level);
void apple_gl2_ppl_s2_pt_promote(void *table, size_t size);
void apple_gl2_ppl_s2_pt_demote(void *table, size_t size, u32 level);

void apple_gl2_ppl_set_ttbr0(u64 val);
void apple_gl2_ppl_set_tcr(u64 clear_mask, u64 set_val);
void apple_gl2_ppl_set_sctlr(u64 clear_mask, u64 set_val);
void apple_gl2_ppl_write_hcr(u64 val);
void apple_gl2_ppl_load_stage2(u64 vtcr, u64 vttbr);
void apple_gl2_ppl_write_hcrx(u64 val);
void apple_gl2_ppl_switch_mm(u64 reserved_ttbr0, u64 new_ttbr0, u64 tg0_or_keep);
void apple_gl2_ppl_pt_promote_alloc(void *table, u32 pt_type);
void apple_gl2_ppl_maybe_demote_ptdesc(struct ptdesc *pt);
void apple_gl2_ppl_maybe_demote_va(void *table);

static __always_inline bool apple_gl2_ppl_hooks_enabled(void)
{
	return static_branch_unlikely(&apple_gl2_ppl_active);
}

static __always_inline bool apple_gl2_gxf_lock_active(void)
{
	return static_branch_unlikely(&apple_gl2_gxf_locked);
}

static __always_inline bool apple_gl2_ppl_pt_promote_enabled(void)
{
	return static_branch_unlikely(&apple_gl2_ppl_pt_promote_active);
}

static __always_inline bool apple_gl2_ppl_mmio_lock_active(void)
{
	return static_branch_unlikely(&apple_gl2_ppl_mmio_locked);
}

int apple_gl2_ppl_init(void);
void apple_gl2_ppl_cpu_rearm(void);
int apple_gl2_ppl_pt_promote(unsigned long linear_va, u32 pt_type);
int apple_gl2_ppl_pt_demote(unsigned long linear_va);
int apple_gl2_ppl_register_mmio(phys_addr_t base, size_t size,
				u32 kind, u32 flags);
ssize_t apple_gl2_ppl_selftest_show(char *buf);
ssize_t apple_gl2_ppl_selftest_store(const char *buf, size_t count);

#else

struct ptdesc;

static __always_inline bool apple_gl2_ppl_on_stack(const void *p, unsigned long sz)
{
	return false;
}
static __always_inline bool apple_gl2_ppl_hooks_enabled(void) { return false; }
static __always_inline bool apple_gl2_gxf_lock_active(void) { return false; }
static __always_inline bool apple_gl2_ppl_pt_promote_enabled(void) { return false; }
static __always_inline bool apple_gl2_ppl_mmio_lock_active(void) { return false; }
static inline void __apple_gl2_ppl_write_entry(u64 *entryp, u64 val, u32 level) {}
static inline u64 __apple_gl2_ppl_cmpxchg_entry(u64 *entryp, u64 old_val, u64 new_val)
{
	return old_val;
}
static inline u64 __apple_gl2_ppl_xchg_entry(u64 *entryp, u64 new_val) { return 0; }
static inline void apple_gl2_ppl_write_s2_pte(u64 *entryp, u64 val, u32 level) {}
static inline u64 apple_gl2_ppl_cmpxchg_s2_pte(u64 *entryp, u64 old_val,
					       u64 new_val, u32 level)
{
	return old_val;
}
static inline void apple_gl2_ppl_s2_pt_promote(void *table, size_t size) {}
static inline void apple_gl2_ppl_s2_pt_demote(void *table, size_t size, u32 level) {}
static inline void apple_gl2_ppl_set_ttbr0(u64 val) {}
static inline void apple_gl2_ppl_set_tcr(u64 clear_mask, u64 set_val) {}
static inline void apple_gl2_ppl_set_sctlr(u64 clear_mask, u64 set_val) {}
static inline void apple_gl2_ppl_write_hcr(u64 val) {}
static inline void apple_gl2_ppl_load_stage2(u64 vtcr, u64 vttbr) {}
static inline void apple_gl2_ppl_write_hcrx(u64 val) {}
static inline void apple_gl2_ppl_switch_mm(u64 reserved_ttbr0, u64 new_ttbr0,
					   u64 tg0_or_keep) {}
static inline void apple_gl2_ppl_pt_promote_alloc(void *table, u32 pt_type) {}
static inline void apple_gl2_ppl_maybe_demote_ptdesc(struct ptdesc *pt) {}
static inline void apple_gl2_ppl_maybe_demote_va(void *table) {}
static inline int apple_gl2_ppl_init(void) { return 0; }
static inline void apple_gl2_ppl_cpu_rearm(void) {}
static inline int apple_gl2_ppl_pt_promote(unsigned long linear_va, u32 pt_type)
{
	return -ENODEV;
}
static inline int apple_gl2_ppl_pt_demote(unsigned long linear_va) { return -ENODEV; }
static inline int apple_gl2_ppl_register_mmio(phys_addr_t base, size_t size,
					      u32 kind, u32 flags)
{
	return -ENODEV;
}
static inline ssize_t apple_gl2_ppl_selftest_show(char *buf) { return -ENODEV; }
static inline ssize_t apple_gl2_ppl_selftest_store(const char *buf, size_t count)
{
	return -ENODEV;
}

#endif /* CONFIG_ARM64_APPLE_GL2_PPL && !__KVM_NVHE_HYPERVISOR__ && !__DISABLE_EXPORTS */
#endif /* !__ASSEMBLER__ */
#endif /* __ASM_APPLE_GL2_PPL_H */
