// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dcp.c to verify coherent DMA lifecycle of the 1 MiB dcp->shmem
 * arena across unbind, devres probe rollback, retain_dma, shutdown with dark
 * display domains, hibernation restart reuse, and non-hibernation reinit.
 */
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/dma-mapping.h>

struct dcp_shmem_test_ctx {
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	unsigned int rtkit_free_calls;
	unsigned int rtkit_retain_calls;
	unsigned int send_calls;
	u8 last_send_ep;
	u64 last_send_msg;
	bool shmem_alive_during_rtkit_free;
	bool domains_off;
};

static struct dcp_shmem_test_ctx *dcp_shmem_test_current(struct kunit **out)
{
	struct kunit *test = kunit_get_current_test();

	if (out)
		*out = test;
	return test ? test->priv : NULL;
}

static void dcp_shmem_test_rtkit_free(struct apple_rtkit *rtk, bool retain)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_NOT_NULL(test, rtk);
	ctx->shmem_alive_during_rtkit_free = !!ctx->dcp->shmem;
	if (retain)
		ctx->rtkit_retain_calls++;
	else
		ctx->rtkit_free_calls++;
}

static bool dcp_shmem_test_shutdown_domains_off(struct apple_dcp *dcp)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	return ctx->domains_off;
}

static int dcp_shmem_test_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct kunit *test;
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_current(&test);

	KUNIT_EXPECT_PTR_EQ(test, dcp, ctx->dcp);
	ctx->send_calls++;
	ctx->last_send_ep = endpoint;
	ctx->last_send_msg = message;
	return 0;
}

static void dcp_shmem_test_reclaim(void *data)
{
	struct apple_dcp *dcp = data;

	iomfb_free_shmem(dcp);
}

static struct dcp_shmem_test_ctx *dcp_shmem_test_setup(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx;
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	test->priv = ctx;

	pdev = kunit_platform_device_alloc(test, "apple-dcp-shmem-test",
					   PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);

	ret = dma_coerce_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	KUNIT_ASSERT_EQ(test, ret, 0);

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = &pdev->dev;
	dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	dcp->rtk = (struct apple_rtkit *)0x1;
	dcp->test_send = dcp_shmem_test_send;

	/* Guarantee no 1 MiB coherent DMA leak even if an assertion fails. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dcp_shmem_test_reclaim,
						  dcp),
			0);

	ctx->pdev = pdev;
	ctx->dcp = dcp;

	kunit_activate_static_stub(test, dcp_rtkit_free,
				   dcp_shmem_test_rtkit_free);
	kunit_activate_static_stub(test, dcp_shutdown_domains_off,
				   dcp_shmem_test_shutdown_domains_off);
	return ctx;
}

/*
 * Normal unbind releases dcp->rtk via dcp_release_rtkit(), which must stop
 * RTKit first and then free the 1 MiB dcp->shmem buffer and clear shmem_iova.
 */
static void dcp_shmem_unbind_frees_after_rtkit_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, ctx->send_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_send_ep, (u8)IOMFB_ENDPOINT);

	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_TRUE(test, ctx->shmem_alive_during_rtkit_free);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);

	/* Repeated call after shmem is cleared must be a safe no-op. */
	iomfb_free_shmem(dcp);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * Probe/bind rollback through devres_release_group() runs dcp_release_rtkit()
 * and must reclaim dcp->shmem before the DMA domain and context are torn down.
 */
static void dcp_shmem_probe_rollback_frees_via_devres_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *group;

	group = devres_open_group(dcp->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	KUNIT_ASSERT_EQ(test,
			devm_add_action_or_reset(dcp->dev, dcp_release_rtkit,
						 dcp),
			0);
	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);

	devres_release_group(dcp->dev, group);

	KUNIT_EXPECT_TRUE(test, ctx->shmem_alive_during_rtkit_free);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 0U);
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

/*
 * A retained live firmware session (retain_dma) must never free dcp->shmem
 * or drop its DART mapping on unbind.
 */
static void dcp_shmem_retain_dma_preserves_buffer_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	WRITE_ONCE(dcp->retain_dma, true);
	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
}

/*
 * Shutdown after display power domains and the display DART have already been
 * turned off must retain dcp->shmem rather than unmapping against a dark DART.
 */
static void dcp_shmem_shutdown_domains_off_preserves_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	ctx->domains_off = true;
	dcp_release_rtkit(dcp);

	KUNIT_EXPECT_EQ(test, ctx->rtkit_free_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->rtkit_retain_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->quiescing));
	KUNIT_EXPECT_NULL(test, dcp->rtk);
	KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
}

/*
 * Hibernation restart (DCP_HIB_RESTARTING) must reuse and zero the existing
 * dcp->shmem arena in place, while a non-hibernation restart must replace it
 * cleanly without leaking the previous allocation.
 */
static void dcp_shmem_hib_reuse_and_reinit_test(struct kunit *test)
{
	struct dcp_shmem_test_ctx *ctx = dcp_shmem_test_setup(test);
	struct apple_dcp *dcp = ctx->dcp;
	void *orig_shmem;
	dma_addr_t orig_iova;

	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	orig_shmem = dcp->shmem;
	orig_iova = dcp->shmem_iova;
	KUNIT_ASSERT_NOT_NULL(test, orig_shmem);
	KUNIT_ASSERT_NE(test, orig_iova, (dma_addr_t)0);

	if (IS_ENABLED(CONFIG_HIBERNATION)) {
		((u8 *)dcp->shmem)[0] = 0x5a;
		WRITE_ONCE(dcp->hib_phase, DCP_HIB_RESTARTING);
		KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
		KUNIT_EXPECT_PTR_EQ(test, dcp->shmem, orig_shmem);
		KUNIT_EXPECT_EQ(test, dcp->shmem_iova, orig_iova);
		KUNIT_EXPECT_EQ(test, ((u8 *)dcp->shmem)[0], (u8)0);
		KUNIT_EXPECT_EQ(test, ctx->send_calls, 2U);
		WRITE_ONCE(dcp->hib_phase, DCP_HIB_NONE);
	}

	/* Non-hibernation reinitialization frees the old buffer cleanly. */
	KUNIT_ASSERT_EQ(test, iomfb_start_rtkit(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	KUNIT_ASSERT_NE(test, dcp->shmem_iova, (dma_addr_t)0);

	dcp_release_rtkit(dcp);
	KUNIT_EXPECT_NULL(test, dcp->shmem);
	KUNIT_EXPECT_EQ(test, dcp->shmem_iova, (dma_addr_t)0);
}

static struct kunit_case dcp_shmem_test_cases[] = {
	KUNIT_CASE(dcp_shmem_unbind_frees_after_rtkit_test),
	KUNIT_CASE(dcp_shmem_probe_rollback_frees_via_devres_test),
	KUNIT_CASE(dcp_shmem_retain_dma_preserves_buffer_test),
	KUNIT_CASE(dcp_shmem_shutdown_domains_off_preserves_test),
	KUNIT_CASE(dcp_shmem_hib_reuse_and_reinit_test),
	{}
};

static struct kunit_suite dcp_shmem_test_suite = {
	.name = "apple-dcp-shmem",
	.test_cases = dcp_shmem_test_cases,
};

kunit_test_suite(dcp_shmem_test_suite);
