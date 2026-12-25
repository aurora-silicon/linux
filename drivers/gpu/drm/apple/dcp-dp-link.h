/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2026 BL3IP */
#ifndef __APPLE_DCP_DP_LINK_H__
#define __APPLE_DCP_DP_LINK_H__

#include <linux/types.h>

struct apple_connector;
struct apple_dcp;
struct dentry;
struct seq_file;

/* Reads @len bytes of the sink's DPCD through the DCP, also while it is lit. */
int dcp_dpcd_read(struct apple_dcp *dcp, u32 addr, void *buf, size_t len);
int dcp_dpcd_reply(const void *body, size_t received, u32 addr, void *buf, size_t len);
int dcp_dp_link_report(struct seq_file *m, struct apple_dcp *dcp);
void dcp_dp_link_debugfs_init(struct apple_connector *connector, struct dentry *root);

#endif /* __APPLE_DCP_DP_LINK_H__ */
