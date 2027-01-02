// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright (C) The Asahi Linux Contributors */

#include <drm/drm_atomic.h>
#include <drm/drm_crtc.h>
#include <drm/drm_drv.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_print.h>

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/test.h>
#endif

#include <linux/moduleparam.h>
#include <linux/suspend.h>
#include <linux/backlight.h>
#include <linux/leds.h>
#include <linux/slab.h>
#include <linux/math64.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include "linux/jiffies.h"

#include "connector.h"
#include "dcp.h"
#include "dcp-internal.h"
#include "dcp-edr.h"
#include "iomfb_v14_7.h"

/* Firmware 27: keep the panel's level through a sleep, as macOS. */
static const bool v27_keep_level = true;

#define MIN_BRIGHTNESS_PART1	(2 * DCP_BL_NIT)
#define MAX_BRIGHTNESS_PART1	(99 * DCP_BL_NIT)
#define MIN_BRIGHTNESS_PART2	(103 * DCP_BL_NIT)
#define MAX_BRIGHTNESS_PART2	(510 * DCP_BL_NIT)

/*
 * lookup for display brightness 2 to 99 nits
 * */
static u32 brightness_part1[] = {
	0x0000000, 0x0810038, 0x0f000bd, 0x143011c,
	0x1850165, 0x1bc01a1, 0x1eb01d4, 0x2140200,
	0x2380227, 0x2590249, 0x2770269, 0x2930285,
	0x2ac02a0, 0x2c402b8, 0x2d902cf, 0x2ee02e4,
	0x30102f8, 0x314030b, 0x325031c, 0x335032d,
	0x345033d, 0x354034d, 0x362035b, 0x3700369,
	0x37d0377, 0x38a0384, 0x3960390, 0x3a2039c,
	0x3ad03a7, 0x3b803b3, 0x3c303bd, 0x3cd03c8,
	0x3d703d2, 0x3e103dc, 0x3ea03e5, 0x3f303ef,
	0x3fc03f8, 0x4050400, 0x40d0409, 0x4150411,
	0x41d0419, 0x4250421, 0x42d0429, 0x4340431,
	0x43c0438, 0x443043f, 0x44a0446, 0x451044d,
	0x4570454, 0x45e045b, 0x4640461, 0x46b0468,
	0x471046e, 0x4770474, 0x47d047a, 0x4830480,
	0x4890486, 0x48e048b, 0x4940491, 0x4990497,
	0x49f049c, 0x4a404a1, 0x4a904a7, 0x4ae04ac,
	0x4b304b1, 0x4b804b6, 0x4bd04bb, 0x4c204c0,
	0x4c704c5, 0x4cc04c9, 0x4d004ce, 0x4d504d3,
	0x4d904d7, 0x4de04dc, 0x4e204e0, 0x4e704e4,
	0x4eb04e9, 0x4ef04ed, 0x4f304f1, 0x4f704f5,
	0x4fb04f9, 0x4ff04fd, 0x5030501, 0x5070505,
	0x50b0509, 0x50f050d, 0x5130511, 0x5160515,
	0x51a0518, 0x51e051c, 0x5210520, 0x5250523,
	0x5290527, 0x52c052a, 0x52f052e, 0x5330531,
	0x5360535, 0x53a0538, 0x53d053b, 0x540053f,
	0x5440542, 0x5470545, 0x54a0548, 0x54d054c,
	0x550054f, 0x5530552, 0x5560555, 0x5590558,
	0x55c055b, 0x55f055e, 0x5620561, 0x5650564,
	0x5680567, 0x56b056a, 0x56e056d, 0x571056f,
	0x5740572, 0x5760575, 0x5790578, 0x57c057b,
	0x57f057d, 0x5810580, 0x5840583, 0x5870585,
	0x5890588, 0x58c058b, 0x58f058d
};

static u32 brightness_part12[] = { 0x58f058d, 0x59d058f };

/*
 * lookup table for display brightness 103.3 to 510 nits
 * */
static u32 brightness_part2[] = {
	0x59d058f, 0x5b805ab, 0x5d105c5, 0x5e805dd,
	0x5fe05f3, 0x6120608, 0x625061c, 0x637062e,
	0x6480640, 0x6580650, 0x6680660, 0x677066f,
	0x685067e, 0x693068c, 0x6a00699, 0x6ac06a6,
	0x6b806b2, 0x6c406be, 0x6cf06ca, 0x6da06d5,
	0x6e506df, 0x6ef06ea, 0x6f906f4, 0x70206fe,
	0x70c0707, 0x7150710, 0x71e0719, 0x7260722,
	0x72f072a, 0x7370733, 0x73f073b, 0x7470743,
	0x74e074a, 0x7560752, 0x75d0759, 0x7640760,
	0x76b0768, 0x772076e, 0x7780775, 0x77f077c,
	0x7850782, 0x78c0789, 0x792078f, 0x7980795,
	0x79e079b, 0x7a407a1, 0x7aa07a7, 0x7af07ac,
	0x7b507b2, 0x7ba07b8, 0x7c007bd, 0x7c507c2,
	0x7ca07c8, 0x7cf07cd, 0x7d407d2, 0x7d907d7,
	0x7de07dc, 0x7e307e1, 0x7e807e5, 0x7ec07ea,
	0x7f107ef, 0x7f607f3, 0x7fa07f8, 0x7fe07fc
};


/*
 * A fade rides on the compositor's frames.  One presented alone holds up the
 * next frame for a refresh, so it waits until none has been submitted or
 * completed for this long: two 60 Hz frame periods plus headroom for a brief
 * compositor or GPU queue stall, still faster than the legacy 42 ms delay on
 * a still screen.
 */
#define DCP_BL_FRAME_WAIT_US	40000

static bool dcp_backlight_presents_nits(struct apple_dcp *dcp)
{
	return ((dcp->fw_compat == DCP_FIRMWARE_H17P || dcp->fw_compat == DCP_FIRMWARE_V_27_0) &&
		dcp->hw.iomfb_method_profile != DCP_IOMFB_METHODS_H17G) ||
	       iomfb_v14_7_panel_nits(dcp);
}

bool dcp_backlight_active(struct apple_dcp *dcp)
{
	return (dcp_backlight_presents_nits(dcp) || iomfb_is_m4(dcp)) &&
		READ_ONCE(dcp->backlight.state.ready);
}

bool dcp_backlight_level_known(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool known;

	/* Only a panel running the policy initialised its lock and state. */
	if (!dcp_backlight_active(dcp))
		return false;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	known = dcp->backlight.state.ready && dcp->backlight.state.level_known;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return known;
}

static bool dcp_backlight_desktop(struct apple_dcp *dcp)
{
	return dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
		READ_ONCE(dcp->backlight.state.ready);
}

static void dcp_backlight_desktop_kick(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->quiescing) && !READ_ONCE(dcp->crashed))
		schedule_work(&dcp->bl_update_wq);
}

/*
 * Match the backlight core's change event without force_update(), which
 * would replace a user's target with an intermediate fade level.
 */
static void dcp_backlight_notify_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, backlight.notify_work);
	struct backlight_device *bd = READ_ONCE(dcp->brightness.bl_dev);
	char *envp[2];

	if (!bd || READ_ONCE(dcp->quiescing))
		return;
	envp[0] = "SOURCE=unknown";
	envp[1] = NULL;
	kobject_uevent_env(&bd->dev.kobj, KOBJ_CHANGE, envp);
	sysfs_notify(&bd->dev.kobj, NULL, "brightness");
	sysfs_notify(&bd->dev.kobj, NULL, "actual_brightness");
}

/* Run before the later-registered backlight devres unregisters the device. */
static void dcp_backlight_notify_release(void *data)
{
	struct apple_dcp *dcp = data;

	WRITE_ONCE(dcp->brightness.bl_dev, NULL);
	cancel_work_sync(&dcp->backlight.notify_work);
}

static void dcp_backlight_notify(struct apple_dcp *dcp)
{
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
	    !READ_ONCE(dcp->quiescing) && READ_ONCE(dcp->brightness.bl_dev))
		schedule_work(&dcp->backlight.notify_work);
}

/* A loader hint describes the inherited level, not a new brightness request. */
static void dcp_backlight_sync_hint(struct apple_dcp *dcp)
{
	struct backlight_device *bd = READ_ONCE(dcp->brightness.bl_dev);
	unsigned long flags;

	if (!bd)
		return;
	/* Match update_status's lock order and never replace a user's target. */
	mutex_lock(&bd->ops_lock);
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (!dcp->backlight.state.controlled && dcp->backlight.state.level_known)
		bd->props.brightness = dcp->backlight.state.target;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	mutex_unlock(&bd->ops_lock);
	dcp_backlight_notify(dcp);
}

int dcp_backlight_takeover(struct apple_dcp *dcp, u32 millinits)
{
	u32 maximum, nits;
	int ret;

	/* H17P takes nits up to the panel ceiling, not the older DAC table's. */
	maximum = dcp->brightness.maximum;
	ret = dcp_bl_takeover_nits(maximum, millinits, &nits);
	if (ret)
		return ret;

	if (dcp_backlight_active(dcp) ||
	    (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
	     READ_ONCE(dcp->backlight.state.ready))) {
		unsigned long flags;
		bool seeded;

		spin_lock_irqsave(&dcp->backlight.lock, flags);
		seeded = dcp_bl_report(&dcp->backlight.state, nits);
		if (seeded && dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
			dcp->desktop->inherited_brightness = nits;
			dcp->desktop->inherited_brightness_valid = true;
		}
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		if (seeded)
			dcp_backlight_sync_hint(dcp);
		return 0;
	}

	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
		unsigned long flags;
		bool seeded = false;

		/* Accept the first hint until a user request takes ownership. */
		spin_lock_irqsave(&dcp->backlight.lock, flags);
		if (!dcp->desktop->inherited_brightness_valid &&
		    !dcp->backlight.state.controlled) {
			dcp->desktop->inherited_brightness = nits;
			dcp->desktop->inherited_brightness_valid = true;
			if (dcp->backlight.state.ready)
				seeded = dcp_bl_report(&dcp->backlight.state, nits);
		}
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		if (seeded)
			dcp_backlight_sync_hint(dcp);
		return 0;
	}

	/* Keep the first bounded hint. Later reports are not user requests. */
	return iomfb_configure_backlight_h17p(dcp, maximum, true, nits, false, 0);
}

static int dcp_get_brightness(struct backlight_device *bd)
{
	struct apple_dcp *dcp = bl_get_data(bd);
	unsigned long flags;
	int actual;

	if (READ_ONCE(dcp->quiescing))
		return -ENODEV;
	/* Nothing is presented any more: there is no level to report. */
	if (READ_ONCE(dcp->crashed))
		return -EIO;

	if (dcp_backlight_active(dcp) || dcp_backlight_desktop(dcp)) {
		/*
		 * The 14.7 panel reports no actual level until a present
		 * carried one: before that it shows the boot loader's level,
		 * which Linux does not know.
		 */
		spin_lock_irqsave(&dcp->backlight.lock, flags);
		if (dcp_backlight_desktop(dcp))
			actual = dcp_bl_actual(&dcp->backlight.state);
		else
			actual = dcp_bl_reported_actual(&dcp->backlight.state,
							iomfb_v14_7_panel_nits(dcp));
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		return actual;
	}

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	actual = dcp_bl_presented_actual(&dcp->brightness.presented,
					 READ_ONCE(dcp->brightness.nits));
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	if (actual < 0)
		return 0;
	if (bd->props.max_brightness > 0 &&
	    actual > bd->props.max_brightness)
		return bd->props.max_brightness;
	return actual;
}

/*
 * A present set the panel to @nits_q16, outside the policy: every one that
 * carries a level, and the power-off present, which carries 0.
 */
void dcp_backlight_presented(struct apple_dcp *dcp, u32 nits_q16)
{
	unsigned long flags;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp_bl_presented_set(&dcp->brightness.presented, dcp_bl_nits(nits_q16));
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
}

int dcp_backlight_configure(struct apple_dcp *dcp, u32 maximum,
			    bool inherited_valid, u32 inherited,
			    bool default_valid, u32 default_nits,
			    void (*kick)(struct apple_dcp *dcp))
{
	unsigned long flags;
	int floor_ret = 0;
	bool off;
	int ret;

	if ((dcp->fw_compat != DCP_FIRMWARE_H17P && dcp->fw_compat != DCP_FIRMWARE_V_27_0 &&
	     !iomfb_is_m4(dcp) && !iomfb_v14_7_panel_nits(dcp)) ||
	    !dcp_has_panel(dcp) || !dcp->crtc || !kick)
		return -EINVAL;

	mutex_lock(&dcp->bl_register_mutex);
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (dcp->backlight.state.ready || dcp->brightness.bl_dev) {
		ret = -EBUSY;
	} else {
		off = dcp->backlight.state.dpms_off;
		ret = dcp_bl_init(&dcp->backlight.state, maximum,
				  inherited_valid, inherited,
				  default_valid, default_nits);
		if (!ret && dcp->brightness.minimum)
			floor_ret = dcp_bl_set_minimum(&dcp->backlight.state,
						       dcp->brightness.minimum);
		if (!ret) {
			dcp->backlight.state.fade = true;
			dcp->backlight.kick = kick;
			/* The J713 panel's first present carries the default. */
			if (iomfb_is_m4(dcp))
				dcp_bl_jump(&dcp->backlight.state);
			else if (off)
				dcp_bl_start_off(&dcp->backlight.state);
		}
	}
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	mutex_unlock(&dcp->bl_register_mutex);
	if (floor_ret)
		dev_warn(dcp->dev, "brightness floor %u ignored for a ceiling of %u\n",
			 dcp->brightness.minimum, maximum);
	else if (!ret && dcp->brightness.minimum)
		dev_info(dcp->dev, "brightness requests below %u nits are raised to %u nits\n",
			 dcp->brightness.minimum, dcp->brightness.minimum);
	if (!ret)
		schedule_work(&dcp->bl_register_wq);
	return ret;
}

static void dcp_backlight_kick(struct apple_dcp *dcp)
{
	void (*kick)(struct apple_dcp *dcp) = READ_ONCE(dcp->backlight.kick);

	/* Resume from disk: the level stays pending until the new session. */
	if (dcp_hib_gated(dcp))
		return;
	if (kick)
		kick(dcp);
}

/* The compositor is presenting frames, which carry the level. */
static bool dcp_backlight_frames_flow(struct apple_dcp *dcp)
{
	ktime_t last = READ_ONCE(dcp->backlight.last_frame);

	return last && ktime_us_delta(ktime_get(), last) < DCP_BL_FRAME_WAIT_US;
}

static void dcp_backlight_fade_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp,
					     backlight.fade_work);
	unsigned long flags;
	bool running, kick;

	if (READ_ONCE(dcp->quiescing) || READ_ONCE(dcp->crashed) ||
	    READ_ONCE(dcp->iomfb.stopped))
		return;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	running = dcp_bl_fade_step(&dcp->backlight.state, ktime_to_us(ktime_get()));
	/* A rejected present is retried with backoff, carrying the new level. */
	kick = dcp->backlight.state.dirty && !dcp->backlight.state.retries;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);

	if (kick && dcp_backlight_frames_flow(dcp))
		running = true;
	else if (kick)
		dcp_backlight_kick(dcp);
	if (running)
		queue_delayed_work(system_dfl_wq, &dcp->backlight.fade_work,
				   usecs_to_jiffies(DCP_BL_STEP_US));
}

static void dcp_backlight_retry_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, backlight.retry_work);

	if (!READ_ONCE(dcp->quiescing) && !READ_ONCE(dcp->crashed))
		dcp_backlight_kick(dcp);
}

void dcp_backlight_stop(struct apple_dcp *dcp)
{
	cancel_delayed_work_sync(&dcp->backlight.fade_work);
	cancel_delayed_work_sync(&dcp->brightness.fade_work);
	cancel_delayed_work_sync(&dcp->backlight.retry_work);
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		cancel_work_sync(&dcp->backlight.notify_work);
}

static void dcp_backlight_release(void *data)
{
	dcp_backlight_stop(data);
}

static void dcp_dac_fade_work(struct work_struct *work);

/*
 * The backlight device is a devres of @dev, registered after probe, so it is
 * unregistered before this action runs, and no request can start a fade
 * afterwards.
 */
int dcp_backlight_init(struct apple_dcp *dcp, struct device *dev)
{
	spin_lock_init(&dcp->backlight.lock);
	INIT_DELAYED_WORK(&dcp->backlight.fade_work, dcp_backlight_fade_work);
	INIT_DELAYED_WORK(&dcp->brightness.fade_work, dcp_dac_fade_work);
	INIT_WORK(&dcp->backlight.notify_work, dcp_backlight_notify_work);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, dcp_backlight_retry_work);
	return devm_add_action_or_reset(dev, dcp_backlight_release, dcp);
}

/* Present the target of a running fade at once, e.g. before system sleep. */
void dcp_backlight_finish_fade(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool kick;

	cancel_delayed_work_sync(&dcp->backlight.fade_work);
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (dcp->backlight.state.ramp.running)
		dcp_bl_jump(&dcp->backlight.state);
	kick = dcp->backlight.state.dirty;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	if (kick)
		dcp_backlight_kick(dcp);
}

/*
 * After the S2R display restart: ask for the user's level again and send it, whatever the
 * backlight core's flags say at that moment. The class device resumes on its own schedule:
 * when it runs after the restart the panel stays dark until then (suspended and core_blank
 * still set at the mode set, 11 Nov), and when it runs before, its request goes to a firmware
 * that isn't up yet and nothing sends it again (the dark lid wakes).
 */
void dcp_backlight_s2r_restore(struct apple_dcp *dcp)
{
	struct backlight_device *bd = READ_ONCE(dcp->brightness.bl_dev);
	unsigned long flags;

	if (!dcp_backlight_desktop(dcp) || !bd)
		return;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	/*
	 * A level sent to the firmware that the stop then took down never gets its answer: the
	 * state stayed in_flight for good and nothing was sent again (dark lid wake of 20:30,
	 * "sent 0 ... dirty 1 in_flight 1"). The restarted firmware knows nothing of it.
	 */
	dcp_bl_swap_reset(&dcp->backlight.state, &dcp->desktop->backlight);
	dcp_bl_request(&dcp->backlight.state, bd->props.brightness, false, false);
	dcp_bl_jump(&dcp->backlight.state);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	dcp_backlight_kick(dcp);
}

/*
 * LED trigger "apple-panel": an LED bound to it (the rear Apple logo of the
 * MacBook Pros, apple::logo) is lit while the built-in panel's backlight is
 * on and dark while the panel is off (lid closed, DPMS off, panel disabled),
 * as on macOS. Each LED keeps the level it had when it was bound (the boot
 * loader's level with default-state "keep"), or its maximum if that was 0.
 */
#if IS_ENABLED(CONFIG_LEDS_TRIGGERS)
static bool dcp_panel_lit = true;
static DEFINE_SPINLOCK(dcp_panel_led_lock);

static unsigned int dcp_panel_led_level(struct led_classdev *led)
{
	unsigned int *level = led_get_trigger_data(led);

	return level ? *level : led->max_brightness;
}

static int dcp_panel_led_activate(struct led_classdev *led)
{
	unsigned int *level = kzalloc(sizeof(*level), GFP_KERNEL);
	unsigned long flags;
	bool lit;

	if (!level)
		return -ENOMEM;
	*level = led->brightness ?: led->max_brightness;
	led_set_trigger_data(led, level);
	spin_lock_irqsave(&dcp_panel_led_lock, flags);
	lit = dcp_panel_lit;
	spin_unlock_irqrestore(&dcp_panel_led_lock, flags);
	led_set_brightness(led, lit ? *level : LED_OFF);
	return 0;
}

static void dcp_panel_led_deactivate(struct led_classdev *led)
{
	kfree(led_get_trigger_data(led));
	led_set_trigger_data(led, NULL);
}

static struct led_trigger dcp_panel_led_trigger = {
	.name = "apple-panel",
	.activate = dcp_panel_led_activate,
	.deactivate = dcp_panel_led_deactivate,
};

static void dcp_panel_led_update(struct apple_dcp *dcp, bool lit)
{
	struct led_classdev *led;
	unsigned long flags;

	if (!dcp_has_panel(dcp))
		return;
	spin_lock_irqsave(&dcp_panel_led_lock, flags);
	if (dcp_panel_lit == lit) {
		spin_unlock_irqrestore(&dcp_panel_led_lock, flags);
		return;
	}
	dcp_panel_lit = lit;
	spin_unlock_irqrestore(&dcp_panel_led_lock, flags);

	rcu_read_lock();
	list_for_each_entry_rcu(led, &dcp_panel_led_trigger.led_cdevs, trig_list)
		led_set_brightness(led, lit ? dcp_panel_led_level(led) : LED_OFF);
	rcu_read_unlock();
}

int dcp_panel_led_register(void)
{
	return led_trigger_register(&dcp_panel_led_trigger);
}

void dcp_panel_led_unregister(void)
{
	led_trigger_unregister(&dcp_panel_led_trigger);
}
#else
static void dcp_panel_led_update(struct apple_dcp *dcp, bool lit) {}
int dcp_panel_led_register(void) { return 0; }
void dcp_panel_led_unregister(void) {}
#endif

int dcp_backlight_dpms(struct apple_dcp *dcp, bool on)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	ret = dcp_bl_dpms(&dcp->backlight.state, on);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	if (!ret) {
		dcp_backlight_kick(dcp);
		dcp_panel_led_update(dcp, on);
	}
	return ret;
}

int dcp_backlight_prepare(struct apple_dcp *dcp, bool have_surface,
			  struct dcp_backlight_present *present)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp_bl_fade_step(&dcp->backlight.state, ktime_to_us(ktime_get()));
	ret = dcp_bl_prepare(&dcp->backlight.state, have_surface, present);
	/*
	 * No reservation: carry the last completed level on an ordinary
	 * present, and on one without a surface, which cannot apply a new
	 * level. A pending level waits for the next present with a surface.
	 */
	if (ret == -EALREADY ||
	    (ret == -ENODATA && !have_surface && dcp->backlight.state.ready)) {
		dcp_bl_present_level(present, dcp->backlight.state.actual_q16);
		ret = -EALREADY;
	}
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return ret;
}

bool dcp_backlight_complete(struct apple_dcp *dcp, u64 sequence, bool accepted)
{
	unsigned long flags;
	bool completed;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	completed = dcp_bl_complete(&dcp->backlight.state, sequence, accepted);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	/* Queue retries after the central queue has finished this transaction. */
	return completed;
}

bool dcp_backlight_pending(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool pending;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	pending = dcp->backlight.state.dirty && !dcp->backlight.state.in_flight;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return pending;
}

/* The panel is showing a level now, so a pending change can be presented. */
bool dcp_backlight_lit(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool lit;

	if (!dcp_backlight_active(dcp))
		return false;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	lit = dcp_bl_lit(&dcp->backlight.state);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return lit;
}

/*
 * Try to arm a firmware-requested brightness resend or report an already
 * pending level, distinguishing an in-flight present from a rate-limited or
 * inactive backlight:
 *  - > 0: brightness is dirty and ready to present (caller kicks worker)
 *  - -EBUSY: a present is in flight while the resend budget is available
 *  - 0: rate-limited or backlight not ready/controlled/known (no-op)
 */
int dcp_backlight_try_resend(struct apple_dcp *dcp)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (dcp->backlight.state.dirty && !dcp->backlight.state.in_flight) {
		ret = 1;
	} else if (!dcp->backlight.resent ||
		   time_after(jiffies, dcp->backlight.resent_at + HZ)) {
		if (dcp_bl_resend(&dcp->backlight.state)) {
			dcp->backlight.resent = true;
			dcp->backlight.resent_at = jiffies;
			ret = 1;
		} else if (dcp->backlight.state.in_flight &&
			   dcp->backlight.state.ready &&
			   dcp->backlight.state.controlled &&
			   dcp->backlight.state.level_known) {
			ret = -EBUSY;
		}
	}
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return ret;
}

/*
 * Reset the firmware re-send rate limit after a genuine panel power-off so the
 * next cycle's first enable-backlight notification gets one resend opportunity
 * independent of the previous cycle, while repeated notifications within the
 * same cycle remain rate limited.
 */
void dcp_backlight_reset_resend(struct apple_dcp *dcp)
{
	unsigned long flags;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp->backlight.resent = false;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
}

/*
 * Called from the receive path, which must not queue a transaction itself;
 * the caller schedules the update worker when this returns true.  Requests
 * are honoured at most once per second, so a firmware that repeats the
 * request after every brightness present cannot keep the queue busy.
 */
bool dcp_backlight_resend(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool resend = false;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (!dcp->backlight.resent ||
	    time_after(jiffies, dcp->backlight.resent_at + HZ)) {
		resend = dcp_bl_resend(&dcp->backlight.state);
		if (resend) {
			dcp->backlight.resent = true;
			dcp->backlight.resent_at = jiffies;
		}
	}
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return resend;
}

/*
 * The first firmware 27 present can precede DPMS-on and core resume.
 * Keep an independent power or framebuffer blank in force. Mark the
 * level directly so the firmware's later enable-backlight request still
 * has its once-a-second resend budget.
 * Returns the level the present carries, or a negative error.
 */
int dcp_backlight_wake_lit(struct apple_dcp *dcp)
{
	struct dcp_backlight_state *state = &dcp->backlight.state;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	/*
	 * Firmware 27 panels omit BL_CORE_SUSPENDRESUME, so a core_blank mark
	 * without suspended is an explicit user/fb blank that no class resume
	 * callback will replay; clear only DPMS-off and keep the blank intact.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
	    state->core_blank && !state->suspended)
		ret = dcp_bl_dpms(state, true);
	else
		ret = dcp_bl_wake_lit(state);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return ret;
}

/*
 * Called with the lock held; warns once when a refused level gets no more
 * deferred presents.
 */
static unsigned int dcp_backlight_retry_delay_locked(struct apple_dcp *dcp)
{
	struct dcp_backlight_state *state = &dcp->backlight.state;

	lockdep_assert_held(&dcp->backlight.lock);
	if (dcp_bl_retry_exhausted_report(state))
		dev_warn_ratelimited(dcp->dev,
				     "backlight: %u nits refused %u times, %u presents refused in total; waiting for the next present\n",
				     dcp_bl_effective(state), DCP_BL_RETRY_MAX + 1,
				     state->refused);
	return dcp_bl_retry_delay(state);
}

unsigned int dcp_backlight_retry_delay(struct apple_dcp *dcp)
{
	unsigned long flags;
	unsigned int delay;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	delay = dcp_backlight_retry_delay_locked(dcp);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return delay;
}

void dcp_backlight_desktop_power(struct apple_dcp *dcp, bool on)
{
	unsigned long flags;

	if (!dcp_backlight_desktop(dcp))
		return;
	if (!on)
		dcp_backlight_stop(dcp);
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp_bl_desktop_power(&dcp->backlight.state, on);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
}

/* Reserve only after swap_start succeeds, using its actual firmware ID. */
bool dcp_backlight_desktop_prepare(struct apple_dcp *dcp, u32 id,
				   bool have_surface, u32 *nits_q16)
{
	unsigned long flags;
	int ret;

	if (!dcp_backlight_desktop(dcp))
		return false;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp_bl_fade_step(&dcp->backlight.state, ktime_to_us(ktime_get()));
	ret = dcp_bl_swap_prepare(&dcp->backlight.state,
				  &dcp->desktop->backlight, id, have_surface);
	if (!ret)
		*nits_q16 = dcp->desktop->backlight.present.nits_q16;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return !ret;
}

/* The panel level in 16.16 nits: the target while it is unknown. */
u32 dcp_backlight_desktop_level(struct apple_dcp *dcp)
{
	struct dcp_backlight_state *state = &dcp->backlight.state;
	unsigned long flags;
	u32 level;

	if (!dcp_backlight_desktop(dcp))
		return 0;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	level = state->level_known ? state->actual_q16 : state->target * DCP_BL_NIT;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return level;
}

void dcp_backlight_desktop_finish(struct apple_dcp *dcp, u32 id,
				  bool reply, bool accepted)
{
	unsigned long flags;
	unsigned int delay;
	bool finished, pending, changed;
	int previous;

	if (!dcp_backlight_desktop(dcp))
		return;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	previous = dcp_bl_actual(&dcp->backlight.state);
	finished = dcp_bl_swap_finish(&dcp->backlight.state,
				      &dcp->desktop->backlight, id, reply, accepted);
	changed = previous != dcp_bl_actual(&dcp->backlight.state);
	delay = finished ? dcp_backlight_retry_delay_locked(dcp) : 0;
	pending = dcp->backlight.state.dirty;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	if (changed)
		dcp_backlight_notify(dcp);
	if (!finished || READ_ONCE(dcp->quiescing) || READ_ONCE(dcp->crashed))
		return;
	if (delay)
		mod_delayed_work(system_dfl_wq, &dcp->backlight.retry_work,
				 msecs_to_jiffies(delay));
	else if (pending && (!reply || accepted))
		dcp_backlight_kick(dcp);
}

#define SCALE_FACTOR (1 << 10)

/*
 * Each table word holds two DAC values, one in each 16-bit half: the
 * level's and the one half a step below it.  Interpolate the halves
 * separately.  A blend of the whole word carries the upper half's fraction
 * into the lower one: for 370 nits the lower half became 0x10a, a 4 to 5
 * nit value, and for most levels it left the DAC range altogether.
 */
static u32 interpolate(u32 val, u32 min, u32 max, u32 *tbl, size_t tbl_size)
{
	u32 frac, word = 0;
	u32 interpolated = (tbl_size - 1) * ((val - min) / (DCP_BL_NIT / SCALE_FACTOR)) /
			   ((max - min) / DCP_BL_NIT);
	unsigned int shift;

	size_t index = interpolated / SCALE_FACTOR;

	if (WARN(index + 1 >= tbl_size, "invalid index %zu for brightness %u\n", index,
		 dcp_bl_nits(val)))
		return tbl[tbl_size / 2];

	frac = interpolated & (SCALE_FACTOR - 1);
	for (shift = 0; shift < 32; shift += 16) {
		u32 low = (tbl[index] >> shift) & 0xffff;
		u32 high = (tbl[index + 1] >> shift) & 0xffff;

		word |= ((frac * high + (SCALE_FACTOR - frac) * low) / SCALE_FACTOR) << shift;
	}

	return word;
}

/* @val is in 16.16 nits, as are the bounds of the tables. */
static u32 calculate_dac(struct apple_dcp *dcp, u32 val)
{
	u32 dac;

	if (val <= MIN_BRIGHTNESS_PART1)
		return 16 * brightness_part1[0];
	else if (val == MAX_BRIGHTNESS_PART1)
		return 16 * brightness_part1[ARRAY_SIZE(brightness_part1) - 1];
	else if (val == MIN_BRIGHTNESS_PART2)
		return 16 * brightness_part2[0];
	else if (val >= MAX_BRIGHTNESS_PART2)
		return 16 * brightness_part2[ARRAY_SIZE(brightness_part2) - 1];

	if (val < MAX_BRIGHTNESS_PART1) {
		dac = interpolate(val, MIN_BRIGHTNESS_PART1, MAX_BRIGHTNESS_PART1,
				  brightness_part1, ARRAY_SIZE(brightness_part1));
	} else if (val > MIN_BRIGHTNESS_PART2) {
		dac = interpolate(val, MIN_BRIGHTNESS_PART2, MAX_BRIGHTNESS_PART2,
				  brightness_part2, ARRAY_SIZE(brightness_part2));
	} else {
		dac = interpolate(val, MAX_BRIGHTNESS_PART1, MIN_BRIGHTNESS_PART2,
				  brightness_part12, ARRAY_SIZE(brightness_part12));
	}

	return 16 * dac;
}

static int drm_crtc_set_brightness(struct apple_dcp *dcp)
{
	struct drm_atomic_commit *commit;
	struct drm_crtc_state *crtc_state;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc *crtc = &dcp->crtc->base;
	int ret;

	commit = drm_atomic_commit_alloc(crtc->dev);
	if (!commit)
		return -ENOMEM;

	drm_modeset_acquire_init(&ctx, DRM_MODESET_ACQUIRE_INTERRUPTIBLE);
	commit->acquire_ctx = &ctx;
retry:
	ret = drm_modeset_lock(&crtc->mutex, &ctx);
	if (ret)
		goto out;

	if (dcp_backlight_desktop(dcp) ? !dcp_backlight_pending(dcp) :
	    !dcp->brightness.update)
		goto out;

	crtc_state = drm_atomic_get_crtc_state(commit, crtc);
	if (IS_ERR(crtc_state)) {
		ret = PTR_ERR(crtc_state);
		goto out;
	}

	/* A request made while DPMS is off is restored on the enable swap. */
	if (!crtc_state->active &&
	    (dcp_backlight_desktop(dcp) || READ_ONCE(dcp->s2r_fw_down)))
		goto out;

	/* Re-present the current scanout when brightness is the only change. */
	ret = drm_atomic_add_affected_planes(commit, crtc);
	if (ret)
		goto out;

	if (dcp_backlight_desktop(dcp))
		crtc_state->planes_changed = true;
	else
		crtc_state->color_mgmt_changed = true;

	to_apple_atomic_state(commit)->brightness_only = true;
	ret = drm_atomic_commit(commit);
out:
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(commit);
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}

	drm_atomic_commit_put(commit);
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);

	return ret;
}

int dcp_backlight_update(struct apple_dcp *dcp)
{
	if (READ_ONCE(dcp->quiescing))
		return -ENODEV;
	/*
	 * While the compositor is presenting frames, let them carry a running
	 * fade or pending lit level instead of injecting a brightness-only
	 * swap. Check policy state under lock rather than delayed_work_pending
	 * (which is false while fade_work executes or after the ramp ends with
	 * the final step still dirty), and arm fade_work so the level still
	 * lands if the compositor stops. Blank/off transitions and refused
	 * presents (retries > 0) still kick immediately.
	 */
	if (dcp_backlight_active(dcp) || dcp_backlight_desktop(dcp)) {
		unsigned long flags;
		bool defer;

		spin_lock_irqsave(&dcp->backlight.lock, flags);
		defer = dcp_bl_lit(&dcp->backlight.state) &&
			!dcp->backlight.state.retries &&
			(dcp->backlight.state.ramp.running ||
			 dcp->backlight.state.dirty);
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		if (defer && dcp_backlight_frames_flow(dcp)) {
			queue_delayed_work(system_dfl_wq,
					   &dcp->backlight.fade_work,
					   usecs_to_jiffies(DCP_BL_STEP_US));
			return 0;
		}
	}
	if (dcp_backlight_active(dcp)) {
		dcp_backlight_kick(dcp);
		return 0;
	}
	if (dcp_has_panel(dcp) && dcp_backlight_presents_nits(dcp))
		return -ENODATA;

	/*
	 * Do not actively try to change brightness if no mode is set.
	 * TODO: should this be reflected the in backlight's power property?
	 *       defer this hopefully until it becomes irrelevant due to proper
	 *       drm integrated backlight handling
	 */
	if (!READ_ONCE(dcp->mode_state.valid) || READ_ONCE(dcp->s2r_fw_down))
		return 0;

	/* Wait 1 vblank cycle in the hope an atomic swap has already updated
	 * the brightness */
	if (!dcp_backlight_desktop(dcp))
		msleep((1001 + 23) / 24); // 42ms for 23.976 fps

	return drm_crtc_set_brightness(dcp);
}

/*
 * The firmware shows a swap's DAC value at once, so a new level would be a
 * visible jump.  Step from the level set last towards it instead.  A step
 * that leaves the DAC value alone waits for the next one; the last does not,
 * as it carries the exact level.
 */
static void dcp_dac_fade_step(struct apple_dcp *dcp)
{
	struct dcp_brightness *b = &dcp->brightness;
	u32 level, dac;

	lockdep_assert_held(&dcp->backlight.lock);
	if (!b->ramp.running)
		return;
	level = dcp_bl_ramp_step(&b->ramp, b->level_q16, b->fade_to * DCP_BL_NIT,
				 ktime_to_us(ktime_get()));
	dac = calculate_dac(dcp, level);
	if (level == b->level_q16 || (dac == b->dac && b->ramp.running))
		return;
	b->level_q16 = level;
	b->dac = dac;
	b->update = true;
}

/*
 * Outside the policy: whether the swap being built has a level to carry, that
 * of a running fade at this moment.
 */
bool dcp_backlight_take(struct apple_dcp *dcp)
{
	unsigned long flags;
	bool update;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	dcp_dac_fade_step(dcp);
	update = xchg(&dcp->brightness.update, false);
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	return update;
}

/* Each step rides on the compositor's next swap, or is presented alone. */
static void dcp_dac_fade_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, brightness.fade_work);
	struct dcp_brightness *b = &dcp->brightness;
	unsigned long flags;
	bool running;

	if (READ_ONCE(dcp->quiescing) || READ_ONCE(dcp->crashed))
		return;
	spin_lock_irqsave(&dcp->backlight.lock, flags);
	if (READ_ONCE(dcp->s2r_fw_down)) {
		if (b->ramp.running) {
			b->ramp = (struct dcp_bl_ramp) {};
			b->off = !b->fade_to;
			b->level_q16 = b->fade_to * DCP_BL_NIT;
			b->dac = calculate_dac(dcp, b->level_q16);
			b->update = true;
		}
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		return;
	}
	dcp_dac_fade_step(dcp);
	running = b->ramp.running;
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);

	/* With no mode set, the next enable swap carries the pending level. */
	if (READ_ONCE(b->update) && READ_ONCE(dcp->mode_state.valid)) {
		if (dcp_backlight_frames_flow(dcp))
			running = true;
		else
			drm_crtc_set_brightness(dcp);
	}
	if (running)
		queue_delayed_work(system_freezable_wq, &b->fade_work,
				   usecs_to_jiffies(DCP_BL_STEP_US));
}

/* A lit panel with a mode fades to a new lit level; anything else jumps. */
static bool dcp_dac_fade_starts(struct apple_dcp *dcp, u32 nits)
{
	struct dcp_brightness *b = &dcp->brightness;

	return dcp_has_panel(dcp) && READ_ONCE(dcp->mode_state.valid) &&
	       !READ_ONCE(dcp->s2r_fw_down) && b->level_q16 && nits &&
	       b->level_q16 != nits * DCP_BL_NIT;
}

static int dcp_set_brightness(struct backlight_device *bd)
{
	int ret = 0;
	struct apple_dcp *dcp = bl_get_data(bd);
	int brightness = backlight_get_brightness(bd);
	struct dcp_brightness *b = &dcp->brightness;
	unsigned long flags;
	bool fade;

	if (READ_ONCE(dcp->quiescing))
		ret = -ENODEV;
	else if (READ_ONCE(dcp->crashed))
		ret = -EIO;

	if (dcp_backlight_active(dcp) || dcp_backlight_desktop(dcp)) {
		struct dcp_backlight_state *state = &dcp->backlight.state;
		bool suspended = bd->props.state & BL_CORE_SUSPENDED;
		bool v27 = dcp->fw_compat == DCP_FIRMWARE_V_27_0;
		bool blank = backlight_is_blank(bd);
		bool keep = false;

		/* backlight_is_blank() includes suspend, which v27 handles separately. */
		if (v27) {
			blank = bd->props.power != BACKLIGHT_POWER_ON ||
				(bd->props.state & BL_CORE_FBBLANK);
			keep = suspended && READ_ONCE(v27_keep_level) && pm_suspend_via_firmware();
		}
		spin_lock_irqsave(&dcp->backlight.lock, flags);
		/* A firmware sleep notification alone must not change the level. */
		if (!ret && keep && state->target == bd->props.brightness &&
		    state->core_blank == blank) {
			state->wake_resume_pending = true;
			spin_unlock_irqrestore(&dcp->backlight.lock, flags);
			return 0;
		}
		if (!ret) {
			dcp_bl_fade_step(state, ktime_to_us(ktime_get()));
			ret = dcp_bl_request(state, bd->props.brightness, blank,
					     suspended && !keep);
		}
		/* The request cleared the resume marker while suspend was masked. */
		if (!ret && keep)
			state->wake_resume_pending = true;
		/* The core stores a write before calling us. Undo refused v27 writes too. */
		if (!ret || v27)
			bd->props.brightness = state->target;
		fade = !ret && state->ramp.running;
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
		/* The steps of a fade that already runs keep their pace. */
		if (fade)
			queue_delayed_work(system_dfl_wq, &dcp->backlight.fade_work, 0);
		else if (!ret)
			dcp_backlight_kick(dcp);
		return ret;
	}

	if (ret)
		return ret;

	spin_lock_irqsave(&dcp->backlight.lock, flags);
	fade = dcp_dac_fade_starts(dcp, brightness);
	if (!fade) {
		b->ramp = (struct dcp_bl_ramp) {};
		b->off = !brightness;
		b->level_q16 = brightness * DCP_BL_NIT;
		b->dac = calculate_dac(dcp, b->level_q16);
		b->update = true;
	} else if (!b->ramp.running || b->fade_to != brightness) {
		b->fade_to = brightness;
		dcp_bl_ramp_to(&b->ramp, b->level_q16, brightness * DCP_BL_NIT,
			       bd->props.max_brightness * DCP_BL_NIT,
			       ktime_to_us(ktime_get()));
	}
	spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	if (fade) {
		queue_delayed_work(system_freezable_wq, &b->fade_work, 0);
		return 0;
	}

	return dcp_backlight_update(dcp);
}

static bool dcp_backlight_controls_device(struct backlight_device *bd,
					  struct device *display_dev)
{
	struct apple_dcp *dcp = bl_get_data(bd);

	/* A framebuffer's first unblank must not apply the reporting default. */
	if (dcp_backlight_desktop(dcp) &&
	    !READ_ONCE(dcp->backlight.state.level_known) &&
	    !READ_ONCE(dcp->backlight.state.controlled))
		return false;

	return !display_dev || display_dev == dcp->dev ||
		(dcp->crtc && display_dev == dcp->crtc->base.dev->dev);
}

static const struct backlight_ops dcp_backlight_ops = {
	.options = BL_CORE_SUSPENDRESUME,
	.get_brightness = dcp_get_brightness,
	.update_status = dcp_set_brightness,
	.controls_device = dcp_backlight_controls_device,
};

static bool dcp_backlight_controls_device_v14(struct backlight_device *bd,
					      struct device *display_dev)
{
	struct apple_dcp *dcp = bl_get_data(bd);

	/* An fbdev unblank must not present the unrequested default level. */
	return dcp_backlight_level_known(dcp) &&
		dcp_backlight_controls_device(bd, display_dev);
}

static const struct backlight_ops dcp_backlight_ops_v14 = {
	.get_brightness = dcp_get_brightness,
	.update_status = dcp_set_brightness,
	.controls_device = dcp_backlight_controls_device_v14,
};

/*
 * M4 and firmware-27 panel blanking and power across system sleep are owned by
 * DRM (dcp_poweroff()/dcp_poweron() via drm_mode_config_helper_{suspend,resume}).
 * Omitting BL_CORE_SUSPENDRESUME avoids holding state->suspended across DRM
 * resume, which runs before the asynchronously registered apple-panel-bl and
 * would otherwise present 0 nits across the firmware's enable-backlight
 * transition.
 */
static const struct backlight_ops dcp_backlight_ops_m4 = {
	.get_brightness = dcp_get_brightness,
	.update_status = dcp_set_brightness,
	.controls_device = dcp_backlight_controls_device,
};

static const struct backlight_ops *dcp_backlight_select_ops(struct apple_dcp *dcp)
{
	if (iomfb_v14_7_panel_nits(dcp))
		return &dcp_backlight_ops_v14;
	if (iomfb_is_m4(dcp) || dcp->fw_compat == DCP_FIRMWARE_V_27_0)
		return &dcp_backlight_ops_m4;
	return &dcp_backlight_ops;
}

int dcp_backlight_register(struct apple_dcp *dcp)
{
	struct device *dev = dcp->dev;
	struct backlight_device *bl_dev;
	int ret;
	unsigned long flags;
	struct backlight_properties props = {
		.type = BACKLIGHT_PLATFORM,
		.brightness = dcp->brightness.nits,
		.scale = BACKLIGHT_SCALE_LINEAR,
	};
	props.max_brightness = min(dcp->brightness.maximum, MAX_BRIGHTNESS_PART2 / DCP_BL_NIT - 1);
	if ((dcp_backlight_presents_nits(dcp) || iomfb_is_m4(dcp)) &&
	    !dcp_backlight_active(dcp))
		return -ENODATA;
	if (dcp_backlight_active(dcp)) {
		spin_lock_irqsave(&dcp->backlight.lock, flags);
		if (!dcp->backlight.state.ready) {
			spin_unlock_irqrestore(&dcp->backlight.lock, flags);
			return -ENODATA;
		}
		/* Freeze takeover before userspace can discover the device. */
		dcp->backlight.state.controlled = true;
		props.brightness = dcp->backlight.state.target;
		props.max_brightness = dcp->backlight.state.maximum;
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	}

	/*
	 * Desktop 26.x takes nits directly and publishes no initial level:
	 * start from a default, which is not sent until userspace writes one.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
		if (!dcp->brightness.maximum || dcp->brightness.maximum > INT_MAX)
			return -ERANGE;
		props.max_brightness = dcp->brightness.maximum;
		/* Match the Neo's reporting default without presenting a guess. */
		props.brightness = props.max_brightness / 2;
		spin_lock_irqsave(&dcp->backlight.lock, flags);
		if (!dcp->backlight.state.ready) {
			int ret = dcp_bl_init(&dcp->backlight.state, props.max_brightness,
					      dcp->desktop->inherited_brightness_valid,
					      dcp->desktop->inherited_brightness,
					      true, props.brightness);

			if (ret) {
				spin_unlock_irqrestore(&dcp->backlight.lock, flags);
				return ret;
			}
			dcp->backlight.state.fade = true;
			dcp->backlight.state.preserve_inherited = true;
			dcp->backlight.kick = dcp_backlight_desktop_kick;
		}
		props.brightness = dcp->backlight.state.target;
		spin_unlock_irqrestore(&dcp->backlight.lock, flags);
	}

	bl_dev = devm_backlight_device_register(dev, "apple-panel-bl", dev, dcp,
						dcp_backlight_select_ops(dcp),
						&props);
	if (IS_ERR(bl_dev))
		return PTR_ERR(bl_dev);
	device_enable_async_suspend(&bl_dev->dev);

	/* LIFO devres order drains event work before unregistering the backlight. */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP) {
		ret = devm_add_action_or_reset(dev, dcp_backlight_notify_release, dcp);
		if (ret)
			return ret;
	}
	WRITE_ONCE(dcp->brightness.bl_dev, bl_dev);
	/* A hint may have arrived between the property snapshot and registration. */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		dcp_backlight_sync_hint(dcp);
	if (!dcp_backlight_active(dcp) &&
	    dcp->fw_compat != DCP_FIRMWARE_V_26_6_DESKTOP) {
		dcp->brightness.level_q16 = clamp(dcp->brightness.nits, 0, U16_MAX) *
					    DCP_BL_NIT;
		dcp->brightness.dac = calculate_dac(dcp, dcp->brightness.level_q16);
	}

	return 0;
}

/*
 * External displays that report SupportsBacklightControl, such as the Apple
 * Studio Display, take the same swap backlight fields as an integrated
 * panel.  bl_value is then a signed 32-bit level from 0 (dimmest) to S32_MAX
 * (brightest); DCP converts it for the display.  The backlight device belongs
 * to the connector, so userspace can tell which output it dims.
 */
#define DCP_EXT_BL_MAX	1000

/*
 * The bl_value for the display on this DCP, or -1 to send none: it has no
 * backlight, or userspace has not chosen a level yet, so the display keeps
 * its own.
 */
s32 dcp_ext_backlight_value(struct apple_dcp *dcp)
{
	struct apple_connector *connector = READ_ONCE(dcp->connector);
	int level;

	if (!connector || !READ_ONCE(dcp->ext_backlight))
		return -1;
	/* H17P external swap brightness fields are unverified; leave them. */
	if (dcp->hw.iomfb_method_profile == DCP_IOMFB_METHODS_H17P_EXTERNAL)
		return -1;

	level = READ_ONCE(connector->bl_level);
	if (level < 0)
		return -1;

	return div_u64((u64)level * S32_MAX, DCP_EXT_BL_MAX);
}

/*
 * Desktop 26.x and firmware 27 swaps take the external display's level the way
 * they take a panel's: in nits, in bl_nits/brightness_nits.  The display
 * reports its backlight range (BacklightLuminanceMin/Max); level
 * 0..DCP_EXT_BL_MAX spreads linearly over it, as apple-panel-bl's levels are
 * nits.  Without a reported range, or before userspace chooses a level, send
 * nothing: the display keeps its own.
 * @nits: the binary64 to send.
 */
bool dcp_ext_backlight_nits(struct apple_dcp *dcp, u64 *nits)
{
	struct apple_connector *connector = READ_ONCE(dcp->connector);
	u32 min = READ_ONCE(dcp->ext_bl_min), max = READ_ONCE(dcp->ext_bl_max);
	u64 num;
	int level;

	if (!connector || !READ_ONCE(dcp->ext_backlight) || max <= min)
		return false;

	level = READ_ONCE(connector->bl_level);
	if (level < 0)
		return false;

	/* 16.16 nits x DCP_EXT_BL_MAX; level 0 is the dimmest, never off. */
	num = (u64)min * DCP_EXT_BL_MAX + (u64)(max - min) * level;
	if (!num)
		num = max - min;
	*nits = dcp_binary64_ratio(num, (u64)DCP_EXT_BL_MAX << 16);
	return true;
}

static int dcp_ext_backlight_update_status(struct backlight_device *bd)
{
	struct apple_connector *connector = bl_get_data(bd);
	int level = bd->props.brightness;
	struct platform_device *pdev;
	struct apple_dcp *dcp;

	/*
	 * The display's power belongs to DRM: fbdev blanking never reaches
	 * this device (controls_device), and bl_power does not turn the
	 * display off, so the level is stored and sent whatever their state.
	 *
	 * Until a level is chosen the device reports DCP_EXT_BL_MAX, and
	 * systemd-backlight writes what it reads back when it has nothing
	 * saved. Sending that would turn the display to full brightness.
	 */
	if (READ_ONCE(connector->bl_level) < 0 && level == DCP_EXT_BL_MAX)
		return 0;

	WRITE_ONCE(connector->bl_level, level);

	/* An unrouted port picks the level up when it powers on again. */
	pdev = READ_ONCE(connector->dcp);
	if (!pdev)
		return 0;

	dcp = platform_get_drvdata(pdev);
	/* Pairs with do_swap(): it sees the level or leaves update set. */
	smp_store_release(&dcp->brightness.update, true);

	/*
	 * Commit from a work item: a slider's stream of writes collapses into
	 * a few commits, and none of them blocks with ops_lock held.
	 */
	schedule_work(&connector->bl_commit_wq);
	return 0;
}

static void apple_connector_backlight_commit_work(struct work_struct *work)
{
	struct apple_connector *connector =
		container_of(work, struct apple_connector, bl_commit_wq);
	struct platform_device *pdev = READ_ONCE(connector->dcp);
	int ret;

	if (!pdev)
		return;

	do {
		ret = dcp_backlight_update(platform_get_drvdata(pdev));
	} while (ret == -EDEADLK);

	/* update stays set, so the next swap carries the level anyway */
	if (ret)
		drm_dbg(connector->base.dev, "%s: backlight commit: %d\n",
			connector->base.name, ret);
}

/* Never follow fbdev blanking: DRM owns the external display's power. */
static bool dcp_ext_backlight_controls_device(struct backlight_device *bd,
					      struct device *display_dev)
{
	return false;
}

static const struct backlight_ops dcp_ext_backlight_ops = {
	.update_status = dcp_ext_backlight_update_status,
	.controls_device = dcp_ext_backlight_controls_device,
};

static void apple_connector_backlight_register(struct apple_connector *connector)
{
	struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = DCP_EXT_BL_MAX,
		.brightness = connector->bl_level < 0 ? DCP_EXT_BL_MAX :
							 connector->bl_level,
	};
	struct backlight_device *bd;
	char name[32];

	/*
	 * Sorts after the integrated panel's apple-panel-bl in any locale:
	 * userspace that takes the first backlight as the built-in screen's
	 * (Omarchy's omarchy-hw-display) keeps the panel.
	 */
	snprintf(name, sizeof(name), "dcp-%s-bl", connector->base.name);
	bd = backlight_device_register(name, connector->base.kdev, connector,
				       &dcp_ext_backlight_ops, &props);
	if (IS_ERR(bd)) {
		drm_warn(connector->base.dev,
			 "%s: failed to register backlight: %pe\n",
			 connector->base.name, bd);
		return;
	}

	device_enable_async_suspend(&bd->dev);
	connector->bl_dev = bd;
}

static void apple_connector_backlight_unregister(struct apple_connector *connector)
{
	backlight_device_unregister(connector->bl_dev);
	connector->bl_dev = NULL;
}

static void apple_connector_backlight_sync_work(struct work_struct *work)
{
	apple_connector_backlight_sync(container_of(work, struct apple_connector,
						    bl_sync_wq));
}

void apple_connector_backlight_init(struct apple_connector *connector)
{
	mutex_init(&connector->bl_lock);
	INIT_WORK(&connector->bl_sync_wq, apple_connector_backlight_sync_work);
	INIT_WORK(&connector->bl_commit_wq, apple_connector_backlight_commit_work);
	connector->bl_level = -1;
}

/*
 * Register the backlight while a display that supports it is connected, and
 * drop it otherwise.  Called from the connector's hotplug work.
 */
void apple_connector_backlight_sync(struct apple_connector *connector)
{
	struct platform_device *pdev;
	bool want = false;

	mutex_lock(&connector->bl_lock);

	pdev = READ_ONCE(connector->dcp);
	if (connector->bl_allowed && READ_ONCE(connector->connected) && pdev) {
		struct apple_dcp *dcp = platform_get_drvdata(pdev);

		want = READ_ONCE(dcp->ext_backlight);
	}

	if (want && !connector->bl_dev)
		apple_connector_backlight_register(connector);
	else if (!want && connector->bl_dev)
		apple_connector_backlight_unregister(connector);

	/* Attributes and HPD can arrive after the first swap on reconnect.
	 * Replay a chosen level on the current pipeline, even on a static
	 * desktop where userspace has no further commits to submit.
	 */
	if (want && READ_ONCE(connector->bl_level) >= 0) {
		struct apple_dcp *dcp = platform_get_drvdata(pdev);

		/* Publish the retained level before do_swap() consumes update. */
		smp_store_release(&dcp->brightness.update, true);
		schedule_work(&connector->bl_commit_wq);
	}

	mutex_unlock(&connector->bl_lock);
}

int apple_connector_backlight_late_register(struct apple_connector *connector)
{
	mutex_lock(&connector->bl_lock);
	connector->bl_allowed = true;
	mutex_unlock(&connector->bl_lock);

	/* a display may have connected before the connector was registered */
	apple_connector_backlight_sync(connector);

	return 0;
}

void apple_connector_backlight_early_unregister(struct apple_connector *connector)
{
	mutex_lock(&connector->bl_lock);
	connector->bl_allowed = false;
	if (connector->bl_dev)
		apple_connector_backlight_unregister(connector);
	mutex_unlock(&connector->bl_lock);
	/* nothing can queue it again once the device is gone */
	cancel_work_sync(&connector->bl_commit_wq);
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
static void dcp_backlight_select_ops_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	const struct backlight_ops *ops;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);

	dcp->fw_compat = DCP_FIRMWARE_H17P;
	ops = dcp_backlight_select_ops(dcp);
	KUNIT_EXPECT_PTR_EQ(test, ops, &dcp_backlight_ops);
	KUNIT_EXPECT_NE(test, ops->options & BL_CORE_SUSPENDRESUME, 0U);

	KUNIT_EXPECT_EQ(test, dcp_backlight_ops_m4.options & BL_CORE_SUSPENDRESUME, 0U);
	KUNIT_EXPECT_PTR_EQ(test, dcp_backlight_ops_m4.controls_device,
			    &dcp_backlight_controls_device);
	KUNIT_EXPECT_PTR_EQ(test, dcp_backlight_ops_m4.get_brightness,
			    &dcp_get_brightness);
	KUNIT_EXPECT_PTR_EQ(test, dcp_backlight_ops_m4.update_status,
			    &dcp_set_brightness);

	dcp->fw_compat = DCP_FIRMWARE_M4;
	ops = dcp_backlight_select_ops(dcp);
	if (IS_ENABLED(CONFIG_DRM_APPLE_DCP_T8132))
		KUNIT_EXPECT_PTR_EQ(test, ops, &dcp_backlight_ops_m4);
	else
		KUNIT_EXPECT_PTR_EQ(test, ops, &dcp_backlight_ops);

	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	ops = dcp_backlight_select_ops(dcp);
	KUNIT_EXPECT_PTR_EQ(test, ops, &dcp_backlight_ops_m4);
	KUNIT_EXPECT_EQ(test, ops->options & BL_CORE_SUSPENDRESUME, 0U);
}

static void dcp_backlight_v27_wake_preserves_blank_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_backlight_state *state;
	struct dcp_backlight_present present;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	spin_lock_init(&dcp->backlight.lock);
	state = &dcp->backlight.state;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(state, 600, true, 138, false, 0), 0);

	/* Explicit blank (bl_power=4 / FBBLANK) without BL_CORE_SUSPENDRESUME. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 138, true, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state->target, 138U);
	KUNIT_EXPECT_TRUE(test, state->core_blank);
	KUNIT_EXPECT_FALSE(test, state->suspended);

	/* Sleep DPMS-off followed by firmware 27 wake present keeps blank at 0. */
	KUNIT_ASSERT_EQ(test, dcp_bl_dpms(state, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_backlight_wake_lit(dcp), 0);
	KUNIT_EXPECT_TRUE(test, state->core_blank);
	KUNIT_EXPECT_FALSE(test, state->suspended);
	KUNIT_EXPECT_FALSE(test, state->dpms_off);
	KUNIT_EXPECT_FALSE(test, state->wake_resume_pending);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(state), 0U);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(state, present.sequence, true));

	/* Wake replay without prior DPMS-off also leaves the blank intact. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_wake_lit(dcp), 0);
	KUNIT_EXPECT_TRUE(test, state->core_blank);
	KUNIT_EXPECT_FALSE(test, state->wake_resume_pending);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(state), 0U);
	KUNIT_EXPECT_EQ(test, dcp_backlight_prepare(dcp, true, &present), -EALREADY);
	KUNIT_EXPECT_EQ(test, present.nits, 0U);

	/* Explicit unblank restores 138 nits cleanly. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 138, false, false), 0);
	KUNIT_EXPECT_FALSE(test, state->core_blank);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(state), 138U);
	KUNIT_ASSERT_EQ(test, dcp_bl_prepare(state, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 138U);
	KUNIT_EXPECT_TRUE(test, dcp_bl_complete(state, present.sequence, true));
	KUNIT_EXPECT_EQ(test, state->actual_q16, 138 * DCP_BL_NIT);
}

static void dcp_backlight_test_work(struct work_struct *work) {}
static void dcp_backlight_test_kick(struct apple_dcp *dcp) {}

/* The CRTC goes off (@off) and on again (@on) before the default level is registered. */
static struct apple_dcp *dcp_backlight_test_start(struct kunit *test, bool off, bool on)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->crtc = kunit_kzalloc(test, sizeof(*dcp->crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->crtc);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->panel.width_mm = 302;
	spin_lock_init(&dcp->backlight.lock);
	mutex_init(&dcp->bl_register_mutex);
	INIT_WORK(&dcp->bl_register_wq, dcp_backlight_test_work);
	KUNIT_ASSERT_TRUE(test, dcp_has_panel(dcp));

	if (off)
		KUNIT_EXPECT_EQ(test, dcp_backlight_dpms(dcp, false), -ENODATA);
	if (on)
		KUNIT_EXPECT_EQ(test, dcp_backlight_dpms(dcp, true), -ENODATA);
	KUNIT_ASSERT_EQ(test, dcp_backlight_configure(dcp, 600, false, 0, true, 300,
						      dcp_backlight_test_kick), 0);
	flush_work(&dcp->bl_register_wq);
	return dcp;
}

/*
 * A J714s started with its lid closed: the panel's CRTC went off half a second
 * before the level was registered, and every deep sleep was refused because no
 * level was known.
 */
static void dcp_backlight_off_before_registration_test(struct kunit *test)
{
	struct dcp_backlight_present present;
	struct dcp_backlight_state *state;
	struct apple_dcp *dcp;

	dcp = dcp_backlight_test_start(test, true, false);
	state = &dcp->backlight.state;
	KUNIT_EXPECT_TRUE(test, dcp_backlight_level_known(dcp));
	KUNIT_EXPECT_EQ(test, dcp_bl_actual(state), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(state), 0U);

	/* Nothing to send while it is off, and a new level waits as well. */
	KUNIT_EXPECT_FALSE(test, dcp_backlight_pending(dcp));
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 368, false, false), 0);
	KUNIT_EXPECT_EQ(test, dcp_bl_effective(state), 0U);

	/* The lid opens: the first present carries that level. */
	KUNIT_ASSERT_EQ(test, dcp_backlight_dpms(dcp, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 368U);

	/* Without a new level, the registered default. */
	dcp = dcp_backlight_test_start(test, true, false);
	KUNIT_ASSERT_EQ(test, dcp_backlight_dpms(dcp, true), 0);
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 300U);

	/* A panel that stays on keeps the loader's level: nothing known or sent. */
	dcp = dcp_backlight_test_start(test, false, false);
	KUNIT_EXPECT_FALSE(test, dcp_backlight_level_known(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_backlight_pending(dcp));

	/* Off and on again before the registration is on: a request lights it. */
	dcp = dcp_backlight_test_start(test, true, true);
	state = &dcp->backlight.state;
	KUNIT_EXPECT_FALSE(test, state->dpms_off);
	KUNIT_EXPECT_FALSE(test, dcp_backlight_level_known(dcp));
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 368, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_EQ(test, present.nits, 368U);
}

static void dcp_backlight_resend_power_cycle_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_backlight_state *state;
	struct dcp_backlight_present present;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	spin_lock_init(&dcp->backlight.lock);
	state = &dcp->backlight.state;

	KUNIT_ASSERT_EQ(test, dcp_bl_init(state, 500, true, 120, false, 0), 0);
	state->controlled = true;

	/* First resend succeeds and arms dirty. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 1);
	KUNIT_EXPECT_TRUE(test, state->dirty);

	/* Prepare puts the present in flight; complete clears dirty and in_flight. */
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, state->in_flight);
	/* Throttled while within the same cycle's resend interval, even in flight. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp_backlight_complete(dcp, present.sequence, true));

	/* Second notification in the same cycle inside HZ is rate limited (0, not -EBUSY). */
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 0);
	KUNIT_EXPECT_FALSE(test, state->dirty);

	/* Genuine power-off resets the resend budget for the next cycle. */
	dcp_backlight_reset_resend(dcp);
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 1);
	KUNIT_EXPECT_TRUE(test, state->dirty);
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_TRUE(test, dcp_backlight_complete(dcp, present.sequence, true));

	/* Repeated notification in the new cycle stays rate limited. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 0);

	/* After another reset, an in-flight present reports -EBUSY without consuming budget. */
	dcp_backlight_reset_resend(dcp);
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 140, false, false), 0);
	KUNIT_ASSERT_EQ(test, dcp_backlight_prepare(dcp, true, &present), 0);
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), -EBUSY);
	KUNIT_EXPECT_FALSE(test, dcp->backlight.resent);
	KUNIT_EXPECT_TRUE(test, dcp_backlight_complete(dcp, present.sequence, true));
	KUNIT_EXPECT_EQ(test, dcp_backlight_try_resend(dcp), 1);
	KUNIT_EXPECT_TRUE(test, state->dirty);
}

static void dcp_backlight_fw_down_defers_dac_update_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_brightness *b;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	spin_lock_init(&dcp->backlight.lock);
	b = &dcp->brightness;

	dcp->panel.width_mm = 286;
	b->maximum = 420;
	b->level_q16 = 200 * DCP_BL_NIT;
	b->dac = calculate_dac(dcp, b->level_q16);
	b->update = true;
	WRITE_ONCE(dcp->mode_state.valid, true);
	WRITE_ONCE(dcp->s2r_fw_down, true);

	/* Powered-off firmware defers update without committing and skips fade start. */
	KUNIT_EXPECT_FALSE(test, dcp_dac_fade_starts(dcp, 300));
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_TRUE(test, b->update);

	/* An active DAC ramp snaps directly to fade_to when firmware powers down. */
	b->fade_to = 350;
	b->ramp.running = true;
	b->update = false;
	dcp_dac_fade_work(&b->fade_work.work);
	KUNIT_EXPECT_FALSE(test, b->ramp.running);
	KUNIT_EXPECT_FALSE(test, b->off);
	KUNIT_EXPECT_EQ(test, b->level_q16, 350U * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, b->dac, calculate_dac(dcp, 350U * DCP_BL_NIT));
	KUNIT_EXPECT_TRUE(test, b->update);
}

static atomic_t dcp_backlight_test_kicks;

static void dcp_backlight_test_count_kick(struct apple_dcp *dcp)
{
	atomic_inc(&dcp_backlight_test_kicks);
}

static void dcp_backlight_update_frame_flow_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	struct dcp_backlight_state *state;
	u64 now = ktime_to_us(ktime_get());

	atomic_set(&dcp_backlight_test_kicks, 0);
	dcp = dcp_backlight_test_start(test, false, false);
	INIT_DELAYED_WORK(&dcp->backlight.fade_work, dcp_backlight_test_work);
	dcp->backlight.kick = dcp_backlight_test_count_kick;
	state = &dcp->backlight.state;
	state->level_known = true;
	state->level_q16 = 300 * DCP_BL_NIT;
	state->now = now;

	/* Start a lit-to-lit fade; fade_work is deliberately not pending. */
	KUNIT_ASSERT_EQ(test, dcp_bl_request(state, 200, false, false), 0);
	KUNIT_ASSERT_TRUE(test, state->ramp.running);
	KUNIT_ASSERT_TRUE(test, dcp_bl_lit(state));

	/* No compositor frame yet (last_frame == 0): kick immediately. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 1);

	/*
	 * Fresh frame while fade is running and fade_work is not queued
	 * (e.g. executing on another CPU): defer and arm fade_work.
	 */
	WRITE_ONCE(dcp->backlight.last_frame, ktime_get());
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 1);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&dcp->backlight.fade_work));

	/*
	 * Ramp finished with final lit step still dirty and fade_work not
	 * queued: still defer while frames flow and arm fade_work fallback.
	 */
	state->ramp.running = false;
	state->dirty = true;
	WRITE_ONCE(dcp->backlight.last_frame, ktime_get());
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 1);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&dcp->backlight.fade_work));

	/* Stale last_frame (still screen): kick immediately. */
	WRITE_ONCE(dcp->backlight.last_frame,
		   ktime_sub_us(ktime_get(), DCP_BL_FRAME_WAIT_US + 1000));
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 2);

	/* Refused present (retries > 0) kicks even while frames flow. */
	state->retries = 1;
	WRITE_ONCE(dcp->backlight.last_frame, ktime_get());
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 3);

	/* Blank/off transition kicks immediately even while frames flow. */
	state->retries = 0;
	state->core_blank = true;
	KUNIT_ASSERT_FALSE(test, dcp_bl_lit(state));
	WRITE_ONCE(dcp->backlight.last_frame, ktime_get());
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&dcp_backlight_test_kicks), 4);
}

static struct kunit_case dcp_backlight_ops_cases[] = {
	KUNIT_CASE(dcp_backlight_select_ops_test),
	KUNIT_CASE(dcp_backlight_v27_wake_preserves_blank_test),
	KUNIT_CASE(dcp_backlight_off_before_registration_test),
	KUNIT_CASE(dcp_backlight_resend_power_cycle_test),
	KUNIT_CASE(dcp_backlight_fw_down_defers_dac_update_test),
	KUNIT_CASE(dcp_backlight_update_frame_flow_test),
	{}
};

static struct kunit_suite dcp_backlight_ops_suite = {
	.name = "apple-dcp-backlight-ops",
	.test_cases = dcp_backlight_ops_cases,
};

kunit_test_suite(dcp_backlight_ops_suite);
#endif
