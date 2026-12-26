/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef APPLE_IOMFB_PANEL_INPUT_V27_H
#define APPLE_IOMFB_PANEL_INPUT_V27_H

#include "dcp-internal.h"

/* The queue owns command transport and the backlight transaction identity. */
int iomfb_v27_push_cmd(struct apple_dcp *dcp, enum dcpep_method method,
		       u32 in_len, u32 out_len, void *data, dcp_callback_t cb, void *cookie);

/* The panel owns the pending and displayed input states. Hold iomfb.lock. */
bool dcp_panel_trc_blocks_replay(struct apple_dcp *dcp);
void dcp_panel_trc_sent(struct apple_dcp *dcp, const struct dcp_swap_submit_req_h17p *request);
void dcp_panel_trc_retire(struct apple_dcp *dcp, bool shown);
bool dcp_panel_trc_recover(struct apple_dcp *dcp, bool backlight);

#endif
