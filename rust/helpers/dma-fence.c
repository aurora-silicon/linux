// SPDX-License-Identifier: GPL-2.0

/*
 * dma_fence_get(), dma_fence_put() and dma_fence_set_error() helpers are in
 * dma_fence.c; only the dma_fence_chain helpers live here.
 */

#include <linux/dma-fence-chain.h>

#ifdef CONFIG_DMA_SHARED_BUFFER

struct dma_fence_chain *rust_helper_dma_fence_chain_alloc(void)
{
	return dma_fence_chain_alloc();
}

void rust_helper_dma_fence_chain_free(struct dma_fence_chain *chain)
{
	dma_fence_chain_free(chain);
}

#endif
