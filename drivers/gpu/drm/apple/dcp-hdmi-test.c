// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by dcp-hdmi.c: the unplugs held for an HDMI display, with the real work, lock
 * and HPD line. tools/asahi/dcp-hdmi-held-unplug-tests.py has the timelines and the races.
 */
#include <kunit/device.h>
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/gpio/driver.h>
#include <linux/gpio/machine.h>
#include <linux/kthread.h>
#include <linux/mux/driver.h>
#include <linux/platform_device.h>

#include "dcp.h"
#include "dcp-fabric-internal.h"

/* For a thread or work that is on its way. Only a test that hangs takes that long. */
#define HDMI_HOLD_TEST_WAIT	(10 * HZ)

struct hdmi_hold_test {
	struct apple_dcp dcp;
	struct platform_device *pdev;
	struct apple_connector con;
	struct gpio_chip gc;
	int hpd;
	/* Stop who reads HPD, with unplug_lock held, until the test lets it go on. */
	bool stop_reader;
	struct completion reading, read_on, done;
	atomic_t events;
	unsigned int connects, retries;
	/* A Type-C display's route, and what is found as the crossbar leads there. */
	struct apple_dcp_typec_port port;
	struct apple_dcp_typec_route route;
	struct mux_chip *xbar;
	int xbar_ret, xbar_connect;
	bool xbar_connected, xbar_held;
};

static int hdmi_hold_line_direction(struct gpio_chip *gc, unsigned int line)
{
	return GPIO_LINE_DIRECTION_IN;
}

static int hdmi_hold_line_get(struct gpio_chip *gc, unsigned int line)
{
	struct hdmi_hold_test *t = gpiochip_get_data(gc);

	if (xchg(&t->stop_reader, false)) {
		complete(&t->reading);
		wait_for_completion(&t->read_on);
	}
	return READ_ONCE(t->hpd);
}

static void hdmi_hold_line_free(void *desc)
{
	gpiochip_free_own_desc(desc);
}

static void hdmi_hold_noop(struct work_struct *work)
{
}

/* The connector's hotplug work, which tells userspace. */
static void hdmi_hold_event(struct work_struct *work)
{
	struct hdmi_hold_test *t = container_of(work, struct hdmi_hold_test, con.hotplug_wq);

	atomic_inc(&t->events);
}

static void hdmi_hold_exit(void *data)
{
	struct hdmi_hold_test *t = data;

	complete_all(&t->read_on);
	dcp_hdmi_connect_retry_stop(&t->dcp);
	dcp_hdmi_disable(&t->dcp);
	cancel_work_sync(&t->con.hotplug_wq);
	cancel_work_sync(&t->con.bl_sync_wq);
	cancel_work_sync(&t->dcp.vblank_wq);
}

static int hdmi_hold_xbar_set(struct mux_control *mux, int state)
{
	struct hdmi_hold_test *t = *(struct hdmi_hold_test **)mux_chip_priv(mux->chip);

	t->xbar_connected = t->con.connected;
	t->xbar_held = t->dcp.mode_state.unplug_held;
	t->xbar_connect = dcp_dptx_connect(&t->dcp, 0);
	return t->xbar_ret;
}

static const struct mux_control_ops hdmi_hold_xbar_ops = {
	.set = hdmi_hold_xbar_set,
};

/* A display with its HPD high, as the loader left it: nobody has plugged it in since. */
static struct hdmi_hold_test *hdmi_hold_init(struct kunit *test)
{
	struct hdmi_hold_test *t;
	struct apple_dcp *dcp;
	struct gpio_chip *gc;
	struct device *dev;

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	test->priv = t;
	init_completion(&t->reading);
	init_completion(&t->read_on);
	init_completion(&t->done);

	dev = kunit_device_register(test, "dcp-hdmi-hold-lines");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	gc = &t->gc;
	gc->label = "dcp-hdmi-hold-lines";
	gc->owner = THIS_MODULE;
	gc->parent = dev;
	gc->base = -1;
	gc->ngpio = 1;
	gc->can_sleep = true;
	gc->get_direction = hdmi_hold_line_direction;
	gc->get = hdmi_hold_line_get;
	t->hpd = 1;
	KUNIT_ASSERT_EQ(test, devm_gpiochip_add_data(dev, gc, t), 0);

	t->pdev = kunit_platform_device_alloc(test, "dcp-hdmi-hold", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev), 0);
	dcp = &t->dcp;
	platform_set_drvdata(t->pdev, dcp);
	dcp->dev = &t->pdev->dev;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = gpiochip_request_own_desc(gc, 0, "dcp-hdmi-hold", GPIO_ACTIVE_HIGH,
						  GPIOD_IN);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dcp->hdmi_hpd);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, hdmi_hold_line_free, dcp->hdmi_hpd),
			0);
	dcp->connector = &t->con;
	dcp->fixed_connector = &t->con;
	dcp->mode_state.valid = true;
	spin_lock_init(&dcp->mode_state.lock);
	spin_lock_init(&dcp->hdr.lock);
	mutex_init(&dcp->hpd_mutex);
	mutex_init(&dcp->tb_lock);
	mutex_init(&dcp->tb_event_lock);
	mutex_init(&dcp->modes_lock);
	INIT_WORK(&dcp->tb_event_work, hdmi_hold_noop);
	INIT_WORK(&dcp->vblank_wq, hdmi_hold_noop);
	INIT_DELAYED_WORK(&dcp->hdmi_connect_retry_wq, dcp_hdmi_connect_retry_work);
	dcp->hdmi_connect_retry_ready = true;

	apple_connector_edid_init(&t->con);
	INIT_WORK(&t->con.hotplug_wq, hdmi_hold_event);
	INIT_WORK(&t->con.bl_sync_wq, hdmi_hold_noop);
	t->con.dcp = t->pdev;
	t->con.connected = true;

	t->xbar = devm_mux_chip_alloc(dev, 1, sizeof(t));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->xbar);
	t->xbar->ops = &hdmi_hold_xbar_ops;
	t->xbar->mux[0].states = 1;
	*(struct hdmi_hold_test **)mux_chip_priv(t->xbar) = t;
	t->route.dcp = dcp;
	t->route.port = &t->port;
	t->route.xbar = &t->xbar->mux[0];
	/* A connect asks for one before it asks whether it is admitted. */
	dcp->phy = (struct phy *)t;

	KUNIT_ASSERT_EQ(test, dcp_hdmi_init(dcp), 0);
	KUNIT_ASSERT_NOT_NULL(test, dcp->hdmi);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, hdmi_hold_exit, t), 0);
	dcp_hdmi_bind(dcp);
	dcp_hdmi_enable(dcp);
	return t;
}

static bool hdmi_hold_pending(struct hdmi_hold_test *t)
{
	return delayed_work_pending(&t->dcp.hdmi->unplug_work);
}

/* What decides about a held unplug is @ms older. */
static void hdmi_hold_age(struct hdmi_hold_test *t, unsigned int ms)
{
	struct dcp_hdmi_wait *wait = &t->dcp.hdmi->wait;

	guard(mutex)(&t->dcp.hdmi->unplug_lock);
	wait->low_since -= msecs_to_jiffies(ms);
	wait->hpd_tells -= msecs_to_jiffies(ms);
	wait->end -= msecs_to_jiffies(ms);
}

/* After @ms: the work looks, if it is to do so at all. */
static void hdmi_hold_pass(struct hdmi_hold_test *t, unsigned int ms)
{
	hdmi_hold_age(t, ms);
	flush_delayed_work(&t->dcp.hdmi->unplug_work);
}

/* The work has looked, and does so again in @ms. */
static void hdmi_hold_looks_in(struct kunit *test, struct hdmi_hold_test *t, unsigned int ms)
{
	struct delayed_work *work = &t->dcp.hdmi->unplug_work;
	unsigned int left;

	flush_delayed_work(work);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(work));
	left = jiffies_to_msecs(work->timer.expires - jiffies);
	KUNIT_EXPECT_LE(test, left, ms);
	KUNIT_EXPECT_GT(test, left + 1000, ms);
}

/* The display was lit a while ago. */
static struct hdmi_hold_test *hdmi_hold_init_lit(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init(test);

	dcp_hdmi_set_crtc(&t->dcp, true);
	hdmi_hold_age(t, 60 * MSEC_PER_SEC);
	return t;
}

/* When the display of a held unplug is gone. */
static void hdmi_hold_wait_test(struct kunit *test)
{
	enum { FAILED = -EIO, LOW = 0, HIGH = 1 };
	enum { EVENT = -1 };
	static const struct {
		const char *name;
		bool crtc_on, powered;	/* the converter gets its power as it begins */
		struct { unsigned int at; bool edge; int hpd, left; } look[8];
	} cases[] = {
		{ "standby", false, false, {
			{ 0, false, HIGH, EVENT }, { 60000, false, LOW, 3000 },
			{ 62900, false, LOW, 100 }, { 63000, false, LOW, 0 } } },
		{ "standby, a break", false, false, {
			{ 0, false, LOW, 3000 }, { 2000, false, HIGH, EVENT },
			{ 2100, false, LOW, 3000 } } },
		{ "standby, a break that no look finds", false, false, {
			{ 0, false, LOW, 3000 }, { 2000, true, LOW, 3000 },
			{ 3000, false, LOW, 2000 } } },
		{ "standby, HPD unknown", false, false, {
			{ 0, false, LOW, 3000 }, { 2000, false, FAILED, 500 },
			{ 2500, false, LOW, 3000 } } },
		{ "standby, the converter gets its power", false, true, {
			{ 0, false, LOW, 10000 }, { 1000, true, HIGH, EVENT },
			{ 2000, true, LOW, 8000 }, { 8000, true, LOW, 3000 },
			{ 11000, false, LOW, 0 } } },
		{ "lit", true, false, {
			{ 0, false, HIGH, 10000 }, { 4000, true, LOW, 500 },
			{ 4300, true, HIGH, 5700 }, { 6000, true, LOW, 500 },
			{ 6500, false, LOW, 0 } } },
		{ "lit, no plug", true, false, {
			{ 0, false, HIGH, 10000 }, { 5000, false, FAILED, 500 },
			{ 9700, false, FAILED, 300 }, { 9800, true, LOW, 200 },
			{ 10000, false, HIGH, 0 } } },
		{ "lit, no plug, HPD unknown", true, false, { { 10000, false, FAILED, 0 } } },
		{ "the converter gets its power", true, true, {
			{ 600, true, LOW, 9400 }, { 2700, true, HIGH, 7300 },
			{ 9900, true, LOW, 100 }, { 10000, false, LOW, 0 } } },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(cases); i++) {
		const unsigned long start = jiffies;
		struct dcp_hdmi_wait w = { .hpd_tells = start };

		if (cases[i].powered)
			dcp_hdmi_wait_powered(&w, start);
		dcp_hdmi_wait_begin(&w, start);
		for (unsigned int n = 0; n < ARRAY_SIZE(cases[i].look); n++) {
			unsigned int at = cases[i].look[n].at;
			unsigned long left;

			if (n && !at)
				break;
			if (cases[i].look[n].edge)
				dcp_hdmi_wait_edge(&w);
			left = dcp_hdmi_wait_left(&w, cases[i].crtc_on, cases[i].look[n].hpd,
						  start + msecs_to_jiffies(at));
			KUNIT_EXPECT_EQ_MSG(test, left == DCP_HDMI_WAIT_EVENT ? EVENT :
					    (int)jiffies_to_msecs(left), cases[i].look[n].left,
					    "%s, at %u ms", cases[i].name, at);
		}
	}
}

/* In standby, high HPD is a display that is still there, until HPD falls and stays low. */
static void hdmi_hold_standby_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_set_crtc(dcp, false);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.valid);
	flush_delayed_work(&dcp->hdmi->unplug_work);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_unplug_pending(dcp));
	hdmi_hold_age(t, 3600 * MSEC_PER_SEC);

	/* The firmware repeats the unplug just as HPD falls. */
	WRITE_ONCE(t->hpd, 0);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_unplug_pending(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_OFF_UNPLUG_MS);
	hdmi_hold_age(t, 2000);
	dcp_hdmi_hpd_observed(dcp, false, false);
	hdmi_hold_looks_in(test, t, DCP_HDMI_OFF_UNPLUG_MS);
	KUNIT_EXPECT_TRUE(test, t->con.connected);

	hdmi_hold_pass(t, DCP_HDMI_OFF_UNPLUG_MS);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	flush_work(&t->con.hotplug_wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->events), 1);

	/* The display is reported gone, so there is nothing more to hold. */
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
}

/*
 * The driver's start releases the display that the loader lit, and its unplug is no
 * standby. Once the firmware has plugged it in, a display that was never lit is in standby
 * like any other. Nothing has replaced the loader's picture yet, which hears of the unplug.
 */
static void hdmi_hold_unlit_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init(test);
	struct apple_dcp *dcp = &t->dcp;

	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_replugged(dcp);

	atomic_set(&dcp->boot_scanout_state, DCP_BOOT_SCANOUT_FW_CONNECTED);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_EXPECT_FALSE(test, atomic_read(&dcp->boot_scanout_state) &
				 DCP_BOOT_SCANOUT_FW_CONNECTED);
	flush_delayed_work(&dcp->hdmi->unplug_work);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
}

/* After the converter's blink, the plug is to follow within ten seconds, unless HPD falls. */
static void hdmi_hold_blink_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_powered_on(dcp);
	dcp_hdmi_hpd_observed(dcp, false, false);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_hpd_observed(dcp, true, false);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_hpd_observed(dcp, true, true);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	/* Its plug ends it, and another unplug is reported at once. */
	dcp_hdmi_replugged(dcp);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&dcp->mode_state, true, &t->con.connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));

	dcp_hdmi_hpd_observed(dcp, false, false);
	dcp_hdmi_hpd_observed(dcp, true, true);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	WRITE_ONCE(t->hpd, 0);
	dcp_hdmi_hpd_observed(dcp, false, false);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HPD_DEBOUNCE_MS);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	hdmi_hold_pass(t, DCP_HDMI_HPD_DEBOUNCE_MS);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	flush_work(&t->con.hotplug_wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->events), 1);
}

/* Nobody looks at HPD in a sleep, and it tells nothing for ten seconds after it. */
static void hdmi_hold_sleep_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	dcp_hdmi_disable(dcp);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	WRITE_ONCE(t->hpd, 0);

	dcp_hdmi_enable(dcp);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	hdmi_hold_pass(t, DCP_HDMI_HOLD_MS);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
}

static int hdmi_hold_take(struct hdmi_hold_test *t)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	return dcp_typec_route_activate(&t->route, t->route.xbar);
}

/*
 * A Type-C display takes the pipeline. Before the crossbar leads there, the HDMI display
 * is gone with all that is held for it, and nobody connects it again meanwhile.
 */
static void hdmi_hold_take_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	WRITE_ONCE(t->hpd, 0);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_OFF_UNPLUG_MS);
	KUNIT_EXPECT_NE(test, dcp_dptx_connect(dcp, 0), -ESTALE);

	t->xbar_ret = -EIO;
	t->xbar_connected = true;
	KUNIT_ASSERT_EQ(test, hdmi_hold_take(t), -EIO);
	KUNIT_EXPECT_FALSE(test, t->xbar_connected);
	KUNIT_EXPECT_FALSE(test, t->xbar_held);
	KUNIT_EXPECT_EQ(test, t->xbar_connect, -ESTALE);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	flush_work(&t->con.hotplug_wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->events), 1);
	/* It did not work out: the pipeline is the HDMI display's again. */
	KUNIT_EXPECT_NE(test, dcp_dptx_connect(dcp, 0), -ESTALE);
	t->con.connected = true;
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));

	/* As a part of a larger move, it leaves the end of that to the caller. */
	WRITE_ONCE(dcp->typec_follow_retiring, true);
	t->xbar_ret = 0;
	KUNIT_ASSERT_EQ(test, hdmi_hold_take(t), 0);
	KUNIT_EXPECT_TRUE(test, dcp->typec_follow_retiring);
	WRITE_ONCE(dcp->typec_follow_retiring, false);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(dcp->active_typec_route), &t->route);
	t->con.connected = true;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	mux_control_deselect(t->route.xbar);
}

/*
 * The CRTC of the HDMI display goes off with HPD low. That disconnects the display and
 * releases its link, but not those of a Type-C display that has the pipeline by now, or is
 * about to.
 */
static void hdmi_hold_off_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	/* A release clears it, also without a DPTX service. */
	dcp->dptxport[0].tile_hint = true;
	WRITE_ONCE(dcp->typec_follow_retiring, true);
	dcp_fixed_display_gone(dcp);
	WRITE_ONCE(dcp->typec_follow_retiring, false);
	WRITE_ONCE(dcp->active_typec_route, &t->route);
	dcp_fixed_display_gone(dcp);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	KUNIT_EXPECT_TRUE(test, dcp->dptxport[0].tile_hint);

	WRITE_ONCE(dcp->active_typec_route, NULL);
	dcp_fixed_display_gone(dcp);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, dcp->dptxport[0].tile_hint);
}

/*
 * A Type-C display that waits is offered the pipeline once, ten seconds after HPD fell. As
 * long as DRM shows the HDMI display, that is put off: its unplug is held, or still to come.
 */
static void hdmi_hold_offer_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;
	struct dcp_fabric_presence *presence = &dcp->hdmi_presence;
	struct delayed_work *settle = &dcp->hdmi_settle_wq;
	const unsigned long hold = msecs_to_jiffies(DCP_HDMI_HOLD_MS);
	unsigned long deadline = jiffies + hold / 2;

	dcp->fixed_phy = (struct phy *)t;
	dcp->nr_typec_routes = 1;
	raw_spin_lock_init(&dcp->hdmi_presence_lock);
	INIT_DELAYED_WORK(settle, dcp_hdmi_settle_work);
	WRITE_ONCE(t->hpd, 0);

	/* It is too early. */
	dcp_fabric_presence_edge(presence, deadline, 0);
	dcp_hdmi_settle_work(&settle->work);
	KUNIT_EXPECT_EQ(test, presence->deadline, deadline);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(settle));

	dcp_fabric_presence_edge(presence, jiffies, 0);
	dcp_hdmi_settle_work(&settle->work);
	KUNIT_EXPECT_EQ(test, presence->state, DCP_FABRIC_SETTLING);
	KUNIT_EXPECT_TRUE(test, time_after(presence->deadline, jiffies + hold - HZ));
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(settle));

	t->con.connected = false;
	dcp_fabric_presence_edge(presence, jiffies, 0);
	dcp_hdmi_settle_work(&settle->work);
	KUNIT_EXPECT_EQ(test, presence->state, DCP_FABRIC_ABSENT);
	KUNIT_EXPECT_FALSE(test, cancel_delayed_work_sync(settle));
	dcp->nr_typec_routes = 0;
}

/* An HDMI display that yields is disconnected, which ends what is held for it. */
static void hdmi_hold_yield_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	dcp->hdmi_yielded = true;
	dcp_hdmi_yield_link(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
	t->con.connected = true;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	flush_delayed_work(&dcp->hdmi->unplug_work);
	flush_work(&t->con.hotplug_wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&t->events), 1);
}

static void hdmi_hold_run(struct kunit *test, struct hdmi_hold_test *t, int (*thread)(void *))
{
	struct task_struct *task;

	task = kthread_run(thread, t, "dcp-hdmi-hold");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
}

static int hdmi_hold_unbind_thread(void *data)
{
	struct hdmi_hold_test *t = data;

	dcp_hdmi_unbind(&t->dcp);
	complete(&t->done);
	return 0;
}

/*
 * The DRM device goes while the work looks at a held unplug. The work is through with the
 * connectors before they go, and does not come back, also as the firmware still calls back.
 */
static void hdmi_hold_unbind_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	WRITE_ONCE(t->hpd, 0);
	WRITE_ONCE(t->stop_reader, true);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->reading, HDMI_HOLD_TEST_WAIT), 0);
	hdmi_hold_run(test, t, hdmi_hold_unbind_thread);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&t->done, HZ / 20), 0);
	complete_all(&t->read_on);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->done, HDMI_HOLD_TEST_WAIT), 0);

	KUNIT_EXPECT_FALSE(test, dcp_hdmi_unplug_pending(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_hpd_observed(dcp, false, false);
	dcp_hdmi_set_crtc(dcp, true);
	dcp_hdmi_replugged(dcp);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_unplug_pending(dcp));
	KUNIT_EXPECT_TRUE(test, t->con.connected);

	/* Another start: the display is not known until its plug. */
	dcp_hdmi_set_crtc(dcp, false);
	dcp_hdmi_bind(dcp);
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_hold_unplug(dcp));
	dcp_hdmi_replugged(dcp);
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
}

static int hdmi_hold_plug_thread(void *data)
{
	struct hdmi_hold_test *t = data;

	dcp_hdmi_replugged(&t->dcp);
	dcp_mode_hotplug(&t->dcp.mode_state, true, &t->con.connected);
	complete(&t->done);
	return 0;
}

/*
 * The firmware plugs the display in while the work that looks at its unplug reads HPD
 * low. The report comes first, all of it, and the plug brings the display back.
 */
static void hdmi_hold_plug_in_report_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	WRITE_ONCE(t->hpd, 0);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_OFF_UNPLUG_MS);
	hdmi_hold_age(t, DCP_HDMI_OFF_UNPLUG_MS);
	WRITE_ONCE(t->stop_reader, true);
	mod_delayed_work(system_freezable_wq, &dcp->hdmi->unplug_work, 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->reading, HDMI_HOLD_TEST_WAIT), 0);

	hdmi_hold_run(test, t, hdmi_hold_plug_thread);
	KUNIT_EXPECT_EQ(test, wait_for_completion_timeout(&t->done, HZ / 20), 0);
	KUNIT_EXPECT_TRUE(test, dcp->mode_state.unplug_held);

	complete_all(&t->read_on);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&t->done, HDMI_HOLD_TEST_WAIT), 0);
	flush_delayed_work(&dcp->hdmi->unplug_work);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
	flush_work(&t->con.hotplug_wq);
	KUNIT_EXPECT_GE(test, atomic_read(&t->events), 1);
}

/*
 * The CRTC comes on with an unplug held. The converter may blink HPD as it powers up, so
 * only the time decides, also for a work that was on its way before.
 */
static void hdmi_hold_poweron_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp_hdmi_set_crtc(dcp, false);
	WRITE_ONCE(t->hpd, 0);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	hdmi_hold_looks_in(test, t, DCP_HDMI_OFF_UNPLUG_MS);
	hdmi_hold_age(t, DCP_HDMI_OFF_UNPLUG_MS);
	dcp_hdmi_set_crtc(dcp, true);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	KUNIT_EXPECT_TRUE(test, t->con.connected);

	/* No plug in all that time: the display is gone, whatever HPD says. */
	WRITE_ONCE(t->hpd, 1);
	dcp_hdmi_hpd_observed(dcp, true, false);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	hdmi_hold_pass(t, DCP_HDMI_HOLD_MS);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
}

/*
 * On some Macs a work sets the link up again after a sleep. dcp_poweron() and
 * dcp_poweroff() leave the pipe alone until that is done, but the hold has to know the
 * CRTC: without the plug it ends with the CRTC on, and not if that is off. Then that work
 * waits for the plug no more, or the power-off of the CRTC would leave the pipe alone, too.
 */
static void hdmi_hold_relinking_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	dcp->ext_relinking = true;
	dcp->ext_plug_wait = true;
	dcp_poweroff(t->pdev);
	KUNIT_ASSERT_TRUE(test, dcp_hdmi_hold_unplug(dcp));
	flush_delayed_work(&dcp->hdmi->unplug_work);
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, hdmi_hold_pending(t));

	KUNIT_ASSERT_EQ(test, dcp_poweron(t->pdev), 0);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);

	/* A pipe that is powered on once more does not put the end off. */
	hdmi_hold_age(t, 9000);
	KUNIT_ASSERT_EQ(test, dcp_poweron(t->pdev), 0);
	hdmi_hold_looks_in(test, t, 1000);
	KUNIT_EXPECT_TRUE(test, dcp->ext_relinking);
	hdmi_hold_pass(t, 1000);
	KUNIT_EXPECT_FALSE(test, t->con.connected);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
	KUNIT_EXPECT_FALSE(test, dcp->ext_relinking);
}

static int hdmi_hold_connect(struct apple_dcp *dcp, u32 port)
{
	struct hdmi_hold_test *t = kunit_get_current_test()->priv;

	t->connects++;
	return -ETIMEDOUT;
}

static int hdmi_hold_retry(struct apple_dcp *dcp)
{
	struct hdmi_hold_test *t = kunit_get_current_test()->priv;

	t->retries++;
	return 0;
}

/*
 * A sleep took the link, but the firmware never reported the unplug. Without a link it
 * has no display plugged in all the same: mode sets wait, and a connect that fails is
 * tried again.
 */
static void hdmi_hold_link_lost_test(struct kunit *test)
{
	struct hdmi_hold_test *t = hdmi_hold_init_lit(test);
	struct apple_dcp *dcp = &t->dcp;

	kunit_activate_static_stub(test, dcp_dptx_connect, hdmi_hold_connect);
	kunit_activate_static_stub(test, dcp_fabric_hdmi_retry, hdmi_hold_retry);

	/* As the driver starts, the firmware may have the loader's display plugged in. */
	dcp_fixed_hdmi_reconnect(dcp, true);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
	/* So it may if the link outlived the sleep. */
	dcp->dptxport[0].connected = true;
	dcp_fixed_hdmi_reconnect(dcp, false);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);

	dcp->dptxport[0].connected = false;
	dcp_fixed_hdmi_reconnect(dcp, false);
	KUNIT_EXPECT_EQ(test, t->connects, 3U);
	KUNIT_EXPECT_TRUE(test, dcp_mode_await_plug(&dcp->mode_state, &t->con.connected));
	KUNIT_EXPECT_TRUE(test, t->con.connected);
	/* The converter has just got its power, so HPD tells nothing for as long. */
	WRITE_ONCE(t->hpd, 0);
	dcp_hdmi_hpd_observed(dcp, false, false);
	hdmi_hold_looks_in(test, t, DCP_HDMI_HOLD_MS);
	WRITE_ONCE(t->hpd, 1);
	KUNIT_ASSERT_TRUE(test, cancel_delayed_work_sync(&dcp->hdmi_connect_retry_wq));
	dcp_hdmi_connect_retry_work(&dcp->hdmi_connect_retry_wq.work);
	KUNIT_EXPECT_EQ(test, t->retries, 1U);

	dcp_hdmi_replugged(dcp);
	KUNIT_EXPECT_EQ(test, dcp_mode_hotplug(&dcp->mode_state, true, &t->con.connected),
			(unsigned int)DCP_HOTPLUG_NOTIFY);

	/* Nor is a display held that the connector does not show. */
	t->con.connected = false;
	dcp_fixed_hdmi_reconnect(dcp, false);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.unplug_held);
}

static struct kunit_case hdmi_hold_cases[] = {
	KUNIT_CASE(hdmi_hold_wait_test),
	KUNIT_CASE(hdmi_hold_standby_test),
	KUNIT_CASE(hdmi_hold_unlit_test),
	KUNIT_CASE(hdmi_hold_blink_test),
	KUNIT_CASE(hdmi_hold_sleep_test),
	KUNIT_CASE(hdmi_hold_take_test),
	KUNIT_CASE(hdmi_hold_off_test),
	KUNIT_CASE(hdmi_hold_offer_test),
	KUNIT_CASE(hdmi_hold_yield_test),
	KUNIT_CASE(hdmi_hold_unbind_test),
	KUNIT_CASE(hdmi_hold_plug_in_report_test),
	KUNIT_CASE(hdmi_hold_poweron_test),
	KUNIT_CASE(hdmi_hold_relinking_test),
	KUNIT_CASE(hdmi_hold_link_lost_test),
	{}
};

static struct kunit_suite hdmi_hold_suite = {
	.name = "apple-dcp-hdmi-hold",
	.test_cases = hdmi_hold_cases,
};

kunit_test_suite(hdmi_hold_suite);
