/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __LINUX_SOC_APPLE_PMGR_MISC_H
#define __LINUX_SOC_APPLE_PMGR_MISC_H

/*
 * Fabric control for bandwidth users the idle governor cannot see, called by
 * the display driver through apple_pmgr_fabric_get_ops(). @hold keeps the
 * fabric at its boot p-state until @release, even if it returns an error.
 */
struct apple_pmgr_fabric_ops {
	int (*hold)(void);
	void (*release)(void);
};

/*
 * For the provider's module init and exit. One provider at a time: -EBUSY if
 * there is one. Unregistering waits for the calls in flight; may sleep.
 */
int apple_pmgr_fabric_register_ops(const struct apple_pmgr_fabric_ops *ops);
void apple_pmgr_fabric_unregister_ops(const struct apple_pmgr_fabric_ops *ops);

/*
 * The provider's operations, or NULL if there is no provider. Unless NULL,
 * call apple_pmgr_fabric_put_ops() right after using them. May sleep.
 */
const struct apple_pmgr_fabric_ops *apple_pmgr_fabric_get_ops(void);
void apple_pmgr_fabric_put_ops(void);

#if IS_ENABLED(CONFIG_APPLE_PMGR_MISC)
void apple_pmgr_gpu_tracking_start(void);
void apple_pmgr_gpu_tracking_stop(void);
int apple_pmgr_gpu_busy_get(void);
void apple_pmgr_gpu_busy_put(void);
#else
static inline void apple_pmgr_gpu_tracking_start(void) { }
static inline void apple_pmgr_gpu_tracking_stop(void) { }
static inline int apple_pmgr_gpu_busy_get(void) { return 0; }
static inline void apple_pmgr_gpu_busy_put(void) { }
#endif

#endif
