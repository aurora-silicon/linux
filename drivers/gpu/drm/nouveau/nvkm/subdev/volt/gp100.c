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
		return -ENODEV;

	duty = nvkm_rd32(device, GP100_THERM_VID0_PWM_DUTY) &
	       GP100_THERM_VID_PWM_MASK;
	if (duty > period)
		return -EINVAL;

	uv = volt->psv.base_uv +
	     div_s64((s64)duty * volt->psv.scale_uv, period);
	if (uv <= 0 || uv > INT_MAX)
		return -EINVAL;

	return (int)uv;
}

static int
gp100_volt_calc_duty(const struct nvbios_volt_psv *psv, u32 period,
		     u32 min_uv, u32 max_uv, u32 req_uv, u32 *duty_out)
{
	u64 min_duty, max_duty, duty;
	s64 delta_min, delta_max, delta;
	u32 scale_uv;

	if (!period || psv->scale_uv <= 0 || !min_uv || !max_uv ||
	    min_uv > max_uv)
		return -EINVAL;

	scale_uv = (u32)psv->scale_uv;

	/*
	 * Bound duty to the exact integer sub-range of [0..period] whose
	 * encoded voltage base_uv + duty * scale_uv / period stays within
	 * [min_uv, max_uv]. Refuse the write if no representable duty fits.
	 */
	delta_max = (s64)max_uv - psv->base_uv;
	if (delta_max < 0)
		return -EINVAL;
	max_duty = min_t(u64, period,
			 div_u64((u64)delta_max * period, scale_uv));

	delta_min = (s64)min_uv - psv->base_uv;
	if (delta_min <= 0)
		min_duty = 0;
	else
		min_duty = DIV_ROUND_UP_ULL((u64)delta_min * period, scale_uv);

	if (min_duty > max_duty)
		return -EINVAL;

	req_uv = clamp(req_uv, min_uv, max_uv);
	delta = (s64)req_uv - psv->base_uv;
	if (delta <= 0)
		duty = min_duty;
	else
		duty = DIV_ROUND_UP_ULL((u64)delta * period, scale_uv);

	*duty_out = (u32)clamp(duty, min_duty, max_duty);
	return 0;
}

static int
gp100_volt_set(struct nvkm_volt *base, u32 uv)
{
	struct gp100_volt *volt = gp100_volt(base);
	struct nvkm_device *device = base->subdev.device;
	u32 period, duty;
	int ret;

	if (!volt->writable)
		return -EACCES;

	period = nvkm_rd32(device, GP100_THERM_VID0_PWM_PERIOD) &
		 GP100_THERM_VID_PWM_MASK;
	if (!period)
		period = volt->period;
	if (!period)
		return -ENODEV;

	ret = gp100_volt_calc_duty(&volt->psv, period, base->min_uv,
				   base->max_uv, uv, &duty);
	if (ret)
		return ret;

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

static bool
gp100_volt_bounds_init(const struct nvbios_volt_psv *psv, u32 period, u32 plm,
		       u32 *min_uv_out, u32 *max_uv_out)
{
	u32 min_uv, max_uv, duty;
	bool have_floor, have_ceil;

	min_uv = max(psv->min_uv, psv->vmin_uv);
	have_floor = min_uv > 0;

	if (psv->max_uv && psv->rel_max_uv) {
		max_uv = min(psv->max_uv, psv->rel_max_uv);
		have_ceil = true;
	} else {
		max_uv = psv->rel_max_uv ? psv->rel_max_uv : psv->max_uv;
		have_ceil = false;
	}

	if (min_uv && max_uv && min_uv > max_uv) {
		*min_uv_out = 0;
		*max_uv_out = 0;
		return false;
	}

	*min_uv_out = min_uv;
	*max_uv_out = max_uv;

	if (!(plm & GP100_THERM_VID_PLM_W_L0) || !period)
		return false;

	if (!have_floor || !have_ceil)
		return false;

	return !gp100_volt_calc_duty(psv, period, min_uv, max_uv, min_uv,
				     &duty);
}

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
		return -ENODEV;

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
	volt->writable = gp100_volt_bounds_init(&volt->psv, volt->period, plm,
						&min_uv, &max_uv);

	volt->base.min_uv = min_uv;
	volt->base.max_uv = max_uv;

	nvkm_debug(&volt->base.subdev,
		   "PSV PWM: period=%u base=%d scale=%d range=[%u..%u]uV boot=%uuV %s\n",
		   volt->period, psv.base_uv, psv.scale_uv,
		   volt->base.min_uv, volt->base.max_uv, psv.boot_uv,
		   volt->writable ? "rw" : "ro");

	return 0;
}
