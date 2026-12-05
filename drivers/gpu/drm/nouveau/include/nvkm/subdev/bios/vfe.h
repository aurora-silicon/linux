/* SPDX-License-Identifier: MIT */
#ifndef __NVBIOS_VFE_H__
#define __NVBIOS_VFE_H__

int nvbios_vfe_gpc_max_khz(struct nvkm_bios *bios, u32 uv, s32 temp_c,
			   u32 *gpc2_khz);

#endif
