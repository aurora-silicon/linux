/*
 * Copyright 2017 Rhys Kidd
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE COPYRIGHT HOLDER(S) OR AUTHOR(S) BE LIABLE FOR ANY CLAIM, DAMAGES OR
 * OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
 * ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR
 * OTHER DEALINGS IN THE SOFTWARE.
 *
 * Authors: Rhys Kidd
 */
#include "priv.h"

#include <subdev/gsp.h>

static int
gp100_temp_get(struct nvkm_therm *therm)
{
	struct nvkm_device *device = therm->subdev.device;
	struct nvkm_subdev *subdev = &therm->subdev;
	u32 tsensor = nvkm_rd32(device, 0x020460);
	u32 inttemp = (tsensor & 0x0001fff8);

	if (tsensor == 0xffffffff)
		return -ENODEV;

	/* device SHADOWed */
	if (tsensor & 0x40000000)
		nvkm_trace(subdev, "reading temperature from SHADOWed sensor\n");

	/* device valid */
	if (tsensor & 0x20000000)
		return (inttemp >> 8);
	else
		return -ENODEV;
}

static int
gp100_fan_pwm_ctrl(struct nvkm_therm *therm, int line, bool enable)
{
	return 0;
}

static int
gp100_fan_pwm_get(struct nvkm_therm *therm, int line, u32 *divs, u32 *duty)
{
	struct nvkm_device *device = therm->subdev.device;
	u32 div_reg = nvkm_rd32(device, 0x10eb20);
	u32 duty_reg = nvkm_rd32(device, 0x10eb24);

	if (div_reg == 0xffffffff || duty_reg == 0xffffffff)
		return -ENODEV;

	*divs = div_reg & 0x1fff;
	*duty = duty_reg & 0x1fff;
	if (!*divs)
		return -ENODEV;

	return 0;
}

static int
gp100_fan_pwm_set(struct nvkm_therm *therm, int line, u32 divs, u32 duty)
{
	struct nvkm_device *device = therm->subdev.device;

	if (!divs || divs > 0x1fff || duty > 0x1fff)
		return -EINVAL;

	nvkm_mask(device, 0x10eb10, 0x1fff, divs);
	nvkm_wr32(device, 0x10eb14, duty | 0x80000000);
	return 0;
}

static int
gp100_fan_pwm_clock(struct nvkm_therm *therm, int line)
{
	return therm->subdev.device->crystal * 1000;
}

static int
gp100_therm_fan_sense(struct nvkm_therm *therm)
{
	struct nvkm_device *device = therm->subdev.device;
	u32 ctrl = nvkm_rd32(device, 0x00e720);
	u32 tach;

	if (ctrl == 0xffffffff)
		return -ENODEV;

	/*
	 * On Pascal boards where PMGR 0x00e720 is Level-0 write-protected
	 * and left disabled by firmware, fall back to GPIO edge timing on
	 * DCB_GPIO_FAN_SENSE rather than hiding fan1_input.
	 */
	if (!(ctrl & 0x00000001))
		return -EOPNOTSUPP;

	tach = nvkm_rd32(device, 0x00e728);
	if (tach == 0xffffffff)
		return -ENODEV;

	return (tach & 0x0000ffff) * 60 / 2;
}

static void
gp100_therm_init(struct nvkm_therm *therm)
{
	struct nvkm_device *device = therm->subdev.device;

	if (!therm->fan || therm->fan->tach.func == DCB_GPIO_UNUSED)
		return;

	if (nvkm_rd32(device, 0x00e720) & 0x00000001)
		return;

	/* Enable hardware tachometer without disturbing PMU/VBIOS fan PWM. */
	nvkm_mask(device, 0x00e720, 0x00000003, 0x00000002);
	nvkm_mask(device, 0x00d79c, 0x000000ff, therm->fan->tach.line);
	nvkm_wr32(device, 0x00e724, device->crystal * 1000);
	nvkm_mask(device, 0x00e720, 0x00000001, 0x00000001);
	nvkm_mask(device, 0x00e720, 0x00000002, 0x00000000);
}

static const struct nvkm_therm_func
gp100_therm = {
	.init = gp100_therm_init,
	.pwm_ctrl = gp100_fan_pwm_ctrl,
	.pwm_get = gp100_fan_pwm_get,
	.pwm_set = gp100_fan_pwm_set,
	.pwm_clock = gp100_fan_pwm_clock,
	.temp_get = gp100_temp_get,
	.fan_sense = gp100_therm_fan_sense,
	.program_alarms = nvkm_therm_program_alarms_polling,
};

int
gp100_therm_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
		struct nvkm_therm **ptherm)
{
	if (nvkm_gsp_rm(device->gsp))
		return -ENODEV;

	return nvkm_therm_new_(&gp100_therm, device, type, inst, ptherm);
}
