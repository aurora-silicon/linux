// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Included by macsmc.c; the command and SRAM transports are stubbed. */
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/sched/task.h>

struct macsmc_test_context {
	struct apple_smc smc;
	u8 shmem[SMC_MAX_SIZE];
	u32 data;
	int result;
	unsigned int calls;
	bool require_sram_lock;
	bool require_polled;
	atomic_t polled_missing;
	unsigned int last_polled_count;
	/* What the sleep tests saw, in order: keys read, values written, notices. */
	u32 seen[8];
	unsigned int seen_count;
	int ap_power_result;
	u64 record;
	smc_key last_write_key;
	size_t last_write_size;
	u8 last_write_byte;
};

#define MACSMC_TEST_AP_IDLE	0
#define MACSMC_TEST_AP_ON	1

static int macsmc_test_command(struct apple_smc *smc, u64 cmd, u64 arg,
			       u64 size, u64 wsize, u32 *ret_data)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	KUNIT_EXPECT_TRUE(kunit_get_current_test(), mutex_is_locked(&smc->mutex));
	ctx->last_polled_count = smc->polled_count;
	if (ctx->require_polled && !smc->polled_count)
		atomic_inc(&ctx->polled_missing);
	ctx->calls++;
	if (cmd == SMC_MSG_WRITE_KEY) {
		ctx->last_write_key = arg;
		ctx->last_write_size = size;
		ctx->last_write_byte = ctx->shmem[0];
	}
	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = cmd == SMC_MSG_WRITE_KEY ?
			get_unaligned((u32 *)ctx->shmem) : arg;
	if (ret_data && ctx->result >= 0)
		*ret_data = ctx->data;
	return ctx->result;
}

static void macsmc_test_read_sram(struct apple_smc *smc, void *buf, size_t size)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (ctx->require_sram_lock)
		KUNIT_EXPECT_TRUE(kunit_get_current_test(), mutex_is_locked(&smc->mutex));
	memcpy(buf, ctx->shmem, size);
}

/* The J700's table */
static const struct apple_smc_wake_reason macsmc_test_j700_reasons[] = {
	{ 0, "pwrbtn" }, { 9, "ipd_touch" }, { 10, "lid" }, { 16, "ipd_kbd" },
	{ 18, "charger" }, { 23, "wifibt" }, { 40, "acattach" }, { 41, "acdetach" },
	{ 42, "USB-C_plug" }, { 43, "USB2_plug" }, { 44, "USB2_wake" }, { 45, "aupo" },
	{ 48, "rtc" }, { }
};

static int macsmc_test_init(struct kunit *test)
{
	struct macsmc_test_context *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	mutex_init(&ctx->smc.mutex);
	ctx->smc.shmem.iomem = (void __iomem *)ctx->shmem;
	ctx->smc.key_count = 3;
	ctx->smc.wake_reasons = macsmc_test_j700_reasons;
	test->priv = ctx;
	kunit_activate_static_stub(test, apple_smc_cmd_locked, macsmc_test_command);
	kunit_activate_static_stub(test, apple_smc_read_sram, macsmc_test_read_sram);
	return 0;
}


static void macsmc_managed_late_unarmed_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	KUNIT_EXPECT_EQ(test, apple_smc_managed_late(smc, APPLE_MANAGED_OPEN, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_late(smc, APPLE_MANAGED_CLOSE, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_late(smc, APPLE_MANAGED_POWER, 0x303), -EPERM);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_late(smc, APPLE_MANAGED_NOTIFY, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_late(smc, APPLE_MANAGED_AP_IDLE, 0), -EPERM);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 0U);
}


static void macsmc_managed_finish_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	smc->saved_enabled = true;
	smc->managed_warned = true;
	smc->managed_cio_used = true;
	smc->saved_wake = true;
	smc->waka_at = 123;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_finish(smc, 0), -EIO);
	smc->woken_mbsw = true;
	smc->wake_record = 0x2000;
	smc->saved_pmvc_sent = true;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_finish(smc, 0), -EIO);
	smc->saved_pmvc_sent = false;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_finish(smc, -ETIMEDOUT), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, smc->managed_warned);
	KUNIT_EXPECT_TRUE(test, smc->managed_cio_used);
	KUNIT_EXPECT_FALSE(test, smc->woken_done);

	KUNIT_ASSERT_EQ(test, apple_smc_managed_finish(smc, 0), 0);
	KUNIT_EXPECT_TRUE(test, smc->woken_done);
	KUNIT_EXPECT_EQ(test, smc->wake_record, 0x2000ULL);
	KUNIT_EXPECT_EQ(test, smc->waka_at, 0ULL);
	KUNIT_EXPECT_FALSE(test, smc->managed_warned);
	KUNIT_EXPECT_FALSE(test, smc->managed_cio_used);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_cancel(smc, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_finish(smc, 0), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 0U);
	KUNIT_ASSERT_EQ(test, apple_smc_managed_warn(smc, true), 0);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 1U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(slpw));
}

static void macsmc_warning_retry_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	smc->saved_enabled = true;
	KUNIT_ASSERT_EQ(test, apple_smc_managed_warn(smc, true), 0);
	smc->managed_cio_used = true;
	ctx->result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_smc_unwind_warning(smc), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, smc->managed_cio_used);
	ctx->result = 0;
	KUNIT_ASSERT_EQ(test, apple_smc_unwind_warning(smc), 0);
	KUNIT_EXPECT_FALSE(test, smc->managed_cio_used);
	KUNIT_ASSERT_EQ(test, apple_smc_managed_warn(smc, true), 0);
	smc->managed_cio_used = true;
	smc->saved_scope = true;
	KUNIT_ASSERT_EQ(test, apple_smc_unwind_warning(smc), 0);
	KUNIT_EXPECT_TRUE(test, smc->managed_cio_used);
}

static void macsmc_managed_cancel_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	KUNIT_EXPECT_EQ(test, apple_smc_managed_warn(smc, false), -EBUSY);
	smc->saved_enabled = true;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_cancel(smc, true), -EINVAL);
	KUNIT_ASSERT_EQ(test, apple_smc_managed_warn(smc, false), 0);
	KUNIT_EXPECT_FALSE(test, smc->managed_warned);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(slpw));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(waka));
	KUNIT_ASSERT_EQ(test, apple_smc_managed_warn(smc, true), 0);
	KUNIT_EXPECT_TRUE(test, smc->managed_warned);
	KUNIT_EXPECT_EQ(test, apple_smc_managed_warn(smc, true), -EBUSY);
	ctx->result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_cancel(smc, true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, smc->polled_count, 0U);
	KUNIT_EXPECT_EQ(test, ctx->last_polled_count, 1U);
	KUNIT_EXPECT_TRUE(test, smc->managed_warned);
	ctx->result = 0;
	KUNIT_EXPECT_EQ(test, apple_smc_managed_cancel(smc, false), 0);
	KUNIT_EXPECT_FALSE(test, smc->managed_warned);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 5U);
	KUNIT_EXPECT_EQ(test, ctx->seen[2], SMC_KEY(slpw));
	KUNIT_EXPECT_EQ(test, ctx->seen[3], SMC_KEY(waka));
	KUNIT_EXPECT_EQ(test, ctx->seen[4], SMC_KEY(waka));
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(MBSE));
}

static void macsmc_value_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u8 byte = 0;
	u32 word = 0;

	ctx->data = 0x12345678;
	ctx->result = sizeof(word);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u32(&ctx->smc, SMC_KEY(TEST), &word), 0);
	KUNIT_EXPECT_EQ(test, word, ctx->data);
	ctx->result = sizeof(byte);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u8(&ctx->smc, SMC_KEY(TEST), &byte), 0);
	KUNIT_EXPECT_EQ(test, byte, 0x78);
	ctx->result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_smc_read_u8(&ctx->smc, SMC_KEY(TEST), &byte), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, byte, 0x78);
}

static void macsmc_fixed_value_short_reply_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u32 word = 0xa5a5a5a5;
	u8 byte = 0xa5;

	ctx->data = 0x12345678;
	ctx->result = 2;
	KUNIT_EXPECT_EQ(test, apple_smc_read_u32(&ctx->smc, SMC_KEY(TEST), &word), -EIO);
	KUNIT_EXPECT_EQ(test, word, 0U);
	word = 0xa5a5a5a5;
	KUNIT_EXPECT_EQ(test,
			apple_smc_rw_u32(&ctx->smc, SMC_KEY(TEST), 0, &word), -EIO);
	KUNIT_EXPECT_EQ(test, word, 0U);
	ctx->result = 0;
	KUNIT_EXPECT_EQ(test, apple_smc_read_u8(&ctx->smc, SMC_KEY(TEST), &byte), -EIO);
	KUNIT_EXPECT_EQ(test, byte, 0);
}

static void macsmc_request_bounds_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u8 byte;

	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), &byte,
					     SMC_MAX_SIZE + 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), &byte, SIZE_MAX),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_write(&ctx->smc, SMC_KEY(TEST), &byte, SIZE_MAX),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), &byte, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
}

static void macsmc_sram_value_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u8 value[SMC_MAX_SIZE + 2];
	unsigned int i;

	for (i = 0; i < sizeof(ctx->shmem); i++)
		ctx->shmem[i] = i;
	memset(value, 0xa5, sizeof(value));
	ctx->result = SMC_MAX_SIZE;
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), value + 1,
					     SMC_MAX_SIZE), SMC_MAX_SIZE);
	KUNIT_EXPECT_MEMEQ(test, value + 1, ctx->shmem, SMC_MAX_SIZE);
	KUNIT_EXPECT_EQ(test, value[0], 0xa5);
	KUNIT_EXPECT_EQ(test, value[SMC_MAX_SIZE + 1], 0xa5);
}

static void macsmc_key_info_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc_key_info info = {};
	const u8 wire[] = { 255, 'u', 'i', '3', '2', APPLE_SMC_READABLE };

	memcpy(ctx->shmem, wire, sizeof(wire));
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_info(&ctx->smc, SMC_KEY(TEST), &info), 0);
	KUNIT_EXPECT_EQ(test, info.size, 255);
	KUNIT_EXPECT_EQ(test, info.type_code, SMC_KEY(ui32));
	KUNIT_EXPECT_EQ(test, info.flags, APPLE_SMC_READABLE);
	ctx->result = -EIO;
	memset(ctx->shmem, 0, sizeof(wire));
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_info(&ctx->smc, SMC_KEY(TEST), &info), -EIO);
	KUNIT_EXPECT_EQ(test, info.size, 255);
}

static void macsmc_short_value_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u8 value[4];

	memset(value, 0xa5, sizeof(value));
	ctx->data = 0x12345678;
	ctx->result = 0;
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), value, 4), 0);
	KUNIT_EXPECT_MEMEQ(test, value, ((u8[]){ 0xa5, 0xa5, 0xa5, 0xa5 }), 4);
	ctx->result = 2;
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), value, 4), 2);
	KUNIT_EXPECT_MEMEQ(test, value, ((u8[]){ 0x78, 0x56, 0xa5, 0xa5 }), 4);
	memset(value, 0xa5, sizeof(value));
	ctx->result = 5;
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), value, 4), -EIO);
	KUNIT_EXPECT_MEMEQ(test, value, ((u8[]){ 0xa5, 0xa5, 0xa5, 0xa5 }), 4);
	ctx->result = 7;
	memset(ctx->shmem, 0x3c, sizeof(ctx->shmem));
	memset(ctx->shmem + 16, 0xa5, 8);
	KUNIT_EXPECT_EQ(test, apple_smc_read(&ctx->smc, SMC_KEY(TEST), ctx->shmem + 16, 8), 7);
	KUNIT_EXPECT_EQ(test, ctx->shmem[23], 0xa5);
}

static void macsmc_key_error_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	smc_key key = SMC_KEY(TEST);

	ctx->result = -EIO;
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_by_index(&ctx->smc, 0, &key), -EIO);
	KUNIT_EXPECT_EQ(test, key, SMC_KEY(TEST));
	ctx->result = 0;
	ctx->data = swab32(SMC_KEY(TEST));
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_by_index(&ctx->smc, 2, &key), 0);
	KUNIT_EXPECT_EQ(test, key, SMC_KEY(TEST));
}

static void macsmc_key_index_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	smc_key key = SMC_KEY(TEST);
	int index = -1;

	KUNIT_EXPECT_EQ(test,
			apple_smc_get_key_by_index(&ctx->smc, READ_ONCE(index), &key),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_by_index(&ctx->smc, 3, &key), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_by_index(&ctx->smc, INT_MAX, &key), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
	KUNIT_EXPECT_EQ(test, key, SMC_KEY(TEST));
}

static void macsmc_key_info_lock_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc_key_info info;

	ctx->require_sram_lock = true;
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_info(&ctx->smc, SMC_KEY(TEST), &info), 0);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&ctx->smc.mutex));
	KUNIT_EXPECT_EQ(test, apple_smc_get_key_info(&ctx->smc, SMC_KEY(TEST), NULL), 0);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&ctx->smc.mutex));
}

static int macsmc_test_ap_power(struct apple_smc *smc, bool on)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	/* The answer needs a worker that may be waiting for this mutex. */
	KUNIT_EXPECT_FALSE(kunit_get_current_test(), mutex_is_locked(&smc->mutex));
	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = on ? MACSMC_TEST_AP_ON : MACSMC_TEST_AP_IDLE;
	return ctx->ap_power_result;
}

static void macsmc_sleep_order_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	ctx->result = 8;

	apple_smc_sleep_warn(&ctx->smc);
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_commit(&ctx->smc), 0);
	KUNIT_EXPECT_TRUE(test, ctx->smc.ap_notified);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_FALSE(test, ctx->smc.ap_notified);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_warned);

	/* As in the trace, values included, then the lid's read that every wake makes. */
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 8U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(slpw));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(slpa));
	KUNIT_EXPECT_EQ(test, ctx->seen[2], (u32)MACSMC_TEST_AP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->seen[3], (u32)MACSMC_TEST_AP_ON);
	KUNIT_EXPECT_EQ(test, ctx->seen[4], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[5], SMC_KEY(MBSW));
	KUNIT_EXPECT_EQ(test, ctx->seen[6], SMC_KEY(waka));
	KUNIT_EXPECT_EQ(test, ctx->seen[7], SMC_KEY(MSLD));
}

static void macsmc_test_outbox_poll(struct apple_smc *smc, const char *after,
				    unsigned int min_ms, unsigned int quiet_ms)
{
}

static void macsmc_sleep_warn_late_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_outbox_poll, macsmc_test_outbox_poll);
	ctx->result = 8;

	/* A sleep that cuts the debug link: slpw comes at the noirq suspend, before slpa. */
	ctx->smc.sleep_warn_late = true;
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_enter(&ctx->smc), 0);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_warn_late);
	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_warned);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 3U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(slpw));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(slpa));
	KUNIT_EXPECT_EQ(test, ctx->seen[2], (u32)MACSMC_TEST_AP_IDLE);
}

static void macsmc_sleep_refused_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	ctx->ap_power_result = -ETIME;
	ctx->result = 4;

	/* No answer: refuse, undo the notice and leave commands working. */
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_commit(&ctx->smc), -ETIME);
	KUNIT_EXPECT_FALSE(test, ctx->smc.ap_notified);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 3U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(slpa));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], (u32)MACSMC_TEST_AP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->seen[2], (u32)MACSMC_TEST_AP_ON);
}

static void macsmc_notice_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	bool mbsw;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	ctx->result = 8;

	/* The test trigger writes no MBSE value: those announce a real sleep. */
	KUNIT_EXPECT_EQ(test, apple_smc_notice_idle(&ctx->smc), 0);
	apple_smc_notice_on(&ctx->smc, &mbsw, false);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 4U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], (u32)MACSMC_TEST_AP_IDLE);
	KUNIT_EXPECT_EQ(test, ctx->seen[1], (u32)MACSMC_TEST_AP_ON);
	KUNIT_EXPECT_EQ(test, ctx->seen[2], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[3], SMC_KEY(MBSW));
}

/* MBSW reads ctx->record, MSLD reads closed. */
static int macsmc_test_lid_read(struct apple_smc *smc, smc_key key, void *buf, size_t size)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = key;
	memset(buf, 0, size);
	if (key == SMC_KEY(MBSW) && size == sizeof(ctx->record))
		put_unaligned_le64(ctx->record, buf);
	else if (key == SMC_KEY(MSLD))
		*(u8 *)buf = 1;
	return size;
}

static void macsmc_lid_wake_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);
	ctx->result = 4;

	/* The lid alone: MSLD is read last, after macOS's own order. */
	ctx->record = BIT_ULL(10);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 5U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], (u32)MACSMC_TEST_AP_ON);
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[2], SMC_KEY(MBSW));
	KUNIT_EXPECT_EQ(test, ctx->seen[3], SMC_KEY(waka));
	KUNIT_EXPECT_EQ(test, ctx->seen[4], SMC_KEY(MSLD));

	/* The lid with anything else is a normal wake: the lid is still read, for the display. */
	ctx->seen_count = 0;
	ctx->record = BIT_ULL(10) | BIT_ULL(0);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 5U);
	KUNIT_EXPECT_EQ(test, ctx->seen[4], SMC_KEY(MSLD));
	if (IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		KUNIT_EXPECT_EQ(test, apple_sleep_lid_closed_at_wake(), 1);
}

static void macsmc_wake_reason_test(struct kunit *test)
{
	static const struct apple_smc_wake_reason j714s[] = {
		{ 8, "lid" }, { 9, "sdconn" }, { 13, "wifibt" }, { }
	};
	struct macsmc_test_context *ctx = test->priv;
	char names[128];

	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_names(&ctx->smc, 0, names, sizeof(names)), 0);
	KUNIT_EXPECT_STREQ(test, names, "");

	/* A bit with no name is left out. */
	apple_smc_wake_reason_names(&ctx->smc, BIT_ULL(23) | BIT_ULL(42) | BIT_ULL(1), names,
				    sizeof(names));
	KUNIT_EXPECT_STREQ(test, names, "wifibt USB-C_plug");

	/* A board that names none: nothing is recognised, and nothing guessed. */
	ctx->smc.wake_reasons = apple_smc_no_wake_reasons;
	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_names(&ctx->smc, ~0ULL, names, sizeof(names)),
			0);
	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_bit(&ctx->smc, "lid"), -1);
	ctx->smc.wake_record = BIT_ULL(10);
	KUNIT_EXPECT_FALSE(test, apple_smc_woken_for(&ctx->smc, "lid"));
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(42)));

	/* Another board's numbering, here the J714s's: its lid at bit 8, its SD reader at bit 9. */
	ctx->smc.wake_reasons = j714s;
	apple_smc_wake_reason_names(&ctx->smc, BIT_ULL(8) | BIT_ULL(9) | BIT_ULL(10) | BIT_ULL(13),
				    names, sizeof(names));
	KUNIT_EXPECT_STREQ(test, names, "lid sdconn wifibt");
	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_bit(&ctx->smc, "lid"), 8);
	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_bit(&ctx->smc, "wifibt"), 13);
}

static void macsmc_port_reasons_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	/* The debug link's cut: USB-C_plug, acdetach, or both. */
	KUNIT_EXPECT_TRUE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(42)));
	KUNIT_EXPECT_TRUE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(41) | BIT_ULL(42)));
	/* Anything else, with it or alone, is a real wake. */
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, 0));
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(42) | BIT_ULL(0)));
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(42) | BIT_ULL(10)));
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(23)));
	KUNIT_EXPECT_FALSE(test, apple_smc_port_reasons_only(&ctx->smc, BIT_ULL(43)));
}

/*
 * The SMC's first message may come as soon as its endpoint is started: the
 * state the probe sets up before the RTKit is enough to take it.
 */
static void macsmc_early_message_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct resource sram = DEFINE_RES_MEM(0x10000, SMC_SHMEM_SIZE);
	struct apple_smc *smc;

	smc = kunit_kzalloc(test, sizeof(*smc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, smc);
	apple_smc_init_state(smc);
	smc->sram = &sram;
	smc->sram_base = (void __iomem *)ctx->shmem;

	KUNIT_EXPECT_EQ(test, smc->boot_stage, APPLE_SMC_BOOTING);
	KUNIT_EXPECT_FALSE(test, completion_done(&smc->init_done));

	KUNIT_EXPECT_TRUE(test, apple_smc_rtkit_recv_early(smc, SMC_ENDPOINT, sram.start));
	KUNIT_EXPECT_EQ(test, smc->boot_stage, APPLE_SMC_INITIALIZED);
	KUNIT_EXPECT_TRUE(test, completion_done(&smc->init_done));
	KUNIT_EXPECT_PTR_EQ(test, smc->shmem.iomem, smc->sram_base);
}

static struct device *macsmc_test_attach_dev(struct kunit *test,
					     struct macsmc_test_context *ctx)
{
	struct device *dev = kunit_device_register(test, "macsmc-test");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev_set_drvdata(dev, &ctx->smc);
	ctx->smc.dev = dev;
	return dev;
}

static void macsmc_wktp_probe_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	const u8 ro_wire[] = { 1, 'u', 'i', '8', ' ', APPLE_SMC_READABLE };
	const u8 wide_wire[] = { 2, 'u', 'i', '1', '6',
				 APPLE_SMC_READABLE | APPLE_SMC_WRITABLE };
	const u8 valid_wire[] = { 1, 'u', 'i', '8', ' ',
				  APPLE_SMC_READABLE | APPLE_SMC_WRITABLE |
				  APPLE_SMC_FUNCTION };

	macsmc_test_attach_dev(test, ctx);

	/* Absent WKTP leaves has_wktp clear and issues no write. */
	ctx->result = -EIO;
	apple_smc_probe_wktp(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, ctx->smc.has_wktp);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);

	/* Read-only or wrong-sized WKTP is ignored. */
	ctx->result = 0;
	ctx->calls = 0;
	memcpy(ctx->shmem, ro_wire, sizeof(ro_wire));
	apple_smc_probe_wktp(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, ctx->smc.has_wktp);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);

	ctx->calls = 0;
	memcpy(ctx->shmem, wide_wire, sizeof(wide_wire));
	apple_smc_probe_wktp(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, ctx->smc.has_wktp);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);

	/* Valid 1-byte writable WKTP enables tracking and writes full wake (0). */
	ctx->calls = 0;
	memcpy(ctx->shmem, valid_wire, sizeof(valid_wire));
	apple_smc_probe_wktp(&ctx->smc);
	KUNIT_EXPECT_TRUE(test, ctx->smc.has_wktp);
	KUNIT_EXPECT_EQ(test, ctx->calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u8));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WAKE_TYPE_FULL);
}

static void macsmc_wktp_full_wake_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	pm_suspend_clear_flags();

	/* Without WKTP capability, complete() issues no write. */
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);

	/* Full wake writes WKTP = 0 to exit Silent Running / Power Nap. */
	ctx->smc.has_wktp = true;
	ctx->shmem[0] = 0xa5;
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u8));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WAKE_TYPE_FULL);
}

static void macsmc_wktp_dark_wake_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP disabled");

	ctx->smc.has_wktp = true;
	ctx->smc.wake_silent = true;
	pm_suspend_clear_flags();
	pm_set_dark_wake();
	apple_smc_complete(dev);
	pm_suspend_clear_flags();

	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->smc.wake_silent);
}

static bool macsmc_test_smc_woke_alone;

static bool macsmc_test_wake_smc_only(void)
{
	return macsmc_test_smc_woke_alone;
}

static void macsmc_dark_wake_no_policy_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP or CONFIG_APPLE_SOC_SLEEP disabled");

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);
	kunit_activate_static_stub(test, apple_sleep_wake_smc_only,
				   macsmc_test_wake_smc_only);
	ctx->result = 4;

	/* Combined wake (PMGR reported non-SMC source too): must stay a full wake. */
	macsmc_test_smc_woke_alone = false;
	pm_suspend_clear_flags();
	ctx->smc.wake_silent = true;
	ctx->calls = 0;
	ctx->record = BIT_ULL(42);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);
	KUNIT_EXPECT_FALSE(test, ctx->smc.wake_silent);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WKTP_AWAKE);

	/* SMC-only USB-C_plug without sleep_policy triggers dark wake and keeps WKTP silent. */
	macsmc_test_smc_woke_alone = true;
	pm_suspend_clear_flags();
	ctx->smc.wake_silent = true;
	ctx->calls = 0;
	ctx->record = BIT_ULL(42);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->smc.wake_silent);

	/* Reaching SMC_DARK_WAKES_MAX forces a full wake and restores WKTP. */
	pm_suspend_clear_flags();
	ctx->smc.dark_wakes = SMC_DARK_WAKES_MAX;
	ctx->calls = 0;
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	KUNIT_EXPECT_FALSE(test, ctx->smc.wake_silent);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WKTP_AWAKE);

	macsmc_test_smc_woke_alone = false;
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);
	pm_suspend_clear_flags();
}

static const struct apple_sleep_smc_policy macsmc_test_policy;

/* Only a number: nothing in these tests requests or consumes the interrupt. */
static unsigned int macsmc_test_wake_irq(const struct apple_smc *smc)
{
	return 77;
}

/* The same rule on every board: only the bits' numbers come from its device tree. */
static void macsmc_dark_wake_rule_test(struct kunit *test)
{
	static const struct apple_smc_wake_reason j775d[] = {
		{ 0, "pwrbtn" }, { 9, "sdconn" }, { 12, "enet" }, { 13, "wifibt" }, { 35, "usb3" },
		{ 40, "USB-C_plug" }, { 41, "USB2_plug" }, { 42, "USB2_wake" }, { 43, "aupo" },
		{ 48, "rtc" }, { }
	};
	static const struct {
		const struct apple_smc_wake_reason *reasons;
		u64 record;
		bool dark;
	} cases[] = {
		{ macsmc_test_j700_reasons, BIT_ULL(42), true },
		{ macsmc_test_j700_reasons, BIT_ULL(23), true },
		{ macsmc_test_j700_reasons, BIT_ULL(23) | BIT_ULL(42), false },
		{ macsmc_test_j700_reasons, BIT_ULL(13), false },
		{ macsmc_test_j700_reasons, BIT_ULL(0), false },
		{ macsmc_test_j700_reasons, BIT_ULL(10), false },
		{ macsmc_test_j700_reasons, BIT_ULL(18), false },
		{ macsmc_test_j700_reasons, 0, false },
		{ j775d, BIT_ULL(40), true },
		{ j775d, BIT_ULL(13), true },
		{ j775d, BIT_ULL(42), false },
		{ j775d, BIT_ULL(23), false },
		/* A board that names none: every wake is a full one. */
		{ apple_smc_no_wake_reasons, BIT_ULL(42), false },
		{ apple_smc_no_wake_reasons, BIT_ULL(23), false },
	};
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev;
	int i;

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP or CONFIG_APPLE_SOC_SLEEP disabled");

	dev = macsmc_test_attach_dev(test, ctx);
	kunit_activate_static_stub(test, apple_sleep_wake_smc_only, macsmc_test_wake_smc_only);
	kunit_activate_static_stub(test, apple_smc_wake_irq, macsmc_test_wake_irq);
	macsmc_test_smc_woke_alone = true;
	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		bool dark = cases[i].dark;

		pm_suspend_clear_flags();
		apple_sleep_reset_wake_state();
		ctx->smc.dark_wakes = 0;
		ctx->smc.radio_dark_wakes = 0;
		ctx->smc.wake_reasons = cases[i].reasons;
		ctx->smc.wake_record = cases[i].record;
		apple_smc_dark_wake(&ctx->smc);
		KUNIT_EXPECT_EQ_MSG(test, pm_dark_wake(), dark, "case %d", i);
		KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, dark ? 1U : 0U);
#ifdef CONFIG_SUSPEND
		KUNIT_EXPECT_EQ(test, pm_dark_wake_irq, dark ? 77U : 0U);
#endif
	}

	/* USB-C_plug's ends if a port reports a cable, the radio's doesn't. */
	for (i = 0; i < 2; i++) {
		pm_suspend_clear_flags();
		pm_wakeup_clear(0);
		apple_sleep_reset_wake_state();
		ctx->smc.dark_wakes = 0;
		ctx->smc.radio_dark_wakes = 0;
		ctx->smc.wake_reasons = cases[i].reasons;
		ctx->smc.wake_record = cases[i].record;
		apple_smc_dark_wake(&ctx->smc);
		KUNIT_EXPECT_EQ(test, ctx->smc.radio_dark_wakes, i == 1 ? 1U : 0U);
		apple_sleep_plug_changed(dev);
		pm_end_dark_wake();
		KUNIT_EXPECT_EQ(test, pm_dark_wake(), i == 1);
	}

	/* With a radio wake armed, wifibt is a full wake and USB-C_plug still a dark one. */
	pm_suspend_clear_flags();
	pm_wakeup_clear(0);
	apple_sleep_reset_wake_state();
	apple_sleep_radio_wake_set(APPLE_SLEEP_RADIO_WAKE_WIFI, true);
	ctx->smc.dark_wakes = 0;
	ctx->smc.radio_dark_wakes = 0;
	ctx->smc.wake_reasons = macsmc_test_j700_reasons;
	ctx->smc.wake_record = BIT_ULL(23);
	apple_smc_dark_wake(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);
	ctx->smc.wake_record = BIT_ULL(42);
	apple_smc_dark_wake(&ctx->smc);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 1U);
	KUNIT_EXPECT_EQ(test, ctx->smc.radio_dark_wakes, 0U);
	apple_sleep_radio_wake_set(APPLE_SLEEP_RADIO_WAKE_WIFI, false);

	/* The next wake in a row is a full one, also for the radio with its higher limit. */
	pm_suspend_clear_flags();
	ctx->smc.wake_record = BIT_ULL(23);
	apple_smc_dark_wake(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());

	macsmc_test_smc_woke_alone = false;
	apple_sleep_reset_wake_state();
	pm_wakeup_clear(0);
	pm_suspend_clear_flags();
}

/*
 * Another Mac on USB-C restarts twice in one sleep (J714s): the first wake is dark, the second a
 * full one, and the next sleep starts at the first again. With the driver's own count throughout.
 */
static void macsmc_second_dark_wake_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev;
	int sleep;

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP or CONFIG_APPLE_SOC_SLEEP disabled");

	dev = macsmc_test_attach_dev(test, ctx);
	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);
	kunit_activate_static_stub(test, apple_sleep_wake_smc_only,
				   macsmc_test_wake_smc_only);
	ctx->result = 4;
	ctx->record = BIT_ULL(42);
	macsmc_test_smc_woke_alone = true;

	for (sleep = 0; sleep < 2; sleep++) {
		pm_suspend_clear_flags();
		apple_smc_sleep_wake(&ctx->smc, false);
		KUNIT_EXPECT_TRUE(test, pm_dark_wake());
		apple_smc_complete(dev);
		KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 1U);

		pm_suspend_clear_flags(); /* as before the sleep that follows a dark wake */
		apple_smc_sleep_wake(&ctx->smc, false);
		KUNIT_EXPECT_FALSE(test, pm_dark_wake());
		apple_smc_complete(dev);
		KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);
	}

	macsmc_test_smc_woke_alone = false;
	pm_suspend_clear_flags();
}

/*
 * With an SMC sleep policy (T6030): an RTC alarm wake whose record still names the USB-C plug
 * of the wake before it stays a full wake; the SMC alone waking for the plug is still dark.
 */
static void macsmc_dark_wake_policy_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP or CONFIG_APPLE_SOC_SLEEP disabled");

	macsmc_test_attach_dev(test, ctx);
	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);
	kunit_activate_static_stub(test, apple_sleep_wake_smc_only,
				   macsmc_test_wake_smc_only);
	/* The policy path checks its writes (waka, pmVC): they answer 0. */
	ctx->result = 0;
	ctx->smc.sleep_policy = &macsmc_test_policy;

	/* The PMU's RTC alarm woke the SoC; MBSW still names USB-C_plug: a full wake. */
	macsmc_test_smc_woke_alone = false;
	pm_suspend_clear_flags();
	ctx->record = BIT_ULL(42);
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);

	/* The SMC alone woke it for USB-C_plug: a dark wake. */
	macsmc_test_smc_woke_alone = true;
	pm_suspend_clear_flags();
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 1U);

	macsmc_test_smc_woke_alone = false;
	ctx->smc.sleep_policy = NULL;
	ctx->smc.dark_wakes = 0;
	pm_suspend_clear_flags();
}

/* The platform already collected MBSW. An RTC wake cannot reuse its dark vote. */
static void macsmc_stale_rtc_record_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);
	struct apple_smc *smc = &ctx->smc;
	unsigned int calls;

	if (!IS_ENABLED(CONFIG_PM_SLEEP) || !IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP or CONFIG_APPLE_SOC_SLEEP disabled");

	kunit_activate_static_stub(test, apple_sleep_wake_smc_only,
				   macsmc_test_wake_smc_only);
	smc->saved_enabled = true;
	smc->sleep_policy = &macsmc_test_policy;
	smc->wake_record = BIT_ULL(23);
	smc->saved_wake = true;
	smc->woken_done = true;
	smc->woken_mbsw = true;
	smc->dark_wakes = 1;
	smc->radio_dark_wakes = 1;
	macsmc_test_smc_woke_alone = false;
	pm_suspend_clear_flags();
	pm_set_suspend_via_firmware();
	KUNIT_EXPECT_EQ(test, apple_smc_resume_noirq(dev), 0);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	KUNIT_EXPECT_FALSE(test, smc->woken_done);
	KUNIT_EXPECT_FALSE(test, smc->saved_wake);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, __SMC_KEY('p', 'm', 'V', 'C'));
	calls = ctx->calls;

	/* A second resume without a notice cannot borrow the previous scope. */
	macsmc_test_smc_woke_alone = true;
	KUNIT_EXPECT_EQ(test, apple_smc_resume_noirq(dev), 0);
	KUNIT_EXPECT_EQ(test, ctx->calls, calls);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, smc->dark_wakes, 0U);
	KUNIT_EXPECT_EQ(test, smc->radio_dark_wakes, 0U);
	macsmc_test_smc_woke_alone = false;
	pm_suspend_clear_flags();
}

static void macsmc_dark_reentry_abort_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;
	struct device *dev;

	if (!IS_ENABLED(CONFIG_SUSPEND))
		kunit_skip(test, "CONFIG_SUSPEND disabled");

	dev = macsmc_test_attach_dev(test, ctx);
	smc->has_wktp = true;
	for (unsigned int i = 0; i < 2; i++) {
		pm_suspend_clear_flags();
		pm_set_dark_wake();
		smc->wake_silent = true;
		smc->dark_wakes = 1;
		apple_smc_complete(dev);
		apple_smc_pm_notify(&smc->pm_nb, PM_POST_SUSPEND, NULL);
		KUNIT_EXPECT_TRUE(test, smc->wktp_dark_pending);
		KUNIT_EXPECT_EQ(test, ctx->calls, i * 3);

		/* Re-entry warned the SMC, then another consumer vetoed it. */
		pm_suspend_clear_flags();
		smc->sleep_policy = &macsmc_test_policy;
		smc->sleep_warned = true;
		apple_smc_complete(dev);
		apple_smc_pm_notify(&smc->pm_nb, PM_POST_SUSPEND, NULL);
		KUNIT_EXPECT_EQ(test, ctx->calls, i * 3 + 3);
		KUNIT_EXPECT_EQ(test, ctx->seen[i * 3], SMC_KEY(waka));
		KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
		KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WAKE_TYPE_FULL);
		KUNIT_EXPECT_FALSE(test, smc->sleep_warned);
		KUNIT_EXPECT_FALSE(test, smc->wktp_dark_pending);
		KUNIT_EXPECT_FALSE(test, smc->wake_silent);
		KUNIT_EXPECT_EQ(test, smc->dark_wakes, 0U);
	}
}

static void macsmc_wktp_dark_wake_post_suspend_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP disabled");

	/*
	 * Dark wake preserves wake_silent and defers WKTP restore; if the next
	 * suspend prepare fails before SMC, PM_POST_SUSPEND must restore WKTP
	 * and reset dark-wake counters without needing a second .complete().
	 */
	ctx->smc.has_wktp = true;
	ctx->smc.wake_silent = true;
	ctx->smc.dark_wakes = 2;
	ctx->smc.radio_dark_wakes = 1;
	pm_suspend_clear_flags();
	pm_set_dark_wake();
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
	KUNIT_EXPECT_TRUE(test, ctx->smc.wake_silent);
	KUNIT_EXPECT_TRUE(test, ctx->smc.wktp_dark_pending);

	pm_suspend_clear_flags();
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WAKE_TYPE_FULL);
	KUNIT_EXPECT_FALSE(test, ctx->smc.wake_silent);
	KUNIT_EXPECT_FALSE(test, ctx->smc.wktp_dark_pending);
	KUNIT_EXPECT_EQ(test, ctx->smc.dark_wakes, 0U);
	KUNIT_EXPECT_EQ(test, ctx->smc.radio_dark_wakes, 0U);

	/* Repeated PM_POST_SUSPEND is a no-op once unwound. */
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);

	/* wake_silent without has_wktp still unwinds through apple_smc_wake_full(). */
	ctx->calls = 0;
	ctx->smc.has_wktp = false;
	ctx->smc.wake_silent = true;
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY(WKTP));
	KUNIT_EXPECT_EQ(test, ctx->last_write_byte, (u8)SMC_WKTP_AWAKE);
	KUNIT_EXPECT_FALSE(test, ctx->smc.wake_silent);

	/* Quarantined SMC keeps WKTP untouched in PM_POST_SUSPEND too. */
	ctx->calls = 0;
	ctx->smc.has_wktp = true;
	ctx->smc.wktp_dark_pending = true;
	ctx->smc.wake_silent = true;
	ctx->smc.saved_enabled = true;
	ctx->smc.saved_recovery = true;
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
}

static void macsmc_wktp_quarantined_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	pm_suspend_clear_flags();
	ctx->smc.has_wktp = true;
	ctx->smc.saved_enabled = true;
	ctx->smc.saved_recovery = true;

	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);

	ctx->smc.saved_recovery = false;
	ctx->smc.saved_fault = -EIO;
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
}

static void macsmc_saved_late_notice_test(struct kunit *test)
{
	static const char t8132_compat[] = "apple,t8132-smc\0apple,t8103-smc";
	static const char t8142_compat[] = "apple,t8142-smc\0apple,t8103-smc";
	static const char t6041_compat[] = "apple,t6041-smc\0apple,t8103-smc";
	static const char t6050_compat[] = "apple,t6050-smc";
	static const char t8103_compat[] = "apple,t8103-smc\0apple,smc";
	static const char t8112_compat[] = "apple,t8112-smc\0apple,smc";
	static const char t8112_legacy_compat[] = "apple,t8112-smc\0apple,t8103-smc";
	static const char t6020_compat[] = "apple,t6020-smc\0apple,t8103-smc";
	struct property prop_late = {
		.name = "apple,sleep-late-notice",
	};
	struct property prop_compat = {
		.name = "compatible",
		.value = (void *)t8132_compat,
		.length = sizeof(t8132_compat),
	};
	struct device_node np = {
		.properties = &prop_compat,
	};

	/*
	 * Newer SoCs without apple,sleep-late-notice must stay on the standard
	 * transport even when apple,t8103-smc is listed as a fallback.
	 */
	KUNIT_EXPECT_FALSE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t8142_compat;
	prop_compat.length = sizeof(t8142_compat);
	KUNIT_EXPECT_FALSE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t6041_compat;
	prop_compat.length = sizeof(t6041_compat);
	KUNIT_EXPECT_FALSE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t6050_compat;
	prop_compat.length = sizeof(t6050_compat);
	KUNIT_EXPECT_FALSE(test, apple_smc_saved_late_notice(&np));

	/*
	 * Legacy gen-1 DTBs without apple,sleep-late-notice still select the
	 * late-notice saved transport via their most-specific compatible.
	 */
	prop_compat.value = (void *)t8103_compat;
	prop_compat.length = sizeof(t8103_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t8112_compat;
	prop_compat.length = sizeof(t8112_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t8112_legacy_compat;
	prop_compat.length = sizeof(t8112_legacy_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t6020_compat;
	prop_compat.length = sizeof(t6020_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	/* Paired DTBs carrying apple,sleep-late-notice select it explicitly. */
	prop_compat.next = &prop_late;
	prop_compat.value = (void *)t8142_compat;
	prop_compat.length = sizeof(t8142_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t8132_compat;
	prop_compat.length = sizeof(t8132_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	prop_compat.value = (void *)t8103_compat;
	prop_compat.length = sizeof(t8103_compat);
	KUNIT_EXPECT_TRUE(test, apple_smc_saved_late_notice(&np));

	KUNIT_EXPECT_FALSE(test, apple_smc_saved_late_notice(NULL));
}

static void macsmc_telemetry_only_test(struct kunit *test)
{
	static const char t8152_compat[] = "apple,t8152-smc";
	static const char t6050_compat[] = "apple,t6050-smc";
	static const char t8142_compat[] = "apple,t8142-smc\0apple,t8103-smc";
	struct property prop_notify = {
		.name = "apple,notifications",
	};
	struct property prop_compat = {
		.name = "compatible",
		.value = (void *)t8152_compat,
		.length = sizeof(t8152_compat),
	};
	struct device_node np = {
		.properties = &prop_compat,
	};

	/* T8152 stays telemetry-only unless apple,notifications is present. */
	KUNIT_EXPECT_TRUE(test, apple_smc_telemetry_only(&np));

	prop_compat.next = &prop_notify;
	KUNIT_EXPECT_FALSE(test, apple_smc_telemetry_only(&np));

	/* Other SoCs are never restricted to telemetry-only. */
	prop_compat.next = NULL;
	prop_compat.value = (void *)t6050_compat;
	prop_compat.length = sizeof(t6050_compat);
	KUNIT_EXPECT_FALSE(test, apple_smc_telemetry_only(&np));

	prop_compat.value = (void *)t8142_compat;
	prop_compat.length = sizeof(t8142_compat);
	KUNIT_EXPECT_FALSE(test, apple_smc_telemetry_only(&np));

	KUNIT_EXPECT_FALSE(test, apple_smc_telemetry_only(NULL));
}

static void macsmc_wifibt_wake_bit_test(struct kunit *test)
{
	static const struct apple_smc_wake_reason no_wifibt[] = {
		{ 8, "lid" }, { }
	};
	static const struct apple_smc_wake_reason with_wifibt[] = {
		{ 8, "lid" }, { 13, "wifibt" }, { }
	};
	struct macsmc_test_context *ctx = test->priv;

	/* Missing "wifibt" entry must not shift by -1 or spuriously match bit 63. */
	ctx->smc.wake_reasons = no_wifibt;
	KUNIT_EXPECT_EQ(test, apple_smc_wake_reason_bit(&ctx->smc, "wifibt"), -1);
	KUNIT_EXPECT_FALSE(test, apple_smc_wake_reason_set(&ctx->smc,
							   BIT_ULL(63), "wifibt"));
	KUNIT_EXPECT_FALSE(test, apple_smc_wake_reason_set(&ctx->smc,
							   U64_MAX, "wifibt"));

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);
	ctx->result = 4;
	ctx->record = BIT_ULL(63);
	apple_smc_sleep_wake(&ctx->smc, false);
	if (IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		KUNIT_EXPECT_EQ(test, apple_sleep_radio_woke(), 0);

	/* Present "wifibt" bit matches only when that bit is set. */
	ctx->smc.wake_reasons = with_wifibt;
	KUNIT_EXPECT_TRUE(test, apple_smc_wake_reason_set(&ctx->smc,
							  BIT_ULL(13), "wifibt"));
	KUNIT_EXPECT_FALSE(test, apple_smc_wake_reason_set(&ctx->smc,
							   BIT_ULL(8), "wifibt"));
	KUNIT_EXPECT_FALSE(test, apple_smc_wake_reason_set(&ctx->smc,
							   BIT_ULL(63), "wifibt"));
}

/* The board's table says whether the SMC relays the radio's wake. */
static void macsmc_radio_wake_relay_test(struct kunit *test)
{
	static const struct apple_smc_wake_reason no_wifibt[] = {
		{ 8, "lid" }, { }
	};
	static const struct apple_smc_wake_reason with_wifibt[] = {
		{ 8, "lid" }, { 13, "wifibt" }, { }
	};
	struct macsmc_test_context *ctx = test->priv;

	ctx->smc.wake_reasons = apple_smc_no_wake_reasons;
	KUNIT_EXPECT_FALSE(test, apple_smc_radio_wake_relay(&ctx->smc));

	ctx->smc.wake_reasons = no_wifibt;
	KUNIT_EXPECT_FALSE(test, apple_smc_radio_wake_relay(&ctx->smc));

	ctx->smc.wake_reasons = with_wifibt;
	KUNIT_EXPECT_TRUE(test, apple_smc_radio_wake_relay(&ctx->smc));
}

static void macsmc_sleep_pmvc_refused_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP disabled");

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_lid_read);

	/* 1. Refused in sleep commit (AP idle notice fails): restore in .complete(). */
	ctx->smc.sleep_pmvc_set = true;
	ctx->smc.sleep_pmvc = 0x101;
	ctx->ap_power_result = -ETIME;
	ctx->result = 0;
	pm_suspend_clear_flags();

	KUNIT_EXPECT_EQ(test, apple_smc_sleep_commit(&ctx->smc), -ETIME);
	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_pmvc_written);

	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	apple_smc_complete(dev);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u32));
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);

	/* 2. Refused after ap_notified: apple_smc_sleep_wake() restores pmVC once. */
	ctx->ap_power_result = 0;
	ctx->seen_count = 0;
	pm_suspend_clear_flags();

	KUNIT_EXPECT_EQ(test, apple_smc_sleep_commit(&ctx->smc), 0);
	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_pmvc_written);

	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	ctx->record = 0;
	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u32));
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);

	ctx->calls = 0;
	apple_smc_complete(dev);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);

	/* 3. Real firmware wake (even dark wake) clears the flag without writing pmVC. */
	ctx->smc.sleep_pmvc_written = true;
	ctx->calls = 0;
	ctx->last_write_key = 0;
	pm_suspend_clear_flags();
	pm_set_resume_via_firmware();
	pm_set_dark_wake();
	apple_smc_sleep_wake(&ctx->smc, true);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_NE(test, ctx->last_write_key, SMC_KEY_PMVC);

	ctx->calls = 0;
	pm_suspend_clear_flags();
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);

	/* 4. Transport error on first restore keeps pending state for later cleanup hook. */
	ctx->smc.sleep_pmvc_written = true;
	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	ctx->record = 0;
	ctx->result = -ETIMEDOUT;
	pm_suspend_clear_flags();

	apple_smc_sleep_wake(&ctx->smc, false);
	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);

	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	ctx->result = 0;
	apple_smc_complete(dev);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u32));
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);

	ctx->calls = 0;
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);

	/* 5. Transport error in .complete() retries cleanly in PM_POST_SUSPEND. */
	ctx->smc.sleep_pmvc_written = true;
	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	ctx->result = -ETIMEDOUT;
	pm_suspend_clear_flags();

	apple_smc_complete(dev);
	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);

	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	ctx->result = 0;
	apple_smc_pm_post_suspend(&ctx->smc);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, ctx->last_write_size, sizeof(u32));
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);
}

static int macsmc_test_saved_write(struct apple_smc *smc, smc_key key,
				   const void *buf, size_t size)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	KUNIT_EXPECT_TRUE(kunit_get_current_test(), mutex_is_locked(&smc->mutex));
	ctx->calls++;
	ctx->last_write_key = key;
	ctx->last_write_size = size;
	if (size <= sizeof(ctx->shmem))
		memcpy(ctx->shmem, buf, size);
	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = key;
	/* Stop at MBSE=slpa so the test does not touch RTKit hardware. */
	if (key == SMC_KEY(MBSE))
		return -ETIME;
	return ctx->result;
}

static void macsmc_sleep_after_peers_pmvc_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct device *dev = macsmc_test_attach_dev(test, ctx);
	unsigned long flags;
	u64 sent, ack;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP disabled");

	kunit_activate_static_stub(test, apple_smc_saved_write, macsmc_test_saved_write);

	/* Deferred-notice non-gen1 path (T8142): writes pmVC then MBSE=slpa (no WKTP). */
	ctx->smc.sleep_pmvc_set = true;
	ctx->smc.sleep_pmvc = 0x100;
	ctx->smc.saved_scope = true;
	ctx->smc.sleep_warned = true;
	ctx->smc.ap_notified = false;
	ctx->result = 0;
	ctx->calls = 0;
	ctx->seen_count = 0;
	pm_suspend_clear_flags();

	mutex_lock(&ctx->smc.mutex);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_after_peers(&ctx->smc, &sent, &ack), -ETIME);
	local_irq_restore(flags);
	mutex_unlock(&ctx->smc.mutex);

	KUNIT_EXPECT_TRUE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(MBSE));

	/* Failed slpa rolls back pmVC to awake (0) in .complete(). */
	ctx->smc.saved_scope = false;
	ctx->smc.sleep_warned = false;
	ctx->calls = 0;
	ctx->last_write_key = 0;
	ctx->last_write_size = 0;
	apple_smc_complete(dev);
	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_write_key, SMC_KEY_PMVC);
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), SMC_PMVC_AWAKE);

	/* Without apple,sleep-pmvc, goes straight to MBSE=slpa. */
	ctx->smc.sleep_pmvc_set = false;
	ctx->smc.saved_scope = true;
	ctx->smc.sleep_warned = true;
	ctx->calls = 0;
	ctx->seen_count = 0;

	mutex_lock(&ctx->smc.mutex);
	local_irq_save(flags);
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_after_peers(&ctx->smc, &sent, &ack), -ETIME);
	local_irq_restore(flags);
	mutex_unlock(&ctx->smc.mutex);

	KUNIT_EXPECT_FALSE(test, ctx->smc.sleep_pmvc_written);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 1U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(MBSE));
}

struct macsmc_noirq_worker_ctx {
	struct kunit *test;
	struct apple_smc *smc;
	struct completion ready;
	struct completion go;
	struct completion done;
	int err;
};

static int macsmc_noirq_worker_fn(void *data)
{
	struct macsmc_noirq_worker_ctx *w = data;
	u8 val = 1;
	int i;

	current->kunit_test = w->test;
	complete(&w->ready);
	wait_for_completion(&w->go);
	for (i = 0; i < 64; i++) {
		int ret = apple_smc_write_noirq(w->smc, SMC_KEY(TEST), &val, sizeof(val));

		if (ret < 0 && !w->err)
			w->err = ret;
	}
	current->kunit_test = NULL;
	complete(&w->done);
	return 0;
}

static void macsmc_write_noirq_polled_refcount_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct macsmc_noirq_worker_ctx workers[2];
	struct task_struct *tasks[2];
	u8 val = 1;
	int i;

	ctx->result = sizeof(val);
	ctx->require_polled = true;
	atomic_set(&ctx->polled_missing, 0);

	/*
	 * Simulate two overlapping noirq writers: caller B enables polled mode
	 * before caller A finishes and disables it. Caller B's subsequent write
	 * must still execute in polled mode.
	 */
	apple_smc_set_polled(&ctx->smc, true);
	KUNIT_EXPECT_EQ(test, ctx->smc.polled_count, 1U);

	KUNIT_EXPECT_EQ(test,
			apple_smc_write_noirq(&ctx->smc, SMC_KEY(TEST), &val, sizeof(val)),
			(int)sizeof(val));
	KUNIT_EXPECT_EQ(test, ctx->last_polled_count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->smc.polled_count, 1U);

	KUNIT_EXPECT_EQ(test,
			apple_smc_write(&ctx->smc, SMC_KEY(TEST), &val, sizeof(val)),
			(int)sizeof(val));
	KUNIT_EXPECT_EQ(test, ctx->last_polled_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->polled_missing), 0);

	apple_smc_set_polled(&ctx->smc, false);
	KUNIT_EXPECT_EQ(test, ctx->smc.polled_count, 0U);

	/* Exercise concurrent apple_smc_write_noirq() callers across threads. */
	for (i = 0; i < ARRAY_SIZE(workers); i++) {
		workers[i].test = test;
		workers[i].smc = &ctx->smc;
		workers[i].err = 0;
		init_completion(&workers[i].ready);
		init_completion(&workers[i].go);
		init_completion(&workers[i].done);
		tasks[i] = kthread_create(macsmc_noirq_worker_fn, &workers[i],
					  "macsmc-noirq-%d", i);
		KUNIT_ASSERT_FALSE(test, IS_ERR(tasks[i]));
		get_task_struct(tasks[i]);
		wake_up_process(tasks[i]);
		KUNIT_ASSERT_NE(test,
				wait_for_completion_timeout(&workers[i].ready,
							    msecs_to_jiffies(1000)),
				0UL);
	}

	for (i = 0; i < ARRAY_SIZE(workers); i++)
		complete(&workers[i].go);

	for (i = 0; i < ARRAY_SIZE(workers); i++) {
		KUNIT_EXPECT_NE(test,
				wait_for_completion_timeout(&workers[i].done,
							    msecs_to_jiffies(5000)),
				0UL);
		kthread_stop(tasks[i]);
		put_task_struct(tasks[i]);
		KUNIT_EXPECT_EQ(test, workers[i].err, 0);
	}

	KUNIT_EXPECT_EQ(test, atomic_read(&ctx->polled_missing), 0);
	KUNIT_EXPECT_EQ(test, ctx->smc.polled_count, 0U);
}

struct macsmc_thermal_test_sub {
	struct notifier_block nb;
	unsigned int calls;
	unsigned long last_event;
};

static int macsmc_thermal_test_cb(struct notifier_block *nb, unsigned long event, void *data)
{
	struct macsmc_thermal_test_sub *sub =
		container_of(nb, struct macsmc_thermal_test_sub, nb);

	sub->calls++;
	sub->last_event = event;
	return NOTIFY_OK;
}

static void macsmc_thermal_sleep_syslog_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct macsmc_thermal_test_sub sub = {
		.nb.notifier_call = macsmc_thermal_test_cb,
	};

	KUNIT_ASSERT_EQ(test, apple_smc_register_thermal_notifier(&sub.nb), 0);

	/* Unrelated SMC syslog messages must not trigger thermal pressure cut. */
	apple_smc_rtkit_syslog_rx(&ctx->smc, "power.cpp:42", "charger connected");
	KUNIT_EXPECT_EQ(test, sub.calls, 0U);

	/* Both the truncated ThermalPressureCC line and systemctl sleep OS (1) notify. */
	apple_smc_rtkit_syslog_rx(&ctx->smc, "ermalPressureCC.cpp:102",
				  "SMC Thermal pressure initiated Sleep");
	KUNIT_EXPECT_EQ(test, sub.calls, 1U);
	KUNIT_EXPECT_EQ(test, sub.last_event, APPLE_SMC_THERMAL_SLEEP_DEMAND);

	apple_smc_rtkit_syslog_rx(&ctx->smc, "systemctl.cpp:128",
				  "systemctl: sleep OS (1)");
	KUNIT_EXPECT_EQ(test, sub.calls, 2U);
	KUNIT_EXPECT_EQ(test, sub.last_event, APPLE_SMC_THERMAL_SLEEP_DEMAND);

	KUNIT_EXPECT_EQ(test, apple_smc_unregister_thermal_notifier(&sub.nb), 0);
}

static struct kunit_case macsmc_parser_cases[] = {
	KUNIT_CASE(macsmc_radio_wake_relay_test),
	KUNIT_CASE(macsmc_key_info_lock_test),
	KUNIT_CASE(macsmc_write_noirq_polled_refcount_test),
	KUNIT_CASE(macsmc_thermal_sleep_syslog_test),
	KUNIT_CASE(macsmc_key_index_test),
	KUNIT_CASE(macsmc_key_error_test),
	KUNIT_CASE(macsmc_short_value_test),
	KUNIT_CASE(macsmc_fixed_value_short_reply_test),
	KUNIT_CASE(macsmc_warning_retry_test),
	KUNIT_CASE(macsmc_managed_cancel_test),
	KUNIT_CASE(macsmc_managed_finish_test),
	KUNIT_CASE(macsmc_managed_late_unarmed_test),
	KUNIT_CASE(macsmc_value_test),
	KUNIT_CASE(macsmc_request_bounds_test),
	KUNIT_CASE(macsmc_sram_value_test),
	KUNIT_CASE(macsmc_key_info_test),
	KUNIT_CASE(macsmc_sleep_order_test),
	KUNIT_CASE(macsmc_sleep_warn_late_test),
	KUNIT_CASE(macsmc_sleep_refused_test),
	KUNIT_CASE(macsmc_sleep_pmvc_refused_test),
	KUNIT_CASE(macsmc_sleep_after_peers_pmvc_test),
	KUNIT_CASE(macsmc_notice_test),
	KUNIT_CASE(macsmc_lid_wake_test),
	KUNIT_CASE(macsmc_wake_reason_test),
	KUNIT_CASE(macsmc_wifibt_wake_bit_test),
	KUNIT_CASE(macsmc_port_reasons_test),
	KUNIT_CASE(macsmc_early_message_test),
	KUNIT_CASE(macsmc_wktp_probe_test),
	KUNIT_CASE(macsmc_wktp_full_wake_test),
	KUNIT_CASE(macsmc_wktp_dark_wake_test),
	KUNIT_CASE(macsmc_wktp_dark_wake_post_suspend_test),
	KUNIT_CASE(macsmc_dark_wake_no_policy_test),
	KUNIT_CASE(macsmc_dark_wake_rule_test),
	KUNIT_CASE(macsmc_second_dark_wake_test),
	KUNIT_CASE(macsmc_dark_wake_policy_test),
	KUNIT_CASE(macsmc_stale_rtc_record_test),
	KUNIT_CASE(macsmc_dark_reentry_abort_test),
	KUNIT_CASE(macsmc_wktp_quarantined_test),
	KUNIT_CASE(macsmc_saved_late_notice_test),
	KUNIT_CASE(macsmc_telemetry_only_test),
	{}
};

static struct kunit_suite macsmc_parser_suite = {
	.name = "macsmc-parser",
	.init = macsmc_test_init,
	.test_cases = macsmc_parser_cases,
};

kunit_test_suite(macsmc_parser_suite);
