// SPDX-License-Identifier: GPL-2.0-only
/*
 * Page compression with the WKdm instructions of Apple CPUs, for zswap
 *
 * This only compresses whole, page aligned pages, which is all that zswap asks
 * for.
 */

#include <linux/crypto.h>
#include <linux/err.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <asm/apple_wkdm.h>
#include <crypto/internal/acompress.h>

static DEFINE_MUTEX(wkdm_stream_lock);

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

static struct crypto_acomp_streams wkdm_streams = {
	.alloc_ctx	= wkdm_alloc_ctx,
	.free_ctx	= wkdm_free_ctx,
};

static int wkdm_init(struct crypto_acomp *tfm)
{
	int ret;

	mutex_lock(&wkdm_stream_lock);
	ret = crypto_acomp_alloc_streams(&wkdm_streams);
	mutex_unlock(&wkdm_stream_lock);

	return ret;
}

static int wkdm_compress(struct acomp_req *req)
{
	struct crypto_acomp_stream *s;
	struct acomp_walk walk;
	unsigned int scur, dcur, len, off = 0;
	u8 *ctx;
	int ret;

	if (req->slen != PAGE_SIZE || !req->src || !req->dst)
		return -EINVAL;

	ret = acomp_walk_virt(&walk, req, true);
	if (ret)
		return ret;

	scur = acomp_walk_next_src(&walk);
	if (scur != PAGE_SIZE || !PAGE_ALIGNED(walk.src.virt.addr)) {
		if (scur)
			acomp_walk_done_src(&walk, 0);
		return -EINVAL;
	}

	/*
	 * Fast path: the CPU is not told the destination size, so compress
	 * directly into the destination whenever the first segment is
	 * APPLE_WKDM_ALIGN-aligned and at least PAGE_SIZE bytes long (always
	 * true for zswap). Avoids both a stream lock and any scratch copy.
	 */
	dcur = acomp_walk_next_dst(&walk);
	if (dcur >= PAGE_SIZE &&
	    IS_ALIGNED((unsigned long)walk.dst.virt.addr, APPLE_WKDM_ALIGN)) {
		ret = apple_wkdm_compress(walk.src.virt.addr,
					  walk.dst.virt.addr);
		acomp_walk_done_dst(&walk, ret > 0 ? ret : 0);
		acomp_walk_done_src(&walk, ret > 0 ? PAGE_SIZE : 0);
		if (ret < 0) {
			req->dlen = 0;
			return ret;
		}
		req->dlen = ret;
		return 0;
	}
	if (dcur)
		acomp_walk_done_dst(&walk, 0);

	s = crypto_acomp_lock_stream_bh(&wkdm_streams);
	ctx = s->ctx;
	ret = apple_wkdm_compress(walk.src.virt.addr, ctx);
	acomp_walk_done_src(&walk, ret > 0 ? PAGE_SIZE : 0);
	if (ret < 0)
		goto out_unlock;

	len = ret;
	ret = 0;
	if (len > req->dlen) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	while (off < len) {
		unsigned int n;

		dcur = acomp_walk_next_dst(&walk);
		if (!dcur) {
			ret = -ENOSPC;
			goto out_unlock;
		}
		n = min(dcur, len - off);
		memcpy(walk.dst.virt.addr, ctx + off, n);
		acomp_walk_done_dst(&walk, n);
		off += n;
	}

out_unlock:
	crypto_acomp_unlock_stream_bh(s);
	req->dlen = ret ? 0 : len;
	return ret;
}

static int wkdm_decompress(struct acomp_req *req)
{
	struct crypto_acomp_stream *s;
	struct acomp_walk walk;
	unsigned int scur, dcur, off = 0;
	u8 *ctx;
	int ret;

	if (!req->slen || req->slen > PAGE_SIZE || req->dlen < PAGE_SIZE ||
	    !req->src || !req->dst)
		return -EINVAL;

	ret = acomp_walk_virt(&walk, req, true);
	if (ret)
		return ret;

	s = crypto_acomp_lock_stream_bh(&wkdm_streams);
	ctx = s->ctx;

	/*
	 * zsmalloc does not align its objects (and can split them across two
	 * pages), and the CPU may read past the end of damaged data. Gather
	 * the compressed input directly into the page-aligned stream buffer
	 * in a single pass.
	 */
	while (off < req->slen) {
		scur = acomp_walk_next_src(&walk);
		if (!scur) {
			ret = -EINVAL;
			goto out_unlock;
		}
		memcpy(ctx + off, walk.src.virt.addr, scur);
		acomp_walk_done_src(&walk, scur);
		off += scur;
	}

	dcur = acomp_walk_next_dst(&walk);
	if (dcur < PAGE_SIZE || !PAGE_ALIGNED(walk.dst.virt.addr)) {
		if (dcur)
			acomp_walk_done_dst(&walk, 0);
		ret = -EINVAL;
		goto out_unlock;
	}

	ret = apple_wkdm_decompress(ctx, walk.dst.virt.addr);
	acomp_walk_done_dst(&walk, ret ? 0 : PAGE_SIZE);

out_unlock:
	crypto_acomp_unlock_stream_bh(s);
	req->dlen = ret ? 0 : PAGE_SIZE;
	return ret;
}

static struct acomp_alg wkdm_acomp = {
	.init			= wkdm_init,
	.compress		= wkdm_compress,
	.decompress		= wkdm_decompress,
	.base			= {
		.cra_name	= "wkdm",
		.cra_driver_name = "wkdm-apple",
		.cra_flags	= CRYPTO_ALG_REQ_VIRT,
		.cra_module	= THIS_MODULE,
	}
};

static int __init apple_wkdm_mod_init(void)
{
	if (!apple_wkdm_available())
		return -ENODEV;

	return crypto_register_acomp(&wkdm_acomp);
}

static void __exit apple_wkdm_mod_exit(void)
{
	crypto_unregister_acomp(&wkdm_acomp);
	crypto_acomp_free_streams(&wkdm_streams);
}

module_init(apple_wkdm_mod_init);
module_exit(apple_wkdm_mod_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("WKdm page compression with the instructions of Apple CPUs");
MODULE_ALIAS_CRYPTO("wkdm");
MODULE_ALIAS_CRYPTO("wkdm-apple");
