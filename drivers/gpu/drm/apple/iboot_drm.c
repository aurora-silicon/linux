// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KMS of a DCP driven through the iBoot interface (DCP_FIRMWARE_IBOOT): a DRM
 * device of its own per DCP with one primary plane, CRTC, encoder and
 * connector. The firmware only takes width, height and refresh rate for a
 * mode and picks the timing itself; the modes come from the sink's EDID, or
 * from the firmware's list built with CVT.
 *
 * Compatible linear XRGB8888/ARGB8888 framebuffers are mapped directly into
 * the display pipe's DART and handed to SET_SURFACE without a CPU copy; other
 * framebuffers fall back to copying into the persistent scanout buffers.
 * Because changing modes while scanning a smaller or transient framebuffer
 * triggers IOMFB axi_rd_err in the firmware, every modeset, power-off, link
 * teardown, suspend, and detach parks the pipe back onto the persistent
 * max-mode-sized static scanout buffer and waits for it to latch before
 * proceeding. There is no vblank interrupt.
 */

#include <kunit/static_stub.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/iosys-map.h>
#include <linux/libnvdimm.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/scatterlist.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/vmalloc.h>

#include <drm/clients/drm_fbdev_helper.h>
#include <drm/display/drm_dp_helper.h>
#include <drm/display/drm_hdcp_helper.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_crtc_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_dumb_buffers.h>
#include <drm/drm_edid.h>
#include <drm/drm_fbdev_dma.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_prime.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_vblank.h>
#include <drm/drm_vblank_helper.h>

#include "av.h"
#include "cec.h"
#include "dcp-hdcp-drv.h"
#include "dcp-internal.h"
#include "dcp-hdr-metadata.h"
#include "ibootep.h"
#include "iomfb_iboot.h"
#include "iomfb_internal.h"
#include "t8152_display.h"

MODULE_IMPORT_NS("DMA_BUF");

struct dcp_iboot_gem_object {
	struct drm_gem_dma_object base;
	/* Write-combined kernel mapping for native buffers (pipe is non-coherent). */
	void *wc_vaddr;
};

static inline struct dcp_iboot_gem_object *
to_dcp_iboot_gem_obj(struct drm_gem_object *obj)
{
	return container_of(to_drm_gem_dma_obj(obj), struct dcp_iboot_gem_object,
			    base);
}

static void iboot_gem_free(struct drm_gem_object *obj)
{
	struct dcp_iboot_gem_object *iobj = to_dcp_iboot_gem_obj(obj);

	if (iobj->wc_vaddr) {
		vunmap(iobj->wc_vaddr);
		iobj->wc_vaddr = NULL;
	}
	drm_gem_dma_object_free(obj);
}

static int iboot_gem_vmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	struct dcp_iboot_gem_object *iobj = to_dcp_iboot_gem_obj(obj);
	struct drm_gem_dma_object *dma_obj = &iobj->base;
	struct sg_table sgt;
	void *wc;
	int ret;

	if (drm_gem_is_imported(obj))
		return dma_buf_vmap(obj->import_attach->dmabuf, map);

	dma_resv_assert_held(obj->resv);
	if (!iobj->wc_vaddr) {
		ret = dma_get_sgtable(drm_dev_dma_dev(obj->dev), &sgt,
				      dma_obj->vaddr, dma_obj->dma_addr,
				      obj->size);
		if (ret)
			return ret;
		wc = dcp_iboot_vmap_wc(&sgt);
		sg_free_table(&sgt);
		if (!wc)
			return -ENOMEM;
		iobj->wc_vaddr = wc;
	}
	iosys_map_set_vaddr(map, iobj->wc_vaddr);
	return 0;
}

static void iboot_gem_vunmap(struct drm_gem_object *obj, struct iosys_map *map)
{
	if (drm_gem_is_imported(obj))
		dma_buf_vunmap(obj->import_attach->dmabuf, map);
}

static int iboot_gem_mmap(struct drm_gem_object *obj,
			  struct vm_area_struct *vma)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);
	struct sg_page_iter iter;
	struct sg_table sgt;
	struct page **pages;
	unsigned int count = 0, n = 0;
	int ret;

	if (drm_gem_is_imported(obj)) {
		vma->vm_private_data = NULL;
		vma->vm_ops = NULL;
		ret = dma_buf_mmap(obj->import_attach->dmabuf, vma, 0);
		if (!ret)
			drm_gem_object_put(obj);
		return ret;
	}

	if (vma_is_cow_mapping(vma))
		return -EINVAL;

	/*
	 * The DCP device is dma-coherent so dma_mmap_wc() maps cacheable,
	 * whereas the T8152 display pipe does not snoop CPU caches. Map the
	 * backing pages write-combined directly so userspace writes reach
	 * memory without per-frame CPU cache maintenance.
	 */
	vma->vm_pgoff -= drm_vma_node_start(&obj->vma_node);
	vm_flags_mod(vma, VM_DONTDUMP | VM_DONTEXPAND, VM_PFNMAP);
	vma->vm_page_prot = pgprot_writecombine(vma_get_page_prot(vma));

	ret = dma_get_sgtable(drm_dev_dma_dev(obj->dev), &sgt, dma_obj->vaddr,
			      dma_obj->dma_addr, obj->size);
	if (ret)
		return ret;

	for_each_sgtable_page(&sgt, &iter, 0)
		count++;
	if (!count) {
		sg_free_table(&sgt);
		return -EINVAL;
	}
	pages = kvmalloc_array(count, sizeof(*pages), GFP_KERNEL);
	if (!pages) {
		sg_free_table(&sgt);
		return -ENOMEM;
	}
	for_each_sgtable_page(&sgt, &iter, 0)
		pages[n++] = sg_page_iter_page(&iter);

	ret = vm_map_pages(vma, pages, count);
	kvfree(pages);
	sg_free_table(&sgt);
	return ret;
}

static const struct drm_gem_object_funcs iboot_gem_funcs = {
	.free = iboot_gem_free,
	.print_info = drm_gem_dma_object_print_info,
	.get_sg_table = drm_gem_dma_object_get_sg_table,
	.vmap = iboot_gem_vmap,
	.vunmap = iboot_gem_vunmap,
	.mmap = iboot_gem_mmap,
	.vm_ops = &drm_gem_dma_vm_ops,
};

static struct drm_gem_object *iboot_gem_create_object(struct drm_device *drm,
						      size_t size)
{
	struct dcp_iboot_gem_object *iobj;

	static_assert(offsetof(struct dcp_iboot_gem_object, base) == 0);
	iobj = kzalloc_obj(*iobj);
	if (!iobj)
		return ERR_PTR(-ENOMEM);
	iobj->base.base.funcs = &iboot_gem_funcs;
	return &iobj->base.base;
}

static int iboot_gem_dumb_create(struct drm_file *file_priv,
				 struct drm_device *drm,
				 struct drm_mode_create_dumb *args)
{
	const size_t size_align = max_t(size_t, PAGE_SIZE, SZ_16K);
	struct drm_gem_dma_object *dma_obj;
	int ret;

	/*
	 * 64-byte pitch and 16 KiB size alignment so native dumb buffers
	 * satisfy the display pipe and DART directly without CPU copies.
	 */
	ret = drm_mode_size_dumb(drm, args, 64, size_align);
	if (ret)
		return ret;

	dma_obj = drm_gem_dma_create(drm, args->size);
	if (IS_ERR(dma_obj))
		return PTR_ERR(dma_obj);

	/*
	 * Clean the allocation's zero-fill out of CPU caches once before
	 * userspace or fbdev writes through write-combined mappings.
	 */
	arch_wb_cache_pmem(dma_obj->vaddr, dma_obj->base.size);

	ret = drm_gem_handle_create(file_priv, &dma_obj->base, &args->handle);
	drm_gem_object_put(&dma_obj->base);
	return ret;
}

DEFINE_DRM_GEM_DMA_FOPS(dcp_iboot_fops);

/*
 * Distinct from the native IOMFB "apple" driver: iBoot DCPs are separate
 * single-pipe KMS devices with their own modeset and scanout-park rules.
 */
static const struct drm_driver dcp_iboot_drm_driver = {
	DRM_GEM_DMA_DRIVER_OPS_WITH_DUMB_CREATE(iboot_gem_dumb_create),
	DRM_FBDEV_DMA_DRIVER_OPS,
	.gem_create_object = iboot_gem_create_object,
	.name = "apple-dcpib",
	.desc = "Apple DCP (iBoot interface)",
	.major = 1,
	.minor = 0,
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &dcp_iboot_fops,
};

struct dcp_iboot *dcp_iboot_alloc(struct device *dev)
{
	return devm_drm_dev_alloc(dev, &dcp_iboot_drm_driver, struct dcp_iboot, drm);
}

const char *dcp_iboot_driver_name(void)
{
	return dcp_iboot_drm_driver.name;
}

static const u32 dcp_iboot_formats[] = {
	DRM_FORMAT_XRGB8888,
	DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XRGB2101010,
};

static int iboot_refresh(const struct iboot_timing_mode *t)
{
	return ((u64)le32_to_cpu(t->fps) + 0x8000ULL) >> 16;
}

static bool iboot_scanout_fits(const struct dcp_iboot *ib, u32 width, u32 height)
{
	u64 pitch = ALIGN((u64)width * 4, 64);
	u64 size;

	if (!width || !height)
		return false;
	if (pitch > U32_MAX || check_mul_overflow(pitch, (u64)height, &size))
		return false;
	return size <= ib->scan[0].size;
}

/*
 * Whether @t works: the link at the PHY's highest rate must carry it (24 bpp
 * plus about 12% blanking against rate x lanes x 0.8 for 8b/10b); a mode
 * beyond that only blanks the display.
 */
static bool iboot_mode_fits(struct dcp_iboot *ib, const struct iboot_timing_mode *t)
{
	const struct t8152_phy_ops *phy = ib->disp.phy;
	u32 width = le32_to_cpu(t->width);
	u32 height = le32_to_cpu(t->height);
	int refresh = iboot_refresh(t);
	/*
	 * The lanes the firmware may train, as GET_MAX_LANE_COUNT reports them:
	 * the USB-C route's. Not the last training's: a sink that replugs while
	 * the display is off is trained with a single lane.
	 */
	u32 lanes = (phy->max_lane_count ? phy->max_lane_count(&ib->disp) : 4) ?: 2;
	u64 link = (u64)t8152_mode_rate(&ib->disp) * 270000000ULL * lanes * 8 / 10;
	u64 pixels, bw;

	/* Hotplug may return modes larger than the buffers allocated at probe. */
	if (refresh <= 0 || !iboot_scanout_fits(ib, width, height))
		return false;
	if (check_mul_overflow((u64)width * height, (u64)refresh, &pixels) ||
	    check_mul_overflow(pixels, 24ULL * 112ULL, &bw))
		return false;
	return bw / 100 <= link;
}

/* GET_MAX_LINK_RATE uses legacy DPCD codes. UHBR uses a different encoding. */
static bool iboot_dp_rate_valid(u32 rate)
{
	return rate == DP_LINK_BW_1_62 || rate == DP_LINK_BW_2_7 ||
	       rate == DP_LINK_BW_5_4 || rate == DP_LINK_BW_8_1;
}

static bool iboot_dp_lanes_valid(u32 lanes)
{
	return lanes == 1 || lanes == 2 || lanes == 4;
}

/* Use the route available for the next modeset, even after idle training. */
static u32 iboot_dp_rate(const struct t8152_display *disp)
{
	const u8 *caps = disp->dpcd;
	u32 rate;

	if (!disp->phy)
		return 0;
	rate = min_t(u32, t8152_mode_rate(disp), caps[DP_MAX_LINK_RATE]);
	if (caps[DP_DPCD_REV] < DP_DPCD_REV_12)
		return min_t(u32, rate, DP_LINK_BW_2_7);
	if (!drm_dp_tps4_supported(caps))
		return min_t(u32, rate, DP_LINK_BW_5_4);
	return rate;
}

static int iboot_dp_stream_check(struct t8152_display *disp, const struct drm_display_mode *mode,
				 u32 bpp_x16, u32 slices, u32 rate)
{
	const struct t8152_phy_ops *phy = disp->phy;
	const u8 *caps = disp->dpcd;
	unsigned long flags = DRM_DP_BW_OVERHEAD_SSC_REF_CLK;
	u32 lanes, overhead;
	u64 payload, required;

	if (!mode->hdisplay || mode->clock <= 0 || !bpp_x16 || bpp_x16 > 30 * 16)
		return -EINVAL;
	if (!disp->usbc || disp->on_hdmi || disp->hdmi || !phy || !phy->max_lane_count ||
	    !iboot_dp_rate_valid(phy->max_link_rate) ||
	    !iboot_dp_rate_valid(caps[DP_MAX_LINK_RATE]) ||
	    caps[DP_DPCD_REV] < DP_DPCD_REV_10 || caps[DP_DPCD_REV] == 0xff)
		return -ENODATA;

	lanes = phy->max_lane_count(disp);
	if (!iboot_dp_lanes_valid(lanes) || !iboot_dp_lanes_valid(drm_dp_max_lane_count(caps)))
		return -ENODATA;
	lanes = min_t(u32, lanes, drm_dp_max_lane_count(caps));

	payload = drm_dp_max_dprx_data_rate(drm_dp_bw_code_to_link_rate(rate), lanes);
	if (slices)
		flags |= DRM_DP_BW_OVERHEAD_DSC | DRM_DP_BW_OVERHEAD_FEC;
	overhead = drm_dp_bw_overhead(lanes, mode->hdisplay, slices, bpp_x16, flags);
	if (!overhead || check_mul_overflow((u64)mode->clock * bpp_x16, overhead, &required) ||
	    required > payload * 8 * 16 * 1000000)
		return -ENOSPC;
	return 0;
}

static int iboot_dp_check(struct t8152_display *disp, const struct drm_display_mode *mode,
			  u32 bpp_x16)
{
	return iboot_dp_stream_check(disp, mode, bpp_x16, 0, iboot_dp_rate(disp));
}

/* @mode's refresh rate in 16.16, as drm_mode_vrefresh() computes it. */
static u32 iboot_mode_fps(const struct drm_display_mode *mode)
{
	u64 num = mul_u32_u32(mode->clock, 1000) << 16;
	u64 den = mul_u32_u32(mode->htotal, mode->vtotal);

	if (mode->flags & DRM_MODE_FLAG_INTERLACE)
		num *= 2;
	if (mode->flags & DRM_MODE_FLAG_DBLSCAN)
		den *= 2;
	if (mode->vscan > 1)
		den *= mode->vscan;
	return den ? DIV64_U64_ROUND_CLOSEST(num, den) : 0;
}

/*
 * SET_MODE chooses the compressed stream internally. Admit only
 * the observed CTA timing and its eight slices. The firmware logs
 * 0xe0 on HBR2 and 0x100 on HBR3 in sixteenths of a bit per pixel.
 * The encoder reports the same values as 0xe0000 and 0x100000 in Q16.
 */
static bool iboot_dsc_timing(const struct drm_display_mode *mode)
{
	return mode->clock == 1188000 && mode->vscan <= 1 && drm_match_cea_mode(mode) == 118;
}

static u32 iboot_dsc_bpp_x16(u32 rate)
{
	switch (rate) {
	case DP_LINK_BW_5_4:
		return 14 * 16;
	case DP_LINK_BW_8_1:
		return 16 * 16;
	default:
		return 0;
	}
}

static bool iboot_dsc_sink_fits(struct t8152_display *d, const struct drm_display_mode *mode,
				unsigned int slices, unsigned int bpp_x16)
{
	const u8 *caps = d->dsc;
	const u8 rev = caps[DP_DSC_REV - DP_DSC_SUPPORT];
	unsigned int increment = drm_dp_dsc_sink_bpp_incr(caps);
	int throughput;

	if (d->dpcd[DP_DPCD_REV] < DP_DPCD_REV_14 || drm_dp_is_branch(d->dpcd) ||
	    !drm_dp_sink_supports_dsc(caps) || !drm_dp_sink_supports_fec(d->fec) ||
	    (rev & DP_DSC_MAJOR_MASK) != 1 || (rev >> DP_DSC_MINOR_SHIFT) != 2 ||
	    !drm_dp_dsc_sink_supports_format(caps, DP_DSC_RGB) ||
	    !(caps[DP_DSC_DEC_COLOR_DEPTH_CAP - DP_DSC_SUPPORT] & DP_DSC_10_BPC) ||
	    drm_dp_dsc_sink_line_buf_depth(caps) < 10)
		return false;

	if (!slices || slices > 24 || !increment || !bpp_x16 || bpp_x16 > 30 * 16 ||
	    bpp_x16 % (16 / increment) || !mode->hdisplay || mode->clock <= 0 ||
	    mode->hdisplay % slices ||
	    !(drm_dp_dsc_sink_slice_count_mask(caps, false) &
	      drm_dp_dsc_slice_count_to_mask(slices)) ||
	    mode->hdisplay / slices > drm_dp_dsc_sink_max_slice_width(caps))
		return false;

	throughput = drm_dp_dsc_sink_max_slice_throughput(caps, mode->clock, true);
	return throughput > 0 && mode->clock <= slices * throughput;
}

static bool iboot_dsc_fits(struct t8152_display *d, const struct drm_display_mode *mode)
{
	u32 rate = iboot_dp_rate(d);
	u32 bpp_x16 = iboot_dsc_bpp_x16(rate);
	const u32 slices = 8;

	return iboot_dsc_sink_fits(d, mode, slices, bpp_x16) &&
	       !iboot_dp_stream_check(d, mode, bpp_x16, slices, rate);
}

static bool iboot_hdr_sink(const struct drm_display_info *info);
static const struct iboot_color_mode *iboot_hdr_color(struct dcp_iboot *ib);

static bool iboot_dsc_candidate(struct dcp_iboot *ib, const struct drm_display_mode *mode,
				const struct iboot_timing_mode *t)
{
	return ib->dp_hdr && READ_ONCE(ib->dcp->hdr.service) && ib->edid && t &&
	       t->valid == cpu_to_le32(1) &&
	       !drm_mode_is_420_only(&ib->connector.display_info, mode) &&
	       iboot_dsc_timing(mode) && t->fps == cpu_to_le32(120 << 16) &&
	       le32_to_cpu(t->width) == mode->hdisplay &&
	       le32_to_cpu(t->height) == mode->vdisplay &&
	       iboot_scanout_fits(ib, mode->hdisplay, mode->vdisplay) &&
	       iboot_hdr_sink(&ib->connector.display_info) && iboot_hdr_color(ib) &&
	       iboot_dsc_fits(&ib->disp, mode);
}

/*
 * The firmware mode for @mode: same size, refresh rate within 1 Hz (EDID's
 * 59.94 against the firmware's 60.00), the nearest one by the exact rate.
 * The firmware picks the timing from the rate, and next to the sink's
 * 2560x1440@59.951 (241.5 MHz) it lists a 60.000 standard mode that it
 * drives with CVT at 312.25 MHz, which the J873g's USB-C EV2780 rejects.
 */
static const struct iboot_timing_mode *
iboot_find_mode(struct dcp_iboot *ib, const struct drm_display_mode *mode)
{
	const struct iboot_timing_mode *best = NULL;
	u32 fps = iboot_mode_fps(mode);
	int ret = iboot_dp_check(&ib->disp, mode, 24 * 16);
	bool uncompressed = !ret || ret == -ENODATA;

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];

		if (!t->valid || le32_to_cpu(t->width) != mode->hdisplay ||
		    le32_to_cpu(t->height) != mode->vdisplay ||
		    abs_diff(le32_to_cpu(t->fps), fps) > 0x10000 ||
		    ((!uncompressed || !iboot_mode_fits(ib, t)) &&
		     !iboot_dsc_candidate(ib, mode, t)))
			continue;
		if (!best || abs_diff(le32_to_cpu(t->fps), fps) <
			     abs_diff(le32_to_cpu(best->fps), fps))
			best = t;
	}
	return best;
}

/*
 * Valid, at most 32 bpp, the highest depth, then the lowest colorimetry,
 * encoding and EOTF, as the bootloader chooses. Deeper modes the HDMI
 * converter offers are refused by SET_MODE.
 */
static bool iboot_color_better(const struct iboot_color_mode *a,
			       const struct iboot_color_mode *b)
{
	u32 abpp = le32_to_cpu(a->bpp), bbpp = le32_to_cpu(b->bpp);
	bool afits = abpp <= 32, bfits = bbpp <= 32;

	if (!!a->valid != !!b->valid)
		return a->valid;
	if (afits != bfits)
		return afits;
	if (abpp != bbpp)
		return abpp > bbpp;
	if (a->colorimetry != b->colorimetry)
		return le32_to_cpu(a->colorimetry) < le32_to_cpu(b->colorimetry);
	if (a->encoding != b->encoding)
		return le32_to_cpu(a->encoding) < le32_to_cpu(b->encoding);
	return le32_to_cpu(a->eotf) < le32_to_cpu(b->eotf);
}

static const struct iboot_color_mode *iboot_find_color(struct dcp_iboot *ib)
{
	const struct iboot_color_mode *best = NULL;

	for (unsigned int i = 0; i < ib->nr_cmodes; i++)
		if (!best || iboot_color_better(&ib->cmodes[i], best))
			best = &ib->cmodes[i];
	return best && best->valid ? best : NULL;
}

static bool iboot_has_usable_modes(struct dcp_iboot *ib)
{
	const struct iboot_color_mode *c = iboot_find_color(ib);

	if (!c || le32_to_cpu(c->bpp) > 32)
		return false;

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];

		if (t->valid && iboot_mode_fits(ib, t))
			return true;
	}
	return false;
}

/*
 * A conservative console mode from 50 to 60 Hz, up to 1920x1080 on
 * USB-C. Userspace can select the larger modes, including 2560x1440@60,
 * after the sink's EDID is available.
 */
static const struct iboot_timing_mode *iboot_preferred(struct dcp_iboot *ib)
{
	const struct iboot_timing_mode *best = NULL;

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];

		/*
		 * Byte 0 bit 6 marks standard modes a converter adds on its own
		 * (the J873g PS190 lists 3840x2160 for a 2560x1440 monitor);
		 * the bootloader's largest mode skips them too.
		 */
		if (!t->valid || iboot_refresh(t) > 60 || iboot_refresh(t) < 50 ||
		    (t->flags[0] & 0x40) ||
		    (!ib->disp.hdmi && (le32_to_cpu(t->width) > 1920 ||
					le32_to_cpu(t->height) > 1080)) ||
		    !iboot_mode_fits(ib, t))
			continue;
		if (!best || (u64)le32_to_cpu(t->width) * le32_to_cpu(t->height) >
			     (u64)le32_to_cpu(best->width) * le32_to_cpu(best->height) ||
		    (t->width == best->width && t->height == best->height &&
		     le32_to_cpu(t->fps) > le32_to_cpu(best->fps)))
			best = t;
	}
	return best;
}

/*
 * The sink's EDID modes the firmware also has (mode_valid drops the rest),
 * the largest of them preferred: firmware modes the sink does not list,
 * such as 1400x1050 on the J873g EV2780, stay black.
 */
static int iboot_edid_get_modes(struct drm_connector *connector)
{
	struct dcp_iboot *ib = to_dcp_iboot(connector->dev);
	struct drm_display_mode *mode, *best = NULL;
	int count = drm_edid_connector_add_modes(connector);

	mutex_lock(&ib->lock);
	list_for_each_entry(mode, &connector->probed_modes, head) {
		mode->type &= ~DRM_MODE_TYPE_PREFERRED;
		/* The console and clients without HDR need an SDR preferred mode. */
		if ((ib->dp_hdr && iboot_dsc_timing(mode)) || !iboot_find_mode(ib, mode))
			continue;
		if (!best || mode->hdisplay * mode->vdisplay >
			     best->hdisplay * best->vdisplay ||
		    (mode->hdisplay * mode->vdisplay ==
			     best->hdisplay * best->vdisplay &&
		     drm_mode_vrefresh(mode) > drm_mode_vrefresh(best)))
			best = mode;
	}
	if (best)
		best->type |= DRM_MODE_TYPE_PREFERRED;
	mutex_unlock(&ib->lock);
	return count;
}

static int iboot_update_connector_edid(struct drm_connector *connector,
				       const struct drm_edid *edid);

static int iboot_connector_get_modes(struct drm_connector *connector)
{
	struct dcp_iboot *ib = to_dcp_iboot(connector->dev);
	const struct iboot_timing_mode *preferred;
	const struct drm_edid *edid;
	int count = 0;

	mutex_lock(&ib->lock);
	edid = drm_edid_dup(ib->edid);
	mutex_unlock(&ib->lock);

	iboot_update_connector_edid(connector, edid);
	av_audio_sink_changed(ib->dcp);
	if (edid) {
		count = iboot_edid_get_modes(connector);
		drm_edid_free(edid);
		return count;
	}

	/* Without an EDID, the firmware's list. */
	mutex_lock(&ib->lock);
	preferred = iboot_preferred(ib);
	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];
		struct drm_display_mode *mode;

		if (!t->valid || !iboot_mode_fits(ib, t))
			continue;
		mode = drm_cvt_mode(connector->dev, le32_to_cpu(t->width),
				    le32_to_cpu(t->height), iboot_refresh(t),
				    false, false, false);
		if (!mode)
			continue;
		if (t == preferred)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
		count++;
	}
	mutex_unlock(&ib->lock);
	return count;
}

static enum drm_mode_status
iboot_connector_mode_valid(struct drm_connector *connector,
			   const struct drm_display_mode *mode)
{
	struct dcp_iboot *ib = to_dcp_iboot(connector->dev);
	bool found;

	mutex_lock(&ib->lock);
	found = !!iboot_find_mode(ib, mode);
	mutex_unlock(&ib->lock);
	return found ? MODE_OK : MODE_NOMODE;
}

static bool iboot_hdr_request(u32 space, const struct drm_property_blob *blob)
{
	const struct hdr_output_metadata *m;

	if (!blob)
		return space == DRM_MODE_COLORIMETRY_DEFAULT;
	if (space != DRM_MODE_COLORIMETRY_BT2020_RGB || !blob->data ||
	    blob->length != sizeof(*m))
		return false;

	m = blob->data;
	return dcp_hdr_is_type1(m) && m->hdmi_metadata_type1.eotf == HDMI_EOTF_SMPTE_ST2084;
}

static bool iboot_hdr_sink(const struct drm_display_info *info)
{
	const struct hdr_static_metadata *s = &info->hdr_sink_metadata.hdmi_type1;

	return info->bpc >= 10 && (info->color_formats & BIT(DRM_OUTPUT_COLOR_FORMAT_RGB444)) &&
	       (s->eotf & BIT(HDMI_EOTF_SMPTE_ST2084)) &&
	       (s->metadata_type & BIT(HDMI_STATIC_METADATA_TYPE1));
}

static const struct iboot_color_mode *iboot_hdr_color(struct dcp_iboot *ib)
{
	for (unsigned int i = 0; i < ib->nr_cmodes; i++) {
		const struct iboot_color_mode *c = &ib->cmodes[i];

		/* The firmware counts four components. RGB on the wire uses three. */
		if (c->valid == cpu_to_le32(1) && c->colorimetry == cpu_to_le32(3) &&
		    c->eotf == cpu_to_le32(2) && c->encoding == cpu_to_le32(1) &&
		    c->bpp == cpu_to_le32(40))
			return c;
	}
	return NULL;
}

static bool iboot_hdr_link(struct dcp_iboot *ib, const struct drm_display_mode *mode,
			   const struct iboot_timing_mode *t)
{
	if (!ib->dp_hdr || !t || !ib->edid || !iboot_hdr_sink(&ib->connector.display_info) ||
	    drm_mode_is_420_only(&ib->connector.display_info, mode) ||
	    (mode->flags & (DRM_MODE_FLAG_INTERLACE | DRM_MODE_FLAG_DBLSCAN |
			    DRM_MODE_FLAG_DBLCLK | DRM_MODE_FLAG_CLKDIV2 |
			    DRM_MODE_FLAG_3D_MASK)) ||
	    mode->vscan > 1 || mode->clock <= 0 ||
	    !iboot_scanout_fits(ib, mode->hdisplay, mode->vdisplay))
		return false;

	/*
	 * DPMS and suspend stop the PHY before DRM checks the saved mode.
	 * Allow that timing to start the same link again. Once powered,
	 * atomic_enable checks the live rate and lane count before SET_MODE.
	 */
	if (!ib->powered && ib->restore_hbr3 && ib->disp.hpd && !ib->sink_wait &&
	    t8152_hbr3_enabled(&ib->disp) && !memcmp(t, &ib->cur_mode, sizeof(*t)) &&
	    ib->disp.dpcd[DP_MAX_LINK_RATE] == DP_LINK_BW_8_1 &&
	    drm_dp_tps4_supported(ib->disp.dpcd) &&
	    !iboot_dp_stream_check(&ib->disp, mode, 30 * 16, 0, DP_LINK_BW_8_1))
		return true;

	return !iboot_dp_check(&ib->disp, mode, 30 * 16) || iboot_dsc_candidate(ib, mode, t);
}

static bool iboot_deep_fb(const struct drm_framebuffer *fb)
{
	return fb && fb->format->format == DRM_FORMAT_XRGB2101010;
}

static int iboot_hdr_check(struct drm_connector *connector, struct drm_atomic_commit *state)
{
	struct dcp_iboot *ib = to_dcp_iboot(connector->dev);
	struct drm_connector_state *old = drm_atomic_get_old_connector_state(state, connector);
	struct drm_connector_state *new = drm_atomic_get_new_connector_state(state, connector);
	const struct drm_property_blob *blob = new->hdr_output_metadata;
	const struct iboot_timing_mode *t;
	struct drm_crtc_state *crtc;
	bool ok;

	if (!new->crtc)
		return 0;
	crtc = drm_atomic_get_new_crtc_state(state, new->crtc);
	if (!crtc || !iboot_hdr_request(new->colorspace, blob))
		return -EINVAL;
	if (!drm_connector_atomic_hdr_metadata_equal(old, new))
		crtc->mode_changed = true;
	if (!crtc->active)
		return 0;
	if (!blob) {
		guard(mutex)(&ib->lock);
		return !ib->disp.on_hdmi && iboot_dsc_timing(&crtc->mode) ? -EINVAL : 0;
	}
	if (!READ_ONCE(ib->dcp->hdr.service))
		return -EOPNOTSUPP;

	mutex_lock(&ib->lock);
	t = iboot_find_mode(ib, &crtc->mode);
	ok = iboot_hdr_link(ib, &crtc->mode, t) && iboot_hdr_color(ib);
	mutex_unlock(&ib->lock);
	return ok ? 0 : -EINVAL;
}

static int iboot_connector_atomic_check(struct drm_connector *connector,
					struct drm_atomic_commit *state)
{
	if (to_dcp_iboot(connector->dev)->dp_hdr) {
		int ret = iboot_hdr_check(connector, state);

		if (ret)
			return ret;
	}
	dcp_hdcp_iboot_atomic_check(connector, state);
	return 0;
}

static const struct drm_connector_helper_funcs iboot_connector_helper = {
	.get_modes = iboot_connector_get_modes,
	.mode_valid = iboot_connector_mode_valid,
	.atomic_check = iboot_connector_atomic_check,
};

static int iboot_set_mode_locked(struct dcp_iboot *ib,
				 const struct iboot_timing_mode *t,
				 const struct iboot_color_mode *c, bool hdr);
static bool iboot_pipe_powered_locked(const struct dcp_iboot *ib);
static struct drm_framebuffer *
iboot_set_restore_direct_locked(struct dcp_iboot *ib,
				struct drm_framebuffer *fb,
				u32 w, u32 h, u32 pitch);
static struct drm_framebuffer *
iboot_save_restore_direct_locked(struct dcp_iboot *ib);
static struct drm_framebuffer *
iboot_restore_direct_locked(struct dcp_iboot *ib, u32 w, u32 h,
			    struct drm_framebuffer **put_fbs,
			    unsigned int *nr_put);
static int iboot_swap_direct_locked(struct dcp_iboot *ib,
				    struct dcp_iboot_direct_slot *slot,
				    u32 w, u32 h, u32 pitch);
static void iboot_park_scanout_locked(struct dcp_iboot *ib, bool wait_latch);
static void iboot_arm_swap_timer(struct dcp_iboot *ib, ktime_t deadline);
static void iboot_arm_flip_timer(struct dcp_iboot *ib, ktime_t deadline);
static void iboot_complete_flip_event_locked(struct dcp_iboot *ib);
static unsigned int iboot_direct_reap_locked(struct dcp_iboot *ib, bool force,
					     struct drm_framebuffer **put_fbs);
static void iboot_direct_put_fbs(struct drm_framebuffer **put_fbs,
				 unsigned int count);

/* With ib->lock held; queued work will observe the cleared pending state. */
static void iboot_cancel_swap_locked(struct dcp_iboot *ib)
{
	hrtimer_cancel(&ib->swap_timer);
	ib->pending = -1;
	ib->pending_direct = NULL;
}

static void iboot_clear_dp_caps(struct t8152_display *d)
{
	memset(d->dpcd, 0, sizeof(d->dpcd));
	memset(d->dsc, 0, sizeof(d->dsc));
	d->fec = 0;
}

/* Read the sink's EDID through the PHY, if it can, and keep it. */
void dcp_iboot_update_edid(struct dcp_iboot *ib)
{
	const struct edid *old = ib->hdr_mode.clock ? drm_edid_raw(ib->edid) : NULL;
	const struct drm_edid *edid = NULL;
	u8 *buf = NULL;
	int len = 0;

	iboot_clear_dp_caps(&ib->disp);
	if (!ib->disp.phy->read_edid)
		goto out;
	buf = kzalloc(4 * EDID_LENGTH, GFP_KERNEL);
	if (!buf)
		goto out;
	ib->disp.probe_dp = ib->disp.usbc && !ib->disp.on_hdmi &&
			    !ib->disp.hdmi && !ib->powered;
	ib->disp.probe_dsc = ib->disp.probe_dp && ib->dp_hdr;
	len = ib->disp.phy->read_edid(&ib->disp, buf, 4 * EDID_LENGTH);
	ib->disp.probe_dsc = false;
	ib->disp.probe_dp = false;
	if (len >= EDID_LENGTH && len <= 4 * EDID_LENGTH && !(len % EDID_LENGTH)) {
		edid = drm_edid_alloc(buf, len);
		if (edid && !drm_edid_valid(edid)) {
			drm_edid_free(edid);
			edid = NULL;
		}
	}
	if (!edid) {
		iboot_clear_dp_caps(&ib->disp);
		dev_warn(ib->dcp->dev, "no EDID: %d\n", len);
	} else {
		dev_info(ib->dcp->dev, "EDID: %d bytes\n", len);
	}
out:
	/* A replacement sink must get a fresh HDR commit from userspace. */
	if (!edid || !old || len != (old->extensions + 1) * EDID_LENGTH ||
	    memcmp(old, buf, len))
		ib->hdr_mode.clock = 0;
	drm_edid_free(ib->edid);
	ib->edid = edid;
	kfree(buf);
}

#define IBOOT_HDMI_REPROBE_DELAY	(2 * HZ)
#define IBOOT_HDMI_REPROBE_MAX		5
/* DisplayPort: HPD low for up to 2 ms is IRQ_HPD */
#define IBOOT_IRQ_HPD_MAX_US		2000

static int iboot_hpd_gpio_value(struct gpio_desc *hpd_gpio)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_hpd_gpio_value, hpd_gpio);
#endif
	return gpiod_get_value_cansleep(hpd_gpio);
}

static int iboot_dptx_disconnect(struct t8152_display *disp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_dptx_disconnect, disp);
#endif
	return t8152_dptx_disconnect(disp, 0);
}

static int iboot_dptx_connect(struct t8152_display *disp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_dptx_connect, disp);
#endif
	return t8152_dptx_connect(disp, 0);
}

static int iboot_dptx_set_hpd(struct t8152_display *disp, bool hpd)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_dptx_set_hpd, disp, hpd);
#endif
	return t8152_dptx_set_hpd(disp, 0, hpd);
}

static bool iboot_can_poll_sink(struct dcp_iboot *ib)
{
	return READ_ONCE(ib->ready) && (ib->connector.polled & DRM_CONNECTOR_POLL_HPD);
}

/*
 * The modes of a sink that was just plugged, -EAGAIN until they are there. A TV
 * in standby takes 6.5 s: its FRL training fails first. Waiting that long here
 * holds up everyone who asks for the connector, at boot the probe itself
 * (through the fbdev client), and with it udev and the root file system. So
 * hpd_work looks again, and its hotplug event announces the sink.
 *
 * With a working CRTC, wait: a monitor that wakes up drops HPD for a moment,
 * and userspace should not see its output go away for that. After a failed
 * HDR switch, report the loss until the sink has fresh modes. Also wait where
 * hpd_work does not look at this connector.
 */
static int iboot_poll_sink(struct dcp_iboot *ib, bool again)
{
	unsigned long poll = msecs_to_jiffies(DCP_IBOOT_HPD_POLL_MS);
	bool recovering = ib->hdr_failed && ib->disp.usbc && !ib->disp.on_hdmi;
	int ret = -EAGAIN;

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_poll_sink, ib, again);
#endif
	if ((ib->enabled && !recovering) || !iboot_can_poll_sink(ib))
		return dcp_iboot_wait_hpd(ib);
	/* Userspace may ask in between. */
	if (!again || time_after_eq(jiffies, ib->sink_next)) {
		ret = dcp_iboot_poll_hpd(ib, again);
		ib->sink_next = jiffies + poll;
	}
	if (ret == -EAGAIN)
		mod_delayed_work(system_freezable_wq, &ib->hpd_work, poll);
	return ret;
}

static int iboot_get_modes(struct dcp_iboot *ib)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_get_modes, ib);
#endif
	return dcp_iboot_get_modes(ib);
}

static int iboot_set_power(struct apple_dcp *dcp, bool on)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_set_power, dcp, on);
#endif
	return ibootep_set_power(dcp, on);
}

static int iboot_set_surface(struct apple_dcp *dcp, dma_addr_t iova, u32 width,
			     u32 height, u32 stride, bool hdr)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_set_surface, dcp, iova, width, height,
				   stride, hdr);
#endif
	return ibootep_set_surface(dcp, iova, width, height, stride, hdr);
}

static int iboot_set_mode_hw(struct apple_dcp *dcp,
			     const struct iboot_timing_mode *t,
			     const struct iboot_color_mode *c)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_set_mode_hw, dcp, t, c);
#endif
	return ibootep_set_mode(dcp, t, c);
}

static int iboot_direct_map_sgt(struct dcp_iboot *ib, struct sg_table *sgt,
				size_t size, dma_addr_t hint,
				dma_addr_t *dva_out)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_direct_map_sgt, ib, sgt, size, hint,
				   dva_out);
#endif
	return dcp_iboot_scan_map_sgt(ib, sgt, size, hint, dva_out);
}

static void iboot_direct_unmap(struct dcp_iboot *ib, dma_addr_t dva,
			       size_t size)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_direct_unmap, ib, dva, size);
#endif
	dcp_iboot_scan_unmap(ib, dva, size);
}

static bool iboot_rtk_crashed(struct apple_rtkit *rtk)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_rtk_crashed, rtk);
#endif
	return apple_rtkit_is_crashed(rtk);
}

static void iboot_park_sleep_ns(struct dcp_iboot *ib, s64 ns)
{
	unsigned long us;

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_park_sleep_ns, ib, ns);
#endif
	if (ns <= 0)
		return;
	us = div_u64(ns + NSEC_PER_USEC - 1, NSEC_PER_USEC);
	usleep_range(us, us + 1000);
}

static void iboot_arm_swap_timer(struct dcp_iboot *ib, ktime_t deadline)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_arm_swap_timer, ib, deadline);
#endif
	hrtimer_start(&ib->swap_timer, deadline, HRTIMER_MODE_ABS);
}

static void iboot_arm_flip_timer(struct dcp_iboot *ib, ktime_t deadline)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_arm_flip_timer, ib, deadline);
#endif
	hrtimer_start(&ib->flip_timer, deadline, HRTIMER_MODE_ABS);
}

static int iboot_wait_audio_idle(struct apple_dcp *dcp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_wait_audio_idle, dcp);
#endif
	return dcp_iboot_wait_audio_dma_idle(dcp);
}

static void iboot_update_edid(struct dcp_iboot *ib)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_update_edid, ib);
#endif
	dcp_iboot_update_edid(ib);
}

static void iboot_cec_poll_edid(struct apple_dcp *dcp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_cec_poll_edid, dcp);
#endif
	dcp_cec_poll_edid(dcp);
}

static void iboot_hdcp_link_changed(struct apple_dcp *dcp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_hdcp_link_changed, dcp);
#endif
	dcp_hdcp_link_changed(dcp);
}

static void iboot_av_disconnect(struct apple_dcp *dcp)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_av_disconnect, dcp);
#endif
	av_service_disconnect(dcp);
}

static void iboot_schedule_reprobe(struct dcp_iboot *ib, unsigned long delay)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	KUNIT_STATIC_STUB_REDIRECT(iboot_schedule_reprobe, ib, delay);
#endif
	if (READ_ONCE(ib->ready))
		mod_delayed_work(system_freezable_wq, &ib->hpd_work, delay);
}

/*
 * After a failed HDR switch the firmware can return modes while AUX is
 * still busy retraining. Give the sink one more poll before announcing
 * firmware-only modes. A failed read clears the old EDID, so a second
 * failure leaves the usual firmware modes available for SDR.
 */
static bool iboot_retry_edid(struct dcp_iboot *ib)
{
	unsigned long poll = msecs_to_jiffies(DCP_IBOOT_HPD_POLL_MS);
	unsigned long next = jiffies + poll;

	if (!ib->hdr_failed || ib->powered || !ib->disp.usbc || ib->disp.hdmi ||
	    ib->disp.on_hdmi || !iboot_can_poll_sink(ib) || time_after_eq(next, ib->sink_deadline))
		return false;
	ib->sink_wait = true;
	ib->sink_next = next;
	iboot_schedule_reprobe(ib, poll);
	return true;
}

static void iboot_hdmi_mark_reprobe(struct dcp_iboot *ib)
{
	ib->nr_tmodes = 0;
	ib->nr_cmodes = 0;
	ib->hdmi_link_needs_recovery = true;
	ib->hdmi_reprobe_time = jiffies;
	if (ib->hdmi_reprobe_count < IBOOT_HDMI_REPROBE_MAX) {
		ib->hdmi_reprobe_count++;
		if (ib->hdmi_reprobe_count < IBOOT_HDMI_REPROBE_MAX)
			iboot_schedule_reprobe(ib, IBOOT_HDMI_REPROBE_DELAY);
	}
}

/*
 * A USB-C sink that stopped answering AUX may need a cold start. Share
 * one retry per minute between detection and SET_MODE. Called with ib->lock.
 */
static bool iboot_queue_relink(struct dcp_iboot *ib)
{
	lockdep_assert_held(&ib->lock);
	if (!ib->disp.usbc || ib->disp.on_hdmi || !ib->disp.hpd ||
	    time_before_eq(jiffies, ib->relink_time + 60 * HZ))
		return false;

	ib->relink_time = jiffies;
	ib->relink_pending = true;
	schedule_work(&ib->relink_work);
	return true;
}

/*
 * Sending HPD low to DPTX can power down the PHY before SET_POWER.
 * The display audio DART must finish saving its registers first. Let
 * detect close audio outside ib->lock and poll again, even on a replug.
 */
static bool iboot_defer_dp_release(struct dcp_iboot *ib)
{
	lockdep_assert_held(&ib->lock);
	if (!ib->disp.usbc || ib->disp.on_hdmi)
		return false;
	if ((ib->audio_closed || !ib->dcp->audiosrv) && !dcp_iboot_audio_dma_busy(ib->dcp))
		return false;

	ib->dp_release_pending = true;
	ib->mode_set = false;
	ib->restore_hbr3 = false;
	iboot_cancel_swap_locked(ib);
	iboot_schedule_reprobe(ib, msecs_to_jiffies(DCP_IBOOT_HPD_POLL_MS));
	return true;
}

/*
 * A short HPD loss may leave the same HDR CRTC enabled. Only replay a
 * successful commit to an unchanged sink, using the newly trained link,
 * fresh capabilities and the exact firmware timing. Otherwise userspace
 * must choose a mode again.
 */
static const struct iboot_timing_mode *iboot_hdr_replay_mode(struct dcp_iboot *ib)
{
	const struct drm_display_mode *mode = &ib->hdr_mode;
	struct t8152_display *d = &ib->disp;
	const struct iboot_timing_mode *t;
	u32 lanes;

	if (!mode->clock || !ib->cur_mode.valid || ib->hdr_failed || !d->usbc ||
	    d->on_hdmi || d->hdmi || !READ_ONCE(ib->dcp->hdr.service))
		return NULL;
	t = iboot_find_mode(ib, mode);
	if (!t || memcmp(t, &ib->cur_mode, sizeof(*t)) || !iboot_hdr_link(ib, mode, t))
		return NULL;
	lanes = min_t(u32, d->phy->max_lane_count(d), drm_dp_max_lane_count(d->dpcd));
	if (READ_ONCE(d->port[0].link_rate) != iboot_dp_rate(d) ||
	    READ_ONCE(d->port[0].lanes) != lanes)
		return NULL;
	return t;
}

static const struct iboot_timing_mode *iboot_sdr_replay_mode(struct dcp_iboot *ib)
{
	const struct iboot_timing_mode *t = NULL;

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *candidate = &ib->tmodes[i];

		if (candidate->valid && candidate->width == ib->cur_mode.width &&
		    candidate->height == ib->cur_mode.height &&
		    candidate->fps == ib->cur_mode.fps) {
			t = candidate;
			if (!memcmp(candidate->flags, ib->cur_mode.flags,
				    sizeof(candidate->flags)))
				break;
		}
	}
	return t;
}

/* The old pipe may be off even though userspace never disabled its CRTC. */
static int iboot_restore_mode(struct dcp_iboot *ib)
{
	bool hdr = ib->hdr_active;
	const struct iboot_timing_mode *t;
	const struct iboot_color_mode *c;
	int ret;

	t = hdr ? iboot_hdr_replay_mode(ib) : iboot_sdr_replay_mode(ib);
	c = hdr ? iboot_hdr_color(ib) : iboot_find_color(ib);
	if (!t || !c)
		return -EINVAL;
	if (!ib->powered) {
		ret = iboot_set_surface(ib->dcp, ib->scan_dva[ib->front],
					le32_to_cpu(t->width), le32_to_cpu(t->height),
					ALIGN(le32_to_cpu(t->width) * 4, 64), hdr);
		if (ret)
			return ret;
		ret = iboot_set_power(ib->dcp, true);
		if (ret)
			return ret;
		ib->powered = true;
		ib->pipe_off_pending = false;
		/* Firmware can retrain while turning the pipe back on. */
		if (hdr && iboot_hdr_replay_mode(ib) != t)
			return -EINVAL;
	}
	return iboot_set_mode_locked(ib, t, c, hdr);
}

static enum drm_connector_status
iboot_connector_detect(struct drm_connector *connector, bool force)
{
	struct dcp_iboot *ib = to_dcp_iboot(connector->dev);
	struct t8152_display *disp = &ib->disp;
	struct apple_dcp *dcp = ib->dcp;
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS + 1];
	struct drm_framebuffer *put_restore = NULL;
	struct drm_framebuffer *put_consumed = NULL;
	unsigned int nr_put = 0;
	enum drm_connector_status status;
	bool flipped = false;
	bool link_changed = false;
	bool hpd_reconnect = false;
	bool hdmi_recover = false;
	bool releasing;
	bool resume_audio = false;
	bool close_audio;
	bool again = true;
	int prev_hpd;
	int shared_hpd;
	int hpd;

	mutex_lock(&ib->lock);
	releasing = ib->dp_release_pending;

	/*
	 * Firmware can die in DPTX release. Never let an idle, crashed
	 * DCP claim a port or reconnect on a returning high. An owner
	 * with a retired link can still observe a low and give it back
	 * through normal arbitration. Do not force a handoff on error.
	 */
	if (disp->hdmi_port && !disp->hpd && READ_ONCE(dcp->crashed)) {
		if (disp->on_hdmi && !ib->powered && !ib->mode_set)
			t8152_hdmi_port_poll(disp);
		status = connector_status_disconnected;
		goto out;
	}

	shared_hpd = releasing ? -EAGAIN : t8152_hdmi_port_poll(disp);
	if (disp->hpd_gpio) {
		/* A second read could see a different level after arbitration. */
		hpd = disp->on_hdmi ? shared_hpd :
			iboot_hpd_gpio_value(disp->hpd_gpio);
	} else if (disp->phy->detect) {
		hpd = disp->phy->detect(disp, &flipped);
	} else if (disp->hdmi && ib->hdmi_link_needs_recovery) {
		/*
		 * Inherited HDMI without hpd-gpios or PHY HPD sensing still
		 * clears nr_tmodes across sleep/refused stop; assume HPD high
		 * during recovery so the bounded HDMI reprobe path can run.
		 */
		hpd = 1;
	} else {
		status = ib->nr_tmodes ? connector_status_connected :
					 connector_status_disconnected;
		goto out;
	}
	if (hpd < 0) {
		status = connector_status_unknown;
		goto out;
	}
	/*
	 * HDMI: the sink was gone and is back before anyone looked. It expects
	 * the link anew: release it now, and take the plug at the next look.
	 */
	if ((disp->hdmi || disp->on_hdmi) &&
	    xchg(&disp->hpd_bounced, false) && hpd && disp->hpd) {
		hpd = 0;
		dcp_iboot_hpd_event(ib);
	}
	if (!hpd) {
		ib->sink_wait = false;
		ib->hpd_bounce_count = 0;
		ib->hdmi_reprobe_count = 0;
		if (disp->hdmi && ib->hdmi_link_needs_recovery && !disp->hpd) {
			ib->hdmi_link_needs_recovery = false;
			ib->nr_tmodes = 0;
			ib->nr_cmodes = 0;
		}
	}
	if (disp->hpd_bounced) {
		disp->hpd_bounced = false;
		/*
		 * An asleep monitor waking up after we start driving video
		 * can emit a long HPD low->high pulse that clears its DPCD
		 * link state and expects retraining. Ignore pulses when idle
		 * (!powered || !mode_set) and rate-limit retries so a flaky
		 * sink cannot loop.
		 */
		if (hpd && disp->hpd && ib->powered && ib->mode_set) {
			if (time_after(jiffies, ib->hpd_bounce_time + 30 * HZ))
				ib->hpd_bounce_count = 0;
			if (ib->hpd_bounce_count < 2) {
				ib->hpd_bounce_count++;
				ib->hpd_bounce_time = jiffies;
				dev_info(dcp->dev,
					 "sink bounced HPD while active, reconnecting\n");
				hpd_reconnect = true;
			}
		}
	}
	prev_hpd = disp->hpd;
	if (disp->hdmi && hpd && hpd != disp->hpd)
		ib->hdmi_reprobe_count = 0;
	if (disp->hdmi && hpd && ib->hdmi_link_needs_recovery &&
	    !(ib->sink_wait && disp->hpd)) {
		if (hpd != disp->hpd || ib->hdmi_reprobe_count == 0) {
			hdmi_recover = true;
		} else if (ib->hdmi_reprobe_count < IBOOT_HDMI_REPROBE_MAX &&
			   time_after_eq(jiffies,
					 ib->hdmi_reprobe_time +
					 IBOOT_HDMI_REPROBE_DELAY)) {
			hdmi_recover = true;
		} else {
			status = connector_status_disconnected;
			goto out;
		}
	}
	if (hpd != disp->hpd || hpd_reconnect || hdmi_recover || releasing) {
		bool release = !hpd || ib->powered || ib->pipe_off_pending ||
			       releasing || (disp->hdmi && prev_hpd);
		bool need_teardown = (disp->usbc || disp->hdmi) && release;

		ib->relink_pending = false;
		t8152_hbr3_reset(disp, !hpd);
		/*
		 * Save any active direct framebuffer for fast reconnect and
		 * park the live pipe BEFORE deferring DP release or clearing
		 * disp->hpd so iboot_scanning_locked() still issues the
		 * parking SET_SURFACE while ib->mode_set and disp->hpd are set.
		 */
		if (need_teardown) {
			put_restore = iboot_save_restore_direct_locked(ib);
			iboot_park_scanout_locked(ib, true);
		}
		if (release && iboot_defer_dp_release(ib)) {
			status = connector_status_disconnected;
			goto out;
		}
		ib->dp_release_pending = false;
		ib->restore_hbr3 = false;
		iboot_clear_dp_caps(disp);
		if (ib->dp_hdr)
			dcp_hdr_metadata_forget(dcp);
		dev_info(dcp->dev, "sink %s\n", hpd ? "plugged" : "unplugged");
		disp->hpd = hpd;
		link_changed = true;
		ib->sink_wait = false;
		if (!hpd && disp->hdmi) {
			ib->hdmi_link_needs_recovery = false;
			ib->hdmi_reprobe_count = 0;
			ib->nr_tmodes = 0;
			ib->nr_cmodes = 0;
		}
		/*
		 * USB-C and inherited HDMI: reconnect DPTX and re-activate the
		 * PHY on plug or after deep sleep disconnected the link.
		 */
		if (disp->usbc || disp->hdmi) {
			if (release) {
				int pwret = 0;

				if (iboot_dptx_disconnect(disp))
					dev_err(dcp->dev, "DPTX release failed\n");
				if (ib->powered || ib->pipe_off_pending ||
				    (!hpd && disp->usbc)) {
					bool was_pipe_on = iboot_pipe_powered_locked(ib);

					pwret = iboot_wait_audio_idle(dcp);
					if (!pwret)
						pwret = iboot_set_power(dcp, false);
					if (!pwret)
						dcp_iboot_direct_power_off_locked(ib);
					else if (was_pipe_on && !hpd)
						ib->pipe_off_pending = true;
				}
				if (!pwret || !hpd) {
					int deact;

					ib->powered = false;
					ib->mode_set = false;
					deact = disp->phy->deactivate(disp);
					if (deact) {
						dev_err(dcp->dev,
							"PHY deactivate failed: %d\n",
							deact);
						if (disp->hdmi && hpd) {
							iboot_hdmi_mark_reprobe(ib);
						} else {
							disp->hpd = hpd ? 0 : 1;
							dcp_iboot_hpd_event(ib);
						}
						status = connector_status_disconnected;
						goto out;
					}
				}
			}
			if (!hpd && disp->phy->sink_gone)
				disp->phy->sink_gone(disp);
			/*
			 * A plug while the display stayed on (unplug and plug
			 * between two polls): start the PHY cold again, the
			 * new plug may come the other way round.
			 */
			if (hpd) {
				int deact = disp->phy->deactivate(disp);

				if (deact) {
					dev_err(dcp->dev,
						"PHY deactivate before plug failed: %d\n",
						deact);
					if (disp->hdmi) {
						iboot_hdmi_mark_reprobe(ib);
					} else {
						disp->hpd = 0;
						dcp_iboot_hpd_event(ib);
					}
					status = connector_status_disconnected;
					goto out;
				}
			}
			/* The sink may be on another port now. */
			if (hpd && disp->phy->select) {
				int sel = disp->phy->select(disp);

				if (sel) {
					dev_err(dcp->dev, "PHY select failed: %d\n", sel);
					disp->hpd = 0;
					dcp_iboot_hpd_event(ib);
					status = connector_status_disconnected;
					goto out;
				}
			}
			if (hpd && disp->phy->set_orientation)
				disp->phy->set_orientation(disp, flipped);
			/* The firmware talks AUX as soon as it sees HPD. */
			if (hpd) {
				int act = disp->phy->activate(disp);

				if (act) {
					if (act != -EBUSY)
						dev_err(dcp->dev,
							"PHY activation failed: %d\n",
							act);
					if (disp->hdmi) {
						iboot_hdmi_mark_reprobe(ib);
					} else {
						disp->hpd = 0;
						if (act == -EBUSY || act == -EAGAIN ||
						    act == -ETIMEDOUT)
							dcp_iboot_hpd_event(ib);
					}
					status = connector_status_disconnected;
					goto out;
				}
			}
			if (hpd && !ib->powered)
				t8152_atc_probe_hbr3(disp);
			if (hpd && iboot_dptx_connect(disp)) {
				t8152_block_hbr3(disp, "DPTX connect failed");
				dev_err(dcp->dev, "DPTX connect failed\n");
			}
			if (hpd && iboot_dptx_set_hpd(disp, true)) {
				t8152_block_hbr3(disp, "DPTX HPD update failed");
				dev_err(dcp->dev, "DPTX HPD update failed\n");
			}
		}
		if (hpd) {
			ib->sink_wait = true;
			ib->sink_deadline = jiffies +
				msecs_to_jiffies(DCP_IBOOT_HPD_TIMEOUT_MS);
			again = false;
		}
	}
	if (ib->sink_wait) {
		int ret = iboot_poll_sink(ib, again);

		if (ret == -EAGAIN)
			goto waiting;
		ib->sink_wait = false;
		/* A new sink: the firmware reads its EDID, take the new lists. */
		if (hpd && (ret || iboot_get_modes(ib))) {
			t8152_block_hbr3(disp, "no modes");
			dev_err(dcp->dev, "no modes from the new sink\n");
			ib->nr_tmodes = 0;
			ib->nr_cmodes = 0;
			if (disp->hdmi)
				iboot_hdmi_mark_reprobe(ib);
			else
				iboot_queue_relink(ib);
		} else if (hpd && disp->hdmi) {
			if (iboot_has_usable_modes(ib)) {
				ib->hdmi_link_needs_recovery = false;
				ib->hdmi_reprobe_count = 0;
			} else {
				dev_err(dcp->dev, "incomplete mode list from the new sink\n");
				ib->nr_tmodes = 0;
				ib->nr_cmodes = 0;
				iboot_hdmi_mark_reprobe(ib);
			}
		}
		/*
		 * The EDID once the firmware has read it, so the sink's DDC
		 * answers, and before SET_MODE: reading it borrows the AUX path
		 * while the firmware does no AUX.
		 */
		if (hpd && ib->nr_tmodes) {
			bool had_edid = ib->edid;

			iboot_update_edid(ib);
			if (had_edid && !ib->edid && iboot_retry_edid(ib))
				goto waiting;
			if (disp->hdmi || disp->on_hdmi)
				iboot_cec_poll_edid(dcp);
		}
		if (hpd && ib->enabled && (ib->cur_mode.valid || ib->hdr_active)) {
			ret = iboot_restore_mode(ib);
			resume_audio = ib->hdr_active && !ret;
			if (ib->hdr_active && ret) {
				WRITE_ONCE(ib->hdr_notify, true);
				dcp_iboot_hpd_event(ib);
			}
			if (!ret && ib->cur_mode.valid) {
				u32 w = le32_to_cpu(ib->cur_mode.width);
				u32 h = le32_to_cpu(ib->cur_mode.height);

				put_consumed = iboot_restore_direct_locked(ib, w, h,
									   put_fbs,
									   &nr_put);
			}
		}
	}
	status = hpd && (disp->hdmi ?
			 iboot_has_usable_modes(ib) && !ib->hdmi_link_needs_recovery :
			 !!ib->nr_tmodes) ?
			connector_status_connected : connector_status_disconnected;

	/*
	 * A reconnect between polls can replace the mode lists and EDID
	 * without a status transition. Have the HPD helper notify clients
	 * so get_modes can publish the new sink data.
	 */
	if (link_changed && status == connector_status_connected &&
	    connector->status == connector_status_connected)
		connector->epoch_counter++;
out:
	if (!iboot_pipe_powered_locked(ib))
		nr_put += iboot_direct_reap_locked(ib, false, &put_fbs[nr_put]);
	/* Once per sink: with a HDMI port, hpd_work looks four times a second. */
	close_audio = status == connector_status_disconnected &&
		      (!ib->audio_closed || (link_changed && !releasing));
	ib->audio_closed = status == connector_status_disconnected;
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	if (put_consumed)
		drm_framebuffer_put(put_consumed);
	if (link_changed)
		iboot_hdcp_link_changed(dcp);
	if (close_audio)
		iboot_av_disconnect(dcp);
	else if (resume_audio)
		av_service_connect(dcp);
	return status;

waiting:
	/* The new link is still coming up. Do not close its audio service. */
	ib->audio_closed = false;
	if (!iboot_pipe_powered_locked(ib))
		nr_put += iboot_direct_reap_locked(ib, false, &put_fbs[nr_put]);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	if (put_consumed)
		drm_framebuffer_put(put_consumed);
	if (link_changed)
		iboot_hdcp_link_changed(dcp);
	return connector_status_disconnected;
}

/* Snapshot for link diagnostics. A rate request is not proof of sink lock. */
static void iboot_connector_print_state(struct drm_printer *p,
					const struct drm_connector_state *state)
{
	struct dcp_iboot *ib = to_dcp_iboot(state->connector->dev);
	struct t8152_display *d = &ib->disp;

	if (!d->usbc || READ_ONCE(d->on_hdmi))
		return;
	drm_printf(p, "\tdptx: rate=%#x lanes=%u hbr3_blocked=%u\n",
		   READ_ONCE(d->port[0].link_rate), READ_ONCE(d->port[0].lanes),
		   READ_ONCE(d->hbr3) == T8152_HBR3_FAILED);
	drm_printf(p, "\tdp_hdr: endpoint=%u service=%u pq=%u metadata_ack=%u\n",
		   ib->dp_hdr, !!READ_ONCE(ib->dcp->hdr.service),
		   READ_ONCE(ib->hdr_active), READ_ONCE(ib->dcp->hdr.sent_valid));
}

static const struct drm_connector_funcs iboot_connector_funcs = {
	.atomic_print_state = iboot_connector_print_state,
	.detect = iboot_connector_detect,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static int iboot_plane_atomic_check(struct drm_plane *plane,
				    struct drm_atomic_commit *state)
{
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(state, plane);
	struct dcp_iboot *ib = to_dcp_iboot(plane->dev);
	struct drm_crtc_state *crtc_state = NULL;
	u32 width, height;
	int ret;

	if (new->crtc)
		crtc_state = drm_atomic_get_new_crtc_state(state, new->crtc);
	/* The surface fills the whole mode; no scaling or positioning. */
	ret = drm_atomic_helper_check_plane_state(new, crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret || !new->visible)
		return ret;
	/* The helper clips src/dst; raw src_w/src_h may exceed the CRTC. */
	if ((new->src.x1 | new->src.y1 | new->src.x2 | new->src.y2) & 0xffff)
		return -EINVAL;
	width = drm_rect_width(&new->src) >> 16;
	height = drm_rect_height(&new->src) >> 16;
	return iboot_scanout_fits(ib, width, height) ? 0 : -EINVAL;
}

static void iboot_rect_grow(struct drm_rect *r, const struct drm_rect *add)
{
	if (!drm_rect_visible(r)) {
		*r = *add;
		return;
	}
	r->x1 = min(r->x1, add->x1);
	r->y1 = min(r->y1, add->y1);
	r->x2 = max(r->x2, add->x2);
	r->y2 = max(r->y2, add->y2);
}

/* The current mode's refresh period, from its exact 16.16 rate. */
static s64 iboot_period_ns(struct dcp_iboot *ib)
{
	u32 fps = le32_to_cpu(ib->cur_mode.fps);

	if (fps < (24 << 16))
		fps = 60 << 16;
	return div64_u64((u64)NSEC_PER_SEC << 16, fps);
}

/* Whether a frame may be shown: the display is on, set up and alive. */
static bool iboot_scanning_locked(struct dcp_iboot *ib)
{
	struct apple_rtkit *rtk = READ_ONCE(ib->dcp->rtk);

	return ib->powered && ib->mode_set && ib->disp.hpd && rtk &&
	       (!ib->hdr_active || READ_ONCE(ib->dcp->hdr.service)) &&
	       !READ_ONCE(ib->dcp->quiescing) && !iboot_rtk_crashed(rtk);
}

#define IBOOT_DIRECT_RETIRE_MIN_NS	(50LL * NSEC_PER_MSEC)
#define IBOOT_DIRECT_IDLE_TTL_NS	(1000LL * NSEC_PER_MSEC)
#define IBOOT_DIRECT_MAX_SIZE		SZ_256M

/*
 * Whether the hardware display pipe may still be scanning out. On unplug,
 * ib->powered is cleared even when SET_POWER(0) was skipped (busy audio DMA)
 * or failed; pipe_off_pending tracks that power-off has not succeeded yet.
 */
static bool iboot_pipe_powered_locked(const struct dcp_iboot *ib)
{
	return ib->powered || ib->pipe_off_pending;
}

static s64 iboot_direct_retire_grace_ns(struct dcp_iboot *ib)
{
	return max_t(s64, 2 * iboot_period_ns(ib), IBOOT_DIRECT_RETIRE_MIN_NS);
}

static bool iboot_direct_slot_evictable_locked(struct dcp_iboot *ib,
					       const struct dcp_iboot_direct_slot *slot,
					       ktime_t now, bool force)
{
	if (!slot->fb)
		return false;
	if (slot == ib->active_direct || slot == ib->pending_direct)
		return false;
	/*
	 * A pinned slot could not be parked while the pipe was powered; only
	 * a confirmed SET_POWER(0) (which clears pinned) or forced teardown
	 * may unmap it.
	 */
	if (slot->pinned)
		return force;
	if (force || !iboot_pipe_powered_locked(ib))
		return true;
	if (!slot->retired)
		return true;
	return ktime_to_ns(ktime_sub(now, slot->retired)) >=
	       iboot_direct_retire_grace_ns(ib);
}

static bool iboot_direct_slot_should_reap_locked(struct dcp_iboot *ib,
						 const struct dcp_iboot_direct_slot *slot,
						 ktime_t now, bool force)
{
	ktime_t ref_time;

	if (!iboot_direct_slot_evictable_locked(ib, slot, now, force))
		return false;
	if (force || !iboot_pipe_powered_locked(ib))
		return true;
	if (kref_read(&slot->fb->base.refcount) <= 1)
		return true;
	ref_time = slot->retired ?: slot->last_used;
	return ktime_to_ns(ktime_sub(now, ref_time)) >=
	       IBOOT_DIRECT_IDLE_TTL_NS;
}

static void iboot_direct_clear_slot_locked(struct dcp_iboot *ib,
					   struct dcp_iboot_direct_slot *slot,
					   struct drm_framebuffer **put_fbs,
					   unsigned int *nr_put)
{
	struct drm_framebuffer *fb = slot->fb;

	if (!fb)
		return;
	if (slot->dva && slot->mapped_size)
		iboot_direct_unmap(ib, slot->dva, slot->mapped_size);
	memset(slot, 0, sizeof(*slot));
	put_fbs[(*nr_put)++] = fb;
}

static void iboot_direct_put_fbs(struct drm_framebuffer **put_fbs,
				 unsigned int count)
{
	for (unsigned int i = 0; i < count; i++)
		drm_framebuffer_put(put_fbs[i]);
}

static unsigned int iboot_direct_reap_locked(struct dcp_iboot *ib, bool force,
					     struct drm_framebuffer **put_fbs)
{
	ktime_t now = ktime_get();
	unsigned int nr_put = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(ib->direct); i++) {
		struct dcp_iboot_direct_slot *slot = &ib->direct[i];

		if (iboot_direct_slot_should_reap_locked(ib, slot, now, force))
			iboot_direct_clear_slot_locked(ib, slot, put_fbs,
						       &nr_put);
	}
	return nr_put;
}

/*
 * Record a confirmed hardware SET_POWER(0) under ib->lock: the display pipe
 * is no longer fetching, so any previously pinned direct-scanout slots can
 * now be safely unmapped by subsequent reap calls.
 */
void dcp_iboot_direct_power_off_locked(struct dcp_iboot *ib)
{
	ib->powered = false;
	ib->pipe_off_pending = false;
	for (unsigned int i = 0; i < ARRAY_SIZE(ib->direct); i++)
		ib->direct[i].pinned = false;
}

void dcp_iboot_direct_reap(struct dcp_iboot *ib)
{
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	unsigned int nr_put;

	mutex_lock(&ib->lock);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
}

static struct drm_framebuffer *
iboot_set_restore_direct_locked(struct dcp_iboot *ib,
				struct drm_framebuffer *fb,
				u32 w, u32 h, u32 pitch)
{
	struct drm_framebuffer *old = ib->restore_direct_fb;

	if (old == fb) {
		if (fb) {
			ib->restore_direct_w = w;
			ib->restore_direct_h = h;
			ib->restore_direct_pitch = pitch;
		}
		return NULL;
	}
	if (fb) {
		drm_framebuffer_get(fb);
		ib->restore_direct_fb = fb;
		ib->restore_direct_w = w;
		ib->restore_direct_h = h;
		ib->restore_direct_pitch = pitch;
	} else {
		ib->restore_direct_fb = NULL;
		ib->restore_direct_w = 0;
		ib->restore_direct_h = 0;
		ib->restore_direct_pitch = 0;
	}
	return old;
}

static struct drm_framebuffer *
iboot_save_restore_direct_locked(struct dcp_iboot *ib)
{
	struct dcp_iboot_direct_slot *slot;
	u32 w, h, pitch;

	if (!ib->enabled || ib->hdr_active || ib->pending >= 0)
		return NULL;
	if (ib->pending_direct && ib->pending_direct->fb) {
		slot = ib->pending_direct;
		w = ib->pending_w;
		h = ib->pending_h;
		pitch = ib->pending_pitch;
	} else if (ib->active_direct && ib->active_direct->fb) {
		slot = ib->active_direct;
		w = slot->width;
		h = slot->height;
		pitch = slot->pitch;
	} else {
		return NULL;
	}
	return iboot_set_restore_direct_locked(ib, slot->fb, w, h, pitch);
}

static void iboot_clear_scan_buf_locked(struct dcp_iboot *ib, unsigned int buf)
{
	if (!ib->scan_dirty[buf] || !ib->scan_wc[buf] || !ib->scan[buf].size)
		return;
	memset(ib->scan_wc[buf], 0, ib->scan[buf].size);
	ib->scan_dirty[buf] = false;
	ib->stale[buf] = DRM_RECT_INIT(0, 0, INT_MAX / 2, INT_MAX / 2);
}

static void iboot_clear_retired_scans_locked(struct dcp_iboot *ib, ktime_t now)
{
	s64 period = iboot_period_ns(ib);

	if (!ib->active_direct)
		return;
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		if (!ib->scan_dirty[i])
			continue;
		if (!iboot_pipe_powered_locked(ib) || !ib->retired[i] ||
		    ktime_to_ns(ktime_sub(now, ib->retired[i])) >= period)
			iboot_clear_scan_buf_locked(ib, i);
	}
}

static unsigned int iboot_pick_park_buf_locked(struct dcp_iboot *ib)
{
	unsigned int best = ib->front;

	if (!ib->scan_dirty[best])
		return best;
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		if (!ib->scan_dva[i])
			continue;
		if (!ib->scan_dirty[i])
			return i;
		if (ktime_before(ib->retired[i], ib->retired[best]))
			best = i;
	}
	return best;
}

static void iboot_schedule_reap_locked(struct dcp_iboot *ib)
{
	ktime_t now = ktime_get();
	s64 grace = iboot_direct_retire_grace_ns(ib);
	s64 min_rem = S64_MAX;
	bool any = false;

	if (!ib->direct_reap_ready || !READ_ONCE(ib->ready))
		return;

	for (unsigned int i = 0; i < ARRAY_SIZE(ib->direct); i++) {
		const struct dcp_iboot_direct_slot *slot = &ib->direct[i];
		s64 target, elapsed, rem;

		if (!slot->fb || slot == ib->active_direct ||
		    slot == ib->pending_direct)
			continue;
		if (slot->pinned)
			continue;

		any = true;
		if (!iboot_pipe_powered_locked(ib)) {
			min_rem = 0;
			break;
		}
		if (kref_read(&slot->fb->base.refcount) <= 1) {
			if (!slot->retired) {
				min_rem = 0;
				break;
			}
			target = grace;
			elapsed = ktime_to_ns(ktime_sub(now, slot->retired));
		} else {
			ktime_t ref_time = slot->retired ?: slot->last_used;

			target = IBOOT_DIRECT_IDLE_TTL_NS;
			elapsed = ktime_to_ns(ktime_sub(now, ref_time));
		}
		rem = max_t(s64, 0, target - elapsed);
		min_rem = min(min_rem, rem);
	}

	if (ib->active_direct && min_rem > 0) {
		s64 period = iboot_period_ns(ib);

		for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
			s64 rem = 0;

			if (!ib->scan_dirty[i])
				continue;
			any = true;
			if (iboot_pipe_powered_locked(ib) && ib->retired[i]) {
				s64 elapsed = ktime_to_ns(ktime_sub(now,
								    ib->retired[i]));

				rem = max_t(s64, 0, period - elapsed);
			}
			min_rem = min(min_rem, rem);
		}
	}

	if (any)
		mod_delayed_work(system_freezable_wq, &ib->direct_reap_work,
				 nsecs_to_jiffies(min_rem) + 1);
}

static void iboot_direct_reap_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(to_delayed_work(work),
					    struct dcp_iboot, direct_reap_work);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	unsigned int nr_put;

	mutex_lock(&ib->lock);
	iboot_clear_retired_scans_locked(ib, ktime_get());
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	iboot_schedule_reap_locked(ib);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
}

/* Called with ib->drm.event_lock held (IRQs disabled). */
static void iboot_flip_send_event_locked(struct dcp_iboot *ib)
{
	struct drm_pending_vblank_event *event = ib->flip_event;
	bool put_vblank = ib->flip_vblank_ref;

	if (!event)
		return;
	ib->flip_event = NULL;
	ib->flip_vblank_ref = false;
	drm_crtc_send_vblank_event(&ib->crtc, event);
	if (put_vblank)
		drm_crtc_vblank_put(&ib->crtc);
}

static enum hrtimer_restart iboot_flip_timer(struct hrtimer *t)
{
	struct dcp_iboot *ib = container_of(t, struct dcp_iboot, flip_timer);
	unsigned long flags;

	spin_lock_irqsave(&ib->drm.event_lock, flags);
	iboot_flip_send_event_locked(ib);
	spin_unlock_irqrestore(&ib->drm.event_lock, flags);
	return HRTIMER_NORESTART;
}

/*
 * Arm the latch timer for a held page-flip event after its delayed swap has
 * sent SET_SURFACE. If atomic_flush has not installed flip_event yet, leave
 * flip_wait_latch set so atomic_flush arms flip_timer itself.
 *
 * Called with ib->lock held (and event_lock not held).
 */
static void iboot_arm_held_flip_locked(struct dcp_iboot *ib)
{
	bool arm_timer = false;
	unsigned long flags;
	ktime_t deadline;

	if (!ib->flip_wait_latch)
		return;

	spin_lock_irqsave(&ib->drm.event_lock, flags);
	if (ib->flip_event) {
		deadline = ib->flip_deadline;
		ib->flip_wait_latch = false;
		ib->flip_pending_swap = false;
		if (!ktime_before(ktime_get(), deadline))
			iboot_flip_send_event_locked(ib);
		else
			arm_timer = true;
	}
	spin_unlock_irqrestore(&ib->drm.event_lock, flags);

	if (arm_timer)
		iboot_arm_flip_timer(ib, deadline);
}

/*
 * Cancel flip_timer and deliver any held page-flip event immediately so
 * teardown, disable, or error paths never stall a waiting commit.
 *
 * Called with ib->lock held (and event_lock not held).
 */
static void iboot_complete_flip_event_locked(struct dcp_iboot *ib)
{
	unsigned long flags;

	hrtimer_cancel(&ib->flip_timer);
	ib->flip_pending_swap = false;
	ib->flip_wait_latch = false;
	spin_lock_irqsave(&ib->drm.event_lock, flags);
	iboot_flip_send_event_locked(ib);
	spin_unlock_irqrestore(&ib->drm.event_lock, flags);
}

/*
 * Park the display pipe back onto the persistent, max-mode-sized static
 * scanout buffer before any modeset, power-off, link teardown, or KMS stop.
 * While switching modes or idling across unbind/S2R, the firmware may continue
 * scanning the last SET_SURFACE address with the new mode's geometry; keeping
 * it on a clean static buffer prevents IOMFB axi_rd_err and avoids flashing an
 * ancient copied frame.
 *
 * Called with ib->lock held.
 */
static void iboot_park_scanout_locked(struct dcp_iboot *ib, bool wait_latch)
{
	ktime_t now;

	iboot_cancel_swap_locked(ib);
	if (ib->active_direct) {
		struct dcp_iboot_direct_slot *old = ib->active_direct;
		u32 w = ib->mode_set ? le32_to_cpu(ib->cur_mode.width) : ib->boot_w;
		u32 h = ib->mode_set ? le32_to_cpu(ib->cur_mode.height) : ib->boot_h;
		unsigned int park_buf = iboot_pick_park_buf_locked(ib);
		bool pipe_on = iboot_pipe_powered_locked(ib);
		bool parked = !pipe_on;
		u32 pitch;

		if (!w || !h) {
			w = old->width ?: 1280;
			h = old->height ?: 720;
		}
		pitch = ALIGN(w * 4, 64);

		if (pipe_on && iboot_scanning_locked(ib) &&
		    ib->scan_dva[park_buf]) {
			int ret;

			iboot_clear_scan_buf_locked(ib, park_buf);
			/* Ensure the static buffer is visible before parking. */
			wmb();
			ret = iboot_set_surface(ib->dcp, ib->scan_dva[park_buf],
						w, h, pitch, ib->hdr_active);
			if (ret) {
				dev_err(ib->dcp->dev,
					"park set_surface failed: %d\n", ret);
			} else {
				ib->front = park_buf;
				parked = true;
			}
		}

		ib->active_direct = NULL;
		WRITE_ONCE(ib->active_direct_fb, NULL);
		for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
			ib->stale[i] = DRM_RECT_INIT(0, 0, INT_MAX / 2,
						     INT_MAX / 2);

		if (parked) {
			now = ktime_get();
			old->pinned = false;
			old->retired = now;
			if (pipe_on) {
				ib->direct_last_retired = now;
				ib->last_swap = now;
			}
			iboot_schedule_reap_locked(ib);
		} else {
			/*
			 * Parking SET_SURFACE failed or firmware crashed while
			 * powered: the pipe may still fetch @old, so keep its
			 * DART mapping alive until a confirmed SET_POWER(0) or
			 * teardown.
			 */
			old->pinned = true;
			old->retired = 0;
		}
	}

	/*
	 * Even if active_direct was cleared by a recent swap back to
	 * scan[front], the pipe only latches SET_SURFACE at the next frame
	 * start. Wait one refresh plus margin from the latest direct
	 * retirement so no in-flight scanout frame can still fetch a direct
	 * framebuffer DVA during the following modeset or unmap.
	 */
	if (wait_latch && ib->direct_last_retired) {
		if (iboot_scanning_locked(ib)) {
			s64 latch_ns = iboot_period_ns(ib) + 2 * NSEC_PER_MSEC;
			s64 elapsed = ktime_to_ns(ktime_sub(ktime_get(),
							    ib->direct_last_retired));

			if (elapsed < latch_ns)
				iboot_park_sleep_ns(ib, latch_ns - elapsed);
		}
		if (!ib->active_direct)
			ib->direct_last_retired = 0;
	}

	iboot_complete_flip_event_locked(ib);
}

static void iboot_park_and_clear_restore(struct dcp_iboot *ib)
{
	struct drm_framebuffer *put_restore;

	mutex_lock(&ib->lock);
	put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	iboot_park_scanout_locked(ib, true);
	mutex_unlock(&ib->lock);
	if (put_restore)
		drm_framebuffer_put(put_restore);
}

static bool iboot_direct_eligible(const struct drm_framebuffer *fb,
				  const struct drm_gem_object *obj,
				  const struct drm_rect *src, u32 w, u32 h)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	u64 min_pitch, needed;

	if (!fb || !obj || !w || !h)
		return false;
	if (fb->modifier != DRM_FORMAT_MOD_LINEAR)
		return false;
	if (!fb->format || fb->format->num_planes != 1)
		return false;
	if (fb->format->format != DRM_FORMAT_XRGB8888 &&
	    fb->format->format != DRM_FORMAT_ARGB8888)
		return false;
	if (src->x1 != 0 || src->y1 != 0 || fb->offsets[0] != 0)
		return false;
	min_pitch = (u64)w * 4;
	if (fb->pitches[0] < min_pitch || !IS_ALIGNED(fb->pitches[0], 64))
		return false;
	if (check_mul_overflow((u64)h, (u64)fb->pitches[0], &needed))
		return false;
	if (!obj->size || needed > obj->size ||
	    obj->size > IBOOT_DIRECT_MAX_SIZE ||
	    !IS_ALIGNED(obj->size, step))
		return false;
	return true;
}

static void iboot_sync_sgt_range(struct sg_table *sgt, size_t start,
				 size_t len)
{
	struct sg_mapping_iter miter;

	if (!sgt || !len)
		return;
	sg_miter_start(&miter, sgt->sgl, sgt->orig_nents,
		       SG_MITER_FROM_SG | SG_MITER_LOCAL);
	if (start && !sg_miter_skip(&miter, start))
		goto out;
	while (len && sg_miter_next(&miter)) {
		size_t chunk = min(len, miter.length);

		arch_wb_cache_pmem(miter.addr, chunk);
		len -= chunk;
	}
out:
	sg_miter_stop(&miter);
}

static struct dcp_iboot_direct_slot *
iboot_direct_find_slot_locked(struct dcp_iboot *ib,
			      const struct drm_framebuffer *fb)
{
	for (unsigned int i = 0; i < ARRAY_SIZE(ib->direct); i++)
		if (ib->direct[i].fb == fb)
			return &ib->direct[i];
	return NULL;
}

static struct dcp_iboot_direct_slot *
iboot_direct_alloc_slot_locked(struct dcp_iboot *ib,
			       struct drm_framebuffer **put_fbs,
			       unsigned int *nr_put)
{
	struct dcp_iboot_direct_slot *victim = NULL;
	ktime_t now = ktime_get();

	for (unsigned int i = 0; i < ARRAY_SIZE(ib->direct); i++) {
		struct dcp_iboot_direct_slot *slot = &ib->direct[i];

		if (!slot->fb)
			return slot;
		if (iboot_direct_slot_evictable_locked(ib, slot, now, false) &&
		    (!victim || ktime_before(slot->last_used, victim->last_used)))
			victim = slot;
	}
	if (!victim)
		return NULL;
	iboot_direct_clear_slot_locked(ib, victim, put_fbs, nr_put);
	return victim;
}

/* Show direct slot @slot. Called with ib->lock held. */
static int iboot_swap_direct_locked(struct dcp_iboot *ib,
				    struct dcp_iboot_direct_slot *slot,
				    u32 w, u32 h, u32 pitch)
{
	struct dcp_iboot_direct_slot *prev = ib->active_direct;
	ktime_t now;
	int ret;

	if (!iboot_scanning_locked(ib) || ib->hdr_active || !slot ||
	    !slot->fb || !slot->dva)
		return -EINVAL;

	/* The pipe must see the frame before it is swapped in. */
	wmb();
	if (prev == slot && slot->width == w && slot->height == h &&
	    slot->pitch == pitch) {
		slot->last_used = ktime_get();
		return 0;
	}

	ret = iboot_set_surface(ib->dcp, slot->dva, w, h, pitch, false);
	if (ret) {
		dev_err_ratelimited(ib->dcp->dev, "direct swap failed: %d\n",
				    ret);
		return ret;
	}

	now = ktime_get();
	ib->last_swap = now;
	if (prev && prev != slot) {
		prev->retired = now;
		ib->direct_last_retired = now;
	} else if (!prev) {
		ib->retired[ib->front] = now;
		/* Shadow buffers no longer hold the live screen contents. */
		for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
			ib->stale[i] = DRM_RECT_INIT(0, 0, INT_MAX / 2,
						     INT_MAX / 2);
	}
	slot->width = w;
	slot->height = h;
	slot->pitch = pitch;
	slot->retired = 0;
	slot->pinned = false;
	slot->last_used = now;
	ib->active_direct = slot;
	WRITE_ONCE(ib->active_direct_fb, slot->fb);
	if (prev != slot)
		iboot_schedule_reap_locked(ib);
	return 0;
}

/* Show scan[buf]. Called with ib->lock held. */
static int iboot_swap_locked(struct dcp_iboot *ib, unsigned int buf, u32 w,
			     u32 h, u32 pitch)
{
	ktime_t now;
	int ret;

	if (!iboot_scanning_locked(ib))
		return -EINVAL;

	/* The pipe must see the whole frame before it is swapped in. */
	wmb();
	ret = iboot_set_surface(ib->dcp, ib->scan_dva[buf], w, h, pitch,
				ib->hdr_active);
	if (ret) {
		/* Still on the old buffer, which misses this frame. */
		dev_err_ratelimited(ib->dcp->dev, "swap failed: %d\n", ret);
		if (!ib->active_direct)
			ib->stale[ib->front] = DRM_RECT_INIT(0, 0, INT_MAX / 2,
							     INT_MAX / 2);
		return ret;
	}
	now = ktime_get();
	ib->last_swap = now;
	if (ib->active_direct) {
		ib->active_direct->retired = now;
		ib->direct_last_retired = now;
		ib->active_direct = NULL;
		WRITE_ONCE(ib->active_direct_fb, NULL);
		ib->flip_pending_swap = false;
		ib->flip_wait_latch = true;
		ib->flip_deadline = ktime_add_ns(now, iboot_period_ns(ib));
		iboot_schedule_reap_locked(ib);
	} else {
		ib->retired[ib->front] = now;
	}
	ib->front = buf;
	return 0;
}

static void iboot_swap_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(work, struct dcp_iboot, swap_work);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	unsigned int nr_put = 0;

	mutex_lock(&ib->lock);
	if (ib->pending_direct) {
		struct dcp_iboot_direct_slot *slot = ib->pending_direct;
		int ret;

		ib->pending_direct = NULL;
		ret = iboot_swap_direct_locked(ib, slot, ib->pending_w,
					       ib->pending_h,
					       ib->pending_pitch);
		if (!ret) {
			ib->flip_pending_swap = false;
			ib->flip_wait_latch = true;
			ib->flip_deadline = ktime_add_ns(ib->last_swap,
							 iboot_period_ns(ib));
			iboot_arm_held_flip_locked(ib);
		} else {
			iboot_complete_flip_event_locked(ib);
		}
	} else if (ib->pending >= 0) {
		bool had_flip_wait = ib->flip_pending_swap;
		int buf = ib->pending;
		int ret;

		ib->pending = -1;
		ret = iboot_swap_locked(ib, buf, ib->pending_w,
					ib->pending_h, ib->pending_pitch);
		if (!ret && had_flip_wait) {
			ib->flip_pending_swap = false;
			if (!ib->flip_wait_latch) {
				ib->flip_wait_latch = true;
				ib->flip_deadline = ktime_add_ns(ib->last_swap,
								 iboot_period_ns(ib));
			}
			iboot_arm_held_flip_locked(ib);
		} else if (had_flip_wait) {
			iboot_complete_flip_event_locked(ib);
		}
	} else if (ib->flip_pending_swap) {
		iboot_complete_flip_event_locked(ib);
	}
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
}

static enum hrtimer_restart iboot_swap_timer(struct hrtimer *t)
{
	struct dcp_iboot *ib = container_of(t, struct dcp_iboot, swap_timer);

	queue_work(system_highpri_wq, &ib->swap_work);
	return HRTIMER_NORESTART;
}

static struct dcp_iboot_direct_slot *
iboot_direct_get_or_map_slot_locked(struct dcp_iboot *ib,
				    struct drm_framebuffer *fb,
				    struct drm_gem_object *obj,
				    u32 w, u32 h, u32 pitch, bool *new_slot,
				    struct drm_framebuffer **put_fbs,
				    unsigned int *nr_put)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);
	struct dcp_iboot_direct_slot *slot;
	struct sg_table local_sgt;
	struct sg_table *sgt;
	bool imported = drm_gem_is_imported(obj);
	bool free_sgt = false;
	dma_addr_t dva = 0;
	int ret;

	*new_slot = false;
	slot = iboot_direct_find_slot_locked(ib, fb);
	if (slot)
		return slot;

	if (imported) {
		if (!dma_obj->sgt ||
		    !dcp_iboot_sgt_pages_ok(dma_obj->sgt, obj->size))
			return NULL;
		sgt = dma_obj->sgt;
	} else {
		if (!dma_obj->vaddr)
			return NULL;
		ret = dma_get_sgtable(drm_dev_dma_dev(obj->dev),
				      &local_sgt, dma_obj->vaddr,
				      dma_obj->dma_addr, obj->size);
		if (ret)
			return NULL;
		sgt = &local_sgt;
		free_sgt = true;
	}

	slot = iboot_direct_alloc_slot_locked(ib, put_fbs, nr_put);
	if (!slot) {
		if (free_sgt)
			sg_free_table(&local_sgt);
		return NULL;
	}

	ret = iboot_direct_map_sgt(ib, sgt, obj->size, dma_obj->dma_addr, &dva);
	if (free_sgt)
		sg_free_table(&local_sgt);
	if (ret)
		return NULL;

	drm_framebuffer_get(fb);
	slot->fb = fb;
	slot->dva = dva;
	slot->mapped_size = obj->size;
	slot->width = w;
	slot->height = h;
	slot->pitch = pitch;
	slot->retired = 0;
	slot->pinned = false;
	slot->last_used = ktime_get();
	*new_slot = true;
	return slot;
}

static struct drm_framebuffer *
iboot_restore_direct_locked(struct dcp_iboot *ib, u32 w, u32 h,
			    struct drm_framebuffer **put_fbs,
			    unsigned int *nr_put)
{
	struct drm_framebuffer *fb = ib->restore_direct_fb;
	u32 rw = ib->restore_direct_w;
	u32 rh = ib->restore_direct_h;
	u32 pitch = ib->restore_direct_pitch;
	struct dcp_iboot_direct_slot *slot;
	struct drm_gem_object *obj;
	bool new_slot = false;

	if (!fb || !iboot_scanning_locked(ib))
		return NULL;

	fb = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	if (!fb || ib->hdr_active || rw != w || rh != h)
		return fb;

	obj = drm_gem_fb_get_obj(fb, 0);
	if (!obj)
		return fb;

	if (drm_gem_is_imported(obj)) {
		struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);

		if (!dma_obj->sgt ||
		    !dcp_iboot_sgt_pages_ok(dma_obj->sgt, obj->size))
			return fb;
		iboot_sync_sgt_range(dma_obj->sgt, 0, (size_t)h * pitch);
	}

	slot = iboot_direct_get_or_map_slot_locked(ib, fb, obj, w, h, pitch,
						   &new_slot, put_fbs, nr_put);
	if (!slot)
		return fb;

	if (iboot_swap_direct_locked(ib, slot, w, h, pitch) && new_slot)
		iboot_direct_clear_slot_locked(ib, slot, put_fbs, nr_put);
	return fb;
}

void dcp_iboot_direct_restore(struct dcp_iboot *ib)
{
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS + 1];
	struct drm_framebuffer *put_consumed = NULL;
	unsigned int nr_put = 0;

	mutex_lock(&ib->lock);
	if (ib->enabled && ib->cur_mode.valid && iboot_scanning_locked(ib)) {
		u32 w = le32_to_cpu(ib->cur_mode.width);
		u32 h = le32_to_cpu(ib->cur_mode.height);

		put_consumed = iboot_restore_direct_locked(ib, w, h, put_fbs,
							   &nr_put);
	}
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_consumed)
		drm_framebuffer_put(put_consumed);
}

/*
 * T8152 iBoot converts a PQ P3-D65 w30r layer to linear BT.2020 even
 * when SET_MODE selects a PQ link. The link needs the original HDR10
 * codes. Undo the layer conversion in code space during the shadow copy.
 *
 * Inverse ST 2084 EOTF, rounded to 10 bits at each input bin centre.
 * Keep zero exact. For i > 0, x = ((i + 0.5) / 1024) ^ (2610 / 16384).
 * Round 1023 * ((3424 + 77216 * x) / (4096 + 76544 * x)) ^ (2523 / 32).
 */
static const u16 iboot_pq_encode[1024] = {
	0, 338, 383, 414, 438, 457, 474, 488, 501, 512, 522, 532, 540, 548,
	556, 563, 569, 576, 582, 587, 593, 598, 603, 607, 612, 616, 620, 624,
	628, 632, 635, 639, 642, 646, 649, 652, 655, 658, 661, 664, 666, 669,
	672, 674, 677, 679, 682, 684, 686, 688, 691, 693, 695, 697, 699, 701,
	703, 705, 707, 709, 711, 712, 714, 716, 718, 719, 721, 723, 724, 726,
	728, 729, 731, 732, 734, 735, 737, 738, 740, 741, 742, 744, 745, 746,
	748, 749, 750, 752, 753, 754, 755, 757, 758, 759, 760, 761, 763, 764,
	765, 766, 767, 768, 769, 770, 771, 772, 773, 775, 776, 777, 778, 779,
	780, 781, 782, 783, 784, 784, 785, 786, 787, 788, 789, 790, 791, 792,
	793, 794, 794, 795, 796, 797, 798, 799, 800, 800, 801, 802, 803, 804,
	804, 805, 806, 807, 808, 808, 809, 810, 811, 811, 812, 813, 814, 814,
	815, 816, 816, 817, 818, 819, 819, 820, 821, 821, 822, 823, 823, 824,
	825, 825, 826, 827, 827, 828, 829, 829, 830, 831, 831, 832, 832, 833,
	834, 834, 835, 835, 836, 837, 837, 838, 838, 839, 840, 840, 841, 841,
	842, 842, 843, 844, 844, 845, 845, 846, 846, 847, 847, 848, 848, 849,
	850, 850, 851, 851, 852, 852, 853, 853, 854, 854, 855, 855, 856, 856,
	857, 857, 858, 858, 859, 859, 860, 860, 861, 861, 862, 862, 862, 863,
	863, 864, 864, 865, 865, 866, 866, 867, 867, 868, 868, 868, 869, 869,
	870, 870, 871, 871, 872, 872, 872, 873, 873, 874, 874, 875, 875, 875,
	876, 876, 877, 877, 877, 878, 878, 879, 879, 879, 880, 880, 881, 881,
	881, 882, 882, 883, 883, 883, 884, 884, 885, 885, 885, 886, 886, 886,
	887, 887, 888, 888, 888, 889, 889, 889, 890, 890, 891, 891, 891, 892,
	892, 892, 893, 893, 893, 894, 894, 894, 895, 895, 896, 896, 896, 897,
	897, 897, 898, 898, 898, 899, 899, 899, 900, 900, 900, 901, 901, 901,
	902, 902, 902, 903, 903, 903, 904, 904, 904, 905, 905, 905, 905, 906,
	906, 906, 907, 907, 907, 908, 908, 908, 909, 909, 909, 910, 910, 910,
	910, 911, 911, 911, 912, 912, 912, 913, 913, 913, 913, 914, 914, 914,
	915, 915, 915, 915, 916, 916, 916, 917, 917, 917, 917, 918, 918, 918,
	919, 919, 919, 919, 920, 920, 920, 921, 921, 921, 921, 922, 922, 922,
	922, 923, 923, 923, 924, 924, 924, 924, 925, 925, 925, 925, 926, 926,
	926, 926, 927, 927, 927, 928, 928, 928, 928, 929, 929, 929, 929, 930,
	930, 930, 930, 931, 931, 931, 931, 932, 932, 932, 932, 933, 933, 933,
	933, 934, 934, 934, 934, 935, 935, 935, 935, 936, 936, 936, 936, 936,
	937, 937, 937, 937, 938, 938, 938, 938, 939, 939, 939, 939, 940, 940,
	940, 940, 940, 941, 941, 941, 941, 942, 942, 942, 942, 942, 943, 943,
	943, 943, 944, 944, 944, 944, 944, 945, 945, 945, 945, 946, 946, 946,
	946, 946, 947, 947, 947, 947, 948, 948, 948, 948, 948, 949, 949, 949,
	949, 949, 950, 950, 950, 950, 950, 951, 951, 951, 951, 952, 952, 952,
	952, 952, 953, 953, 953, 953, 953, 954, 954, 954, 954, 954, 955, 955,
	955, 955, 955, 956, 956, 956, 956, 956, 957, 957, 957, 957, 957, 958,
	958, 958, 958, 958, 959, 959, 959, 959, 959, 960, 960, 960, 960, 960,
	960, 961, 961, 961, 961, 961, 962, 962, 962, 962, 962, 963, 963, 963,
	963, 963, 963, 964, 964, 964, 964, 964, 965, 965, 965, 965, 965, 965,
	966, 966, 966, 966, 966, 967, 967, 967, 967, 967, 967, 968, 968, 968,
	968, 968, 969, 969, 969, 969, 969, 969, 970, 970, 970, 970, 970, 970,
	971, 971, 971, 971, 971, 971, 972, 972, 972, 972, 972, 972, 973, 973,
	973, 973, 973, 974, 974, 974, 974, 974, 974, 975, 975, 975, 975, 975,
	975, 976, 976, 976, 976, 976, 976, 976, 977, 977, 977, 977, 977, 977,
	978, 978, 978, 978, 978, 978, 979, 979, 979, 979, 979, 979, 980, 980,
	980, 980, 980, 980, 980, 981, 981, 981, 981, 981, 981, 982, 982, 982,
	982, 982, 982, 983, 983, 983, 983, 983, 983, 983, 984, 984, 984, 984,
	984, 984, 985, 985, 985, 985, 985, 985, 985, 986, 986, 986, 986, 986,
	986, 986, 987, 987, 987, 987, 987, 987, 987, 988, 988, 988, 988, 988,
	988, 989, 989, 989, 989, 989, 989, 989, 990, 990, 990, 990, 990, 990,
	990, 991, 991, 991, 991, 991, 991, 991, 992, 992, 992, 992, 992, 992,
	992, 993, 993, 993, 993, 993, 993, 993, 993, 994, 994, 994, 994, 994,
	994, 994, 995, 995, 995, 995, 995, 995, 995, 996, 996, 996, 996, 996,
	996, 996, 997, 997, 997, 997, 997, 997, 997, 997, 998, 998, 998, 998,
	998, 998, 998, 999, 999, 999, 999, 999, 999, 999, 999, 1000, 1000, 1000,
	1000, 1000, 1000, 1000, 1000, 1001, 1001, 1001, 1001, 1001, 1001, 1001, 1002, 1002,
	1002, 1002, 1002, 1002, 1002, 1002, 1003, 1003, 1003, 1003, 1003, 1003, 1003, 1003,
	1004, 1004, 1004, 1004, 1004, 1004, 1004, 1004, 1005, 1005, 1005, 1005, 1005, 1005,
	1005, 1005, 1006, 1006, 1006, 1006, 1006, 1006, 1006, 1006, 1007, 1007, 1007, 1007,
	1007, 1007, 1007, 1007, 1008, 1008, 1008, 1008, 1008, 1008, 1008, 1008, 1008, 1009,
	1009, 1009, 1009, 1009, 1009, 1009, 1009, 1010, 1010, 1010, 1010, 1010, 1010, 1010,
	1010, 1011, 1011, 1011, 1011, 1011, 1011, 1011, 1011, 1011, 1012, 1012, 1012, 1012,
	1012, 1012, 1012, 1012, 1012, 1013, 1013, 1013, 1013, 1013, 1013, 1013, 1013, 1014,
	1014, 1014, 1014, 1014, 1014, 1014, 1014, 1014, 1015, 1015, 1015, 1015, 1015, 1015,
	1015, 1015, 1015, 1016, 1016, 1016, 1016, 1016, 1016, 1016, 1016, 1016, 1017, 1017,
	1017, 1017, 1017, 1017, 1017, 1017, 1017, 1018, 1018, 1018, 1018, 1018, 1018, 1018,
	1018, 1018, 1019, 1019, 1019, 1019, 1019, 1019, 1019, 1019, 1019, 1020, 1020, 1020,
	1020, 1020, 1020, 1020, 1020, 1020, 1021, 1021, 1021, 1021, 1021, 1021, 1021, 1021,
	1021, 1021, 1022, 1022, 1022, 1022, 1022, 1022, 1022, 1022, 1022, 1023, 1023, 1023,
	1023, 1023,
};

static u32 iboot_hdr_pixel(u32 xr30)
{
	int r = (xr30 >> 20) & 1023;
	int g = (xr30 >> 10) & 1023;
	int b = xr30 & 1023;
	int dr = r - g, db = b - g;
	int x, y, z;

	/*
	 * BT.2020 to P3-D65, Q14. Express the row sums as unity to keep
	 * neutrals exact. Even the largest sum fits in a signed int.
	 */
	x = r + ((5629 * dr - 1006 * db + 8192) >> 14);
	y = g + ((-1070 * dr - 172 * db + 8192) >> 14);
	z = b + ((46 * dr + 275 * db + 8192) >> 14);

	/* XR30's two padding bits are undefined. Supply an opaque layer. */
	return 0xc0000000U | ((u32)iboot_pq_encode[clamp(x, 0, 1023)] << 20) |
	       (iboot_pq_encode[clamp(y, 0, 1023)] << 10) |
	       iboot_pq_encode[clamp(z, 0, 1023)];
}

/*
 * The destination already starts at the clipped damage. Only the source
 * includes the framebuffer crop. Stage a short span so an imported I/O
 * mapping is read once and the write-combined scanout is never read.
 */
static void iboot_hdr_copy(void *dst, unsigned int pitch, const struct iosys_map *src,
			   unsigned int stride, const struct drm_rect *rect)
{
	unsigned int width = drm_rect_width(rect);
	__le32 span[64];

	for (int y = rect->y1; y < rect->y2; y++) {
		size_t start = (size_t)y * stride + rect->x1 * sizeof(*span);
		unsigned int n;

		for (unsigned int x = 0; x < width; x += n) {
			n = min_t(unsigned int, width - x, ARRAY_SIZE(span));
			iosys_map_memcpy_from(span, src, start + x * sizeof(*span),
					      n * sizeof(*span));
			for (unsigned int i = 0; i < n; i++)
				span[i] = cpu_to_le32(iboot_hdr_pixel(le32_to_cpu(span[i])));
			memcpy(dst + x * sizeof(*span), span, n * sizeof(*span));
		}
		dst += pitch;
	}
}

/*
 * Fast path: present @fb directly from its own backing pages via the display
 * pipe's DART, avoiding the CPU copy into scan[]. Returns true if handled
 * (including when nothing is scanning or HDR is active), or false to fall
 * back to the shadow CPU copy path.
 */
static bool iboot_try_direct_scanout(struct dcp_iboot *ib,
				     struct drm_framebuffer *fb,
				     struct drm_gem_object *obj,
				     const struct drm_rect *damage,
				     u32 w, u32 h)
{
	struct drm_gem_dma_object *dma_obj = to_drm_gem_dma_obj(obj);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS + 1];
	struct drm_framebuffer *put_restore = NULL;
	struct dcp_iboot_direct_slot *slot;
	unsigned int nr_put = 0;
	u32 pitch = fb->pitches[0];
	bool imported = drm_gem_is_imported(obj);
	bool synced_full = false;
	bool new_slot = false;
	bool handled = true;
	s64 period, since;

	if (!READ_ONCE(ib->ready) || READ_ONCE(ib->hdr_active))
		return true;

	/*
	 * Native dumb buffers are mapped write-combined into CPU address space;
	 * imported buffers may have been touched through a cacheable mapping by
	 * the exporter or userspace, while the display pipe does not snoop CPU
	 * caches. Validate the scatterlist and run cache writeback outside
	 * ib->lock so swap_work, HPD, and reap paths do not stall behind it.
	 */
	if (imported) {
		if (!dma_obj->sgt ||
		    !dcp_iboot_sgt_pages_ok(dma_obj->sgt, obj->size))
			return false;
		if (READ_ONCE(ib->active_direct_fb) == fb) {
			size_t start = (size_t)damage->y1 * pitch;
			size_t len = (size_t)(damage->y2 - damage->y1) * pitch;

			iboot_sync_sgt_range(dma_obj->sgt, start, len);
		} else {
			iboot_sync_sgt_range(dma_obj->sgt, 0,
					     (size_t)h * pitch);
			synced_full = true;
		}
	}

	mutex_lock(&ib->lock);
	if (!READ_ONCE(ib->ready) || ib->hdr_active)
		goto out_unlock;
	if (!iboot_scanning_locked(ib)) {
		if (ib->enabled)
			put_restore = iboot_set_restore_direct_locked(ib, fb,
								      w, h,
								      pitch);
		goto out_unlock;
	}

	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	slot = iboot_direct_get_or_map_slot_locked(ib, fb, obj, w, h, pitch,
						   &new_slot, put_fbs, &nr_put);
	if (!slot) {
		handled = false;
		goto out_unlock;
	}
	put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);

	/*
	 * If active_direct changed between the unlocked check above and taking
	 * ib->lock, fall back to a full-frame clean before switching surfaces.
	 */
	if (imported && !synced_full && (new_slot || slot != ib->active_direct))
		iboot_sync_sgt_range(dma_obj->sgt, 0, (size_t)h * pitch);

	/*
	 * Same surface and geometry already active: the pipe re-reads DRAM
	 * continuously every refresh, so no redundant SET_SURFACE RPC is
	 * needed. Cancel any superseded queued swap to another buffer.
	 */
	if (slot == ib->active_direct && slot->width == w &&
	    slot->height == h && slot->pitch == pitch) {
		bool cancelled_direct = !!ib->pending_direct;

		if (ib->pending >= 0 || cancelled_direct) {
			iboot_cancel_swap_locked(ib);
			iboot_complete_flip_event_locked(ib);
			if (cancelled_direct)
				iboot_schedule_reap_locked(ib);
		}
		/* Order WC/cache writes before returning for the next refresh. */
		wmb();
		slot->last_used = ktime_get();
		goto out_unlock;
	}

	period = iboot_period_ns(ib);
	since = ktime_to_ns(ktime_sub(ktime_get(), ib->last_swap));
	if (ib->pending < 0 && !ib->pending_direct &&
	    (!ib->mode_set || since >= period)) {
		if (!iboot_swap_direct_locked(ib, slot, w, h, pitch)) {
			/*
			 * Without a firmware frame-start IRQ or latch event,
			 * SET_SURFACE may not take effect for up to one full
			 * refresh period. Hold the flip event until then so
			 * explicit-sync and CPU-drawn clients cannot overwrite
			 * the outgoing scanout buffer while the pipe reads it.
			 */
			ib->flip_pending_swap = false;
			ib->flip_wait_latch = true;
			ib->flip_deadline = ktime_add_ns(ib->last_swap, period);
		} else if (new_slot) {
			iboot_direct_clear_slot_locked(ib, slot, put_fbs,
						       &nr_put);
		}
	} else {
		bool had_pending = ib->pending >= 0 || ib->pending_direct;

		ib->pending = -1;
		ib->pending_direct = slot;
		ib->pending_w = w;
		ib->pending_h = h;
		ib->pending_pitch = pitch;
		ib->flip_pending_swap = true;
		ib->flip_wait_latch = false;
		slot->last_used = ktime_get();
		if (!had_pending)
			iboot_arm_swap_timer(ib,
					     ktime_add_ns(ib->last_swap, period));
	}

out_unlock:
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	return handled;
}

/*
 * Present the updated frame. Compatible linear framebuffers go directly to the
 * display pipe via DART mapping with zero CPU copy. Ineligible framebuffers
 * (e.g. non-linear, cropped, unaligned stride, or DART pressure) fall back to
 * copying damaged regions into a triple-buffered shadow scanout buffer.
 *
 * SET_SURFACE returns before the pipe takes the buffer at its next frame
 * start, and there is no vblank interrupt. Several swaps within one refresh
 * let an older frame stay on screen (a cursor that jumps back), so swaps are
 * spaced one refresh apart: a frame that comes sooner waits for swap_timer,
 * which a newer frame overwrites.
 */
static void iboot_plane_atomic_update(struct drm_plane *plane,
				      struct drm_atomic_commit *state)
{
	struct drm_plane_state *old = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *new = drm_atomic_get_new_plane_state(state, plane);
	struct dcp_iboot *ib = to_dcp_iboot(plane->dev);
	struct drm_framebuffer *fb = new->fb;
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *put_restore = NULL;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect clip, source_clip, src, full, damage = { 0, 0, 0, 0 };
	struct drm_gem_object *obj;
	struct iosys_map dst, src_map, src_data;
	unsigned int pitch, back, nr_put = 0;
	u32 w, h;
	bool imported;
	s64 period, since;
	int ret;

	/*
	 * Park any active direct-scanout surface (and wait for latch) before
	 * returning when the plane is disabled on an active CRTC; otherwise
	 * atomic_flush would send the page-flip event while hardware still
	 * scans the outgoing client buffer.
	 */
	if (!fb || !new->visible) {
		iboot_park_and_clear_restore(ib);
		return;
	}
	src = DRM_RECT_INIT(new->src.x1 >> 16, new->src.y1 >> 16,
			    drm_rect_width(&new->src) >> 16,
			    drm_rect_height(&new->src) >> 16);
	w = drm_rect_width(&src);
	h = drm_rect_height(&src);
	full = DRM_RECT_INIT(0, 0, w, h);
	drm_atomic_helper_damage_iter_init(&iter, old, new);
	drm_atomic_for_each_plane_damage(&iter, &clip) {
		if (!drm_rect_intersect(&clip, &src))
			continue;
		drm_rect_translate(&clip, -src.x1, -src.y1);
		iboot_rect_grow(&damage, &clip);
	}
	if (!drm_rect_visible(&damage)) {
		if (old->fb == fb && old->visible)
			return;
		damage = full;
	}

	obj = drm_gem_fb_get_obj(fb, 0);
	if (iboot_direct_eligible(fb, obj, &src, w, h) &&
	    iboot_try_direct_scanout(ib, fb, obj, &damage, w, h))
		return;

	/*
	 * If the copied fallback cannot map the new buffer, park active_direct
	 * before returning so atomic_flush does not release the old buffer to
	 * userspace while the display pipe is still reading it.
	 */
	if (!obj) {
		iboot_park_and_clear_restore(ib);
		return;
	}
	imported = drm_gem_is_imported(obj);
	ret = drm_gem_vmap(obj, &src_map);
	if (ret) {
		dev_err_ratelimited(ib->dcp->dev,
				    "fallback vmap failed: %d\n", ret);
		iboot_park_and_clear_restore(ib);
		return;
	}
	if (imported) {
		ret = dma_buf_begin_cpu_access(obj->import_attach->dmabuf,
					       DMA_FROM_DEVICE);
		if (ret) {
			drm_gem_vunmap(obj, &src_map);
			iboot_park_and_clear_restore(ib);
			return;
		}
	}
	src_data = src_map;
	iosys_map_incr(&src_data, fb->offsets[0]);
	pitch = ALIGN(w * 4, 64);

	mutex_lock(&ib->lock);
	put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	if (!iboot_scanning_locked(ib) || iboot_deep_fb(fb) != ib->hdr_active)
		goto out;
	period = iboot_period_ns(ib);
	if (ib->pending >= 0) {
		back = ib->pending;
	} else {
		/* The other buffer that left the screen first. */
		unsigned int a = (ib->front + 1) % DCP_IBOOT_SCANOUT_BUFS;
		unsigned int b = (ib->front + 2) % DCP_IBOOT_SCANOUT_BUFS;
		s64 wait;

		back = ktime_before(ib->retired[a], ib->retired[b]) ? a : b;
		/* Off screen for a full refresh: only after a mode change. */
		wait = period - ktime_to_ns(ktime_sub(ktime_get(), ib->retired[back]));
		if (ib->mode_set && wait > 0)
			usleep_range(div_s64(wait, NSEC_PER_USEC),
				     div_s64(wait, NSEC_PER_USEC) + 100);
	}
	clip = ib->stale[back];
	iboot_rect_grow(&clip, &damage);
	if (drm_rect_intersect(&clip, &full)) {
		iosys_map_set_vaddr(&dst, ib->scan_wc[back]);
		iosys_map_incr(&dst, drm_fb_clip_offset(pitch, fb->format, &clip));
		source_clip = clip;
		drm_rect_translate(&source_clip, src.x1, src.y1);
		if (ib->hdr_active)
			iboot_hdr_copy(dst.vaddr, pitch, &src_data, fb->pitches[0],
				       &source_clip);
		else
			drm_fb_memcpy(&dst, &pitch, &src_data, fb, &source_clip);
		ib->scan_dirty[back] = true;
	}
	ib->stale[back] = (struct drm_rect){ 0, 0, 0, 0 };
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
		if (i != back)
			iboot_rect_grow(&ib->stale[i], &damage);
	if (back == ib->front && !ib->active_direct)
		goto out;

	since = ktime_to_ns(ktime_sub(ktime_get(), ib->last_swap));
	if (ib->pending < 0 && !ib->pending_direct &&
	    (!ib->mode_set || since >= period)) {
		iboot_swap_locked(ib, back, w, h, pitch);
		goto out;
	}
	{
		bool had_pending = ib->pending >= 0 || ib->pending_direct;

		if (ib->pending_direct) {
			ib->pending_direct = NULL;
			iboot_schedule_reap_locked(ib);
		}
		ib->pending_w = w;
		ib->pending_h = h;
		ib->pending_pitch = pitch;
		ib->pending = back;
		if (ib->active_direct ||
		    (ib->direct_last_retired &&
		     ktime_before(ktime_get(),
				  ktime_add_ns(ib->direct_last_retired,
					       period)))) {
			ib->flip_pending_swap = true;
			ib->flip_wait_latch = false;
		}
		if (!had_pending)
			iboot_arm_swap_timer(ib,
					     ktime_add_ns(ib->last_swap, period));
	}
out:
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	if (imported)
		dma_buf_end_cpu_access(obj->import_attach->dmabuf,
				       DMA_FROM_DEVICE);
	drm_gem_vunmap(obj, &src_map);
}

static const struct drm_plane_helper_funcs iboot_plane_helper = {
	.prepare_fb = drm_gem_plane_helper_prepare_fb,
	.atomic_check = iboot_plane_atomic_check,
	.atomic_update = iboot_plane_atomic_update,
};

static const struct drm_plane_funcs iboot_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	.atomic_create_state = drm_atomic_helper_plane_create_state,
	.atomic_duplicate_state = drm_atomic_helper_plane_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_plane_destroy_state,
};

static int iboot_crtc_atomic_check(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct drm_crtc_state *new = drm_atomic_get_new_crtc_state(state, crtc);
	struct dcp_iboot *ib = to_dcp_iboot(crtc->dev);

	/*
	 * No vblank interrupt: page-flip events come from a timer at the
	 * mode's refresh rate (drm_vblank_helper), so a compositor and its
	 * clients render once per refresh instead of as fast as commits
	 * complete. A commit that leaves the CRTC off gets no flush
	 * (commit_tail_rpm flushes active CRTCs only), so its event goes out
	 * at once, as before.
	 */
	new->no_vblank = !new->active;
	if (new->enable) {
		bool found;

		mutex_lock(&ib->lock);
		found = !!iboot_find_mode(ib, &new->mode);
		mutex_unlock(&ib->lock);
		if (!found)
			return -EINVAL;
	}
	return 0;
}

/* Do not interpret an SDR frame as PQ or a ten-bit frame as BGRA. */
static void iboot_blank_transition(struct dcp_iboot *ib)
{
	iboot_cancel_swap_locked(ib);
	/* A simultaneous downsize must also cover the old scanout geometry. */
	memset(ib->scan_wc[ib->front], 0, ib->scan[ib->front].size);
	ib->scan_dirty[ib->front] = false;
	/* Complete the black frame before the firmware changes its interpretation. */
	wmb();
}

/* Ask userspace for a fresh modeset once, outside the atomic commit. */
static void iboot_mode_error(struct dcp_iboot *ib)
{
	/* Fast reconnect must not replay a failed HDR commit as SDR. */
	ib->cur_mode.valid = 0;
	ib->mode_set = false;
	ib->restore_hbr3 = false;
	iboot_cancel_swap_locked(ib);
	if (!ib->hdr_failed) {
		ib->hdr_failed = true;
		WRITE_ONCE(ib->hdr_notify, true);
		dcp_iboot_hpd_event(ib);
	}
}

static void iboot_set_mode_failed(struct dcp_iboot *ib, const struct iboot_timing_mode *t,
				  bool hdr, int ret)
{
	t8152_block_hbr3(&ib->disp, "mode failed");
	dev_err(ib->dcp->dev, "set_mode failed: %d\n", ret);
	if (ib->hdr_active || hdr) {
		iboot_mode_error(ib);
		/* Only a SET_MODE that exhausted its retries needs a cold link. */
		if (ret == -EIO)
			iboot_queue_relink(ib);
	} else if (iboot_queue_relink(ib)) {
		ib->cur_mode = *t;
	}
}

/* SET_MODE, then the scanout buffer with the new mode's geometry. */
static int iboot_set_mode_locked(struct dcp_iboot *ib,
				 const struct iboot_timing_mode *t,
				 const struct iboot_color_mode *c, bool hdr)
{
	int ret;

	/*
	 * Park back onto the persistent max-mode-sized static scanout buffer
	 * before SET_MODE: while switching modes the pipe briefly scans the
	 * current surface with the new mode's geometry, so scanning a smaller
	 * or transient Linux framebuffer triggers IOMFB axi_rd_err.
	 */
	iboot_park_scanout_locked(ib, true);

	/*
	 * Right after power on the firmware may still train the link, and it
	 * fails SET_MODE with an error status until the link is up. It sends
	 * no message once it is: the DPTX calls it makes while training (link
	 * configuration, rate, lane count) have no last one, and a sink can
	 * be trained twice in a row. So SET_MODE is retried. In the traced
	 * J873g modesets the link was up 76 to 229 ms after power on; one
	 * failed SET_MODE takes about 200 ms itself, so 200 ms between tries
	 * cover a second training, and five tries give up after about two
	 * seconds. On USB-C the DP alt mode reentry below takes over then.
	 */
	if (ib->hdr_active && !hdr) {
		ret = dcp_hdr_infoframe_stop(ib->dcp, true);
		if (ret) {
			iboot_mode_error(ib);
			return ret;
		}
	}
	if (ib->hdr_active != hdr)
		iboot_blank_transition(ib);
	for (int i = 0; i < 5; i++) {
		ret = iboot_set_mode_hw(ib->dcp, t, c);
		if (ret != -EIO)
			break;
		msleep(200);
	}
	if (ret) {
		iboot_set_mode_failed(ib, t, hdr, ret);
		return ret;
	}
	ib->relink_pending = false;
	ib->cur_mode = *t;
	WRITE_ONCE(ib->hdr_active, hdr);
	if (hdr) {
		dcp_hdr_metadata_replay(ib->dcp);
		ret = dcp_hdr_metadata_set(ib->dcp, &ib->hdr_metadata, true);
		if (ret) {
			iboot_mode_error(ib);
			return ret;
		}
	}
	ib->mode_set = true;
	/* The buffers hold the old geometry: the next frame is copied whole. */
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
		ib->stale[i] = DRM_RECT_INIT(0, 0, INT_MAX / 2, INT_MAX / 2);
	/* A pending frame has the old geometry. */
	iboot_cancel_swap_locked(ib);
	/* As the bootloader swaps after a modeset. */
	ret = iboot_set_surface(ib->dcp, ib->scan_dva[ib->front],
				le32_to_cpu(t->width), le32_to_cpu(t->height),
				ALIGN(le32_to_cpu(t->width) * 4, 64),
				ib->hdr_active);
	if (ret) {
		if (ib->dp_hdr)
			iboot_mode_error(ib);
		dev_err(ib->dcp->dev, "set_surface failed: %d\n", ret);
	} else {
		ib->hdr_failed = false;
		WRITE_ONCE(ib->hdr_notify, false);
	}
	return ret;
}

/*
 * The mode the bootloader set: the fastest of the boot picture's size, up to
 * 60 Hz. One that a converter added on its own (see iboot_preferred()) is not
 * the sink's, and the bootloader skips it too, so it is the last choice.
 */
static const struct iboot_timing_mode *iboot_boot_mode(struct dcp_iboot *ib)
{
	const struct iboot_timing_mode *best = NULL;

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		const struct iboot_timing_mode *t = &ib->tmodes[i];
		bool added = t->flags[0] & 0x40;
		bool best_added = best && (best->flags[0] & 0x40);

		if (!t->valid || le32_to_cpu(t->width) != ib->boot_w ||
		    le32_to_cpu(t->height) != ib->boot_h ||
		    iboot_refresh(t) > 60)
			continue;
		if (!best || (best_added && !added) ||
		    (best_added == added &&
		     le32_to_cpu(t->fps) > le32_to_cpu(best->fps)))
			best = t;
	}
	return best;
}

/*
 * The boot mode again: a display powered on without SET_MODE counts as idle
 * to the firmware's AV stack, which powers the link off after 30 s.
 */
int dcp_iboot_set_boot_mode(struct dcp_iboot *ib)
{
	const struct iboot_timing_mode *best;
	const struct iboot_color_mode *c;
	int ret = -ENOENT;

	mutex_lock(&ib->lock);
	best = iboot_boot_mode(ib);
	c = iboot_find_color(ib);
	if (best && c)
		ret = iboot_set_mode_locked(ib, best, c, false);
	mutex_unlock(&ib->lock);
	return ret;
}

/*
 * The DCPAV service starts the firmware's idle power off timer when its video
 * interface comes up: until a SET_MODE follows, it counts the powered-on
 * display as idle and takes the link down 30 s later. The probe's SET_MODE
 * comes before the interface starts, so one follows it here.
 */
void dcp_iboot_reset_mode(struct dcp_iboot *ib)
{
	struct dcp_iboot_direct_slot *restore = NULL;
	const struct iboot_color_mode *c;
	u32 w = 0, h = 0, pitch = 0;

	mutex_lock(&ib->lock);
	c = ib->hdr_active ? iboot_hdr_color(ib) : iboot_find_color(ib);
	if (c && ib->powered && ib->mode_set) {
		if (!ib->hdr_active && ib->active_direct &&
		    ib->active_direct->fb) {
			restore = ib->active_direct;
			w = restore->width;
			h = restore->height;
			pitch = restore->pitch;
		}
		if (!iboot_set_mode_locked(ib, &ib->cur_mode, c, ib->hdr_active) &&
		    !ib->hdr_active && restore && restore->fb &&
		    w == le32_to_cpu(ib->cur_mode.width) &&
		    h == le32_to_cpu(ib->cur_mode.height))
			iboot_swap_direct_locked(ib, restore, w, h, pitch);
	}
	mutex_unlock(&ib->lock);
}

/*
 * From the AFK receive work of the DPAV endpoint: let the firmware finish
 * opening the interface before the SET_MODE, which waits for a reply that
 * another endpoint's receive work completes.
 */
void dcp_iboot_av_started(struct dcp_iboot *ib)
{
	queue_delayed_work(system_percpu_wq, &ib->av_work, msecs_to_jiffies(1000));
}

static void iboot_crtc_atomic_enable(struct drm_crtc *crtc,
				     struct drm_atomic_commit *state)
{
	struct drm_crtc_state *new = drm_atomic_get_new_crtc_state(state, crtc);
	struct dcp_iboot *ib = to_dcp_iboot(crtc->dev);
	struct apple_dcp *dcp = ib->dcp;
	struct drm_framebuffer *put_restore = NULL;
	const struct iboot_timing_mode *t;
	const struct iboot_color_mode *c;
	struct drm_connector_state *conn;
	bool hdr, connect_audio = false;
	int ret;

	conn = drm_atomic_get_new_connector_state(state, &ib->connector);
	hdr = ib->dp_hdr && conn && conn->hdr_output_metadata;
	mutex_lock(&ib->lock);
	if (ib->dp_release_pending || (hdr && !READ_ONCE(dcp->hdr.service)))
		goto out;
	if (!hdr && ib->dp_hdr && !ib->disp.on_hdmi && iboot_dsc_timing(&new->mode)) {
		iboot_mode_error(ib);
		goto out;
	}
	t = iboot_find_mode(ib, &new->mode);
	c = hdr ? iboot_hdr_color(ib) : iboot_find_color(ib);
	if (!t || !c || (hdr && !iboot_hdr_link(ib, &new->mode, t)))
		goto out;
	if (ib->restore_direct_fb &&
	    (hdr || ib->restore_direct_w != le32_to_cpu(t->width) ||
	     ib->restore_direct_h != le32_to_cpu(t->height)))
		put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	ib->enabled = true;
	/* The link still trains: detect sets this mode once the sink is there. */
	if (ib->sink_wait) {
		ib->cur_mode = *t;
		goto out;
	}
	if (!ib->powered) {
		/* The PHY starts cold first; the firmware then trains. */
		ret = ib->disp.phy->activate(&ib->disp);
		if (ret) {
			/* As in detect(): another DCP drives the HDMI port. */
			if (ret != -EBUSY)
				dev_err(dcp->dev, "PHY activation failed: %d\n", ret);
			goto out;
		}
		/* A pipe powered on without a surface fetches from a null base. */
		ret = iboot_set_surface(dcp, ib->scan_dva[ib->front],
					le32_to_cpu(t->width), le32_to_cpu(t->height),
					ALIGN(le32_to_cpu(t->width) * 4, 64),
					ib->hdr_active);
		if (ret) {
			dev_err(dcp->dev, "set_surface failed: %d\n", ret);
			goto out;
		}
		ret = iboot_set_power(dcp, true);
		if (ret) {
			dev_err(dcp->dev, "set_power failed: %d\n", ret);
			goto out;
		}
		ib->powered = true;
		ib->restore_hbr3 = false;
		ib->pipe_off_pending = false;
	}
	if (hdr)
		memcpy(&ib->hdr_metadata, conn->hdr_output_metadata->data,
		       sizeof(ib->hdr_metadata));
	if (ib->mode_set && ib->hdr_active == hdr && !memcmp(t, &ib->cur_mode, sizeof(*t))) {
		if (hdr && dcp_hdr_metadata_set(dcp, &ib->hdr_metadata, true))
			goto out;
		connect_audio = true;
		goto out;
	}
	dev_info(dcp->dev, "modeset %ux%u@%d\n", le32_to_cpu(t->width),
		 le32_to_cpu(t->height), iboot_refresh(t));
	/*
	 * As the bootloader configures a display: query the sink and both mode
	 * lists again before SET_MODE, and look the mode up in the fresh list.
	 * The DPTX port stays connected; reconnecting it here drops the link
	 * and the HDMI firmware then fails SET_MODE.
	 */
	ret = ibootep_set_power(dcp, true);
	if (!ret)
		ret = ibootep_get_hpd(dcp, NULL, NULL) < 0;
	if (!ret)
		ret = dcp_iboot_get_modes(ib);
	if (ret)
		dev_err(dcp->dev, "refreshing the modes failed: %d\n", ret);
	t = iboot_find_mode(ib, &new->mode);
	c = hdr ? iboot_hdr_color(ib) : iboot_find_color(ib);
	if (!t || !c || (hdr && !iboot_hdr_link(ib, &new->mode, t)))
		goto out;
	if (hdr && ret)
		goto out;
	if (!iboot_set_mode_locked(ib, t, c, hdr)) {
		ib->hpd_bounce_count = 0;
		connect_audio = true;
	}
out:
	if (connect_audio) {
		ib->audio_closed = false;
		if (hdr)
			drm_mode_copy(&ib->hdr_mode, &new->mode);
		else
			ib->hdr_mode.clock = 0;
	} else if (hdr || ib->hdr_active) {
		iboot_mode_error(ib);
	}
	mutex_unlock(&ib->lock);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	if (connect_audio)
		av_service_connect(dcp);
	drm_crtc_vblank_on(crtc);
}

static void iboot_crtc_atomic_disable(struct drm_crtc *crtc,
				      struct drm_atomic_commit *state)
{
	struct drm_crtc_state *new = drm_atomic_get_new_crtc_state(state, crtc);
	struct dcp_iboot *ib = to_dcp_iboot(crtc->dev);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *put_restore;
	unsigned int nr_put = 0;
	int ret, idx;

	drm_crtc_vblank_off(crtc);
	/* A mode change: SET_MODE alone switches, as before. */
	if (new->active) {
		dcp_hdcp_link_changed(ib->dcp);
		return;
	}
	/*
	 * After an unbind the firmware session is retained as it is, and the
	 * shutdown commit only releases the state.
	 */
	if (!drm_dev_enter(crtc->dev, &idx)) {
		mutex_lock(&ib->lock);
		put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
		iboot_complete_flip_event_locked(ib);
		mutex_unlock(&ib->lock);
		if (put_restore)
			drm_framebuffer_put(put_restore);
		return;
	}
	/*
	 * Display off (DPMS, blanking): end any active HDCP session before
	 * powering down the pipe so the monitor sleeps cleanly.
	 */
	dcp_hdcp_quiesce(ib->dcp);
	mutex_lock(&ib->lock);
	ib->enabled = false;
	ib->relink_pending = false;
	put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	iboot_park_scanout_locked(ib, true);
	if (iboot_pipe_powered_locked(ib)) {
		ib->restore_hbr3 = ib->powered && ib->mode_set &&
				   ib->hdr_active && !ib->hdr_failed &&
				   t8152_mode_rate(&ib->disp) == DP_LINK_BW_8_1;
		if (ib->powered && ib->hdr_active)
			dcp_hdr_infoframe_stop(ib->dcp, true);
		ret = iboot_wait_audio_idle(ib->dcp);
		if (!ret)
			ret = iboot_set_power(ib->dcp, false);
		if (ret) {
			ib->restore_hbr3 = false;
			dev_err(ib->dcp->dev, "set_power off failed: %d\n", ret);
		} else {
			/*
			 * KMS stops the PHY directly. A late DEVICE_NOT_RESPONDING
			 * from the unpowered AUX path is not a training failure.
			 */
			t8152_hbr3_idle(&ib->disp);
			if (ib->dp_hdr)
				dcp_hdr_metadata_forget(ib->dcp);
			dev_info(ib->dcp->dev, "display off\n");
			dcp_iboot_direct_power_off_locked(ib);
			/* Nothing scans out: power the PHY down as well. */
			{
				int deact = ib->disp.phy->deactivate(&ib->disp);

				if (deact)
					dev_err(ib->dcp->dev,
						"PHY deactivate failed: %d\n",
						deact);
				/* A PHY timeout need not mean the old link survived. */
				if (!deact || ib->restore_hbr3)
					WRITE_ONCE(ib->disp.port[0].link_rate, 0);
				if (ib->restore_hbr3)
					WRITE_ONCE(ib->disp.port[0].lanes, 0);
			}
		}
		ib->mode_set = false;
	}
	if (!iboot_pipe_powered_locked(ib))
		nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	iboot_av_disconnect(ib->dcp);
	drm_dev_exit(idx);
}

static void iboot_crtc_atomic_flush(struct drm_crtc *crtc,
				    struct drm_atomic_commit *state)
{
	struct drm_device *dev = crtc->dev;
	struct dcp_iboot *ib = to_dcp_iboot(dev);
	struct drm_crtc_state *crtc_state =
		drm_atomic_get_new_crtc_state(state, crtc);
	struct drm_pending_vblank_event *event;
	bool wait_swap, wait_latch;
	ktime_t deadline = 0;

	spin_lock_irq(&dev->event_lock);
	event = crtc_state->event;
	crtc_state->event = NULL;
	spin_unlock_irq(&dev->event_lock);

	mutex_lock(&ib->lock);
	if (!event) {
		spin_lock_irq(&dev->event_lock);
		if (!ib->flip_event) {
			ib->flip_pending_swap = false;
			ib->flip_wait_latch = false;
		}
		spin_unlock_irq(&dev->event_lock);
		mutex_unlock(&ib->lock);
		return;
	}

	wait_swap = ib->flip_pending_swap;
	wait_latch = ib->flip_wait_latch;
	if (wait_latch) {
		deadline = ib->flip_deadline;
		ib->flip_wait_latch = false;
	}

	/*
	 * For direct-scanout commits and the first copied frame after a direct
	 * one, hold the page-flip event until SET_SURFACE has been sent and
	 * one refresh period has passed so userspace cannot reuse the previous
	 * direct-scanout buffer while the display pipe still scans it.
	 */
	if (wait_swap || wait_latch) {
		bool arm_timer = false;

		hrtimer_cancel(&ib->flip_timer);
		spin_lock_irq(&dev->event_lock);
		iboot_flip_send_event_locked(ib);
		if (!wait_swap && !ktime_before(ktime_get(), deadline)) {
			drm_crtc_send_vblank_event(crtc, event);
		} else {
			ib->flip_vblank_ref = drm_crtc_vblank_get(crtc) == 0;
			ib->flip_event = event;
			arm_timer = !wait_swap;
		}
		spin_unlock_irq(&dev->event_lock);

		if (arm_timer)
			iboot_arm_flip_timer(ib, deadline);
		mutex_unlock(&ib->lock);
		return;
	}
	mutex_unlock(&ib->lock);

	spin_lock_irq(&dev->event_lock);
	if (drm_crtc_vblank_get(crtc) == 0)
		drm_crtc_arm_vblank_event(crtc, event);
	else
		drm_crtc_send_vblank_event(crtc, event);
	spin_unlock_irq(&dev->event_lock);
}

static const struct drm_crtc_helper_funcs iboot_crtc_helper = {
	.atomic_check = iboot_crtc_atomic_check,
	.atomic_flush = iboot_crtc_atomic_flush,
	.atomic_enable = iboot_crtc_atomic_enable,
	.atomic_disable = iboot_crtc_atomic_disable,
};

static const struct drm_crtc_funcs iboot_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
	DRM_CRTC_VBLANK_TIMER_FUNCS,
};

static const struct drm_encoder_funcs iboot_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static void iboot_atomic_commit_tail(struct drm_atomic_commit *state)
{
	struct drm_device *dev = state->dev;

	/* drm_atomic_helper_commit_tail_rpm() with one step more */
	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_modeset_enables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, DRM_PLANE_COMMIT_ACTIVE_ONLY);
	drm_atomic_helper_fake_vblank(state);
	/* Once the hardware is done, the next commit may free this state. */
	dcp_hdcp_iboot_commit(state);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_wait_for_flip_done(dev, state);
	drm_atomic_helper_cleanup_planes(dev, state);
}

/* Modeset before the plane update, which copies at the new geometry. */
static const struct drm_mode_config_helper_funcs iboot_mode_config_helpers = {
	.atomic_commit_tail = iboot_atomic_commit_tail,
};

/* Include both objects on format changes, including connector-only requests. */
static int iboot_atomic_check(struct drm_device *dev, struct drm_atomic_commit *state)
{
	struct dcp_iboot *ib = to_dcp_iboot(dev);
	struct drm_plane_state *old, *new;
	struct drm_connector_state *conn;

	if (!ib->dp_hdr)
		return drm_atomic_helper_check(dev, state);

	new = drm_atomic_get_new_plane_state(state, &ib->plane);
	old = drm_atomic_get_old_plane_state(state, &ib->plane);
	conn = drm_atomic_get_new_connector_state(state, &ib->connector);
	if (new && new->fb && new->crtc &&
	    (!old || !old->fb || iboot_deep_fb(new->fb) != iboot_deep_fb(old->fb))) {
		conn = drm_atomic_get_connector_state(state, &ib->connector);
		if (IS_ERR(conn))
			return PTR_ERR(conn);
#ifdef CONFIG_DRM_FBDEV_EMULATION
		if (dev->fb_helper && new->fb == dev->fb_helper->fb) {
			drm_property_replace_blob(&conn->hdr_output_metadata, NULL);
			conn->colorspace = DRM_MODE_COLORIMETRY_DEFAULT;
		}
#endif
	}
	if (conn && conn->crtc) {
		new = drm_atomic_get_plane_state(state, &ib->plane);
		if (IS_ERR(new))
			return PTR_ERR(new);
		if (new->fb && iboot_deep_fb(new->fb) != !!conn->hdr_output_metadata)
			return -EINVAL;
	}

	return drm_atomic_helper_check(dev, state);
}

static const struct drm_mode_config_funcs iboot_mode_config_funcs = {
	/* fbdev writes reach the scanout buffer through the dirty damage */
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = iboot_atomic_check,
	.atomic_commit = drm_atomic_helper_commit,
};

/*
 * Release the link of a USB-C sink that does not answer, and have the port's
 * sink plugged again: the port's Type-C state still shows it, so the next
 * look at the ports connects it as a new one.
 */
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
static struct dcp_iboot *iboot_test_target;
static int (*iboot_test_relink_release_hw)(struct dcp_iboot *ib);
static int (*iboot_test_update_edid_hook)(struct drm_connector *connector,
					  const struct drm_edid *edid);
#endif

static int iboot_update_connector_edid(struct drm_connector *connector,
				       const struct drm_edid *edid)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	int (*hook)(struct drm_connector *connector,
		    const struct drm_edid *edid);
	struct dcp_iboot *target;

	/* Pairs with smp_store_release() when arming the KUnit hook. */
	hook = smp_load_acquire(&iboot_test_update_edid_hook);
	target = READ_ONCE(iboot_test_target);
	if (hook && target && connector == &target->connector)
		return hook(connector, edid);
#endif
	return drm_edid_connector_update(connector, edid);
}

static int iboot_relink_release_hw(struct dcp_iboot *ib)
{
	struct t8152_display *disp = &ib->disp;
	int ret;

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	int (*hook)(struct dcp_iboot *ib);
	struct dcp_iboot *target;

	/* Pairs with smp_store_release() when arming the KUnit hook. */
	hook = smp_load_acquire(&iboot_test_relink_release_hw);
	target = READ_ONCE(iboot_test_target);
	if (hook && ib && ib == target)
		return hook(ib);
#endif
	ret = t8152_dptx_disconnect(disp, 0);
	if (!ret)
		ret = dcp_iboot_wait_audio_dma_idle(ib->dcp);
	if (!ret)
		ret = ibootep_set_power(ib->dcp, false);
	if (!ret) {
		dcp_iboot_direct_power_off_locked(ib);
		ib->mode_set = false;
		ret = disp->phy->deactivate(disp);
	}
	return ret;
}

static void iboot_notify_hotplug(struct dcp_iboot *ib)
{
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
	/* Pairs with smp_store_release() when arming the KUnit hook. */
	if (smp_load_acquire(&iboot_test_relink_release_hw) &&
	    ib && ib == READ_ONCE(iboot_test_target))
		return;
#endif
	drm_kms_helper_hotplug_event(&ib->drm);
}

static void iboot_relink_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(work, struct dcp_iboot, relink_work);
	struct t8152_display *disp = &ib->disp;
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *put_restore = NULL;
	unsigned int nr_put = 0;
	int ret;

	mutex_lock(&ib->lock);
	/* A modeset, power-off or hotplug may have overtaken the work. */
	if (!ib->relink_pending) {
		mutex_unlock(&ib->lock);
		return;
	}
	ib->relink_pending = false;
	put_restore = iboot_save_restore_direct_locked(ib);
	iboot_park_scanout_locked(ib, true);
	if (iboot_defer_dp_release(ib)) {
		mutex_unlock(&ib->lock);
		if (put_restore)
			drm_framebuffer_put(put_restore);
		return;
	}
	dev_info(ib->dcp->dev, "USB-C sink does not answer, connecting it again\n");
	ret = iboot_relink_release_hw(ib);
	if (ret) {
		mutex_unlock(&ib->lock);
		if (put_restore)
			drm_framebuffer_put(put_restore);
		dev_err(ib->dcp->dev, "cannot release old DP link: %d\n", ret);
		return;
	}
	disp->hpd = 0;
	if (!iboot_pipe_powered_locked(ib))
		nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
	iboot_notify_hotplug(ib);
	dcp_iboot_hpd_event(ib);
}

static void iboot_hpd_work(struct work_struct *work)
{
	struct dcp_iboot *ib = container_of(to_delayed_work(work), struct dcp_iboot,
					    hpd_work);

	if (!READ_ONCE(ib->ready))
		return;
	if (xchg(&ib->hdr_notify, false)) {
		drm_connector_set_link_status_property(&ib->connector, DRM_MODE_LINK_STATUS_BAD);
		drm_kms_helper_connector_hotplug_event(&ib->connector);
	} else if (xchg(&ib->hdr_reprobe, false)) {
		drm_kms_helper_connector_hotplug_event(&ib->connector);
	}
	drm_helper_hpd_irq_event(&ib->drm);
	/*
	 * USB-C changes come from the ports' display switches. Look at the HDMI
	 * port while this DCP can take it: that also depends on the other DCPs.
	 */
	if (READ_ONCE(ib->ready) && ib->disp.hdmi_port)
		queue_delayed_work(system_freezable_wq, &ib->hpd_work,
				   msecs_to_jiffies(250));
}

/*
 * A USB-C port's Type-C state changed: look at the ports shortly. A HPD pulse
 * the port driver learns of after the fact comes as HPD low and high at once;
 * the delay takes both together.
 */
void dcp_iboot_hpd_event(struct dcp_iboot *ib)
{
	if (READ_ONCE(ib->ready))
		mod_delayed_work(system_freezable_wq, &ib->hpd_work,
				 msecs_to_jiffies(100));
}

/*
 * Both edges of the HDMI port's HPD line. A sink that wants the link anew, as
 * a TV waking up does, pulls HPD low for a moment and gives up on the source
 * if nothing happens; polling misses that. Up to 2 ms is a DisplayPort service
 * request of the converter instead, not an unplug.
 */
static void iboot_hdmi_hpd_edge(struct dcp_iboot *ib, bool high, ktime_t now)
{
	if (!high)
		ib->hpd_fell = now;
	else if (ktime_us_delta(now, ib->hpd_fell) <= IBOOT_IRQ_HPD_MAX_US)
		return;
	/* On a shared port, the sink of this DCP may be a USB-C display. */
	else if (ib->disp.hdmi || READ_ONCE(ib->disp.on_hdmi))
		WRITE_ONCE(ib->disp.hpd_bounced, true);
	dcp_iboot_hpd_event(ib);
}

static irqreturn_t iboot_hpd_irq(int irq, void *data)
{
	struct dcp_iboot *ib = data;

	iboot_hdmi_hpd_edge(ib, gpiod_get_value(ib->hpd_line), ktime_get());
	return IRQ_HANDLED;
}

/* Without the interrupt, the line is still polled. */
static void iboot_request_hpd_irq(struct dcp_iboot *ib)
{
	struct device *dev = ib->dcp->dev;
	int irq, ret;

	ib->hpd_line = t8152_hdmi_hpd_line(&ib->disp);
	if (!ib->hpd_line || gpiod_cansleep(ib->hpd_line))
		return;
	irq = gpiod_to_irq(ib->hpd_line);
	if (irq < 0)
		return;
	/* Every DCP that may take a shared port watches its line. */
	ret = devm_request_irq(dev, irq, iboot_hpd_irq,
			       IRQF_TRIGGER_RISING | IRQF_TRIGGER_FALLING |
			       IRQF_SHARED, "hdmi-hpd", ib);
	if (ret)
		dev_warn(dev, "HDMI: no HPD interrupt: %d\n", ret);
}

static void iboot_kms_stop_work(struct dcp_iboot *ib)
{
	WRITE_ONCE(ib->ready, false);
	/*
	 * hpd_work may schedule relink_work via connector detection and
	 * relink_work invokes dcp_iboot_hpd_event(). Stop hpd_work, drain
	 * relink_work, then cancel hpd_work again so neither can remain armed.
	 */
	cancel_delayed_work_sync(&ib->hpd_work);
	cancel_work_sync(&ib->relink_work);
	cancel_delayed_work_sync(&ib->hpd_work);
	hrtimer_cancel(&ib->swap_timer);
	cancel_work_sync(&ib->swap_work);
	if (ib->direct_reap_ready)
		cancel_delayed_work_sync(&ib->direct_reap_work);
}

/*
 * Pause KMS workers and park the live display pipe before S2R power-off.
 * Unlike dcp_iboot_kms_stop(), retain the last direct framebuffer for resume
 * and do not force-unmap pinned slots before SET_POWER(0) has succeeded.
 */
void dcp_iboot_kms_suspend(struct dcp_iboot *ib)
{
	struct drm_framebuffer *put_restore;

	if (!ib->kms_work_ready)
		return;

	iboot_kms_stop_work(ib);

	mutex_lock(&ib->lock);
	put_restore = iboot_save_restore_direct_locked(ib);
	iboot_park_scanout_locked(ib, true);
	mutex_unlock(&ib->lock);
	if (put_restore)
		drm_framebuffer_put(put_restore);
}

void dcp_iboot_kms_stop(struct dcp_iboot *ib)
{
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *put_restore;
	unsigned int nr_put = 0;

	if (!ib->kms_work_ready)
		return;

	iboot_kms_stop_work(ib);

	/*
	 * Park the live display pipe back onto the retained static scanout
	 * buffer and wait for it to latch before unmapping direct-scanout
	 * framebuffers and dropping their DRM references.
	 */
	mutex_lock(&ib->lock);
	put_restore = iboot_set_restore_direct_locked(ib, NULL, 0, 0, 0);
	iboot_park_scanout_locked(ib, true);
	nr_put = iboot_direct_reap_locked(ib, true, put_fbs);
	mutex_unlock(&ib->lock);
	iboot_direct_put_fbs(put_fbs, nr_put);
	if (put_restore)
		drm_framebuffer_put(put_restore);
}

static void iboot_swap_stop(void *data)
{
	dcp_iboot_kms_stop(data);
}

int dcp_iboot_kms_init(struct dcp_iboot *ib)
{
	struct drm_device *drm = &ib->drm;
	u32 max_w = 3840, max_h = 2160;
	int ret;

	ib->pending = -1;
	INIT_WORK(&ib->swap_work, iboot_swap_work);
	INIT_WORK(&ib->relink_work, iboot_relink_work);
	INIT_DELAYED_WORK(&ib->hpd_work, iboot_hpd_work);
	INIT_DELAYED_WORK(&ib->direct_reap_work, iboot_direct_reap_work);
	hrtimer_setup(&ib->swap_timer, iboot_swap_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	hrtimer_setup(&ib->flip_timer, iboot_flip_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	ib->direct_reap_ready = true;
	ib->kms_work_ready = true;
	ret = devm_add_action_or_reset(ib->dcp->dev, iboot_swap_stop, ib);
	if (ret)
		return ret;
	iboot_request_hpd_irq(ib);

	for (unsigned int i = 0; i < ib->nr_tmodes; i++) {
		max_w = max(max_w, le32_to_cpu(ib->tmodes[i].width));
		max_h = max(max_h, le32_to_cpu(ib->tmodes[i].height));
	}

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	ib->relink_time = jiffies - 61 * HZ;

	drm->mode_config.min_width = 320;
	drm->mode_config.min_height = 240;
	drm->mode_config.max_width = max_w;
	drm->mode_config.max_height = max_h;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &iboot_mode_config_funcs;
	drm->mode_config.helper_private = &iboot_mode_config_helpers;

	ret = drm_universal_plane_init(drm, &ib->plane, 0, &iboot_plane_funcs,
				       dcp_iboot_formats,
				       ib->dp_hdr ? ARRAY_SIZE(dcp_iboot_formats) : 2,
				       NULL, DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		return ret;
	drm_plane_helper_add(&ib->plane, &iboot_plane_helper);
	drm_plane_enable_fb_damage_clips(&ib->plane);
	/*
	 * Frames go out opaque, ARGB8888 ones too. With nothing below this
	 * plane "Pre-multiplied" looks the same, and older KWin sets it
	 * without checking that it is offered.
	 */
	ret = drm_plane_create_blend_mode_property(&ib->plane,
						   BIT(DRM_MODE_BLEND_PIXEL_NONE) |
						   BIT(DRM_MODE_BLEND_PREMULTI));
	if (ret)
		return ret;

	ret = drm_crtc_init_with_planes(drm, &ib->crtc, &ib->plane, NULL,
					&iboot_crtc_funcs, NULL);
	if (ret)
		return ret;
	drm_crtc_helper_add(&ib->crtc, &iboot_crtc_helper);

	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;

	ret = drm_encoder_init(drm, &ib->encoder, &iboot_encoder_funcs,
			       DRM_MODE_ENCODER_TMDS, NULL);
	if (ret)
		return ret;
	ib->encoder.possible_crtcs = drm_crtc_mask(&ib->crtc);

	ret = drm_connector_init(drm, &ib->connector, &iboot_connector_funcs,
				 ib->disp.hdmi ? DRM_MODE_CONNECTOR_HDMIA :
						 DRM_MODE_CONNECTOR_DisplayPort);
	if (ret)
		return ret;
	if (ib->dp_hdr) {
		ret = drm_mode_create_dp_colorspace_property(&ib->connector,
							     BIT(DRM_MODE_COLORIMETRY_BT2020_RGB));
		if (ret)
			return ret;
		ret = drm_connector_attach_colorspace_property(&ib->connector);
		if (ret)
			return ret;
		drm_connector_attach_hdr_output_metadata_property(&ib->connector);
	}
	drm_connector_helper_add(&ib->connector, &iboot_connector_helper);
	if (ib->disp.hpd_gpio)
		ib->connector.polled = DRM_CONNECTOR_POLL_CONNECT |
				       DRM_CONNECTOR_POLL_DISCONNECT |
				       (ib->disp.hdmi ? DRM_CONNECTOR_POLL_HPD : 0);
	else if (ib->disp.hdmi || ib->disp.usbc)
		ib->connector.polled = DRM_CONNECTOR_POLL_HPD;
	ret = drm_connector_attach_encoder(&ib->connector, &ib->encoder);
	if (ret)
		return ret;
	ret = dcp_hdcp_attach_iboot(ib);
	if (ret)
		return ret;

	drm_mode_config_reset(drm);
	return 0;
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
/*
 * KUnit tests for Apple DCP iBoot KMS mode validation, teardown ordering,
 * and EDID/mode-list locking.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <drm/drm_modeset_lock.h>

static u32 iboot_test_max_lanes_4(struct t8152_display *disp)
{
	return 4;
}

static const struct t8152_phy_ops iboot_test_phy_ops = {
	.max_lane_count = iboot_test_max_lanes_4,
	.max_link_rate = 40,
};

struct iboot_test_ctx {
	struct dcp_iboot *ib;
	struct apple_dcp dcp;
	struct completion relink_entered;
	struct work_struct probe_work;
	struct completion probe_done;
	struct drm_display_mode mode;
	struct drm_atomic_commit *atomic_state;
	enum drm_mode_status mode_status;
	int check_ret;
	int get_modes_ret;
	const struct drm_edid *seen_edid;
	u8 seen_edid_product_lo;
	bool saw_edid_while_locked;
	bool probe_work_init;
};

static struct iboot_test_ctx *iboot_test_active;

static void iboot_test_cleanup_ctx(void *data)
{
	struct iboot_test_ctx *tctx = data;
	struct dcp_iboot *ib = tctx->ib;

	if (tctx->probe_work_init)
		cancel_work_sync(&tctx->probe_work);
	if (ib && ib->kms_work_ready) {
		WRITE_ONCE(ib->ready, false);
		cancel_delayed_work_sync(&ib->hpd_work);
		cancel_work_sync(&ib->relink_work);
		cancel_delayed_work_sync(&ib->hpd_work);
		hrtimer_cancel(&ib->swap_timer);
		cancel_work_sync(&ib->swap_work);
		hrtimer_cancel(&ib->flip_timer);
		if (ib->direct_reap_ready)
			cancel_delayed_work_sync(&ib->direct_reap_work);
	}
	if (!ib || READ_ONCE(iboot_test_target) == ib) {
		WRITE_ONCE(iboot_test_relink_release_hw, NULL);
		WRITE_ONCE(iboot_test_update_edid_hook, NULL);
		/* Ensure hooks are cleared before clearing the target pointer. */
		smp_wmb();
		WRITE_ONCE(iboot_test_target, NULL);
		WRITE_ONCE(iboot_test_active, NULL);
	}
	if (ib) {
		if (ib->restore_direct_fb) {
			drm_framebuffer_put(ib->restore_direct_fb);
			ib->restore_direct_fb = NULL;
		}
		drm_edid_free(ib->edid);
		ib->edid = NULL;
	}
}

static struct iboot_test_ctx *iboot_test_alloc_ctx(struct kunit *test,
						   const char *name)
{
	struct iboot_test_ctx *tctx;
	struct device *dev;
	struct dcp_iboot *ib;
	int ret;

	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);

	ib = dcp_iboot_alloc(dev);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ib);

	tctx->ib = ib;
	tctx->dcp.dev = dev;
	ib->dcp = &tctx->dcp;
	ib->disp.dev = dev;
	ib->disp.dcp = &tctx->dcp;
	ib->disp.phy = &iboot_test_phy_ops;
	mutex_init(&ib->lock);

	ret = kunit_add_action_or_reset(test, iboot_test_cleanup_ctx, tctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	return tctx;
}

static u32 iboot_test_route_lanes(struct t8152_display *disp)
{
	return *(u32 *)disp->phy_priv;
}

struct iboot_test_metadata {
	unsigned int sets;
	unsigned int stops;
	u8 body[DCP_HDR_DATA_SIZE];
	int error;
	bool stale;
	bool truncated;
	bool rejected;
};

static int iboot_test_hdr_send(struct apple_epic_service *service,
			       const void *msg, size_t msg_len,
			       void *reply, size_t reply_len,
			       u32 *retcode, size_t *received)
{
	struct iboot_test_metadata *capture = service->cookie;
	const u8 *bytes = msg;

	if (msg_len != reply_len || msg_len < DCP_HDR_STOP_SIZE)
		return -EINVAL;
	switch (get_unaligned_le32(bytes + 4)) {
	case DCP_HDR_SELECTOR_SET_STATIC:
		if (msg_len != DCP_HDR_MSG_SIZE)
			return -EINVAL;
		capture->sets++;
		memcpy(capture->body, bytes + DCP_HDR_MSG_HEADER + DCP_HDR_OFF_DATA,
		       sizeof(capture->body));
		break;
	case DCP_HDR_SELECTOR_STOP_INFOFRAME:
		if (msg_len != DCP_HDR_STOP_SIZE ||
		    bytes[DCP_HDR_STOP_INFOFRAME] != DCP_HDR_INFOFRAME_DRM)
			return -EINVAL;
		capture->stops++;
		break;
	default:
		return -EINVAL;
	}
	if (capture->stale)
		dcp_hdr_metadata_forget(service->ep->dcp);
	*received = capture->truncated ? 1 : reply_len;
	*retcode = capture->rejected;
	return capture->error;
}

static void iboot_test_hdr_transport(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-hdr-service")->ib;
	struct apple_dcp *dcp = ib->dcp;
	struct apple_dcp_afkep *ep;
	struct apple_epic_service *service;
	struct iboot_test_metadata capture = {};
	struct hdr_output_metadata hdr = {
		.hdmi_metadata_type1 = {
			.eotf = HDMI_EOTF_SMPTE_ST2084,
			.display_primaries = { { 35400, 14600 }, { 8500, 39850 }, { 6550, 2300 } },
			.white_point = { 15635, 16450 },
			.max_display_mastering_luminance = 604,
			.max_cll = 604, .max_fall = 480,
		},
	};

	spin_lock_init(&dcp->hdr.lock);
	ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	ep->dcp = dcp;
	service = &ep->services[0];
	service->ep = ep;
	service->enabled = true;
	service->cookie = &capture;
	spin_lock_init(&service->lock);
	kunit_activate_static_stub(test, dcp_hdr_send, iboot_test_hdr_send);
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -ENODEV);

	dcp_hdr_service_bind(service);
	KUNIT_ASSERT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), 0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body), 35400);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body + 12), 15635);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body + 16), 604);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body + 20), 604);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body + 22), 480);
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), 0);
	KUNIT_EXPECT_EQ(test, capture.sets, 1U);
	hdr.hdmi_metadata_type1.max_fall = 300;
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), 0);
	KUNIT_EXPECT_EQ(test, capture.sets, 2U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le16(capture.body + 22), 300);
	dcp_hdr_metadata_replay(dcp);
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), 0);
	KUNIT_EXPECT_EQ(test, capture.sets, 3U);

	capture.rejected = true;
	hdr.hdmi_metadata_type1.max_cll = 500;
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -EIO);
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -EIO);
	KUNIT_EXPECT_EQ(test, capture.sets, 4U);
	KUNIT_EXPECT_EQ(test, dcp_hdr_infoframe_stop(dcp, true), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->hdr.infoframe);
	capture.rejected = false;
	KUNIT_EXPECT_EQ(test, dcp_hdr_infoframe_stop(dcp, true), 0);
	KUNIT_EXPECT_FALSE(test, dcp->hdr.infoframe);
	KUNIT_EXPECT_EQ(test, dcp_hdr_infoframe_stop(dcp, true), 0);
	KUNIT_EXPECT_EQ(test, capture.stops, 2U);

	capture.truncated = true;
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -EPROTO);
	capture.truncated = false;
	capture.error = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dcp->hdr.infoframe);
	capture.error = 0;
	KUNIT_EXPECT_EQ(test, dcp_hdr_infoframe_stop(dcp, true), 0);
	KUNIT_EXPECT_EQ(test, capture.stops, 3U);
	capture.stale = true;
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -ESTALE);
	KUNIT_EXPECT_FALSE(test, dcp->hdr.sent_valid);
	dcp_hdr_service_unbind(service);
	KUNIT_EXPECT_EQ(test, service->users, 0U);
	KUNIT_EXPECT_EQ(test, dcp_hdr_metadata_set(dcp, &hdr, true), -ENODEV);
}

static void iboot_test_hdr_request(struct kunit *test)
{
	struct hdr_output_metadata m = {
		.hdmi_metadata_type1.eotf = HDMI_EOTF_SMPTE_ST2084,
	};
	struct drm_property_blob blob = { .data = &m, .length = sizeof(m) };
	u32 space = DRM_MODE_COLORIMETRY_BT2020_RGB;
	struct drm_framebuffer fb = { .format = drm_format_info(DRM_FORMAT_XRGB8888) };

	KUNIT_EXPECT_TRUE(test, iboot_hdr_request(DRM_MODE_COLORIMETRY_DEFAULT, NULL));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, NULL));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(DRM_MODE_COLORIMETRY_DEFAULT, &blob));
	KUNIT_EXPECT_TRUE(test, iboot_hdr_request(space, &blob));
	blob.length--;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, &blob));
	blob.length++;
	m.hdmi_metadata_type1.eotf = HDMI_EOTF_BT_2100_HLG;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, &blob));
	m.hdmi_metadata_type1.eotf = HDMI_EOTF_SMPTE_ST2084;
	m.metadata_type = 1;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, &blob));
	m.metadata_type = 0;
	m.hdmi_metadata_type1.metadata_type = 1;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, &blob));
	m.hdmi_metadata_type1.metadata_type = 0;
	m.hdmi_metadata_type1 = (struct hdr_metadata_infoframe) {
		.eotf = HDMI_EOTF_SMPTE_ST2084,
		.display_primaries = { { 35400, 14600 }, { 8500, 39850 }, { 6550, 2300 } },
		.white_point = { 15635, 16450 },
		.max_display_mastering_luminance = 604,
		.max_cll = 604, .max_fall = 480,
	};
	KUNIT_EXPECT_TRUE(test, iboot_hdr_request(space, &blob));
	blob.data = NULL;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_request(space, &blob));
	KUNIT_EXPECT_FALSE(test, iboot_deep_fb(NULL));
	KUNIT_EXPECT_FALSE(test, iboot_deep_fb(&fb));
	fb.format = drm_format_info(DRM_FORMAT_XRGB2101010);
	KUNIT_EXPECT_TRUE(test, iboot_deep_fb(&fb));
	fb.format = drm_format_info(DRM_FORMAT_XBGR2101010);
	KUNIT_EXPECT_FALSE(test, iboot_deep_fb(&fb));
}

static void iboot_test_hdr_pixels(struct kunit *test)
{
	u32 previous = 0;

	/* A 200-nit neutral is code 592. It must survive layer decoding. */
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(0), 0xc0000000U);
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(0x3fffffff), 0xffffffffU);
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(592 * 0x100401U), 0xfc4f13c4U);
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(0x3ff00000), 0xfff0019eU);
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(0x000ffc00), 0xc00ffc00U);
	KUNIT_EXPECT_EQ(test, iboot_hdr_pixel(0x000003ff), 0xc00003ffU);

	for (u32 i = 0; i < 1024; i++) {
		u32 neutral = i * 0x100401U;
		u32 p = iboot_hdr_pixel(neutral);

		KUNIT_ASSERT_GE(test, p, previous);
		KUNIT_ASSERT_EQ(test, p >> 30, 3U);
		KUNIT_ASSERT_EQ(test, p & 1023, (p >> 10) & 1023);
		KUNIT_ASSERT_EQ(test, p & 1023, (p >> 20) & 1023);
		for (u32 x = 1; x <= 3; x++)
			KUNIT_ASSERT_EQ(test, iboot_hdr_pixel(neutral | (x << 30)), p);
		previous = p;
	}
}

static void iboot_test_hdr_crop(struct kunit *test)
{
	struct drm_rect crop = DRM_RECT_INIT(2, 1, 65, 2);
	__le32 src[3][68] = {}, dst[2][70];
	struct iosys_map map = IOSYS_MAP_INIT_VADDR(src);

	memset(dst, 0x55, sizeof(dst));
	src[1][2] = cpu_to_le32(0x3ff00000);
	src[2][66] = cpu_to_le32(0x000003ff);
	iboot_hdr_copy(&dst[0][1], sizeof(dst[0]), &map, sizeof(src[0]), &crop);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[0][1]), 0xfff0019eU);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[0][65]), 0xc0000000U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[1][1]), 0xc0000000U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[1][65]), 0xc00003ffU);
	for (int i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[i][0]), 0x55555555U);
		KUNIT_EXPECT_EQ(test, le32_to_cpu(dst[i][66]), 0x55555555U);
	}
}

static void iboot_test_hdr_transition(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-hdr-black")->ib;
	u8 memory[192];

	hrtimer_setup(&ib->swap_timer, iboot_swap_timer, CLOCK_MONOTONIC, HRTIMER_MODE_ABS);
	memset(memory, 0xab, sizeof(memory));
	ib->scan_wc[0] = memory;
	ib->pending = 1;
	ib->scan[0].size = 128;
	iboot_blank_transition(ib);
	KUNIT_EXPECT_EQ(test, ib->pending, -1);
	KUNIT_EXPECT_NULL(test, memchr_inv(memory, 0, 128));
	KUNIT_EXPECT_EQ(test, memory[128], (u8)0xab);
	ib->mode_set = true;
	ib->pending = 2;
	iboot_mode_error(ib);
	KUNIT_EXPECT_FALSE(test, ib->mode_set);
	KUNIT_EXPECT_TRUE(test, ib->hdr_failed);
	KUNIT_EXPECT_TRUE(test, ib->hdr_notify);
	ib->hdr_notify = false;
	/* A retry during sink_wait can save the timing again. */
	ib->cur_mode.valid = cpu_to_le32(1);
	iboot_mode_error(ib);
	KUNIT_EXPECT_FALSE(test, ib->cur_mode.valid);
	KUNIT_EXPECT_FALSE(test, ib->hdr_notify);
	KUNIT_EXPECT_EQ(test, ib->pending, -1);
}

static void iboot_test_dp_mode_filter(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-dp-mode")->ib;
	struct t8152_display *d = &ib->disp;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct iboot_timing_mode t = {
		.valid = cpu_to_le32(1), .width = cpu_to_le32(3840),
		.height = cpu_to_le32(2160), .fps = cpu_to_le32(60 << 16),
	};
	const struct drm_display_mode mode = {
		.hdisplay = 3840, .vdisplay = 2160, .clock = 594000,
		.htotal = 4400, .vtotal = 2250,
	};
	u32 lanes = 4;

	ib->tmodes = &t;
	ib->nr_tmodes = 1;
	ib->scan[0].size = 3840 * 2160 * 4;
	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	/* Unknown caps retain the existing SDR policy. */
	KUNIT_ASSERT_PTR_EQ(test, iboot_find_mode(ib, &mode), &t);
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_5_4;
	d->dpcd[DP_MAX_LANE_COUNT] = 2;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	d->on_hdmi = true;
	KUNIT_EXPECT_PTR_EQ(test, iboot_find_mode(ib, &mode), &t);
	d->on_hdmi = false;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	KUNIT_EXPECT_PTR_EQ(test, iboot_find_mode(ib, &mode), &t);
	ib->scan[0].size--;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
}

static void iboot_test_hbr3_budget(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-hbr3")->ib;
	struct t8152_display *d = &ib->disp;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct drm_display_mode mode = { .hdisplay = 3840, .clock = 594000 };
	u32 lanes = 4;

	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	d->hbr3 = T8152_HBR3_READY;
	d->port[0].link_rate = DP_LINK_BW_8_1;
	d->port[0].lanes = 4;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	d->hbr3 = T8152_HBR3_SET;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), 0);
	mode.clock = 1188000;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 24 * 16), -ENOSPC);
	mode.clock = 594000;
	t8152_block_hbr3(d, "test fallback");
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 24 * 16), 0);
}

static void iboot_test_dp_budget(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-link")->ib;
	struct t8152_display *d = &ib->disp;
	struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct drm_display_mode mode = { .hdisplay = 3840, .clock = 594000 };
	u32 lanes = 4;

	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->port[0].lanes = 1;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENODATA);
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_LANE_COUNT] = 4 | DP_ENHANCED_FRAME_CAP;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 24 * 16), 0);
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	phy.max_link_rate = DP_LINK_BW_8_1;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), 0);
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_5_4;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	mode.clock = 1188000;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	mode.clock = 497750;
	mode.hdisplay = 2560;
	lanes = 2;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	lanes = 4;
	d->dpcd[DP_MAX_LANE_COUNT] = 1;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	d->dpcd[DP_MAX_LANE_COUNT] = 3;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENODATA);
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_10;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENODATA);
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_5_4;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), 0);
	mode.clock = INT_MAX;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -ENOSPC);
	mode.clock = 0;
	KUNIT_EXPECT_EQ(test, iboot_dp_check(d, &mode, 30 * 16), -EINVAL);
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, d->dpcd[DP_DPCD_REV], 0);
}

static void iboot_test_refresh_u32_overflow(struct kunit *test)
{
	struct iboot_timing_mode t = {};

	t.fps = cpu_to_le32(60U << 16);
	KUNIT_EXPECT_EQ(test, iboot_refresh(&t), 60);

	t.fps = cpu_to_le32(0x003bf0a4U); /* ~59.94 Hz */
	KUNIT_EXPECT_EQ(test, iboot_refresh(&t), 60);

	/*
	 * Near-U32_MAX 16.16 fixed-point fps must round to 65536 without
	 * overflowing 32-bit addition and wrapping to 0 Hz.
	 */
	t.fps = cpu_to_le32(0xffff8000U);
	KUNIT_EXPECT_EQ(test, iboot_refresh(&t), 65536);
}

static void iboot_test_mode_fits_overflow_and_zero(struct kunit *test)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, "iboot-fit");
	struct dcp_iboot *ib = tctx->ib;
	struct iboot_timing_mode t = {};

	ib->scan[0].size = 3840ULL * 2160ULL * 4ULL;

	/* Sanity: a normal 2560x1440@60 mode fits scanout and link. */
	t.valid = cpu_to_le32(1);
	t.width = cpu_to_le32(2560);
	t.height = cpu_to_le32(1440);
	t.fps = cpu_to_le32(60U << 16);
	KUNIT_EXPECT_TRUE(test, iboot_mode_fits(ib, &t));

	/* u32 width * 4 wraps to 0 (0x40000000 * 4 == 0). */
	t.width = cpu_to_le32(0x40000000U);
	t.height = cpu_to_le32(1);
	t.fps = cpu_to_le32(1U << 16);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	/* u32 width * 4 wraps to 4 -> ALIGN(4, 64) == 64. */
	t.width = cpu_to_le32(0x40000001U);
	t.height = cpu_to_le32(1);
	t.fps = cpu_to_le32(1U << 16);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	/* Zero dimensions and zero/wrapped refresh must be rejected. */
	t.width = cpu_to_le32(0);
	t.height = cpu_to_le32(1080);
	t.fps = cpu_to_le32(60U << 16);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	t.width = cpu_to_le32(1920);
	t.height = cpu_to_le32(0);
	t.fps = cpu_to_le32(60U << 16);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	t.width = cpu_to_le32(1920);
	t.height = cpu_to_le32(1080);
	t.fps = cpu_to_le32(0);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	t.fps = cpu_to_le32(0xffff8000U);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));

	/*
	 * u64 bandwidth wrap: width=2^22, height=2^20, refresh=2^15 gives
	 * pixels=2^57, so pixels * 24 * 112 == 21 * 2^64 == 0 (mod 2^64).
	 */
	ib->scan[0].size = SIZE_MAX;
	t.width = cpu_to_le32(1U << 22);
	t.height = cpu_to_le32(1U << 20);
	t.fps = cpu_to_le32(32768U << 16);
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));
}

static int iboot_test_slow_relink_release(struct dcp_iboot *ib)
{
	struct iboot_test_ctx *tctx = READ_ONCE(iboot_test_active);

	if (tctx)
		complete(&tctx->relink_entered);
	msleep(50);
	return 0;
}

static void iboot_test_relink_init(struct iboot_test_ctx *tctx)
{
	struct dcp_iboot *ib = tctx->ib;

	init_completion(&tctx->relink_entered);
	ib->pending = -1;
	INIT_WORK(&ib->swap_work, iboot_swap_work);
	INIT_WORK(&ib->relink_work, iboot_relink_work);
	INIT_DELAYED_WORK(&ib->hpd_work, iboot_hpd_work);
	INIT_DELAYED_WORK(&ib->direct_reap_work, iboot_direct_reap_work);
	hrtimer_setup(&ib->swap_timer, iboot_swap_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	hrtimer_setup(&ib->flip_timer, iboot_flip_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	ib->direct_reap_ready = true;
	ib->kms_work_ready = true;

	WRITE_ONCE(iboot_test_target, ib);
	WRITE_ONCE(iboot_test_active, tctx);
	/* Publish target and active context before arming the KUnit hook. */
	smp_store_release(&iboot_test_relink_release_hw,
			  iboot_test_slow_relink_release);
}

/* A failed SDR to HDR switch must reconnect without replaying it as SDR. */
static void iboot_test_hdr_relink(struct kunit *test)
{
	struct iboot_test_ctx *ctx = iboot_test_alloc_ctx(test, "iboot-hdr-relink");
	struct iboot_timing_mode mode = { .valid = cpu_to_le32(1), .width = cpu_to_le32(3840) };
	struct dcp_iboot *ib = ctx->ib;
	struct t8152_display *d = &ib->disp;

	iboot_test_relink_init(ctx);
	d->usbc = true;
	d->hpd = 1;
	d->hbr3 = T8152_HBR3_SET;
	ib->enabled = true;
	ib->powered = true;
	ib->mode_set = true;
	ib->cur_mode.valid = cpu_to_le32(1);
	ib->relink_time = jiffies - 61 * HZ;
	mutex_lock(&ib->lock);
	iboot_set_mode_failed(ib, &mode, true, -EIO);
	mutex_unlock(&ib->lock);
	flush_work(&ib->relink_work);
	KUNIT_EXPECT_TRUE(test, completion_done(&ctx->relink_entered));
	KUNIT_EXPECT_FALSE(test, d->hpd);
	KUNIT_EXPECT_TRUE(test, ib->hdr_notify);
	KUNIT_EXPECT_FALSE(test, ib->mode_set);
	KUNIT_EXPECT_FALSE(test, ib->cur_mode.valid);
	t8152_hbr3_reset(d, false);
	KUNIT_EXPECT_EQ(test, d->hbr3, T8152_HBR3_FAILED);

	/* A second refusal within the same minute cannot loop. */
	d->hpd = 1;
	reinit_completion(&ctx->relink_entered);
	mutex_lock(&ib->lock);
	iboot_set_mode_failed(ib, &mode, true, -EIO);
	mutex_unlock(&ib->lock);
	flush_work(&ib->relink_work);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->relink_entered));
}

static void iboot_test_relink_limits(struct kunit *test)
{
	struct iboot_test_ctx *ctx = iboot_test_alloc_ctx(test, "iboot-relink-limits");
	struct iboot_timing_mode mode = { .valid = cpu_to_le32(1), .width = cpu_to_le32(2560) };
	struct dcp_iboot *ib = ctx->ib;

	iboot_test_relink_init(ctx);
	ib->relink_time = jiffies - 61 * HZ;
	ib->disp.usbc = true;
	mutex_lock(&ib->lock);
	KUNIT_EXPECT_FALSE(test, iboot_queue_relink(ib));
	ib->disp.hpd = 1;
	ib->disp.on_hdmi = true;
	KUNIT_EXPECT_FALSE(test, iboot_queue_relink(ib));
	ib->disp.on_hdmi = false;
	iboot_set_mode_failed(ib, &mode, true, -EINVAL);
	KUNIT_EXPECT_FALSE(test, ib->relink_pending);

	/* SDR still saves the timing. A newer mode can cancel the worker. */
	iboot_set_mode_failed(ib, &mode, false, -EIO);
	KUNIT_EXPECT_TRUE(test, ib->relink_pending);
	KUNIT_EXPECT_EQ(test, ib->cur_mode.width, mode.width);
	ib->relink_pending = false;
	mutex_unlock(&ib->lock);
	flush_work(&ib->relink_work);
	KUNIT_EXPECT_FALSE(test, completion_done(&ctx->relink_entered));
}

static void iboot_test_boot_mode(struct kunit *test)
{
	/* What a J873g's converter lists for a 4K TV, rates in 16.16 */
	struct iboot_timing_mode modes[] = {
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(1920), .height = cpu_to_le32(1080),
		  .fps = cpu_to_le32(60 << 16) },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840), .height = cpu_to_le32(2160),
		  .fps = cpu_to_le32(60 << 16), .flags = { 0x40 } },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840), .height = cpu_to_le32(2160),
		  .fps = cpu_to_le32(30 << 16) },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840), .height = cpu_to_le32(2160),
		  .fps = cpu_to_le32((60 << 16) - 200) },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840), .height = cpu_to_le32(2160),
		  .fps = cpu_to_le32(120 << 16) },
	};
	struct dcp_iboot *ib = kunit_kzalloc(test, sizeof(*ib), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, ib);
	ib->tmodes = modes;
	ib->nr_tmodes = ARRAY_SIZE(modes);
	ib->boot_w = 3840;
	ib->boot_h = 2160;
	/* The sink's own 59.997 Hz, not the converter's 60 Hz */
	KUNIT_EXPECT_PTR_EQ(test, iboot_boot_mode(ib), &modes[3]);
	/* The converter's, if the sink has none that fits */
	modes[2].valid = 0;
	modes[3].valid = 0;
	KUNIT_EXPECT_PTR_EQ(test, iboot_boot_mode(ib), &modes[1]);
	ib->boot_w = 2560;
	ib->boot_h = 1440;
	KUNIT_EXPECT_NULL(test, iboot_boot_mode(ib));
}

static void iboot_test_kms_stop_drains_relink_and_hpd(struct kunit *test)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, "iboot-stop");
	struct dcp_iboot *ib = tctx->ib;

	bool ready, hpd_pending;

	iboot_test_relink_init(tctx);
	WRITE_ONCE(ib->ready, true);
	ib->relink_pending = true;
	schedule_work(&ib->relink_work);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&tctx->relink_entered,
						    5 * HZ),
			0UL);

	/*
	 * Stop KMS while relink_work is mid-flight and about to call
	 * dcp_iboot_hpd_event(). Teardown must clear ready and leave
	 * hpd_work unarmed.
	 */
	dcp_iboot_kms_stop(ib);

	ready = READ_ONCE(ib->ready);
	hpd_pending = delayed_work_pending(&ib->hpd_work);
	KUNIT_EXPECT_FALSE(test, ready);
	KUNIT_EXPECT_FALSE(test, hpd_pending);
}

static void iboot_test_mode_valid_worker(struct work_struct *work)
{
	struct iboot_test_ctx *tctx = container_of(work, struct iboot_test_ctx,
						   probe_work);

	tctx->mode_status = iboot_connector_mode_valid(&tctx->ib->connector,
						       &tctx->mode);
	complete(&tctx->probe_done);
}

static void iboot_test_crtc_check_worker(struct work_struct *work)
{
	struct iboot_test_ctx *tctx = container_of(work, struct iboot_test_ctx,
						   probe_work);

	tctx->check_ret = iboot_crtc_atomic_check(&tctx->ib->crtc,
						  tctx->atomic_state);
	complete(&tctx->probe_done);
}

static int iboot_test_capture_edid(struct drm_connector *connector,
				   const struct drm_edid *edid)
{
	struct iboot_test_ctx *tctx = READ_ONCE(iboot_test_active);

	if (tctx) {
		const struct edid *raw = drm_edid_raw(edid);

		tctx->seen_edid = edid;
		tctx->seen_edid_product_lo = raw ? ((const u8 *)raw)[10] : 0;
		tctx->saw_edid_while_locked = mutex_is_locked(&tctx->ib->lock);
	}
	return 0;
}

static void iboot_test_get_modes_worker(struct work_struct *work)
{
	struct iboot_test_ctx *tctx = container_of(work, struct iboot_test_ctx,
						   probe_work);

	mutex_lock(&tctx->ib->drm.mode_config.mutex);
	tctx->get_modes_ret = iboot_connector_get_modes(&tctx->ib->connector);
	mutex_unlock(&tctx->ib->drm.mode_config.mutex);
	complete(&tctx->probe_done);
}

static void iboot_test_build_valid_edid(u8 edid[EDID_LENGTH], u8 product_lo)
{
	u8 sum = 0;

	memset(edid, 0, EDID_LENGTH);
	edid[0] = 0x00;
	edid[1] = 0xff;
	edid[2] = 0xff;
	edid[3] = 0xff;
	edid[4] = 0xff;
	edid[5] = 0xff;
	edid[6] = 0xff;
	edid[7] = 0x00;
	edid[10] = product_lo;
	edid[18] = 0x01; /* EDID 1.3 */
	edid[19] = 0x03;
	for (unsigned int i = 0; i < EDID_LENGTH - 1; i++)
		sum += edid[i];
	edid[EDID_LENGTH - 1] = (u8)(0 - sum);
}

static bool iboot_test_has_mode(struct drm_connector *connector, u16 width, u16 height)
{
	struct drm_display_mode *mode;

	list_for_each_entry(mode, &connector->modes, head)
		if (mode->hdisplay == width && mode->vdisplay == height)
			return true;
	return false;
}

static void iboot_test_cta_edid(struct kunit *test, struct dcp_iboot *ib)
{
	/* CTA video data block, VICs 16, 97 and 118. PQ, static metadata type 1. */
	static const u8 cta[] = { 0x02, 0x03, 12, 0, 0x43, 16, 97, 118, 0xe3, 6, 4, 1 };
	u8 edid[EDID_LENGTH * 2] = {};

	iboot_test_build_valid_edid(edid, 1);
	edid[19] = 4;
	edid[20] = 0xb5; /* Digital DisplayPort, 10 bpc. */
	edid[126] = 1;
	memcpy(edid + EDID_LENGTH, cta, sizeof(cta));
	for (int i = 0; i < ARRAY_SIZE(edid); i += EDID_LENGTH) {
		u8 sum = 0;

		for (int j = 0; j < EDID_LENGTH - 1; j++)
			sum += edid[i + j];
		edid[i + EDID_LENGTH - 1] = -sum;
	}
	ib->edid = drm_edid_alloc(edid, sizeof(edid));
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
}

/* A hotplug probe may use fbdev's current bounds. A full probe must recover. */
static void iboot_test_bounded_probe(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-probe")->ib;
	struct drm_connector *connector = &ib->connector;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct iboot_timing_mode timings[] = {
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(1920),
		  .height = cpu_to_le32(1080), .fps = cpu_to_le32(60 << 16) },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840),
		  .height = cpu_to_le32(2160), .fps = cpu_to_le32(60 << 16) },
	};
	u32 lanes = 4;

	ib->scan[0].size = 3840 * 2160 * 4;
	ib->tmodes = timings;
	ib->nr_tmodes = ARRAY_SIZE(timings);
	ib->disp.phy = &phy;
	ib->disp.phy_priv = &lanes;
	ib->disp.usbc = true;
	ib->disp.dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	ib->disp.dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	ib->disp.dpcd[DP_MAX_LANE_COUNT] = 4;
	ib->disp.dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	iboot_test_cta_edid(test, ib);
	KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(ib), 0);
	guard(mutex)(&ib->drm.mode_config.mutex);
	connector->force = DRM_FORCE_ON;
	connector->status = connector_status_connected;
	KUNIT_ASSERT_GT(test, connector->funcs->fill_modes(connector, 3840, 2160), 0);
	KUNIT_EXPECT_TRUE(test, iboot_test_has_mode(connector, 3840, 2160));
	KUNIT_ASSERT_GT(test, connector->funcs->fill_modes(connector, 2560, 1440), 0);
	KUNIT_EXPECT_FALSE(test, iboot_test_has_mode(connector, 3840, 2160));
	KUNIT_EXPECT_TRUE(test, iboot_test_has_mode(connector, 1920, 1080));
	KUNIT_ASSERT_GT(test, connector->funcs->fill_modes(connector, 3840, 2160), 0);
	KUNIT_EXPECT_TRUE(test, iboot_test_has_mode(connector, 3840, 2160));
	lanes = 2;
	KUNIT_ASSERT_GT(test, connector->funcs->fill_modes(connector, 3840, 2160), 0);
	KUNIT_EXPECT_FALSE(test, iboot_test_has_mode(connector, 3840, 2160));
	KUNIT_EXPECT_TRUE(test, iboot_test_has_mode(connector, 1920, 1080));
}

static int iboot_test_probe_edid(struct t8152_display *d, u8 *buf, size_t size)
{
	if (size < EDID_LENGTH)
		return -ENOSPC;
	iboot_test_build_valid_edid(buf, d->on_hdmi ? 0x33 : 0x32);
	if (d->probe_dp)
		d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	if (d->probe_dsc) {
		d->dsc[0] = DP_DSC_DECOMPRESSION_IS_SUPPORTED;
		d->fec = DP_FEC_CAPABLE;
	}
	return d->phy_priv ? EDID_LENGTH - 1 : EDID_LENGTH;
}

static void iboot_test_edid_caps(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-edid-dsc")->ib;
	const struct t8152_phy_ops phy = { .read_edid = iboot_test_probe_edid };
	struct t8152_display *d = &ib->disp;

	d->phy = &phy;
	d->usbc = true;
	ib->dp_hdr = true;
	dcp_iboot_update_edid(ib);
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, d->fec, DP_FEC_CAPABLE);
	KUNIT_EXPECT_TRUE(test, drm_dp_sink_supports_dsc(d->dsc));
	KUNIT_EXPECT_FALSE(test, d->probe_dp);
	KUNIT_EXPECT_FALSE(test, d->probe_dsc);

	/* Only a byte-for-byte match keeps the last HDR timing eligible. */
	ib->hdr_mode.clock = 594000;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, ib->hdr_mode.clock, 594000);
	d->on_hdmi = true;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, ib->hdr_mode.clock, 0);
	d->on_hdmi = false;
	ib->hdr_mode.clock = 594000;
	d->phy = &iboot_test_phy_ops;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, ib->hdr_mode.clock, 0);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	d->phy = &phy;
	ib->dp_hdr = false;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, d->dpcd[DP_DPCD_REV], DP_DPCD_REV_14);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	KUNIT_EXPECT_FALSE(test, drm_dp_sink_supports_dsc(d->dsc));
	ib->powered = true;
	ib->dp_hdr = true;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, d->dpcd[DP_DPCD_REV], 0);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	ib->powered = false;
	d->on_hdmi = true;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, d->dpcd[DP_DPCD_REV], 0);
	KUNIT_EXPECT_EQ(test, d->fec, 0);

	d->on_hdmi = false;
	d->phy_priv = d;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, d->dpcd[DP_DPCD_REV], 0);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	KUNIT_EXPECT_FALSE(test, drm_dp_sink_supports_dsc(d->dsc));
}

static void iboot_test_dsc_profiles(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-dsc-rate")->ib;
	struct t8152_display *d = &ib->disp;
	struct t8152_phy_ops phy = { .max_link_rate = DP_LINK_BW_5_4 };

	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 0U);
	d->phy = &phy;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	d->port[0].link_rate = DP_LINK_BW_8_1;
	d->port[0].lanes = 4;
	d->hbr3 = T8152_HBR3_READY;
	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 224U);
	d->hbr3 = T8152_HBR3_SET;
	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 256U);
	d->dpcd[DP_MAX_DOWNSPREAD] = 0;
	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 224U);
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	d->hbr3 = T8152_HBR3_FAILED;
	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 224U);
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_2_7;
	KUNIT_EXPECT_EQ(test, iboot_dsc_bpp_x16(iboot_dp_rate(d)), 0U);
}

static void iboot_test_dsc_budget(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-dsc")->ib;
	struct t8152_display *d = &ib->disp;
	struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct drm_display_mode mode = { .hdisplay = 3840, .clock = 1188000 };
	u32 lanes = 4;

	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	d->fec = DP_FEC_CAPABLE;
	d->dsc[0] = DP_DSC_DECOMPRESSION_IS_SUPPORTED;
	d->dsc[DP_DSC_REV - DP_DSC_SUPPORT] = 0x21;
	d->dsc[DP_DSC_SLICE_CAP_1 - DP_DSC_SUPPORT] = DP_DSC_4_PER_DP_DSC_SINK;
	d->dsc[DP_DSC_LINE_BUF_BIT_DEPTH - DP_DSC_SUPPORT] = DP_DSC_LINE_BUF_BIT_DEPTH_10;
	d->dsc[DP_DSC_DEC_COLOR_FORMAT_CAP - DP_DSC_SUPPORT] = DP_DSC_RGB;
	d->dsc[DP_DSC_DEC_COLOR_DEPTH_CAP - DP_DSC_SUPPORT] = DP_DSC_10_BPC;
	d->dsc[DP_DSC_PEAK_THROUGHPUT - DP_DSC_SUPPORT] = DP_DSC_THROUGHPUT_MODE_0_340;
	d->dsc[DP_DSC_MAX_SLICE_WIDTH - DP_DSC_SUPPORT] = 3;
	d->dsc[DP_DSC_BITS_PER_PIXEL_INC - DP_DSC_SUPPORT] = DP_DSC_BITS_PER_PIXEL_1_1;

	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->dsc[DP_DSC_SLICE_CAP_1 - DP_DSC_SUPPORT] = DP_DSC_8_PER_DP_DSC_SINK;
	KUNIT_ASSERT_TRUE(test, iboot_dsc_fits(d, &mode));
	KUNIT_EXPECT_FALSE(test, iboot_dsc_sink_fits(d, &mode, 0, 224));
	KUNIT_EXPECT_FALSE(test, iboot_dsc_sink_fits(d, &mode, 8, 223));
	KUNIT_EXPECT_EQ(test, iboot_dp_stream_check(d, &mode, 240, 8, iboot_dp_rate(d)), -ENOSPC);
	phy.max_link_rate = DP_LINK_BW_8_1;
	KUNIT_EXPECT_EQ(test, iboot_dp_stream_check(d, &mode, 240, 8, iboot_dp_rate(d)), 0);
	KUNIT_EXPECT_TRUE(test, iboot_dsc_fits(d, &mode));
	lanes = 2;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	lanes = 4;
	mode.clock = 1400000;
	d->dsc[DP_DSC_PEAK_THROUGHPUT - DP_DSC_SUPPORT] = DP_DSC_THROUGHPUT_MODE_0_170;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	mode.clock = 1188000;
	KUNIT_ASSERT_TRUE(test, iboot_dsc_fits(d, &mode));
	d->dsc[DP_DSC_MAX_SLICE_WIDTH - DP_DSC_SUPPORT] = 1;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->dsc[DP_DSC_MAX_SLICE_WIDTH - DP_DSC_SUPPORT] = 3;
	d->dsc[DP_DSC_LINE_BUF_BIT_DEPTH - DP_DSC_SUPPORT] = DP_DSC_LINE_BUF_BIT_DEPTH_9;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->dsc[DP_DSC_LINE_BUF_BIT_DEPTH - DP_DSC_SUPPORT] = DP_DSC_LINE_BUF_BIT_DEPTH_10;
	d->dsc[DP_DSC_REV - DP_DSC_SUPPORT] = 0;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->dsc[DP_DSC_REV - DP_DSC_SUPPORT] = 0x21;
	d->dpcd[DP_DOWNSTREAMPORT_PRESENT] = DP_DWN_STRM_PORT_PRESENT;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->dpcd[DP_DOWNSTREAMPORT_PRESENT] = 0;
	d->fec = 0;
	KUNIT_EXPECT_FALSE(test, iboot_dsc_fits(d, &mode));
	d->fec = DP_FEC_CAPABLE;
	dcp_iboot_update_edid(ib);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	KUNIT_EXPECT_NULL(test, memchr_inv(d->dsc, 0, sizeof(d->dsc)));
}

/* DSC 1.2 receiver, RGB, 10 bpc, up to eight slices. */
static const u8 iboot_test_dsc_caps[DP_DSC_RECEIVER_CAP_SIZE] = {
	0x01, 0x21, 0x00, 0x76, 0x2b, 0x01, 0x01, 0x00,
	0x00, 0x07, 0x0e, 0x01, 0x08, 0x00, 0x00, 0x04,
};

static const struct drm_framebuffer_funcs iboot_test_fb_funcs = {
	.destroy = drm_framebuffer_cleanup,
};

/* Exercise the same atomic validation as TEST_ONLY, without programming a pipe. */
static int iboot_test_atomic(struct dcp_iboot *ib, struct drm_display_mode *mode,
			     u32 format, const struct hdr_output_metadata *hdr)
{
	struct drm_framebuffer fb = {
		.dev = &ib->drm, .format = drm_format_info(format),
		.width = mode->hdisplay, .height = mode->vdisplay,
		.pitches[0] = mode->hdisplay * 4,
	};
	struct drm_modeset_acquire_ctx ctx;
	struct drm_connector_state *conn;
	struct drm_atomic_commit *state;
	struct drm_property_blob *blob;
	struct drm_plane_state *plane;
	struct drm_crtc_state *crtc;
	int ret;

	ret = drm_framebuffer_init(&ib->drm, &fb, &iboot_test_fb_funcs);
	if (ret)
		return ret;
	drm_modeset_acquire_init(&ctx, 0);
retry:
	state = drm_atomic_commit_alloc(&ib->drm);
	if (!state) {
		ret = -ENOMEM;
		goto out;
	}
	state->acquire_ctx = &ctx;
	crtc = drm_atomic_get_crtc_state(state, &ib->crtc);
	if (IS_ERR(crtc)) {
		ret = PTR_ERR(crtc);
		goto put;
	}
	conn = drm_atomic_get_connector_state(state, &ib->connector);
	if (IS_ERR(conn)) {
		ret = PTR_ERR(conn);
		goto put;
	}
	plane = drm_atomic_get_plane_state(state, &ib->plane);
	if (IS_ERR(plane)) {
		ret = PTR_ERR(plane);
		goto put;
	}
	crtc->active = true;
	ret = drm_atomic_set_crtc_for_connector(conn, &ib->crtc) ?:
	      drm_atomic_set_mode_for_crtc(crtc, mode) ?:
	      drm_atomic_set_crtc_for_plane(plane, &ib->crtc);
	if (ret)
		goto put;
	if (hdr) {
		blob = drm_property_create_blob(&ib->drm, sizeof(*hdr), hdr);
		if (IS_ERR(blob)) {
			ret = PTR_ERR(blob);
			goto put;
		}
		conn->colorspace = DRM_MODE_COLORIMETRY_BT2020_RGB;
		drm_property_replace_blob(&conn->hdr_output_metadata, blob);
		drm_property_blob_put(blob);
	}
	drm_atomic_set_fb_for_plane(plane, &fb);
	plane->crtc_w = fb.width;
	plane->crtc_h = fb.height;
	plane->src_w = fb.width << 16;
	plane->src_h = fb.height << 16;
	ret = drm_atomic_check_only(state);
put:
	drm_atomic_commit_put(state);
	if (ret == -EDEADLK) {
		ret = drm_modeset_backoff(&ctx);
		if (!ret)
			goto retry;
	}
out:
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	drm_framebuffer_put(&fb);
	return ret;
}

static void iboot_test_hdr_atomic(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-hdr-atomic")->ib;
	struct t8152_display *d = &ib->disp;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct iboot_timing_mode timings[] = {
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840),
		  .height = cpu_to_le32(2160), .fps = cpu_to_le32(60 << 16) },
		{ .valid = cpu_to_le32(1), .width = cpu_to_le32(3840),
		  .height = cpu_to_le32(2160), .fps = cpu_to_le32(120 << 16) },
	};
	struct iboot_color_mode colors[] = {
		{ .valid = cpu_to_le32(1), .bpp = cpu_to_le32(32) },
		{ .valid = cpu_to_le32(1), .colorimetry = cpu_to_le32(3),
		  .eotf = cpu_to_le32(2), .encoding = cpu_to_le32(1), .bpp = cpu_to_le32(40) },
	};
	struct hdr_output_metadata hdr = {
		.hdmi_metadata_type1 = {
			.eotf = HDMI_EOTF_SMPTE_ST2084,
			.max_display_mastering_luminance = 604,
			.max_cll = 604, .max_fall = 480,
		},
	};
	const u32 deep = DRM_FORMAT_XRGB2101010, sdr = DRM_FORMAT_XRGB8888;
	struct apple_epic_service *service;
	struct drm_display_mode *mode;
	u32 lanes = 4;

	ib->tmodes = timings;
	ib->nr_tmodes = ARRAY_SIZE(timings);
	ib->cmodes = colors;
	ib->nr_cmodes = ARRAY_SIZE(colors);
	ib->dp_hdr = true;
	ib->scan[0].size = 3840 * 2160 * 4;
	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	d->dpcd[DP_MAX_DOWNSPREAD] = DP_TPS4_SUPPORTED;
	iboot_test_cta_edid(test, ib);
	KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(ib), 0);
	scoped_guard(mutex, &ib->drm.mode_config.mutex) {
		struct drm_connector *connector = &ib->connector;

		connector->force = DRM_FORCE_ON;
		connector->status = connector_status_connected;
		KUNIT_ASSERT_GT(test, connector->funcs->fill_modes(connector, 3840, 2160), 0);
	}
	KUNIT_ASSERT_TRUE(test, iboot_hdr_sink(&ib->connector.display_info));
	mode = drm_display_mode_from_cea_vic(&ib->drm, 97);
	KUNIT_ASSERT_NOT_NULL(test, mode);
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, sdr, NULL), 0);
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, sdr, &hdr), 0);
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, NULL), 0);
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	service = kunit_kzalloc(test, sizeof(*service), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, service);
	ib->dcp->hdr.service = service;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->hbr3 = T8152_HBR3_SET;
	d->port[0].link_rate = DP_LINK_BW_8_1;
	d->port[0].lanes = 4;
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);

	/* 4K60 HDR was live before DPMS powered off the PHY. */
	d->hpd = true;
	ib->hdr_active = true;
	ib->cur_mode = timings[0];
	t8152_hbr3_idle(d);
	d->port[0].link_rate = 0;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	ib->restore_hbr3 = true;
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	ib->powered = true;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->hbr3 = T8152_HBR3_SET;
	d->port[0].lanes = 0;
	d->port[0].link_rate = DP_LINK_BW_8_1;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->port[0].lanes = 4;
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->port[0].link_rate = 0;
	ib->powered = false;
	d->hpd = false;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->hpd = true;
	lanes = 2;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	lanes = 4;
	d->hbr3 = T8152_HBR3_FAILED;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->hbr3 = T8152_HBR3_SET;
	ib->cur_mode = timings[1];
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	ib->restore_hbr3 = false;
	ib->hdr_active = false;
	d->port[0].link_rate = DP_LINK_BW_8_1;
	ib->dcp->hdr.service = NULL;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	ib->dcp->hdr.service = service;
	drm_mode_destroy(&ib->drm, mode);

	mode = drm_display_mode_from_cea_vic(&ib->drm, 118);
	KUNIT_ASSERT_NOT_NULL(test, mode);
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	memcpy(d->dsc, iboot_test_dsc_caps, sizeof(d->dsc));
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	d->fec = DP_FEC_CAPABLE;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, sdr, NULL), 0);
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);

	/* The same 4K120 request on a freshly trained link. */
	drm_mode_copy(&ib->hdr_mode, mode);
	KUNIT_EXPECT_PTR_EQ(test, iboot_hdr_replay_mode(ib), &timings[1]);
	ib->hdr_failed = true;
	KUNIT_EXPECT_NULL(test, iboot_hdr_replay_mode(ib));
	ib->hdr_failed = false;
	d->port[0].lanes = 0;
	KUNIT_EXPECT_NULL(test, iboot_hdr_replay_mode(ib));
	d->port[0].lanes = 4;
	d->fec = 0;
	KUNIT_EXPECT_NULL(test, iboot_hdr_replay_mode(ib));
	d->fec = DP_FEC_CAPABLE;
	ib->cur_mode.flags[0] ^= 1;
	KUNIT_EXPECT_NULL(test, iboot_hdr_replay_mode(ib));
	ib->cur_mode.flags[0] ^= 1;
	KUNIT_EXPECT_PTR_EQ(test, iboot_hdr_replay_mode(ib), &timings[1]);

	set_bit(118, ib->connector.display_info.hdmi.y420_vdb_modes);
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	clear_bit(118, ib->connector.display_info.hdmi.y420_vdb_modes);
	t8152_block_hbr3(d, "test fallback");
	KUNIT_EXPECT_EQ(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	lanes = 2;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	lanes = 4;
	ib->dcp->hdr.service = NULL;
	KUNIT_EXPECT_LT(test, iboot_test_atomic(ib, mode, deep, &hdr), 0);
	drm_mode_destroy(&ib->drm, mode);
}

static void iboot_test_dsc_mode(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-dsc-mode")->ib;
	struct drm_display_info *info = &ib->connector.display_info;
	struct hdr_static_metadata *hdr = &info->hdr_sink_metadata.hdmi_type1;
	struct t8152_display *d = &ib->disp;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct iboot_timing_mode t = {
		.valid = cpu_to_le32(1), .width = cpu_to_le32(3840),
		.height = cpu_to_le32(2160), .fps = cpu_to_le32(120 << 16),
	};
	struct iboot_color_mode color = {
		.valid = cpu_to_le32(1), .colorimetry = cpu_to_le32(3),
		.eotf = cpu_to_le32(2), .encoding = cpu_to_le32(1), .bpp = cpu_to_le32(40),
	};
	struct drm_display_mode mode = {
		.hdisplay = 3840, .vdisplay = 2160, .clock = 1188000,
		.hsync_start = 4016, .hsync_end = 4104, .htotal = 4400,
		.vsync_start = 2168, .vsync_end = 2178, .vtotal = 2250,
		.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_PVSYNC,
	};
	u8 edid[EDID_LENGTH];
	u32 lanes = 4;

	ib->scan[0].size = 3840 * 2160 * 4;
	ib->tmodes = &t;
	ib->nr_tmodes = 1;
	ib->cmodes = &color;
	ib->nr_cmodes = 1;
	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_8_1;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	memcpy(d->dsc, iboot_test_dsc_caps, sizeof(d->dsc));
	d->fec = DP_FEC_CAPABLE;
	hdr->eotf = BIT(HDMI_EOTF_SMPTE_ST2084);
	hdr->metadata_type = BIT(HDMI_STATIC_METADATA_TYPE1);
	info->bpc = 10;
	info->color_formats = BIT(DRM_OUTPUT_COLOR_FORMAT_RGB444);
	iboot_test_build_valid_edid(edid, 0x32);
	ib->edid = drm_edid_alloc(edid, sizeof(edid));
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	ib->dp_hdr = true;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	ib->dcp->hdr.service = kunit_kzalloc(test, sizeof(*ib->dcp->hdr.service), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ib->dcp->hdr.service);
	KUNIT_ASSERT_PTR_EQ(test, iboot_find_mode(ib, &mode), &t);
	KUNIT_EXPECT_TRUE(test, iboot_hdr_link(ib, &mode, &t));
	KUNIT_EXPECT_FALSE(test, iboot_mode_fits(ib, &t));
	mode.hsync_start--;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	mode.hsync_start++;
	d->on_hdmi = true;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	d->on_hdmi = false;
	color.valid = 0;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
	color.valid = cpu_to_le32(1);
	ib->scan[0].size--;
	KUNIT_EXPECT_NULL(test, iboot_find_mode(ib, &mode));
}

static void iboot_test_hdr_link(struct kunit *test)
{
	struct dcp_iboot *ib = iboot_test_alloc_ctx(test, "iboot-dp-hdr")->ib;
	struct drm_display_info *info = &ib->connector.display_info;
	struct hdr_static_metadata *hdr = &info->hdr_sink_metadata.hdmi_type1;
	struct t8152_display *d = &ib->disp;
	const struct t8152_phy_ops phy = {
		.max_link_rate = DP_LINK_BW_5_4,
		.max_lane_count = iboot_test_route_lanes,
	};
	struct iboot_timing_mode t = {
		.valid = cpu_to_le32(1), .width = cpu_to_le32(2560),
		.height = cpu_to_le32(1440), .fps = cpu_to_le32(120 << 16),
	};
	struct iboot_color_mode color = {
		.valid = cpu_to_le32(1), .colorimetry = cpu_to_le32(3),
		.eotf = cpu_to_le32(2), .encoding = cpu_to_le32(1),
		.bpp = cpu_to_le32(40), .pad = { 0x7f },
	};
	struct drm_display_mode mode = {
		.hdisplay = 2560, .vdisplay = 1440, .clock = 497750,
		.htotal = 2720, .vtotal = 1525,
	};
	u8 edid[EDID_LENGTH];
	u32 lanes = 4;

	ib->scan[0].size = 2560 * 1440 * 4;
	ib->tmodes = &t;
	ib->nr_tmodes = 1;
	ib->cmodes = &color;
	ib->nr_cmodes = 1;
	d->phy = &phy;
	d->phy_priv = &lanes;
	d->usbc = true;
	d->dpcd[DP_DPCD_REV] = DP_DPCD_REV_14;
	d->dpcd[DP_MAX_LINK_RATE] = DP_LINK_BW_5_4;
	d->dpcd[DP_MAX_LANE_COUNT] = 4;
	hdr->eotf = BIT(HDMI_EOTF_SMPTE_ST2084);
	hdr->metadata_type = BIT(HDMI_STATIC_METADATA_TYPE1);
	info->bpc = 10;
	info->color_formats = BIT(DRM_OUTPUT_COLOR_FORMAT_RGB444);
	KUNIT_ASSERT_PTR_EQ(test, iboot_find_mode(ib, &mode), &t);
	KUNIT_EXPECT_PTR_EQ(test, iboot_hdr_color(ib), &color);
	color.encoding = cpu_to_le32(4);
	KUNIT_EXPECT_NULL(test, iboot_hdr_color(ib));
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	ib->dp_hdr = true;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	iboot_test_build_valid_edid(edid, 0x32);
	ib->edid = drm_edid_alloc(edid, sizeof(edid));
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
	KUNIT_EXPECT_TRUE(test, iboot_hdr_link(ib, &mode, &t));
	lanes = 2;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	lanes = 4;
	d->on_hdmi = true;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	d->on_hdmi = false;
	info->bpc = 8;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	info->bpc = 10;
	hdr->eotf = 0;
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
	hdr->eotf = BIT(HDMI_EOTF_SMPTE_ST2084);
	info->color_formats = BIT(DRM_OUTPUT_COLOR_FORMAT_YCBCR422);
	KUNIT_EXPECT_FALSE(test, iboot_hdr_link(ib, &mode, &t));
}

static void iboot_test_connector_and_crtc_locking(struct kunit *test)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, "iboot-lock");
	struct dcp_iboot *ib = tctx->ib;
	struct iboot_timing_mode tmode = {
		.valid = cpu_to_le32(1),
		.width = cpu_to_le32(1920),
		.height = cpu_to_le32(1080),
		.fps = cpu_to_le32(60U << 16),
	};
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *crtc_state;
	u8 raw_edid[EDID_LENGTH];
	const struct drm_edid *old_edid;
	const struct drm_edid *new_edid;
	unsigned long done;
	int ret;

	ib->scan[0].size = 3840ULL * 2160ULL * 4ULL;
	ib->tmodes = &tmode;
	ib->nr_tmodes = 1;

	ret = dcp_iboot_kms_init(ib);
	KUNIT_ASSERT_EQ(test, ret, 0);

	tctx->mode.hdisplay = 1920;
	tctx->mode.vdisplay = 1080;
	tctx->mode.htotal = 2200;
	tctx->mode.vtotal = 1125;
	tctx->mode.clock = 148500;

	/* 1. iboot_connector_mode_valid() must serialize with ib->lock. */
	init_completion(&tctx->probe_done);
	INIT_WORK(&tctx->probe_work, iboot_test_mode_valid_worker);
	tctx->probe_work_init = true;
	mutex_lock(&ib->lock);
	schedule_work(&tctx->probe_work);
	done = wait_for_completion_timeout(&tctx->probe_done,
					   msecs_to_jiffies(50));
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, done, 0UL);
	if (!done)
		KUNIT_ASSERT_NE(test,
				wait_for_completion_timeout(&tctx->probe_done,
							    5 * HZ),
				0UL);
	flush_work(&tctx->probe_work);
	KUNIT_EXPECT_EQ(test, tctx->mode_status, MODE_OK);

	/* 2. iboot_crtc_atomic_check() must serialize with ib->lock. */
	drm_modeset_acquire_init(&acquire_ctx, 0);
	state = drm_atomic_commit_alloc(&ib->drm);
	if (!state) {
		drm_modeset_acquire_fini(&acquire_ctx);
		KUNIT_FAIL(test, "drm_atomic_commit_alloc failed");
		return;
	}
	state->acquire_ctx = &acquire_ctx;
	crtc_state = drm_atomic_get_crtc_state(state, &ib->crtc);
	if (IS_ERR(crtc_state)) {
		drm_atomic_commit_put(state);
		drm_modeset_drop_locks(&acquire_ctx);
		drm_modeset_acquire_fini(&acquire_ctx);
		KUNIT_FAIL(test, "drm_atomic_get_crtc_state failed: %ld",
			   PTR_ERR(crtc_state));
		return;
	}
	crtc_state->enable = true;
	crtc_state->active = true;
	crtc_state->mode = tctx->mode;
	tctx->atomic_state = state;

	init_completion(&tctx->probe_done);
	INIT_WORK(&tctx->probe_work, iboot_test_crtc_check_worker);
	tctx->probe_work_init = true;
	mutex_lock(&ib->lock);
	schedule_work(&tctx->probe_work);
	done = wait_for_completion_timeout(&tctx->probe_done,
					   msecs_to_jiffies(50));
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, done, 0UL);
	if (!done)
		done = wait_for_completion_timeout(&tctx->probe_done, 5 * HZ);
	flush_work(&tctx->probe_work);
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);
	KUNIT_ASSERT_NE(test, done, 0UL);
	KUNIT_EXPECT_EQ(test, tctx->check_ret, 0);

	/*
	 * 3. iboot_connector_get_modes() must snapshot ib->edid under ib->lock
	 * so concurrent dcp_iboot_update_edid() cannot free ib->edid in use.
	 */
	iboot_test_build_valid_edid(raw_edid, 0x11);
	old_edid = drm_edid_alloc(raw_edid, sizeof(raw_edid));
	KUNIT_ASSERT_NOT_NULL(test, old_edid);
	iboot_test_build_valid_edid(raw_edid, 0x22);
	new_edid = drm_edid_alloc(raw_edid, sizeof(raw_edid));
	if (!new_edid) {
		drm_edid_free(old_edid);
		KUNIT_FAIL(test, "drm_edid_alloc failed");
		return;
	}
	ib->edid = old_edid;

	WRITE_ONCE(iboot_test_target, ib);
	WRITE_ONCE(iboot_test_active, tctx);
	/* Publish target and active context before arming the KUnit hook. */
	smp_store_release(&iboot_test_update_edid_hook, iboot_test_capture_edid);

	init_completion(&tctx->probe_done);
	INIT_WORK(&tctx->probe_work, iboot_test_get_modes_worker);
	tctx->probe_work_init = true;
	mutex_lock(&ib->lock);
	schedule_work(&tctx->probe_work);
	done = wait_for_completion_timeout(&tctx->probe_done,
					   msecs_to_jiffies(50));
	/* Replace and free old_edid while holding ib->lock. */
	drm_edid_free(ib->edid);
	ib->edid = new_edid;
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, done, 0UL);

	if (!done)
		KUNIT_ASSERT_NE(test,
				wait_for_completion_timeout(&tctx->probe_done,
							    5 * HZ),
				0UL);
	flush_work(&tctx->probe_work);

	KUNIT_EXPECT_FALSE(test, tctx->saw_edid_while_locked);
	/*
	 * Verify the captured EDID came from new_edid by content rather than
	 * comparing against freed old_edid, whose SLUB slot drm_edid_dup()
	 * may immediately reuse.
	 */
	KUNIT_EXPECT_EQ(test, tctx->seen_edid_product_lo, 0x22);
	KUNIT_EXPECT_PTR_NE(test, tctx->seen_edid, new_edid);
	KUNIT_EXPECT_NOT_NULL(test, tctx->seen_edid);

	/*
	 * 4. KUnit hooks must stay scoped to iboot_test_target so unrelated
	 * display instances continue through the production EDID path.
	 */
	{
		struct iboot_test_ctx *other_ctx =
			iboot_test_alloc_ctx(test, "iboot-other");
		struct dcp_iboot *other = other_ctx->ib;

		other->scan[0].size = 3840ULL * 2160ULL * 4ULL;
		other->tmodes = &tmode;
		other->nr_tmodes = 1;
		KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(other), 0);

		tctx->seen_edid = NULL;
		mutex_lock(&other->drm.mode_config.mutex);
		KUNIT_EXPECT_EQ(test,
				iboot_update_connector_edid(&other->connector,
							    new_edid),
				0);
		mutex_unlock(&other->drm.mode_config.mutex);
		KUNIT_EXPECT_PTR_EQ(test, tctx->seen_edid, NULL);
	}
}

#if IS_ENABLED(CONFIG_DRM_APPLE_HDCP)
static bool iboot_test_hdcp_after_hw_done;
static unsigned int iboot_test_hdcp_commits;

static void iboot_test_hdcp_commit(struct drm_atomic_commit *state)
{
	iboot_test_hdcp_commits++;
	iboot_test_hdcp_after_hw_done = completion_done(&state->fake_commit->hw_done);
}

/* The next commit may free the state once this one says the hardware is done. */
static void iboot_test_hdcp_commit_before_hw_done(struct kunit *test)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, "iboot-hdcp-order");
	struct drm_crtc_commit *commit = kunit_kzalloc(test, sizeof(*commit), GFP_KERNEL);
	struct drm_atomic_commit *state;

	KUNIT_ASSERT_NOT_NULL(test, commit);
	init_completion(&commit->hw_done);
	init_completion(&commit->flip_done);
	KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(tctx->ib), 0);
	state = drm_atomic_commit_alloc(&tctx->ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->fake_commit = commit;

	iboot_test_hdcp_commits = 0;
	kunit_activate_static_stub(test, dcp_hdcp_iboot_commit, iboot_test_hdcp_commit);
	iboot_atomic_commit_tail(state);
	KUNIT_EXPECT_EQ(test, iboot_test_hdcp_commits, 1);
	KUNIT_EXPECT_FALSE(test, iboot_test_hdcp_after_hw_done);
	KUNIT_EXPECT_TRUE(test, completion_done(&commit->hw_done));

	state->fake_commit = NULL;
	drm_atomic_commit_put(state);
}

static void iboot_test_hdcp_atomic_check(struct kunit *test)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, "iboot-hdcp");
	struct dcp_iboot *ib = tctx->ib;
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	unsigned int refs;
	int ret;

	KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(ib), 0);
	ib->hdcp_attached = true;
	refs = kref_read(&ib->connector.base.refcount);

	state = drm_atomic_commit_alloc(&ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	drm_modeset_acquire_init(&acquire_ctx, 0);
	state->acquire_ctx = &acquire_ctx;

	/* 1. Without a CRTC, ENABLED drops to DESIRED. */
	ib->connector.state->content_protection = DRM_MODE_CONTENT_PROTECTION_ENABLED;
	ib->connector.state->hdcp_content_type = DRM_MODE_HDCP_CONTENT_TYPE0;
	conn_state = drm_atomic_get_connector_state(state, &ib->connector);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, conn_state);
	if (IS_ERR_OR_NULL(conn_state))
		goto out;

	ret = iboot_connector_atomic_check(&ib->connector, state);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, conn_state->content_protection,
			DRM_MODE_CONTENT_PROTECTION_DESIRED);

	drm_atomic_commit_clear(state);
	/* The live state owns this reference independently of its copies. */
	drm_connector_get(&ib->connector);
	ib->connector.state->crtc = &ib->crtc;

	/* 2. The same type without a modeset keeps protection enabled. */
	conn_state = drm_atomic_get_connector_state(state, &ib->connector);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, conn_state);
	if (IS_ERR_OR_NULL(conn_state))
		goto detach;

	crtc_state = drm_atomic_get_new_crtc_state(state, &ib->crtc);
	KUNIT_EXPECT_NOT_NULL(test, crtc_state);
	if (!crtc_state)
		goto detach;
	KUNIT_EXPECT_FALSE(test, drm_atomic_crtc_needs_modeset(crtc_state));
	ret = iboot_connector_atomic_check(&ib->connector, state);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, conn_state->content_protection,
			DRM_MODE_CONTENT_PROTECTION_ENABLED);

	/* 3. Changing only the type drops ENABLED to DESIRED. */
	conn_state->hdcp_content_type = DRM_MODE_HDCP_CONTENT_TYPE1;
	ret = iboot_connector_atomic_check(&ib->connector, state);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, conn_state->content_protection,
			DRM_MODE_CONTENT_PROTECTION_DESIRED);

	/* 4. Explicit UNDESIRED is never overwritten back to DESIRED. */
	drm_atomic_commit_clear(state);
	conn_state = drm_atomic_get_connector_state(state, &ib->connector);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, conn_state);
	if (IS_ERR_OR_NULL(conn_state))
		goto detach;

	conn_state->content_protection = DRM_MODE_CONTENT_PROTECTION_UNDESIRED;
	conn_state->hdcp_content_type = DRM_MODE_HDCP_CONTENT_TYPE1;
	ret = iboot_connector_atomic_check(&ib->connector, state);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, conn_state->content_protection,
			DRM_MODE_CONTENT_PROTECTION_UNDESIRED);

detach:
	ib->connector.state->crtc = NULL;
	drm_connector_put(&ib->connector);
out:
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);
	KUNIT_EXPECT_EQ(test, kref_read(&ib->connector.base.refcount), refs);
}
#endif

struct iboot_hdmi_test_state {
	unsigned int hpd_reads;
	bool hpd_pulse;
	bool edid_available;
	int hpd_gpio_val;
	int wait_hpd_ret;
	int get_modes_ret;
	int dptx_disconnect_ret;
	int audio_idle_ret;
	int rtkit_stop_ret;
	struct iboot_timing_mode tmode;
	struct iboot_color_mode cmodes[2];
	unsigned int nr_tmodes;
	unsigned int nr_cmodes;
	unsigned int phy_activates;
	unsigned int phy_deactivates;
	unsigned int phy_sink_gone;
	unsigned int dptx_connects;
	unsigned int dptx_disconnects;
	unsigned int dptx_hpd_highs;
	unsigned int wait_hpd_calls;
	unsigned int get_modes_calls;
	unsigned int reprobe_schedules;
	unsigned int power_offs;
	unsigned int av_disconnects;
	unsigned int step;
	unsigned int quiesce_step;
	unsigned int darts_dark_step;
	unsigned int rtkit_stop_step;
};

static int iboot_hdmi_test_phy_activate(struct t8152_display *disp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->phy_activates++;
	return 0;
}

static int iboot_hdmi_test_phy_deactivate(struct t8152_display *disp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->phy_deactivates++;
	return 0;
}

static void iboot_hdmi_test_phy_sink_gone(struct t8152_display *disp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	/* Only once the firmware has let go of the link. */
	KUNIT_EXPECT_GT(kunit_get_current_test(), st->dptx_disconnects,
			st->phy_sink_gone);
	st->phy_sink_gone++;
}

static const struct t8152_phy_ops iboot_hdmi_test_phy_ops = {
	.activate = iboot_hdmi_test_phy_activate,
	.deactivate = iboot_hdmi_test_phy_deactivate,
	.sink_gone = iboot_hdmi_test_phy_sink_gone,
	.max_lane_count = iboot_test_max_lanes_4,
	.max_link_rate = 40,
};

static int iboot_hdmi_stub_gpio(struct gpio_desc *hpd_gpio)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	/* A pulse can end between arbitration and a redundant read. */
	st->hpd_reads++;
	if (st->hpd_pulse && st->hpd_reads > 1)
		return 1;
	return st->hpd_gpio_val;
}

static int iboot_hdmi_stub_disconnect(struct t8152_display *disp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->dptx_disconnects++;
	return st->dptx_disconnect_ret;
}

static int iboot_hdmi_stub_connect(struct t8152_display *disp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->dptx_connects++;
	return 0;
}

static int iboot_hdmi_stub_set_hpd(struct t8152_display *disp, bool hpd)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	if (hpd)
		st->dptx_hpd_highs++;
	return 0;
}

static int iboot_hdmi_stub_poll_sink(struct dcp_iboot *ib, bool again)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->wait_hpd_calls++;
	return st->wait_hpd_ret;
}

static int iboot_hdmi_stub_get_modes(struct dcp_iboot *ib)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->get_modes_calls++;
	if (st->get_modes_ret)
		return st->get_modes_ret;
	ib->tmodes = &st->tmode;
	ib->cmodes = st->cmodes;
	ib->nr_tmodes = st->nr_tmodes;
	ib->nr_cmodes = st->nr_cmodes;
	return 0;
}

static int iboot_hdmi_stub_set_power(struct apple_dcp *dcp, bool on)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	if (!on)
		st->power_offs++;
	return 0;
}

static int iboot_hdmi_stub_audio_idle(struct apple_dcp *dcp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	return st->audio_idle_ret;
}

static void iboot_hdmi_stub_update_edid(struct dcp_iboot *ib)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;
	u8 raw[EDID_LENGTH];

	if (st->edid_available) {
		iboot_test_build_valid_edid(raw, 0x22);
		drm_edid_free(ib->edid);
		ib->edid = drm_edid_alloc(raw, sizeof(raw));
	}
}
static void iboot_hdmi_stub_cec_poll(struct apple_dcp *dcp) { }
static void iboot_hdmi_stub_hdcp_changed(struct apple_dcp *dcp) { }
static void iboot_hdmi_stub_av_disconnect(struct apple_dcp *dcp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->av_disconnects++;
}

static void iboot_hdmi_stub_schedule_reprobe(struct dcp_iboot *ib,
					     unsigned long delay)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->reprobe_schedules++;
}

static bool iboot_hdmi_stub_via_fw(void) { return true; }

static void iboot_hdmi_stub_rtkit_quiesce(struct apple_rtkit *rtk)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->quiesce_step = ++st->step;
}

static void iboot_hdmi_stub_darts_dark(struct dcp_iboot *ib, bool dark)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	if (dark)
		st->darts_dark_step = ++st->step;
}

static int iboot_hdmi_stub_rtkit_stop(struct apple_rtkit *rtk,
				      void __iomem *ctrl)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	st->rtkit_stop_step = ++st->step;
	return st->rtkit_stop_ret;
}

static int iboot_hdmi_stub_rtkit_return(struct apple_rtkit *rtk,
					void __iomem *ctrl)
{
	return 0;
}

static void iboot_hdmi_stub_av_work(struct work_struct *work) { }

static struct iboot_test_ctx *
iboot_hdmi_test_setup(struct kunit *test, const char *name,
		      struct iboot_hdmi_test_state **st_out)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, name);
	struct dcp_iboot *ib = tctx->ib;
	struct iboot_hdmi_test_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	test->priv = st;
	*st_out = st;

	st->tmode.valid = cpu_to_le32(1);
	st->tmode.width = cpu_to_le32(1920);
	st->tmode.height = cpu_to_le32(1080);
	st->tmode.fps = cpu_to_le32(60 << 16);
	st->cmodes[0].valid = cpu_to_le32(1);
	st->cmodes[0].bpp = cpu_to_le32(24);
	st->nr_tmodes = 1;
	st->nr_cmodes = 1;

	ib->connector.dev = &ib->drm;
	ib->disp.hdmi = true;
	ib->disp.usbc = false;
	ib->disp.phy = &iboot_hdmi_test_phy_ops;
	ib->scan[0].size = 32 * 1024 * 1024;
	ib->tmodes = &st->tmode;
	ib->cmodes = st->cmodes;
	/* Non-NULL sentinel; redirected via iboot_hpd_gpio_value(). */
	ib->disp.hpd_gpio = (struct gpio_desc *)st;
	ib->pending = -1;
	INIT_WORK(&ib->swap_work, iboot_swap_work);
	INIT_WORK(&ib->relink_work, iboot_relink_work);
	INIT_DELAYED_WORK(&ib->hpd_work, iboot_hpd_work);
	INIT_DELAYED_WORK(&ib->av_work, iboot_hdmi_stub_av_work);
	hrtimer_setup(&ib->swap_timer, iboot_swap_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	hrtimer_setup(&ib->flip_timer, iboot_flip_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_ABS);
	ib->kms_work_ready = true;
	WRITE_ONCE(ib->ready, true);

	kunit_activate_static_stub(test, iboot_hpd_gpio_value,
				   iboot_hdmi_stub_gpio);
	kunit_activate_static_stub(test, iboot_dptx_disconnect,
				   iboot_hdmi_stub_disconnect);
	kunit_activate_static_stub(test, iboot_dptx_connect,
				   iboot_hdmi_stub_connect);
	kunit_activate_static_stub(test, iboot_dptx_set_hpd,
				   iboot_hdmi_stub_set_hpd);
	kunit_activate_static_stub(test, iboot_poll_sink,
				   iboot_hdmi_stub_poll_sink);
	kunit_activate_static_stub(test, iboot_get_modes,
				   iboot_hdmi_stub_get_modes);
	kunit_activate_static_stub(test, iboot_set_power,
				   iboot_hdmi_stub_set_power);
	kunit_activate_static_stub(test, iboot_wait_audio_idle,
				   iboot_hdmi_stub_audio_idle);
	kunit_activate_static_stub(test, iboot_update_edid,
				   iboot_hdmi_stub_update_edid);
	kunit_activate_static_stub(test, iboot_cec_poll_edid,
				   iboot_hdmi_stub_cec_poll);
	kunit_activate_static_stub(test, iboot_hdcp_link_changed,
				   iboot_hdmi_stub_hdcp_changed);
	kunit_activate_static_stub(test, iboot_av_disconnect,
				   iboot_hdmi_stub_av_disconnect);
	kunit_activate_static_stub(test, iboot_schedule_reprobe,
				   iboot_hdmi_stub_schedule_reprobe);
	kunit_activate_static_stub(test, dcp_iboot_s2r_suspend_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_resume_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_audio_idle,
				   iboot_hdmi_stub_audio_idle);
	kunit_activate_static_stub(test, dcp_iboot_s2r_dptx_disconnect,
				   iboot_hdmi_stub_disconnect);
	kunit_activate_static_stub(test, dcp_iboot_s2r_set_power,
				   iboot_hdmi_stub_set_power);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_quiesce,
				   iboot_hdmi_stub_rtkit_quiesce);
	kunit_activate_static_stub(test, dcp_iboot_s2r_darts_dark,
				   iboot_hdmi_stub_darts_dark);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_stop,
				   iboot_hdmi_stub_rtkit_stop);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_return,
				   iboot_hdmi_stub_rtkit_return);
	return tctx;
}

static bool iboot_test_audio_busy(struct apple_dcp *dcp)
{
	struct iboot_hdmi_test_state *st = kunit_get_current_test()->priv;

	return st->audio_idle_ret == -EBUSY;
}

/* Firmware may stop the PHY as soon as DPTX sees HPD low. */
static void iboot_test_dp_audio_release(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx = iboot_hdmi_test_setup(test, "iboot-dp-audio", &st);
	struct dcp_iboot *ib = ctx->ib;

	kunit_activate_static_stub(test, dcp_iboot_audio_dma_busy, iboot_test_audio_busy);
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	ib->disp.hpd = 1;
	ib->powered = true;
	ib->mode_set = true;
	st->audio_idle_ret = -EBUSY;
	st->hpd_gpio_val = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->av_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 0U);
	KUNIT_EXPECT_EQ(test, st->phy_deactivates, 0U);
	KUNIT_EXPECT_EQ(test, st->power_offs, 0U);
	KUNIT_EXPECT_TRUE(test, ib->powered);
	KUNIT_EXPECT_FALSE(test, ib->mode_set);

	/* A replug cannot cancel the old release or start a second link. */
	st->hpd_gpio_val = 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->av_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 0U);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 2U);
	st->audio_idle_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->power_offs, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 1U);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->get_modes_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ib->dp_release_pending);
}

/* Close the service before it can start DMA while the old link goes away. */
static void iboot_test_dp_audio_unplug(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx = iboot_hdmi_test_setup(test, "iboot-dp-unplug", &st);
	struct dcp_iboot *ib = ctx->ib;

	/* Non-NULL sentinel, iboot_av_disconnect() is stubbed. */
	ib->dcp->audiosrv = (struct audiosrv_data *)st;
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	ib->disp.hpd = 1;
	ib->powered = true;
	st->hpd_gpio_val = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 1U);
	KUNIT_EXPECT_EQ(test, st->av_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 0U);
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->av_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->phy_deactivates, 1U);
	KUNIT_EXPECT_EQ(test, st->power_offs, 1U);
	KUNIT_EXPECT_FALSE(test, ib->dp_release_pending);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 1U);
}

static int iboot_test_retry_edid_read(struct t8152_display *disp, u8 *buf, size_t size)
{
	return disp->phy_priv ? -EIO : iboot_test_probe_edid(disp, buf, size);
}

/* Firmware can return modes before AUX works again after a failed HDR switch. */
static void iboot_test_dp_hdr_edid_retry(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx = iboot_hdmi_test_setup(test, "iboot-dp-edid", &st);
	struct dcp_iboot *ib = ctx->ib;
	struct t8152_phy_ops phy = iboot_hdmi_test_phy_ops;
	struct t8152_display *d = &ib->disp;

	kunit_deactivate_static_stub(test, iboot_update_edid);
	phy.read_edid = iboot_test_retry_edid_read;
	d->phy = &phy;
	d->hdmi = false;
	d->usbc = true;
	d->hpd = 1;
	d->hbr3 = T8152_HBR3_FAILED;
	st->hpd_gpio_val = 1;
	ib->connector.polled = DRM_CONNECTOR_POLL_HPD;
	ib->dp_hdr = true;
	ib->hdr_failed = true;
	dcp_iboot_update_edid(ib);
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);

	ib->sink_wait = true;
	ib->sink_deadline = jiffies + msecs_to_jiffies(DCP_IBOOT_HPD_TIMEOUT_MS);
	d->phy_priv = d;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_TRUE(test, ib->sink_wait);
	KUNIT_EXPECT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 1U);
	KUNIT_EXPECT_EQ(test, st->av_disconnects, 0U);

	d->phy_priv = NULL;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->sink_wait);
	KUNIT_EXPECT_NOT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, d->fec, DP_FEC_CAPABLE);
	KUNIT_EXPECT_EQ(test, d->hbr3, T8152_HBR3_FAILED);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 0U);

	/* A persistent failure still exposes the firmware's SDR modes. */
	d->phy_priv = d;
	ib->sink_wait = true;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->sink_wait);
	KUNIT_EXPECT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, d->fec, 0);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 2U);

	/* Do not start a new wait past the original plug deadline. */
	d->phy_priv = NULL;
	dcp_iboot_update_edid(ib);
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
	d->phy_priv = d;
	ib->sink_wait = true;
	ib->sink_deadline = jiffies;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->sink_wait);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 2U);
}

static void iboot_test_connected_reprobe(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx;
	struct dcp_iboot *ib;
	struct drm_connector *conn;
	u64 epoch;

	ctx = iboot_hdmi_test_setup(test, "iboot-reprobe", &st);
	ib = ctx->ib;
	KUNIT_ASSERT_EQ(test, drmm_mode_config_init(&ib->drm), 0);
	conn = &ib->connector;
	conn->funcs = &iboot_connector_funcs;
	drm_connector_helper_add(conn, &iboot_connector_helper);
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	st->hpd_gpio_val = 1;

	/* A normal plug already advances the epoch in the DRM helper. */
	conn->status = connector_status_disconnected;
	epoch = conn->epoch_counter;
	conn->status = drm_helper_probe_detect(conn, NULL, false);
	KUNIT_ASSERT_EQ(test, conn->status, connector_status_connected);
	KUNIT_EXPECT_EQ(test, conn->epoch_counter, epoch + 1);
	KUNIT_EXPECT_NULL(test, ib->edid);

	/* A reconnect can supply a new EDID without a visible disconnect. */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd_bounced = true;
	st->edid_available = true;
	epoch = conn->epoch_counter;
	KUNIT_EXPECT_EQ(test, drm_helper_probe_detect(conn, NULL, false),
			connector_status_connected);
	KUNIT_ASSERT_NOT_NULL(test, ib->edid);
	KUNIT_EXPECT_EQ(test, st->get_modes_calls, 2U);
	KUNIT_EXPECT_EQ(test, conn->epoch_counter, epoch + 1);

	/* A steady poll must not send another notification. */
	epoch = conn->epoch_counter;
	KUNIT_EXPECT_EQ(test, drm_helper_probe_detect(conn, NULL, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->get_modes_calls, 2U);
	KUNIT_EXPECT_EQ(test, conn->epoch_counter, epoch);
}

static void iboot_test_hdmi_shared_sample(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx;
	struct dcp_iboot *ib;

	ctx = iboot_hdmi_test_setup(test, "iboot-shared-hpd", &st);
	ib = ctx->ib;
	ib->disp.dev = ib->dcp->dev;
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	ib->disp.hpd = 1;
	ib->nr_tmodes = 1;
	st->hpd_pulse = true;
	t8152_hdmi_test_bind_owner(test, &ib->disp, iboot_hdmi_stub_gpio);

	/* A read error must not turn into a successful detect on retry. */
	st->hpd_gpio_val = -EIO;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_unknown);
	KUNIT_EXPECT_EQ(test, st->hpd_reads, 1U);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->disp.on_hdmi);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 0U);

	/* A brief low still reaches the disconnect path of the owner. */
	st->hpd_reads = 0;
	st->hpd_gpio_val = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->hpd_reads, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 0);
	KUNIT_EXPECT_TRUE(test, ib->disp.on_hdmi);
}

static void iboot_test_hdmi_crashed_owner(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *ctx;
	struct dcp_iboot *ib;

	ctx = iboot_hdmi_test_setup(test, "iboot-owner-crash", &st);
	ib = ctx->ib;
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	ib->disp.usbc_phy = ib->disp.phy;
	ib->disp.hpd = 1;
	ib->nr_tmodes = 1;
	t8152_hdmi_test_bind_owner(test, &ib->disp, iboot_hdmi_stub_gpio);

	/* The owner goes down while releasing DPTX on unplug. */
	st->dptx_disconnect_ret = -EIO;
	KUNIT_ASSERT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_ASSERT_TRUE(test, ib->disp.on_hdmi);
	KUNIT_ASSERT_EQ(test, ib->disp.hpd, 0);
	WRITE_ONCE(ib->dcp->crashed, true);

	/* A returning high must not issue new firmware requests. */
	st->hpd_gpio_val = 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 0U);
	KUNIT_EXPECT_EQ(test, st->dptx_hpd_highs, 0U);
	KUNIT_ASSERT_EQ(test, st->phy_activates, 0U);
	KUNIT_EXPECT_TRUE(test, ib->disp.on_hdmi);

	st->hpd_gpio_val = -EIO;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_TRUE(test, ib->disp.on_hdmi);

	/* A real low still gives back the port. Never take it again. */
	st->hpd_gpio_val = 0;
	KUNIT_ASSERT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_ASSERT_FALSE(test, ib->disp.on_hdmi);
	st->hpd_gpio_val = 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_FALSE(test, ib->disp.on_hdmi);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 1U);
}

static void iboot_test_hdmi_boot_lit_noop(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-lit", &st);
	struct dcp_iboot *ib = tctx->ib;

	st->hpd_gpio_val = 1;
	ib->disp.hpd = 1;
	ib->powered = true;
	ib->nr_tmodes = 1;
	ib->nr_cmodes = 1;

	/* Boot-lit inherited HDMI stays connected with zero hardware reprobes. */
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 0U);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 0U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 0U);
}

/* Gone and back between two looks: the link is released, then connected anew. */
static void iboot_test_hdmi_bounce(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-bounce", &st);
	struct dcp_iboot *ib = tctx->ib;

	st->hpd_gpio_val = 1;
	ib->disp.hpd = 1;
	ib->disp.hpd_bounced = true;
	ib->powered = true;
	ib->mode_set = true;
	ib->nr_tmodes = 1;
	ib->nr_cmodes = 1;

	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 0U);
	KUNIT_EXPECT_EQ(test, st->phy_sink_gone, 1U);
	KUNIT_EXPECT_FALSE(test, ib->disp.hpd_bounced);
	/* Nothing else looks again: the line is high and stays high. */
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&ib->hpd_work));

	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_hpd_highs, 1U);
	KUNIT_EXPECT_EQ(test, st->phy_sink_gone, 1U);

	/* The rise of an ordinary plug is no bounce. */
	ib->disp.hpd = 0;
	ib->disp.hpd_bounced = true;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->disp.hpd_bounced);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	cancel_delayed_work_sync(&ib->hpd_work);
}

static void iboot_test_hdmi_hpd_edge(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-edge", &st);
	struct dcp_iboot *ib = tctx->ib;
	ktime_t t = ms_to_ktime(1000);

	/* A service request of the converter */
	iboot_hdmi_hpd_edge(ib, false, t);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&ib->hpd_work));
	iboot_hdmi_hpd_edge(ib, true, ktime_add_us(t, 1000));
	KUNIT_EXPECT_FALSE(test, ib->disp.hpd_bounced);
	KUNIT_EXPECT_FALSE(test, cancel_delayed_work_sync(&ib->hpd_work));

	/* The sink asks for the link anew */
	iboot_hdmi_hpd_edge(ib, false, t);
	iboot_hdmi_hpd_edge(ib, true, ktime_add_ms(t, 100));
	KUNIT_EXPECT_TRUE(test, ib->disp.hpd_bounced);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&ib->hpd_work));

	/* The same on a shared port, while this DCP drives a USB-C display */
	ib->disp.hpd_bounced = false;
	ib->disp.hdmi = false;
	ib->disp.usbc = true;
	iboot_hdmi_hpd_edge(ib, false, t);
	iboot_hdmi_hpd_edge(ib, true, ktime_add_ms(t, 100));
	KUNIT_EXPECT_FALSE(test, ib->disp.hpd_bounced);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&ib->hpd_work));

	/* ... and once it has the port */
	ib->disp.on_hdmi = true;
	iboot_hdmi_hpd_edge(ib, true, ktime_add_ms(t, 100));
	KUNIT_EXPECT_TRUE(test, ib->disp.hpd_bounced);
	KUNIT_EXPECT_TRUE(test, cancel_delayed_work_sync(&ib->hpd_work));
}

static void iboot_test_hdmi_slow_sink_recovery(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-slow", &st);
	struct dcp_iboot *ib = tctx->ib;
	unsigned int i;

	/* 1. Slow sink: wait_hpd timeout leaves physical HPD high and schedules reprobe. */
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = -ETIMEDOUT;
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;

	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 1U);

	/* Immediate same-high detects are rate-limited (no tight retry loop). */
	st->wait_hpd_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 1U);

	/* Once reprobe delay elapses and sink is ready, same-high detect connects. */
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->hdmi_reprobe_count, 0U);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 2U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 2U);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);

	/* 2. Slow sink: get_modes error recovers on same-high detect after delay. */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->get_modes_ret = -EIO;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);

	st->get_modes_ret = 0;
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);

	/*
	 * 2b. Incomplete reply: valid timing + invalid color (valid=0) stays
	 * pending and retries on unchanged HPD until a valid color arrives.
	 */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->cmodes[0].valid = 0;
	i = st->reprobe_schedules;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);
	KUNIT_EXPECT_EQ(test, ib->nr_cmodes, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, i + 1);

	st->cmodes[0].valid = cpu_to_le32(1);
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_NOT_NULL(test, iboot_find_color(ib));
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);
	KUNIT_EXPECT_EQ(test, ib->nr_cmodes, 1U);

	/* 2c. Incomplete reply: valid timing + empty color list retries too. */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->nr_cmodes = 0;
	i = st->reprobe_schedules;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, i + 1);

	st->nr_cmodes = 1;
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_NOT_NULL(test, iboot_find_color(ib));

	/* 2d. Incomplete reply: invalid timing (valid=0) + valid color retries too. */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->tmode.valid = 0;
	i = st->reprobe_schedules;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, i + 1);

	st->tmode.valid = cpu_to_le32(1);
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);

	/*
	 * 2e. Deep-color-only reply (> 32 bpp) stays pending and retries on
	 * unchanged HPD until a <= 32 bpp color arrives.
	 */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->cmodes[0].valid = cpu_to_le32(1);
	st->cmodes[0].bpp = cpu_to_le32(36);
	st->nr_cmodes = 1;
	i = st->reprobe_schedules;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);
	KUNIT_EXPECT_EQ(test, ib->nr_cmodes, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, i + 1);

	st->cmodes[0].bpp = cpu_to_le32(24);
	ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_NOT_NULL(test, iboot_find_color(ib));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(iboot_find_color(ib)->bpp), 24U);

	/* 2f. Mixed color list (36 bpp + 24 bpp) selects 24 bpp and connects. */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->cmodes[0].valid = cpu_to_le32(1);
	st->cmodes[0].bpp = cpu_to_le32(36);
	st->cmodes[1].valid = cpu_to_le32(1);
	st->cmodes[1].bpp = cpu_to_le32(24);
	st->nr_cmodes = 2;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, true),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_NOT_NULL(test, iboot_find_color(ib));
	KUNIT_EXPECT_EQ(test, le32_to_cpu(iboot_find_color(ib)->bpp), 24U);
	st->cmodes[0].bpp = cpu_to_le32(24);
	st->nr_cmodes = 1;

	/* 3. Physical HPD low while recovery is pending still releases the link. */
	ib->disp.hpd = 0;
	ib->hdmi_link_needs_recovery = true;
	st->wait_hpd_ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);

	st->hpd_gpio_val = 0;
	i = st->dptx_disconnects;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 0);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->dptx_disconnects, i + 1);

	/* 4. Persistent no-sink hits bounded retry limit and stops retrying. */
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = -ETIMEDOUT;
	st->phy_activates = 0;
	st->wait_hpd_calls = 0;
	st->reprobe_schedules = 0;
	for (i = 0; i < IBOOT_HDMI_REPROBE_MAX + 3; i++) {
		if (i > 0)
			ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
		KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, i & 1),
				connector_status_disconnected);
	}
	KUNIT_EXPECT_EQ(test, st->phy_activates, (unsigned int)IBOOT_HDMI_REPROBE_MAX);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, (unsigned int)IBOOT_HDMI_REPROBE_MAX);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules,
			(unsigned int)(IBOOT_HDMI_REPROBE_MAX - 1));

	/* Low/high physical HPD edge resets budget and connects immediately. */
	st->hpd_gpio_val = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
}

/*
 * A sink that is slow to train, as a TV in standby: detect returns at once
 * each time, starts the link only once, and connects when the modes are there.
 */
static void iboot_test_hdmi_sink_wait(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-wait", &st);
	struct dcp_iboot *ib = tctx->ib;
	unsigned int i;

	ib->nr_tmodes = 0;
	ib->nr_cmodes = 0;
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = -EAGAIN;
	/* Also while a recovery is due, which starts the link anew by itself. */
	ib->hdmi_link_needs_recovery = true;
	for (i = 1; i <= 3; i++) {
		KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
				connector_status_disconnected);
		KUNIT_EXPECT_TRUE(test, ib->sink_wait);
		KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, i);
	}
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->dptx_connects, 1U);
	KUNIT_EXPECT_EQ(test, st->get_modes_calls, 0U);
	KUNIT_EXPECT_EQ(test, st->reprobe_schedules, 0U);

	st->wait_hpd_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->sink_wait);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->get_modes_calls, 1U);
	/* Connected: nothing left to wait for. */
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 4U);

	/* Unplugged while it trains: the next plug starts from the beginning. */
	st->hpd_gpio_val = 0;
	iboot_connector_detect(&ib->connector, false);
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = -EAGAIN;
	iboot_connector_detect(&ib->connector, false);
	KUNIT_EXPECT_TRUE(test, ib->sink_wait);
	st->hpd_gpio_val = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_FALSE(test, ib->sink_wait);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 0);
	i = st->phy_activates;
	st->hpd_gpio_val = 1;
	st->wait_hpd_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, i + 1);
}

/* The port is polled: its audio is closed once per unplug, not at every look. */
static void iboot_test_hdmi_unplug_closes_audio_once(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-audio", &st);
	struct dcp_iboot *ib = tctx->ib;

	for (unsigned int plug = 1; plug <= 2; plug++) {
		st->hpd_gpio_val = 1;
		KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
				connector_status_connected);
		KUNIT_EXPECT_EQ(test, st->av_disconnects, plug - 1);

		st->hpd_gpio_val = 0;
		for (unsigned int look = 0; look < 3; look++) {
			KUNIT_EXPECT_EQ(test,
					iboot_connector_detect(&ib->connector, false),
					connector_status_disconnected);
			KUNIT_EXPECT_EQ(test, st->av_disconnects, plug);
		}
	}
}

static void iboot_test_hdmi_partial_disconnect_s2r(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-s2r", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct apple_dcp *dcp = &tctx->dcp;

	dcp->iboot = ib;
	/* Non-NULL sentinels; all MMIO/RTKit calls are stubbed above. */
	dcp->rtk = (struct apple_rtkit *)st;
	ib->coproc = (__force void __iomem *)st;
	st->hpd_gpio_val = 1;

	/* 1. Early audio-busy exit before link teardown leaves link & modes intact. */
	ib->disp.hpd = 1;
	ib->powered = true;
	ib->mode_set = true;
	ib->nr_tmodes = 1;
	ib->nr_cmodes = 1;
	st->audio_idle_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), -EBUSY);
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_TRUE(test, ib->powered);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 0U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 0U);
	st->audio_idle_ret = 0;

	/* 2. Partial DPTX disconnect (HPD-low failed) + refused RTKit stop. */
	st->step = 0;
	st->quiesce_step = 0;
	st->darts_dark_step = 0;
	st->rtkit_stop_step = 0;
	st->dptx_disconnect_ret = -EIO;
	st->rtkit_stop_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), -EBUSY);
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_EXPECT_GT(test, st->quiesce_step, 0U);
	KUNIT_EXPECT_LT(test, st->quiesce_step, st->darts_dark_step);
	KUNIT_EXPECT_LT(test, st->darts_dark_step, st->rtkit_stop_step);
	KUNIT_EXPECT_FALSE(test, ib->s2r_stopped);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);

	st->dptx_disconnect_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 1U);

	/* 3. Partial DPTX disconnect (HPD-low failed) + full suspend & resume. */
	ib->powered = true;
	ib->mode_set = true;
	st->dptx_disconnect_ret = -EIO;
	st->rtkit_stop_ret = 0;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, ib->s2r_stopped);
	KUNIT_EXPECT_EQ(test, ib->disp.hpd, 1);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);

	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_EXPECT_FALSE(test, ib->s2r_stopped);
	st->dptx_disconnect_ret = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 2U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 2U);
}

static void iboot_test_hdmi_recovery_without_hpd_gpio(struct kunit *test)
{
	struct iboot_hdmi_test_state *st;
	struct iboot_test_ctx *tctx = iboot_hdmi_test_setup(test, "iboot-hdmi-no-hpd", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct apple_dcp *dcp = &tctx->dcp;
	unsigned int i;

	dcp->iboot = ib;
	/* Non-NULL sentinels; all MMIO/RTKit calls are stubbed above. */
	dcp->rtk = (struct apple_rtkit *)st;
	ib->coproc = (__force void __iomem *)st;

	/* No hpd-gpios and no PHY detect callback, matching inherited-HDMI fallback. */
	ib->disp.hpd_gpio = NULL;
	ib->disp.hpd = 1;
	ib->powered = true;
	ib->mode_set = true;
	ib->nr_tmodes = 1;
	ib->nr_cmodes = 1;

	/* Boot-lit without recovery still returns connected with zero reprobes. */
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 0U);

	/* Refused RTKit stop clears modes and marks recovery; detect must recover. */
	st->rtkit_stop_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), -EBUSY);
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_EXPECT_FALSE(test, ib->s2r_stopped);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);

	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 1U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 1U);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);

	/* Full suspend & resume also recovers modes without hpd-gpios. */
	ib->powered = true;
	ib->mode_set = true;
	st->rtkit_stop_ret = 0;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, ib->s2r_stopped);
	KUNIT_EXPECT_TRUE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 0U);

	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_EXPECT_FALSE(test, ib->s2r_stopped);

	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_FALSE(test, ib->hdmi_link_needs_recovery);
	KUNIT_EXPECT_EQ(test, ib->hdmi_reprobe_count, 0U);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 2U);
	KUNIT_EXPECT_EQ(test, st->wait_hpd_calls, 2U);
	KUNIT_EXPECT_EQ(test, ib->nr_tmodes, 1U);

	/* Subsequent detect stays connected with no further reprobe. */
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 2U);

	/* Absent sink during recovery stays bounded by IBOOT_HDMI_REPROBE_MAX. */
	st->wait_hpd_ret = -ETIMEDOUT;
	ib->nr_tmodes = 0;
	ib->nr_cmodes = 0;
	ib->hdmi_link_needs_recovery = true;
	ib->hdmi_reprobe_count = 0;
	for (i = 0; i < IBOOT_HDMI_REPROBE_MAX + 2; i++) {
		ib->hdmi_reprobe_time = jiffies - IBOOT_HDMI_REPROBE_DELAY - 1;
		KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
				connector_status_disconnected);
	}
	KUNIT_EXPECT_EQ(test, ib->hdmi_reprobe_count, IBOOT_HDMI_REPROBE_MAX);
	KUNIT_EXPECT_EQ(test, st->phy_activates, 2U + IBOOT_HDMI_REPROBE_MAX);
}

enum iboot_direct_test_ev_kind {
	IBOOT_EV_SET_SURFACE = 1,
	IBOOT_EV_PARK_SLEEP,
	IBOOT_EV_SET_MODE,
	IBOOT_EV_SET_POWER_OFF,
	IBOOT_EV_UNMAP,
	IBOOT_EV_FB_DESTROY,
	IBOOT_EV_ARM_SWAP_TIMER,
	IBOOT_EV_ARM_FLIP_TIMER,
	IBOOT_EV_FLIP_EVENT,
};

struct iboot_direct_test_ev {
	enum iboot_direct_test_ev_kind kind;
	dma_addr_t dva;
	u64 val;
};

struct iboot_direct_test_state {
	struct dcp_iboot *ib;
	dma_addr_t next_dva;
	int map_ret;
	int set_surface_ret;
	int set_mode_ret;
	int audio_idle_ret;
	int set_power_off_ret;
	int hpd_level;
	bool rtk_crashed;
	bool saw_dirty_park_buf;
	unsigned int map_calls;
	unsigned int unmap_calls;
	unsigned int set_surface_calls;
	unsigned int set_mode_calls;
	unsigned int park_sleeps;
	unsigned int power_offs;
	unsigned int phy_activates;
	unsigned int phy_deactivates;
	unsigned int fb_destroys;
	unsigned int swap_timer_arms;
	unsigned int flip_timer_arms;
	unsigned int flip_events_sent;
	bool fb_destroy_saw_lock;
	dma_addr_t last_surface_dva;
	u32 last_surface_w;
	u32 last_surface_h;
	u32 last_surface_stride;
	dma_addr_t last_unmap_dva;
	size_t last_unmap_size;
	s64 last_park_sleep_ns;
	ktime_t last_swap_deadline;
	ktime_t last_flip_deadline;
	unsigned int nr_events;
	struct iboot_direct_test_ev events[32];
};

static void iboot_direct_test_record(struct iboot_direct_test_state *st,
				     enum iboot_direct_test_ev_kind kind,
				     dma_addr_t dva, u64 val)
{
	if (st->nr_events < ARRAY_SIZE(st->events)) {
		st->events[st->nr_events].kind = kind;
		st->events[st->nr_events].dva = dva;
		st->events[st->nr_events].val = val;
		st->nr_events++;
	}
}

static int iboot_direct_stub_map_sgt(struct dcp_iboot *ib, struct sg_table *sgt,
				     size_t size, dma_addr_t hint,
				     dma_addr_t *dva_out)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->map_calls++;
	if (st->map_ret)
		return st->map_ret;
	*dva_out = st->next_dva;
	st->next_dva += ALIGN(size, SZ_16K);
	return 0;
}

static void iboot_direct_stub_unmap(struct dcp_iboot *ib, dma_addr_t dva,
				    size_t size)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->unmap_calls++;
	st->last_unmap_dva = dva;
	st->last_unmap_size = size;
	iboot_direct_test_record(st, IBOOT_EV_UNMAP, dva, size);
}

static int iboot_direct_stub_set_surface(struct apple_dcp *dcp, dma_addr_t iova,
					 u32 width, u32 height, u32 stride,
					 bool hdr)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		if (st->ib && iova == st->ib->scan_dva[i] &&
		    st->ib->scan_wc[i] &&
		    memchr_inv(st->ib->scan_wc[i], 0, st->ib->scan[i].size))
			st->saw_dirty_park_buf = true;
	}
	st->set_surface_calls++;
	st->last_surface_dva = iova;
	st->last_surface_w = width;
	st->last_surface_h = height;
	st->last_surface_stride = stride;
	iboot_direct_test_record(st, IBOOT_EV_SET_SURFACE, iova, width);
	return st->set_surface_ret;
}

static int iboot_direct_stub_set_mode_hw(struct apple_dcp *dcp,
					 const struct iboot_timing_mode *t,
					 const struct iboot_color_mode *c)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->set_mode_calls++;
	iboot_direct_test_record(st, IBOOT_EV_SET_MODE, 0,
				 le32_to_cpu(t->width));
	return st->set_mode_ret;
}

static void iboot_direct_stub_park_sleep(struct dcp_iboot *ib, s64 ns)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->park_sleeps++;
	st->last_park_sleep_ns = ns;
	iboot_direct_test_record(st, IBOOT_EV_PARK_SLEEP, 0, ns);
}

static bool iboot_direct_stub_rtk_crashed(struct apple_rtkit *rtk)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	return st->rtk_crashed;
}

static void iboot_direct_stub_arm_swap_timer(struct dcp_iboot *ib,
					     ktime_t deadline)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->swap_timer_arms++;
	st->last_swap_deadline = deadline;
	iboot_direct_test_record(st, IBOOT_EV_ARM_SWAP_TIMER, 0,
				 ktime_to_ns(deadline));
}

static void iboot_direct_stub_arm_flip_timer(struct dcp_iboot *ib,
					     ktime_t deadline)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->flip_timer_arms++;
	st->last_flip_deadline = deadline;
	iboot_direct_test_record(st, IBOOT_EV_ARM_FLIP_TIMER, 0,
				 ktime_to_ns(deadline));
}

static int iboot_direct_stub_set_power(struct apple_dcp *dcp, bool on)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	if (!on) {
		st->power_offs++;
		iboot_direct_test_record(st, IBOOT_EV_SET_POWER_OFF, 0,
					 (u64)(s64)st->set_power_off_ret);
		return st->set_power_off_ret;
	}
	return 0;
}

static int iboot_direct_stub_audio_idle(struct apple_dcp *dcp)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	return st->audio_idle_ret;
}

static int iboot_direct_stub_dptx_disconnect(struct t8152_display *disp)
{
	return 0;
}

static int iboot_direct_stub_dptx_connect(struct t8152_display *disp)
{
	return 0;
}

static int iboot_direct_stub_dptx_set_hpd(struct t8152_display *disp, bool hpd)
{
	return 0;
}

static int iboot_direct_stub_poll_sink(struct dcp_iboot *ib, bool again)
{
	return 0;
}

static int iboot_direct_stub_get_modes(struct dcp_iboot *ib)
{
	return 0;
}

static void iboot_direct_stub_update_edid(struct dcp_iboot *ib) { }
static void iboot_direct_stub_cec_poll_edid(struct apple_dcp *dcp) { }
static void iboot_direct_stub_hdcp_link_changed(struct apple_dcp *dcp) { }
static void iboot_direct_stub_av_disconnect(struct apple_dcp *dcp) { }

static void iboot_direct_stub_rtkit_quiesce(struct apple_rtkit *rtk) { }
static void iboot_direct_stub_darts_dark(struct dcp_iboot *ib, bool dark) { }
static int iboot_direct_stub_rtkit_stop(struct apple_rtkit *rtk,
					void __iomem *ctrl)
{
	return 0;
}

static int iboot_direct_stub_rtkit_return(struct apple_rtkit *rtk,
					  void __iomem *ctrl)
{
	return 0;
}

static int iboot_direct_test_phy_detect(struct t8152_display *disp,
					bool *flipped)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	if (flipped)
		*flipped = false;
	return st->hpd_level;
}

static int iboot_direct_test_phy_activate(struct t8152_display *disp)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->phy_activates++;
	return 0;
}

static int iboot_direct_test_phy_deactivate(struct t8152_display *disp)
{
	struct iboot_direct_test_state *st = kunit_get_current_test()->priv;

	st->phy_deactivates++;
	return 0;
}

static const struct t8152_phy_ops iboot_direct_test_phy_ops = {
	.deactivate = iboot_direct_test_phy_deactivate,
	.max_lane_count = iboot_test_max_lanes_4,
	.max_link_rate = 40,
};

static const struct t8152_phy_ops iboot_direct_hpd_phy_ops = {
	.detect = iboot_direct_test_phy_detect,
	.activate = iboot_direct_test_phy_activate,
	.deactivate = iboot_direct_test_phy_deactivate,
	.max_lane_count = iboot_test_max_lanes_4,
	.max_link_rate = 40,
};

static void iboot_direct_test_bad_gem_free(struct drm_gem_object *obj)
{
	drm_gem_object_release(obj);
	kfree(obj);
}

static int iboot_direct_test_bad_gem_vmap(struct drm_gem_object *obj,
					  struct iosys_map *map)
{
	return -ENOMEM;
}

static const struct drm_gem_object_funcs iboot_direct_test_bad_vmap_gem_funcs = {
	.free = iboot_direct_test_bad_gem_free,
	.vmap = iboot_direct_test_bad_gem_vmap,
};

struct iboot_direct_test_fb {
	struct drm_framebuffer base;
	struct iboot_direct_test_state *st;
};

static void iboot_direct_test_fb_destroy(struct drm_framebuffer *fb)
{
	struct iboot_direct_test_fb *tfb =
		container_of(fb, struct iboot_direct_test_fb, base);
	struct iboot_direct_test_state *st = tfb->st;

	if (st) {
		if (st->ib && mutex_is_locked(&st->ib->lock))
			st->fb_destroy_saw_lock = true;
		st->fb_destroys++;
		iboot_direct_test_record(st, IBOOT_EV_FB_DESTROY, 0,
					 st->fb_destroys);
	}
	if (fb->obj[0])
		drm_gem_object_put(fb->obj[0]);
	drm_framebuffer_cleanup(fb);
	kfree(tfb);
}

static const struct drm_framebuffer_funcs iboot_direct_test_fb_funcs = {
	.destroy = iboot_direct_test_fb_destroy,
};

static struct drm_framebuffer *
iboot_direct_test_create_fb(struct kunit *test, struct dcp_iboot *ib,
			    struct iboot_direct_test_state *st,
			    u32 w, u32 h, u32 pitch, u32 fourcc, u64 modifier)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	struct iboot_direct_test_fb *tfb;
	struct drm_gem_dma_object *dma_obj;
	size_t size = ALIGN((size_t)h * pitch, step);
	int ret;

	dma_obj = drm_gem_dma_create(&ib->drm, size);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dma_obj);

	tfb = kzalloc_obj(*tfb);
	if (!tfb) {
		drm_gem_object_put(&dma_obj->base);
		KUNIT_FAIL(test, "alloc tfb failed");
		return NULL;
	}
	tfb->st = st;
	tfb->base.dev = &ib->drm;
	tfb->base.format = drm_format_info(fourcc);
	tfb->base.width = w;
	tfb->base.height = h;
	tfb->base.pitches[0] = pitch;
	tfb->base.modifier = modifier;
	tfb->base.obj[0] = &dma_obj->base;

	ret = drm_framebuffer_init(&ib->drm, &tfb->base,
				   &iboot_direct_test_fb_funcs);
	if (ret) {
		drm_gem_object_put(&dma_obj->base);
		kfree(tfb);
		KUNIT_FAIL(test, "drm_framebuffer_init failed: %d", ret);
		return NULL;
	}
	return &tfb->base;
}

struct iboot_direct_test_flip {
	struct completion done;
	struct iboot_direct_test_state *st;
};

static void iboot_direct_test_flip_release(struct completion *done)
{
	struct iboot_direct_test_flip *flip =
		container_of(done, struct iboot_direct_test_flip, done);
	struct iboot_direct_test_state *st = flip->st;

	st->flip_events_sent++;
	iboot_direct_test_record(st, IBOOT_EV_FLIP_EVENT, 0,
				 st->flip_events_sent);
}

static struct drm_pending_vblank_event *
iboot_direct_test_alloc_event(struct kunit *test,
			      struct iboot_direct_test_flip *flip,
			      struct iboot_direct_test_state *st)
{
	struct drm_pending_vblank_event *e;

	init_completion(&flip->done);
	flip->st = st;
	e = kzalloc_obj(*e);
	KUNIT_ASSERT_NOT_NULL(test, e);
	e->base.completion = &flip->done;
	e->base.completion_release = iboot_direct_test_flip_release;
	return e;
}

static void
iboot_direct_test_commit_with_event(struct kunit *test, struct dcp_iboot *ib,
				    struct iboot_direct_test_state *st,
				    struct drm_framebuffer *old_fb,
				    struct drm_framebuffer *new_fb,
				    const struct drm_rect *src_px,
				    const struct drm_mode_rect *damage_clip,
				    struct iboot_direct_test_flip *flip)
{
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *crtc_state;
	struct drm_plane_state *new_state;
	struct drm_property_blob *blob = NULL;
	struct drm_rect dst = DRM_RECT_INIT(0, 0, drm_rect_width(src_px),
					    drm_rect_height(src_px));
	u32 src_x = (u32)src_px->x1 << 16;
	u32 src_y = (u32)src_px->y1 << 16;
	u32 src_w = (u32)drm_rect_width(src_px) << 16;
	u32 src_h = (u32)drm_rect_height(src_px) << 16;

	drm_modeset_acquire_init(&acquire_ctx, 0);
	state = drm_atomic_commit_alloc(&ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &acquire_ctx;

	drm_atomic_set_fb_for_plane(ib->plane.state, old_fb);
	ib->plane.state->crtc = old_fb ? &ib->crtc : NULL;
	ib->plane.state->visible = !!old_fb;
	ib->plane.state->src_x = src_x;
	ib->plane.state->src_y = src_y;
	ib->plane.state->src_w = src_w;
	ib->plane.state->src_h = src_h;
	ib->plane.state->src = DRM_RECT_INIT(src_x, src_y, src_w, src_h);
	ib->plane.state->dst = dst;

	crtc_state = drm_atomic_get_crtc_state(state, &ib->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc_state);
	crtc_state->active = true;
	if (flip)
		crtc_state->event = iboot_direct_test_alloc_event(test, flip, st);

	new_state = drm_atomic_get_plane_state(state, &ib->plane);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, new_state);
	drm_atomic_set_fb_for_plane(new_state, new_fb);
	new_state->crtc = new_fb ? &ib->crtc : NULL;
	new_state->visible = !!new_fb;
	new_state->src_x = src_x;
	new_state->src_y = src_y;
	new_state->src_w = src_w;
	new_state->src_h = src_h;
	new_state->src = DRM_RECT_INIT(src_x, src_y, src_w, src_h);
	new_state->dst = dst;

	if (damage_clip) {
		blob = drm_property_create_blob(&ib->drm, sizeof(*damage_clip),
						damage_clip);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, blob);
		new_state->fb_damage_clips = blob;
	}

	iboot_plane_atomic_update(&ib->plane, state);
	if (flip)
		iboot_crtc_atomic_flush(&ib->crtc, state);

	drm_atomic_set_fb_for_plane(ib->plane.state, NULL);
	ib->plane.state->crtc = NULL;
	ib->plane.state->visible = false;
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);
}

static void iboot_direct_test_commit(struct kunit *test, struct dcp_iboot *ib,
				     struct drm_framebuffer *old_fb,
				     struct drm_framebuffer *new_fb,
				     const struct drm_rect *src_px,
				     const struct drm_mode_rect *damage_clip)
{
	iboot_direct_test_commit_with_event(test, ib, NULL, old_fb, new_fb,
					    src_px, damage_clip, NULL);
}

static struct iboot_test_ctx *
iboot_direct_test_setup(struct kunit *test, const char *name,
			struct iboot_direct_test_state **st_out)
{
	struct iboot_test_ctx *tctx = iboot_test_alloc_ctx(test, name);
	struct dcp_iboot *ib = tctx->ib;
	struct iboot_direct_test_state *st;
	static struct iboot_timing_mode tmodes[2];
	static struct iboot_color_mode cmode;
	size_t scan_size = 256 * 256 * 4;

	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(ib->dcp->dev,
						     DMA_BIT_MASK(64)),
			0);

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->ib = ib;
	st->next_dva = 0x10f00000000ULL;
	test->priv = st;
	*st_out = st;

	tmodes[0].valid = cpu_to_le32(1);
	tmodes[0].width = cpu_to_le32(64);
	tmodes[0].height = cpu_to_le32(64);
	tmodes[0].fps = cpu_to_le32(60 << 16);
	tmodes[1].valid = cpu_to_le32(1);
	tmodes[1].width = cpu_to_le32(128);
	tmodes[1].height = cpu_to_le32(128);
	tmodes[1].fps = cpu_to_le32(60 << 16);
	cmode.valid = cpu_to_le32(1);
	cmode.bpp = cpu_to_le32(24);

	ib->disp.phy = &iboot_direct_test_phy_ops;
	ib->disp.hpd = 1;
	ib->dcp->rtk = (struct apple_rtkit *)st;
	ib->tmodes = tmodes;
	ib->nr_tmodes = ARRAY_SIZE(tmodes);
	ib->cmodes = &cmode;
	ib->nr_cmodes = 1;
	ib->cur_mode = tmodes[0];
	ib->powered = true;
	ib->mode_set = true;
	ib->boot_w = 64;
	ib->boot_h = 64;

	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		ib->scan[i].size = scan_size;
		ib->scan_dva[i] = 0x10e00000000ULL + (dma_addr_t)i * 0x1000000ULL;
		ib->scan_wc[i] = kunit_kzalloc(test, scan_size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ib->scan_wc[i]);
	}

	KUNIT_ASSERT_EQ(test, dcp_iboot_kms_init(ib), 0);
	WRITE_ONCE(ib->ready, true);

	kunit_activate_static_stub(test, iboot_direct_map_sgt,
				   iboot_direct_stub_map_sgt);
	kunit_activate_static_stub(test, iboot_direct_unmap,
				   iboot_direct_stub_unmap);
	kunit_activate_static_stub(test, iboot_set_surface,
				   iboot_direct_stub_set_surface);
	kunit_activate_static_stub(test, iboot_set_mode_hw,
				   iboot_direct_stub_set_mode_hw);
	kunit_activate_static_stub(test, iboot_park_sleep_ns,
				   iboot_direct_stub_park_sleep);
	kunit_activate_static_stub(test, iboot_rtk_crashed,
				   iboot_direct_stub_rtk_crashed);
	kunit_activate_static_stub(test, iboot_set_power,
				   iboot_direct_stub_set_power);
	kunit_activate_static_stub(test, iboot_wait_audio_idle,
				   iboot_direct_stub_audio_idle);
	kunit_activate_static_stub(test, iboot_av_disconnect,
				   iboot_direct_stub_av_disconnect);
	return tctx;
}

static void iboot_test_direct_eligibility_matrix(struct kunit *test)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	struct drm_framebuffer fb = {};
	struct drm_gem_object obj = {};
	struct drm_rect src = DRM_RECT_INIT(0, 0, 1920, 1080);

	fb.format = drm_format_info(DRM_FORMAT_XRGB8888);
	fb.modifier = DRM_FORMAT_MOD_LINEAR;
	fb.pitches[0] = 1920 * 4;
	obj.size = ALIGN((size_t)1080 * fb.pitches[0], step);

	KUNIT_EXPECT_TRUE(test, iboot_direct_eligible(&fb, &obj, &src, 1920, 1080));

	/* ARGB8888 with padded 64B-aligned pitch is eligible too. */
	fb.format = drm_format_info(DRM_FORMAT_ARGB8888);
	src = DRM_RECT_INIT(0, 0, 1366, 768);
	fb.pitches[0] = ALIGN(1366 * 4, 64);
	obj.size = ALIGN((size_t)768 * fb.pitches[0], step);
	KUNIT_EXPECT_TRUE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));

	/* Unaligned pitch (1366 * 4 = 5464) must fall back to shadow copy. */
	fb.pitches[0] = 1366 * 4;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	fb.pitches[0] = ALIGN(1366 * 4, 64);

	/* Non-linear modifier must fall back. */
	fb.modifier = DRM_FORMAT_MOD_INVALID;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	fb.modifier = DRM_FORMAT_MOD_LINEAR;

	/* Cropped/panned source rect must fall back. */
	src = DRM_RECT_INIT(16, 0, 1366, 768);
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	src = DRM_RECT_INIT(0, 0, 1366, 768);

	/* Non-zero framebuffer offset must fall back. */
	fb.offsets[0] = 64;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	fb.offsets[0] = 0;

	/* Undersized or unaligned GEM object size must fall back. */
	obj.size = step;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	obj.size = ALIGN((size_t)768 * fb.pitches[0], step) - 64;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	obj.size = IBOOT_DIRECT_MAX_SIZE + step;
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
	obj.size = ALIGN((size_t)768 * fb.pitches[0], step);

	/* Unsupported format must fall back. */
	fb.format = drm_format_info(DRM_FORMAT_RGB565);
	KUNIT_EXPECT_FALSE(test, iboot_direct_eligible(&fb, &obj, &src, 1366, 768));
}

static void iboot_test_direct_scanout_and_dirtyfb(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-dir", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_mode_rect clip = { .x1 = 0, .y1 = 0, .x2 = 32, .y2 = 32 };
	struct drm_framebuffer *fb0, *fb1, *fb2;
	dma_addr_t fb0_dva, fb1_dva;

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb2 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);
	KUNIT_ASSERT_NOT_NULL(test, fb2);

	/* Fill source FB0 and put sentinel zeros in shadow scan_wc[0..2]. */
	memset(to_drm_gem_dma_obj(fb0->obj[0])->vaddr, 0x5a, 64 * 64 * 4);
	memset(to_drm_gem_dma_obj(fb2->obj[0])->vaddr, 0xa5, 64 * 64 * 4);
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);

	/* 1. Initial direct presentation maps once, swaps once, copies nothing. */
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	KUNIT_EXPECT_EQ(test, st->map_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 1U);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	fb0_dva = ib->active_direct->dva;
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, fb0_dva);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 2U);
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
		KUNIT_EXPECT_EQ(test, ((u8 *)ib->scan_wc[i])[0], (u8)0);

	/* 2. Same-FB dirtyfb is a zero-copy, zero-map, zero-RPC fast path. */
	iboot_direct_test_commit(test, ib, fb0, fb0, &src, &clip);
	KUNIT_EXPECT_EQ(test, st->map_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
		KUNIT_EXPECT_EQ(test, ((u8 *)ib->scan_wc[i])[0], (u8)0);

	/* 3. Flip to FB1 after one refresh retires FB0 while keeping it pinned. */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, fb0, fb1, &src, NULL);
	KUNIT_EXPECT_EQ(test, st->map_calls, 2U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 2U);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb1);
	fb1_dva = ib->active_direct->dva;
	KUNIT_EXPECT_NE(test, fb1_dva, fb0_dva);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 2U);

	/* 4. DART map failure cleanly falls back to shadow CPU copy. */
	st->map_ret = -ENOSPC;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, fb1, fb2, &src, NULL);
	st->map_ret = 0;
	KUNIT_EXPECT_EQ(test, st->map_calls, 3U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 3U);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, ((u8 *)ib->scan_wc[ib->front])[0], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, kref_read(&fb2->base.refcount), 1U);

	dcp_iboot_kms_stop(ib);
	drm_framebuffer_put(fb0);
	drm_framebuffer_put(fb1);
	drm_framebuffer_put(fb2);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 3U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
}

static void iboot_test_direct_fallback_stride_and_crop(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-fb", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 34, 32);
	struct drm_rect crop_src = DRM_RECT_INIT(16, 0, 32, 32);
	struct drm_framebuffer *fb_unaligned, *fb_crop;
	u32 *px;

	/* Unaligned pitch: 34 * 4 = 136 bytes (not 64-byte aligned). */
	fb_unaligned = iboot_direct_test_create_fb(test, ib, st, 34, 32, 34 * 4,
						   DRM_FORMAT_XRGB8888,
						   DRM_FORMAT_MOD_LINEAR);
	fb_crop = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					      DRM_FORMAT_XRGB8888,
					      DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb_unaligned);
	KUNIT_ASSERT_NOT_NULL(test, fb_crop);

	px = to_drm_gem_dma_obj(fb_unaligned->obj[0])->vaddr;
	px[0] = 0x11223344U;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);

	iboot_direct_test_commit(test, ib, NULL, fb_unaligned, &src, NULL);
	KUNIT_EXPECT_EQ(test, st->map_calls, 0U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 1U);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->last_surface_stride, ALIGN(34U * 4U, 64U));
	KUNIT_EXPECT_EQ(test, ((u32 *)ib->scan_wc[ib->front])[0], 0x11223344U);

	/* Cropped source (x1 == 16) falls back and copies starting at pixel 16. */
	px = to_drm_gem_dma_obj(fb_crop->obj[0])->vaddr;
	px[16] = 0xdeadbeefU;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);

	iboot_direct_test_commit(test, ib, fb_unaligned, fb_crop, &crop_src, NULL);
	KUNIT_EXPECT_EQ(test, st->map_calls, 0U);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 2U);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, ((u32 *)ib->scan_wc[ib->front])[0], 0xdeadbeefU);

	dcp_iboot_kms_stop(ib);
	drm_framebuffer_put(fb_unaligned);
	drm_framebuffer_put(fb_crop);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
}

static void iboot_test_direct_retire_lifetime_and_reap(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-life", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *fb0, *fb1;
	struct dcp_iboot_direct_slot *slot0;
	dma_addr_t fb0_dva;
	size_t fb0_size;
	unsigned int nr_put;

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);

	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	slot0 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot0);
	fb0_dva = slot0->dva;
	fb0_size = slot0->mapped_size;

	/* Flip to FB1 so FB0 is retired, then drop userspace's ref on FB0. */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, fb0, fb1, &src, NULL);
	drm_framebuffer_put(fb0);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 1U);

	/* Before grace expires, FB0 must remain pinned and mapped in DART. */
	mutex_lock(&ib->lock);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 0U);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_EXPECT_PTR_EQ(test, slot0->fb, fb0);

	/* After grace expires, reap unmaps FB0 and drops final ref outside lock. */
	mutex_lock(&ib->lock);
	slot0->retired = ktime_sub_ns(ktime_get(), 200 * NSEC_PER_MSEC);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 1U);
	KUNIT_EXPECT_NULL(test, slot0->fb);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->last_unmap_dva, fb0_dva);
	KUNIT_EXPECT_EQ(test, st->last_unmap_size, fb0_size);
	iboot_direct_put_fbs(put_fbs, nr_put);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);

	dcp_iboot_kms_stop(ib);
	drm_framebuffer_put(fb1);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
}

static void iboot_test_direct_park_modeset_and_reset(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-park", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_framebuffer *fb0;
	dma_addr_t fb0_dva;

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);

	/* 1. Modeset to a larger mode must park + latch-wait BEFORE SET_MODE. */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	fb0_dva = ib->active_direct->dva;

	st->nr_events = 0;
	mutex_lock(&ib->lock);
	KUNIT_EXPECT_EQ(test,
			iboot_set_mode_locked(ib, &ib->tmodes[1], &ib->cmodes[0],
					      false),
			0);
	mutex_unlock(&ib->lock);

	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_ASSERT_EQ(test, st->nr_events, 4U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_GT(test, st->events[1].val, (u64)0);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_SET_MODE);
	KUNIT_EXPECT_EQ(test, st->events[2].val, 128ULL);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[3].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[3].val, 128ULL);

	/* 2. dcp_iboot_reset_mode() parks before SET_MODE then restores static FB. */
	ib->cur_mode = ib->tmodes[0];
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);

	st->nr_events = 0;
	dcp_iboot_reset_mode(ib);

	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	KUNIT_ASSERT_EQ(test, st->nr_events, 5U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_SET_MODE);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[3].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[4].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[4].dva, fb0_dva);

	dcp_iboot_kms_stop(ib);
	drm_framebuffer_put(fb0);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);
}

static void iboot_test_direct_park_disable_s2r_detach(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-pm", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct apple_dcp *dcp = &tctx->dcp;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *crtc_state;
	struct drm_framebuffer *fb0, *fb1, *fb2, *fb3;

	dcp->iboot = ib;
	ib->coproc = (__force void __iomem *)st;
	INIT_DELAYED_WORK(&ib->av_work, iboot_hdmi_stub_av_work);

	kunit_activate_static_stub(test, dcp_iboot_s2r_suspend_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_resume_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_audio_idle,
				   iboot_direct_stub_audio_idle);
	kunit_activate_static_stub(test, dcp_iboot_s2r_dptx_disconnect,
				   iboot_direct_stub_dptx_disconnect);
	kunit_activate_static_stub(test, dcp_iboot_s2r_set_power,
				   iboot_direct_stub_set_power);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_quiesce,
				   iboot_direct_stub_rtkit_quiesce);
	kunit_activate_static_stub(test, dcp_iboot_s2r_darts_dark,
				   iboot_direct_stub_darts_dark);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_stop,
				   iboot_direct_stub_rtkit_stop);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_return,
				   iboot_direct_stub_rtkit_return);

	/* 1. CRTC disable (DPMS / s2idle): park -> sleep -> power off -> unmap -> put. */
	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	drm_framebuffer_put(fb0);

	drm_modeset_acquire_init(&acquire_ctx, 0);
	state = drm_atomic_commit_alloc(&ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &acquire_ctx;
	crtc_state = drm_atomic_get_crtc_state(state, &ib->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc_state);
	crtc_state->active = false;

	st->nr_events = 0;
	iboot_crtc_atomic_disable(&ib->crtc, state);
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);

	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
	KUNIT_ASSERT_EQ(test, st->nr_events, 5U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_SET_POWER_OFF);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_UNMAP);
	KUNIT_EXPECT_EQ(test, st->events[4].kind, IBOOT_EV_FB_DESTROY);

	/* 2. S2R suspend parks, powers off, then unmaps and drops direct FB. */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb1);
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb1, &src, NULL);
	drm_framebuffer_put(fb1);

	st->nr_events = 0;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, ib->s2r_stopped);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
	KUNIT_ASSERT_EQ(test, st->nr_events, 5U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_SET_POWER_OFF);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_UNMAP);
	KUNIT_EXPECT_EQ(test, st->events[4].kind, IBOOT_EV_FB_DESTROY);

	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	cancel_delayed_work_sync(&ib->hpd_work);

	/* 3. Detach / kms_stop cancels pending direct swap, parks, and frees all. */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	WRITE_ONCE(ib->ready, true);
	fb2 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb3 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb2);
	KUNIT_ASSERT_NOT_NULL(test, fb3);
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb2, &src, NULL);
	/* Immediately commit fb3 within one refresh so it queues in pending_direct. */
	iboot_direct_test_commit(test, ib, fb2, fb3, &src, NULL);
	KUNIT_EXPECT_NOT_NULL(test, ib->pending_direct);
	drm_framebuffer_put(fb2);
	drm_framebuffer_put(fb3);

	st->nr_events = 0;
	dcp_iboot_kms_stop(ib);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ib->ready));
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_NULL(test, ib->pending_direct);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 4U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_UNMAP);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_UNMAP);
}

static void iboot_test_direct_flip_event_pacing(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-flip", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_rect fallback_src = DRM_RECT_INIT(0, 0, 34, 32);
	struct drm_display_mode mode = {
		.crtc_clock = 600,
		.crtc_htotal = 100,
		.crtc_vtotal = 100,
	};
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *crtc_state;
	struct drm_framebuffer *fb0, *fb1, *fb_copy;
	struct iboot_direct_test_flip flip;
	s64 period = iboot_period_ns(ib);
	dma_addr_t fb1_dva;

	kunit_activate_static_stub(test, iboot_arm_swap_timer,
				   iboot_direct_stub_arm_swap_timer);
	kunit_activate_static_stub(test, iboot_arm_flip_timer,
				   iboot_direct_stub_arm_flip_timer);

	ib->crtc.mode = mode;
	drm_calc_timestamping_constants(&ib->crtc, &mode);
	drm_crtc_vblank_on(&ib->crtc);

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb_copy = iboot_direct_test_create_fb(test, ib, st, 34, 32, 34 * 4,
					      DRM_FORMAT_XRGB8888,
					      DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);
	KUNIT_ASSERT_NOT_NULL(test, fb_copy);

	/* 1. Immediate direct commit holds event until SET_SURFACE + 1 refresh. */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, NULL, fb0, &src, NULL,
					    &flip);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->flip_timer_arms, 1U);
	KUNIT_EXPECT_GE(test, ktime_to_ns(st->last_flip_deadline),
			ktime_to_ns(ktime_add_ns(ib->last_swap, period)));
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	/* An unsynchronized synthetic vblank must not release the event early. */
	drm_crtc_handle_vblank(&ib->crtc);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 3U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_ARM_FLIP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);

	/*
	 * 2. Direct commit during swap wait: event stays held across both the
	 * swap wait (until swap_work sends SET_SURFACE) and one refresh after.
	 */
	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb0, fb1, &src, NULL,
					    &flip);
	KUNIT_ASSERT_NOT_NULL(test, ib->pending_direct);
	fb1_dva = ib->pending_direct->dva;
	KUNIT_EXPECT_TRUE(test, ib->flip_pending_swap);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 1U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_ARM_SWAP_TIMER);

	drm_crtc_handle_vblank(&ib->crtc);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	iboot_swap_work(&ib->swap_work);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb1);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));
	KUNIT_EXPECT_GE(test, ktime_to_ns(st->last_flip_deadline),
			ktime_to_ns(ktime_add_ns(ib->last_swap, period)));

	drm_crtc_handle_vblank(&ib->crtc);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 4U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_ARM_SWAP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[1].dva, fb1_dva);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_ARM_FLIP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_FLIP_EVENT);

	/*
	 * 3. First copied frame after a direct frame during swap wait also
	 * holds the event until SET_SURFACE(scan_dva) + one refresh.
	 */
	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb1, fb_copy,
					    &fallback_src, NULL, &flip);
	KUNIT_EXPECT_GE(test, ib->pending, 0);
	KUNIT_EXPECT_TRUE(test, ib->flip_pending_swap);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 1U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_ARM_SWAP_TIMER);

	drm_crtc_handle_vblank(&ib->crtc);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	iboot_swap_work(&ib->swap_work);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));
	KUNIT_EXPECT_GE(test, ktime_to_ns(st->last_flip_deadline),
			ktime_to_ns(ktime_add_ns(ib->last_swap, period)));

	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 4U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_ARM_SWAP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[1].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_ARM_FLIP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_FLIP_EVENT);

	/*
	 * 4. Immediate first copied frame after a direct frame holds the event
	 * for one refresh after SET_SURFACE(scan_dva).
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, fb_copy, fb0, &src,
					    NULL, &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_ASSERT_TRUE(test, completion_done(&flip.done));

	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb0, fb_copy,
					    &fallback_src, NULL, &flip);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_ASSERT_EQ(test, st->nr_events, 3U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_ARM_FLIP_TIMER);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);

	/*
	 * 5. Held event during swap wait completes cleanly AFTER park + latch
	 * on CRTC disable and on KMS stop so commits never hang.
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, fb_copy, fb0, &src,
					    NULL, &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_ASSERT_TRUE(test, completion_done(&flip.done));

	iboot_direct_test_commit_with_event(test, ib, st, fb0, fb1, &src, NULL,
					    &flip);
	KUNIT_ASSERT_NOT_NULL(test, ib->pending_direct);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	drm_modeset_acquire_init(&acquire_ctx, 0);
	state = drm_atomic_commit_alloc(&ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &acquire_ctx;
	crtc_state = drm_atomic_get_crtc_state(state, &ib->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc_state);
	crtc_state->active = false;

	st->nr_events = 0;
	iboot_crtc_atomic_disable(&ib->crtc, state);
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);

	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_EXPECT_NULL(test, ib->flip_event);
	KUNIT_ASSERT_GE(test, st->nr_events, 4U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_SET_POWER_OFF);

	/* Re-enable and verify dcp_iboot_kms_stop() also completes after park. */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	ib->crtc.mode = mode;
	drm_calc_timestamping_constants(&ib->crtc, &mode);
	drm_crtc_vblank_on(&ib->crtc);

	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, NULL, fb0, &src, NULL,
					    &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_ASSERT_TRUE(test, completion_done(&flip.done));

	iboot_direct_test_commit_with_event(test, ib, st, fb0, fb1, &src, NULL,
					    &flip);
	KUNIT_ASSERT_NOT_NULL(test, ib->pending_direct);
	KUNIT_EXPECT_FALSE(test, completion_done(&flip.done));

	st->nr_events = 0;
	dcp_iboot_kms_stop(ib);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_EXPECT_NULL(test, ib->flip_event);
	KUNIT_ASSERT_GE(test, st->nr_events, 4U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);
	KUNIT_EXPECT_EQ(test, st->events[3].kind, IBOOT_EV_UNMAP);

	drm_crtc_vblank_off(&ib->crtc);
	drm_framebuffer_put(fb0);
	drm_framebuffer_put(fb1);
	drm_framebuffer_put(fb_copy);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 3U);
}

static void iboot_test_direct_park_failure_and_clear(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-pin", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_rect fallback_src = DRM_RECT_INIT(0, 0, 34, 32);
	struct drm_framebuffer *put_fbs[DCP_IBOOT_DIRECT_SLOTS];
	struct drm_framebuffer *fb_copy, *fb0, *fb1;
	struct dcp_iboot_direct_slot *slot0, *slot1;
	unsigned int nr_put;
	u32 *px;

	fb_copy = iboot_direct_test_create_fb(test, ib, st, 34, 32, 34 * 4,
					      DRM_FORMAT_XRGB8888,
					      DRM_FORMAT_MOD_LINEAR);
	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb_copy);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);

	/*
	 * 1a. Fallback copy marks scan_dirty[]; parking for a modeset clears
	 * the chosen parking buffer to black before parking SET_SURFACE runs.
	 */
	px = to_drm_gem_dma_obj(fb_copy->obj[0])->vaddr;
	px[0] = 0x55667788U;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb_copy, &fallback_src, NULL);
	KUNIT_EXPECT_TRUE(test, ib->scan_dirty[ib->front]);
	KUNIT_EXPECT_EQ(test, ((u32 *)ib->scan_wc[ib->front])[0], 0x55667788U);

	/* Dirty all three static scanout buffers to force synchronous clear. */
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		memset(ib->scan_wc[i], 0x77, ib->scan[i].size);
		ib->scan_dirty[i] = true;
		ib->retired[i] = ktime_sub_ns(ktime_get(),
					      (100 - (s64)i * 10) * NSEC_PER_MSEC);
	}

	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, fb_copy, fb0, &src, NULL);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);

	st->saw_dirty_park_buf = false;
	mutex_lock(&ib->lock);
	KUNIT_EXPECT_EQ(test,
			iboot_set_mode_locked(ib, &ib->tmodes[1], &ib->cmodes[0],
					      false),
			0);
	mutex_unlock(&ib->lock);

	KUNIT_EXPECT_FALSE(test, st->saw_dirty_park_buf);
	KUNIT_EXPECT_FALSE(test, ib->scan_dirty[ib->front]);
	KUNIT_EXPECT_NULL(test,
			  memchr_inv(ib->scan_wc[ib->front], 0,
				     ib->scan[ib->front].size));

	/*
	 * 1b. Background reap clears retired dirty static buffers once direct
	 * scanout has taken over for at least one refresh.
	 */
	ib->cur_mode = ib->tmodes[0];
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		memset(ib->scan_wc[i], 0xaa, ib->scan[i].size);
		ib->scan_dirty[i] = true;
	}
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	/* Not cleared immediately while the pipe may still read scan[front]. */
	KUNIT_EXPECT_TRUE(test, ib->scan_dirty[ib->front]);

	cancel_delayed_work_sync(&ib->direct_reap_work);
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++)
		ib->retired[i] = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_reap_work(&ib->direct_reap_work.work);
	for (unsigned int i = 0; i < DCP_IBOOT_SCANOUT_BUFS; i++) {
		KUNIT_EXPECT_FALSE(test, ib->scan_dirty[i]);
		KUNIT_EXPECT_NULL(test,
				  memchr_inv(ib->scan_wc[i], 0,
					     ib->scan[i].size));
	}

	/*
	 * 2. Failed parking SET_SURFACE (-EIO) while powered pins the active
	 * direct slot so reap cannot unmap it until power-off.
	 */
	slot0 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot0);
	drm_framebuffer_put(fb0);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 1U);

	st->set_surface_ret = -EIO;
	st->unmap_calls = 0;
	mutex_lock(&ib->lock);
	iboot_park_scanout_locked(ib, true);
	st->set_surface_ret = 0;
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_TRUE(test, slot0->pinned);
	KUNIT_EXPECT_PTR_EQ(test, slot0->fb, fb0);

	slot0->last_used = ktime_sub_ns(ktime_get(), 5000LL * NSEC_PER_MSEC);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 0U);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 0U);

	/*
	 * Clearing ib->powered alone (e.g. unplug where SET_POWER(0) was
	 * skipped or failed) must NOT unmap a pinned slot.
	 */
	mutex_lock(&ib->lock);
	ib->powered = false;
	ib->pipe_off_pending = true;
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 0U);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_EXPECT_PTR_EQ(test, slot0->fb, fb0);

	/* Once SET_POWER(0) actually succeeds, the pinned slot is unmapped. */
	mutex_lock(&ib->lock);
	dcp_iboot_direct_power_off_locked(ib);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 1U);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 1U);
	KUNIT_EXPECT_NULL(test, slot0->fb);
	iboot_direct_put_fbs(put_fbs, nr_put);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);

	/*
	 * 3. Crashed firmware while powered also pins the active direct slot
	 * across non-forced reap until power-off or teardown (kms_stop).
	 */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb1, &src, NULL);
	slot1 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot1);
	drm_framebuffer_put(fb1);

	st->rtk_crashed = true;
	st->set_surface_calls = 0;
	mutex_lock(&ib->lock);
	iboot_park_scanout_locked(ib, true);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 0U);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_TRUE(test, slot1->pinned);
	KUNIT_EXPECT_PTR_EQ(test, slot1->fb, fb1);

	slot1->last_used = ktime_sub_ns(ktime_get(), 5000LL * NSEC_PER_MSEC);
	nr_put = iboot_direct_reap_locked(ib, false, put_fbs);
	mutex_unlock(&ib->lock);
	KUNIT_EXPECT_EQ(test, nr_put, 0U);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);

	dcp_iboot_kms_stop(ib);
	KUNIT_EXPECT_NULL(test, slot1->fb);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);

	drm_framebuffer_put(fb_copy);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 3U);
}

static void iboot_direct_activate_hpd_and_s2r_stubs(struct kunit *test)
{
	kunit_activate_static_stub(test, iboot_dptx_disconnect,
				   iboot_direct_stub_dptx_disconnect);
	kunit_activate_static_stub(test, iboot_dptx_connect,
				   iboot_direct_stub_dptx_connect);
	kunit_activate_static_stub(test, iboot_dptx_set_hpd,
				   iboot_direct_stub_dptx_set_hpd);
	kunit_activate_static_stub(test, iboot_poll_sink,
				   iboot_direct_stub_poll_sink);
	kunit_activate_static_stub(test, iboot_get_modes,
				   iboot_direct_stub_get_modes);
	kunit_activate_static_stub(test, iboot_update_edid,
				   iboot_direct_stub_update_edid);
	kunit_activate_static_stub(test, iboot_cec_poll_edid,
				   iboot_direct_stub_cec_poll_edid);
	kunit_activate_static_stub(test, iboot_hdcp_link_changed,
				   iboot_direct_stub_hdcp_link_changed);
	kunit_activate_static_stub(test, dcp_iboot_s2r_suspend_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_resume_via_firmware,
				   iboot_hdmi_stub_via_fw);
	kunit_activate_static_stub(test, dcp_iboot_s2r_audio_idle,
				   iboot_direct_stub_audio_idle);
	kunit_activate_static_stub(test, dcp_iboot_s2r_dptx_disconnect,
				   iboot_direct_stub_dptx_disconnect);
	kunit_activate_static_stub(test, dcp_iboot_s2r_set_power,
				   iboot_direct_stub_set_power);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_quiesce,
				   iboot_direct_stub_rtkit_quiesce);
	kunit_activate_static_stub(test, dcp_iboot_s2r_darts_dark,
				   iboot_direct_stub_darts_dark);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_stop,
				   iboot_direct_stub_rtkit_stop);
	kunit_activate_static_stub(test, dcp_iboot_s2r_rtkit_return,
				   iboot_direct_stub_rtkit_return);
}

static void iboot_direct_test_disable_crtc(struct kunit *test,
					   struct dcp_iboot *ib)
{
	struct drm_modeset_acquire_ctx acquire_ctx;
	struct drm_atomic_commit *state;
	struct drm_crtc_state *crtc_state;

	drm_modeset_acquire_init(&acquire_ctx, 0);
	state = drm_atomic_commit_alloc(&ib->drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &acquire_ctx;
	crtc_state = drm_atomic_get_crtc_state(state, &ib->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc_state);
	crtc_state->active = false;

	iboot_crtc_atomic_disable(&ib->crtc, state);
	drm_atomic_commit_put(state);
	drm_modeset_drop_locks(&acquire_ctx);
	drm_modeset_acquire_fini(&acquire_ctx);
}

static void iboot_test_direct_unplug_audio_busy_and_s2r_pin(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-aud", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct apple_dcp *dcp = &tctx->dcp;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_framebuffer *fb0, *fb1, *fb2;
	struct dcp_iboot_direct_slot *slot0, *slot1, *slot2;

	dcp->iboot = ib;
	ib->coproc = (__force void __iomem *)st;
	ib->disp.usbc = true;
	ib->disp.phy = &iboot_direct_hpd_phy_ops;
	INIT_DELAYED_WORK(&ib->av_work, iboot_hdmi_stub_av_work);
	iboot_direct_activate_hpd_and_s2r_stubs(test);

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb2 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);
	KUNIT_ASSERT_NOT_NULL(test, fb2);

	/*
	 * 1a. Unplug with audio busy: parking SET_SURFACE runs BEFORE disp->hpd
	 * clears, and SET_POWER(0) is skipped so pipe_off_pending stays set
	 * and out: does not eagerly unmap.
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	slot0 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot0);
	drm_framebuffer_put(fb0);

	st->hpd_level = 0;
	st->audio_idle_ret = -EBUSY;
	st->nr_events = 0;
	st->set_surface_calls = 0;
	st->unmap_calls = 0;
	st->power_offs = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->scan_dva[ib->front]);
	KUNIT_EXPECT_EQ(test, st->power_offs, 0U);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_TRUE(test, ib->pipe_off_pending);
	KUNIT_EXPECT_FALSE(test, slot0->pinned);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_ASSERT_GE(test, st->nr_events, 2U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);

	/*
	 * 1b. Unplug with audio busy AND failed parking SET_SURFACE (-EIO):
	 * slot becomes pinned and MUST NOT be unmapped by detect() or
	 * background reap while SET_POWER(0) has not succeeded.
	 */
	ib->powered = true;
	ib->pipe_off_pending = false;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb1, &src, NULL);
	slot1 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot1);
	drm_framebuffer_put(fb1);

	st->hpd_level = 0;
	st->audio_idle_ret = -EBUSY;
	st->set_surface_ret = -EIO;
	st->set_surface_calls = 0;
	st->unmap_calls = 0;
	st->power_offs = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	st->set_surface_ret = 0;
	KUNIT_EXPECT_EQ(test, st->set_surface_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->power_offs, 0U);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_TRUE(test, ib->pipe_off_pending);
	KUNIT_EXPECT_TRUE(test, slot1->pinned);
	KUNIT_EXPECT_PTR_EQ(test, slot1->fb, fb1);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);

	slot1->last_used = ktime_sub_ns(ktime_get(), 5000LL * NSEC_PER_MSEC);
	iboot_direct_reap_work(&ib->direct_reap_work.work);
	KUNIT_EXPECT_TRUE(test, slot1->pinned);
	KUNIT_EXPECT_PTR_EQ(test, slot1->fb, fb1);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);

	/* Once audio drains and CRTC disable sends SET_POWER(0), unmap runs. */
	st->audio_idle_ret = 0;
	st->nr_events = 0;
	iboot_direct_test_disable_crtc(test, ib);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_FALSE(test, ib->pipe_off_pending);
	KUNIT_EXPECT_EQ(test, st->power_offs, 1U);
	KUNIT_EXPECT_NULL(test, slot1->fb);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
	KUNIT_ASSERT_GE(test, st->nr_events, 2U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_POWER_OFF);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_UNMAP);

	/*
	 * 2. S2R suspend with failed park (-EIO) and failed SET_POWER(0) (-EIO)
	 * must NOT unmap the pinned slot before power-off succeeds.
	 */
	ib->powered = true;
	ib->mode_set = true;
	ib->disp.hpd = 1;
	ib->s2r_stopped = false;
	WRITE_ONCE(ib->ready, true);
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb2, &src, NULL);
	slot2 = ib->active_direct;
	KUNIT_ASSERT_NOT_NULL(test, slot2);
	drm_framebuffer_put(fb2);

	st->set_surface_ret = -EIO;
	st->set_power_off_ret = -EIO;
	st->unmap_calls = 0;
	st->power_offs = 0;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	st->set_surface_ret = 0;
	st->set_power_off_ret = 0;
	KUNIT_EXPECT_TRUE(test, ib->powered);
	KUNIT_EXPECT_TRUE(test, slot2->pinned);
	KUNIT_EXPECT_PTR_EQ(test, slot2->fb, fb2);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 0U);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);

	/* Resume and retry S2R with working SET_POWER(0): unmaps after power-off. */
	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	cancel_delayed_work_sync(&ib->hpd_work);
	st->nr_events = 0;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_NULL(test, slot2->fb);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 1U);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 3U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
	KUNIT_ASSERT_EQ(test, st->nr_events, 3U);
	KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_POWER_OFF);
	KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_UNMAP);
	KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FB_DESTROY);

	dcp_iboot_kms_stop(ib);
}

static void iboot_test_direct_restore_hpd_drop_and_s2r(struct kunit *test)
{
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-rst", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct apple_dcp *dcp = &tctx->dcp;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_framebuffer *fb0, *fb1;

	dcp->iboot = ib;
	ib->coproc = (__force void __iomem *)st;
	ib->disp.usbc = true;
	ib->disp.phy = &iboot_direct_hpd_phy_ops;
	ib->enabled = true;
	INIT_DELAYED_WORK(&ib->av_work, iboot_hdmi_stub_av_work);
	iboot_direct_activate_hpd_and_s2r_stubs(test);

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	fb1 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);
	KUNIT_ASSERT_NOT_NULL(test, fb1);

	/* 1. Short HPD drop unmaps DART slot, retains FB, and fast reconnect restores it. */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit(test, ib, NULL, fb0, &src, NULL);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	KUNIT_EXPECT_EQ(test, st->map_calls, 1U);

	st->hpd_level = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_FALSE(test, ib->powered);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ib->restore_direct_fb, fb0);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 2U);

	st->hpd_level = 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_EXPECT_TRUE(test, ib->powered);
	KUNIT_EXPECT_TRUE(test, ib->mode_set);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	KUNIT_EXPECT_NULL(test, ib->restore_direct_fb);
	KUNIT_EXPECT_EQ(test, st->map_calls, 2U);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->active_direct->dva);
	KUNIT_EXPECT_EQ(test, kref_read(&fb0->base.refcount), 2U);

	/* 2. S2R suspend -> resume restores the direct FB on reconnect. */
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), 0);
	KUNIT_EXPECT_TRUE(test, ib->s2r_stopped);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_EQ(test, st->unmap_calls, 2U);
	KUNIT_EXPECT_PTR_EQ(test, ib->restore_direct_fb, fb0);

	KUNIT_EXPECT_EQ(test, dcp_iboot_resume(dcp), 0);
	cancel_delayed_work_sync(&ib->hpd_work);
	st->hpd_level = 1;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_connected);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	KUNIT_EXPECT_NULL(test, ib->restore_direct_fb);
	KUNIT_EXPECT_EQ(test, st->map_calls, 3U);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->active_direct->dva);

	/* 3. Aborted S2R (audio busy) restores the parked direct FB immediately. */
	st->audio_idle_ret = -EBUSY;
	KUNIT_EXPECT_EQ(test, dcp_iboot_suspend(dcp), -EBUSY);
	st->audio_idle_ret = 0;
	cancel_delayed_work_sync(&ib->hpd_work);
	KUNIT_ASSERT_NOT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_PTR_EQ(test, ib->active_direct->fb, fb0);
	KUNIT_EXPECT_NULL(test, ib->restore_direct_fb);
	KUNIT_EXPECT_EQ(test, st->last_surface_dva, ib->active_direct->dva);

	/*
	 * 4. New direct frame while disconnected replaces restore_direct_fb,
	 * and CRTC disable drops the remaining ref cleanly outside ib->lock.
	 */
	st->hpd_level = 0;
	KUNIT_EXPECT_EQ(test, iboot_connector_detect(&ib->connector, false),
			connector_status_disconnected);
	KUNIT_EXPECT_PTR_EQ(test, ib->restore_direct_fb, fb0);
	drm_framebuffer_put(fb0);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 0U);

	iboot_direct_test_commit(test, ib, fb0, fb1, &src, NULL);
	KUNIT_EXPECT_PTR_EQ(test, ib->restore_direct_fb, fb1);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);

	drm_framebuffer_put(fb1);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 1U);
	iboot_direct_test_disable_crtc(test, ib);
	KUNIT_EXPECT_NULL(test, ib->restore_direct_fb);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 2U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);

	dcp_iboot_kms_stop(ib);
}

static void iboot_test_direct_plane_disable_and_copy_map_fail(struct kunit *test)
{
	const size_t step = max_t(size_t, PAGE_SIZE, SZ_16K);
	struct iboot_direct_test_state *st;
	struct iboot_test_ctx *tctx = iboot_direct_test_setup(test, "iboot-off", &st);
	struct dcp_iboot *ib = tctx->ib;
	struct drm_rect src = DRM_RECT_INIT(0, 0, 64, 64);
	struct drm_rect fallback_src = DRM_RECT_INIT(0, 0, 34, 32);
	struct drm_display_mode mode = {
		.crtc_clock = 600,
		.crtc_htotal = 100,
		.crtc_vtotal = 100,
	};
	struct iboot_direct_test_fb *tfb_no_obj, *tfb_bad_vmap;
	struct drm_gem_object *bad_gem;
	struct drm_framebuffer *fb0;
	struct iboot_direct_test_flip flip;

	kunit_activate_static_stub(test, iboot_arm_swap_timer,
				   iboot_direct_stub_arm_swap_timer);
	kunit_activate_static_stub(test, iboot_arm_flip_timer,
				   iboot_direct_stub_arm_flip_timer);

	ib->crtc.mode = mode;
	drm_calc_timestamping_constants(&ib->crtc, &mode);
	drm_crtc_vblank_on(&ib->crtc);

	fb0 = iboot_direct_test_create_fb(test, ib, st, 64, 64, 64 * 4,
					  DRM_FORMAT_XRGB8888,
					  DRM_FORMAT_MOD_LINEAR);
	KUNIT_ASSERT_NOT_NULL(test, fb0);

	/* Ineligible FB with NULL GEM object to exercise !obj fallback error. */
	tfb_no_obj = kzalloc_obj(*tfb_no_obj);
	KUNIT_ASSERT_NOT_NULL(test, tfb_no_obj);
	tfb_no_obj->st = st;
	tfb_no_obj->base.dev = &ib->drm;
	tfb_no_obj->base.format = drm_format_info(DRM_FORMAT_XRGB8888);
	tfb_no_obj->base.width = 34;
	tfb_no_obj->base.height = 32;
	tfb_no_obj->base.pitches[0] = 34 * 4;
	tfb_no_obj->base.modifier = DRM_FORMAT_MOD_LINEAR;
	KUNIT_ASSERT_EQ(test,
			drm_framebuffer_init(&ib->drm, &tfb_no_obj->base,
					     &iboot_direct_test_fb_funcs),
			0);

	/* Ineligible FB whose GEM vmap fails with -ENOMEM. */
	bad_gem = kzalloc_obj(*bad_gem);
	KUNIT_ASSERT_NOT_NULL(test, bad_gem);
	bad_gem->funcs = &iboot_direct_test_bad_vmap_gem_funcs;
	drm_gem_private_object_init(&ib->drm, bad_gem, ALIGN(32 * 34 * 4, step));

	tfb_bad_vmap = kzalloc_obj(*tfb_bad_vmap);
	KUNIT_ASSERT_NOT_NULL(test, tfb_bad_vmap);
	tfb_bad_vmap->st = st;
	tfb_bad_vmap->base.dev = &ib->drm;
	tfb_bad_vmap->base.format = drm_format_info(DRM_FORMAT_XRGB8888);
	tfb_bad_vmap->base.width = 34;
	tfb_bad_vmap->base.height = 32;
	tfb_bad_vmap->base.pitches[0] = 34 * 4;
	tfb_bad_vmap->base.modifier = DRM_FORMAT_MOD_LINEAR;
	tfb_bad_vmap->base.obj[0] = bad_gem;
	KUNIT_ASSERT_EQ(test,
			drm_framebuffer_init(&ib->drm, &tfb_bad_vmap->base,
					     &iboot_direct_test_fb_funcs),
			0);

	/*
	 * 1. Plane disabled (!fb / !visible) while CRTC stays active must park
	 * active_direct and wait for latch BEFORE the page-flip event goes out.
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, NULL, fb0, &src, NULL,
					    &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_EXPECT_NOT_NULL(test, ib->active_direct);

	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb0, NULL, &src, NULL,
					    &flip);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_NULL(test, ib->restore_direct_fb);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&flip.done,
						    msecs_to_jiffies(500)),
			0UL);
	if (st->nr_events == 3U) {
		KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
		KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
		KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
		KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);
	} else {
		KUNIT_EXPECT_EQ(test, st->nr_events, 3U);
	}

	/*
	 * 2. Copy-path fallback with NULL GEM object must park active_direct
	 * and wait for latch BEFORE the page-flip event goes out.
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, NULL, fb0, &src, NULL,
					    &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_EXPECT_NOT_NULL(test, ib->active_direct);

	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb0, &tfb_no_obj->base,
					    &fallback_src, NULL, &flip);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&flip.done,
						    msecs_to_jiffies(500)),
			0UL);
	if (st->nr_events == 3U) {
		KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
		KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
		KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
		KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);
	} else {
		KUNIT_EXPECT_EQ(test, st->nr_events, 3U);
	}

	/*
	 * 3. Copy-path fallback where drm_gem_vmap() fails (-ENOMEM) must park
	 * active_direct and wait for latch BEFORE the page-flip event goes out.
	 */
	ib->last_swap = ktime_sub_ns(ktime_get(), 100 * NSEC_PER_MSEC);
	iboot_direct_test_commit_with_event(test, ib, st, NULL, fb0, &src, NULL,
					    &flip);
	iboot_flip_timer(&ib->flip_timer);
	KUNIT_EXPECT_TRUE(test, completion_done(&flip.done));
	KUNIT_EXPECT_NOT_NULL(test, ib->active_direct);

	st->nr_events = 0;
	iboot_direct_test_commit_with_event(test, ib, st, fb0, &tfb_bad_vmap->base,
					    &fallback_src, NULL, &flip);
	KUNIT_EXPECT_NULL(test, ib->active_direct);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&flip.done,
						    msecs_to_jiffies(500)),
			0UL);
	if (st->nr_events == 3U) {
		KUNIT_EXPECT_EQ(test, st->events[0].kind, IBOOT_EV_SET_SURFACE);
		KUNIT_EXPECT_EQ(test, st->events[0].dva, ib->scan_dva[ib->front]);
		KUNIT_EXPECT_EQ(test, st->events[1].kind, IBOOT_EV_PARK_SLEEP);
		KUNIT_EXPECT_EQ(test, st->events[2].kind, IBOOT_EV_FLIP_EVENT);
	} else {
		KUNIT_EXPECT_EQ(test, st->nr_events, 3U);
	}

	dcp_iboot_kms_stop(ib);
	drm_crtc_vblank_off(&ib->crtc);
	drm_framebuffer_put(fb0);
	drm_framebuffer_put(&tfb_no_obj->base);
	drm_framebuffer_put(&tfb_bad_vmap->base);
	KUNIT_EXPECT_EQ(test, st->fb_destroys, 3U);
	KUNIT_EXPECT_FALSE(test, st->fb_destroy_saw_lock);
}

static struct kunit_case iboot_drm_test_cases[] = {
	KUNIT_CASE(iboot_test_bounded_probe),
	KUNIT_CASE(iboot_test_edid_caps),
	KUNIT_CASE(iboot_test_dsc_profiles),
	KUNIT_CASE(iboot_test_dsc_budget),
	KUNIT_CASE(iboot_test_dsc_mode),
	KUNIT_CASE(iboot_test_hdr_atomic),
	KUNIT_CASE(iboot_test_hdr_request),
	KUNIT_CASE(iboot_test_hdr_transport),
	KUNIT_CASE(iboot_test_hdr_link),
	KUNIT_CASE(iboot_test_hdr_pixels),
	KUNIT_CASE(iboot_test_hdr_crop),
	KUNIT_CASE(iboot_test_hdr_transition),
	KUNIT_CASE(iboot_test_hdr_relink),
	KUNIT_CASE(iboot_test_relink_limits),
	KUNIT_CASE(iboot_test_dp_mode_filter),
	KUNIT_CASE(iboot_test_hbr3_budget),
	KUNIT_CASE(iboot_test_dp_budget),
	KUNIT_CASE(iboot_test_refresh_u32_overflow),
	KUNIT_CASE(iboot_test_mode_fits_overflow_and_zero),
	KUNIT_CASE(iboot_test_boot_mode),
	KUNIT_CASE(iboot_test_kms_stop_drains_relink_and_hpd),
	KUNIT_CASE(iboot_test_connector_and_crtc_locking),
#if IS_ENABLED(CONFIG_DRM_APPLE_HDCP)
	KUNIT_CASE(iboot_test_hdcp_atomic_check),
	KUNIT_CASE(iboot_test_hdcp_commit_before_hw_done),
#endif
	KUNIT_CASE(iboot_test_dp_audio_release),
	KUNIT_CASE(iboot_test_dp_audio_unplug),
	KUNIT_CASE(iboot_test_dp_hdr_edid_retry),
	KUNIT_CASE(iboot_test_connected_reprobe),
	KUNIT_CASE(iboot_test_hdmi_shared_sample),
	KUNIT_CASE(iboot_test_hdmi_crashed_owner),
	KUNIT_CASE(iboot_test_hdmi_boot_lit_noop),
	KUNIT_CASE(iboot_test_hdmi_bounce),
	KUNIT_CASE(iboot_test_hdmi_hpd_edge),
	KUNIT_CASE(iboot_test_hdmi_slow_sink_recovery),
	KUNIT_CASE(iboot_test_hdmi_sink_wait),
	KUNIT_CASE(iboot_test_hdmi_unplug_closes_audio_once),
	KUNIT_CASE(iboot_test_hdmi_partial_disconnect_s2r),
	KUNIT_CASE(iboot_test_hdmi_recovery_without_hpd_gpio),
	KUNIT_CASE(iboot_test_direct_eligibility_matrix),
	KUNIT_CASE(iboot_test_direct_scanout_and_dirtyfb),
	KUNIT_CASE(iboot_test_direct_fallback_stride_and_crop),
	KUNIT_CASE(iboot_test_direct_retire_lifetime_and_reap),
	KUNIT_CASE(iboot_test_direct_park_modeset_and_reset),
	KUNIT_CASE(iboot_test_direct_park_disable_s2r_detach),
	KUNIT_CASE(iboot_test_direct_flip_event_pacing),
	KUNIT_CASE(iboot_test_direct_park_failure_and_clear),
	KUNIT_CASE(iboot_test_direct_unplug_audio_busy_and_s2r_pin),
	KUNIT_CASE(iboot_test_direct_restore_hpd_drop_and_s2r),
	KUNIT_CASE(iboot_test_direct_plane_disable_and_copy_map_fail),
	{}
};

static struct kunit_suite iboot_drm_test_suite = {
	.name = "apple-dcp-iboot-drm",
	.test_cases = iboot_drm_test_cases,
};

kunit_test_suite(iboot_drm_test_suite);
#endif
