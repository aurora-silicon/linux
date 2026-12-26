// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the WKdm instructions of Apple CPUs. They need the hardware
 * and are skipped without it.
 */

#include <kunit/test.h>
#include <linux/prandom.h>
#include <linux/string.h>
#include <asm/apple_wkdm.h>
#include <crypto/acompress.h>

#define GUARD	0xa5

struct wkdm_test {
	struct crypto_acomp *tfm;
	struct acomp_req *req;
	struct crypto_wait wait;
	u8 *page;
	u8 *comp;	/* two pages, to compress to and from odd offsets */
	u8 *out;
};

static int wkdm_compress(struct wkdm_test *t, u8 *dst, unsigned int *dlen)
{
	int ret;

	acomp_request_set_callback(t->req, CRYPTO_TFM_REQ_MAY_SLEEP,
				   crypto_req_done, &t->wait);
	acomp_request_set_src_dma(t->req, t->page, PAGE_SIZE);
	acomp_request_set_dst_dma(t->req, dst, *dlen);
	ret = crypto_wait_req(crypto_acomp_compress(t->req), &t->wait);
	*dlen = t->req->dlen;
	return ret;
}

static int wkdm_decompress(struct wkdm_test *t, const u8 *src, unsigned int slen)
{
	int ret;

	memset(t->out, GUARD, PAGE_SIZE);
	acomp_request_set_callback(t->req, CRYPTO_TFM_REQ_MAY_SLEEP,
				   crypto_req_done, &t->wait);
	acomp_request_set_src_dma(t->req, src, slen);
	acomp_request_set_dst_dma(t->req, t->out, PAGE_SIZE);
	ret = crypto_wait_req(crypto_acomp_decompress(t->req), &t->wait);
	return ret ?: t->req->dlen;
}

/* Compress t->page at @offset, check the bounds and get the page back. */
static unsigned int wkdm_round_trip(struct kunit *test, unsigned int offset,
				    unsigned int room)
{
	struct wkdm_test *t = test->priv;
	u8 *dst = t->comp + offset;
	unsigned int dlen = room;

	memset(t->comp, GUARD, 2 * PAGE_SIZE);
	KUNIT_ASSERT_EQ(test, wkdm_compress(t, dst, &dlen), 0);
	KUNIT_ASSERT_GT(test, dlen, 0);
	KUNIT_ASSERT_LE(test, dlen, room);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->comp, GUARD, offset));
	KUNIT_EXPECT_NULL(test, memchr_inv(dst + room, GUARD,
					   2 * PAGE_SIZE - offset - room));

	KUNIT_ASSERT_EQ(test, wkdm_decompress(t, dst, dlen), PAGE_SIZE);
	KUNIT_EXPECT_MEMEQ(test, t->out, t->page, PAGE_SIZE);
	return dlen;
}

/* Words with @bits + 1 random low bits: from very compressible to not at all */
static void wkdm_fill(struct wkdm_test *t, struct rnd_state *rnd, int bits)
{
	u32 *word = (u32 *)t->page;
	int i;

	for (i = 0; i < PAGE_SIZE / sizeof(*word); i++)
		word[i] = 0x40000000 | (prandom_u32_state(rnd) & GENMASK(bits, 0));
}

static void wkdm_test_uniform(struct kunit *test)
{
	struct wkdm_test *t = test->priv;

	memset(t->page, 0, PAGE_SIZE);
	KUNIT_EXPECT_LT(test, wkdm_round_trip(test, 0, PAGE_SIZE), PAGE_SIZE / 8);
	memset(t->page, 0x5c, PAGE_SIZE);
	KUNIT_EXPECT_LT(test, wkdm_round_trip(test, 0, PAGE_SIZE), PAGE_SIZE / 8);
}

static void wkdm_test_mixed(struct kunit *test)
{
	struct wkdm_test *t = test->priv;
	struct rnd_state rnd;
	int bits, i;

	prandom_seed_state(&rnd, 0x574b646d);
	for (bits = 0; bits < 16; bits++) {
		for (i = 0; i < 64; i++) {
			wkdm_fill(t, &rnd, bits);
			/* Half of the page zero, as real pages often are */
			if (i & 1)
				memset(t->page + PAGE_SIZE / 4, 0, PAGE_SIZE / 2);
			else if (bits > 9)
				continue;
			wkdm_round_trip(test, 0, PAGE_SIZE);
		}
	}
}

/* zsmalloc hands out objects at any multiple of 8 bytes. */
static void wkdm_test_unaligned(struct kunit *test)
{
	struct wkdm_test *t = test->priv;
	struct rnd_state rnd;
	unsigned int offset;

	prandom_seed_state(&rnd, 0x574b646d);
	wkdm_fill(t, &rnd, 6);
	for (offset = 0; offset <= 2 * APPLE_WKDM_ALIGN; offset += 8)
		wkdm_round_trip(test, offset, PAGE_SIZE);
}

static void wkdm_test_no_room(struct kunit *test)
{
	struct wkdm_test *t = test->priv;
	struct rnd_state rnd;
	unsigned int len, dlen;

	prandom_seed_state(&rnd, 0x574b646d);
	wkdm_fill(t, &rnd, 6);
	len = wkdm_round_trip(test, 0, PAGE_SIZE);
	KUNIT_ASSERT_LT(test, len, PAGE_SIZE);

	/* It fits exactly. */
	KUNIT_EXPECT_EQ(test, wkdm_round_trip(test, 0, len), len);

	/* One byte short: an error, and nothing written past the end */
	memset(t->comp, GUARD, 2 * PAGE_SIZE);
	dlen = len - 1;
	KUNIT_EXPECT_EQ(test, wkdm_compress(t, t->comp, &dlen), -ENOSPC);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->comp + len - 1, GUARD,
					   2 * PAGE_SIZE - len + 1));
}

static void wkdm_test_incompressible(struct kunit *test)
{
	struct wkdm_test *t = test->priv;
	unsigned int dlen = PAGE_SIZE;
	struct rnd_state rnd;

	prandom_seed_state(&rnd, 0x574b646d);
	prandom_bytes_state(&rnd, t->page, PAGE_SIZE);
	memset(t->comp, GUARD, 2 * PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, wkdm_compress(t, t->comp, &dlen), -ENOSPC);
	KUNIT_EXPECT_NULL(test, memchr_inv(t->comp + PAGE_SIZE, GUARD, PAGE_SIZE));
}

static int wkdm_test_init(struct kunit *test)
{
	struct wkdm_test *t;

	if (!apple_wkdm_available())
		kunit_skip(test, "no WKdm instructions");

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;

	t->page = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	t->comp = kunit_kmalloc(test, 2 * PAGE_SIZE, GFP_KERNEL);
	t->out = kunit_kmalloc(test, PAGE_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->page);
	KUNIT_ASSERT_NOT_NULL(test, t->comp);
	KUNIT_ASSERT_NOT_NULL(test, t->out);

	t->tfm = crypto_alloc_acomp("wkdm-apple", 0, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->tfm);
	t->req = acomp_request_alloc(t->tfm);
	KUNIT_ASSERT_NOT_NULL(test, t->req);
	crypto_init_wait(&t->wait);
	return 0;
}

static void wkdm_test_exit(struct kunit *test)
{
	struct wkdm_test *t = test->priv;

	if (!t || IS_ERR_OR_NULL(t->tfm))
		return;
	acomp_request_free(t->req);
	crypto_free_acomp(t->tfm);
}

static struct kunit_case wkdm_test_cases[] = {
	KUNIT_CASE(wkdm_test_uniform),
	KUNIT_CASE(wkdm_test_mixed),
	KUNIT_CASE(wkdm_test_unaligned),
	KUNIT_CASE(wkdm_test_no_room),
	KUNIT_CASE(wkdm_test_incompressible),
	{}
};

static struct kunit_suite wkdm_test_suite = {
	.name = "apple-wkdm",
	.init = wkdm_test_init,
	.exit = wkdm_test_exit,
	.test_cases = wkdm_test_cases,
};
kunit_test_suite(wkdm_test_suite);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KUnit tests for the WKdm instructions of Apple CPUs");
