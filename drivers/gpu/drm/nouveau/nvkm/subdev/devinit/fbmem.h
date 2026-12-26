/*
 * Copyright (C) 2010 Francisco Jerez.
 * All Rights Reserved.
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial
 * portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER(S) AND/OR ITS SUPPLIERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 */
#include <subdev/fb/regsnv04.h>

#define NV04_PFB_DEBUG_0					0x00100080
#	define NV04_PFB_DEBUG_0_PAGE_MODE			0x00000001
#	define NV04_PFB_DEBUG_0_REFRESH_OFF			0x00000010
#	define NV04_PFB_DEBUG_0_REFRESH_COUNTX64		0x00003f00
#	define NV04_PFB_DEBUG_0_REFRESH_SLOW_CLK		0x00004000
#	define NV04_PFB_DEBUG_0_SAFE_MODE			0x00008000
#	define NV04_PFB_DEBUG_0_ALOM_ENABLE			0x00010000
#	define NV04_PFB_DEBUG_0_CASOE				0x00100000
#	define NV04_PFB_DEBUG_0_CKE_INVERT			0x10000000
#	define NV04_PFB_DEBUG_0_REFINC				0x20000000
#	define NV04_PFB_DEBUG_0_SAVE_POWER_OFF			0x40000000
#define NV04_PFB_CFG0						0x00100200
#	define NV04_PFB_CFG0_SCRAMBLE				0x20000000
#define NV04_PFB_CFG1						0x00100204
#define NV04_PFB_SCRAMBLE(i)                         (0x00100400 + 4 * (i))

#define NV10_PFB_REFCTRL					0x00100210
#	define NV10_PFB_REFCTRL_VALID_1				(1 << 31)

struct nvkm_fbmem {
	struct io_mapping *iomap;
	void __iomem *iomem_np;
};

static inline struct nvkm_fbmem *
fbmem_init(struct nvkm_device *dev)
{
	struct nvkm_fbmem *fb;
	resource_size_t base = dev->func->resource_addr(dev, NVKM_BAR1_FB);
	resource_size_t size = dev->func->resource_size(dev, NVKM_BAR1_FB);

	fb = kzalloc_obj(*fb);
	if (!fb)
		return NULL;

	if (nvkm_device_bar_nonposted(dev, NVKM_BAR1_FB)) {
		fb->iomem_np = ioremap_np(base, size);
		if (!fb->iomem_np) {
			kfree(fb);
			return NULL;
		}
		return fb;
	}

	fb->iomap = io_mapping_create_wc(base, size);
	if (!fb->iomap) {
		kfree(fb);
		return NULL;
	}
	return fb;
}

static inline void
fbmem_fini(struct nvkm_fbmem *fb)
{
	if (!fb)
		return;
	if (fb->iomem_np)
		iounmap(fb->iomem_np);
	else
		io_mapping_free(fb->iomap);
	kfree(fb);
}

static inline u32
fbmem_peek(struct nvkm_fbmem *fb, u32 off)
{
	if (fb->iomem_np)
		return ioread32(fb->iomem_np + off);

	{
		u8 __iomem *p = io_mapping_map_atomic_wc(fb->iomap, off & PAGE_MASK);
		u32 val = ioread32(p + (off & ~PAGE_MASK));

		io_mapping_unmap_atomic(p);
		return val;
	}
}

static inline void
fbmem_poke(struct nvkm_fbmem *fb, u32 off, u32 val)
{
	if (fb->iomem_np) {
		iowrite32(val, fb->iomem_np + off);
		/* Ensure BAR1 write reaches VRAM before any readback. */
		wmb();
		return;
	}

	{
		u8 __iomem *p = io_mapping_map_atomic_wc(fb->iomap, off & PAGE_MASK);

		iowrite32(val, p + (off & ~PAGE_MASK));
		/* Ensure BAR1 write reaches VRAM before any readback. */
		wmb();
		io_mapping_unmap_atomic(p);
	}
}

static inline bool
fbmem_readback(struct nvkm_fbmem *fb, u32 off, u32 val)
{
	fbmem_poke(fb, off, val);
	return val == fbmem_peek(fb, off);
}
