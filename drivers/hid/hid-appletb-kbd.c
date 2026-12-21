// SPDX-License-Identifier: GPL-2.0
/*
 * Apple Touch Bar Keyboard Mode Driver
 *
 * Copyright (c) 2017-2018 Ronald Tschalär
 * Copyright (c) 2022-2023 Kerem Karabay <kekrby@gmail.com>
 * Copyright (c) 2024-2025 Aditya Garg <gargaditya08@live.com>
 */

#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/hid.h>
#include <linux/usb.h>
#include <linux/input.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/sysfs.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/backlight.h>
#include <linux/workqueue.h>
#include <linux/input/sparse-keymap.h>

#include "hid-ids.h"

#define APPLETB_KBD_MODE_ESC	0
#define APPLETB_KBD_MODE_FN	1
#define APPLETB_KBD_MODE_SPCL	2
#define APPLETB_KBD_MODE_OFF	3
#define APPLETB_KBD_MODE_MAX	APPLETB_KBD_MODE_OFF

#define APPLETB_DEVID_KEYBOARD	1
#define APPLETB_DEVID_TRACKPAD	2

#define HID_USAGE_MODE		0x00ff0004

static int appletb_tb_def_mode = APPLETB_KBD_MODE_SPCL;
module_param_named(mode, appletb_tb_def_mode, int, 0444);
MODULE_PARM_DESC(mode, "Default touchbar mode:\n"
			 "    0 - escape key only\n"
			 "    1 - function-keys\n"
			 "    [2] - special keys");

static bool appletb_tb_fn_toggle = true;
module_param_named(fntoggle, appletb_tb_fn_toggle, bool, 0644);
MODULE_PARM_DESC(fntoggle, "Switch between Fn and media controls on pressing Fn key");

static bool appletb_tb_autodim = true;
module_param_named(autodim, appletb_tb_autodim, bool, 0644);
MODULE_PARM_DESC(autodim, "Automatically dim and turn off the Touch Bar after some time");

static int appletb_tb_dim_timeout = 60;
module_param_named(dim_timeout, appletb_tb_dim_timeout, int, 0644);
MODULE_PARM_DESC(dim_timeout, "Dim timeout in sec");

static int appletb_tb_idle_timeout = 15;
module_param_named(idle_timeout, appletb_tb_idle_timeout, int, 0644);
MODULE_PARM_DESC(idle_timeout, "Idle timeout in sec");

static int appletb_tb_double_press_switch_time;
module_param_named(double_press_switch_time,
		   appletb_tb_double_press_switch_time, int, 0644);
MODULE_PARM_DESC(double_press_switch_time,
		 "Fn double-press interval in ms (0 disables layer switching)");

struct appletb_kbd {
	struct hid_field *mode_field;
	struct input_handler inp_handler;
	struct input_handle kbd_handle;
	struct input_handle tpd_handle;
	struct backlight_device *backlight_dev;
	struct delayed_work inactivity_work;
	struct work_struct restore_brightness_work;
	struct work_struct mode_work;
	struct mutex mode_mutex; /* serializes HID mode updates */
	spinlock_t mode_lock; /* protects pending mode, Fn toggle, and suspend state */
	bool has_dimmed;
	bool has_turned_off;
	bool fn_toggled;
	bool mode_pending;
	bool suspended;
	u8 pending_mode;
	u8 saved_mode;
	u8 current_mode;
	unsigned long last_fn_press;
};

static const struct key_entry appletb_kbd_keymap[] = {
	{ KE_KEY, KEY_ESC, { KEY_ESC } },
	{ KE_KEY, KEY_F1,  { KEY_BRIGHTNESSDOWN } },
	{ KE_KEY, KEY_F2,  { KEY_BRIGHTNESSUP } },
	{ KE_KEY, KEY_F3,  { KEY_RESERVED } },
	{ KE_KEY, KEY_F4,  { KEY_RESERVED } },
	{ KE_KEY, KEY_F5,  { KEY_KBDILLUMDOWN } },
	{ KE_KEY, KEY_F6,  { KEY_KBDILLUMUP } },
	{ KE_KEY, KEY_F7,  { KEY_PREVIOUSSONG } },
	{ KE_KEY, KEY_F8,  { KEY_PLAYPAUSE } },
	{ KE_KEY, KEY_F9,  { KEY_NEXTSONG } },
	{ KE_KEY, KEY_F10, { KEY_MUTE } },
	{ KE_KEY, KEY_F11, { KEY_VOLUMEDOWN } },
	{ KE_KEY, KEY_F12, { KEY_VOLUMEUP } },
	{ KE_END, 0 }
};

static int appletb_kbd_set_mode_active(struct appletb_kbd *kbd, u8 mode)
{
	struct hid_report *report = kbd->mode_field->report;
	struct hid_device *hdev = report->device;
	int ret;

	mutex_lock(&kbd->mode_mutex);
	ret = hid_set_field(kbd->mode_field, 0, mode);
	if (ret) {
		hid_err(hdev, "Failed to set mode field to %u (%pe)\n", mode, ERR_PTR(ret));
		goto unlock;
	}

	hid_hw_request(hdev, report, HID_REQ_SET_REPORT);

	WRITE_ONCE(kbd->current_mode, mode);
unlock:
	mutex_unlock(&kbd->mode_mutex);

	return ret;
}

static int appletb_kbd_set_mode(struct appletb_kbd *kbd, u8 mode)
{
	struct hid_device *hdev = kbd->mode_field->report->device;
	int ret;

	ret = hid_hw_power(hdev, PM_HINT_FULLON);
	if (ret) {
		hid_err(hdev, "Device didn't resume (%pe)\n", ERR_PTR(ret));
		return ret;
	}

	ret = appletb_kbd_set_mode_active(kbd, mode);

	hid_hw_power(hdev, PM_HINT_NORMAL);

	return ret;
}

static void appletb_kbd_mode_work(struct work_struct *work)
{
	struct appletb_kbd *kbd = container_of(work, struct appletb_kbd,
					       mode_work);
	unsigned long flags;
	u8 mode;

	for (;;) {
		spin_lock_irqsave(&kbd->mode_lock, flags);
		if (!kbd->mode_pending) {
			spin_unlock_irqrestore(&kbd->mode_lock, flags);
			return;
		}
		mode = kbd->pending_mode;
		kbd->mode_pending = false;
		spin_unlock_irqrestore(&kbd->mode_lock, flags);

		appletb_kbd_set_mode(kbd, mode);
	}
}

static u8 appletb_kbd_default_mode(struct device *dev)
{
	if (appletb_tb_def_mode < APPLETB_KBD_MODE_ESC ||
	    appletb_tb_def_mode > APPLETB_KBD_MODE_MAX) {
		dev_warn(dev, "Invalid default touchbar mode %d, using %u\n",
			 appletb_tb_def_mode, APPLETB_KBD_MODE_SPCL);
		appletb_tb_def_mode = APPLETB_KBD_MODE_SPCL;
	}

	return appletb_tb_def_mode;
}

static ssize_t mode_show(struct device *dev,
			 struct device_attribute *attr, char *buf)
{
	struct appletb_kbd *kbd = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(kbd->current_mode));
}

static ssize_t mode_store(struct device *dev,
			  struct device_attribute *attr,
			  const char *buf, size_t size)
{
	struct appletb_kbd *kbd = dev_get_drvdata(dev);
	unsigned long flags;
	u8 mode;
	int ret;

	ret = kstrtou8(buf, 0, &mode);
	if (ret)
		return ret;

	if (mode > APPLETB_KBD_MODE_MAX)
		return -EINVAL;

	spin_lock_irqsave(&kbd->mode_lock, flags);
	kbd->fn_toggled = false;
	kbd->mode_pending = false;
	spin_unlock_irqrestore(&kbd->mode_lock, flags);
	cancel_work_sync(&kbd->mode_work);

	ret = appletb_kbd_set_mode(kbd, mode);

	return ret < 0 ? ret : size;
}
static DEVICE_ATTR_RW(mode);

static struct attribute *appletb_kbd_attrs[] = {
	&dev_attr_mode.attr,
	NULL
};
ATTRIBUTE_GROUPS(appletb_kbd);

static int appletb_tb_key_to_slot(unsigned int code)
{
	switch (code) {
	case KEY_ESC:
		return 0;
	case KEY_F1 ... KEY_F10:
		return code - KEY_F1 + 1;
	case KEY_F11 ... KEY_F12:
		return code - KEY_F11 + 11;

	default:
		return -EINVAL;
	}
}

static void appletb_inactivity_work(struct work_struct *work)
{
	struct appletb_kbd *kbd = container_of(to_delayed_work(work),
					       struct appletb_kbd,
					       inactivity_work);

	if (kbd->backlight_dev && appletb_tb_autodim) {
		if (!kbd->has_dimmed) {
			backlight_device_set_brightness(kbd->backlight_dev, 1);
			kbd->has_dimmed = true;
			mod_delayed_work(system_dfl_wq, &kbd->inactivity_work,
					 secs_to_jiffies(appletb_tb_idle_timeout));
		} else if (!kbd->has_turned_off) {
			backlight_device_set_brightness(kbd->backlight_dev, 0);
			kbd->has_turned_off = true;
		}
	}
}

static void appletb_restore_brightness_work(struct work_struct *work)
{
	struct appletb_kbd *kbd = container_of(work, struct appletb_kbd,
					       restore_brightness_work);

	if (kbd->backlight_dev)
		backlight_device_set_brightness(kbd->backlight_dev, 2);
}

static void reset_inactivity_timer(struct appletb_kbd *kbd)
{
	if (kbd->backlight_dev && appletb_tb_autodim) {
		if (kbd->has_dimmed || kbd->has_turned_off) {
			kbd->has_dimmed = false;
			kbd->has_turned_off = false;
			schedule_work(&kbd->restore_brightness_work);
		}
		mod_delayed_work(system_dfl_wq, &kbd->inactivity_work,
				 secs_to_jiffies(appletb_tb_dim_timeout));
	}
}

static int appletb_kbd_hid_event(struct hid_device *hdev, struct hid_field *field,
				      struct hid_usage *usage, __s32 value)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);
	struct key_entry *translation;
	struct input_dev *input;
	int slot;

	if ((usage->hid & HID_USAGE_PAGE) != HID_UP_KEYBOARD || usage->type != EV_KEY)
		return 0;

	input = field->hidinput->input;

	/*
	 * Skip non-touch-bar keys.
	 *
	 * Either the touch bar itself or usbhid generate a slew of key-down
	 * events for all the meta keys. None of which we're at all interested
	 * in.
	 */
	slot = appletb_tb_key_to_slot(usage->code);
	if (slot < 0)
		return 0;

	reset_inactivity_timer(kbd);

	translation = sparse_keymap_entry_from_scancode(input, usage->code);

	if (translation && READ_ONCE(kbd->current_mode) == APPLETB_KBD_MODE_SPCL) {
		input_event(input, usage->type, translation->keycode, value);

		return 1;
	}

	return READ_ONCE(kbd->current_mode) == APPLETB_KBD_MODE_OFF;
}

static u8 appletb_switch_mode(u8 mode)
{
	switch (mode) {
	case APPLETB_KBD_MODE_SPCL:
		return APPLETB_KBD_MODE_FN;
	case APPLETB_KBD_MODE_FN:
		return APPLETB_KBD_MODE_SPCL;
	default:
		return mode;
	}
}

static void appletb_kbd_inp_event(struct input_handle *handle, unsigned int type,
				  unsigned int code, int value)
{
	struct appletb_kbd *kbd = handle->private;
	unsigned long flags;
	bool queue = false;

	reset_inactivity_timer(kbd);

	if (type != EV_KEY || code != KEY_FN)
		return;

	if (!appletb_tb_fn_toggle && appletb_tb_double_press_switch_time <= 0)
		return;

	spin_lock_irqsave(&kbd->mode_lock, flags);
	if (kbd->suspended) {
		spin_unlock_irqrestore(&kbd->mode_lock, flags);
		return;
	}
	if (value == 1) {
		u8 mode = kbd->mode_pending ? kbd->pending_mode :
			  READ_ONCE(kbd->current_mode);

		if (mode == APPLETB_KBD_MODE_SPCL || mode == APPLETB_KBD_MODE_FN) {
			if (appletb_tb_double_press_switch_time > 0) {
				unsigned long now = jiffies;

				if (time_before(now, kbd->last_fn_press +
					msecs_to_jiffies(appletb_tb_double_press_switch_time))) {
					appletb_tb_def_mode =
						appletb_switch_mode(appletb_tb_def_mode);
					kbd->fn_toggled = false;
					kbd->saved_mode = appletb_tb_def_mode;
					kbd->pending_mode = appletb_tb_def_mode;
					kbd->mode_pending = true;
					kbd->last_fn_press = 0;
					queue = true;
					goto out_unlock;
				}

				kbd->last_fn_press = now;
			}
			if (appletb_tb_fn_toggle) {
				if (!kbd->fn_toggled) {
					kbd->saved_mode = mode;
					kbd->fn_toggled = true;
				}
				kbd->pending_mode = appletb_switch_mode(kbd->saved_mode);
				kbd->mode_pending = true;
				queue = true;
			}
		}
	} else if (value == 0 && appletb_tb_fn_toggle && kbd->fn_toggled) {
		kbd->fn_toggled = false;
		kbd->pending_mode = kbd->saved_mode;
		kbd->mode_pending = true;
		queue = true;
	}
out_unlock:
	spin_unlock_irqrestore(&kbd->mode_lock, flags);

	if (queue)
		queue_work(system_dfl_wq, &kbd->mode_work);
}

static int appletb_kbd_inp_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct appletb_kbd *kbd = handler->private;
	struct input_handle *handle;
	int rc;

	if (id->driver_info == APPLETB_DEVID_KEYBOARD) {
		handle = &kbd->kbd_handle;
		handle->name = "tbkbd";
	} else if (id->driver_info == APPLETB_DEVID_TRACKPAD) {
		handle = &kbd->tpd_handle;
		handle->name = "tbtpd";
	} else {
		return -ENOENT;
	}

	if (handle->dev)
		return -EEXIST;

	handle->open = 0;
	handle->dev = input_get_device(dev);
	handle->handler = handler;
	handle->private = kbd;

	rc = input_register_handle(handle);
	if (rc)
		goto err_free_dev;

	rc = input_open_device(handle);
	if (rc)
		goto err_unregister_handle;

	return 0;

 err_unregister_handle:
	input_unregister_handle(handle);
 err_free_dev:
	input_put_device(handle->dev);
	handle->dev = NULL;
	return rc;
}

static void appletb_kbd_inp_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);

	input_put_device(handle->dev);
	handle->dev = NULL;
}

static int appletb_kbd_input_configured(struct hid_device *hdev, struct hid_input *hidinput)
{
	int idx;
	struct input_dev *input = hidinput->input;

	/*
	 * Clear various input capabilities that are blindly set by the hid
	 * driver (usbkbd.c)
	 */
	memset(input->evbit, 0, sizeof(input->evbit));
	memset(input->keybit, 0, sizeof(input->keybit));
	memset(input->ledbit, 0, sizeof(input->ledbit));

	__set_bit(EV_REP, input->evbit);

	sparse_keymap_setup(input, appletb_kbd_keymap, NULL);

	for (idx = 0; appletb_kbd_keymap[idx].type != KE_END; idx++)
		input_set_capability(input, EV_KEY, appletb_kbd_keymap[idx].code);

	return 0;
}

static const struct input_device_id appletb_kbd_input_devices[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_BUS |
			INPUT_DEVICE_ID_MATCH_VENDOR |
			INPUT_DEVICE_ID_MATCH_KEYBIT,
		.bustype = BUS_USB,
		.vendor = USB_VENDOR_ID_APPLE,
		.keybit = { [BIT_WORD(KEY_FN)] = BIT_MASK(KEY_FN) },
		.driver_info = APPLETB_DEVID_KEYBOARD,
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_BUS |
			INPUT_DEVICE_ID_MATCH_VENDOR |
			INPUT_DEVICE_ID_MATCH_KEYBIT,
		.bustype = BUS_USB,
		.vendor = USB_VENDOR_ID_APPLE,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.driver_info = APPLETB_DEVID_TRACKPAD,
	},
	{ }
};

static bool appletb_kbd_match_internal_device(struct input_handler *handler,
					  struct input_dev *inp_dev)
{
	struct device *dev = &inp_dev->dev;

	/* in kernel: dev && !is_usb_device(dev) */
	while (dev && !(dev->type && dev->type->name &&
			!strcmp(dev->type->name, "usb_device")))
		dev = dev->parent;

	/*
	 * Apple labels all their internal keyboards and trackpads as such,
	 * instead of maintaining an ever expanding list of product-id's we
	 * just look at the device's product name.
	 */
	if (dev) {
		struct usb_device *udev = to_usb_device(dev);

		return udev->product &&
		       strstr(udev->product, "Internal Keyboard");
	}

	return false;
}

static int appletb_kbd_probe(struct hid_device *hdev, const struct hid_device_id *id)
{
	struct appletb_kbd *kbd;
	struct device *dev = &hdev->dev;
	struct hid_field *mode_field;
	int ret;

	ret = hid_parse(hdev);
	if (ret)
		return dev_err_probe(dev, ret, "HID parse failed\n");

	mode_field = hid_find_field(hdev, HID_OUTPUT_REPORT,
				    HID_GD_KEYBOARD, HID_USAGE_MODE);
	if (!mode_field)
		return -ENODEV;

	kbd = devm_kzalloc_obj(dev, *kbd);
	if (!kbd)
		return -ENOMEM;

	kbd->mode_field = mode_field;
	mutex_init(&kbd->mode_mutex);
	spin_lock_init(&kbd->mode_lock);
	INIT_WORK(&kbd->mode_work, appletb_kbd_mode_work);
	hid_set_drvdata(hdev, kbd);

	ret = hid_hw_start(hdev, HID_CONNECT_HIDINPUT);
	if (ret)
		return dev_err_probe(dev, ret, "HID hw start failed\n");

	ret = hid_hw_open(hdev);
	if (ret) {
		dev_err_probe(dev, ret, "HID hw open failed\n");
		goto stop_hw;
	}

	kbd->backlight_dev = backlight_device_get_by_name("appletb_backlight");
	if (!kbd->backlight_dev) {
		dev_err_probe(dev, -ENODEV, "Failed to get backlight device\n");
	} else {
		backlight_device_set_brightness(kbd->backlight_dev, 2);
		INIT_DELAYED_WORK(&kbd->inactivity_work, appletb_inactivity_work);
		INIT_WORK(&kbd->restore_brightness_work,
			  appletb_restore_brightness_work);
		mod_delayed_work(system_dfl_wq, &kbd->inactivity_work,
				 secs_to_jiffies(appletb_tb_dim_timeout));
	}

	kbd->inp_handler.event = appletb_kbd_inp_event;
	kbd->inp_handler.connect = appletb_kbd_inp_connect;
	kbd->inp_handler.disconnect = appletb_kbd_inp_disconnect;
	kbd->inp_handler.name = "appletb";
	kbd->inp_handler.id_table = appletb_kbd_input_devices;
	kbd->inp_handler.match = appletb_kbd_match_internal_device;
	kbd->inp_handler.private = kbd;

	ret = appletb_kbd_set_mode(kbd, appletb_kbd_default_mode(dev));
	if (ret) {
		dev_err_probe(dev, ret, "Failed to set touchbar mode\n");
		goto close_hw;
	}

	ret = input_register_handler(&kbd->inp_handler);
	if (ret) {
		dev_err_probe(dev, ret, "Unable to register keyboard handler\n");
		appletb_kbd_set_mode(kbd, APPLETB_KBD_MODE_OFF);
		goto close_hw;
	}

	return 0;

close_hw:
	hid_hw_close(hdev);
stop_hw:
	hid_hw_stop(hdev);
	if (kbd->backlight_dev) {
		cancel_delayed_work_sync(&kbd->inactivity_work);
		cancel_work_sync(&kbd->restore_brightness_work);
		put_device(&kbd->backlight_dev->dev);
	}
	return ret;
}

static void appletb_kbd_remove(struct hid_device *hdev)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);

	input_unregister_handler(&kbd->inp_handler);
	cancel_work_sync(&kbd->mode_work);

	appletb_kbd_set_mode(kbd, APPLETB_KBD_MODE_OFF);

	hid_hw_close(hdev);
	hid_hw_stop(hdev);

	if (kbd->backlight_dev) {
		cancel_delayed_work_sync(&kbd->inactivity_work);
		cancel_work_sync(&kbd->restore_brightness_work);
		put_device(&kbd->backlight_dev->dev);
	}
}

static int appletb_kbd_suspend(struct hid_device *hdev, pm_message_t msg)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);
	unsigned long flags;

	/*
	 * During runtime suspend, do not synchronously wait for mode_work
	 * (which may be blocked in hid_hw_power() waiting for this suspend)
	 * and leave the backlight works enabled so a key press can restore
	 * brightness after inactivity turn-off.
	 */
	if (!PMSG_IS_AUTO(msg)) {
		spin_lock_irqsave(&kbd->mode_lock, flags);
		kbd->suspended = true;
		spin_unlock_irqrestore(&kbd->mode_lock, flags);

		disable_work_sync(&kbd->mode_work);
		if (kbd->backlight_dev) {
			disable_delayed_work_sync(&kbd->inactivity_work);
			disable_work_sync(&kbd->restore_brightness_work);
		}
	}

	spin_lock_irqsave(&kbd->mode_lock, flags);
	if (!kbd->fn_toggled)
		kbd->saved_mode = kbd->mode_pending ? kbd->pending_mode :
				  READ_ONCE(kbd->current_mode);
	if (!PMSG_IS_AUTO(msg)) {
		kbd->fn_toggled = false;
		kbd->mode_pending = false;
	}
	spin_unlock_irqrestore(&kbd->mode_lock, flags);

	/* This callback already runs as part of a USB PM transition. Taking a
	 * nested runtime-PM reference would wait for that transition to complete
	 * and deadlock the USB PM state machine.
	 */
	return appletb_kbd_set_mode_active(kbd, APPLETB_KBD_MODE_OFF);
}

static int appletb_kbd_resume(struct hid_device *hdev)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);
	unsigned long flags;
	bool was_suspended;
	u8 saved_mode;
	int ret;

	spin_lock_irqsave(&kbd->mode_lock, flags);
	saved_mode = kbd->saved_mode;
	was_suspended = kbd->suspended;
	spin_unlock_irqrestore(&kbd->mode_lock, flags);

	ret = appletb_kbd_set_mode_active(kbd, saved_mode);

	if (was_suspended) {
		enable_work(&kbd->mode_work);
		spin_lock_irqsave(&kbd->mode_lock, flags);
		kbd->suspended = false;
		spin_unlock_irqrestore(&kbd->mode_lock, flags);

		if (kbd->backlight_dev) {
			enable_work(&kbd->restore_brightness_work);
			enable_delayed_work(&kbd->inactivity_work);
			if (appletb_tb_autodim)
				mod_delayed_work(system_dfl_wq, &kbd->inactivity_work,
						 secs_to_jiffies(appletb_tb_dim_timeout));
		}
	}

	return ret;
}

static const struct hid_device_id appletb_kbd_hid_ids[] = {
	/* MacBook Pro's 2018, 2019, with T2 chip: iBridge Display */
	{ HID_USB_DEVICE(USB_VENDOR_ID_APPLE, USB_DEVICE_ID_APPLE_TOUCHBAR_DISPLAY) },
	{ }
};
MODULE_DEVICE_TABLE(hid, appletb_kbd_hid_ids);

static struct hid_driver appletb_kbd_hid_driver = {
	.name = "hid-appletb-kbd",
	.id_table = appletb_kbd_hid_ids,
	.probe = appletb_kbd_probe,
	.remove = appletb_kbd_remove,
	.event = appletb_kbd_hid_event,
	.input_configured = appletb_kbd_input_configured,
	.suspend = pm_ptr(appletb_kbd_suspend),
	.resume = pm_ptr(appletb_kbd_resume),
	.reset_resume = pm_ptr(appletb_kbd_resume),
	.driver.dev_groups = appletb_kbd_groups,
};
module_hid_driver(appletb_kbd_hid_driver);

/* The backlight driver should be loaded before the keyboard driver is initialised */
MODULE_SOFTDEP("pre: hid_appletb_bl");

MODULE_AUTHOR("Ronald Tschalär");
MODULE_AUTHOR("Kerem Karabay <kekrby@gmail.com>");
MODULE_AUTHOR("Aditya Garg <gargaditya08@live.com>");
MODULE_DESCRIPTION("MacBook Pro Touch Bar Keyboard Mode driver");
MODULE_LICENSE("GPL");

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/rcupdate.h>

static void appletb_kbd_test_match_internal_device(struct kunit *test)
{
	static const struct device_type usb_dev_type = {
		.name = "usb_device",
	};
	static const struct device_type other_dev_type = {
		.name = "other_device",
	};
	struct usb_device *udev;
	struct input_dev *inp_dev;

	udev = kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	inp_dev = kunit_kzalloc(test, sizeof(*inp_dev), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, udev && inp_dev);

	udev->dev.type = &usb_dev_type;
	inp_dev->dev.parent = &udev->dev;

	/* USB device with NULL product string must not dereference NULL */
	udev->product = NULL;
	KUNIT_EXPECT_FALSE(test, appletb_kbd_match_internal_device(NULL, inp_dev));

	udev->product = "External USB Keyboard";
	KUNIT_EXPECT_FALSE(test, appletb_kbd_match_internal_device(NULL, inp_dev));

	udev->product = "Apple Internal Keyboard / Trackpad";
	KUNIT_EXPECT_TRUE(test, appletb_kbd_match_internal_device(NULL, inp_dev));

	udev->dev.type = &other_dev_type;
	KUNIT_EXPECT_FALSE(test, appletb_kbd_match_internal_device(NULL, inp_dev));
}

/* Minimal HID report descriptor with Touch Bar mode output + keyboard keys. */
static const u8 appletb_kbd_test_rdesc[] = {
	0x05, 0x01,       /* Usage Page (Generic Desktop) */
	0x09, 0x06,       /* Usage (Keyboard) */
	0xa1, 0x01,       /* Collection (Application) */
	0x06, 0xff, 0x00, /* Usage Page (Vendor 0x00ff) */
	0x09, 0x04,       /* Usage (0x04 = HID_USAGE_MODE) */
	0x15, 0x00,       /* Logical Minimum (0) */
	0x25, 0x03,       /* Logical Maximum (3) */
	0x75, 0x08,       /* Report Size (8) */
	0x95, 0x01,       /* Report Count (1) */
	0x91, 0x02,       /* Output (Data,Var,Abs) */
	0x05, 0x07,       /* Usage Page (Keyboard/Keypad) */
	0x19, 0x29,       /* Usage Minimum (Escape) */
	0x29, 0x45,       /* Usage Maximum (F12) */
	0x15, 0x00,       /* Logical Minimum (0) */
	0x25, 0x01,       /* Logical Maximum (1) */
	0x75, 0x01,       /* Report Size (1) */
	0x95, 0x1d,       /* Report Count (29) */
	0x81, 0x02,       /* Input (Data,Var,Abs) */
	0xc0,             /* End Collection */
};

struct appletb_kbd_test_ll_ctx {
	void *drvdata_at_start;
	void *drvdata_at_open;
	int open_ret;
	int hid_event_ret;
	bool inject_hid_event;
	bool hid_event_called;
	unsigned int power_calls;
	unsigned int request_calls;
	bool power_called_in_atomic;
	bool power_called_under_mode_mutex;
	bool runtime_suspended;
	bool resume_called_from_power;
	bool handler_unregistered_at_off;
	u32 last_mode;
	struct completion mode_done;
};

static struct appletb_kbd_test_ll_ctx *appletb_kbd_test_ll;

static int appletb_kbd_test_ll_parse(struct hid_device *hdev)
{
	return hid_parse_report(hdev, (u8 *)appletb_kbd_test_rdesc,
				sizeof(appletb_kbd_test_rdesc));
}

static int appletb_kbd_test_ll_start(struct hid_device *hdev)
{
	appletb_kbd_test_ll->drvdata_at_start = hid_get_drvdata(hdev);
	return 0;
}

static void appletb_kbd_test_ll_stop(struct hid_device *hdev)
{
}

static int appletb_kbd_test_ll_open(struct hid_device *hdev)
{
	struct hid_report *report;
	struct hid_field *field;
	struct hid_usage usage = {
		.hid = HID_UP_KEYBOARD | 0x29,
		.type = EV_KEY,
		.code = KEY_ESC,
	};

	appletb_kbd_test_ll->drvdata_at_open = hid_get_drvdata(hdev);
	if (appletb_kbd_test_ll->inject_hid_event &&
	    appletb_kbd_test_ll->drvdata_at_open) {
		report = list_first_entry(&hdev->report_enum[HID_INPUT_REPORT].report_list,
					  struct hid_report, list);
		field = report->field[0];
		appletb_kbd_test_ll->hid_event_ret =
			appletb_kbd_hid_event(hdev, field, &usage, 1);
		appletb_kbd_test_ll->hid_event_called = true;
	}

	return appletb_kbd_test_ll->open_ret;
}

static void appletb_kbd_test_ll_close(struct hid_device *hdev)
{
}

static int appletb_kbd_test_ll_power(struct hid_device *hdev, int level)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);

	appletb_kbd_test_ll->power_calls++;
	if (irqs_disabled())
		appletb_kbd_test_ll->power_called_in_atomic = true;
	if (kbd && mutex_is_locked(&kbd->mode_mutex))
		appletb_kbd_test_ll->power_called_under_mode_mutex = true;
	if (level == PM_HINT_FULLON && appletb_kbd_test_ll->runtime_suspended) {
		/*
		 * Mirror usbhid_power() -> usb_autopm_get_interface(), which
		 * synchronously invokes hid_resume() -> appletb_kbd_resume()
		 * in the calling task when the USB device is runtime-suspended.
		 */
		appletb_kbd_test_ll->runtime_suspended = false;
		appletb_kbd_test_ll->resume_called_from_power = true;
		appletb_kbd_resume(hdev);
	}
	if (level == PM_HINT_NORMAL)
		complete(&appletb_kbd_test_ll->mode_done);
	return 0;
}

static void appletb_kbd_test_ll_request(struct hid_device *hdev,
					struct hid_report *report, int reqtype)
{
	struct appletb_kbd *kbd = hid_get_drvdata(hdev);

	if (reqtype == HID_REQ_SET_REPORT && report->maxfield > 0) {
		u32 mode = report->field[0]->value[0];

		appletb_kbd_test_ll->request_calls++;
		appletb_kbd_test_ll->last_mode = mode;
		if (mode == APPLETB_KBD_MODE_OFF && kbd)
			appletb_kbd_test_ll->handler_unregistered_at_off =
				list_empty(&kbd->inp_handler.node);
	}
}

static const struct hid_ll_driver appletb_kbd_test_ll_driver = {
	.parse = appletb_kbd_test_ll_parse,
	.start = appletb_kbd_test_ll_start,
	.stop = appletb_kbd_test_ll_stop,
	.open = appletb_kbd_test_ll_open,
	.close = appletb_kbd_test_ll_close,
	.power = appletb_kbd_test_ll_power,
	.request = appletb_kbd_test_ll_request,
};

static void appletb_kbd_test_hdev_cleanup(void *data)
{
	struct hid_device *hdev = data;

	device_del(&hdev->dev);
	/* No driver is bound whose removal would close the report: rdesc is dev_rdesc. */
	hdev->rdesc = NULL;
	hid_destroy_device(hdev);
}

static struct hid_device *appletb_kbd_test_alloc_hdev(struct kunit *test,
						      const char *name)
{
	struct device *parent;
	struct hid_device *hdev;
	int ret;

	parent = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);

	hdev = hid_allocate_device();
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hdev);

	hdev->dev.parent = parent;
	hdev->dev.bus = NULL;
	dev_set_name(&hdev->dev, "%s-hid", name);
	hdev->ll_driver = &appletb_kbd_test_ll_driver;
	hdev->driver = &appletb_kbd_hid_driver;
	hdev->bus = BUS_USB;
	hdev->vendor = USB_VENDOR_ID_APPLE;
	hdev->product = USB_DEVICE_ID_APPLE_TOUCHBAR_DISPLAY;
	strscpy(hdev->name, name, sizeof(hdev->name));

	ret = device_add(&hdev->dev);
	if (ret) {
		hid_destroy_device(hdev);
		KUNIT_FAIL_AND_ABORT(test, "device_add failed: %d", ret);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, appletb_kbd_test_hdev_cleanup,
							hdev), 0);

	ret = hid_parse_report(hdev, (u8 *)appletb_kbd_test_rdesc,
			       sizeof(appletb_kbd_test_rdesc));
	KUNIT_ASSERT_EQ(test, ret, 0);
	hdev->bpf_rdesc = hdev->dev_rdesc;
	hdev->bpf_rsize = hdev->dev_rsize;

	return hdev;
}

static void appletb_kbd_test_probe_sets_drvdata_before_open(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {
		.open_ret = -EIO,
		.inject_hid_event = true,
	};
	struct hid_device *hdev;
	int ret;

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-parent");
	init_completion(&ll_ctx.mode_done);

	appletb_kbd_test_ll = &ll_ctx;
	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_NOT_NULL(test, ll_ctx.drvdata_at_start);
	KUNIT_EXPECT_NOT_NULL(test, ll_ctx.drvdata_at_open);
	KUNIT_EXPECT_TRUE(test, ll_ctx.hid_event_called);
	KUNIT_EXPECT_EQ(test, ll_ctx.hid_event_ret, 0);
}

static void appletb_kbd_test_inp_event_no_sleep_in_atomic(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {};
	struct hid_device *hdev;
	struct appletb_kbd *kbd;
	spinlock_t event_lock; /* simulates input_dev->event_lock */
	unsigned long flags;
	u8 cur_mode;
	int ret;

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-atomic");
	init_completion(&ll_ctx.mode_done);
	spin_lock_init(&event_lock);

	appletb_kbd_test_ll = &ll_ctx;
	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kbd = hid_get_drvdata(hdev);
	KUNIT_ASSERT_NOT_NULL(test, kbd);
	kbd->kbd_handle.private = kbd;

	ll_ctx.power_calls = 0;
	ll_ctx.power_called_in_atomic = false;
	ll_ctx.request_calls = 0;
	reinit_completion(&ll_ctx.mode_done);

	/* Mirror input_pass_values(): event_lock + RCU read lock (atomic). */
	spin_lock_irqsave(&event_lock, flags);
	rcu_read_lock();
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 1);
	rcu_read_unlock();
	spin_unlock_irqrestore(&event_lock, flags);

	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ll_ctx.mode_done,
						    msecs_to_jiffies(1000)),
			0UL);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_FALSE(test, ll_ctx.power_called_in_atomic);
	KUNIT_EXPECT_GT(test, ll_ctx.power_calls, 0U);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_FN);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);

	reinit_completion(&ll_ctx.mode_done);
	spin_lock_irqsave(&event_lock, flags);
	rcu_read_lock();
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 0);
	rcu_read_unlock();
	spin_unlock_irqrestore(&event_lock, flags);

	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ll_ctx.mode_done,
						    msecs_to_jiffies(1000)),
			0UL);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_FALSE(test, ll_ctx.power_called_in_atomic);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_SPCL);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_SPCL);

	appletb_kbd_remove(hdev);
	KUNIT_EXPECT_TRUE(test, ll_ctx.handler_unregistered_at_off);
}

struct appletb_kbd_test_param_save {
	int def_mode;
	int double_press;
};

static void appletb_kbd_test_restore_params(void *data)
{
	struct appletb_kbd_test_param_save *save = data;

	appletb_tb_def_mode = save->def_mode;
	appletb_tb_double_press_switch_time = save->double_press;
}

static void appletb_kbd_test_probe_clamps_invalid_def_mode(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {};
	struct appletb_kbd_test_param_save *save;
	struct hid_device *hdev;
	struct appletb_kbd *kbd;
	u8 cur_mode;
	int ret;

	save = kunit_kzalloc(test, sizeof(*save), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, save);
	save->def_mode = appletb_tb_def_mode;
	save->double_press = appletb_tb_double_press_switch_time;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							appletb_kbd_test_restore_params,
							save), 0);

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-defmode");
	init_completion(&ll_ctx.mode_done);
	appletb_kbd_test_ll = &ll_ctx;

	appletb_tb_def_mode = -1;
	KUNIT_EXPECT_EQ(test, appletb_kbd_default_mode(&hdev->dev),
			(u8)APPLETB_KBD_MODE_SPCL);
	KUNIT_EXPECT_EQ(test, appletb_tb_def_mode, APPLETB_KBD_MODE_SPCL);

	appletb_tb_def_mode = 5;
	appletb_tb_double_press_switch_time = 5000;
	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kbd = hid_get_drvdata(hdev);
	KUNIT_ASSERT_NOT_NULL(test, kbd);
	kbd->kbd_handle.private = kbd;
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, appletb_tb_def_mode, APPLETB_KBD_MODE_SPCL);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_SPCL);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_SPCL);

	/* Fn double-press must use the clamped default mode, not 5. */
	kbd->last_fn_press = jiffies;
	reinit_completion(&ll_ctx.mode_done);
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 1);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ll_ctx.mode_done,
						    msecs_to_jiffies(1000)),
			0UL);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, appletb_tb_def_mode, APPLETB_KBD_MODE_FN);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_FN);

	appletb_kbd_remove(hdev);
}

static void appletb_kbd_test_suspend_preserves_pending_mode(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {};
	struct appletb_kbd_test_param_save *save;
	struct hid_device *hdev;
	struct appletb_kbd *kbd;
	u8 cur_mode;
	int ret;

	save = kunit_kzalloc(test, sizeof(*save), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, save);
	save->def_mode = appletb_tb_def_mode;
	save->double_press = appletb_tb_double_press_switch_time;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							appletb_kbd_test_restore_params,
							save), 0);

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-pend-susp");
	init_completion(&ll_ctx.mode_done);
	appletb_kbd_test_ll = &ll_ctx;

	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kbd = hid_get_drvdata(hdev);
	KUNIT_ASSERT_NOT_NULL(test, kbd);
	kbd->kbd_handle.private = kbd;

	/* Hold Fn and wait for mode_work to switch to FN. */
	reinit_completion(&ll_ctx.mode_done);
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 1);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ll_ctx.mode_done,
						    msecs_to_jiffies(1000)),
			0UL);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_ASSERT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);

	/*
	 * Prevent mode_work from running so system sleep cancels a queued
	 * Fn-release transition while current_mode is still FN.
	 */
	disable_work(&kbd->mode_work);
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 0);

	ret = appletb_kbd_suspend(hdev, PMSG_SUSPEND);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = appletb_kbd_resume(hdev);
	enable_work(&kbd->mode_work);
	KUNIT_ASSERT_EQ(test, ret, 0);

	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_SPCL);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_SPCL);

	/* Same race for a queued Fn double-press transition (SPCL -> FN). */
	appletb_tb_double_press_switch_time = 5000;
	kbd->last_fn_press = jiffies;
	disable_work(&kbd->mode_work);
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 1);

	ret = appletb_kbd_suspend(hdev, PMSG_SUSPEND);
	KUNIT_EXPECT_EQ(test, ret, 0);
	ret = appletb_kbd_resume(hdev);
	enable_work(&kbd->mode_work);
	KUNIT_ASSERT_EQ(test, ret, 0);

	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_FN);

	appletb_kbd_remove(hdev);
}

struct appletb_kbd_test_bl_ctx {
	int last_brightness;
	struct completion restored;
};

static int appletb_kbd_test_bl_update_status(struct backlight_device *bd)
{
	struct appletb_kbd_test_bl_ctx *ctx = bl_get_data(bd);

	ctx->last_brightness = bd->props.brightness;
	if (bd->props.brightness == 2)
		complete(&ctx->restored);
	return 0;
}

static const struct backlight_ops appletb_kbd_test_bl_ops = {
	.update_status = appletb_kbd_test_bl_update_status,
};

static void appletb_kbd_test_bl_cleanup(void *data)
{
	backlight_device_unregister(data);
}

static void appletb_kbd_test_mode_store_while_runtime_suspended(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {};
	struct hid_device *hdev;
	struct appletb_kbd *kbd;
	ssize_t written;
	u8 cur_mode;
	int ret;

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-rpm");
	init_completion(&ll_ctx.mode_done);
	appletb_kbd_test_ll = &ll_ctx;

	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kbd = hid_get_drvdata(hdev);
	KUNIT_ASSERT_NOT_NULL(test, kbd);
	kbd->kbd_handle.private = kbd;

	/* Enter runtime suspend, then write sysfs mode (triggers synchronous resume). */
	ret = appletb_kbd_suspend(hdev, PMSG_AUTO_SUSPEND);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ll_ctx.runtime_suspended = true;
	ll_ctx.resume_called_from_power = false;
	ll_ctx.power_called_under_mode_mutex = false;

	written = mode_store(&hdev->dev, &dev_attr_mode, "1\n", 2);
	KUNIT_EXPECT_EQ(test, written, (ssize_t)2);
	KUNIT_EXPECT_TRUE(test, ll_ctx.resume_called_from_power);
	KUNIT_EXPECT_FALSE(test, ll_ctx.power_called_under_mode_mutex);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);
	KUNIT_EXPECT_EQ(test, ll_ctx.last_mode, (u32)APPLETB_KBD_MODE_FN);

	/* Verify system sleep disables and re-enables mode_work cleanly. */
	ret = appletb_kbd_suspend(hdev, PMSG_SUSPEND);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = appletb_kbd_resume(hdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_FN);

	reinit_completion(&ll_ctx.mode_done);
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_FN, 1);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&ll_ctx.mode_done,
						    msecs_to_jiffies(1000)),
			0UL);
	cur_mode = READ_ONCE(kbd->current_mode);
	KUNIT_EXPECT_EQ(test, cur_mode, (u8)APPLETB_KBD_MODE_SPCL);

	appletb_kbd_remove(hdev);
}

static void appletb_kbd_test_runtime_suspend_preserves_brightness_restore(struct kunit *test)
{
	struct appletb_kbd_test_ll_ctx ll_ctx = {};
	struct appletb_kbd_test_bl_ctx bl_ctx = {};
	struct backlight_properties bl_props = {
		.type = BACKLIGHT_RAW,
		.max_brightness = 2,
		.brightness = 2,
	};
	struct backlight_device *bl;
	struct hid_device *hdev;
	struct appletb_kbd *kbd;
	int ret;

	hdev = appletb_kbd_test_alloc_hdev(test, "appletb-kbd-bl-rpm");
	init_completion(&ll_ctx.mode_done);
	init_completion(&bl_ctx.restored);
	appletb_kbd_test_ll = &ll_ctx;

	bl = backlight_device_register("appletb_backlight", &hdev->dev,
				       &bl_ctx, &appletb_kbd_test_bl_ops,
				       &bl_props);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, bl);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							appletb_kbd_test_bl_cleanup,
							bl), 0);

	ret = appletb_kbd_probe(hdev, &appletb_kbd_hid_ids[0]);
	KUNIT_ASSERT_EQ(test, ret, 0);

	kbd = hid_get_drvdata(hdev);
	KUNIT_ASSERT_NOT_NULL(test, kbd);
	KUNIT_ASSERT_NOT_NULL(test, kbd->backlight_dev);
	kbd->kbd_handle.private = kbd;

	/* Simulate inactivity turning off the Touch Bar, then runtime suspend. */
	kbd->has_dimmed = true;
	kbd->has_turned_off = true;
	bl->props.brightness = 0;
	bl_ctx.last_brightness = 0;
	reinit_completion(&bl_ctx.restored);

	ret = appletb_kbd_suspend(hdev, PMSG_AUTO_SUSPEND);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* A key press while runtime-suspended must still restore brightness. */
	appletb_kbd_inp_event(&kbd->kbd_handle, EV_KEY, KEY_A, 1);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&bl_ctx.restored,
						    msecs_to_jiffies(1000)),
			0UL);
	KUNIT_EXPECT_EQ(test, bl_ctx.last_brightness, 2);

	ret = appletb_kbd_resume(hdev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	appletb_kbd_remove(hdev);
}

static struct kunit_case appletb_kbd_test_cases[] = {
	KUNIT_CASE(appletb_kbd_test_match_internal_device),
	KUNIT_CASE(appletb_kbd_test_probe_sets_drvdata_before_open),
	KUNIT_CASE(appletb_kbd_test_inp_event_no_sleep_in_atomic),
	KUNIT_CASE(appletb_kbd_test_probe_clamps_invalid_def_mode),
	KUNIT_CASE(appletb_kbd_test_suspend_preserves_pending_mode),
	KUNIT_CASE(appletb_kbd_test_mode_store_while_runtime_suspended),
	KUNIT_CASE(appletb_kbd_test_runtime_suspend_preserves_brightness_restore),
	{}
};

static struct kunit_suite appletb_kbd_test_suite = {
	.name = "hid-appletb-kbd",
	.test_cases = appletb_kbd_test_cases,
};

kunit_test_suite(appletb_kbd_test_suite);
#endif
