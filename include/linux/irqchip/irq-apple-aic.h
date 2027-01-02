/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _LINUX_IRQCHIP_IRQ_APPLE_AIC_H
#define _LINUX_IRQCHIP_IRQ_APPLE_AIC_H

#include <linux/types.h>

#ifdef CONFIG_APPLE_AIC
int aic_sleep_irq_level(int virq);
void aic_sleep_mask_all(void);
void aic_sleep_restore(void);
bool aic_sleep_lines_masked(void);
bool aic_sleep_restore_lines(void);
u32 aic_sleep_ack(void);
#else
static inline int aic_sleep_irq_level(int virq) { return -1; }
static inline void aic_sleep_mask_all(void) { }
static inline void aic_sleep_restore(void) { }
static inline bool aic_sleep_lines_masked(void) { return false; }
static inline bool aic_sleep_restore_lines(void) { return false; }
static inline u32 aic_sleep_ack(void) { return 0; }
#endif

#endif
