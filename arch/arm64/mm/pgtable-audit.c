// SPDX-License-Identifier: GPL-2.0-only
/*
 * Arm64 page-table write hooks audit backend.
 *
 * When enabled (arm64_pgtable_audit=on), tracks page-table page ownership and
 * hardware translation level in a per-PFN metadata table and verifies every
 * hooked entry update against those invariants without altering behaviour.
 */

#define pr_fmt(fmt) "arm64_pgtable_audit: " fmt

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/debugfs.h>
#include <linux/efi.h>
#include <linux/hash.h>
#include <linux/init.h>
#include <linux/kasan.h>
#include <linux/math64.h>
#include <linux/memblock.h>
#include <linux/mm.h>
#include <linux/huge_mm.h>
#include <linux/hugetlb.h>
#include <linux/mmu_context.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/pgalloc.h>
#include <linux/pgtable.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/sched/task_stack.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#include <asm/kernel-pgtable.h>
#include <asm/mmu.h>
#include <asm/pgtable-hooks.h>
#include <asm/sections.h>

/*
 * Per-PFN packed state stored in a 2-level chunked atomic_t table:
 *   bits [2:0]  : tag (0 = unmarked, level + 2 for levels -1..3 -> 1..5)
 *   bits [31:3] : active reference count (handles multiple PGDs per slab page)
 */
#define AUDIT_TAG_MASK		0x7U
#define AUDIT_REFS_SHIFT	3
#define AUDIT_CHUNK_SHIFT	13
#define AUDIT_CHUNK_PFNS	BIT(AUDIT_CHUNK_SHIFT)
#define AUDIT_CHUNK_MASK	(AUDIT_CHUNK_PFNS - 1)

static bool audit_requested __initdata;
static bool audit_selftest_requested __initdata;
static bool audit_active __ro_after_init __maybe_unused;
static bool audit_checking;

static unsigned long audit_base_pfn __ro_after_init;
static unsigned long audit_end_pfn __ro_after_init;
static unsigned long audit_nr_chunks __ro_after_init;
static atomic_t **audit_chunks __ro_after_init;

struct pgtable_audit_cpu_stats {
	u64 writes;
	u64 xchgs;
	u64 cmpxchgs;
	u64 write_ranges;
	u64 write_range_entries;
	u64 clear_ranges;
	u64 clear_range_entries;
	u64 wrprotect_ranges;
	u64 wrprotect_range_entries;
	u64 modify_prot_starts;
	u64 modify_prot_start_entries;
	u64 modify_prot_commits;
	u64 modify_prot_commit_entries;
	u64 write_batches;
	u64 write_batch_entries;
	u64 write_batch_writes;
	u64 write_batch_preserve_ad;
	u64 write_batch_preserve_a;
	u64 write_batch_wrprotects;
	u64 clear_batches;
	u64 clear_batch_entries;
	u64 acquires;
	u64 releases;
};

static DEFINE_PER_CPU(struct pgtable_audit_cpu_stats, audit_cpu_stats);

enum audit_op_kind {
	AUDIT_OP_WRITE = 0,
	AUDIT_OP_XCHG,
	AUDIT_OP_CMPXCHG,
	AUDIT_OP_WRITE_RANGE,
	AUDIT_OP_CLEAR_RANGE,
	AUDIT_OP_WRPROTECT_RANGE,
	AUDIT_OP_MODPROT_START,
	AUDIT_OP_MODPROT_COMMIT,
	AUDIT_OP_WRITE_BATCH,
	AUDIT_OP_CLEAR_BATCH,
	AUDIT_OP_ACQUIRE,
	AUDIT_OP_RELEASE,
};

static const char * const audit_op_names[] = {
	[AUDIT_OP_WRITE]		= "write",
	[AUDIT_OP_XCHG]			= "xchg",
	[AUDIT_OP_CMPXCHG]		= "cmpxchg",
	[AUDIT_OP_WRITE_RANGE]		= "write_range",
	[AUDIT_OP_CLEAR_RANGE]		= "clear_range",
	[AUDIT_OP_WRPROTECT_RANGE]	= "wrprotect_range",
	[AUDIT_OP_MODPROT_START]	= "modprot_start",
	[AUDIT_OP_MODPROT_COMMIT]	= "modprot_commit",
	[AUDIT_OP_WRITE_BATCH]		= "write_batch",
	[AUDIT_OP_CLEAR_BATCH]		= "clear_batch",
	[AUDIT_OP_ACQUIRE]		= "acquire",
	[AUDIT_OP_RELEASE]		= "release",
};

#define AUDIT_CALLER_BITS	9
#define AUDIT_CALLER_SLOTS	BIT(AUDIT_CALLER_BITS)
#define AUDIT_CALLER_MASK	(AUDIT_CALLER_SLOTS - 1)
#define AUDIT_CALLER_PROBE_MAX	32

struct audit_caller_slot {
	atomic_t state;		/* 0 = empty, 1 = claiming, 2 = ready */
	u8 op;
	unsigned long caller;
	atomic64_t calls;
	atomic64_t entries;
};

static struct audit_caller_slot audit_callers[AUDIT_CALLER_SLOTS];
static atomic64_t audit_caller_overflows;

#define AUDIT_VIOL_CALLER_BITS		7
#define AUDIT_VIOL_CALLER_SLOTS		BIT(AUDIT_VIOL_CALLER_BITS)
#define AUDIT_VIOL_CALLER_MASK		(AUDIT_VIOL_CALLER_SLOTS - 1)
#define AUDIT_VIOL_CALLER_PROBE_MAX	32

struct audit_viol_caller_slot {
	atomic_t state;		/* 0 = empty, 1 = claiming, 2 = ready */
	bool on_stack;
	const char *kind;
	unsigned long caller;
	atomic64_t count;
};

static struct audit_viol_caller_slot audit_viol_callers[AUDIT_VIOL_CALLER_SLOTS];
static atomic64_t audit_viol_caller_overflows;

struct audit_first_violation {
	const char *kind;
	bool on_stack;
	int level;
	int page_level;
	unsigned long slot_va;
	phys_addr_t slot_pa;
	unsigned long target_pfn;
	ptval_t val;
	unsigned long caller;
};

static atomic_t audit_first_viol_claimed;
static bool audit_first_viol_ready;
static struct audit_first_violation audit_first_viol;

static atomic64_t audit_boot_marked_pages;
static atomic64_t audit_violations;
static atomic64_t audit_non_table_slot;
static atomic64_t audit_non_table_stack_slot;
static atomic64_t audit_unmarked_slot;
static atomic64_t audit_wrong_slot_level;
static atomic64_t audit_bad_slot_pa;
static atomic64_t audit_bad_level;
static atomic64_t audit_unmarked_target;
static atomic64_t audit_wrong_target_level;
static atomic64_t audit_bad_acquire;
static atomic64_t audit_bad_release;
static atomic64_t audit_bad_table_attrs;
static atomic64_t audit_bad_cont_bit;
static atomic64_t audit_bad_block_level;
static atomic64_t audit_bad_nonzero_alloc;
static atomic64_t audit_bad_shared_pgd;
static atomic64_t audit_bad_bbm_cont;

#define audit_warn_once(defer, fmt, ...)				\
do {									\
	if (defer)							\
		printk_deferred_once(KERN_WARNING pr_fmt(fmt),		\
				     ##__VA_ARGS__);			\
	else								\
		WARN_ONCE(1, fmt, ##__VA_ARGS__);			\
} while (0)

static void audit_record_viol_caller(unsigned long caller, const char *kind,
				     bool on_stack)
{
	u32 idx = hash_64(caller ^ ((u64)(unsigned long)kind >> 3) ^ on_stack,
			  AUDIT_VIOL_CALLER_BITS);
	unsigned int step;

	for (step = 0; step < AUDIT_VIOL_CALLER_PROBE_MAX; step++) {
		struct audit_viol_caller_slot *s =
			&audit_viol_callers[(idx + step) & AUDIT_VIOL_CALLER_MASK];
		int st = atomic_read_acquire(&s->state);

		if (st == 2) {
			if (s->caller == caller && s->kind == kind &&
			    s->on_stack == on_stack) {
				atomic64_inc(&s->count);
				return;
			}
			continue;
		}

		if (st == 0 && atomic_cmpxchg(&s->state, 0, 1) == 0) {
			s->caller = caller;
			s->kind = kind;
			s->on_stack = on_stack;
			atomic64_set(&s->count, 1);
			atomic_set_release(&s->state, 2);
			return;
		}
	}

	atomic64_inc(&audit_viol_caller_overflows);
}

static void audit_record_violation_ext(atomic64_t *counter, const char *kind,
				       int level, int page_level,
				       const void *slot, phys_addr_t slot_pa,
				       unsigned long target_pfn, ptval_t val,
				       unsigned long caller, bool on_stack)
{
	atomic64_inc(counter);
	atomic64_inc(&audit_violations);

	if (counter == &audit_non_table_slot ||
	    counter == &audit_unmarked_slot ||
	    counter == &audit_bad_slot_pa)
		audit_record_viol_caller(caller, kind, on_stack);

	if (likely(atomic_read(&audit_first_viol_claimed)))
		return;

	if (atomic_cmpxchg(&audit_first_viol_claimed, 0, 1) == 0) {
		audit_first_viol.kind = kind;
		audit_first_viol.on_stack = on_stack;
		audit_first_viol.level = level;
		audit_first_viol.page_level = page_level;
		audit_first_viol.slot_va = (unsigned long)slot;
		audit_first_viol.slot_pa = slot_pa;
		audit_first_viol.target_pfn = target_pfn;
		audit_first_viol.val = val;
		audit_first_viol.caller = caller;
		/* Pairs with smp_load_acquire() in audit_summary_show(). */
		smp_store_release(&audit_first_viol_ready, true);
	}
}

static void audit_record_violation(atomic64_t *counter, const char *kind,
				   int level, int page_level,
				   const void *slot, phys_addr_t slot_pa,
				   unsigned long target_pfn, ptval_t val,
				   unsigned long caller)
{
	audit_record_violation_ext(counter, kind, level, page_level, slot,
				   slot_pa, target_pfn, val, caller, false);
}

static void audit_record_caller(unsigned long caller, enum audit_op_kind op,
				unsigned int nr)
{
	u32 idx = hash_64(caller ^ ((u64)op << 48), AUDIT_CALLER_BITS);
	unsigned int step;

	for (step = 0; step < AUDIT_CALLER_PROBE_MAX; step++) {
		struct audit_caller_slot *s =
			&audit_callers[(idx + step) & AUDIT_CALLER_MASK];
		int st = atomic_read_acquire(&s->state);

		if (st == 2) {
			if (s->caller == caller && s->op == op) {
				atomic64_inc(&s->calls);
				atomic64_add(nr, &s->entries);
				return;
			}
			continue;
		}

		if (st == 0 && atomic_cmpxchg(&s->state, 0, 1) == 0) {
			s->caller = caller;
			s->op = op;
			atomic64_set(&s->calls, 1);
			atomic64_set(&s->entries, nr);
			atomic_set_release(&s->state, 2);
			return;
		}
	}

	atomic64_inc(&audit_caller_overflows);
}

/**
 * arm64_pgtable_audit_request() - Request activation of the audit backend.
 *
 * Called from early boot parameter handlers before postcore_initcall().
 */
void __init arm64_pgtable_audit_request(void)
{
	audit_requested = true;
}

/**
 * arm64_pgtable_audit_request_selftest() - Request boot-time audit self-test.
 *
 * Enables the audit backend and schedules the late_initcall_sync() in-kernel
 * page-table exercise.
 */
void __init arm64_pgtable_audit_request_selftest(void)
{
	audit_requested = true;
	audit_selftest_requested = true;
}

static int __init early_pgtable_audit_selftest(char *arg)
{
	bool enable;
	int ret;

	if (!arg) {
		arm64_pgtable_audit_request_selftest();
		return 0;
	}

	ret = kstrtobool(arg, &enable);
	if (ret) {
		pr_warn("invalid arm64_pgtable_audit_selftest value '%s'\n",
			arg);
		return ret;
	}

	if (enable)
		arm64_pgtable_audit_request_selftest();
	return 0;
}
early_param("arm64_pgtable_audit_selftest", early_pgtable_audit_selftest);

static int __init early_pgtable_audit(char *arg)
{
	bool enable;
	int ret;

	if (!arg) {
		audit_requested = true;
		return 0;
	}

	ret = kstrtobool(arg, &enable);
	if (ret) {
		pr_warn("invalid arm64_pgtable_audit value '%s'\n", arg);
		return ret;
	}

	audit_requested = enable;
	return 0;
}
early_param("arm64_pgtable_audit", early_pgtable_audit);

static inline bool audit_level_valid(int level)
{
	return level >= ARM64_PGTABLE_LEVEL_LM1 &&
	       level <= ARM64_PGTABLE_LEVEL_L3;
}

static inline u32 audit_level_to_tag(int level)
{
	return (u32)(level + 2);
}

static inline int audit_tag_to_level(u32 tag)
{
	return (int)tag - 2;
}

static inline u32 audit_pack(u32 tag, u32 refs)
{
	return (refs << AUDIT_REFS_SHIFT) | (tag & AUDIT_TAG_MASK);
}

static inline u32 audit_entry_tag(u32 entry)
{
	return entry & AUDIT_TAG_MASK;
}

static inline u32 audit_entry_refs(u32 entry)
{
	return entry >> AUDIT_REFS_SHIFT;
}

static inline atomic_t *audit_pfn_slot(unsigned long pfn)
{
	unsigned long rel, idx;
	atomic_t *chunk;

	if (unlikely(pfn < audit_base_pfn || pfn >= audit_end_pfn))
		return NULL;

	rel = pfn - audit_base_pfn;
	idx = rel >> AUDIT_CHUNK_SHIFT;
	chunk = READ_ONCE(audit_chunks[idx]);
	if (unlikely(!chunk))
		return NULL;

	return &chunk[rel & AUDIT_CHUNK_MASK];
}

static inline u32 audit_get_tag(unsigned long pfn)
{
	atomic_t *slot = audit_pfn_slot(pfn);

	if (unlikely(!slot))
		return 0;

	return audit_entry_tag((u32)atomic_read(slot));
}

static inline bool audit_pfn_is_slab(unsigned long pfn)
{
	if (!pfn_valid(pfn))
		return false;

	return folio_test_slab(page_folio(pfn_to_page(pfn)));
}

static inline void *audit_phys_to_virt(phys_addr_t pa)
{
	if (pa >= __pa_symbol(_text) && pa < __pa_symbol(_end))
		return (void *)__phys_to_kimg(pa);

	return __va(pa);
}

static phys_addr_t audit_virt_to_phys(const void *ptr)
{
	unsigned long addr = (unsigned long)kasan_reset_tag(ptr);
	pgd_t *pgdp, pgd;
	p4d_t *p4dp, p4d;
	pud_t *pudp, pud;
	pmd_t *pmdp, pmd;
	pte_t *ptep, pte;

	if (__is_lm_address(addr))
		return __lm_to_phys(addr);

	if (addr >= (unsigned long)_text && addr < (unsigned long)_end)
		return __pa_symbol(addr);

	/*
	 * Fixmap (FIX_PGD..FIX_PTE) or vmalloc-mapped slot: walk swapper_pg_dir
	 * locklessly, resolving kernel-image tables via __phys_to_kimg() so
	 * this remains safe after mark_rodata_ro() unmaps the linear alias of
	 * .bss (including bm_pud/bm_pmd/bm_pte).
	 */
	pgdp = pgd_offset_k(addr);
	pgd = READ_ONCE(*pgdp);
	if (pgd_none(pgd) || pgd_bad(pgd))
		return INVALID_PHYS_ADDR;

#if CONFIG_PGTABLE_LEVELS > 4
	if (pgtable_l5_enabled())
		p4dp = (p4d_t *)audit_phys_to_virt(pgd_page_paddr(pgd)) +
			p4d_index(addr);
	else
		p4dp = pgd_to_folded_p4d(pgdp, addr);
#else
	p4dp = p4d_offset(pgdp, addr);
#endif
	p4d = READ_ONCE(*p4dp);
	if (p4d_none(p4d) || p4d_bad(p4d))
		return INVALID_PHYS_ADDR;

#if CONFIG_PGTABLE_LEVELS > 3
	if (pgtable_l4_enabled())
		pudp = (pud_t *)audit_phys_to_virt(p4d_page_paddr(p4d)) +
			pud_index(addr);
	else
		pudp = p4d_to_folded_pud(p4dp, addr);
#else
	pudp = pud_offset(p4dp, addr);
#endif
	pud = READ_ONCE(*pudp);
	if (pud_none(pud))
		return INVALID_PHYS_ADDR;
	if (pud_leaf(pud))
		return __pud_to_phys(pud) + (addr & ~PUD_MASK);
	if (pud_bad(pud))
		return INVALID_PHYS_ADDR;

#if CONFIG_PGTABLE_LEVELS > 2
	pmdp = (pmd_t *)audit_phys_to_virt(pud_page_paddr(pud)) +
		pmd_index(addr);
#else
	pmdp = pmd_offset(pudp, addr);
#endif
	pmd = READ_ONCE(*pmdp);
	if (pmd_none(pmd))
		return INVALID_PHYS_ADDR;
	if (pmd_leaf(pmd))
		return __pmd_to_phys(pmd) + (addr & ~PMD_MASK);
	if (pmd_bad(pmd))
		return INVALID_PHYS_ADDR;

	ptep = (pte_t *)audit_phys_to_virt(pmd_page_paddr(pmd)) +
		pte_index(addr);
	pte = READ_ONCE(*ptep);
	if (!pte_valid(pte))
		return INVALID_PHYS_ADDR;

	return __pte_to_phys(pte) + (addr & ~PAGE_MASK);
}

static void audit_mark_pfn(unsigned long pfn, int level, bool boot_walk,
			   unsigned long caller)
{
	atomic_t *slot;
	u32 want_tag, old, next;
	bool is_slab;

	if (unlikely(!audit_level_valid(level))) {
		audit_record_violation(&audit_bad_level, "bad_level", level,
				       -2, NULL, PFN_PHYS(pfn), 0, 0, caller);
		WARN_ONCE(1, "invalid level %d on acquire pfn=%#lx caller=%pS\n",
			  level, pfn, (void *)caller);
		return;
	}

	slot = audit_pfn_slot(pfn);
	if (unlikely(!slot)) {
		audit_record_violation(&audit_bad_acquire, "bad_acquire", level,
				       -2, NULL, PFN_PHYS(pfn), 0, 0, caller);
		WARN_ONCE(1, "out-of-range acquire pfn=%#lx level=%d caller=%pS\n",
			  pfn, level, (void *)caller);
		return;
	}

	want_tag = audit_level_to_tag(level);
	is_slab = audit_pfn_is_slab(pfn);
	old = (u32)atomic_read(slot);

	for (;;) {
		u32 cur_tag = audit_entry_tag(old);
		u32 cur_refs = audit_entry_refs(old);

		if (cur_tag == 0) {
			next = audit_pack(want_tag, 1);
		} else if (cur_tag == want_tag) {
			if (is_slab)
				next = audit_pack(want_tag, cur_refs + 1);
			else if (boot_walk)
				return;
			if (!is_slab) {
				audit_record_violation(&audit_bad_acquire,
						       "bad_acquire", level,
						       audit_tag_to_level(cur_tag),
						       NULL, PFN_PHYS(pfn), 0,
						       0, caller);
				WARN_ONCE(1,
					  "duplicate acquire pfn=%#lx level=%d caller=%pS\n",
					  pfn, level, (void *)caller);
				next = audit_pack(want_tag, 1);
			}
		} else {
			if (!boot_walk) {
				audit_record_violation(&audit_bad_acquire,
						       "bad_acquire", level,
						       audit_tag_to_level(cur_tag),
						       NULL, PFN_PHYS(pfn), 0,
						       0, caller);
				WARN_ONCE(1,
					  "acquire level mismatch pfn=%#lx had=%d new=%d caller=%pS\n",
					  pfn, audit_tag_to_level(cur_tag),
					  level, (void *)caller);
			}
			next = audit_pack(want_tag, 1);
		}

		if (atomic_try_cmpxchg(slot, (int *)&old, (int)next)) {
			if (boot_walk && cur_tag == 0)
				atomic64_inc(&audit_boot_marked_pages);
			return;
		}
	}
}

static void audit_unmark_pfn(unsigned long pfn, bool allow_unmarked,
			     unsigned long caller)
{
	atomic_t *slot = audit_pfn_slot(pfn);
	u32 old, next;

	if (unlikely(!slot)) {
		if (!allow_unmarked) {
			audit_record_violation(&audit_bad_release,
					       "bad_release", -2, -2, NULL,
					       PFN_PHYS(pfn), 0, 0, caller);
			WARN_ONCE(1,
				  "out-of-range release pfn=%#lx caller=%pS\n",
				  pfn, (void *)caller);
		}
		return;
	}

	old = (u32)atomic_read(slot);
	for (;;) {
		u32 cur_tag = audit_entry_tag(old);
		u32 cur_refs = audit_entry_refs(old);

		if (cur_tag == 0) {
			if (!allow_unmarked && READ_ONCE(audit_checking)) {
				audit_record_violation(&audit_bad_release,
						       "bad_release", -2, -2,
						       NULL, PFN_PHYS(pfn), 0,
						       0, caller);
				WARN_ONCE(1,
					  "release of unmarked pfn=%#lx caller=%pS\n",
					  pfn, (void *)caller);
			}
			return;
		}

		if (cur_refs > 1)
			next = audit_pack(cur_tag, cur_refs - 1);
		else
			next = 0;

		if (atomic_try_cmpxchg(slot, (int *)&old, (int)next))
			return;
	}
}

static inline bool audit_same_oa(ptval_t old_val, ptval_t new_val)
{
	if (__pte_to_phys(__pte(old_val)) != __pte_to_phys(__pte(new_val)))
		return false;
	if (IS_ENABLED(CONFIG_ARM64_USER4K_EXPERIMENTAL) &&
	    ((old_val ^ new_val) & ARM64_USER4K_TABLE_ADDR_MASK))
		return false;
	return true;
}

static inline bool audit_leaf_valid(ptval_t val, int level)
{
	if (level == ARM64_PGTABLE_LEVEL_L3)
		return (val & PTE_TYPE_MASK) == PTE_TYPE_PAGE;
	if (level < ARM64_PGTABLE_LEVEL_L3)
		return (val & PTE_TYPE_MASK) == PMD_TYPE_SECT;
	return false;
}

static void audit_check_bbm_cont(ptval_t *slot, ptval_t old_val,
				 ptval_t new_val, int level,
				 unsigned long caller, bool defer_warn)
{
	phys_addr_t slot_pa;
	int page_level = -2;

	if (unlikely(!READ_ONCE(audit_checking)))
		return;

	if (!audit_leaf_valid(old_val, level) ||
	    !audit_leaf_valid(new_val, level))
		return;

	if (likely(!((old_val ^ new_val) & PTE_CONT)))
		return;

	if (!audit_same_oa(old_val, new_val))
		return;

	/*
	 * Kernel linear-map leaf splitting (split_contpte / split_contpmd)
	 * intentionally clears PTE_CONT on live kernel entries without BBM
	 * when the CPU supports FEAT_BBM level 2/3.
	 */
	if (system_supports_bbml3() &&
	    pte_valid_not_user(__pte(old_val)) &&
	    (old_val & PTE_CONT) && !(new_val & PTE_CONT))
		return;

	slot_pa = audit_virt_to_phys(slot);
	if (slot_pa != INVALID_PHYS_ADDR) {
		u32 tag = audit_get_tag(PHYS_PFN(slot_pa));

		if (tag)
			page_level = audit_tag_to_level(tag);
	}

	audit_record_violation(&audit_bad_bbm_cont, "bad_bbm_cont", level,
			       page_level, slot, slot_pa, 0, new_val, caller);
	audit_warn_once(defer_warn,
			"PTE_CONT changed on valid entry level=%d old=%#llx new=%#llx caller=%pS\n",
			level, (u64)old_val, (u64)new_val, (void *)caller);
}

static void audit_check_write(ptval_t *slot, ptval_t val, int level,
			      unsigned long caller, bool defer_warn)
{
	phys_addr_t slot_pa;
	unsigned long slot_pfn;
	u32 slot_tag, want_tag;

	if (unlikely(!READ_ONCE(audit_checking)))
		return;

	if (unlikely(!audit_level_valid(level))) {
		audit_record_violation(&audit_bad_level, "bad_level", level, -2,
				       slot, INVALID_PHYS_ADDR, 0, val, caller);
		audit_warn_once(defer_warn,
				"invalid write level=%d slot=%p val=%#llx caller=%pS\n",
				level, slot, (u64)val, (void *)caller);
		return;
	}

	slot_pa = audit_virt_to_phys(slot);
	if (unlikely(slot_pa == INVALID_PHYS_ADDR)) {
		bool on_stack = object_is_on_stack(slot);

		audit_record_violation_ext(&audit_bad_slot_pa, "bad_slot_pa",
					   level, -2, slot, INVALID_PHYS_ADDR,
					   0, val, caller, on_stack);
		audit_warn_once(defer_warn,
				"unresolvable slot=%p (on_stack=%d) level=%d val=%#llx caller=%pS\n",
				slot, on_stack, level, (u64)val,
				(void *)caller);
		return;
	}

	slot_pfn = PHYS_PFN(slot_pa);
	slot_tag = audit_get_tag(slot_pfn);
	want_tag = audit_level_to_tag(level);

	if (unlikely(slot_tag == 0)) {
		bool on_stack = object_is_on_stack(slot);

		if (on_stack || is_vmalloc_addr(slot)) {
			if (on_stack)
				atomic64_inc(&audit_non_table_stack_slot);
			audit_record_violation_ext(&audit_non_table_slot,
						   "non_table_slot", level, -2,
						   slot, slot_pa, 0, val,
						   caller, on_stack);
			audit_warn_once(defer_warn,
					"write to non-table slot=%p (on_stack=%d) pfn=%#lx level=%d val=%#llx caller=%pS\n",
					slot, on_stack, slot_pfn, level,
					(u64)val, (void *)caller);
		} else {
			audit_record_violation_ext(&audit_unmarked_slot,
						   "unmarked_slot", level, -2,
						   slot, slot_pa, 0, val,
						   caller, false);
			audit_warn_once(defer_warn,
					"write to unmarked page pfn=%#lx level=%d val=%#llx caller=%pS\n",
					slot_pfn, level, (u64)val,
					(void *)caller);
		}
	} else if (unlikely(slot_tag != want_tag)) {
		audit_record_violation(&audit_wrong_slot_level,
				       "wrong_slot_level", level,
				       audit_tag_to_level(slot_tag), slot,
				       slot_pa, 0, val, caller);
		audit_warn_once(defer_warn,
				"slot level mismatch pfn=%#lx page_level=%d write_level=%d val=%#llx caller=%pS\n",
				slot_pfn, audit_tag_to_level(slot_tag), level,
				(u64)val, (void *)caller);
	}

	if (level < ARM64_PGTABLE_LEVEL_L3 &&
	    (val & PTE_TYPE_MASK) == PMD_TYPE_TABLE) {
		phys_addr_t target_pa = __pte_to_phys(__pte(val));
		unsigned long target_pfn = PHYS_PFN(target_pa);
		u32 target_tag = audit_get_tag(target_pfn);
		u32 want_child_tag = audit_level_to_tag(level + 1);

		if (unlikely(target_tag == 0)) {
			audit_record_violation(&audit_unmarked_target,
					       "unmarked_target", level, -2,
					       slot, slot_pa, target_pfn, val,
					       caller);
			audit_warn_once(defer_warn,
					"table entry at level=%d points to unmarked pfn=%#lx val=%#llx caller=%pS\n",
					level, target_pfn, (u64)val,
					(void *)caller);
		} else if (unlikely(target_tag != want_child_tag)) {
			audit_record_violation(&audit_wrong_target_level,
					       "wrong_target_level", level,
					       audit_tag_to_level(target_tag),
					       slot, slot_pa, target_pfn, val,
					       caller);
			audit_warn_once(defer_warn,
					"table entry at level=%d points to pfn=%#lx level=%d expected=%d caller=%pS\n",
					level, target_pfn,
					audit_tag_to_level(target_tag),
					level + 1, (void *)caller);
		}

		if (arm64_pgtable_no_table_attrs() &&
		    unlikely(val & ARM64_PGTABLE_TABLE_ATTR_MASK)) {
			audit_record_violation(&audit_bad_table_attrs,
					       "bad_table_attrs", level,
					       slot_tag ? audit_tag_to_level(slot_tag) : -2,
					       slot, slot_pa, target_pfn, val,
					       caller);
			audit_warn_once(defer_warn,
					"table entry at level=%d sets attrs [63:59] val=%#llx caller=%pS\n",
					level, (u64)val, (void *)caller);
		}
	} else if (level < ARM64_PGTABLE_LEVEL_L3 &&
		   (val & PTE_TYPE_MASK) == PMD_TYPE_SECT) {
		if ((level <= ARM64_PGTABLE_LEVEL_L1 &&
		     arm64_pgtable_no_pud_block()) ||
		    (level == ARM64_PGTABLE_LEVEL_L2 &&
		     arm64_pgtable_no_pmd_block())) {
			audit_record_violation(&audit_bad_block_level,
					       "bad_block_level", level,
					       slot_tag ? audit_tag_to_level(slot_tag) : -2,
					       slot, slot_pa, 0, val, caller);
			audit_warn_once(defer_warn,
					"disallowed block entry at level=%d val=%#llx caller=%pS\n",
					level, (u64)val, (void *)caller);
		}
		if (arm64_pgtable_no_cont_bit() && unlikely(val & PTE_CONT)) {
			audit_record_violation(&audit_bad_cont_bit,
					       "bad_cont_bit", level,
					       slot_tag ? audit_tag_to_level(slot_tag) : -2,
					       slot, slot_pa, 0, val, caller);
			audit_warn_once(defer_warn,
					"disallowed PTE_CONT on block at level=%d val=%#llx caller=%pS\n",
					level, (u64)val, (void *)caller);
		}
	} else if (level == ARM64_PGTABLE_LEVEL_L3 &&
		   (val & PTE_TYPE_MASK) == PTE_TYPE_PAGE) {
		if (arm64_pgtable_no_cont_bit() && unlikely(val & PTE_CONT)) {
			audit_record_violation(&audit_bad_cont_bit,
					       "bad_cont_bit", level,
					       slot_tag ? audit_tag_to_level(slot_tag) : -2,
					       slot, slot_pa, 0, val, caller);
			audit_warn_once(defer_warn,
					"disallowed PTE_CONT on leaf pte val=%#llx caller=%pS\n",
					(u64)val, (void *)caller);
		}
	}
}

static void audit_write(ptval_t *slot, ptval_t val, int level,
			unsigned long caller)
{
	ptval_t old_val = READ_ONCE(*slot);

	this_cpu_inc(audit_cpu_stats.writes);
	audit_record_caller(caller, AUDIT_OP_WRITE, 1);
	audit_check_bbm_cont(slot, old_val, val, level, caller, false);
	audit_check_write(slot, val, level, caller, false);
	WRITE_ONCE(*slot, val);
}

static ptval_t audit_xchg(ptval_t *slot, ptval_t val, int level,
			  unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.xchgs);
	audit_record_caller(caller, AUDIT_OP_XCHG, 1);
	audit_check_write(slot, val, level, caller, false);
	return xchg_relaxed(slot, val);
}

static ptval_t audit_cmpxchg(ptval_t *slot, ptval_t old, ptval_t new,
			     int level, unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.cmpxchgs);
	audit_record_caller(caller, AUDIT_OP_CMPXCHG, 1);
	audit_check_bbm_cont(slot, old, new, level, caller, false);
	audit_check_write(slot, new, level, caller, false);
	return cmpxchg(slot, old, new);
}

static inline ptval_t audit_advance_val(ptval_t val, u64 step)
{
	if (!step)
		return val;
	if (IS_ENABLED(CONFIG_ARM64_PA_BITS_52) &&
	    IS_ALIGNED(step, PAGE_SIZE))
		return pte_val(pte_advance_pfn(__pte(val), step >> PAGE_SHIFT));
	return val + step;
}

static void audit_do_write_range(ptval_t *slot, ptval_t val, u64 step,
				 unsigned int nr, int level,
				 unsigned long caller)
{
	unsigned int i;

	for (i = 0; i < nr; i++) {
		audit_check_bbm_cont(slot + i, READ_ONCE(slot[i]), val, level,
				     caller, false);
		audit_check_write(slot + i, val, level, caller, false);
		WRITE_ONCE(slot[i], val);
		val = audit_advance_val(val, step);
	}
}

static ptval_t audit_do_clear_range(ptval_t *slot, unsigned int nr, int level,
				    unsigned long caller)
{
	pte_t first, tmp;
	bool present;
	unsigned int i;

	audit_check_write(slot, 0, level, caller, false);
	first = __pte(xchg_relaxed(slot, 0));
	present = pte_present(first);
	for (i = 1; i < nr; i++) {
		audit_check_write(slot + i, 0, level, caller, false);
		tmp = __pte(xchg_relaxed(slot + i, 0));
		if (present) {
			if (pte_dirty(tmp))
				first = pte_mkdirty(first);
			if (pte_young(tmp))
				first = pte_mkyoung(first);
		}
	}
	return pte_val(first);
}

static void audit_write_range(ptval_t *slot, ptval_t val, u64 step,
			      unsigned int nr, int level, unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.write_ranges);
	this_cpu_add(audit_cpu_stats.write_range_entries, nr);
	audit_record_caller(caller, AUDIT_OP_WRITE_RANGE, nr);
	audit_do_write_range(slot, val, step, nr, level, caller);
}

static ptval_t audit_clear_range(ptval_t *slot, unsigned int nr, int level,
				 unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.clear_ranges);
	this_cpu_add(audit_cpu_stats.clear_range_entries, nr);
	audit_record_caller(caller, AUDIT_OP_CLEAR_RANGE, nr);
	return audit_do_clear_range(slot, nr, level, caller);
}

static void audit_wrprotect_range(ptval_t *slot, unsigned int nr, int level,
				  unsigned long caller)
{
	unsigned int i;

	this_cpu_inc(audit_cpu_stats.wrprotect_ranges);
	this_cpu_add(audit_cpu_stats.wrprotect_range_entries, nr);
	audit_record_caller(caller, AUDIT_OP_WRPROTECT_RANGE, nr);

	for (i = 0; i < nr; i++) {
		ptval_t old_val, new_val, cur = READ_ONCE(slot[i]);

		do {
			old_val = cur;
			new_val = arm64_pgtable_wrprotect_val(old_val);
			audit_check_write(slot + i, new_val, level, caller,
					  false);
			cur = cmpxchg_relaxed(slot + i, old_val, new_val);
		} while (cur != old_val);
	}
}

static ptval_t audit_modify_prot_start_range(ptval_t *slot, unsigned int nr,
					     int level, unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.modify_prot_starts);
	this_cpu_add(audit_cpu_stats.modify_prot_start_entries, nr);
	audit_record_caller(caller, AUDIT_OP_MODPROT_START, nr);
	return audit_do_clear_range(slot, nr, level, caller);
}

static void audit_modify_prot_commit_range(ptval_t *slot, ptval_t val, u64 step,
					   unsigned int nr, int level,
					   unsigned long caller)
{
	this_cpu_inc(audit_cpu_stats.modify_prot_commits);
	this_cpu_add(audit_cpu_stats.modify_prot_commit_entries, nr);
	audit_record_caller(caller, AUDIT_OP_MODPROT_COMMIT, nr);
	audit_do_write_range(slot, val, step, nr, level, caller);
}

static void audit_write_batch(const struct arm64_pgtable_batch_entry *entries,
			      unsigned int nr, unsigned long caller)
{
	unsigned int i;

	this_cpu_inc(audit_cpu_stats.write_batches);
	this_cpu_add(audit_cpu_stats.write_batch_entries, nr);
	audit_record_caller(caller, AUDIT_OP_WRITE_BATCH, nr);

	for (i = 0; i < nr; i++) {
		ptval_t *slot = entries[i].slot;
		ptval_t val = entries[i].val;
		int level = entries[i].level;

		switch (entries[i].op) {
		case ARM64_PGTABLE_BATCH_WRITE: {
			ptval_t old_val = READ_ONCE(*slot);

			this_cpu_inc(audit_cpu_stats.write_batch_writes);
			audit_check_bbm_cont(slot, old_val, val, level, caller,
					     true);
			audit_check_write(slot, val, level, caller, true);
			WRITE_ONCE(*slot, val);
			break;
		}
		case ARM64_PGTABLE_BATCH_WRITE_PRESERVE_AD: {
			ptval_t cur, old_cur, next;

			this_cpu_inc(audit_cpu_stats.write_batch_preserve_ad);
			cur = READ_ONCE(*slot);
			do {
				old_cur = cur;
				next = arm64_pgtable_merge_preserve_ad(old_cur,
								       val);
				audit_check_bbm_cont(slot, old_cur, next, level,
						     caller, true);
				audit_check_write(slot, next, level, caller,
						  true);
				cur = cmpxchg_relaxed(slot, old_cur, next);
			} while (cur != old_cur);
			break;
		}
		case ARM64_PGTABLE_BATCH_WRITE_PRESERVE_A: {
			ptval_t cur, old_cur, next;

			this_cpu_inc(audit_cpu_stats.write_batch_preserve_a);
			cur = READ_ONCE(*slot);
			do {
				old_cur = cur;
				next = arm64_pgtable_merge_preserve_a(old_cur,
								      val);
				audit_check_bbm_cont(slot, old_cur, next, level,
						     caller, true);
				audit_check_write(slot, next, level, caller,
						  true);
				cur = cmpxchg_relaxed(slot, old_cur, next);
			} while (cur != old_cur);
			break;
		}
		case ARM64_PGTABLE_BATCH_WRPROTECT: {
			ptval_t cur, old_cur, next;

			this_cpu_inc(audit_cpu_stats.write_batch_wrprotects);
			cur = READ_ONCE(*slot);
			do {
				old_cur = cur;
				next = arm64_pgtable_wrprotect_val(old_cur);
				audit_check_bbm_cont(slot, old_cur, next, level,
						     caller, true);
				audit_check_write(slot, next, level, caller,
						  true);
				cur = cmpxchg_relaxed(slot, old_cur, next);
			} while (cur != old_cur);
			break;
		}
		default:
			audit_warn_once(true,
					"unknown batch op %u caller=%pS\n",
					entries[i].op, (void *)caller);
			break;
		}
	}
}

static void audit_clear_batch(ptval_t *slot, ptval_t *old_vals,
			      unsigned int nr, int level, unsigned long caller)
{
	unsigned int i;

	this_cpu_inc(audit_cpu_stats.clear_batches);
	this_cpu_add(audit_cpu_stats.clear_batch_entries, nr);
	audit_record_caller(caller, AUDIT_OP_CLEAR_BATCH, nr);

	for (i = 0; i < nr; i++) {
		audit_check_write(slot + i, 0, level, caller, false);
		old_vals[i] = xchg_relaxed(slot + i, 0);
	}
}

static void audit_check_zero_alloc(phys_addr_t pa, unsigned int order,
				   int level, unsigned long caller)
{
	unsigned long pfn = PHYS_PFN(pa);
	bool is_slab = false;
	size_t bytes;

	if (!pfn_valid(pfn))
		return;

	is_slab = folio_test_slab(page_folio(pfn_to_page(pfn)));

	if (arm64_pgtable_page_sized_pgd() &&
	    unlikely(!IS_ALIGNED(pa, PAGE_SIZE) || is_slab)) {
		audit_record_violation(&audit_bad_shared_pgd, "bad_shared_pgd",
				       level, -2, __va(pa), pa, 0, 0, caller);
		WARN_ONCE(1,
			  "sub-page or slab table alloc pa=%pa level=%d caller=%pS under page-sized-pgd\n",
			  &pa, level, (void *)caller);
	}

	bytes = is_slab ? PGD_SIZE : (PAGE_SIZE << order);
	if (unlikely(memchr_inv(__va(pa), 0, bytes))) {
		audit_record_violation(&audit_bad_nonzero_alloc,
				       "bad_nonzero_alloc", level, -2, __va(pa),
				       pa, 0, 0, caller);
		WARN_ONCE(1,
			  "non-zero page handed to table_alloc pa=%pa order=%u level=%d caller=%pS\n",
			  &pa, order, level, (void *)caller);
	}
}

static void audit_table_alloc(phys_addr_t pa, unsigned int order, int level,
			      unsigned int flags, unsigned long caller)
{
	unsigned long pfn = PHYS_PFN(pa);
	unsigned long nr = 1UL << order;
	unsigned long i;

	this_cpu_inc(audit_cpu_stats.acquires);
	audit_record_caller(caller, AUDIT_OP_ACQUIRE, nr);
	audit_check_zero_alloc(pa, order, level, caller);
	for (i = 0; i < nr; i++)
		audit_mark_pfn(pfn + i, level, false, caller);
}

static void audit_table_free(phys_addr_t pa, unsigned int order,
			     unsigned int flags, unsigned long caller)
{
	unsigned long pfn = PHYS_PFN(pa);
	unsigned long nr = 1UL << order;
	unsigned long i;

	this_cpu_inc(audit_cpu_stats.releases);
	audit_record_caller(caller, AUDIT_OP_RELEASE, nr);
	for (i = 0; i < nr; i++)
		audit_unmark_pfn(pfn + i, false, caller);
}

static void audit_table_free_if_marked(phys_addr_t pa, unsigned int order,
				       unsigned long caller)
{
	unsigned long pfn = PHYS_PFN(pa);
	unsigned long nr = 1UL << order;
	unsigned long i;

	for (i = 0; i < nr; i++)
		audit_unmark_pfn(pfn + i, true, caller);
}

static const struct arm64_pgtable_write_ops pgtable_audit_ops = {
	.write_entry			= audit_write,
	.xchg_entry			= audit_xchg,
	.cmpxchg_entry			= audit_cmpxchg,
	.write_range			= audit_write_range,
	.clear_range			= audit_clear_range,
	.wrprotect_range		= audit_wrprotect_range,
	.modify_prot_start_range	= audit_modify_prot_start_range,
	.modify_prot_commit_range	= audit_modify_prot_commit_range,
	.write_batch			= audit_write_batch,
	.clear_batch			= audit_clear_batch,
	.table_alloc			= audit_table_alloc,
	.table_free			= audit_table_free,
	.table_free_if_marked		= audit_table_free_if_marked,
};

static int __init audit_alloc_chunks_range(unsigned long start_pfn,
					   unsigned long end_pfn)
{
	unsigned long first = (start_pfn - audit_base_pfn) >> AUDIT_CHUNK_SHIFT;
	unsigned long last = (end_pfn - 1 - audit_base_pfn) >> AUDIT_CHUNK_SHIFT;
	unsigned long idx;

	for (idx = first; idx <= last; idx++) {
		if (audit_chunks[idx])
			continue;
		audit_chunks[idx] = kvcalloc(AUDIT_CHUNK_PFNS, sizeof(atomic_t),
					     GFP_KERNEL);
		if (!audit_chunks[idx])
			return -ENOMEM;
	}

	return 0;
}

static void __init audit_free_table(void)
{
	unsigned long i;

	if (!audit_chunks)
		return;
	for (i = 0; i < audit_nr_chunks; i++)
		kvfree(audit_chunks[i]);
	kvfree(audit_chunks);
	audit_chunks = NULL;
}

static int __init audit_init_table(void)
{
	unsigned long min_pfn = ULONG_MAX;
	unsigned long max_pfn_seen = 0;
	phys_addr_t start, end;
	u64 i;
	int ret;

	for_each_mem_range(i, &start, &end) {
		unsigned long s = PHYS_PFN(start);
		unsigned long e = PHYS_PFN(PAGE_ALIGN(end));

		if (s < min_pfn)
			min_pfn = s;
		if (e > max_pfn_seen)
			max_pfn_seen = e;
	}

	min_pfn = min(min_pfn, PHYS_PFN(__pa_symbol(_text)));
	max_pfn_seen = max(max_pfn_seen, PHYS_PFN(PAGE_ALIGN(__pa_symbol(_end))));

	if (min_pfn >= max_pfn_seen)
		return -EINVAL;

	audit_base_pfn = round_down(min_pfn, AUDIT_CHUNK_PFNS);
	audit_end_pfn = round_up(max_pfn_seen, AUDIT_CHUNK_PFNS);
	audit_nr_chunks = (audit_end_pfn - audit_base_pfn) >> AUDIT_CHUNK_SHIFT;

	audit_chunks = kvcalloc(audit_nr_chunks, sizeof(*audit_chunks),
				GFP_KERNEL);
	if (!audit_chunks)
		return -ENOMEM;

	for_each_mem_range(i, &start, &end) {
		ret = audit_alloc_chunks_range(PHYS_PFN(start),
					       PHYS_PFN(PAGE_ALIGN(end)));
		if (ret)
			goto err;
	}

	ret = audit_alloc_chunks_range(PHYS_PFN(__pa_symbol(_text)),
				       PHYS_PFN(PAGE_ALIGN(__pa_symbol(_end))));
	if (ret)
		goto err;

	return 0;

err:
	audit_free_table();
	return ret;
}

static void __init audit_walk_table(ptval_t *table, unsigned int nr_entries,
				    int level, unsigned int shift)
{
	phys_addr_t pa = audit_virt_to_phys(table);
	unsigned int order = shift > PAGE_SHIFT ? shift - PAGE_SHIFT : 0;
	unsigned long pfn, nr_pages, i;

	if (pa == INVALID_PHYS_ADDR)
		return;

	pfn = PHYS_PFN(pa);
	nr_pages = 1UL << order;
	for (i = 0; i < nr_pages; i++)
		audit_mark_pfn(pfn + i, level, true, _THIS_IP_);

	if (level >= ARM64_PGTABLE_LEVEL_L3)
		return;

	for (i = 0; i < nr_entries; i++) {
		ptval_t val = READ_ONCE(table[i]);
		phys_addr_t child_pa;
		ptval_t *child_va;

		if ((val & PTE_TYPE_MASK) != PMD_TYPE_TABLE)
			continue;

		if (shift == PAGE_SHIFT)
			child_pa = __pte_to_phys(__pte(val));
		else
			child_pa = val & ARM64_USER4K_TABLE_ADDR_MASK;

		/*
		 * Avoid re-walking shared static kernel-image tables such as
		 * kasan_early_shadow_{pud,pmd,pte}.
		 */
		if (child_pa >= __pa_symbol(_text) &&
		    child_pa < __pa_symbol(_end) &&
		    audit_get_tag(PHYS_PFN(child_pa)) ==
		    audit_level_to_tag(level + 1))
			continue;

		child_va = audit_phys_to_virt(child_pa);
		audit_walk_table(child_va, 1U << (shift - 3), level + 1, shift);
	}
}

static unsigned int __init audit_native_root_entries(int root_level)
{
	unsigned int root_shift = ARM64_HW_PGTABLE_LEVEL_SHIFT(root_level);

	return 1U << (vabits_actual - root_shift);
}

static void __init audit_register_mm(struct mm_struct *mm)
{
	int root_level;
	unsigned int shift, nr_entries;

	if (!mm || !mm->pgd)
		return;

	shift = mm_page_shift(mm);
	if (arm64_mm_alt_granule(mm)) {
		unsigned int root_shift;

		root_level = (shift == 16) ? ARM64_PGTABLE_LEVEL_L1 :
					     ARM64_PGTABLE_LEVEL_L0;
		root_shift = ARM64_HW_PGTABLE_LEVEL_SHIFT_FOR(root_level, shift);
		nr_entries = 1U << (48 - root_shift);
	} else {
		root_level = arm64_pgtable_root_level();
		nr_entries = audit_native_root_entries(root_level);
	}

	audit_walk_table((ptval_t *)mm->pgd, nr_entries, root_level, shift);
}

static void __init audit_register_existing_tables(void)
{
	int root_level = arm64_pgtable_root_level();
	unsigned int root_entries = audit_native_root_entries(root_level);
	struct task_struct *p;

	audit_walk_table((ptval_t *)swapper_pg_dir, root_entries, root_level,
			 PAGE_SHIFT);
	audit_walk_table((ptval_t *)idmap_pg_dir, PTRS_PER_PTE,
			 IDMAP_ROOT_LEVEL, PAGE_SHIFT);
	audit_mark_pfn(PHYS_PFN(__pa_symbol(reserved_pg_dir)), root_level, true,
		       _THIS_IP_);

#ifdef CONFIG_UNMAP_KERNEL_AT_EL0
	if (arm64_kernel_unmapped_at_el0())
		audit_walk_table((ptval_t *)tramp_pg_dir, root_entries,
				 root_level, PAGE_SHIFT);
#endif

#ifdef CONFIG_EFI
	if (efi_mm.pgd)
		audit_register_mm(&efi_mm);
#endif

	rcu_read_lock();
	for_each_process(p) {
		struct mm_struct *mm;

		task_lock(p);
		mm = p->mm;
		if (mm && mm != &init_mm && mmget_not_zero(mm)) {
			task_unlock(p);
			rcu_read_unlock();

			mmap_read_lock(mm);
			audit_register_mm(mm);
			mmap_read_unlock(mm);
			mmput(mm);

			rcu_read_lock();
		} else {
			task_unlock(p);
		}
	}
	rcu_read_unlock();
}

static u64 audit_sum_cpu_stat(size_t offset)
{
	u64 total = 0;
	int cpu;

	for_each_possible_cpu(cpu)
		total += *(u64 *)((char *)per_cpu_ptr(&audit_cpu_stats, cpu) +
				  offset);

	return total;
}

struct audit_selftest_result {
	bool ran;
	unsigned int run_count;
	const char *thp_status;
	const char *hugetlb_pmd_status;
	const char *hugetlb_cont_status;
	const char *mremap_status;
	const char *vmalloc_status;
	const char *clear_batch_status;
	s64 violations_delta;
	s64 non_table_slot_delta;
	u64 clear_batches_delta;
	u64 clear_batch_entries_delta;
	u64 clear_batch_xchgs_delta;
	unsigned int clear_batch_mismatches;
};

static DEFINE_MUTEX(audit_selftest_lock);
static struct audit_selftest_result audit_selftest_res;

static void arm64_pgtable_audit_run_selftest(void);

#ifdef CONFIG_DEBUG_FS
static int audit_cpu_stat_get(void *data, u64 *val)
{
	*val = audit_sum_cpu_stat((size_t)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(audit_cpu_stat_fops, audit_cpu_stat_get, NULL,
			 "%llu\n");

static int audit_atomic64_get(void *data, u64 *val)
{
	*val = (u64)atomic64_read((atomic64_t *)data);
	return 0;
}
DEFINE_DEBUGFS_ATTRIBUTE(audit_atomic64_fops, audit_atomic64_get, NULL,
			 "%llu\n");

static int audit_summary_show(struct seq_file *m, void *v)
{
	u64 batches, batch_entries, avg_x100 = 0;
	u64 cbatches, cbatch_entries, cavg_x100 = 0;

	batches = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					      write_batches));
	batch_entries = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
						    write_batch_entries));
	if (batches)
		avg_x100 = div64_u64(batch_entries * 100, batches);

	cbatches = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       clear_batches));
	cbatch_entries = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
						     clear_batch_entries));
	if (cbatches)
		cavg_x100 = div64_u64(cbatch_entries * 100, cbatches);

	seq_printf(m, "enabled: %d\n",
		   arm64_pgtable_write_hooks_enabled() ? 1 : 0);
	seq_printf(m, "restrictions: %#lx\n",
		   arm64_pgtable_write_hooks_restrictions());
	seq_printf(m, "writes: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       writes)));
	seq_printf(m, "xchgs: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       xchgs)));
	seq_printf(m, "cmpxchgs: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       cmpxchgs)));
	seq_printf(m, "write_ranges: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_ranges)));
	seq_printf(m, "write_range_entries: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_range_entries)));
	seq_printf(m, "clear_ranges: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       clear_ranges)));
	seq_printf(m, "clear_range_entries: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       clear_range_entries)));
	seq_printf(m, "wrprotect_ranges: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       wrprotect_ranges)));
	seq_printf(m, "wrprotect_range_entries: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       wrprotect_range_entries)));
	seq_printf(m, "modify_prot_starts: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       modify_prot_starts)));
	seq_printf(m, "modify_prot_start_entries: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       modify_prot_start_entries)));
	seq_printf(m, "modify_prot_commits: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       modify_prot_commits)));
	seq_printf(m, "modify_prot_commit_entries: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       modify_prot_commit_entries)));
	seq_printf(m, "write_batches: %llu\n", batches);
	seq_printf(m, "write_batch_entries: %llu\n", batch_entries);
	seq_printf(m, "write_batch_avg_len: %llu.%02llu\n",
		   avg_x100 / 100, avg_x100 % 100);
	seq_printf(m, "write_batch_writes: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_batch_writes)));
	seq_printf(m, "write_batch_preserve_ad: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_batch_preserve_ad)));
	seq_printf(m, "write_batch_preserve_a: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_batch_preserve_a)));
	seq_printf(m, "write_batch_wrprotects: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       write_batch_wrprotects)));
	seq_printf(m, "clear_batches: %llu\n", cbatches);
	seq_printf(m, "clear_batch_entries: %llu\n", cbatch_entries);
	seq_printf(m, "clear_batch_avg_len: %llu.%02llu\n",
		   cavg_x100 / 100, cavg_x100 % 100);
	seq_printf(m, "acquires: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       acquires)));
	seq_printf(m, "releases: %llu\n",
		   audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					       releases)));
	seq_printf(m, "boot_marked_pages: %lld\n",
		   atomic64_read(&audit_boot_marked_pages));
	seq_printf(m, "violations: %lld\n", atomic64_read(&audit_violations));
	seq_printf(m, "non_table_slot: %lld\n",
		   atomic64_read(&audit_non_table_slot));
	seq_printf(m, "non_table_stack_slot: %lld\n",
		   atomic64_read(&audit_non_table_stack_slot));
	seq_printf(m, "unmarked_slot: %lld\n",
		   atomic64_read(&audit_unmarked_slot));
	seq_printf(m, "wrong_slot_level: %lld\n",
		   atomic64_read(&audit_wrong_slot_level));
	seq_printf(m, "bad_slot_pa: %lld\n", atomic64_read(&audit_bad_slot_pa));
	seq_printf(m, "bad_level: %lld\n", atomic64_read(&audit_bad_level));
	seq_printf(m, "unmarked_target: %lld\n",
		   atomic64_read(&audit_unmarked_target));
	seq_printf(m, "wrong_target_level: %lld\n",
		   atomic64_read(&audit_wrong_target_level));
	seq_printf(m, "bad_acquire: %lld\n", atomic64_read(&audit_bad_acquire));
	seq_printf(m, "bad_release: %lld\n", atomic64_read(&audit_bad_release));
	seq_printf(m, "bad_table_attrs: %lld\n",
		   atomic64_read(&audit_bad_table_attrs));
	seq_printf(m, "bad_cont_bit: %lld\n",
		   atomic64_read(&audit_bad_cont_bit));
	seq_printf(m, "bad_block_level: %lld\n",
		   atomic64_read(&audit_bad_block_level));
	seq_printf(m, "bad_nonzero_alloc: %lld\n",
		   atomic64_read(&audit_bad_nonzero_alloc));
	seq_printf(m, "bad_shared_pgd: %lld\n",
		   atomic64_read(&audit_bad_shared_pgd));
	seq_printf(m, "bad_bbm_cont: %lld\n",
		   atomic64_read(&audit_bad_bbm_cont));

	/* Pairs with smp_store_release() in audit_record_violation(). */
	if (smp_load_acquire(&audit_first_viol_ready)) {
		seq_printf(m, "first_violation_kind: %s\n",
			   audit_first_viol.kind);
		seq_printf(m, "first_violation_on_stack: %d\n",
			   audit_first_viol.on_stack ? 1 : 0);
		seq_printf(m, "first_violation_level: %d\n",
			   audit_first_viol.level);
		seq_printf(m, "first_violation_page_level: %d\n",
			   audit_first_viol.page_level);
		seq_printf(m, "first_violation_slot: %#lx\n",
			   audit_first_viol.slot_va);
		seq_printf(m, "first_violation_pa: %pa\n",
			   &audit_first_viol.slot_pa);
		seq_printf(m, "first_violation_target_pfn: %#lx\n",
			   audit_first_viol.target_pfn);
		seq_printf(m, "first_violation_val: %#llx\n",
			   (u64)audit_first_viol.val);
		seq_printf(m, "first_violation_caller: %pS\n",
			   (void *)audit_first_viol.caller);
	} else {
		seq_puts(m, "first_violation: none\n");
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(audit_summary);

struct audit_caller_snap {
	unsigned long caller;
	u8 op;
	u64 calls;
	u64 entries;
};

static int audit_caller_cmp(const void *a, const void *b)
{
	const struct audit_caller_snap *ca = a;
	const struct audit_caller_snap *cb = b;

	if (ca->calls < cb->calls)
		return 1;
	if (ca->calls > cb->calls)
		return -1;
	return 0;
}

static int audit_callers_show(struct seq_file *m, void *v)
{
	struct audit_caller_snap *snaps;
	unsigned int i, n = 0, limit;

	snaps = kvcalloc(AUDIT_CALLER_SLOTS, sizeof(*snaps), GFP_KERNEL);
	if (!snaps)
		return -ENOMEM;

	for (i = 0; i < AUDIT_CALLER_SLOTS; i++) {
		struct audit_caller_slot *s = &audit_callers[i];
		u64 calls;

		if (atomic_read_acquire(&s->state) != 2)
			continue;
		calls = (u64)atomic64_read(&s->calls);
		if (!calls)
			continue;
		snaps[n].caller = s->caller;
		snaps[n].op = s->op;
		snaps[n].calls = calls;
		snaps[n].entries = (u64)atomic64_read(&s->entries);
		n++;
	}

	sort(snaps, n, sizeof(*snaps), audit_caller_cmp, NULL);

	seq_printf(m, "# top callers (active=%u, overflows=%lld; write anything to reset)\n",
		   n, atomic64_read(&audit_caller_overflows));
	seq_printf(m, "%-16s %12s %12s %8s  %s\n",
		   "op", "calls", "entries", "avg", "caller");

	limit = min_t(unsigned int, n, 64);
	for (i = 0; i < limit; i++) {
		u64 avg_x100 = snaps[i].calls ?
			div64_u64(snaps[i].entries * 100, snaps[i].calls) : 0;

		seq_printf(m, "%-16s %12llu %12llu %5llu.%02llu  %pS\n",
			   audit_op_names[snaps[i].op], snaps[i].calls,
			   snaps[i].entries, avg_x100 / 100, avg_x100 % 100,
			   (void *)snaps[i].caller);
	}

	kvfree(snaps);
	return 0;
}

static int audit_callers_open(struct inode *inode, struct file *file)
{
	return single_open(file, audit_callers_show, inode->i_private);
}

static ssize_t audit_callers_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	unsigned int i;

	for (i = 0; i < AUDIT_CALLER_SLOTS; i++) {
		if (atomic_read_acquire(&audit_callers[i].state) != 2)
			continue;
		atomic64_set(&audit_callers[i].calls, 0);
		atomic64_set(&audit_callers[i].entries, 0);
	}
	atomic64_set(&audit_caller_overflows, 0);

	return count;
}

static const struct file_operations audit_callers_fops = {
	.owner		= THIS_MODULE,
	.open		= audit_callers_open,
	.read		= seq_read,
	.write		= audit_callers_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

struct audit_viol_caller_snap {
	unsigned long caller;
	const char *kind;
	bool on_stack;
	u64 count;
};

static int audit_viol_caller_cmp(const void *a, const void *b)
{
	const struct audit_viol_caller_snap *ca = a;
	const struct audit_viol_caller_snap *cb = b;

	if (ca->count < cb->count)
		return 1;
	if (ca->count > cb->count)
		return -1;
	return 0;
}

static int audit_viol_callers_show(struct seq_file *m, void *v)
{
	struct audit_viol_caller_snap *snaps;
	unsigned int i, n = 0;

	snaps = kvcalloc(AUDIT_VIOL_CALLER_SLOTS, sizeof(*snaps), GFP_KERNEL);
	if (!snaps)
		return -ENOMEM;

	for (i = 0; i < AUDIT_VIOL_CALLER_SLOTS; i++) {
		struct audit_viol_caller_slot *s = &audit_viol_callers[i];
		u64 cnt;

		if (atomic_read_acquire(&s->state) != 2)
			continue;
		cnt = (u64)atomic64_read(&s->count);
		if (!cnt)
			continue;
		snaps[n].caller = s->caller;
		snaps[n].kind = s->kind;
		snaps[n].on_stack = s->on_stack;
		snaps[n].count = cnt;
		n++;
	}

	sort(snaps, n, sizeof(*snaps), audit_viol_caller_cmp, NULL);

	seq_printf(m, "# non-table/unmarked slot callers (active=%u, overflows=%lld; write anything to reset)\n",
		   n, atomic64_read(&audit_viol_caller_overflows));
	seq_printf(m, "%-16s %8s %12s  %s\n",
		   "kind", "on_stack", "count", "caller");
	for (i = 0; i < n; i++)
		seq_printf(m, "%-16s %8d %12llu  %pS\n",
			   snaps[i].kind, snaps[i].on_stack ? 1 : 0,
			   snaps[i].count, (void *)snaps[i].caller);

	kvfree(snaps);
	return 0;
}

static int audit_viol_callers_open(struct inode *inode, struct file *file)
{
	return single_open(file, audit_viol_callers_show, inode->i_private);
}

static ssize_t audit_viol_callers_write(struct file *file,
					const char __user *buf,
					size_t count, loff_t *ppos)
{
	unsigned int i;

	for (i = 0; i < AUDIT_VIOL_CALLER_SLOTS; i++) {
		if (atomic_read_acquire(&audit_viol_callers[i].state) != 2)
			continue;
		atomic64_set(&audit_viol_callers[i].count, 0);
	}
	atomic64_set(&audit_viol_caller_overflows, 0);

	return count;
}

static const struct file_operations audit_viol_callers_fops = {
	.owner		= THIS_MODULE,
	.open		= audit_viol_callers_open,
	.read		= seq_read,
	.write		= audit_viol_callers_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int audit_selftest_show(struct seq_file *m, void *v)
{
	struct audit_selftest_result r;

	mutex_lock(&audit_selftest_lock);
	r = audit_selftest_res;
	mutex_unlock(&audit_selftest_lock);

	if (!r.ran) {
		seq_puts(m, "ran: 0\n");
		return 0;
	}

	seq_printf(m, "ran: %u\n", r.run_count);
	seq_printf(m, "thp_split_collapse: %s\n", r.thp_status);
	seq_printf(m, "hugetlb_pmd: %s\n", r.hugetlb_pmd_status);
	seq_printf(m, "hugetlb_cont: %s\n", r.hugetlb_cont_status);
	seq_printf(m, "mremap_span: %s\n", r.mremap_status);
	seq_printf(m, "vmalloc_huge: %s\n", r.vmalloc_status);
	seq_printf(m, "clear_batch: %s\n", r.clear_batch_status);
	seq_printf(m, "violations_delta: %lld\n", r.violations_delta);
	seq_printf(m, "non_table_slot_delta: %lld\n", r.non_table_slot_delta);
	seq_printf(m, "clear_batches_delta: %llu\n", r.clear_batches_delta);
	seq_printf(m, "clear_batch_entries_delta: %llu\n",
		   r.clear_batch_entries_delta);
	seq_printf(m, "clear_batch_xchgs_delta: %llu\n",
		   r.clear_batch_xchgs_delta);
	seq_printf(m, "clear_batch_ad_mismatches: %u\n",
		   r.clear_batch_mismatches);
	return 0;
}

static int audit_selftest_open(struct inode *inode, struct file *file)
{
	return single_open(file, audit_selftest_show, inode->i_private);
}

static ssize_t audit_selftest_write(struct file *file, const char __user *buf,
				    size_t count, loff_t *ppos)
{
	if (!audit_active)
		return -ENODEV;

	arm64_pgtable_audit_run_selftest();
	return count;
}

static const struct file_operations audit_selftest_fops = {
	.owner		= THIS_MODULE,
	.open		= audit_selftest_open,
	.read		= seq_read,
	.write		= audit_selftest_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static int __init arm64_pgtable_audit_debugfs_init(void)
{
	struct dentry *dir;

	if (!audit_active)
		return 0;

	dir = debugfs_create_dir("arm64_pgtable_audit", NULL);
	if (IS_ERR_OR_NULL(dir))
		return 0;

	debugfs_create_file("summary", 0444, dir, NULL, &audit_summary_fops);
	debugfs_create_file("callers", 0644, dir, NULL, &audit_callers_fops);
	debugfs_create_file("violation_callers", 0644, dir, NULL,
			    &audit_viol_callers_fops);
	debugfs_create_file("selftest", 0644, dir, NULL, &audit_selftest_fops);
	debugfs_create_file("writes", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     writes),
			    &audit_cpu_stat_fops);
	debugfs_create_file("xchgs", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     xchgs),
			    &audit_cpu_stat_fops);
	debugfs_create_file("cmpxchgs", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     cmpxchgs),
			    &audit_cpu_stat_fops);
	debugfs_create_file("write_ranges", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     write_ranges),
			    &audit_cpu_stat_fops);
	debugfs_create_file("write_range_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     write_range_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("clear_ranges", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     clear_ranges),
			    &audit_cpu_stat_fops);
	debugfs_create_file("clear_range_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     clear_range_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("wrprotect_ranges", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     wrprotect_ranges),
			    &audit_cpu_stat_fops);
	debugfs_create_file("wrprotect_range_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     wrprotect_range_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("modify_prot_starts", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     modify_prot_starts),
			    &audit_cpu_stat_fops);
	debugfs_create_file("modify_prot_start_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     modify_prot_start_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("modify_prot_commits", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     modify_prot_commits),
			    &audit_cpu_stat_fops);
	debugfs_create_file("modify_prot_commit_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     modify_prot_commit_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("write_batches", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     write_batches),
			    &audit_cpu_stat_fops);
	debugfs_create_file("write_batch_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     write_batch_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("clear_batches", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     clear_batches),
			    &audit_cpu_stat_fops);
	debugfs_create_file("clear_batch_entries", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     clear_batch_entries),
			    &audit_cpu_stat_fops);
	debugfs_create_file("acquires", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     acquires),
			    &audit_cpu_stat_fops);
	debugfs_create_file("releases", 0444, dir,
			    (void *)offsetof(struct pgtable_audit_cpu_stats,
					     releases),
			    &audit_cpu_stat_fops);
	debugfs_create_file("boot_marked_pages", 0444, dir,
			    &audit_boot_marked_pages, &audit_atomic64_fops);
	debugfs_create_file("violations", 0444, dir,
			    &audit_violations, &audit_atomic64_fops);
	debugfs_create_file("non_table_slot", 0444, dir,
			    &audit_non_table_slot, &audit_atomic64_fops);
	debugfs_create_file("non_table_stack_slot", 0444, dir,
			    &audit_non_table_stack_slot, &audit_atomic64_fops);
	debugfs_create_file("unmarked_slot", 0444, dir,
			    &audit_unmarked_slot, &audit_atomic64_fops);
	debugfs_create_file("wrong_slot_level", 0444, dir,
			    &audit_wrong_slot_level, &audit_atomic64_fops);
	debugfs_create_file("bad_slot_pa", 0444, dir,
			    &audit_bad_slot_pa, &audit_atomic64_fops);
	debugfs_create_file("bad_level", 0444, dir,
			    &audit_bad_level, &audit_atomic64_fops);
	debugfs_create_file("unmarked_target", 0444, dir,
			    &audit_unmarked_target, &audit_atomic64_fops);
	debugfs_create_file("wrong_target_level", 0444, dir,
			    &audit_wrong_target_level, &audit_atomic64_fops);
	debugfs_create_file("bad_acquire", 0444, dir,
			    &audit_bad_acquire, &audit_atomic64_fops);
	debugfs_create_file("bad_release", 0444, dir,
			    &audit_bad_release, &audit_atomic64_fops);
	debugfs_create_file("bad_table_attrs", 0444, dir,
			    &audit_bad_table_attrs, &audit_atomic64_fops);
	debugfs_create_file("bad_cont_bit", 0444, dir,
			    &audit_bad_cont_bit, &audit_atomic64_fops);
	debugfs_create_file("bad_block_level", 0444, dir,
			    &audit_bad_block_level, &audit_atomic64_fops);
	debugfs_create_file("bad_nonzero_alloc", 0444, dir,
			    &audit_bad_nonzero_alloc, &audit_atomic64_fops);
	debugfs_create_file("bad_shared_pgd", 0444, dir,
			    &audit_bad_shared_pgd, &audit_atomic64_fops);
	debugfs_create_file("bad_bbm_cont", 0444, dir,
			    &audit_bad_bbm_cont, &audit_atomic64_fops);
	return 0;
}
late_initcall(arm64_pgtable_audit_debugfs_init);
#endif

static int __init arm64_pgtable_audit_init(void)
{
	int ret;

	if (!audit_requested)
		return 0;

	ret = audit_init_table();
	if (ret) {
		pr_err("failed to allocate PFN tracking table (%d)\n", ret);
		return ret;
	}

	/*
	 * Register and enable the hooks before SMP bring-up (early_initcall)
	 * so no secondary CPUs or async vfree/vmalloc workers can race with
	 * the existing-table walk before write verification starts.
	 */
	ret = arm64_pgtable_write_hooks_register(&pgtable_audit_ops);
	if (ret) {
		pr_err("failed to register pgtable write hooks (%d)\n", ret);
		audit_free_table();
		return ret;
	}

	audit_register_existing_tables();
	/*
	 * Ensure all marks recorded during audit_register_existing_tables()
	 * are visible before write verification starts.
	 */
	smp_store_release(&audit_checking, true);
	audit_active = true;

	pr_info("enabled (%lld existing table pages registered)\n",
		atomic64_read(&audit_boot_marked_pages));

	return 0;
}
early_initcall(arm64_pgtable_audit_init);

struct audit_selftest_mm {
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	pgd_t *pgdp;
	p4d_t *p4dp;
	p4d_t *start_p4dp;
	pud_t *pudp;
	pud_t *start_pudp;
	pmd_t *start_pmdp;
	unsigned int nr_slots;
};

static void audit_selftest_mm_free(struct audit_selftest_mm *ctx)
{
	unsigned int slot;

	if (ctx->start_pmdp) {
		for (slot = 0; slot < ctx->nr_slots; slot++) {
			pmd_t *pmd = ctx->start_pmdp + slot;
			pmd_t val = pmdp_get(pmd);

			if (!pmd_none(val) && !pmd_leaf(val)) {
				pgtable_t pt = pmd_pgtable(val);

				pmd_clear(pmd);
				pte_free(ctx->mm, pt);
				mm_dec_nr_ptes(ctx->mm);
			}
		}
		pud_clear(ctx->pudp);
		pmd_free(ctx->mm, ctx->start_pmdp);
		mm_dec_nr_pmds(ctx->mm);
	}
	if (ctx->start_pudp) {
		p4d_clear(ctx->p4dp);
		pud_free(ctx->mm, ctx->start_pudp);
		mm_dec_nr_puds(ctx->mm);
	}
	if (ctx->start_p4dp) {
		pgd_clear(ctx->pgdp);
		p4d_free(ctx->mm, ctx->start_p4dp);
	}
	if (ctx->vma)
		vm_area_free(ctx->vma);
	if (ctx->mm)
		mmput(ctx->mm);
	memset(ctx, 0, sizeof(*ctx));
}

static int audit_selftest_mm_alloc(struct audit_selftest_mm *ctx,
				   unsigned int nr_slots)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->nr_slots = nr_slots;

	ctx->mm = mm_alloc();
	if (!ctx->mm)
		return -ENOMEM;

	ctx->vma = vm_area_alloc(ctx->mm);
	if (!ctx->vma)
		goto err;

	/*
	 * vm_area_alloc() sets vm_ops = &vma_dummy_vm_ops so uninitialized
	 * VMAs are not mistaken for anonymous mappings. Clear it so
	 * vma_is_anonymous() returns true for our synthetic anonymous range.
	 */
	ctx->vma->vm_ops = NULL;

	ctx->pgdp = pgd_offset(ctx->mm, PMD_SIZE);
	ctx->p4dp = p4d_alloc(ctx->mm, ctx->pgdp, PMD_SIZE);
	if (!ctx->p4dp)
		goto err;
	ctx->start_p4dp = p4d_offset(ctx->pgdp, 0UL);

	ctx->pudp = pud_alloc(ctx->mm, ctx->p4dp, PMD_SIZE);
	if (!ctx->pudp)
		goto err;
	ctx->start_pudp = pud_offset(ctx->p4dp, 0UL);

	if (!pmd_alloc(ctx->mm, ctx->pudp, PMD_SIZE))
		goto err;
	ctx->start_pmdp = pmd_offset(ctx->pudp, 0UL);

	return 0;

err:
	audit_selftest_mm_free(ctx);
	return -ENOMEM;
}

static const char *audit_selftest_vmalloc(void)
{
	void *big, *small;

	big = vmalloc(PMD_SIZE);
	if (!big)
		return "skipped: oom_big";

	memset(big, 0x5a, PAGE_SIZE);
	memset((char *)big + PMD_SIZE - PAGE_SIZE, 0xa5, PAGE_SIZE);
	vfree(big);

	small = vmalloc(4 * PAGE_SIZE);
	if (small) {
		memset(small, 0x3c, 4 * PAGE_SIZE);
		vfree(small);
	}

	return "ok";
}

static const char *audit_selftest_thp(void)
{
#ifdef CONFIG_TRANSPARENT_HUGEPAGE
	const unsigned long haddr = 1UL * PMD_SIZE;
	struct audit_selftest_mm ctx;
	struct folio *zero_folio;
	pgtable_t pgtable;
	pmd_t *pmd, entry, orig_pmd, ktmp;
	pte_t *ptep, *kptep;
	spinlock_t *ptl;
	const char *status = "ok";

	/* Exercise kernel pmd_mktable_kernel() idiom (hugetlb_vmemmap.c). */
	kptep = pte_alloc_one_kernel(&init_mm);
	if (kptep) {
		ktmp = pmd_mktable_kernel(&init_mm, kptep);
		ptep = pte_offset_kernel(&ktmp, haddr);
		if (ptep != kptep)
			status = "fail: pmd_mktable_kernel";
		pte_free_kernel(&init_mm, kptep);
		if (strcmp(status, "ok"))
			return status;
	}

	if (arm64_pgtable_no_pmd_block())
		return "skipped: no_pmd_block";

	if (audit_selftest_mm_alloc(&ctx, 2))
		return "skipped: oom_mm";

	pmd = pmd_offset(ctx.pudp, haddr);
	pgtable = pte_alloc_one(ctx.mm);
	if (!pgtable) {
		status = "skipped: oom_pte";
		goto out;
	}

	zero_folio = mm_get_huge_zero_folio(ctx.mm);
	if (!zero_folio) {
		pte_free(ctx.mm, pgtable);
		status = "skipped: no_huge_zero_folio";
		goto out;
	}

	ctx.vma->vm_start = haddr;
	ctx.vma->vm_end = haddr + PMD_SIZE;
	vm_flags_init(ctx.vma, VM_READ);
	ctx.vma->vm_page_prot = vm_get_page_prot(VM_READ);

	/* Install huge zero PMD, then exercise real split_huge_pmd(). */
	ptl = pmd_lock(ctx.mm, pmd);
	entry = pmd_mkspecial(folio_mk_pmd(zero_folio, ctx.vma->vm_page_prot));
	pgtable_trans_huge_deposit(ctx.mm, pmd, pgtable);
	set_pmd_at(ctx.mm, haddr, pmd, entry);
	mm_inc_nr_ptes(ctx.mm);
	spin_unlock(ptl);

	split_huge_pmd(ctx.vma, pmd, haddr);

	/* Exercise collapse back to huge zero PMD, then clean up. */
	ptl = pmd_lock(ctx.mm, pmd);
	orig_pmd = pmdp_collapse_flush(ctx.vma, haddr, pmd);
	if (pmd_none(orig_pmd) || pmd_leaf(orig_pmd)) {
		pgtable = NULL;
		if (pmd_huge_pte(ctx.mm, pmd))
			pgtable = pgtable_trans_huge_withdraw(ctx.mm, pmd);
		spin_unlock(ptl);
		if (pgtable) {
			pte_free(ctx.mm, pgtable);
			mm_dec_nr_ptes(ctx.mm);
		}
		status = "fail: split_not_table";
		goto out;
	}
	ptep = pte_offset_map(&orig_pmd, haddr);
	if (ptep) {
		clear_full_ptes(ctx.mm, haddr, ptep, PTRS_PER_PTE, 1);
		pte_unmap(ptep);
	}
	pgtable = pmd_pgtable(orig_pmd);
	pgtable_trans_huge_deposit(ctx.mm, pmd, pgtable);
	set_pmd_at(ctx.mm, haddr, pmd, entry);
	pmdp_huge_clear_flush(ctx.vma, haddr, pmd);
	pgtable = pgtable_trans_huge_withdraw(ctx.mm, pmd);
	spin_unlock(ptl);

	pte_free(ctx.mm, pgtable);
	mm_dec_nr_ptes(ctx.mm);

out:
	audit_selftest_mm_free(&ctx);
	return status;
#else
	return "skipped: no_thp";
#endif
}

static const char *audit_selftest_hugetlb_pmd(void)
{
#if defined(CONFIG_HUGETLB_PAGE) && defined(CONFIG_TRANSPARENT_HUGEPAGE)
	const unsigned long pmd_addr = 1UL * PMD_SIZE;
	pgprot_t prot = vm_get_page_prot(VM_READ | VM_WRITE);
	struct audit_selftest_mm ctx;
	struct folio *zero_folio;
	pte_t *ptep, entry;
	const char *status = "ok";

	if (arm64_pgtable_no_pmd_block())
		return "skipped: no_pmd_block";

	if (audit_selftest_mm_alloc(&ctx, 2))
		return "skipped: oom_mm";

	zero_folio = mm_get_huge_zero_folio(ctx.mm);
	if (!zero_folio) {
		status = "skipped: no_huge_zero_folio";
		goto out;
	}

	ctx.vma->vm_start = pmd_addr;
	ctx.vma->vm_end = pmd_addr + PMD_SIZE;
	vm_flags_init(ctx.vma, VM_READ | VM_WRITE);
	ctx.vma->vm_page_prot = prot;

	ptep = huge_pte_alloc(ctx.mm, ctx.vma, pmd_addr, PMD_SIZE);
	if (!ptep) {
		status = "skipped: oom_pmd";
		goto out;
	}

	/*
	 * Do not set PTE_SPECIAL (which aliases PTE_UFFD under SPRR) on a
	 * writable entry: page_table_check_huge_zero_pmd() already exempts the
	 * huge zero folio without PTE_SPECIAL.
	 */
	entry = arch_make_huge_pte(pfn_pte(folio_pfn(zero_folio), prot),
				   PMD_SHIFT, VM_READ | VM_WRITE);
	set_huge_pte_at(ctx.mm, pmd_addr, ptep, entry, PMD_SIZE);
	huge_ptep_set_wrprotect(ctx.mm, pmd_addr, ptep);
	huge_ptep_get_and_clear(ctx.mm, pmd_addr, ptep, PMD_SIZE);

out:
	audit_selftest_mm_free(&ctx);
	return status;
#else
	return "skipped: no_hugetlb_or_thp";
#endif
}

static const char *audit_selftest_hugetlb_cont(void)
{
#ifdef CONFIG_HUGETLB_PAGE
	const unsigned long cont_addr = 1UL * PMD_SIZE;
	pgprot_t prot = vm_get_page_prot(VM_READ | VM_WRITE);
	struct audit_selftest_mm ctx;
	struct folio *folio;
	pte_t *ptep, entry;
	const char *status = "ok";

	if (arm64_pgtable_no_cont_bit())
		return "skipped: no_cont_bit";

	folio = folio_alloc(GFP_KERNEL | __GFP_ZERO,
			    CONT_PTE_SHIFT - PAGE_SHIFT);
	if (!folio)
		return "skipped: oom_folio";

	if (audit_selftest_mm_alloc(&ctx, 2)) {
		folio_put(folio);
		return "skipped: oom_mm";
	}

	ctx.vma->vm_start = cont_addr;
	ctx.vma->vm_end = cont_addr + CONT_PTE_SIZE;
	vm_flags_init(ctx.vma, VM_READ | VM_WRITE);
	ctx.vma->vm_page_prot = prot;

	ptep = huge_pte_alloc(ctx.mm, ctx.vma, cont_addr, CONT_PTE_SIZE);
	if (!ptep) {
		status = "skipped: oom_pte";
		goto out;
	}

	entry = arch_make_huge_pte(pfn_pte(folio_pfn(folio), prot),
				   CONT_PTE_SHIFT, VM_READ | VM_WRITE);
	set_huge_pte_at(ctx.mm, cont_addr, ptep, entry, CONT_PTE_SIZE);
	huge_ptep_set_wrprotect(ctx.mm, cont_addr, ptep);
	huge_ptep_get_and_clear(ctx.mm, cont_addr, ptep, CONT_PTE_SIZE);

out:
	audit_selftest_mm_free(&ctx);
	folio_put(folio);
	return status;
#else
	return "skipped: no_hugetlb";
#endif
}

static const char *audit_selftest_mremap_span(void)
{
	const unsigned long src0 = 1UL * PMD_SIZE;
	const unsigned long dst0 = 3UL * PMD_SIZE;
	const unsigned int half = 32;
	const unsigned int total = half * 2;
	pgprot_t prot = vm_get_page_prot(VM_READ);
	struct audit_selftest_mm ctx;
	pmd_t *s_pmd0, *s_pmd1, *d_pmd0, *d_pmd1;
	pte_t *s_ptep, *d_ptep;
	struct page **pages;
	unsigned long addr;
	unsigned int i;
	const char *status = "ok";

	if (audit_selftest_mm_alloc(&ctx, 5))
		return "skipped: oom_mm";

	pages = kvcalloc(total, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		status = "skipped: oom_array";
		goto out_mm;
	}
	for (i = 0; i < total; i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		if (!pages[i]) {
			status = "skipped: oom_page";
			goto free_pages;
		}
	}

	s_pmd0 = pmd_alloc(ctx.mm, ctx.pudp, src0);
	s_pmd1 = pmd_alloc(ctx.mm, ctx.pudp, src0 + PMD_SIZE);
	d_pmd0 = pmd_alloc(ctx.mm, ctx.pudp, dst0);
	d_pmd1 = pmd_alloc(ctx.mm, ctx.pudp, dst0 + PMD_SIZE);
	if (!s_pmd0 || !s_pmd1 || !d_pmd0 || !d_pmd1 ||
	    pte_alloc(ctx.mm, s_pmd0) || pte_alloc(ctx.mm, s_pmd1) ||
	    pte_alloc(ctx.mm, d_pmd0)) {
		status = "skipped: oom_pte";
		goto free_pages;
	}

	/* Map 32 pages at end of src0 and 32 at start of src1 (PMD boundary). */
	addr = src0 + PMD_SIZE - half * PAGE_SIZE;
	s_ptep = pte_offset_kernel(s_pmd0, addr);
	for (i = 0; i < half; i++)
		set_pte_at(ctx.mm, addr + i * PAGE_SIZE, s_ptep + i,
			   mk_pte(pages[i], prot));

	s_ptep = pte_offset_kernel(s_pmd1, src0 + PMD_SIZE);
	for (i = 0; i < half; i++)
		set_pte_at(ctx.mm, src0 + PMD_SIZE + i * PAGE_SIZE, s_ptep + i,
			   mk_pte(pages[half + i], prot));

	/* Move tail of src0 into dst0 at PTE level (mremap move_ptes). */
	s_ptep = pte_offset_kernel(s_pmd0, addr);
	d_ptep = pte_offset_kernel(d_pmd0, dst0);
	lazy_mmu_mode_enable();
	for (i = 0; i < half; i++) {
		pte_t p = ptep_get_and_clear(ctx.mm, addr + i * PAGE_SIZE,
					     s_ptep + i);

		set_pte_at(ctx.mm, dst0 + i * PAGE_SIZE, d_ptep + i, p);
	}
	lazy_mmu_mode_disable();

	/* Move full PTE table from src1 to dst1 at PMD level (move_normal_pmd). */
	if (pmd_none(*d_pmd1)) {
		pmd_t old = pmdp_get(s_pmd1);

		pmd_clear(s_pmd1);
		pmd_populate(ctx.mm, d_pmd1, pmd_pgtable(old));
	}

	/* Cleanly clear all 64 PTEs so page_table_check returns to 0. */
	d_ptep = pte_offset_kernel(d_pmd0, dst0);
	for (i = 0; i < half; i++)
		ptep_get_and_clear(ctx.mm, dst0 + i * PAGE_SIZE, d_ptep + i);

	if (!pmd_none(*d_pmd1)) {
		d_ptep = pte_offset_kernel(d_pmd1, dst0 + PMD_SIZE);
		for (i = 0; i < half; i++)
			ptep_get_and_clear(ctx.mm,
					   dst0 + PMD_SIZE + i * PAGE_SIZE,
					   d_ptep + i);
	}

free_pages:
	for (i = 0; i < total; i++) {
		if (pages[i])
			__free_page(pages[i]);
	}
	kvfree(pages);
out_mm:
	audit_selftest_mm_free(&ctx);
	return status;
}

static const char *audit_selftest_clear_batch(struct audit_selftest_result *r)
{
	const unsigned long base = 1UL * PMD_SIZE;
	const unsigned int total = 128;
	const unsigned int chunk = 32;
	pgprot_t prot = vm_get_page_prot(VM_READ | VM_WRITE);
	struct audit_selftest_mm ctx;
	u64 cb_before, cbe_before, xchg_before;
	struct page **pages;
	pte_t old_ptes[32];
	pmd_t *pmd;
	pte_t *ptep;
	unsigned int i, off;
	const char *status = "ok";

	if (audit_selftest_mm_alloc(&ctx, 2))
		return "skipped: oom_mm";

	pages = kvcalloc(total, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		status = "skipped: oom_array";
		goto out_mm;
	}
	for (i = 0; i < total; i++) {
		pages[i] = alloc_page(GFP_KERNEL);
		if (!pages[i]) {
			status = "skipped: oom_page";
			goto free_pages;
		}
	}

	pmd = pmd_alloc(ctx.mm, ctx.pudp, base);
	if (!pmd || pte_alloc(ctx.mm, pmd)) {
		status = "skipped: oom_pte";
		goto free_pages;
	}

	ptep = pte_offset_kernel(pmd, base);
	lazy_mmu_mode_enable();
	for (i = 0; i < total; i++) {
		pte_t p = mk_pte(pages[i], prot);

		if (i & 1)
			p = pte_mkdirty(p);
		else
			p = pte_mkclean(p);
		if (i & 2)
			p = pte_mkyoung(p);
		else
			p = pte_mkold(p);
		set_pte_at(ctx.mm, base + i * PAGE_SIZE, ptep + i, p);
	}
	lazy_mmu_mode_disable();

	cb_before = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
						clear_batches));
	cbe_before = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
						 clear_batch_entries));
	xchg_before = audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
						  xchgs));

	lazy_mmu_mode_enable();
	for (off = 0; off < total; off += chunk) {
		get_and_clear_full_ptes_batch(ctx.mm, base + off * PAGE_SIZE,
					      ptep + off, old_ptes, chunk, 1);
		for (i = 0; i < chunk; i++) {
			unsigned int idx = off + i;
			bool want_dirty = !!(idx & 1);
			bool want_young = !!(idx & 2);

			if (pte_pfn(old_ptes[i]) != page_to_pfn(pages[idx]) ||
			    (!!pte_dirty(old_ptes[i])) != want_dirty ||
			    (!!pte_young(old_ptes[i])) != want_young)
				r->clear_batch_mismatches++;
		}
	}
	lazy_mmu_mode_disable();

	r->clear_batches_delta =
		audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					    clear_batches)) - cb_before;
	r->clear_batch_entries_delta =
		audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					    clear_batch_entries)) - cbe_before;
	r->clear_batch_xchgs_delta =
		audit_sum_cpu_stat(offsetof(struct pgtable_audit_cpu_stats,
					    xchgs)) - xchg_before;
	if (r->clear_batch_mismatches)
		status = "fail: ad_mismatch";

free_pages:
	for (i = 0; i < total; i++) {
		if (pages[i])
			__free_page(pages[i]);
	}
	kvfree(pages);
out_mm:
	audit_selftest_mm_free(&ctx);
	return status;
}

static void arm64_pgtable_audit_run_selftest(void)
{
	struct audit_selftest_result res = {};
	s64 viol_before, nts_before;

	mutex_lock(&audit_selftest_lock);

	viol_before = atomic64_read(&audit_violations);
	nts_before = atomic64_read(&audit_non_table_slot);

	res.thp_status = audit_selftest_thp();
	res.hugetlb_pmd_status = audit_selftest_hugetlb_pmd();
	res.hugetlb_cont_status = audit_selftest_hugetlb_cont();
	res.mremap_status = audit_selftest_mremap_span();
	res.vmalloc_status = audit_selftest_vmalloc();
	res.clear_batch_status = audit_selftest_clear_batch(&res);

	res.violations_delta = atomic64_read(&audit_violations) - viol_before;
	res.non_table_slot_delta =
		atomic64_read(&audit_non_table_slot) - nts_before;
	res.ran = true;
	res.run_count = audit_selftest_res.run_count + 1;
	audit_selftest_res = res;

	mutex_unlock(&audit_selftest_lock);

	pr_info("selftest run %u: violations_delta=%lld non_table_slot_delta=%lld thp=%s hugetlb_pmd=%s hugetlb_cont=%s mremap=%s vmalloc=%s clear_batch=%s (%llu calls/%llu entries, xchgs=%llu, mismatches=%u)\n",
		res.run_count, res.violations_delta, res.non_table_slot_delta,
		res.thp_status, res.hugetlb_pmd_status, res.hugetlb_cont_status,
		res.mremap_status, res.vmalloc_status, res.clear_batch_status,
		res.clear_batches_delta, res.clear_batch_entries_delta,
		res.clear_batch_xchgs_delta, res.clear_batch_mismatches);
}

static int __init arm64_pgtable_audit_selftest_init(void)
{
	if (!audit_active || !audit_selftest_requested)
		return 0;

	arm64_pgtable_audit_run_selftest();
	return 0;
}
late_initcall_sync(arm64_pgtable_audit_selftest_init);
