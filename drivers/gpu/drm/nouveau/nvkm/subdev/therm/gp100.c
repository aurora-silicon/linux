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

#include <linux/math64.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <core/option.h>
#include <subdev/gpio.h>
#include <subdev/gsp.h>
#include <subdev/pmu.h>
#include <subdev/timer.h>

#define GP100_PMU_FALCON_CPUCTL		0x10a100
#define GP100_PMU_FALCON_CPUCTL_HALTED	BIT(4)

#define GP100_FAN_PWM_DIV		0x10eb10
#define GP100_FAN_PWM_DUTY		0x10eb14
#define GP100_FAN_PWM_ACT_DIV		0x10eb20
#define GP100_FAN_PWM_ACT_DUTY		0x10eb24
#define GP100_FAN_PWM_MASK		0x00001fff
#define GP100_FAN_PWM_TRIGGER		BIT(31)

#define gp100_therm(p) container_of((p), struct gp100_therm, base)
struct gp100_therm {
	struct nvkm_therm base;
	bool hw_fan_ctrl;
	bool fan_degraded;
	bool pmu_fan_ctrl;
	bool fan_inverted;
	bool probe_done;
	bool need_reprobe;
	bool logged_fallback;
	spinlock_t fan_work_lock; /* serialises deferred PMU fan PWM updates */
	struct work_struct fan_work;
	u32 pending_divs;
	u32 pending_fxp16;
	u32 last_pmu_divs;
	u32 last_pmu_fxp16;
	bool pending_update;
};

static u32
gp100_fan_duty_to_fxp16(u32 divs, u32 duty, bool inverted)
{
	u32 clamped = min(duty, divs);
	u32 logical = inverted ? (divs - clamped) : clamped;

	if (!divs)
		return 0;

	return min_t(u32, (u32)div_u64((u64)logical * 0x10000ULL + divs / 2, divs),
		     0x10000U);
}

static void
gp100_fan_work_fn(struct work_struct *work)
{
	struct gp100_therm *gt = container_of(work, struct gp100_therm, fan_work);
	struct nvkm_therm *therm = &gt->base;
	struct nvkm_device *device = therm->subdev.device;
	unsigned long flags;
	u32 divs, fxp16;
	bool active;
	int ret;

	spin_lock_irqsave(&gt->fan_work_lock, flags);
	active = gt->pmu_fan_ctrl && gt->pending_update;
	divs = gt->pending_divs;
	fxp16 = gt->pending_fxp16;
	gt->pending_update = false;
	spin_unlock_irqrestore(&gt->fan_work_lock, flags);

	if (!active)
		return;
	if (divs == gt->last_pmu_divs && fxp16 == gt->last_pmu_fxp16)
		return;

	ret = nvkm_pmu_fan_pwm_set(device->pmu, divs, fxp16, gt->fan_inverted);
	if (ret) {
		spin_lock_irqsave(&gt->fan_work_lock, flags);
		gt->pmu_fan_ctrl = false;
		gt->hw_fan_ctrl = true;
		gt->fan_degraded = true;
		spin_unlock_irqrestore(&gt->fan_work_lock, flags);
		if (!gt->logged_fallback) {
			gt->logged_fallback = true;
			nvkm_warn(&therm->subdev,
				  "fan: PMU PWM update failed (%d); fan degraded\n",
				  ret);
		}
		return;
	}

	gt->last_pmu_divs = divs;
	gt->last_pmu_fxp16 = fxp16;
}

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

static void
gp100_fan_apply_default_policy(struct nvbios_therm_fan *bios)
{
	if (bios->policy.valid)
		return;

	bios->policy.valid = true;
	bios->policy.sampling_ms = 200;
	bios->policy.temp_min = 45;
	bios->policy.temp_mid = 83;
	bios->policy.temp_max = 95;
	bios->policy.pwm_min = clamp_t(u8, 30, bios->min_duty, bios->max_duty);
	bios->policy.pwm_mid = clamp_t(u8, 65, bios->policy.pwm_min,
				       bios->max_duty);
	bios->policy.pwm_max = clamp_t(u8, 100, bios->policy.pwm_mid,
				       bios->max_duty);
	bios->policy.hysteresis = 2;
	bios->linear_min_temp = bios->policy.temp_min;
	bios->linear_max_temp = bios->policy.temp_max;
}

static bool
gp100_fan_probe_pmu(struct gp100_therm *gt, u32 divs, u32 cur_duty,
		    bool inverted)
{
	struct nvkm_subdev *subdev = &gt->base.subdev;
	struct nvkm_device *device = subdev->device;
	u32 step = max_t(u32, 50, divs / 20);
	u32 pmu_test, test_fxp, cur_fxp;
	u32 act = 0xffffffff, restore_act = 0xffffffff;
	u32 st_rpm = 0, st_meas = 0, st_req = 0;
	bool moved = false, restored = false;
	int ret;

	if (inverted)
		pmu_test = cur_duty >= step ? cur_duty - step :
			   min(divs, cur_duty + step);
	else
		pmu_test = cur_duty + step <= divs ? cur_duty + step :
			   (cur_duty >= step ? cur_duty - step : 0);

	if (pmu_test == cur_duty)
		return false;

	test_fxp = gp100_fan_duty_to_fxp16(divs, pmu_test, inverted);
	cur_fxp = gp100_fan_duty_to_fxp16(divs, cur_duty, inverted);

	if (nvkm_pmu_fan_pwm_set(device->pmu, divs, test_fxp, inverted))
		return false;

	nvkm_msec(device, 500,
		act = nvkm_rd32(device, GP100_FAN_PWM_ACT_DUTY);
		if (act != 0xffffffff) {
			u32 d = act & GP100_FAN_PWM_MASK;
			u32 diff = d > pmu_test ? d - pmu_test : pmu_test - d;

			if (diff <= 2) {
				moved = true;
				break;
			}
		}
	);
	nvkm_pmu_fan_status(device->pmu, &st_rpm, &st_meas, &st_req);
	ret = nvkm_pmu_fan_pwm_set(device->pmu, divs, cur_fxp, inverted);
	if (!ret) {
		nvkm_msec(device, 500,
			restore_act = nvkm_rd32(device, GP100_FAN_PWM_ACT_DUTY);
			if (restore_act != 0xffffffff) {
				u32 d = restore_act & GP100_FAN_PWM_MASK;
				u32 diff = d > cur_duty ?
					   d - cur_duty : cur_duty - d;

				if (diff <= 2) {
					restored = true;
					break;
				}
			}
		);
	}

	if (!moved || ret || !restored) {
		nvkm_warn(subdev,
			  "fan: PMU PWM verify failed (moved=%u ret=%d restored=%u act=0x%08x target=0x%04x restore_act=0x%08x cur=0x%04x divs=0x%04x inv=%u status rpm=%u meas=0x%05x req=0x%05x)\n",
			  moved, ret, restored, act, pmu_test, restore_act,
			  cur_duty, divs, inverted, st_rpm, st_meas, st_req);
		return false;
	}

	nvkm_info(subdev,
		  "fan: PMU PWM verified (act=0x%04x target=0x%04x restore=0x%04x cur=0x%04x status rpm=%u meas=0x%05x req=0x%05x)\n",
		  act & GP100_FAN_PWM_MASK, pmu_test,
		  restore_act & GP100_FAN_PWM_MASK, cur_duty,
		  st_rpm, st_meas, st_req);
	gt->pmu_fan_ctrl = true;
	gt->fan_inverted = inverted;
	gt->hw_fan_ctrl = false;
	gt->fan_degraded = false;
	gt->last_pmu_divs = divs;
	gt->last_pmu_fxp16 = cur_fxp;
	return true;
}

static void
gp100_fan_probe_ownership(struct gp100_therm *gt)
{
	struct nvkm_therm *therm = &gt->base;
	struct nvkm_subdev *subdev = &therm->subdev;
	struct nvkm_device *device = subdev->device;
	const char *curve_src = "VBIOS";
	const char *reason;
	u32 cpuctl;

	gt->probe_done = true;
	gt->need_reprobe = false;
	gt->hw_fan_ctrl = true;

	if (!therm->fan || strcmp(therm->fan->type, "PWM") != 0)
		return;

	if (!therm->fan->bios.policy.valid) {
		gp100_fan_apply_default_policy(&therm->fan->bios);
		curve_src = "default";
	}

	cpuctl = nvkm_rd32(device, GP100_PMU_FALCON_CPUCTL);
	if (cpuctl == 0xffffffff) {
		reason = "GPU MMIO unavailable, using firmware curve";
	} else if (!(cpuctl & GP100_PMU_FALCON_CPUCTL_HALTED) &&
		   !nvkm_pmu_ls_ready(device->pmu)) {
		/*
		 * VBIOS PRE_OS firmware is actively running and owns the fan
		 * PWM controller; fall back cleanly to the firmware curve.
		 * When host-booted GP10x PMU LS RTOS is active, PRE_OS has
		 * been replaced without a PMU fan policy, so the else branch
		 * runs the safe PWM write-verify probe for the VBIOS curve.
		 */
		reason = "PMU/PREOS active, using firmware curve";
	} else {
		u32 div_reg = nvkm_rd32(device, GP100_FAN_PWM_DIV);
		u32 duty_reg = nvkm_rd32(device, GP100_FAN_PWM_DUTY);
		u32 divs = div_reg & GP100_FAN_PWM_MASK;
		u32 cur_duty = duty_reg & GP100_FAN_PWM_MASK;
		struct dcb_gpio_func func;
		bool inverted = false;
		u32 test_duty, rb;

		if (div_reg == 0xffffffff || duty_reg == 0xffffffff || !divs) {
			reason = "PWM controller unavailable, using firmware curve";
		} else {
			if (!nvkm_gpio_find(device->gpio, 0, DCB_GPIO_FAN,
					    0xff, &func))
				inverted = !!(func.log[0] & 1);

			/*
			 * Safe non-decreasing write-verify probe: step slightly
			 * toward higher fan speed, verify readback, and restore
			 * immediately so the fan is never slowed or stalled.
			 */
			if (inverted)
				test_duty = cur_duty >= 10 ? cur_duty - 10 :
					    min(divs, cur_duty + 10);
			else
				test_duty = cur_duty + 10 <= divs ?
					    cur_duty + 10 :
					    (cur_duty >= 10 ? cur_duty - 10 : 0);

			if (test_duty == cur_duty) {
				reason = "PWM range too narrow to probe, using firmware curve";
			} else {
				nvkm_wr32(device, GP100_FAN_PWM_DUTY,
					  test_duty | GP100_FAN_PWM_TRIGGER);
				rb = nvkm_rd32(device, GP100_FAN_PWM_DUTY);
				nvkm_wr32(device, GP100_FAN_PWM_DUTY,
					  cur_duty | GP100_FAN_PWM_TRIGGER);

				if (rb != 0xffffffff &&
				    (rb & GP100_FAN_PWM_MASK) == test_duty) {
					gt->hw_fan_ctrl = false;
					gt->fan_inverted = inverted;
					reason = "SW temperature-driven fan control active";
				} else if (nvkm_pmu_ls_ready(device->pmu)) {
					if (gp100_fan_probe_pmu(gt, divs,
								cur_duty,
								inverted)) {
						reason = "SW fan control active (PMU PWM)";
					} else {
						gt->fan_degraded = true;
						reason = "PMU LS PWM verify failed; fan frozen";
					}
				} else {
					gt->fan_degraded = true;
					reason = "PMU halted and PWM locked; fan frozen";
				}
			}
		}
	}

	if (gt->fan_degraded)
		nvkm_warn(subdev,
			  "fan: %s dual-slope curve %uC/%u%% -> %uC/%u%% -> %uC/%u%% (hyst=%uC, %u Hz, duty %u..%u%%); %s\n",
			  curve_src,
			  therm->fan->bios.policy.temp_min,
			  therm->fan->bios.policy.pwm_min,
			  therm->fan->bios.policy.temp_mid,
			  therm->fan->bios.policy.pwm_mid,
			  therm->fan->bios.policy.temp_max,
			  therm->fan->bios.policy.pwm_max,
			  therm->fan->bios.policy.hysteresis,
			  therm->fan->bios.pwm_freq,
			  therm->fan->bios.min_duty,
			  therm->fan->bios.max_duty,
			  reason);
	else
		nvkm_info(subdev,
			  "fan: %s dual-slope curve %uC/%u%% -> %uC/%u%% -> %uC/%u%% (hyst=%uC, %u Hz, duty %u..%u%%); %s\n",
			  curve_src,
			  therm->fan->bios.policy.temp_min,
			  therm->fan->bios.policy.pwm_min,
			  therm->fan->bios.policy.temp_mid,
			  therm->fan->bios.policy.pwm_mid,
			  therm->fan->bios.policy.temp_max,
			  therm->fan->bios.policy.pwm_max,
			  therm->fan->bios.policy.hysteresis,
			  therm->fan->bios.pwm_freq,
			  therm->fan->bios.min_duty,
			  therm->fan->bios.max_duty,
			  reason);
}

static bool
gp100_therm_fan_hw_controlled(struct nvkm_therm *therm)
{
	struct gp100_therm *gt = gp100_therm(therm);

	if (!gt->probe_done)
		gp100_fan_probe_ownership(gt);

	return gt->hw_fan_ctrl;
}

static bool
gp100_therm_fan_degraded(struct nvkm_therm *therm)
{
	struct gp100_therm *gt = gp100_therm(therm);

	if (!gt->probe_done)
		gp100_fan_probe_ownership(gt);

	return gt->fan_degraded;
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
	u32 div_reg = nvkm_rd32(device, GP100_FAN_PWM_ACT_DIV);
	u32 duty_reg = nvkm_rd32(device, GP100_FAN_PWM_ACT_DUTY);

	if (div_reg == 0xffffffff || duty_reg == 0xffffffff)
		return -ENODEV;

	*divs = div_reg & GP100_FAN_PWM_MASK;
	*duty = duty_reg & GP100_FAN_PWM_MASK;
	if (!*divs)
		return -ENODEV;

	return 0;
}

static int
gp100_fan_pwm_set(struct nvkm_therm *therm, int line, u32 divs, u32 duty)
{
	struct gp100_therm *gt = gp100_therm(therm);
	struct nvkm_device *device = therm->subdev.device;
	u32 rb;

	if (gt->hw_fan_ctrl)
		return -EACCES;

	if (!divs || divs > GP100_FAN_PWM_MASK || duty > GP100_FAN_PWM_MASK)
		return -EINVAL;

	if (gt->pmu_fan_ctrl) {
		unsigned long flags;
		u32 fxp16 = gp100_fan_duty_to_fxp16(divs, duty, gt->fan_inverted);

		spin_lock_irqsave(&gt->fan_work_lock, flags);
		if (gt->pmu_fan_ctrl) {
			gt->pending_divs = divs;
			gt->pending_fxp16 = fxp16;
			gt->pending_update = true;
			schedule_work(&gt->fan_work);
		}
		spin_unlock_irqrestore(&gt->fan_work_lock, flags);
		return 0;
	}

	nvkm_mask(device, GP100_FAN_PWM_DIV, GP100_FAN_PWM_MASK, divs);
	nvkm_wr32(device, GP100_FAN_PWM_DUTY, duty | GP100_FAN_PWM_TRIGGER);
	rb = nvkm_rd32(device, GP100_FAN_PWM_DUTY);
	if (rb == 0xffffffff || (rb & GP100_FAN_PWM_MASK) != duty) {
		gt->hw_fan_ctrl = true;
		if ((nvkm_rd32(device, GP100_PMU_FALCON_CPUCTL) &
		     GP100_PMU_FALCON_CPUCTL_HALTED) ||
		    nvkm_pmu_ls_ready(device->pmu))
			gt->fan_degraded = true;
		if (!gt->logged_fallback) {
			gt->logged_fallback = true;
			nvkm_warn(&therm->subdev,
				  "fan: PWM write rejected (wrote 0x%04x, read 0x%08x); falling back to firmware curve\n",
				  duty, rb);
		}
		return -EACCES;
	}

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
	struct gp100_therm *gt = gp100_therm(therm);
	struct nvkm_device *device = therm->subdev.device;

	if (!gt->probe_done || gt->need_reprobe) {
		gt->need_reprobe = false;
		gp100_fan_probe_ownership(gt);
	}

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

static void
gp100_therm_fini(struct nvkm_therm *therm)
{
	struct gp100_therm *gt = gp100_therm(therm);
	struct nvkm_timer *tmr = therm->subdev.device->timer;
	unsigned long flags;

	nvkm_timer_alarm(tmr, 0, &therm->alarm);
	if (therm->fan)
		nvkm_timer_alarm(tmr, 0, &therm->fan->alarm);

	spin_lock_irqsave(&gt->fan_work_lock, flags);
	gt->pmu_fan_ctrl = false;
	gt->hw_fan_ctrl = true;
	gt->pending_update = false;
	gt->need_reprobe = true;
	spin_unlock_irqrestore(&gt->fan_work_lock, flags);

	cancel_work_sync(&gt->fan_work);
}

static const struct nvkm_therm_func
gp100_therm_func = {
	.init = gp100_therm_init,
	.fini = gp100_therm_fini,
	.pwm_ctrl = gp100_fan_pwm_ctrl,
	.pwm_get = gp100_fan_pwm_get,
	.pwm_set = gp100_fan_pwm_set,
	.pwm_clock = gp100_fan_pwm_clock,
	.temp_get = gp100_temp_get,
	.fan_sense = gp100_therm_fan_sense,
	.fan_hw_controlled = gp100_therm_fan_hw_controlled,
	.fan_degraded = gp100_therm_fan_degraded,
	.program_alarms = nvkm_therm_program_alarms_polling,
};

static const struct nvkm_therm_func
gp102_therm_func = {
	.init = gp100_therm_init,
	.fini = gp100_therm_fini,
	.pwm_ctrl = gp100_fan_pwm_ctrl,
	.pwm_get = gp100_fan_pwm_get,
	.pwm_set = gp100_fan_pwm_set,
	.pwm_clock = gp100_fan_pwm_clock,
	.temp_get = gp100_temp_get,
	.fan_sense = gp100_therm_fan_sense,
	.fan_hw_controlled = gp100_therm_fan_hw_controlled,
	.fan_degraded = gp100_therm_fan_degraded,
	.program_alarms = nvkm_therm_program_alarms_polling,
	.clkgate_init = gf100_clkgate_init,
	.clkgate_enable = gp102_clkgate_enable,
	.clkgate_fini = gp102_clkgate_fini,
};

static int
gp100_therm_new_(const struct nvkm_therm_func *func, struct nvkm_device *device,
		 enum nvkm_subdev_type type, int inst,
		 struct nvkm_therm **ptherm)
{
	struct gp100_therm *gt;

	if (nvkm_gsp_rm(device->gsp))
		return -ENODEV;

	gt = kzalloc_obj(*gt);
	if (!gt)
		return -ENOMEM;

	gt->hw_fan_ctrl = true;
	spin_lock_init(&gt->fan_work_lock);
	INIT_WORK(&gt->fan_work, gp100_fan_work_fn);
	nvkm_therm_ctor(&gt->base, device, type, inst, func);
	*ptherm = &gt->base;
	return 0;
}

int
gp100_therm_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
		struct nvkm_therm **ptherm)
{
	return gp100_therm_new_(&gp100_therm_func, device, type, inst, ptherm);
}

int
gp102_therm_new(struct nvkm_device *device, enum nvkm_subdev_type type, int inst,
		struct nvkm_therm **ptherm)
{
	int ret;

	ret = gp100_therm_new_(&gp102_therm_func, device, type, inst, ptherm);
	if (ret)
		return ret;

	(*ptherm)->clkgating_enabled = nvkm_boolopt(device->cfgopt,
						    "NvPmEnableGating", true);
	return 0;
}
