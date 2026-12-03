// SPDX-License-Identifier: MIT
/*
 * Copyright (c) 2026 Aurora Silicon
 *
 * Pascal (GP10x) PWM voltage control via THERM_VID0_PWM (0x020340/0x020344),
 * parameterized strictly from the card's VBIOS Voltage Rail/Device Table 1.0
 * (PSV) and VFE 3.0 reliability limits.
 */
#include "priv.h"

#include <linux/delay.h>
#include <linux/math64.h>

#include <subdev/bios.h>
#include <subdev/bios/volt.h>

#define GP100_THERM_VID0_PWM_PERIOD	0x020340
#define GP100_THERM_VID0_PWM_DUTY	0x020344
#define GP100_THERM_VID_PWM_TRIGGER	BIT(31)
#define GP100_THERM_VID_PWM_MASK	0x7fffffff
#define GP100_THERM_VID0_PLM		0x020384
#define GP100_THERM_VID_PLM_W_L0	BIT(4)

/* Conservative absolute ceiling if a VBIOS lacks VFE reliability bounds. */
#define GP100_VOLT_FALLBACK_MAX_UV	1068750
#define GP100_VOLT_XTAL4X_HZ		108000000

#define gp100_volt(p) container_of((p), struct gp100_volt, base)
struct gp100_volt {
	struct nvkm_volt base;
	struct nvbios_volt_psv psv;
	u32 period;
	bool writable;
};

static int
gp100_volt_get(struct nvkm_volt *base)
{
	struct gp100_volt *volt = gp100_volt(base);
	struct nvkm_device *device = base->subdev.device;
	u32 period, duty;
	s64 uv;

	period = nvkm_rd32(device, GP100_THERM_VID0_PWM_PERIOD) &
		 GP100_THERM_VID_PWM_MASK;
	if (!period)
		period = volt->period;
	if (!period)
		return -ENODEV;

	duty = nvkm_rd32(device, GP100_THERM_VID0_PWM_DUTY) &
	       GP100_THERM_VID_PWM_MASK;

	uv = volt->psv.base_uv +
	     div_s64((s64)duty * volt->psv.scale_uv, period);
	if (uv < 0)
		return -EINVAL;

	return (int)uv;
}

static int
gp100_volt_set(struct nvkm_volt *base, u32 uv)
{
	struct gp100_volt *volt = gp100_volt(base);
	struct nvkm_device *device = base->subdev.device;
	u32 period, duty;
	s64 delta;

	if (!volt->writable)
		return -EACCES;

	uv = clamp(uv, base->min_uv, base->max_uv);

	period = nvkm_rd32(device, GP100_THERM_VID0_PWM_PERIOD) &
		 GP100_THERM_VID_PWM_MASK;
	if (!period)
		period = volt->period;
	if (!period)
		return -ENODEV;

	delta = (s64)uv - volt->psv.base_uv;
	if (delta < 0)
		duty = 0;
	else
		duty = DIV_ROUND_UP_ULL((u64)delta * period,
					(u32)volt->psv.scale_uv);

	duty = min(duty, period);

	nvkm_wr32(device, GP100_THERM_VID0_PWM_DUTY,
		  GP100_THERM_VID_PWM_TRIGGER | duty);
	(void)nvkm_rd32(device, GP100_THERM_VID0_PWM_DUTY);

	if (volt->psv.settle_us)
		udelay(min_t(u32, volt->psv.settle_us, 2000));

	return 0;
}

static int
gp100_volt_set_id(struct nvkm_volt *base, u8 id, int condition)
{
	/*
	 * Pascal P-state 3.0 (v0x50) uses VFE 3.0 curves rather than legacy
	 * VMAP voltage IDs. Returning -ENODEV prevents nvkm_volt_set_id()
	 * from falling back to the legacy id * 10 mV heuristic.
	 */
	return -ENODEV;
}

static const struct nvkm_volt_func
gp100_volt_func = {
	.volt_get = gp100_volt_get,
	.volt_set = gp100_volt_set,
	.set_id = gp100_volt_set_id,
};

int
gp100_volt_new(struct nvkm_device *device, enum nvkm_subdev_type type,
	       int inst, struct nvkm_volt **pvolt)
{
	struct nvbios_volt_psv psv;
	struct gp100_volt *volt;
	u32 period, plm, max_uv, min_uv;
	int ret;

	if (!device->bios)
		return -ENODEV;

	ret = nvbios_volt_psv_parse(device->bios, &psv);
	if (ret)
		return 0;

	volt = kzalloc_obj(*volt);
	if (!volt)
		return -ENOMEM;

	nvkm_volt_ctor(&gp100_volt_func, device, type, inst, &volt->base);
	*pvolt = &volt->base;
	volt->psv = psv;

	period = nvkm_rd32(device, GP100_THERM_VID0_PWM_PERIOD) &
		 GP100_THERM_VID_PWM_MASK;
	if (!period && psv.freq_hz)
		period = GP100_VOLT_XTAL4X_HZ / psv.freq_hz;
	volt->period = period;

	plm = nvkm_rd32(device, GP100_THERM_VID0_PLM);
	volt->writable = !!(plm & GP100_THERM_VID_PLM_W_L0);

	min_uv = max(psv.min_uv, psv.vmin_uv);
	if (min_uv < 600000)
		min_uv = 600000;

	max_uv = psv.rel_max_uv ? min(psv.max_uv, psv.rel_max_uv)
				: min_t(u32, psv.max_uv,
					GP100_VOLT_FALLBACK_MAX_UV);
	if (max_uv < min_uv)
		max_uv = min_uv;

	volt->base.min_uv = min_uv;
	volt->base.max_uv = max_uv;

	nvkm_debug(&volt->base.subdev,
		   "PSV PWM: period=%u base=%d scale=%d range=[%u..%u]uV boot=%uuV %s\n",
		   volt->period, psv.base_uv, psv.scale_uv,
		   volt->base.min_uv, volt->base.max_uv, psv.boot_uv,
		   volt->writable ? "rw" : "ro");

	return 0;
}
