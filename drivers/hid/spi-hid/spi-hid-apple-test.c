// SPDX-License-Identifier: GPL-2.0
/* Fault injection for the Apple SPI HID command/response path. */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/sched/task.h>

static const u8 spihid_test_dimensions[] = {
	0xd9, 0x10, 0x27, 0, 0, 0x70, 0x17, 0, 0,
	0x78, 0xec, 0x48, 0xf4, 0x88, 0x13, 0xb8, 0x0b,
};

struct spihid_test {
	struct spihid_apple *spihid;
	struct kunit *test;
	unsigned int writes;
	unsigned int bad_status;
	const u8 *bad_status_bytes;
	unsigned int corrupt_replies;
	int spi_error;
	unsigned int spi_error_at_write;
	bool stale_first;
	bool answer_probe;
	int drop_iface_info;
	int drop_report_desc;
	bool in_irq;
	unsigned int reg_calls;
	u8 reg_devices[SPIHID_MAX_DEVICES];
	int reg_fail_device;
	int reg_fail_err;
	bool reg_saw_irq_context;
	bool reg_tp_get_report;
	int reg_tp_get_report_ret;
};

static void spihid_test_reply(struct spihid_test *ctx, u8 device, u8 id, u8 report, bool corrupt)
{
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_transfer_packet *pkt = (void *)spihid->rx_buf;
	struct spihid_msg_hdr *hdr = (void *)pkt->data;
	size_t len = sizeof(spihid_test_dimensions);

	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = SPIHID_WRITE_PACKET;
	pkt->device = device;
	pkt->length = cpu_to_le16(sizeof(*hdr) + len + 2);
	hdr->unknown0 = 0x32;
	hdr->unknown1 = report;
	hdr->id = id;
	hdr->length = cpu_to_le16(len);
	memcpy(pkt->data + sizeof(*hdr), spihid_test_dimensions, len);
	put_unaligned_le16(crc16(0, pkt->data, sizeof(*hdr) + len),
			   pkt->data + sizeof(*hdr) + len);
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet, crc16)));
	if (corrupt)
		pkt->crc16 ^= cpu_to_le16(1);
	spihid_process_read(spihid);
}

static void spihid_test_send_response(struct spihid_test *ctx, u8 device,
				      u8 unk0, u8 unk1, u8 unk2, u8 id,
				      const u8 *payload, size_t len)
{
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_transfer_packet *pkt = (void *)spihid->rx_buf;
	struct spihid_msg_hdr *hdr = (void *)pkt->data;

	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = SPIHID_WRITE_PACKET;
	pkt->device = device;
	pkt->length = cpu_to_le16(sizeof(*hdr) + len + sizeof(__le16));
	hdr->unknown0 = unk0;
	hdr->unknown1 = unk1;
	hdr->unknown2 = unk2;
	hdr->id = id;
	hdr->length = cpu_to_le16(len);
	memcpy(pkt->data + sizeof(*hdr), payload, len);
	put_unaligned_le16(crc16(0, pkt->data, sizeof(*hdr) + len),
			   pkt->data + sizeof(*hdr) + len);
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet, crc16)));
	ctx->in_irq = true;
	spihid_process_read(spihid);
	ctx->in_irq = false;
}

static void spihid_test_answer_probe_req(struct spihid_test *ctx,
					 const struct spihid_msg_hdr *hdr)
{
	static const u8 report_desc[16] = {
		0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01,
		0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0xc0, 0xc0,
	};

	switch (hdr->unknown1) {
	case 0x01: {
		static const char vendor[] = "Apple Inc.";
		static const char product[] = "Apple Internal Keyboard / Trackpad";
		static const char serial[] = "TEST0001";
		struct spihid_device_info *info;
		u8 payload[128] = {};
		u16 off = sizeof(*info);

		info = (struct spihid_device_info *)payload;
		info->num_devices = cpu_to_le16(4);
		info->vendor_id = cpu_to_le16(0x05ac);
		info->product_id = cpu_to_le16(0x0281);
		info->version_number = cpu_to_le16(0x0100);
		info->vendor_str[0] = cpu_to_le16(off);
		info->vendor_str[1] = cpu_to_le16(strlen(vendor));
		memcpy(payload + off, vendor, strlen(vendor));
		off += strlen(vendor);
		info->product_str[0] = cpu_to_le16(off);
		info->product_str[1] = cpu_to_le16(strlen(product));
		memcpy(payload + off, product, strlen(product));
		off += strlen(product);
		info->serial_str[0] = cpu_to_le16(off);
		info->serial_str[1] = cpu_to_le16(strlen(serial));
		memcpy(payload + off, serial, strlen(serial));
		off += strlen(serial);
		spihid_test_send_response(ctx, SPIHID_DEVICE_ID_MNGT, 0x20,
					  0x01, SPIHID_DEVICE_ID_INFO, hdr->id,
					  payload, off);
		break;
	}
	case 0x02: {
		static const char * const names[SPIHID_MAX_DEVICES] = {
			"Mngt", "Keyboard", "Trackpad", "Actuator"
		};
		struct spihid_iface_info *info;
		u8 payload[64] = {};
		u16 off = sizeof(*info);
		const char *name;
		size_t nlen;

		if (hdr->unknown2 >= SPIHID_MAX_DEVICES ||
		    (ctx->drop_iface_info >= 0 &&
		     hdr->unknown2 == (u8)ctx->drop_iface_info))
			break;
		name = names[hdr->unknown2];
		nlen = strlen(name);
		info = (struct spihid_iface_info *)payload;
		info->interface_num = hdr->unknown2;
		info->max_input_report_len = cpu_to_le16(64);
		info->max_output_report_len = cpu_to_le16(64);
		info->max_control_report_len = cpu_to_le16(64);
		info->name_offset = cpu_to_le16(off);
		info->name_length = cpu_to_le16(nlen);
		memcpy(payload + off, name, nlen);
		spihid_test_send_response(ctx, SPIHID_DEVICE_ID_MNGT, 0x20,
					  0x02, hdr->unknown2, hdr->id,
					  payload, off + nlen);
		break;
	}
	case 0x10:
		if (ctx->drop_report_desc >= 0 &&
		    hdr->unknown2 == (u8)ctx->drop_report_desc)
			break;
		spihid_test_send_response(ctx, SPIHID_DEVICE_ID_MNGT, 0x20,
					  0x10, hdr->unknown2, hdr->id,
					  report_desc, sizeof(report_desc));
		break;
	default:
		break;
	}
}

static int spihid_test_transfer(struct spi_controller *ctlr,
				struct spi_message *msg)
{
	struct spihid_test *ctx = *(struct spihid_test **)spi_controller_get_devdata(ctlr);
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_transfer_packet *pkt = (void *)spihid->tx_buf;
	struct spihid_msg_hdr *hdr = (void *)pkt->data;

	ctx->writes++;
	if (ctx->spi_error &&
	    (!ctx->spi_error_at_write || ctx->writes == ctx->spi_error_at_write)) {
		msg->status = ctx->spi_error;
		spi_finalize_current_message(ctlr);
		return 0;
	}

	if (ctx->writes <= ctx->bad_status) {
		const u8 *bad = ctx->bad_status_bytes ?: spi_hid_apple_status_unavailable;

		memcpy(spihid->status_buf, bad, sizeof(spi_hid_apple_status_unavailable));
	} else {
		memcpy(spihid->status_buf, spi_hid_apple_status_ok,
		       sizeof(spi_hid_apple_status_ok));
		if (hdr->unknown0 == 0x20 && ctx->answer_probe) {
			spihid_test_answer_probe_req(ctx, hdr);
		} else if (hdr->unknown0 == 0x32 && !ctx->in_irq) {
			/*
			 * Mirror IRQF_ONESHOT: a GET_REPORT sent while the
			 * threaded IRQ handler is still blocked cannot receive
			 * its reply packet until the handler returns.
			 */
			if (ctx->stale_first) {
				spihid_test_reply(ctx, SPIHID_DEVICE_ID_KBD,
						  hdr->id, hdr->unknown1, false);
				KUNIT_EXPECT_EQ(ctx->test, spihid->tp.reply_len, 0);
				KUNIT_EXPECT_EQ(ctx->test, spihid->kbd.reply_len, 0);
				spihid_test_reply(ctx, pkt->device, hdr->id - 1,
						  hdr->unknown1, false);
				KUNIT_EXPECT_EQ(ctx->test, spihid->tp.reply_len, 0);
				spihid_test_reply(ctx, pkt->device, hdr->id,
						  hdr->unknown1 + 1, false);
				KUNIT_EXPECT_EQ(ctx->test, spihid->tp.reply_len, 0);
			}
			/* Complete before spi_sync returns, like an early IRQ. */
			spihid_test_reply(ctx, pkt->device, hdr->id, hdr->unknown1,
					  ctx->writes <= ctx->corrupt_replies);
		}
	}
	msg->status = 0;
	msg->actual_length = sizeof(*pkt) + sizeof(spi_hid_apple_status_ok);
	spi_finalize_current_message(ctlr);
	return 0;
}

static void spihid_test_unregister_controller(void *data)
{
	spi_unregister_controller(data);
}

static void spihid_test_unregister_device(void *data)
{
	spi_unregister_device(data);
}

static int spihid_test_init(struct kunit *test)
{
	struct spi_board_info info = {
		.modalias = "spihid-kunit",
		.max_speed_hz = 1000000,
	};
	struct spi_controller *ctlr;
	struct spihid_test *ctx;
	struct spihid_apple *spihid;
	struct device *parent;
	int ret;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	spihid = kunit_kzalloc(test, sizeof(*spihid), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, spihid);
	ctx->spihid = spihid;
	ctx->test = test;
	ctx->drop_iface_info = -1;
	ctx->drop_report_desc = -1;
	test->priv = ctx;

	parent = kunit_device_register(test, "spihid-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	ctlr = spi_alloc_host(parent, sizeof(ctx));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	*(struct spihid_test **)spi_controller_get_devdata(ctlr) = ctx;
	ctlr->transfer_one_message = spihid_test_transfer;
	ret = spi_register_controller(ctlr);
	if (ret) {
		spi_controller_put(ctlr);
		return ret;
	}
	ret = kunit_add_action_or_reset(test, spihid_test_unregister_controller, ctlr);
	KUNIT_ASSERT_EQ(test, ret, 0);
	spihid->spidev = spi_new_device(ctlr, &info);
	KUNIT_ASSERT_NOT_NULL(test, spihid->spidev);
	ret = kunit_add_action_or_reset(test, spihid_test_unregister_device, spihid->spidev);
	KUNIT_ASSERT_EQ(test, ret, 0);

	spihid->rx_buf = kunit_kzalloc(test, SPIHID_MAX_INPUT_REPORT_SIZE, GFP_KERNEL);
	spihid->report.buf = kunit_kzalloc(test, SPIHID_MAX_INPUT_REPORT_SIZE, GFP_KERNEL);
	spihid->tx_buf = kunit_kzalloc(test, sizeof(struct spihid_transfer_packet), GFP_KERNEL);
	spihid->status_buf = kunit_kzalloc(test, sizeof(spi_hid_apple_status_ok), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, spihid->rx_buf);
	KUNIT_ASSERT_NOT_NULL(test, spihid->report.buf);
	KUNIT_ASSERT_NOT_NULL(test, spihid->tx_buf);
	KUNIT_ASSERT_NOT_NULL(test, spihid->status_buf);
	mutex_init(&spihid->tx_lock);
	mutex_init(&spihid->get_report_lock);
	spin_lock_init(&spihid->reply_lock);
	init_waitqueue_head(&spihid->wait);
	spihid_set_power(spihid, SPIHID_PWR_ON);
	spihid->tp.id = SPIHID_DEVICE_ID_TP;
	spihid_apple_setup_spi_msgs(spihid);
	return 0;
}

static void spihid_test_bad_status(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	ctx->bad_status = SPIHID_GET_REPORT_ATTEMPTS;
	memset(buf, 0xa5, sizeof(buf));
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, ret, -EPROTO);
	KUNIT_EXPECT_EQ(test, ctx->writes, SPIHID_GET_REPORT_ATTEMPTS);
	KUNIT_EXPECT_EQ(test, buf[0], 0xa5);
	KUNIT_EXPECT_FALSE(test, ctx->spihid->tp.reply_pending);
	/* A rejected attempt must not leave a waiter for a late reply. */
	spihid_test_reply(ctx, SPIHID_DEVICE_ID_TP, ctx->spihid->msg_id - 1, 0xd9, false);
	KUNIT_EXPECT_EQ(test, ctx->spihid->tp.reply_len, 0);
}

static void spihid_test_later_get_bad_status(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	u8 mt[] = { 0x02, 0x01 };
	u8 buf[32];
	int ret;

	/* Earlier successful traffic must not prevent later GET recovery. */
	spihid->msg_id = 9;
	ret = spihid_get_report(spihid, &spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_ASSERT_EQ(test, ctx->writes, 1);

	/* First input open sends the MT SET immediately before dimensions. */
	ret = spihid_apple_request(spihid, SPIHID_DEVICE_ID_TP, 0x52,
				   mt[0], 0, 2, mt, sizeof(mt), NULL);
	KUNIT_ASSERT_EQ(test, ret, sizeof(mt));
	KUNIT_ASSERT_EQ(test, ctx->writes, 2);

	/* Reproduce report d9, id 11, status 9c 17 e5 f8, then succeed. */
	ctx->bad_status = 3;
	ctx->stale_first = true;
	memset(buf, 0xa5, sizeof(buf));
	ret = spihid_get_report(spihid, &spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, ctx->writes, 4);
	KUNIT_EXPECT_EQ(test, spihid->msg_id, 13);
	KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions, ret);
	KUNIT_EXPECT_EQ(test, buf[ret], 0xa5);
	KUNIT_EXPECT_FALSE(test, spihid->tp.reply_pending);
}

static void spihid_test_crc_timeout_retry(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	ctx->corrupt_replies = 1;
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, ctx->writes, 2);
	KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions, ret);
}

static void spihid_test_stale_reply(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	ctx->corrupt_replies = 1;
	ctx->stale_first = true;
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, ctx->writes, 2);
	KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions, ret);
}

static void spihid_test_retry_limit(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	ctx->corrupt_replies = SPIHID_GET_REPORT_ATTEMPTS;
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->writes, SPIHID_GET_REPORT_ATTEMPTS);
	KUNIT_EXPECT_FALSE(test, ctx->spihid->tp.reply_pending);
	/* A reply arriving after timeout must not publish stale data. */
	spihid_test_reply(ctx, SPIHID_DEVICE_ID_TP, ctx->spihid->msg_id - 1, 0xd9, false);
	KUNIT_EXPECT_EQ(test, ctx->spihid->tp.reply_len, 0);
}

static void spihid_test_short_buffer(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	memset(buf, 0xa5, sizeof(buf));
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, 4);
	KUNIT_EXPECT_EQ(test, ret, 4);
	KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions, 4);
	KUNIT_EXPECT_EQ(test, buf[4], 0xa5);
	KUNIT_EXPECT_EQ(test, buf[7], 0xa5);

	/* A larger destination must not cause a source overread either. */
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, buf[sizeof(spihid_test_dimensions)], 0xa5);
}

static void spihid_test_mixed_retry_limit(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[32];
	int ret;

	/* Status rejection and lost replies share one bounded budget. */
	ctx->bad_status = 1;
	ctx->corrupt_replies = SPIHID_GET_REPORT_ATTEMPTS;
	memset(buf, 0xa5, sizeof(buf));
	ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx->writes, SPIHID_GET_REPORT_ATTEMPTS);
	KUNIT_EXPECT_EQ(test, buf[0], 0xa5);
	KUNIT_EXPECT_FALSE(test, ctx->spihid->tp.reply_pending);
}

static void spihid_test_spi_error_no_retry(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	static const int errors[] = { -EIO, -EPROTO };
	u8 buf[32];
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(errors); i++) {
		ctx->writes = 0;
		ctx->spi_error = errors[i];
		memset(buf, 0xa5, sizeof(buf));
		ret = spihid_get_report(ctx->spihid, &ctx->spihid->tp, 0xd9,
					buf, sizeof(buf));
		KUNIT_EXPECT_EQ(test, ret, errors[i]);
		KUNIT_EXPECT_EQ(test, ctx->writes, 1);
		KUNIT_EXPECT_EQ(test, buf[0], 0xa5);
		KUNIT_EXPECT_FALSE(test, ctx->spihid->tp.reply_pending);
	}
}

static void spihid_test_no_set_retry(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 buf[] = { 0x21, 0 };
	int ret;

	ctx->bad_status = 1;
	ret = spihid_apple_request(ctx->spihid, SPIHID_DEVICE_ID_AUX,
				   0x52, buf[0], 0, 2, buf, sizeof(buf), NULL);
	KUNIT_EXPECT_EQ(test, ret, sizeof(buf));
	KUNIT_EXPECT_EQ(test, ctx->writes, 1);
}

static void spihid_test_fragment(struct spihid_apple *spihid, u16 offset,
				 u16 remain)
{
	struct spihid_transfer_packet *pkt = (void *)spihid->rx_buf;

	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = SPIHID_READ_PACKET;
	pkt->device = SPIHID_DEVICE_ID_TP;
	pkt->offset = cpu_to_le16(offset);
	pkt->remain = cpu_to_le16(remain);
	pkt->length = cpu_to_le16(sizeof(pkt->data));
	memset(pkt->data, 0x5a, sizeof(pkt->data));
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet, crc16)));
	spihid_process_read(spihid);
}

/* A fragmented message longer than the reassembly buffer is dropped. */
static void spihid_test_oversized_message(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	const size_t frag = sizeof(((struct spihid_transfer_packet *)0)->data);
	const size_t total = SPIHID_MAX_INPUT_REPORT_SIZE + 2 * frag;
	const size_t guard = 2 * frag;
	size_t offset, i;
	u8 *buf;

	/* Room past the real buffer size, so an overrun is visible. */
	buf = kunit_kzalloc(test, SPIHID_MAX_INPUT_REPORT_SIZE + guard,
			    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	memset(buf + SPIHID_MAX_INPUT_REPORT_SIZE, 0xc3, guard);
	spihid->report.buf = buf;

	/* Every fragment but the last, so the message never completes. */
	for (offset = 0; offset + frag < total; offset += frag) {
		spihid_test_fragment(spihid, offset, total - offset - frag);
		KUNIT_EXPECT_LE(test, spihid->report.length,
				SPIHID_MAX_INPUT_REPORT_SIZE);
		KUNIT_EXPECT_LE(test, spihid->report.offset,
				SPIHID_MAX_INPUT_REPORT_SIZE);
	}

	for (i = 0; i < guard; i++)
		if (buf[SPIHID_MAX_INPUT_REPORT_SIZE + i] != 0xc3)
			break;
	KUNIT_EXPECT_EQ(test, i, guard);
}

/* A message that fills the buffer exactly is still reassembled. */
static void spihid_test_max_message(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	const size_t frag = sizeof(((struct spihid_transfer_packet *)0)->data);
	const size_t total = SPIHID_MAX_INPUT_REPORT_SIZE;
	size_t offset;

	for (offset = 0; offset + frag < total; offset += frag) {
		spihid_test_fragment(spihid, offset, total - offset - frag);
		KUNIT_EXPECT_EQ(test, spihid->report.offset, offset + frag);
		KUNIT_EXPECT_EQ(test, spihid->report.length, total);
	}
}

/* The management interface has no descriptor buffer. */
static void spihid_test_mngt_report_desc(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	u8 desc[16] = { 0x05, 0x01 };

	KUNIT_EXPECT_NULL(test, ctx->spihid->mngt.hid_desc);
	KUNIT_EXPECT_FALSE(test,
			   spihid_process_iface_hid_report_desc(ctx->spihid,
								SPIHID_DEVICE_ID_MNGT,
								desc, sizeof(desc)));
	KUNIT_EXPECT_EQ(test, ctx->spihid->mngt.hid_desc_len, 0);
}

/*
 * A transport that logs what the core asks of it. Its disable_irq() stands
 * for the real one, which returns only after the threaded handler has run.
 */
struct spihid_test_ops {
	struct spihid_apple_ops ops;
	struct spihid_test *ctx;
	struct spi_device *spi;
	char log[64];
	size_t log_len;
	bool boot;		/* enable_irq() delivers the boot message */
	int irq_enabled;
	int power_error;
	bool hid_at_irq_off;	/* a HID device still existed at disable_irq() */
	int power_at_irq_off;
	ktime_t hid_suspended;	/* when the HID driver's suspend ran */
	ktime_t led_sent;	/* when the queued LED report went out */
};

#define to_spihid_test_ops(o) container_of(o, struct spihid_test_ops, ops)

static void spihid_test_log(struct spihid_test_ops *t, const char *what)
{
	t->log_len += scnprintf(t->log + t->log_len, sizeof(t->log) - t->log_len,
				"%s ", what);
}

static int spihid_test_power_on(struct spihid_apple_ops *ops)
{
	struct spihid_test_ops *t = to_spihid_test_ops(ops);

	spihid_test_log(t, "on");
	return t->power_error;
}

static int spihid_test_power_off(struct spihid_apple_ops *ops)
{
	spihid_test_log(to_spihid_test_ops(ops), "off");
	return 0;
}

static int spihid_test_enable_irq(struct spihid_apple_ops *ops)
{
	struct spihid_test_ops *t = to_spihid_test_ops(ops);
	struct spihid_apple *spihid = spi_get_drvdata(t->spi);

	spihid_test_log(t, "irq-on");
	t->irq_enabled++;
	if (t->boot) {
		/* The fake controller now answers this state's transfers. */
		t->ctx->spihid = spihid;
		spihid->status_booted = true;
		wake_up_interruptible(&spihid->wait);
	}
	return 0;
}

static int spihid_test_disable_irq(struct spihid_apple_ops *ops)
{
	struct spihid_test_ops *t = to_spihid_test_ops(ops);
	struct spihid_apple *spihid = spi_get_drvdata(t->spi);

	spihid_test_log(t, "irq-off");
	t->irq_enabled--;
	t->hid_at_irq_off = spihid->kbd.hid || spihid->tp.hid || spihid->aux.hid;
	t->power_at_irq_off = atomic_read(&spihid->power);
	return 0;
}

static int spihid_test_enable_irq_wake(struct spihid_apple_ops *ops)
{
	spihid_test_log(to_spihid_test_ops(ops), "wake-on");
	return 0;
}

static int spihid_test_disable_irq_wake(struct spihid_apple_ops *ops)
{
	spihid_test_log(to_spihid_test_ops(ops), "wake-off");
	return 0;
}

static struct spihid_test_ops *spihid_test_ops_init(struct kunit *test,
						    struct spi_device *spi)
{
	struct spihid_test_ops *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->ctx = test->priv;
	t->spi = spi;
	t->ops.power_on = spihid_test_power_on;
	t->ops.power_off = spihid_test_power_off;
	t->ops.enable_irq = spihid_test_enable_irq;
	t->ops.disable_irq = spihid_test_disable_irq;
	t->ops.enable_irq_wake = spihid_test_enable_irq_wake;
	t->ops.disable_irq_wake = spihid_test_disable_irq_wake;
	return t;
}

/*
 * The IRQ is requested before the core's device-managed state, so devres
 * frees that state first when probe fails. A probe that fails after it
 * enabled the IRQ must have stopped the handler and powered the controller
 * off by the time it returns.
 */
static void spihid_test_probe_fails(struct kunit *test, bool boot, int expected)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *orig = ctx->spihid;
	struct spi_device *spi = orig->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);
	void *group;
	int ret;

	t->boot = boot;
	group = devres_open_group(&spi->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	ret = spihid_apple_core_probe(spi, &t->ops);

	KUNIT_EXPECT_EQ(test, ret, expected);
	KUNIT_EXPECT_STREQ(test, t->log, "on irq-on irq-off off ");
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);
	KUNIT_EXPECT_EQ(test, t->power_at_irq_off, SPIHID_PWR_OFF);

	ctx->spihid = orig;
	spi_set_drvdata(spi, orig);
	devres_release_group(&spi->dev, group);
}

/* No boot message: probe gives up waiting for the device to boot. */
static void spihid_test_probe_boot_timeout(struct kunit *test)
{
	spihid_test_probe_fails(test, false, -ENODEV);
}

/* Booted, but the device information never comes. */
static void spihid_test_probe_info_timeout(struct kunit *test)
{
	spihid_test_probe_fails(test, true, -ENODEV);
}

static void spihid_test_probe_info_error(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;

	ctx->spi_error = -EIO;
	spihid_test_probe_fails(test, true, -EIO);
	KUNIT_EXPECT_EQ(test, ctx->writes, 1);
}

#ifdef CONFIG_PM_SLEEP
static void spihid_test_reset_failure(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spi_device *spi = spihid->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);

	spihid->ops = &t->ops;
	spi_set_drvdata(spi, spihid);
	spihid_set_power(spihid, SPIHID_PWR_OFF);
	t->power_error = -EIO;
	t->boot = true;

	KUNIT_EXPECT_EQ(test, spihid_apple_core_resume(&spi->dev), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_OFF);
	KUNIT_EXPECT_STREQ(test, t->log, "on off ");
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);

	/* Another sleep must not disable the IRQ a second time. */
	t->power_error = 0;
	KUNIT_ASSERT_EQ(test, spihid_apple_core_suspend(&spi->dev), 0);
	KUNIT_EXPECT_EQ(test, spihid_apple_core_resume(&spi->dev), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_ON);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);
	spihid_apple_core_remove(spi);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);
}

/*
 * Hibernation freeze and poweroff must power the controller off and leave
 * irq_wake_enabled clear even on a wakeup-capable device, so thaw and
 * cold-boot restore power it back up and wait for its boot packet.
 */
static void spihid_test_hibernation_poweroff(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spi_device *spi = spihid->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);

	spihid->ops = &t->ops;
	spi_set_drvdata(spi, spihid);
	spihid->irq_enabled = true;
	t->irq_enabled = 1;
	t->boot = true;
	device_init_wakeup(&spi->dev, true);

	/* Regular suspend still keeps a wakeup-capable controller powered. */
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(&spi->dev), 0);
	KUNIT_EXPECT_TRUE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_ON);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on ");

	t->log_len = 0;
	t->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(&spi->dev), 0);
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_ON);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);
	KUNIT_EXPECT_STREQ(test, t->log, "wake-off irq-on ");

	/* Freeze powers the controller off without arming IRQ wake; thaw reboots it. */
	t->log_len = 0;
	t->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.freeze(&spi->dev), 0);
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_OFF);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off ");

	t->log_len = 0;
	t->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.thaw(&spi->dev), 0);
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_ON);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);
	KUNIT_EXPECT_STREQ(test, t->log, "on irq-on ");

	/* Poweroff powers it off too; cold-boot restore reboots it cleanly. */
	t->log_len = 0;
	t->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.poweroff(&spi->dev), 0);
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_OFF);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off ");

	t->log_len = 0;
	t->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.restore(&spi->dev), 0);
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_enabled);
	KUNIT_EXPECT_EQ(test, atomic_read(&spihid->power), SPIHID_PWR_ON);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);
	KUNIT_EXPECT_STREQ(test, t->log, "on irq-on ");

	device_init_wakeup(&spi->dev, false);
}

static struct spihid_test_ops *spihid_test_wake_setup(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spi_device *spi = spihid->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);

	spihid->ops = &t->ops;
	spi_set_drvdata(spi, spihid);
	spihid->irq_enabled = true;
	t->irq_enabled = 1;
	device_init_wakeup(&spi->dev, true);
	return t;
}

static void spihid_test_wake_done(struct kunit *test, struct spihid_test_ops *t)
{
	struct spihid_test *ctx = test->priv;

	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);
	KUNIT_EXPECT_TRUE(test, ctx->spihid->irq_enabled);
	KUNIT_EXPECT_FALSE(test, ctx->spihid->irq_wake_enabled);
	KUNIT_EXPECT_FALSE(test, ctx->spihid->irq_wake_live);
	device_init_wakeup(&ctx->spihid->spidev->dev, false);
}

static void spihid_test_log_reset(struct spihid_test_ops *t)
{
	t->log_len = 0;
	t->log[0] = '\0';
}

/*
 * A quiet controller: the IRQ is disabled in .suspend and enabled again in
 * suspend_noirq, once the PM core has armed it, so a packet that came in
 * between ends the sleep instead of masking the pin. resume_noirq disables
 * it again for .resume to enable.
 */
static void spihid_test_wake_noirq(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct device *dev = &ctx->spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on ");
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on irq-on ");
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);

	spihid_test_log_reset(t);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-off irq-on ");
	spihid_test_wake_done(test, t);
}

/* A suspend aborted before suspend_noirq still balances the IRQ. */
static void spihid_test_wake_abort_before_noirq(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct device *dev = &ctx->spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on wake-off irq-on ");
	spihid_test_wake_done(test, t);

	/* And the next sleep, which reaches suspend_noirq, enables it there. */
	device_init_wakeup(dev, true);
	spihid_test_log_reset(t);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on irq-on irq-off wake-off irq-on ");
	spihid_test_wake_done(test, t);
}

struct spihid_test_typing {
	struct hrtimer timer;
	struct spihid_apple *spihid;
};

static enum hrtimer_restart spihid_test_typing_fn(struct hrtimer *timer)
{
	struct spihid_test_typing *typing =
		container_of(timer, struct spihid_test_typing, timer);

	atomic_inc(&typing->spihid->irqs);
	hrtimer_forward_now(timer, ms_to_ktime(1));
	return HRTIMER_RESTART;
}

static int spihid_test_wake_hid_suspend(struct hid_device *hdev, pm_message_t message)
{
	struct spihid_test_ops *t = hid_get_drvdata(hdev);

	t->hid_suspended = ktime_get();
	spihid_test_log(t, "hid");
	return 0;
}

static struct hid_driver spihid_test_wake_hid_driver = {
	.name = "spihid-test",
	.suspend = spihid_test_wake_hid_suspend,
};

/*
 * A controller that never goes quiet, as under a resting finger: the wait
 * is bounded and runs before the HID drivers suspend, the system still
 * sleeps with the IRQ armed, and suspend_noirq leaves the IRQ disabled, or
 * every suspend would end at once.
 */
static void spihid_test_wake_never_quiet(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct device *dev = &spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);
	struct spihid_test_typing typing = { .spihid = spihid };
	struct hid_device *hdev = hid_allocate_device();
	ktime_t start;
	s64 ms;

	KUNIT_ASSERT_FALSE(test, IS_ERR(hdev));
	hdev->driver = &spihid_test_wake_hid_driver;
	hid_set_drvdata(hdev, t);
	spihid->tp.hid = hdev;

	hrtimer_setup_on_stack(&typing.timer, spihid_test_typing_fn,
			       CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	start = ktime_get();
	hrtimer_start(&typing.timer, ms_to_ktime(1), HRTIMER_MODE_REL);
	KUNIT_EXPECT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	ms = ktime_ms_delta(ktime_get(), start);
	hrtimer_cancel(&typing.timer);
	destroy_hrtimer_on_stack(&typing.timer);

	KUNIT_EXPECT_GE(test, ms, SPIHID_WAKE_QUIET_TRIES * SPIHID_WAKE_QUIET_MS);
	KUNIT_EXPECT_LT(test, ms, 2000);
	KUNIT_EXPECT_GE(test, ktime_ms_delta(t->hid_suspended, start),
			SPIHID_WAKE_QUIET_TRIES * SPIHID_WAKE_QUIET_MS);
	KUNIT_EXPECT_TRUE(test, spihid->irq_wake_enabled);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "hid irq-off wake-on ");
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "hid irq-off wake-on wake-off irq-on ");
	spihid_test_wake_done(test, t);

	spihid->tp.hid = NULL;
	hdev->driver = NULL;
	hid_destroy_device(hdev);
}

/* Packets the handler reads keep the wait going, the same as the timer above. */
static int spihid_test_reader_fn(void *data)
{
	struct spi_device *spi = data;

	while (!kthread_should_stop()) {
		spihid_apple_core_irq(0, spi);
		usleep_range(1000, 2000);
	}
	return 0;
}

static void spihid_test_wake_handler_counts(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct device *dev = &spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);
	struct task_struct *reader;

	/* Each read fails, so nothing is parsed; only the count matters. */
	ctx->spi_error = -EIO;
	reader = kthread_run(spihid_test_reader_fn, spihid->spidev, "spihid-test-reader");
	KUNIT_ASSERT_FALSE(test, IS_ERR(reader));
	KUNIT_EXPECT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	kthread_stop(reader);
	ctx->spi_error = 0;

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on ");
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	spihid_test_wake_done(test, t);
}

static void spihid_test_led_worker(struct work_struct *work)
{
	struct hid_device *hdev = container_of(work, struct hid_device, led_work);
	struct spihid_test_ops *t = hid_get_drvdata(hdev);

	/* Long enough that only a flush makes .suspend wait for it */
	msleep(30);
	t->led_sent = ktime_get();
	spihid_test_log(t, "led");
}

/*
 * The LED report queued when the input devices suspended goes out first,
 * with the IRQ enabled, and the controller's answer to it is waited for
 * before the HID drivers suspend.
 */
static void spihid_test_wake_led_first(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct device *dev = &spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);
	struct hid_device *hdev = hid_allocate_device();

	KUNIT_ASSERT_FALSE(test, IS_ERR(hdev));
	hdev->driver = &spihid_test_wake_hid_driver;
	hdev->claimed = HID_CONNECT_HIDINPUT;
	hid_set_drvdata(hdev, t);
	INIT_WORK(&hdev->led_work, spihid_test_led_worker);
	spihid->kbd.hid = hdev;

	schedule_work(&hdev->led_work);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "led hid irq-off wake-on ");
	KUNIT_EXPECT_GE(test, ktime_ms_delta(t->hid_suspended, t->led_sent),
			SPIHID_WAKE_QUIET_MS);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	spihid_test_wake_done(test, t);

	flush_work(&hdev->led_work);
	spihid->kbd.hid = NULL;
	hdev->claimed = 0;
	hdev->driver = NULL;
	hid_destroy_device(hdev);
}

/*
 * A quiet sleep leaves nothing behind for the next one: a hibernation freeze
 * on the same device, or a sleep that finds the IRQ already disabled after a
 * failed controller reset, never enables the IRQ in suspend_noirq.
 */
static void spihid_test_wake_no_stale_unmask(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct device *dev = &spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);

	t->boot = true;
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off wake-on irq-on irq-off wake-off irq-on ");

	spihid_test_log_reset(t);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.freeze(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.thaw(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off on irq-on ");

	/* A quiet sleep again, then one after a reset that failed on resume. */
	spihid_test_log_reset(t);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(dev), 0);
	spihid_disable_irq(spihid);
	spihid_test_log_reset(t);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "");
	KUNIT_EXPECT_FALSE(test, spihid->irq_wake_live);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);
	device_init_wakeup(dev, false);
}

/* Hibernation never reaches the noirq callbacks with the IRQ armed. */
static void spihid_test_wake_freeze_noirq(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct device *dev = &ctx->spihid->spidev->dev;
	struct spihid_test_ops *t = spihid_test_wake_setup(test);

	t->boot = true;
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.freeze(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend_noirq(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off ");
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume_noirq(dev), 0);
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.thaw(dev), 0);
	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off on irq-on ");
	spihid_test_wake_done(test, t);
}
#endif

/* Remove stops the IRQ, and with it report delivery, before the HID devices go. */
static void spihid_test_remove_irq_first(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spihid->spidev);

	spihid->ops = &t->ops;
	spi_set_drvdata(spihid->spidev, spihid);
	spihid->irq_enabled = true;
	spihid->kbd.hid = hid_allocate_device();
	KUNIT_ASSERT_FALSE(test, IS_ERR(spihid->kbd.hid));
	spihid->tp.hid = hid_allocate_device();
	KUNIT_ASSERT_FALSE(test, IS_ERR(spihid->tp.hid));

	spihid_apple_core_remove(spihid->spidev);

	KUNIT_EXPECT_STREQ(test, t->log, "irq-off off ");
	KUNIT_EXPECT_TRUE(test, t->hid_at_irq_off);
	KUNIT_EXPECT_EQ(test, t->power_at_irq_off, SPIHID_PWR_OFF);
	KUNIT_EXPECT_NULL(test, spihid->kbd.hid);
	KUNIT_EXPECT_NULL(test, spihid->tp.hid);
}

static void spihid_test_status_classification(struct kunit *test)
{
	static const u8 unknown_bad[4] = { 0xde, 0xad, 0xbe, 0xef };
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	u8 buf[32];
	int ret;

	KUNIT_EXPECT_TRUE(test,
			  spihid_status_unavailable(spi_hid_apple_status_unavailable));
	KUNIT_EXPECT_FALSE(test,
			   spihid_status_unavailable(spi_hid_apple_status_ok));
	KUNIT_EXPECT_FALSE(test, spihid_status_unavailable(unknown_bad));

	/* Transient report-not-available (9c 17 e5 f8) recovers and counts. */
	ctx->bad_status = 1;
	ctx->bad_status_bytes = spi_hid_apple_status_unavailable;
	ret = spihid_get_report(spihid, &spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, ctx->writes, 2);
	KUNIT_EXPECT_EQ(test, spihid->get_report_recovered, 1);

	/* Other bad status words remain replayable within the same budget. */
	ctx->writes = 0;
	ctx->bad_status = 1;
	ctx->bad_status_bytes = unknown_bad;
	ret = spihid_get_report(spihid, &spihid->tp, 0xd9, buf, sizeof(buf));
	KUNIT_ASSERT_EQ(test, ret, sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_EQ(test, ctx->writes, 2);
	KUNIT_EXPECT_EQ(test, spihid->get_report_recovered, 2);
}

static void spihid_test_device_info_strings(struct kunit *test)
{
	static const char vendor[] = "Apple Inc.";
	static const char product[] = "Apple Internal Keyboard / Trackpad";
	static const char serial[] = "FM7123456789ABC";
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_device_info *info;
	u8 payload[128] = {};
	u16 off = sizeof(*info);
	size_t vlen = strlen(vendor);
	size_t plen = strlen(product);
	size_t slen = strlen(serial);

	info = (struct spihid_device_info *)payload;
	info->num_devices = cpu_to_le16(4);
	info->vendor_id = cpu_to_le16(0x05ac);
	info->product_id = cpu_to_le16(0x0281);
	info->version_number = cpu_to_le16(0x0100);

	info->vendor_str[0] = cpu_to_le16(off);
	info->vendor_str[1] = cpu_to_le16(vlen);
	memcpy(payload + off, vendor, vlen);
	off += vlen;

	info->product_str[0] = cpu_to_le16(off);
	info->product_str[1] = cpu_to_le16(plen);
	memcpy(payload + off, product, plen);
	off += plen;

	info->serial_str[0] = cpu_to_le16(off);
	info->serial_str[1] = cpu_to_le16(slen);
	memcpy(payload + off, serial, slen);
	off += slen;

	KUNIT_ASSERT_TRUE(test, spihid_process_device_info(spihid,
							   SPIHID_DEVICE_ID_INFO,
							   payload, off));
	KUNIT_EXPECT_EQ(test, spihid->num_devices, 4U);
	KUNIT_EXPECT_EQ(test, spihid->vendor_id, 0x05acU);
	KUNIT_EXPECT_EQ(test, spihid->product_id, 0x0281U);
	KUNIT_EXPECT_EQ(test, spihid->version_number, 0x0100U);
	KUNIT_EXPECT_STREQ(test, (const char *)spihid->vendor, vendor);
	KUNIT_EXPECT_STREQ(test, (const char *)spihid->product, product);
	KUNIT_EXPECT_STREQ(test, (const char *)spihid->serial, serial);
}

static void spihid_test_send_pkt(struct spihid_apple *spihid, u8 flags,
				 u8 device, u16 offset, u16 remain,
				 const u8 *data, u16 len)
{
	struct spihid_transfer_packet *pkt = (void *)spihid->rx_buf;

	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = flags;
	pkt->device = device;
	pkt->offset = cpu_to_le16(offset);
	pkt->remain = cpu_to_le16(remain);
	pkt->length = cpu_to_le16(len);
	if (len && len <= sizeof(pkt->data))
		memcpy(pkt->data, data, len);
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet, crc16)));
	spihid_process_read(spihid);
}

static void spihid_test_short_continuation(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_msg_hdr *hdr;
	struct spihid_device_info *info;
	u8 msg[sizeof(*hdr) + sizeof(*info) + sizeof(__le16)] = {};
	size_t total = sizeof(msg);
	size_t tail = 4;
	size_t head = total - tail;

	hdr = (struct spihid_msg_hdr *)msg;
	hdr->unknown0 = 0x20;
	hdr->unknown1 = 0x01;
	hdr->unknown2 = SPIHID_DEVICE_ID_INFO;
	hdr->length = cpu_to_le16(sizeof(*info));

	info = (struct spihid_device_info *)(msg + sizeof(*hdr));
	info->num_devices = cpu_to_le16(4);
	info->vendor_id = cpu_to_le16(0x05ac);
	info->product_id = cpu_to_le16(0x0281);
	info->version_number = cpu_to_le16(0x0100);

	put_unaligned_le16(crc16(0, msg, total - sizeof(__le16)),
			   msg + total - sizeof(__le16));

	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_MNGT,
			     0, tail, msg, head);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, head);
	KUNIT_EXPECT_EQ(test, spihid->report.length, total);

	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_MNGT,
			     head, 0, msg + head, tail);
	KUNIT_EXPECT_EQ(test, spihid->vendor_id, 0x05acU);
	KUNIT_EXPECT_EQ(test, spihid->product_id, 0x0281U);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
}

static void spihid_test_tiny_reassembled_rejected(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	u8 frag[4] = { 0x11, 0x22, 0x33, 0x44 };

	/* Zero-length fragment is dropped without altering state. */
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_TP,
			     0, 4, frag, 0);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);

	/* Two tiny fragments summing to < 10 bytes are safely rejected. */
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_TP,
			     0, 4, frag, 4);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 4U);
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_TP,
			     4, 0, frag, 4);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);

	/* A 1-byte message passed directly cannot underflow CRC length. */
	spihid_process_message(spihid, frag, 1, SPIHID_DEVICE_ID_TP,
			       SPIHID_READ_PACKET);

	/* Inconsistent offset/remain resets reassembly state cleanly. */
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_TP,
			     0, 4, frag, 4);
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_TP,
			     4, 2, frag, 4);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
}

static int spihid_test_wake_cb(wait_queue_entry_t *wq_entry, unsigned int mode,
			       int flags, void *key)
{
	bool *woken = wq_entry->private;

	*woken = true;
	return 0;
}

static void spihid_test_booted_short_packet(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	bool woken = false;
	wait_queue_entry_t wq_entry = {
		.private = &woken,
		.func = spihid_test_wake_cb,
	};

	KUNIT_ASSERT_FALSE(test, spihid->status_booted);
	add_wait_queue(&spihid->wait, &wq_entry);

	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_MNGT,
			     0, 0, spi_hid_apple_booted,
			     sizeof(spi_hid_apple_booted));

	remove_wait_queue(&spihid->wait, &wq_entry);
	KUNIT_EXPECT_TRUE(test, spihid->status_booted);
	KUNIT_EXPECT_TRUE(test, woken);
}

static int spihid_test_register_hid_stub(struct spihid_apple *spihid,
					 struct spihid_interface *iface,
					 u8 device)
{
	struct kunit *test = kunit_get_current_test();
	struct spihid_test *ctx = test->priv;
	struct hid_device *hid;

	if (ctx->in_irq)
		ctx->reg_saw_irq_context = true;
	if (ctx->reg_calls < ARRAY_SIZE(ctx->reg_devices))
		ctx->reg_devices[ctx->reg_calls] = device;
	ctx->reg_calls++;

	iface->id = device;
	if (ctx->reg_fail_device == device)
		return ctx->reg_fail_err;

	if (ctx->reg_tp_get_report && device == SPIHID_DEVICE_ID_TP) {
		u8 buf[32] = {};

		/*
		 * Mimic hid-magicmouse -> mousedev_connect() -> magicmouse_open()
		 * issuing GET_REPORT 0xd9 synchronously inside hid_add_device().
		 */
		ctx->reg_tp_get_report_ret = spihid_get_report(spihid, iface,
							       0xd9, buf,
							       sizeof(buf));
		if (ctx->reg_tp_get_report_ret == sizeof(spihid_test_dimensions))
			KUNIT_EXPECT_MEMEQ(test, buf, spihid_test_dimensions,
					   sizeof(spihid_test_dimensions));
	}

	hid = hid_allocate_device();
	if (IS_ERR(hid))
		return PTR_ERR(hid);
	/* Pairs with smp_load_acquire() in spihid_process_input_report(). */
	smp_store_release(&iface->hid, hid);
	return 0;
}

/*
 * Descriptor arrival in IRQ context only stores the descriptor and wakes
 * probe; it must not synchronously register the HID device.
 */
static void spihid_test_report_desc_defers_hid_registration(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	static const u8 desc[8] = { 0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0xc0, 0x00 };
	bool woken = false;
	wait_queue_entry_t wq_entry = {
		.private = &woken,
		.func = spihid_test_wake_cb,
	};

	spihid->tp.hid_desc = kunit_kzalloc(test, SPIHID_DESC_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, spihid->tp.hid_desc);
	kunit_activate_static_stub(test, spihid_register_hid_device,
				   spihid_test_register_hid_stub);
	add_wait_queue(&spihid->wait, &wq_entry);

	ctx->in_irq = true;
	KUNIT_EXPECT_TRUE(test,
			  spihid_process_iface_hid_report_desc(spihid,
							       SPIHID_DEVICE_ID_TP,
							       (u8 *)desc,
							       sizeof(desc)));
	ctx->in_irq = false;

	remove_wait_queue(&spihid->wait, &wq_entry);
	KUNIT_EXPECT_TRUE(test, woken);
	KUNIT_EXPECT_EQ(test, spihid_hid_desc_len(&spihid->tp), sizeof(desc));
	KUNIT_EXPECT_MEMEQ(test, spihid->tp.hid_desc, desc, sizeof(desc));
	KUNIT_EXPECT_EQ(test, ctx->reg_calls, 0U);
	KUNIT_EXPECT_NULL(test, spihid->tp.hid);
}

/*
 * Probe registers HID devices after the descriptor loop, outside IRQ context,
 * so synchronous GET_REPORT 0xd9 during trackpad driver open completes without
 * IRQF_ONESHOT self-deadlock and all iface->hid pointers are visible on return.
 */
static void spihid_test_probe_registers_hid_outside_irq(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *orig = ctx->spihid;
	struct spi_device *spi = orig->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);
	struct spihid_apple *probed;
	void *group;
	int ret;

	t->boot = true;
	ctx->answer_probe = true;
	ctx->reg_tp_get_report = true;
	kunit_activate_static_stub(test, spihid_register_hid_device,
				   spihid_test_register_hid_stub);

	group = devres_open_group(&spi->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	ret = spihid_apple_core_probe(spi, &t->ops);
	KUNIT_ASSERT_EQ(test, ret, 0);

	probed = spi_get_drvdata(spi);
	KUNIT_EXPECT_FALSE(test, ctx->reg_saw_irq_context);
	KUNIT_EXPECT_EQ(test, ctx->reg_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx->reg_devices[0], SPIHID_DEVICE_ID_KBD);
	KUNIT_EXPECT_EQ(test, ctx->reg_devices[1], SPIHID_DEVICE_ID_TP);
	KUNIT_EXPECT_EQ(test, ctx->reg_devices[2], SPIHID_DEVICE_ID_AUX);
	KUNIT_EXPECT_EQ(test, ctx->reg_tp_get_report_ret,
			(int)sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_NOT_NULL(test, probed->kbd.hid);
	KUNIT_EXPECT_NOT_NULL(test, probed->tp.hid);
	KUNIT_EXPECT_NOT_NULL(test, probed->aux.hid);

	spihid_apple_core_remove(spi);
	KUNIT_EXPECT_NULL(test, probed->kbd.hid);
	KUNIT_EXPECT_NULL(test, probed->tp.hid);
	KUNIT_EXPECT_NULL(test, probed->aux.hid);

	ctx->spihid = orig;
	spi_set_drvdata(spi, orig);
	devres_release_group(&spi->dev, group);
}

/*
 * A HID registration error during probe rolls back previously registered HID
 * devices, disables the IRQ, and powers the controller off.
 */
static void spihid_test_probe_hid_register_rollback(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *orig = ctx->spihid;
	struct spi_device *spi = orig->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);
	struct spihid_apple *probed;
	void *group;
	int ret;

	t->boot = true;
	ctx->answer_probe = true;
	ctx->reg_fail_device = SPIHID_DEVICE_ID_TP;
	ctx->reg_fail_err = -ENOMEM;
	kunit_activate_static_stub(test, spihid_register_hid_device,
				   spihid_test_register_hid_stub);

	group = devres_open_group(&spi->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	ret = spihid_apple_core_probe(spi, &t->ops);
	probed = spi_get_drvdata(spi);

	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx->reg_calls, 2U);
	KUNIT_EXPECT_STREQ(test, t->log, "on irq-on irq-off off ");
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 0);
	KUNIT_EXPECT_TRUE(test, t->hid_at_irq_off);
	KUNIT_EXPECT_EQ(test, t->power_at_irq_off, SPIHID_PWR_OFF);
	KUNIT_EXPECT_NULL(test, probed->kbd.hid);
	KUNIT_EXPECT_NULL(test, probed->tp.hid);
	KUNIT_EXPECT_NULL(test, probed->aux.hid);

	ctx->spihid = orig;
	spi_set_drvdata(spi, orig);
	devres_release_group(&spi->dev, group);
}

/*
 * An SPI error or timeout while requesting interface information must fail
 * probe cleanly rather than continuing with unpopulated interfaces.
 */
static void spihid_test_probe_iface_info_error(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;

	ctx->answer_probe = true;
	ctx->spi_error = -EIO;
	ctx->spi_error_at_write = 3; /* device info (1), iface 0 (2), iface 1 (3) */
	spihid_test_probe_fails(test, true, -EIO);
	KUNIT_EXPECT_EQ(test, ctx->writes, 3U);
}

static void spihid_test_probe_iface_info_timeout(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;

	ctx->answer_probe = true;
	ctx->drop_iface_info = SPIHID_DEVICE_ID_TP;
	spihid_test_probe_fails(test, true, -ETIMEDOUT);
}

/*
 * A timeout while waiting for an interface's HID report descriptor must fail
 * probe rather than silently skipping that HID device.
 */
static void spihid_test_probe_report_desc_timeout(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;

	ctx->answer_probe = true;
	ctx->drop_report_desc = SPIHID_DEVICE_ID_AUX;
	spihid_test_probe_fails(test, true, -ETIMEDOUT);
}

/*
 * Dropping an oversized fragment must discard any partial reassembly state so
 * a stray continuation fragment cannot stitch onto abandoned data.
 */
static void spihid_test_oversized_clears_partial_report(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;

	/* Start a valid partial report at offset 0. */
	spihid_test_fragment(spihid, 0, 64);
	KUNIT_ASSERT_GT(test, spihid->report.offset, 0U);
	KUNIT_ASSERT_GT(test, spihid->report.length, 0U);

	/* Deliver an oversized fragment: partial state must be cleared. */
	spihid_test_fragment(spihid, spihid->report.offset,
			     SPIHID_MAX_INPUT_REPORT_SIZE);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.device, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.flags, 0U);
}

/*
 * Starting a fresh offset-0 fragmented report while an earlier report is
 * incomplete must replace the stale state and reassemble the new report.
 */
static void spihid_test_new_report_replaces_incomplete(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_transfer_packet *pkt = (void *)spihid->rx_buf;
	struct spihid_msg_hdr *hdr;
	u8 msg[sizeof(*hdr) + sizeof(spihid_test_dimensions) + sizeof(__le16)];
	size_t msg_len = sizeof(msg);
	size_t first = 10;

	/* Seed an incomplete report for another device/flags. */
	spihid_test_fragment(spihid, 0, 128);
	KUNIT_ASSERT_GT(test, spihid->report.offset, 0U);

	/* Build a valid GET_REPORT response split into two fragments. */
	memset(msg, 0, sizeof(msg));
	hdr = (struct spihid_msg_hdr *)msg;
	hdr->unknown0 = 0x32;
	hdr->unknown1 = 0xd9;
	hdr->id = 0x42;
	hdr->length = cpu_to_le16(sizeof(spihid_test_dimensions));
	memcpy(msg + sizeof(*hdr), spihid_test_dimensions,
	       sizeof(spihid_test_dimensions));
	put_unaligned_le16(crc16(0, msg, msg_len - sizeof(__le16)),
			   msg + msg_len - sizeof(__le16));

	spihid->tp.reply_pending = true;
	spihid->tp.reply_id = 0x42;
	spihid->tp.reply_report = 0xd9;
	spihid->tp.reply_len = 0;

	/* Fragment 1 (offset 0) interrupts the incomplete report. */
	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = SPIHID_WRITE_PACKET;
	pkt->device = SPIHID_DEVICE_ID_TP;
	pkt->offset = cpu_to_le16(0);
	pkt->length = cpu_to_le16(first);
	pkt->remain = cpu_to_le16(msg_len - first);
	memcpy(pkt->data, msg, first);
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet,
						crc16)));
	spihid_process_read(spihid);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, first);
	KUNIT_EXPECT_EQ(test, spihid->report.length, msg_len);

	/* Fragment 2 completes the replacement report. */
	memset(pkt, 0, sizeof(*pkt));
	pkt->flags = SPIHID_WRITE_PACKET;
	pkt->device = SPIHID_DEVICE_ID_TP;
	pkt->offset = cpu_to_le16(first);
	pkt->length = cpu_to_le16(msg_len - first);
	pkt->remain = cpu_to_le16(0);
	memcpy(pkt->data, msg + first, msg_len - first);
	pkt->crc16 = cpu_to_le16(crc16(0, (u8 *)pkt,
				       offsetof(struct spihid_transfer_packet,
						crc16)));
	spihid_process_read(spihid);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
	KUNIT_EXPECT_EQ(test, spihid->tp.reply_len,
			(int)sizeof(spihid_test_dimensions));
	KUNIT_EXPECT_MEMEQ(test, spihid->tp.reply_buf, spihid_test_dimensions,
			   sizeof(spihid_test_dimensions));
}

/*
 * A controller boot packet signals a fresh firmware start, so any partial
 * multi-packet report buffered beforehand must be discarded instead of
 * splicing with a later continuation fragment.
 */
static void spihid_test_boot_packet_resets_partial_report(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_msg_hdr *hdr;
	u8 msg[sizeof(*hdr) + sizeof(spihid_test_dimensions) + sizeof(__le16)];
	size_t msg_len = sizeof(msg);
	size_t first = 10;

	memset(msg, 0, sizeof(msg));
	hdr = (struct spihid_msg_hdr *)msg;
	hdr->unknown0 = 0x32;
	hdr->unknown1 = 0xd9;
	hdr->id = 0x55;
	hdr->length = cpu_to_le16(sizeof(spihid_test_dimensions));
	memcpy(msg + sizeof(*hdr), spihid_test_dimensions,
	       sizeof(spihid_test_dimensions));
	put_unaligned_le16(crc16(0, msg, msg_len - sizeof(__le16)),
			   msg + msg_len - sizeof(__le16));

	/* Buffer the first fragment before controller reset. */
	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_TP,
			     0, msg_len - first, msg, first);
	KUNIT_ASSERT_EQ(test, spihid->report.offset, first);
	KUNIT_ASSERT_EQ(test, spihid->report.length, msg_len);

	/* Controller reboot announces itself with the boot packet. */
	spihid_test_send_pkt(spihid, SPIHID_READ_PACKET, SPIHID_DEVICE_ID_MNGT,
			     0, 0, spi_hid_apple_booted,
			     sizeof(spi_hid_apple_booted));
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.device, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.flags, 0U);

	/* A trailing continuation fragment after reboot must not splice. */
	spihid->tp.reply_pending = true;
	spihid->tp.reply_id = 0x55;
	spihid->tp.reply_report = 0xd9;
	spihid->tp.reply_len = 0;

	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_TP,
			     first, 0, msg + first, msg_len - first);
	KUNIT_EXPECT_EQ(test, spihid->tp.reply_len, 0U);
}

#ifdef CONFIG_PM_SLEEP
/*
 * Powering the controller off during suspend/hibernation invalidates any
 * in-flight fragmented report so a continuation packet after resume cannot
 * splice pre-suspend bytes into a post-resume message.
 */
static void spihid_test_poweroff_resets_partial_report(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spi_device *spi = spihid->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);
	struct spihid_msg_hdr *hdr;
	u8 msg[sizeof(*hdr) + sizeof(spihid_test_dimensions) + sizeof(__le16)];
	size_t msg_len = sizeof(msg);
	size_t first = 10;

	spihid->ops = &t->ops;
	spi_set_drvdata(spi, spihid);
	spihid->irq_enabled = true;
	t->irq_enabled = 1;
	t->boot = true;

	memset(msg, 0, sizeof(msg));
	hdr = (struct spihid_msg_hdr *)msg;
	hdr->unknown0 = 0x32;
	hdr->unknown1 = 0xd9;
	hdr->id = 0x56;
	hdr->length = cpu_to_le16(sizeof(spihid_test_dimensions));
	memcpy(msg + sizeof(*hdr), spihid_test_dimensions,
	       sizeof(spihid_test_dimensions));
	put_unaligned_le16(crc16(0, msg, msg_len - sizeof(__le16)),
			   msg + msg_len - sizeof(__le16));

	/* Buffer the first fragment before suspend power-off. */
	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_TP,
			     0, msg_len - first, msg, first);
	KUNIT_ASSERT_EQ(test, spihid->report.offset, first);
	KUNIT_ASSERT_EQ(test, spihid->report.length, msg_len);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.freeze(&spi->dev), 0);
	KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.device, 0U);
	KUNIT_EXPECT_EQ(test, spihid->report.flags, 0U);

	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.thaw(&spi->dev), 0);

	/* Post-resume continuation fragment must not splice with pre-suspend data. */
	spihid->tp.reply_pending = true;
	spihid->tp.reply_id = 0x56;
	spihid->tp.reply_report = 0xd9;
	spihid->tp.reply_len = 0;

	spihid_test_send_pkt(spihid, SPIHID_WRITE_PACKET, SPIHID_DEVICE_ID_TP,
			     first, 0, msg + first, msg_len - first);
	KUNIT_EXPECT_EQ(test, spihid->tp.reply_len, 0U);
}

struct spihid_test_pm_log {
	char log[96];
	size_t len;
	struct hid_device *fail_suspend;
	int fail_err;
};

static struct spihid_test_pm_log *spihid_test_pm_active;

static void spihid_test_pm_append(const char *op, struct hid_device *hdev)
{
	struct spihid_test_pm_log *pl = spihid_test_pm_active;
	const char *name = hdev->driver_data;

	pl->len += scnprintf(pl->log + pl->len, sizeof(pl->log) - pl->len,
			     "%s:%s ", op, name);
}

static int spihid_test_hid_suspend(struct hid_device *hdev, pm_message_t msg)
{
	struct spihid_test_pm_log *pl = spihid_test_pm_active;

	spihid_test_pm_append("susp", hdev);
	if (pl->fail_suspend == hdev)
		return pl->fail_err;
	return 0;
}

static int spihid_test_hid_resume(struct hid_device *hdev)
{
	spihid_test_pm_append("res", hdev);
	return 0;
}

static int spihid_test_hid_reset_resume(struct hid_device *hdev)
{
	spihid_test_pm_append("rres", hdev);
	return 0;
}

static struct hid_driver spihid_test_pm_hid_drv = {
	.name = "spihid-test-pm",
	.suspend = spihid_test_hid_suspend,
	.resume = spihid_test_hid_resume,
	.reset_resume = spihid_test_hid_reset_resume,
};

/*
 * System suspend and resume must include aux.hid (Force Touch actuator) in
 * addition to tp.hid and kbd.hid, and roll back already-suspended children in
 * reverse order if aux.hid fails to suspend.
 */
static void spihid_test_aux_hid_suspend_resume(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spi_device *spi = spihid->spidev;
	struct spihid_test_ops *t = spihid_test_ops_init(test, spi);
	struct spihid_test_pm_log *pl;
	struct hid_device *tp, *kbd, *aux;

	pl = kunit_kzalloc(test, sizeof(*pl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, pl);
	tp = kunit_kzalloc(test, sizeof(*tp), GFP_KERNEL);
	kbd = kunit_kzalloc(test, sizeof(*kbd), GFP_KERNEL);
	aux = kunit_kzalloc(test, sizeof(*aux), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tp);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, kbd);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, aux);

	tp->driver = &spihid_test_pm_hid_drv;
	tp->driver_data = "tp";
	kbd->driver = &spihid_test_pm_hid_drv;
	kbd->driver_data = "kbd";
	aux->driver = &spihid_test_pm_hid_drv;
	aux->driver_data = "aux";

	spihid->ops = &t->ops;
	spi_set_drvdata(spi, spihid);
	spihid->tp.hid = tp;
	spihid->kbd.hid = kbd;
	spihid->aux.hid = aux;
	spihid->irq_enabled = true;
	t->irq_enabled = 1;
	t->boot = true;
	spihid_test_pm_active = pl;

	/* Normal suspend and resume include aux.hid. */
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.suspend(&spi->dev), 0);
	KUNIT_EXPECT_STREQ(test, pl->log, "susp:tp susp:kbd susp:aux ");
	pl->len = 0;
	pl->log[0] = '\0';
	KUNIT_ASSERT_EQ(test, spihid_apple_core_pm.resume(&spi->dev), 0);
	KUNIT_EXPECT_STREQ(test, pl->log, "rres:tp rres:kbd rres:aux ");

	/* Suspend failure on aux.hid resumes kbd then tp and keeps IRQ on. */
	pl->len = 0;
	pl->log[0] = '\0';
	pl->fail_suspend = aux;
	pl->fail_err = -EBUSY;
	KUNIT_EXPECT_EQ(test, spihid_apple_core_pm.suspend(&spi->dev), -EBUSY);
	KUNIT_EXPECT_STREQ(test, pl->log,
			   "susp:tp susp:kbd susp:aux res:kbd res:tp ");
	KUNIT_EXPECT_TRUE(test, spihid->irq_enabled);
	KUNIT_EXPECT_EQ(test, t->irq_enabled, 1);

	spihid->tp.hid = NULL;
	spihid->kbd.hid = NULL;
	spihid->aux.hid = NULL;
}
#endif

struct spihid_pub_ctx {
	struct spihid_apple *spihid;
	struct task_struct *worker;
	struct completion start;
	struct completion done;
	u8 payload[128];
	size_t payload_len;
	u8 mode;
	bool stop;
};

static int spihid_pub_writer_fn(void *data)
{
	struct spihid_pub_ctx *p = data;
	struct spihid_apple *spihid = p->spihid;

	for (;;) {
		wait_for_completion(&p->start);
		if (READ_ONCE(p->stop))
			break;
		if (p->mode == 0) {
			spihid_process_device_info(spihid, SPIHID_DEVICE_ID_INFO,
						   p->payload, p->payload_len);
		} else if (p->mode == 1) {
			spihid_process_iface_info(spihid, SPIHID_DEVICE_ID_TP,
						  p->payload, p->payload_len);
		} else {
			spihid_test_send_pkt(spihid, SPIHID_READ_PACKET,
					     SPIHID_DEVICE_ID_MNGT, 0, 0,
					     spi_hid_apple_booted,
					     sizeof(spi_hid_apple_booted));
		}
		complete(&p->done);
	}
	return 0;
}

static void spihid_pub_cleanup(void *data)
{
	struct spihid_pub_ctx *p = data;

	if (p->worker) {
		WRITE_ONCE(p->stop, true);
		complete(&p->start);
		kthread_stop_put(p->worker);
		p->worker = NULL;
	}
}

static void spihid_pub_start_worker(struct kunit *test,
				    struct spihid_pub_ctx *p, const char *name)
{
	struct task_struct *task;

	task = kthread_create(spihid_pub_writer_fn, p, "%s", name);
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	get_task_struct(task);
	p->worker = task;
	KUNIT_ASSERT_EQ(test, 0,
			kunit_add_action_or_reset(test, spihid_pub_cleanup, p));
	wake_up_process(task);
}

/*
 * spihid_process_device_info() must reject zero vendor_id without mutating
 * fields, and publish vendor_id with release semantics only after all
 * dependent device metadata and strings are written.
 */
static void spihid_test_device_info_publish_order(struct kunit *test)
{
	static const char vendor[] = "Apple Inc.";
	static const char product[] = "Apple Internal Keyboard / Trackpad";
	static const char serial[] = "FM7123456789ABC";
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_pub_ctx *p;
	struct spihid_device_info *info;
	u16 off = sizeof(*info);
	size_t vlen = strlen(vendor);
	size_t plen = strlen(product);
	size_t slen = strlen(serial);
	unsigned int i;

	p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	p->spihid = spihid;
	p->mode = 0;
	init_completion(&p->start);
	init_completion(&p->done);

	info = (struct spihid_device_info *)p->payload;
	info->num_devices = cpu_to_le16(4);
	info->vendor_id = cpu_to_le16(0);
	info->product_id = cpu_to_le16(0x0281);
	info->version_number = cpu_to_le16(0x0100);
	info->vendor_str[0] = cpu_to_le16(off);
	info->vendor_str[1] = cpu_to_le16(vlen);
	memcpy(p->payload + off, vendor, vlen);
	off += vlen;
	info->product_str[0] = cpu_to_le16(off);
	info->product_str[1] = cpu_to_le16(plen);
	memcpy(p->payload + off, product, plen);
	off += plen;
	info->serial_str[0] = cpu_to_le16(off);
	info->serial_str[1] = cpu_to_le16(slen);
	memcpy(p->payload + off, serial, slen);
	off += slen;
	p->payload_len = off;

	/* Zero vendor_id is rejected before touching any device fields. */
	KUNIT_EXPECT_FALSE(test, spihid_process_device_info(spihid,
							    SPIHID_DEVICE_ID_INFO,
							    p->payload, off));
	KUNIT_EXPECT_EQ(test, spihid->num_devices, 0U);
	KUNIT_EXPECT_EQ(test, spihid_vendor_id(spihid), 0U);
	KUNIT_EXPECT_EQ(test, spihid->product_id, 0U);
	KUNIT_EXPECT_EQ(test, spihid->vendor[0], 0);

	info->vendor_id = cpu_to_le16(0x05ac);
	spihid_pub_start_worker(test, p, "spihid-devinfo-pub");

	for (i = 0; i < 32; i++) {
		ktime_t deadline;

		spihid->num_devices = 0;
		spihid->product_id = 0;
		spihid->version_number = 0;
		memset(spihid->vendor, 0, sizeof(spihid->vendor));
		memset(spihid->product, 0, sizeof(spihid->product));
		memset(spihid->serial, 0, sizeof(spihid->serial));
		WRITE_ONCE(spihid->vendor_id, 0);

		complete(&p->start);
		deadline = ktime_add_ms(ktime_get(), 1000);
		while (!spihid_vendor_id(spihid) &&
		       ktime_before(ktime_get(), deadline))
			cond_resched();

		KUNIT_ASSERT_EQ(test, spihid_vendor_id(spihid), 0x05acU);
		KUNIT_EXPECT_EQ(test, spihid->num_devices, 4U);
		KUNIT_EXPECT_EQ(test, spihid->product_id, 0x0281U);
		KUNIT_EXPECT_EQ(test, spihid->version_number, 0x0100U);
		KUNIT_EXPECT_STREQ(test, (const char *)spihid->vendor, vendor);
		KUNIT_EXPECT_STREQ(test, (const char *)spihid->product, product);
		KUNIT_EXPECT_STREQ(test, (const char *)spihid->serial, serial);

		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&p->done,
								  msecs_to_jiffies(1000)),
				0UL);
	}
}

/*
 * spihid_process_iface_info() must reject zero max_input_report_len without
 * mutating fields, and publish max_input_report_len with release semantics
 * after all dependent interface fields are written.
 */
static void spihid_test_iface_info_publish_order(struct kunit *test)
{
	static const char name[] = "Trackpad / Boot";
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_interface *iface = &spihid->tp;
	struct spihid_pub_ctx *p;
	struct spihid_iface_info *info;
	size_t nlen = strlen(name);
	u16 off = sizeof(*info);
	unsigned int i;

	p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	p->spihid = spihid;
	p->mode = 1;
	init_completion(&p->start);
	init_completion(&p->done);

	info = (struct spihid_iface_info *)p->payload;
	info->interface_num = SPIHID_DEVICE_ID_TP;
	info->country_code = 0x21;
	info->max_input_report_len = cpu_to_le16(0);
	info->max_output_report_len = cpu_to_le16(64);
	info->max_control_report_len = cpu_to_le16(512);
	info->name_offset = cpu_to_le16(off);
	info->name_length = cpu_to_le16(nlen);
	memcpy(p->payload + off, name, nlen);
	p->payload_len = off + nlen;

	KUNIT_EXPECT_FALSE(test, spihid_process_iface_info(spihid,
							   SPIHID_DEVICE_ID_TP,
							   p->payload,
							   p->payload_len));
	KUNIT_EXPECT_EQ(test, spihid_iface_max_input_len(iface), 0U);
	KUNIT_EXPECT_EQ(test, iface->max_output_report_len, 0U);
	KUNIT_EXPECT_EQ(test, iface->country, 0U);
	KUNIT_EXPECT_EQ(test, iface->name[0], 0);

	info->max_input_report_len = cpu_to_le16(1024);
	spihid_pub_start_worker(test, p, "spihid-iface-pub");

	for (i = 0; i < 32; i++) {
		ktime_t deadline;

		iface->max_output_report_len = 0;
		iface->max_control_report_len = 0;
		iface->country = 0;
		memset(iface->name, 0, sizeof(iface->name));
		WRITE_ONCE(iface->max_input_report_len, 0);

		complete(&p->start);
		deadline = ktime_add_ms(ktime_get(), 1000);
		while (!spihid_iface_max_input_len(iface) &&
		       ktime_before(ktime_get(), deadline))
			cond_resched();

		KUNIT_ASSERT_EQ(test, spihid_iface_max_input_len(iface), 1024U);
		KUNIT_EXPECT_EQ(test, iface->max_output_report_len, 64U);
		KUNIT_EXPECT_EQ(test, iface->max_control_report_len, 512U);
		KUNIT_EXPECT_EQ(test, iface->country, 0x21U);
		KUNIT_EXPECT_STREQ(test, (const char *)iface->name, name);

		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&p->done,
								  msecs_to_jiffies(1000)),
				0UL);
	}
}

/*
 * status_booted must be published with release semantics after resetting any
 * partial report state and observed via acquire semantics by waitqueues.
 */
static void spihid_test_status_booted_release_acquire(struct kunit *test)
{
	struct spihid_test *ctx = test->priv;
	struct spihid_apple *spihid = ctx->spihid;
	struct spihid_pub_ctx *p;
	unsigned int i;

	p = kunit_kzalloc(test, sizeof(*p), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, p);
	p->spihid = spihid;
	p->mode = 2;
	init_completion(&p->start);
	init_completion(&p->done);

	spihid_pub_start_worker(test, p, "spihid-boot-pub");

	for (i = 0; i < 32; i++) {
		ktime_t deadline;

		spihid->report.offset = 64;
		spihid->report.length = 128;
		spihid->report.device = SPIHID_DEVICE_ID_TP;
		spihid->report.flags = SPIHID_WRITE_PACKET;
		WRITE_ONCE(spihid->status_booted, false);

		complete(&p->start);
		deadline = ktime_add_ms(ktime_get(), 1000);
		while (!spihid_status_booted(spihid) &&
		       ktime_before(ktime_get(), deadline))
			cond_resched();

		KUNIT_ASSERT_TRUE(test, spihid_status_booted(spihid));
		KUNIT_EXPECT_EQ(test, spihid->report.offset, 0U);
		KUNIT_EXPECT_EQ(test, spihid->report.length, 0U);
		KUNIT_EXPECT_EQ(test, spihid->report.device, 0U);
		KUNIT_EXPECT_EQ(test, spihid->report.flags, 0U);

		KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&p->done,
								  msecs_to_jiffies(1000)),
				0UL);
	}
}

static struct kunit_case spihid_test_cases[] = {
	KUNIT_CASE(spihid_test_bad_status),
	KUNIT_CASE(spihid_test_later_get_bad_status),
	KUNIT_CASE(spihid_test_status_classification),
	KUNIT_CASE(spihid_test_crc_timeout_retry),
	KUNIT_CASE(spihid_test_stale_reply),
	KUNIT_CASE(spihid_test_retry_limit),
	KUNIT_CASE(spihid_test_short_buffer),
	KUNIT_CASE(spihid_test_mixed_retry_limit),
	KUNIT_CASE(spihid_test_spi_error_no_retry),
	KUNIT_CASE(spihid_test_no_set_retry),
	KUNIT_CASE(spihid_test_oversized_message),
	KUNIT_CASE(spihid_test_max_message),
	KUNIT_CASE(spihid_test_mngt_report_desc),
	KUNIT_CASE(spihid_test_probe_boot_timeout),
	KUNIT_CASE(spihid_test_probe_info_timeout),
	KUNIT_CASE(spihid_test_probe_info_error),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(spihid_test_reset_failure),
	KUNIT_CASE(spihid_test_hibernation_poweroff),
	KUNIT_CASE(spihid_test_wake_noirq),
	KUNIT_CASE(spihid_test_wake_abort_before_noirq),
	KUNIT_CASE(spihid_test_wake_never_quiet),
	KUNIT_CASE(spihid_test_wake_freeze_noirq),
	KUNIT_CASE(spihid_test_wake_handler_counts),
	KUNIT_CASE(spihid_test_wake_led_first),
	KUNIT_CASE(spihid_test_wake_no_stale_unmask),
#endif
	KUNIT_CASE(spihid_test_remove_irq_first),
	KUNIT_CASE(spihid_test_device_info_strings),
	KUNIT_CASE(spihid_test_short_continuation),
	KUNIT_CASE(spihid_test_tiny_reassembled_rejected),
	KUNIT_CASE(spihid_test_booted_short_packet),
	KUNIT_CASE(spihid_test_report_desc_defers_hid_registration),
	KUNIT_CASE(spihid_test_probe_registers_hid_outside_irq),
	KUNIT_CASE(spihid_test_probe_hid_register_rollback),
	KUNIT_CASE(spihid_test_probe_iface_info_error),
	KUNIT_CASE(spihid_test_probe_iface_info_timeout),
	KUNIT_CASE(spihid_test_probe_report_desc_timeout),
	KUNIT_CASE(spihid_test_oversized_clears_partial_report),
	KUNIT_CASE(spihid_test_new_report_replaces_incomplete),
	KUNIT_CASE(spihid_test_boot_packet_resets_partial_report),
	KUNIT_CASE(spihid_test_device_info_publish_order),
	KUNIT_CASE(spihid_test_iface_info_publish_order),
	KUNIT_CASE(spihid_test_status_booted_release_acquire),
#ifdef CONFIG_PM_SLEEP
	KUNIT_CASE(spihid_test_poweroff_resets_partial_report),
	KUNIT_CASE(spihid_test_aux_hid_suspend_resume),
#endif
	{}
};

static struct kunit_suite spihid_test_suite = {
	.name = "spi-hid-apple",
	.init = spihid_test_init,
	.test_cases = spihid_test_cases,
};

kunit_test_suite(spihid_test_suite);
