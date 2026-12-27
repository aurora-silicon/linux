/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2022 Eileen Yoon <eyn@gmx.com> */

#ifndef __ANE_TM_H__
#define __ANE_TM_H__

#include "ane.h"

void ane_tm_enable(struct ane_device *ane, bool rec);
u32 ane_tm_status(struct ane_device *ane);
u32 ane_ps_act(struct ane_device *ane);
u32 ane_ps_act_probe(struct ane_device *ane);
bool ane_tm_islands_on(struct ane_device *ane, u32 *act);
int ane_tm_enqueue(struct ane_device *ane, struct ane_request *req,
		   int slot);
int ane_tm_execute(struct ane_device *ane, struct ane_request *req);
int ane_tm_kick(struct ane_device *ane, struct ane_request *req,
		struct ane_request *match, int slot, u32 *ev);
int ane_tm_submit_fail(struct ane_device *ane, struct ane_request *req,
		       int err, u32 finished);
int ane_tm_wait_pipe(struct ane_device *ane, struct ane_request *req,
		     u32 *ev, u32 need, int slot, bool final);
int ane_tm_recover(struct ane_device *ane);
#define ANE_PS_ALL_ON		  ((1U << (4 * 6)) - 1)
u32 ane_tm_ps_act(struct ane_device *ane);

/* Last raw TM tick captured by ane_tm_collect_events (diagnostic). */
extern u32 ane_last_tmst;

#endif /* __ANE_TM_H__ */
