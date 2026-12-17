/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2016 ARM Limited
 */
#ifndef __ASM_SECTIONS_H
#define __ASM_SECTIONS_H

#include <linux/compiler_attributes.h>
#include <linux/compiler_types.h>
#include <asm-generic/sections.h>

extern char __alt_instructions[], __alt_instructions_end[];
extern char __cpuinit_text_start[], __cpuinit_text_end[];
extern char __unmediated_text_start[], __unmediated_text_end[];
extern char __hibernate_exit_text_start[], __hibernate_exit_text_end[];
extern char __hyp_idmap_text_start[], __hyp_idmap_text_end[];
extern char __hyp_text_start[], __hyp_text_end[];
extern char __hyp_data_start[], __hyp_data_end[];
extern char __hyp_rodata_start[], __hyp_rodata_end[];
extern char __hyp_reloc_begin[], __hyp_reloc_end[];
extern char __hyp_bss_start[], __hyp_bss_end[];
extern char __idmap_text_start[], __idmap_text_end[];
extern char __initdata_begin[], __initdata_end[];
extern char __init_boot_text_start[], __init_boot_text_end[];
extern char __inittext_begin[], __inittext_end[];
extern char __exittext_begin[], __exittext_end[];
extern char __irqentry_text_start[], __irqentry_text_end[];
extern char __mmuoff_data_start[], __mmuoff_data_end[];
extern char __entry_tramp_text_start[], __entry_tramp_text_end[];
extern char __relocate_new_kernel_start[], __relocate_new_kernel_end[];

/*
 * Direct-mode system-register helpers that stay executable on unmediated
 * boots but can be marked non-executable before a privileged monitor adopts
 * swapper_pg_dir. Marked notrace so ftrace never emits patchable call sites
 * inside a section that becomes non-executable.
 */
#define __unmediated_text	notrace __section(".unmediated.text")

static inline size_t entry_tramp_text_size(void)
{
	return __entry_tramp_text_end - __entry_tramp_text_start;
}

#endif /* __ASM_SECTIONS_H */
