/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_DMA_APPLE_ADMAC_H
#define _LINUX_DMA_APPLE_ADMAC_H

#include <linux/dmaengine.h>

void apple_admac_chan_lost(struct dma_chan *chan);

#endif /* _LINUX_DMA_APPLE_ADMAC_H */
