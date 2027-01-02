// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for CD321x interrupt event acknowledgment and controller resets
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/module.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/soc/apple/sleep.h>
#include <linux/suspend.h>
#include <linux/unaligned.h>
#include <linux/usb/pd.h>

#include "tps6598x.h"

#define TEST_REG_CMD1		0x08
#define TEST_REG_DATA1		0x09
#define TEST_REG_INT_EVENT1	0x14
#define TEST_REG_INT_MASK1	0x16
#define TEST_REG_INT_CLEAR1	0x18
#define TEST_REG_STATUS		0x1a
#define TEST_REG_SYSTEM_POWER_STATE 0x20
#define TEST_REG_RX_SOURCE_CAPS	0x30
#define TEST_REG_POWER_STATUS	0x3f
#define TEST_REG_RX_IDENTITY_SOP 0x48
#define TEST_REG_DATA_STATUS	0x5f

/*
 * The controller latches events in INT_EVENT1 until they are written to
 * INT_CLEAR1, and raises its interrupt only when an event is latched while
 * none were pending.
 */
struct cd321x_test_ctrl {
	u64 latched;
	unsigned int interrupts;
	unsigned int failing_event_reads;
	unsigned int failing_clear_writes;
	unsigned int failing_mask_reads;
	unsigned int failing_status_reads;
	unsigned int failing_data_status_reads;
	unsigned int failing_identity_reads;
	u32 status;
	u32 data_status;
	unsigned int data_reads;
	u16 pwr_status;
	/* The only PDO of the source the port sinks from, or 0 */
	u32 source_pdo;
	struct usb_pd_identity identity;
	/* A reset puts these at their defaults */
	u8 power_state;
	u64 int_mask;
	char mode[4];
	/* CMD1 as read: 0, or a command that has not ended or is not known */
	char cmd1[4];
	bool no_reset_command;
	/* What the command ends with instead of a reset */
	u8 reset_task;
	bool cmd1_write_fails;
	bool mode_read_fails;
	u8 data1;
	/* DATA1 as read */
	u8 task;
	unsigned int resets;
};

struct cd321x_test {
	struct cd321x cd;
	struct cd321x_test_ctrl ctrl;
};

static void cd321x_test_raise(struct cd321x_test_ctrl *ctrl, u64 event)
{
	if (!ctrl->latched)
		ctrl->interrupts++;
	ctrl->latched |= event;
}

static int cd321x_test_read(void *context, const void *reg, size_t reg_size,
			    void *val, size_t val_size)
{
	struct cd321x_test_ctrl *ctrl = context;

	memset(val, 0, val_size);
	switch (*(const u8 *)reg) {
	case TEST_REG_INT_EVENT1:
		if (ctrl->failing_event_reads) {
			ctrl->failing_event_reads--;
			return -ETIMEDOUT;
		}
		memcpy(val, &ctrl->latched, min(val_size, sizeof(ctrl->latched)));
		break;
	case TEST_REG_STATUS:
		if (ctrl->failing_status_reads) {
			ctrl->failing_status_reads--;
			return -ETIMEDOUT;
		}
		memcpy(val, &ctrl->status, min(val_size, sizeof(ctrl->status)));
		break;
	case TPS_REG_MODE:
		if (ctrl->mode_read_fails)
			return -ETIMEDOUT;
		memcpy(val, ctrl->mode, min(val_size, sizeof(ctrl->mode)));
		break;
	case TEST_REG_DATA1:
		memcpy(val, &ctrl->task, 1);
		break;
	case TEST_REG_CMD1:
		memcpy(val, ctrl->cmd1, min(val_size, sizeof(ctrl->cmd1)));
		break;
	case TEST_REG_SYSTEM_POWER_STATE:
		memcpy(val, &ctrl->power_state, 1);
		break;
	case TEST_REG_INT_MASK1:
		if (ctrl->failing_mask_reads) {
			ctrl->failing_mask_reads--;
			return -ETIMEDOUT;
		}
		memcpy(val, &ctrl->int_mask, min(val_size, sizeof(ctrl->int_mask)));
		break;
	case TEST_REG_POWER_STATUS:
		memcpy(val, &ctrl->pwr_status, min(val_size, sizeof(ctrl->pwr_status)));
		break;
	case TEST_REG_RX_SOURCE_CAPS:
		if (ctrl->source_pdo && val_size >= 1 + sizeof(u32)) {
			*(u8 *)val = 1;
			put_unaligned_le32(ctrl->source_pdo, val + 1);
		}
		break;
	case TEST_REG_DATA_STATUS:
		if (ctrl->failing_data_status_reads) {
			ctrl->failing_data_status_reads--;
			return -ETIMEDOUT;
		}
		ctrl->data_reads++;
		memcpy(val, &ctrl->data_status, min(val_size, sizeof(ctrl->data_status)));
		break;
	case TEST_REG_RX_IDENTITY_SOP:
		if (ctrl->failing_identity_reads) {
			ctrl->failing_identity_reads--;
			return -ETIMEDOUT;
		}
		/* The identity follows a status byte. */
		memcpy(val + 1, &ctrl->identity,
		       min(val_size - 1, sizeof(ctrl->identity)));
		break;
	}

	return 0;
}

static void cd321x_test_command(struct cd321x_test_ctrl *ctrl, const char *cmd)
{
	if (!memcmp(cmd, "SSPS", 4)) {
		ctrl->power_state = ctrl->data1;
	} else if (!memcmp(cmd, "Gaid", 4)) {
		if (ctrl->no_reset_command) {
			memcpy(ctrl->cmd1, "!CMD", 4);
			return;
		}
		if (ctrl->reset_task) {
			ctrl->task = ctrl->reset_task;
			return;
		}
		ctrl->resets++;
		ctrl->power_state = 7;
		ctrl->int_mask = 0x0507;
	}
}

static int cd321x_test_write(void *context, const void *data, size_t count)
{
	struct cd321x_test_ctrl *ctrl = context;
	const u8 *buf = data;
	u64 clear = 0;

	switch (buf[0]) {
	case TEST_REG_INT_CLEAR1:
		if (ctrl->failing_clear_writes) {
			ctrl->failing_clear_writes--;
			return -ETIMEDOUT;
		}
		memcpy(&clear, buf + 1, min(count - 1, sizeof(clear)));
		ctrl->latched &= ~clear;
		break;
	case TEST_REG_INT_MASK1:
		ctrl->int_mask = 0;
		memcpy(&ctrl->int_mask, buf + 1, min(count - 1, sizeof(ctrl->int_mask)));
		break;
	case TEST_REG_DATA1:
		ctrl->data1 = buf[1];
		break;
	case TEST_REG_CMD1:
		if (ctrl->cmd1_write_fails)
			return -EIO;
		cd321x_test_command(ctrl, buf + 1);
		break;
	}

	return 0;
}

static const struct regmap_bus cd321x_test_bus = {
	.read = cd321x_test_read,
	.write = cd321x_test_write,
	.reg_format_endian_default = REGMAP_ENDIAN_NATIVE,
	.val_format_endian_default = REGMAP_ENDIAN_NATIVE,
};

static void cd321x_test_stop(void *data)
{
	struct cd321x *cd = data;

	scoped_guard(mutex, &cd->tps.lock)
		cd321x_pm_remove(&cd->pm);
	cancel_delayed_work_sync(&cd->resume_work);
	cancel_delayed_work_sync(&cd->update_work);
}

static void cd321x_test_no_replug(struct work_struct *work)
{
}

static struct cd321x_test *cd321x_test_port(struct kunit *test)
{
	struct cd321x_test *t;
	struct device *dev;

	dev = kunit_device_register(test, "cd321x-irq-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);

	mutex_init(&t->cd.tps.lock);
	t->cd.tps.dev = dev;
	t->cd.tps.data = tipd_hw_variants[TIPD_VARIANT_CD321X];
	t->cd.tps.regmap = devm_regmap_init(dev, &cd321x_test_bus, &t->ctrl,
					    &tps6598x_regmap_config);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->cd.tps.regmap);
	dev_set_drvdata(dev, &t->cd.tps);

	memcpy(t->ctrl.mode, "APP ", sizeof(t->ctrl.mode));
	t->ctrl.int_mask = t->cd.tps.data->irq_mask1;
	INIT_WORK(&t->cd.tps.replug_work, cd321x_test_no_replug);
	cd321x_init_work(&t->cd);
	t->cd.pm.phase = CD321X_PM_RUNNING;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cd321x_test_stop, &t->cd), 0);

	return t;
}

static irqreturn_t cd321x_test_interrupt(struct cd321x_test *t)
{
	return t->cd.tps.data->irq_handler(0, &t->cd.tps);
}

/*
 * Run the snapshot read that was scheduled to recover the events. It is queued
 * without delay, so on SMP a worker may already have run it: check its effect,
 * not whether it is still pending.
 */
static void cd321x_test_recover(struct kunit *test, struct cd321x_test *t)
{
	flush_delayed_work(&t->cd.resume_work);
	scoped_guard(mutex, &t->cd.tps.lock)
		KUNIT_EXPECT_TRUE(test, cd321x_pm_can_update(&t->cd.pm));
}

/* The time until the next recovery read, which must be scheduled. */
static unsigned long cd321x_test_retry_delay(struct kunit *test,
					     struct cd321x_test *t)
{
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&t->cd.resume_work));
	return t->cd.resume_work.timer.expires - jiffies;
}

/*
 * Keep the events from being acknowledged, by failing every access counted by
 * @failures, for much longer than the cable-state budget lasts. Once the bus
 * works again, the events must still be acknowledged, so that the next cable
 * event raises an interrupt.
 */
static void cd321x_test_ack_outage(struct kunit *test, struct cd321x_test *t,
				   unsigned int *failures)
{
	unsigned long first, delay = 0;
	unsigned int i;

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	*failures = UINT_MAX;
	cd321x_test_interrupt(t);
	first = cd321x_test_retry_delay(test, t);

	for (i = 0; i < 4 * CD321X_RESUME_ATTEMPTS; i++) {
		flush_delayed_work(&t->cd.resume_work);
		KUNIT_EXPECT_NE(test, t->cd.pm.phase, CD321X_PM_STALE);
		delay = cd321x_test_retry_delay(test, t);
	}
	/* Retried more and more slowly, but still at least once a minute. */
	KUNIT_EXPECT_GE(test, delay, 8 * first);
	KUNIT_EXPECT_LE(test, delay, msecs_to_jiffies(60 * MSEC_PER_SEC));
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 1U);

	*failures = 0;
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 2U);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
}

static void cd321x_irq_acknowledges_events_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
}

/* A power event is the first indication that this port became the host. */
static void cd321x_irq_data_role_change_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT;
	t->cd.tps.data_status = TPS_DATA_STATUS_USB2_CONNECTION | TPS_DATA_STATUS_USB_DATA_ROLE;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT | TPS_STATUS_DATAROLE;
	t->ctrl.data_status = TPS_DATA_STATUS_USB2_CONNECTION;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_POWER_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.status, t->ctrl.status);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.data_status, t->ctrl.data_status);
	KUNIT_EXPECT_EQ(test, t->ctrl.data_reads, 1U);

	/* A second power event with the same role needs no extra read. */
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_POWER_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->ctrl.data_reads, 1U);
}

/* A data event is the first indication that this port became a sink. */
static void cd321x_irq_power_role_change_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT | TPS_STATUS_PORTROLE;
	t->cd.tps.pwr_status = TPS_POWER_STATUS_CONNECTION_MASK;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	t->ctrl.pwr_status = TPS_POWER_STATUS_CONNECTION_MASK | TPS_POWER_STATUS_SOURCESINK_MASK;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.status, t->ctrl.status);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.pwr_status, t->ctrl.pwr_status);
	KUNIT_EXPECT_EQ(test, t->cd.tps.pwr_status, t->ctrl.pwr_status);
}

static void cd321x_failed_event_read_recovers_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	t->ctrl.failing_event_reads = 1;
	cd321x_test_interrupt(t);
	KUNIT_ASSERT_NE(test, t->ctrl.latched, 0);

	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	/* The next cable event must reach the host again. */
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 2U);
}

static void cd321x_failed_status_read_recovers_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	t->ctrl.failing_status_reads = 1;
	cd321x_test_interrupt(t);
	/* Acknowledged, but the cable state behind the event was not read. */
	KUNIT_ASSERT_EQ(test, t->ctrl.latched, 0);

	cd321x_test_recover(test, t);
}

static void cd321x_failed_read_after_giving_up_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.pm.phase = CD321X_PM_STALE;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	t->ctrl.failing_event_reads = 1;
	cd321x_test_interrupt(t);

	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
}

static void cd321x_failed_identity_read_recovers_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	const struct usb_pd_identity old = { .id_header = 0x11 };

	t->cd.tps.partner_identity = old;
	t->cd.update_status.partner_identity = old;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	t->ctrl.pwr_status = FIELD_PREP(TPS_POWER_STATUS_TYPEC_CURRENT_MASK,
					TYPEC_PWR_MODE_PD);
	t->ctrl.identity.id_header = 0x22;
	t->ctrl.failing_identity_reads = 1;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_POWER_STATUS_UPDATE);
	cd321x_test_interrupt(t);
	KUNIT_ASSERT_EQ(test, t->ctrl.latched, 0);

	/* An incomplete read must not replace the identity in use... */
	KUNIT_EXPECT_EQ(test, t->cd.update_status.partner_identity.id_header,
			old.id_header);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.update_work));
	/* ...but be completed by a fresh one. */
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.partner_identity.id_header, 0x22U);
}

static const struct property_entry cd321x_test_status_update_props[] = {
	PROPERTY_ENTRY_BOOL("apple,irq-status-update"),
	{}
};

/*
 * A port with apple,irq-status-update takes the status-update event in place
 * of the power-status one. A PD charger plugged in after the probe raises only
 * that event, which must read the new power status and the partner's
 * identity for the update.
 */
static void cd321x_status_update_reads_power_status_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	const u16 pd_sink = FIELD_PREP(TPS_POWER_STATUS_CONNECTION_MASK, 1) |
			    FIELD_PREP(TPS_POWER_STATUS_SOURCESINK_MASK, 1) |
			    FIELD_PREP(TPS_POWER_STATUS_TYPEC_CURRENT_MASK,
				       TYPEC_PWR_MODE_PD);
	int ret;

	ret = device_create_managed_software_node(t->cd.tps.dev,
						  cd321x_test_status_update_props, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	t->ctrl.pwr_status = pd_sink;
	t->ctrl.identity.id_header = 0x22;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);

	/* An event in the port's mask: no setup check, no revalidation read. */
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_RUNNING);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	/* The event's own reads, queued for the update */
	KUNIT_EXPECT_EQ(test, t->cd.tps.pwr_status, pd_sink);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.pwr_status, pd_sink);
	KUNIT_EXPECT_EQ(test, t->cd.update_status.partner_identity.id_header, 0x22U);
}

static void cd321x_failed_clear_recovers_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	t->ctrl.failing_clear_writes = 1;
	cd321x_test_interrupt(t);
	KUNIT_ASSERT_NE(test, t->ctrl.latched, 0);

	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 2U);
}

static void cd321x_event_reads_failing_for_long_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_ack_outage(test, t, &t->ctrl.failing_event_reads);
}

static void cd321x_clear_writes_failing_for_long_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_ack_outage(test, t, &t->ctrl.failing_clear_writes);
}

static void cd321x_ack_retry_across_sleep_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	struct device *dev = t->cd.tps.dev;
	unsigned int i, left;
	unsigned int failures;

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	t->ctrl.failing_event_reads = UINT_MAX;
	cd321x_test_interrupt(t);
	flush_delayed_work(&t->cd.resume_work);

	/* Sleep cancels the retry, and the resume read takes it over. */
	KUNIT_ASSERT_EQ(test, tipd_prepare(dev), 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	left = t->ctrl.failing_event_reads;
	tipd_complete(dev);
	/*
	 * The resume read is queued without delay, so on SMP a worker may be
	 * running it already. Wait for it, without running the retry it
	 * schedules early, and check that it tried to read the events.
	 */
	flush_work(&t->cd.resume_work.work);
	scoped_guard(mutex, &t->cd.tps.lock) {
		KUNIT_EXPECT_EQ(test, t->ctrl.failing_event_reads, left - 1);
		KUNIT_EXPECT_LT(test, t->ctrl.failing_event_reads, left);
	}
	for (i = 0; i < 2 * CD321X_RESUME_ATTEMPTS; i++) {
		scoped_guard(mutex, &t->cd.tps.lock)
			failures = t->ctrl.failing_event_reads;
		flush_delayed_work(&t->cd.resume_work);
		scoped_guard(mutex, &t->cd.tps.lock) {
			KUNIT_EXPECT_LT(test, t->ctrl.failing_event_reads, failures);
			KUNIT_EXPECT_NE(test, t->cd.pm.phase, CD321X_PM_STALE);
			KUNIT_EXPECT_GT(test, t->cd.pm.ack_retry_ms, 0U);
		}
	}

	scoped_guard(mutex, &t->cd.tps.lock)
		t->ctrl.failing_event_reads = 0;
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 2U);
}

static void cd321x_ack_retry_ends_on_removal_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	t->ctrl.failing_event_reads = UINT_MAX;
	cd321x_test_interrupt(t);
	flush_delayed_work(&t->cd.resume_work);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&t->cd.resume_work));

	scoped_guard(mutex, &t->cd.tps.lock)
		cd321x_pm_remove(&t->cd.pm);
	/* A retry that was already queued neither reads nor queues another. */
	flush_delayed_work(&t->cd.resume_work);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	KUNIT_EXPECT_EQ(test, t->ctrl.failing_event_reads, UINT_MAX - 2);
}

static void cd321x_resume_acknowledges_events_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	struct device *dev = t->cd.tps.dev;

	KUNIT_ASSERT_EQ(test, tipd_prepare(dev), 0);
	/* Latched while the interrupt was off, and never delivered. */
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_POWER_STATUS_UPDATE);
	tipd_complete(dev);

	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, t->ctrl.interrupts, 2U);
}

/*
 * A port controller that wakes from sleep with INT_MASK1 cleared (while still
 * in S0 and raising no unmasked event) must have its interrupt mask restored on
 * resume, whereas an intact controller leaves setup_pending clear and does not
 * force a reconnect.
 */
static void cd321x_resume_restores_wiped_int_mask_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	struct device *dev = t->cd.tps.dev;
	u64 expected = t->cd.tps.data->irq_mask1;

	/* Intact wake keeps setup_pending false and does not force reconnect. */
	KUNIT_ASSERT_EQ(test, tipd_prepare(dev), 0);
	tipd_complete(dev);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.setup_pending);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_EQ(test, t->ctrl.int_mask, expected);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.force_reconnect);

	/* Wiped INT_MASK1 on wake schedules setup recovery and restores the mask. */
	KUNIT_ASSERT_EQ(test, tipd_prepare(dev), 0);
	t->ctrl.power_state = 0;
	t->ctrl.int_mask = 0;
	tipd_complete(dev);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.setup_pending);
	KUNIT_EXPECT_TRUE(test, t->cd.pm.force_reconnect);
	KUNIT_EXPECT_EQ(test, t->ctrl.int_mask, expected);
	KUNIT_EXPECT_EQ(test, t->ctrl.power_state, (u8)0);
}

/* A transient INT_MASK1 read error in complete() falls back to setup recovery. */
static void cd321x_resume_mask_read_error_recovers_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	struct device *dev = t->cd.tps.dev;
	u64 expected = t->cd.tps.data->irq_mask1;

	KUNIT_ASSERT_EQ(test, tipd_prepare(dev), 0);
	t->ctrl.int_mask = 0;
	t->ctrl.failing_mask_reads = 1;
	tipd_complete(dev);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.setup_pending);
	KUNIT_EXPECT_EQ(test, t->ctrl.int_mask, expected);
}

/* A polled controller whose plug event never reached the driver */
static void cd321x_poll_finds_lost_plug_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_NONE);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_TRUE(test, t->cd.tps.status & TPS_STATUS_PLUG_PRESENT);
	KUNIT_EXPECT_TRUE(test, t->cd.update_status.status_changed & TPS_STATUS_PLUG_PRESENT);

	/* Applied: the next poll finds nothing to do. */
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
}

static void cd321x_poll_finds_lost_unplug_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT;
	t->cd.update_status.status = TPS_STATUS_PLUG_PRESENT;
	cd321x_test_interrupt(t);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_FALSE(test, t->cd.tps.status & TPS_STATUS_PLUG_PRESENT);
	KUNIT_EXPECT_TRUE(test, t->cd.update_status.status_changed & TPS_STATUS_PLUG_PRESENT);
}

static void cd321x_poll_same_plug_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	/* Other status bits change without an event too: only the plug counts. */
	t->ctrl.status = TPS_STATUS_PLUG_UPSIDE_DOWN;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_RUNNING);
}

static const struct tipd_contaminant_ops cd321x_test_contaminant_ops = {};

static void cd321x_poll_plug_not_dry_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	/* A plug on a connector not known to be dry is kept down, as connect does. */
	t->cd.tps.contaminant_ops = &cd321x_test_contaminant_ops;
	t->cd.tps.contaminant = TYPEC_CONTAMINANT_UNKNOWN;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));

	/* Found dry with no event of its own: the plug is applied. */
	t->cd.tps.contaminant = TYPEC_CONTAMINANT_NONE;
	cd321x_test_interrupt(t);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_TRUE(test, t->cd.tps.status & TPS_STATUS_PLUG_PRESENT);
}

static void cd321x_poll_plug_during_revalidation_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	/* A revalidation under way is not requeued, which would delay it. */
	t->cd.pm.phase = CD321X_PM_REVALIDATE;
	t->cd.pm.attempts_left = CD321X_RESUME_ATTEMPTS;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));

	/* One that gave up is restarted by the plug it missed. */
	t->cd.pm.phase = CD321X_PM_STALE;
	t->cd.pm.attempts_left = 0;
	cd321x_test_interrupt(t);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_TRUE(test, t->cd.tps.status & TPS_STATUS_PLUG_PRESENT);
}

/* Snapshot taken, but the update that registers the partner gave up */
static void cd321x_poll_plug_without_partner_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT;
	t->cd.update_status.status = TPS_STATUS_PLUG_PRESENT;

	/* Not while the update is still to run */
	mod_delayed_work(system_freezable_wq, &t->cd.update_work, 60 * HZ);
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	cancel_delayed_work_sync(&t->cd.update_work);

	cd321x_test_interrupt(t);
	cd321x_test_recover(test, t);
	KUNIT_EXPECT_TRUE(test, t->cd.tps.status & TPS_STATUS_PLUG_PRESENT);
}

/* One poll-requested read per plug state that is not applied */
static void cd321x_poll_revalidates_once_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.pm.phase = CD321X_PM_STALE;
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->cd.resume_work));

	/* That read applied the snapshot, but the update gave up again. */
	cancel_delayed_work_sync(&t->cd.resume_work);
	t->cd.pm.phase = CD321X_PM_STALE;
	t->cd.pm.attempts_left = 0;
	cd321x_test_interrupt(t);
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_STALE);

	/* A different plug state gets its own read. */
	t->ctrl.status = 0;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->cd.resume_work));
	cancel_delayed_work_sync(&t->cd.resume_work);

	/* Once the state is applied, a later loss is recovered again. */
	t->cd.pm.phase = CD321X_PM_STALE;
	t->cd.tps.status = 0;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_FALSE(test, t->cd.poll_revalidated);
	t->ctrl.status = TPS_STATUS_PLUG_PRESENT;
	cd321x_test_interrupt(t);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->cd.resume_work));
}

static void cd321x_poll_status_read_fails_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.tps.status = TPS_STATUS_PLUG_PRESENT;
	t->ctrl.failing_status_reads = 1;
	cd321x_test_interrupt(t);
	/* Not taken for an unplug */
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_RUNNING);
}

static int cd321x_test_cold_reset(struct cd321x_test *t)
{
	guard(mutex)(&t->cd.tps.lock);
	return cd321x_cold_reset(&t->cd.tps);
}

/* A port set up again after a reset: its controller, and a state read to be applied. */
static void cd321x_test_expect_set_up(struct kunit *test, struct cd321x_test *t)
{
	flush_delayed_work(&t->cd.resume_work);
	guard(mutex)(&t->cd.tps.lock);
	KUNIT_EXPECT_EQ(test, t->ctrl.power_state, 0);
	KUNIT_EXPECT_EQ(test, t->ctrl.int_mask, t->cd.tps.data->irq_mask1);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.setup_pending);
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_APPLY);
	/* What was connected before is not taken for what is now */
	KUNIT_EXPECT_TRUE(test, t->cd.pm.force_reconnect);
	KUNIT_EXPECT_FALSE(test, t->cd.state_valid);
}

/* A reset through debugfs leaves a controller that works, with its port to be connected again. */
static void cd321x_cold_reset_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->cd.state_valid = true;
	t->cd.macos_detached = true;
	t->cd.macos_boot_detach_done = true;
	KUNIT_ASSERT_EQ(test, cd321x_test_cold_reset(t), 0);
	KUNIT_EXPECT_EQ(test, t->ctrl.resets, 1U);
	KUNIT_EXPECT_FALSE(test, t->cd.macos_detached);
	KUNIT_EXPECT_FALSE(test, t->cd.macos_boot_detach_done);
	cd321x_test_expect_set_up(test, t);

	/* Its events reach the port again. */
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, t->ctrl.latched, 0);
}

/* One whose setup attempts are used up, after a reset it came out of late, is recovered too. */
static void cd321x_cold_reset_after_setup_gave_up_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	t->ctrl.power_state = 7;
	t->cd.pm.setup_pending = true;
	t->cd.pm.setup_attempts_left = 0;
	mod_delayed_work(system_freezable_wq, &t->cd.resume_work, 0);
	flush_delayed_work(&t->cd.resume_work);
	KUNIT_ASSERT_TRUE(test, t->cd.pm.setup_pending);

	KUNIT_ASSERT_EQ(test, cd321x_test_cold_reset(t), 0);
	cd321x_test_expect_set_up(test, t);
}

/* A controller that does not come back in time is still set up, once it answers. */
static void cd321x_cold_reset_late_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);

	memcpy(t->ctrl.mode, "BOOT", sizeof(t->ctrl.mode));
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->ctrl.resets, 1U);
	cd321x_test_expect_set_up(test, t);
}

/* What must not be reset is not, and its port stays as it is. */
static void cd321x_cold_reset_refused_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_port(test);
	struct tps6598x *tps = &t->cd.tps;

	/* Debug mode: the boot loader's, and as the controller reports it */
	tps->dbma_at_probe = 1;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EBUSY);
	tps->dbma_at_probe = 0;
	memcpy(t->ctrl.mode, "DBMa", sizeof(t->ctrl.mode));
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EBUSY);
	memcpy(t->ctrl.mode, "APP ", sizeof(t->ctrl.mode));
	/* A command that runs */
	memcpy(t->ctrl.cmd1, "LDCM", sizeof(t->ctrl.cmd1));
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EBUSY);
	memset(t->ctrl.cmd1, 0, sizeof(t->ctrl.cmd1));
	/* System sleep, and a port that goes away */
	t->cd.pm.phase = CD321X_PM_PREPARED;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EBUSY);
	t->cd.pm.phase = CD321X_PM_REMOVED;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EBUSY);
	t->cd.pm.phase = CD321X_PM_RUNNING;
	/* A controller whose port is no struct cd321x */
	tps->data = tipd_hw_variants[TIPD_VARIANT_TPS6598X];
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EOPNOTSUPP);
	tps->data = tipd_hw_variants[TIPD_VARIANT_CD321X];
	/* A bus that times out before it: no reset whose end was not seen */
	t->ctrl.mode_read_fails = true;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EIO);
	t->ctrl.mode_read_fails = false;
	/* A bus error at the write, with a controller that then reads as it did before */
	t->ctrl.cmd1_write_fails = true;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EIO);
	t->ctrl.cmd1_write_fails = false;
	/* A firmware that rejects the command, one that gives up on it, and one without it */
	t->ctrl.reset_task = TPS_TASK_REJECTED;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EPERM);
	t->ctrl.reset_task = TPS_TASK_TIMEOUT;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EIO);
	t->ctrl.reset_task = 0;
	t->ctrl.task = 0;
	t->ctrl.no_reset_command = true;
	KUNIT_EXPECT_EQ(test, cd321x_test_cold_reset(t), -EINVAL);

	KUNIT_EXPECT_EQ(test, t->ctrl.resets, 0U);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.setup_pending);
	KUNIT_EXPECT_FALSE(test, t->cd.pm.force_reconnect);
	KUNIT_EXPECT_EQ(test, t->cd.pm.phase, CD321X_PM_RUNNING);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->cd.resume_work));
}

/* A partner that this port powers, and one that powers this port */
#define TEST_STATUS_SOURCE	(TPS_STATUS_PLUG_PRESENT | TPS_STATUS_PORTROLE)
#define TEST_STATUS_SINK	TPS_STATUS_PLUG_PRESENT

static unsigned int cd321x_test_link_wakes;

static void cd321x_test_link_wake(struct cd321x *cd321x)
{
	cd321x_test_link_wakes++;
}

static void cd321x_test_clear_dark_wake(void *unused)
{
	pm_suspend_clear_flags();
}

static struct cd321x_test *cd321x_test_dark_wake_port(struct kunit *test)
{
	struct cd321x_test *t;

	if (!IS_ENABLED(CONFIG_SUSPEND))
		kunit_skip(test, "CONFIG_SUSPEND disabled");

	t = cd321x_test_port(test);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, cd321x_test_clear_dark_wake,
							NULL), 0);
	kunit_activate_static_stub(test, cd321x_link_wake, cd321x_test_link_wake);
	return t;
}

/*
 * A sleep that begins with @before as the port's data status, or no plug if that is 0, up to the
 * dark wake that finds @status and @now. Returns how often that wake was made a full one.
 */
static unsigned int cd321x_test_dark_wake(struct kunit *test, struct cd321x_test *t, u32 before,
					  u32 status, u32 now)
{
	struct tps6598x *tps = &t->cd.tps;

	pm_suspend_clear_flags();
	cd321x_test_link_wakes = 0;
	tps->status = before ? TPS_STATUS_PLUG_PRESENT : 0;
	tps->data_status = before;
	KUNIT_ASSERT_EQ(test, tps->data->prepare(tps), 0);
	t->ctrl.latched = APPLE_CD_REG_INT_PLUG_EVENT;
	t->ctrl.status = status;
	t->ctrl.data_status = now;
	pm_set_dark_wake();
	tps->data->resumed(tps);
	return cd321x_test_link_wakes;
}

/* A dock or a display that came during the sleep ends its dark wake. A charger doesn't. */
static void cd321x_dark_wake_link_test(struct kunit *test)
{
	static const u32 charger = TPS_DATA_STATUS_DATA_CONNECTION;
	static const u32 links[] = {
		TPS_DATA_STATUS_USB2_CONNECTION, TPS_DATA_STATUS_USB3_CONNECTION,
		TPS_DATA_STATUS_DP_CONNECTION, TPS_DATA_STATUS_TBT_CONNECTION,
		CD321X_DATA_STATUS_USB4_CONNECTION,
	};
	struct cd321x_test *t = cd321x_test_dark_wake_port(test);
	int i;

	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK,
						    charger), 0);
	for (i = 0; i < ARRAY_SIZE(links); i++) {
		u32 dock = charger | links[i];

		KUNIT_EXPECT_EQ_MSG(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SOURCE,
								dock), 1, "link %d", i);
		/* It was there before the sleep: only its charger came or went. */
		KUNIT_EXPECT_EQ_MSG(test, cd321x_test_dark_wake(test, t, dock, TEST_STATUS_SOURCE,
								dock), 0, "link %d", i);
	}

	/* Pulled in one dark wake, and plugged in again by the next one of the same sleep */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, charger | links[0], 0, 0), 0);
	KUNIT_ASSERT_EQ(test, t->cd.tps.data->prepare(&t->cd.tps), 0);
	t->ctrl.status = TEST_STATUS_SOURCE;
	t->ctrl.data_status = charger | links[0];
	t->cd.tps.data->resumed(&t->cd.tps);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 1);

	/* No dark wake: nothing to end */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SOURCE,
						    charger), 0);
	pm_suspend_clear_flags();
	t->ctrl.data_status = charger | links[0];
	t->cd.tps.data->resumed(&t->cd.tps);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 0);
}

/* The link can come after the resume, on the way back to sleep. It counts once. */
static void cd321x_dark_wake_late_link_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_dark_wake_port(test);

	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SOURCE,
						    TPS_DATA_STATUS_DATA_CONNECTION), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 0);

	t->ctrl.data_status |= TPS_DATA_STATUS_USB3_CONNECTION;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 1);
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 1);
}

/* The port's data status changes after the wake's first read. Returns the full wakes so far. */
static unsigned int cd321x_test_data_event(struct kunit *test, struct cd321x_test *t, u32 now)
{
	t->ctrl.data_status = now;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_DATA_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	return cd321x_test_link_wakes;
}

/* A charger shows a USB3 link for a moment after the plug. That is no dock. */
static void cd321x_dark_wake_charger_test(struct kunit *test)
{
	struct cd321x_test *t = cd321x_test_dark_wake_port(test);

	/* As read on a J314s, at the plug and 156 ms later: this port stays the USB device */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK, 0xe3), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x83), 0);

	/* As read on a J713, whose charger takes a data role swap */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK, 0x800000e1), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x80000061), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x80000001), 0);

	/* As read on a J314s: a USB-C to DisplayPort cable, powered by this port */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SOURCE, 0x71), 1);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x31), 1);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x431), 1);

	/* Not measured: a dock that powers this port attaches as a charger, then the roles swap */
	t->ctrl.source_pdo = PDO_FIXED(5000, 3000, PDO_FIXED_USB_COMM);
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK, 0xe3), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x73), 1);

	/* Not measured either: a display that powers this port and has no USB */
	t->ctrl.source_pdo = PDO_FIXED(5000, 3000, 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK, 0xe3), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, TPS_DATA_STATUS_DATA_CONNECTION |
						     TPS_DATA_STATUS_DP_CONNECTION), 1);
}

/* An event that doesn't make the interrupt read the data status. Returns the full wakes so far. */
static unsigned int cd321x_test_power_event(struct kunit *test, struct cd321x_test *t, u32 status,
					    u32 now)
{
	t->ctrl.status = status;
	t->ctrl.data_status = now;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_POWER_STATUS_UPDATE);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	return cd321x_test_link_wakes;
}

/* What counts is the link the port has now, not the one that the driver read last. */
static void cd321x_dark_wake_stale_link_test(struct kunit *test)
{
	static const u32 charger = TPS_DATA_STATUS_DATA_CONNECTION;
	static const u32 display = charger | TPS_DATA_STATUS_DP_CONNECTION;
	struct cd321x_test *t = cd321x_test_dark_wake_port(test);
	struct tps6598x *tps = &t->cd.tps;

	/* A display is pulled in one dark wake, and a charger is in at the next one. */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, display, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, tps->data->prepare(tps), 0);
	/* The wake took the plug event, as cd321x_wake_events() does. */
	t->ctrl.latched = 0;
	t->ctrl.status = TEST_STATUS_SINK;
	t->ctrl.data_status = charger;
	tps->data->resumed(tps);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_power_event(test, t, TEST_STATUS_SINK, charger), 0);

	/* One that can't be read stays dark until the next event, then a display counts. */
	t->ctrl.failing_data_status_reads = 1;
	KUNIT_EXPECT_EQ(test, cd321x_test_power_event(test, t, TEST_STATUS_SINK, display), 0);
	KUNIT_EXPECT_EQ(test, t->ctrl.failing_data_status_reads, 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_power_event(test, t, TEST_STATUS_SINK, display), 1);

	/* A power bank showed USB3 as the source, and is the sink by the time that is gone. */
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SINK, 0xe1), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_data_event(test, t, 0x61), 0);
	KUNIT_EXPECT_EQ(test, cd321x_test_power_event(test, t, TEST_STATUS_SOURCE, charger), 0);
}

/* The mark of a sleep that cut the debug link */
static bool cd321x_test_cut;

static bool cd321x_test_cut_peek(struct device *dev)
{
	return cd321x_test_cut;
}

static bool cd321x_test_was_cut(struct device *dev)
{
	return xchg(&cd321x_test_cut, false);
}

/* The debug link that comes back after its cut is no dock, however many dark wakes follow. */
static void cd321x_dark_wake_debug_link_cut_test(struct kunit *test)
{
	static const u32 link = TPS_DATA_STATUS_DATA_CONNECTION | TPS_DATA_STATUS_USB2_CONNECTION;
	struct cd321x_test *t;
	struct tps6598x *tps;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP))
		kunit_skip(test, "CONFIG_APPLE_SOC_SLEEP disabled");

	t = cd321x_test_dark_wake_port(test);
	tps = &t->cd.tps;
	/* Frozen in a dark wake */
	INIT_DELAYED_WORK(&t->cd.resume_work, cd321x_test_no_replug);
	kunit_activate_static_stub(test, apple_sleep_debug_link_cut_peek, cd321x_test_cut_peek);
	kunit_activate_static_stub(test, apple_sleep_debug_link_was_cut, cd321x_test_was_cut);

	cd321x_test_cut = true;
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, link, TEST_STATUS_SOURCE, link), 0);
	tps->data->complete(tps);
	KUNIT_EXPECT_FALSE(test, cd321x_test_cut);

	/* The reset's own events come after that: the cable seems to go, and is back. */
	t->ctrl.status = 0;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	t->ctrl.status = TEST_STATUS_SOURCE;
	cd321x_test_raise(&t->ctrl, APPLE_CD_REG_INT_PLUG_EVENT);
	KUNIT_EXPECT_EQ(test, cd321x_test_interrupt(t), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 0);

	/* The next dark wake of the same sleep */
	KUNIT_ASSERT_EQ(test, tps->data->prepare(tps), 0);
	tps->data->resumed(tps);
	KUNIT_EXPECT_EQ(test, cd321x_test_link_wakes, 0);

	/* A full wake ends it: in the next sleep a dock counts again. */
	pm_suspend_clear_flags();
	tps->data->complete(tps);
	KUNIT_EXPECT_EQ(test, cd321x_test_dark_wake(test, t, 0, TEST_STATUS_SOURCE, link), 1);
}

static struct kunit_case cd321x_irq_cases[] = {
	KUNIT_CASE(cd321x_irq_acknowledges_events_test),
	KUNIT_CASE(cd321x_irq_data_role_change_test),
	KUNIT_CASE(cd321x_irq_power_role_change_test),
	KUNIT_CASE(cd321x_failed_event_read_recovers_test),
	KUNIT_CASE(cd321x_failed_status_read_recovers_test),
	KUNIT_CASE(cd321x_failed_read_after_giving_up_test),
	KUNIT_CASE(cd321x_failed_identity_read_recovers_test),
	KUNIT_CASE(cd321x_status_update_reads_power_status_test),
	KUNIT_CASE(cd321x_failed_clear_recovers_test),
	KUNIT_CASE(cd321x_event_reads_failing_for_long_test),
	KUNIT_CASE(cd321x_clear_writes_failing_for_long_test),
	KUNIT_CASE(cd321x_ack_retry_across_sleep_test),
	KUNIT_CASE(cd321x_ack_retry_ends_on_removal_test),
	KUNIT_CASE(cd321x_resume_acknowledges_events_test),
	KUNIT_CASE(cd321x_resume_restores_wiped_int_mask_test),
	KUNIT_CASE(cd321x_resume_mask_read_error_recovers_test),
	KUNIT_CASE(cd321x_dark_wake_link_test),
	KUNIT_CASE(cd321x_dark_wake_late_link_test),
	KUNIT_CASE(cd321x_dark_wake_charger_test),
	KUNIT_CASE(cd321x_dark_wake_stale_link_test),
	KUNIT_CASE(cd321x_dark_wake_debug_link_cut_test),
	KUNIT_CASE(cd321x_poll_finds_lost_plug_test),
	KUNIT_CASE(cd321x_poll_finds_lost_unplug_test),
	KUNIT_CASE(cd321x_poll_same_plug_test),
	KUNIT_CASE(cd321x_poll_plug_not_dry_test),
	KUNIT_CASE(cd321x_poll_plug_during_revalidation_test),
	KUNIT_CASE(cd321x_poll_plug_without_partner_test),
	KUNIT_CASE(cd321x_poll_revalidates_once_test),
	KUNIT_CASE(cd321x_poll_status_read_fails_test),
	KUNIT_CASE_SLOW(cd321x_cold_reset_test),
	KUNIT_CASE_SLOW(cd321x_cold_reset_after_setup_gave_up_test),
	KUNIT_CASE_SLOW(cd321x_cold_reset_late_test),
	KUNIT_CASE_SLOW(cd321x_cold_reset_refused_test),
	{}
};

static struct kunit_suite cd321x_irq_suite = {
	.name = "cd321x-irq",
	.test_cases = cd321x_irq_cases,
};

kunit_test_suite(cd321x_irq_suite);
MODULE_DESCRIPTION("KUnit tests for CD321x interrupt event acknowledgment");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
