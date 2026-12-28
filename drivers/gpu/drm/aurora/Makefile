# SPDX-License-Identifier: GPL-2.0-only

obj-$(CONFIG_DRM_AURORA) += drm_aurora.o
drm_aurora-y := aurora_core.o trace.o cooling.o
drm_aurora-y += shim.o shim_clpc.o shim_fence.o shim_mem.o shim_of.o shim_pm.o shim_work.o
CFLAGS_trace.o := -I$(src)
