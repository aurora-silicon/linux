/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __ANE_H16_ACCEL_H__
#define __ANE_H16_ACCEL_H__

#include <linux/string.h>

#include "ane_h16_program.h"

struct device;

static inline bool ane_h16_log_is_failure(const char *item)
{
	return strstr(item, "failed") || strstr(item, "FAILED") ||
	       strstr(item, "refused") || strstr(item, "refusal") ||
	       strstr(item, "rejected") ||
	       strstr(item, "quarantine") || strstr(item, "timeout") ||
	       strstr(item, "no register table") ||
	       strstr(item, "no process pool") ||
	       strstr(item, "differs") ||
	       strstr(item, "lost across sleep") ||
	       strstr(item, "EXECUTE ") ||
	       strstr(item, "fwlog");
}

/* Register the ABI 3 node over a session whose transport is armed and started. */
int ane_h16_accel_register(struct device *dev, struct ane_h16_session *session);
/* Idempotently stop wake work and unplug the DRM accel node before teardown. */
void ane_h16_accel_unplug(struct ane_h16_session *session);

#endif /* __ANE_H16_ACCEL_H__ */
