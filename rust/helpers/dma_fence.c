// SPDX-License-Identifier: GPL-2.0

#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>

__rust_helper void rust_helper_dma_fence_get(struct dma_fence *f)
{
	dma_fence_get(f);
}

__rust_helper void rust_helper_dma_fence_put(struct dma_fence *f)
{
	dma_fence_put(f);
}

__rust_helper bool rust_helper_dma_fence_begin_signalling(void)
{
	return dma_fence_begin_signalling();
}

__rust_helper void rust_helper_dma_fence_end_signalling(bool cookie)
{
	dma_fence_end_signalling(cookie);
}

__rust_helper bool rust_helper_dma_fence_is_signaled(struct dma_fence *f)
{
	return dma_fence_is_signaled(f);
}

__rust_helper bool rust_helper_dma_fence_test_signaled_flag(struct dma_fence *f)
{
	return dma_fence_test_signaled_flag(f);
}

__rust_helper void rust_helper_dma_fence_lock_irqsave(struct dma_fence *f, unsigned long *flags)
{
	dma_fence_lock_irqsave(f, *flags);
}

__rust_helper void rust_helper_dma_fence_unlock_irqrestore(struct dma_fence *f,
							   unsigned long *flags)
{
	dma_fence_unlock_irqrestore(f, *flags);
}

__rust_helper void rust_helper_dma_fence_set_error(struct dma_fence *f, int error)
{
	dma_fence_set_error(f, error);
}

__rust_helper struct dma_fence_chain *rust_helper_dma_fence_chain_alloc(void)
{
	return dma_fence_chain_alloc();
}

__rust_helper void rust_helper_dma_fence_chain_free(struct dma_fence_chain *chain)
{
	dma_fence_chain_free(chain);
}

__rust_helper struct dma_fence *
rust_helper_dma_fence_get_rcu_safe(struct dma_fence __rcu **fencep)
{
	return dma_fence_get_rcu_safe(fencep);
}

__rust_helper bool rust_helper_dma_fence_is_chain(struct dma_fence *fence)
{
	return dma_fence_is_chain(fence);
}

__rust_helper bool rust_helper_dma_fence_is_array(struct dma_fence *fence)
{
	return dma_fence_is_array(fence);
}

__rust_helper bool rust_helper_dma_fence_is_later(struct dma_fence *f1,
						  struct dma_fence *f2)
{
	return dma_fence_is_later(f1, f2);
}
