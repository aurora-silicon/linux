/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DRM_AURORA_SLEEP_H
#define DRM_AURORA_SLEEP_H

#include <linux/types.h>

struct aurora_clpc_ctx;
struct device;

typedef ssize_t (*aurora_stage_a_show_fn)(void *ctx, char *buf, size_t cap);
typedef int (*aurora_stage_a_store_fn)(void *ctx, const char *buf, size_t len);

void aurora_shim_work_flush(void *work_ctx);
void aurora_shim_work_enable(void *work_ctx);
void aurora_shim_clpc_quiesce(struct aurora_clpc_ctx *ctx);
void aurora_shim_stage_a_sysfs_unregister(struct device *dev);
int aurora_shim_memory_sysfs_register(struct device *dev, void *ctx,
				      aurora_stage_a_show_fn show);
int aurora_shim_stats_sysfs_register(struct device *dev, void *ctx,
				     aurora_stage_a_show_fn show);
int aurora_shim_stage_a_sysfs_register(struct device *dev, void *ctx,
				       aurora_stage_a_show_fn show,
				       aurora_stage_a_store_fn store);
struct dma_resv;
bool aurora_shim_dma_resv_trylock(struct dma_resv *resv);

#endif /* DRM_AURORA_SLEEP_H */
