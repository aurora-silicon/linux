// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

struct device {
	int usage_count;
	bool pm_disabled;
	int pm_err;
};

struct drm_device {
	struct device *dev;
	bool unplugged;
};

struct xe_device {
	struct drm_device drm;
	bool wedged;
};

struct drm_minor {
	struct drm_device *dev;
};

struct drm_file {
	struct drm_minor *minor;
};

struct file {
	void *private_data;
};

static struct {
	int pm_get_calls;
	int pm_put_calls;
	int drm_ioctl_calls;
	int drm_compat_calls;
	bool unplug_on_pm_get;
} g;

static void reset_g(void)
{
	memset(&g, 0, sizeof(g));
}

static struct xe_device *to_xe_device(struct drm_device *dev)
{
	return (struct xe_device *)dev;
}

static bool drm_dev_is_unplugged(struct drm_device *dev)
{
	return dev->unplugged;
}

static bool xe_device_wedged(struct xe_device *xe)
{
	return xe->wedged;
}

static void trace_xe_pm_runtime_get_ioctl(struct xe_device *xe, void *ip)
{
	(void)xe;
	(void)ip;
}

static void *xe_pm_read_callback_task(struct xe_device *xe)
{
	(void)xe;
	return NULL;
}

#define current ((void *)1)
#define WARN_ON(x) (x)

static void xe_rpm_might_enter_cb(struct xe_device *xe)
{
	(void)xe;
}

static int pm_runtime_get_sync(struct device *dev)
{
	g.pm_get_calls++;
	dev->usage_count++;
	if (g.unplug_on_pm_get) {
		g.unplug_on_pm_get = false;
		dev->pm_disabled = true;
	}
	if (dev->pm_disabled)
		return -EACCES;
	return dev->pm_err;
}

static __attribute__((unused)) int pm_runtime_resume_and_get(struct device *dev)
{
	int ret = pm_runtime_get_sync(dev);

	if (ret < 0)
		dev->usage_count--;
	return ret;
}

int xe_pm_runtime_get_ioctl(struct xe_device *xe);

struct xe_pm_guard {
	struct xe_device *xe;
	int ret;
};

static void xe_pm_guard_cleanup(struct xe_pm_guard *guard)
{
	if (guard->ret >= 0) {
		g.pm_put_calls++;
		guard->xe->drm.dev->usage_count--;
	}
}

static struct xe_pm_guard xe_pm_guard_acquire(struct xe_device *xe)
{
	struct xe_pm_guard guard = { .xe = xe, .ret = 0 };

	if (g.unplug_on_pm_get)
		xe->drm.unplugged = true;
	guard.ret = xe_pm_runtime_get_ioctl(xe);
	return guard;
}

#define ACQUIRE(name, var) \
	struct xe_pm_guard var __attribute__((cleanup(xe_pm_guard_cleanup))) = \
		xe_pm_guard_acquire

#define ACQUIRE_ERR(name, varp) ((varp)->ret)

static long drm_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct drm_file *fp = file->private_data;

	(void)cmd;
	(void)arg;
	g.drm_ioctl_calls++;
	if (fp->minor->dev->unplugged)
		return -ENODEV;
	return 0;
}

static long drm_compat_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct drm_file *fp = file->private_data;

	(void)cmd;
	(void)arg;
	g.drm_compat_calls++;
	if (fp->minor->dev->unplugged)
		return -ENODEV;
	return 0;
}

#include "extracted.h"

static void test_one(bool compat)
{
	struct device dev = { 0 };
	struct xe_device xe = { .drm = { .dev = &dev } };
	struct drm_minor minor = { .dev = &xe.drm };
	struct drm_file fp = { .minor = &minor };
	struct file file = { .private_data = &fp };
	long (*fn)(struct file *, unsigned int, unsigned long) =
		compat ? xe_drm_compat_ioctl : xe_drm_ioctl;

	/* 1. Active device succeeds and balances runtime PM. */
	reset_g();
	assert(fn(&file, 0, 0) == 0);
	assert(g.pm_get_calls == 1 && g.pm_put_calls == 1);
	assert(dev.usage_count == 0);
	assert((compat ? g.drm_compat_calls : g.drm_ioctl_calls) == 1);

	/* 2. Already unplugged device returns -ENODEV without touching runtime PM. */
	reset_g();
	xe.drm.unplugged = true;
	dev.pm_disabled = true;
	assert(fn(&file, 0, 0) == -ENODEV);
	assert(g.pm_get_calls == 0 && g.pm_put_calls == 0);
	assert(dev.usage_count == 0);
	assert((compat ? g.drm_compat_calls : g.drm_ioctl_calls) == 0);

	/* 3. Unplugged + wedged still returns -ENODEV. */
	reset_g();
	xe.wedged = true;
	assert(fn(&file, 0, 0) == -ENODEV);
	assert(g.pm_get_calls == 0);

	/* 4. Wedged (still plugged) returns -ECANCELED. */
	reset_g();
	xe.drm.unplugged = false;
	dev.pm_disabled = false;
	assert(fn(&file, 0, 0) == -ECANCELED);
	assert(g.pm_get_calls == 0);
	xe.wedged = false;

	/* 5. Concurrent unplug race during runtime PM acquire returns -ENODEV, not -EACCES, with no ref leak. */
	reset_g();
	g.unplug_on_pm_get = true;
	assert(fn(&file, 0, 0) == -ENODEV);
	assert(g.pm_get_calls == 1 && g.pm_put_calls == 0);
	assert(dev.usage_count == 0);
	assert((compat ? g.drm_compat_calls : g.drm_ioctl_calls) == 0);

	/* 6. Non-unplug runtime PM error propagates error with no ref leak. */
	reset_g();
	xe.drm.unplugged = false;
	dev.pm_disabled = false;
	dev.pm_err = -EIO;
	assert(fn(&file, 0, 0) == -EIO);
	assert(g.pm_get_calls == 1 && g.pm_put_calls == 0);
	assert(dev.usage_count == 0);
}

int main(void)
{
	test_one(false);
	test_one(true);
	puts("xe-unplug-ioctl: pass");
	return 0;
}
