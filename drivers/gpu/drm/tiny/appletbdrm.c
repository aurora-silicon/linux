// SPDX-License-Identifier: GPL-2.0
/*
 * Apple Touch Bar DRM Driver
 *
 * Copyright (c) 2023 Kerem Karabay <kekrby@gmail.com>
 */

#include <kunit/static_stub.h>

#include <linux/align.h>
#include <linux/array_size.h>
#include <linux/bitops.h>
#include <linux/bug.h>
#include <linux/container_of.h>
#include <linux/err.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/usb.h>

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_crtc.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_plane.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>

#define APPLETBDRM_PIXEL_FORMAT		cpu_to_le32(0x52474241) /* RGBA, the actual format is BGR888 */
#define APPLETBDRM_BITS_PER_PIXEL	24

#define APPLETBDRM_MSG_CLEAR_DISPLAY	cpu_to_le32(0x434c5244) /* CLRD */
#define APPLETBDRM_MSG_GET_INFORMATION	cpu_to_le32(0x47494e46) /* GINF */
#define APPLETBDRM_MSG_UPDATE_COMPLETE	cpu_to_le32(0x5544434c) /* UDCL */
#define APPLETBDRM_MSG_SIGNAL_READINESS	cpu_to_le32(0x52454459) /* REDY */

#define APPLETBDRM_BULK_MSG_TIMEOUT	1000

#define drm_to_adev(_drm)		container_of(_drm, struct appletbdrm_device, drm)
#define adev_to_udev(adev)		interface_to_usbdev(to_usb_interface((adev)->drm.dev))

struct appletbdrm_msg_request_header {
	__le16 unk_00;
	__le16 unk_02;
	__le32 unk_04;
	__le32 unk_08;
	__le32 size;
} __packed;

struct appletbdrm_msg_response_header {
	u8 unk_00[16];
	__le32 msg;
} __packed;

struct appletbdrm_msg_simple_request {
	struct appletbdrm_msg_request_header header;
	__le32 msg;
	u8 unk_14[8];
	__le32 size;
} __packed;

struct appletbdrm_msg_information {
	struct appletbdrm_msg_response_header header;
	u8 unk_14[12];
	__le32 width;
	__le32 height;
	u8 bits_per_pixel;
	__le32 bytes_per_row;
	__le32 orientation;
	__le32 bitmap_info;
	__le32 pixel_format;
	__le32 width_inches;	/* floating point */
	__le32 height_inches;	/* floating point */
} __packed;

struct appletbdrm_frame {
	__le16 begin_x;
	__le16 begin_y;
	__le16 width;
	__le16 height;
	__le32 buf_size;
	u8 buf[];
} __packed;

struct appletbdrm_fb_request_footer {
	u8 unk_00[12];
	__le32 unk_0c;
	u8 unk_10[12];
	__le32 unk_1c;
	__le64 timestamp;
	u8 unk_28[12];
	__le32 unk_34;
	u8 unk_38[20];
	__le32 unk_4c;
} __packed;

struct appletbdrm_fb_request {
	struct appletbdrm_msg_request_header header;
	__le16 unk_10;
	u8 msg_id;
	u8 unk_13[29];
	/*
	 * Contents of `data`:
	 * - struct appletbdrm_frame frames[];
	 * - struct appletbdrm_fb_request_footer footer;
	 * - padding to make the total size a multiple of 16
	 */
	u8 data[];
} __packed;

struct appletbdrm_fb_request_response {
	struct appletbdrm_msg_response_header header;
	u8 unk_14[12];
	__le64 timestamp;
} __packed;

struct appletbdrm_device {
	unsigned int in_ep;
	unsigned int out_ep;

	unsigned int width;
	unsigned int height;

	struct drm_device drm;
	struct drm_display_mode mode;
	struct drm_connector connector;
	struct drm_plane primary_plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
};

struct appletbdrm_plane_state {
	struct drm_shadow_plane_state base;
	struct appletbdrm_fb_request *request;
	struct appletbdrm_fb_request_response *response;
	size_t request_size;
	size_t frames_size;
};

static inline struct appletbdrm_plane_state *to_appletbdrm_plane_state(struct drm_plane_state *state)
{
	return container_of(state, struct appletbdrm_plane_state, base.base);
}

static int appletbdrm_usb_bulk_msg(struct usb_device *udev, unsigned int pipe,
				   void *data, int len, int *actual_length,
				   int timeout)
{
	KUNIT_STATIC_STUB_REDIRECT(appletbdrm_usb_bulk_msg, udev, pipe, data,
				   len, actual_length, timeout);

	return usb_bulk_msg(udev, pipe, data, len, actual_length, timeout);
}

static int appletbdrm_send_request(struct appletbdrm_device *adev,
				   struct appletbdrm_msg_request_header *request, size_t size)
{
	struct usb_device *udev;
	struct drm_device *drm = &adev->drm;
	int ret, actual_size;

	KUNIT_STATIC_STUB_REDIRECT(appletbdrm_send_request, adev, request, size);

	udev = adev_to_udev(adev);

	ret = appletbdrm_usb_bulk_msg(udev, usb_sndbulkpipe(udev, adev->out_ep),
				      request, size, &actual_size,
				      APPLETBDRM_BULK_MSG_TIMEOUT);
	if (ret) {
		drm_err(drm, "Failed to send message (%d)\n", ret);
		return ret;
	}

	if (actual_size != size) {
		drm_err(drm, "Actual size (%d) doesn't match expected size (%zu)\n",
			actual_size, size);
		return -EIO;
	}

	return 0;
}

static int appletbdrm_read_response(struct appletbdrm_device *adev,
				    struct appletbdrm_msg_response_header *response,
				    size_t size, __le32 expected_response)
{
	struct usb_device *udev;
	struct drm_device *drm = &adev->drm;
	int ret, actual_size;
	bool readiness_signal_received = false;

	KUNIT_STATIC_STUB_REDIRECT(appletbdrm_read_response, adev, response, size,
				   expected_response);

	udev = adev_to_udev(adev);

retry:
	ret = appletbdrm_usb_bulk_msg(udev, usb_rcvbulkpipe(udev, adev->in_ep),
				      response, size, &actual_size,
				      APPLETBDRM_BULK_MSG_TIMEOUT);
	if (ret) {
		drm_err(drm, "Failed to read response (%d)\n", ret);
		return ret;
	}

	if (actual_size < 0 || (size_t)actual_size < sizeof(*response)) {
		drm_err(drm, "Actual size (%d) is smaller than response header (%zu)\n",
			actual_size, sizeof(*response));
		return -EBADMSG;
	}

	/*
	 * The device responds to the first request sent in a particular
	 * timeframe after the USB device configuration is set with a readiness
	 * signal, in which case the response should be read again
	 */
	if (response->msg == APPLETBDRM_MSG_SIGNAL_READINESS) {
		if (!readiness_signal_received) {
			readiness_signal_received = true;
			goto retry;
		}

		drm_err(drm, "Encountered unexpected readiness signal\n");
		return -EINTR;
	}

	if ((size_t)actual_size != size) {
		drm_err(drm, "Actual size (%d) doesn't match expected size (%zu)\n",
			actual_size, size);
		return -EBADMSG;
	}

	if (response->msg != expected_response) {
		drm_err(drm, "Unexpected response from device (expected %p4cl found %p4cl)\n",
			&expected_response, &response->msg);
		return -EIO;
	}

	return 0;
}

static int appletbdrm_send_msg(struct appletbdrm_device *adev, __le32 msg)
{
	struct appletbdrm_msg_simple_request *request;
	int ret;

	request = kzalloc_obj(*request);
	if (!request)
		return -ENOMEM;

	request->header.unk_00 = cpu_to_le16(2);
	request->header.unk_02 = cpu_to_le16(0x1512);
	request->header.size = cpu_to_le32(sizeof(*request) - sizeof(request->header));
	request->msg = msg;
	request->size = request->header.size;

	ret = appletbdrm_send_request(adev, &request->header, sizeof(*request));

	kfree(request);

	return ret;
}

static int appletbdrm_clear_display(struct appletbdrm_device *adev)
{
	return appletbdrm_send_msg(adev, APPLETBDRM_MSG_CLEAR_DISPLAY);
}

static int appletbdrm_signal_readiness(struct appletbdrm_device *adev)
{
	return appletbdrm_send_msg(adev, APPLETBDRM_MSG_SIGNAL_READINESS);
}

static int appletbdrm_get_information(struct appletbdrm_device *adev)
{
	struct appletbdrm_msg_information *info;
	struct drm_device *drm = &adev->drm;
	u8 bits_per_pixel;
	__le32 pixel_format;
	int ret;

	info = kzalloc_obj(*info);
	if (!info)
		return -ENOMEM;

	ret = appletbdrm_send_msg(adev, APPLETBDRM_MSG_GET_INFORMATION);
	if (ret)
		goto free_info;

	ret = appletbdrm_read_response(adev, &info->header, sizeof(*info),
				       APPLETBDRM_MSG_GET_INFORMATION);
	if (ret)
		goto free_info;

	bits_per_pixel = info->bits_per_pixel;
	pixel_format = get_unaligned(&info->pixel_format);

	adev->width = get_unaligned_le32(&info->width);
	adev->height = get_unaligned_le32(&info->height);

	if (bits_per_pixel != APPLETBDRM_BITS_PER_PIXEL) {
		drm_err(drm, "Encountered unexpected bits per pixel value (%d)\n", bits_per_pixel);
		ret = -EINVAL;
		goto free_info;
	}

	if (pixel_format != APPLETBDRM_PIXEL_FORMAT) {
		drm_err(drm, "Encountered unknown pixel format (%p4cl)\n", &pixel_format);
		ret = -EINVAL;
		goto free_info;
	}

free_info:
	kfree(info);

	return ret;
}

static u32 rect_size(struct drm_rect *rect)
{
	return drm_rect_width(rect) * drm_rect_height(rect) *
		(BITS_TO_BYTES(APPLETBDRM_BITS_PER_PIXEL));
}

static int appletbdrm_connector_helper_get_modes(struct drm_connector *connector)
{
	struct appletbdrm_device *adev = drm_to_adev(connector->dev);

	return drm_connector_helper_get_modes_fixed(connector, &adev->mode);
}

static const u32 appletbdrm_primary_plane_formats[] = {
	DRM_FORMAT_BGR888,
	DRM_FORMAT_XRGB8888, /* emulated */
};

static int appletbdrm_primary_plane_helper_begin_fb_access(struct drm_plane *plane,
							   struct drm_plane_state *new_plane_state)
{
	struct appletbdrm_plane_state *appletbdrm_state = to_appletbdrm_plane_state(new_plane_state);
	size_t frames_size = 0;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_rect damage;
	size_t request_size;

	drm_atomic_helper_damage_iter_init(&iter, plane->state, new_plane_state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		size_t frame_size = struct_size((struct appletbdrm_frame *)0,
						buf, rect_size(&damage));

		frames_size = size_add(frames_size, frame_size);
	}

	if (!frames_size)
		return 0;

	request_size = size_add(sizeof(struct appletbdrm_fb_request) +
				sizeof(struct appletbdrm_fb_request_footer),
				frames_size);
	if (request_size > KMALLOC_MAX_SIZE)
		return -ENOMEM;

	request_size = ALIGN(request_size, 16);
	if (request_size > KMALLOC_MAX_SIZE)
		return -ENOMEM;

	/*
	 * request is passed directly to usb_bulk_msg(), so it must come from
	 * physically contiguous DMA-mappable memory rather than vmalloc().
	 */
	appletbdrm_state->request = kzalloc(request_size, GFP_KERNEL);

	if (!appletbdrm_state->request)
		return -ENOMEM;

	appletbdrm_state->response = kzalloc_obj(*appletbdrm_state->response);

	if (!appletbdrm_state->response)
		return -ENOMEM;

	appletbdrm_state->request_size = request_size;
	appletbdrm_state->frames_size = frames_size;

	return drm_gem_begin_shadow_fb_access(plane, new_plane_state);
}

static int appletbdrm_primary_plane_helper_atomic_check(struct drm_plane *plane,
							struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc *new_crtc = new_plane_state->crtc;
	struct drm_crtc_state *new_crtc_state = NULL;
	int ret;

	if (new_crtc)
		new_crtc_state = drm_atomic_get_new_crtc_state(state, new_crtc);

	ret = drm_atomic_helper_check_plane_state(new_plane_state, new_crtc_state,
						  DRM_PLANE_NO_SCALING,
						  DRM_PLANE_NO_SCALING,
						  false, false);
	if (ret)
		return ret;
	else if (!new_plane_state->visible)
		return 0;

	return 0;
}

static int appletbdrm_flush_damage(struct appletbdrm_device *adev,
				   struct drm_plane_state *old_state,
				   struct drm_plane_state *state)
{
	struct appletbdrm_plane_state *appletbdrm_state = to_appletbdrm_plane_state(state);
	struct drm_shadow_plane_state *shadow_plane_state = to_drm_shadow_plane_state(state);
	struct appletbdrm_fb_request_response *response = appletbdrm_state->response;
	struct appletbdrm_fb_request_footer *footer;
	struct drm_atomic_helper_damage_iter iter;
	struct drm_framebuffer *fb = state->fb;
	struct appletbdrm_fb_request *request = appletbdrm_state->request;
	struct drm_device *drm = &adev->drm;
	struct appletbdrm_frame *frame;
	u64 timestamp = ktime_get_ns();
	struct drm_rect damage;
	size_t frames_size = appletbdrm_state->frames_size;
	size_t request_size = appletbdrm_state->request_size;
	int ret;

	if (!frames_size)
		return 0;

	ret = drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE);
	if (ret) {
		drm_err(drm, "Failed to start CPU framebuffer access (%d)\n", ret);
		return ret;
	}

	request->header.unk_00 = cpu_to_le16(2);
	request->header.unk_02 = cpu_to_le16(0x12);
	request->header.unk_04 = cpu_to_le32(9);
	request->header.size = cpu_to_le32(request_size - sizeof(request->header));
	request->unk_10 = cpu_to_le16(1);
	request->msg_id = timestamp;

	frame = (struct appletbdrm_frame *)request->data;

	drm_atomic_helper_damage_iter_init(&iter, old_state, state);
	drm_atomic_for_each_plane_damage(&iter, &damage) {
		struct drm_rect dst_clip = state->dst;
		struct iosys_map dst = IOSYS_MAP_INIT_VADDR(frame->buf);
		u32 buf_size = rect_size(&damage);

		if (!drm_rect_intersect(&dst_clip, &damage))
			continue;

		/*
		 * The coordinates need to be translated to the coordinate
		 * system the device expects, see the comment in
		 * appletbdrm_setup_mode_config
		 */
		frame->begin_x = cpu_to_le16(damage.y1);
		frame->begin_y = cpu_to_le16(adev->height - damage.x2);
		frame->width = cpu_to_le16(drm_rect_height(&damage));
		frame->height = cpu_to_le16(drm_rect_width(&damage));
		frame->buf_size = cpu_to_le32(buf_size);

		switch (fb->format->format) {
		case DRM_FORMAT_XRGB8888:
			drm_fb_xrgb8888_to_bgr888(&dst, NULL, &shadow_plane_state->data[0], fb, &damage, &shadow_plane_state->fmtcnv_state);
			break;
		default:
			drm_fb_memcpy(&dst, NULL, &shadow_plane_state->data[0], fb, &damage);
			break;
		}

		frame = (void *)frame + struct_size(frame, buf, buf_size);
	}

	footer = (struct appletbdrm_fb_request_footer *)&request->data[frames_size];

	footer->unk_0c = cpu_to_le32(0xfffe);
	footer->unk_1c = cpu_to_le32(0x80001);
	footer->unk_34 = cpu_to_le32(0x80002);
	footer->unk_4c = cpu_to_le32(0xffff);
	footer->timestamp = cpu_to_le64(timestamp);

	ret = appletbdrm_send_request(adev, &request->header, request_size);
	if (ret)
		goto end_fb_cpu_access;

	ret = appletbdrm_read_response(adev, &response->header, sizeof(*response),
				       APPLETBDRM_MSG_UPDATE_COMPLETE);
	if (ret)
		goto end_fb_cpu_access;

	if (response->timestamp != footer->timestamp) {
		drm_err(drm, "Response timestamp (%llu) doesn't match request timestamp (%llu)\n",
			le64_to_cpu(response->timestamp), timestamp);
		goto end_fb_cpu_access;
	}

end_fb_cpu_access:
	drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);

	return ret;
}

static void appletbdrm_primary_plane_helper_atomic_update(struct drm_plane *plane,
							  struct drm_atomic_commit *old_state)
{
	struct appletbdrm_device *adev = drm_to_adev(plane->dev);
	struct drm_device *drm = plane->dev;
	struct drm_plane_state *plane_state = plane->state;
	struct drm_plane_state *old_plane_state = drm_atomic_get_old_plane_state(old_state, plane);
	int idx;

	if (!drm_dev_enter(drm, &idx))
		return;

	appletbdrm_flush_damage(adev, old_plane_state, plane_state);

	drm_dev_exit(idx);
}

static void appletbdrm_primary_plane_helper_atomic_disable(struct drm_plane *plane,
							   struct drm_atomic_commit *state)
{
	struct drm_device *dev = plane->dev;
	struct appletbdrm_device *adev = drm_to_adev(dev);
	int idx;

	if (!drm_dev_enter(dev, &idx))
		return;

	appletbdrm_clear_display(adev);

	drm_dev_exit(idx);
}

static struct drm_plane_state *appletbdrm_primary_plane_create_state(struct drm_plane *plane)
{
	struct appletbdrm_plane_state *appletbdrm_state;

	appletbdrm_state = kzalloc_obj(*appletbdrm_state);
	if (!appletbdrm_state)
		return ERR_PTR(-ENOMEM);

	__drm_gem_shadow_plane_state_init(plane, &appletbdrm_state->base);

	return &(&appletbdrm_state->base)->base;
}

static struct drm_plane_state *appletbdrm_primary_plane_duplicate_state(struct drm_plane *plane)
{
	struct drm_shadow_plane_state *new_shadow_plane_state;
	struct appletbdrm_plane_state *appletbdrm_state;

	if (WARN_ON(!plane->state))
		return NULL;

	appletbdrm_state = kzalloc_obj(*appletbdrm_state);
	if (!appletbdrm_state)
		return NULL;

	/* Request and response are not duplicated and are allocated in .atomic_check */
	appletbdrm_state->request = NULL;
	appletbdrm_state->response = NULL;

	appletbdrm_state->request_size = 0;
	appletbdrm_state->frames_size = 0;

	new_shadow_plane_state = &appletbdrm_state->base;

	__drm_gem_duplicate_shadow_plane_state(plane, new_shadow_plane_state);

	return &new_shadow_plane_state->base;
}

static void appletbdrm_primary_plane_destroy_state(struct drm_plane *plane,
						   struct drm_plane_state *state)
{
	struct appletbdrm_plane_state *appletbdrm_state = to_appletbdrm_plane_state(state);

	kfree(appletbdrm_state->request);
	kfree(appletbdrm_state->response);

	__drm_gem_destroy_shadow_plane_state(&appletbdrm_state->base);

	kfree(appletbdrm_state);
}

static const struct drm_plane_helper_funcs appletbdrm_primary_plane_helper_funcs = {
	.begin_fb_access = appletbdrm_primary_plane_helper_begin_fb_access,
	.end_fb_access = drm_gem_end_shadow_fb_access,
	.atomic_check = appletbdrm_primary_plane_helper_atomic_check,
	.atomic_update = appletbdrm_primary_plane_helper_atomic_update,
	.atomic_disable = appletbdrm_primary_plane_helper_atomic_disable,
};

static const struct drm_plane_funcs appletbdrm_primary_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.atomic_create_state = appletbdrm_primary_plane_create_state,
	.atomic_duplicate_state = appletbdrm_primary_plane_duplicate_state,
	.atomic_destroy_state = appletbdrm_primary_plane_destroy_state,
	.destroy = drm_plane_cleanup,
};

static enum drm_mode_status appletbdrm_crtc_helper_mode_valid(struct drm_crtc *crtc,
							  const struct drm_display_mode *mode)
{
	struct appletbdrm_device *adev = drm_to_adev(crtc->dev);

	return drm_crtc_helper_mode_valid_fixed(crtc, mode, &adev->mode);
}

static const struct drm_mode_config_funcs appletbdrm_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static const struct drm_connector_funcs appletbdrm_connector_funcs = {
	.atomic_create_state = drm_atomic_helper_connector_create_state,
	.destroy = drm_connector_cleanup,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
};

static const struct drm_connector_helper_funcs appletbdrm_connector_helper_funcs = {
	.get_modes = appletbdrm_connector_helper_get_modes,
};

static const struct drm_crtc_helper_funcs appletbdrm_crtc_helper_funcs = {
	.mode_valid = appletbdrm_crtc_helper_mode_valid,
};

static const struct drm_crtc_funcs appletbdrm_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.destroy = drm_crtc_cleanup,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_encoder_funcs appletbdrm_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

DEFINE_DRM_GEM_FOPS(appletbdrm_drm_fops);

static const struct drm_driver appletbdrm_drm_driver = {
	DRM_GEM_SHMEM_DRIVER_OPS,
	.name			= "appletbdrm",
	.desc			= "Apple Touch Bar DRM Driver",
	.major			= 1,
	.minor			= 0,
	.driver_features	= DRIVER_MODESET | DRIVER_GEM | DRIVER_ATOMIC,
	.fops			= &appletbdrm_drm_fops,
};

static int appletbdrm_setup_mode_config(struct appletbdrm_device *adev)
{
	struct drm_connector *connector = &adev->connector;
	struct drm_plane *primary_plane;
	struct drm_crtc *crtc;
	struct drm_encoder *encoder;
	struct drm_device *drm = &adev->drm;
	int ret;

	ret = drmm_mode_config_init(drm);
	if (ret) {
		drm_err(drm, "Failed to initialize mode configuration\n");
		return ret;
	}

	primary_plane = &adev->primary_plane;
	ret = drm_universal_plane_init(drm, primary_plane, 0,
				       &appletbdrm_primary_plane_funcs,
				       appletbdrm_primary_plane_formats,
				       ARRAY_SIZE(appletbdrm_primary_plane_formats),
				       NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret) {
		drm_err(drm, "Failed to initialize universal plane object\n");
		return ret;
	}

	drm_plane_helper_add(primary_plane, &appletbdrm_primary_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(primary_plane);

	crtc = &adev->crtc;
	ret = drm_crtc_init_with_planes(drm, crtc, primary_plane, NULL,
					&appletbdrm_crtc_funcs, NULL);
	if (ret) {
		drm_err(drm, "Failed to initialize CRTC object\n");
		return ret;
	}

	drm_crtc_helper_add(crtc, &appletbdrm_crtc_helper_funcs);

	encoder = &adev->encoder;
	ret = drm_encoder_init(drm, encoder, &appletbdrm_encoder_funcs,
			       DRM_MODE_ENCODER_DAC, NULL);
	if (ret) {
		drm_err(drm, "Failed to initialize encoder\n");
		return ret;
	}

	encoder->possible_crtcs = drm_crtc_mask(crtc);

	/*
	 * The coordinate system used by the device is different from the
	 * coordinate system of the framebuffer in that the x and y axes are
	 * swapped, and that the y axis is inverted; so what the device reports
	 * as the height is actually the width of the framebuffer and vice
	 * versa.
	 */
	drm->mode_config.max_width = max(adev->height, DRM_SHADOW_PLANE_MAX_WIDTH);
	drm->mode_config.max_height = max(adev->width, DRM_SHADOW_PLANE_MAX_HEIGHT);
	drm->mode_config.preferred_depth = APPLETBDRM_BITS_PER_PIXEL;
	drm->mode_config.funcs = &appletbdrm_mode_config_funcs;

	adev->mode = (struct drm_display_mode) {
		DRM_MODE_INIT(60, adev->height, adev->width,
			      DRM_MODE_RES_MM(adev->height, 218),
			      DRM_MODE_RES_MM(adev->width, 218))
	};

	ret = drm_connector_init(drm, connector,
				 &appletbdrm_connector_funcs, DRM_MODE_CONNECTOR_USB);
	if (ret) {
		drm_err(drm, "Failed to initialize connector\n");
		return ret;
	}

	drm_connector_helper_add(connector, &appletbdrm_connector_helper_funcs);

	ret = drm_connector_set_panel_orientation(connector,
						  DRM_MODE_PANEL_ORIENTATION_RIGHT_UP);
	if (ret) {
		drm_err(drm, "Failed to set panel orientation\n");
		return ret;
	}

	connector->display_info.non_desktop = true;
	ret = drm_object_property_set_value(&connector->base,
					    drm->mode_config.non_desktop_property, true);
	if (ret) {
		drm_err(drm, "Failed to set non-desktop property\n");
		return ret;
	}

	ret = drm_connector_attach_encoder(connector, encoder);

	if (ret) {
		drm_err(drm, "Failed to attach connector to encoder\n");
		return ret;
	}

	drm_mode_config_reset(drm);

	return 0;
}

static int appletbdrm_probe(struct usb_interface *intf,
			    const struct usb_device_id *id)
{
	struct usb_endpoint_descriptor *bulk_in, *bulk_out;
	struct device *dev = &intf->dev;
	struct appletbdrm_device *adev;
	struct drm_device *drm = NULL;
	struct device *dma_dev;
	int ret;

	ret = usb_find_common_endpoints(intf->cur_altsetting, &bulk_in, &bulk_out, NULL, NULL);
	if (ret) {
		drm_err(drm, "appletbdrm: Failed to find bulk endpoints\n");
		return ret;
	}

	adev = devm_drm_dev_alloc(dev, &appletbdrm_drm_driver, struct appletbdrm_device, drm);
	if (IS_ERR(adev))
		return PTR_ERR(adev);

	adev->in_ep = bulk_in->bEndpointAddress;
	adev->out_ep = bulk_out->bEndpointAddress;

	drm = &adev->drm;

	usb_set_intfdata(intf, adev);

	dma_dev = usb_intf_get_dma_device(intf);
	if (dma_dev) {
		drm_dev_set_dma_dev(drm, dma_dev);
		put_device(dma_dev);
	} else {
		drm_warn(drm, "buffer sharing not supported"); /* not an error */
	}

	ret = appletbdrm_get_information(adev);
	if (ret) {
		drm_err(drm, "Failed to get display information\n");
		return ret;
	}

	ret = appletbdrm_signal_readiness(adev);
	if (ret) {
		drm_err(drm, "Failed to signal readiness\n");
		return ret;
	}

	ret = appletbdrm_setup_mode_config(adev);
	if (ret) {
		drm_err(drm, "Failed to setup mode config\n");
		return ret;
	}

	ret = drm_dev_register(drm, 0);
	if (ret) {
		drm_err(drm, "Failed to register DRM device\n");
		return ret;
	}

	ret = appletbdrm_clear_display(adev);
	if (ret) {
		drm_err(drm, "Failed to clear display\n");
		drm_dev_unregister(drm);
		return ret;
	}

	return 0;
}

static void appletbdrm_disconnect(struct usb_interface *intf)
{
	struct appletbdrm_device *adev = usb_get_intfdata(intf);
	struct drm_device *drm = &adev->drm;

	drm_dev_unplug(drm);
	drm_atomic_helper_shutdown(drm);
}

static void appletbdrm_shutdown(struct usb_interface *intf)
{
	struct appletbdrm_device *adev = usb_get_intfdata(intf);

	/*
	 * The framebuffer needs to be cleared on shutdown since its content
	 * persists across boots
	 */
	drm_atomic_helper_shutdown(&adev->drm);
}

static int appletbdrm_suspend(struct usb_interface *intf, pm_message_t message)
{
	struct appletbdrm_device *adev = usb_get_intfdata(intf);

	return drm_mode_config_helper_suspend(&adev->drm);
}

static int appletbdrm_resume(struct usb_interface *intf)
{
	struct appletbdrm_device *adev = usb_get_intfdata(intf);

	return drm_mode_config_helper_resume(&adev->drm);
}

static int appletbdrm_reset_resume(struct usb_interface *intf)
{
	struct appletbdrm_device *adev = usb_get_intfdata(intf);
	struct drm_device *drm = &adev->drm;
	int ret, resume_ret;

	/*
	 * A reset puts the device back into its initial state, where it
	 * expects the same handshake as during probe. Resume the DRM side
	 * even if the handshake fails, so that the state saved on suspend
	 * is released.
	 */
	ret = appletbdrm_get_information(adev);
	if (ret) {
		drm_err(drm, "Failed to get display information\n");
		goto resume;
	}

	ret = appletbdrm_signal_readiness(adev);
	if (ret)
		drm_err(drm, "Failed to signal readiness\n");

resume:
	resume_ret = drm_mode_config_helper_resume(drm);

	return ret ? ret : resume_ret;
}

static const struct usb_device_id appletbdrm_usb_id_table[] = {
	{ USB_DEVICE_INTERFACE_CLASS(0x05ac, 0x8302, USB_CLASS_AUDIO_VIDEO) },
	{}
};
MODULE_DEVICE_TABLE(usb, appletbdrm_usb_id_table);

static struct usb_driver appletbdrm_usb_driver = {
	.name		= "appletbdrm",
	.probe		= appletbdrm_probe,
	.disconnect	= appletbdrm_disconnect,
	.shutdown	= appletbdrm_shutdown,
	.suspend	= appletbdrm_suspend,
	.resume		= appletbdrm_resume,
	.reset_resume	= appletbdrm_reset_resume,
	.id_table	= appletbdrm_usb_id_table,
};
module_usb_driver(appletbdrm_usb_driver);

MODULE_AUTHOR("Kerem Karabay <kekrby@gmail.com>");
MODULE_DESCRIPTION("Apple Touch Bar DRM Driver");
MODULE_LICENSE("GPL");

#if IS_REACHABLE(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/test.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/mm.h>

struct appletbdrm_test_dmabuf_ctx {
	int begin_ret;
	unsigned int begin_calls;
	unsigned int end_calls;
};

static struct appletbdrm_test_dmabuf_ctx *appletbdrm_test_dmabuf;

static int appletbdrm_test_dmabuf_begin(struct dma_buf *dmabuf,
					enum dma_data_direction dir)
{
	appletbdrm_test_dmabuf->begin_calls++;
	return appletbdrm_test_dmabuf->begin_ret;
}

static int appletbdrm_test_dmabuf_end(struct dma_buf *dmabuf,
				      enum dma_data_direction dir)
{
	appletbdrm_test_dmabuf->end_calls++;
	return 0;
}

static const struct dma_buf_ops appletbdrm_test_dmabuf_ops = {
	.begin_cpu_access = appletbdrm_test_dmabuf_begin,
	.end_cpu_access = appletbdrm_test_dmabuf_end,
};

static void appletbdrm_test_flush_damage_begin_cpu_access_error(struct kunit *test)
{
	struct appletbdrm_test_dmabuf_ctx dmabuf_ctx = {
		.begin_ret = -EIO,
	};
	struct drm_format_info fmt = {
		.num_planes = 1,
	};
	struct dma_buf *dmabuf;
	struct dma_resv *resv;
	struct dma_buf_attachment *attach;
	struct drm_gem_object *obj;
	struct drm_framebuffer *fb;
	struct appletbdrm_device *adev;
	struct appletbdrm_plane_state *old_state;
	struct appletbdrm_plane_state *state;
	int ret;

	dmabuf = kunit_kzalloc(test, sizeof(*dmabuf), GFP_KERNEL);
	resv = kunit_kzalloc(test, sizeof(*resv), GFP_KERNEL);
	attach = kunit_kzalloc(test, sizeof(*attach), GFP_KERNEL);
	obj = kunit_kzalloc(test, sizeof(*obj), GFP_KERNEL);
	fb = kunit_kzalloc(test, sizeof(*fb), GFP_KERNEL);
	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	old_state = kunit_kzalloc(test, sizeof(*old_state), GFP_KERNEL);
	state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, dmabuf && resv && attach && obj && fb && adev &&
			  old_state && state);

	dma_resv_init(resv);
	dmabuf->ops = &appletbdrm_test_dmabuf_ops;
	dmabuf->resv = resv;
	attach->dmabuf = dmabuf;
	obj->import_attach = attach;
	fb->format = &fmt;
	fb->obj[0] = obj;
	state->base.base.fb = fb;
	state->frames_size = 16;
	appletbdrm_test_dmabuf = &dmabuf_ctx;

	ret = appletbdrm_flush_damage(adev, &old_state->base.base, &state->base.base);
	dma_resv_fini(resv);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, dmabuf_ctx.begin_calls, 1U);
	KUNIT_EXPECT_EQ(test, dmabuf_ctx.end_calls, 0U);
}

struct appletbdrm_test_usb_ctx {
	int fail_msg;
	unsigned int send_calls;
	unsigned int read_calls;
};

static int appletbdrm_test_send_request_stub(struct appletbdrm_device *adev,
					     struct appletbdrm_msg_request_header *request,
					     size_t size)
{
	struct kunit *test = kunit_get_current_test();
	struct appletbdrm_test_usb_ctx *ctx = test->priv;
	struct appletbdrm_msg_simple_request *simple =
		container_of(request, struct appletbdrm_msg_simple_request, header);

	ctx->send_calls++;
	if (size == sizeof(*simple) && le32_to_cpu(simple->msg) == ctx->fail_msg)
		return -EIO;
	return 0;
}

static int appletbdrm_test_read_response_stub(struct appletbdrm_device *adev,
					      struct appletbdrm_msg_response_header *response,
					      size_t size, __le32 expected_response)
{
	struct kunit *test = kunit_get_current_test();
	struct appletbdrm_test_usb_ctx *ctx = test->priv;

	ctx->read_calls++;
	if (expected_response == APPLETBDRM_MSG_GET_INFORMATION &&
	    size == sizeof(struct appletbdrm_msg_information)) {
		struct appletbdrm_msg_information *info =
			container_of(response, struct appletbdrm_msg_information, header);

		info->header.msg = expected_response;
		put_unaligned_le32(60, &info->width);
		put_unaligned_le32(2008, &info->height);
		info->bits_per_pixel = APPLETBDRM_BITS_PER_PIXEL;
		put_unaligned(APPLETBDRM_PIXEL_FORMAT, &info->pixel_format);
		return 0;
	}
	return -EIO;
}

static void appletbdrm_test_get_information_send_error(struct kunit *test)
{
	struct appletbdrm_test_usb_ctx ctx = {
		.fail_msg = le32_to_cpu(APPLETBDRM_MSG_GET_INFORMATION),
	};
	struct appletbdrm_device *adev;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adev);

	test->priv = &ctx;
	kunit_activate_static_stub(test, appletbdrm_send_request,
				   appletbdrm_test_send_request_stub);
	kunit_activate_static_stub(test, appletbdrm_read_response,
				   appletbdrm_test_read_response_stub);

	ret = appletbdrm_get_information(adev);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, ctx.send_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.read_calls, 0U);
	KUNIT_EXPECT_EQ(test, adev->width, 0U);
	KUNIT_EXPECT_EQ(test, adev->height, 0U);
}

static void appletbdrm_test_udev_release(struct device *dev)
{
	kfree(container_of(dev, struct usb_device, dev));
}

static void appletbdrm_test_intf_release(struct device *dev)
{
	kfree(container_of(dev, struct usb_interface, dev));
}

static void appletbdrm_test_unregister_dev(void *data)
{
	device_unregister(data);
}

static void appletbdrm_test_probe_clear_display_error_unregisters(struct kunit *test)
{
	struct appletbdrm_test_usb_ctx ctx = {
		.fail_msg = le32_to_cpu(APPLETBDRM_MSG_CLEAR_DISPLAY),
	};
	struct usb_host_endpoint eps[2] = {};
	struct usb_host_interface alt = {};
	struct usb_device *udev;
	struct usb_interface *intf;
	struct appletbdrm_device *adev;
	int ret;

	udev = kzalloc_obj(*udev);
	KUNIT_ASSERT_NOT_NULL(test, udev);
	dev_set_name(&udev->dev, "appletbdrm-test-udev");
	udev->dev.release = appletbdrm_test_udev_release;
	ret = device_register(&udev->dev);
	if (ret) {
		put_device(&udev->dev);
		KUNIT_FAIL_AND_ABORT(test, "device_register(udev) failed: %d", ret);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, appletbdrm_test_unregister_dev,
							&udev->dev), 0);

	intf = kzalloc_obj(*intf);
	KUNIT_ASSERT_NOT_NULL(test, intf);
	intf->dev.parent = &udev->dev;
	dev_set_name(&intf->dev, "appletbdrm-test-intf");
	intf->dev.release = appletbdrm_test_intf_release;
	ret = device_register(&intf->dev);
	if (ret) {
		put_device(&intf->dev);
		KUNIT_FAIL_AND_ABORT(test, "device_register(intf) failed: %d", ret);
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, appletbdrm_test_unregister_dev,
							&intf->dev), 0);

	eps[0].desc.bLength = USB_DT_ENDPOINT_SIZE;
	eps[0].desc.bDescriptorType = USB_DT_ENDPOINT;
	eps[0].desc.bEndpointAddress = USB_DIR_IN | 1;
	eps[0].desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	eps[1].desc.bLength = USB_DT_ENDPOINT_SIZE;
	eps[1].desc.bDescriptorType = USB_DT_ENDPOINT;
	eps[1].desc.bEndpointAddress = USB_DIR_OUT | 2;
	eps[1].desc.bmAttributes = USB_ENDPOINT_XFER_BULK;
	alt.desc.bNumEndpoints = ARRAY_SIZE(eps);
	alt.endpoint = eps;
	intf->cur_altsetting = &alt;

	test->priv = &ctx;
	kunit_activate_static_stub(test, appletbdrm_send_request,
				   appletbdrm_test_send_request_stub);
	kunit_activate_static_stub(test, appletbdrm_read_response,
				   appletbdrm_test_read_response_stub);

	ret = appletbdrm_probe(intf, &appletbdrm_usb_id_table[0]);
	KUNIT_EXPECT_EQ(test, ret, -EIO);

	adev = usb_get_intfdata(intf);
	KUNIT_ASSERT_NOT_NULL(test, adev);
	KUNIT_EXPECT_FALSE(test, adev->drm.registered);
	if (adev->drm.registered)
		drm_dev_unregister(&adev->drm);
}

struct appletbdrm_test_bulk_step {
	int ret;
	int actual_len;
	__le32 msg;
	bool write_msg;
};

struct appletbdrm_test_bulk_ctx {
	const struct appletbdrm_test_bulk_step *steps;
	unsigned int num_steps;
	unsigned int calls;
};

static int appletbdrm_test_usb_bulk_msg_stub(struct usb_device *udev,
					     unsigned int pipe, void *data,
					     int len, int *actual_length,
					     int timeout)
{
	struct kunit *test = kunit_get_current_test();
	struct appletbdrm_test_bulk_ctx *ctx = test->priv;
	const struct appletbdrm_test_bulk_step *step;

	if (ctx->calls >= ctx->num_steps)
		return -EIO;

	step = &ctx->steps[ctx->calls++];
	*actual_length = step->actual_len;
	if (step->write_msg && len >= (int)sizeof(struct appletbdrm_msg_response_header)) {
		struct appletbdrm_msg_response_header *hdr = data;

		hdr->msg = step->msg;
	} else if (step->actual_len > 0 && step->actual_len <= len) {
		memset(data, 0, step->actual_len);
	}

	return step->ret;
}

static void appletbdrm_test_read_response_short_read(struct kunit *test)
{
	static const struct appletbdrm_test_bulk_step stale_retry_steps[] = {
		{
			.ret = 0,
			.actual_len = sizeof(struct appletbdrm_msg_response_header),
			.msg = APPLETBDRM_MSG_SIGNAL_READINESS,
			.write_msg = true,
		},
		{
			.ret = 0,
			.actual_len = 4,
			.write_msg = false,
		},
	};
	static const struct appletbdrm_test_bulk_step zlp_steps[] = {
		{
			.ret = 0,
			.actual_len = 0,
			.write_msg = false,
		},
		{
			.ret = 0,
			.actual_len = 0,
			.write_msg = false,
		},
	};
	static const struct appletbdrm_test_bulk_step valid_retry_steps[] = {
		{
			.ret = 0,
			.actual_len = sizeof(struct appletbdrm_msg_response_header),
			.msg = APPLETBDRM_MSG_SIGNAL_READINESS,
			.write_msg = true,
		},
		{
			.ret = 0,
			.actual_len = sizeof(struct appletbdrm_fb_request_response),
			.msg = APPLETBDRM_MSG_UPDATE_COMPLETE,
			.write_msg = true,
		},
	};
	struct appletbdrm_test_bulk_ctx ctx;
	struct appletbdrm_fb_request_response resp = {};
	struct appletbdrm_device *adev;
	struct usb_interface *intf;
	struct usb_device *udev;
	int ret;

	udev = kunit_kzalloc(test, sizeof(*udev), GFP_KERNEL);
	intf = kunit_kzalloc(test, sizeof(*intf), GFP_KERNEL);
	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, udev && intf && adev);

	intf->dev.parent = &udev->dev;
	adev->drm.dev = &intf->dev;
	adev->in_ep = 1;

	kunit_activate_static_stub(test, appletbdrm_usb_bulk_msg,
				   appletbdrm_test_usb_bulk_msg_stub);

	/* Short read after SIGNAL_READINESS must not inspect stale msg field. */
	ctx = (struct appletbdrm_test_bulk_ctx) {
		.steps = stale_retry_steps,
		.num_steps = ARRAY_SIZE(stale_retry_steps),
	};
	test->priv = &ctx;
	ret = appletbdrm_read_response(adev, &resp.header, sizeof(resp),
				       APPLETBDRM_MSG_UPDATE_COMPLETE);
	KUNIT_EXPECT_EQ(test, ret, -EBADMSG);
	KUNIT_EXPECT_EQ(test, ctx.calls, 2U);

	/* 0-byte read must not inspect pre-existing buffer contents or retry. */
	resp.header.msg = APPLETBDRM_MSG_SIGNAL_READINESS;
	ctx = (struct appletbdrm_test_bulk_ctx) {
		.steps = zlp_steps,
		.num_steps = ARRAY_SIZE(zlp_steps),
	};
	test->priv = &ctx;
	ret = appletbdrm_read_response(adev, &resp.header, sizeof(resp),
				       APPLETBDRM_MSG_UPDATE_COMPLETE);
	KUNIT_EXPECT_EQ(test, ret, -EBADMSG);
	KUNIT_EXPECT_EQ(test, ctx.calls, 1U);

	/* Valid header-sized SIGNAL_READINESS followed by full response succeeds. */
	memset(&resp, 0, sizeof(resp));
	ctx = (struct appletbdrm_test_bulk_ctx) {
		.steps = valid_retry_steps,
		.num_steps = ARRAY_SIZE(valid_retry_steps),
	};
	test->priv = &ctx;
	ret = appletbdrm_read_response(adev, &resp.header, sizeof(resp),
				       APPLETBDRM_MSG_UPDATE_COMPLETE);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, ctx.calls, 2U);
}

static void appletbdrm_test_begin_fb_access_no_vmalloc(struct kunit *test)
{
	struct drm_format_info fmt = {
		.num_planes = 0,
	};
	struct appletbdrm_device *adev;
	struct drm_property *prop;
	struct drm_object_properties *props;
	struct drm_crtc *crtc;
	struct drm_framebuffer *fb;
	struct drm_plane *plane;
	struct appletbdrm_plane_state *old_state;
	struct appletbdrm_plane_state *new_state;
	u32 oversized_h;
	int ret;

	adev = kunit_kzalloc(test, sizeof(*adev), GFP_KERNEL);
	prop = kunit_kzalloc(test, sizeof(*prop), GFP_KERNEL);
	props = kunit_kzalloc(test, sizeof(*props), GFP_KERNEL);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	fb = kunit_kzalloc(test, sizeof(*fb), GFP_KERNEL);
	plane = kunit_kzalloc(test, sizeof(*plane), GFP_KERNEL);
	old_state = kunit_kzalloc(test, sizeof(*old_state), GFP_KERNEL);
	new_state = kunit_kzalloc(test, sizeof(*new_state), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, adev && prop && props && crtc && fb && plane &&
			  old_state && new_state);

	prop->base.id = 1;
	adev->drm.mode_config.prop_fb_damage_clips = prop;
	props->count = 1;
	props->properties[0] = prop;

	fb->format = &fmt;
	plane->dev = &adev->drm;
	plane->base.properties = props;
	plane->state = &old_state->base.base;
	old_state->base.base.plane = plane;
	new_state->base.base.plane = plane;
	new_state->base.base.crtc = crtc;
	new_state->base.base.fb = fb;
	new_state->base.base.visible = true;

	/* Normal Touch Bar full frame (60x2008) must be kmalloc / DMA-mappable. */
	new_state->base.base.src_w = 60U << 16;
	new_state->base.base.src_h = 2008U << 16;
	new_state->base.base.src.x2 = 60 << 16;
	new_state->base.base.src.y2 = 2008 << 16;

	ret = appletbdrm_primary_plane_helper_begin_fb_access(plane,
							      &new_state->base.base);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_NOT_NULL(test, new_state->request);
	KUNIT_EXPECT_FALSE(test, new_state->request &&
			   is_vmalloc_addr(new_state->request));
	kvfree(new_state->request);
	kfree(new_state->response);
	new_state->request = NULL;
	new_state->response = NULL;
	new_state->request_size = 0;
	new_state->frames_size = 0;

	/* Oversized damage (> KMALLOC_MAX_SIZE) must fail, never return vmalloc. */
	oversized_h = (KMALLOC_MAX_SIZE / (3 * 1024)) + 64;
	new_state->base.base.src_w = 1024U << 16;
	new_state->base.base.src_h = oversized_h << 16;
	new_state->base.base.src.x2 = 1024 << 16;
	new_state->base.base.src.y2 = oversized_h << 16;

	ret = appletbdrm_primary_plane_helper_begin_fb_access(plane,
							      &new_state->base.base);
	KUNIT_EXPECT_EQ(test, ret, -ENOMEM);
	KUNIT_EXPECT_FALSE(test, new_state->request &&
			   is_vmalloc_addr(new_state->request));
	KUNIT_EXPECT_NULL(test, new_state->request);
	kvfree(new_state->request);
	kfree(new_state->response);
}

static struct kunit_case appletbdrm_test_cases[] = {
	KUNIT_CASE(appletbdrm_test_flush_damage_begin_cpu_access_error),
	KUNIT_CASE(appletbdrm_test_get_information_send_error),
	KUNIT_CASE(appletbdrm_test_probe_clear_display_error_unregisters),
	KUNIT_CASE(appletbdrm_test_read_response_short_read),
	KUNIT_CASE(appletbdrm_test_begin_fb_access_no_vmalloc),
	{}
};

static struct kunit_suite appletbdrm_test_suite = {
	.name = "appletbdrm",
	.test_cases = appletbdrm_test_cases,
};

kunit_test_suite(appletbdrm_test_suite);
#endif
