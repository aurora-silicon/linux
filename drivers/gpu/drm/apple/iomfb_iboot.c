// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * DCP_FIRMWARE_IBOOT: the T8152 DCPs, driven through their firmware's
 * iBoot interface alone.
 *
 * The bootloader leaves a successful display's RTKit session running, or
 * quiesces it after a failed setup, and leaves an unused DCPEXT's firmware
 * loaded and waiting for an RTKit wake (apple,rtkit-wake). This adopts or
 * wakes that session, stops the AFK endpoints the bootloader left running
 * and starts the iBoot (disp0-service or dispext-service), DPAV and DPTX
 * port endpoints, connects the DPTX port and asserts HPD unless the firmware
 * still has the bootloader's sink, then registers a DRM device whose flips
 * are iBoot SET_SURFACE calls (iboot_drm.c), in the order the bootloader
 * brings the display up.
 */

#include <kunit/static_stub.h>
#include <linux/aperture.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/gpio/consumer.h>
#include <linux/iommu.h>
#include <linux/libnvdimm.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/soc/apple/chosen.h>
#include <linux/soc/apple/dart.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/suspend.h>
#include <linux/vmalloc.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_probe_helper.h>

#include "afk.h"
#include "av.h"
#include "cec.h"
#include "dcp.h"
#include "dcp-hdcp-drv.h"
#include "dcp-internal.h"
#include "ibootep.h"
#include "iomfb_iboot.h"
#include "iomfb_internal.h"
#include "parser.h"
#include "t8152_display.h"

/* RTKit's oslog system endpoint */
#define DCP_IBOOT_RTKIT_EP_OSLOG	8
/* The coprocessor's CPU control (bit 4: run) and status registers */
#define DCP_IBOOT_CPU_CONTROL		0x44
#define DCP_IBOOT_CPU_CONTROL_RUN	BIT(4)
#define DCP_IBOOT_CPU_STATUS		0x48

static void dcp_iboot_rtk_crashed(void *cookie, const void *crashlog, size_t size)
{
	struct apple_dcp *dcp = cookie;

	WRITE_ONCE(dcp->crashed, true);
	dev_err(dcp->dev, "DCP firmware crashed\n");
}

static void dcp_iboot_rtk_recv(void *cookie, u8 endpoint, u64 message)
{
	struct apple_dcp *dcp = cookie;
	struct apple_dcp_afkep *ep = NULL;

	if (READ_ONCE(dcp->quiescing))
		return;
	switch (endpoint) {
	case DISP0_ENDPOINT:
		ep = READ_ONCE(dcp->ibootep);
		break;
	case DPTX_CONTROLLER_ENDPOINT:
		ep = READ_ONCE(dcp->dptx_controller_ep);
		break;
	case DPTX_ENDPOINT:
		ep = READ_ONCE(dcp->dptxep);
		break;
	case DPAVSERV_ENDPOINT:
		/* Pairs with publication before afk_start() in iboot_hdr_start(). */
		ep = smp_load_acquire(&dcp->dcpavservep);
		break;
	case AV_ENDPOINT:
		/* Pairs with smp_store_release() in avep_init(). */
		ep = smp_load_acquire(&dcp->avep);
		break;
	default:
		ep = dcp_hdcp_route(dcp, endpoint);
		break;
	}
	if (IS_ERR_OR_NULL(ep)) {
		dev_dbg(dcp->dev, "message %#llx for idle endpoint %#x\n",
			message, endpoint);
		return;
	}
	afk_receive_message(ep, message);
}

/*
 * Buffers the firmware placed in its own DART mappings, or new ones, as for
 * every DCP; and a woken DCPEXT's oslog ring.
 */
static int dcp_iboot_rtk_shmem_setup(void *cookie, u8 endpoint,
				     struct apple_rtkit_shmem *bfr)
{
	struct apple_dcp *dcp = cookie;

	/*
	 * A woken DCPEXT offers the oslog ring in its own firmware segment, at
	 * an address only the firmware's retained DART tables map. Linux never
	 * reads that ring and only acknowledges its write counters: take it as
	 * the firmware's, without a CPU mapping. The request needs no reply;
	 * the bootloader sends none either.
	 */
	if (bfr->iova && endpoint == DCP_IBOOT_RTKIT_EP_OSLOG) {
		struct iommu_domain *domain = iommu_get_domain_for_dev(dcp->dev);

		if (domain && !iommu_iova_to_phys(domain, bfr->iova)) {
			bfr->is_mapped = true;
			return 0;
		}
	}
	return dcp_rtk_shmem_setup(cookie, bfr);
}

static void dcp_iboot_rtk_shmem_destroy(void *cookie, struct apple_rtkit_shmem *bfr)
{
	/* The firmware's oslog ring, taken without a mapping */
	if (bfr->is_mapped && !bfr->buffer)
		return;
	dcp_rtk_shmem_destroy(cookie, bfr);
}

static bool dcp_iboot_rtk_syslog_debug(void *cookie, const char *context,
				       const char *message)
{
	/* Surface logging through fbcon would itself submit another surface. */
	return strstr(message, "setSurfaceRequest") ||
	       strstr(message, "swap_submit_dcp") ||
	       strstr(message, "validateRequest: inSize");
}

static const struct apple_rtkit_ops dcp_iboot_rtkit_ops = {
	.crashed = dcp_iboot_rtk_crashed,
	.recv_message = dcp_iboot_rtk_recv,
	.shmem_setup_ep = dcp_iboot_rtk_shmem_setup,
	.shmem_destroy = dcp_iboot_rtk_shmem_destroy,
	.syslog_is_debug = dcp_iboot_rtk_syslog_debug,
};

/*
 * Nothing scans out the bootloader's framebuffers while the main DCP stays
 * off: drop the simpledrm devices on them, outputs that would show nothing.
 * This detaches a simpledrm that is bound already, as the built-in one is
 * long before this probe; one loaded later would bind again.
 */
static void dcp_iboot_drop_boot_fbs(void)
{
	struct device_node *chosen __free(device_node) = of_find_node_by_path("/chosen");

	for_each_child_of_node_scoped(chosen, np) {
		struct resource res;

		if (!of_device_is_compatible(np, "simple-framebuffer") ||
		    of_address_to_resource(np, 0, &res))
			continue;
		aperture_remove_conflicting_devices(res.start, resource_size(&res),
						    dcp_iboot_driver_name());
	}
}

static bool dcp_iboot_handoff_quiesced(struct dcp_iboot *ib)
{
	struct device_node *chosen __free(device_node) = of_find_node_by_path("/chosen");
	const char *version;
	u32 running;

	if (ib->disp.hdmi || !chosen)
		return false;
	if (!of_property_read_u32(chosen, "apple,dcp-rtkit-running", &running))
		return running == 0;
	/*
	 * This older J873 loader predates the state property. Its failed
	 * display setup quiesces DCP and keeps iBoot's placeholder framebuffer;
	 * a successful setup hands over ON. Restrict this fallback to the
	 * verified loader build, rather than guessing for other handoffs.
	 */
	if (aurora_chosen_read_string_pair(chosen, "aurora,aura-stage2-version",
					   "asahi,m1n1-stage2-version", &version) ||
	    strcmp(version, "v0.1.0-259-ga30a589a"))
		return false;
	for_each_child_of_node_scoped(chosen, np) {
		u32 width, height;

		if (of_device_is_compatible(np, "simple-framebuffer") &&
		    !of_property_read_u32(np, "width", &width) &&
		    !of_property_read_u32(np, "height", &height))
			return width == 640 && height == 1136;
	}
	return false;
}

/* The unused DCPEXT firmware is loaded and powered by iBoot. */
static int dcp_iboot_check_wake(struct apple_dcp *dcp)
{
	struct platform_device *pdev = to_platform_device(dcp->dev);
	struct resource *res;
	void __iomem *psd, *coproc;

	psd = dcp->iboot ? dcp->iboot->coproc_psd : NULL;
	if (!psd) {
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc-psd");
		if (!res)
			return -EINVAL;
		psd = devm_ioremap(dcp->dev, res->start, resource_size(res));
		if (!psd)
			return -ENOMEM;
		if (dcp->iboot)
			dcp->iboot->coproc_psd = psd;
	}
	/* A read from the coprocessor while gated hangs the machine. */
	if (readl(psd + 0x80) & 7)
		return -ENODEV;
	coproc = dcp->iboot ? dcp->iboot->coproc : NULL;
	if (!coproc) {
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc");
		if (!res)
			return -EINVAL;
		coproc = devm_ioremap(dcp->dev, res->start, resource_size(res));
		if (!coproc)
			return -ENOMEM;
		if (dcp->iboot)
			dcp->iboot->coproc = coproc;
	}
	dev_info(dcp->dev, "firmware handoff: CPU control %#x status %#x\n",
		 readl(coproc + DCP_IBOOT_CPU_CONTROL),
		 readl(coproc + DCP_IBOOT_CPU_STATUS));
	return (readl(coproc + DCP_IBOOT_CPU_CONTROL) &
		DCP_IBOOT_CPU_CONTROL_RUN) ? 0 : -ENODEV;
}

/*
 * Wake only a quiesced session: IOP INIT on a running DCP can panic it. A
 * running one is taken as it runs, without the HELLO/EPMAP handshake;
 * its AFK endpoints are then registered as they start (hw.afk_adopt_endpoints).
 */
static int dcp_iboot_boot(struct dcp_iboot *ib)
{
	struct apple_dcp *dcp = ib->dcp;
	bool wake = of_property_read_bool(dcp->dev->of_node, "apple,rtkit-wake");
	struct apple_rtkit *rtk;
	int ret;

	if ((!ib->disp.hdmi && wake) || ib->untouched ||
	    dcp_iboot_handoff_quiesced(ib)) {
		if (wake) {
			ret = dcp_iboot_check_wake(dcp);
			if (ret)
				return ret;
		}
		rtk = apple_rtkit_init(dcp->dev, dcp, NULL, 0, &dcp_iboot_rtkit_ops);
		if (IS_ERR(rtk))
			return PTR_ERR(rtk);
		dcp->rtk = rtk;
		ret = apple_rtkit_wake(rtk);
		dev_info(dcp->dev, "quiesced DCP wake: %d\n", ret);
		return ret;
	}
	rtk = apple_rtkit_init_adopted(dcp->dev, dcp, NULL, 0, &dcp_iboot_rtkit_ops);
	if (IS_ERR(rtk))
		return PTR_ERR(rtk);
	dcp->rtk = rtk;
	return apple_rtkit_adopt_running(rtk);
}

/*
 * The display pipe scans out through dart-disp0, the DCP fetches through
 * dart-dcp. Both are locked with their own live root, so each needs its own
 * device and domain: one domain spanning both would publish dart-dcp's root
 * into dart-disp0 and drop the scanout mappings the bootloader left there
 * (the pipe then faults, IOMFB axi_rd_err). Scanout buffers are allocated on
 * the DCP device and mapped into the scanout domain at the same address.
 */
static int dcp_iboot_scanout_init(struct dcp_iboot *ib)
{
	struct device *dev = ib->dcp->dev;
	struct device_node *np __free(device_node) =
		of_get_child_by_name(dev->of_node, "scanout");
	int ret;

	if (!np)
		return -ENODEV;
	ib->scanout = of_platform_device_create(np, NULL, dev);
	if (!ib->scanout)
		ib->scanout = of_find_device_by_node(np);
	if (!ib->scanout)
		return -ENODEV;
	ret = dma_set_mask_and_coherent(&ib->scanout->dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;
	ret = of_dma_configure(&ib->scanout->dev, np, true);
	if (ret)
		return ret;
	ib->scanout_dom = iommu_get_domain_for_dev(&ib->scanout->dev);
	return ib->scanout_dom ? 0 : -ENODEV;
}

/* Firmware-visible memory: never freed, the firmware may still use it. */
static int dcp_iboot_dma_alloc(struct dcp_iboot *ib, struct dcp_iboot_dma *dma,
			       size_t size)
{
	dma->size = PAGE_ALIGN(size);
	dma->cpu = dma_alloc_coherent(ib->dcp->dev, dma->size, &dma->iova,
				      GFP_KERNEL);
	if (!dma->cpu) {
		dma->size = 0;
		return -ENOMEM;
	}
	return 0;
}

void *dcp_iboot_vmap_wc(struct sg_table *sgt)
{
	unsigned int n = 0, count = 0;
	struct sg_page_iter iter;
	struct page **pages;
	void *vaddr;

	for_each_sgtable_page(sgt, &iter, 0)
		count++;
	if (!count)
		return NULL;
	pages = kvmalloc_array(count, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return NULL;
	for_each_sgtable_page(sgt, &iter, 0)
		pages[n++] = sg_page_iter_page(&iter);
	vaddr = vmap(pages, count, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	kvfree(pages);
	return vaddr;
}

/*
 * The display pipe's DART is locked and comes with the firmware's own
 * mappings. An address chosen from the coprocessor's DART (or a prior
 * mapping) can collide with one of them, and mapping over it corrupts what
 * the pipe fetches every frame (the picture flickers). Start at @hint inside
 * the scanout domain's aperture and step down until an unmapped range is
 * found.
 */
static dma_addr_t dcp_iboot_scan_find_free_dva(struct dcp_iboot *ib,
					       dma_addr_t hint, size_t size,
					       bool log_collision)
{
	const size_t step = SZ_16K;
	dma_addr_t lo, hi, max_dva, dva;
	bool wrapped;

	if (!ib || !ib->scanout_dom || !size)
		return 0;

	size = ALIGN(size, step);
	if (!size)
		return 0;

	lo = ib->scanout_dom->geometry.aperture_start;
	hi = ib->scanout_dom->geometry.aperture_end;
	if (!hi)
		hi = ~(dma_addr_t)0;

	lo = max_t(dma_addr_t, ALIGN(lo, step), step);
	if (hi < lo || hi - lo < size - 1)
		return 0;
	max_dva = ALIGN_DOWN(hi - (size - 1), step);
	if (max_dva < lo)
		return 0;

	dva = ALIGN_DOWN(hint, step);
	if (dva < lo || dva > max_dva)
		dva = max_dva;
	wrapped = (dva == max_dva);

	for (int tries = 0; tries < 64; tries++) {
		size_t off;

		for (off = 0; off < size; off += step)
			if (iommu_iova_to_phys(ib->scanout_dom, dva + off))
				break;
		if (off == size)
			return dva;
		if (log_collision)
			dev_info(ib->dcp->dev,
				 "scanout DART: %pad+%#zx is in use, moving down\n",
				 &dva, off);
		else
			dev_dbg(ib->dcp->dev,
				"scanout DART: %pad+%#zx is in use, moving down\n",
				&dva, off);
		if (dva - lo >= size) {
			dva -= size;
		} else if (!wrapped) {
			dva = max_dva;
			wrapped = true;
		} else {
			break;
		}
	}
	return 0;
}

static dma_addr_t dcp_iboot_scan_free_dva(struct dcp_iboot *ib, dma_addr_t dva,
					  size_t size)
{
	return dcp_iboot_scan_find_free_dva(ib, dva, size, true);
}

bool dcp_iboot_sgt_pages_ok(const struct sg_table *sgt, size_t size)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	struct scatterlist *sg;
	size_t total = 0;
	unsigned int i;

	if (!sgt || !sgt->sgl || !sgt->orig_nents || !size ||
	    !IS_ALIGNED(size, step))
		return false;

	for_each_sgtable_sg(sgt, sg, i) {
		if (!sg_page(sg) || !sg->length)
			return false;
		if (!IS_ALIGNED(sg_phys(sg), step) ||
		    !IS_ALIGNED(sg->length, step))
			return false;
		if (check_add_overflow(total, (size_t)sg->length, &total))
			return false;
	}
	return total == size;
}

int dcp_iboot_scan_map_sgt(struct dcp_iboot *ib, struct sg_table *sgt,
			   size_t size, dma_addr_t hint, dma_addr_t *dva_out)
{
	ssize_t mapped;
	dma_addr_t dva;

	if (!ib || !ib->scanout_dom || !dva_out ||
	    size > (size_t)SSIZE_MAX ||
	    !dcp_iboot_sgt_pages_ok(sgt, size))
		return -EINVAL;

	dva = dcp_iboot_scan_find_free_dva(ib, hint, size, false);
	if (!dva)
		return -ENOSPC;

	/*
	 * Read-only and cacheable, matching the bootloader's scanout entries:
	 * the display pipe faults on entries with the DART's no-cache bit
	 * (IOMFB axi_rd_err).
	 */
	mapped = iommu_map_sgtable(ib->scanout_dom, dva, sgt,
				   IOMMU_READ | IOMMU_CACHE);
	if (mapped != (ssize_t)size) {
		if (mapped > 0)
			iommu_unmap(ib->scanout_dom, dva, mapped);
		return mapped < 0 ? (int)mapped : -ENOMEM;
	}
	*dva_out = dva;
	return 0;
}

void dcp_iboot_scan_unmap(struct dcp_iboot *ib, dma_addr_t dva, size_t size)
{
	if (!ib || !ib->scanout_dom || !dva || !size)
		return;
	iommu_unmap(ib->scanout_dom, dva, size);
}

/* Release a scanout buffer that has not yet been handed to firmware. */
static void dcp_iboot_scan_free(struct dcp_iboot *ib, int i)
{
	struct dcp_iboot_dma *fb = &ib->scan[i];

	if (ib->scan_dva[i]) {
		iommu_unmap(ib->scanout_dom, ib->scan_dva[i], fb->size);
		ib->scan_dva[i] = 0;
	}
	if (ib->scan_wc[i]) {
		vunmap(ib->scan_wc[i]);
		ib->scan_wc[i] = NULL;
	}
	if (fb->cpu) {
		dma_free_coherent(ib->dcp->dev, fb->size, fb->cpu, fb->iova);
		fb->cpu = NULL;
		fb->iova = 0;
		fb->size = 0;
	}
}

/* One scanout buffer: allocated, cleared, mapped for the CPU and the pipe. */
static int dcp_iboot_scan_alloc(struct dcp_iboot *ib, int i, size_t size)
{
	struct dcp_iboot_dma *fb = &ib->scan[i];
	struct sg_table sgt;
	ssize_t mapped;
	dma_addr_t dva;
	int ret;

	ret = dcp_iboot_dma_alloc(ib, fb, size);
	if (ret)
		return ret;
	ret = dma_get_sgtable(ib->dcp->dev, &sgt, fb->cpu, fb->iova, fb->size);
	if (ret)
		goto err_free;
	/*
	 * The DCP is coherent, the display pipe is not: it reads memory past
	 * the CPU caches, and frames written through the cacheable mapping
	 * show only once evicted. Write through a write-combined mapping of
	 * the same pages, with the zeroing of the allocation cleaned out first.
	 */
	arch_wb_cache_pmem(fb->cpu, fb->size);
	ib->scan_wc[i] = dcp_iboot_vmap_wc(&sgt);
	if (!ib->scan_wc[i]) {
		sg_free_table(&sgt);
		ret = -ENOMEM;
		goto err_free;
	}
	memset(ib->scan_wc[i], 0, fb->size);
	/*
	 * Cacheable, as the bootloader maps scanout buffers: the pipe faults on
	 * entries with the DART's no-cache bit (IOMFB axi_rd_err).
	 */
	dva = dcp_iboot_scan_free_dva(ib, fb->iova, fb->size);
	if (!dva) {
		sg_free_table(&sgt);
		ret = -ENOSPC;
		goto err_free;
	}
	mapped = iommu_map_sgtable(ib->scanout_dom, dva, &sgt,
				   IOMMU_READ | IOMMU_WRITE | IOMMU_CACHE);
	sg_free_table(&sgt);
	if (mapped < (ssize_t)fb->size) {
		if (mapped > 0)
			iommu_unmap(ib->scanout_dom, dva, mapped);
		ret = mapped < 0 ? mapped : -ENOMEM;
		goto err_free;
	}
	ib->scan_dva[i] = dva;
	dev_info(ib->dcp->dev, "scanout buffer %d: %zu bytes at %pad\n", i,
		 fb->size, &dva);
	return 0;

err_free:
	dcp_iboot_scan_free(ib, i);
	return ret;
}

static int dcp_iboot_scan_size(const struct dcp_iboot *ib, u32 width,
			       u32 height, u32 stride, size_t *out_size)
{
	const size_t align = max_t(size_t, PAGE_SIZE, SZ_16K);
	const u64 max_size = (u64)SSIZE_MAX - (align - 1);
	u64 boot_pitch, boot_size, aligned_boot_size, size;

	if (!width || !height)
		return -EINVAL;
	boot_pitch = ALIGN((u64)width * 4, 64);
	if (boot_pitch > U32_MAX || stride < (u64)width * 4 ||
	    check_mul_overflow((u64)stride, (u64)height, &boot_size) ||
	    boot_size > max_size)
		return -EINVAL;
	size = max_t(u64, boot_size, (u64)3840 * 2160 * 4);
	if (!check_mul_overflow(boot_pitch, (u64)height, &aligned_boot_size) &&
	    aligned_boot_size <= max_size)
		size = max_t(u64, size, aligned_boot_size);
	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];
		u32 tw = le32_to_cpu(t->width);
		u32 th = le32_to_cpu(t->height);
		u64 pitch, mode_size;

		if (!t->valid || !tw || !th)
			continue;
		pitch = ALIGN((u64)tw * 4, 64);
		if (pitch > U32_MAX ||
		    check_mul_overflow(pitch, (u64)th, &mode_size) ||
		    mode_size > max_size)
			continue;
		size = max_t(u64, size, mode_size);
	}
	*out_size = ALIGN((size_t)size, align);
	return 0;
}

static int dcp_iboot_scan_alloc_all(struct dcp_iboot *ib, size_t size)
{
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(ib->scan); i++) {
		ret = dcp_iboot_scan_alloc(ib, i, size);
		if (ret) {
			while (--i >= 0)
				dcp_iboot_scan_free(ib, i);
			return ret;
		}
	}
	return 0;
}

/*
 * A fresh iBoot session has no surface. Whenever the pipe runs without one
 * (the link retrains when the DPTX services restart, SET_MODE turns it on),
 * it fetches from a null base and the firmware takes an NMI (IOMFB
 * axi_rd_err). Hand it a black buffer of the boot mode at once, sized from
 * the bootloader's simple-framebuffer.
 */
static int dcp_iboot_boot_surface(struct dcp_iboot *ib)
{
	/*
	 * The boot display's framebuffer is /chosen's; the bootloader adds the
	 * second display's (HDMI) at the root.
	 */
	struct device_node *chosen __free(device_node) =
		of_find_node_by_path("/chosen");
	struct device_node *parent __free(device_node) =
		ib->disp.dp_source ?
		of_find_node_by_path("/") : of_node_get(chosen);
	u32 width = 1280, height = 720, stride = 1280 * 4;
	size_t size;
	int ret;

	for_each_child_of_node_scoped(parent, np) {
		struct resource res;

		if (!of_device_is_compatible(np, "simple-framebuffer"))
			continue;
		of_property_read_u32(np, "width", &width);
		of_property_read_u32(np, "height", &height);
		of_property_read_u32(np, "stride", &stride);
		/*
		 * Take the display over from simpledrm on the bootloader's
		 * framebuffer, so it does not shadow this driver's output
		 * (fbcon on a framebuffer nothing scans out).
		 */
		if (!of_address_to_resource(np, 0, &res)) {
			ret = aperture_remove_conflicting_devices(res.start,
								  resource_size(&res),
								  dcp_iboot_driver_name());
			if (ret)
				dev_warn(ib->dcp->dev, "simpledrm stays: %d\n", ret);
		}
		break;
	}
	/*
	 * Large enough for the largest mode: while a SET_MODE switches, the
	 * pipe briefly scans the current surface with the new mode's size.
	 * A monitor may first appear after probe, with a larger mode list.
	 */
	ret = dcp_iboot_scan_size(ib, width, height, stride, &size);
	if (ret)
		return ret;
	ib->boot_w = width;
	ib->boot_h = height;
	ib->boot_stride = stride;
	ret = dcp_iboot_scan_alloc_all(ib, size);
	if (ret)
		return ret;
	ib->front = 0;
	ret = ibootep_set_surface(ib->dcp, ib->scan_dva[0], width, height, stride, false);
	dev_info(ib->dcp->dev, "boot surface %ux%u at %pad: %d\n", width, height,
		 &ib->scan_dva[0], ret);
	return ret;
}

/* Both mode lists of the current sink; a list is kept when its query fails. */
int dcp_iboot_get_modes(struct dcp_iboot *ib)
{
	struct iboot_timing_mode *tmodes;
	struct iboot_color_mode *cmodes;
	unsigned int count;
	int ret;

	ret = ibootep_get_timing_modes(ib->dcp, &tmodes, &count);
	if (ret)
		return ret;
	kfree(ib->tmodes);
	ib->tmodes = tmodes;
	ib->nr_tmodes = count;
	ret = ibootep_get_color_modes(ib->dcp, &cmodes, &count);
	if (ret)
		return ret;
	kfree(ib->cmodes);
	ib->cmodes = cmodes;
	ib->nr_cmodes = count;
	return 0;
}

/*
 * Look whether the firmware reports a sink with modes, as the bootloader does:
 * 0, or -EAGAIN until ib->sink_deadline. Nothing on the iBoot interface
 * announces the sink, so GET_HPD is asked every DCP_IBOOT_HPD_POLL_MS, with
 * @again from the second time on; the J873g ports took 268 to 328 ms after
 * power on.
 *
 * The HDMI converter needs the firmware's help while it trains an FRL link to
 * the sink (HDMI 2.1). Its requests do not show on the HPD line, so pass one on
 * each time once the DP link runs at HBR3, as dcp-hdmi.c does: without them
 * every training fails, and the modes come only after 6 s, for TMDS.
 */
int dcp_iboot_poll_hpd(struct dcp_iboot *ib, bool again)
{
	struct t8152_display *disp = &ib->disp;
	u32 timings = 0, colors = 0;
	int hpd;

	if (again && (disp->hdmi || disp->on_hdmi) &&
	    READ_ONCE(disp->port[0].link_rate) == LINK_RATE_HBR3)
		t8152_dptx_sink_irq(disp, 0);
	hpd = ibootep_get_hpd(ib->dcp, &timings, &colors);
	if (hpd > 0 && timings && colors) {
		dev_info(ib->dcp->dev, "sink: %u timing, %u color modes\n",
			 timings, colors);
		return 0;
	}
	if (time_before(jiffies, ib->sink_deadline))
		return -EAGAIN;

	dev_err(ib->dcp->dev, "no sink (hpd %d, %u timing, %u color modes)\n", hpd,
		timings, colors);
	return hpd < 0 ? hpd : -ENODEV;
}

/* The same until there is a sink or the time is up. */
int dcp_iboot_wait_hpd(struct dcp_iboot *ib)
{
	bool again = false;
	int ret;

	ib->sink_deadline = jiffies + msecs_to_jiffies(DCP_IBOOT_HPD_TIMEOUT_MS);
	while ((ret = dcp_iboot_poll_hpd(ib, again)) == -EAGAIN) {
		msleep(DCP_IBOOT_HPD_POLL_MS);
		again = true;
	}
	return ret;
}

static void dcp_iboot_av_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(to_delayed_work(work), struct dcp_iboot,
					    av_work);

	if (READ_ONCE(ib->ready))
		dcp_iboot_reset_mode(ib);
}

/*
 * The DPAV controller endpoint's services take no host commands, but the
 * firmware expects all of them opened: its video interface powers the
 * display on and starts its idle power off timer, so SET_MODE follows once
 * that one is up.
 */
static void dcp_iboot_dpav_init(struct apple_epic_service *service,
				const char *name, const char *class, s64 unit)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct dcp_iboot *ib = READ_ONCE(dcp->iboot);

	if (ib && !READ_ONCE(dcp->quiescing) && name &&
	    strstr(name, "dcpav-video-interface"))
		dcp_iboot_av_started(ib);
}

static const struct apple_epic_service_ops dcp_iboot_dpav_ops = {
	.name = "dcpav",
	.reusable = true,
	.init = dcp_iboot_dpav_init,
};

static unsigned int dcp_iboot_ep_services(struct apple_dcp_afkep *ep)
{
	unsigned int count = 0;

	for (unsigned int i = 0; i < AFK_MAX_CHANNEL; i++)
		count += READ_ONCE(ep->services[i].enabled);
	return count;
}

/*
 * The endpoint's services as it announces them, up to @expected within the
 * AFK timeout; none is an error, fewer a warning.
 */
static int dcp_iboot_wait_services(struct apple_dcp *dcp,
				   struct apple_dcp_afkep *ep, unsigned int expected)
{
	unsigned int count;

	wait_event_timeout(ep->service_wq, dcp_iboot_ep_services(ep) >= expected,
			   msecs_to_jiffies(dcp->hw.afk_timeout_ms));
	count = dcp_iboot_ep_services(ep);
	if (!count) {
		dev_err(dcp->dev, "endpoint %#x announced no service\n", ep->endpoint);
		return -ETIMEDOUT;
	}
	if (count < expected)
		dev_warn(dcp->dev, "endpoint %#x: %u of %u services\n", ep->endpoint,
			 count, expected);
	return 0;
}

static int dcp_iboot_start_ep(struct apple_dcp *dcp, u32 endpoint,
			      struct apple_dcp_afkep **slot,
			      const struct apple_epic_service_ops *ops,
			      unsigned int expected)
{
	struct apple_dcp_afkep *ep = afk_init(dcp, endpoint, NULL);
	int ret;

	if (IS_ERR(ep))
		return PTR_ERR(ep);
	ep->unmatched_ops = ops;
	WRITE_ONCE(*slot, ep);
	ret = afk_start(ep);
	if (ret) {
		dev_err(dcp->dev, "endpoint %#x did not start: %d\n", endpoint, ret);
		return ret;
	}
	return dcp_iboot_wait_services(dcp, ep, expected);
}

/*
 * The DPAV controller at 0x24 drives hotplug. The separate DCPAV sink
 * service carries the HDR InfoFrame. A bare name needs a DP provider and
 * unit in the service properties.
 */
static bool iboot_hdr_provider(const char *name, const char *class, s64 unit)
{
	return name && !strcmp(name, "dcpav-service-epic") && !unit && class &&
	       (!strcmp(class, "DCPDP13Service") || !strcmp(class, "DCPDPService") ||
		!strcmp(class, "DCPDP2XService"));
}

static void iboot_hdr_service_changed(struct apple_dcp *dcp)
{
	struct dcp_iboot *ib = READ_ONCE(dcp->iboot);

	if (!ib || !READ_ONCE(ib->ready) || READ_ONCE(dcp->quiescing))
		return;
	/* The connector may already have been probed while the service opened. */
	if (READ_ONCE(ib->hdr_active))
		WRITE_ONCE(ib->hdr_notify, true);
	else
		WRITE_ONCE(ib->hdr_reprobe, true);
	dcp_iboot_hpd_event(ib);
}

/*
 * AFKv2 on T8152 announces the interface name itself, including the
 * display index and unit. Admit only a complete external AV name before
 * OPEN. In particular the same endpoint announces a dcpdp sibling.
 */
static int iboot_hdr_prepare(struct apple_epic_service *service, const char *name,
			     const char *class, s64 unit)
{
	struct apple_dcp_afkep *ep = service->ep;
	const char *id;

	if (!ep->wire_v2 || !ep->dcp->hw.afk_announced_names ||
	    ep->endpoint != DPAVSERV_ENDPOINT || !service->channel ||
	    service->channel > U16_MAX || READ_ONCE(ep->dcp->quiescing) ||
	    !name || !strstarts(name, "dispext"))
		return -EOPNOTSUPP;

	/* A full 31-character field may have lost a suffix in transit. */
	id = name + strlen("dispext");
	if (strlen(name) >= sizeof(service->ops->name) - 1 || !isdigit(*id) ||
	    (*id == '0' && isdigit(id[1])))
		return -EOPNOTSUPP;
	while (isdigit(*id))
		id++;
	return strcmp(id, ":dcpav-service-epic:0") ? -EOPNOTSUPP : 0;
}

static void iboot_hdr_bind(struct apple_epic_service *service, const char *name,
			   const char *class, s64 unit)
{
	struct apple_dcp *dcp = service->ep->dcp;

	if (READ_ONCE(dcp->quiescing))
		return;
	dcp_hdr_service_bind(service);
	if (READ_ONCE(dcp->hdr.service) == service)
		iboot_hdr_service_changed(dcp);
}

static void iboot_hdr_service_init(struct apple_epic_service *service, s64 unit,
				   const void *props, size_t size)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct dcp_parse_ctx ctx;
	const char *name, *class;

	if (READ_ONCE(dcp->quiescing) || !service->channel || service->channel > U16_MAX ||
	    !props || !size || parse(props, size, &ctx) ||
	    parse_epic_service_init(&ctx, &name, &class, &unit, true, true))
		return;

	if (iboot_hdr_provider(name, class, unit))
		iboot_hdr_bind(service, name, class, unit);
	kfree(name);
	kfree(class);
}

static void iboot_hdr_service_teardown(struct apple_epic_service *service)
{
	struct apple_dcp *dcp = service->ep->dcp;

	/* AFK also calls teardown for rejected announcements and failed OPEN. */
	if (READ_ONCE(dcp->hdr.service) != service)
		return;
	dcp_hdr_service_unbind(service);
	if (!READ_ONCE(dcp->hdr.service))
		iboot_hdr_service_changed(dcp);
}

static const struct apple_epic_service_ops iboot_hdr_announced_ops = {
	.name = "dcpav-service-epic",
	.reusable = true,
	.singleton = true,
	.optional = true,
	.prepare = iboot_hdr_prepare,
	.init = iboot_hdr_bind,
	.teardown = iboot_hdr_service_teardown,
};

static const struct apple_epic_service_ops iboot_hdr_ops[] = {
	{
		.name = "dcpav-service-epic",
		.reusable = true,
		.init_props = iboot_hdr_service_init,
		.teardown = iboot_hdr_service_teardown,
	},
	{},
};

static bool iboot_hdr_start(struct dcp_iboot *ib)
{
	struct apple_dcp *dcp = ib->dcp;
	struct apple_dcp_afkep *ep;
	int ret;

	/* An adopted session can lack a map. Never synthesize this endpoint. */
	if (!ib->disp.usbc || ib->disp.hdmi ||
	    !apple_rtkit_has_endpoint(dcp->rtk, DPAVSERV_ENDPOINT))
		return false;

	ep = afk_init(dcp, DPAVSERV_ENDPOINT, iboot_hdr_ops);
	if (IS_ERR(ep))
		return false;
	ep->unmatched_ops = &iboot_hdr_announced_ops;
	/* The first reply may arrive during afk_start(). Publish the initialized ep. */
	smp_store_release(&dcp->dcpavservep, ep);
	ret = afk_start(ep);
	if (ret)
		dev_dbg(dcp->dev, "DP HDR endpoint unavailable: %d\n", ret);
	return !ret;
}

/* The iBoot service is ready once its init callback has run. */
static int dcp_iboot_start_iboot(struct apple_dcp *dcp)
{
	int ret;

	ret = ibootep_init(dcp);
	if (ret)
		return ret;
	wait_event_timeout(dcp->ibootep->service_wq, ibootep_is_ready(dcp),
			   msecs_to_jiffies(dcp->hw.afk_timeout_ms));
	return ibootep_is_ready(dcp) ? 0 : -ENODEV;
}

/*
 * Once adopted, the DCP may still DMA into our buffers. Stop the host side:
 * no more endpoint work or messages, no KMS work, and RTKit detached with
 * its buffers retained. Firmware-visible storage stays allocated until
 * reboot.
 */
static void dcp_iboot_detach(struct dcp_iboot *ib)
{
	struct apple_dcp *dcp = ib->dcp;

	WRITE_ONCE(ib->ready, false);
	cancel_delayed_work_sync(&ib->av_work);
	dcp_hdcp_quiesce(dcp);
	dcp_hdcp_fini(dcp);
	/*
	 * Stop KMS and park the display pipe back onto the retained static
	 * scanout buffer before gating RTKit RX so the park SET_SURFACE RPC
	 * still receives its reply.
	 */
	dcp_iboot_kms_stop(ib);
	WRITE_ONCE(dcp->quiescing, true);
	dcp_cec_unregister(dcp);
	av_audiosrv_quiesce(dcp);
	afk_quiesce(dcp->avep);
	afk_quiesce(dcp->dcpavservep);
	if (dcp->hdr.service)
		dcp_hdr_service_unbind(dcp->hdr.service);
	afk_quiesce(dcp->ibootep);
	afk_quiesce(dcp->dptx_controller_ep);
	afk_quiesce(dcp->dptxep);
	disable_delayed_work_sync(&ib->av_work);
	if (!IS_ERR_OR_NULL(dcp->rtk))
		apple_rtkit_free_retaining_buffers(dcp->rtk);
	WRITE_ONCE(dcp->rtk, NULL);
}

static bool dcp_iboot_dma_driver_enabled(struct device_node *dma)
{
	if (of_device_is_compatible(dma, "apple,t8152-display-admac") ||
	    of_device_is_compatible(dma, "apple,t6050-display-admac") ||
	    of_device_is_compatible(dma, "apple,admac"))
		return IS_ENABLED(CONFIG_APPLE_ADMAC);
	if (of_device_is_compatible(dma, "apple,sio"))
		return IS_ENABLED(CONFIG_APPLE_SIO);
	return true;
}

/*
 * Defer probe until every available apple,dpaudio DMA controller connected to
 * @dcp has bound. While an enabled ADMAC consumer remains unbound, its
 * runtime-PM device link holds the isochronous DART supplier in RPM_ACTIVE,
 * causing dcp_iboot_wait_audio_dma_idle() to time out with -EBUSY after the
 * irreversible iBoot RTKit session has already been retained until reboot.
 */
static int dcp_iboot_check_audio_dma_ready(struct apple_dcp *dcp)
{
	struct device_node *ep, *audio, *dma;
	struct platform_device *pdev;
	bool ready;

	if (!dcp || !dcp->dev || !dcp->dev->of_node)
		return 0;

	for_each_endpoint_of_node(dcp->dev->of_node, ep) {
		audio = of_graph_get_remote_port_parent(ep);
		if (!audio)
			continue;
		dma = (of_device_is_available(audio) &&
		       of_device_is_compatible(audio, "apple,dpaudio")) ?
		      of_parse_phandle(audio, "dmas", 0) : NULL;
		of_node_put(audio);
		if (!dma)
			continue;
		if (!of_device_is_available(dma) ||
		    !dcp_iboot_dma_driver_enabled(dma)) {
			of_node_put(dma);
			continue;
		}

		pdev = of_find_device_by_node(dma);
		ready = pdev && device_is_bound(&pdev->dev);
		if (pdev)
			put_device(&pdev->dev);
		if (!ready) {
			int ret;

			ret = dev_err_probe(dcp->dev, -EPROBE_DEFER,
					    "waiting for DP audio DMA controller %pOF\n",
					    dma);
			of_node_put(dma);
			of_node_put(ep);
			return ret;
		}
		of_node_put(dma);
	}

	return 0;
}

/*
 * Wait until the display's DP audio ADMAC and its isochronous DART are
 * runtime-suspended before asking DCP firmware to power the display off.
 * On T8152 DISP0, powering off the display while admac-disp0 is still in its
 * post-probe autosuspend window lets dart-disp0-isoc's later runtime suspend
 * read registers from a powered-off block (synchronous external abort).
 */
bool dcp_iboot_audio_dma_busy(struct apple_dcp *dcp)
{
	struct device_node *ep, *audio, *dma, *dart_np;
	struct platform_device *pdev;
	bool busy = false;

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_audio_dma_busy, dcp);
#endif
	if (!dcp || !dcp->dev || !dcp->dev->of_node)
		return false;

	for_each_endpoint_of_node(dcp->dev->of_node, ep) {
		audio = of_graph_get_remote_port_parent(ep);
		if (!audio)
			continue;
		dma = of_device_is_compatible(audio, "apple,dpaudio") ?
		      of_parse_phandle(audio, "dmas", 0) : NULL;
		of_node_put(audio);
		if (!dma)
			continue;

		pdev = of_find_device_by_node(dma);
		if (pdev) {
			if (device_is_bound(&pdev->dev) &&
			    !pm_runtime_status_suspended(&pdev->dev))
				busy = true;
			put_device(&pdev->dev);
		}
		dart_np = of_parse_phandle(dma, "iommus", 0);
		of_node_put(dma);
		if (dart_np) {
			pdev = of_find_device_by_node(dart_np);
			of_node_put(dart_np);
			if (pdev) {
				if (device_is_bound(&pdev->dev) &&
				    !pm_runtime_status_suspended(&pdev->dev))
					busy = true;
				put_device(&pdev->dev);
			}
		}
		if (busy) {
			of_node_put(ep);
			break;
		}
	}

	return busy;
}

int dcp_iboot_wait_audio_dma_idle(struct apple_dcp *dcp)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(500);

	while (dcp_iboot_audio_dma_busy(dcp)) {
		if (time_after_eq(jiffies, deadline)) {
			dev_warn(dcp->dev,
				 "DP audio DMA still active; skipping display power off\n");
			return -EBUSY;
		}
		usleep_range(10000, 15000);
	}

	return 0;
}

static int dcp_iboot_start(struct dcp_iboot *ib)
{
	struct t8152_display *disp = &ib->disp;
	struct apple_dcp *dcp = ib->dcp;
	struct device *dev = dcp->dev;
	bool sink = true;
	int ret;

	/*
	 * Let any active DP audio ADMAC/DART finish autosuspending before
	 * taking over the iBoot session and powering off the pipe.
	 */
	ret = dcp_iboot_wait_audio_dma_idle(dcp);
	if (ret)
		return dev_err_probe(dev, ret, "DP audio DMA busy before iBoot takeover\n");

	ret = dcp_iboot_start_iboot(dcp);
	if (ret)
		return dev_err_probe(dev, ret, "no disp0-service\n");
	/*
	 * The new iBoot session has dropped the surface while the pipe still
	 * runs: it fetches from a null base (IOMFB axi_rd_err, firmware NMI)
	 * unless it is powered off at once. It comes back on below, after a
	 * surface is set.
	 */
	ret = ibootep_set_power(dcp, false);
	if (ret)
		return dev_err_probe(dev, ret, "display power off failed\n");
	/*
	 * Attach the scanout DART only after the display pipe is powered off:
	 * when the bootloader left an external display lit across U-Boot/GRUB
	 * on an unlocked disp0 DART, attaching earlier drops its framebuffer
	 * mapping while the pipe is still scanning out (IOMFB axi_rd_err).
	 */
	ret = dcp_iboot_scanout_init(ib);
	if (ret)
		return dev_err_probe(dev, ret, "no scanout DART stream\n");
	ret = dcp_iboot_start_ep(dcp, DPTX_CONTROLLER_ENDPOINT,
				 &dcp->dptx_controller_ep, &dcp_iboot_dpav_ops, 4);
	if (ret)
		return dev_err_probe(dev, ret, "no DPAV controllers\n");
	ret = dcp_iboot_start_ep(dcp, DPTX_ENDPOINT, &dcp->dptxep,
				 &t8152_dptx_port_ops, 2);
	if (ret)
		return dev_err_probe(dev, ret, "no DPTX port service\n");
	if (disp->usbc) {
		ret = t8152_dptx_disconnect(disp, 0);
		if (ret)
			return dev_err_probe(dev, ret, "cannot release inherited DP link\n");
	}

	/*
	 * USB-C negotiation can outlive probe or fail while a monitor sleeps.
	 * Register the connector first; the hotplug path owns all USB-C links.
	 */
	if (disp->usbc)
		sink = false;
	if (sink) {
		u32 timings = 0, colors = 0;
		bool kept;

		/*
		 * The bootloader stops its endpoints but leaves the port
		 * connected, and the firmware keeps the sink. Connecting the
		 * port again makes it bring the sink up anew while it still
		 * reports the old one, and SET_MODE fails until that is done:
		 * 6.2 s with a TV on a J873g, longer than it is retried. So
		 * connect only without a sink.
		 */
		kept = ibootep_get_hpd(dcp, &timings, &colors) > 0 && timings &&
		       colors;
		if (!kept) {
			ret = t8152_dptx_connect(disp, 0);
			if (ret)
				return dev_err_probe(dev, ret, "DPTX connect failed\n");
			ret = t8152_dptx_set_hpd(disp, 0, true);
			if (ret)
				return dev_err_probe(dev, ret, "DPTX hotplug failed\n");
		}
		ret = dcp_iboot_wait_hpd(ib);
		if (ret)
			return ret;
		ret = dcp_iboot_get_modes(ib);
		if (ret)
			return dev_err_probe(dev, ret, "no modes\n");
	}
	ret = dcp_iboot_boot_surface(ib);
	if (ret)
		return dev_err_probe(dev, ret, "no boot surface\n");
	/* Keep an idle connector registered while the PD controller negotiates. */
	if (!sink) {
		dev_info(dev, "waiting for a USB-C display\n");
		goto register_kms;
	}
	disp->hpd = 1;
	/*
	 * Without the bootloader's link (no display on the port at boot) the
	 * PHY starts cold, the right way round for the plug.
	 */
	if (disp->phy->detect && disp->phy->set_orientation) {
		bool flipped;

		if (disp->phy->detect(disp, &flipped) > 0) {
			if (disp->phy->select) {
				ret = disp->phy->select(disp);
				if (ret)
					return dev_err_probe(dev, ret, "PHY select failed\n");
			}
			disp->phy->set_orientation(disp, flipped);
		}
	}
	ret = disp->phy->activate(disp);
	if (ret)
		return dev_err_probe(dev, ret, "PHY activation failed\n");
	/* While the display is still off and the firmware does no AUX. */
	dcp_iboot_update_edid(ib);
	ret = ibootep_set_power(dcp, true);
	if (ret)
		return dev_err_probe(dev, ret, "set_power failed\n");
	ib->powered = true;
	dev_info(dev, "%u timing modes, %u color modes\n", ib->nr_tmodes,
		 ib->nr_cmodes);

register_kms:
	spin_lock_init(&dcp->hdr.lock);
	ib->dp_hdr = iboot_hdr_start(ib);
	ret = dcp_iboot_kms_init(ib);
	if (ret)
		return ret;
	if (disp->hdmi || of_property_present(dev->of_node, "apple,hdmi"))
		dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
#if IS_ENABLED(CONFIG_DRM_APPLE_AUDIO)
	if (hdmi_audio) {
		ret = avep_init(dcp);
		if (ret)
			dev_warn(dev, "DP/HDMI audio init failed: %d\n", ret);
	}
#endif
	if (IS_ERR_OR_NULL(dcp->avep)) {
		ret = dcp_cec_init_avep(dcp);
		if (ret)
			dev_warn(dev, "HDMI CEC endpoint init failed: %d\n",
				 ret);
	}
	dcp_cec_register_connector(dcp, &ib->connector);
	dcp_hdcp_start_endpoints(dcp);
	if (sink) {
		ret = dcp_iboot_set_boot_mode(ib);
		if (ret)
			dev_warn(dev, "boot mode not set again: %d\n", ret);
	}
	ret = drm_dev_register(&ib->drm, 0);
	if (ret)
		return ret;
	WRITE_ONCE(ib->ready, true);
	if (disp->hpd_gpio || disp->usbc || disp->hdmi)
		drmm_kms_helper_poll_init(&ib->drm);
	if (disp->usbc)
		queue_delayed_work(system_freezable_wq, &ib->hpd_work,
				   msecs_to_jiffies(250));
	drm_client_setup(&ib->drm, NULL);
	return 0;
}

/*
 * When iBoot lit nothing, it leaves the main DCP quiesced like the DCPEXTs.
 * The loader reports a state only if it started that DCP. Without a report
 * it has to be woken: until then it answers, but never completes SET_POWER.
 */
static bool dcp_iboot_main_untouched(struct apple_dcp *dcp)
{
	struct device_node *chosen __free(device_node) = of_find_node_by_path("/chosen");

	return chosen && !of_property_present(chosen, "apple,dcp-rtkit-running") &&
	       !dcp_iboot_check_wake(dcp);
}

/*
 * A main DCP that the loader started, but left running without a display: the
 * DCPEXTs own all outputs. Keep it bound without a DRM device and adopt its
 * live RTKit session so deep sleep can stop it and drop its PSD votes.
 */
static int dcp_iboot_probe_dormant(struct apple_dcp *dcp)
{
	struct device *dev = dcp->dev;
	struct platform_device *pdev = to_platform_device(dev);
	struct dcp_iboot *ib;
	struct resource *res;
	struct apple_rtkit *rtk;
	u32 live = 0;
	int ret;

	ret = of_property_read_u32(dev->of_node, "apple,afk-active-endpoints", &live);
	if (ret || (live & ~GENMASK(15, 0)))
		live = 0;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	ib = devm_kzalloc(dev, sizeof(*ib), GFP_KERNEL);
	if (!ib)
		return -ENOMEM;
	ib->dcp = dcp;
	ib->dormant = true;
	dcp->afk_live_endpoints = live;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc");
	if (res)
		ib->coproc = devm_ioremap(dev, res->start, resource_size(res));
	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc-psd");
	if (res)
		ib->coproc_psd = devm_ioremap(dev, res->start, resource_size(res));

	if (!ib->coproc ||
	    (ib->coproc_psd && (readl(ib->coproc_psd + 0x80) & 7)) ||
	    !(readl(ib->coproc + DCP_IBOOT_CPU_CONTROL) & DCP_IBOOT_CPU_CONTROL_RUN)) {
		ib->s2r_stopped = true;
		WRITE_ONCE(dcp->iboot, ib);
		dev_info(dev, "no display from the bootloader: main DCP already stopped\n");
		return 0;
	}

	WRITE_ONCE(dcp->iboot, ib);
	rtk = apple_rtkit_init_adopted(dev, dcp, NULL, 0, &dcp_iboot_rtkit_ops);
	if (IS_ERR(rtk))
		return dev_err_probe(dev, PTR_ERR(rtk),
				     "cannot adopt dormant main DCP\n");
	dcp->rtk = rtk;
	ret = apple_rtkit_adopt_running(rtk);
	if (ret) {
		apple_rtkit_free_retaining_buffers(rtk);
		dcp->rtk = NULL;
		return dev_err_probe(dev, ret, "cannot adopt running main DCP\n");
	}
	if (dcp_retain_live_session(dcp)) {
		dev_warn(dev, "live session not recorded; its DMA stays allocated\n");
		WRITE_ONCE(dcp->retain_dma, true);
	}
	/*
	 * Power off the unused main display pipe so firmware drops its
	 * coprocessor-owned PSD votes (0x74..0x80) before deep sleep.
	 */
	ret = dcp_iboot_wait_audio_dma_idle(dcp);
	if (!ret)
		ret = dcp_iboot_start_iboot(dcp);
	if (!ret)
		ret = ibootep_set_power(dcp, false);
	if (ret)
		dev_warn(dev, "dormant main DCP power off failed: %d\n", ret);
	else
		dev_info(dev, "no display from the bootloader: main DCP dormant and powered off, the DCPEXTs drive the outputs\n");
	return 0;
}

/*
 * dcp_iboot_start() switches the bootloader's picture off, and the link comes
 * back once the port driver has reported the monitor, 0.8 s after it started
 * on a J873g. Meanwhile the port has no known monitor, so this DCP gives it up
 * and any DCP may take it. Leave the picture on until the report instead, but
 * for no longer than this: the monitor may be gone, or the port driver absent.
 */
#define DCP_IBOOT_SINK_WAIT_MS	2000
/* The port driver may report a port in several steps, see dcp_iboot_hpd_event() */
#define DCP_IBOOT_SINK_SETTLE_MS	100

static void dcp_iboot_typec_changed(struct t8152_display *disp)
{
	struct dcp_iboot *ib = container_of(disp, struct dcp_iboot, disp);

	if (READ_ONCE(ib->start_pending))
		mod_delayed_work(system_percpu_wq, &ib->start_work,
				 msecs_to_jiffies(DCP_IBOOT_SINK_SETTLE_MS));
	else
		dcp_iboot_hpd_event(ib);
}

/*
 * Gate RX before draining endpoint work; keep RTKit available until every
 * sender has stopped. Do not reclaim firmware-visible storage or let the
 * driver core retry a partially started session.
 */
static void dcp_iboot_start_failed(struct dcp_iboot *ib, int ret)
{
	struct device *dev = ib->dcp->dev;

	dcp_iboot_detach(ib);
	dev_err(dev, "initialization failed (%d); live DMA resources retained until reboot\n",
		ret);
}

/*
 * Not in the probe: loading a module waits for all probes that run in the
 * background, the port driver's module included.
 */
static void dcp_iboot_start_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(to_delayed_work(work), struct dcp_iboot,
					    start_work);
	unsigned long deadline = READ_ONCE(ib->start_deadline), now = jiffies;
	int ret;

	if (!READ_ONCE(ib->start_pending))
		return;
	if (time_before(now, deadline) && t8152_atc_boot_sink_unknown(&ib->disp)) {
		/* Unless a change of the ports has queued it already */
		queue_delayed_work(system_percpu_wq, &ib->start_work, deadline - now);
		return;
	}
	WRITE_ONCE(ib->start_pending, false);
	ret = dcp_iboot_start(ib);
	if (ret)
		dcp_iboot_start_failed(ib, ret);
}

/* A sleep does not wait for the monitor, only for a start that runs. */
static void dcp_iboot_start_now(struct dcp_iboot *ib)
{
	/* 0: the probe has started the display */
	if (!ib->start_deadline)
		return;
	do {
		WRITE_ONCE(ib->start_deadline, jiffies);
		flush_delayed_work(&ib->start_work);
	} while (READ_ONCE(ib->start_pending));
}

/*
 * hdmi_np: DCPEXT0's node, which describes the HDMI PHY; its source select
 * names the DCP driving HDMI (0 the main DCP, 1 DCPEXT0). On the J873g,
 * iBoot lights only a monitor on the back-right port, through the main DCP,
 * and leaves HDMI to the kernel even when HDMI is the only display. A
 * source a bootloader did set is still adopted.
 */
int dcp_iboot_probe(struct apple_dcp *dcp)
{
	struct device *dev = dcp->dev;
	/* Read by whichever DCP probes first, before any DCP drives a port. */
	int boot_link = t8152_atc_boot_link(dev);
	struct device_node *hdmi_np __free(device_node) = t8152_hdmi_node();
	int source = hdmi_np ? t8152_hdmi_source(hdmi_np) : -ENODEV;
	struct t8152_display *disp;
	struct dcp_iboot *ib;
	u32 dp_source = 0;
	bool main_dcp, untouched = false;
	u32 live;
	int ret;

	if (dev->of_node == hdmi_np && source != 1 &&
	    !of_property_present(dev->of_node, "apple,usb-c-ports")) {
		dev_info(dev, "%s\n", source == 0 ? "HDMI is on the main DCP" :
			 "no bootloader HDMI link to adopt");
		return -ENODEV;
	}

	ret = dcp_iboot_check_audio_dma_ready(dcp);
	if (ret)
		return ret;

	/*
	 * The main DCP has a display when it drives HDMI or the bootloader's
	 * link on a USB-C port; none when iBoot found no monitor on back-right,
	 * with HDMI alone too. Without one, it is woken like a DCPEXT if nobody
	 * started it. If the loader did, leave its outputs to the DCPEXTs, and
	 * the shared HDMI port with them. If the ports could not be read, bind
	 * as before.
	 */
	of_property_read_u32(dev->of_node, "apple,dp-source", &dp_source);
	main_dcp = dev->of_node != hdmi_np && !dp_source;
	if (main_dcp && source != 0 && boot_link == 0) {
		dcp_iboot_drop_boot_fbs();
		untouched = dcp_iboot_main_untouched(dcp);
		if (!untouched)
			return dcp_iboot_probe_dormant(dcp);
	}

	/*
	 * The bootloader's AFK endpoint hand-off: without it there is no
	 * telling whether an endpoint is live, and an INIT on a live one
	 * asserts in the firmware.
	 */
	ret = of_property_read_u32(dev->of_node, "apple,afk-active-endpoints", &live);
	if (ret || live & ~GENMASK(15, 0))
		return dev_err_probe(dev, -EINVAL,
				     "bootloader AFK endpoint handoff required\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	ib = dcp_iboot_alloc(dev);
	if (IS_ERR(ib))
		return PTR_ERR(ib);
	ib->dcp = dcp;
	ib->untouched = untouched;
	disp = &ib->disp;
	disp->dcp = dcp;
	disp->dev = dev;
	disp->dp_source = dev->of_node == hdmi_np ? 1 : 0;
	of_property_read_u32(dev->of_node, "apple,dp-source", &disp->dp_source);
	if (disp->dp_source > 2)
		return -EINVAL;
	of_property_read_u32(dev->of_node, "apple,die", &disp->die);
	dcp->afk_live_endpoints = live;
	mutex_init(&ib->lock);
	INIT_DELAYED_WORK(&ib->av_work, dcp_iboot_av_work);
	INIT_DELAYED_WORK(&ib->start_work, dcp_iboot_start_work);

	disp->hdmi = source >= 0 && source == disp->dp_source;
	if (disp->hdmi && dev->of_node != hdmi_np)
		dev_info(dev, "HDMI from the main DCP (no USB-C display at boot)\n");
	/* An input already; iboot_request_hpd_irq() sets up its interrupt. */
	disp->hpd_gpio = NULL;
	if (disp->hdmi)
		disp->hpd_gpio = devm_fwnode_gpiod_get(dev, of_fwnode_handle(hdmi_np),
						       "hpd", GPIOD_ASIS, "hpd");
	if (PTR_ERR(disp->hpd_gpio) == -ENOENT)
		disp->hpd_gpio = NULL;
	if (IS_ERR(disp->hpd_gpio))
		return dev_err_probe(dev, PTR_ERR(disp->hpd_gpio), "no HPD GPIO\n");
	disp->hpd = 0;
	ret = disp->hdmi ? t8152_hdmi_init(disp, hdmi_np) : t8152_atc_init(disp);
	if (ret)
		return dev_err_probe(dev, ret, "no DisplayPort PHY\n");
	/* Nobody has HDMI from the bootloader: it is one of the shared ports. */
	if (!disp->hdmi && source < 0 && hdmi_np) {
		ret = t8152_hdmi_port_init(disp, hdmi_np);
		if (ret)
			return dev_err_probe(dev, ret, "no shared HDMI port\n");
	}

	/*
	 * Map the coprocessor control and PSD windows without reading them:
	 * deep sleep needs CPU_CONTROL and a PSD power check even when the
	 * node has no apple,rtkit-wake.
	 */
	{
		struct platform_device *pdev = to_platform_device(dev);
		struct resource *res;

		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc");
		if (res)
			ib->coproc = devm_ioremap(dev, res->start, resource_size(res));
		res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "coproc-psd");
		if (res)
			ib->coproc_psd = devm_ioremap(dev, res->start, resource_size(res));
	}

	WRITE_ONCE(dcp->t8152, disp);
	WRITE_ONCE(dcp->iboot, ib);
	ret = dcp_iboot_boot(ib);
	if (IS_ERR_OR_NULL(dcp->rtk)) {
		dcp->rtk = NULL;
		return dev_err_probe(dev, ret, "cannot adopt the DCP\n");
	}
	/*
	 * From here on the DCP may DMA into what this driver gives it, and
	 * there is no safe way to stop it: retain the session until reboot.
	 */
	if (dcp_retain_live_session(dcp)) {
		dev_warn(dev, "live session not recorded; its DMA stays allocated\n");
		WRITE_ONCE(dcp->retain_dma, true);
	}
	/* The device stays bound from here on: follow the USB-C ports. */
	if (t8152_typec_init(disp, dcp_iboot_typec_changed))
		dev_err(dev, "USB-C ports not followed, no USB-C display\n");
	if (ret) {
		dev_err(dev, "cannot adopt the DCP: %d\n", ret);
	} else if (t8152_atc_boot_sink_unknown(disp)) {
		unsigned long wait = msecs_to_jiffies(DCP_IBOOT_SINK_WAIT_MS);

		dev_info(dev, "keeping the boot picture until the USB-C port is reported\n");
		WRITE_ONCE(ib->start_deadline, jiffies + wait);
		WRITE_ONCE(ib->start_pending, true);
		/* A report from before start_pending was set has not queued it. */
		if (t8152_atc_boot_sink_unknown(disp))
			queue_delayed_work(system_percpu_wq, &ib->start_work, wait);
		else
			queue_delayed_work(system_percpu_wq, &ib->start_work,
					   msecs_to_jiffies(DCP_IBOOT_SINK_SETTLE_MS));
		return 0;
	} else {
		ret = dcp_iboot_start(ib);
	}
	if (ret)
		dcp_iboot_start_failed(ib, ret);
	return 0;
}

/* An unbind: the DRM device goes, the firmware session and its DMA stay. */
void dcp_iboot_remove(struct apple_dcp *dcp)
{
	struct dcp_iboot *ib = dcp->iboot;
	bool registered;

	if (!ib)
		return;
	if (ib->dormant) {
		WRITE_ONCE(dcp->quiescing, true);
		afk_quiesce(dcp->ibootep);
		if (!IS_ERR_OR_NULL(dcp->rtk))
			apple_rtkit_free_retaining_buffers(dcp->rtk);
		WRITE_ONCE(dcp->rtk, NULL);
		return;
	}
	disable_delayed_work_sync(&ib->start_work);
	registered = READ_ONCE(ib->ready);
	if (ib->drm.mode_config.poll_enabled)
		drm_kms_helper_poll_disable(&ib->drm);
	if (!READ_ONCE(dcp->quiescing))
		dcp_iboot_detach(ib);
	if (registered) {
		drm_dev_unplug(&ib->drm);
		/* Drops the committed state's connector reference. */
		drm_atomic_helper_shutdown(&ib->drm);
	}
}

static void dcp_iboot_darts_dark(struct dcp_iboot *ib, bool dark)
{
	struct device_node *scanout_np __free(device_node) =
		ib->scanout ? NULL : of_get_child_by_name(ib->dcp->dev->of_node, "scanout");
	struct device_node *nodes[2] = {
		ib->dcp->dev->of_node,
		ib->scanout ? ib->scanout->dev.of_node : scanout_np,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		struct device_node *dart_np;
		struct platform_device *pdev;

		if (!nodes[i])
			continue;
		dart_np = of_parse_phandle(nodes[i], "iommus", 0);
		if (!dart_np)
			continue;
		pdev = of_find_device_by_node(dart_np);
		of_node_put(dart_np);
		if (pdev) {
			apple_dart_power_dark(&pdev->dev, dark);
			put_device(&pdev->dev);
		}
	}
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#define IBOOT_S2R_TESTABLE
#else
#define IBOOT_S2R_TESTABLE static
#endif

IBOOT_S2R_TESTABLE bool dcp_iboot_s2r_suspend_via_firmware(void)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_suspend_via_firmware);
#endif
	return pm_suspend_via_firmware();
}

IBOOT_S2R_TESTABLE bool dcp_iboot_s2r_resume_via_firmware(void)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_resume_via_firmware);
#endif
	return pm_resume_via_firmware();
}

IBOOT_S2R_TESTABLE int dcp_iboot_s2r_audio_idle(struct apple_dcp *dcp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_audio_idle, dcp);
#endif
	return dcp_iboot_wait_audio_dma_idle(dcp);
}

IBOOT_S2R_TESTABLE int dcp_iboot_s2r_dptx_disconnect(struct t8152_display *disp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_dptx_disconnect, disp);
#endif
	return t8152_dptx_disconnect(disp, 0);
}

IBOOT_S2R_TESTABLE int dcp_iboot_s2r_set_power(struct apple_dcp *dcp, bool on)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_set_power, dcp, on);
#endif
	return ibootep_set_power(dcp, on);
}

IBOOT_S2R_TESTABLE void dcp_iboot_s2r_rtkit_quiesce(struct apple_rtkit *rtk)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_rtkit_quiesce, rtk);
#endif
	usleep_range(15000, 20000);
	apple_rtkit_poll(rtk);
	apple_rtkit_flush_rx(rtk);
}

IBOOT_S2R_TESTABLE void dcp_iboot_s2r_darts_dark(struct dcp_iboot *ib, bool dark)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_darts_dark, ib, dark);
#endif
	dcp_iboot_darts_dark(ib, dark);
}

IBOOT_S2R_TESTABLE int dcp_iboot_s2r_rtkit_stop(struct apple_rtkit *rtk,
						void __iomem *ctrl)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_rtkit_stop, rtk, ctrl);
#endif
	return apple_rtkit_sleep_stop(rtk, ctrl);
}

IBOOT_S2R_TESTABLE int dcp_iboot_s2r_rtkit_return(struct apple_rtkit *rtk,
						  void __iomem *ctrl)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2r_rtkit_return, rtk, ctrl);
#endif
	return apple_rtkit_sleep_return(rtk, ctrl);
}

static int dcp_iboot_s2idle_kms(struct dcp_iboot *ib, bool off)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(dcp_iboot_s2idle_kms, ib, off);
#endif
	return off ? drm_mode_config_helper_suspend(&ib->drm) :
		     drm_mode_config_helper_resume(&ib->drm);
}

/*
 * s2idle: the DCP keeps running, but the link of a lit display does not
 * survive, and nothing trains it again at the wake: HPD never changed. Turn
 * the CRTC off as for DPMS and restore its state at the wake, which starts
 * the PHY cold and trains the link. A failure must not keep the system awake.
 */
static void dcp_iboot_s2idle_suspend(struct dcp_iboot *ib)
{
	int ret;

	if (!READ_ONCE(ib->ready) || ib->s2idle_off)
		return;
	ret = dcp_iboot_s2idle_kms(ib, true);
	if (ret)
		dev_warn(ib->dcp->dev, "s2idle: display not turned off: %d\n", ret);
	else
		ib->s2idle_off = true;
}

static void dcp_iboot_s2idle_resume(struct dcp_iboot *ib)
{
	int ret;

	if (!ib->s2idle_off)
		return;
	ib->s2idle_off = false;
	ret = dcp_iboot_s2idle_kms(ib, false);
	if (ret)
		dev_err(ib->dcp->dev, "s2idle: display not restored: %d\n", ret);
}

int dcp_iboot_suspend(struct apple_dcp *dcp)
{
	struct dcp_iboot *ib = dcp->iboot;
	struct t8152_display *disp;
	void __iomem *ctrl;
	int ret;

	if (ib && ib->dormant) {
		if (!dcp_iboot_s2r_suspend_via_firmware())
			return 0;
		if (ib->s2r_stopped) {
			if (!ib->coproc_psd || !ib->coproc || IS_ERR_OR_NULL(dcp->rtk))
				return 0;
			if (readl(ib->coproc_psd + 0x80) & 7)
				return 0;
			if (!(readl(ib->coproc + DCP_IBOOT_CPU_CONTROL) &
			      DCP_IBOOT_CPU_CONTROL_RUN))
				return 0;
			/*
			 * Cycle 1 stopped RTKit and detached its mailbox. If
			 * firmware restarted the dormant DCP on wake, re-attach
			 * and boot RTKit before sending a new sleep_stop().
			 */
			dcp_iboot_darts_dark(ib, false);
			ret = apple_rtkit_warm_restart(dcp->rtk);
			if (!ret)
				ret = apple_rtkit_mbox_restore(dcp->rtk);
			if (!ret)
				ret = apple_rtkit_boot(dcp->rtk);
			if (ret) {
				dev_warn(dcp->dev,
					 "dormant iBoot DCP S2R: mailbox restart failed (%d)\n",
					 ret);
				apple_rtkit_mailbox_off(dcp->rtk);
				dcp_iboot_darts_dark(ib, true);
				return ret;
			}
			ib->s2r_stopped = false;
		}
		if (!ib->coproc || IS_ERR_OR_NULL(dcp->rtk)) {
			dcp->sleep_fw_runs = true;
			return 0;
		}
		ret = dcp_iboot_wait_audio_dma_idle(dcp);
		if (ret) {
			dev_warn(dcp->dev, "dormant iBoot DCP S2R: audio DMA busy (%d)\n", ret);
			return ret;
		}
		apple_rtkit_poll(dcp->rtk);
		apple_rtkit_flush_rx(dcp->rtk);
		dcp_iboot_darts_dark(ib, true);
		ctrl = ib->coproc + DCP_IBOOT_CPU_CONTROL;
		ret = apple_rtkit_sleep_stop(dcp->rtk, ctrl);
		dev_info(dcp->dev, "dormant iBoot DCP S2R stop: ret=%d\n", ret);
		if (ret) {
			apple_rtkit_sleep_return(dcp->rtk, ctrl);
			dcp_iboot_darts_dark(ib, false);
			return ret > 0 ? -EBUSY : ret;
		}
		ib->s2r_stopped = true;
		return 0;
	}

	if (ib)
		dcp_iboot_start_now(ib);

	if (!dcp_iboot_s2r_suspend_via_firmware() || !ib || !ib->coproc ||
	    IS_ERR_OR_NULL(dcp->rtk)) {
		if (ib && !dcp_iboot_s2r_suspend_via_firmware())
			dcp_iboot_s2idle_suspend(ib);
		dcp->sleep_fw_runs = true;
		return 0;
	}

	if (ib->s2r_stopped)
		return 0;

	disp = &ib->disp;
	if (ib->drm.mode_config.poll_enabled)
		drm_kms_helper_poll_disable(&ib->drm);
	cancel_delayed_work_sync(&ib->av_work);
	ib->s2r_was_ready = READ_ONCE(ib->ready);
	dcp_iboot_kms_suspend(ib);

	ret = dcp_iboot_s2r_audio_idle(dcp);
	if (ret) {
		dev_warn(dcp->dev, "iBoot DCP S2R: audio DMA busy (%d)\n", ret);
		goto err_poll;
	}

	mutex_lock(&ib->lock);
	if (disp->hpd) {
		ret = dcp_iboot_s2r_dptx_disconnect(disp);
		if (ret)
			dev_warn(dcp->dev, "iBoot DCP S2R: DPTX disconnect failed: %d\n", ret);
		else
			disp->hpd = 0;
	}
	if (ib->powered || ib->pipe_off_pending) {
		ret = dcp_iboot_s2r_set_power(dcp, false);
		if (ret)
			dev_warn(dcp->dev, "iBoot DCP S2R: set_power(0) failed: %d\n", ret);
		else
			dcp_iboot_direct_power_off_locked(ib);
	}
	ib->mode_set = false;
	ib->dp_release_pending = false;
	if (disp->phy && disp->phy->deactivate)
		disp->phy->deactivate(disp);
	/*
	 * Link teardown has run; mark inherited HDMI for explicit recovery even
	 * if DPTX disconnect failed partway (e.g., release succeeded, HPD-low
	 * failed) so neither refused stop nor resume treats stale modes as live.
	 */
	if (disp->hdmi) {
		ib->hdmi_link_needs_recovery = true;
		ib->hdmi_reprobe_count = 0;
		ib->nr_tmodes = 0;
		ib->nr_cmodes = 0;
	}
	mutex_unlock(&ib->lock);
	dcp_iboot_direct_reap(ib);

	dcp_iboot_s2r_rtkit_quiesce(dcp->rtk);

	/* Mark display DARTs dark while the coprocessor still holds power. */
	dcp_iboot_s2r_darts_dark(ib, true);

	ctrl = ib->coproc + DCP_IBOOT_CPU_CONTROL;
	ret = dcp_iboot_s2r_rtkit_stop(dcp->rtk, ctrl);
	dev_info(dcp->dev, "iBoot DCP S2R stop: ret=%d\n", ret);
	if (ret) {
		dcp_iboot_s2r_rtkit_return(dcp->rtk, ctrl);
		dcp_iboot_s2r_darts_dark(ib, false);
		if (ret > 0)
			ret = -EBUSY;
		goto err_poll;
	}

	cancel_delayed_work_sync(&ib->av_work);
	ib->s2r_stopped = true;
	return 0;

err_poll:
	if (ib->s2r_was_ready) {
		WRITE_ONCE(ib->ready, true);
		dcp_iboot_direct_restore(ib);
		if (ib->disp.usbc || ib->disp.hdmi)
			dcp_iboot_hpd_event(ib);
	}
	if (ib->drm.mode_config.poll_enabled)
		drm_kms_helper_poll_enable(&ib->drm);
	return ret;
}

int dcp_iboot_resume(struct apple_dcp *dcp)
{
	struct dcp_iboot *ib = dcp->iboot;
	int ret;

	if (ib)
		dcp_iboot_s2idle_resume(ib);
	if (!ib || !ib->s2r_stopped)
		return 0;

	if (ib->dormant) {
		if (!pm_resume_via_firmware() || !ib->coproc_psd ||
		    !ib->coproc || IS_ERR_OR_NULL(dcp->rtk))
			return 0;
		if ((readl(ib->coproc_psd + 0x80) & 7) ||
		    !(readl(ib->coproc + DCP_IBOOT_CPU_CONTROL) &
		      DCP_IBOOT_CPU_CONTROL_RUN))
			return 0;
		dcp_iboot_darts_dark(ib, false);
		ret = apple_rtkit_sleep_return(dcp->rtk,
					       ib->coproc + DCP_IBOOT_CPU_CONTROL);
		dev_info(dcp->dev, "dormant iBoot DCP S2R resume: ret=%d\n", ret);
		if (!ret)
			ib->s2r_stopped = false;
		else
			dcp_iboot_darts_dark(ib, true);
		return 0;
	}

	if (dcp_iboot_s2r_resume_via_firmware() && ib->coproc_psd) {
		u32 psd = readl(ib->coproc_psd + 0x80);

		if (psd & 7) {
			dev_warn(dcp->dev, "iBoot DCP S2R resume: coproc PSD gated (%#x); keeping stopped\n",
				 psd);
			return 0;
		}
	}

	if (dcp_iboot_s2r_resume_via_firmware()) {
		dcp_iboot_s2r_darts_dark(ib, false);
		t8152_hdmi_port_reset(&ib->disp);
	}
	ret = dcp_iboot_s2r_rtkit_return(dcp->rtk,
					 ib->coproc + DCP_IBOOT_CPU_CONTROL);
	dev_info(dcp->dev, "iBoot DCP S2R resume: ret=%d\n", ret);
	if (!ret) {
		ib->s2r_stopped = false;
		if (ib->s2r_was_ready) {
			WRITE_ONCE(ib->ready, true);
			if (ib->disp.usbc || ib->disp.hdmi)
				dcp_iboot_hpd_event(ib);
		}
		if (ib->drm.mode_config.poll_enabled)
			drm_kms_helper_poll_enable(&ib->drm);
	} else if (dcp_iboot_s2r_resume_via_firmware()) {
		dcp_iboot_s2r_darts_dark(ib, true);
	}
	return 0;
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/device.h>
#include <kunit/test.h>

struct iomfb_iboot_detach_race {
	struct work_struct work;
	struct dcp_iboot *ib;
	struct apple_dcp_afkep *ep;
	struct completion started;
};

static void iomfb_iboot_detach_race_work(struct work_struct *work)
{
	struct iomfb_iboot_detach_race *race =
		container_of(work, struct iomfb_iboot_detach_race, work);
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);

	complete(&race->started);
	/*
	 * Wait until dcp_iboot_detach() enters afk_quiesce(dptx_controller_ep),
	 * which sets ep->stopping before draining ep->wq.
	 */
	while (!READ_ONCE(race->ep->stopping) && time_before(jiffies, deadline))
		usleep_range(500, 1000);
	dcp_iboot_av_started(race->ib);
}

/*
 * dcp_iboot_detach() must drain and disable ib->av_work after quiescing
 * dcp->dptx_controller_ep so an in-flight DPAV callback on that endpoint's
 * workqueue cannot re-arm ib->av_work to run after teardown frees ib.
 */
static void iomfb_iboot_detach_drains_and_disables_av_work_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	struct apple_dcp_afkep *ctrl_ep =
		kunit_kzalloc(test, sizeof(*ctrl_ep), GFP_KERNEL);
	struct iomfb_iboot_detach_race race = {};
	bool pending;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);
	KUNIT_ASSERT_NOT_NULL(test, ctrl_ep);

	ib->dcp = dcp;
	WRITE_ONCE(dcp->iboot, ib);
	INIT_DELAYED_WORK(&ib->av_work, dcp_iboot_av_work);

	ctrl_ep->dcp = dcp;
	afk_ep_init_state(ctrl_ep);
	ctrl_ep->wq = alloc_ordered_workqueue("kunit-iboot-dpav", 0);
	KUNIT_ASSERT_NOT_NULL(test, ctrl_ep->wq);
	dcp->dptx_controller_ep = ctrl_ep;

	race.ib = ib;
	race.ep = ctrl_ep;
	init_completion(&race.started);
	INIT_WORK(&race.work, iomfb_iboot_detach_race_work);

	KUNIT_ASSERT_TRUE(test, queue_work(ctrl_ep->wq, &race.work));
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&race.started, 2 * HZ),
			0UL);

	dcp_iboot_detach(ib);

	pending = delayed_work_pending(&ib->av_work);
	KUNIT_EXPECT_FALSE(test, pending);
	if (pending)
		cancel_delayed_work_sync(&ib->av_work);

	/* Post-detach calls must not re-arm av_work. */
	dcp_iboot_av_started(ib);
	pending = delayed_work_pending(&ib->av_work);
	KUNIT_EXPECT_FALSE(test, pending);
	if (pending)
		cancel_delayed_work_sync(&ib->av_work);
}

/*
 * Once dcp->quiescing is set, dcp_iboot_dpav_init() must not arm ib->av_work.
 */
static void iomfb_iboot_dpav_init_skips_when_quiescing_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	struct apple_dcp_afkep *ctrl_ep =
		kunit_kzalloc(test, sizeof(*ctrl_ep), GFP_KERNEL);
	bool pending;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);
	KUNIT_ASSERT_NOT_NULL(test, ctrl_ep);

	ib->dcp = dcp;
	WRITE_ONCE(dcp->iboot, ib);
	INIT_DELAYED_WORK(&ib->av_work, dcp_iboot_av_work);
	ctrl_ep->dcp = dcp;
	ctrl_ep->services[0].ep = ctrl_ep;

	WRITE_ONCE(dcp->quiescing, true);
	dcp_iboot_dpav_init(&ctrl_ep->services[0], "dcpav-video-interface",
			    NULL, 0);

	pending = delayed_work_pending(&ib->av_work);
	KUNIT_EXPECT_FALSE(test, pending);
	if (pending)
		cancel_delayed_work_sync(&ib->av_work);
}

static struct dcp_iboot *iomfb_iboot_s2r_test_ib;

static bool iomfb_iboot_s2r_via_fw_stub(void)
{
	return true;
}

static int iomfb_iboot_s2r_audio_idle_stub(struct apple_dcp *dcp)
{
	return 0;
}

static void iomfb_iboot_s2r_rtkit_quiesce_arm_av_stub(struct apple_rtkit *rtk)
{
	/* Simulate a late DPAV announcement flushed from RTKit RX. */
	dcp_iboot_av_started(iomfb_iboot_s2r_test_ib);
}

static void iomfb_iboot_s2r_darts_dark_stub(struct dcp_iboot *ib, bool dark)
{
}

static int iomfb_iboot_s2r_rtkit_stop_stub(struct apple_rtkit *rtk,
					   void __iomem *ctrl)
{
	return 0;
}

/*
 * dcp_iboot_suspend() must cancel any ib->av_work armed during RTKit RX
 * quiesce, without permanently disabling av_work across resume.
 */
static void iomfb_iboot_suspend_cancels_late_av_work_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "iomfb-iboot-s2r");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	bool pending;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);

	dcp->dev = dev;
	dcp->iboot = ib;
	/* Non-NULL sentinels; all MMIO/RTKit calls are stubbed below. */
	dcp->rtk = (struct apple_rtkit *)ib;
	ib->dcp = dcp;
	ib->coproc = (__force void __iomem *)ib;
	mutex_init(&ib->lock);
	INIT_DELAYED_WORK(&ib->av_work, dcp_iboot_av_work);

	iomfb_iboot_s2r_test_ib = ib;
	kunit_activate_static_stub(test, dcp_iboot_s2r_suspend_via_firmware,
				   iomfb_iboot_s2r_via_fw_stub);
	kunit_activate_static_stub(test, dcp_iboot_s2r_audio_idle,
				   iomfb_iboot_s2r_audio_idle_stub);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_quiesce,
				   iomfb_iboot_s2r_rtkit_quiesce_arm_av_stub);
	kunit_activate_static_stub(test, dcp_iboot_s2r_darts_dark,
				   iomfb_iboot_s2r_darts_dark_stub);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_stop,
				   iomfb_iboot_s2r_rtkit_stop_stub);

	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	iomfb_iboot_s2r_test_ib = NULL;

	pending = delayed_work_pending(&ib->av_work);
	KUNIT_EXPECT_FALSE(test, pending);
	if (pending)
		cancel_delayed_work_sync(&ib->av_work);

	/* Suspend must not permanently disable av_work for future resume. */
	dcp_iboot_av_started(ib);
	pending = delayed_work_pending(&ib->av_work);
	KUNIT_EXPECT_TRUE(test, pending);
	if (pending)
		cancel_delayed_work_sync(&ib->av_work);
}

static void iboot_hdr_announcement_test(struct kunit *test)
{
	static const char * const reject[] = {
		NULL, "dispext0:dcpdp-service-epic:0", "dispext0:dcpav-service-epic:1",
		"dispext0:dcpav-service-epic", "dispext0:dcpav-service-epic:0x",
		"disp0:dcpav-service-epic:0", "dispext:dcpav-service-epic:0",
		"dispext01:dcpav-service-epic:0", "dispext-1:dcpav-service-epic:0",
		"dispext123:dcpav-service-epic:0", "dcpav-service-epic",
	};
	const char *av = "dispext0:dcpav-service-epic:0";
	const struct apple_epic_service_ops *ops = &iboot_hdr_announced_ops;
	struct apple_dcp_afkep *ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_epic_service *a, *b;

	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	afk_ep_init_state(ep);
	spin_lock_init(&dcp->hdr.lock);
	ep->dcp = dcp;
	ep->endpoint = DPAVSERV_ENDPOINT;
	ep->wire_v2 = true;
	dcp->hw.afk_announced_names = true;
	a = &ep->services[0];
	b = &ep->services[1];

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(a, ep, ops, 1));
	KUNIT_ASSERT_EQ(test, ops->prepare(a, av, NULL, -1), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->hdr.service, NULL);
	afk_service_publish(a);
	ops->init(a, av, NULL, -1);
	KUNIT_ASSERT_PTR_EQ(test, dcp->hdr.service, a);

	/* A rejected sibling cannot supersede or unbind a working service. */
	for (int i = 0; i < ARRAY_SIZE(reject); i++) {
		KUNIT_ASSERT_TRUE(test, afk_service_reinit(b, ep, ops, 3));
		KUNIT_EXPECT_EQ(test, ops->prepare(b, reject[i], NULL, -1), -EOPNOTSUPP);
		afk_service_discard(b);
		KUNIT_EXPECT_PTR_EQ(test, dcp->hdr.service, a);
	}
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(b, ep, ops, 5));
	ep->endpoint = DPAV_CTRL_ENDPOINT;
	KUNIT_EXPECT_EQ(test, ops->prepare(b, av, NULL, -1), -EOPNOTSUPP);
	ep->endpoint = DPAVSERV_ENDPOINT;
	dcp->hw.afk_announced_names = false;
	KUNIT_EXPECT_EQ(test, ops->prepare(b, av, NULL, -1), -EOPNOTSUPP);
	dcp->hw.afk_announced_names = true;
	KUNIT_EXPECT_EQ(test, ops->prepare(b, "dispext1:dcpav-service-epic:0", NULL, -1), 0);
	KUNIT_ASSERT_EQ(test, ops->prepare(b, av, NULL, -1), 0);
	KUNIT_ASSERT_TRUE(test, afk_service_supersede(a, ops, 5));
	afk_service_publish(b);
	ops->init(b, av, NULL, -1);
	KUNIT_EXPECT_PTR_EQ(test, dcp->hdr.service, b);
	KUNIT_EXPECT_EQ(test, a->users, 0U);
	ops->teardown(a);
	KUNIT_EXPECT_PTR_EQ(test, dcp->hdr.service, b);
	ops->teardown(b);
	KUNIT_EXPECT_PTR_EQ(test, dcp->hdr.service, NULL);
	KUNIT_EXPECT_EQ(test, b->users, 0U);
}

static void iboot_hdr_provider_test(struct kunit *test)
{
	const char *name = "dcpav-service-epic";

	KUNIT_EXPECT_TRUE(test, iboot_hdr_provider(name, "DCPDP13Service", 0));
	KUNIT_EXPECT_TRUE(test, iboot_hdr_provider(name, "DCPDPService", 0));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_provider(name, "DCPDPService", 1));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_provider(name, "AppleDCPPS190", 0));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_provider(name, NULL, 0));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_provider("dcpav-video-interface",
						    "DCPDPService", 0));
}

static unsigned int iomfb_iboot_s2idle_offs, iomfb_iboot_s2idle_ons;
static int iomfb_iboot_s2idle_ret;

static bool iomfb_iboot_s2r_not_via_fw_stub(void)
{
	return false;
}

static int iomfb_iboot_s2idle_kms_stub(struct dcp_iboot *ib, bool off)
{
	if (off)
		iomfb_iboot_s2idle_offs++;
	else
		iomfb_iboot_s2idle_ons++;
	return iomfb_iboot_s2idle_ret;
}

/*
 * A sleep without the firmware turns the display off and restores it once at
 * the wake; a resume without such a suspend leaves it alone.
 */
static void iomfb_iboot_s2idle_restores_display_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "iomfb-iboot-s2idle");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);

	dcp->dev = dev;
	dcp->iboot = ib;
	ib->dcp = dcp;
	iomfb_iboot_s2idle_offs = 0;
	iomfb_iboot_s2idle_ons = 0;
	iomfb_iboot_s2idle_ret = 0;
	kunit_activate_static_stub(test, dcp_iboot_s2r_suspend_via_firmware,
				   iomfb_iboot_s2r_not_via_fw_stub);
	kunit_activate_static_stub(test, dcp_iboot_s2idle_kms,
				   iomfb_iboot_s2idle_kms_stub);

	/* No DRM device registered: nothing to turn off. */
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_offs, 0U);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_ons, 0U);

	WRITE_ONCE(ib->ready, true);
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_offs, 1U);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_ons, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->sleep_fw_runs);
	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_ons, 1U);
	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_ons, 1U);

	/* A display that cannot be turned off neither blocks the sleep nor is restored. */
	iomfb_iboot_s2idle_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_offs, 2U);
	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	KUNIT_EXPECT_EQ(test, iomfb_iboot_s2idle_ons, 1U);
}

static struct kunit_case iomfb_iboot_test_cases[] = {
	KUNIT_CASE(iboot_hdr_provider_test),
	KUNIT_CASE(iboot_hdr_announcement_test),
	KUNIT_CASE(iomfb_iboot_detach_drains_and_disables_av_work_test),
	KUNIT_CASE(iomfb_iboot_dpav_init_skips_when_quiescing_test),
	KUNIT_CASE(iomfb_iboot_suspend_cancels_late_av_work_test),
	KUNIT_CASE(iomfb_iboot_s2idle_restores_display_test),
	{}
};

static struct kunit_suite iomfb_iboot_test_suite = {
	.name = "apple-dcp-iomfb-iboot",
	.test_cases = iomfb_iboot_test_cases,
};

kunit_test_suite(iomfb_iboot_test_suite);
#endif

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) && \
	IS_ENABLED(CONFIG_IOMMU_API) && !defined(MODULE)
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/dma-mapping.h>

struct iomfb_iboot_fake_iommu {
	struct iommu_domain dom;
	bool all_busy;
	dma_addr_t busy_start;
	dma_addr_t busy_end;
	unsigned int map_calls;
	unsigned int fail_after_maps;
	int last_prot;
	dma_addr_t last_iova;
	size_t mapped_bytes;
	size_t unmapped_bytes;
};

static phys_addr_t iomfb_iboot_fake_iova_to_phys(struct iommu_domain *dom,
						 dma_addr_t iova)
{
	struct iomfb_iboot_fake_iommu *f =
		container_of(dom, struct iomfb_iboot_fake_iommu, dom);

	if (f->all_busy)
		return (phys_addr_t)SZ_16K;
	if (f->busy_end > f->busy_start &&
	    iova >= f->busy_start && iova < f->busy_end)
		return (phys_addr_t)SZ_16K;
	return 0;
}

static int iomfb_iboot_fake_map_pages(struct iommu_domain *dom,
				      unsigned long iova, phys_addr_t paddr,
				      size_t pgsize, size_t pgcount, int prot,
				      gfp_t gfp, size_t *mapped)
{
	struct iomfb_iboot_fake_iommu *f =
		container_of(dom, struct iomfb_iboot_fake_iommu, dom);

	f->map_calls++;
	f->last_prot = prot;
	f->last_iova = iova;
	if (f->fail_after_maps && f->map_calls > f->fail_after_maps)
		return -ENOMEM;
	*mapped = pgsize * pgcount;
	f->mapped_bytes += *mapped;
	return 0;
}

static size_t iomfb_iboot_fake_unmap_pages(struct iommu_domain *dom,
					   unsigned long iova, size_t pgsize,
					   size_t pgcount,
					   struct iommu_iotlb_gather *gather)
{
	struct iomfb_iboot_fake_iommu *f =
		container_of(dom, struct iomfb_iboot_fake_iommu, dom);
	size_t len = pgsize * pgcount;

	f->unmapped_bytes += len;
	return len;
}

static const struct iommu_domain_ops iomfb_iboot_fake_iommu_ops = {
	.iova_to_phys = iomfb_iboot_fake_iova_to_phys,
	.map_pages = iomfb_iboot_fake_map_pages,
	.unmap_pages = iomfb_iboot_fake_unmap_pages,
};

static void iomfb_iboot_scan_size_test(struct kunit *test)
{
	struct iboot_timing_mode valid_only[1] = {
		{
			/* Non-16-pixel-aligned >4K mode needs 64-byte pitch. */
			.valid = cpu_to_le32(1),
			.width = cpu_to_le32(4098),
			.height = cpu_to_le32(2160),
		},
	};
	struct iboot_timing_mode tmodes[4] = {
		{
			/* Invalid entry with huge dimensions must be ignored. */
			.valid = cpu_to_le32(0),
			.width = cpu_to_le32(16384),
			.height = cpu_to_le32(16384),
		},
		{
			/* Non-16-pixel-aligned >4K mode needs 64-byte pitch. */
			.valid = cpu_to_le32(1),
			.width = cpu_to_le32(4098),
			.height = cpu_to_le32(2160),
		},
		{
			/* Overflowing pitch must be skipped safely. */
			.valid = cpu_to_le32(1),
			.width = cpu_to_le32(0x80000000U),
			.height = cpu_to_le32(0x80000000U),
		},
		{
			/* Pitch <= U32_MAX but size > SSIZE_MAX must be skipped. */
			.valid = cpu_to_le32(1),
			.width = cpu_to_le32(0x3fffffffU),
			.height = cpu_to_le32(U32_MAX),
		},
	};
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	size_t expected_min = (size_t)ALIGN(4098ULL * 4, 64) * 2160;
	size_t size = 0;

	KUNIT_ASSERT_NOT_NULL(test, ib);

	/* Valid non-16-aligned >4K mode must include 64-byte pitch padding. */
	ib->tmodes = valid_only;
	ib->nr_tmodes = ARRAY_SIZE(valid_only);
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_size(ib, 1280, 720, 1280 * 4, &size),
			0);
	KUNIT_EXPECT_GE(test, size, expected_min);
	KUNIT_EXPECT_TRUE(test, IS_ALIGNED(size, max_t(size_t, PAGE_SIZE, SZ_16K)));

	ib->tmodes = tmodes;
	ib->nr_tmodes = ARRAY_SIZE(tmodes);

	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_size(ib, 1280, 720, 1280 * 4, &size),
			0);
	KUNIT_EXPECT_GE(test, size, expected_min);
	KUNIT_EXPECT_LT(test, size, (size_t)SZ_64M);
	KUNIT_EXPECT_TRUE(test, IS_ALIGNED(size, max_t(size_t, PAGE_SIZE, SZ_16K)));

	/* Invalid boot framebuffer geometry must be rejected. */
	KUNIT_EXPECT_EQ(test, dcp_iboot_scan_size(ib, 0, 720, 1280 * 4, &size), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_size(ib, 1280, 720, 1280 * 4 - 4, &size),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_size(ib, 1280, U32_MAX, U32_MAX, &size),
			-EINVAL);
}

static void iomfb_iboot_scan_alloc_cleanup_test(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "iomfb-iboot-scan");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	struct iomfb_iboot_fake_iommu *iommu =
		kunit_kzalloc(test, sizeof(*iommu), GFP_KERNEL);
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);
	KUNIT_ASSERT_NOT_NULL(test, iommu);
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64)), 0);

	dcp->dev = dev;
	ib->dcp = dcp;
	iommu->dom.type = IOMMU_DOMAIN_UNMANAGED;
	iommu->dom.ops = &iomfb_iboot_fake_iommu_ops;
	iommu->dom.pgsize_bitmap = PAGE_SIZE | SZ_16K;
	iommu->dom.geometry.aperture_end = ~0ULL;
	ib->scanout_dom = &iommu->dom;

	/* Failure finding a free DVA must unwind vmap and coherent DMA. */
	iommu->all_busy = true;
	ret = dcp_iboot_scan_alloc(ib, 0, SZ_16K);
	KUNIT_EXPECT_EQ(test, ret, -ENOSPC);
	KUNIT_EXPECT_NULL(test, ib->scan_wc[0]);
	KUNIT_EXPECT_NULL(test, ib->scan[0].cpu);
	KUNIT_EXPECT_EQ(test, ib->scan[0].size, (size_t)0);
	KUNIT_EXPECT_EQ(test, ib->scan_dva[0], (dma_addr_t)0);

	/* Clean up any leaked state from an unpatched failure before case 2. */
	if (ib->scan_wc[0]) {
		vunmap(ib->scan_wc[0]);
		ib->scan_wc[0] = NULL;
	}
	if (ib->scan[0].cpu) {
		dma_free_coherent(dev, ib->scan[0].size, ib->scan[0].cpu,
				  ib->scan[0].iova);
		memset(&ib->scan[0], 0, sizeof(ib->scan[0]));
	}

	/* Failure allocating buffer 1 must roll back buffer 0 completely. */
	iommu->all_busy = false;
	iommu->map_calls = 0;
	iommu->mapped_bytes = 0;
	iommu->unmapped_bytes = 0;
	iommu->fail_after_maps = 1;
	ret = dcp_iboot_scan_alloc_all(ib, SZ_16K);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_EQ(test, ib->scan_dva[0], (dma_addr_t)0);
	KUNIT_EXPECT_NULL(test, ib->scan_wc[0]);
	KUNIT_EXPECT_NULL(test, ib->scan[0].cpu);
	KUNIT_EXPECT_EQ(test, ib->scan[0].size, (size_t)0);
	KUNIT_EXPECT_EQ(test, iommu->unmapped_bytes, iommu->mapped_bytes);

	/* Clean up any leaked state from an unpatched failure. */
	for (int i = 0; i < ARRAY_SIZE(ib->scan); i++) {
		if (ib->scan_dva[i]) {
			iommu_unmap(ib->scanout_dom, ib->scan_dva[i],
				    ib->scan[i].size);
			ib->scan_dva[i] = 0;
		}
		if (ib->scan_wc[i]) {
			vunmap(ib->scan_wc[i]);
			ib->scan_wc[i] = NULL;
		}
		if (ib->scan[i].cpu) {
			dma_free_coherent(dev, ib->scan[i].size,
					  ib->scan[i].cpu, ib->scan[i].iova);
			memset(&ib->scan[i], 0, sizeof(ib->scan[i]));
		}
	}
}

static void iomfb_iboot_scan_map_sgt_test(struct kunit *test)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	const unsigned int order = get_order(step);
	struct device *dev = kunit_device_register(test, "iomfb-iboot-direct");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);
	struct iomfb_iboot_fake_iommu *iommu =
		kunit_kzalloc(test, sizeof(*iommu), GFP_KERNEL);
	struct page *p0, *p1;
	struct sg_table sgt = {};
	dma_addr_t dva = 0, max_dva;
	int ret;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ib);
	KUNIT_ASSERT_NOT_NULL(test, iommu);

	p0 = alloc_pages(GFP_KERNEL, order);
	p1 = alloc_pages(GFP_KERNEL, order);
	KUNIT_ASSERT_NOT_NULL(test, p0);
	if (!p1) {
		__free_pages(p0, order);
		KUNIT_FAIL(test, "alloc_pages failed");
		return;
	}

	dcp->dev = dev;
	ib->dcp = dcp;
	iommu->dom.type = IOMMU_DOMAIN_UNMANAGED;
	iommu->dom.ops = &iomfb_iboot_fake_iommu_ops;
	iommu->dom.pgsize_bitmap = step;
	iommu->dom.geometry.aperture_start = 0x10800000000ULL;
	iommu->dom.geometry.aperture_end = 0x10fffffffffULL;
	ib->scanout_dom = &iommu->dom;

	/* 1. Valid 16 KiB-aligned single-entry sgt: clamped to aperture, RO+CACHE. */
	ret = sg_alloc_table(&sgt, 1, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	sg_set_page(sgt.sgl, p0, step, 0);

	max_dva = ALIGN_DOWN(iommu->dom.geometry.aperture_end - (step - 1), step);
	ret = dcp_iboot_scan_map_sgt(ib, &sgt, step, 0x40000, &dva);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, dva, max_dva);
	KUNIT_EXPECT_EQ(test, iommu->last_prot, IOMMU_READ | IOMMU_CACHE);
	KUNIT_EXPECT_EQ(test, iommu->mapped_bytes, step);

	dcp_iboot_scan_unmap(ib, dva, step);
	KUNIT_EXPECT_EQ(test, iommu->unmapped_bytes, step);

	/* 2. Occupied DART range at max_dva must step down below busy pages. */
	iommu->busy_start = max_dva;
	iommu->busy_end = max_dva + step;
	dva = 0;
	ret = dcp_iboot_scan_map_sgt(ib, &sgt, step, max_dva, &dva);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, dva, max_dva - step);
	dcp_iboot_scan_unmap(ib, dva, step);
	iommu->busy_start = 0;
	iommu->busy_end = 0;

	/* 3. Validation rejects unaligned size, length mismatch, and bad offset. */
	iommu->map_calls = 0;
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_map_sgt(ib, &sgt, step - 64, max_dva, &dva),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_map_sgt(ib, &sgt, step * 2, max_dva, &dva),
			-EINVAL);
	sgt.sgl->offset = 64;
	KUNIT_EXPECT_EQ(test,
			dcp_iboot_scan_map_sgt(ib, &sgt, step, max_dva, &dva),
			-EINVAL);
	sgt.sgl->offset = 0;
	KUNIT_EXPECT_EQ(test, iommu->map_calls, 0U);
	sg_free_table(&sgt);

	/* 4. Mid-mapping failure unwinds already-mapped pages cleanly. */
	ret = sg_alloc_table(&sgt, 2, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* Ensure non-contiguous order so iommu_map_sg() issues two map calls. */
	if (page_to_phys(p1) == page_to_phys(p0) + step) {
		sg_set_page(&sgt.sgl[0], p1, step, 0);
		sg_set_page(&sgt.sgl[1], p0, step, 0);
	} else {
		sg_set_page(&sgt.sgl[0], p0, step, 0);
		sg_set_page(&sgt.sgl[1], p1, step, 0);
	}
	iommu->map_calls = 0;
	iommu->mapped_bytes = 0;
	iommu->unmapped_bytes = 0;
	iommu->fail_after_maps = 1;
	dva = 0xdeadbeef;
	ret = dcp_iboot_scan_map_sgt(ib, &sgt, step * 2, max_dva, &dva);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_EQ(test, dva, (dma_addr_t)0xdeadbeef);
	KUNIT_EXPECT_EQ(test, iommu->unmapped_bytes, iommu->mapped_bytes);

	sg_free_table(&sgt);
	__free_pages(p1, order);
	__free_pages(p0, order);
}

static struct kunit_case iomfb_iboot_scan_test_cases[] = {
	KUNIT_CASE(iomfb_iboot_scan_size_test),
	KUNIT_CASE(iomfb_iboot_scan_alloc_cleanup_test),
	KUNIT_CASE(iomfb_iboot_scan_map_sgt_test),
	{}
};

static struct kunit_suite iomfb_iboot_scan_test_suite = {
	.name = "apple-dcp-iomfb-iboot-scan",
	.test_cases = iomfb_iboot_scan_test_cases,
};

kunit_test_suite(iomfb_iboot_scan_test_suite);
#endif
