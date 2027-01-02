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
	/* The saved lane's outbox, and when an event joins it. */
	u64 outbox[16];
	unsigned int outbox_in, outbox_out;
	u32 event_at_key;
	bool event_before_idle, event_behind_idle;
	/* RTKit took an event out of it. */
	bool event;
	int idle_result;
	/* Sleeps ended for an event that was read. */
	unsigned int ended;
	/* The wait for a quiet port: its steps, and up to which one events come. */
	unsigned int steps, busy_steps;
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
	ctx->smc.boot_stage = APPLE_SMC_INITIALIZED;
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

static void macsmc_test_exit(struct kunit *test)
{
	/* Some tests end between the sleep notice and the wake. */
	apple_sleep_set_smc_look(NULL, NULL);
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

static int macsmc_test_partial_read(struct apple_smc *smc, smc_key key, void *buf, size_t size)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (key != SMC_KEY(MBSW)) {
		memset(buf, 0, size);
		return size;
	}
	if (ctx->result > 0)
		memcpy(buf, ctx->shmem, min_t(size_t, size, ctx->result));
	return ctx->result;
}

static void macsmc_partial_wake_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	u64 mixed = BIT_ULL(42) | BIT_ULL(56);
	bool mbsw;
	int len;

	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_read, macsmc_test_partial_read);
	put_unaligned_le64(mixed, ctx->shmem);
	for (len = 0; len < 8; len++) {
		ctx->result = len;
		ctx->smc.wake_record = BIT_ULL(10);
		mbsw = true;
		KUNIT_EXPECT_EQ(test, apple_smc_notice_on(&ctx->smc, &mbsw, false), -EIO);
		KUNIT_EXPECT_FALSE(test, mbsw);
		KUNIT_EXPECT_EQ(test, ctx->smc.wake_record, 0ULL);
	}

	ctx->result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_smc_notice_on(&ctx->smc, &mbsw, true), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, mbsw);
	ctx->result = 8;
	KUNIT_EXPECT_EQ(test, apple_smc_notice_on(&ctx->smc, &mbsw, false), 0);
	KUNIT_EXPECT_TRUE(test, mbsw);
	KUNIT_EXPECT_EQ(test, ctx->smc.wake_record, mixed);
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

/*
 * An SMC that works through its commands in order. It gets to the first after first_ms, by default
 * only when the driver stopped waiting for it, and to every other one 20 ms after it came or the
 * one before was done.
 */
struct macsmc_test_slow_smc {
	struct apple_smc *smc;
	struct delayed_work work;
	/* Protects all below: the commands come from the test, the replies from the worker too. */
	spinlock_t lock;
	struct {
		u64 msg;
		unsigned long due;
		/* What a write found in the shared buffer. */
		u32 written;
	} cmds[8];
	unsigned int in, out;
	/* When the SMC gets to the first command. */
	unsigned int first_ms;
	/* The first command is never answered. */
	bool lose_first;
	/* The next command can't be sent. */
	bool refuse;
};

#define MACSMC_TEST_LATE_MS	(SMC_TIMEOUT_MS * 3 / 2)

static struct macsmc_test_slow_smc *macsmc_test_slow_smc(void)
{
	return kunit_get_current_test()->priv;
}

/*
 * Carry out the next command, if it is due. A write takes its data from the shared buffer. A
 * read puts its key there and has it in the reply as well.
 */
static bool macsmc_test_slow_step(struct macsmc_test_slow_smc *slow)
{
	void *sram = (__force void *)slow->smc->shmem.iomem;
	u32 key, size = 0;
	u64 msg;

	lockdep_assert_held(&slow->lock);
	if (slow->out == slow->in || time_before(jiffies, slow->cmds[slow->out].due))
		return false;
	msg = slow->cmds[slow->out].msg;
	key = FIELD_GET(SMC_DATA, msg);
	if (FIELD_GET(SMC_MSG, msg) == SMC_MSG_WRITE_KEY) {
		slow->cmds[slow->out].written = get_unaligned((u32 *)sram);
	} else {
		put_unaligned(key, (u32 *)sram);
		size = FIELD_GET(SMC_SIZE, msg);
	}
	if (slow->out++ || !slow->lose_first)
		apple_smc_rtkit_recv_early(slow->smc, SMC_ENDPOINT,
					   FIELD_PREP(SMC_ID, FIELD_GET(SMC_ID, msg)) |
					   FIELD_PREP(SMC_SIZE, size) |
					   FIELD_PREP(SMC_DATA, key));
	return true;
}

/* Have the worker carry out the next command when it is due, or at once if that is past. */
static void macsmc_test_slow_queue(struct macsmc_test_slow_smc *slow)
{
	unsigned long now = jiffies, due = slow->cmds[slow->out].due;

	lockdep_assert_held(&slow->lock);
	mod_delayed_work(system_dfl_wq, &slow->work, time_after(due, now) ? due - now : 0);
}

static void macsmc_test_slow_work(struct work_struct *work)
{
	struct macsmc_test_slow_smc *slow = container_of(to_delayed_work(work),
							 struct macsmc_test_slow_smc, work);

	guard(spinlock_irqsave)(&slow->lock);
	while (macsmc_test_slow_step(slow))
		;
	if (slow->out < slow->in)
		macsmc_test_slow_queue(slow);
}

static int macsmc_test_slow_send(struct apple_smc *smc, u64 msg)
{
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_smc();
	unsigned long due;

	guard(spinlock_irqsave)(&slow->lock);
	if (slow->refuse || slow->in == ARRAY_SIZE(slow->cmds)) {
		slow->refuse = false;
		return -ENOSPC;
	}
	due = jiffies;
	if (slow->out < slow->in && time_after(slow->cmds[slow->in - 1].due, due))
		due = slow->cmds[slow->in - 1].due;
	due += msecs_to_jiffies(slow->in ? 20 : slow->first_ms);
	slow->cmds[slow->in].msg = msg;
	slow->cmds[slow->in++].due = due;
	/* Without the mailbox's interrupt, a reply comes only when it is polled for. */
	if (!smc->polled_count && slow->out + 1 == slow->in)
		macsmc_test_slow_queue(slow);
	return 0;
}

/* One message per poll, as the mailbox has it. */
static void macsmc_test_slow_poll(struct apple_smc *smc)
{
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_smc();

	guard(spinlock_irqsave)(&slow->lock);
	macsmc_test_slow_step(slow);
}

static void macsmc_test_slow_stop(void *data)
{
	struct macsmc_test_slow_smc *slow = data;

	cancel_delayed_work_sync(&slow->work);
}

/* Have the slow SMC answer the commands. The test's own context is gone from test->priv then. */
static struct macsmc_test_slow_smc *macsmc_test_slow_start(struct kunit *test, bool polled)
{
	struct macsmc_test_context *ctx = test->priv;
	struct macsmc_test_slow_smc *slow;
	struct apple_smc *smc = &ctx->smc;

	macsmc_test_attach_dev(test, ctx);
	slow = kunit_kzalloc(test, sizeof(*slow), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slow);
	slow->smc = smc;
	slow->first_ms = MACSMC_TEST_LATE_MS;
	spin_lock_init(&slow->lock);
	INIT_DELAYED_WORK(&slow->work, macsmc_test_slow_work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, macsmc_test_slow_stop, slow), 0);
	test->priv = slow;

	init_completion(&smc->cmd_done);
	smc->boot_stage = APPLE_SMC_INITIALIZED;
	smc->polled_count = polled;
	kunit_deactivate_static_stub(test, apple_smc_cmd_locked);
	kunit_activate_static_stub(test, apple_smc_send, macsmc_test_slow_send);
	kunit_activate_static_stub(test, apple_smc_poll, macsmc_test_slow_poll);
	return slow;
}

static void macsmc_reply_modes(const bool *polled, char *desc)
{
	strscpy(desc, *polled ? "polled" : "interrupt", KUNIT_PARAM_DESC_SIZE);
}

static const bool macsmc_reply_polled[] = { false, true };

KUNIT_ARRAY_PARAM(macsmc_reply, macsmc_reply_polled, macsmc_reply_modes);

/*
 * A command that timed out is still answered, once the SMC gets to it. That reply isn't the
 * next command's, which waits for its own: neither it nor any after it fails.
 */
static void macsmc_late_reply_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;
	u16 value = 0;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x1111, &value), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x2222, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0x2222);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x3333, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0x3333);
	KUNIT_EXPECT_EQ(test, slow->out, 3U);
}

/*
 * The SMC puts a timed-out read's answer into the shared buffer when it gets to it. A write
 * after it leaves the buffer alone until then, and the SMC gets the data that was to be written.
 */
static void macsmc_write_after_late_read_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;
	u64 value;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_read(slow->smc, 0x1111, &value, sizeof(value)),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x2222, 0xcafef00d), 0);
	KUNIT_EXPECT_EQ(test, slow->out, 2U);
	KUNIT_EXPECT_EQ(test, slow->cmds[1].written, 0xcafef00d);
}

/* Likewise for a timed-out write, whose data the SMC has yet to take. */
static void macsmc_write_after_late_write_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x1111, 0x11111111), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x2222, 0x22222222), 0);
	KUNIT_EXPECT_EQ(test, slow->out, 2U);
	KUNIT_EXPECT_EQ(test, slow->cmds[0].written, 0x11111111);
	KUNIT_EXPECT_EQ(test, slow->cmds[1].written, 0x22222222);
}

/*
 * While the timed-out command has no answer, a write is refused and nothing of it reaches the
 * SMC. The reply to a later read shows that the SMC is past that command: writes work again.
 */
static void macsmc_write_after_lost_reply_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;
	u16 value = 0;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	slow->lose_first = true;
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x1111, 0x11111111), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x2222, 0x22222222), -EBUSY);
	KUNIT_EXPECT_EQ(test, slow->in, 1U);

	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x3333, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 0x3333);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x4444, 0x44444444), 0);
	KUNIT_EXPECT_EQ(test, slow->cmds[2].written, 0x44444444);
}

/*
 * A command that couldn't be sent gets no reply. The one still due is the timed-out command's:
 * a write waits for that, and goes ahead once it is there.
 */
static void macsmc_write_after_failed_send_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;
	u16 value = 0;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x1111, &value), -ETIMEDOUT);
	slow->refuse = true;
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x2222, &value), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x3333, 0x33333333), 0);
	KUNIT_EXPECT_EQ(test, slow->out, 2U);
	KUNIT_EXPECT_EQ(test, slow->cmds[1].written, 0x33333333);
}

/* The same, but the late reply is already there, and forgotten, when the send fails. */
static void macsmc_write_after_forgotten_reply_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;
	u16 value = 0;
	int i;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x1111, &value), -ETIMEDOUT);
	for (i = 0; i < 100 && !completion_done(&slow->smc->cmd_done); i++) {
		msleep(20);
		apple_smc_poll(slow->smc);
	}
	KUNIT_ASSERT_TRUE(test, completion_done(&slow->smc->cmd_done));
	slow->refuse = true;
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x2222, &value), -ENOSPC);
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(slow->smc, 0x3333, 0x33333333), 0);
	KUNIT_EXPECT_EQ(test, slow->cmds[1].written, 0x33333333);
}

/*
 * A write that can't be sent now is refused at once: it doesn't wait for a late reply first, and
 * leaves the shared buffer alone.
 */
static void macsmc_write_refused_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;
	struct macsmc_test_slow_smc *slow;
	u16 value = 0;

	slow = macsmc_test_slow_start(test, *(const bool *)test->param_value);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(smc, 0x1111, &value), -ETIMEDOUT);

	smc->ap_notified = true;
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(smc, 0x2222, 0x22222222), -EAGAIN);
	smc->ap_notified = false;
	smc->atomic_mode = true;
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(smc, 0x2222, 0x22222222), -EIO);
	smc->atomic_mode = false;
	smc->boot_stage = APPLE_SMC_ERROR_CRASHED;
	KUNIT_EXPECT_EQ(test, apple_smc_write_u32(smc, 0x2222, 0x22222222), -EIO);

	KUNIT_EXPECT_EQ(test, slow->out, 0U);
	KUNIT_EXPECT_EQ(test, slow->in, 1U);
	KUNIT_EXPECT_EQ(test, get_unaligned((u32 *)ctx->shmem), 0U);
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

static const struct apple_sleep_smc_policy macsmc_test_saved_policy = { .pmvc = 0x101 };

#define MACSMC_TEST_PORT_EVENT	(FIELD_PREP(SMC_DATA, 0x72030100) | SMC_MSG_NOTIFICATION)

static void macsmc_test_saved_put(struct macsmc_test_context *ctx, u64 msg)
{
	/* Interrupts are off here: no assertion, which would end the thread. */
	KUNIT_EXPECT_LT(kunit_get_current_test(), ctx->outbox_in, ARRAY_SIZE(ctx->outbox));
	if (ctx->outbox_in < ARRAY_SIZE(ctx->outbox))
		ctx->outbox[ctx->outbox_in++] = msg;
}

static int macsmc_test_saved_recv(struct apple_smc *smc)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (ctx->outbox_out == ctx->outbox_in)
		return 0;
	/* RTKit keeps what the early handler doesn't take, and remembers that it did. */
	if (!apple_smc_rtkit_recv_early(smc, SMC_ENDPOINT, ctx->outbox[ctx->outbox_out++]))
		ctx->event = true;
	return 1;
}

static int macsmc_test_saved_send(struct apple_smc *smc, u64 msg)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = FIELD_GET(SMC_DATA, msg);
	if (ctx->event_at_key == FIELD_GET(SMC_DATA, msg))
		macsmc_test_saved_put(ctx, MACSMC_TEST_PORT_EVENT);
	macsmc_test_saved_put(ctx, FIELD_PREP(SMC_ID, FIELD_GET(SMC_ID, msg)));
	return 0;
}

static int macsmc_test_saved_ap_idle(struct apple_smc *smc, u64 *sent, u64 *ack)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	if (ctx->seen_count < ARRAY_SIZE(ctx->seen))
		ctx->seen[ctx->seen_count++] = MACSMC_TEST_AP_IDLE;
	if (sent)
		*sent = 1;
	if (ctx->event_before_idle)
		ctx->event = true;
	if (ctx->idle_result)
		return ctx->idle_result;
	if (ack)
		*ack = 2;
	if (ctx->event_behind_idle)
		macsmc_test_saved_put(ctx, MACSMC_TEST_PORT_EVENT);
	return 0;
}

static bool macsmc_test_saved_event(struct apple_smc *smc)
{
	return container_of(smc, struct macsmc_test_context, smc)->event;
}

/* A held scope with the policy's notice still to come, as the sleep driver's .enter finds it. */
static struct apple_smc *macsmc_test_saved_scope(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	if (!smc->dev) {
		macsmc_test_attach_dev(test, ctx);
		kunit_activate_static_stub(test, apple_smc_saved_recv, macsmc_test_saved_recv);
		kunit_activate_static_stub(test, apple_smc_saved_send, macsmc_test_saved_send);
		kunit_activate_static_stub(test, apple_smc_saved_ap_idle,
					   macsmc_test_saved_ap_idle);
		kunit_activate_static_stub(test, apple_smc_saved_event, macsmc_test_saved_event);
	}
	smc->boot_stage = APPLE_SMC_INITIALIZED;
	smc->sleep_policy = &macsmc_test_saved_policy;
	smc->saved_enabled = true;
	smc->saved_scope = true;
	smc->sleep_warned = true;
	smc->saved_committed = false;
	smc->saved_pmvc_sent = false;
	smc->ap_notified = false;
	ctx->outbox_in = 0;
	ctx->outbox_out = 0;
	ctx->event = false;
	ctx->idle_result = 0;
	ctx->event_at_key = 0;
	ctx->event_before_idle = false;
	ctx->event_behind_idle = false;
	ctx->seen_count = 0;
	return smc;
}

static int macsmc_test_saved_run(struct apple_smc *smc, int (*step)(void *data))
{
	unsigned long flags;
	int ret;

	mutex_lock(&smc->mutex);
	local_irq_save(flags);
	ret = step(smc);
	local_irq_restore(flags);
	mutex_unlock(&smc->mutex);
	return ret;
}

static void macsmc_managed_idle_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = macsmc_test_saved_scope(test);
	int ret;

	/* An event in front needs a wake as well as replay on resume. */
	smc->sleep_policy = NULL;
	smc->saved_committed = true;
	ctx->event_before_idle = true;
	mutex_lock(&smc->mutex);
	ret = apple_smc_managed_idle(smc);
	mutex_unlock(&smc->mutex);
	KUNIT_EXPECT_EQ(test, ret, 1);
	KUNIT_EXPECT_TRUE(test, smc->ap_notified);
	KUNIT_EXPECT_TRUE(test, ctx->event);

	/* One behind it must still assert the mailbox interrupt. */
	smc = macsmc_test_saved_scope(test);
	smc->sleep_policy = NULL;
	smc->saved_committed = true;
	ctx->event_behind_idle = true;
	mutex_lock(&smc->mutex);
	ret = apple_smc_managed_idle(smc);
	mutex_unlock(&smc->mutex);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, smc->ap_notified);
	KUNIT_EXPECT_EQ(test, ctx->outbox_in - ctx->outbox_out, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->event);
}

static int macsmc_test_commit(void *data)
{
	u64 sent = 0, ack = 0;
	int ret = apple_smc_sleep_commit_notice(data, &sent, &ack);

	/* The sleep driver takes the notice for given only with both. */
	return ret < 0 || (sent && ack >= sent) ? ret : -EPROTO;
}

static int macsmc_test_late(void *data)
{
	u64 sent, ack;

	return apple_smc_sleep_late_notice(data, &sent, &ack);
}

/*
 * Past the point of no return, an event must still end the sleep: it waits in the outbox, or, if
 * the lane had to read it, the sleep driver hears of it (1).
 */
static void macsmc_commit_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = macsmc_test_saved_scope(test);

	/* Nothing happens: the sleep has nothing to return for. */
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), 0);
	KUNIT_EXPECT_TRUE(test, smc->ap_notified);
	KUNIT_EXPECT_EQ(test, ctx->outbox_out, ctx->outbox_in);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 3U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(pmVC));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[2], (u32)MACSMC_TEST_AP_IDLE);
	/* Once told, not again. */
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), -EINVAL);

	/* Behind the answer to AP IDLE: nobody reads it. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_behind_idle = true;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), 0);
	KUNIT_EXPECT_EQ(test, ctx->outbox_in - ctx->outbox_out, 1U);
	KUNIT_EXPECT_FALSE(test, ctx->event);

	/* In front of slpa's reply, which has to be read. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_at_key = SMC_KEY(MBSE);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), 1);
	KUNIT_EXPECT_EQ(test, ctx->outbox_out, ctx->outbox_in);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 3U);
	KUNIT_EXPECT_EQ(test, smc->saved_notice_error, 0);

	/* While the answer to AP IDLE is awaited. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_before_idle = true;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), 1);

	/* An event is no excuse for an SMC that doesn't answer: that stays the caller's panic. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_before_idle = true;
	ctx->idle_result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, smc->saved_notice_error, -ETIMEDOUT);

	/* This lane is past refusing: the PM core has no part in it. */
	KUNIT_EXPECT_FALSE(test, smc->sleep_told);
}

static int macsmc_test_after_peers(void *data)
{
	u64 sent, ack;
	int ret = apple_smc_sleep_after_peers(data, &sent, &ack);

	return ret < 0 || (sent && ack >= sent) ? ret : -EPROTO;
}

/* The same for a notice given after the peers' stops (T8142). */
static void macsmc_after_peers_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = macsmc_test_saved_scope(test);

	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_after_peers), 0);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 2U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], (u32)MACSMC_TEST_AP_IDLE);

	/* It came while the peers stopped, and is read for slpa's reply behind it. */
	smc = macsmc_test_saved_scope(test);
	macsmc_test_saved_put(ctx, MACSMC_TEST_PORT_EVENT);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_after_peers), 1);
	KUNIT_EXPECT_EQ(test, ctx->outbox_out, ctx->outbox_in);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 2U);
	KUNIT_EXPECT_EQ(test, smc->saved_notice_error, 0);

	/* While the answer to AP IDLE is awaited. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_before_idle = true;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_after_peers), 1);

	/* Behind that answer it stays in the outbox, which wakes the SoC. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_behind_idle = true;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_after_peers), 0);
	KUNIT_EXPECT_EQ(test, ctx->outbox_in - ctx->outbox_out, 1U);

	/* No answer is still an error. */
	smc = macsmc_test_saved_scope(test);
	ctx->event_before_idle = true;
	ctx->idle_result = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_after_peers), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, smc->saved_notice_error, -ETIMEDOUT);
}

/* The same events while the sleep can still be refused: it is, as before. */
static void macsmc_reversible_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = macsmc_test_saved_scope(test);

	macsmc_test_saved_put(ctx, MACSMC_TEST_PORT_EVENT);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_check), -ECANCELED);

	smc = macsmc_test_saved_scope(test);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_check), 0);
	KUNIT_EXPECT_FALSE(test, smc->saved_committed);

	ctx->event_at_key = SMC_KEY(MBSE);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_late), -ECANCELED);
	KUNIT_EXPECT_FALSE(test, smc->ap_notified);
	KUNIT_EXPECT_EQ(test, ctx->seen_count, 2U);

	smc = macsmc_test_saved_scope(test);
	ctx->event_before_idle = true;
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_late), -ECANCELED);
}

/* pmVC after the irreversible stops is written whatever the SMC has to say by then. */
static void macsmc_saved_pmvc_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = macsmc_test_saved_scope(test);

	KUNIT_ASSERT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_check), 0);
	macsmc_test_saved_put(ctx, MACSMC_TEST_PORT_EVENT);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_pmvc), 0);
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_pmvc), 0);
	KUNIT_EXPECT_TRUE(test, smc->saved_pmvc_sent);
	KUNIT_EXPECT_TRUE(test, smc->saved_committed);

	/* The notice follows, without a third pmVC, and the event still ends the sleep. */
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, macsmc_test_commit), 1);
	KUNIT_ASSERT_EQ(test, ctx->seen_count, 4U);
	KUNIT_EXPECT_EQ(test, ctx->seen[0], SMC_KEY(pmVC));
	KUNIT_EXPECT_EQ(test, ctx->seen[1], SMC_KEY(pmVC));
	KUNIT_EXPECT_EQ(test, ctx->seen[2], SMC_KEY(MBSE));
	KUNIT_EXPECT_EQ(test, ctx->seen[3], (u32)MACSMC_TEST_AP_IDLE);

	/* Not after AP IDLE. */
	KUNIT_EXPECT_EQ(test, macsmc_test_saved_run(smc, apple_smc_sleep_saved_pmvc), -EINVAL);
}

static void macsmc_test_end_sleep(struct apple_smc *smc)
{
	container_of(smc, struct macsmc_test_context, smc)->ended++;
}

/* The SMC posts an event and the mailbox's interrupt, or a poll, takes it. */
static void macsmc_test_event(struct kunit *test, struct apple_smc *smc)
{
	/* Whatever else it does, its handler gets it. */
	KUNIT_EXPECT_FALSE(test, apple_smc_rtkit_recv_early(smc, SMC_ENDPOINT,
							    FIELD_PREP(SMC_DATA, 0x72030100) |
							    SMC_MSG_NOTIFICATION));
}

/* The ordinary lane: an event read between slpa and the commit refuses the sleep. */
static void macsmc_told_event_test(struct kunit *test)
{
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	if (!IS_ENABLED(CONFIG_PM_SLEEP))
		kunit_skip(test, "CONFIG_PM_SLEEP disabled");

	macsmc_test_attach_dev(test, ctx);
	kunit_activate_static_stub(test, apple_smc_ap_power, macsmc_test_ap_power);
	kunit_activate_static_stub(test, apple_smc_end_sleep, macsmc_test_end_sleep);
	smc->boot_stage = APPLE_SMC_INITIALIZED;
	ctx->result = 8;
	pm_suspend_clear_flags();

	/* Awake, and warned: the event's own handler decides, as ever. */
	macsmc_test_event(test, smc);
	apple_smc_sleep_warn(smc);
	macsmc_test_event(test, smc);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0U);

	KUNIT_ASSERT_EQ(test, apple_smc_sleep_commit(smc), 0);
	KUNIT_EXPECT_EQ(test, ctx->ended, 0U);
	macsmc_test_event(test, smc);
	KUNIT_EXPECT_EQ(test, ctx->ended, 1U);

	/* The firmware's wake comes before AP ON: an event then is no reason for a full wake. */
	pm_set_resume_via_firmware();
	macsmc_test_event(test, smc);
	KUNIT_EXPECT_EQ(test, ctx->ended, 1U);
	pm_suspend_clear_flags();

	/* Told of the wake. */
	apple_smc_sleep_wake(smc, false);
	macsmc_test_event(test, smc);
	KUNIT_EXPECT_EQ(test, ctx->ended, 1U);

	/* A sleep the SMC didn't take leaves nothing behind either. */
	ctx->ap_power_result = -ETIME;
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_commit(smc), -ETIME);
	macsmc_test_event(test, smc);
	KUNIT_EXPECT_EQ(test, ctx->ended, 1U);

	/* Each one counted, for the wait before a port's next sleep. */
	KUNIT_EXPECT_EQ(test, atomic_read(&smc->notifications), 6);
}

static void macsmc_test_port_step(struct apple_smc *smc)
{
	struct macsmc_test_context *ctx = container_of(smc, struct macsmc_test_context, smc);

	ctx->steps++;
	if (ctx->steps <= ctx->busy_steps)
		atomic_inc(&smc->notifications);
}

/* A port's dark wake sleeps again once the port is quiet, and any other sleep at once. */
static void macsmc_port_settle_test(struct kunit *test)
{
	const unsigned int quiet = SMC_PORT_QUIET_MS / SMC_PORT_STEP_MS;
	struct macsmc_test_context *ctx = test->priv;
	struct apple_smc *smc = &ctx->smc;

	macsmc_test_attach_dev(test, ctx);
	kunit_activate_static_stub(test, apple_smc_port_step, macsmc_test_port_step);

	/* The first sleep, and the one after the radio's dark wake. */
	smc->wake_record = BIT_ULL(42); /* USB-C_plug */
	KUNIT_EXPECT_EQ(test, apple_smc_port_settle(smc), 0);
	smc->dark_wakes = 1;
	smc->wake_record = BIT_ULL(23); /* wifibt */
	KUNIT_EXPECT_EQ(test, apple_smc_port_settle(smc), 0);
	KUNIT_EXPECT_EQ(test, ctx->steps, 0U);

	/* Quiet already: the shortest wait. */
	smc->wake_record = BIT_ULL(42);
	KUNIT_EXPECT_EQ(test, apple_smc_port_settle(smc), 0);
	KUNIT_EXPECT_EQ(test, ctx->steps, quiet);

	/* Each event starts it again. */
	ctx->steps = 0;
	ctx->busy_steps = 10;
	KUNIT_EXPECT_EQ(test, apple_smc_port_settle(smc), 0);
	KUNIT_EXPECT_EQ(test, ctx->steps, quiet + 10);

	/* Never quiet: no sleep, after a bounded wait. */
	ctx->steps = 0;
	ctx->busy_steps = UINT_MAX;
	KUNIT_EXPECT_EQ(test, apple_smc_port_settle(smc), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx->steps, (unsigned int)(SMC_PORT_SETTLE_MS / SMC_PORT_STEP_MS));
	KUNIT_EXPECT_FALSE(test, smc->sleep_warned);
}

static int macsmc_test_saved_open(struct apple_smc *smc)
{
	return 0;
}

static int macsmc_test_prepare(struct apple_smc *smc)
{
	return apple_smc_prepare(smc->dev);
}

static int macsmc_test_begin(struct apple_smc *smc)
{
	int ret = apple_smc_sleep_saved_begin(smc);

	if (!ret) {
		smc->saved_scope = false;
		smc->saved_blocked = false;
		mutex_unlock(&smc->mutex);
	}
	return ret;
}

/* The steps of a deep sleep that need the SMC to be done with every command. */
static const struct macsmc_sleep_step {
	const char *name;
	int (*run)(struct apple_smc *smc);
	/* It goes on to tell the SMC of the sleep. */
	bool warns;
} macsmc_sleep_steps[] = {
	{ "prepare", macsmc_test_prepare, true },
	{ "saved lane", macsmc_test_begin },
};

KUNIT_ARRAY_PARAM_DESC(macsmc_sleep, macsmc_sleep_steps, name);

/* A deep sleep on a Mac with the saved lane begins, and the slow SMC answers the commands. */
static struct macsmc_test_slow_smc *macsmc_test_slow_sleep(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow;

	if (!IS_ENABLED(CONFIG_SUSPEND))
		kunit_skip(test, "CONFIG_SUSPEND disabled");

	slow = macsmc_test_slow_start(test, false);
	slow->smc->saved_enabled = true;
	slow->smc->sleep_policy = &macsmc_test_policy;
	kunit_activate_static_stub(test, apple_smc_saved_open, macsmc_test_saved_open);
	kunit_activate_static_stub(test, apple_smc_saved_recv, macsmc_test_saved_recv);
	kunit_activate_static_stub(test, apple_smc_saved_event, macsmc_test_saved_event);
	pm_suspend_clear_flags();
	pm_set_suspend_via_firmware();
	return slow;
}

/* A read by another thread. */
struct macsmc_test_reader {
	struct work_struct work;
	struct kunit *test;
	struct apple_smc *smc;
	u16 value;
	int ret;
};

static void macsmc_test_reader_work(struct work_struct *work)
{
	struct macsmc_test_reader *reader = container_of(work, struct macsmc_test_reader, work);

	current->kunit_test = reader->test;
	reader->ret = apple_smc_read_u16(reader->smc, 0x1111, &reader->value);
	current->kunit_test = NULL;
}

static void macsmc_test_reader_stop(void *data)
{
	struct macsmc_test_reader *reader = data;

	flush_work(&reader->work);
}

/* Returns with the read on its way to the SMC. */
static struct macsmc_test_reader *macsmc_test_reader_start(struct kunit *test,
							   struct macsmc_test_slow_smc *slow)
{
	struct macsmc_test_reader *reader;
	int i;

	reader = kunit_kzalloc(test, sizeof(*reader), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, reader);
	reader->test = test;
	reader->smc = slow->smc;
	INIT_WORK(&reader->work, macsmc_test_reader_work);
	queue_work(system_dfl_wq, &reader->work);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, macsmc_test_reader_stop, reader), 0);
	for (i = 0; i < 1000 && !READ_ONCE(slow->in); i++)
		usleep_range(1000, 2000);
	KUNIT_ASSERT_EQ(test, slow->in, 1U);
	return reader;
}

/* The SMC works on another thread's command, a temperature read for one. The sleep waits for it. */
static void macsmc_sleep_during_command_test(struct kunit *test)
{
	const struct macsmc_sleep_step *step = test->param_value;
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_sleep(test);
	struct macsmc_test_reader *reader;

	slow->first_ms = SMC_TIMEOUT_MS / 5;
	reader = macsmc_test_reader_start(test, slow);
	KUNIT_EXPECT_EQ(test, step->run(slow->smc), 0);
	flush_work(&reader->work);
	KUNIT_EXPECT_EQ(test, reader->ret, 0);
	KUNIT_EXPECT_EQ(test, reader->value, 0x1111);
	KUNIT_EXPECT_EQ(test, slow->out, step->warns ? 2U : 1U);
	KUNIT_EXPECT_EQ(test, slow->cmds[1].written, step->warns ? SMC_KEY(slpw) : 0U);
	pm_suspend_clear_flags();
}

/* The SMC takes longer than the driver waits for it. The sleep waits for the late reply too. */
static void macsmc_sleep_during_late_command_test(struct kunit *test)
{
	const struct macsmc_sleep_step *step = test->param_value;
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_sleep(test);
	u16 value;

	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(slow->smc, 0x1111, &value), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, step->run(slow->smc), 0);
	KUNIT_EXPECT_EQ(test, slow->out, step->warns ? 2U : 1U);
	pm_suspend_clear_flags();
}

/*
 * An SMC that is stuck refuses the sleep, after no more than the command's time and as long again
 * for its late reply. It isn't told of a sleep then.
 */
static void macsmc_sleep_during_stuck_command_test(struct kunit *test)
{
	const struct macsmc_sleep_step *step = test->param_value;
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_sleep(test);
	struct macsmc_test_reader *reader;
	unsigned long start;

	slow->lose_first = true;
	start = jiffies;
	reader = macsmc_test_reader_start(test, slow);
	KUNIT_EXPECT_EQ(test, step->run(slow->smc), -EBUSY);
	KUNIT_EXPECT_LT(test, jiffies_to_msecs(jiffies - start), 3U * SMC_TIMEOUT_MS);
	flush_work(&reader->work);
	KUNIT_EXPECT_EQ(test, reader->ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, slow->in, 1U);
	KUNIT_EXPECT_FALSE(test, slow->smc->sleep_warned);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&slow->smc->mutex));

	/* Given up for good after an earlier sleep: there is nothing to wait for. */
	slow->smc->saved_recovery = true;
	start = jiffies;
	KUNIT_EXPECT_EQ(test, step->run(slow->smc), -EBUSY);
	KUNIT_EXPECT_LT(test, jiffies_to_msecs(jiffies - start), 1U * SMC_TIMEOUT_MS);
	pm_suspend_clear_flags();
}

struct macsmc_release_test_ctx {
	struct work_struct replay_work;
	struct completion replay_started;
	struct kunit *test;
	struct apple_smc *smc;
	struct macsmc_test_slow_smc *slow;
	unsigned int close_calls;
	bool mutex_held_in_close;
	bool blocked_in_close;
	bool queue_replay_in_close;
	bool replay_started_in_close;
	bool replay_finished_in_close;
	bool replay_finished;
	unsigned int in_at_close_end;
	int replay_ret;
	u16 replay_val;
	bool unresolved;
};

static struct macsmc_release_test_ctx *macsmc_release_ctx;

static void macsmc_release_replay_work(struct work_struct *work)
{
	struct macsmc_release_test_ctx *ctx =
		container_of(work, struct macsmc_release_test_ctx, replay_work);

	current->kunit_test = ctx->test;
	complete(&ctx->replay_started);
	ctx->replay_ret = apple_smc_read_u16(ctx->smc, 0x1111, &ctx->replay_val);
	WRITE_ONCE(ctx->replay_finished, true);
	current->kunit_test = NULL;
}

static void macsmc_release_test_cleanup(void *data)
{
	struct macsmc_release_test_ctx *ctx = data;

	flush_work(&ctx->replay_work);
	macsmc_release_ctx = NULL;
	pm_suspend_clear_flags();
}

static void macsmc_release_reset_case(struct macsmc_release_test_ctx *ctx)
{
	ctx->close_calls = 0;
	ctx->mutex_held_in_close = false;
	ctx->blocked_in_close = false;
	ctx->queue_replay_in_close = false;
	ctx->replay_started_in_close = false;
	ctx->replay_finished_in_close = false;
	ctx->replay_finished = false;
	ctx->in_at_close_end = 0;
	ctx->replay_ret = 0;
	ctx->replay_val = 0;
	ctx->unresolved = false;
}

static void macsmc_test_saved_close(struct apple_smc *smc)
{
	struct macsmc_release_test_ctx *ctx = macsmc_release_ctx;

	ctx->close_calls++;
	ctx->mutex_held_in_close = mutex_is_locked(&smc->mutex);
	ctx->blocked_in_close = smc->saved_blocked;
	if (ctx->queue_replay_in_close) {
		reinit_completion(&ctx->replay_started);
		WRITE_ONCE(ctx->replay_finished, false);
		queue_work(system_dfl_wq, &ctx->replay_work);
		ctx->replay_started_in_close =
			wait_for_completion_timeout(&ctx->replay_started,
						    msecs_to_jiffies(1000)) > 0;
		usleep_range(10000, 15000);
		ctx->replay_finished_in_close = READ_ONCE(ctx->replay_finished);
		ctx->in_at_close_end = READ_ONCE(ctx->slow->in);
	}
}

static bool macsmc_test_saved_unresolved(struct apple_smc *smc)
{
	return macsmc_release_ctx->unresolved;
}

/*
 * apple_smc_sleep_saved_release() and apple_smc_sleep_saved_begin()'s drain
 * rollback must call apple_smc_saved_close() while holding smc->mutex and
 * before clearing saved_blocked so replayed notifications wait for the mutex
 * rather than racing into saved_blocked == true and getting a spurious -EBUSY,
 * while unresolved RTKit state still quarantines the lane before unlock.
 */
static void macsmc_saved_release_unblock_order_test(struct kunit *test)
{
	struct macsmc_test_slow_smc *slow = macsmc_test_slow_sleep(test);
	struct apple_smc *smc = slow->smc;
	struct macsmc_test_context *base = container_of(smc, struct macsmc_test_context, smc);
	struct macsmc_release_test_ctx *ctx;
	u16 value = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->test = test;
	ctx->smc = smc;
	ctx->slow = slow;
	INIT_WORK(&ctx->replay_work, macsmc_release_replay_work);
	init_completion(&ctx->replay_started);
	macsmc_release_ctx = ctx;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, macsmc_release_test_cleanup, ctx), 0);

	slow->first_ms = 0;
	kunit_activate_static_stub(test, apple_smc_saved_close, macsmc_test_saved_close);
	kunit_activate_static_stub(test, apple_smc_saved_unresolved,
				   macsmc_test_saved_unresolved);

	/* 1. Normal release closes RTKit under smc->mutex; replay succeeds after unlock. */
	KUNIT_ASSERT_EQ(test, apple_smc_sleep_saved_begin(smc), 0);
	KUNIT_ASSERT_TRUE(test, smc->saved_scope);
	KUNIT_ASSERT_TRUE(test, smc->saved_blocked);
	ctx->queue_replay_in_close = true;
	KUNIT_EXPECT_EQ(test, apple_smc_j813_saved_end(smc), 0);
	KUNIT_EXPECT_EQ(test, ctx->close_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->mutex_held_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->blocked_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->replay_started_in_close);
	KUNIT_EXPECT_FALSE(test, ctx->replay_finished_in_close);
	KUNIT_EXPECT_EQ(test, ctx->in_at_close_end, 0U);
	flush_work(&ctx->replay_work);
	KUNIT_EXPECT_EQ(test, ctx->replay_ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->replay_val, 0x1111);
	KUNIT_EXPECT_EQ(test, slow->in, 1U);
	KUNIT_EXPECT_FALSE(test, smc->saved_blocked);
	KUNIT_EXPECT_FALSE(test, smc->saved_scope);
	KUNIT_EXPECT_FALSE(test, smc->saved_recovery);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&smc->mutex));

	/* 2. Drain-cancel rollback in begin() also holds smc->mutex across saved_close(). */
	macsmc_release_reset_case(ctx);
	base->event = true;
	ctx->queue_replay_in_close = true;
	KUNIT_EXPECT_EQ(test, apple_smc_sleep_saved_begin(smc), -ECANCELED);
	base->event = false;
	KUNIT_EXPECT_EQ(test, ctx->close_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->mutex_held_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->blocked_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->replay_started_in_close);
	KUNIT_EXPECT_FALSE(test, ctx->replay_finished_in_close);
	KUNIT_EXPECT_EQ(test, ctx->in_at_close_end, 1U);
	flush_work(&ctx->replay_work);
	KUNIT_EXPECT_EQ(test, ctx->replay_ret, 0);
	KUNIT_EXPECT_EQ(test, ctx->replay_val, 0x1111);
	KUNIT_EXPECT_EQ(test, slow->in, 2U);
	KUNIT_EXPECT_FALSE(test, smc->saved_blocked);
	KUNIT_EXPECT_FALSE(test, smc->saved_scope);
	KUNIT_EXPECT_FALSE(test, smc->saved_recovery);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&smc->mutex));

	/* 3. Unresolved RTKit saved state quarantines the lane before unlocking. */
	macsmc_release_reset_case(ctx);
	KUNIT_ASSERT_EQ(test, apple_smc_sleep_saved_begin(smc), 0);
	ctx->unresolved = true;
	ctx->queue_replay_in_close = true;
	KUNIT_EXPECT_EQ(test, apple_smc_j813_saved_end(smc), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->close_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->mutex_held_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->blocked_in_close);
	KUNIT_EXPECT_TRUE(test, ctx->replay_started_in_close);
	KUNIT_EXPECT_FALSE(test, ctx->replay_finished_in_close);
	KUNIT_EXPECT_EQ(test, ctx->in_at_close_end, 2U);
	flush_work(&ctx->replay_work);
	KUNIT_EXPECT_EQ(test, ctx->replay_ret, -EBUSY);
	KUNIT_EXPECT_FALSE(test, smc->saved_blocked);
	KUNIT_EXPECT_TRUE(test, smc->saved_recovery);
	KUNIT_EXPECT_EQ(test, smc->saved_restore_error, -EIO);
	KUNIT_EXPECT_EQ(test, apple_smc_read_u16(smc, 0x1111, &value), -EBUSY);
	KUNIT_EXPECT_EQ(test, slow->in, 2U);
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
	KUNIT_CASE(macsmc_managed_idle_event_test),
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
	KUNIT_CASE(macsmc_partial_wake_test),
	KUNIT_CASE(macsmc_lid_wake_test),
	KUNIT_CASE(macsmc_wake_reason_test),
	KUNIT_CASE(macsmc_wifibt_wake_bit_test),
	KUNIT_CASE(macsmc_port_reasons_test),
	KUNIT_CASE(macsmc_early_message_test),
	KUNIT_CASE_PARAM(macsmc_late_reply_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_after_late_read_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_after_late_write_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_after_lost_reply_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_after_failed_send_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_after_forgotten_reply_test, macsmc_reply_gen_params),
	KUNIT_CASE_PARAM(macsmc_write_refused_test, macsmc_reply_gen_params),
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
	KUNIT_CASE(macsmc_commit_event_test),
	KUNIT_CASE(macsmc_after_peers_event_test),
	KUNIT_CASE(macsmc_reversible_event_test),
	KUNIT_CASE(macsmc_saved_pmvc_event_test),
	KUNIT_CASE(macsmc_told_event_test),
	KUNIT_CASE(macsmc_port_settle_test),
	KUNIT_CASE_PARAM(macsmc_sleep_during_command_test, macsmc_sleep_gen_params),
	KUNIT_CASE_PARAM(macsmc_sleep_during_late_command_test, macsmc_sleep_gen_params),
	KUNIT_CASE_PARAM(macsmc_sleep_during_stuck_command_test, macsmc_sleep_gen_params),
	KUNIT_CASE(macsmc_saved_release_unblock_order_test),
	{}
};

static struct kunit_suite macsmc_parser_suite = {
	.name = "macsmc-parser",
	.init = macsmc_test_init,
	.exit = macsmc_test_exit,
	.test_cases = macsmc_parser_cases,
};

kunit_test_suite(macsmc_parser_suite);
