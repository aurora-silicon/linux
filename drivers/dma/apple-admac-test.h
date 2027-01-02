/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The position of a cyclic transfer from the report ring and the residue,
 * at a period's end in particular.
 */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/irq.h>
#include <linux/workqueue.h>

/* 512 frames of 6 channels of S24 in 32 bits, a 64-period buffer */
#define ADMAC_TEST_PERIOD	12288
#define ADMAC_TEST_BUFFER	(64 * ADMAC_TEST_PERIOD)

/* A report ring with @n reports, read slot @rd */
static u32 admac_test_ring(unsigned int rd, unsigned int n)
{
	u32 v = FIELD_PREP(RING_READ_SLOT, rd) | FIELD_PREP(RING_WRITE_SLOT, (rd + n) % 4);

	if (!n)
		v |= RING_EMPTY;
	else if (n == 4)
		v |= RING_FULL;
	return v;
}

static struct admac_tx admac_test_tx(size_t reclaimed, size_t reported)
{
	return (struct admac_tx) {
		.cyclic = true,
		.buf_len = ADMAC_TEST_BUFFER,
		.period_len = ADMAC_TEST_PERIOD,
		.reclaimed_pos = reclaimed,
		.reported_pos = reported,
	};
}

static struct admac_residue_read admac_test_read(u32 ring, u32 residue)
{
	return (struct admac_residue_read) { ring, residue, ring, residue };
}

static void admac_pos_mid_period(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(21 * ADMAC_TEST_PERIOD, 0);
	struct admac_residue_read r = admac_test_read(admac_test_ring(1, 0), 4224);
	size_t pos;

	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, 22 * ADMAC_TEST_PERIOD - 4224);

	/* A report the interrupt has not drained yet, the next period loaded */
	r = admac_test_read(admac_test_ring(3, 1), ADMAC_TEST_PERIOD);
	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, 22 * ADMAC_TEST_PERIOD);
	r = admac_test_read(admac_test_ring(3, 1), 128);
	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, 23 * ADMAC_TEST_PERIOD - 128);
}

/*
 * The J316s underrun: the period's report posted, the next descriptor not
 * loaded yet. The old reading put the transfer a whole period ahead.
 */
static void admac_pos_report_before_load(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(21 * ADMAC_TEST_PERIOD, 22 * ADMAC_TEST_PERIOD - 432);
	struct admac_residue_read r = admac_test_read(admac_test_ring(3, 1), 0);
	size_t pos;

	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, admac_cyclic_pos_at_period_end(&tx, &r), 22 * ADMAC_TEST_PERIOD);
}

/* The period run out, its report not posted: the end of the period, or the last report */
static void admac_pos_residue_out(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(21 * ADMAC_TEST_PERIOD, 22 * ADMAC_TEST_PERIOD - 432);
	struct admac_residue_read r = admac_test_read(admac_test_ring(1, 0), 0);
	size_t pos;

	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
	/* Never behind what was reported, never ahead of the transfer */
	KUNIT_EXPECT_EQ(test, admac_cyclic_pos_at_period_end(&tx, &r),
			22 * ADMAC_TEST_PERIOD - 432);
}

/* The ring moved, or the next descriptor loaded, between the reads */
static void admac_pos_torn_read(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(21 * ADMAC_TEST_PERIOD, 0);
	struct admac_residue_read r;
	size_t pos;

	r = (struct admac_residue_read) { admac_test_ring(1, 0), 128, admac_test_ring(1, 1), 128 };
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
	r = (struct admac_residue_read) { admac_test_ring(1, 1), 0, admac_test_ring(1, 1),
					  ADMAC_TEST_PERIOD };
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
	r = (struct admac_residue_read) { admac_test_ring(1, 0), 128, admac_test_ring(1, 0),
					  ADMAC_TEST_PERIOD };
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
	/* A residue larger than a period is no read of this transfer */
	r = admac_test_read(admac_test_ring(1, 0), ADMAC_TEST_PERIOD + 128);
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos(&tx, &r, &pos));
}

/* Positions run over two buffers, then wrap */
static void admac_pos_wraps(struct kunit *test)
{
	size_t last = 2 * ADMAC_TEST_BUFFER - ADMAC_TEST_PERIOD;
	struct admac_tx tx = admac_test_tx(last, last + 4224);
	struct admac_residue_read r = admac_test_read(admac_test_ring(0, 1), 128);
	size_t pos;

	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, ADMAC_TEST_PERIOD - 128);

	/* At the period's end across the wrap: the report counts */
	r = admac_test_read(admac_test_ring(0, 1), 0);
	KUNIT_EXPECT_EQ(test, admac_cyclic_pos_at_period_end(&tx, &r), 0);
	KUNIT_EXPECT_TRUE(test, admac_cyclic_pos_after(&tx, last + 4224, 0));
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos_after(&tx, 0, last + 4224));
	KUNIT_EXPECT_FALSE(test, admac_cyclic_pos_after(&tx, 0, 0));
}

/* A read of a display ADMAC whose report ring holds @n reports */
static struct admac_residue_read admac_test_display_read(unsigned int n)
{
	u32 ring = FIELD_PREP(DISPLAY_RING_WRITE_SLOT, n);

	return (struct admac_residue_read) { ring, 0, ring, 0, true };
}

/*
 * A display ADMAC's report comes a FIFO's worth after the next descriptor
 * loaded: the reads in between are a period behind and must not step back.
 */
static void admac_pos_display_report_lag(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(0, 0);
	struct admac_residue_read r = admac_test_display_read(0);

	tx.nperiods_outstanding = 3;
	tx.submitted_pos = 3 * ADMAC_TEST_PERIOD;

	/* Fetching the first period, no report yet */
	tx.reported_pos = ADMAC_TEST_PERIOD - 512;
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, ADMAC_TEST_PERIOD - 256),
			ADMAC_TEST_PERIOD - 256);

	/* The second descriptor loaded, the first period's report pending */
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, 0), ADMAC_TEST_PERIOD);
	tx.reported_pos = ADMAC_TEST_PERIOD;
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, 256), ADMAC_TEST_PERIOD + 256);

	/* The report in: the read is right as it is */
	r = admac_test_display_read(1);
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, ADMAC_TEST_PERIOD + 512),
			ADMAC_TEST_PERIOD + 512);

	/* Never into a period not submitted: hold the last position */
	r = admac_test_display_read(2);
	tx.reported_pos = 3 * ADMAC_TEST_PERIOD - 128;
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, 2 * ADMAC_TEST_PERIOD + 64),
			3 * ADMAC_TEST_PERIOD - 128);

	/* Across the wrap of the position space */
	tx.reclaimed_pos = 2 * ADMAC_TEST_BUFFER - ADMAC_TEST_PERIOD;
	tx.nperiods_outstanding = 2;
	tx.submitted_pos = ADMAC_TEST_PERIOD;
	tx.reported_pos = 2 * ADMAC_TEST_BUFFER - 256;
	r = admac_test_display_read(0);
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, 2 * ADMAC_TEST_BUFFER -
					       ADMAC_TEST_PERIOD + 128), 128);
}

/*
 * A two-period buffer with four descriptors in flight: submitted_pos has
 * come round to the buffer start, yet the next period is submitted.
 */
static void admac_pos_display_short_buffer(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(0, ADMAC_TEST_PERIOD - 256);
	struct admac_residue_read r = admac_test_display_read(0);

	tx.buf_len = 2 * ADMAC_TEST_PERIOD;
	tx.nperiods_outstanding = 4;
	tx.submitted_pos = 0;

	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, 128), ADMAC_TEST_PERIOD + 128);

	/* With the first report drained, the third period is the next */
	tx.reclaimed_pos = ADMAC_TEST_PERIOD;
	tx.reported_pos = 2 * ADMAC_TEST_PERIOD - 256;
	KUNIT_EXPECT_EQ(test, admac_display_pos(&tx, &r, ADMAC_TEST_PERIOD + 128),
			2 * ADMAC_TEST_PERIOD + 128);
}

static void admac_display_residue_granularity(struct kunit *test)
{
	struct admac_data ad = {};

	KUNIT_EXPECT_EQ(test, admac_residue_granularity(&ad),
			DMA_RESIDUE_GRANULARITY_BURST);
	ad.display = true;
	KUNIT_EXPECT_EQ(test, admac_residue_granularity(&ad),
			DMA_RESIDUE_GRANULARITY_SEGMENT);
}

static struct kunit_case admac_pos_cases[] = {
	KUNIT_CASE(admac_pos_mid_period),
	KUNIT_CASE(admac_pos_display_report_lag),
	KUNIT_CASE(admac_pos_display_short_buffer),
	KUNIT_CASE(admac_display_residue_granularity),
	KUNIT_CASE(admac_pos_report_before_load),
	KUNIT_CASE(admac_pos_residue_out),
	KUNIT_CASE(admac_pos_torn_read),
	KUNIT_CASE(admac_pos_wraps),
	{}
};

static struct kunit_suite admac_pos_suite = {
	.name = "apple-admac-position",
	.test_cases = admac_pos_cases,
};

kunit_test_suite(admac_pos_suite);

/*
 * Paused or parked capture realignment (admac_cyclic_realign() and
 * admac_resume_lost_tx_locked()) uses a u32 frame size passed in the
 * peripheral config (for example by AOP audio and MCA capture). Clients that
 * omit peripheral_config, and all playback channels, resume where they stopped.
 */
static void admac_realign_needs_a_frame_size(struct kunit *test)
{
	struct dma_slave_config config = {};
	u32 frame = 16;
	u64 wrong = 16;

	/* A client that leaves peripheral_config unset gets no realignment */
	config.direction = DMA_DEV_TO_MEM;
	config.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	config.src_port_window_size = 4;
	KUNIT_EXPECT_EQ(test, admac_config_realign_bytes(&config), 0);

	config.peripheral_config = &wrong;
	config.peripheral_size = sizeof(wrong);
	KUNIT_EXPECT_EQ(test, admac_config_realign_bytes(&config), 0);

	config.peripheral_config = &frame;
	config.peripheral_size = sizeof(frame);
	KUNIT_EXPECT_EQ(test, admac_config_realign_bytes(&config), 16);
}

static void admac_realign_only_a_configured_capture(struct kunit *test)
{
	struct admac_tx tx = admac_test_tx(0, 0);
	struct admac_chan adchan = { .current_tx = &tx };

	/* Playback (even channels): never, frame size or not */
	adchan.no = 0;
	KUNIT_EXPECT_FALSE(test, admac_resume_realigns(&adchan));
	adchan.realign_bytes = 16;
	KUNIT_EXPECT_FALSE(test, admac_resume_realigns(&adchan));

	/* Capture (odd channels): only with a frame size and a transfer */
	adchan.no = 1;
	adchan.realign_bytes = 0;
	KUNIT_EXPECT_FALSE(test, admac_resume_realigns(&adchan));
	adchan.realign_bytes = 16;
	KUNIT_EXPECT_TRUE(test, admac_resume_realigns(&adchan));
	adchan.current_tx = NULL;
	KUNIT_EXPECT_FALSE(test, admac_resume_realigns(&adchan));
}

/*
 * The client's peripheral config is only valid while it configures the
 * channel: a restore after a system sleep keeps the frame size taken then and
 * does not read the client's memory again.
 */
static void admac_restore_keeps_the_frame_size(struct kunit *test)
{
	struct dma_slave_config config = {};
	struct admac_chan *adchan;
	struct admac_data *ad;
	void *regs;
	u32 *frame;

	/* A capture channel (1) of a two-channel controller, its registers plain memory */
	ad = kunit_kzalloc(test, struct_size(ad, channels, 2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ad);
	ad->nchannels = 2;
	regs = kunit_kzalloc(test, REG_CHAN_BASE(ad, 2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	ad->base = (void __iomem *)regs;
	adchan = &ad->channels[1];
	adchan->no = 1;
	adchan->host = ad;

	frame = kunit_kzalloc(test, sizeof(*frame), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, frame);
	*frame = 16;

	config.direction = DMA_DEV_TO_MEM;
	config.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	config.src_port_window_size = 4;
	config.peripheral_config = frame;
	config.peripheral_size = sizeof(*frame);
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &config), 0);
	KUNIT_EXPECT_EQ(test, adchan->realign_bytes, 16);
	KUNIT_EXPECT_TRUE(test, adchan->cfg_valid);
	KUNIT_EXPECT_NULL(test, adchan->cfg.peripheral_config);
	KUNIT_EXPECT_EQ(test, adchan->cfg.peripheral_size, 0);

	/* The client's memory is reused, the channel's registers are lost */
	memset(frame, 0xa5, sizeof(*frame));
	writel_relaxed(0, ad->base + REG_BUS_WIDTH(ad, adchan->no));
	adchan->lost = true;
	admac_restore_chan(adchan);

	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, adchan->realign_bytes, 16);
	KUNIT_EXPECT_NULL(test, adchan->cfg.peripheral_config);
	/* The rest of the configuration is programmed again */
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_BUS_WIDTH(ad, adchan->no)),
			BUS_WIDTH_32BIT | BUS_WIDTH_FRAME_4_WORDS);
}

static struct kunit_case admac_realign_cases[] = {
	KUNIT_CASE(admac_realign_needs_a_frame_size),
	KUNIT_CASE(admac_realign_only_a_configured_capture),
	KUNIT_CASE(admac_restore_keeps_the_frame_size),
	{}
};

static struct kunit_suite admac_realign_suite = {
	.name = "apple-admac-realign",
	.test_cases = admac_realign_cases,
};

kunit_test_suite(admac_realign_suite);

static struct admac_data *admac_test_sram_alloc(struct kunit *test,
						bool t8152_layout,
						bool split_channels,
						u32 tx_size_reg,
						u32 rx_size_reg)
{
	struct admac_data *ad;
	void *regs;

	ad = kunit_kzalloc(test, sizeof(*ad), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ad);
	mutex_init(&ad->cache_alloc_lock);
	ad->t8152_layout = t8152_layout;
	ad->split_channels = split_channels;

	regs = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	ad->base = (void __iomem *)regs;
	writel_relaxed(tx_size_reg, ad->base + REG_TX_SRAM_SIZE);
	writel_relaxed(rx_size_reg, ad->base + REG_RX_SRAM_SIZE);

	return ad;
}

/*
 * T8152 uses 1 KiB blocks starting at 0x1000, yielding up to 59 blocks in
 * the 16-bit size field (exceeding a 32-bit allocation bitmask) and places
 * channel-count metadata in bits 31:24 of REG_{TX,RX}_SRAM_SIZE.
 */
static void admac_sram_t8152_over_32_blocks(struct kunit *test)
{
	struct admac_data *ad = admac_test_sram_alloc(test, true, false,
						      0x2000fc00, 0x2000fc00);
	u32 carveouts[59];
	u32 extra = 0;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(carveouts); i++) {
		u32 expected_base = T8152_SRAM_BASE + i * T8152_SRAM_BLOCK;
		u32 base, size;

		KUNIT_ASSERT_EQ(test,
				admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV,
							  &carveouts[i]), 0);
		base = FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, carveouts[i]);
		size = FIELD_GET(CHAN_SRAM_CARVEOUT_SIZE, carveouts[i]);
		KUNIT_EXPECT_EQ(test, ad->txcache.size, 0xfc00U);
		KUNIT_EXPECT_EQ(test, base, expected_base);
		KUNIT_EXPECT_EQ(test, size, T8152_SRAM_BLOCK);
	}

	KUNIT_EXPECT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &extra),
			-EBUSY);

	/* Free and re-allocate blocks >= 32 without overlap */
	admac_free_sram_carveout(ad, DMA_MEM_TO_DEV, carveouts[32]);
	admac_free_sram_carveout(ad, DMA_MEM_TO_DEV, carveouts[58]);

	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &extra), 0);
	KUNIT_EXPECT_EQ(test, extra, carveouts[32]);

	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &extra), 0);
	KUNIT_EXPECT_EQ(test, extra, carveouts[58]);

	KUNIT_EXPECT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &extra),
			-EBUSY);

	/* RX pool remains independent while TX is full */
	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_DEV_TO_MEM, &extra), 0);
	KUNIT_EXPECT_EQ(test, (u32)FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, extra),
			T8152_SRAM_BASE);
}

/*
 * Legacy SRAM_CARVEOUT base is 16 bits, so usable SRAM cannot exceed 64 KiB
 * (32 blocks of 2 KiB) even if the size register reports a larger value.
 */
static void admac_sram_clamp_over_64k(struct kunit *test)
{
	struct admac_data *ad = admac_test_sram_alloc(test, false, false,
						      0x20000, 0x20000);
	u32 carveout = 0;
	unsigned int i;

	for (i = 0; i < 32; i++) {
		u32 base, size;

		KUNIT_ASSERT_EQ(test,
				admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV,
							  &carveout), 0);
		base = FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, carveout);
		size = FIELD_GET(CHAN_SRAM_CARVEOUT_SIZE, carveout);
		KUNIT_EXPECT_EQ(test, base, i * SRAM_BLOCK);
		KUNIT_EXPECT_EQ(test, size, SRAM_BLOCK);
	}

	KUNIT_EXPECT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &carveout),
			-EBUSY);
}

/*
 * Freeing an out-of-range, unaligned, trailing-tail, or reserved carveout base
 * must be rejected without disturbing allocated blocks.
 */
static void admac_sram_free_rejects_invalid(struct kunit *test)
{
	struct admac_data *ad = admac_test_sram_alloc(test, true, false,
						      0x2000ffff, 0x2000ffff);
	struct admac_data *split = admac_test_sram_alloc(test, false, true,
							 0x00108000, 0x00108000);
	u32 c0 = 0, c1 = 0, c2 = 0, base;

	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &c0), 0);
	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &c1), 0);

	/* Below T8152_SRAM_BASE */
	admac_free_sram_carveout(ad, DMA_MEM_TO_DEV,
				 FIELD_PREP(CHAN_SRAM_CARVEOUT_BASE, 0x0800));
	/* Unaligned address inside block 0 must not clear block 0 */
	admac_free_sram_carveout(ad, DMA_MEM_TO_DEV,
				 FIELD_PREP(CHAN_SRAM_CARVEOUT_BASE,
					    T8152_SRAM_BASE + 0x200));
	/* Trailing partial tail (< sram->size 0xffff, but >= nblocks) */
	admac_free_sram_carveout(ad, DMA_MEM_TO_DEV,
				 FIELD_PREP(CHAN_SRAM_CARVEOUT_BASE, 0xfc00));

	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(ad, DMA_MEM_TO_DEV, &c2), 0);
	base = FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, c2);
	KUNIT_EXPECT_EQ(test, base, T8152_SRAM_BASE + 2 * T8152_SRAM_BLOCK);

	/* split_channels reserves block 0 and masks upper metadata */
	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(split, DMA_MEM_TO_DEV, &c0), 0);
	KUNIT_EXPECT_EQ(test, split->txcache.size, 0x8000U);
	base = FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, c0);
	KUNIT_EXPECT_EQ(test, base, SRAM_BLOCK);

	admac_free_sram_carveout(split, DMA_MEM_TO_DEV,
				 FIELD_PREP(CHAN_SRAM_CARVEOUT_BASE, 0));
	KUNIT_ASSERT_EQ(test, admac_alloc_sram_carveout(split, DMA_MEM_TO_DEV, &c1), 0);
	base = FIELD_GET(CHAN_SRAM_CARVEOUT_BASE, c1);
	KUNIT_EXPECT_EQ(test, base, 2 * SRAM_BLOCK);
}

static struct kunit_case admac_sram_cases[] = {
	KUNIT_CASE(admac_sram_t8152_over_32_blocks),
	KUNIT_CASE(admac_sram_clamp_over_64k),
	KUNIT_CASE(admac_sram_free_rejects_invalid),
	{}
};

static struct kunit_suite admac_sram_suite = {
	.name = "apple-admac-sram",
	.test_cases = admac_sram_cases,
};

kunit_test_suite(admac_sram_suite);

static void admac_test_tasklet_cb(struct tasklet_struct *t)
{
	struct admac_chan *adchan = from_tasklet(adchan, t, tasklet);

	WRITE_ONCE(adchan->nperiod_acks, READ_ONCE(adchan->nperiod_acks) + 1);
}

static void admac_test_kill_tasklets_action(void *data)
{
	struct admac_data *ad = data;

	admac_kill_tasklets(ad);
}

/*
 * admac_kill_tasklets() drains scheduled channel tasklets across all channels
 * before teardown returns, leaving TASKLET_STATE_SCHED and TASKLET_STATE_RUN
 * cleared so no callback can run after ad is freed.
 */
static void admac_teardown_kills_scheduled_tasklets(struct kunit *test)
{
	struct admac_data *ad;
	int i;

	ad = kunit_kzalloc(test, struct_size(ad, channels, 4), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ad);
	ad->nchannels = 4;

	for (i = 0; i < ad->nchannels; i++) {
		ad->channels[i].host = ad;
		ad->channels[i].no = i;
		tasklet_setup(&ad->channels[i].tasklet, admac_test_tasklet_cb);
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	/* Mix of scheduled (0, 3) and idle (1, 2) channels */
	tasklet_schedule(&ad->channels[0].tasklet);
	tasklet_schedule(&ad->channels[3].tasklet);
	admac_kill_tasklets(ad);

	for (i = 0; i < ad->nchannels; i++) {
		int expected = (i == 0 || i == 3) ? 1 : 0;

		KUNIT_EXPECT_FALSE(test, test_bit(TASKLET_STATE_SCHED,
						  &ad->channels[i].tasklet.state));
		KUNIT_EXPECT_FALSE(test, test_bit(TASKLET_STATE_RUN,
						  &ad->channels[i].tasklet.state));
		KUNIT_EXPECT_EQ(test, READ_ONCE(ad->channels[i].nperiod_acks), expected);
	}

	/* All channels scheduled and drained before teardown returns */
	for (i = 0; i < ad->nchannels; i++) {
		WRITE_ONCE(ad->channels[i].nperiod_acks, 0);
		tasklet_schedule(&ad->channels[i].tasklet);
	}
	admac_kill_tasklets(ad);

	for (i = 0; i < ad->nchannels; i++) {
		KUNIT_EXPECT_FALSE(test, test_bit(TASKLET_STATE_SCHED,
						  &ad->channels[i].tasklet.state));
		KUNIT_EXPECT_FALSE(test, test_bit(TASKLET_STATE_RUN,
						  &ad->channels[i].tasklet.state));
		KUNIT_EXPECT_EQ(test, READ_ONCE(ad->channels[i].nperiod_acks), 1);
	}

	/* No callback fires after teardown */
	cond_resched();
	for (i = 0; i < ad->nchannels; i++)
		KUNIT_EXPECT_EQ(test, READ_ONCE(ad->channels[i].nperiod_acks), 1);
}

static struct kunit_case admac_teardown_cases[] = {
	KUNIT_CASE(admac_teardown_kills_scheduled_tasklets),
	{}
};

static struct kunit_suite admac_teardown_suite = {
	.name = "apple-admac-teardown",
	.test_cases = admac_teardown_cases,
};

kunit_test_suite(admac_teardown_suite);

struct admac_test_desc_rec {
	dma_addr_t addr;
	size_t len;
};

struct admac_test_desc_log {
	struct admac_test_desc_rec entries[8];
	unsigned int count;
};

static struct admac_test_desc_log *admac_test_active_log;

static void admac_test_write_hw_desc_stub(struct admac_data *ad, int channo,
					  dma_addr_t addr, size_t len)
{
	struct admac_test_desc_log *log = admac_test_active_log;

	if (log && log->count < ARRAY_SIZE(log->entries)) {
		log->entries[log->count].addr = addr;
		log->entries[log->count].len = len;
		log->count++;
	}
	if (log && log->count >= 4)
		writel_relaxed(RING_FULL, ad->base + REG_DESC_RING(ad, channo));
}

static struct admac_data *admac_test_sleep_alloc(struct kunit *test,
						 struct device *dev)
{
	struct admac_data *ad;
	void *regs;
	int i;

	ad = kunit_kzalloc(test, struct_size(ad, channels, 2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ad);
	ad->nchannels = 2;
	ad->dev = dev;
	mutex_init(&ad->cache_alloc_lock);

	regs = kunit_kzalloc(test, REG_CHAN_BASE(ad, 2) + 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	ad->base = (void __iomem *)regs;

	for (i = 0; i < ad->nchannels; i++) {
		ad->channels[i].host = ad;
		ad->channels[i].no = i;
		ad->channels[i].chan.device = &ad->dma;
		spin_lock_init(&ad->channels[i].lock);
		INIT_LIST_HEAD(&ad->channels[i].submitted);
		INIT_LIST_HEAD(&ad->channels[i].issued);
		INIT_LIST_HEAD(&ad->channels[i].to_free);
	}
	dev_set_drvdata(dev, ad);
	return ad;
}

static void admac_test_disable_rpm(void *dev)
{
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
}

/*
 * A controller the AOP firmware powers is runtime suspended, so its interrupt
 * is off, once its last channel is released. One in a power domain of ours
 * keeps the autosuspend delay.
 */
static void admac_release_suspends_firmware_powered(struct kunit *test)
{
	struct dev_pm_domain dummy_pd = {};
	struct admac_data *ad;
	struct device *dev;

	dev = kunit_device_register(test, "admac-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	pm_runtime_set_autosuspend_delay(dev, 60 * MSEC_PER_SEC);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	for (int i = 0; i < ad->nchannels; i++) {
		tasklet_setup(&ad->channels[i].tasklet, admac_test_tasklet_cb);
		KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(dev), 0);
	}

	admac_free_chan_resources(&ad->channels[0].chan);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(dev));
	admac_free_chan_resources(&ad->channels[1].chan);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(dev), 0);
	dev->pm_domain = &dummy_pd;
	admac_free_chan_resources(&ad->channels[0].chan);
	dev->pm_domain = NULL;
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(dev));
}

static void admac_resume_early_marks_lost_with_pm_domain(struct kunit *test)
{
	struct dev_pm_domain dummy_pd = {};
	struct device dev = {};
	struct admac_data *ad;

	ad = admac_test_sleep_alloc(test, &dev);

	/* Controller without pm_domain (e.g. aop_admac) keeps state on s2idle/thaw. */
	ad->ctl_programmed = true;
	ad->channels[0].lost = false;
	ad->channels[1].lost = false;
	KUNIT_EXPECT_EQ(test, admac_resume_early(&dev), 0);
	KUNIT_EXPECT_TRUE(test, ad->ctl_programmed);
	KUNIT_EXPECT_FALSE(test, ad->channels[0].lost);
	KUNIT_EXPECT_FALSE(test, ad->channels[1].lost);

	/* Controller with pm_domain (e.g. ps_sio_adma) loses registers at noirq. */
	dev.pm_domain = &dummy_pd;
	KUNIT_EXPECT_EQ(test, admac_resume_early(&dev), 0);
	KUNIT_EXPECT_FALSE(test, ad->ctl_programmed);
	KUNIT_EXPECT_TRUE(test, ad->channels[0].lost);
	KUNIT_EXPECT_TRUE(test, ad->channels[1].lost);

#ifdef CONFIG_HIBERNATION
	ad->ctl_programmed = true;
	ad->channels[0].lost = false;
	ad->channels[1].lost = false;
	dev.pm_domain = NULL;
	KUNIT_EXPECT_EQ(test, admac_restore_early(&dev), 0);
	KUNIT_EXPECT_TRUE(test, ad->ctl_programmed);
	KUNIT_EXPECT_FALSE(test, ad->channels[0].lost);

	dev.pm_domain = &dummy_pd;
	KUNIT_EXPECT_EQ(test, admac_restore_early(&dev), 0);
	KUNIT_EXPECT_FALSE(test, ad->ctl_programmed);
	KUNIT_EXPECT_TRUE(test, ad->channels[0].lost);
	KUNIT_EXPECT_TRUE(test, ad->channels[1].lost);
#endif
}

static void admac_pause_captures_reported_pos(struct kunit *test)
{
	struct device dev = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;

	ad = admac_test_sleep_alloc(test, &dev);
	adchan = &ad->channels[0];
	tx = admac_test_tx(0, 0);
	tx.buf_addr = 0x10000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	adchan->current_tx = &tx;

	/* 1 completed report pending + 1024 bytes consumed in period 1. */
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_REPORT_RING(ad, 0));
	writel_relaxed(ADMAC_TEST_PERIOD - 1024, ad->base + REG_RESIDUE(ad, 0));

	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_TX_STOP), BIT(0));
	KUNIT_EXPECT_EQ(test, tx.reported_pos, ADMAC_TEST_PERIOD + 1024);

	/* Pausing an already-lost channel preserves reported_pos without reading zeros. */
	writel_relaxed(0, ad->base + REG_REPORT_RING(ad, 0));
	writel_relaxed(0, ad->base + REG_RESIDUE(ad, 0));
	adchan->lost = true;
	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, ADMAC_TEST_PERIOD + 1024);
}

static void admac_resume_lost_preserves_hw_ptr_playback(struct kunit *test)
{
	struct admac_test_desc_log log = {};
	struct dma_slave_config cfg = {};
	struct device dev = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;
	struct admac_residue_read r;
	size_t pos;

	ad = admac_test_sleep_alloc(test, &dev);
	adchan = &ad->channels[0];
	adchan->carveout = 0x00400000;

	cfg.direction = DMA_MEM_TO_DEV;
	cfg.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES;
	cfg.dst_port_window_size = 4;
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);

	tx = admac_test_tx(0, ADMAC_TEST_PERIOD + 1024);
	tx.buf_addr = 0x20000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	adchan->current_tx = &tx;
	adchan->lost = true;
	writel_relaxed(0, ad->base + REG_BUS_WIDTH(ad, 0));
	writel_relaxed(0, ad->base + REG_CHAN_SRAM_CARVEOUT(ad, 0));

	admac_test_active_log = &log;
	kunit_activate_static_stub(test, admac_write_hw_desc,
				   admac_test_write_hw_desc_stub);

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	admac_test_active_log = NULL;

	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_SRAM_CARVEOUT(ad, 0)),
			adchan->carveout);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_BUS_WIDTH(ad, 0)),
			BUS_WIDTH_32BIT | BUS_WIDTH_FRAME_4_WORDS);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, ADMAC_TEST_PERIOD + 1024);

	KUNIT_ASSERT_EQ(test, log.count, 4);
	KUNIT_EXPECT_EQ(test, log.entries[0].addr,
			tx.buf_addr + ADMAC_TEST_PERIOD + 1024);
	KUNIT_EXPECT_EQ(test, log.entries[0].len, ADMAC_TEST_PERIOD - 1024);
	KUNIT_EXPECT_EQ(test, log.entries[1].addr,
			tx.buf_addr + 2 * ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, log.entries[1].len, ADMAC_TEST_PERIOD);

	/* Immediate residue read after resume must match reported_pos (no hw_ptr step back). */
	r = admac_test_read(admac_test_ring(0, 0), ADMAC_TEST_PERIOD - 1024);
	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, ADMAC_TEST_PERIOD + 1024);

	/* 256 bytes later, position advances smoothly. */
	r = admac_test_read(admac_test_ring(0, 0), ADMAC_TEST_PERIOD - 1280);
	KUNIT_ASSERT_TRUE(test, admac_cyclic_pos(&tx, &r, &pos));
	KUNIT_EXPECT_EQ(test, pos, ADMAC_TEST_PERIOD + 1280);
}

static void admac_resume_lost_realigns_capture_and_wraps(struct kunit *test)
{
	struct admac_test_desc_log log = {};
	struct device dev = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;

	ad = admac_test_sleep_alloc(test, &dev);
	adchan = &ad->channels[1];
	adchan->realign_bytes = 16;

	admac_test_active_log = &log;
	kunit_activate_static_stub(test, admac_write_hw_desc,
				   admac_test_write_hw_desc_stub);

	/* Case 1: unaligned mid-period capture rounds up to frame boundary. */
	tx = admac_test_tx(0, ADMAC_TEST_PERIOD + 20);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	adchan->current_tx = &tx;
	adchan->lost = true;
	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_ASSERT_GE(test, log.count, 2U);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, ADMAC_TEST_PERIOD + 32);
	KUNIT_EXPECT_EQ(test, log.entries[0].addr,
			tx.buf_addr + ADMAC_TEST_PERIOD + 32);
	KUNIT_EXPECT_EQ(test, log.entries[0].len, ADMAC_TEST_PERIOD - 32);

	/* Case 2: near end of 2*buf_len wraps cleanly to period 0, offset 0. */
	memset(&log, 0, sizeof(log));
	writel_relaxed(0, ad->base + REG_DESC_RING(ad, 1));
	tx = admac_test_tx(2 * ADMAC_TEST_BUFFER - ADMAC_TEST_PERIOD,
			   2 * ADMAC_TEST_BUFFER - 12);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	adchan->current_tx = &tx;
	adchan->lost = true;
	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	admac_test_active_log = NULL;

	KUNIT_ASSERT_GE(test, log.count, 2U);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 0);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, 0);
	KUNIT_EXPECT_EQ(test, log.entries[0].addr, tx.buf_addr);
	KUNIT_EXPECT_EQ(test, log.entries[0].len, ADMAC_TEST_PERIOD);
}

static void admac_tx_status_while_lost_uses_reported_pos(struct kunit *test)
{
	struct dma_tx_state state = {};
	struct device dev = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;
	dma_cookie_t cookie = 7;

	ad = admac_test_sleep_alloc(test, &dev);
	adchan = &ad->channels[0];
	adchan->chan.cookie = cookie;
	adchan->chan.completed_cookie = cookie - 1;

	tx = admac_test_tx(0, 2 * ADMAC_TEST_PERIOD + 512);
	tx.tx.cookie = cookie;
	adchan->current_tx = &tx;
	adchan->lost = true;

	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &state),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, state.residue,
			ADMAC_TEST_BUFFER - (2 * ADMAC_TEST_PERIOD + 512));
}

static void admac_irq_masks_status_and_skips_desc_done_on_err(struct kunit *test)
{
	struct admac_test_desc_log log = {};
	struct device dev = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;

	ad = admac_test_sleep_alloc(test, &dev);
	adchan = &ad->channels[0];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	/*
	 * Masked STATUS_ERR latched in INTSTATUS must be ignored on the
	 * non-display path so subsequent STATUS_DESC_DONE completions succeed.
	 */
	tx = admac_test_tx(0, 0);
	tx.buf_addr = 0x10000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_REPORT_RING(ad, 0));
	writel_relaxed(STATUS_ERR | STATUS_DESC_DONE,
		       ad->base + REG_CHAN_INTSTATUS(ad, 0, ad->irq_index));
	writel_relaxed(STATUS_DESC_DONE,
		       ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index));

	admac_test_active_log = &log;
	kunit_activate_static_stub(test, admac_write_hw_desc,
				   admac_test_write_hw_desc_stub);

	admac_handle_chan_int(ad, 0);
	admac_test_active_log = NULL;
	tasklet_kill(&adchan->tasklet);

	KUNIT_EXPECT_FALSE(test, tx.error);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_TX_STOP), 0U);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 4 * ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, log.count, 4U);

	/*
	 * Concurrent unmasked STATUS_ERR | STATUS_DESC_DONE handles the error,
	 * acknowledges STATUS_DESC_DONE, and does not run desc_done accounting.
	 */
	tx = admac_test_tx(0, 0);
	tx.buf_addr = 0x10000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(RING_ERR, ad->base + REG_DESC_RING(ad, 0));
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_REPORT_RING(ad, 0));
	writel_relaxed(STATUS_ERR | STATUS_DESC_DONE,
		       ad->base + REG_CHAN_INTSTATUS(ad, 0, ad->irq_index));
	writel_relaxed(STATUS_ERR | STATUS_DESC_DONE,
		       ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index));
	writel_relaxed(0, ad->base + REG_TX_STOP);

	admac_handle_chan_int(ad, 0);

	KUNIT_EXPECT_TRUE(test, tx.error);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_TX_STOP), BIT(0));
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTSTATUS(ad, 0, ad->irq_index)),
			STATUS_DESC_DONE);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 0U);
	KUNIT_EXPECT_EQ(test, tx.nperiods_outstanding, 4U);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);
	KUNIT_EXPECT_FALSE(test, test_bit(TASKLET_STATE_SCHED, &adchan->tasklet.state));
}

static void admac_carveout_fail_pm_put_and_mark_busy(struct kunit *test)
{
	struct dev_pm_domain dummy_pd = {};
	struct admac_data *ad;
	struct device *dev;

	dev = kunit_device_register(test, "admac-carveout-pm-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	pm_runtime_set_autosuspend_delay(dev, 60 * MSEC_PER_SEC);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	/* Zero SRAM size forces admac_alloc_sram_carveout() to fail with -EBUSY. */
	writel_relaxed(0, ad->base + REG_TX_SRAM_SIZE);

	/* Firmware-powered controller (!pm_domain) suspends synchronously on error. */
	KUNIT_EXPECT_EQ(test, admac_alloc_chan_resources(&ad->channels[0].chan), -EBUSY);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* pm_domain controller marks last_busy and uses autosuspend on error. */
	dev->pm_domain = &dummy_pd;
#ifdef CONFIG_PM
	WRITE_ONCE(dev->power.last_busy, 0);
#endif
	KUNIT_EXPECT_EQ(test, admac_alloc_chan_resources(&ad->channels[0].chan), -EBUSY);
	KUNIT_EXPECT_TRUE(test, pm_runtime_active(dev));
#ifdef CONFIG_PM
	KUNIT_EXPECT_NE(test, READ_ONCE(dev->power.last_busy), 0ULL);
#endif
	dev->pm_domain = NULL;
}

static void admac_free_chan_clears_stale_state(struct kunit *test)
{
	struct dma_slave_config cfg = {
		.direction = DMA_MEM_TO_DEV,
		.dst_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.dst_port_window_size = 4,
	};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;

	dev = kunit_device_register(test, "admac-free-state-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_TX_SRAM_SIZE);
	adchan = &ad->channels[0];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);
	adchan->realign_bytes = 16;
	adchan->lost = true;
	adchan->reported = true;
	adchan->nperiod_acks = 3;
	adchan->seq = 7;
	adchan->desc_id = 9;

	admac_free_chan_resources(&adchan->chan);

	KUNIT_EXPECT_FALSE(test, adchan->cfg_valid);
	KUNIT_EXPECT_EQ(test, adchan->cfg.dst_addr_width, DMA_SLAVE_BUSWIDTH_UNDEFINED);
	KUNIT_EXPECT_EQ(test, adchan->carveout, 0U);
	KUNIT_EXPECT_EQ(test, adchan->realign_bytes, 0U);
	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_FALSE(test, adchan->reported);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);
	KUNIT_EXPECT_EQ(test, adchan->seq, 0);
	KUNIT_EXPECT_EQ(test, adchan->desc_id, 0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

static void admac_resume_idle_chan_does_not_start(struct kunit *test)
{
	struct device dev = {};
	struct admac_data *ad;

	ad = admac_test_sleep_alloc(test, &dev);
	ad->channels[0].current_tx = NULL;
	ad->channels[0].lost = false;
	ad->channels[1].current_tx = NULL;
	ad->channels[1].lost = true;

	KUNIT_EXPECT_EQ(test, admac_resume(&ad->channels[0].chan), 0);
	KUNIT_EXPECT_EQ(test, admac_resume(&ad->channels[1].chan), 0);

	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_TX_START), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 0, 0)), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTSTATUS(ad, 0, 0)), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTSTATUS(ad, 1, 0)), 0U);
}

static void admac_select_irq_preserves_probe_defer(struct kunit *test)
{
	static const int j313_admac_defer[IRQ_NOUTPUTS] = {
		-ENXIO, -EPROBE_DEFER, -ENXIO, -ENXIO,
	};
	static const int j313_aop_defer[IRQ_NOUTPUTS] = {
		-ENXIO, -ENXIO, -EPROBE_DEFER, -ENXIO,
	};
	static const int valid_after_defer[IRQ_NOUTPUTS] = {
		-EPROBE_DEFER, 42, -ENXIO, -ENXIO,
	};
	static const int j313_aop_valid[IRQ_NOUTPUTS] = {
		-ENXIO, -ENXIO, 77, -ENXIO,
	};
	static const int all_missing[IRQ_NOUTPUTS] = {
		-ENXIO, -ENXIO, -ENXIO, -ENXIO,
	};
	static const int hard_err_before_missing[IRQ_NOUTPUTS] = {
		-EINVAL, -ENXIO, -ENXIO, -ENXIO,
	};
	int idx = -1;

	KUNIT_EXPECT_EQ(test, admac_select_irq_from(j313_admac_defer, &idx), -EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, admac_select_irq_from(j313_aop_defer, &idx), -EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, admac_select_irq_from(all_missing, &idx), -ENXIO);
	KUNIT_EXPECT_EQ(test, admac_select_irq_from(hard_err_before_missing, &idx), -EINVAL);

	KUNIT_EXPECT_EQ(test, admac_select_irq_from(valid_after_defer, &idx), 42);
	KUNIT_EXPECT_EQ(test, idx, 1);

	KUNIT_EXPECT_EQ(test, admac_select_irq_from(j313_aop_valid, &idx), 77);
	KUNIT_EXPECT_EQ(test, idx, 2);
}

static void admac_park_unpark_preserves_hw_ptr_and_rpm(struct kunit *test)
{
	u32 frame_bytes = 8;
	struct dma_slave_config cfg = {
		.direction = DMA_DEV_TO_MEM,
		.src_addr_width = DMA_SLAVE_BUSWIDTH_2_BYTES,
		.src_port_window_size = 4,
		.peripheral_config = &frame_bytes,
		.peripheral_size = sizeof(frame_bytes),
	};
	struct dma_slave_config bad_cfg = {
		.direction = DMA_DEV_TO_MEM,
		.src_addr_width = DMA_SLAVE_BUSWIDTH_8_BYTES,
	};
	struct admac_test_desc_log log = {};
	struct dma_async_tx_descriptor *desc;
	struct dma_tx_state txstate = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;
	dma_cookie_t cookie;

	dev = kunit_device_register(test, "admac-park-unpark-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->dma.device_issue_pending = admac_issue_pending;
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_RX_SRAM_SIZE);
	adchan = &ad->channels[1];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);
	KUNIT_ASSERT_FALSE(test, pm_runtime_suspended(dev));
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);
	KUNIT_EXPECT_EQ(test, adchan->realign_bytes, 8U);

	desc = admac_prep_dma_cyclic(&adchan->chan, 0x100000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	cookie = admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);

	/* Simulate 1 completed period plus 1028 bytes (mid-frame for 8-byte frames). */
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 1028, ad->base + REG_RESIDUE(ad, 1));
	writel_relaxed(0, ad->base + REG_RX_START);

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKING);
	KUNIT_EXPECT_PTR_EQ(test, adchan->parking_tx, adchan->current_tx);
	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_FALSE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), BIT(0));
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);

	/* While PARKING, an in-flight tx_status still reads fresh hardware residue. */
	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue,
			(u32)(ADMAC_TEST_BUFFER - (ADMAC_TEST_PERIOD + 1028)));

	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 1028));

	/* Wipe MMIO to simulate genpd power-off: parked callbacks must touch no registers. */
	memset((__force void *)ad->base, 0, REG_CHAN_BASE(ad, 2) + 0x1000);

	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue,
			(u32)(ADMAC_TEST_BUFFER - (ADMAC_TEST_PERIOD + 1028)));
	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, admac_device_config(&adchan->chan, &bad_cfg), -EINVAL);
	KUNIT_EXPECT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_BUS_WIDTH(ad, 1)), 0U);

	/* Unpark restores channel registers and resumes frame-aligned at +1032. */
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	KUNIT_EXPECT_FALSE(test, pm_runtime_suspended(dev));
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);

	admac_test_active_log = &log;
	kunit_activate_static_stub(test, admac_write_hw_desc,
				   admac_test_write_hw_desc_stub);
	apple_admac_chan_unpark_end(&adchan->chan);
	kunit_deactivate_static_stub(test, admac_write_hw_desc);
	admac_test_active_log = NULL;

	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_ACTIVE);
	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_SRAM_CARVEOUT(ad, 1)),
			adchan->carveout);
	KUNIT_EXPECT_NE(test, readl_relaxed(ad->base + REG_BUS_WIDTH(ad, 1)), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), BIT(0));
	KUNIT_ASSERT_GE(test, log.count, 2);
	KUNIT_EXPECT_EQ(test, log.entries[0].addr,
			(dma_addr_t)(0x100000 + ADMAC_TEST_PERIOD + 1032));
	KUNIT_EXPECT_EQ(test, log.entries[0].len, (size_t)(ADMAC_TEST_PERIOD - 1032));
	KUNIT_EXPECT_EQ(test, log.entries[1].addr,
			(dma_addr_t)(0x100000 + 2 * ADMAC_TEST_PERIOD));
	KUNIT_EXPECT_EQ(test, log.entries[1].len, (size_t)ADMAC_TEST_PERIOD);

	writel_relaxed(0, ad->base + REG_RX_START);
	admac_free_chan_resources(&adchan->chan);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

static void admac_parked_issue_and_free_without_mmio(struct kunit *test)
{
	struct dma_slave_config cfg = {
		.direction = DMA_DEV_TO_MEM,
		.src_addr_width = DMA_SLAVE_BUSWIDTH_2_BYTES,
		.src_port_window_size = 4,
	};
	struct dma_async_tx_descriptor *desc;
	struct dma_tx_state txstate = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;
	dma_cookie_t cookie;

	dev = kunit_device_register(test, "admac-park-idle-free-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->dma.device_issue_pending = admac_issue_pending;
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_RX_SRAM_SIZE);
	adchan = &ad->channels[1];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);
	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* Configure and issue a cyclic transfer while parked: zero MMIO, stays suspended. */
	memset((__force void *)ad->base, 0, REG_CHAN_BASE(ad, 2) + 0x1000);
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);
	desc = admac_prep_dma_cyclic(&adchan->chan, 0x200000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	cookie = admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_BUS_WIDTH(ad, 1)), 0U);

	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue, (u32)ADMAC_TEST_BUFFER);

	/* Freeing while parked must not touch MMIO or double-put runtime PM. */
	admac_free_chan_resources(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_ACTIVE);
	KUNIT_EXPECT_NULL(test, adchan->current_tx);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

/*
 * Verify three parking concurrency and sleep edge cases:
 *  1. While PARKING (between park_begin and park_end), admac_synchronize()
 *     still waits for the hardware stop instead of returning early.
 *  2. A terminate_all + synchronize + new issue_pending while PARKING clears
 *     parking_tx so park_end() cannot overwrite the new transfer's reported_pos
 *     even if the new admac_tx reuses the freed address (ABA).
 *  3. Parking a channel already marked lost (wiped MMIO after S2R/s2idle)
 *     skips admac_stop_chan() and admac_cyclic_read_residue(), preserving
 *     reported_pos without triggering ring-status warnings.
 */
struct admac_test_clear_start_work {
	struct delayed_work work;
	void __iomem *reg;
};

static void admac_test_clear_start_fn(struct work_struct *w)
{
	struct admac_test_clear_start_work *cw =
		container_of(to_delayed_work(w), struct admac_test_clear_start_work, work);

	writel_relaxed(0, cw->reg);
}

static void admac_park_in_flight_sync_aba_and_lost_mmio(struct kunit *test)
{
	struct admac_test_clear_start_work clear_work;
	struct dma_async_tx_descriptor *desc1, *desc2;
	struct dma_tx_state txstate = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;
	dma_cookie_t cookie2;

	dev = kunit_device_register(test, "admac-park-races-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->dma.device_issue_pending = admac_issue_pending;
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_RX_SRAM_SIZE);
	adchan = &ad->channels[1];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);
	desc1 = admac_prep_dma_cyclic(&adchan->chan, 0x100000, ADMAC_TEST_BUFFER,
				      ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc1);
	admac_tx_submit(desc1);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);

	/* Stale hardware ring/residue state that must not pollute a replacement tx. */
	writel_relaxed(admac_test_ring(0, 2), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 512, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKING);
	KUNIT_EXPECT_PTR_EQ(test, adchan->parking_tx, adchan->current_tx);
	/* Unpark must not succeed while still PARKING. */
	KUNIT_EXPECT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 0);

	/*
	 * Concurrent terminate_all() + synchronize() + new issue_pending() during
	 * PARKING: parking_tx is cleared (no ABA), synchronize() still waits for
	 * REG_RX_START to clear via admac_wait_stopped() instead of returning early,
	 * and park_end() leaves the new transfer's reported_pos untouched at 0.
	 */
	writel_relaxed(BIT(0), ad->base + REG_RX_START);
	admac_terminate_all(&adchan->chan);
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	INIT_DELAYED_WORK(&clear_work.work, admac_test_clear_start_fn);
	clear_work.reg = ad->base + REG_RX_START;
	schedule_delayed_work(&clear_work.work, msecs_to_jiffies(15));
	admac_synchronize(&adchan->chan);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	flush_delayed_work(&clear_work.work);
	KUNIT_EXPECT_FALSE(test, pm_runtime_suspended(dev));

	desc2 = admac_prep_dma_cyclic(&adchan->chan, 0x300000, ADMAC_TEST_BUFFER,
				      ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc2);
	cookie2 = admac_tx_submit(desc2);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos, (size_t)0);

	/*
	 * Querying tx_status on replacement desc2 before park_end() must not
	 * read tx1's stale hardware rings or corrupt desc2->reported_pos, and a
	 * late completion IRQ from tx1 must not fault desc2.
	 */
	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie2, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue, (u32)ADMAC_TEST_BUFFER);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos, (size_t)0);

	scoped_guard(spinlock_irqsave, &adchan->lock)
		admac_handle_status_desc_done_locked(ad, 1);
	KUNIT_EXPECT_FALSE(test, adchan->current_tx->error);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos, (size_t)0);

	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos, (size_t)0);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* Unpark back to active, then simulate S2R/s2idle reset (lost=true, zeroed MMIO). */
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	apple_admac_chan_unpark_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_ACTIVE);

	adchan->current_tx->reported_pos = ADMAC_TEST_PERIOD + 256;
	adchan->lost = true;
	/* Wiped MMIO: REG_REPORT_RING == 0 would trip WARN_ON if residue were read. */
	memset((__force void *)ad->base, 0, REG_CHAN_BASE(ad, 2) + 0x1000);

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	KUNIT_EXPECT_FALSE(test, adchan->parking_hw_stopped);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);

	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 256));
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/*
	 * Idle-channel park_begin() (lost == false, current_tx == NULL) with
	 * zeroed rings followed by issue_pending() + tx_status() before
	 * park_end() must not read zeroed rings (no WARN_ON in ring slots).
	 */
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	apple_admac_chan_unpark_end(&adchan->chan);
	admac_terminate_all(&adchan->chan);
	admac_synchronize(&adchan->chan);
	KUNIT_ASSERT_FALSE(test, adchan->lost);
	memset((__force void *)ad->base, 0, REG_CHAN_BASE(ad, 2) + 0x1000);
	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	desc2 = admac_prep_dma_cyclic(&adchan->chan, 0x380000, ADMAC_TEST_BUFFER,
				      ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc2);
	cookie2 = admac_tx_submit(desc2);
	admac_issue_pending(&adchan->chan);
	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie2, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue, (u32)ADMAC_TEST_BUFFER);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos, (size_t)0);
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);

	admac_free_chan_resources(&adchan->chan);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

/*
 * A transfer paused while parked (e.g. SNDRV_PCM_TRIGGER_SUSPEND across system
 * sleep) or paused before parking must remain stopped with @lost set across
 * apple_admac_chan_unpark_end() until admac_resume() explicitly restarts it.
 * Conversely, admac_resume() called while still parked clears @paused so the
 * subsequent unpark starts hardware cleanly.
 */
static void admac_park_paused_tx_stays_stopped_until_resume(struct kunit *test)
{
	u32 frame_bytes = 8;
	struct dma_slave_config cfg = {
		.direction = DMA_DEV_TO_MEM,
		.src_addr_width = DMA_SLAVE_BUSWIDTH_4_BYTES,
		.src_port_window_size = 2,
		.peripheral_config = &frame_bytes,
		.peripheral_size = sizeof(frame_bytes),
	};
	struct dma_async_tx_descriptor *desc;
	struct dma_tx_state txstate = {};
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;
	dma_cookie_t cookie;

	dev = kunit_device_register(test, "admac-park-paused-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->dma.device_issue_pending = admac_issue_pending;
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_RX_SRAM_SIZE);
	adchan = &ad->channels[1];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);
	KUNIT_ASSERT_EQ(test, admac_device_config(&adchan->chan, &cfg), 0);

	desc = admac_prep_dma_cyclic(&adchan->chan, 0x400000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	cookie = admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);
	KUNIT_EXPECT_FALSE(test, adchan->paused);

	/* 1. Park while running, then pause while parked (S2R SUSPEND trigger). */
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 1028, ad->base + REG_RESIDUE(ad, 1));
	writel_relaxed(0, ad->base + REG_RX_START);

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_ASSERT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_ASSERT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 1028));

	memset((__force void *)ad->base, 0, REG_CHAN_BASE(ad, 2) + 0x1000);
	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);

	/* Unparking a paused transfer must leave hardware stopped and lost=true. */
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	apple_admac_chan_unpark_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_ACTIVE);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);
	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue,
			(u32)(ADMAC_TEST_BUFFER - (ADMAC_TEST_PERIOD + 1028)));

	/* admac_resume() restores hardware and starts aligned to frame_bytes. */
	KUNIT_EXPECT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_FALSE(test, adchan->paused);
	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), BIT(0));
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)),
			(u32)(STATUS_DESC_DONE | STATUS_ERR));
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 1032));

	/* 2. Pause while active, then park: mask IRQ and drain HW without re-stopping. */
	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 1036, ad->base + REG_RESIDUE(ad, 1));
	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 1036));

	writel_relaxed(0, ad->base + REG_RX_STOP);
	writel_relaxed(0, ad->base + REG_RX_START);
	writel_relaxed(STATUS_DESC_DONE | STATUS_ERR,
		       ad->base + REG_CHAN_INTMASK(ad, 1, 0));
	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	KUNIT_EXPECT_TRUE(test, adchan->parking_hw_stopped);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);
	KUNIT_EXPECT_EQ(test, admac_tx_status(&adchan->chan, cookie, &txstate),
			DMA_IN_PROGRESS);
	KUNIT_EXPECT_EQ(test, txstate.residue,
			(u32)(ADMAC_TEST_BUFFER - (ADMAC_TEST_PERIOD + 1036)));
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	KUNIT_EXPECT_TRUE(test, adchan->lost);

	/* 3. Resume while parked clears @paused; subsequent unpark starts HW. */
	KUNIT_EXPECT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_FALSE(test, adchan->paused);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	apple_admac_chan_unpark_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_ACTIVE);
	KUNIT_EXPECT_FALSE(test, adchan->lost);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), BIT(0));
	KUNIT_EXPECT_EQ(test, adchan->current_tx->reported_pos,
			(size_t)(ADMAC_TEST_PERIOD + 1040));

	admac_free_chan_resources(&adchan->chan);
	KUNIT_EXPECT_FALSE(test, adchan->paused);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

/*
 * Verify that apple_admac_chan_park_begin() + park_end() mask interrupts and
 * wait for hardware to stop (REG_RX_START == 0) even when a concurrent
 * admac_terminate_all() or admac_pause() already issued an asynchronous stop,
 * so a subsequent admac_synchronize() seeing ADMAC_PARK_PARKED never releases
 * buffers while an in-flight burst or IRQ is still draining.
 */
static void admac_park_drains_concurrent_terminate_and_pause(struct kunit *test)
{
	struct admac_test_clear_start_work clear_work;
	struct dma_async_tx_descriptor *desc;
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct device *dev;

	dev = kunit_device_register(test, "admac-park-drain-race-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->dma.device_issue_pending = admac_issue_pending;
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_disable_rpm, dev), 0);

	writel_relaxed(2 * SRAM_BLOCK, ad->base + REG_RX_SRAM_SIZE);
	adchan = &ad->channels[1];
	tasklet_setup(&adchan->tasklet, admac_test_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	KUNIT_ASSERT_EQ(test, admac_alloc_chan_resources(&adchan->chan), 0);

	/* 1. terminate_all() (REG_RX_START asserted) -> park_begin -> park_end -> sync. */
	desc = admac_prep_dma_cyclic(&adchan->chan, 0x500000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);

	admac_terminate_all(&adchan->chan);
	KUNIT_EXPECT_NULL(test, adchan->current_tx);
	/* Simulate hardware burst still draining after asynchronous terminate_all() stop. */
	writel_relaxed(0, ad->base + REG_RX_STOP);
	writel_relaxed(BIT(0), ad->base + REG_RX_START);
	writel_relaxed(STATUS_DESC_DONE | STATUS_ERR,
		       ad->base + REG_CHAN_INTMASK(ad, 1, 0));

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_TRUE(test, adchan->parking_hw_stopped);
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);

	INIT_DELAYED_WORK(&clear_work.work, admac_test_clear_start_fn);
	clear_work.reg = ad->base + REG_RX_START;
	schedule_delayed_work(&clear_work.work, msecs_to_jiffies(15));
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	flush_delayed_work(&clear_work.work);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* admac_synchronize() sees PARKED safely after park_end() already drained HW. */
	admac_synchronize(&adchan->chan);
	KUNIT_EXPECT_TRUE(test, list_empty(&adchan->to_free));
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	/* 2. admac_pause() (REG_RX_START still asserted) -> park_begin -> park_end. */
	KUNIT_ASSERT_EQ(test, apple_admac_chan_unpark_begin(&adchan->chan), 1);
	apple_admac_chan_unpark_end(&adchan->chan);
	desc = admac_prep_dma_cyclic(&adchan->chan, 0x600000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_DEV_TO_MEM, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_ASSERT_NOT_NULL(test, adchan->current_tx);

	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 256, ad->base + REG_RESIDUE(ad, 1));
	KUNIT_EXPECT_EQ(test, admac_pause(&adchan->chan), 0);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	writel_relaxed(0, ad->base + REG_RX_STOP);
	writel_relaxed(BIT(0), ad->base + REG_RX_START);
	writel_relaxed(STATUS_DESC_DONE | STATUS_ERR,
		       ad->base + REG_CHAN_INTMASK(ad, 1, 0));

	KUNIT_ASSERT_TRUE(test, apple_admac_chan_park_begin(&adchan->chan));
	KUNIT_EXPECT_TRUE(test, adchan->parking_hw_stopped);
	KUNIT_EXPECT_NULL(test, adchan->parking_tx);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_STOP), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 1, 0)), 0U);

	schedule_delayed_work(&clear_work.work, msecs_to_jiffies(15));
	apple_admac_chan_park_end(&adchan->chan);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_RX_START), 0U);
	flush_delayed_work(&clear_work.work);
	KUNIT_EXPECT_EQ(test, adchan->park_state, ADMAC_PARK_PARKED);
	KUNIT_EXPECT_TRUE(test, adchan->paused);
	KUNIT_EXPECT_TRUE(test, adchan->lost);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));

	admac_free_chan_resources(&adchan->chan);
	KUNIT_EXPECT_TRUE(test, pm_runtime_suspended(dev));
}

static irqreturn_t admac_test_dummy_irq_handler(int irq, void *dev_id)
{
	return IRQ_NONE;
}

struct admac_test_dummy_irq {
	int irq;
};

struct admac_test_sync_irq_log {
	unsigned int calls;
	int last_irq;
};

static struct admac_test_sync_irq_log *admac_test_sync_log;

static void admac_test_sync_irq_stub(int irq)
{
	if (admac_test_sync_log) {
		admac_test_sync_log->calls++;
		admac_test_sync_log->last_irq = irq;
	}
	synchronize_irq(irq);
}

static void admac_test_noop_tasklet_cb(struct tasklet_struct *t)
{
}

static void admac_test_clear_sync_log_action(void *data)
{
	admac_test_sync_log = NULL;
}

static void admac_test_clear_active_log_action(void *data)
{
	admac_test_active_log = NULL;
}

static void admac_test_free_irq_action(void *data)
{
	struct admac_test_dummy_irq *di = data;

	free_irq(di->irq, di);
}

static void admac_test_free_desc_action(void *data)
{
	struct admac_test_dummy_irq *di = data;

	irq_free_desc(di->irq);
}

/*
 * admac_terminate_all() must mask REG_CHAN_INTMASK (including on display ADMAC
 * where admac_display_reset_rings() re-arms the mask), clear latched status
 * and pending nperiod_acks, and admac_synchronize() must drain any in-flight
 * IRQ handler via synchronize_irq() before killing the tasklet.
 */
static void admac_terminate_masks_irq_and_synchronizes(struct kunit *test)
{
	struct admac_test_sync_irq_log *sync_log;
	struct admac_test_dummy_irq *di;
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct dma_async_tx_descriptor *desc;
	struct device *dev;
	int i;

	sync_log = kunit_kzalloc(test, sizeof(*sync_log), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sync_log);

	di = kunit_kzalloc(test, sizeof(*di), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, di);
	di->irq = irq_alloc_desc(0);
	KUNIT_ASSERT_GE(test, di->irq, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_free_desc_action, di), 0);
	irq_set_chip_and_handler(di->irq, &dummy_irq_chip, handle_simple_irq);
	KUNIT_ASSERT_EQ(test,
			request_irq(di->irq, admac_test_dummy_irq_handler, 0,
				    "admac-kunit", di), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_free_irq_action, di), 0);

	admac_test_sync_log = sync_log;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_clear_sync_log_action, NULL),
			0);
	kunit_activate_static_stub(test, admac_sync_irq, admac_test_sync_irq_stub);

	/* 1. Non-display ADMAC: mask + clear status, clear nperiod_acks, sync IRQ. */
	dev = kunit_device_register(test, "admac-term-irq-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ad = admac_test_sleep_alloc(test, dev);
	ad->irq = di->irq;
	adchan = &ad->channels[0];
	tasklet_setup(&adchan->tasklet, admac_test_noop_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	desc = admac_prep_dma_cyclic(&adchan->chan, 0x100000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_MEM_TO_DEV, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	adchan->nperiod_acks = 2;
	writel_relaxed(STATUS_DESC_DONE | STATUS_ERR,
		       ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index));
	writel_relaxed(0, ad->base + REG_CHAN_INTSTATUS(ad, 0, ad->irq_index));

	KUNIT_EXPECT_EQ(test, admac_terminate_all(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index)), 0U);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTSTATUS(ad, 0, ad->irq_index)),
			(u32)(STATUS_DESC_DONE | STATUS_ERR));
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);
	KUNIT_EXPECT_NULL(test, adchan->current_tx);

	/* Late channel interrupt sees masked status and leaves state untouched. */
	admac_handle_chan_int(ad, 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);

	writel_relaxed(0, ad->base + REG_TX_START);
	admac_synchronize(&adchan->chan);
	KUNIT_EXPECT_EQ(test, sync_log->calls, 1U);
	KUNIT_EXPECT_EQ(test, sync_log->last_irq, di->irq);
	KUNIT_EXPECT_TRUE(test, list_empty(&adchan->to_free));

	/* 2. Display ADMAC: terminate overrides admac_display_reset_rings() unmask. */
	ad->display = true;
	desc = admac_prep_dma_cyclic(&adchan->chan, 0x200000, ADMAC_TEST_BUFFER,
				     ADMAC_TEST_PERIOD, DMA_MEM_TO_DEV, 0);
	KUNIT_ASSERT_NOT_NULL(test, desc);
	admac_tx_submit(desc);
	admac_issue_pending(&adchan->chan);
	KUNIT_EXPECT_NE(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index)), 0U);

	KUNIT_EXPECT_EQ(test, admac_terminate_all(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTMASK(ad, 0, ad->irq_index)), 0U);
	for (i = 0; i < IRQ_NOUTPUTS; i++)
		KUNIT_EXPECT_EQ(test, readl_relaxed(ad->base + REG_CHAN_INTSTATUS(ad, 0, i)), ~0U);

	writel_relaxed(0, ad->base + REG_TX_START);
	admac_synchronize(&adchan->chan);
	KUNIT_EXPECT_EQ(test, sync_log->calls, 2U);
	KUNIT_EXPECT_EQ(test, sync_log->last_irq, di->irq);
	KUNIT_EXPECT_TRUE(test, list_empty(&adchan->to_free));
}

/*
 * Verify admac_cyclic_realign() handles REG_RESIDUE == 0 without double-counting
 * an already-reported period, advances unreported boundary periods, skips
 * advancement when paused before the first descriptor fetch, aligns mid-period
 * captures, and keeps tx->reported_pos monotonically in sync.
 */
static void admac_cyclic_realign_boundary_and_reported_pos(struct kunit *test)
{
	struct admac_test_desc_log *log;
	struct device *dev;
	struct admac_data *ad;
	struct admac_chan *adchan;
	struct admac_tx tx;

	log = kunit_kzalloc(test, sizeof(*log), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, log);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	ad = admac_test_sleep_alloc(test, dev);
	adchan = &ad->channels[1];
	adchan->realign_bytes = 16;
	tasklet_setup(&adchan->tasklet, admac_test_noop_tasklet_cb);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, admac_test_kill_tasklets_action, ad),
			0);

	admac_test_active_log = log;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, admac_test_clear_active_log_action, NULL),
			0);
	kunit_activate_static_stub(test, admac_write_hw_desc,
				   admac_test_write_hw_desc_stub);

	/*
	 * 1. Report already posted + REG_RESIDUE == 0 before next descriptor load:
	 *    4 reports drained leave 1 outstanding == 1 unfetched -> no double count.
	 */
	tx = admac_test_tx(0, 3 * ADMAC_TEST_PERIOD + 64);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 5;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(admac_test_ring(0, 4), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(admac_test_ring(0, 1), ad->base + REG_DESC_RING(ad, 1));
	writel_relaxed(0, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 4);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 4 * ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, 4 * ADMAC_TEST_PERIOD);
	KUNIT_ASSERT_GE(test, log->count, 1U);
	KUNIT_EXPECT_EQ(test, log->entries[0].addr, tx.buf_addr + 4 * ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, log->entries[0].len, ADMAC_TEST_PERIOD);

	/*
	 * 2. REG_RESIDUE == 0 before report posted: 0 drained, 4 outstanding > 3
	 *    unfetched -> active descriptor finished its period, advance by 1.
	 */
	memset(log, 0, sizeof(*log));
	tx = admac_test_tx(0, ADMAC_TEST_PERIOD - 64);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(admac_test_ring(0, 3), ad->base + REG_DESC_RING(ad, 1));
	writel_relaxed(0, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 1);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, ADMAC_TEST_PERIOD);
	KUNIT_ASSERT_GE(test, log->count, 1U);
	KUNIT_EXPECT_EQ(test, log->entries[0].addr, tx.buf_addr + ADMAC_TEST_PERIOD);
	KUNIT_EXPECT_EQ(test, log->entries[0].len, ADMAC_TEST_PERIOD);

	/*
	 * 3. Paused before first descriptor fetch: 0 drained, 4 outstanding == 4
	 *    unfetched (RING_FULL), REG_RESIDUE == 0 -> no phantom period advance.
	 */
	memset(log, 0, sizeof(*log));
	tx = admac_test_tx(0, 0);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(admac_test_ring(0, 4), ad->base + REG_DESC_RING(ad, 1));
	writel_relaxed(0, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 0U);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, 0U);
	KUNIT_ASSERT_GE(test, log->count, 1U);
	KUNIT_EXPECT_EQ(test, log->entries[0].addr, tx.buf_addr);
	KUNIT_EXPECT_EQ(test, log->entries[0].len, ADMAC_TEST_PERIOD);

	/*
	 * 4. Mid-period unaligned capture rounds up to realign_bytes and syncs
	 *    tx->reported_pos forward without stepping back.
	 */
	memset(log, 0, sizeof(*log));
	tx = admac_test_tx(0, 20);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(admac_test_ring(0, 3), ad->base + REG_DESC_RING(ad, 1));
	writel_relaxed(ADMAC_TEST_PERIOD - 20, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 0);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 0U);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, 32U);
	KUNIT_ASSERT_GE(test, log->count, 1U);
	KUNIT_EXPECT_EQ(test, log->entries[0].addr, tx.buf_addr + 32);
	KUNIT_EXPECT_EQ(test, log->entries[0].len, ADMAC_TEST_PERIOD - 32);

	/*
	 * 5. Wrap across 2 * buf_len when realign rounds to end of last period.
	 */
	memset(log, 0, sizeof(*log));
	tx = admac_test_tx(2 * ADMAC_TEST_BUFFER - ADMAC_TEST_PERIOD,
			   2 * ADMAC_TEST_BUFFER - 12);
	tx.buf_addr = 0x30000000;
	tx.buf_end = tx.buf_addr + tx.buf_len;
	tx.nperiods_outstanding = 4;
	adchan->current_tx = &tx;
	adchan->nperiod_acks = 0;
	writel_relaxed(admac_test_ring(0, 0), ad->base + REG_REPORT_RING(ad, 1));
	writel_relaxed(admac_test_ring(0, 3), ad->base + REG_DESC_RING(ad, 1));
	writel_relaxed(12, ad->base + REG_RESIDUE(ad, 1));

	KUNIT_ASSERT_EQ(test, admac_resume(&adchan->chan), 0);
	KUNIT_EXPECT_EQ(test, adchan->nperiod_acks, 1);
	KUNIT_EXPECT_EQ(test, tx.reclaimed_pos, 0U);
	KUNIT_EXPECT_EQ(test, tx.reported_pos, 0U);
	KUNIT_ASSERT_GE(test, log->count, 1U);
	KUNIT_EXPECT_EQ(test, log->entries[0].addr, tx.buf_addr);
	KUNIT_EXPECT_EQ(test, log->entries[0].len, ADMAC_TEST_PERIOD);
}

static struct kunit_case admac_sleep_cases[] = {
	KUNIT_CASE(admac_release_suspends_firmware_powered),
	KUNIT_CASE(admac_resume_early_marks_lost_with_pm_domain),
	KUNIT_CASE(admac_pause_captures_reported_pos),
	KUNIT_CASE(admac_resume_lost_preserves_hw_ptr_playback),
	KUNIT_CASE(admac_resume_lost_realigns_capture_and_wraps),
	KUNIT_CASE(admac_tx_status_while_lost_uses_reported_pos),
	KUNIT_CASE(admac_irq_masks_status_and_skips_desc_done_on_err),
	KUNIT_CASE(admac_carveout_fail_pm_put_and_mark_busy),
	KUNIT_CASE(admac_free_chan_clears_stale_state),
	KUNIT_CASE(admac_resume_idle_chan_does_not_start),
	KUNIT_CASE(admac_select_irq_preserves_probe_defer),
	KUNIT_CASE(admac_park_unpark_preserves_hw_ptr_and_rpm),
	KUNIT_CASE(admac_parked_issue_and_free_without_mmio),
	KUNIT_CASE(admac_park_in_flight_sync_aba_and_lost_mmio),
	KUNIT_CASE(admac_park_paused_tx_stays_stopped_until_resume),
	KUNIT_CASE(admac_park_drains_concurrent_terminate_and_pause),
	KUNIT_CASE(admac_terminate_masks_irq_and_synchronizes),
	KUNIT_CASE(admac_cyclic_realign_boundary_and_reported_pos),
	{}
};

static struct kunit_suite admac_sleep_suite = {
	.name = "apple-admac-sleep",
	.test_cases = admac_sleep_cases,
};

kunit_test_suite(admac_sleep_suite);
