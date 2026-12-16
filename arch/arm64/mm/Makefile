# SPDX-License-Identifier: GPL-2.0
obj-y				:= dma-mapping.o extable.o fault.o init.o \
				   cache.o copypage.o flush.o \
				   ioremap.o mmap.o pgd.o mem_encrypt.o mmu.o \
				   context.o proc.o pageattr.o fixmap.o
obj-$(CONFIG_ARM64_CONTPTE)	+= contpte.o
obj-$(CONFIG_HUGETLB_PAGE)	+= hugetlbpage.o
obj-$(CONFIG_PTDUMP)		+= ptdump.o
obj-$(CONFIG_ARM64_CTXR_EXECMEM) += ctxr_execmem.o
obj-$(CONFIG_ARM64_APPLE_SPRR)	+= apple_sprr.o
obj-$(CONFIG_ARM64_VMSA_OPS)	+= vmsa_ops.o vmsa_ops_asm.o
obj-$(CONFIG_ARM64_VMSA_OPS_DEBUG) += vmsa_ops_debug.o vmsa_ops_debug_asm.o
obj-$(CONFIG_ARM64_PGTABLE_WRITE_HOOKS) += pgtable-hooks.o
obj-$(CONFIG_ARM64_PGTABLE_WRITE_AUDIT) += pgtable-audit.o
obj-$(CONFIG_ARM64_APPLE_PTMON) += apple_ptmon.o
obj-$(CONFIG_PTDUMP_DEBUGFS)	+= ptdump_debugfs.o
obj-$(CONFIG_TRANS_TABLE)	+= trans_pgd.o
obj-$(CONFIG_TRANS_TABLE)	+= trans_pgd-asm.o
obj-$(CONFIG_DEBUG_VIRTUAL)	+= physaddr.o
obj-$(CONFIG_ARM64_MTE)		+= mteswap.o
obj-$(CONFIG_ARM64_GCS)		+= gcs.o
obj-$(CONFIG_ARM64_USER4K_KUNIT_TEST) += user4k-test.o user4k-tlb-test.o
obj-$(CONFIG_ARM64_USER4K_DATA_KUNIT_TEST) += user4k-data-test.o
obj-$(CONFIG_ARM64_USER4K_EXPERIMENTAL) += user4k-pgalloc.o
KASAN_SANITIZE_physaddr.o	+= n

obj-$(CONFIG_KASAN)		+= kasan_init.o
KASAN_SANITIZE_kasan_init.o	:= n
