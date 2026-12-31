/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * Capture privacy indicator: a capture device (camera, microphones) may start
 * only once the display next to it confirms that it shows an indicator.
 *
 * Providers are display drivers that draw the indicator on a panel and report
 * when a present carrying it has completed. Consumers are capture drivers that
 * acquire a kind before their first frame or sample and release it after the
 * last. The two meet at the panel's firmware node: the consumer names it (on
 * DT, the phandle saying which panel sits next to the sensor), the provider
 * registers with it. Neither links against the other.
 *
 * See Documentation/ABI/testing/sysfs-module-capture-privacy for the policy.
 */
#ifndef _LINUX_CAPTURE_PRIVACY_H
#define _LINUX_CAPTURE_PRIVACY_H

#include <linux/bits.h>
#include <linux/err.h>
#include <linux/kconfig.h>
#include <linux/kref.h>
#include <linux/types.h>
#include <uapi/linux/capture_privacy.h>

struct device;
struct fwnode_handle;

enum capture_privacy_kind {
	CAPTURE_PRIVACY_CAMERA = BIT(0),
	/* Processed (high-quality) microphone capture. */
	CAPTURE_PRIVACY_MIC = BIT(1),
	/* Raw / low-power microphone capture. */
	CAPTURE_PRIVACY_MIC_RAW = BIT(2),
};

#define CAPTURE_PRIVACY_KINDS \
	(CAPTURE_PRIVACY_CAMERA | CAPTURE_PRIVACY_MIC | CAPTURE_PRIVACY_MIC_RAW)

enum capture_privacy_style {
	/* The provider's default for its display class. */
	CAPTURE_PRIVACY_STYLE_AUTO,
	CAPTURE_PRIVACY_STYLE_OUTLINE,
	CAPTURE_PRIVACY_STYLE_DOT,
};

/* Who covers an admitted capture. The ownership ABI reports "kernel" only for KERNEL. */
enum capture_privacy_cover {
	CAPTURE_PRIVACY_COVER_NONE,
	CAPTURE_PRIVACY_COVER_KERNEL,
	CAPTURE_PRIVACY_COVER_DESKTOP,
};

/*
 * Immutable, reference-counted validated custom sprite (straight ARGB8888).
 * Created and validated by the capture privacy core before publication.
 */
struct capture_privacy_sprite {
	struct kref ref;
	u16 width, height;
	u16 vis_x, vis_y, vis_w, vis_h;
	u32 solid_pixels;
	bool has_internal_contrast;
	bool has_chromatic_vis;
	u32 pixel_count;
	u32 pixels[] __counted_by(pixel_count);
};

/*
 * Immutable, reference-counted validated v3 indicator theme. Providers may
 * retain a reference with capture_privacy_theme_get() and must drop it with
 * capture_privacy_theme_put() outside spinlocks.
 */
struct capture_privacy_theme {
	struct kref ref;
	u64 seq;
	u32 style;
	u32 placement;
	u32 pos_x, pos_y;
	u32 dot_size_pt;
	u32 camera_rgb;
	u32 mic_rgb;
	u32 mic_raw_rgb;
	struct capture_privacy_sprite *sprites[CAPTURE_PRIVACY_SLOT_MAX];
};

/*
 * How the indicator looks: its style, where the desktop would like the dot
 * (points relative to the provider's default place), and an optional validated
 * v3 theme (NULL for built-in default). The provider clamps the v2 hint and
 * enforces all v3 visibility/bounds invariants, falling back to the built-in
 * default if a geometry or colour-stage change invalidates @theme.
 */
struct capture_privacy_look {
	enum capture_privacy_style style;
	s16 dx_pt, dy_pt;
	struct capture_privacy_theme *theme;
};

struct capture_privacy_provider;

struct capture_privacy_provider_ops {
	/*
	 * Show @kinds (0: nothing) as presentation @gen, in @style, at full
	 * brightness. Must not wait for the present: report it later with
	 * capture_privacy_presented(). Returns -ENODEV while the panel is off,
	 * another negative error when the indicator cannot be shown. Called
	 * with the core's panel lock held, never from a provider callback.
	 *
	 * Called again with an unchanged @kinds and @gen when the look
	 * changes: the provider swaps the old image for the new one within a
	 * single present, so no frame lacks the indicator, and reports that
	 * present for @gen as usual. On an error the old image stays.
	 */
	int (*show)(struct capture_privacy_provider *p, u32 kinds, u64 gen,
		    const struct capture_privacy_look *look);
	/* Optional: whether another display the user can see is lit. */
	bool (*other_output_lit)(struct capture_privacy_provider *p);
	/*
	 * Optional: validate a proposed v3 theme/look against this display's
	 * active scanout geometry, cutout/corner clearance, pixel density floor,
	 * and active colour stages before committing it. Called with cp_lock
	 * and panel->ctl held. Returns 0 if valid or a negative error.
	 */
	int (*validate_look)(struct capture_privacy_provider *p,
			     const struct capture_privacy_look *look);
	/*
	 * Optional: report this display's scanout width, height (native pixels)
	 * and scale (native pixels per point) for GET_CAPS. Called with cp_lock
	 * and panel->ctl held.
	 */
	void (*get_geometry)(struct capture_privacy_provider *p,
			     u32 *width, u32 *height, u32 *scale);
};

/* The provider reports every completed present carrying the indicator. */
#define CAPTURE_PRIVACY_CAP_CONFIRM	BIT(0)
/*
 * The driver has no way to draw the indicator on this display at all, for as
 * long as it stays registered (not a draw that failed). Microphones next to
 * it run uncovered, as with no display driver; cameras are still refused.
 * Ignored together with CAPTURE_PRIVACY_CAP_CONFIRM.
 */
#define CAPTURE_PRIVACY_CAP_NO_INDICATOR	BIT(1)

struct capture_privacy_provider {
	struct fwnode_handle *panel;
	const struct capture_privacy_provider_ops *ops;
	unsigned long caps;
	/* Private to the core. */
	void *priv;
};

struct capture_privacy_consumer_ops {
	/*
	 * Optional. The kernel can no longer show the indicator for this
	 * capture: stop delivering frames or samples now and fail the stream.
	 * The handle stays valid until capture_privacy_release(). Called with
	 * the core's panel lock held: must not call into the capture privacy
	 * core and must not wait on anything the consumer holds around acquire
	 * or release (set a flag, error the queue, wake the reader).
	 */
	void (*revoke)(void *data);
	/* Optional. The cover changed (e.g. the panel lit again). Same context. */
	void (*cover_changed)(void *data, enum capture_privacy_cover cover);
};

struct capture_privacy_handle;

/*
 * Providers: capture_privacy_presented(), _output_lost(), _output_ready() and
 * _uncovered() may be called from any context, including the provider's
 * commit and completion paths. capture_privacy_provider_unregister() sleeps; it must not
 * be called with locks held that ops->show() takes.
 */
#if IS_ENABLED(CONFIG_CAPTURE_PRIVACY)
int capture_privacy_provider_register(struct capture_privacy_provider *p);
void capture_privacy_provider_unregister(struct capture_privacy_provider *p);
void capture_privacy_presented(struct capture_privacy_provider *p, u64 gen);
void capture_privacy_output_lost(struct capture_privacy_provider *p);
void capture_privacy_output_ready(struct capture_privacy_provider *p);
void capture_privacy_uncovered(struct capture_privacy_provider *p);

struct capture_privacy_handle *
capture_privacy_acquire(struct device *dev, struct fwnode_handle *panel,
			enum capture_privacy_kind kind,
			const struct capture_privacy_consumer_ops *ops, void *data);
void capture_privacy_release(struct capture_privacy_handle *h);
enum capture_privacy_cover capture_privacy_cover(struct capture_privacy_handle *h);
bool capture_privacy_kernel_covers(struct fwnode_handle *panel);
bool capture_privacy_enforced(void);
bool capture_privacy_claims(struct fwnode_handle *panel, enum capture_privacy_kind kind);
bool capture_privacy_camera_gated(bool hw_light);
struct capture_privacy_theme *
capture_privacy_theme_get(struct capture_privacy_theme *theme);
void capture_privacy_theme_put(struct capture_privacy_theme *theme);
#else
static inline int capture_privacy_provider_register(struct capture_privacy_provider *p)
{
	return 0;
}

static inline void capture_privacy_provider_unregister(struct capture_privacy_provider *p) {}
static inline void capture_privacy_presented(struct capture_privacy_provider *p, u64 gen) {}
static inline void capture_privacy_output_lost(struct capture_privacy_provider *p) {}
static inline void capture_privacy_output_ready(struct capture_privacy_provider *p) {}
static inline void capture_privacy_uncovered(struct capture_privacy_provider *p) {}

/* Without the core there is no policy: capture is not gated (NULL handle). */
static inline struct capture_privacy_handle *
capture_privacy_acquire(struct device *dev, struct fwnode_handle *panel,
			enum capture_privacy_kind kind,
			const struct capture_privacy_consumer_ops *ops, void *data)
{
	return NULL;
}

static inline void capture_privacy_release(struct capture_privacy_handle *h) {}

static inline enum capture_privacy_cover
capture_privacy_cover(struct capture_privacy_handle *h)
{
	return CAPTURE_PRIVACY_COVER_NONE;
}

static inline bool capture_privacy_kernel_covers(struct fwnode_handle *panel)
{
	return false;
}

static inline bool capture_privacy_enforced(void)
{
	return false;
}

static inline bool capture_privacy_claims(struct fwnode_handle *panel,
					  enum capture_privacy_kind kind)
{
	return false;
}

static inline bool capture_privacy_camera_gated(bool hw_light)
{
	return !hw_light;
}

static inline struct capture_privacy_theme *
capture_privacy_theme_get(struct capture_privacy_theme *theme)
{
	return theme;
}

static inline void capture_privacy_theme_put(struct capture_privacy_theme *theme) {}
#endif

#endif /* _LINUX_CAPTURE_PRIVACY_H */
