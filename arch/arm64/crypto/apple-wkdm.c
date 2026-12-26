// SPDX-License-Identifier: GPL-2.0-only
/*
 * Page compression with the WKdm instructions of Apple CPUs, for zswap
 *
 * This only compresses whole, page aligned pages, which is all that zswap asks
 * for.
 */

#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/apple_wkdm.h>
#include <crypto/internal/scompress.h>

static void *wkdm_alloc_ctx(void)
{
	/* Holds compressed data. An allocation of this size is page aligned. */
	void *buf = kmalloc(PAGE_SIZE, GFP_KERNEL);

	return buf ?: ERR_PTR(-ENOMEM);
}

static void wkdm_free_ctx(void *ctx)
{
	kfree(ctx);
}

static int wkdm_scompress(struct crypto_scomp *tfm, const u8 *src,
			  unsigned int slen, u8 *dst, unsigned int *dlen,
			  void *ctx)
{
	/* The CPU is not told the size of the destination. */
	bool direct = IS_ALIGNED((unsigned long)dst, APPLE_WKDM_ALIGN) &&
		      *dlen >= PAGE_SIZE;
	int len;

	if (slen != PAGE_SIZE || !PAGE_ALIGNED(src))
		return -EINVAL;

	len = apple_wkdm_compress(src, direct ? dst : ctx);
	if (len < 0)
		return len;
	if (len > *dlen)
		return -ENOSPC;
	if (!direct)
		memcpy(dst, ctx, len);

	*dlen = len;
	return 0;
}

static int wkdm_sdecompress(struct crypto_scomp *tfm, const u8 *src,
			    unsigned int slen, u8 *dst, unsigned int *dlen,
			    void *ctx)
{
	int ret;

	if (slen > PAGE_SIZE || *dlen < PAGE_SIZE || !PAGE_ALIGNED(dst))
		return -EINVAL;

	/*
	 * zsmalloc does not align its objects, and the CPU may read past the
	 * end of damaged data.
	 */
	memcpy(ctx, src, slen);
	ret = apple_wkdm_decompress(ctx, dst);
	if (ret)
		return ret;

	*dlen = PAGE_SIZE;
	return 0;
}

static struct scomp_alg scomp = {
	.streams		= {
		.alloc_ctx	= wkdm_alloc_ctx,
		.free_ctx	= wkdm_free_ctx,
	},
	.compress		= wkdm_scompress,
	.decompress		= wkdm_sdecompress,
	.base			= {
		.cra_name	= "wkdm",
		.cra_driver_name = "wkdm-apple",
		.cra_module	= THIS_MODULE,
	}
};

static int __init apple_wkdm_mod_init(void)
{
	if (!apple_wkdm_available())
		return -ENODEV;

	return crypto_register_scomp(&scomp);
}

static void __exit apple_wkdm_mod_exit(void)
{
	crypto_unregister_scomp(&scomp);
}

module_init(apple_wkdm_mod_init);
module_exit(apple_wkdm_mod_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("WKdm page compression with the instructions of Apple CPUs");
MODULE_ALIAS_CRYPTO("wkdm");
MODULE_ALIAS_CRYPTO("wkdm-apple");
