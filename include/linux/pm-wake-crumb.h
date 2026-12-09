/* SPDX-License-Identifier: GPL-2.0 */
/* DEBUG (linux#5215): breadcrumbs for the early system-resume window. Not for merge. */
#ifndef _LINUX_PM_WAKE_CRUMB_H
#define _LINUX_PM_WAKE_CRUMB_H

#include <linux/compiler.h>
#include <linux/types.h>

#ifdef CONFIG_SUSPEND
extern void (*pm_debug_wake_crumb)(u8 step);
/* Set from after syscore_resume() until arch_suspend_enable_irqs() has returned. */
extern bool pm_debug_wake_irq_window;
/* Called before each suspend's device suspend, in process context. */
extern void (*pm_debug_wake_irq_prepare)(void);

static inline void pm_wake_crumb(u8 step)
{
	void (*f)(u8) = READ_ONCE(pm_debug_wake_crumb);

	if (f)
		f(step);
}
#else
static inline void pm_wake_crumb(u8 step) {}
#endif

#ifdef CONFIG_PM_SLEEP
void syscore_debug_list(void);
#else
static inline void syscore_debug_list(void) {}
#endif

#endif
