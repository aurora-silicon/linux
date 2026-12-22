// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Aurora Silicon */
/*
 * The internal panel's AV and DisplayPort services on DCP firmware 27.
 *
 * The panel's display processor announces its AV and DP services (device,
 * service, video interface, controllers, power, ambient compensation, HDCP)
 * and its descriptor manager on endpoints 0x24-0x31, and the AP opens them:
 * at boot, and again whenever the firmware announces them afresh after the
 * display pipeline powered on. Until the video interface is open, the
 * firmware does not export the panel's modes after such a power-on, so a
 * mode set waits for a link that never comes up.
 */

#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/of.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

#include "../afk.h"
#include "../dcp.h"
#include "../dcp-internal.h"

static const u8 panelav_endpoints[] = {
	0x24, 0x25, 0x28, 0x29, 0x2a, 0x2b, 0x2d, 0x31,
};

/* The call the AP makes right after it opens a service, all-zero data. */
struct panelav_open_call {
	u16 group;
	u32 command;
	u32 len;
	const char *word4;	/* the DT property giving the data's fifth word; the rest is zero */
};

static const struct panelav_open_call panelav_device_call = { 0, 0xc, 0x50 };
static const struct panelav_open_call panelav_controller_call = { 0, 0xc, 0x20 };
static const struct panelav_open_call panelav_sac_call = { 0, 0x7, 0x10 };
static const struct panelav_open_call panelav_hdcp_call = {
	4, 0x6, 0x20, "apple,panel-hdcp-open-arg"
};

struct panelav_call_work {
	struct work_struct work;
	struct apple_epic_service *service;
	const struct panelav_open_call *call;
};

static void panelav_call_worker(struct work_struct *work)
{
	struct panelav_call_work *w = container_of(work, struct panelav_call_work, work);
	struct apple_epic_service *service = w->service;
	void *data;
	int ret;

	data = kzalloc(w->call->len, GFP_KERNEL);
	if (data) {
		u32 word4 = 0;

		if (w->call->word4 && w->call->len >= 5 * sizeof(u32) &&
		    !of_property_read_u32(service->ep->dcp->dev->of_node, w->call->word4, &word4))
			put_unaligned_le32(word4, data + 4 * sizeof(u32));
		ret = afk_service_call(service, w->call->group, w->call->command,
				       data, w->call->len, 0, data, w->call->len, 0);
		if (ret)
			dev_warn(service->ep->dcp->dev,
				 "panel AV: ep %02x interface %u call %u:%#x: %d\n",
				 service->ep->endpoint, service->channel, w->call->group,
				 w->call->command, ret);
		kfree(data);
	}
	afk_service_put(service);
	kfree(w);
}

static void panelav_queue_call(struct apple_epic_service *service,
			       const struct panelav_open_call *call)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct workqueue_struct *wq = READ_ONCE(dcp->panelav_wq);
	struct panelav_call_work *w;

	if (!wq)
		return;
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return;
	w->service = afk_service_get(service);
	if (!w->service) {
		kfree(w);
		return;
	}
	w->call = call;
	INIT_WORK(&w->work, panelav_call_worker);
	/* Not on the endpoint's own queue: the reply arrives there. */
	queue_work(wq, &w->work);
}

/*
 * The video interface is opened between the firmware's plug, which ends by
 * closing it, and the firmware's next round of reports, after which it
 * exports the panel's modes only if the interface is open. The wait after
 * the announcement that puts the open there is the device tree's
 * (apple,panel-video-open-delay-us, where the boot loader is to put it);
 * without the property the interface is opened as it is announced. A wait
 * the driver would not sleep through is not taken from the device tree.
 */
#define PANELAV_VIDEO_OPEN_MAX_US	100000

struct panelav_open_work {
	struct work_struct work;
	struct apple_epic_service *service;
};

static void panelav_open_worker(struct work_struct *work)
{
	struct panelav_open_work *w = container_of(work, struct panelav_open_work, work);
	struct apple_epic_service *service = w->service;
	u32 wait_us = 0;
	int ret;

	of_property_read_u32(service->ep->dcp->dev->of_node, "apple,panel-video-open-delay-us",
			     &wait_us);
	if (wait_us > PANELAV_VIDEO_OPEN_MAX_US)
		wait_us = 0;
	if (wait_us)
		usleep_range(wait_us, wait_us + 300);
	ret = afk_service_open(service);
	if (ret)
		dev_warn(service->ep->dcp->dev, "panel AV: video interface %u OPEN failed: %d\n",
			 service->channel, ret);
	else {
		complete(&service->ep->dcp->v27_wake_video);
		dev_info(service->ep->dcp->dev, "panel AV: video interface %u opened\n",
			 service->channel);
	}
	afk_service_put(service);
	kfree(w);
}

static void panelav_init(struct apple_epic_service *service, const char *name,
			 const char *class, s64 unit)
{
	dev_dbg(service->ep->dcp->dev, "panel AV: ep %02x interface %u: %s (%s)\n",
		service->ep->endpoint, service->channel, name ?: "", class ?: "");
}

static void panelav_device_init(struct apple_epic_service *service,
				const char *name, const char *class, s64 unit)
{
	panelav_init(service, name, class, unit);
	panelav_queue_call(service, &panelav_device_call);
}

static void panelav_controller_init(struct apple_epic_service *service,
				    const char *name, const char *class, s64 unit)
{
	panelav_init(service, name, class, unit);
	panelav_queue_call(service, &panelav_controller_call);
}

static void panelav_sac_init(struct apple_epic_service *service,
			     const char *name, const char *class, s64 unit)
{
	panelav_init(service, name, class, unit);
	panelav_queue_call(service, &panelav_sac_call);
}

static void panelav_hdcp_init(struct apple_epic_service *service,
			      const char *name, const char *class, s64 unit)
{
	panelav_init(service, name, class, unit);
	/* The call's argument comes from the DT; without it the interface is only opened. */
	if (of_property_present(service->ep->dcp->dev->of_node, panelav_hdcp_call.word4))
		panelav_queue_call(service, &panelav_hdcp_call);
}

static void panelav_video_init(struct apple_epic_service *service,
			       const char *name, const char *class, s64 unit)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct workqueue_struct *wq = READ_ONCE(dcp->panelav_wq);
	struct panelav_open_work *w;

	panelav_init(service, name, class, unit);
	if (!wq)
		return;
	w = kzalloc(sizeof(*w), GFP_KERNEL);
	if (!w)
		return;
	w->service = afk_service_get(service);
	if (!w->service) {
		kfree(w);
		return;
	}
	INIT_WORK(&w->work, panelav_open_worker);
	queue_work(wq, &w->work);
}

/* The firmware's own calls to the SAC service: answered with its data, first word cleared. */
static int panelav_sac_call_v2(struct apple_epic_service *service, u16 group,
			       u32 command, const void *data, size_t size,
			       void *reply, size_t room)
{
	if (group != 1 || command)
		return -EOPNOTSUPP;
	memcpy(reply, data, min(size, room));
	memset(reply, 0, min_t(size_t, room, sizeof(u64)));
	return 0;
}

static const struct apple_epic_service_ops panelav_ops[] = {
	{ .name = "dcpav-controller-epic", .reusable = true, .init = panelav_controller_init },
	{ .name = "dcpdp-controller-epic", .reusable = true, .init = panelav_init },
	{ .name = "dcpav-power-epic", .reusable = true, .init = panelav_init },
	{
		.name = "dcpav-sac-epic",
		.reusable = true,
		.init = panelav_sac_init,
		.call_v2 = panelav_sac_call_v2,
	},
	{ .name = "dcpav-device-epic", .reusable = true, .init = panelav_init },
	{ .name = "dcpdp-device-epic", .reusable = true, .init = panelav_device_init },
	{ .name = "dcpav-service-epic", .reusable = true, .init = panelav_init },
	{ .name = "dcpdp-service-epic", .reusable = true, .init = panelav_init },
	{
		.name = "dcpav-video-interface-epic",
		.reusable = true,
		.open_later = true,
		.init = panelav_video_init,
	},
	{ .name = "dcpdptx-hdcp-interface", .reusable = true, .init = panelav_hdcp_init },
	{},
};

/* The descriptor manager announces no EPIC keys: it is matched by its name. */
static const struct apple_epic_service_ops panelav_md_ops[] = {
	{ .name = "md-manager", .reusable = true, .init = panelav_init },
	{},
};

static bool panelav_has_endpoint(struct apple_dcp *dcp, u8 id)
{
	KUNIT_STATIC_STUB_REDIRECT(panelav_has_endpoint, dcp, id);
	return apple_rtkit_has_endpoint(dcp->rtk, id);
}

static int panelav_start_ep(struct apple_dcp_afkep *ep)
{
	KUNIT_STATIC_STUB_REDIRECT(panelav_start_ep, ep);
	return afk_start(ep);
}

static int panelav_add_action(struct device *dev, void (*action)(void *),
			      void *data)
{
	KUNIT_STATIC_STUB_REDIRECT(panelav_add_action, dev, action, data);
	return devm_add_action_or_reset(dev, action, data);
}

struct panelav_cleanup_ctx {
	struct apple_dcp *dcp;
	struct workqueue_struct *wq;
	struct apple_dcp_afkep *eps[ARRAY_SIZE(panelav_endpoints)];
};

static void panelav_cleanup(void *data)
{
	struct panelav_cleanup_ctx *cleanup = data;
	struct apple_dcp *dcp = cleanup->dcp;
	unsigned int i;

	cmpxchg(&dcp->panelav_wq, cleanup->wq, NULL);
	for (i = 0; i < ARRAY_SIZE(panelav_endpoints); i++) {
		struct apple_dcp_afkep *ep = cleanup->eps[i];

		if (!ep)
			continue;
		afk_quiesce(ep);
		cmpxchg(&dcp->panelav[panelav_endpoints[i] - 0x20], ep, NULL);
	}
	destroy_workqueue(cleanup->wq);
}

/* Started after IOMFB; a failure leaves the panel as it is. */
int panelavep_init(struct apple_dcp *dcp)
{
	struct panelav_cleanup_ctx *cleanup;
	struct workqueue_struct *wq;
	unsigned int i, started = 0;
	int ret;

	cleanup = devm_kzalloc(dcp->dev, sizeof(*cleanup), GFP_KERNEL);
	if (!cleanup)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(panelav_endpoints); i++) {
		u8 id = panelav_endpoints[i];
		struct apple_dcp_afkep *ep;

		if (!panelav_has_endpoint(dcp, id))
			continue;
		ep = afk_init(dcp, id, id == 0x31 ? panelav_md_ops : panelav_ops);
		if (IS_ERR(ep))
			return PTR_ERR(ep);
		ep->match_epic_name = id != 0x31;
		ep->inline_v2 = true;
		cleanup->eps[i] = ep;
	}

	/*
	 * Quiesce the endpoints before destroying the workqueue so no
	 * announcement callback can queue new work after teardown starts and
	 * any pending call or open finishes before its endpoint is freed.
	 * Not ordered: the video interface's OPEN must not wait behind a call.
	 */
	wq = alloc_workqueue("apple-dcp-panelav", WQ_UNBOUND, 0);
	if (!wq)
		return -ENOMEM;

	cleanup->dcp = dcp;
	cleanup->wq = wq;
	WRITE_ONCE(dcp->panelav_wq, wq);

	ret = panelav_add_action(dcp->dev, panelav_cleanup, cleanup);
	if (ret)
		return ret;

	for (i = 0; i < ARRAY_SIZE(panelav_endpoints); i++) {
		if (!cleanup->eps[i])
			continue;
		WRITE_ONCE(dcp->panelav[panelav_endpoints[i] - 0x20],
			   cleanup->eps[i]);
		ret = panelav_start_ep(cleanup->eps[i]);
		if (ret) {
			dev_warn(dcp->dev, "panel AV endpoint %#04x did not start: %d\n",
				 panelav_endpoints[i], ret);
			continue;
		}
		started |= BIT(i);
	}
	dev_info(dcp->dev, "panel AV and DP service endpoints started: %u of %zu\n",
		 hweight32(started), ARRAY_SIZE(panelav_endpoints));
	return 0;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST)
#include <linux/completion.h>
#include <kunit/device.h>
#include <kunit/test.h>

struct panelav_teardown_test_ctx {
	struct apple_dcp *dcp;
	struct apple_dcp_afkep *ep;
	struct work_struct probe_work;
	struct completion probe_entered;
	struct completion quiesce_done;
	atomic_t quiesce_ran;
	bool quiesce_saw_wq_null;
	bool quiesce_saw_panelav_routed;
	bool wq_saw_quiesced;
	bool wq_saw_stopping;
	bool wq_saw_ep_wq_null;
	bool wq_saw_panelav_cleared;
};

static struct panelav_teardown_test_ctx *panelav_test_ctx;

static bool panelav_test_has_ep24(struct apple_dcp *dcp, u8 id)
{
	return id == 0x24;
}

static int panelav_test_start_ep_ok(struct apple_dcp_afkep *ep)
{
	return 0;
}

static int panelav_test_add_action_enomem(struct device *dev,
					  void (*action)(void *), void *data)
{
	action(data);
	return -ENOMEM;
}

static void panelav_test_ep_quiesce(struct apple_dcp_afkep *ep)
{
	struct panelav_teardown_test_ctx *ctx = panelav_test_ctx;

	if (!ctx || ep != ctx->ep)
		return;
	if (atomic_inc_return(&ctx->quiesce_ran) == 1) {
		ctx->quiesce_saw_wq_null = !READ_ONCE(ctx->dcp->panelav_wq);
		ctx->quiesce_saw_panelav_routed =
			READ_ONCE(ctx->dcp->panelav[0x24 - 0x20]) == ep;
	}
	complete(&ctx->quiesce_done);
}

static void panelav_test_wq_probe_work(struct work_struct *work)
{
	struct panelav_teardown_test_ctx *ctx =
		container_of(work, struct panelav_teardown_test_ctx, probe_work);
	unsigned long deadline;

	complete(&ctx->probe_entered);
	wait_for_completion_timeout(&ctx->quiesce_done, msecs_to_jiffies(50));
	deadline = jiffies + msecs_to_jiffies(50);
	while (READ_ONCE(ctx->dcp->panelav[0x24 - 0x20]) &&
	       time_before(jiffies, deadline))
		cond_resched();
	ctx->wq_saw_quiesced = atomic_read(&ctx->quiesce_ran) > 0;
	ctx->wq_saw_stopping = READ_ONCE(ctx->ep->stopping);
	ctx->wq_saw_ep_wq_null = !READ_ONCE(ctx->ep->wq);
	ctx->wq_saw_panelav_cleared = !READ_ONCE(ctx->dcp->panelav[0x24 - 0x20]);
}

static void panelav_teardown_quiesces_before_wq_destroy_test(struct kunit *test)
{
	struct panelav_teardown_test_ctx *ctx;
	struct workqueue_struct *wq_after;
	struct apple_dcp_afkep *ep_after;
	struct apple_dcp *dcp;
	struct device *dev;
	void *group;
	int ret;

	kunit_activate_static_stub(test, panelav_has_endpoint, panelav_test_has_ep24);
	kunit_activate_static_stub(test, panelav_start_ep, panelav_test_start_ep_ok);

	dev = kunit_device_register(test, "panelav-teardown-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	spin_lock_init(&dcp->afk_tx_lock);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	ret = panelavep_init(dcp);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->panelav_wq);
	KUNIT_ASSERT_NOT_NULL(test, dcp->panelav[0x24 - 0x20]);

	ctx->dcp = dcp;
	ctx->ep = dcp->panelav[0x24 - 0x20];
	init_completion(&ctx->probe_entered);
	init_completion(&ctx->quiesce_done);
	atomic_set(&ctx->quiesce_ran, 0);
	ctx->ep->quiesce = panelav_test_ep_quiesce;
	panelav_test_ctx = ctx;

	INIT_WORK(&ctx->probe_work, panelav_test_wq_probe_work);
	queue_work(dcp->panelav_wq, &ctx->probe_work);
	KUNIT_ASSERT_TRUE(test,
			  wait_for_completion_timeout(&ctx->probe_entered, HZ * 5) != 0);

	/*
	 * Releasing the devres group must clear dcp->panelav_wq first, quiesce
	 * the panelav endpoint while dcp->panelav[] is still routed, and then
	 * unpublish dcp->panelav[] before draining and destroying panelav_wq.
	 */
	devres_release_group(dev, group);
	panelav_test_ctx = NULL;

	KUNIT_EXPECT_TRUE(test, ctx->quiesce_saw_wq_null);
	KUNIT_EXPECT_TRUE(test, ctx->quiesce_saw_panelav_routed);
	KUNIT_EXPECT_TRUE(test, ctx->wq_saw_quiesced);
	KUNIT_EXPECT_TRUE(test, ctx->wq_saw_stopping);
	KUNIT_EXPECT_TRUE(test, ctx->wq_saw_ep_wq_null);
	KUNIT_EXPECT_TRUE(test, ctx->wq_saw_panelav_cleared);
	wq_after = READ_ONCE(dcp->panelav_wq);
	ep_after = READ_ONCE(dcp->panelav[0x24 - 0x20]);
	KUNIT_EXPECT_NULL(test, wq_after);
	KUNIT_EXPECT_NULL(test, ep_after);
}

static void panelav_init_action_fail_clears_wq_test(struct kunit *test)
{
	struct workqueue_struct *wq_after;
	struct apple_dcp *dcp;
	struct device *dev;
	void *group;
	int ret;

	kunit_activate_static_stub(test, panelav_has_endpoint, panelav_test_has_ep24);
	kunit_activate_static_stub(test, panelav_start_ep, panelav_test_start_ep_ok);
	kunit_activate_static_stub(test, panelav_add_action, panelav_test_add_action_enomem);

	dev = kunit_device_register(test, "panelav-fail-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	spin_lock_init(&dcp->afk_tx_lock);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);

	ret = panelavep_init(dcp);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	/* Failed action registration must not leave a freed wq in dcp->panelav_wq. */
	wq_after = READ_ONCE(dcp->panelav_wq);
	KUNIT_EXPECT_NULL(test, wq_after);

	devres_release_group(dev, group);
}

static void panelav_null_wq_skips_queue_test(struct kunit *test)
{
	struct apple_epic_service *service;
	struct apple_dcp_afkep *ep;
	struct apple_dcp *dcp;
	struct device *dev;

	dev = kunit_device_register(test, "panelav-null-wq-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	service = kunit_kzalloc(test, sizeof(*service), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, service);

	dcp->dev = dev;
	ep->dcp = dcp;
	ep->endpoint = 0x24;
	service->ep = ep;
	service->enabled = true;
	spin_lock_init(&service->lock);

	/* With panelav_wq cleared, announcement helpers must not queue or pin. */
	panelav_queue_call(service, &panelav_device_call);
	panelav_video_init(service, "video", "dcpav-video-interface-epic", 0);
	KUNIT_EXPECT_EQ(test, service->users, 0U);
}

static struct kunit_case panelav_test_cases[] = {
	KUNIT_CASE(panelav_teardown_quiesces_before_wq_destroy_test),
	KUNIT_CASE(panelav_init_action_fail_clears_wq_test),
	KUNIT_CASE(panelav_null_wq_skips_queue_test),
	{}
};

static struct kunit_suite panelav_test_suite = {
	.name = "apple-dcp-panelav",
	.test_cases = panelav_test_cases,
};

kunit_test_suite(panelav_test_suite);
#endif
