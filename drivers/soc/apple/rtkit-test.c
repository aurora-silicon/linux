// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple RTKit IPC library. Included by rtkit.c.
 *
 * The tests drive the receive handlers with messages a co-processor would
 * send and check the replies. apple_rtkit_send_message() is redirected to a
 * static stub just before the mailbox write, so its crashed and running
 * checks still run; shared buffers come from a fake shmem_setup_ep. No
 * mailbox, IOMMU or MMIO is touched.
 */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/kmsg_dump.h>
#include <linux/pm_runtime.h>
#include <linux/soc/apple/dcp-v27-sleep.h>

#define RTK_TEST_MAX_SENT 32
#define RTK_TEST_IOVA_BASE 0x10000000
#define RTK_TEST_MAX_I2A 40
#define RTK_TEST_LOG FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG)

struct rtk_test_msg {
	u8 ep;
	u64 msg;
};

/* A message the co-processor posts, seen by the poll numbered @at or a later one. */
struct rtk_test_i2a {
	struct apple_mbox_msg msg;
	unsigned int at;
};

struct rtk_test_ctx {
	struct kunit *test;
	struct apple_rtkit *rtk;
	struct apple_rtkit_ops ops;

	struct rtk_test_msg sent[RTK_TEST_MAX_SENT];
	unsigned int n_sent;

	unsigned int n_setup;
	unsigned int n_destroy;
	u8 setup_ep;
	struct apple_rtkit_shmem setup_req;
	int setup_ret;
	dma_addr_t next_iova;
	/* Written to each new buffer, as a log the firmware already wrote. */
	const void *prefill;
	size_t prefill_len;

	unsigned int n_detected;
	unsigned int n_crashed;
	size_t crashed_size;
	u32 crashed_fourcc;

	unsigned int n_syslog;
	char syslog_ctx[24];
	char syslog_msg[64];

	unsigned int n_recv;
	u8 recv_ep;
	u64 recv_msg;

	int send_ret;
	u8 ioreport_fill;
	void (*on_send)(struct rtk_test_ctx *ctx, u8 ep, u64 message);

	/*
	 * The polled idle's mailbox: the co-processor's send FIFO, and room in
	 * its receive FIFO, tx_room messages (< 0 unlimited) until the poll
	 * numbered tx_open_at, after which there is always room. Requests for
	 * IDLE are acknowledged from the next poll.
	 */
	struct apple_mbox mbox;
	struct rtk_test_i2a i2a[RTK_TEST_MAX_I2A];
	unsigned int n_i2a, i2a_next;
	int tx_room;
	unsigned int tx_open_at;
	unsigned int n_polls, n_ready, n_ready_unlocked;
	struct apple_mbox_msg tx[RTK_TEST_MAX_SENT];
	unsigned int n_tx;
	/*
	 * What it sends after the IOP IDLE's acknowledgment: n_logs logs, one every log_every
	 * polls, and IDLE_NOTIFY after last_msg_after polls, 0 for none.
	 */
	unsigned int n_logs, log_every, last_msg_after;
	/* Its CPU's control and status words */
	u32 cpu[2];
	/* Idled from process context instead, see rtk_test_idle_on_send() */
	struct work_struct last_msg, busy;
	bool notifies, notified, armed, busy_after_stop, run_at_off;
	/* Where rtk_test_logged() starts */
	struct kmsg_dump_iter log;

	/* The saved lane's firmware, see rtk_test_saved_post(). */
	unsigned int saved_state, saved_delay;
	bool saved_log, saved_silent, saved_event_behind;
};

static int rtk_test_send(struct apple_rtkit *rtk, u8 ep, u64 message,
			 struct completion *completion, bool atomic)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	if (ctx->n_sent < RTK_TEST_MAX_SENT) {
		ctx->sent[ctx->n_sent].ep = ep;
		ctx->sent[ctx->n_sent].msg = message;
	}
	ctx->n_sent++;
	if (ctx->send_ret)
		return ctx->send_ret;
	if (ctx->on_send)
		ctx->on_send(ctx, ep, message);
	return 0;
}

static int rtk_test_shmem_setup(void *cookie, u8 ep, struct apple_rtkit_shmem *bfr)
{
	struct rtk_test_ctx *ctx = cookie;

	ctx->n_setup++;
	ctx->setup_ep = ep;
	ctx->setup_req = *bfr;
	if (ctx->setup_ret)
		return ctx->setup_ret;

	bfr->buffer = kunit_kzalloc(ctx->test, bfr->size, GFP_KERNEL);
	if (!bfr->buffer)
		return -ENOMEM;
	if (ctx->prefill)
		memcpy(bfr->buffer, ctx->prefill, min(ctx->prefill_len, bfr->size));
	if (bfr->iova) {
		/* A buffer the co-processor placed at its own address. */
		bfr->is_mapped = true;
	} else {
		bfr->iova = ctx->next_iova;
		ctx->next_iova += SZ_1M;
	}
	return 0;
}

static void rtk_test_shmem_destroy(void *cookie, struct apple_rtkit_shmem *bfr)
{
	struct rtk_test_ctx *ctx = cookie;

	ctx->n_destroy++;
}

/* The real acknowledgment work would send past the stubs; the tests run it themselves. */
static void rtk_test_sync_ack_queued(struct work_struct *work)
{
}

static void rtk_test_crash_detected(void *cookie)
{
	struct rtk_test_ctx *ctx = cookie;

	KUNIT_EXPECT_EQ(ctx->test, ctx->n_detected, ctx->n_crashed);
	KUNIT_EXPECT_FALSE(ctx->test, ctx->rtk->crashed);
	ctx->n_detected++;
}

static void rtk_test_crashed(void *cookie, const void *crashlog, size_t size)
{
	struct rtk_test_ctx *ctx = cookie;

	ctx->n_crashed++;
	KUNIT_EXPECT_EQ(ctx->test, ctx->n_detected, ctx->n_crashed);
	ctx->crashed_size = size;
	ctx->crashed_fourcc = 0;
	if (crashlog && size >= sizeof(u32))
		memcpy(&ctx->crashed_fourcc, crashlog, sizeof(u32));
}

static bool rtk_test_syslog_is_debug(void *cookie, const char *context,
				     const char *message)
{
	struct rtk_test_ctx *ctx = cookie;

	ctx->n_syslog++;
	strscpy(ctx->syslog_ctx, context, sizeof(ctx->syslog_ctx));
	strscpy(ctx->syslog_msg, message, sizeof(ctx->syslog_msg));
	return true;
}

static void rtk_test_recv(void *cookie, u8 endpoint, u64 message)
{
	struct rtk_test_ctx *ctx = cookie;

	ctx->n_recv++;
	ctx->recv_ep = endpoint;
	ctx->recv_msg = message;
}

static int rtk_test_init(struct kunit *test)
{
	struct rtk_test_ctx *ctx;
	struct apple_rtkit_private *priv;
	struct apple_rtkit *rtk;
	struct device *dev;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	priv = kunit_kzalloc(test, sizeof(*priv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, priv);
	rtk = &priv->rtk;
	dev = kunit_device_register(test, "apple-rtkit-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ctx->test = test;
	ctx->rtk = rtk;
	ctx->next_iova = RTK_TEST_IOVA_BASE;
	ctx->ops.crash_detected = rtk_test_crash_detected;
	ctx->ops.crashed = rtk_test_crashed;
	ctx->ops.recv_message = rtk_test_recv;
	ctx->ops.shmem_setup_ep = rtk_test_shmem_setup;
	ctx->ops.shmem_destroy = rtk_test_shmem_destroy;
	ctx->ops.syslog_is_debug = rtk_test_syslog_is_debug;

	rtk->dev = dev;
	rtk->cookie = ctx;
	rtk->ops = &ctx->ops;
	rtk->handshake_timeout_ms = APPLE_RTKIT_HANDSHAKE_TIMEOUT_MS;
	init_completion(&rtk->epmap_completion);
	init_completion(&rtk->coreanalytics_completion);
	init_completion(&rtk->ioreport_completion);
	init_completion(&rtk->iop_pwr_ack_completion);
	init_completion(&rtk->ap_pwr_ack_completion);
	init_completion(&rtk->strict_idle_done);
	mutex_init(&rtk->ioreport_lock);
	spin_lock_init(&rtk->ioreport_state_lock);
	rtk->ioreport_state = APPLE_RTKIT_IOREPORT_IDLE;
	rtk->ioreport_timeout_ms = APPLE_RTKIT_IOREPORT_TIMEOUT_MS;
	INIT_KFIFO(rtk->sync_ack_fifo);
	INIT_WORK(&rtk->sync_ack_work, rtk_test_sync_ack_queued);
	INIT_KFIFO(rtk->m5_saved.deferred);
	INIT_DELAYED_WORK(&rtk->crashlog_late_work, apple_rtkit_crashlog_late);
	rtk->wq = alloc_ordered_workqueue("apple-rtkit-test", 0);
	KUNIT_ASSERT_NOT_NULL(test, rtk->wq);

	kunit_activate_static_stub(test, apple_rtkit_send_message, rtk_test_send);
	test->priv = ctx;
	return 0;
}

static void rtk_test_exit(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	cancel_delayed_work_sync(&rtk->crashlog_late_work);
	cancel_work_sync(&rtk->sync_ack_work);
	destroy_workqueue(rtk->wq);
	kfree(rtk->syslog_msg_buffer);
}

static u64 rtk_test_mgmt(u8 type, u64 payload)
{
	return FIELD_PREP(APPLE_RTKIT_MGMT_TYPE, type) | payload;
}

static u64 rtk_test_hello(unsigned int min_ver, unsigned int max_ver)
{
	return rtk_test_mgmt(APPLE_RTKIT_MGMT_HELLO,
			     FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MINVER, min_ver) |
			     FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MAXVER, max_ver));
}

static u64 rtk_test_epmap(u32 base, u32 bitmap, bool last)
{
	return rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP,
			     FIELD_PREP(APPLE_RTKIT_MGMT_EPMAP_BASE, base) |
			     FIELD_PREP(APPLE_RTKIT_MGMT_EPMAP_BITMAP, bitmap) |
			     (last ? APPLE_RTKIT_MGMT_EPMAP_LAST : 0));
}

static u64 rtk_test_startep(u8 ep)
{
	return rtk_test_mgmt(APPLE_RTKIT_MGMT_STARTEP,
			     FIELD_PREP(APPLE_RTKIT_MGMT_STARTEP_EP, ep) |
			     APPLE_RTKIT_MGMT_STARTEP_FLAG);
}

static u64 rtk_test_buffer_request(u8 type, size_t size, u64 iova)
{
	return FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, type) |
	       FIELD_PREP(APPLE_RTKIT_BUFFER_REQUEST_SIZE, size >> 12) |
	       FIELD_PREP(APPLE_RTKIT_BUFFER_REQUEST_IOVA, iova);
}

static void rtk_test_expect_sent(struct kunit *test, unsigned int i, u8 ep, u64 msg)
{
	struct rtk_test_ctx *ctx = test->priv;

	KUNIT_ASSERT_LT(test, i, ctx->n_sent);
	KUNIT_ASSERT_LT(test, i, RTK_TEST_MAX_SENT);
	KUNIT_EXPECT_EQ(test, ctx->sent[i].ep, ep);
	KUNIT_EXPECT_EQ(test, ctx->sent[i].msg, msg);
}

static void rtk_test_hello_accepts_supported(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 reply12 = rtk_test_mgmt(APPLE_RTKIT_MGMT_HELLO_REPLY,
				    FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MINVER, 12) |
				    FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MAXVER, 12));

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(11, 12), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->version, 12);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT, reply12);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->epmap_completion));

	/* A newer remote maximum settles on the highest version supported here. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(11, 14), false, 0);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_MGMT, reply12);

	/* Both ends of the supported range are accepted alone. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(12, 12), false, 0);
	rtk_test_expect_sent(test, 2, APPLE_RTKIT_EP_MGMT, reply12);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(1, 11), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->version, 11);
	rtk_test_expect_sent(test, 3, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_HELLO_REPLY,
					   FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MINVER, 11) |
					   FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MAXVER, 11)));
	KUNIT_EXPECT_EQ(test, rtk->boot_result, 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->epmap_completion));
}

static void rtk_test_hello_rejects_unsupported(struct kunit *test)
{
	static const struct { unsigned int min, max; } bad[] = {
		{ 13, 14 },	/* minimum too new */
		{ 9, 10 },	/* maximum too old */
	};
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	int i;

	for (i = 0; i < ARRAY_SIZE(bad); i++) {
		reinit_completion(&rtk->epmap_completion);
		rtk->boot_result = 0;
		rtk->version = 0;
		apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
					rtk_test_hello(bad[i].min, bad[i].max), false, 0);
		KUNIT_EXPECT_EQ_MSG(test, rtk->boot_result, -EINVAL, "range %u..%u",
				    bad[i].min, bad[i].max);
		KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
		KUNIT_EXPECT_EQ(test, rtk->version, 0);
	}
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_hello_client_version(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	ctx->ops.protocol_version = 11;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(11, 12), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->version, 11);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_HELLO_REPLY,
					   FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MINVER, 11) |
					   FIELD_PREP(APPLE_RTKIT_MGMT_HELLO_MAXVER, 11)));

	/* The client's exact version outside the remote range aborts the boot. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_hello(12, 12), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->boot_result, -EINVAL);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
}

static void rtk_test_epmap_starts_system_endpoints(struct kunit *test)
{
	static const u8 started[] = { 1, 2, 3, 4, 8, 0xa };
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	/* mgmt, crashlog, syslog, debug, ioreport, 5 (unknown), 7, oslog, tracekit */
	u32 bitmap = BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(4) | BIT(5) |
		     BIT(7) | BIT(8) | BIT(0xa);
	int i;

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_epmap(0, bitmap, true),
				false, 0);

	for (i = 0; i < 32; i++)
		KUNIT_EXPECT_EQ_MSG(test, apple_rtkit_has_endpoint(rtk, i),
				    !!(bitmap & BIT(i)), "endpoint %d", i);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1 + ARRAY_SIZE(started));
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP_REPLY,
					   APPLE_RTKIT_MGMT_EPMAP_LAST));
	for (i = 0; i < ARRAY_SIZE(started); i++) {
		rtk_test_expect_sent(test, 1 + i, APPLE_RTKIT_EP_MGMT,
				     rtk_test_startep(started[i]));
		KUNIT_EXPECT_TRUE(test, apple_rtkit_endpoint_started(rtk, started[i]));
	}
	/* Neither management, an unknown system endpoint nor CoreAnalytics. */
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, 0));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, 5));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, 7));
	KUNIT_EXPECT_EQ(test, rtk->boot_result, 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
}

static void rtk_test_epmap_multipart(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_epmap(0, BIT(0) | BIT(2), false), false, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP_REPLY,
					   APPLE_RTKIT_MGMT_EPMAP_REPLY_MORE));
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->epmap_completion));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, 2));

	/* The second part: endpoints 0x20 and 0x37 are application endpoints. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_epmap(1, BIT(0) | BIT(0x17), true), false, 0);
	KUNIT_EXPECT_TRUE(test, apple_rtkit_has_endpoint(rtk, 0x20));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_has_endpoint(rtk, 0x37));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_has_endpoint(rtk, 1));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_has_endpoint(rtk, 0x17));
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 3);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP_REPLY,
					   FIELD_PREP(APPLE_RTKIT_MGMT_EPMAP_BASE, 1) |
					   APPLE_RTKIT_MGMT_EPMAP_LAST));
	/* Only system endpoints are started by RTKit itself. */
	rtk_test_expect_sent(test, 2, APPLE_RTKIT_EP_MGMT, rtk_test_startep(2));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, 0x20));
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
}

static void rtk_test_epmap_flags(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	ctx->ops.flags = APPLE_RTKIT_NEEDS_COREANALYTICS | APPLE_RTKIT_EARLY_CRASHLOG;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_epmap(0, BIT(0) | BIT(1) | BIT(7), true), false, 0);

	/* The crash log is started before the map is acknowledged, and only once. */
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 3);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT, rtk_test_startep(1));
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP_REPLY,
					   APPLE_RTKIT_MGMT_EPMAP_LAST));
	rtk_test_expect_sent(test, 2, APPLE_RTKIT_EP_MGMT, rtk_test_startep(7));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_endpoint_started(rtk, 7));
}

static void rtk_test_epmap_retained(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	rtk->retained_wake = true;
	set_bit(1, rtk->started);
	set_bit(2, rtk->started);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_epmap(0, BIT(0) | BIT(1) | BIT(2) | BIT(4), true),
				false, 0);
	/* The started endpoints are echoed and nothing is started again. */
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_EPMAP_REPLY,
					   BIT(1) | BIT(2) | APPLE_RTKIT_MGMT_EPMAP_LAST));
	KUNIT_EXPECT_EQ(test, rtk->boot_result, 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));

	/* A started endpoint missing from the map fails the wake. */
	reinit_completion(&rtk->epmap_completion);
	set_bit(4 + 32, rtk->started);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_epmap(1, BIT(0), true), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->boot_result, -EPROTO);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
}

static void rtk_test_power_acks(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	KUNIT_EXPECT_FALSE(test, apple_rtkit_is_running(rtk));
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK,
					      APPLE_RTKIT_PWR_STATE_ON), false, 0);
	KUNIT_EXPECT_EQ(test, rtk->iop_power_state, APPLE_RTKIT_PWR_STATE_ON);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->iop_pwr_ack_completion));
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->ap_pwr_ack_completion));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_is_running(rtk));

	/* Bits above the 16-bit state field are not part of the state. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_AP_PWR_STATE_ACK,
					      BIT_ULL(40) | APPLE_RTKIT_PWR_STATE_ON),
				false, 0);
	KUNIT_EXPECT_EQ(test, rtk->ap_power_state, APPLE_RTKIT_PWR_STATE_ON);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->ap_pwr_ack_completion));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_is_running(rtk));

	rtk->crashed = true;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_is_running(rtk));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_is_crashed(rtk));
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_retained_quiesced(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 quiesced = rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK,
				     APPLE_RTKIT_PWR_STATE_QUIESCED);

	rtk->retained_wake = true;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, quiesced, false, 0);
	/* One ON request, and still waiting for ON. */
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE,
					   APPLE_RTKIT_PWR_STATE_ON));
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->iop_pwr_ack_completion));

	/* A second QUIESCED is not asked again: it fails the wake. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, quiesced, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
	KUNIT_EXPECT_EQ(test, rtk->boot_result, -EPROTO);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->iop_pwr_ack_completion));
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->epmap_completion));
}

static void rtk_test_idle_notify(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	rtk->strict_idle_waiting = true;
	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_IDLE;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_IDLE;
	/* A nonzero argument is not the idle notification. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 1), false, 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->strict_idle_done));
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 0), false, 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->strict_idle_done));

	/* Unknown management messages are dropped without a reply. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, rtk_test_mgmt(0x3f, 0), false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_send_checks(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	set_bit(0x20, rtk->endpoints);
	/* Application endpoints need a running co-processor. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_send_message(rtk, 0x20, 0x1234, NULL, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_rtkit_start_ep(rtk, 0x20), -EINVAL);
	/* An undiscovered endpoint cannot be started. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_start_ep(rtk, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);

	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	KUNIT_EXPECT_EQ(test, apple_rtkit_send_message(rtk, 0x20, 0x1234, NULL, false), 0);
	KUNIT_EXPECT_EQ(test, apple_rtkit_start_ep(rtk, 0x20), 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2);
	rtk_test_expect_sent(test, 0, 0x20, 0x1234);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_MGMT, rtk_test_startep(0x20));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_endpoint_started(rtk, 0x20));

	/* Nothing is sent to a crashed co-processor, not even management. */
	rtk->crashed = true;
	KUNIT_EXPECT_EQ(test, apple_rtkit_send_message(rtk, 0, 0, NULL, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2);
}

static void rtk_test_endpoint_timeout(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u8 ep = APPLE_RTKIT_APP_ENDPOINT_START;

	rtk->mbox = &ctx->mbox;
	mutex_init(&ctx->mbox.lifecycle_lock);
	spin_lock_init(&ctx->mbox.rx_lock);
	raw_spin_lock_init(&ctx->mbox.rx_hw_lock);
	ctx->mbox.cookie = rtk;
	set_bit(ep, rtk->endpoints);
	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;

	ctx->send_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_rtkit_start_ep(rtk, ep), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, ep));
	ctx->send_ret = 0;
	rtk->shutting_down = true;
	KUNIT_EXPECT_EQ(test, apple_rtkit_start_ep(rtk, ep), -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
	rtk->shutting_down = false;
	KUNIT_ASSERT_EQ(test, apple_rtkit_start_ep(rtk, ep), 0);
	KUNIT_EXPECT_TRUE(test, apple_rtkit_endpoint_started(rtk, ep));

	apple_rtkit_reset_session(rtk, false, false);
	KUNIT_EXPECT_FALSE(test, apple_rtkit_endpoint_started(rtk, ep));
	KUNIT_EXPECT_FALSE(test, apple_rtkit_has_endpoint(rtk, ep));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_endpoint_started(rtk, APPLE_RTKIT_EP_MGMT));
}

static void rtk_test_buffer_timeout(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0);

	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	ctx->send_ret = -ETIMEDOUT;
	apple_rtkit_crashlog_rx(rtk, req);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, 0U);
	ctx->send_ret = 0;
	apple_rtkit_crashlog_rx(rtk, req);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, SZ_4K);
}

static void rtk_test_kdebug_address(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 get = FIELD_PREP(APPLE_RTKIT_KDEBUG_TYPE, APPLE_RTKIT_KDEBUG_GET_BUFFER) | 16;

	/* Only the second allocation exceeds the 48-bit address field. */
	ctx->next_iova = BIT_ULL(48) - SZ_1M;
	apple_rtkit_kdebug_rx(rtk, get);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
	KUNIT_EXPECT_EQ(test, rtk->kdebug_buffer1.size, 0U);
	ctx->next_iova = RTK_TEST_IOVA_BASE;
	apple_rtkit_kdebug_rx(rtk, get);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 3U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
}

static void rtk_test_app_endpoint_dispatch(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	apple_rtkit_rx_dispatch(rtk, 0x37, 0xdeadbeefcafeull, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_recv, 1);
	KUNIT_EXPECT_EQ(test, ctx->recv_ep, 0x37);
	KUNIT_EXPECT_EQ(test, ctx->recv_msg, 0xdeadbeefcafeull);

	/* Nothing is delivered once teardown has started. */
	rtk->shutting_down = true;
	apple_rtkit_rx_dispatch(rtk, 0x37, 1, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_recv, 1);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_buffer_reply(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_8K, 0);

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_setup, 1);
	KUNIT_EXPECT_EQ(test, ctx->setup_ep, APPLE_RTKIT_EP_IOREPORT);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.size, SZ_8K);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.iova, 0);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.size, SZ_8K);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.iova, RTK_TEST_IOVA_BASE);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_IOREPORT,
			     rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_8K,
						     RTK_TEST_IOVA_BASE));

	/* An identical request is answered again without a new buffer. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 1);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2);
	KUNIT_EXPECT_EQ(test, ctx->sent[1].msg, ctx->sent[0].msg);

	/* A changed geometry is refused while the buffer is live. */
	req = rtk_test_buffer_request(1, SZ_16K, 0);
	KUNIT_EXPECT_EQ(test, apple_rtkit_common_rx_get_buffer(rtk, &rtk->ioreport_buffer,
							       APPLE_RTKIT_EP_IOREPORT, req),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.size, SZ_8K);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 1);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2);

	/* ioreport's two unknown notifications are echoed, others dropped. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 0x8) | 0x55, false, 0);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 0xc), false, 0);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 0x9), false, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 4);
	rtk_test_expect_sent(test, 2, APPLE_RTKIT_EP_IOREPORT,
			     FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 0x8) | 0x55);
	rtk_test_expect_sent(test, 3, APPLE_RTKIT_EP_IOREPORT,
			     FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 0xc));
}

static void rtk_test_buffer_request_invalid(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req;

	/* A zero size is never set up. */
	req = rtk_test_buffer_request(1, 0, 0);
	KUNIT_EXPECT_EQ(test, apple_rtkit_common_rx_get_buffer(rtk, &rtk->ioreport_buffer,
							       APPLE_RTKIT_EP_IOREPORT, req),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 0);

	/* A failed setup leaves no buffer behind and sends no reply. */
	ctx->setup_ret = -ENOMEM;
	req = rtk_test_buffer_request(1, SZ_4K, 0);
	KUNIT_EXPECT_EQ(test, apple_rtkit_common_rx_get_buffer(rtk, &rtk->syslog_buffer,
							       APPLE_RTKIT_EP_SYSLOG, req),
			-ENOMEM);
	KUNIT_EXPECT_EQ(test, rtk->syslog_buffer.size, 0);
	ctx->setup_ret = 0;

	/* Without a setup callback, a placed buffer cannot be mapped. */
	ctx->ops.shmem_setup_ep = NULL;
	req = rtk_test_buffer_request(1, SZ_4K, 0x8000);
	KUNIT_EXPECT_EQ(test, apple_rtkit_common_rx_get_buffer(rtk, &rtk->ioreport_buffer,
							       APPLE_RTKIT_EP_IOREPORT, req),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.size, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_buffer_reply_address(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0);

	/* A truncated address would direct firmware to a different buffer. */
	ctx->next_iova = BIT_ULL(44);
	apple_rtkit_ioreport_rx(rtk, req);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.size, 0U);

	ctx->next_iova = BIT_ULL(44) - SZ_4K;
	apple_rtkit_ioreport_rx(rtk, req);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_RTKIT_BUFFER_REQUEST_IOVA, ctx->sent[0].msg),
			BIT_ULL(44) - SZ_4K);

	/* A failed repeat must preserve the buffer already visible to firmware. */
	ctx->send_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_rtkit_common_rx_get_buffer(rtk, &rtk->ioreport_buffer,
							       APPLE_RTKIT_EP_IOREPORT, req),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_buffer.iova, BIT_ULL(44) - SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
}

static void rtk_test_crashlog_signed_iova(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	const u64 iova = 0xffffffae00000000ULL;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_8K, 0);

	/* The GPU allocates the crash log in IOVA_KERN_RTKIT_RANGE. */
	ctx->ops.flags |= APPLE_RTKIT_SIGNED_IOVA;
	ctx->next_iova = iova;
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);

	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_CRASHLOG, req | 0xfae00000000ULL);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.iova, iova);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, SZ_8K);
	KUNIT_EXPECT_FALSE(test, rtk->crashlog_buffer.is_mapped);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 0U);
}

static void rtk_test_buffer_range(struct kunit *test)
{
	static const struct {
		u64 iova;
		unsigned int flags;
	} invalid[] = {
		{ RTK_TEST_IOVA_BASE + 1, 0 },
		{ BIT_ULL(44) - SZ_4K, 0 },
		{ 0xffffffae00000000ULL, 0 },
		{ 0xffffffae00000001ULL, APPLE_RTKIT_SIGNED_IOVA },
		{ 0xffefffae00000000ULL, APPLE_RTKIT_SIGNED_IOVA },
		{ ~GENMASK_ULL(43, 0), APPLE_RTKIT_SIGNED_IOVA },
		{ BIT_ULL(43) - SZ_4K, APPLE_RTKIT_SIGNED_IOVA },
		{ BIT_ULL(43), APPLE_RTKIT_SIGNED_IOVA },
		{ U64_MAX - SZ_4K + 1, APPLE_RTKIT_SIGNED_IOVA },
	};
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct apple_rtkit_shmem *bfr = &rtk->ioreport_buffer;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_8K, 0);
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(invalid); i++) {
		ctx->ops.flags = invalid[i].flags;
		ctx->next_iova = invalid[i].iova;
		ret = apple_rtkit_common_rx_get_buffer(rtk, bfr, APPLE_RTKIT_EP_IOREPORT, req);
		KUNIT_EXPECT_EQ_MSG(test, ret, -ERANGE, "iova %#llx", invalid[i].iova);
		KUNIT_EXPECT_EQ(test, bfr->size, 0U);
		KUNIT_EXPECT_EQ(test, ctx->n_destroy, i + 1);
		KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	}

	/* The last two pages fit exactly, including the byte at U64_MAX. */
	ctx->ops.flags = APPLE_RTKIT_SIGNED_IOVA;
	ctx->next_iova = U64_MAX - SZ_8K + 1;
	ret = apple_rtkit_common_rx_get_buffer(rtk, bfr, APPLE_RTKIT_EP_IOREPORT, req);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_IOREPORT, req | (BIT_ULL(44) - SZ_8K));
}

static void rtk_test_buffer_size(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit_shmem bfr = { .iova = RTK_TEST_IOVA_BASE };
	u8 ep = APPLE_RTKIT_EP_CRASHLOG;

	bfr.size = SZ_1M - SZ_4K;
	KUNIT_EXPECT_TRUE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
	bfr.size++;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
	bfr.size = SZ_1M;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
	/* Shifting the count into its field first would lose this bit. */
	bfr.size = BIT(BITS_PER_LONG - 1);
	KUNIT_EXPECT_FALSE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));

	ep = APPLE_RTKIT_EP_OSLOG;
	bfr.size = SZ_1M - 1;
	KUNIT_EXPECT_TRUE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
	bfr.size++;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
	bfr.iova = BIT_ULL(48) - SZ_4K;
	bfr.size = SZ_4K + 1;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_buffer_fits(ctx->rtk, ep, &bfr));
}

static void rtk_test_oslog_signed_iova(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	u64 req = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_BUFFER_REQUEST) |
		  FIELD_PREP(APPLE_RTKIT_OSLOG_SIZE, SZ_8K);

	ctx->ops.flags |= APPLE_RTKIT_SIGNED_IOVA;
	ctx->next_iova = 0xffffffae00000000ULL;
	apple_rtkit_oslog_rx(ctx->rtk, req);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG, req | 0xffae00000ULL);
}

static void rtk_test_oslog_address(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req;

	/* OSLog encodes a 36-bit page number, regardless of kernel page size. */
	req = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_BUFFER_REQUEST) |
	      FIELD_PREP(APPLE_RTKIT_OSLOG_SIZE, SZ_4K);
	ctx->next_iova = RTK_TEST_IOVA_BASE + 1;
	apple_rtkit_oslog_rx(rtk, req);
	ctx->next_iova = BIT_ULL(48);
	apple_rtkit_oslog_rx(rtk, req);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 2U);
	KUNIT_EXPECT_EQ(test, rtk->oslog_buffer.size, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);

	ctx->next_iova = BIT_ULL(48) - SZ_4K;
	apple_rtkit_oslog_rx(rtk, req);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(APPLE_RTKIT_OSLOG_IOVA, ctx->sent[0].msg),
			BIT_ULL(36) - 1);
}

static void rtk_test_placed_buffers(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(1, SZ_16K, 0xabc000);

	/* A placed buffer is acknowledged with its request, unchanged. */
	ctx->ops.flags = APPLE_RTKIT_COPROC_PLACES_BUFFERS;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.iova, 0xabc000);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.size, SZ_16K);
	KUNIT_EXPECT_TRUE(test, rtk->ioreport_buffer.is_mapped);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_IOREPORT, req);

	/* A firmware-owned log buffer is taken as it is, unmapped and unanswered. */
	ctx->ops.flags = APPLE_RTKIT_FIRMWARE_OWNED_LOGS;
	req = rtk_test_buffer_request(1, SZ_8K, 0xdef000);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 1);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
	KUNIT_EXPECT_TRUE(test, rtk->syslog_buffer.is_mapped);
	KUNIT_EXPECT_NULL(test, rtk->syslog_buffer.buffer);
	KUNIT_EXPECT_EQ(test, rtk->syslog_buffer.iova, 0xdef000);
	KUNIT_EXPECT_EQ(test, rtk->syslog_buffer.size, SZ_8K);

	/* Its records are still acknowledged, without being read. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG),
				false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2);
	KUNIT_EXPECT_EQ(test, ctx->n_syslog, 0);
}

static void rtk_test_oslog_buffer_request(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_BUFFER_REQUEST) |
		  FIELD_PREP(APPLE_RTKIT_OSLOG_SIZE, SZ_16K);

	/* oslog carries its size unshifted and its IOVA in 4 KiB pages. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_OSLOG, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->setup_ep, APPLE_RTKIT_EP_OSLOG);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.size, SZ_16K);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.iova, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG,
			     FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_BUFFER_REQUEST) |
			     FIELD_PREP(APPLE_RTKIT_OSLOG_SIZE, SZ_16K) |
			     FIELD_PREP(APPLE_RTKIT_OSLOG_IOVA, RTK_TEST_IOVA_BASE >> 12));

	apple_rtkit_free_buffer(rtk, &rtk->oslog_buffer);
	req = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_BUFFER_REQUEST) |
	      FIELD_PREP(APPLE_RTKIT_OSLOG_SIZE, SZ_8K) |
	      FIELD_PREP(APPLE_RTKIT_OSLOG_IOVA, 0x12345);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_OSLOG, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.size, SZ_8K);
	KUNIT_EXPECT_EQ(test, ctx->setup_req.iova, 0x12345000);
	KUNIT_EXPECT_EQ(test, rtk->oslog_buffer.iova, 0x12345000);
}

/* Builds a syslog ring of four entries with a 0x40-byte message each. */
static void rtk_test_syslog_setup(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	size_t entry_size = 0x20 + 0x40;
	u8 *entry;

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG,
				rtk_test_buffer_request(1, SZ_8K, 0), false, 0);
	KUNIT_ASSERT_NOT_NULL(test, rtk->syslog_buffer.buffer);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_INIT) |
				FIELD_PREP(APPLE_RTKIT_SYSLOG_N_ENTRIES, 4) |
				FIELD_PREP(APPLE_RTKIT_SYSLOG_MSG_SIZE, 0x40), false, 0);
	KUNIT_ASSERT_NOT_NULL(test, rtk->syslog_msg_buffer);
	KUNIT_ASSERT_EQ(test, rtk->syslog_n_entries, 4);
	KUNIT_ASSERT_EQ(test, rtk->syslog_msg_size, 0x40);

	entry = rtk->syslog_buffer.buffer + 1 * entry_size;
	strscpy(entry + 8, "ctx", 24);
	strscpy(entry + 8 + 24, "hello rtkit \r\n", 0x40);
	/* Entry 4 is past the ring the firmware described, but inside the buffer. */
	entry = rtk->syslog_buffer.buffer + 4 * entry_size;
	strscpy(entry + 8, "stale", 24);
	strscpy(entry + 8 + 24, "not a record", 0x40);
	ctx->n_sent = 0;
}

static void rtk_test_syslog_log(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 log1 = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 1;

	rtk_test_syslog_setup(test);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, log1, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_syslog, 1);
	KUNIT_EXPECT_STREQ(test, ctx->syslog_ctx, "ctx");
	/* Trailing whitespace is cropped. */
	KUNIT_EXPECT_STREQ(test, ctx->syslog_msg, "hello rtkit");
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_SYSLOG, log1);
}

static void rtk_test_syslog_index_range(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 log4 = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 4;
	u64 log_ff = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 0xff;

	rtk_test_syslog_setup(test);
	/* Records past the ring are not read, but still acknowledged. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, log4, false, 0);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, log_ff, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_syslog, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_SYSLOG, log4);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_SYSLOG, log_ff);
}

static void rtk_test_syslog_no_geometry(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 log0 = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG);

	rtk_test_syslog_setup(test);
	/* A zero-sized INIT drops the message buffer rather than kzalloc(0). */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_INIT) |
				FIELD_PREP(APPLE_RTKIT_SYSLOG_N_ENTRIES, 4), false, 0);
	KUNIT_EXPECT_NULL(test, rtk->syslog_msg_buffer);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, log0, false, 0);

	/* An inherited session cannot read the ring either. */
	rtk->syslog_inherited = true;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_SYSLOG, log0, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_syslog, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2);
}

static void rtk_test_kdebug(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 get = FIELD_PREP(APPLE_RTKIT_KDEBUG_TYPE, APPLE_RTKIT_KDEBUG_GET_BUFFER);

	rtk->sync_syslog_ack = true;
	/* No entries, and more than the cap, are refused before any setup. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_DEBUG, get, false, 0);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_DEBUG,
				get | FIELD_PREP(APPLE_RTKIT_KDEBUG_DATA,
						 APPLE_RTKIT_KDEBUG_BUF0_MAX /
						 APPLE_RTKIT_KDEBUG_ENTRY_SIZE + 1), false, 0);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_DEBUG,
				get | APPLE_RTKIT_KDEBUG_DATA, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);

	/* 16 entries round up to one aligned buffer, plus the fixed second one. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_DEBUG,
				get | FIELD_PREP(APPLE_RTKIT_KDEBUG_DATA, 16), false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 2);
	KUNIT_EXPECT_EQ(test, rtk->kdebug_buffer0.size, APPLE_RTKIT_KDEBUG_BUF_ALIGN);
	KUNIT_EXPECT_EQ(test, rtk->kdebug_buffer1.size, APPLE_RTKIT_KDEBUG_BUF1_SIZE);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_DEBUG,
			     FIELD_PREP(APPLE_RTKIT_KDEBUG_TYPE, APPLE_RTKIT_KDEBUG_SET_BUFFER0) |
			     RTK_TEST_IOVA_BASE);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_DEBUG,
			     FIELD_PREP(APPLE_RTKIT_KDEBUG_TYPE, APPLE_RTKIT_KDEBUG_SET_BUFFER1) |
			     (RTK_TEST_IOVA_BASE + SZ_1M));

	/* A repeated request of the same size reuses both buffers. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_DEBUG,
				get | FIELD_PREP(APPLE_RTKIT_KDEBUG_DATA, 16), false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 2);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 4);
}

static void rtk_test_coreanalytics_encoding(struct kunit *test)
{
	u64 req, expected, reply;
	u32 count;

	req = APPLE_RTKIT_CA_UNIT_4K | FIELD_PREP(APPLE_RTKIT_CA_COUNT, 3);
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_size(req), 0x3000);
	req = APPLE_RTKIT_CA_UNIT_1M | FIELD_PREP(APPLE_RTKIT_CA_COUNT, 2);
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_size(req), 0x200000);
	/* Without a unit there is no size. */
	req = FIELD_PREP(APPLE_RTKIT_CA_COUNT, 2);
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_size(req), 0);

	KUNIT_ASSERT_EQ(test, apple_rtkit_coreanalytics_reply(0x3000, 0x40000, &reply), 0);
	expected = FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_BUFFER_REPLY) |
		   FIELD_PREP(APPLE_RTKIT_CA_COUNT, 3) | APPLE_RTKIT_CA_UNIT_4K | 0x40000;
	KUNIT_EXPECT_EQ(test, reply, expected);
	/* A partial unit rounds up; a megabyte or more counts in megabytes. */
	KUNIT_ASSERT_EQ(test, apple_rtkit_coreanalytics_reply(0x2001, 0, &reply), 0);
	count = FIELD_GET(APPLE_RTKIT_CA_COUNT, reply);
	KUNIT_EXPECT_EQ(test, count, 3U);
	KUNIT_ASSERT_EQ(test, apple_rtkit_coreanalytics_reply(0x180000, 0, &reply), 0);
	count = FIELD_GET(APPLE_RTKIT_CA_COUNT, reply);
	KUNIT_EXPECT_EQ(test, count, 2U);
	KUNIT_EXPECT_TRUE(test, reply & APPLE_RTKIT_CA_UNIT_1M);
	KUNIT_EXPECT_FALSE(test, reply & APPLE_RTKIT_CA_UNIT_4K);

	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_reply(0, 0, &reply), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_reply(0x1000, BIT_ULL(44), &reply),
			-EINVAL);
	/* 256 MiB needs a count of 256, which the 8-bit field cannot hold. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_reply(SZ_256M, 0, &reply), -EINVAL);
}

static void rtk_test_coreanalytics_timeout(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_BUFFER_REQUEST) |
		  APPLE_RTKIT_CA_UNIT_4K | FIELD_PREP(APPLE_RTKIT_CA_COUNT, 1);

	ctx->send_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_get_buffer(rtk, req), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->coreanalytics_completion));
	ctx->send_ret = 0;
	KUNIT_EXPECT_EQ(test, apple_rtkit_coreanalytics_get_buffer(rtk, req), 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->coreanalytics_completion));
}

static void rtk_test_coreanalytics_rx(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_BUFFER_REQUEST) |
		  APPLE_RTKIT_CA_UNIT_4K | FIELD_PREP(APPLE_RTKIT_CA_COUNT, 4);
	u64 event = FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_EVENT) |
		    FIELD_PREP(APPLE_RTKIT_CA_EVENT_ID, 0x1234) | 0xff;

	/* A client that asks for CoreAnalytics, as the PMP does. */
	ctx->ops.flags = APPLE_RTKIT_NEEDS_COREANALYTICS;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_COREANALYTICS, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->setup_ep, APPLE_RTKIT_EP_COREANALYTICS);
	KUNIT_EXPECT_EQ(test, rtk->coreanalytics_buffer.size, 0x4000);
	KUNIT_EXPECT_TRUE(test, completion_done(&rtk->coreanalytics_completion));
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_COREANALYTICS,
			     FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_BUFFER_REPLY) |
			     APPLE_RTKIT_CA_UNIT_4K | FIELD_PREP(APPLE_RTKIT_CA_COUNT, 4) |
			     RTK_TEST_IOVA_BASE);

	/* A duplicate request never replaces the live buffer. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_COREANALYTICS, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 1);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);

	/* An event is acknowledged with its ID only. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_COREANALYTICS, event, false, 0);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_COREANALYTICS,
			     FIELD_PREP(APPLE_RTKIT_CA_TYPE, APPLE_RTKIT_CA_EVENT_ACK) |
			     FIELD_PREP(APPLE_RTKIT_CA_EVENT_ID, 0x1234));
}

static void rtk_test_crashlog_handshake_then_crash(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0);
	struct apple_rtkit_crashlog_header *hdr;

	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	/* In a handshaked session the first message is the buffer request. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_detected, 0U);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 0);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, SZ_4K);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_CRASHLOG,
			     rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K,
						     RTK_TEST_IOVA_BASE));

	/* The firmware writes a log, then reports the crash. */
	hdr = rtk->crashlog_buffer.buffer;
	hdr->fourcc = APPLE_RTKIT_CRASHLOG_HEADER_FOURCC;
	hdr->size = sizeof(*hdr);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_EXPECT_EQ(test, ctx->crashed_size, SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx->crashed_fourcc, APPLE_RTKIT_CRASHLOG_HEADER_FOURCC);

	/* Unknown crashlog messages are ignored; a crashed IOP gets no messages. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG,
				FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, 2), false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_EXPECT_EQ(test, apple_rtkit_send_message(rtk, APPLE_RTKIT_EP_MGMT, 0, NULL, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1);
}

static void rtk_test_crashlog_retained_reinit_then_crash(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct apple_mbox mbox = {};
	struct apple_rtkit_crashlog_header *hdr;
	u64 req = rtk_test_buffer_request(1, SZ_8K, 0);

	mutex_init(&mbox.lifecycle_lock);
	spin_lock_init(&mbox.rx_lock);
	raw_spin_lock_init(&mbox.rx_hw_lock);
	rtk->mbox = &mbox;

	/* Initial boot allocates and replies with the crashlog buffer. */
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->started);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_ASSERT_EQ(test, rtk->crashlog_buffer.size, (size_t)SZ_8K);
	KUNIT_ASSERT_EQ(test, ctx->n_setup, 1U);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 1U);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);

	/* Fill the retained buffer with non-header poison, as G13G does. */
	memset(rtk->crashlog_buffer.buffer, 0xef, rtk->crashlog_buffer.size);

	/* Ordinary retained reinit (e.g. NVMe S2R) does not arm crashlog_retained. */
	apple_rtkit_reset_session(rtk, true, false);
	KUNIT_EXPECT_FALSE(test, rtk->crashlog_retained);

	/* Cold restart retaining buffers marks the host-allocated buffer as awaiting request. */
	apple_rtkit_expect_retained_crashlog(rtk);
	KUNIT_EXPECT_TRUE(test, rtk->crashlog_retained);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->started);

	/* Restarted firmware re-requests ep=1; RTKit replies with the retained IOVA. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_detected, 0U);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_setup, 1U);
	KUNIT_EXPECT_FALSE(test, rtk->crashlog_retained);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2U);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_CRASHLOG,
			     rtk_test_buffer_request(1, SZ_8K,
						     RTK_TEST_IOVA_BASE));

	/* Firmware-owned crashlog buffers (no CPU mapping) are never treated as re-requested. */
	hdr = rtk->crashlog_buffer.buffer;
	rtk->crashlog_buffer.buffer = NULL;
	rtk->crashlog_buffer.iomem = NULL;
	apple_rtkit_expect_retained_crashlog(rtk);
	KUNIT_EXPECT_FALSE(test, rtk->crashlog_retained);

	/* Restore CPU mapping; a later message on ep=1 reports a real crash as usual. */
	rtk->crashlog_buffer.buffer = hdr;
	hdr->fourcc = APPLE_RTKIT_CRASHLOG_HEADER_FOURCC;
	hdr->size = sizeof(*hdr);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->crashed_fourcc, APPLE_RTKIT_CRASHLOG_HEADER_FOURCC);
}

static void rtk_test_crashlog_retained_cleared_on_iop_on(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct apple_mbox mbox = {};
	u64 req = rtk_test_buffer_request(1, SZ_8K, 0);
	u64 iop_on = rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK,
				   FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE,
					      APPLE_RTKIT_PWR_STATE_ON));

	mutex_init(&mbox.lifecycle_lock);
	spin_lock_init(&mbox.rx_lock);
	raw_spin_lock_init(&mbox.rx_hw_lock);
	rtk->mbox = &mbox;

	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->started);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	memset(rtk->crashlog_buffer.buffer, 0xef, rtk->crashlog_buffer.size);

	apple_rtkit_reset_session(rtk, true, false);
	apple_rtkit_expect_retained_crashlog(rtk);
	KUNIT_ASSERT_TRUE(test, rtk->crashlog_retained);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->started);

	/*
	 * Warm-resumed firmware (e.g. ANS fw_sleep) reaches IOP ON without
	 * re-requesting ep=1: crashlog_retained clears so a later ep=1 crash
	 * without a header still reports as a crash.
	 */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, iop_on, false, 0);
	KUNIT_EXPECT_FALSE(test, rtk->crashlog_retained);

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, req, false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
}

static void rtk_test_crashlog_report_only(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct apple_rtkit_crashlog_header log = {
		.fourcc = APPLE_RTKIT_CRASHLOG_HEADER_FOURCC,
		.size = sizeof(log),
	};

	/*
	 * An undiscovered crashlog endpoint only reports crashes; the client's
	 * setup maps the buffer, which already holds the log.
	 */
	ctx->prefill = &log;
	ctx->prefill_len = sizeof(log);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG,
				rtk_test_buffer_request(1, SZ_4K, 0x7000), false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_EXPECT_EQ(test, ctx->crashed_size, SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx->crashed_fourcc, APPLE_RTKIT_CRASHLOG_HEADER_FOURCC);
}

/* A CLHE header, a Ctim section with a timestamp and the closing CLHE. */
static const u32 rtk_test_crashlog[] = {
	APPLE_RTKIT_CRASHLOG_HEADER_FOURCC, 0, 72, 0, 0, 0, 0, 0,
	0x4374696d, 0, 0, 24, 1234, 0,
	APPLE_RTKIT_CRASHLOG_HEADER_FOURCC, 0, 0, 16,
};

static void rtk_test_crashlog_failed_echo(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	u64 msg = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0x7000);

	ctx->ops.flags |= APPLE_RTKIT_COPROC_PLACES_BUFFERS;
	ctx->prefill = rtk_test_crashlog;
	ctx->prefill_len = sizeof(rtk_test_crashlog);
	ctx->send_ret = -ETIMEDOUT;
	apple_rtkit_rx_dispatch(ctx->rtk, APPLE_RTKIT_EP_CRASHLOG, msg, false, 0);

	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_CRASHLOG, msg);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->crashed_size, SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx->crashed_fourcc, APPLE_RTKIT_CRASHLOG_HEADER_FOURCC);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&ctx->rtk->crashlog_late_work));
}

static void rtk_test_crashlog_startup_timeout(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 msg = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0x7000);

	/* A log left over from an earlier session is not a crash notification. */
	set_bit(APPLE_RTKIT_EP_CRASHLOG, rtk->endpoints);
	ctx->ops.flags |= APPLE_RTKIT_COPROC_PLACES_BUFFERS;
	ctx->prefill = rtk_test_crashlog;
	ctx->prefill_len = sizeof(rtk_test_crashlog);
	ctx->send_ret = -ETIMEDOUT;
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);

	ctx->send_ret = 0;
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, SZ_4K);
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 0U);
}

static void rtk_test_crashlog_map_retry(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 msg = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0x7000);

	ctx->setup_ret = -ENOMEM;
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_ASSERT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));

	ctx->setup_ret = 0;
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_ASSERT_EQ(test, rtk->crashlog_buffer.size, SZ_4K);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&rtk->crashlog_late_work));

	/* Firmware writes the log without sending another notice. */
	memcpy(rtk->crashlog_buffer.buffer, rtk_test_crashlog, sizeof(rtk_test_crashlog));
	flush_delayed_work(&rtk->crashlog_late_work);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
}

static void rtk_test_crashlog_poll_budget(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 msg = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0x7000);

	apple_rtkit_crashlog_rx(rtk, msg);
	rtk->crashlog_late_polls = APPLE_RTKIT_CRASHLOG_LATE_POLLS - 1;
	apple_rtkit_crashlog_rx(rtk, msg);
	flush_delayed_work(&rtk->crashlog_late_work);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_late_polls, APPLE_RTKIT_CRASHLOG_LATE_POLLS);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));

	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
}

static void rtk_test_crashlog_unreadable(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	/* A buffer holding no log yet: the crash is reported without one. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG,
				rtk_test_buffer_request(1, SZ_4K, 0x7000), false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_EXPECT_EQ(test, ctx->crashed_size, 0);
	/* A second notice must not restart recovery while the log is pending. */
	apple_rtkit_crashlog_rx(rtk, rtk_test_buffer_request(1, SZ_4K, 0x7000));
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	/* ...and the log is looked for again later. */
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&rtk->crashlog_late_work));
	cancel_delayed_work_sync(&rtk->crashlog_late_work);
}

static void rtk_test_crashlog_duplicate(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 msg = rtk_test_buffer_request(APPLE_RTKIT_CRASHLOG_CRASH, SZ_4K, 0x7000);

	ctx->ops.flags |= APPLE_RTKIT_FIRMWARE_OWNED_CRASHLOG;
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_ASSERT_EQ(test, ctx->n_crashed, 1U);
	apple_rtkit_crashlog_rx(rtk, msg);
	KUNIT_EXPECT_EQ(test, ctx->n_detected, 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
}

static void rtk_test_crashlog_no_mapping(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	/* No setup callback and no IOMMU domain: the crash is still reported. */
	ctx->ops.shmem_setup_ep = NULL;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG,
				rtk_test_buffer_request(1, SZ_4K, 0x7000), false, 0);
	KUNIT_EXPECT_TRUE(test, rtk->crashed);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_EXPECT_EQ(test, ctx->crashed_size, 0);
	KUNIT_EXPECT_EQ(test, rtk->crashlog_buffer.size, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_crashlog_header_valid(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct apple_rtkit_crashlog_header *hdr;
	u32 *words;

	rtk->crashlog_buffer.size = 0x100;
	rtk->crashlog_buffer.buffer = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rtk->crashlog_buffer.buffer);
	hdr = rtk->crashlog_buffer.buffer;

	KUNIT_EXPECT_FALSE(test, apple_rtkit_crashlog_header_valid(rtk));
	hdr->fourcc = APPLE_RTKIT_CRASHLOG_HEADER_FOURCC;
	hdr->size = 0x100;
	KUNIT_EXPECT_TRUE(test, apple_rtkit_crashlog_header_valid(rtk));
	hdr->size = 0x101;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_crashlog_header_valid(rtk));
	hdr->size = sizeof(*hdr) - 1;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_crashlog_header_valid(rtk));

	/* A container is valid when its current record leads to a log. */
	words = rtk->crashlog_buffer.buffer;
	memset(words, 0, 0x100);
	words[0] = APPLE_RTKIT_CRASHLOG_CONTAINER_FOURCC;
	words[1] = 0x200;	/* version 2 */
	words[2] = 0x100;	/* size */
	words[3] = 0x41;	/* current id */
	words[4] = 1;		/* one record */
	/* record 0 at 0x14: id (u64), unknown (u64), offset (u32) */
	words[5] = 0x41;
	words[9] = 0x80;
	hdr = rtk->crashlog_buffer.buffer + 0x80;
	hdr->fourcc = APPLE_RTKIT_CRASHLOG_HEADER_FOURCC;
	hdr->size = 0x80;
	KUNIT_EXPECT_TRUE(test, apple_rtkit_crashlog_header_valid(rtk));
	words[3] = 0x42;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_crashlog_header_valid(rtk));

	/* Too small for a header at all. */
	rtk->crashlog_buffer.size = sizeof(*hdr) - 1;
	KUNIT_EXPECT_FALSE(test, apple_rtkit_crashlog_header_valid(rtk));
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0);
}

static void rtk_test_ioreport_reply_on_send(struct rtk_test_ctx *ctx, u8 ep,
					    u64 message)
{
	struct apple_rtkit *rtk = ctx->rtk;
	u64 reply = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE,
			       APPLE_RTKIT_IOREPORT_SAMPLE);

	if (ep != APPLE_RTKIT_EP_IOREPORT ||
	    FIELD_GET(APPLE_RTKIT_SYSLOG_TYPE, message) !=
	    APPLE_RTKIT_IOREPORT_SAMPLE)
		return;

	memset(rtk->ioreport_buffer.buffer, ctx->ioreport_fill,
	       rtk->ioreport_buffer.size);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, reply, false, 0);
}

static void rtk_test_ioreport_setup_buffer(struct kunit *test,
					   struct rtk_test_ctx *ctx)
{
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0);

	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	KUNIT_ASSERT_EQ(test, apple_rtkit_ioreport_size(rtk), (size_t)SZ_4K);
	KUNIT_ASSERT_NOT_NULL(test, rtk->ioreport_buffer.buffer);
}

static void rtk_test_ioreport_snapshot_ok(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 sample = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE,
				APPLE_RTKIT_IOREPORT_SAMPLE);
	u8 dst[64] = {};
	size_t len = 0;

	rtk_test_ioreport_setup_buffer(test, ctx);
	ctx->ioreport_fill = 0x5a;
	ctx->on_send = rtk_test_ioreport_reply_on_send;

	KUNIT_ASSERT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			0);
	KUNIT_EXPECT_EQ(test, len, sizeof(dst));
	KUNIT_EXPECT_EQ(test, dst[0], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, dst[sizeof(dst) - 1], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_IDLE);
	KUNIT_ASSERT_EQ(test, ctx->n_sent, 2U);
	rtk_test_expect_sent(test, 1, APPLE_RTKIT_EP_IOREPORT, sample);
}

static void rtk_test_ioreport_late_reply_rejected_until_drained(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 sample = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE,
				APPLE_RTKIT_IOREPORT_SAMPLE);
	u8 dst[64] = {};
	size_t len = 0;

	rtk_test_ioreport_setup_buffer(test, ctx);
	rtk->ioreport_timeout_ms = 20;
	memset(rtk->ioreport_buffer.buffer, 0x11, rtk->ioreport_buffer.size);

	/* Request A times out and remains pending in flight. */
	KUNIT_EXPECT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_TIMED_OUT);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);

	/* Request B is rejected without sending another sample while A is pending. */
	KUNIT_EXPECT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			-EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_TIMED_OUT);

	/* Late reply for A drains the pending state without completing a waiter. */
	memset(rtk->ioreport_buffer.buffer, 0x22, rtk->ioreport_buffer.size);
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, sample, false, 0);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_IDLE);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->ioreport_completion));

	/* Request C now sends a fresh sample and receives C's own data. */
	ctx->ioreport_fill = 0x33;
	ctx->on_send = rtk_test_ioreport_reply_on_send;
	KUNIT_ASSERT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			0);
	KUNIT_EXPECT_EQ(test, len, sizeof(dst));
	KUNIT_EXPECT_EQ(test, dst[0], (u8)0x33);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 3U);
	rtk_test_expect_sent(test, 2, APPLE_RTKIT_EP_IOREPORT, sample);
}

static void rtk_test_ioreport_unsolicited_reply_and_send_error(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 sample = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE,
				APPLE_RTKIT_IOREPORT_SAMPLE);
	u8 dst[64] = {};
	size_t len = 0;

	rtk_test_ioreport_setup_buffer(test, ctx);
	rtk->ioreport_timeout_ms = 20;

	/* An unsolicited reply while idle must not arm the completion. */
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, sample, false, 0);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_IDLE);
	KUNIT_EXPECT_FALSE(test, completion_done(&rtk->ioreport_completion));

	/* A failed send must restore idle state so later requests proceed. */
	ctx->send_ret = -EIO;
	KUNIT_EXPECT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			-EIO);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_IDLE);

	/* With no reply, a subsequent request still times out rather than completing early. */
	ctx->send_ret = 0;
	KUNIT_EXPECT_EQ(test,
			apple_rtkit_ioreport_snapshot(rtk, dst, sizeof(dst), &len),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, rtk->ioreport_state, APPLE_RTKIT_IOREPORT_TIMED_OUT);
}

struct rtk_test_ioreport_publish_state {
	struct apple_rtkit *rtk;
	struct work_struct work;
	struct completion lock_held;
	struct completion reply_sent;
	struct completion rx_done;
	size_t seen_size;
	int seen_snap_ret;
	bool saw_reply;
	bool worker_saw_reply;
	bool saw_done_while_locked;
	size_t size_while_locked;
	void *buf_while_locked;
};

static struct rtk_test_ioreport_publish_state *rtk_test_ioreport_pub_state;

static void rtk_test_ioreport_observe_on_send(struct rtk_test_ctx *ctx, u8 ep,
					      u64 message)
{
	struct rtk_test_ioreport_publish_state *st = rtk_test_ioreport_pub_state;
	u8 dst[16] = {};
	size_t len = 0;

	if (!st || ep != APPLE_RTKIT_EP_IOREPORT ||
	    FIELD_GET(APPLE_RTKIT_SYSLOG_TYPE, message) !=
	    APPLE_RTKIT_BUFFER_REQUEST)
		return;

	st->saw_reply = true;
	st->seen_size = apple_rtkit_ioreport_size(ctx->rtk);
	st->seen_snap_ret = apple_rtkit_ioreport_snapshot(ctx->rtk, dst,
							  sizeof(dst), &len);
}

static void rtk_test_ioreport_signal_on_send(struct rtk_test_ctx *ctx, u8 ep,
					     u64 message)
{
	struct rtk_test_ioreport_publish_state *st = rtk_test_ioreport_pub_state;

	if (!st || ep != APPLE_RTKIT_EP_IOREPORT ||
	    FIELD_GET(APPLE_RTKIT_SYSLOG_TYPE, message) !=
	    APPLE_RTKIT_BUFFER_REQUEST)
		return;

	complete(&st->reply_sent);
}

static void rtk_test_ioreport_lock_holder(struct work_struct *work)
{
	struct rtk_test_ioreport_publish_state *st =
		container_of(work, struct rtk_test_ioreport_publish_state, work);
	struct apple_rtkit *rtk = st->rtk;

	mutex_lock(&rtk->ioreport_lock);
	complete(&st->lock_held);

	st->worker_saw_reply =
		wait_for_completion_timeout(&st->reply_sent, HZ * 5) != 0;
	/* Give the RX path time to race if it publishes without ioreport_lock. */
	msleep(20);
	st->saw_done_while_locked = completion_done(&st->rx_done);
	st->size_while_locked = READ_ONCE(rtk->ioreport_buffer.size);
	st->buf_while_locked = READ_ONCE(rtk->ioreport_buffer.buffer);

	mutex_unlock(&rtk->ioreport_lock);
}

static void rtk_test_ioreport_no_premature_publish(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_ioreport_publish_state st = {
		.seen_size = SIZE_MAX,
	};
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0);

	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ioreport_timeout_ms = 20;
	rtk_test_ioreport_pub_state = &st;
	ctx->on_send = rtk_test_ioreport_observe_on_send;

	/*
	 * A failed mailbox reply must free the newly allocated buffer and
	 * leave no IOReport buffer published.
	 */
	ctx->send_ret = -EIO;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_destroy, 1U);
	KUNIT_EXPECT_EQ(test, apple_rtkit_ioreport_size(rtk), 0UL);
	KUNIT_EXPECT_NULL(test, rtk->ioreport_buffer.buffer);

	/*
	 * Before the mailbox reply completes, readers must not observe the
	 * buffer; once the reply succeeds, it is published for readers.
	 */
	ctx->send_ret = 0;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	rtk_test_ioreport_pub_state = NULL;

	KUNIT_ASSERT_TRUE(test, st.saw_reply);
	KUNIT_EXPECT_EQ(test, st.seen_size, 0UL);
	KUNIT_EXPECT_EQ(test, st.seen_snap_ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_rtkit_ioreport_size(rtk), (size_t)SZ_4K);
	KUNIT_EXPECT_NOT_NULL(test, rtk->ioreport_buffer.buffer);
}

static void rtk_test_ioreport_publish_serialized_with_lock(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_ioreport_publish_state st = {
		.rtk = rtk,
		.size_while_locked = SIZE_MAX,
	};
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0);
	bool held;

	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;

	init_completion(&st.lock_held);
	init_completion(&st.reply_sent);
	init_completion(&st.rx_done);
	rtk_test_ioreport_pub_state = &st;
	ctx->on_send = rtk_test_ioreport_signal_on_send;

	INIT_WORK_ONSTACK(&st.work, rtk_test_ioreport_lock_holder);
	queue_work(system_dfl_wq, &st.work);

	held = wait_for_completion_timeout(&st.lock_held, HZ * 5) != 0;
	KUNIT_ASSERT_TRUE(test, held);

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);
	complete(&st.rx_done);

	flush_work(&st.work);
	destroy_work_on_stack(&st.work);
	rtk_test_ioreport_pub_state = NULL;

	/* While ioreport_lock is held, publication must wait instead of racing. */
	KUNIT_ASSERT_TRUE(test, st.worker_saw_reply);
	KUNIT_EXPECT_FALSE(test, st.saw_done_while_locked);
	KUNIT_EXPECT_EQ(test, st.size_while_locked, 0UL);
	KUNIT_EXPECT_NULL(test, st.buf_while_locked);

	KUNIT_EXPECT_EQ(test, apple_rtkit_ioreport_size(rtk), (size_t)SZ_4K);
	KUNIT_EXPECT_NOT_NULL(test, rtk->ioreport_buffer.buffer);
}

static void rtk_test_ioreport_placed_buffer_published(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 req = rtk_test_buffer_request(APPLE_RTKIT_BUFFER_REQUEST, SZ_4K, 0x8000);

	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_IOREPORT, req, false, 0);

	/* A placed buffer requiring no reply must still be published. */
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	KUNIT_EXPECT_TRUE(test, rtk->ioreport_buffer.is_mapped);
	KUNIT_EXPECT_EQ(test, apple_rtkit_ioreport_size(rtk), (size_t)SZ_4K);
}

static bool rtk_test_polled_ready(struct apple_rtkit *rtk)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	ctx->n_ready++;
	/* Read as true without lockdep. */
	if (!lockdep_is_held_type(&ctx->mbox.rx_lock, -1))
		ctx->n_ready_unlocked++;
	return ctx->tx_room != 0;
}

static void rtk_test_i2a(struct rtk_test_ctx *ctx, unsigned int at, u8 ep, u64 msg)
{
	KUNIT_ASSERT_LT(ctx->test, ctx->n_i2a, RTK_TEST_MAX_I2A);
	ctx->i2a[ctx->n_i2a].msg.msg0 = msg;
	ctx->i2a[ctx->n_i2a].msg.msg1 = ep;
	ctx->i2a[ctx->n_i2a].at = at;
	ctx->n_i2a++;
}

static int rtk_test_polled_tx(struct apple_rtkit *rtk, struct apple_mbox_msg msg)
{
	struct rtk_test_ctx *ctx = rtk->cookie;
	u8 type = FIELD_GET(APPLE_RTKIT_MGMT_TYPE, msg.msg0);
	unsigned int state = FIELD_GET(APPLE_RTKIT_MGMT_PWR_STATE, msg.msg0);
	unsigned int i;

	/* Only ever sent into room: a full FIFO would have the provider spin. */
	KUNIT_EXPECT_NE(ctx->test, ctx->tx_room, 0);
	if (ctx->tx_room > 0)
		ctx->tx_room--;
	if (ctx->n_tx < RTK_TEST_MAX_SENT)
		ctx->tx[ctx->n_tx] = msg;
	ctx->n_tx++;

	if (msg.msg1 == APPLE_RTKIT_EP_MGMT && type == APPLE_RTKIT_MGMT_SET_AP_PWR_STATE)
		rtk_test_i2a(ctx, ctx->n_polls + 1, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_AP_PWR_STATE_ACK,
					   FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE, state)));
	else if (msg.msg1 == APPLE_RTKIT_EP_MGMT && type == APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE)
		rtk_test_i2a(ctx, ctx->n_polls + 1, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK,
					   FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE, state)));

	if (msg.msg1 != APPLE_RTKIT_EP_MGMT || type != APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE)
		return 0;
	for (i = 1; i <= ctx->n_logs; i++)
		rtk_test_i2a(ctx, ctx->n_polls + 1 + i * ctx->log_every, APPLE_RTKIT_EP_SYSLOG,
			     RTK_TEST_LOG);
	if (ctx->last_msg_after)
		rtk_test_i2a(ctx, ctx->n_polls + 1 + ctx->last_msg_after, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 0));
	return 0;
}

static void rtk_test_polled_poll(struct apple_rtkit *rtk)
{
	struct rtk_test_ctx *ctx = rtk->cookie;
	struct apple_mbox *mbox = &ctx->mbox;
	unsigned long flags;

	ctx->n_polls++;
	if (ctx->tx_open_at && ctx->n_polls >= ctx->tx_open_at)
		ctx->tx_room = -1;
	spin_lock_irqsave(&mbox->rx_lock, flags);
	while (ctx->i2a_next < ctx->n_i2a && ctx->i2a[ctx->i2a_next].at <= ctx->n_polls)
		mbox->rx(mbox, ctx->i2a[ctx->i2a_next++].msg, mbox->cookie);
	spin_unlock_irqrestore(&mbox->rx_lock, flags);
}

/* A message the live receive interrupt delivers, under rx_lock as the mailbox does. */
static void rtk_test_deliver(struct rtk_test_ctx *ctx, u8 ep, u64 msg)
{
	struct apple_mbox_msg m = { .msg0 = msg, .msg1 = ep };
	unsigned long flags;

	spin_lock_irqsave(&ctx->mbox.rx_lock, flags);
	ctx->mbox.rx(&ctx->mbox, m, ctx->mbox.cookie);
	spin_unlock_irqrestore(&ctx->mbox.rx_lock, flags);
}

/* What the acknowledgment work would send, through the send stub. */
static void rtk_test_sync_ack_run(struct apple_rtkit *rtk)
{
	cancel_work_sync(&rtk->sync_ack_work);
	apple_rtkit_sync_ack_work(&rtk->sync_ack_work);
}

static void rtk_test_polled_setup(struct kunit *test, int tx_room)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	mutex_init(&ctx->mbox.lifecycle_lock);
	spin_lock_init(&ctx->mbox.rx_lock);
	raw_spin_lock_init(&ctx->mbox.rx_hw_lock);
	ctx->mbox.cookie = rtk;
	rtk->mbox = &ctx->mbox;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	INIT_KFIFO(rtk->polled_echoes);
	ctx->tx_room = tx_room;
	kunit_activate_static_stub(test, apple_rtkit_polled_ready, rtk_test_polled_ready);
	kunit_activate_static_stub(test, apple_rtkit_polled_tx, rtk_test_polled_tx);
	kunit_activate_static_stub(test, apple_rtkit_polled_poll, rtk_test_polled_poll);
}

static void rtk_test_polled_begin(struct apple_rtkit *rtk)
{
	unsigned long flags;

	local_irq_save(flags);
	apple_rtkit_polled_begin(rtk);
	local_irq_restore(flags);
}

static int rtk_test_polled_ap_idle(struct apple_rtkit *rtk)
{
	unsigned long flags;
	unsigned int us;
	int ret;

	local_irq_save(flags);
	ret = apple_rtkit_polled_ap_idle(rtk, &us);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);
	return ret;
}

static void rtk_test_expect_tx(struct kunit *test, unsigned int i, u8 ep, u64 msg)
{
	struct rtk_test_ctx *ctx = test->priv;

	KUNIT_ASSERT_LT(test, i, ctx->n_tx);
	KUNIT_EXPECT_EQ(test, ctx->tx[i].msg1, (u32)ep);
	KUNIT_EXPECT_EQ(test, ctx->tx[i].msg0, msg);
}

static u64 rtk_test_ap_idle_request(void)
{
	return rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_AP_PWR_STATE,
			     FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE, APPLE_RTKIT_PWR_STATE_IDLE));
}

/* A notification that came with the send FIFO full is echoed once there is room. */
static void rtk_test_polled_echo_waits_for_room(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 note = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN1) | 0x1234;
	ktime_t start;

	rtk_test_polled_setup(test, 0);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_IOREPORT, note);

	start = ktime_get();
	rtk_test_polled_begin(rtk);
	/* Queued, not dropped, and the callback looked for room once rather than spinning. */
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), start), 50);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_ready, 1U);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 1U);

	ctx->tx_open_at = 4;
	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 2U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_IOREPORT, note);
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());
	KUNIT_EXPECT_EQ(test, rtk->ap_power_state, APPLE_RTKIT_PWR_STATE_IDLE);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, rtk->polled_echo_err, 0);
}

static void rtk_test_send_after_echo(struct rtk_test_ctx *ctx, u8 ep, u64 message)
{
	KUNIT_EXPECT_NE(ctx->test, ctx->tx_room, 0);
	KUNIT_EXPECT_EQ(ctx->test, ctx->n_tx, 1U);
	KUNIT_EXPECT_TRUE(ctx->test, kfifo_is_empty(&ctx->rtk->polled_echoes));
}

/* A request without a reply must still wait for room and outstanding echoes. */
static void rtk_test_polled_send_waits_for_room(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 note = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN1) | 9;
	unsigned long flags;
	int ret;

	rtk_test_polled_setup(test, 0);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_IOREPORT, note);
	ctx->tx_open_at = 4;
	ctx->on_send = rtk_test_send_after_echo;

	local_irq_save(flags);
	apple_rtkit_polled_begin(rtk);
	ret = apple_rtkit_polled_send(rtk, 0x20, 0x1234);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	KUNIT_EXPECT_EQ(test, ret, 0);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_IOREPORT, note);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, 0x20, 0x1234);
}

/*
 * Echoes queued across a full FIFO go in the order they were owed, including
 * one that arrives just as room opens, and then the acknowledged IOP IDLE.
 */
static void rtk_test_polled_echo_fifo_order(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 syslog = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 1;
	u64 oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 2;
	u64 legend = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN2) | 3;
	u64 late = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN1) | 4;
	u64 iop_idle = rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE,
				     FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE,
						APPLE_RTKIT_PWR_STATE_IDLE));
	unsigned long flags;
	unsigned int us = 0;
	int ret;

	rtk_test_polled_setup(test, 0);
	rtk->oslog_echo = true;
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG, syslog);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_OSLOG, oslog);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_IOREPORT, legend);
	/* Seen by the poll that also opens room: it must still queue behind the others. */
	rtk_test_i2a(ctx, 3, APPLE_RTKIT_EP_IOREPORT, late);
	ctx->tx_open_at = 3;

	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 3U);

	local_irq_save(flags);
	ret = apple_rtkit_polled_iop_idle(rtk, &us);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 5U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_SYSLOG, syslog);
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_OSLOG, oslog);
	rtk_test_expect_tx(test, 2, APPLE_RTKIT_EP_IOREPORT, legend);
	rtk_test_expect_tx(test, 3, APPLE_RTKIT_EP_IOREPORT, late);
	rtk_test_expect_tx(test, 4, APPLE_RTKIT_EP_MGMT, iop_idle);
	KUNIT_EXPECT_EQ(test, rtk->iop_power_state, APPLE_RTKIT_PWR_STATE_IDLE);
}

/* More echoes owed than the queue holds: the idle fails at once, sending nothing. */
static void rtk_test_polled_echo_overflow(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	unsigned int i, n;

	rtk_test_polled_setup(test, 0);
	n = kfifo_size(&rtk->polled_echoes) + 1;
	for (i = 0; i < n; i++)
		rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG,
			     FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | i);

	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), n - 1);
	KUNIT_EXPECT_EQ(test, rtk->polled_echo_err, -ENOSPC);

	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), -ENOSPC);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_polls, 1U);

	/* The next session starts clean. */
	ctx->tx_room = -1;
	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, rtk->polled_echo_err, 0);
	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), 0);
}

/* A FIFO that stays full times the idle out within its bound, the echo still owed. */
static void rtk_test_polled_echo_tx_stuck(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 note = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 7;
	ktime_t start;

	rtk_test_polled_setup(test, 0);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG, note);
	rtk_test_polled_begin(rtk);

	start = ktime_get();
	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), -ETIMEDOUT);
	KUNIT_EXPECT_LT(test, ktime_ms_delta(ktime_get(), start), 2000);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_polls, APPLE_RTKIT_POLLED_LOOPS + 1U);

	/* The firmware is still running: the echo goes to the acknowledgment work. */
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->sync_ack_fifo), 1U);
	rtk_test_sync_ack_run(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_SYSLOG, note);
}

/*
 * A counter owed from before the session and a notification the live
 * interrupt brings as it begins are both queued, under rx_lock and oldest
 * first, then echoed in that order.
 */
static void rtk_test_polled_begin_owed_and_rx(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 owed = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x10;
	u64 note = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 0x11;
	struct apple_mbox_msg first;

	rtk_test_polled_setup(test, 0);
	rtk->oslog_echo = true;
	rtk->oslog_owed = owed;
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG, note);

	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_ready, 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_ready_unlocked, 0U);
	KUNIT_EXPECT_EQ(test, rtk->oslog_owed, 0ULL);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 2U);
	KUNIT_ASSERT_TRUE(test, kfifo_peek(&rtk->polled_echoes, &first));
	KUNIT_EXPECT_EQ(test, first.msg1, (u32)APPLE_RTKIT_EP_OSLOG);
	KUNIT_EXPECT_EQ(test, first.msg0, owed);

	ctx->tx_open_at = 3;
	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 3U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_OSLOG, owed);
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_SYSLOG, note);
	rtk_test_expect_tx(test, 2, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());
}

/*
 * A notification the interrupt brings after the AP IDLE completes, just
 * before the end, with the FIFO full: handed to the acknowledgment work as
 * normal receive returns.
 */
static void rtk_test_polled_end_hands_off(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 late = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN1) | 0x12;
	unsigned long flags;
	unsigned int us;
	int ret;

	rtk_test_polled_setup(test, -1);
	rtk_test_polled_begin(rtk);

	local_irq_save(flags);
	ret = apple_rtkit_polled_ap_idle(rtk, &us);
	ctx->tx_room = 0;
	rtk_test_deliver(ctx, APPLE_RTKIT_EP_IOREPORT, late);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 1U);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, ctx->mbox.rx == apple_rtkit_rx);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->sync_ack_fifo), 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	rtk_test_sync_ack_run(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_IOREPORT, late);
}

/* Acknowledged, but with an echo owed since: not done until it is sent. */
static void rtk_test_polled_ack_waits_for_echo(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 note = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN2) | 9;

	/* Room for the request alone; the echo arrives with the acknowledgment. */
	rtk_test_polled_setup(test, 1);
	rtk_test_i2a(ctx, 2, APPLE_RTKIT_EP_IOREPORT, note);
	rtk_test_polled_begin(rtk);

	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, rtk->ap_power_state, APPLE_RTKIT_PWR_STATE_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 1U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());

	/* With room later in the wait, the same sequence succeeds and echoes once. */
	ctx->n_tx = 0;
	ctx->n_polls = 0;
	ctx->n_i2a = 0;
	ctx->i2a_next = 0;
	ctx->tx_room = 1;
	ctx->tx_open_at = 5;
	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk_test_i2a(ctx, 2, APPLE_RTKIT_EP_IOREPORT, note);
	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_EQ(test, rtk_test_polled_ap_idle(rtk), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 2U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_IOREPORT, note);
}

static bool rtk_test_polled_ack_cb(void *cookie, u8 ep, u64 msg, u64 *reply)
{
	struct rtk_test_ctx *ctx = cookie;

	KUNIT_EXPECT_GE(ctx->test, ep, (u8)APPLE_RTKIT_APP_ENDPOINT_START);
	if (ep != 0x20 || (msg >> 44) != 0x720ULL)
		return false;

	*reply = 0x730ULL << 44;
	return true;
}

/*
 * Application-endpoint notifications that block firmware power-down are
 * answered through ops->polled_ack both before and during a polled exchange,
 * while unrelated application messages are ignored.
 */
static void rtk_test_polled_app_ack(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 notify = 0x720ULL << 44;
	u64 ack = 0x730ULL << 44;
	u64 other = 0x110ULL << 44;
	u64 iop_idle = rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE,
				     FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE,
						APPLE_RTKIT_PWR_STATE_IDLE));
	u64 iop_ack = rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK,
				    FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE,
					       APPLE_RTKIT_PWR_STATE_IDLE));
	unsigned long flags;
	int ret;

	ctx->ops.polled_ack = rtk_test_polled_ack_cb;
	rtk_test_polled_setup(test, 0);
	rtk_test_i2a(ctx, 1, 0x20, notify);
	rtk_test_i2a(ctx, 1, 0x20, other);
	ctx->tx_open_at = 3;

	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 1U);

	local_irq_save(flags);
	ret = apple_rtkit_polled_exchange(rtk, APPLE_RTKIT_EP_MGMT, iop_idle,
					  U64_MAX, iop_ack);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 2U);
	rtk_test_expect_tx(test, 0, 0x20, ack);
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_MGMT, iop_idle);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, rtk->polled_echo_err, 0);
}

/*
 * A late application-endpoint reply still queued when polling ends is handed
 * off to sync_ack_work on the same endpoint.
 */
static void rtk_test_polled_app_ack_handoff(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 notify = 0x720ULL << 44;
	u64 ack = 0x730ULL << 44;
	unsigned long flags;

	ctx->ops.polled_ack = rtk_test_polled_ack_cb;
	rtk_test_polled_setup(test, 0);
	rtk_test_polled_begin(rtk);

	local_irq_save(flags);
	rtk_test_deliver(ctx, 0x20, notify);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->polled_echoes), 1U);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->sync_ack_fifo), 1U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	rtk_test_sync_ack_run(rtk);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, 0x20, ack);
}

static int rtk_test_cold_restart_arm_late(void *opaque)
{
	struct apple_rtkit *rtk = opaque;

	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG,
				rtk_test_buffer_request(1, SZ_4K, 0x7000), false, 0);
	return -EIO;
}

static void rtk_test_quiesce_cancels_crashlog_late(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 crash_req = rtk_test_buffer_request(1, SZ_4K, 0x7000);

	mutex_init(&ctx->mbox.lifecycle_lock);
	spin_lock_init(&ctx->mbox.rx_lock);
	raw_spin_lock_init(&ctx->mbox.rx_hw_lock);
	ctx->mbox.cookie = rtk;
	ctx->mbox.rx = apple_rtkit_rx;
	ctx->mbox.removing = true;
	rtk->mbox = &ctx->mbox;

	/*
	 * A crash report without a readable log arms crashlog_late_work;
	 * detaching before power-down must cancel that delayed work.
	 */
	rtk_test_deliver(ctx, APPLE_RTKIT_EP_CRASHLOG, crash_req);
	flush_workqueue(rtk->wq);
	KUNIT_EXPECT_EQ(test, ctx->n_crashed, 1);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&rtk->crashlog_late_work));
	apple_rtkit_detach_retaining_context(rtk);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_NULL(test, ctx->mbox.rx);

	/*
	 * Warm restart must cancel a pending late poll from an earlier crash.
	 * Reattach as a new session would: a repeat notice in the same crashed
	 * session does not restart the poll.
	 */
	WRITE_ONCE(rtk->shutting_down, false);
	rtk->crashed = false;
	apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_CRASHLOG, crash_req, false, 0);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_EQ(test, apple_rtkit_warm_restart(rtk), -ENODEV);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_FALSE(test, rtk->crashed);
	KUNIT_EXPECT_NULL(test, ctx->mbox.rx);

	/* A failed cold restart must cancel any late poll armed before teardown. */
	KUNIT_EXPECT_EQ(test,
			apple_rtkit_cold_restart(rtk, rtk_test_cold_restart_arm_late, rtk),
			-EIO);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&rtk->crashlog_late_work));
	KUNIT_EXPECT_NULL(test, ctx->mbox.rx);
}

/* A dark wake, then a sleep that failed early: the flag is clear, yet the power was lost. */
static void rtk_test_slept_return_without_flag(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u32 *cpu_control = kunit_kzalloc(test, sizeof(*cpu_control), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, cpu_control);
	mutex_init(&ctx->mbox.lifecycle_lock);
	spin_lock_init(&ctx->mbox.rx_lock);
	raw_spin_lock_init(&ctx->mbox.rx_hw_lock);
	ctx->mbox.cookie = rtk;
	ctx->mbox.removing = true;
	rtk->mbox = &ctx->mbox;

	pm_suspend_clear_flags();
	/* Refused without touching the session. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_sleep_return(rtk, (void __iomem *)cpu_control),
			-EAGAIN);
	/* Goes on to the restart, which this mailbox on its way out refuses. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_slept_return(rtk, (void __iomem *)cpu_control),
			-ENODEV);
}

struct rtk_test_sync_ack_hold_state {
	struct completion started;
	struct completion release;
	struct apple_mbox_msg msg;
	atomic_t invocations;
	unsigned int drained;
	bool finished;
};

static struct rtk_test_sync_ack_hold_state *rtk_test_sync_ack_state;

static void rtk_test_sync_ack_hold_fn(struct work_struct *work)
{
	struct apple_rtkit *rtk = container_of(work, struct apple_rtkit, sync_ack_work);
	struct rtk_test_sync_ack_hold_state *st = rtk_test_sync_ack_state;
	struct apple_mbox_msg msg;

	msleep(20);
	while (kfifo_get(&rtk->sync_ack_fifo, &msg)) {
		st->msg = msg;
		st->drained++;
	}
	apple_rtkit_saved_job_done(rtk);
	WRITE_ONCE(st->finished, true);
}

/*
 * apple_rtkit_polled_handoff_locked() queues sync_ack_work even when
 * sync_syslog_ack is false (the default on T8103/J313 with oslog_echo=true).
 * apple_rtkit_hold_rx() must unconditionally flush sync_ack_work so no
 * mailbox TX can race after RX hold.
 */
static void rtk_test_hold_rx_flushes_sync_ack_without_sync_syslog_ack(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_sync_ack_hold_state *st;
	u64 late = FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_IOREPORT_UNKNOWN1) | 0x34;
	unsigned long flags;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	rtk_test_polled_setup(test, -1);
	ctx->mbox.irq_recv_not_empty = -1;
	rtk->sync_syslog_ack = false;
	rtk->oslog_echo = true;
	rtk_test_sync_ack_state = st;
	INIT_WORK(&rtk->sync_ack_work, rtk_test_sync_ack_hold_fn);

	rtk_test_polled_begin(rtk);
	local_irq_save(flags);
	ctx->tx_room = 0;
	rtk_test_deliver(ctx, APPLE_RTKIT_EP_IOREPORT, late);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);

	apple_rtkit_hold_rx(rtk);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(st->finished));
	KUNIT_EXPECT_TRUE(test, apple_rtkit_private(rtk)->rx_held);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->sync_ack_fifo));
	KUNIT_EXPECT_EQ(test, st->drained, 1U);
	KUNIT_EXPECT_EQ(test, st->msg.msg1, (u32)APPLE_RTKIT_EP_IOREPORT);
	KUNIT_EXPECT_EQ(test, st->msg.msg0, late);
	flush_work(&rtk->sync_ack_work);
	rtk_test_sync_ack_state = NULL;
}

struct rtk_test_readopt_work {
	struct work_struct work;
	struct apple_rtkit *rtk;
	int ret;
};

static void rtk_test_sync_ack_block_fn(struct work_struct *work)
{
	struct apple_rtkit *rtk = container_of(work, struct apple_rtkit, sync_ack_work);
	struct rtk_test_sync_ack_hold_state *st = rtk_test_sync_ack_state;

	atomic_inc(&st->invocations);
	complete(&st->started);
	wait_for_completion_timeout(&st->release, HZ * 5);
	apple_rtkit_saved_job_done(rtk);
}

static void rtk_test_readopt_runner(struct work_struct *work)
{
	struct rtk_test_readopt_work *rw =
		container_of(work, struct rtk_test_readopt_work, work);

	rw->ret = apple_rtkit_readopt(rw->rtk);
}

/*
 * When apple_rtkit_readopt() cancels a pending sync_ack_work item via
 * cancel_work_sync(), it must call apple_rtkit_saved_job_done() so neither
 * m5_saved.jobs nor v27_jobs leaks a stuck non-zero count.
 */
static void rtk_test_readopt_balances_saved_jobs_on_cancel(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_sync_ack_hold_state *st;
	struct rtk_test_readopt_work rw = {};
	struct apple_mbox_msg msg = { .msg0 = 0x55, .msg1 = APPLE_RTKIT_EP_IOREPORT };
	unsigned long deadline;
	bool started;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	init_completion(&st->started);
	init_completion(&st->release);
	atomic_set(&st->invocations, 0);

	rtk_test_polled_setup(test, -1);
	ctx->mbox.irq_recv_not_empty = -1;
	rtk->m5_saved.tracked = true;
	atomic_set(&rtk->m5_saved.jobs, 0);
	atomic_set(&rtk->v27_jobs, 0);
	rtk_test_sync_ack_state = st;
	INIT_WORK(&rtk->sync_ack_work, rtk_test_sync_ack_block_fn);
	KUNIT_ASSERT_EQ(test, kfifo_put(&rtk->sync_ack_fifo, msg), 1U);

	/* Start invocation #1 and wait until it is actively running. */
	apple_rtkit_saved_queue(rtk, system_highpri_wq, &rtk->sync_ack_work);
	started = wait_for_completion_timeout(&st->started, HZ * 5) != 0;
	KUNIT_ASSERT_TRUE(test, started);

	/* Queue invocation #2 while #1 is still running: #2 stays pending. */
	apple_rtkit_saved_queue(rtk, system_highpri_wq, &rtk->sync_ack_work);
	KUNIT_EXPECT_TRUE(test, work_pending(&rtk->sync_ack_work));
	KUNIT_EXPECT_EQ(test, atomic_read(&rtk->m5_saved.jobs), 2);
	if (IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		KUNIT_EXPECT_EQ(test, atomic_read(&rtk->v27_jobs), 2);

	/* Run apple_rtkit_readopt() concurrently so cancel_work_sync() cancels #2. */
	rw.rtk = rtk;
	INIT_WORK_ONSTACK(&rw.work, rtk_test_readopt_runner);
	queue_work(system_unbound_wq, &rw.work);

	/* Wait until cancel_work_sync() clears PENDING for #2 before releasing #1. */
	deadline = jiffies + HZ * 5;
	while (work_pending(&rtk->sync_ack_work) && time_before(jiffies, deadline))
		usleep_range(1000, 2000);
	KUNIT_EXPECT_FALSE(test, work_pending(&rtk->sync_ack_work));

	complete(&st->release);
	flush_work(&rw.work);
	destroy_work_on_stack(&rw.work);

	KUNIT_EXPECT_EQ(test, rw.ret, 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->invocations), 1);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->sync_ack_fifo));
	KUNIT_EXPECT_EQ(test, atomic_read(&rtk->m5_saved.jobs), 0);
	if (IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		KUNIT_EXPECT_EQ(test, atomic_read(&rtk->v27_jobs), 0);
	rtk_test_sync_ack_state = NULL;
}

/* Expect @jobs reservations on each counter that is in use. */
static void rtk_test_expect_jobs(struct kunit *test, struct apple_rtkit *rtk, int jobs)
{
	KUNIT_EXPECT_EQ(test, atomic_read(&rtk->m5_saved.jobs),
			rtk->m5_saved.tracked ? jobs : 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&rtk->v27_jobs),
			IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) ? jobs : 0);
}

/*
 * Queueing work that is already pending adds no run, so it must leave no
 * reservation behind: one left over would keep the receive side from ever
 * looking drained, one dropped too many would let it look drained early.
 */
static void rtk_test_saved_queue_duplicate(struct kunit *test, bool tracked)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_sync_ack_hold_state *st;
	bool started;
	int i;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	init_completion(&st->started);
	init_completion(&st->release);

	rtk->m5_saved.tracked = tracked;
	rtk_test_sync_ack_state = st;
	INIT_WORK(&rtk->sync_ack_work, rtk_test_sync_ack_block_fn);

	/* The first run is held in its work function, the second stays pending. */
	apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
	started = wait_for_completion_timeout(&st->started, HZ * 5) != 0;
	KUNIT_EXPECT_TRUE(test, started);
	rtk_test_expect_jobs(test, rtk, 1);
	apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
	rtk_test_expect_jobs(test, rtk, 2);

	for (i = 0; i < 3; i++) {
		apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
		rtk_test_expect_jobs(test, rtk, 2);
	}
	KUNIT_EXPECT_FALSE(test, apple_rtkit_v27_rx_drained(rtk));

	complete_all(&st->release);
	flush_workqueue(rtk->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->invocations), 2);
	rtk_test_expect_jobs(test, rtk, 0);
	KUNIT_EXPECT_EQ(test, apple_rtkit_v27_rx_drained(rtk),
			IS_ENABLED(CONFIG_APPLE_SOC_SLEEP));

	/* Once idle, the work can be queued and completes as usual. */
	apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
	flush_workqueue(rtk->wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&st->invocations), 3);
	rtk_test_expect_jobs(test, rtk, 0);
	rtk_test_sync_ack_state = NULL;
}

static void rtk_test_saved_queue_duplicate_tracked(struct kunit *test)
{
	rtk_test_saved_queue_duplicate(test, true);
}

static void rtk_test_saved_queue_duplicate_untracked(struct kunit *test)
{
	rtk_test_saved_queue_duplicate(test, false);
}

struct rtk_test_blocker {
	struct work_struct work;
	struct completion release;
};

static void rtk_test_blocker_fn(struct work_struct *work)
{
	struct rtk_test_blocker *b = container_of(work, struct rtk_test_blocker, work);

	wait_for_completion_timeout(&b->release, HZ * 5);
}

/* Teardown cancels an acknowledgment that never ran and drops its one reservation. */
static void rtk_test_detach_balances_saved_jobs(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_blocker *b;

	b = kunit_kzalloc(test, sizeof(*b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, b);
	init_completion(&b->release);
	INIT_WORK(&b->work, rtk_test_blocker_fn);

	mutex_init(&ctx->mbox.lifecycle_lock);
	spin_lock_init(&ctx->mbox.rx_lock);
	raw_spin_lock_init(&ctx->mbox.rx_hw_lock);
	ctx->mbox.cookie = rtk;
	ctx->mbox.rx = apple_rtkit_rx;
	rtk->mbox = &ctx->mbox;
	rtk->m5_saved.tracked = true;

	/* The queue is ordered: the acknowledgment waits behind the blocker. */
	queue_work(rtk->wq, &b->work);
	apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
	apple_rtkit_saved_queue(rtk, rtk->wq, &rtk->sync_ack_work);
	KUNIT_EXPECT_TRUE(test, work_pending(&rtk->sync_ack_work));
	rtk_test_expect_jobs(test, rtk, 1);

	apple_rtkit_detach_rx(rtk);
	KUNIT_EXPECT_FALSE(test, work_pending(&rtk->sync_ack_work));
	KUNIT_EXPECT_NULL(test, ctx->mbox.rx);
	rtk_test_expect_jobs(test, rtk, 0);

	complete(&b->release);
	flush_workqueue(rtk->wq);
	rtk_test_expect_jobs(test, rtk, 0);
}

/* An OSLOG counter a refused sleep took from the mailbox is echoed when the sleep hands it back. */
static void rtk_test_late_disarm_echoes_oslog(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 counter = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x10;
	struct apple_mbox_msg msg = { .msg0 = counter, .msg1 = APPLE_RTKIT_EP_OSLOG };
	struct apple_rtkit_v27_scope *s = kzalloc_obj(*s);

	KUNIT_ASSERT_NOT_NULL(test, s);
	mutex_init(&ctx->mbox.lifecycle_lock);
	ctx->mbox.dev = get_device(rtk->dev);
	ctx->mbox.irq_recv_not_empty = -1;
	rtk->mbox = &ctx->mbox;
	rtk->oslog_echo = true;

	/* As apple_rtkit_v27_arm() leaves it, with one message kept. */
	mutex_lock(&ctx->mbox.lifecycle_lock);
	s->rtk = rtk;
	s->held = true;
	INIT_KFIFO(s->deferred);
	kfifo_put(&s->deferred, msg);

	KUNIT_EXPECT_EQ(test, apple_rtkit_v27_disarm(s, false), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG, counter);
	KUNIT_EXPECT_EQ(test, rtk->oslog_owed, 0ULL);
}

/*
 * The same for the saved scope, whose receive is live again as its work runs: a newer counter
 * that is owed already keeps its place, and its own echo answers both.
 */
static void rtk_test_saved_work_echoes_oslog(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 counter = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x10;
	struct apple_mbox_msg msg = { .msg0 = counter, .msg1 = APPLE_RTKIT_EP_OSLOG };

	rtk->oslog_echo = true;
	atomic_set(&rtk->v27_jobs, 2);

	kfifo_put(&rtk->m5_saved.deferred, msg);
	apple_rtkit_m5_saved_work(&rtk->m5_saved.work);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG, counter);
	KUNIT_EXPECT_EQ(test, rtk->oslog_owed, 0ULL);

	rtk->oslog_owed = counter + 1;
	kfifo_put(&rtk->m5_saved.deferred, msg);
	apple_rtkit_m5_saved_work(&rtk->m5_saved.work);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	KUNIT_EXPECT_EQ(test, rtk->oslog_owed, counter + 1);
	rtk->oslog_owed = 0;
	atomic_set(&rtk->v27_jobs, 0);
}

static void rtk_test_ans_managed_refuse(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u32 ap, iop, status;

	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	KUNIT_EXPECT_EQ(test, -EIO, apple_rtkit_ans_managed_check(rtk, &ap, &iop, &status));
	rtk->ans_hold = true;
	rtk->iop_power_state |= BIT(8);
	KUNIT_EXPECT_EQ(test, 0, apple_rtkit_ans_check(rtk));
	KUNIT_EXPECT_EQ(test, -EPROTO, apple_rtkit_ans_managed_check(rtk, &ap, &iop, &status));
	KUNIT_EXPECT_EQ(test, iop, rtk->iop_power_state);
	rtk->iop_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->ans_wake = true;
	KUNIT_EXPECT_EQ(test, -EPROTO, apple_rtkit_ans_managed_check(rtk, &ap, &iop, &status));
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
}

static void rtk_test_ans_managed_idle_pair(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	unsigned long flags;
	int first, second, duplicate;

	rtk_test_polled_setup(test, -1);
	rtk->ans_hold = true;
	local_irq_save(flags);
	apple_rtkit_polled_begin(rtk);
	first = apple_rtkit_ans_managed_request(rtk, true);
	second = apple_rtkit_ans_managed_request(rtk, false);
	duplicate = apple_rtkit_ans_managed_request(rtk, false);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, first, 0);
	KUNIT_EXPECT_EQ(test, second, 0);
	KUNIT_EXPECT_EQ(test, duplicate, -EPROTO);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 2U);
}

static void rtk_test_ans_managed_stale(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	unsigned long flags;
	int ret;

	rtk_test_polled_setup(test, 0);
	rtk->ans_hold = true;
	rtk_test_i2a(ctx, 2, APPLE_RTKIT_EP_MGMT,
		     rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_AP_PWR_STATE_ACK,
				   FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE,
					      APPLE_RTKIT_PWR_STATE_IDLE)));
	ctx->tx_open_at = 2;
	local_irq_save(flags);
	apple_rtkit_polled_begin(rtk);
	ret = apple_rtkit_ans_managed_request(rtk, true);
	apple_rtkit_polled_end(rtk);
	local_irq_restore(flags);
	KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
}

/* The polls so far, so that a stamp tells which messages had been read by then. */
static u64 rtk_test_saved_stamp(void)
{
	struct rtk_test_ctx *ctx = kunit_get_current_test()->priv;

	return 1 + ctx->n_polls;
}

/* The saved lane's side of the FIFO above: one message a call, each call a poll. */
static int rtk_test_saved_recv(struct apple_rtkit *rtk, struct apple_mbox_msg *msg)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	ctx->n_polls++;
	if (ctx->i2a_next == ctx->n_i2a || ctx->i2a[ctx->i2a_next].at > ctx->n_polls)
		return 0;
	*msg = ctx->i2a[ctx->i2a_next++].msg;
	return 1;
}

#define RTK_TEST_SAVED_EP	0x20
#define RTK_TEST_SAVED_EVENT	0x7203010000000018ULL
#define RTK_TEST_SAVED_EVENT_2	0x7203020000000018ULL
#define RTK_TEST_SAVED_LOG \
	(FIELD_PREP(APPLE_RTKIT_SYSLOG_TYPE, APPLE_RTKIT_SYSLOG_LOG) | 3)

/*
 * The firmware: a power request is answered saved_delay polls after the next one, behind what
 * waits already. With saved_log it logs a word first, and takes the request once that is echoed.
 */
static int rtk_test_saved_post(struct apple_rtkit *rtk, struct apple_mbox_msg msg)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	KUNIT_ASSERT_LT(ctx->test, ctx->n_tx, RTK_TEST_MAX_SENT);
	ctx->tx[ctx->n_tx++] = msg;
	if (msg.msg1 == APPLE_RTKIT_EP_MGMT) {
		ctx->saved_state = FIELD_GET(APPLE_RTKIT_MGMT_PWR_STATE, msg.msg0);
		if (ctx->saved_log)
			rtk_test_i2a(ctx, ctx->n_polls + 1, APPLE_RTKIT_EP_SYSLOG,
				     RTK_TEST_SAVED_LOG);
	} else {
		ctx->saved_log = false;
	}
	if (ctx->saved_log || ctx->saved_silent)
		return 0;
	rtk_test_i2a(ctx, ctx->n_polls + 1 + ctx->saved_delay, APPLE_RTKIT_EP_MGMT,
		     rtk_test_mgmt(APPLE_RTKIT_MGMT_SET_AP_PWR_STATE_ACK,
				   FIELD_PREP(APPLE_RTKIT_MGMT_PWR_STATE, ctx->saved_state)));
	if (ctx->saved_event_behind)
		rtk_test_i2a(ctx, ctx->n_polls + 1 + ctx->saved_delay, RTK_TEST_SAVED_EP,
			     RTK_TEST_SAVED_EVENT);
	return 0;
}

static struct apple_rtkit *rtk_test_saved_setup(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	rtk->ap_power_state = APPLE_RTKIT_PWR_STATE_ON;
	rtk->m5_saved.active = true;
	rtk->m5_saved.endpoint = RTK_TEST_SAVED_EP;
	rtk->m5_saved.stamp = rtk_test_saved_stamp;
	kunit_activate_static_stub(test, apple_rtkit_m5_saved_recv, rtk_test_saved_recv);
	kunit_activate_static_stub(test, apple_rtkit_m5_saved_post, rtk_test_saved_post);
	return rtk;
}

/* An event read for a reply before AP IDLE is posted. */
static void rtk_test_saved_take_event(struct kunit *test, struct apple_rtkit *rtk)
{
	struct rtk_test_ctx *ctx = test->priv;

	rtk_test_i2a(ctx, ctx->n_polls + 1, RTK_TEST_SAVED_EP, RTK_TEST_SAVED_EVENT);
	KUNIT_ASSERT_EQ(test, apple_rtkit_m5_saved_poll(rtk), 1);
	KUNIT_ASSERT_TRUE(test, apple_rtkit_m5_saved_notification_pending(rtk));
}

/* AP IDLE returns with message @answer of the FIFO and not before, and that is stamped. */
static void rtk_test_saved_expect_idle(struct kunit *test, struct apple_rtkit *rtk,
				       unsigned int answer)
{
	struct rtk_test_ctx *ctx = test->priv;
	u64 sent = 0, ack = 0;

	KUNIT_EXPECT_EQ(test, apple_rtkit_m5_saved_ap_power(rtk, false, &sent, &ack), 0);
	KUNIT_ASSERT_LT(test, answer, ctx->n_i2a);
	KUNIT_EXPECT_EQ(test, ctx->i2a[answer].msg.msg1, (u32)APPLE_RTKIT_EP_MGMT);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, answer + 1);
	KUNIT_EXPECT_GE(test, ctx->n_polls, ctx->i2a[answer].at);
	KUNIT_EXPECT_EQ(test, ack, (u64)1 + ctx->n_polls);
	KUNIT_EXPECT_NE(test, sent, 0ULL);
	KUNIT_EXPECT_LT(test, sent, ack);
	KUNIT_EXPECT_FALSE(test, rtk->m5_saved.ap_pending);
	KUNIT_EXPECT_EQ(test, rtk->m5_saved.error, 0);
	KUNIT_EXPECT_EQ(test, rtk->ap_power_state, (unsigned int)APPLE_RTKIT_PWR_STATE_IDLE);
}

/* No event: the answer is taken, and an event behind it stays in the outbox. */
static void rtk_test_saved_idle_quiet(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);

	ctx->saved_event_behind = true;
	rtk_test_saved_expect_idle(test, rtk, 0);
	KUNIT_EXPECT_EQ(test, ctx->n_i2a, 2U);
	KUNIT_EXPECT_FALSE(test, apple_rtkit_m5_saved_notification_pending(rtk));
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 1U);
}

/* An event in front of the answer: read past, and kept for its handler. */
static void rtk_test_saved_idle_event_first(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);

	rtk_test_i2a(ctx, 1, RTK_TEST_SAVED_EP, RTK_TEST_SAVED_EVENT);
	rtk_test_saved_expect_idle(test, rtk, 1);
	KUNIT_EXPECT_TRUE(test, apple_rtkit_m5_saved_notification_pending(rtk));
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->m5_saved.deferred), 1U);

	/* The wake finds nothing left over. */
	KUNIT_EXPECT_EQ(test, apple_rtkit_m5_saved_ap_power(rtk, true, NULL, NULL), 0);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, ctx->n_i2a);
	KUNIT_EXPECT_EQ(test, rtk->ap_power_state, (unsigned int)APPLE_RTKIT_PWR_STATE_ON);
}

/* A second event waits when AP IDLE is posted: it isn't the answer, which comes much later. */
static void rtk_test_saved_idle_two_events(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);
	struct apple_mbox_msg msg;

	rtk_test_saved_take_event(test, rtk);
	rtk_test_i2a(ctx, ctx->n_polls, RTK_TEST_SAVED_EP, RTK_TEST_SAVED_EVENT_2);
	ctx->saved_delay = 100;
	rtk_test_saved_expect_idle(test, rtk, 2);
	KUNIT_EXPECT_GT(test, ctx->n_polls, ctx->saved_delay);

	/* Both are there for their handler, in order. */
	KUNIT_ASSERT_EQ(test, kfifo_len(&rtk->m5_saved.deferred), 2U);
	KUNIT_ASSERT_EQ(test, kfifo_get(&rtk->m5_saved.deferred, &msg), 1);
	KUNIT_EXPECT_EQ(test, msg.msg0, RTK_TEST_SAVED_EVENT);
	KUNIT_ASSERT_EQ(test, kfifo_get(&rtk->m5_saved.deferred, &msg), 1);
	KUNIT_EXPECT_EQ(test, msg.msg0, RTK_TEST_SAVED_EVENT_2);
}

/* A log word in front of the answer is echoed, or the answer never comes. */
static void rtk_test_saved_idle_log_word(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);

	ctx->saved_log = true;
	rtk_test_saved_expect_idle(test, rtk, 1);
	KUNIT_ASSERT_EQ(test, ctx->n_tx, 2U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_SYSLOG, RTK_TEST_SAVED_LOG);
	KUNIT_EXPECT_FALSE(test, apple_rtkit_m5_saved_notification_pending(rtk));
}

/* The same with an event taken before. */
static void rtk_test_saved_idle_event_log_word(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);

	rtk_test_saved_take_event(test, rtk);
	ctx->saved_log = true;
	rtk_test_saved_expect_idle(test, rtk, 2);
	KUNIT_ASSERT_EQ(test, ctx->n_tx, 2U);
	rtk_test_expect_tx(test, 0, APPLE_RTKIT_EP_MGMT, rtk_test_ap_idle_request());
	rtk_test_expect_tx(test, 1, APPLE_RTKIT_EP_SYSLOG, RTK_TEST_SAVED_LOG);
	KUNIT_EXPECT_EQ(test, kfifo_len(&rtk->m5_saved.deferred), 1U);
}

/* Two events and no answer: a failure without a stamp, and the request stays owed. */
static void rtk_test_saved_idle_timeout(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = rtk_test_saved_setup(test);
	u64 sent = 0, ack = 0;

	rtk_test_saved_take_event(test, rtk);
	rtk_test_i2a(ctx, ctx->n_polls, RTK_TEST_SAVED_EP, RTK_TEST_SAVED_EVENT_2);
	ctx->saved_silent = true;
	KUNIT_EXPECT_EQ(test, apple_rtkit_m5_saved_ap_power(rtk, false, &sent, &ack), -ETIMEDOUT);
	KUNIT_EXPECT_NE(test, sent, 0ULL);
	KUNIT_EXPECT_EQ(test, ack, 0ULL);
	KUNIT_EXPECT_TRUE(test, rtk->m5_saved.ap_pending);
}

/*
 * A pending OSLOG counter stranded when rx_work is flushed under shutting_down
 * (plus any v27_rx_failed latch from the old session) must be cleared by
 * apple_rtkit_reset_session() so the next session neither emits a stale echo
 * on polled sleep nor drops new OSLOG echoes on replay.
 */
static void rtk_test_reset_session_clears_oslog_owed(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 old_oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x21;
	u64 new_oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x22;
	struct apple_mbox_msg new_msg = {
		.msg0 = new_oslog,
		.msg1 = APPLE_RTKIT_EP_OSLOG,
	};

	rtk_test_polled_setup(test, -1);
	rtk->oslog_echo = true;
	WRITE_ONCE(rtk->oslog_owed, old_oslog);
	WRITE_ONCE(rtk->v27_rx_failed, true);

	apple_rtkit_reset_session(rtk, false, false);
	KUNIT_EXPECT_EQ(test, READ_ONCE(rtk->oslog_owed), 0ULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(rtk->v27_rx_failed));
	KUNIT_EXPECT_EQ(test, apple_rtkit_v27_rx_drained(rtk),
			IS_ENABLED(CONFIG_APPLE_SOC_SLEEP));

	/* Polled sleep in the new session must not echo the dead session's counter. */
	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));

	/* New session's OSLOG replay is accepted and echoed cleanly. */
	set_bit(APPLE_RTKIT_EP_OSLOG, rtk->endpoints);
	apple_rtkit_replay(rtk, new_msg, false);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG, new_oslog);
	KUNIT_EXPECT_EQ(test, READ_ONCE(rtk->oslog_owed), 0ULL);
}

/*
 * apple_rtkit_prepare_restart() (via apple_rtkit_warm_restart()) must also
 * clear stale oslog_owed and v27_rx_failed while RX is quiesced.
 */
static void rtk_test_prepare_restart_clears_oslog_owed(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	u64 old_oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x31;

	rtk_test_polled_setup(test, -1);
	rtk->oslog_echo = true;
	WRITE_ONCE(rtk->oslog_owed, old_oslog);
	WRITE_ONCE(rtk->v27_rx_failed, true);

	/* Have apple_mbox_start() return -ENODEV without touching hardware MMIO. */
	ctx->mbox.removing = true;
	KUNIT_EXPECT_EQ(test, apple_rtkit_warm_restart(rtk), -ENODEV);
	KUNIT_EXPECT_EQ(test, READ_ONCE(rtk->oslog_owed), 0ULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(rtk->v27_rx_failed));
	KUNIT_EXPECT_EQ(test, apple_rtkit_v27_rx_drained(rtk),
			IS_ENABLED(CONFIG_APPLE_SOC_SLEEP));

	rtk_test_polled_begin(rtk);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->polled_echoes));
}

struct rtk_test_wq_blocker {
	struct work_struct work;
	struct completion entered;
	struct completion release;
};

static void rtk_test_wq_block_fn(struct work_struct *work)
{
	struct rtk_test_wq_blocker *b = container_of(work, struct rtk_test_wq_blocker, work);

	complete(&b->entered);
	wait_for_completion_timeout(&b->release, HZ * 5);
}

struct rtk_test_readopt_fixture {
	struct rtk_test_wq_blocker blocker;
	struct rtk_test_readopt_work rw;
};

static void rtk_test_readopt_cleanup(void *data)
{
	struct rtk_test_readopt_fixture *f = data;

	complete_all(&f->blocker.release);
	flush_work(&f->rw.work);
	flush_work(&f->blocker.work);
}

/*
 * apple_rtkit_readopt() must clear oslog_owed before flushing rtk->wq so a
 * queued pre-hibernation OSLOG rx_work does not echo the dead firmware's
 * counter into the readopted instance, and must clear v27_rx_failed.
 */
static void rtk_test_readopt_clears_oslog_owed(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	struct rtk_test_readopt_fixture *f;
	u64 old_oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x41;
	u64 new_oslog = FIELD_PREP(APPLE_RTKIT_OSLOG_TYPE, APPLE_RTKIT_OSLOG_LOG) | 0x42;
	struct apple_mbox_msg old_msg = {
		.msg0 = old_oslog,
		.msg1 = APPLE_RTKIT_EP_OSLOG,
	};
	struct apple_mbox_msg new_msg = {
		.msg0 = new_oslog,
		.msg1 = APPLE_RTKIT_EP_OSLOG,
	};
	unsigned long deadline;

	rtk_test_polled_setup(test, -1);
	ctx->mbox.irq_recv_not_empty = -1;
	rtk->oslog_echo = true;
	set_bit(APPLE_RTKIT_EP_OSLOG, rtk->endpoints);

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	INIT_WORK(&f->blocker.work, rtk_test_wq_block_fn);
	init_completion(&f->blocker.entered);
	init_completion(&f->blocker.release);
	f->rw.rtk = rtk;
	INIT_WORK(&f->rw.work, rtk_test_readopt_runner);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rtk_test_readopt_cleanup, f), 0);

	queue_work(rtk->wq, &f->blocker.work);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&f->blocker.entered, HZ * 5), 0UL);

	/* Deliver an old-session OSLOG message that queues rx_work behind blocker. */
	apple_rtkit_rx(&ctx->mbox, old_msg, rtk);
	KUNIT_ASSERT_EQ(test, READ_ONCE(rtk->oslog_owed), old_oslog);
	WRITE_ONCE(rtk->v27_rx_failed, true);

	queue_work(system_unbound_wq, &f->rw.work);

	/* Wait until apple_rtkit_readopt() has cleared oslog_owed before unblocking rtk->wq. */
	deadline = jiffies + HZ * 5;
	while (READ_ONCE(rtk->oslog_owed) && time_before(jiffies, deadline))
		usleep_range(1000, 2000);
	KUNIT_EXPECT_EQ(test, READ_ONCE(rtk->oslog_owed), 0ULL);

	complete_all(&f->blocker.release);
	flush_work(&f->rw.work);
	flush_work(&f->blocker.work);

	KUNIT_EXPECT_EQ(test, f->rw.ret, 0);
	/* Queued dead-session OSLOG rx_work must not have echoed into readopted firmware. */
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 0U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(rtk->oslog_owed), 0ULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(rtk->v27_rx_failed));
	KUNIT_EXPECT_EQ(test, apple_rtkit_v27_rx_drained(rtk),
			IS_ENABLED(CONFIG_APPLE_SOC_SLEEP));

	/* New session's OSLOG replay succeeds cleanly. */
	apple_rtkit_replay(rtk, new_msg, false);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 1U);
	rtk_test_expect_sent(test, 0, APPLE_RTKIT_EP_OSLOG, new_oslog);
}

static void rtk_test_log_mark(struct rtk_test_ctx *ctx)
{
	kmsg_dump_rewind(&ctx->log);
	ctx->log.cur_seq = ctx->log.next_seq;
}

/* Whether the kernel log has had @what since rtk_test_log_mark() */
static bool rtk_test_logged(struct rtk_test_ctx *ctx, const char *what)
{
	struct kmsg_dump_iter iter = ctx->log;
	char line[200];
	size_t len;

	while (kmsg_dump_get_line(&iter, false, line, sizeof(line) - 1, &len)) {
		line[min(len, sizeof(line) - 1)] = '\0';
		if (strstr(line, what))
			return true;
	}
	return false;
}

/* Only one without an argument, with both sides idle, is the last message, however it is read. */
static void rtk_test_idle_notify_states(struct kunit *test)
{
	static const struct {
		unsigned int iop, ap;
		u64 arg;
		bool last;
	} notes[] = {
		{ APPLE_RTKIT_PWR_STATE_IDLE, APPLE_RTKIT_PWR_STATE_IDLE, 0, true },
		{ APPLE_RTKIT_PWR_STATE_IDLE, APPLE_RTKIT_PWR_STATE_IDLE, 1, false },
		{ APPLE_RTKIT_PWR_STATE_ON, APPLE_RTKIT_PWR_STATE_IDLE, 0, false },
		{ APPLE_RTKIT_PWR_STATE_IDLE, APPLE_RTKIT_PWR_STATE_ON, 0, false },
	};
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;
	int i;

	rtk_test_polled_setup(test, -1);
	ctx->mbox.rx = apple_rtkit_polled_rx;
	rtk->strict_idle_waiting = true;
	for (i = 0; i < ARRAY_SIZE(notes); i++) {
		u64 msg = rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, notes[i].arg);

		rtk->iop_power_state = notes[i].iop;
		rtk->ap_power_state = notes[i].ap;
		rtk->polled_idle_done = false;
		reinit_completion(&rtk->strict_idle_done);
		rtk_test_deliver(ctx, APPLE_RTKIT_EP_MGMT, msg);
		KUNIT_EXPECT_EQ_MSG(test, rtk->polled_idle_done, notes[i].last, "polled, %d", i);
		apple_rtkit_rx_dispatch(rtk, APPLE_RTKIT_EP_MGMT, msg, false, 0);
		KUNIT_EXPECT_EQ_MSG(test, completion_done(&rtk->strict_idle_done), notes[i].last,
				    "received, %d", i);
	}
}

static bool rtk_test_counted_fifo(struct apple_rtkit *rtk)
{
	return true;
}

static bool rtk_test_receive_enable(struct apple_rtkit *rtk)
{
	return false;
}

static struct rtk_test_ctx *rtk_test_counted_setup(struct kunit *test)
{
	rtk_test_polled_setup(test, -1);
	kunit_activate_static_stub(test, apple_rtkit_counted_fifo, rtk_test_counted_fifo);
	return test->priv;
}

/* The idle of a firmware whose CPU reads @status from the start, at a sleep's commit */
static int rtk_test_sleep_idle(struct rtk_test_ctx *ctx, u32 status, unsigned int *us)
{
	unsigned long flags;
	int ret;

	ctx->cpu[0] = APPLE_ASC_CPU_CONTROL_RUN;
	ctx->cpu[1] = status;
	local_irq_save(flags);
	ret = apple_rtkit_sleep_idle_polled(ctx->rtk, (__force void __iomem *)ctx->cpu, us);
	local_irq_restore(flags);
	return ret;
}

/* A CPU that reads stopped is not enough: the message sent after the acknowledgment is read. */
static void rtk_test_polled_down_last_message(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	ctx->last_msg_after = APPLE_RTKIT_QUIET_LOOPS / 2;
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_i2a, 3U);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, 3U);
	/* And ends the wait. The run bit is the caller's. */
	KUNIT_EXPECT_LT(test, ctx->n_polls, (unsigned int)APPLE_RTKIT_QUIET_LOOPS);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 2U);
	KUNIT_EXPECT_EQ(test, ctx->cpu[0], (u32)APPLE_ASC_CPU_CONTROL_RUN);
}

/*
 * One left from before does not end the wait, or the idle's own would stay unread. The second
 * time both states read IDLE all along, as the first has left them.
 */
static void rtk_test_polled_down_stale_last_message(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int i, us;

	ctx->last_msg_after = APPLE_RTKIT_QUIET_LOOPS / 2;
	for (i = 1; i <= 2; i++) {
		rtk_test_i2a(ctx, ctx->n_polls + 1, APPLE_RTKIT_EP_MGMT,
			     rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 0));
		KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), 0);
		KUNIT_ASSERT_EQ(test, ctx->n_i2a, 4 * i);
		KUNIT_ASSERT_EQ(test, ctx->i2a_next, 4 * i);
	}
}

/* A log in between is echoed, and the time to send the last message starts again. */
static void rtk_test_polled_down_log_first(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	ctx->n_logs = 1;
	ctx->log_every = APPLE_RTKIT_QUIET_LOOPS - 10;
	ctx->last_msg_after = 2 * ctx->log_every;
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), 0);
	KUNIT_EXPECT_EQ(test, ctx->n_i2a, 4U);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, 4U);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 3U);
	KUNIT_EXPECT_EQ(test, ctx->tx[2].msg1, (u32)APPLE_RTKIT_EP_SYSLOG);
}

/* Firmware without such a message only gets the time to send one. */
static void rtk_test_polled_down_no_last_message(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), 0);
	KUNIT_EXPECT_GE(test, ctx->n_polls, (unsigned int)APPLE_RTKIT_QUIET_LOOPS);
	KUNIT_EXPECT_LT(test, ctx->n_polls, (unsigned int)APPLE_RTKIT_DOWN_LOOPS);
}

/* A CPU that never stops is reported, its mailbox read all the same, and stopped. */
static void rtk_test_polled_down_running(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	ctx->last_msg_after = APPLE_RTKIT_QUIET_LOOPS;
	rtk_test_log_mark(ctx);
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xd, &us), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, 3U);
	KUNIT_EXPECT_GE(test, us, 5000U);
	KUNIT_EXPECT_TRUE(test, rtk_test_logged(ctx, "idle, but not stopped: status 0xd"));
	KUNIT_EXPECT_EQ(test, ctx->cpu[0], 0U);
}

/* So is one that does not even answer: it can't add to what is read after this. */
static void rtk_test_polled_idle_unanswered(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	ctx->tx_room = 0;
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xd, &us), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->n_tx, 0U);
	KUNIT_EXPECT_EQ(test, ctx->cpu[0], 0U);
}

/* A receive enable keeps such messages out: the run bit is left to the caller. */
static void rtk_test_polled_idle_receive_enable(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	unsigned int us;

	rtk_test_polled_setup(test, -1);
	kunit_activate_static_stub(test, apple_rtkit_counted_fifo, rtk_test_receive_enable);
	ctx->mbox.dev = ctx->rtk->dev;
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0x2e, &us), 0);
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->cpu[0], (u32)APPLE_ASC_CPU_CONTROL_RUN);
}

/* One that stops, but whose messages never end, is reported as that. */
static void rtk_test_polled_down_not_quiet(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	unsigned int us;

	ctx->log_every = APPLE_RTKIT_QUIET_LOOPS / 2;
	ctx->n_logs = (APPLE_RTKIT_DOWN_LOOPS + APPLE_RTKIT_QUIET_LOOPS) / ctx->log_every;
	rtk_test_log_mark(ctx);
	KUNIT_EXPECT_EQ(test, rtk_test_sleep_idle(ctx, 0xe, &us), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, rtk_test_logged(ctx, "idle, but not quiet: status 0xe"));
	KUNIT_EXPECT_FALSE(test, rtk_test_logged(ctx, "not stopped"));
}

/* It is only for interrupts off: a live receive interrupt would read along. */
static void rtk_test_polled_down_irqs_on(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	void __iomem *cpu = (__force void __iomem *)ctx->cpu;
	unsigned int us;

	ctx->cpu[1] = 0xe;
	kunit_warning_suppress(test) {
		KUNIT_EXPECT_EQ(test, apple_rtkit_sleep_idle_polled(ctx->rtk, cpu, &us), 0);
		KUNIT_EXPECT_SUPPRESSED_WARNING_COUNT(test, 1);
	}
}

/* Receive off on a counted FIFO: nothing stays in it, is answered, or waits for the wake. */
static void rtk_test_recv_off_counted_fifo(struct kunit *test)
{
	struct rtk_test_ctx *ctx = rtk_test_counted_setup(test);
	struct apple_rtkit *rtk = ctx->rtk;

	ctx->mbox.rx = apple_rtkit_rx;
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG, RTK_TEST_LOG);
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_MGMT, rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 0));

	rtk_test_log_mark(ctx);
	apple_rtkit_mailbox_recv_off(rtk);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, 2U);
	KUNIT_EXPECT_EQ(test, ctx->n_tx + ctx->n_sent, 0U);
	KUNIT_EXPECT_TRUE(test, kfifo_is_empty(&rtk->sync_ack_fifo));
	KUNIT_EXPECT_TRUE(test, ctx->mbox.rx == apple_rtkit_rx);
	KUNIT_EXPECT_TRUE(test, rtk_test_logged(ctx, "2 unread messages dropped at the stop"));
	KUNIT_EXPECT_TRUE(test, rtk_test_logged(ctx, "last ep 0x0 0xc0000000000000"));
}

/* IDLE_NOTIFY, 1 ms after the IOP IDLE's acknowledgment, as the receive interrupt takes it */
static void rtk_test_idle_last_msg(struct work_struct *work)
{
	struct rtk_test_ctx *ctx = container_of(work, struct rtk_test_ctx, last_msg);

	usleep_range(1000, 1100);
	apple_rtkit_rx_dispatch(ctx->rtk, APPLE_RTKIT_EP_MGMT,
				rtk_test_mgmt(APPLE_RTKIT_MGMT_IDLE_NOTIFY, 0), false, 0);
	WRITE_ONCE(ctx->notified, true);
}

static void rtk_test_idle_on_send(struct rtk_test_ctx *ctx, u8 ep, u64 message)
{
	u8 type = FIELD_GET(APPLE_RTKIT_MGMT_TYPE, message);
	bool iop = type == APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE;

	if (!iop && type != APPLE_RTKIT_MGMT_SET_AP_PWR_STATE)
		return;
	ctx->armed = READ_ONCE(ctx->rtk->strict_idle_waiting);
	apple_rtkit_rx_dispatch(ctx->rtk, ep,
				rtk_test_mgmt(iop ? APPLE_RTKIT_MGMT_SET_IOP_PWR_STATE_ACK :
						    APPLE_RTKIT_MGMT_SET_AP_PWR_STATE_ACK,
					      message & APPLE_RTKIT_MGMT_PWR_STATE), false, 0);
	if (iop && ctx->notifies)
		queue_work(system_dfl_wq, &ctx->last_msg);
}

/*
 * One idle of firmware whose CPU then reads @status. Returns how long it took and, in @read,
 * whether the last message had been read by its end: from there on nothing reads it any more.
 */
static s64 rtk_test_process_idle(struct kunit *test, u32 status, bool notifies, bool *read)
{
	struct rtk_test_ctx *ctx = test->priv;
	ktime_t start;
	s64 us;
	int ret;

	INIT_WORK(&ctx->last_msg, rtk_test_idle_last_msg);
	ctx->notifies = notifies;
	ctx->notified = false;
	ctx->on_send = rtk_test_idle_on_send;
	ctx->cpu[1] = status;
	start = ktime_get();
	ret = apple_rtkit_sleep_idle(ctx->rtk, (__force void __iomem *)ctx->cpu);
	us = ktime_us_delta(ktime_get(), start);
	*read = READ_ONCE(ctx->notified);
	flush_work(&ctx->last_msg);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, ctx->rtk->strict_idle_waiting);
	return us;
}

/*
 * In process context the receive interrupt reads the last message, so the idle lasts until then,
 * and no longer: 0xe has all the bits it can get. A busy machine gets a few tries.
 */
static void rtk_test_sleep_idle_last_message(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	bool read = false;
	s64 us = S64_MAX;
	int i;

	kunit_activate_static_stub(test, apple_rtkit_counted_fifo, rtk_test_counted_fifo);
	for (i = 0; i < 10 && (!read || us >= APPLE_RTKIT_DOWN_US); i++)
		us = rtk_test_process_idle(test, 0xe, true, &read);
	KUNIT_EXPECT_TRUE(test, read);
	KUNIT_EXPECT_LT(test, us, (s64)APPLE_RTKIT_DOWN_US);
	KUNIT_EXPECT_TRUE(test, ctx->armed);

	/* Firmware without one gets as long as its CPU has to stop. */
	us = rtk_test_process_idle(test, 0xe, false, &read);
	KUNIT_EXPECT_GE(test, us, (s64)APPLE_RTKIT_DOWN_US);
}

/* A mailbox with a receive enable: both status bits, and no wait for a message after them. */
static void rtk_test_sleep_idle_receive_enable(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	s64 us = S64_MAX;
	bool read;
	int i;

	kunit_activate_static_stub(test, apple_rtkit_counted_fifo, rtk_test_receive_enable);
	for (i = 0; i < 10 && us >= APPLE_RTKIT_DOWN_US; i++)
		us = rtk_test_process_idle(test, 0x2e, false, &read);
	KUNIT_EXPECT_LT(test, us, (s64)APPLE_RTKIT_DOWN_US);
	KUNIT_EXPECT_FALSE(test, ctx->armed);
	us = rtk_test_process_idle(test, 0xe, false, &read);
	KUNIT_EXPECT_GE(test, us, (s64)APPLE_RTKIT_DOWN_US);
}

static irqreturn_t rtk_test_recv_irq(int irq, void *data)
{
	return IRQ_HANDLED;
}

static bool rtk_test_recv_irq_on(struct rtk_test_ctx *ctx)
{
	return !irqd_irq_disabled(irq_get_irq_data(ctx->mbox.irq_recv_not_empty));
}

static void rtk_test_free_recv_irq(void *data)
{
	struct rtk_test_ctx *ctx = data;

	free_irq(ctx->mbox.irq_recv_not_empty, ctx);
	irq_free_desc(ctx->mbox.irq_recv_not_empty);
}

/* As apple_mbox_start() leaves it: a reference to its power, and the receive interrupt enabled */
static void rtk_test_mbox_started(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_mbox *mbox = &ctx->mbox;
	int irq, ret;

	irq = irq_alloc_desc(NUMA_NO_NODE);
	KUNIT_ASSERT_GT(test, irq, 0);
	irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);
	irq_clear_status_flags(irq, IRQ_NOREQUEST);
	ret = request_irq(irq, rtk_test_recv_irq, 0, "apple-rtkit-test", ctx);
	if (ret)
		irq_free_desc(irq);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mbox->irq_recv_not_empty = irq;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, rtk_test_free_recv_irq, ctx), 0);
	mbox->dev = ctx->rtk->dev;
	pm_runtime_get_noresume(mbox->dev);
	mbox->active = true;
	mbox->rx = apple_rtkit_rx;
}

/* All of apple_rtkit_mailbox_off() but the receive enable, for which there are no registers here */
static void rtk_test_mailbox_off(struct apple_rtkit *rtk)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	ctx->run_at_off = ctx->cpu[0] & APPLE_ASC_CPU_CONTROL_RUN;
	apple_rtkit_quiesce_rx(rtk);
}

/*
 * The FIFO of a CPU that has not stopped: each time it has been read, there is another log, until
 * the run bit is off. Once the mailbox is stopped it may have no power.
 */
static void rtk_test_stop_poll(struct apple_rtkit *rtk)
{
	struct rtk_test_ctx *ctx = rtk->cookie;

	KUNIT_EXPECT_TRUE(ctx->test, ctx->mbox.active);
	KUNIT_EXPECT_FALSE(ctx->test, rtk_test_recv_irq_on(ctx));
	rtk_test_polled_poll(rtk);
	if (ctx->cpu[0] & APPLE_ASC_CPU_CONTROL_RUN)
		rtk_test_i2a(ctx, ctx->n_polls + 1, APPLE_RTKIT_EP_SYSLOG, RTK_TEST_LOG);
}

/* A message whose handling, with an answer at its end, outlasts all waits of the stop */
static void rtk_test_busy_msg(struct work_struct *work)
{
	struct rtk_test_ctx *ctx = container_of(work, struct rtk_test_ctx, busy);

	msleep(4 * APPLE_RTKIT_DOWN_US / USEC_PER_MSEC);
	ctx->busy_after_stop = !(READ_ONCE(ctx->cpu[0]) & APPLE_ASC_CPU_CONTROL_RUN);
}

/* The stop of a firmware that acknowledges both idles, but whose CPU goes on */
static void rtk_test_sleep_stop(struct kunit *test, bool counted)
{
	struct rtk_test_ctx *ctx = test->priv;
	struct apple_rtkit *rtk = ctx->rtk;

	rtk_test_polled_setup(test, -1);
	rtk_test_mbox_started(test);
	kunit_activate_static_stub(test, apple_rtkit_counted_fifo,
				   counted ? rtk_test_counted_fifo : rtk_test_receive_enable);
	kunit_activate_static_stub(test, apple_rtkit_mailbox_off, rtk_test_mailbox_off);
	kunit_activate_static_stub(test, apple_rtkit_polled_poll, rtk_test_stop_poll);
	ctx->on_send = rtk_test_idle_on_send;
	ctx->cpu[0] = APPLE_ASC_CPU_CONTROL_RUN;
	ctx->cpu[1] = 0xd;
	rtk_test_i2a(ctx, 1, APPLE_RTKIT_EP_SYSLOG, RTK_TEST_LOG);
	INIT_WORK(&ctx->busy, rtk_test_busy_msg);
	queue_work(rtk->wq, &ctx->busy);
	/* Behind it waits one for the client. */
	set_bit(APPLE_RTKIT_APP_ENDPOINT_START, rtk->endpoints);
	rtk_test_deliver(ctx, APPLE_RTKIT_APP_ENDPOINT_START, 0);

	KUNIT_EXPECT_EQ(test, apple_rtkit_sleep_stop(rtk, (__force void __iomem *)ctx->cpu), 0);
	KUNIT_EXPECT_EQ(test, ctx->cpu[0], 0U);
	KUNIT_EXPECT_FALSE(test, ctx->mbox.active);
	KUNIT_EXPECT_NULL(test, ctx->mbox.rx);

	/* The stop waits for the handler that runs, and nothing else is handled or answered. */
	flush_workqueue(rtk->wq);
	KUNIT_EXPECT_FALSE(test, ctx->busy_after_stop);
	KUNIT_EXPECT_EQ(test, ctx->n_recv, 0U);
	KUNIT_EXPECT_EQ(test, ctx->n_sent, 2U);

	/* The mailbox's next start enables the interrupt, and does so once. */
	KUNIT_EXPECT_FALSE(test, rtk_test_recv_irq_on(ctx));
	enable_irq(ctx->mbox.irq_recv_not_empty);
	KUNIT_EXPECT_TRUE(test, rtk_test_recv_irq_on(ctx));
}

/* A counted FIFO is read when the CPU can't add to it any more, and before the mailbox stops. */
static void rtk_test_sleep_stop_counted_fifo(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;

	rtk_test_sleep_stop(test, true);
	KUNIT_EXPECT_EQ(test, ctx->n_i2a, 1U);
	KUNIT_EXPECT_EQ(test, ctx->i2a_next, ctx->n_i2a);
}

/* A receive enable goes off before the run bit, and what waits behind it is left there. */
static void rtk_test_sleep_stop_receive_enable(struct kunit *test)
{
	struct rtk_test_ctx *ctx = test->priv;

	rtk_test_sleep_stop(test, false);
	KUNIT_EXPECT_TRUE(test, ctx->run_at_off);
	KUNIT_EXPECT_EQ(test, ctx->n_polls, 0U);
}

static struct kunit_case apple_rtkit_test_cases[] = {
	KUNIT_CASE(rtk_test_ans_managed_idle_pair),
	KUNIT_CASE(rtk_test_ans_managed_stale),
	KUNIT_CASE(rtk_test_ans_managed_refuse),
	KUNIT_CASE(rtk_test_hello_accepts_supported),
	KUNIT_CASE(rtk_test_hello_rejects_unsupported),
	KUNIT_CASE(rtk_test_hello_client_version),
	KUNIT_CASE(rtk_test_epmap_starts_system_endpoints),
	KUNIT_CASE(rtk_test_epmap_multipart),
	KUNIT_CASE(rtk_test_epmap_flags),
	KUNIT_CASE(rtk_test_epmap_retained),
	KUNIT_CASE(rtk_test_power_acks),
	KUNIT_CASE(rtk_test_retained_quiesced),
	KUNIT_CASE(rtk_test_idle_notify),
	KUNIT_CASE(rtk_test_send_checks),
	KUNIT_CASE(rtk_test_endpoint_timeout),
	KUNIT_CASE(rtk_test_buffer_timeout),
	KUNIT_CASE(rtk_test_kdebug_address),
	KUNIT_CASE(rtk_test_app_endpoint_dispatch),
	KUNIT_CASE(rtk_test_buffer_reply),
	KUNIT_CASE(rtk_test_buffer_request_invalid),
	KUNIT_CASE(rtk_test_buffer_reply_address),
	KUNIT_CASE(rtk_test_crashlog_signed_iova),
	KUNIT_CASE(rtk_test_buffer_range),
	KUNIT_CASE(rtk_test_buffer_size),
	KUNIT_CASE(rtk_test_oslog_signed_iova),
	KUNIT_CASE(rtk_test_oslog_address),
	KUNIT_CASE(rtk_test_placed_buffers),
	KUNIT_CASE(rtk_test_oslog_buffer_request),
	KUNIT_CASE(rtk_test_syslog_log),
	KUNIT_CASE(rtk_test_syslog_index_range),
	KUNIT_CASE(rtk_test_syslog_no_geometry),
	KUNIT_CASE(rtk_test_kdebug),
	KUNIT_CASE(rtk_test_coreanalytics_encoding),
	KUNIT_CASE(rtk_test_coreanalytics_timeout),
	KUNIT_CASE(rtk_test_coreanalytics_rx),
	KUNIT_CASE(rtk_test_crashlog_handshake_then_crash),
	KUNIT_CASE(rtk_test_crashlog_retained_reinit_then_crash),
	KUNIT_CASE(rtk_test_crashlog_retained_cleared_on_iop_on),
	KUNIT_CASE(rtk_test_crashlog_report_only),
	KUNIT_CASE(rtk_test_crashlog_failed_echo),
	KUNIT_CASE(rtk_test_crashlog_startup_timeout),
	KUNIT_CASE(rtk_test_crashlog_map_retry),
	KUNIT_CASE(rtk_test_crashlog_poll_budget),
	KUNIT_CASE(rtk_test_crashlog_unreadable),
	KUNIT_CASE(rtk_test_crashlog_duplicate),
	KUNIT_CASE(rtk_test_crashlog_no_mapping),
	KUNIT_CASE(rtk_test_crashlog_header_valid),
	KUNIT_CASE(rtk_test_quiesce_cancels_crashlog_late),
	KUNIT_CASE(rtk_test_slept_return_without_flag),
	KUNIT_CASE(rtk_test_ioreport_snapshot_ok),
	KUNIT_CASE(rtk_test_ioreport_late_reply_rejected_until_drained),
	KUNIT_CASE(rtk_test_ioreport_unsolicited_reply_and_send_error),
	KUNIT_CASE(rtk_test_ioreport_no_premature_publish),
	KUNIT_CASE(rtk_test_ioreport_publish_serialized_with_lock),
	KUNIT_CASE(rtk_test_ioreport_placed_buffer_published),
	KUNIT_CASE(rtk_test_polled_echo_waits_for_room),
	KUNIT_CASE(rtk_test_polled_send_waits_for_room),
	KUNIT_CASE(rtk_test_polled_echo_fifo_order),
	KUNIT_CASE(rtk_test_polled_echo_overflow),
	KUNIT_CASE(rtk_test_polled_echo_tx_stuck),
	KUNIT_CASE(rtk_test_polled_ack_waits_for_echo),
	KUNIT_CASE(rtk_test_polled_begin_owed_and_rx),
	KUNIT_CASE(rtk_test_polled_end_hands_off),
	KUNIT_CASE(rtk_test_polled_app_ack),
	KUNIT_CASE(rtk_test_polled_app_ack_handoff),
	KUNIT_CASE(rtk_test_idle_notify_states),
	KUNIT_CASE(rtk_test_polled_down_last_message),
	KUNIT_CASE(rtk_test_polled_down_stale_last_message),
	KUNIT_CASE(rtk_test_polled_down_log_first),
	KUNIT_CASE(rtk_test_polled_down_no_last_message),
	KUNIT_CASE(rtk_test_polled_down_running),
	KUNIT_CASE(rtk_test_polled_down_not_quiet),
	KUNIT_CASE(rtk_test_polled_down_irqs_on),
	KUNIT_CASE(rtk_test_polled_idle_unanswered),
	KUNIT_CASE(rtk_test_polled_idle_receive_enable),
	KUNIT_CASE(rtk_test_recv_off_counted_fifo),
	KUNIT_CASE(rtk_test_sleep_idle_last_message),
	KUNIT_CASE(rtk_test_sleep_idle_receive_enable),
	KUNIT_CASE(rtk_test_sleep_stop_counted_fifo),
	KUNIT_CASE(rtk_test_sleep_stop_receive_enable),
	KUNIT_CASE(rtk_test_hold_rx_flushes_sync_ack_without_sync_syslog_ack),
	KUNIT_CASE(rtk_test_readopt_balances_saved_jobs_on_cancel),
	KUNIT_CASE(rtk_test_saved_queue_duplicate_tracked),
	KUNIT_CASE(rtk_test_saved_queue_duplicate_untracked),
	KUNIT_CASE(rtk_test_detach_balances_saved_jobs),
	KUNIT_CASE(rtk_test_late_disarm_echoes_oslog),
	KUNIT_CASE(rtk_test_saved_work_echoes_oslog),
	KUNIT_CASE(rtk_test_saved_idle_quiet),
	KUNIT_CASE(rtk_test_saved_idle_event_first),
	KUNIT_CASE(rtk_test_saved_idle_two_events),
	KUNIT_CASE(rtk_test_saved_idle_log_word),
	KUNIT_CASE(rtk_test_saved_idle_event_log_word),
	KUNIT_CASE(rtk_test_saved_idle_timeout),
	KUNIT_CASE(rtk_test_reset_session_clears_oslog_owed),
	KUNIT_CASE(rtk_test_prepare_restart_clears_oslog_owed),
	KUNIT_CASE(rtk_test_readopt_clears_oslog_owed),
	{}
};

static struct kunit_suite apple_rtkit_test_suite = {
	.name = "apple-rtkit",
	.init = rtk_test_init,
	.exit = rtk_test_exit,
	.test_cases = apple_rtkit_test_cases,
};

kunit_test_suite(apple_rtkit_test_suite);
