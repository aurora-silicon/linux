// SPDX-License-Identifier: MIT
/*
 * GP102-GP108 NVDEC as an ACR light-secure falcon.
 *
 * NVIDIA does not ship the NVDEC application ucode for these chips in
 * linux-firmware. When the user has installed it (nvidia/<chip>/nvdec/
 * {image,desc,sig}.bin, e.g. with aurora-platform's nvidia-fw-extract),
 * register it with the ACR so it is placed in WPR and SEC2 can boot it.
 * Without those files the engine stays the bare falcon it is today.
 */
#include "priv.h"

#include <core/firmware.h>
#include <subdev/acr.h>

#include <nvif/class.h>

#include <nvfw/acr.h>

/*
 * The NVDEC bootloader reads its parameters from the last 0x500 bytes of the
 * signed image itself rather than an external driver-built descriptor. Leave
 * bld_write/bld_patch NULL so gp102_acr_wpr_layout() points bl_data_off at the
 * tail of the image inside the verified WPR payload.
 */
#define GP102_NVDEC_BLD_SIZE 0x500

static const struct nvkm_acr_lsf_func
gp102_nvdec_acr = {
	.flags = NVKM_ACR_LSF_LOAD_CODE_AT_0 | NVKM_ACR_LSF_DMACTL_REQ_CTX,
	.bld_size = GP102_NVDEC_BLD_SIZE,
};

static int
gp102_nvdec_init(struct nvkm_nvdec *nvdec)
{
	struct nvkm_subdev *subdev = &nvdec->engine.subdev;
	struct nvkm_falcon *falcon = &nvdec->falcon;
	int ret;

	ret = nvkm_acr_bootstrap_falcons(subdev->device, BIT_ULL(NVKM_ACR_LSF_NVDEC));
	if (ret) {
		nvkm_error(subdev, "NVDEC LS boot failed: %d\n", ret);
		return ret;
	}

	/*
	 * The ACR loads the bootloader but leaves the falcon halted. Start it
	 * and let it take context switches and methods from the host; its DMA
	 * waits until a channel provides a context (LSF_DMACTL_REQ_CTX).
	 */
	nvkm_falcon_wr32(falcon, 0x014, 0xffffffff);
	nvkm_falcon_start(falcon);
	nvkm_falcon_mask(falcon, 0x048, 0x00000003, 0x00000003);
	nvkm_debug(subdev, "NVDEC LS booted\n");
	return 0;
}

static const struct nvkm_nvdec_func
gp102_nvdec = {
	.flcn = &gm107_nvdec_flcn,
	.init = gp102_nvdec_init,
	.sclass = {
		{ -1, -1, NVC2B0_VIDEO_DECODER },
		{}
	},
};

static bool
gp102_nvdec_has_companion_fw(struct nvkm_subdev *subdev)
{
	static const struct {
		const char *name;
		int ver;
	} req[] = {
		{ "acr/bl", 1 },
		{ "acr/ucode_load", 1 },
		{ "sec2/sig", 2 },
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(req); i++) {
		const struct firmware *fw;
		int ret;

		ret = nvkm_firmware_get(subdev, req[i].name, req[i].ver, &fw);
		if (ret)
			return false;
		nvkm_firmware_put(fw);
	}

	return true;
}

static int
gp102_nvdec_load(struct nvkm_nvdec *nvdec, int ver,
		 const struct nvkm_nvdec_fwif *fwif)
{
	/*
	 * Fail closed unless the matching user-extracted ACR v1 and SEC2 v2
	 * firmware are also present; linux-firmware's sec2/sig-1.bin rejects
	 * GP10x NVDEC in the ACR dependency map.
	 */
	if (!gp102_nvdec_has_companion_fw(&nvdec->engine.subdev))
		return -ENOENT;

	return nvkm_acr_lsfw_load_sig_image_desc_v1(&nvdec->engine.subdev,
						    &nvdec->falcon,
						    NVKM_ACR_LSF_NVDEC, "nvdec/",
						    ver, fwif->acr);
}

static const struct nvkm_nvdec_fwif
gp102_nvdec_fwif[] = {
	{  0, gp102_nvdec_load, &gp102_nvdec, &gp102_nvdec_acr },
	{ -1, gm107_nvdec_nofw, &gm107_nvdec },
	{}
};

int
gp102_nvdec_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
		struct nvkm_nvdec **pnvdec)
{
	return nvkm_nvdec_new_(gp102_nvdec_fwif, device, type, inst, 0, pnvdec);
}
