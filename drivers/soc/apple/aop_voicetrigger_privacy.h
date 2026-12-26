/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _APPLE_AOP_VOICETRIGGER_PRIVACY_H
#define _APPLE_AOP_VOICETRIGGER_PRIVACY_H

struct device;

void *apple_aop_vt_privacy_init(struct device *dev,
				void (*revoke_cb)(void *data), void *cb_data);
void apple_aop_vt_privacy_shutdown(void *p);
void apple_aop_vt_privacy_exit(void *p);
int apple_aop_vt_privacy_acquire(void *p);
void apple_aop_vt_privacy_release(void *p);

#endif /* _APPLE_AOP_VOICETRIGGER_PRIVACY_H */
