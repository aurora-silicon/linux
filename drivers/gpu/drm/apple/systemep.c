// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#include <linux/completion.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include "afk.h"
#include "dcp.h"
#include "parser.h"

static bool enable_verbose_logging;
module_param(enable_verbose_logging, bool, 0644);
MODULE_PARM_DESC(enable_verbose_logging, "Enable DCP firmware verbose logging");

/*
 * Serialized setProperty("gAFKConfigLogMask", 0xffff) IPC call which
 * will set the DCP firmware log level to the most verbose setting
 */
#define SYSTEM_SET_PROPERTY 0x43
static const u8 setprop_gAFKConfigLogMask_ffff[] = {
	0x14, 0x00, 0x00, 0x00, 0x67, 0x41, 0x46, 0x4b, 0x43, 0x6f,
	0x6e, 0x66, 0x69, 0x67, 0x4c, 0x6f, 0x67, 0x4d, 0x61, 0x73,
	0x6b, 0x00, 0x00, 0x00, 0xd3, 0x00, 0x00, 0x00, 0x40, 0x00,
	0x00, 0x84, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

struct systemep_ctx {
	struct work_struct work;
	/* Protects service and quiescing. */
	spinlock_t lock;
	struct apple_epic_service *service;
	bool quiescing;
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	int (*test_send_cmd)(struct apple_epic_service *service);
#endif
};

static void system_log_work(struct work_struct *work_)
{
	struct systemep_ctx *ctx = container_of(work_, struct systemep_ctx, work);
	struct apple_epic_service *service;
	unsigned long flags;

	spin_lock_irqsave(&ctx->lock, flags);
	service = ctx->service;
	ctx->service = NULL;
	spin_unlock_irqrestore(&ctx->lock, flags);
	if (!service)
		return;

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	if (ctx->test_send_cmd)
		ctx->test_send_cmd(service);
	else
#endif
		afk_send_command(service, SYSTEM_SET_PROPERTY,
				 setprop_gAFKConfigLogMask_ffff,
				 sizeof(setprop_gAFKConfigLogMask_ffff), NULL,
				 sizeof(setprop_gAFKConfigLogMask_ffff), NULL);
	complete(&service->ep->dcp->systemep_done);
	afk_service_put(service);
}

static void systemep_quiesce(struct apple_dcp_afkep *ep)
{
	struct systemep_ctx *ctx = ep->quiesce_data;
	struct apple_epic_service *service;
	unsigned long flags;

	if (!ctx)
		return;

	spin_lock_irqsave(&ctx->lock, flags);
	ctx->quiescing = true;
	spin_unlock_irqrestore(&ctx->lock, flags);

	cancel_work_sync(&ctx->work);

	spin_lock_irqsave(&ctx->lock, flags);
	service = ctx->service;
	ctx->service = NULL;
	spin_unlock_irqrestore(&ctx->lock, flags);
	if (service)
		afk_service_put(service);

	ep->quiesce_data = NULL;
	kfree(ctx);
}

static void system_init(struct apple_epic_service *service, const char *name,
			const char *class, s64 unit)
{
	struct systemep_ctx *ctx = service->ep->quiesce_data;
	unsigned long flags;

	if (!enable_verbose_logging || !ctx)
		return;

	if (!afk_service_get(service))
		return;

	/*
	 * We're called from the service message handler thread and can't
	 * dispatch blocking message from there.
	 */
	spin_lock_irqsave(&ctx->lock, flags);
	if (ctx->quiescing || ctx->service) {
		spin_unlock_irqrestore(&ctx->lock, flags);
		afk_service_put(service);
		return;
	}
	ctx->service = service;
	if (!schedule_work(&ctx->work)) {
		ctx->service = NULL;
		spin_unlock_irqrestore(&ctx->lock, flags);
		afk_service_put(service);
		return;
	}
	spin_unlock_irqrestore(&ctx->lock, flags);
}

static void powerlog_init(struct apple_epic_service *service, const char *name,
			  const char *class, s64 unit)
{
}

static int powerlog_report(struct apple_epic_service *service, enum epic_subtype type,
			 const void *data, size_t data_size)
{
	struct dcp_system_ev_mnits mnits;
	struct dcp_parse_ctx parse_ctx;
	struct apple_dcp *dcp = service->ep->dcp;
	int ret;
	u32 nits;

	/* Keep the existing filtering on active non-desktop backends. */
	if (dcp_backlight_active(dcp))
		return 0;

	dev_dbg(dcp->dev, "systemep[ch:%u]: report type:%02x len:%zu\n",
		service->channel, type, data_size);

	if (type != EPIC_SUBTYPE_STD_SERVICE)
		return 0;

	ret = parse(data, data_size, &parse_ctx);
	if (ret) {
		if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
		    !parse_system_log_mnits_pairs(data, data_size, &mnits)) {
			dev_dbg(dcp->dev, "systemep: powerlog mNits %u.%03u iDAC %u\n",
				mnits.millinits / 1000, mnits.millinits % 1000,
				mnits.idac);
			goto have_mnits;
		}
		dev_warn(service->ep->dcp->dev, "systemep: failed to parse report: %d\n", ret);
		return ret;
	}

	ret = parse_system_log_mnits(&parse_ctx, &mnits);
	if (ret) {
		/* ignore parse errors in the case dcp sends unknown log events */
		dev_dbg(dcp->dev, "systemep: failed to parse mNits event: %d\n", ret);
		return 0;
	}

	dev_dbg(dcp->dev, "systemep: mNits event: Nits: %u.%03u, iDAC: %u\n",
		mnits.millinits / 1000, mnits.millinits % 1000, mnits.idac);
have_mnits:
	if (((dcp->fw_compat == DCP_FIRMWARE_H17P || dcp->fw_compat == DCP_FIRMWARE_V_27_0) &&
	     dcp->hw.iomfb_method_profile != DCP_IOMFB_METHODS_H17G) ||
	    dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
		if (!dcp_has_panel(dcp))
			return 0;
		ret = dcp_backlight_takeover(dcp, mnits.millinits);
		/*
		 * With EDR the firmware reports the panel level times the
		 * headroom, beyond the SDR range: not a loader level, and
		 * reported with every EDR step, so not worth a message.
		 */
		if (ret && ret != -EBUSY && ret != -ERANGE)
			dev_dbg(dcp->dev, "backlight takeover hint unavailable: %d\n", ret);
		return 0;
	}

	nits = mnits.millinits / 1000;
	/* Firmware can report the old 420-nit scale above the cap. */
	if (dcp->brightness.maximum && nits > dcp->brightness.maximum)
		nits = dcp->brightness.maximum;
	dcp->brightness.nits = nits;
	/* H17G publishes no NITS property; its first report registers the device. */
	if (dcp->hw.iomfb_method_profile == DCP_IOMFB_METHODS_H17G &&
	    dcp_has_panel(dcp) && !dcp->brightness.bl_dev && dcp->brightness.maximum > 0)
		schedule_work(&dcp->bl_register_wq);

	return 0;
}

static const struct apple_epic_service_ops systemep_ops[] = {
	{
		.name = "system",
		.init = system_init,
	},
	{
		.name = "powerlog-service",
		.init = powerlog_init,
		.report = powerlog_report,
	},
	{}
};

int systemep_init(struct apple_dcp *dcp)
{
	struct systemep_ctx *ctx;
	struct apple_dcp_afkep *ep;
	int ret;

	init_completion(&dcp->systemep_done);

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;
	spin_lock_init(&ctx->lock);
	INIT_WORK(&ctx->work, system_log_work);

	ep = afk_init(dcp, SYSTEM_ENDPOINT, systemep_ops);
	if (IS_ERR(ep)) {
		kfree(ctx);
		return PTR_ERR(ep);
	}
	ep->quiesce = systemep_quiesce;
	ep->quiesce_data = ctx;
	dcp->systemep = ep;

	ret = afk_start(ep);
	if (ret) {
		afk_quiesce(ep);
		dcp->systemep = NULL;
		return ret;
	}
	if (dcp_is_ext26(dcp))
		return 0;

	if (!enable_verbose_logging)
		return 0;

	/*
	 * Timeouts aren't really fatal here: in the worst case we just weren't
	 * able to enable additional debug prints inside DCP
	 */
	if (!wait_for_completion_timeout(&dcp->systemep_done,
					 msecs_to_jiffies(MSEC_PER_SEC)))
		dev_err(dcp->dev, "systemep: couldn't enable verbose logs\n");

	return 0;
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/kthread.h>
#include <linux/platform_device.h>

#include "dcp-internal.h"

struct systemep_test_ctx {
	struct platform_device *pdev;
	struct apple_dcp *dcp;
	struct apple_dcp_afkep *ep;
	struct apple_epic_service *service;
	void *group;
	bool saved_verbose;
	bool teardown_started;
	atomic_t calls;
	atomic_t saw_users;
	struct completion entered;
	struct completion release;
	struct completion teardown_done;
};

static void systemep_test_noop_work(struct work_struct *work)
{
}

static void systemep_test_cleanup(void *data)
{
	struct systemep_test_ctx *t = data;

	complete_all(&t->release);
	if (t->teardown_started)
		wait_for_completion_timeout(&t->teardown_done, 5 * HZ);
	if (t->dcp)
		WRITE_ONCE(t->dcp->retain_dma, false);
	if (t->group)
		devres_release_group(&t->pdev->dev, t->group);
	enable_verbose_logging = t->saved_verbose;
}

static int systemep_test_blocking_send(struct apple_epic_service *service)
{
	struct systemep_test_ctx *t = service->cookie;
	unsigned long flags;
	unsigned int users;

	spin_lock_irqsave(&service->lock, flags);
	users = service->users;
	spin_unlock_irqrestore(&service->lock, flags);

	atomic_set(&t->saw_users, users);
	atomic_inc(&t->calls);
	complete(&t->entered);
	wait_for_completion(&t->release);
	return 0;
}

static struct systemep_test_ctx *systemep_test_setup(struct kunit *test,
						     bool verbose,
						     bool blocking)
{
	struct systemep_test_ctx *t;
	struct systemep_ctx *ctx;
	struct apple_dcp *dcp;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);

	t->saved_verbose = enable_verbose_logging;
	init_completion(&t->entered);
	init_completion(&t->release);
	init_completion(&t->teardown_done);

	t->pdev = kunit_platform_device_alloc(test, "dcp-systemep-test",
					      PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev), 0);
	platform_set_drvdata(t->pdev, dcp);

	dcp->dev = &t->pdev->dev;
	spin_lock_init(&dcp->afk_tx_lock);
	init_completion(&dcp->systemep_done);
	t->dcp = dcp;

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, systemep_test_cleanup, t), 0);

	t->group = devres_open_group(&t->pdev->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->group);

	ctx = kzalloc_obj(*ctx);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	spin_lock_init(&ctx->lock);
	INIT_WORK(&ctx->work, system_log_work);
	if (blocking)
		ctx->test_send_cmd = systemep_test_blocking_send;

	t->ep = afk_init(dcp, SYSTEM_ENDPOINT, systemep_ops);
	if (IS_ERR(t->ep)) {
		kfree(ctx);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->ep);
	}
	t->ep->quiesce = systemep_quiesce;
	t->ep->quiesce_data = ctx;
	dcp->systemep = t->ep;

	t->service = &t->ep->services[0];
	t->service->ep = t->ep;
	t->service->ops = &systemep_ops[0];
	t->service->enabled = true;
	t->service->cookie = t;
	t->ep->num_channels = 1;

	devres_close_group(&t->pdev->dev, t->group);
	enable_verbose_logging = verbose;
	return t;
}

static int systemep_test_release_group_thread(void *data)
{
	struct systemep_test_ctx *t = data;
	void *group = t->group;

	t->group = NULL;
	devres_release_group(&t->pdev->dev, group);
	complete(&t->teardown_done);
	return 0;
}

static int systemep_test_quiesce_thread(void *data)
{
	struct systemep_test_ctx *t = data;

	afk_quiesce(t->ep);
	complete(&t->teardown_done);
	return 0;
}

static int systemep_test_unbind_thread(void *data)
{
	struct systemep_test_ctx *t = data;

	dcp_comp_unbind(&t->pdev->dev, NULL, NULL);
	complete(&t->teardown_done);
	return 0;
}

static void systemep_verbose_disabled_noop_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, false, true);
	struct systemep_ctx *ctx = t->ep->quiesce_data;

	system_init(t->service, "system", NULL, 0);
	KUNIT_EXPECT_EQ(test, t->service->users, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->service, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->calls), 0);

	afk_quiesce(t->ep);
	KUNIT_EXPECT_PTR_EQ(test, t->ep->quiesce_data, NULL);
}

static void systemep_torndown_service_rejected_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, true, true);
	struct systemep_ctx *ctx = t->ep->quiesce_data;

	t->service->torndown = true;
	system_init(t->service, "system", NULL, 0);
	KUNIT_EXPECT_EQ(test, t->service->users, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->service, NULL);

	t->service->torndown = false;
	t->service->enabled = false;
	system_init(t->service, "system", NULL, 0);
	KUNIT_EXPECT_EQ(test, t->service->users, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->service, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->calls), 0);
}

static void systemep_inflight_work_drained_before_free_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, true, true);
	struct task_struct *thr;

	system_init(t->service, "system", NULL, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->entered, 5 * HZ), 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->saw_users), 1);

	t->teardown_started = true;
	thr = kthread_run(systemep_test_release_group_thread, t,
			  "systemep-release");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, thr);

	/* afk_release_context() must wait for system_log_work before kfree(ep). */
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&t->teardown_done,
						    msecs_to_jiffies(30)),
			0UL);

	complete(&t->release);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&t->teardown_done, 5 * HZ),
			0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->calls), 1);
	KUNIT_EXPECT_TRUE(test, completion_done(&t->dcp->systemep_done));
}

static void systemep_queued_work_cancelled_puts_service_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, true, true);
	struct systemep_ctx *ctx = t->ep->quiesce_data;
	struct task_struct *thr;

	/* First announcement enters system_log_work and blocks. */
	system_init(t->service, "system", NULL, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->entered, 5 * HZ), 0UL);
	KUNIT_EXPECT_EQ(test, t->service->users, 1U);

	/* Second announcement queues a pending copy while the first is active. */
	system_init(t->service, "system", NULL, 0);
	KUNIT_EXPECT_EQ(test, t->service->users, 2U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->service, t->service);

	t->teardown_started = true;
	thr = kthread_run(systemep_test_quiesce_thread, t, "systemep-quiesce");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, thr);

	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&t->teardown_done,
						    msecs_to_jiffies(30)),
			0UL);

	complete(&t->release);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&t->teardown_done, 5 * HZ),
			0UL);

	/* Pending second run was cancelled before execution and its ref put. */
	KUNIT_EXPECT_EQ(test, atomic_read(&t->calls), 1);
	KUNIT_EXPECT_EQ(test, t->service->users, 0U);
	KUNIT_EXPECT_PTR_EQ(test, t->ep->quiesce_data, NULL);

	/* Repeated quiesce must be a safe no-op. */
	afk_quiesce(t->ep);
}

static void systemep_afk_quiesce_aborts_pending_cmd_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, false, false);
	DECLARE_COMPLETION_ONSTACK(cmd_done);
	bool aborted = false;

	set_bit(0, t->service->cmd_map);
	t->service->cmds[0].done = false;
	t->service->cmds[0].completion = &cmd_done;
	t->service->cmds[0].aborted = &aborted;

	afk_quiesce(t->ep);

	KUNIT_EXPECT_TRUE(test, aborted);
	KUNIT_EXPECT_TRUE(test, completion_done(&cmd_done));
	KUNIT_EXPECT_TRUE(test, t->service->cmds[0].free_on_ack);
	KUNIT_EXPECT_PTR_EQ(test, t->service->cmds[0].completion, NULL);
	KUNIT_EXPECT_TRUE(test, test_bit(0, t->service->cmd_map));
}

static void systemep_comp_unbind_drains_work_test(struct kunit *test)
{
	struct systemep_test_ctx *t = systemep_test_setup(test, true, true);
	struct apple_dcp *dcp = t->dcp;
	struct task_struct *thr;

	dcp_indicator_init(dcp);
	iomfb_queue_init(dcp);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->dcpavserv.lock);
	spin_lock_init(&dcp->metadata.lock);
	INIT_DELAYED_WORK(&dcp->hdmi_converter_off_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->peer_recall_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->bl_fallback_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->backlight.fade_work, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->brightness.fade_work, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, systemep_test_noop_work);
	INIT_WORK(&dcp->external_stop_work, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->external_stop_retry_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->typec_reconnect_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->announce_wq, systemep_test_noop_work);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, systemep_test_noop_work);
	INIT_WORK(&dcp->vblank_wq, systemep_test_noop_work);
	INIT_WORK(&dcp->dimensions_wq, systemep_test_noop_work);
	WRITE_ONCE(dcp->retain_dma, true);

	system_init(t->service, "system", NULL, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->entered, 5 * HZ), 0UL);

	t->teardown_started = true;
	thr = kthread_run(systemep_test_unbind_thread, t, "systemep-unbind");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, thr);

	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&t->teardown_done,
						    msecs_to_jiffies(30)),
			0UL);

	complete(&t->release);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&t->teardown_done, 5 * HZ),
			0UL);

	KUNIT_EXPECT_EQ(test, atomic_read(&t->calls), 1);
	KUNIT_EXPECT_EQ(test, t->service->users, 0U);
	KUNIT_EXPECT_PTR_EQ(test, t->ep->quiesce_data, NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&dcp->systemep_done));
}

static struct kunit_case systemep_test_cases[] = {
	KUNIT_CASE(systemep_verbose_disabled_noop_test),
	KUNIT_CASE(systemep_torndown_service_rejected_test),
	KUNIT_CASE(systemep_inflight_work_drained_before_free_test),
	KUNIT_CASE(systemep_queued_work_cancelled_puts_service_test),
	KUNIT_CASE(systemep_afk_quiesce_aborts_pending_cmd_test),
	KUNIT_CASE(systemep_comp_unbind_drains_work_test),
	{}
};

static struct kunit_suite systemep_test_suite = {
	.name = "apple-dcp-systemep",
	.test_cases = systemep_test_cases,
};

kunit_test_suite(systemep_test_suite);
#endif
