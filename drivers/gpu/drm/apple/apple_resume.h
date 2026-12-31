/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 Ryan Murray */

#ifndef __APPLE_RESUME_H__
#define __APPLE_RESUME_H__

#include <linux/types.h>
#include <linux/wait.h>

struct drm_atomic_commit;
struct drm_device;

/* Userspace runs again before the outputs are back: nothing may commit yet. */
struct apple_drm_hold {
	bool held;
	/* A commit was refused: the console has to be set up after the hold. */
	bool refused;
	/* The outputs are back; the console is resumed at the end of the hold. */
	bool clients_suspended;
	/* The task that brings the outputs back: its commits pass. */
	struct task_struct *owner;
	/* Programs in a KMS ioctl or closing the device. */
	wait_queue_head_t wq;
};

u32 apple_drm_drop_stale_crtcs(struct drm_atomic_commit *state);
#if IS_ENABLED(CONFIG_KUNIT)
bool apple_drm_ioctl_uses_kms(unsigned int nr);
void apple_drm_hold_set(struct apple_drm_hold *hold, struct drm_device *drm, bool held);
void apple_drm_hold_wait_close(struct apple_drm_hold *hold);
int apple_drm_hold_check(struct apple_drm_hold *hold, struct drm_atomic_commit *state);
int apple_drm_resume_held(struct apple_drm_hold *hold, struct drm_device *drm);
#endif

#endif /* __APPLE_RESUME_H__ */
