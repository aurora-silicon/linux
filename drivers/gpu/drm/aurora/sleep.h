/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef DRM_AURORA_SLEEP_H
#define DRM_AURORA_SLEEP_H

#include <linux/types.h>

struct aurora_clpc_ctx;
struct device;

void aurora_shim_clpc_quiesce(struct aurora_clpc_ctx *ctx);

#endif /* DRM_AURORA_SLEEP_H */
