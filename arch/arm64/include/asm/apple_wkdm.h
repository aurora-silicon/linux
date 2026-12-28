/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The page compression instructions of Apple CPUs. They implement a variant of
 * WKdm, which looks for words that repeat, or nearly repeat, recent words.
 *
 * wkdmc and wkdmd take the addresses of the source in one register and of the
 * destination in the other. The page must be page aligned and the compressed
 * data aligned to 64 bytes. They leave a status in the source register. They
 * are UNDEFINED at EL0.
 *
 * How their memory accesses are ordered is not documented. They were always
 * seen to read what the same CPU stored just before. The barrier after them is
 * a precaution, so that other observers see the result.
 *
 * Encodings: https://asahilinux.org/docs/hw/cpu/apple-instructions/
 */
#ifndef __ASM_APPLE_WKDM_H
#define __ASM_APPLE_WKDM_H

#include <linux/bits.h>
#include <linux/errno.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <asm/barrier.h>
#include <asm/cpufeature.h>
#include <asm/page.h>

/* Alignment of the compressed data, and the unit of its size */
#define APPLE_WKDM_ALIGN	64

/*
 * Compressed size in units of APPLE_WKDM_ALIGN, minus one. Bit 8 is set for a
 * page that repeats one value, which is not an error.
 */
#define APPLE_WKDM_STATUS_SIZE	GENMASK_ULL(7, 0)
/* The page does not compress, or the compressed data is not valid */
#define APPLE_WKDM_STATUS_FAIL	GENMASK_ULL(15, 9)

/* The data format is only known for 16K pages. */
static inline bool apple_wkdm_available(void)
{
	return PAGE_SIZE == SZ_16K && cpus_have_final_cap(ARM64_HAS_WKDM_APPLE);
}

/*
 * apple_wkdm_compress - compress one page
 * @page: the page, page aligned
 * @dst: PAGE_SIZE bytes, aligned to APPLE_WKDM_ALIGN
 *
 * Returns the compressed size, at most PAGE_SIZE, or -ENOSPC if the page does
 * not compress. The contents of @dst are undefined in that case.
 */
static inline int apple_wkdm_compress(const void *page, void *dst)
{
	register unsigned long x0 asm("x0") = (unsigned long)page;
	register unsigned long x1 asm("x1") = (unsigned long)dst;

	asm volatile(".inst 0x00200820	// wkdmc x0, x1"
		     : "+r" (x0), "+r" (x1) : : "memory", "cc");
	dsb(ish);

	if (x0 & APPLE_WKDM_STATUS_FAIL)
		return -ENOSPC;
	return ((x0 & APPLE_WKDM_STATUS_SIZE) + 1) * APPLE_WKDM_ALIGN;
}

/*
 * apple_wkdm_decompress - decompress one page
 * @src: what apple_wkdm_compress() wrote, aligned to APPLE_WKDM_ALIGN. The CPU
 *	 is not told its size, so PAGE_SIZE bytes have to be readable.
 * @page: the page, page aligned
 *
 * Returns 0, or -EINVAL if the CPU rejects the data.
 */
static inline int apple_wkdm_decompress(const void *src, void *page)
{
	register unsigned long x0 asm("x0") = (unsigned long)src;
	register unsigned long x1 asm("x1") = (unsigned long)page;

	asm volatile(".inst 0x00200c20	// wkdmd x0, x1"
		     : "+r" (x0), "+r" (x1) : : "memory", "cc");
	dsb(ish);

	return x0 & APPLE_WKDM_STATUS_FAIL ? -EINVAL : 0;
}

#endif /* __ASM_APPLE_WKDM_H */
