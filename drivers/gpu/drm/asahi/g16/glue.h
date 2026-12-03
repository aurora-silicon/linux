/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _ASAHI_G16_GLUE_H
#define _ASAHI_G16_GLUE_H

#include <linux/spinlock_types.h>

struct asahi_g16_cooling;
struct device;

u32 asahi_g16_timebase_hz(void);
bool asahi_g16_cooling_has_pmp(const struct asahi_g16_cooling *cooling);
int asahi_g16_display_prepare(struct device *dev, const char *display_compat);
void asahi_g16_poll_lock_init(raw_spinlock_t *lock);
unsigned long asahi_g16_poll_lock(raw_spinlock_t *lock);
void asahi_g16_poll_unlock(raw_spinlock_t *lock, unsigned long flags);

#endif /* _ASAHI_G16_GLUE_H */
