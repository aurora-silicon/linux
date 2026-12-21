// SPDX-License-Identifier: GPL-2.0-only
/* Exercise negotiated framing through the real HID raw request path. */
#include <kunit/test.h>

struct ta_mock {
	struct kunit *test;
	bool bt;
	bool short_write;
	unsigned int probes;
	bool bad_caps;
	bool extra_frame;
	u8 selected;
	unsigned int writes;
	unsigned int reads;
};

static int ta_mock_request(struct hid_device *hdev, u8 id, u8 *buf,
			   size_t len, u8 type, int request)
{
	struct ta_mock *mock = hid_get_drvdata(hdev);
	struct kunit *test = mock->test;
	u8 *p = buf + mock->bt;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, type, HID_FEATURE_REPORT);
	if (request == HID_REQ_SET_REPORT) {
		static const u16 segments[] = { 0x4004, 1, 2, 0x8014 };

		if (mock->short_write)
			return len - 1;
		if (mock->bt && id == APPLE_TA_BT_KEYHOLE_SEL && len == 2) {
			mock->selected = buf[1];
			return len;
		}
		if (*p == TAT_SYNC_REPORT)
			return len;
		if (len != 43 + mock->bt || mock->writes >= ARRAY_SIZE(segments))
			return -EPROTO;
		KUNIT_EXPECT_EQ(test, id, mock->bt ? APPLE_TA_BT_KEYHOLE_MESA : TAT_FRAG_REPORT);
		KUNIT_EXPECT_EQ(test, p[0], TAT_FRAG_REPORT);
		KUNIT_EXPECT_EQ(test, p[1], 0x60);
		KUNIT_EXPECT_EQ(test, get_unaligned_le16(p + 2), segments[mock->writes]);
		for (i = 0; i < (mock->writes == 3 ? 20 : 39); i++)
			KUNIT_EXPECT_EQ(test, p[4 + i], mock->writes * 39 + i);
		/* The short fourth frame retains the third frame's suffix. */
		if (mock->writes == 3) {
			for (i = 20; i < 39; i++)
				KUNIT_EXPECT_EQ(test, p[4 + i], 2 * 39 + i);
		}
		mock->writes++;
		return len;
	}

	p[0] = mock->bt ? mock->selected : id;
	if (p[0] == TAT_CAPS_REPORT && len == TAT_CAPS_LEN + mock->bt) {
		mock->probes++;
		if (mock->bad_caps)
			return -EPROTO;
		if (mock->bt && mock->probes == 1)
			return -EIO;
		p[1] = TAT_CAPS_MAGIC;
		p[3] = mock->probes > 1;
		put_unaligned_le16(42, p + 4);
		put_unaligned_le16(42, p + 6);
		put_unaligned_le32(1024, p + 8);
		return len;
	}
	if (p[0] != 0x45 || len != 43 + mock->bt || mock->reads >= 2)
		return -EPROTO;
	put_unaligned_le16(mock->reads ? 0x8003 : 0x4002 + mock->extra_frame, p + 1);
	for (i = 0; i < 40; i++)
		p[3 + i] = mock->reads * 40 + i;
	mock->reads++;
	return len;
}

static void ta_negotiated_io(struct kunit *test, bool bt)
{
	static const struct hid_ll_driver ll = { .raw_request = ta_mock_request };
	struct ta_mock mock = { .test = test, .bt = bt };
	struct apple_ta_device ta = { .bus = bt ? APPLE_TA_BLUETOOTH : APPLE_TA_USB };
	u8 tx[138] = { 0x60 }, rx[44] = { 0x45 };
	unsigned int i;

	ta.hdev = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ta.hdev);
	ta.hdev->ll_driver = &ll;
	hid_set_drvdata(ta.hdev, &mock);
	mutex_init(&ta.io_lock);
	tat_init(&ta);
	KUNIT_EXPECT_TRUE(test, ta.tat_ready);
	KUNIT_EXPECT_EQ(test, mock.probes, 2);
	for (i = 1; i < sizeof(tx); i++)
		tx[i] = i - 1;
	KUNIT_EXPECT_EQ(test, apple_ta_send(&ta, HID_FEATURE_REPORT, tx, sizeof(tx)), 138);
	KUNIT_EXPECT_EQ(test, mock.writes, 4);
	KUNIT_EXPECT_EQ(test, apple_ta_get(&ta, rx, sizeof(rx)), 44);
	KUNIT_EXPECT_EQ(test, mock.reads, 2);
	for (i = 1; i < sizeof(rx); i++)
		KUNIT_EXPECT_EQ(test, rx[i], i - 1);
	/* The last fragment must agree with the advertised frame count. */
	mock.reads = 0;
	mock.extra_frame = true;
	KUNIT_EXPECT_EQ(test, apple_ta_get(&ta, rx, sizeof(rx)), -EPROTO);
	mock.short_write = true;
	KUNIT_EXPECT_EQ(test, apple_ta_send(&ta, HID_FEATURE_REPORT, tx, sizeof(tx)), -EIO);
	if (bt)
		KUNIT_EXPECT_EQ(test, apple_ta_get(&ta, rx, sizeof(rx)), -EIO);

	/* Failed renegotiation must discard the old framing limits. */
	mock.short_write = false;
	mock.bad_caps = true;
	tat_init(&ta);
	KUNIT_EXPECT_FALSE(test, ta.tat_ready);
	KUNIT_EXPECT_EQ(test, mock.probes, 3);
	hid_destroy_device(ta.hdev);
}

static void ta_usb(struct kunit *test)
{
	ta_negotiated_io(test, false);
}

static void ta_bluetooth(struct kunit *test)
{
	ta_negotiated_io(test, true);
}

static void ta_special_driver(struct kunit *test)
{
	const struct hid_device_id *id;
	struct hid_device *hdev;

	hdev = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hdev);
	for (id = apple_ta_devices_id; id->bus; id++) {
		hdev->bus = id->bus;
		hdev->vendor = id->vendor;
		hdev->product = id->product;
		KUNIT_EXPECT_EQ_MSG(test,
				    !!(hid_lookup_quirk(hdev) & HID_QUIRK_HAVE_SPECIAL_DRIVER),
				    IS_ENABLED(CONFIG_HID_APPLE), "USB keyboard %04x", id->product);
	}
	hid_destroy_device(hdev);
}

struct ta_rx_seen {
	unsigned int reports;
	size_t len;
	ktime_t first;
};

static void ta_rx_report(void *ctx, struct apple_ta_device *ta, u8 id,
			 const u8 *data, size_t len, ktime_t first)
{
	struct ta_rx_seen *seen = ctx;

	seen->reports++;
	seen->len = len;
	seen->first = first;
}

/* A report in segments carries the arrival time of its first segment. */
static void ta_report_keeps_first_segment_time(struct kunit *test)
{
	static const struct apple_ta_client_ops ops = { .report = ta_rx_report };
	const struct apple_ta_client_ops *old_ops;
	struct apple_ta_device ta = { .attached = true };
	struct ta_rx_seen seen = { };
	u8 body[4 + TAT_INT_CHUNK_SIZE] = { 0xb6, 0x07 };
	unsigned long flags;
	void *old_ctx;
	ktime_t first;

	ta.rx_buf = kunit_kzalloc(test, TAT_RX_BUF_MAX, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ta.rx_buf);
	spin_lock_init(&ta.rx_lock);
	spin_lock_irqsave(&apple_ta_client_lock, flags);
	old_ops = apple_ta_ops;
	old_ctx = apple_ta_ctx;
	apple_ta_ops = &ops;
	apple_ta_ctx = &seen;
	spin_unlock_irqrestore(&apple_ta_client_lock, flags);

	put_unaligned_le16(0, body + 2);
	tat_process_record(&ta, sizeof(body) + 1, TAT_FRAG_REPORT, body);
	KUNIT_EXPECT_EQ(test, seen.reports, 0);
	KUNIT_EXPECT_TRUE(test, ta.rx_active);
	KUNIT_EXPECT_GT(test, ktime_to_ns(ta.rx_first), 0LL);
	/* Set it back, so that the next segment has another time on any clock. */
	ta.rx_first = ktime_sub_us(ta.rx_first, 1000);
	first = ta.rx_first;

	put_unaligned_le16(0x4000 | 1, body + 2);
	tat_process_record(&ta, 4 + 2 + 1, TAT_FRAG_REPORT, body);
	KUNIT_EXPECT_EQ(test, seen.reports, 1);
	KUNIT_EXPECT_EQ(test, seen.len, TAT_INT_CHUNK_SIZE + 2);
	KUNIT_EXPECT_EQ(test, ktime_to_ns(seen.first), ktime_to_ns(first));

	/* An unfragmented report is its own first frame. */
	tat_process_record(&ta, 1 + 9, 0xb5, body);
	KUNIT_EXPECT_EQ(test, seen.reports, 2);
	KUNIT_EXPECT_GE(test, ktime_to_ns(seen.first), ktime_to_ns(first));

	spin_lock_irqsave(&apple_ta_client_lock, flags);
	apple_ta_ops = old_ops;
	apple_ta_ctx = old_ctx;
	spin_unlock_irqrestore(&apple_ta_client_lock, flags);
}

static struct kunit_case ta_cases[] = {
	KUNIT_CASE(ta_report_keeps_first_segment_time),
	KUNIT_CASE(ta_special_driver),
	KUNIT_CASE(ta_usb),
	KUNIT_CASE(ta_bluetooth),
	{}
};

static struct kunit_suite ta_suite = {
	.name = "apple_sep_ta_transport",
	.test_cases = ta_cases,
};

kunit_test_suite(ta_suite);
