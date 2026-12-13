/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright The Asahi Linux Contributors */

#ifndef APPLE_IOMFB_CLIENT_H
#define APPLE_IOMFB_CLIENT_H

struct apple_dcp;
struct apple_rtkit_shmem;
struct device;

int iomfb_client_shmem_setup(struct device *dev, struct apple_rtkit_shmem *bfr);
void iomfb_client_shmem_destroy(struct device *dev, struct apple_rtkit_shmem *bfr);
void iomfb_client_cancel_event(struct apple_dcp *dcp);

#endif
