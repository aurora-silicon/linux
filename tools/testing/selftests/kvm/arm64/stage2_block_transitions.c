// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2026 Google LLC
 * Author: Fuad Tabba <fuad.tabba@linux.dev>
 *
 * stage2_block_transitions - Exercise stage-2 block/page granularity at fault
 * time: the changes dirty logging forces, and how far a THP block reaches.
 *
 * Scenarios 1 and 2 need the fault handler to allocate at fault time (a fresh
 * mapping and/or page-table pages while holding mmu_lock), so a fault path
 * that fails to stage that memory manifests as a KVM_RUN error or, worse, a
 * host crash. The asserted property is host-agnostic: the guest runs the
 * sequence to completion and every KVM_RUN succeeds. On a pKVM host, where a
 * non-protected guest's stage-2 faults are serviced by the pkvm_pgtable_*()
 * backend, the same sequences also guard that backend's fault-time staging.
 *
 * Scenario 1 - block collapse on dirty-logging disable:
 *   A write under dirty logging installs a 4K page; GET_DIRTY_LOG
 *   re-write-protects it; logging is disabled; a second write takes a
 *   permission fault that collapses the page into a hugetlb-backed block,
 *   which requires a fresh mapping object under mmu_lock.
 *
 * Scenario 2 - block split under dirty logging:
 *   Several hugetlb-backed blocks are faulted in as non-executable blocks,
 *   dirty logging is enabled (write-protect only), then the guest executes
 *   into each block. Each instruction fetch takes an execute permission
 *   fault that must split the block into pages during logging, draining
 *   page-table pages. Skipped on CTR_EL0.DIC hardware, where mappings are
 *   made executable eagerly and the execute fault never occurs.
 *
 * Scenario 3 - THP whose first fault is on a tail page:
 *   The guest writes to the second host page of a memslot backed by one
 *   THP, then reads the first address past it. If KVM mapped the THP and
 *   nothing past it, the write lands in the memslot and the read exits as MMIO.
 */
#include <linux/bitfield.h>
#include <linux/bitmap.h>
#include <linux/mman.h>
#include <linux/sizes.h>
#include <sys/mman.h>

#include <asm/sysreg.h>

#include "kvm_util.h"
#include "processor.h"
#include "test_util.h"
#include "ucall.h"

#define DATA_SLOT		1
#define TEST_GVA		0xc0000000UL

/* AArch64 "ret" (ret x30): a self-contained, returnable executable payload. */
#define RET_INSN		0xd65f03c0U

/*
 * A non-protected guest's per-VM stage-2 pool is seeded only with the PGD
 * donation, which stage-2 init immediately consumes, so the page-table budget
 * for a fault that does not top up is just the handful (~2x the stage-2 min
 * pages) of memcache leftovers. Executing into this many distinct blocks
 * demands far more than that budget: a fault path that tops up on every fault
 * completes all of them, one that skips non-write faults runs out mid-sequence.
 */
#define NR_BLOCKS		16

/* Scenario 2 guest -> host sync stages. */
#define STAGE_SKIP_DIC		1
#define STAGE_BLOCKS_READY	2

struct block_cfg {
	size_t block_size;
	enum vm_mem_backing_src_type src_type;
	int mmap_huge_flag;
	const char *name;
};

static const struct block_cfg *select_block_cfg(void)
{
	static const struct block_cfg cfg_4k = {
		.block_size = SZ_2M,
		.src_type = VM_MEM_SRC_ANONYMOUS_HUGETLB_2MB,
		.mmap_huge_flag = MAP_HUGE_2MB,
		.name = "2M",
	};
	static const struct block_cfg cfg_16k = {
		.block_size = SZ_32M,
		.src_type = VM_MEM_SRC_ANONYMOUS_HUGETLB_32MB,
		.mmap_huge_flag = MAP_HUGE_32MB,
		.name = "32M",
	};
	static const struct block_cfg cfg_64k = {
		.block_size = SZ_512M,
		.src_type = VM_MEM_SRC_ANONYMOUS_HUGETLB_512MB,
		.mmap_huge_flag = MAP_HUGE_512MB,
		.name = "512M",
	};

	switch (getpagesize()) {
	case SZ_4K:
		return &cfg_4k;
	case SZ_16K:
		return &cfg_16k;
	case SZ_64K:
		return &cfg_64k;
	default:
		ksft_exit_skip("Unsupported host page size %d\n", getpagesize());
	}
}

static bool has_hugepages(const struct block_cfg *cfg, size_t bytes)
{
	void *mem = mmap(NULL, bytes, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_ANONYMOUS | MAP_HUGETLB |
			 cfg->mmap_huge_flag, -1, 0);

	if (mem == MAP_FAILED)
		return false;
	munmap(mem, bytes);
	return true;
}

static void collapse_guest_code(u64 gva)
{
	u64 *data = (u64 *)gva;

	/* Under dirty logging: install a page-granular writable mapping. */
	WRITE_ONCE(*data, 0x1);
	GUEST_SYNC(1);

	/* Logging disabled: a permission fault collapses the page into a block. */
	WRITE_ONCE(*data, 0x2);
	GUEST_SYNC(2);

	GUEST_DONE();
}

static void test_block_collapse(const struct block_cfg *cfg)
{
	struct kvm_vcpu *vcpu;
	unsigned long *bmap;
	struct kvm_vm *vm;
	struct ucall uc;
	size_t npages;
	u64 gpa;

	npages = cfg->block_size / getpagesize();
	vm = __vm_create_with_one_vcpu(&vcpu, npages, collapse_guest_code);
	npages = cfg->block_size / vm->page_size;

	gpa = (vm_compute_max_gfn(vm) * vm->page_size) - cfg->block_size;
	gpa = align_down(gpa, cfg->block_size);

	vm_userspace_mem_region_add(vm, cfg->src_type, gpa,
				    DATA_SLOT, npages, KVM_MEM_LOG_DIRTY_PAGES);
	virt_map(vm, TEST_GVA, gpa, npages);
	vcpu_args_set(vcpu, 1, TEST_GVA);

	bmap = bitmap_zalloc(cfg->block_size / getpagesize());

	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_SYNC && uc.args[1] == 1,
		    "Expected first sync, got cmd %lu arg %lu", uc.cmd, uc.args[1]);

	/* GET_DIRTY_LOG re-write-protects the dirtied page; then stop logging. */
	kvm_vm_get_dirty_log(vm, DATA_SLOT, bmap);
	vm_mem_region_set_flags(vm, DATA_SLOT, 0);

	/* The collapsing permission fault: a broken fault path faults here. */
	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_SYNC && uc.args[1] == 2,
		    "Expected second sync, got cmd %lu arg %lu", uc.cmd, uc.args[1]);

	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_DONE,
		    "Expected done, got cmd %lu", uc.cmd);

	free(bmap);
	kvm_vm_free(vm);
}

static void guest_sync_insn(u64 va)
{
	/* Make the just-written instruction coherent for execution (!DIC). */
	asm volatile("dc cvau, %0\n"
		     "dsb ish\n"
		     "ic ivau, %0\n"
		     "dsb ish\n"
		     "isb\n"
		     :: "r" (va) : "memory");
}

static void split_guest_code(u64 base_gva, u64 nblocks, u64 block_size)
{
	u64 i, va;

	if (FIELD_GET(CTR_EL0_DIC_MASK, read_sysreg(ctr_el0))) {
		GUEST_SYNC(STAGE_SKIP_DIC);
		GUEST_DONE();
		return;
	}

	/* Fault in each block (non-executable) and stage an executable payload. */
	for (i = 0; i < nblocks; i++) {
		va = base_gva + i * block_size;
		WRITE_ONCE(*(u32 *)va, RET_INSN);
		guest_sync_insn(va);
	}
	GUEST_SYNC(STAGE_BLOCKS_READY);

	/* Logging is now on: executing into each block splits it into pages. */
	for (i = 0; i < nblocks; i++) {
		va = base_gva + i * block_size;
		((void (*)(void))va)();
	}

	GUEST_DONE();
}

static void test_exec_split_drain(const struct block_cfg *cfg)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	size_t npages;
	u64 gpa;

	npages = NR_BLOCKS * (cfg->block_size / getpagesize());
	vm = __vm_create_with_one_vcpu(&vcpu, npages, split_guest_code);
	npages = NR_BLOCKS * (cfg->block_size / vm->page_size);

	gpa = (vm_compute_max_gfn(vm) * vm->page_size) - NR_BLOCKS * cfg->block_size;
	gpa = align_down(gpa, cfg->block_size);

	vm_userspace_mem_region_add(vm, cfg->src_type, gpa,
				    DATA_SLOT, npages, 0);
	virt_map(vm, TEST_GVA, gpa, npages);
	vcpu_args_set(vcpu, 3, TEST_GVA, (u64)NR_BLOCKS, (u64)cfg->block_size);

	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_SYNC,
		    "Expected sync, got cmd %lu", uc.cmd);
	if (uc.args[1] == STAGE_SKIP_DIC) {
		ksft_print_msg("SKIP block split: CTR_EL0.DIC == 1\n");
		kvm_vm_free(vm);
		return;
	}
	TEST_ASSERT(uc.args[1] == STAGE_BLOCKS_READY,
		    "Expected blocks-ready sync, got arg %lu", uc.args[1]);

	/* Write-protect the blocks; the guest then splits them by executing. */
	vm_mem_region_set_flags(vm, DATA_SLOT, KVM_MEM_LOG_DIRTY_PAGES);

	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) == UCALL_DONE,
		    "Expected done, got cmd %lu", uc.cmd);

	kvm_vm_free(vm);
}

static void thp_guest_code(u64 touch_gva, u64 past_gva)
{
	WRITE_ONCE(*(u64 *)touch_gva, 0x1);
	READ_ONCE(*(u64 *)past_gva);
	GUEST_DONE();
}

static void test_thp_tail_first_touch(void)
{
	struct kvm_vcpu *vcpu;
	struct kvm_vm *vm;
	struct ucall uc;
	size_t npages;
	u64 thp_size;
	u64 gpa;

	if (!thp_configured()) {
		ksft_print_msg("SKIP THP tail first touch: THP not configured\n");
		return;
	}
	thp_size = get_trans_hugepagesz();

	vm = vm_create_with_one_vcpu(&vcpu, thp_guest_code);
	npages = thp_size / vm->page_size;

	gpa = (vm_compute_max_gfn(vm) * vm->page_size) - 2 * thp_size;
	gpa = align_down(gpa, thp_size);

	vm_userspace_mem_region_add(vm, VM_MEM_SRC_ANONYMOUS_THP, gpa, DATA_SLOT, npages, 0);
	virt_pg_map(vm, TEST_GVA + getpagesize(), gpa + getpagesize());
	virt_pg_map(vm, TEST_GVA + thp_size, gpa + thp_size);
	vcpu_args_set(vcpu, 2, TEST_GVA + getpagesize(), TEST_GVA + thp_size);

	vcpu_run(vcpu);
	TEST_ASSERT(get_ucall(vcpu, &uc) != UCALL_DONE,
		    "Read past the memslot completed without an exit");
	TEST_ASSERT_KVM_EXIT_REASON(vcpu, KVM_EXIT_MMIO);
	TEST_ASSERT_EQ(vcpu->run->mmio.phys_addr, gpa + thp_size);
	TEST_ASSERT_EQ(*(u64 *)addr_gpa2hva(vm, gpa + getpagesize()), 0x1);

	kvm_vm_free(vm);
}

int main(void)
{
	const struct block_cfg *cfg = select_block_cfg();

	test_thp_tail_first_touch();

	if (!has_hugepages(cfg, cfg->block_size))
		ksft_exit_skip("Need %zu bytes of reserved %s hugepages\n",
			       cfg->block_size, cfg->name);

	test_block_collapse(cfg);

	if (!has_hugepages(cfg, NR_BLOCKS * cfg->block_size))
		ksft_print_msg("SKIP block split: need %zu bytes of reserved %s hugepages\n",
			       NR_BLOCKS * cfg->block_size, cfg->name);
	else
		test_exec_split_drain(cfg);

	ksft_print_msg("All ok!\n");
	return 0;
}
