/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_DMA_APPLE_ADMAC_H
#define _LINUX_DMA_APPLE_ADMAC_H

#include <linux/dmaengine.h>
#include <linux/kconfig.h>

#if IS_REACHABLE(CONFIG_APPLE_ADMAC)
void apple_admac_chan_lost(struct dma_chan *chan);
bool apple_admac_chan_park_begin(struct dma_chan *chan, void **stopped_tx);
void apple_admac_chan_park_end(struct dma_chan *chan, void *stopped_tx);
int apple_admac_chan_unpark_begin(struct dma_chan *chan);
void apple_admac_chan_unpark_end(struct dma_chan *chan);
void apple_admac_chan_unpark_abort(struct dma_chan *chan);
#else
static inline void apple_admac_chan_lost(struct dma_chan *chan)
{
}

static inline bool apple_admac_chan_park_begin(struct dma_chan *chan,
					       void **stopped_tx)
{
	if (stopped_tx)
		*stopped_tx = NULL;
	return false;
}

static inline void apple_admac_chan_park_end(struct dma_chan *chan,
					     void *stopped_tx)
{
}

static inline int apple_admac_chan_unpark_begin(struct dma_chan *chan)
{
	return 0;
}

static inline void apple_admac_chan_unpark_end(struct dma_chan *chan)
{
}

static inline void apple_admac_chan_unpark_abort(struct dma_chan *chan)
{
}
#endif

#endif /* _LINUX_DMA_APPLE_ADMAC_H */
