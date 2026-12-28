/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_CLPC_H
#define _LINUX_SOC_APPLE_CLPC_H

#include <linux/device.h>
#include <linux/errno.h>
#include <linux/platform_profile.h>
#include <linux/property.h>

struct apple_clpc_gpu;
struct apple_clpc_ane;

#if IS_REACHABLE(CONFIG_APPLE_CLPC)
int apple_clpc_smc_profile(const struct device_node *smc);
int apple_clpc_gpu_get(struct device *dev, struct apple_clpc_gpu **out);
bool apple_clpc_gpu_has_demand(const struct apple_clpc_gpu *gpu);
void apple_clpc_gpu_set_core_probe(struct apple_clpc_gpu *gpu,
				   bool (*powered)(void *data), void *data);
void apple_clpc_gpu_set_active(struct apple_clpc_gpu *gpu, bool active);
void apple_clpc_gpu_poke(struct apple_clpc_gpu *gpu, u64 count);
void apple_clpc_gpu_note_submissions(struct apple_clpc_gpu *gpu, u64 count);
void apple_clpc_gpu_set_busy(struct apple_clpc_gpu *gpu, unsigned int permille);
void apple_clpc_gpu_clear_busy(struct apple_clpc_gpu *gpu);
void apple_clpc_gpu_set_power_mw(struct apple_clpc_gpu *gpu, unsigned int power_mw);
unsigned int apple_clpc_gpu_power_cap(struct apple_clpc_gpu *gpu);
unsigned int apple_clpc_gpu_power_cap_level(struct apple_clpc_gpu *gpu,
					    unsigned int *max_level);
enum platform_profile_option apple_clpc_gpu_profile(const struct apple_clpc_gpu *gpu);
void apple_clpc_gpu_put(struct apple_clpc_gpu *gpu);
/* Optional, single-publisher input: success with NULL means no provider. */
int apple_clpc_ane_get(struct device *dev, struct apple_clpc_ane **out);
void apple_clpc_ane_set_active(struct apple_clpc_ane *ane, bool active);
void apple_clpc_ane_put(struct apple_clpc_ane *ane);
#else
static inline int apple_clpc_smc_profile(const struct device_node *smc)
{
	return -ENODEV;
}

static inline int apple_clpc_gpu_get(struct device *dev, struct apple_clpc_gpu **out)
{
	*out = NULL;
	return device_property_present(dev, "apple,clpc") ? -ENODEV : 0;
}

static inline bool apple_clpc_gpu_has_demand(const struct apple_clpc_gpu *gpu)
{
	return false;
}

static inline void apple_clpc_gpu_set_core_probe(struct apple_clpc_gpu *gpu,
						 bool (*powered)(void *data), void *data) {}
static inline void apple_clpc_gpu_set_active(struct apple_clpc_gpu *gpu, bool active) {}
static inline void apple_clpc_gpu_poke(struct apple_clpc_gpu *gpu, u64 count) {}
static inline void apple_clpc_gpu_note_submissions(struct apple_clpc_gpu *gpu, u64 count) {}
static inline void apple_clpc_gpu_set_busy(struct apple_clpc_gpu *gpu, unsigned int permille) {}
static inline void apple_clpc_gpu_clear_busy(struct apple_clpc_gpu *gpu) {}
static inline void apple_clpc_gpu_set_power_mw(struct apple_clpc_gpu *gpu,
					       unsigned int power_mw) {}

static inline unsigned int apple_clpc_gpu_power_cap(struct apple_clpc_gpu *gpu)
{
	return 0;
}

static inline unsigned int apple_clpc_gpu_power_cap_level(struct apple_clpc_gpu *gpu,
							  unsigned int *max_level)
{
	if (max_level)
		*max_level = 0;
	return 0;
}

static inline enum platform_profile_option
apple_clpc_gpu_profile(const struct apple_clpc_gpu *gpu)
{
	return PLATFORM_PROFILE_BALANCED;
}

static inline void apple_clpc_gpu_put(struct apple_clpc_gpu *gpu) {}

/* ANE remains usable when the optional floor provider is not reachable. */
static inline int apple_clpc_ane_get(struct device *dev, struct apple_clpc_ane **out)
{
	*out = NULL;
	return 0;
}

static inline void apple_clpc_ane_set_active(struct apple_clpc_ane *ane, bool active) {}

static inline void apple_clpc_ane_put(struct apple_clpc_ane *ane) {}
#endif
#endif
