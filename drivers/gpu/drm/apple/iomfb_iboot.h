/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * DCP_FIRMWARE_IBOOT: a T8152 DCP driven through its firmware's iBoot
 * interface alone, with a DRM device of its own (iomfb_iboot.c, iboot_drm.c).
 */
#ifndef __APPLE_IOMFB_IBOOT_H__
#define __APPLE_IOMFB_IBOOT_H__

#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/kconfig.h>
#include <linux/mutex.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_device.h>
#include <drm/drm_encoder.h>
#include <drm/drm_plane.h>
#include <drm/drm_rect.h>

#include "ibootep.h"
#include "t8152_display.h"

struct apple_dcp;
struct device;
struct drm_edid;
struct iommu_domain;
struct platform_device;

struct dcp_iboot_dma {
	void *cpu;
	dma_addr_t iova;
	size_t size;
};

/*
 * Scanout buffers, each for the largest mode: a frame is copied into one not
 * on screen, which SET_SURFACE then shows. Copying into the buffer being
 * scanned out tore every frame. Three, so the one written next left the
 * screen a frame ago.
 */
#define DCP_IBOOT_SCANOUT_BUFS 3

/* A new sink's modes: how long to wait for them, and how often to look. */
#define DCP_IBOOT_HPD_TIMEOUT_MS	10000
#define DCP_IBOOT_HPD_POLL_MS		100

struct dcp_iboot {
	struct drm_device drm;
	struct apple_dcp *dcp;
	struct t8152_display disp;

	/* The DRM device is registered and the session up. */
	bool ready;
	bool kms_work_ready;
	bool dormant;
	/* The main DCP as iBoot quiesced it: to be woken, not adopted */
	bool untouched;
	bool s2r_stopped;
	bool s2r_was_ready;
	/* The CRTC is off for a sleep that leaves the DCP running (s2idle). */
	bool s2idle_off;
	/*
	 * The bootloader's picture stays on a USB-C monitor until the port
	 * driver has reported it: dcp_iboot_start_work().
	 */
	bool start_pending;
	unsigned long start_deadline;
	struct delayed_work start_work;
	void __iomem *coproc;
	void __iomem *coproc_psd;

	/* The scanout DART's own device and domain (dcp_iboot_scanout_init()). */
	struct platform_device *scanout;
	struct iommu_domain *scanout_dom;
	struct dcp_iboot_dma scan[DCP_IBOOT_SCANOUT_BUFS];
	/* their pages write-combined: the pipe does not snoop the CPU caches */
	void *scan_wc[DCP_IBOOT_SCANOUT_BUFS];
	/* their addresses in the display pipe's DART */
	dma_addr_t scan_dva[DCP_IBOOT_SCANOUT_BUFS];
	/* scan[front] is on screen (or set as the surface at the next power on) */
	unsigned int front;
	/* the part of the current picture scan[i] does not hold yet */
	struct drm_rect stale[DCP_IBOOT_SCANOUT_BUFS];
	/* when scan[i] stopped being the requested surface */
	ktime_t retired[DCP_IBOOT_SCANOUT_BUFS];
	/* the last SET_SURFACE of a new buffer */
	ktime_t last_swap;
	/*
	 * A frame written within one refresh of the last swap waits in
	 * scan[pending] (-1: none) for swap_timer, at most one swap per
	 * refresh; a newer frame overwrites it.
	 */
	int pending;
	u32 pending_w, pending_h, pending_pitch;
	struct hrtimer swap_timer;
	struct work_struct swap_work;
	u32 boot_w, boot_h, boot_stride;

	/* the sink's EDID, read through the PHY (NULL if unavailable) */
	const struct drm_edid *edid;

	/* iBoot state below, under lock */
	struct mutex lock;
	bool enabled;
	bool powered;
	struct iboot_timing_mode *tmodes;
	unsigned int nr_tmodes;
	struct iboot_color_mode *cmodes;
	unsigned int nr_cmodes;
	struct iboot_timing_mode cur_mode;
	bool mode_set;
	bool dp_hdr;
	bool hdr_active;
	bool restore_hbr3;
	/* Snapshot for SET_MODE replay after an asynchronous AV start. */
	struct hdr_output_metadata hdr_metadata;
	/* Successful HDR timing, invalidated when the sink's EDID changes. */
	struct drm_display_mode hdr_mode;
	bool hdr_failed;
	bool hdr_notify;
	bool hdr_reprobe;
	/*
	 * The sink's modes are awaited since a plug: hpd_work looks again at
	 * sink_next, until sink_deadline.
	 */
	bool sink_wait;
	unsigned long sink_next;
	unsigned long sink_deadline;
	/* detect() closed the audio service of a sink that is gone */
	bool audio_closed;
	/* A USB-C link still owned by firmware until audio DMA suspends. */
	bool dp_release_pending;
	/* USB-C: connect the sink anew when it stopped answering */
	bool relink_pending;
	struct work_struct relink_work;
	unsigned long relink_time;
	/* USB-C: rate-limit reconnects on active-stream HPD bounces */
	unsigned long hpd_bounce_time;
	unsigned int hpd_bounce_count;
	/*
	 * Inherited HDMI: link torn down or discovery failed while HPD stays
	 * high; kept distinct from physical disp->hpd so unplug while pending
	 * still releases the link and retries stay bounded and rate-limited.
	 */
	bool hdmi_link_needs_recovery;
	unsigned long hdmi_reprobe_time;
	unsigned int hdmi_reprobe_count;
	/*
	 * The DPAV video interface started: SET_MODE again, or the
	 * firmware's idle power off timer takes the link down 30 s later.
	 */
	struct delayed_work av_work;
	struct delayed_work hpd_work;
	/* The HDMI port's HPD line; when it fell, for its interrupt only. */
	struct gpio_desc *hpd_line;
	ktime_t hpd_fell;

	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	/* Content Protection state for the iBoot connector (dcp-hdcp.c). */
	bool hdcp_attached;
	bool hdcp_want;
	u8 hdcp_type;
};

static inline struct dcp_iboot *to_dcp_iboot(struct drm_device *drm)
{
	return container_of(drm, struct dcp_iboot, drm);
}

#if IS_ENABLED(CONFIG_DRM_APPLE_DCP_T8152)
/* iomfb_iboot.c */
int dcp_iboot_probe(struct apple_dcp *dcp);
void dcp_iboot_remove(struct apple_dcp *dcp);
int dcp_iboot_suspend(struct apple_dcp *dcp);
int dcp_iboot_resume(struct apple_dcp *dcp);
bool dcp_iboot_audio_dma_busy(struct apple_dcp *dcp);
int dcp_iboot_wait_audio_dma_idle(struct apple_dcp *dcp);
int dcp_iboot_poll_hpd(struct dcp_iboot *ib, bool again);
int dcp_iboot_wait_hpd(struct dcp_iboot *ib);
int dcp_iboot_get_modes(struct dcp_iboot *ib);

/* iboot_drm.c */
struct dcp_iboot *dcp_iboot_alloc(struct device *dev);
const char *dcp_iboot_driver_name(void);
int dcp_iboot_kms_init(struct dcp_iboot *ib);
void dcp_iboot_kms_stop(struct dcp_iboot *ib);
int dcp_iboot_set_boot_mode(struct dcp_iboot *ib);
void dcp_iboot_update_edid(struct dcp_iboot *ib);
void dcp_iboot_reset_mode(struct dcp_iboot *ib);
void dcp_iboot_av_started(struct dcp_iboot *ib);
void dcp_iboot_hpd_event(struct dcp_iboot *ib);
#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
struct apple_rtkit;
bool dcp_iboot_s2r_suspend_via_firmware(void);
bool dcp_iboot_s2r_resume_via_firmware(void);
int dcp_iboot_s2r_audio_idle(struct apple_dcp *dcp);
int dcp_iboot_s2r_dptx_disconnect(struct t8152_display *disp);
int dcp_iboot_s2r_set_power(struct apple_dcp *dcp, bool on);
void dcp_iboot_s2r_rtkit_quiesce(struct apple_rtkit *rtk);
void dcp_iboot_s2r_darts_dark(struct dcp_iboot *ib, bool dark);
int dcp_iboot_s2r_rtkit_stop(struct apple_rtkit *rtk, void __iomem *ctrl);
int dcp_iboot_s2r_rtkit_return(struct apple_rtkit *rtk, void __iomem *ctrl);
#endif
#else
static inline int dcp_iboot_probe(struct apple_dcp *dcp) { return -ENODEV; }
static inline void dcp_iboot_remove(struct apple_dcp *dcp) { }
static inline int dcp_iboot_suspend(struct apple_dcp *dcp) { return 0; }
static inline int dcp_iboot_resume(struct apple_dcp *dcp) { return 0; }
static inline void dcp_iboot_av_started(struct dcp_iboot *ib) { }
#endif

#endif
