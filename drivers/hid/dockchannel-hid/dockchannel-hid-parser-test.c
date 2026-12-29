// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by dockchannel-hid.c to exercise the MTP receive handlers. */
#include <kunit/device.h>
#include <kunit/test.h>

static int dchid_parser_test_init(struct kunit *test)
{
	struct dockchannel_hid *dchid;
	struct dchid_iface *iface;

	dchid = kunit_kzalloc(test, sizeof(*dchid), GFP_KERNEL);
	iface = kunit_kzalloc(test, sizeof(*iface), GFP_KERNEL);
	if (!dchid || !iface)
		return -ENOMEM;
	dchid->dev = kunit_device_register(test, "dchid-parser");
	if (IS_ERR(dchid->dev))
		return PTR_ERR(dchid->dev);
	iface->dchid = dchid;
	iface->name = "test";
	iface->out_report = 0x10;
	iface->out_flags = 0x80;
	iface->tx_seq = 7;
	init_completion(&iface->out_complete);
	init_completion(&iface->ready);
	spin_lock_init(&iface->resp_lock);
	mutex_init(&dchid->ring_mutex);
	mutex_init(&dchid->ring_rx_lock);
	INIT_WORK(&iface->restart_work, dchid_restart_work);
	dev_set_drvdata(dchid->dev, dchid);
	dchid->ifaces[1] = iface;
	test->priv = iface;
	return 0;
}

static void dchid_short_ack_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = {};

	for (hdr.length = 0; hdr.length < sizeof(struct dchid_subhdr); hdr.length++) {
		dchid_handle_ack(iface, &hdr, NULL);
		KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
		KUNIT_EXPECT_EQ(test, iface->out_report, 0x10);
	}
}

static void dchid_ack_length_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = { .length = sizeof(struct dchid_subhdr), .seq = 7 };
	struct dchid_subhdr sub = { .flags = 0x80 };

	/* A report ID is required even when no response body was requested. */
	dchid_handle_ack(iface, &hdr, &sub);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	sub.length = U16_MAX;
	dchid_handle_ack(iface, &hdr, &sub);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, iface->out_report, 0x10);
}

static void dchid_ack_identity_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = { .length = sizeof(struct dchid_subhdr) + 1, .seq = 7 };
	struct {
		struct dchid_subhdr sub;
		u8 id;
	} __packed ack = { .sub = { .flags = 0x80, .length = 1 }, .id = 0x11 };

	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	ack.id = 0x10;
	hdr.seq++;
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	hdr.seq--;
	ack.sub.flags++;
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	ack.sub.flags--;
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, iface->out_report, -1);
	KUNIT_EXPECT_EQ(test, iface->resp_size, 1U);
}

static void dchid_ack_copy_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = { .length = sizeof(struct dchid_subhdr) + 5, .seq = 7 };
	struct {
		struct dchid_subhdr sub;
		u8 data[5];
	} __packed ack = { .sub = { .flags = 0x80, .length = 5 },
			  .data = { 0x10, 1, 2, 3, 4 } };
	u8 response[4] = { 0xa5, 0xa5, 0xa5, 0xa5 };

	iface->resp_buf = response + 1;
	iface->resp_size = 2;
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, iface->resp_size, 3U);
	KUNIT_EXPECT_MEMEQ(test, response, ((u8[]){ 0xa5, 1, 2, 0xa5 }), sizeof(response));
}

static void dchid_ack_retired_cmd_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = { .length = sizeof(struct dchid_subhdr) + 2, .seq = 7 };
	struct {
		struct dchid_subhdr sub;
		u8 data[2];
	} __packed ack = {
		.sub = { .flags = 0x80, .length = 2, .retcode = 3 },
		.data = { 0x10, 0x42 },
	};
	u8 response = 0xa5;

	iface->resp_buf = &response;
	iface->resp_size = sizeof(response);
	dchid_retire_cmd(iface);

	/* A reply after timeout cannot complete or write to the retired buffer. */
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, response, 0xa5);
	KUNIT_EXPECT_PTR_EQ(test, iface->resp_buf, NULL);
	KUNIT_EXPECT_EQ(test, iface->resp_size, 0U);
	KUNIT_EXPECT_EQ(test, iface->out_report, -1);
	KUNIT_EXPECT_EQ(test, iface->out_flags, 0U);
	KUNIT_EXPECT_EQ(test, iface->tx_seq, 8);
	KUNIT_EXPECT_EQ(test, iface->retcode, 0U);

	/* The next command reuses the report ID and buffer, but not the sequence. */
	spin_lock(&iface->resp_lock);
	iface->out_report = ack.data[0];
	iface->out_flags = ack.sub.flags;
	iface->resp_buf = &response;
	iface->resp_size = sizeof(response);
	reinit_completion(&iface->out_complete);
	spin_unlock(&iface->resp_lock);
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, response, 0xa5);
	KUNIT_EXPECT_EQ(test, iface->out_report, 0x10);
	KUNIT_EXPECT_EQ(test, iface->resp_size, sizeof(response));
	KUNIT_EXPECT_EQ(test, iface->retcode, 0U);

	hdr.seq = iface->tx_seq;
	dchid_handle_ack(iface, &hdr, &ack);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, response, 0x42);
	KUNIT_EXPECT_EQ(test, iface->out_report, -1);
	KUNIT_EXPECT_EQ(test, iface->resp_size, 2U);
	KUNIT_EXPECT_EQ(test, iface->retcode, 3U);
}

static void dchid_init_bounds_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct {
		struct dchid_init_hdr hdr;
		struct dchid_init_block_hdr block;
	} __packed msg = { .hdr = { .iface = 1, .more_packets = 1 } };
	unsigned int len;

	for (len = 0; len < sizeof(msg.hdr); len++)
		dchid_handle_init(dchid, NULL, len);
	msg.hdr.iface = MAX_INTERFACES;
	dchid_handle_init(dchid, &msg, sizeof(msg));
	msg.hdr.iface = U8_MAX;
	dchid_handle_init(dchid, &msg, sizeof(msg));
	msg.hdr.iface = 1;
	msg.block.type = INIT_HID_DESCRIPTOR;
	msg.block.length = U16_MAX;
	dchid_handle_init(dchid, &msg, sizeof(msg));
	KUNIT_EXPECT_PTR_EQ(test, iface->hid_desc, NULL);
	msg.block.type = INIT_GPIO_REQUEST;
	msg.block.length = 0;
	dchid_handle_init(dchid, &msg, sizeof(msg));
	KUNIT_EXPECT_FALSE(test, iface->gpio_announced);
	KUNIT_EXPECT_PTR_EQ(test, dchid->ifaces[1], iface);
}

static void dchid_short_input_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_work *work;
	unsigned int len;

	/* Any attempted HID delivery would dereference the absent HID device. */
	iface->open = true;
	for (len = 0; len < sizeof(struct dchid_subhdr); len++) {
		work = kzalloc(struct_size(work, data, len), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, work);
		work->iface = iface;
		work->hdr.iface = 1;
		work->hdr.length = len;
		dchid_packet_work(&work->work);
	}
	work = kzalloc(struct_size(work, data, sizeof(struct dchid_subhdr)), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, work);
	work->iface = iface;
	work->hdr.iface = 1;
	work->hdr.length = sizeof(struct dchid_subhdr);
	((struct dchid_subhdr *)work->data)->length = U16_MAX;
	dchid_packet_work(&work->work);
}

static void dchid_init_descriptor_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct {
		struct dchid_init_hdr hdr;
		struct dchid_init_block_hdr block;
		u8 descriptor[4];
	} __packed msg = {
		.hdr = { .iface = 1, .more_packets = 1 },
		.block = { .type = INIT_HID_DESCRIPTOR, .length = 4 },
		.descriptor = { 0x05, 0x01, 0x09, 0x06 },
	};

	dchid_handle_init(iface->dchid, &msg, sizeof(msg));
	KUNIT_ASSERT_NOT_NULL(test, iface->hid_desc);
	KUNIT_EXPECT_EQ(test, iface->hid_desc_len, sizeof(msg.descriptor));
	KUNIT_EXPECT_MEMEQ(test, iface->hid_desc, msg.descriptor, sizeof(msg.descriptor));
}

/* Repeated descriptors keep one copy, and none replaces a queued one. */
static void dchid_init_descriptor_repeat_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct device *dev = iface->dchid->dev;
	struct {
		struct dchid_init_hdr hdr;
		struct dchid_init_block_hdr block;
		u8 descriptor[4];
	} __packed msg = {
		.hdr = { .iface = 1, .more_packets = 1 },
		.block = { .type = INIT_HID_DESCRIPTOR, .length = 4 },
		.descriptor = { 0x05, 0x01, 0x09, 0x06 },
	};
	size_t resources = list_count_nodes(&dev->devres_head);
	void *desc;
	int i;

	for (i = 0; i < 3; i++) {
		msg.descriptor[3] = i;
		dchid_handle_init(iface->dchid, &msg, sizeof(msg));
	}
	KUNIT_EXPECT_EQ(test, list_count_nodes(&dev->devres_head), resources + 1);
	KUNIT_ASSERT_NOT_NULL(test, iface->hid_desc);
	KUNIT_EXPECT_EQ(test, ((u8 *)iface->hid_desc)[3], 2);

	iface->creating = true;
	desc = iface->hid_desc;
	msg.descriptor[3] = 3;
	dchid_handle_init(iface->dchid, &msg, sizeof(msg));
	KUNIT_EXPECT_PTR_EQ(test, iface->hid_desc, desc);
	KUNIT_EXPECT_EQ(test, ((u8 *)iface->hid_desc)[3], 2);
	KUNIT_EXPECT_EQ(test, list_count_nodes(&dev->devres_head), resources + 1);
}

/* Only real Report Size items above the hid-core limit change. */
static void dchid_report_size_clamp_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	static const u8 want[] = {
		0xfe, 0x02, 0x00, 0x77, 0x00,	/* long item, data looks like Report Size */
		0x75, 0x08,			/* Report Size (8) */
		0x77, 0x00, 0x40, 0x00, 0x00,	/* Report Size (0x80000), now 16384 */
		0x95, 0x01,			/* Report Count (1) */
	};
	struct {
		struct dchid_init_hdr hdr;
		struct dchid_init_block_hdr block;
		u8 descriptor[sizeof(want)];
	} __packed msg = {
		.hdr = { .iface = 1, .more_packets = 1 },
		.block = { .type = INIT_HID_DESCRIPTOR, .length = sizeof(want) },
		.descriptor = { 0xfe, 0x02, 0x00, 0x77, 0x00, 0x75, 0x08,
				0x77, 0x00, 0x00, 0x08, 0x00, 0x95, 0x01 },
	};

	dchid_handle_init(iface->dchid, &msg, sizeof(msg));
	KUNIT_ASSERT_NOT_NULL(test, iface->hid_desc);
	KUNIT_EXPECT_EQ(test, iface->hid_desc_len, sizeof(want));
	KUNIT_EXPECT_MEMEQ(test, iface->hid_desc, want, sizeof(want));
}

static void dchid_test_destroy_hid(void *data)
{
	struct hid_device *hid = data;

	/* No driver is bound whose removal would close the report: rdesc is dev_rdesc. */
	hid->rdesc = NULL;
	hid_destroy_device(hid);
}

struct dchid_test_report {
	int raw_size;
	bool parsed;
};

static int dchid_test_capture_raw(struct hid_device *hid, struct hid_report *report,
				  u8 *data, int size)
{
	struct dchid_test_report *seen = hid_get_drvdata(hid);

	seen->raw_size = size;
	return 0;
}

static void dchid_test_capture_parsed(struct hid_device *hid, struct hid_report *report)
{
	struct dchid_test_report *seen = hid_get_drvdata(hid);

	seen->parsed = true;
}

static void dchid_numbered_short_report_test(struct kunit *test)
{
	static struct hid_driver driver = {
		.raw_event = dchid_test_capture_raw,
		.report = dchid_test_capture_parsed,
	};
	static const u8 descriptor[] = {
		0x05, 0x01, 0x09, 0x04, 0xa1, 0x01,
		0x85, 0x01, 0x09, 0x30, 0x15, 0x00, 0x26, 0xff, 0x00,
		0x75, 0x08, 0x96, 0x00, 0x01, 0x81, 0x02, 0xc0,
	};
	struct dchid_iface *iface = test->priv;
	u8 data[] = { 1, 0x12, 0x34 };
	struct hid_device *hid;
	struct dchid_test_report seen = {};

	hid = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hid);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dchid_test_destroy_hid, hid), 0);
	hid->ll_driver = &dchid_ll;
	hid->driver = &driver;
	hid_set_drvdata(hid, &seen);
	KUNIT_ASSERT_EQ(test, hid_parse_report(hid, descriptor, sizeof(descriptor)), 0);
	hid->bpf_rdesc = hid->dev_rdesc;
	hid->bpf_rsize = hid->dev_rsize;
	KUNIT_ASSERT_EQ(test, hid_open_report(hid), 0);

	iface->hid = hid;
	iface->open = true;
	iface->pad = kunit_kmalloc(test, DCHID_REPORT_PAD_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, iface->pad);
	memset(iface->pad, 0xa5, DCHID_REPORT_PAD_SIZE);
	dchid_handle_report(iface, data, sizeof(data));

	KUNIT_EXPECT_EQ(test, seen.raw_size, sizeof(data));
	KUNIT_EXPECT_TRUE(test, seen.parsed);
	KUNIT_EXPECT_MEMEQ(test, iface->pad, data, sizeof(data));
	KUNIT_EXPECT_EQ(test, iface->pad[DCHID_REPORT_PAD_SIZE - 1], 0);
}

/*
 * The pad must hold the whole report hid-core expects: a clamped opaque
 * field plus further fields and counts, not just the clamped item.
 */
static void dchid_clamped_aggregate_report_test(struct kunit *test)
{
	static struct hid_driver driver = {
		.raw_event = dchid_test_capture_raw,
		.report = dchid_test_capture_parsed,
	};
	static const u8 rdesc[] = {
		0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,	/* Digitizer, Touch Screen */
		0x85, 0x01,				/* Report ID (1) */
		0x09, 0x30, 0x15, 0x00, 0x26, 0xff, 0x00,
		0x77, 0x00, 0x00, 0x08, 0x00,		/* Report Size (0x80000), clamped */
		0x95, 0x01, 0x81, 0x02,			/* Report Count (1), Input */
		0x75, 0x08, 0x95, 0x10, 0x81, 0x02,	/* 16 more bytes */
		0xc0,
	};
	struct dchid_iface *iface = test->priv;
	struct {
		struct dchid_init_hdr hdr;
		struct dchid_init_block_hdr block;
		u8 descriptor[sizeof(rdesc)];
	} __packed msg = {
		.hdr = { .iface = 1, .more_packets = 1 },
		.block = { .type = INIT_HID_DESCRIPTOR, .length = sizeof(rdesc) },
	};
	u8 data[] = { 1, 0x12, 0x34 };
	struct hid_device *hid;
	struct dchid_test_report seen = {};

	memcpy(msg.descriptor, rdesc, sizeof(rdesc));
	dchid_handle_init(iface->dchid, &msg, sizeof(msg));
	KUNIT_ASSERT_NOT_NULL(test, iface->hid_desc);
	KUNIT_ASSERT_NOT_NULL(test, iface->pad);

	hid = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hid);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, dchid_test_destroy_hid, hid), 0);
	hid->ll_driver = &dchid_ll;
	hid->driver = &driver;
	hid_set_drvdata(hid, &seen);
	KUNIT_ASSERT_EQ(test, hid_parse_report(hid, iface->hid_desc, iface->hid_desc_len), 0);
	hid->bpf_rdesc = hid->dev_rdesc;
	hid->bpf_rsize = hid->dev_rsize;
	KUNIT_ASSERT_EQ(test, hid_open_report(hid), 0);
	/* the report is longer than the clamped item alone */
	KUNIT_ASSERT_NOT_NULL(test, hid->report_enum[HID_INPUT_REPORT].report_id_hash[1]);
	KUNIT_ASSERT_GT(test, hid->report_enum[HID_INPUT_REPORT].report_id_hash[1]->size, 16384u);

	iface->hid = hid;
	iface->open = true;
	dchid_handle_report(iface, data, sizeof(data));

	KUNIT_EXPECT_EQ(test, seen.raw_size, sizeof(data));
	KUNIT_EXPECT_TRUE(test, seen.parsed);
}

static void dchid_packet_checksum_test(struct kunit *test)
{
	struct dchid_hdr hdr = { .hdr_len = sizeof(hdr), .length = 8 };
	u8 body[12] = {};
	u32 checksum;

	put_unaligned_le32(U32_MAX - dchid_checksum(&hdr, sizeof(hdr)), body + 8);
	KUNIT_EXPECT_TRUE(test, dchid_verify_checksum(&hdr, body, &checksum));
	KUNIT_EXPECT_EQ(test, checksum, U32_MAX);
	body[0] ^= 1;
	KUNIT_EXPECT_FALSE(test, dchid_verify_checksum(&hdr, body, &checksum));
}

static void dchid_unaligned_checksum_test(struct kunit *test)
{
	struct dchid_hdr hdr = { .hdr_len = sizeof(hdr) };
	u8 body[16] = {};
	u32 checksum;

	for (hdr.length = 9; hdr.length < 12; hdr.length++) {
		put_unaligned_le32(U32_MAX - dchid_checksum(&hdr, sizeof(hdr)), body + 8);
		memset(body + 12, 0xa5, 4);
		KUNIT_EXPECT_FALSE(test, dchid_verify_checksum(&hdr, body, &checksum));
	}
}

/* A ring whose next frame straddles the end of the data area. */
static void *dchid_test_ring(struct kunit *test, u32 consumer, u32 producer)
{
	struct dockchannel_hid *dchid = ((struct dchid_iface *)test->priv)->dchid;
	u32 *indices;

	dchid->ring = kunit_kzalloc(test, DCHID_RING_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dchid->ring);
	indices = dchid->ring;
	indices[0] = producer;
	indices[1] = consumer;
	dchid->ring_read = consumer;
	dchid->ring_registered = true;
	dchid->use_ring = true;
	dchid->use_rx_ring = true;
	dchid->ring_size = DCHID_RING_SIZE;
	return dchid->ring + DCHID_RING_HEADER_SIZE;
}

static void dchid_ring_wrap_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	const u32 capacity = DCHID_RING_SIZE - DCHID_RING_HEADER_SIZE;
	const u32 consumer = capacity - 12;
	struct {
		struct dchid_hdr hdr;
		struct dchid_subhdr sub;
		u8 id;
		u8 pad[3];
		__le32 checksum;
	} __packed frame = {
		.hdr = { .hdr_len = sizeof(struct dchid_hdr), .channel = DCHID_CHANNEL_CMD,
			 .length = sizeof(struct dchid_subhdr) + 4, .seq = 7, .iface = 1 },
		.sub = { .flags = 0x80, .length = 1 },
		.id = 0x10,
	};
	u8 *data;

	/* A complete, checksummed acknowledgment of the pending command. */
	frame.checksum = cpu_to_le32(U32_MAX - dchid_checksum(&frame, sizeof(frame) - 4));
	data = dchid_test_ring(test, consumer, sizeof(frame) - 12);
	memcpy(data + consumer, &frame, 12);
	memcpy(data, (u8 *)&frame + 12, sizeof(frame) - 12);

	KUNIT_EXPECT_EQ(test, dchid_drain_ring(iface->dchid), 0);
	/* The frame arrived whole: its acknowledgment matched the pending command. */
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, iface->dchid->ring_read, sizeof(frame) - 12);
	KUNIT_EXPECT_EQ(test, ((u32 *)iface->dchid->ring)[1], sizeof(frame) - 12);
}

static void dchid_ring_bad_header_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_hdr hdr = { .hdr_len = sizeof(hdr) + 1, .length = 4 };
	u8 *data = dchid_test_ring(test, 0, 16);

	memcpy(data, &hdr, sizeof(hdr));
	KUNIT_EXPECT_EQ(test, dchid_drain_ring(iface->dchid), -EPROTO);
	KUNIT_EXPECT_EQ(test, iface->dchid->ring_read, 0U);
}

static void dchid_pm2_fallback_binds_afe_reset_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct gpio_desc *fake_afe_reset = (struct gpio_desc *)0x1;

	iface->dchid->afe_reset = fake_afe_reset;
	iface->power_method = DCHID_POWER_METHOD_1;
	iface->reset = NULL;

	dchid_enter_pm2_fallback(iface);
	KUNIT_EXPECT_EQ(test, iface->power_method, DCHID_POWER_METHOD_2);
	KUNIT_EXPECT_PTR_EQ(test, iface->reset, fake_afe_reset);
}

static void dchid_firmware_kept_after_first_load_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	static u8 image[] = { 0x10, 0x20, 0x30 };
	void *fw = NULL;
	size_t size = 0;

	/* No node to look a name up in: only the kept image can answer. */
	iface->of_node = NULL;
	iface->fw_data = image;
	iface->fw_size = sizeof(image);

	KUNIT_EXPECT_EQ(test, dchid_get_firmware(iface, &fw, &size), 0);
	KUNIT_EXPECT_PTR_EQ(test, fw, (void *)image);
	KUNIT_EXPECT_EQ(test, size, sizeof(image));
}

static void dchid_restart_after_sleep_selection_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct gpio_desc *fake_afe_reset = (struct gpio_desc *)0x1;
	struct gpio_desc *fake_own_reset = (struct gpio_desc *)0x2;
	static u8 image[] = { 0x10 };

	/* Kiwi: own reset line, firmware sent, ready. */
	iface->dchid->afe_reset = fake_afe_reset;
	iface->power_method = DCHID_POWER_METHOD_2;
	iface->firmware_managed_reset = false;
	iface->reset = fake_own_reset;
	iface->fw_data = image;
	iface->fw_size = sizeof(image);
	init_completion(&iface->ready);
	complete_all(&iface->ready);
	KUNIT_EXPECT_TRUE(test, dchid_needs_restart_after_sleep(iface));

	/* Never started: an open after the wake starts it as at boot. */
	reinit_completion(&iface->ready);
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_sleep(iface));
	complete_all(&iface->ready);

	/* No firmware: nothing is lost with the power. */
	iface->fw_data = NULL;
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_sleep(iface));
	iface->fw_data = image;

	/* Multi-touch on the shared AFE reset keeps its own sleep handling. */
	iface->reset = fake_afe_reset;
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_sleep(iface));
	iface->reset = fake_own_reset;

	/* The firmware owns the reset line. */
	iface->firmware_managed_reset = true;
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_sleep(iface));
	iface->firmware_managed_reset = false;

	/* Power method 1 is switched by the firmware alone. */
	iface->power_method = DCHID_POWER_METHOD_1;
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_sleep(iface));
}

static void dchid_restart_after_cold_restore_selection_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct gpio_desc *fake_afe_reset = (struct gpio_desc *)0x1;
	static u8 image[] = { 0x10 };

	/* Multi-touch on shared AFE reset: firmware cached and ready -> restart. */
	iface->dchid->afe_reset = fake_afe_reset;
	iface->power_method = DCHID_POWER_METHOD_2;
	iface->firmware_managed_reset = false;
	iface->reset = fake_afe_reset;
	iface->fw_data = image;
	iface->fw_size = sizeof(image);
	WRITE_ONCE(iface->open, false);
	init_completion(&iface->ready);
	complete_all(&iface->ready);
	KUNIT_EXPECT_TRUE(test, dchid_needs_restart_after_cold_restore(iface));

	/* Open in userspace across cold restore -> restart even if ready was reset. */
	reinit_completion(&iface->ready);
	WRITE_ONCE(iface->open, true);
	KUNIT_EXPECT_TRUE(test, dchid_needs_restart_after_cold_restore(iface));

	/* Never started or opened -> wait for normal first open. */
	WRITE_ONCE(iface->open, false);
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_cold_restore(iface));

	/* Non-firmware interface (keyboard/actuator) -> no firmware upload needed. */
	iface->fw_data = NULL;
	WRITE_ONCE(iface->open, true);
	complete_all(&iface->ready);
	KUNIT_EXPECT_FALSE(test, dchid_needs_restart_after_cold_restore(iface));
	WRITE_ONCE(iface->open, false);
}

static struct {
	u8 cmds[6];
	bool ring_reg[6];
	unsigned int count;
	bool fail_first_register;
	bool fail_all_registers;
	bool drain_ring_on_register;
	int drain_ret;
} dchid_comm_stub;

static int dchid_stub_comm_cmd_retcode(struct dockchannel_hid *dchid, void *cmd,
				       size_t size, u32 *retcode_out)
{
	u8 opcode = *(u8 *)cmd;
	unsigned int idx = dchid_comm_stub.count;

	if (idx < ARRAY_SIZE(dchid_comm_stub.cmds)) {
		dchid_comm_stub.cmds[idx] = opcode;
		dchid_comm_stub.ring_reg[idx] = READ_ONCE(dchid->ring_registered);
	}
	dchid_comm_stub.count++;

	if (retcode_out)
		*retcode_out = 0;
	if (opcode == CMD_REGISTER_RING) {
		if (dchid_comm_stub.fail_all_registers)
			return -ETIMEDOUT;
		if (dchid_comm_stub.fail_first_register) {
			dchid_comm_stub.fail_first_register = false;
			return -EIO;
		}
		if (dchid_comm_stub.drain_ring_on_register) {
			/*
			 * Simulate the RX thread draining the CMD_REGISTER_RING
			 * ACK from dchid->ring while ring_mutex is held.
			 */
			struct {
				struct dchid_hdr hdr;
				struct dchid_subhdr sub;
				u8 id;
				u8 pad[3];
				__le32 checksum;
			} __packed frame = {
				.hdr = {
					.hdr_len = sizeof(struct dchid_hdr),
					.channel = DCHID_CHANNEL_CMD,
					.length = sizeof(struct dchid_subhdr) + 4,
					.seq = 7,
					.iface = 1,
				},
				.sub = { .flags = 0x80, .length = 1 },
				.id = 0x10,
			};
			u32 *indices = dchid->ring;

			frame.checksum = cpu_to_le32(U32_MAX -
				dchid_checksum(&frame, sizeof(frame) - 4));
			memcpy((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE,
			       &frame, sizeof(frame));
			WRITE_ONCE(indices[0], sizeof(frame));
			dchid_comm_stub.drain_ret = dchid_process_rx_ring(dchid);
		}
	}
	return (int)size;
}

static void dchid_ring_cold_restore_order_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	u32 *indices;

	dchid_test_ring(test, 0x40, 0x80);
	indices = dchid->ring;
	kunit_activate_static_stub(test, dchid_comm_cmd_retcode,
				   dchid_stub_comm_cmd_retcode);

	/*
	 * Initramfs already switched MTP to ring mode: re-point the ring
	 * before CMD_HOST_STATE while keeping ring_registered set for its ACK.
	 */
	memset(&dchid_comm_stub, 0, sizeof(dchid_comm_stub));
	dchid->ring_restore_pending = true;
	dchid->ring_resync = true;
	KUNIT_EXPECT_EQ(test, dchid_register_ring(dchid), 0);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.count, 2U);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[0], (u8)CMD_REGISTER_RING);
	KUNIT_EXPECT_TRUE(test, dchid_comm_stub.ring_reg[0]);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[1], (u8)CMD_HOST_STATE);
	KUNIT_EXPECT_TRUE(test, dchid_comm_stub.ring_reg[1]);
	KUNIT_EXPECT_EQ(test, indices[0], 0U);
	KUNIT_EXPECT_EQ(test, indices[1], 0U);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0U);
	KUNIT_EXPECT_FALSE(test, dchid->ring_restore_pending);

	/*
	 * Minimal initrd without dockchannel-hid: clear ring_registered while
	 * sending CMD_HOST_STATE over FIFO, then re-arm and send 0x91.
	 */
	memset(&dchid_comm_stub, 0, sizeof(dchid_comm_stub));
	dchid_comm_stub.fail_first_register = true;
	indices[0] = 0x20;
	indices[1] = 0x10;
	dchid->ring_read = 0x10;
	dchid->ring_restore_pending = true;
	KUNIT_EXPECT_EQ(test, dchid_register_ring(dchid), 15);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.count, 3U);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[0], (u8)CMD_REGISTER_RING);
	KUNIT_EXPECT_TRUE(test, dchid_comm_stub.ring_reg[0]);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[1], (u8)CMD_HOST_STATE);
	KUNIT_EXPECT_FALSE(test, dchid_comm_stub.ring_reg[1]);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[2], (u8)CMD_REGISTER_RING);
	KUNIT_EXPECT_TRUE(test, dchid_comm_stub.ring_reg[2]);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dchid->ring_registered));
	KUNIT_EXPECT_EQ(test, dchid->ring_error, 15);
}

static int dchid_stub_cold_restore_state;

static int dchid_stub_hibernate_restored_cold(void)
{
	return dchid_stub_cold_restore_state;
}

static void dchid_test_destroy_wq(void *data)
{
	destroy_workqueue(data);
}

static struct {
	unsigned int resume_calls;
	unsigned int cmds_before_hid_resume;
	bool ring_reg_at_hid_resume;
	bool pending_at_hid_resume;
	bool suspended_at_hid_resume;
	u32 ring_read_at_hid_resume;
	bool restart_ran;
} dchid_restore_obs;

static void dchid_test_noop_restart_work(struct work_struct *work)
{
	struct dchid_iface *iface =
		container_of(work, struct dchid_iface, restart_work);

	iface->off_for_sleep = false;
	WRITE_ONCE(dchid_restore_obs.restart_ran, true);
}

static int dchid_test_hid_driver_resume(struct hid_device *hdev)
{
	struct dchid_iface *iface = hdev->driver_data;
	struct dockchannel_hid *dchid = iface->dchid;

	dchid_restore_obs.resume_calls++;
	dchid_restore_obs.cmds_before_hid_resume = dchid_comm_stub.count;
	dchid_restore_obs.ring_reg_at_hid_resume =
		READ_ONCE(dchid->ring_registered);
	dchid_restore_obs.pending_at_hid_resume = dchid->ring_restore_pending;
	dchid_restore_obs.suspended_at_hid_resume = READ_ONCE(dchid->suspended);
	dchid_restore_obs.ring_read_at_hid_resume = dchid->ring_read;
	return 0;
}

static void dchid_restore_sync_before_hid_resume_test(struct kunit *test)
{
	static struct hid_driver test_hid_drv = {
		.name = "dchid-restore-test",
		.resume = dchid_test_hid_driver_resume,
	};
	static u8 fw_image[] = { 0x42 };
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct hid_device *hid;

	dchid_test_ring(test, 0xc0, 0xc0);
	iface->wq = alloc_ordered_workqueue("dchid-test-restore", 0);
	KUNIT_ASSERT_NOT_NULL(test, iface->wq);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							dchid_test_destroy_wq,
							iface->wq), 0);
	INIT_WORK(&iface->restart_work, dchid_test_noop_restart_work);

	hid = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hid);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							dchid_test_destroy_hid,
							hid), 0);
	hid->ll_driver = &dchid_ll;
	hid->driver = &test_hid_drv;
	hid->driver_data = iface;
	iface->hid = hid;
	iface->fw_data = fw_image;
	iface->fw_size = sizeof(fw_image);
	complete_all(&iface->ready);

	kunit_activate_static_stub(test, dchid_comm_cmd_retcode,
				   dchid_stub_comm_cmd_retcode);
	kunit_activate_static_stub(test, dchid_hibernate_restored_cold,
				   dchid_stub_hibernate_restored_cold);

	/*
	 * Cold restore: CMD_REGISTER_RING and CMD_HOST_STATE must complete
	 * synchronously before hid_driver_resume() runs, even when the ring
	 * was unregistered in the saved image while initramfs enabled it.
	 */
	memset(&dchid_comm_stub, 0, sizeof(dchid_comm_stub));
	memset(&dchid_restore_obs, 0, sizeof(dchid_restore_obs));
	WRITE_ONCE(dchid->ring_registered, false);
	WRITE_ONCE(dchid->suspended, true);
	dchid->host_asleep = true;
	dchid_stub_cold_restore_state = 1;

	KUNIT_EXPECT_EQ(test, dockchannel_hid_restore(dchid->dev), 0);
	flush_work(&iface->restart_work);

	KUNIT_EXPECT_EQ(test, dchid_restore_obs.resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_restore_obs.cmds_before_hid_resume, 2U);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[0], (u8)CMD_REGISTER_RING);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.cmds[1], (u8)CMD_HOST_STATE);
	KUNIT_EXPECT_TRUE(test, dchid_restore_obs.ring_reg_at_hid_resume);
	KUNIT_EXPECT_FALSE(test, dchid_restore_obs.pending_at_hid_resume);
	KUNIT_EXPECT_FALSE(test, dchid_restore_obs.suspended_at_hid_resume);
	KUNIT_EXPECT_EQ(test, dchid_restore_obs.ring_read_at_hid_resume, 0U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dchid_restore_obs.restart_ran));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dchid->ring_resync));

	/*
	 * Warm in-place restore (test_resume, cold == 0): keep existing ring
	 * session, arm ring_resync, and do not restart firmware interfaces.
	 */
	memset(&dchid_comm_stub, 0, sizeof(dchid_comm_stub));
	memset(&dchid_restore_obs, 0, sizeof(dchid_restore_obs));
	complete_all(&iface->ready);
	WRITE_ONCE(dchid->suspended, true);
	dchid_stub_cold_restore_state = 0;

	KUNIT_EXPECT_EQ(test, dockchannel_hid_restore(dchid->dev), 0);
	flush_work(&iface->restart_work);

	KUNIT_EXPECT_EQ(test, dchid_restore_obs.resume_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.count, 0U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dchid_restore_obs.restart_ran));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dchid->ring_resync));
}

static void dchid_rx_ring_reset_drain_sync_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	u32 *indices;

	dchid_test_ring(test, 0x80, 0xc0);
	indices = dchid->ring;
	kunit_activate_static_stub(test, dchid_comm_cmd_retcode,
				   dchid_stub_comm_cmd_retcode);

	/*
	 * Live RX drain while CMD_REGISTER_RING holds ring_mutex must take
	 * ring_rx_lock without deadlocking and consume the registration ACK
	 * from offset 0 after dchid_reset_rx_ring().
	 */
	memset(&dchid_comm_stub, 0, sizeof(dchid_comm_stub));
	dchid_comm_stub.drain_ring_on_register = true;
	dchid_comm_stub.drain_ret = -EINVAL;
	dchid->ring_restore_pending = true;
	dchid->ring_resync = true;
	reinit_completion(&iface->out_complete);
	iface->out_report = 0x10;
	iface->out_flags = 0x80;
	iface->tx_seq = 7;

	KUNIT_EXPECT_EQ(test, dchid_register_ring(dchid), 0);
	KUNIT_EXPECT_EQ(test, dchid_comm_stub.drain_ret, 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 24U);
	KUNIT_EXPECT_EQ(test, indices[1], 24U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dchid->ring_resynced));

	/* ring_rx_lock provides mutual exclusion against concurrent resets. */
	mutex_lock(&dchid->ring_rx_lock);
	KUNIT_EXPECT_EQ(test, mutex_trylock(&dchid->ring_rx_lock), 0);
	dchid_reset_rx_ring(dchid);
	mutex_unlock(&dchid->ring_rx_lock);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0U);
	KUNIT_EXPECT_EQ(test, indices[0], 0U);
	KUNIT_EXPECT_EQ(test, indices[1], 0U);
}

static void dchid_restart_work_skips_when_stopping_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;

	/* A teardown can drain the queue with a restart in it. */
	init_completion(&iface->ready);
	iface->off_for_sleep = true;
	iface->dchid->stopping = true;
	dchid_restart_work(&iface->restart_work);
	KUNIT_EXPECT_FALSE(test, iface->off_for_sleep);
	KUNIT_EXPECT_FALSE(test, iface->starting);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->ready));
}

static void dchid_wait_ready_timeout_clears_starting_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;

	init_completion(&iface->ready);
	iface->starting = true;
	KUNIT_EXPECT_EQ(test, dchid_wait_ready(iface, 0), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, iface->starting);

	iface->starting = true;
	complete_all(&iface->ready);
	KUNIT_EXPECT_EQ(test, dchid_wait_ready(iface, 0), 0);
	KUNIT_EXPECT_FALSE(test, iface->starting);
}

static void dchid_stm_id_error_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	u8 pkt[] = { EVENT_READY, 1 };

	iface->name = "stm";
	iface->out_report = -1;
	mutex_init(&iface->out_mutex);
	mutex_init(&dchid->tx_mutex);
	init_completion(&iface->ready);
	/* Without an RTKit instance every command fails with -ENODEV. */
	dchid->use_scm_mailbox = true;
	dchid->device_id.product_id = 0xffff;

	dchid_handle_ready(dchid, pkt, sizeof(pkt));
	KUNIT_EXPECT_EQ(test, dchid->device_id.vendor_id, HOST_VENDOR_ID_APPLE);
	KUNIT_EXPECT_EQ(test, dchid->device_id.product_id, 0);
	KUNIT_EXPECT_TRUE(test, dchid->id_ready);

	/* A later failure keeps the ID already read */
	dchid->device_id.product_id = 0x0362;
	dchid_handle_ready(dchid, pkt, sizeof(pkt));
	KUNIT_EXPECT_EQ(test, dchid->device_id.product_id, 0x0362);
}

static void dchid_report_ts_wake_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct {
		struct dchid_subhdr sub;
		u64 timestamp;
		u8 report[MT_REPORT_BUTTON + 1];
	} __packed pkt = {
		.sub = {
			.flags = FIELD_PREP(FLAGS_GROUP, HID_INPUT_REPORT),
			.length = sizeof(pkt.report),
		},
		.timestamp = 0x1122334455667788ULL,
	};

	iface->name = "multi-touch";
	pkt.report[0] = MT_REPORT_ID;
	pkt.report[MT_REPORT_BUTTON] = 0;
	KUNIT_EXPECT_FALSE(test, dchid_wake_report(iface, &pkt, DCHID_TS_SIZE));

	pkt.report[MT_REPORT_BUTTON] = 1;
	KUNIT_EXPECT_TRUE(test, dchid_wake_report(iface, &pkt, DCHID_TS_SIZE));

	iface->name = "keyboard";
	KUNIT_EXPECT_TRUE(test, dchid_wake_report(iface, &pkt, DCHID_TS_SIZE));
	pkt.sub.length = 0;
	KUNIT_EXPECT_FALSE(test, dchid_wake_report(iface, &pkt, DCHID_TS_SIZE));
}

static void dchid_report_ts_short_packet_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dchid_work *work;
	struct dchid_subhdr *shdr;

	/* Header shorter than subheader + 8-byte timestamp must be dropped. */
	work = kzalloc(sizeof(*work) + sizeof(*shdr) + 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, work);
	work->iface = iface;
	work->hdr.channel = DCHID_CHANNEL_REPORT_TS;
	work->hdr.length = sizeof(*shdr) + 4;
	shdr = (void *)work->data;
	shdr->flags = FIELD_PREP(FLAGS_GROUP, HID_INPUT_REPORT);
	shdr->length = 1;
	dchid_packet_work(&work->work);

	/* Payload extending past hdr.length minus timestamp must be dropped. */
	work = kzalloc(sizeof(*work) + sizeof(*shdr) + DCHID_TS_SIZE + 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, work);
	work->iface = iface;
	work->hdr.channel = DCHID_CHANNEL_REPORT_TS;
	work->hdr.length = sizeof(*shdr) + DCHID_TS_SIZE + 4;
	shdr = (void *)work->data;
	shdr->flags = FIELD_PREP(FLAGS_GROUP, HID_INPUT_REPORT);
	shdr->length = 8;
	dchid_packet_work(&work->work);
}

/* Frames the boot loader kept: all of them in order, or none. */
static void dchid_scm_replay_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct frame {
		struct dchid_hdr hdr;
		struct dchid_subhdr sub;
		u8 id;
		u8 pad[3];
		__le32 checksum;
	} __packed;
	struct {
		u32 len, unused;
		struct frame frames[2];
	} *area;
	int i;

	area = kunit_kzalloc(test, sizeof(*area), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, area);
	for (i = 0; i < 2; i++) {
		struct frame *f = &area->frames[i];

		/* Only the last one acknowledges the pending command. */
		f->hdr = (struct dchid_hdr){ .hdr_len = sizeof(f->hdr),
			.channel = DCHID_CHANNEL_CMD, .length = sizeof(f->sub) + 4,
			.seq = 6 + i, .iface = 1 };
		f->sub = (struct dchid_subhdr){ .flags = 0x80, .length = 1 };
		f->id = 0x10;
		f->checksum = cpu_to_le32(U32_MAX - dchid_checksum(f, sizeof(*f) - 4));
	}

	/* Nothing kept, more than fits, and a cut frame. */
	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), -EPROTO);
	area->len = sizeof(area->frames) + 4;
	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), -EPROTO);
	area->len = U32_MAX;
	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), -EPROTO);
	area->len = sizeof(area->frames) - 4;
	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), -EPROTO);

	/* A damaged first frame keeps the good second one from being used. */
	area->len = sizeof(area->frames);
	area->frames[0].id ^= 1;
	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), -EPROTO);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));
	area->frames[0].id ^= 1;

	KUNIT_EXPECT_EQ(test, dchid_scm_replay(dchid, area, sizeof(*area)), 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
}

static void dchid_scm_ring_write_wrap_test(struct kunit *test)
{
	const size_t ring_size = DCHID_RING_HEADER_SIZE + 16;
	const u8 src[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	u8 ring[DCHID_RING_HEADER_SIZE + 16] = {};
	u8 *data = ring + DCHID_RING_HEADER_SIZE;

	dchid_scm_ring_write(ring, ring_size, 12, src, sizeof(src));

	KUNIT_EXPECT_MEMEQ(test, data + 12, src, 4);
	KUNIT_EXPECT_MEMEQ(test, data, src + 4, 4);
}

static struct {
	bool fail_header;
	unsigned int recv_calls;
	unsigned int await_calls;
} dchid_rx_stub;

static int dchid_stub_dc_recv(struct dockchannel *dc, void *buf, size_t count)
{
	dchid_rx_stub.recv_calls++;
	if (dchid_rx_stub.fail_header)
		return 0;

	if (count == sizeof(struct dchid_hdr)) {
		struct dchid_hdr hdr = {
			.hdr_len = sizeof(struct dchid_hdr),
			.length = 0,
		};

		memcpy(buf, &hdr, sizeof(hdr));
		return sizeof(hdr);
	}

	if (count == 4) {
		put_unaligned_le32(U32_MAX - sizeof(struct dchid_hdr), buf);
		return 4;
	}

	return 0;
}

static int dchid_stub_dc_await(struct dockchannel *dc,
			       void (*cb)(void *cookie, size_t avail),
			       void *cookie, size_t count)
{
	dchid_rx_stub.await_calls++;
	return 0;
}

static void dchid_handle_packet_restore_resync_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	unsigned int i;

	dev_set_drvdata(dchid->dev, dchid);
	memset(&dchid_rx_stub, 0, sizeof(dchid_rx_stub));
	kunit_activate_static_stub(test, dchid_dc_recv, dchid_stub_dc_recv);
	kunit_activate_static_stub(test, dchid_dc_await, dchid_stub_dc_await);

	/* Normal boot (no restore): short wake attempts recv and failure stops. */
	dchid_rx_stub.fail_header = true;
	dchid_handle_packet(dchid, 0);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);

	/* Freeze arms rx_resync for the saved image; thaw clears it. */
	KUNIT_EXPECT_EQ(test, dockchannel_hid_arm_rx_resync(dchid->dev), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync),
			(unsigned int)DCHID_RESTORE_RX_RETRIES);
	KUNIT_EXPECT_EQ(test, dockchannel_hid_clear_rx_resync(dchid->dev), 0);
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync), 0U);

	dchid_rx_stub.recv_calls = 0;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);

	/*
	 * Restore window (armed by freeze_noirq/restore_noirq): short wake
	 * re-arms without calling recv, header failure re-arms, and the first
	 * valid header clears rx_resync.
	 */
	KUNIT_EXPECT_EQ(test, dockchannel_hid_arm_rx_resync(dchid->dev), 0);
	dchid_rx_stub.recv_calls = 0;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, 0);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 0U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 1U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync),
			(unsigned int)(DCHID_RESTORE_RX_RETRIES - 1));

	dchid_rx_stub.recv_calls = 0;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 1U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync),
			(unsigned int)(DCHID_RESTORE_RX_RETRIES - 2));

	dchid_rx_stub.fail_header = false;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 1U);
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync), 0U);

	/* After resync completes, failures no longer re-arm. */
	dchid_rx_stub.fail_header = true;
	dchid_rx_stub.recv_calls = 0;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, 0);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);

	dchid_rx_stub.recv_calls = 0;
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.recv_calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);

	/* Subsequent non-hibernation resume_noirq clears an unused rx_resync. */
	KUNIT_EXPECT_EQ(test, dockchannel_hid_arm_rx_resync(dchid->dev), 0);
	KUNIT_EXPECT_EQ(test, dockchannel_hid_clear_rx_resync(dchid->dev), 0);
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);

	/* Persistent post-restore header failures are bounded by retry budget. */
	KUNIT_EXPECT_EQ(test, dockchannel_hid_arm_rx_resync(dchid->dev), 0);
	for (i = 0; i < DCHID_RESTORE_RX_RETRIES; i++) {
		dchid_rx_stub.await_calls = 0;
		dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
		KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 1U);
	}
	KUNIT_EXPECT_EQ(test, READ_ONCE(dchid->rx_resync), 0U);
	dchid_rx_stub.await_calls = 0;
	dchid_handle_packet(dchid, sizeof(struct dchid_hdr));
	KUNIT_EXPECT_EQ(test, dchid_rx_stub.await_calls, 0U);
}

static struct kunit_case dchid_parser_cases[] = {
	KUNIT_CASE(dchid_unaligned_checksum_test),
	KUNIT_CASE(dchid_short_ack_test),
	KUNIT_CASE(dchid_ack_length_test),
	KUNIT_CASE(dchid_ack_identity_test),
	KUNIT_CASE(dchid_ack_copy_test),
	KUNIT_CASE(dchid_ack_retired_cmd_test),
	KUNIT_CASE(dchid_init_bounds_test),
	KUNIT_CASE(dchid_short_input_test),
	KUNIT_CASE(dchid_init_descriptor_test),
	KUNIT_CASE(dchid_init_descriptor_repeat_test),
	KUNIT_CASE(dchid_report_size_clamp_test),
	KUNIT_CASE(dchid_numbered_short_report_test),
	KUNIT_CASE(dchid_clamped_aggregate_report_test),
	KUNIT_CASE(dchid_packet_checksum_test),
	KUNIT_CASE(dchid_ring_wrap_test),
	KUNIT_CASE(dchid_ring_bad_header_test),
	KUNIT_CASE(dchid_pm2_fallback_binds_afe_reset_test),
	KUNIT_CASE(dchid_firmware_kept_after_first_load_test),
	KUNIT_CASE(dchid_restart_after_sleep_selection_test),
	KUNIT_CASE(dchid_restart_after_cold_restore_selection_test),
	KUNIT_CASE(dchid_ring_cold_restore_order_test),
	KUNIT_CASE(dchid_restore_sync_before_hid_resume_test),
	KUNIT_CASE(dchid_rx_ring_reset_drain_sync_test),
	KUNIT_CASE(dchid_restart_work_skips_when_stopping_test),
	KUNIT_CASE(dchid_wait_ready_timeout_clears_starting_test),
	KUNIT_CASE(dchid_stm_id_error_test),
	KUNIT_CASE(dchid_report_ts_wake_test),
	KUNIT_CASE(dchid_report_ts_short_packet_test),
	KUNIT_CASE(dchid_scm_replay_test),
	KUNIT_CASE(dchid_scm_ring_write_wrap_test),
	KUNIT_CASE(dchid_handle_packet_restore_resync_test),
	{}
};

static struct kunit_suite dchid_parser_suite = {
	.name = "dockchannel-hid-parser",
	.init = dchid_parser_test_init,
	.test_cases = dchid_parser_cases,
};

kunit_test_suite(dchid_parser_suite);
