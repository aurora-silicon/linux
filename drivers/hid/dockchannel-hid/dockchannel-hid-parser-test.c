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
	spin_lock_init(&iface->resp_lock);
	mutex_init(&dchid->ring_mutex);
	mutex_init(&dchid->rx_ring_lock);
	INIT_WORK(&dchid->ring_recover_work, dchid_ring_recover_work);
	dchid_ring_rec_init(&dchid->ring_rec);
	dchid_ring_rec_init(&dchid->scm_opp_rec);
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

struct dchid_test_ack_frame {
	struct dchid_hdr hdr;
	struct dchid_subhdr sub;
	u8 id;
	u8 pad[3];
	__le32 checksum;
} __packed;

static void dchid_test_fill_ack(struct dchid_test_ack_frame *frame, u8 seq)
{
	memset(frame, 0, sizeof(*frame));
	frame->hdr.hdr_len = sizeof(struct dchid_hdr);
	frame->hdr.channel = DCHID_CHANNEL_CMD;
	frame->hdr.length = sizeof(struct dchid_subhdr) + 4;
	frame->hdr.seq = seq;
	frame->hdr.iface = 1;
	frame->sub.flags = 0x80;
	frame->sub.length = 1;
	frame->id = 0x10;
	frame->checksum = cpu_to_le32(U32_MAX -
				      dchid_checksum(frame, sizeof(*frame) - 4));
}

static void dchid_test_ring_write(void *ring, size_t ring_size, u32 offset,
				  const void *src, size_t length)
{
	const u32 capacity = ring_size - DCHID_RING_HEADER_SIZE;
	size_t first = min_t(size_t, length, capacity - offset);
	u8 *data = ring + DCHID_RING_HEADER_SIZE;

	memcpy(data + offset, src, first);
	if (length > first)
		memcpy(data, src + first, length - first);
}

static void dchid_test_destroy_wq(void *data)
{
	destroy_workqueue(data);
}

static struct {
	unsigned int queued;
	unsigned int calls;
	int ret;
} dchid_recover_stub;

static bool dchid_stub_queue_ring_recover(struct dockchannel_hid *dchid)
{
	dchid_recover_stub.queued++;
	return true;
}

static int dchid_stub_ring_recover_send(struct dockchannel_hid *dchid)
{
	dchid_recover_stub.calls++;
	return dchid_recover_stub.ret;
}

static void dchid_ring_resync_preserves_first_key_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	const u32 drop_len = 48;
	u32 producer = drop_len + sizeof(frame);

	/*
	 * Simulate a wake frame dropped while MTP DART was in pass-through:
	 * [0..drop_len) stays zeroed, followed by a valid trailing frame
	 * (the wake keypress / HOST_STATE_AWAKE ACK) ending at producer.
	 */
	dchid_test_fill_ack(&frame, 7);
	dchid_test_ring(test, 0, producer);
	dchid_test_ring_write(dchid->ring, dchid->ring_size, drop_len,
			      &frame, sizeof(frame));
	dchid->ring_resync = true;

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, producer);
	KUNIT_EXPECT_EQ(test, ((u32 *)dchid->ring)[1], producer);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
	KUNIT_EXPECT_TRUE(test, dchid->ring_resynced);
	KUNIT_EXPECT_FALSE(test, dchid->ring_resync);
}

static void dchid_ring_resync_wrap_multi_frame_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	const u32 capacity = DCHID_RING_SIZE - DCHID_RING_HEADER_SIZE;
	const u32 consumer = capacity - 40;
	struct dchid_test_ack_frame frame1, frame2;
	u32 pos1 = capacity - 20;
	u32 pos2 = (pos1 + sizeof(frame1)) % capacity;
	u32 producer = (pos2 + sizeof(frame2)) % capacity;

	/* Corrupt prefix before wrap, then two valid frames straddling wrap. */
	dchid_test_fill_ack(&frame1, 6);
	dchid_test_fill_ack(&frame2, 7);
	dchid_test_ring(test, consumer, producer);
	dchid_test_ring_write(dchid->ring, dchid->ring_size, pos1,
			      &frame1, sizeof(frame1));
	dchid_test_ring_write(dchid->ring, dchid->ring_size, pos2,
			      &frame2, sizeof(frame2));

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, producer);
	KUNIT_EXPECT_EQ(test, ((u32 *)dchid->ring)[1], producer);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
}

static void dchid_ring_resync_second_bad_header_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	u32 *indices;
	u8 *data;

	/* First bad header consumes the one-shot sleep ring_resync flag. */
	data = dchid_test_ring(test, 0, 32);
	indices = dchid->ring;
	data[0] = 0xff;
	dchid->ring_resync = true;

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_FALSE(test, dchid->ring_resync);
	KUNIT_EXPECT_TRUE(test, dchid->ring_resynced);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 32U);

	/* Second bad header after the same wake still recovers and keeps the key. */
	data[32] = 0;
	dchid_test_fill_ack(&frame, 7);
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 64,
			      &frame, sizeof(frame));
	indices[0] = 64 + sizeof(frame);

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 64U + sizeof(frame));
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
}

static void dchid_ring_resync_consumer_mismatch_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	u32 *indices;

	/* Case A: firmware reset ring indices to 0 and wrote the first key there. */
	dchid_test_fill_ack(&frame, 7);
	dchid_test_ring(test, 0, sizeof(frame));
	indices = dchid->ring;
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 0,
			      &frame, sizeof(frame));
	dchid->ring_read = 0x1000;
	dchid->ring_resync = false;

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, (u32)sizeof(frame));
	KUNIT_EXPECT_EQ(test, indices[1], (u32)sizeof(frame));

	/* Case B: indices[1] corrupted out-of-range while host ring_read is intact. */
	reinit_completion(&iface->out_complete);
	iface->out_report = 0x10;
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 0x100,
			      &frame, sizeof(frame));
	dchid->ring_read = 0x100;
	indices[0] = 0x100 + sizeof(frame);
	indices[1] = 0xdeadbeef;

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0x100U + sizeof(frame));
	KUNIT_EXPECT_EQ(test, indices[1], 0x100U + sizeof(frame));
}

static void dchid_ring_bad_checksum_resync_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame bad_frame, good_frame;
	u32 producer = sizeof(bad_frame) + sizeof(good_frame);

	/*
	 * Stale/corrupt slot with valid hdr_len=8 and aligned length, but bad
	 * checksum, followed by a valid frame. Raw drain must return -EPROTO
	 * without advancing ring_read or clearing ring_resync; recovery must
	 * skip the corrupt frame and deliver the good one.
	 */
	dchid_test_fill_ack(&bad_frame, 6);
	bad_frame.id ^= 0x55;
	dchid_test_fill_ack(&good_frame, 7);
	dchid_test_ring(test, 0, producer);
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 0,
			      &bad_frame, sizeof(bad_frame));
	dchid_test_ring_write(dchid->ring, dchid->ring_size, sizeof(bad_frame),
			      &good_frame, sizeof(good_frame));
	dchid->ring_resync = true;

	KUNIT_EXPECT_EQ(test, dchid_drain_ring(dchid), -EPROTO);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0U);
	KUNIT_EXPECT_TRUE(test, dchid->ring_resync);
	KUNIT_EXPECT_FALSE(test, completion_done(&iface->out_complete));

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_read, producer);
	KUNIT_EXPECT_EQ(test, ((u32 *)dchid->ring)[1], producer);
}

static void dchid_ring_oversize_frame_eproto_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	const size_t ring_size = DCHID_SCM_OPP_RING_SIZE;
	struct dchid_hdr hdr = {
		.hdr_len = sizeof(struct dchid_hdr),
		.length = DCHID_SCM_OPP_RING_SIZE,
	};
	u32 *indices;
	u32 read_ptr = 0;

	dchid->scm_opp_ring = kunit_kzalloc(test, ring_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dchid->scm_opp_ring);
	dchid->ring_registered = true;
	indices = dchid->scm_opp_ring;
	indices[0] = 32;
	indices[1] = 0;
	dchid_test_ring_write(dchid->scm_opp_ring, ring_size, 0,
			      &hdr, sizeof(hdr));

	/* Frame size >= capacity must return -EPROTO rather than stalling with 0. */
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_buf(dchid, dchid->scm_opp_ring,
					     ring_size, &read_ptr,
					     &dchid->scm_opp_rec),
			-EPROTO);
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->scm_opp_ring,
						 ring_size, &read_ptr,
						 &dchid->scm_opp_rec, false),
			0);
	KUNIT_EXPECT_EQ(test, read_ptr, 32U);
	KUNIT_EXPECT_EQ(test, indices[1], 32U);
}

static void dchid_ring_invalid_producer_escalates_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	const u32 capacity = DCHID_RING_SIZE - DCHID_RING_HEADER_SIZE;
	struct dchid_test_ack_frame frame;
	u32 *indices;
	unsigned int i;

	dchid->new_iface_wq = alloc_ordered_workqueue("dchid-test", 0);
	KUNIT_ASSERT_NOT_NULL(test, dchid->new_iface_wq);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dchid_test_destroy_wq,
						  dchid->new_iface_wq),
			0);
	memset(&dchid_recover_stub, 0, sizeof(dchid_recover_stub));
	kunit_activate_static_stub(test, dchid_queue_ring_recover,
				   dchid_stub_queue_ring_recover);
	kunit_activate_static_stub(test, dchid_ring_recover_send,
				   dchid_stub_ring_recover_send);

	dchid_test_ring(test, 0x40, U32_MAX);
	indices = dchid->ring;

	/* Misaligned and out-of-range producer fail until threshold schedules recovery. */
	indices[0] = 2;
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			-EPROTO);
	indices[0] = capacity;
	for (i = 1; i < DCHID_RING_RECOVER_THRESHOLD - 1; i++) {
		KUNIT_EXPECT_EQ(test,
				dchid_drain_ring_recover(dchid, dchid->ring,
							 dchid->ring_size,
							 &dchid->ring_read,
							 &dchid->ring_rec, true),
				-EPROTO);
		KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 0U);
		KUNIT_EXPECT_EQ(test, dchid_recover_stub.queued, 0U);
	}

	indices[0] = U32_MAX;
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, dchid_recover_stub.queued, 1U);
	dchid_ring_recover_work(&dchid->ring_recover_work);

	KUNIT_EXPECT_EQ(test, dchid_recover_stub.calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 1U);
	KUNIT_EXPECT_FALSE(test, dchid->ring_recover_queued);
	KUNIT_EXPECT_EQ(test, indices[0], 0U);
	KUNIT_EXPECT_EQ(test, indices[1], 0U);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0U);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
	KUNIT_EXPECT_TRUE(test, dchid->ring_resync);

	/* Subsequent valid frame at offset 0 drains cleanly and clears attempts. */
	dchid_test_fill_ack(&frame, 7);
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 0,
			      &frame, sizeof(frame));
	indices[0] = sizeof(frame);
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 0U);

	/* Also verify real async workqueue execution resets ring cleanly. */
	kunit_deactivate_static_stub(test, dchid_queue_ring_recover);
	kunit_deactivate_static_stub(test, dchid_ring_recover_send);
	indices[0] = U32_MAX;
	for (i = 0; i < DCHID_RING_RECOVER_THRESHOLD; i++)
		KUNIT_EXPECT_EQ(test,
				dchid_drain_ring_recover(dchid, dchid->ring,
							 dchid->ring_size,
							 &dchid->ring_read,
							 &dchid->ring_rec, true),
				-EPROTO);
	flush_workqueue(dchid->new_iface_wq);
	KUNIT_EXPECT_EQ(test, indices[0], 0U);
	KUNIT_EXPECT_EQ(test, indices[1], 0U);
	KUNIT_EXPECT_EQ(test, dchid->ring_read, 0U);
	KUNIT_EXPECT_FALSE(test, dchid->ring_recover_queued);
}

static void dchid_ring_ratelimit_and_exhaustion_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	u32 *indices;
	u32 pos = 0;
	unsigned int i, attempt;

	dchid->new_iface_wq = alloc_ordered_workqueue("dchid-test-rl", 0);
	KUNIT_ASSERT_NOT_NULL(test, dchid->new_iface_wq);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, dchid_test_destroy_wq,
						  dchid->new_iface_wq),
			0);
	memset(&dchid_recover_stub, 0, sizeof(dchid_recover_stub));
	dchid_recover_stub.ret = -ETIMEDOUT;
	kunit_activate_static_stub(test, dchid_queue_ring_recover,
				   dchid_stub_queue_ring_recover);
	kunit_activate_static_stub(test, dchid_ring_recover_send,
				   dchid_stub_ring_recover_send);

	dchid_test_ring(test, 0, 0);
	indices = dchid->ring;
	dchid_test_fill_ack(&frame, 7);

	/*
	 * Pure rate-limit check: repeated runtime resyncs that recover valid
	 * frames reset consec_fails, so only resync_rl caps burst rate.
	 */
	for (i = 0; i < DCHID_RING_RESYNC_BURST; i++) {
		reinit_completion(&iface->out_complete);
		iface->out_report = 0x10;
		((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[pos] = 0;
		dchid_test_ring_write(dchid->ring, dchid->ring_size, pos + 16,
				      &frame, sizeof(frame));
		pos += 16 + sizeof(frame);
		indices[0] = pos;
		KUNIT_EXPECT_EQ(test,
				dchid_drain_ring_recover(dchid, dchid->ring,
							 dchid->ring_size,
							 &dchid->ring_read,
							 &dchid->ring_rec, true),
				0);
	}
	/* Next resync in the same interval is rate-limited and returns -EPROTO. */
	((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[pos] = 0;
	indices[0] = pos + 16;
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			-EPROTO);

	/*
	 * Consecutive bad headers with valid producer and no valid trailing
	 * frames escalate once consec_fails exceeds DCHID_RING_RECOVER_THRESHOLD.
	 */
	memset(&dchid->ring_rec, 0, sizeof(dchid->ring_rec));
	dchid_ring_rec_init(&dchid->ring_rec);
	dchid->ring_read = 0;
	indices[0] = 0;
	indices[1] = 0;
	pos = 0;
	for (i = 0; i < DCHID_RING_RECOVER_THRESHOLD; i++) {
		((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[pos] = 0;
		pos += 16;
		indices[0] = pos;
		KUNIT_EXPECT_EQ(test,
				dchid_drain_ring_recover(dchid, dchid->ring,
							 dchid->ring_size,
							 &dchid->ring_read,
							 &dchid->ring_rec, true),
				0);
		KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 0U);
	}
	((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[pos] = 0;
	indices[0] = pos + 16;
	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			-EPROTO);
	KUNIT_EXPECT_EQ(test, dchid_recover_stub.queued, 1U);
	dchid_ring_recover_work(&dchid->ring_recover_work);
	KUNIT_EXPECT_EQ(test, dchid_recover_stub.calls, 1U);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 1U);

	/*
	 * Recovery exhaustion check: persistent invalid producer triggers at
	 * most DCHID_RING_RECOVER_MAX recovery attempts, never looping forever.
	 */
	dchid_recover_stub.queued = 0;
	dchid_recover_stub.calls = 0;
	memset(&dchid->ring_rec, 0, sizeof(dchid->ring_rec));
	dchid_ring_rec_init(&dchid->ring_rec);
	for (attempt = 0; attempt < DCHID_RING_RECOVER_MAX + 2; attempt++) {
		indices[0] = U32_MAX;
		for (i = 0; i < DCHID_RING_RECOVER_THRESHOLD; i++)
			KUNIT_EXPECT_EQ(test,
					dchid_drain_ring_recover(dchid,
								 dchid->ring,
								 dchid->ring_size,
								 &dchid->ring_read,
								 &dchid->ring_rec,
								 true),
					-EPROTO);
		if (dchid->ring_recover_queued)
			dchid_ring_recover_work(&dchid->ring_recover_work);
	}
	KUNIT_EXPECT_EQ(test, dchid_recover_stub.queued,
			(unsigned int)DCHID_RING_RECOVER_MAX);
	KUNIT_EXPECT_EQ(test, dchid_recover_stub.calls,
			(unsigned int)DCHID_RING_RECOVER_MAX);
	KUNIT_EXPECT_TRUE(test, dchid->ring_rec.recover_exhausted);
	/* Error-log rate limiter stops flooding after burst. */
	for (i = 0; i < DCHID_RING_ERR_BURST + 4; i++)
		__ratelimit(&dchid->ring_rec.err_rl);
	KUNIT_EXPECT_FALSE(test, __ratelimit(&dchid->ring_rec.err_rl));
}

/*
 * Five or more consecutive bad frames must not permanently wedge rings that
 * cannot schedule an async ring reset (SCMMailbox, suspended DockChannel, or
 * exhausted recovery attempts): once the resync rate-limit interval clears (or
 * sleep arms ring_resync), a subsequent valid frame must be delivered.
 */
static void dchid_ring_no_wedge_without_reset_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	u32 *indices;
	u32 pos;
	int mode, i;

	dchid_test_fill_ack(&frame, iface->tx_seq);

	for (mode = 0; mode < 3; mode++) {
		dchid_test_ring(test, 0, 0);
		indices = dchid->ring;
		memset(&dchid->ring_rec, 0, sizeof(dchid->ring_rec));
		dchid_ring_rec_init(&dchid->ring_rec);
		dchid->use_scm_mailbox = (mode == 0);
		dchid->suspended = (mode == 1);
		if (mode == 2) {
			dchid->ring_rec.recover_attempts = DCHID_RING_RECOVER_MAX;
			dchid->ring_rec.recover_exhausted = true;
		}
		pos = 0;

		/* Exceed both resync burst (4) and recovery threshold (4). */
		for (i = 0; i < DCHID_RING_RECOVER_THRESHOLD + 2; i++) {
			((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[pos] = 0;
			pos += 16;
			indices[0] = pos;
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true);
		}
		KUNIT_EXPECT_GT(test, dchid->ring_rec.consec_fails,
				(unsigned int)DCHID_RING_RECOVER_THRESHOLD);

		/* Simulate rate-limit window expiry and append a valid frame. */
		dchid_ring_rec_init(&dchid->ring_rec);
		reinit_completion(&iface->out_complete);
		iface->out_report = 0x10;
		dchid_test_ring_write(dchid->ring, dchid->ring_size, pos,
				      &frame, sizeof(frame));
		pos += sizeof(frame);
		indices[0] = pos;

		KUNIT_EXPECT_EQ(test,
				dchid_drain_ring_recover(dchid, dchid->ring,
							 dchid->ring_size,
							 &dchid->ring_read,
							 &dchid->ring_rec, true),
				0);
		KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
		KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
	}
	dchid->use_scm_mailbox = false;
	dchid->suspended = false;
}

/*
 * Entering sleep or restoring from hibernation resets recovery exhaustion so a
 * subsequent wake with ring_resync armed can recover immediately.
 */
static void dchid_ring_sleep_resets_recovery_test(struct kunit *test)
{
	struct dchid_iface *iface = test->priv;
	struct dockchannel_hid *dchid = iface->dchid;
	struct dchid_test_ack_frame frame;
	u32 *indices;

	dchid_test_ring(test, 0, 0);
	indices = dchid->ring;
	dchid_test_fill_ack(&frame, iface->tx_seq);

	dchid->ring_rec.consec_fails = DCHID_RING_RECOVER_THRESHOLD + 5;
	dchid->ring_rec.recover_attempts = DCHID_RING_RECOVER_MAX;
	dchid->ring_rec.recover_exhausted = true;

	/* Mirror dockchannel_hid_suspend()/restore() counter reset + armed resync. */
	dchid_ring_rec_reset(&dchid->ring_rec);
	WRITE_ONCE(dchid->ring_resync, true);

	KUNIT_EXPECT_EQ(test, dchid->ring_rec.consec_fails, 0U);
	KUNIT_EXPECT_EQ(test, dchid->ring_rec.recover_attempts, 0U);
	KUNIT_EXPECT_FALSE(test, dchid->ring_rec.recover_exhausted);

	/* Corrupt prefix followed by a valid wake frame recovers cleanly. */
	((u8 *)dchid->ring + DCHID_RING_HEADER_SIZE)[0] = 0;
	dchid_test_ring_write(dchid->ring, dchid->ring_size, 16,
			      &frame, sizeof(frame));
	indices[0] = 16 + sizeof(frame);
	reinit_completion(&iface->out_complete);
	iface->out_report = 0x10;

	KUNIT_EXPECT_EQ(test,
			dchid_drain_ring_recover(dchid, dchid->ring,
						 dchid->ring_size,
						 &dchid->ring_read,
						 &dchid->ring_rec, true),
			0);
	KUNIT_EXPECT_TRUE(test, completion_done(&iface->out_complete));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dchid->ring_resync));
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
	KUNIT_CASE(dchid_restart_work_skips_when_stopping_test),
	KUNIT_CASE(dchid_wait_ready_timeout_clears_starting_test),
	KUNIT_CASE(dchid_stm_id_error_test),
	KUNIT_CASE(dchid_report_ts_wake_test),
	KUNIT_CASE(dchid_report_ts_short_packet_test),
	KUNIT_CASE(dchid_scm_replay_test),
	KUNIT_CASE(dchid_scm_ring_write_wrap_test),
	KUNIT_CASE(dchid_handle_packet_restore_resync_test),
	KUNIT_CASE(dchid_ring_resync_preserves_first_key_test),
	KUNIT_CASE(dchid_ring_resync_wrap_multi_frame_test),
	KUNIT_CASE(dchid_ring_resync_second_bad_header_test),
	KUNIT_CASE(dchid_ring_resync_consumer_mismatch_test),
	KUNIT_CASE(dchid_ring_bad_checksum_resync_test),
	KUNIT_CASE(dchid_ring_oversize_frame_eproto_test),
	KUNIT_CASE(dchid_ring_invalid_producer_escalates_test),
	KUNIT_CASE(dchid_ring_ratelimit_and_exhaustion_test),
	KUNIT_CASE(dchid_ring_no_wedge_without_reset_test),
	KUNIT_CASE(dchid_ring_sleep_resets_recovery_test),
	{}
};

static struct kunit_suite dchid_parser_suite = {
	.name = "dockchannel-hid-parser",
	.init = dchid_parser_test_init,
	.test_cases = dchid_parser_cases,
};

kunit_test_suite(dchid_parser_suite);
