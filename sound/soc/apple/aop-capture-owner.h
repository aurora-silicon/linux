/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Capture privacy ownership attribute for the Apple AOP microphone PCMs.
 *
 * A capture PCM whose microphone is gated on the display indicator (see
 * aop-capture-indicator.c) carries a read-only capture_privacy_indicator
 * attribute reading "kernel", so a desktop can tell that this device never
 * delivers a sample without the kernel's indicator on the panel. See
 * Documentation/ABI/testing/sysfs-capture-privacy-indicator.
 *
 * Each module that includes this header gets its own copy.
 */
#ifndef _SOUND_SOC_APPLE_AOP_CAPTURE_OWNER_H
#define _SOUND_SOC_APPLE_AOP_CAPTURE_OWNER_H

#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/soc/apple/capture-privacy.h>
#include <linux/soc/apple/display.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <sound/pcm.h>

static DEFINE_MUTEX(aop_capture_owner_lock);

/*
 * capture_active follows the microphone's admission: 1 from the moment the
 * display admitted it until the firmware confirmed it stopped, so a desktop
 * can show its own indicator on the displays the kernel does not draw on,
 * also for a client that bypasses the sound server.
 */
struct aop_capture_activity {
	struct device *mic;
	const char *prop;
	struct device *pcm;
	bool active;
	/* Admitted while the internal panel was off: the desktop's to show. */
	bool desktop;
};

#define AOP_CAPTURE_ACTIVITY_SLOTS 2
static struct aop_capture_activity aop_capture_activity[AOP_CAPTURE_ACTIVITY_SLOTS];

/*
 * "kernel" when the driver can indicate capture on the internal panel.
 * The boot-time bypass and a capture admitted while the panel is off
 * leave the indication to userspace.
 */
static ssize_t capture_privacy_indicator_show(struct device *dev,
					      struct device_attribute *attr, char *buf)
{
	bool desktop = false;
	unsigned int i;

	if (apple_capture_privacy_bypassed())
		return sysfs_emit(buf, "none\n");

	scoped_guard(mutex, &aop_capture_owner_lock)
		for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++)
			if (aop_capture_activity[i].pcm == dev)
				desktop = aop_capture_activity[i].active &&
					  aop_capture_activity[i].desktop;
	return sysfs_emit(buf, desktop ? "none\n" : "kernel\n");
}
static DEVICE_ATTR_RO(capture_privacy_indicator);

static ssize_t capture_active_show(struct device *dev, struct device_attribute *attr,
				   char *buf)
{
	bool active = false;
	unsigned int i;

	scoped_guard(mutex, &aop_capture_owner_lock)
		for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++)
			if (aop_capture_activity[i].pcm == dev)
				active = aop_capture_activity[i].active;
	return sysfs_emit(buf, "%d\n", active);
}
static DEVICE_ATTR_RO(capture_active);

static void aop_capture_activity_drop(void *data)
{
	struct aop_capture_activity *slot = data;

	guard(mutex)(&aop_capture_owner_lock);
	*slot = (struct aop_capture_activity){};
}

/* Record an admission or a release and wake pollers of what changed. */
static void aop_capture_activity_set(struct device *mic, const char *prop, bool active,
				     bool desktop)
{
	bool active_changed = false, owner_changed = false;
	struct device *pcm = NULL;
	unsigned int i;

	scoped_guard(mutex, &aop_capture_owner_lock) {
		for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++) {
			struct aop_capture_activity *slot = &aop_capture_activity[i];

			if (slot->mic != mic || strcmp(slot->prop, prop))
				continue;
			active_changed = slot->active != active;
			owner_changed = (slot->active && slot->desktop) != (active && desktop);
			slot->active = active;
			slot->desktop = desktop;
			if (active_changed || owner_changed)
				pcm = get_device(slot->pcm);
			break;
		}
	}
	if (!pcm)
		return;
	if (owner_changed)
		sysfs_notify(&pcm->kobj, NULL, "capture_privacy_indicator");
	if (active_changed)
		sysfs_notify(&pcm->kobj, NULL, "capture_active");
	put_device(pcm);
}

/*
 * apple_dcp_capture_gate_of() for a microphone that may carry the attributes.
 * The drivers hold 0 (admitted, held until stopped); 1 holds nothing.
 */
static int aop_capture_gate(struct device *mic, const char *prop,
			    enum apple_dcp_capture_kind kind, bool on)
{
	int ret;

	if (apple_capture_privacy_bypassed()) {
		if (on)
			pr_warn_once("Apple microphone capture with the kernel privacy indicator bypassed\n");
		/* The boot flag is fixed, so neither start nor stop takes a DCP slot. */
		aop_capture_activity_set(mic, prop, on, false);
		return 0;
	}

	ret = apple_dcp_capture_gate_of(mic, prop, kind, on);
	if (on && ret == APPLE_DCP_CAPTURE_PANEL_OFF) {
		aop_capture_activity_set(mic, prop, true, true);
		return 0;
	}
	if (!ret)
		aop_capture_activity_set(mic, prop, on, false);
	return ret;
}

static struct attribute *aop_capture_owner_attrs[] = {
	&dev_attr_capture_privacy_indicator.attr,
	&dev_attr_capture_active.attr,
	NULL
};

static const struct attribute_group aop_capture_owner_group = {
	.attrs = aop_capture_owner_attrs,
};

/*
 * The PCM core gives every PCM device one static group list. Owned capture
 * PCMs share a copy of that list with our group appended, built from the
 * first one; every later PCM must carry the same core list.
 */
#define AOP_CAPTURE_OWNER_CORE_GROUPS 3
static const struct attribute_group *aop_capture_owner_groups[AOP_CAPTURE_OWNER_CORE_GROUPS + 2];

static int aop_capture_owner_groups_for(const struct attribute_group *const *core)
{
	unsigned int n;

	for (n = 0; core && core[n]; n++) {
		if (n == AOP_CAPTURE_OWNER_CORE_GROUPS)
			return -E2BIG;
		if (aop_capture_owner_groups[n] && aop_capture_owner_groups[n] != core[n])
			return -EINVAL;
	}
	if (aop_capture_owner_groups[n] && aop_capture_owner_groups[n] != &aop_capture_owner_group)
		return -EINVAL;
	for (n = 0; core && core[n]; n++)
		aop_capture_owner_groups[n] = core[n];
	aop_capture_owner_groups[n] = &aop_capture_owner_group;
	return 0;
}

/*
 * Before the card is registered: give @pcm's capture device the attribute if
 * the microphone node @dev wires its gate through @prop to a display that
 * shows the indicator. Returns 0 when there is nothing to advertise.
 */
static int aop_capture_pcm_mark_owner(struct device *dev, struct snd_pcm *pcm,
				      const char *prop)
{
	struct aop_capture_activity *slot;
	struct device *kdev;
	int ret;

	if (!dev || !pcm || !apple_dcp_capture_owned_of(dev->of_node, prop))
		return 0;
	kdev = pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev;
	if (!kdev)
		return 0;
	if (device_is_registered(kdev))
		return -EBUSY;

	guard(mutex)(&aop_capture_owner_lock);
	if (kdev->groups == aop_capture_owner_groups)
		return 0;
	for (slot = aop_capture_activity; slot->mic; slot++)
		if (slot == &aop_capture_activity[AOP_CAPTURE_ACTIVITY_SLOTS - 1])
			return -ENOSPC;
	ret = aop_capture_owner_groups_for(kdev->groups);
	if (ret)
		return ret;
	/* Cleared when the microphone device unbinds. */
	ret = devm_add_action(dev, aop_capture_activity_drop, slot);
	if (ret)
		return ret;
	*slot = (struct aop_capture_activity){ .mic = dev, .prop = prop, .pcm = kdev };
	kdev->groups = aop_capture_owner_groups;
	return 0;
}

#endif /* _SOUND_SOC_APPLE_AOP_CAPTURE_OWNER_H */
