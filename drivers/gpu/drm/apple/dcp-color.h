/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Output colour mode selection for Apple DCP external displays.
 *
 * Maps standard DRM connector properties (HDR_OUTPUT_METADATA EOTF,
 * Colorspace, color format, Broadcast RGB, max bpc) onto the per-timing
 * ColorModes catalogue reported by DCP firmware.
 */
#ifndef __APPLE_DCP_COLOR_H__
#define __APPLE_DCP_COLOR_H__

#include <linux/errno.h>
#include <linux/hdmi.h>
#include <linux/types.h>
#include <drm/drm_connector.h>

#include "parser.h"

struct dcp_color_request {
	u8 eotf;		/* enum hdmi_eotf */
	u8 colorspace;		/* enum drm_colorspace */
	u8 color_format;	/* enum drm_connector_color_format */
	u8 broadcast_rgb;	/* enum drm_hdmi_broadcast_rgb */
	u8 max_bpc;		/* 0 (uncapped) or 8..12 */
	bool allow_hdr;
	bool allow_dsc;
	bool allow_unsafe_sdr;
	bool default_rgb;
	/*
	 * The engine cannot run a DSC-compressed link (a T6050 external engine
	 * without firmware clocks): never select a DSC-required color element.
	 */
	bool no_dsc;
};

static inline bool dcp_color_request_is_default(const struct dcp_color_request *req)
{
	return req->color_format == DRM_CONNECTOR_COLOR_FORMAT_AUTO &&
	       req->broadcast_rgb == DRM_HDMI_BROADCAST_RGB_AUTO &&
	       (!req->max_bpc || req->max_bpc >= 12);
}

static inline bool dcp_color_format_is_ycbcr422(u8 format)
{
	return format == DCP_COLOR_FORMAT_YCBCR422 ||
	       format == DCP_COLOR_FORMAT_YCBCR422_DP ||
	       format == DCP_COLOR_FORMAT_YCBCR422_HDMI;
}

static inline u8 dcp_color_entry_format(const struct dcp_color_entry *e)
{
	if (e->flags & DCP_COLOR_FLAG_DOWNSTREAM_420)
		return DCP_COLOR_FORMAT_YCBCR420;
	return e->format;
}

static inline u8 dcp_color_wire_bpp(u8 format, u8 depth)
{
	if (format == DCP_COLOR_FORMAT_YCBCR420)
		return (depth * 3) / 2;
	if (dcp_color_format_is_ycbcr422(format))
		return depth * 2;
	return depth * 3;
}

static inline bool dcp_color_format_matches(u8 fmt, u8 req_fmt)
{
	switch (req_fmt) {
	case DRM_CONNECTOR_COLOR_FORMAT_AUTO:
		return fmt == DCP_COLOR_FORMAT_RGB ||
		       fmt == DCP_COLOR_FORMAT_YCBCR444 ||
		       dcp_color_format_is_ycbcr422(fmt) ||
		       fmt == DCP_COLOR_FORMAT_YCBCR420;
	case DRM_CONNECTOR_COLOR_FORMAT_RGB444:
		return fmt == DCP_COLOR_FORMAT_RGB;
	case DRM_CONNECTOR_COLOR_FORMAT_YCBCR444:
		return fmt == DCP_COLOR_FORMAT_YCBCR444;
	case DRM_CONNECTOR_COLOR_FORMAT_YCBCR422:
		return dcp_color_format_is_ycbcr422(fmt);
	case DRM_CONNECTOR_COLOR_FORMAT_YCBCR420:
		return fmt == DCP_COLOR_FORMAT_YCBCR420;
	default:
		return false;
	}
}

static inline bool dcp_color_eotf_matches(u8 eotf, const struct dcp_color_request *req)
{
	switch (req->eotf) {
	case HDMI_EOTF_TRADITIONAL_GAMMA_SDR:
		return eotf == DCP_EOTF_SDR_GAMMA;
	case HDMI_EOTF_TRADITIONAL_GAMMA_HDR:
		return req->allow_hdr && eotf == DCP_EOTF_HDR_GAMMA;
	case HDMI_EOTF_SMPTE_ST2084:
		return req->allow_hdr && eotf == DCP_EOTF_ST_2084;
	case HDMI_EOTF_BT_2100_HLG:
		return req->allow_hdr && eotf == DCP_EOTF_BT_2100;
	default:
		return false;
	}
}

static inline bool dcp_color_range_matches(u8 range, u8 broadcast_rgb)
{
	switch (broadcast_rgb) {
	case DRM_HDMI_BROADCAST_RGB_AUTO:
		return true;
	case DRM_HDMI_BROADCAST_RGB_FULL:
		return range == DCP_COLOR_YCBCR_RANGE_FULL;
	case DRM_HDMI_BROADCAST_RGB_LIMITED:
		return range == DCP_COLOR_YCBCR_RANGE_LIMITED;
	default:
		return false;
	}
}

static inline bool dcp_color_space_matches(u8 colorimetry,
					   const struct dcp_color_request *req)
{
	bool hdr = req->eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;

	switch (req->colorspace) {
	case DRM_MODE_COLORIMETRY_DEFAULT:
		if (hdr)
			return colorimetry == DCP_COLORIMETRY_BT2020_RGB ||
			       colorimetry == DCP_COLORIMETRY_BT2020_YCC ||
			       colorimetry == DCP_COLORIMETRY_BT2020_CYCC;
		return true;
	case DRM_MODE_COLORIMETRY_BT2020_RGB:
		if (colorimetry == DCP_COLORIMETRY_BT2020_RGB)
			return true;
		/*
		 * Compositors (e.g. Mutter, Hyprland) request BT2020_RGB with
		 * AUTO format even on timings where only YCbCr BT.2020 is safe.
		 */
		return req->color_format == DRM_CONNECTOR_COLOR_FORMAT_AUTO &&
		       colorimetry == DCP_COLORIMETRY_BT2020_YCC;
	case DRM_MODE_COLORIMETRY_BT2020_YCC:
		return colorimetry == DCP_COLORIMETRY_BT2020_YCC;
	case DRM_MODE_COLORIMETRY_BT2020_CYCC:
		return colorimetry == DCP_COLORIMETRY_BT2020_CYCC;
	case DRM_MODE_COLORIMETRY_BT709_YCC:
		return colorimetry == DCP_COLORIMETRY_BT709;
	case DRM_MODE_COLORIMETRY_SMPTE_170M_YCC:
	case DRM_MODE_COLORIMETRY_BT601_YCC:
		return colorimetry == DCP_COLORIMETRY_BT601;
	case DRM_MODE_COLORIMETRY_XVYCC_601:
		return colorimetry == DCP_COLORIMETRY_XVYCC_601;
	case DRM_MODE_COLORIMETRY_XVYCC_709:
		return colorimetry == DCP_COLORIMETRY_XVYCC_709;
	case DRM_MODE_COLORIMETRY_SYCC_601:
		return colorimetry == DCP_COLORIMETRY_SYCC_601;
	case DRM_MODE_COLORIMETRY_OPYCC_601:
		return colorimetry == DCP_COLORIMETRY_ADOBE_YCC_601;
	case DRM_MODE_COLORIMETRY_OPRGB:
		return colorimetry == DCP_COLORIMETRY_ADOBE_RGB;
	case DRM_MODE_COLORIMETRY_DCI_P3_RGB_D65:
		return colorimetry == DCP_COLORIMETRY_DCI_P3_RGB_D65;
	case DRM_MODE_COLORIMETRY_DCI_P3_RGB_THEATER:
		return colorimetry == DCP_COLORIMETRY_DCI_P3_RGB_THEATER;
	case DRM_MODE_COLORIMETRY_RGB_WIDE_FIXED:
		return colorimetry == DCP_COLORIMETRY_SCRGB_FIXED;
	case DRM_MODE_COLORIMETRY_RGB_WIDE_FLOAT:
		return colorimetry == DCP_COLORIMETRY_SCRGB;
	default:
		return false;
	}
}

static inline u32 dcp_color_entry_rank(const struct dcp_color_entry *e,
				       const struct dcp_color_request *req)
{
	u32 fmt_rank, space_rank, depth_rank, range_rank, dsc_rank;
	bool hdr = req->eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	u8 fmt = dcp_color_entry_format(e);

	switch (fmt) {
	case DCP_COLOR_FORMAT_RGB:
		fmt_rank = 6;
		break;
	case DCP_COLOR_FORMAT_YCBCR444:
		fmt_rank = 5;
		break;
	case DCP_COLOR_FORMAT_YCBCR422:
		fmt_rank = 4;
		break;
	case DCP_COLOR_FORMAT_YCBCR422_DP:
		fmt_rank = 3;
		break;
	case DCP_COLOR_FORMAT_YCBCR422_HDMI:
		fmt_rank = 2;
		break;
	case DCP_COLOR_FORMAT_YCBCR420:
		fmt_rank = 1;
		break;
	default:
		fmt_rank = 0;
		break;
	}

	if (hdr) {
		if (e->colorimetry == DCP_COLORIMETRY_BT2020_RGB)
			space_rank = 3;
		else if (e->colorimetry == DCP_COLORIMETRY_BT2020_YCC)
			space_rank = 2;
		else
			space_rank = 1;
	} else if (req->colorspace == DRM_MODE_COLORIMETRY_DEFAULT) {
		if (fmt == DCP_COLOR_FORMAT_RGB) {
			if (req->default_rgb && e->colorimetry == DCP_COLORIMETRY_RGB)
				space_rank = 4;
			else if (e->colorimetry == DCP_COLORIMETRY_SRGB ||
				 e->colorimetry == DCP_COLORIMETRY_BT709)
				space_rank = 3;
			else if (e->colorimetry == DCP_COLORIMETRY_RGB)
				space_rank = 2;
			else
				space_rank = 1;
		} else {
			if (e->colorimetry == DCP_COLORIMETRY_BT709)
				space_rank = 3;
			else if (e->colorimetry == DCP_COLORIMETRY_BT601)
				space_rank = 2;
			else
				space_rank = 1;
		}
	} else {
		space_rank = 1;
	}

	if (req->eotf == HDMI_EOTF_SMPTE_ST2084 &&
	    req->color_format == DRM_CONNECTOR_COLOR_FORMAT_AUTO) {
		/* Match pq_mode_rank(): 10 bpc fits HDR framebuffers directly. */
		depth_rank = e->depth == 10 ? 3 : (e->depth == 12 ? 2 : 1);
	} else {
		depth_rank = e->depth;
	}

	if (fmt == DCP_COLOR_FORMAT_RGB)
		range_rank = e->range == DCP_COLOR_YCBCR_RANGE_FULL ? 2 : 1;
	else
		range_rank = e->range == DCP_COLOR_YCBCR_RANGE_LIMITED ? 2 : 1;

	dsc_rank = (e->flags & DCP_COLOR_FLAG_DSC) ? 0 : 1;

	return (fmt_rank << 16) | (space_rank << 12) | (depth_rank << 6) |
	       (range_rank << 2) | dsc_rank;
}

static inline void dcp_color_mode_from_entry(struct dcp_color_mode *out,
					     const struct dcp_color_entry *e)
{
	out->score = 0;
	out->id = e->id;
	out->eotf = e->eotf;
	out->format = dcp_color_entry_format(e);
	out->colorimetry = e->colorimetry;
	out->range = e->range;
	out->depth = e->depth;
}

static inline int dcp_default_sdr_color(const struct dcp_display_mode *mode,
					struct dcp_color_mode *out)
{
	const struct dcp_color_mode *cmode = NULL;
	unsigned int i;

	if (mode->color_mode_id == mode->sdr_rgb.id && mode->sdr_rgb.score >= 0)
		cmode = &mode->sdr_rgb;
	else if (mode->color_mode_id == mode->sdr_444.id && mode->sdr_444.score >= 0)
		cmode = &mode->sdr_444;
	else if (mode->color_mode_id == mode->sdr.id && mode->sdr.score >= 0)
		cmode = &mode->sdr;
	else if (mode->color_mode_id == mode->best.id && mode->best.score >= 0)
		cmode = &mode->best;

	if (cmode) {
		*out = *cmode;
		for (i = 0; i < mode->nr_colors; i++) {
			if (mode->colors[i].id == out->id) {
				out->format = dcp_color_entry_format(&mode->colors[i]);
				break;
			}
		}
		return 0;
	}
	return -EINVAL;
}

static inline const struct dcp_color_entry *
dcp_scan_color_modes(const struct dcp_display_mode *mode,
		     const struct dcp_color_request *req)
{
	u8 max_bpc = req->max_bpc ? req->max_bpc : 12;
	bool hdr = req->eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	/*
	 * HDMI 1.4b/2.0 YCbCr 4:2:2 pixel encoding always uses the single
	 * 24-bpp (12-bit component slot) TMDS container with no separate
	 * 10-bit wire signalling (GCP CD=0), so DCP firmware advertises
	 * HDMI YCbCr 4:2:2 PQ elements (native YCBCR422 on DP-to-HDMI
	 * converters like PS190/MCDP29xx, or YCBCR422_HDMI) only at depth 12.
	 * Allow those formats as a fallback for PQ requests with
	 * 10 <= max_bpc < 12 (< 12 is an optimization because depth 12 already
	 * passes the strict check at max_bpc >= 12) only when no strict
	 * <= max_bpc mode matches in that pass.
	 */
	bool allow_hdmi_422_pq = req->eotf == HDMI_EOTF_SMPTE_ST2084 &&
				 max_bpc >= 10 && max_bpc < 12;
	unsigned int pass, max_pass;
	const struct dcp_color_entry *best = NULL;
	u32 best_rank = 0;

	max_pass = (req->allow_unsafe_sdr && !mode->sdr_usable && mode->sdr_unsafe) ? 2 : 1;
	for (pass = 0; pass < max_pass && !best; pass++) {
		bool allow_unsafe = pass > 0;
		const struct dcp_color_entry *fb_best = NULL;
		u32 fb_rank = 0;
		unsigned int i;

		for (i = 0; i < mode->nr_colors; i++) {
			const struct dcp_color_entry *e = &mode->colors[i];
			u8 fmt = dcp_color_entry_format(e);
			bool over = e->depth > max_bpc;
			u32 rank;

			if ((e->flags & DCP_COLOR_FLAG_UNSAFE) && !allow_unsafe)
				continue;
			if ((e->flags & DCP_COLOR_FLAG_DSC) &&
			    (req->no_dsc || (hdr && (!req->allow_dsc || allow_unsafe))))
				continue;
			if (allow_unsafe && hdr && mode->sdr_unsafe_max_bpp &&
			    dcp_color_wire_bpp(fmt, e->depth) > mode->sdr_unsafe_max_bpp)
				continue;
			if (over && !(allow_hdmi_422_pq &&
				      (fmt == DCP_COLOR_FORMAT_YCBCR422 ||
				       fmt == DCP_COLOR_FORMAT_YCBCR422_HDMI) &&
				      e->depth == 12))
				continue;
			if (!dcp_color_eotf_matches(e->eotf, req))
				continue;
			if (!dcp_color_format_matches(fmt, req->color_format))
				continue;
			if (!dcp_color_range_matches(e->range, req->broadcast_rgb))
				continue;
			if (!dcp_color_space_matches(e->colorimetry, req))
				continue;
			rank = dcp_color_entry_rank(e, req);
			/* Entries are sorted by descending firmware score: keep first on ties. */
			if (over) {
				if (!fb_best || rank > fb_rank) {
					fb_best = e;
					fb_rank = rank;
				}
			} else if (!best || rank > best_rank) {
				best = e;
				best_rank = rank;
			}
		}
		if (!best)
			best = fb_best;
	}

	return best;
}

/*
 * Whether @mode has an SDR color element that runs without DSC and is not
 * unsafe: what a request with no_dsc and default SDR settings can select.
 */
static inline bool dcp_mode_has_dsc_free_sdr(const struct dcp_display_mode *mode)
{
	unsigned int i;

	for (i = 0; i < mode->nr_colors; i++) {
		const struct dcp_color_entry *e = &mode->colors[i];

		if (e->eotf == DCP_EOTF_SDR_GAMMA &&
		    !(e->flags & (DCP_COLOR_FLAG_DSC | DCP_COLOR_FLAG_UNSAFE)))
			return true;
	}
	return false;
}

static inline int dcp_select_color_mode(const struct dcp_display_mode *mode,
					const struct dcp_color_request *req,
					struct dcp_color_mode *out)
{
	bool hdr = req->eotf != HDMI_EOTF_TRADITIONAL_GAMMA_SDR;
	const struct dcp_color_entry *best;

	if (dcp_color_request_is_default(req)) {
		/*
		 * The timing's own pick (or cached PQ pick) can be a
		 * DSC-required element next to one that runs uncompressed:
		 * without DSC, the scan below picks among the others.
		 */
		if (req->eotf == HDMI_EOTF_TRADITIONAL_GAMMA_SDR &&
		    req->colorspace == DRM_MODE_COLORIMETRY_DEFAULT &&
		    !(req->no_dsc && mode->color_mode_dsc))
			return dcp_default_sdr_color(mode, out);
		if (req->eotf == HDMI_EOTF_SMPTE_ST2084 &&
		    (req->colorspace == DRM_MODE_COLORIMETRY_DEFAULT ||
		     req->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB) &&
		    !(req->no_dsc && mode->pq_dsc)) {
			if (!req->allow_hdr || mode->pq.score < 0)
				return -EINVAL;
			*out = mode->pq;
			return 0;
		}
	}

	/*
	 * Compositors such as Hyprland always set "max bpc" (8 or 10), which
	 * makes an otherwise default SDR request non-default and sends it to
	 * the filtered scan below.  That scan skips UnsafeColorElementIDs, so
	 * 4K60 behind the DP-to-HDMI 2.0 bridge falls to limited-range YCbCr
	 * 4:2:0 although the timing's own default element (8-bit full-range
	 * RGB, which iBoot and macOS drive on the same link) fits the bpc
	 * limit.  Honour the default element whenever it fits.
	 */
	if (!hdr && req->max_bpc &&
	    req->colorspace == DRM_MODE_COLORIMETRY_DEFAULT &&
	    req->color_format == DRM_CONNECTOR_COLOR_FORMAT_AUTO &&
	    req->broadcast_rgb == DRM_HDMI_BROADCAST_RGB_AUTO &&
	    !(req->no_dsc && mode->color_mode_dsc)) {
		struct dcp_color_mode def;

		if (!dcp_default_sdr_color(mode, &def) &&
		    def.eotf == DCP_EOTF_SDR_GAMMA && def.depth <= req->max_bpc) {
			*out = def;
			return 0;
		}
	}

	if (hdr && !req->allow_hdr)
		return -EINVAL;

	best = dcp_scan_color_modes(mode, req);
	if (!best && !hdr &&
	    req->colorspace == DRM_MODE_COLORIMETRY_BT2020_RGB &&
	    req->color_format == DRM_CONNECTOR_COLOR_FORMAT_AUTO &&
	    req->broadcast_rgb == DRM_HDMI_BROADCAST_RGB_AUTO) {
		/*
		 * Compositors (e.g. Hyprland's default cm=edid) set
		 * Colorspace=BT2020_RGB in SDR when the sink EDID advertises
		 * BT.2020, even on bandwidth-limited timings (such as 4K60
		 * HDMI 2.0) where only 8-bit sRGB/BT.601 YCbCr 4:2:0 is safe.
		 * Rejecting that commit with -EINVAL traps compositors in an
		 * unpaced modeset retry loop; fall back through the filtered
		 * catalogue so unsafe, EOTF, and max_bpc rules still apply.
		 */
		struct dcp_color_request fallback = *req;

		fallback.colorspace = DRM_MODE_COLORIMETRY_DEFAULT;
		best = dcp_scan_color_modes(mode, &fallback);
	}
	if (!best)
		return -EINVAL;
	dcp_color_mode_from_entry(out, best);
	return 0;
}

/*
 * Resolve the color element programmed during iomfb_modeset(). Falls back to
 * the cached PQ or timing default when the request cannot be matched, while
 * preserving req->no_dsc so a clockless engine never gets a DSC-required pick.
 * Returns -EINVAL if req->no_dsc is set, the timing default needs DSC, and no
 * uncompressed fallback candidate exists.
 */
static inline int
dcp_resolve_modeset_color(struct dcp_display_mode *mode,
			  const struct dcp_color_request *req,
			  bool pq_requested,
			  struct dcp_color_mode *selected,
			  const struct dcp_color_mode **cmode_out)
{
	if (!dcp_select_color_mode(mode, req, selected)) {
		mode->color_mode_id = selected->id;
		*cmode_out = selected;
		return 0;
	}
	if (pq_requested && mode->pq.score >= 0 &&
	    !(req->no_dsc && mode->pq_dsc)) {
		mode->color_mode_id = mode->pq.id;
		*cmode_out = &mode->pq;
		return 0;
	}
	if (req->no_dsc && mode->color_mode_dsc) {
		struct dcp_color_request sdr = {
			.eotf = HDMI_EOTF_TRADITIONAL_GAMMA_SDR,
			.colorspace = DRM_MODE_COLORIMETRY_DEFAULT,
			.color_format = DRM_CONNECTOR_COLOR_FORMAT_AUTO,
			.broadcast_rgb = DRM_HDMI_BROADCAST_RGB_AUTO,
			.allow_unsafe_sdr = req->allow_unsafe_sdr,
			.default_rgb = req->default_rgb,
			.no_dsc = true,
		};

		if (!dcp_select_color_mode(mode, &sdr, selected)) {
			mode->color_mode_id = selected->id;
			*cmode_out = selected;
			return 0;
		}
		*cmode_out = NULL;
		return -EINVAL;
	}
	if (mode->color_mode_id == mode->sdr_rgb.id)
		*cmode_out = &mode->sdr_rgb;
	else if (mode->color_mode_id == mode->sdr_444.id)
		*cmode_out = &mode->sdr_444;
	else if (mode->color_mode_id == mode->sdr.id)
		*cmode_out = &mode->sdr;
	else if (mode->color_mode_id == mode->best.id)
		*cmode_out = &mode->best;
	else
		*cmode_out = NULL;
	return 0;
}

/*
 * Whether a T6050 external engine without firmware clocks (@unclocked) keeps
 * off the color elements the firmware lists as DSC required
 * (dcp_color_request.no_dsc).  On a DisplayPort alt mode output such a mode
 * stays black (J716s, 2560x1600@240 over USB-C).  Two outputs run them:
 *
 *  - a Thunderbolt DP tunnel (@tunnel): a J775d runs 4K displays behind a
 *    dock with DSC, on one engine at 120 Hz and on a pair at 240 Hz.  The
 *    firmware lists every RGB element of a tunnelled 4K timing as DSC required
 *    there, so without DSC only YCbCr 4:2:2 is left;
 *  - the fixed HDMI port, while it is not lent to a Type-C display: the K114s
 *    drives a Samsung S90F at 3840x2160@120 with DSC, and the firmware gives
 *    that timing no other element.
 */
static inline bool dcp_unclocked_refuses_dsc(bool unclocked, bool fixed_hdmi,
					     bool typec_route, bool tunnel)
{
	return unclocked && !tunnel && (typec_route || !fixed_hdmi);
}

/*
 * Whether a timing is over what the link to the display carries, as the
 * firmware judges it: every one of its SDR color elements is listed in the
 * timing's UnsafeColorElementIDs (sdr_link_unsafe).  The firmware lists an
 * element as unsafe when it does not vouch for the link at that rate: above
 * the 340 MHz of an EDID's HDMI 1.4 block behind a USB-C to HDMI cable, or
 * every 4K element of an HDMI TV that was in standby when the link came up.
 *
 * The backends that drove the T8140 and T8132 external processors before
 * firmware 27 did not offer such a timing: the H17P external path drops a
 * timing without a safe SDR element (a dock's 144 and 180 Hz timings), and
 * the M4 backend uses no unsafe element and checks each timing against the
 * link's rate and lanes.  On 27.2 those processors run the firmware-27
 * backend, which parses their timings as any other and offered every one, so
 * refuse such a timing on its Type-C outputs (@fw27_typec: DisplayPort alt
 * mode or a Thunderbolt tunnel).  Three exceptions keep what works today:
 *
 *  - the timing the driver made the default (@is_default, its
 *    DRM_MODE_TYPE_PREFERRED): a Dell S2725QS behind a USB-C to HDMI cable
 *    gets every 3840x2160@60 element listed unsafe, yet runs it, as on
 *    macOS (see dcp_external_default());
 *  - a timing the firmware prefers and that does not need DSC, so one that
 *    could have been the default: an LG UltraGear behind a USB-C to HDMI
 *    cable has two preferred timings, 3840x2160@60 and its own unsafe
 *    2560x1440@120, and only one can be the default;
 *  - the fixed HDMI port, which is not a Type-C output: behind its on-board
 *    DP-to-HDMI converter the firmware lists 1080p180 and 1440p144 as unsafe
 *    above HDMI 1.4's 340 MHz, and they run.
 */
static inline bool dcp_mode_beyond_link(const struct dcp_display_mode *mode,
					bool is_default, bool fw27_typec)
{
	return fw27_typec && mode->sdr_link_unsafe && !is_default &&
	       !(mode->sdr_unsafe && mode->firmware_preferred);
}

#endif /* __APPLE_DCP_COLOR_H__ */
