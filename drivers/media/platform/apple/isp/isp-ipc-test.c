// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the SHAREDMALLOC free requests of the Apple ISP driver,
 * built into isp-ipc.c. They check which surface a free request releases,
 * without any hardware.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/delay.h>

#define ISP_TEST_IOVA_MASK	0xffffffffULL
#define ISP_TEST_IOVA_ALIAS	0x100000000ULL

struct isp_sm_test {
	struct apple_isp *isp;
	struct isp_channel *chan;
	struct isp_surf *surfs[3];
};

static struct isp_sm_test *isp_sm_test_alloc(struct kunit *test)
{
	struct isp_sm_test *t;
	struct apple_isp *isp;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	isp = kunit_kzalloc(test, sizeof(*isp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp);
	isp->dev = kunit_device_register(test, "apple-isp-sm-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);
	isp->fw_iova_mask = ISP_TEST_IOVA_MASK;
	INIT_LIST_HEAD(&isp->gc);
	INIT_LIST_HEAD(&isp->gc_released);
	mutex_init(&isp->gc_lock);
	t->isp = isp;

	t->chan = kunit_kzalloc(test, sizeof(*t->chan), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->chan);

	/* Surfaces the firmware allocated, as the malloc request leaves them */
	for (int i = 0; i < ARRAY_SIZE(t->surfs); i++) {
		struct isp_surf *surf;

		surf = kunit_kzalloc(test, sizeof(*surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, surf);
		surf->iova = 0x5000000 + i * 0x484000;
		surf->size = 0x484000;
		surf->gc = true;
		list_add_tail(&surf->head, &isp->gc);
		t->surfs[i] = surf;
	}

	return t;
}

static void isp_sm_test_free(struct kunit *test, struct isp_sm_test *t,
			     u64 arg0)
{
	struct isp_message *req = &t->chan->req, *rsp = &t->chan->rsp;

	memset(req, 0, sizeof(*req));
	memset(rsp, 0, sizeof(*rsp));
	req->arg0 = arg0;

	KUNIT_ASSERT_EQ(test, ipc_sm_handle(t->isp, t->chan), 0);

	/* Every free request is acknowledged with its own iova. */
	KUNIT_EXPECT_EQ(test, rsp->arg0, arg0 | ISP_IPC_FLAG_ACK);
	KUNIT_EXPECT_EQ(test, rsp->arg1, 0);
	KUNIT_EXPECT_EQ(test, rsp->arg2, 0);
}

static bool isp_sm_test_on(struct list_head *list, struct isp_surf *surf)
{
	struct isp_surf *pos;

	list_for_each_entry(pos, list, head)
		if (pos == surf)
			return true;

	return false;
}

/* A free request releases the surface with that iova, and only that one. */
static void isp_test_sm_free_releases(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);

	isp_sm_test_free(test, t, t->surfs[1]->iova);

	KUNIT_EXPECT_TRUE(test, isp_sm_test_on(&t->isp->gc_released,
					       t->surfs[1]));
	KUNIT_EXPECT_FALSE(test, isp_sm_test_on(&t->isp->gc, t->surfs[1]));
	KUNIT_EXPECT_TRUE(test, isp_sm_test_on(&t->isp->gc, t->surfs[0]));
	KUNIT_EXPECT_TRUE(test, isp_sm_test_on(&t->isp->gc, t->surfs[2]));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->isp->gc_released), 1);
}

/* Bits above the translated ones (the T8140 vm-base) do not matter. */
static void isp_test_sm_free_alias(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);

	isp_sm_test_free(test, t, t->surfs[2]->iova | ISP_TEST_IOVA_ALIAS);

	KUNIT_EXPECT_TRUE(test, isp_sm_test_on(&t->isp->gc_released,
					       t->surfs[2]));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->isp->gc), 2);
}

/* An unknown iova, or a second free of one surface, releases nothing. */
static void isp_test_sm_free_unknown(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);

	isp_sm_test_free(test, t, t->surfs[0]->iova + 0x4000);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->isp->gc), 3);
	KUNIT_EXPECT_TRUE(test, list_empty(&t->isp->gc_released));

	isp_sm_test_free(test, t, t->surfs[0]->iova);
	isp_sm_test_free(test, t, t->surfs[0]->iova);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->isp->gc), 2);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&t->isp->gc_released), 1);
}

/* The log and buffer return surfaces are no longer used once released. */
static void isp_test_sm_free_log_bt(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);

	t->isp->log_surf = t->surfs[0];
	t->isp->bt_surf = t->surfs[1];

	isp_sm_test_free(test, t, t->surfs[2]->iova);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->log_surf, t->surfs[0]);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->bt_surf, t->surfs[1]);

	isp_sm_test_free(test, t, t->surfs[0]->iova);
	KUNIT_EXPECT_NULL(test, t->isp->log_surf);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->bt_surf, t->surfs[1]);

	isp_sm_test_free(test, t, t->surfs[1]->iova);
	KUNIT_EXPECT_NULL(test, t->isp->bt_surf);
}

static void isp_test_command_ring_wrap(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_channel *chan = t->chan;
	struct isp_message *slots;

	chan->num = 8;
	chan->virt = kunit_kcalloc(test, chan->num, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, chan->virt);
	slots = chan->virt;
	chan->req.arg0 = 0x5000000;
	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_P010;
	for (unsigned int i = 0; i < 100000; i++) {
		unsigned int cursor = chan->cursor;

		/* Re-publication must clear the old ACK before waiting on a wrap. */
		slots[cursor].arg0 = chan->req.arg0;
		KUNIT_ASSERT_FALSE(test, chan_tx_done(t->isp, chan));
		KUNIT_ASSERT_EQ(test, chan->cursor, cursor);
		slots[cursor].arg0 |= ISP_IPC_FLAG_ACK;
		KUNIT_ASSERT_TRUE(test, chan_tx_done(t->isp, chan));
		KUNIT_ASSERT_EQ(test, chan->cursor, (cursor + 1) % chan->num);
	}
	KUNIT_EXPECT_EQ(test, chan->cursor, 0);
}

static void isp_test_late_ack_keeps_cursor(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message response = { .arg0 = 0x5000001 };

	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_P010;
	t->chan->virt = &response;
	t->chan->num = 8;
	t->chan->req.arg0 = 0x5000000;
	t->chan->deadline_active = true;
	t->chan->deadline = jiffies;
	KUNIT_EXPECT_FALSE(test, chan_tx_done(t->isp, t->chan));
	KUNIT_EXPECT_EQ(test, t->chan->cursor, 0);
	t->chan->deadline = jiffies + HZ;
	KUNIT_EXPECT_TRUE(test, chan_tx_done(t->isp, t->chan));
	KUNIT_EXPECT_EQ(test, t->chan->cursor, 1);
}

/* A P010 command ring whose slots and doorbell are plain memory */
static struct isp_message *isp_test_command_ring(struct kunit *test,
						 struct isp_sm_test *t)
{
	struct isp_channel *chan = t->chan;
	struct isp_message *slots;

	t->isp->mbox2 = (__force void __iomem *)
		kunit_kzalloc(test, ISP_MBOX2_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (__force void *)t->isp->mbox2);
	init_waitqueue_head(&t->isp->wait);
	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_P010;

	chan->name = "IO";
	chan->num = 8;
	chan->doorbell = 1;
	chan->virt = kunit_kcalloc(test, chan->num, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, chan->virt);
	chan->req.arg0 = 0x5000000;

	return chan->virt;
}

static void isp_test_timeout_late_answer(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message *slots = isp_test_command_ring(test, t);
	struct isp_channel *chan = t->chan;

	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -ETIME);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->ipc_stale, chan);
	KUNIT_EXPECT_FALSE(test, t->isp->ipc_failed);
	KUNIT_EXPECT_EQ(test, chan->cursor, 0);

	/* The answer comes after the deadline and is consumed by the resync. */
	slots[0].arg0 |= ISP_IPC_FLAG_ACK;
	KUNIT_EXPECT_EQ(test, isp_ipc_resync(t->isp), 0);
	KUNIT_EXPECT_NULL(test, t->isp->ipc_stale);
	KUNIT_EXPECT_EQ(test, chan->cursor, 1);

	/* The next request takes the next slot; the old ACK does not answer it. */
	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -ETIME);
	KUNIT_EXPECT_EQ(test, slots[1].arg0, chan->req.arg0);
	KUNIT_EXPECT_EQ(test, chan->cursor, 1);
	slots[1].arg0 |= ISP_IPC_FLAG_ACK;
	KUNIT_EXPECT_EQ(test, isp_ipc_resync(t->isp), 0);
	KUNIT_EXPECT_EQ(test, chan->cursor, 2);
	KUNIT_EXPECT_FALSE(test, t->isp->ipc_failed);
}

static void isp_test_timeout_no_answer(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message *slots = isp_test_command_ring(test, t);
	struct isp_channel *chan = t->chan;

	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -ETIME);
	KUNIT_EXPECT_EQ(test, isp_ipc_resync(t->isp), -EIO);
	KUNIT_EXPECT_TRUE(test, t->isp->ipc_failed);
	KUNIT_EXPECT_NULL(test, t->isp->ipc_stale);

	/* An answer after the resync gave up admits nothing. */
	slots[0].arg0 |= ISP_IPC_FLAG_ACK;
	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -EIO);
	KUNIT_EXPECT_EQ(test, isp_ipc_resync(t->isp), -EIO);
	KUNIT_EXPECT_EQ(test, chan->cursor, 0);
}

static void isp_test_message_payload_copy(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message response = {
		.arg0 = 0x5000001, .arg1 = 1, .arg2 = 2, .arg3 = 3,
		.arg4 = 4, .arg5 = 5, .arg6 = 6, .arg7 = 7,
	};
	struct isp_message copied = {};

	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_P010;
	t->chan->virt = &response;
	chan_read_msg_index(t->isp, t->chan, &copied, 0);
	KUNIT_EXPECT_MEMEQ(test, &copied, &response, sizeof(response));
}

static void isp_test_nv12_message_read_write_roundtrip(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message *slots;
	struct isp_message req = {
		.arg0 = 0x5000000, .arg1 = 0x11, .arg2 = 0x22, .arg3 = 0x33,
		.arg4 = 0x44, .arg5 = 0x55, .arg6 = 0x66, .arg7 = 0x77,
	};
	struct isp_message read_back = {};

	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_NV12;
	KUNIT_ASSERT_FALSE(test, isp_is_p010(t->isp));

	t->chan->num = 4;
	slots = kunit_kcalloc(test, t->chan->num, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slots);
	t->chan->virt = slots;

	chan_write_msg_index(t->isp, t->chan, &req, 2);
	KUNIT_EXPECT_MEMEQ(test, &slots[2], &req, sizeof(req));

	chan_read_msg_index(t->isp, t->chan, &read_back, 2);
	KUNIT_EXPECT_MEMEQ(test, &read_back, &req, sizeof(req));
}

static void isp_test_nv12_tx_done_and_ring_wrap(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_channel *chan = t->chan;
	struct isp_message *slots;

	isp_get_current_format(t->isp)->pixelformat = V4L2_PIX_FMT_NV12;
	KUNIT_ASSERT_FALSE(test, isp_is_p010(t->isp));

	chan->num = 4;
	slots = kunit_kcalloc(test, chan->num, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slots);
	chan->virt = slots;

	for (unsigned int i = 0; i < 12; i++) {
		unsigned int cursor = chan->cursor;

		chan->req = (struct isp_message){
			.arg0 = 0x5000000 + i * 0x100,
			.arg1 = 0x10 + i,
			.arg2 = 0x20 + i,
			.arg7 = 0x70 + i,
		};
		chan_write_msg(t->isp, chan, &chan->req);
		KUNIT_ASSERT_FALSE(test, chan_tx_done(t->isp, chan));
		KUNIT_ASSERT_EQ(test, chan->cursor, cursor);

		/* Firmware writes payload before setting the ACK validity bit. */
		slots[cursor].arg1 = 0xa0 + i;
		slots[cursor].arg7 = 0xf0 + i;
		slots[cursor].arg0 = chan->req.arg0 | ISP_IPC_FLAG_ACK;

		KUNIT_ASSERT_TRUE(test, chan_tx_done(t->isp, chan));
		KUNIT_EXPECT_EQ(test, chan->rsp.arg0,
				chan->req.arg0 | ISP_IPC_FLAG_ACK);
		KUNIT_EXPECT_EQ(test, chan->rsp.arg1, 0xa0 + i);
		KUNIT_EXPECT_EQ(test, chan->rsp.arg7, 0xf0 + i);
		KUNIT_ASSERT_EQ(test, chan->cursor, (cursor + 1) % chan->num);
	}
	KUNIT_EXPECT_EQ(test, chan->cursor, 0);
}

struct isp_sm_vmap_ctx {
	struct isp_surf *alloc_surf;
	struct isp_surf *freed_surf;
	unsigned int alloc_calls;
	unsigned int vmap_calls;
	unsigned int free_calls;
	int vmap_err;
	bool log_surf_set_at_vmap;
	bool bt_surf_set_at_vmap;
	u64 rsp_arg0_at_vmap;
};

static struct isp_surf *isp_test_sm_alloc_stub(struct apple_isp *isp, u64 size)
{
	struct kunit *test = kunit_get_current_test();
	struct isp_sm_vmap_ctx *ctx = test->priv;

	ctx->alloc_calls++;
	if (!ctx->alloc_surf)
		return NULL;

	ctx->alloc_surf->size = size;
	return ctx->alloc_surf;
}

static int isp_test_sm_vmap_stub(struct apple_isp *isp, struct isp_surf *surf)
{
	struct kunit *test = kunit_get_current_test();
	struct isp_sm_vmap_ctx *ctx = test->priv;

	ctx->vmap_calls++;
	ctx->log_surf_set_at_vmap = isp->log_surf == surf;
	ctx->bt_surf_set_at_vmap = isp->bt_surf == surf;
	ctx->rsp_arg0_at_vmap = isp->chan_sm ? isp->chan_sm->rsp.arg0 : 0;
	if (!ctx->vmap_err)
		surf->virt = (void *)0xdeadbeefUL;
	return ctx->vmap_err;
}

static void isp_test_sm_free_stub(struct apple_isp *isp, struct isp_surf *surf)
{
	struct kunit *test = kunit_get_current_test();
	struct isp_sm_vmap_ctx *ctx = test->priv;

	ctx->free_calls++;
	ctx->freed_surf = surf;
}

static void isp_test_sm_vmap_failure_cleans_up_log(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct apple_isp_hw hw = { .peer_doorbell = 0x1000 };
	struct isp_surf *new_surf = kunit_kzalloc(test, sizeof(*new_surf),
						  GFP_KERNEL);
	struct isp_sm_vmap_ctx ctx = {
		.alloc_surf = new_surf,
		.vmap_err = -ENOMEM,
	};

	KUNIT_ASSERT_NOT_NULL(test, new_surf);
	new_surf->iova = 0x7000000;
	t->isp->hw = &hw;
	t->isp->chan_sm = t->chan;
	t->isp->log_surf = t->surfs[0];
	t->chan->req.arg0 = 0;
	t->chan->req.arg1 = 0x4000;
	t->chan->req.arg2 = 0x4c4f47; /* "LOG" */
	t->chan->rsp.arg0 = 0x1234 | ISP_IPC_FLAG_ACK;

	test->priv = &ctx;
	kunit_activate_static_stub(test, ipc_sm_alloc_surface,
				   isp_test_sm_alloc_stub);
	kunit_activate_static_stub(test, ipc_sm_vmap_surface,
				   isp_test_sm_vmap_stub);
	kunit_activate_static_stub(test, ipc_sm_free_surface,
				   isp_test_sm_free_stub);

	KUNIT_EXPECT_EQ(test, ipc_sm_handle(t->isp, t->chan), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx.alloc_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.vmap_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.free_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ctx.freed_surf, new_surf);
	KUNIT_EXPECT_FALSE(test, ctx.log_surf_set_at_vmap);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->log_surf, t->surfs[0]);
	KUNIT_EXPECT_EQ(test, t->isp->surf_id, 0U);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg0, 0ULL);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg1, 0ULL);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg2, 0ULL);
}

static void isp_test_sm_vmap_failure_cleans_up_misc(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct apple_isp_hw hw = { .peer_doorbell = 0x1000 };
	struct isp_surf *new_surf = kunit_kzalloc(test, sizeof(*new_surf),
						  GFP_KERNEL);
	struct isp_sm_vmap_ctx ctx = {
		.alloc_surf = new_surf,
		.vmap_err = -EINVAL,
	};

	KUNIT_ASSERT_NOT_NULL(test, new_surf);
	new_surf->iova = 0x7100000;
	t->isp->hw = &hw;
	t->isp->chan_sm = t->chan;
	t->isp->bt_surf = NULL;
	t->chan->req.arg0 = 0;
	t->chan->req.arg1 = 0xc000;
	t->chan->req.arg2 = 0x4d495343; /* "MISC" */
	t->chan->rsp.arg0 = 0x5678 | ISP_IPC_FLAG_ACK;

	test->priv = &ctx;
	kunit_activate_static_stub(test, ipc_sm_alloc_surface,
				   isp_test_sm_alloc_stub);
	kunit_activate_static_stub(test, ipc_sm_vmap_surface,
				   isp_test_sm_vmap_stub);
	kunit_activate_static_stub(test, ipc_sm_free_surface,
				   isp_test_sm_free_stub);

	KUNIT_EXPECT_EQ(test, ipc_sm_handle(t->isp, t->chan), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx.vmap_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.free_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ctx.freed_surf, new_surf);
	KUNIT_EXPECT_FALSE(test, ctx.bt_surf_set_at_vmap);
	KUNIT_EXPECT_NULL(test, t->isp->bt_surf);
	KUNIT_EXPECT_EQ(test, t->isp->surf_id, 0U);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg0, 0ULL);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg1, 0ULL);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg2, 0ULL);
}

static void isp_test_sm_alloc_vmap_success_publishes(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct apple_isp_hw hw = { .peer_doorbell = 0x1000 };
	struct isp_surf *log_surf = kunit_kzalloc(test, sizeof(*log_surf),
						  GFP_KERNEL);
	struct isp_surf *bt_surf = kunit_kzalloc(test, sizeof(*bt_surf),
						 GFP_KERNEL);
	struct isp_surf *other_surf = kunit_kzalloc(test, sizeof(*other_surf),
						    GFP_KERNEL);
	struct isp_sm_vmap_ctx ctx = {};

	KUNIT_ASSERT_NOT_NULL(test, log_surf);
	KUNIT_ASSERT_NOT_NULL(test, bt_surf);
	KUNIT_ASSERT_NOT_NULL(test, other_surf);
	log_surf->iova = 0x7200000;
	bt_surf->iova = 0x7300000;
	other_surf->iova = 0x7400000;
	t->isp->hw = &hw;
	t->isp->chan_sm = t->chan;

	test->priv = &ctx;
	kunit_activate_static_stub(test, ipc_sm_alloc_surface,
				   isp_test_sm_alloc_stub);
	kunit_activate_static_stub(test, ipc_sm_vmap_surface,
				   isp_test_sm_vmap_stub);
	kunit_activate_static_stub(test, ipc_sm_free_surface,
				   isp_test_sm_free_stub);

	/* LOG surface: vmap runs before log_surf and ACK are published. */
	ctx.alloc_surf = log_surf;
	memset(&t->chan->rsp, 0, sizeof(t->chan->rsp));
	t->chan->req.arg0 = 0;
	t->chan->req.arg1 = 0x4000;
	t->chan->req.arg2 = 0x4c4f47;
	KUNIT_EXPECT_EQ(test, ipc_sm_handle(t->isp, t->chan), 0);
	KUNIT_EXPECT_FALSE(test, ctx.log_surf_set_at_vmap);
	KUNIT_EXPECT_EQ(test, ctx.rsp_arg0_at_vmap, 0ULL);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->log_surf, log_surf);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg0,
			log_surf->iova | ISP_IPC_FLAG_ACK);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg2, 1ULL);

	/* MISC 0xc000 surface: vmap runs before bt_surf and ACK. */
	ctx.alloc_surf = bt_surf;
	memset(&t->chan->rsp, 0, sizeof(t->chan->rsp));
	t->chan->req.arg0 = 0;
	t->chan->req.arg1 = 0xc000;
	t->chan->req.arg2 = 0x4d495343;
	KUNIT_EXPECT_EQ(test, ipc_sm_handle(t->isp, t->chan), 0);
	KUNIT_EXPECT_FALSE(test, ctx.bt_surf_set_at_vmap);
	KUNIT_EXPECT_EQ(test, ctx.rsp_arg0_at_vmap, 0ULL);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->bt_surf, bt_surf);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg0,
			bt_surf->iova | ISP_IPC_FLAG_ACK);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg2, 2ULL);
	KUNIT_EXPECT_EQ(test, ctx.vmap_calls, 2U);

	/* Other surface types skip vmap and still ACK with an ID. */
	ctx.alloc_surf = other_surf;
	memset(&t->chan->rsp, 0, sizeof(t->chan->rsp));
	t->chan->req.arg0 = 0;
	t->chan->req.arg1 = 0x8000;
	t->chan->req.arg2 = 0x44415441;
	KUNIT_EXPECT_EQ(test, ipc_sm_handle(t->isp, t->chan), 0);
	KUNIT_EXPECT_EQ(test, ctx.vmap_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.free_calls, 0U);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg0,
			other_surf->iova | ISP_IPC_FLAG_ACK);
	KUNIT_EXPECT_EQ(test, t->chan->rsp.arg2, 3ULL);
}

static void isp_test_sm_vmap_failure_sets_ipc_error(struct kunit *test)
{
	static const struct isp_chan_ops sm_ops = {
		.handle = ipc_sm_handle,
	};
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message *slots = isp_test_command_ring(test, t);
	struct apple_isp_hw hw = {};
	struct isp_surf *new_surf = kunit_kzalloc(test, sizeof(*new_surf),
						  GFP_KERNEL);
	struct isp_sm_vmap_ctx ctx = {
		.alloc_surf = new_surf,
		.vmap_err = -ENOMEM,
	};

	KUNIT_ASSERT_NOT_NULL(test, new_surf);
	new_surf->iova = 0x7500000;
	t->isp->hw = &hw;
	t->chan->name = "SHAREDMALLOC";
	t->chan->ops = &sm_ops;
	mutex_init(&t->chan->lock);
	slots[0].arg0 = 0;
	slots[0].arg1 = 0xc000;
	slots[0].arg2 = 0x4d495343;

	test->priv = &ctx;
	kunit_activate_static_stub(test, ipc_sm_alloc_surface,
				   isp_test_sm_alloc_stub);
	kunit_activate_static_stub(test, ipc_sm_vmap_surface,
				   isp_test_sm_vmap_stub);
	kunit_activate_static_stub(test, ipc_sm_free_surface,
				   isp_test_sm_free_stub);

	KUNIT_EXPECT_EQ(test, ipc_chan_handle(t->isp, t->chan), -ENOMEM);
	KUNIT_EXPECT_EQ(test, READ_ONCE(t->isp->ipc_error), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx.free_calls, 1U);
	KUNIT_EXPECT_NULL(test, t->isp->bt_surf);
	/* Failed handler must neither write ACK to the ring nor ring doorbell. */
	KUNIT_EXPECT_EQ(test, slots[0].arg0, 0ULL);
	KUNIT_EXPECT_EQ(test, readl(t->isp->mbox2 + ISP_MBOX2_IRQ_DOORBELL),
			0U);
	KUNIT_EXPECT_EQ(test, t->chan->cursor, 0U);
}

static void isp_test_resync_aborts_on_preexisting_ipc_error(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_message *slots = isp_test_command_ring(test, t);
	struct isp_channel *chan = t->chan;

	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -ETIME);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->ipc_stale, chan);

	/* Clear doorbell and inject fatal ipc_error before resync runs. */
	writel(0, t->isp->mbox2 + ISP_MBOX2_IRQ_DOORBELL);
	slots[0].arg0 |= ISP_IPC_FLAG_ACK;
	WRITE_ONCE(t->isp->ipc_error, -EPIPE);

	KUNIT_EXPECT_EQ(test, isp_ipc_resync(t->isp), -EPIPE);
	KUNIT_EXPECT_TRUE(test, t->isp->ipc_failed);
	KUNIT_EXPECT_NULL(test, t->isp->ipc_stale);
	KUNIT_EXPECT_EQ(test, chan->cursor, 0U);
	KUNIT_EXPECT_EQ(test, readl(t->isp->mbox2 + ISP_MBOX2_IRQ_DOORBELL),
			0U);
}

struct isp_resync_err_work {
	struct work_struct work;
	struct apple_isp *isp;
	u32 expected_doorbell;
	bool fired;
};

static void isp_test_resync_err_fn(struct work_struct *work)
{
	struct isp_resync_err_work *w =
		container_of(work, struct isp_resync_err_work, work);
	unsigned long deadline = jiffies + msecs_to_jiffies(500);

	while (time_before(jiffies, deadline)) {
		if (readl(w->isp->mbox2 + ISP_MBOX2_IRQ_DOORBELL) ==
		    w->expected_doorbell)
			break;
		usleep_range(500, 1000);
	}
	usleep_range(5000, 10000);
	WRITE_ONCE(w->isp->ipc_error, -EPIPE);
	w->fired = true;
	wake_up_all(&w->isp->wait);
}

static void isp_test_resync_wakes_on_concurrent_ipc_error(struct kunit *test)
{
	struct isp_sm_test *t = isp_sm_test_alloc(test);
	struct isp_channel *chan = t->chan;
	struct isp_resync_err_work *w;
	int err;

	isp_test_command_ring(test, t);
	KUNIT_EXPECT_EQ(test, ipc_chan_send(t->isp, chan, 1), -ETIME);
	KUNIT_EXPECT_PTR_EQ(test, t->isp->ipc_stale, chan);

	writel(0, t->isp->mbox2 + ISP_MBOX2_IRQ_DOORBELL);
	w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, w);
	w->isp = t->isp;
	w->expected_doorbell = chan->doorbell;
	INIT_WORK(&w->work, isp_test_resync_err_fn);
	schedule_work(&w->work);

	err = isp_ipc_resync(t->isp);
	cancel_work_sync(&w->work);

	KUNIT_EXPECT_TRUE(test, w->fired);
	KUNIT_EXPECT_EQ(test, err, -EPIPE);
	KUNIT_EXPECT_TRUE(test, t->isp->ipc_failed);
	KUNIT_EXPECT_NULL(test, t->isp->ipc_stale);
	KUNIT_EXPECT_EQ(test, chan->cursor, 0U);
}

static struct kunit_case isp_ipc_test_cases[] = {
	KUNIT_CASE(isp_test_message_payload_copy),
	KUNIT_CASE(isp_test_nv12_message_read_write_roundtrip),
	KUNIT_CASE(isp_test_nv12_tx_done_and_ring_wrap),
	KUNIT_CASE(isp_test_late_ack_keeps_cursor),
	KUNIT_CASE(isp_test_timeout_late_answer),
	KUNIT_CASE(isp_test_timeout_no_answer),
	KUNIT_CASE(isp_test_resync_aborts_on_preexisting_ipc_error),
	KUNIT_CASE(isp_test_resync_wakes_on_concurrent_ipc_error),
	KUNIT_CASE(isp_test_command_ring_wrap),
	KUNIT_CASE(isp_test_sm_free_releases),
	KUNIT_CASE(isp_test_sm_free_alias),
	KUNIT_CASE(isp_test_sm_free_unknown),
	KUNIT_CASE(isp_test_sm_free_log_bt),
	KUNIT_CASE(isp_test_sm_vmap_failure_cleans_up_log),
	KUNIT_CASE(isp_test_sm_vmap_failure_cleans_up_misc),
	KUNIT_CASE(isp_test_sm_alloc_vmap_success_publishes),
	KUNIT_CASE(isp_test_sm_vmap_failure_sets_ipc_error),
	{}
};

static struct kunit_suite isp_ipc_test_suite = {
	.name = "apple-isp-sharedmalloc",
	.test_cases = isp_ipc_test_cases,
};

kunit_test_suite(isp_ipc_test_suite);
