// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2023 Eileen Yoon <eyn@gmx.com> */

#ifndef __ISP_CAM_H__
#define __ISP_CAM_H__

#include "isp-drv.h"

/* The firmware takes frame rates in units of 1/256 frame per second. */
#define ISP_FRAME_RATE_SCALE 256
/* The slowest rate auto exposure may fall to, in frames per second */
#define ISP_FRAME_RATE_MIN 15
/* The nominal capture rate, in frames per second */
#define ISP_FRAME_RATE_DEFAULT 30

/* Auto-exposure bias menu in 0.001 EV units (-2.0 .. +2.0 EV, 1/3 EV steps). */
#define ISP_AE_BIAS_NUM 13
#define ISP_AE_BIAS_DEFAULT 6
extern const s64 isp_ae_bias_qmenu[ISP_AE_BIAS_NUM];

/* Manual white balance color temperature range in Kelvin. */
#define ISP_WB_TEMP_MIN 2500
#define ISP_WB_TEMP_MAX 6500
#define ISP_WB_TEMP_DEFAULT 4500

int isp_add_call_sizes(struct apple_isp *isp);
int apple_isp_detect_camera(struct apple_isp *isp);
bool apple_isp_init_desk_view(struct apple_isp *isp);
/* The faster rate a size may stream at, frames per second; 0: none */
unsigned int apple_isp_fast_rate(struct apple_isp *isp, struct coord dim);
const char *apple_isp_sensor_name(struct apple_isp *isp);

int apple_isp_set_exposure_priority(struct apple_isp *isp, bool allow_variable);
int apple_isp_set_power_line(struct apple_isp *isp, s32 freq);
int apple_isp_set_sharpness(struct apple_isp *isp, u32 strength);
int apple_isp_set_ae_bias(struct apple_isp *isp, s32 menu_idx);
int apple_isp_set_wb(struct apple_isp *isp, bool auto_wb, u32 temp_k,
		     bool wb_locked);
int apple_isp_get_wb_temp(struct apple_isp *isp, u32 *temp_k);
int apple_isp_set_3a_lock(struct apple_isp *isp, u32 locks, bool auto_wb);

int apple_isp_start_camera(struct apple_isp *isp);
void apple_isp_stop_camera(struct apple_isp *isp);

int apple_isp_start_capture(struct apple_isp *isp);
int apple_isp_capture_admit(struct apple_isp *isp);
void apple_isp_capture_unadmit(struct apple_isp *isp);
void apple_isp_stop_capture(struct apple_isp *isp);

void apple_isp_wdt_init(struct apple_isp *isp);
void apple_isp_wdt_stop(struct apple_isp *isp);

#endif /* __ISP_CAM_H__ */
