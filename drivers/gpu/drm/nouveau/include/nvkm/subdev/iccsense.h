/* SPDX-License-Identifier: MIT */
#ifndef __NVKM_ICCSENSE_H__
#define __NVKM_ICCSENSE_H__

#include <core/subdev.h>

struct nvkm_iccsense {
	struct nvkm_subdev subdev;
	bool data_valid;
	bool hw_i2c_locked;
	struct list_head sensors;
	struct list_head rails;

	u32 power_w_max;
	u32 power_w_crit;
	u32 est_ref_gpc_khz;
	u32 est_ref_mclk_khz;
	u32 est_ref_volt_uv;
};

int gf100_iccsense_new(struct nvkm_device *, enum nvkm_subdev_type, int, struct nvkm_iccsense **);
int nvkm_iccsense_read_all(struct nvkm_iccsense *iccsense);
int nvkm_iccsense_estimate_uw(struct nvkm_iccsense *iccsense);
#endif
