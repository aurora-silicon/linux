// SPDX-License-Identifier: GPL-2.0-or-later

#define pr_fmt(fmt) "wkdm: " fmt

#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/apple_wkdm.h>

#include "backend_wkdm.h"

static void wkdm_release_params(struct zcomp_params *params)
{
}

static int wkdm_setup_params(struct zcomp_params *params)
{
	if (params->dict_sz) {
		pr_err("dictionary is not supported\n");
		return -EOPNOTSUPP;
	}
	if (params->level != ZCOMP_PARAM_NOT_SET) {
		pr_err("compression level is not supported\n");
		return -EOPNOTSUPP;
	}
	return 0;
}

static void wkdm_destroy(struct zcomp_ctx *ctx)
{
	kfree(ctx->context);
}

static int wkdm_create(struct zcomp_params *params, struct zcomp_ctx *ctx)
{
	/* Holds compressed data. An allocation of this size is page aligned. */
	ctx->context = kmalloc(PAGE_SIZE, GFP_KERNEL);
	if (!ctx->context)
		return -ENOMEM;
	return 0;
}

static int wkdm_compress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			 struct zcomp_req *req)
{
	int len = apple_wkdm_compress(req->src, req->dst);

	/* zram stores a page that did not get smaller as it is. */
	req->dst_len = len < 0 ? PAGE_SIZE : len;
	return 0;
}

static int wkdm_decompress(struct zcomp_params *params, struct zcomp_ctx *ctx,
			   struct zcomp_req *req)
{
	/*
	 * zsmalloc does not align its objects, and the CPU may read past the
	 * end of damaged data.
	 */
	memcpy(ctx->context, req->src, req->src_len);
	return apple_wkdm_decompress(ctx->context, req->dst);
}

const struct zcomp_ops backend_wkdm = {
	.compress	= wkdm_compress,
	.decompress	= wkdm_decompress,
	.create_ctx	= wkdm_create,
	.destroy_ctx	= wkdm_destroy,
	.setup_params	= wkdm_setup_params,
	.release_params	= wkdm_release_params,
	.available	= apple_wkdm_available,
	.name		= "wkdm",
};
