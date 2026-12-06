// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the J613/25G83 DCPLink RPC transport (iomfb_v26_6_link.c).
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/vmalloc.h>

struct v26_link_test_ctx {
	struct kunit *test;
	struct dcp_v26_link link;
	struct work_struct reply_work;
	u64 pending_reply;
	u64 sent[16];
	unsigned int sent_count;
	u64 nested_msg;
	bool saw_nested_call;
	int start_ep_ret;
	int send_ret;
	dma_addr_t alloc_dva;
	void *alloc_buf;
	unsigned int alloc_count;
	unsigned int free_count;
	bool send_bad_ready;
};

static struct v26_link_test_ctx *v26_test_ctx;

static void v26_link_test_vfree(void *ptr)
{
	vfree(ptr);
}

static void v26_link_test_cleanup_alloc(void *data)
{
	struct v26_link_test_ctx *ctx = data;

	flush_work(&ctx->reply_work);
	if (ctx->alloc_buf && !ctx->free_count)
		vfree(ctx->alloc_buf);
	v26_test_ctx = NULL;
}

static void v26_link_test_reply_work(struct work_struct *work)
{
	struct v26_link_test_ctx *ctx =
		container_of(work, struct v26_link_test_ctx, reply_work);

	dcp_v26_link_receive(&ctx->link, ctx->pending_reply);
}

static int v26_stub_start_ep(struct dcp_v26_link *link)
{
	return v26_test_ctx->start_ep_ret;
}

static void *v26_stub_alloc_rpc(struct dcp_v26_link *link, dma_addr_t *dva)
{
	struct v26_link_test_ctx *ctx = v26_test_ctx;

	ctx->alloc_count++;
	ctx->alloc_buf = vzalloc(APPLE_DCP_LINK_RPC_MEMORY_SIZE);
	if (!ctx->alloc_buf)
		return NULL;
	*dva = ctx->alloc_dva;
	return ctx->alloc_buf;
}

static void v26_stub_free_rpc(struct dcp_v26_link *link, void *rpc, dma_addr_t dva)
{
	struct v26_link_test_ctx *ctx = v26_test_ctx;

	ctx->free_count++;
	if (rpc == ctx->alloc_buf) {
		vfree(rpc);
		ctx->alloc_buf = NULL;
	}
}

static int v26_stub_send_message(struct dcp_v26_link *link, u64 message)
{
	struct v26_link_test_ctx *ctx = v26_test_ctx;

	if (ctx->sent_count < ARRAY_SIZE(ctx->sent))
		ctx->sent[ctx->sent_count++] = message;
	if (ctx->send_ret)
		return ctx->send_ret;

	if (ctx->send_bad_ready) {
		ctx->pending_reply = 0xbad00001ULL;
		schedule_work(&ctx->reply_work);
		return 0;
	}

	if ((message & 3) == APPLE_DCP_LINK_MSG_RPC && !(message & BIT_ULL(6))) {
		struct apple_dcp_link_stream_layout layout;
		u8 stream = apple_dcp_link_message_stream(message);
		bool remote = apple_dcp_link_message_is_remote(message);
		u32 offset = FIELD_GET(APPLE_DCP_LINK_MSG_OFFSET, message);
		struct apple_dcp_link_rpc_header *hdr;

		ctx->saw_nested_call = true;
		ctx->nested_msg = message;
		if (!apple_dcp_link_stream_layout(APPLE_DCP_LINK_SIDE_AP, stream,
						  remote, &layout)) {
			hdr = link->rpc + layout.local_offset + offset;
			if (le32_to_cpu(hdr->output_size) == sizeof(u32)) {
				u32 in_sz = le32_to_cpu(hdr->input_size);

				put_unaligned_le32(0xdeadbeefU,
						   (u8 *)(hdr + 1) + in_sz);
			}
		}
		ctx->pending_reply = apple_dcp_link_rpc_reply(message);
		schedule_work(&ctx->reply_work);
	}
	return 0;
}

static struct v26_link_test_ctx *v26_link_test_init_ctx(struct kunit *test,
							const char *dev_name,
							bool with_rpc)
{
	struct v26_link_test_ctx *ctx;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->test = test;
	INIT_WORK(&ctx->reply_work, v26_link_test_reply_work);

	dev = kunit_device_register(test, dev_name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dcp_v26_link_init(&ctx->link, dev, NULL);

	v26_test_ctx = ctx;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, v26_link_test_cleanup_alloc, ctx),
			0);

	kunit_activate_static_stub(test, link_start_ep, v26_stub_start_ep);
	kunit_activate_static_stub(test, link_send_message, v26_stub_send_message);
	kunit_activate_static_stub(test, link_alloc_rpc, v26_stub_alloc_rpc);
	kunit_activate_static_stub(test, link_free_rpc, v26_stub_free_rpc);

	if (with_rpc) {
		ctx->link.rpc = vzalloc(APPLE_DCP_LINK_RPC_MEMORY_SIZE);
		KUNIT_ASSERT_NOT_NULL(test, ctx->link.rpc);
		KUNIT_ASSERT_EQ(test,
				kunit_add_action_or_reset(test, v26_link_test_vfree,
							  ctx->link.rpc),
				0);
		ctx->link.enabled = true;
	}
	return ctx;
}

static u64 v26_link_test_queue_cb(struct kunit *test, struct dcp_v26_link *link,
				  u32 tag, u8 stream, bool remote, u32 offset,
				  u32 in_val, u32 in_size, u32 out_size,
				  void **out_slot)
{
	struct apple_dcp_link_stream_layout layout;
	struct apple_dcp_link_rpc_header *hdr;
	u32 total;
	u64 msg;

	KUNIT_ASSERT_EQ(test,
			apple_dcp_link_stream_layout(APPLE_DCP_LINK_SIDE_AP, stream,
						     remote, &layout),
			0);
	KUNIT_ASSERT_EQ(test,
			apple_dcp_link_rpc_payload_size(in_size, out_size, &total),
			0);
	hdr = link->rpc + layout.remote_offset + offset;
	apple_dcp_link_rpc_header_encode(hdr, tag, in_size, out_size);
	if (in_size == sizeof(u32))
		put_unaligned_le32(in_val, hdr + 1);
	if (out_slot)
		*out_slot = (u8 *)(hdr + 1) + in_size;

	KUNIT_ASSERT_EQ(test, apple_dcp_link_rpc_message(offset, total, false, &msg), 0);
	KUNIT_ASSERT_EQ(test, apple_dcp_link_stream_message(msg, stream, remote, &msg), 0);
	dcp_v26_link_receive(link, msg);
	return msg;
}

static int v26_fifo_cb(void *cookie, u32 tag, const void *in, u32 in_size,
		       void *out, u32 out_size)
{
	if (tag == DCP_V26_TAG('D', 1) && out_size == sizeof(u32)) {
		put_unaligned_le32(0x11223344U, out);
		return 0;
	}
	if (tag == DCP_V26_TAG('D', 2) && out_size == sizeof(u32)) {
		put_unaligned_le32(0x55667788U, out);
		return 0;
	}
	return -EINVAL;
}

static void dcp_v26_link_multi_callback_fifo_test(struct kunit *test)
{
	struct v26_link_test_ctx *ctx = v26_link_test_init_ctx(test, "v26-link-fifo", true);
	void *out1 = NULL, *out2 = NULL;
	u64 msg1, msg2;

	/* Two callbacks arrive before either is pumped (separate firmware threads). */
	msg1 = v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 1),
				      0, false, 0, 1, 4, 4, &out1);
	msg2 = v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 2),
				      0, true, 0, 2, 4, 4, &out2);
	KUNIT_ASSERT_EQ(test, ctx->link.callback_count, 2U);

	KUNIT_EXPECT_EQ(test, dcp_v26_link_pump(&ctx->link, 0, v26_fifo_cb, ctx), 0);
	KUNIT_EXPECT_EQ(test, dcp_v26_link_pump(&ctx->link, 0, v26_fifo_cb, ctx), 0);
	KUNIT_EXPECT_FALSE(test, dcp_v26_link_failed(&ctx->link));
	KUNIT_EXPECT_EQ(test, ctx->link.callback_count, 0U);
	KUNIT_ASSERT_EQ(test, ctx->sent_count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->sent[0], apple_dcp_link_rpc_reply(msg1));
	KUNIT_EXPECT_EQ(test, ctx->sent[1], apple_dcp_link_rpc_reply(msg2));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(out1), 0x11223344U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(out2), 0x55667788U);
}

static int v26_nested_cb(void *cookie, u32 tag, const void *in, u32 in_size,
			 void *out, u32 out_size)
{
	struct v26_link_test_ctx *ctx = cookie;

	if (tag == DCP_V26_TAG('D', 10)) {
		__le32 req = cpu_to_le32(0x12345678U);
		__le32 resp = 0;
		int ret;

		ret = dcp_v26_link_call(&ctx->link, DCP_V26_TAG('A', 100),
					&req, sizeof(req), &resp, sizeof(resp),
					0, v26_nested_cb, ctx);
		if (ret)
			return ret;
		put_unaligned_le32(le32_to_cpu(resp), out);
		return 0;
	}
	if (tag == DCP_V26_TAG('D', 11)) {
		put_unaligned_le32(0xabcdef01U, out);
		return 0;
	}
	return -EINVAL;
}

static void dcp_v26_link_nested_call_side_test(struct kunit *test)
{
	struct v26_link_test_ctx *ctx = v26_link_test_init_ctx(test, "v26-link-nested", true);
	void *out1 = NULL, *out2 = NULL;

	/* C1 is on remote=false, C2 is queued behind it on remote=true. */
	v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 10),
			       0, false, 0, 0, 0, 4, &out1);
	v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 11),
			       0, true, 0, 0, 0, 4, &out2);

	/*
	 * Nested call inside C1 must use C1's side (remote=false), not C2's.
	 * While waiting for the nested reply, dcp_v26_link_call() also pumps
	 * and replies to the already-queued C2, then C1 finishes and replies.
	 */
	KUNIT_EXPECT_EQ(test, dcp_v26_link_pump(&ctx->link, 0, v26_nested_cb, ctx), 0);
	KUNIT_EXPECT_TRUE(test, ctx->saw_nested_call);
	KUNIT_EXPECT_FALSE(test, apple_dcp_link_message_is_remote(ctx->nested_msg));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(out1), 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(out2), 0xabcdef01U);
	KUNIT_EXPECT_FALSE(test, dcp_v26_link_failed(&ctx->link));
	KUNIT_EXPECT_EQ(test, ctx->link.callback_count, 0U);
	KUNIT_EXPECT_EQ(test, ctx->link.event_count, 0U);
}

static void dcp_v26_link_start_cleanup_test(struct kunit *test)
{
	struct v26_link_test_ctx *ctx;

	/* Pre-INIT failure (invalid DVA) must free the DMA buffer. */
	ctx = v26_link_test_init_ctx(test, "v26-link-start-dva", false);
	ctx->alloc_dva = BIT_ULL(48);
	KUNIT_EXPECT_EQ(test, dcp_v26_link_start(&ctx->link), -ERANGE);
	KUNIT_EXPECT_EQ(test, ctx->free_count, 1U);
	KUNIT_EXPECT_NULL(test, ctx->link.rpc);
	KUNIT_EXPECT_EQ(test, ctx->link.rpc_dva, (dma_addr_t)0);

	/* Pre-INIT failure (start_ep error) must free the DMA buffer. */
	ctx = v26_link_test_init_ctx(test, "v26-link-start-ep", false);
	ctx->alloc_dva = 0x100000;
	ctx->start_ep_ret = -EIO;
	KUNIT_EXPECT_EQ(test, dcp_v26_link_start(&ctx->link), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->free_count, 1U);
	KUNIT_EXPECT_NULL(test, ctx->link.rpc);
	KUNIT_EXPECT_EQ(test, ctx->link.rpc_dva, (dma_addr_t)0);

	/* Post-start send failure must mark the link failed. */
	ctx = v26_link_test_init_ctx(test, "v26-link-start-send", false);
	ctx->alloc_dva = 0x100000;
	ctx->send_ret = -EIO;
	KUNIT_EXPECT_EQ(test, dcp_v26_link_start(&ctx->link), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp_v26_link_failed(&ctx->link));

	/* Bad READY handshake message must mark the link failed. */
	ctx = v26_link_test_init_ctx(test, "v26-link-start-ready", false);
	ctx->alloc_dva = 0x100000;
	ctx->send_bad_ready = true;
	KUNIT_EXPECT_EQ(test, dcp_v26_link_start(&ctx->link), -EPROTO);
	KUNIT_EXPECT_TRUE(test, dcp_v26_link_failed(&ctx->link));
}

static void dcp_v26_link_callback_depth_limit_test(struct kunit *test)
{
	struct v26_link_test_ctx *ctx = v26_link_test_init_ctx(test, "v26-link-depth", true);

	v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 1),
			       0, false, 0, 0, 0, 4, NULL);
	ctx->link.callback_depth = DCP_V26_LINK_MAX_CALLBACKS;
	ctx->link.handling[0] = 0x1234ULL;

	KUNIT_EXPECT_EQ(test, dcp_v26_link_pump(&ctx->link, 0, v26_fifo_cb, ctx), -EPROTO);
	KUNIT_EXPECT_EQ(test, ctx->link.callback_depth, DCP_V26_LINK_MAX_CALLBACKS);

	dcp_v26_link_reset(&ctx->link);
	KUNIT_EXPECT_EQ(test, ctx->link.callback_depth, 0U);
	KUNIT_EXPECT_EQ(test, ctx->link.handling[0], 0ULL);
}

static void dcp_v26_link_set_idle_work_null_test(struct kunit *test)
{
	struct v26_link_test_ctx *ctx = v26_link_test_init_ctx(test, "v26-link-idle-null", true);

	v26_link_test_queue_cb(test, &ctx->link, DCP_V26_TAG('D', 1),
			       0, false, 0, 0, 0, 4, NULL);
	KUNIT_ASSERT_EQ(test, ctx->link.event_count, 1U);

	/* Clearing idle_work while events are queued must not dereference NULL. */
	dcp_v26_link_set_idle_work(&ctx->link, NULL);
	KUNIT_EXPECT_NULL(test, ctx->link.idle_work);
	dcp_v26_link_reset(&ctx->link);
}

static struct kunit_case dcp_v26_link_cases[] = {
	KUNIT_CASE(dcp_v26_link_multi_callback_fifo_test),
	KUNIT_CASE(dcp_v26_link_nested_call_side_test),
	KUNIT_CASE(dcp_v26_link_start_cleanup_test),
	KUNIT_CASE(dcp_v26_link_callback_depth_limit_test),
	KUNIT_CASE(dcp_v26_link_set_idle_work_null_test),
	{}
};

static struct kunit_suite dcp_v26_link_suite = {
	.name = "dcp-v26-link",
	.test_cases = dcp_v26_link_cases,
};

kunit_test_suite(dcp_v26_link_suite);
