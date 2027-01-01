// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2023 */

#include <kunit/static_stub.h>
#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "afk.h"
#include "dcp.h"
#include "dcpext_mode.h"
#include "ibootep.h"

/* m1n1 src/dcp_iboot.c: iBoot commands have their own wrapper inside EPIC. */
#define IBOOT_QUERY_RX_SIZE 0x4000
#define IBOOT_MODE_SIZE 24
/* The mode the query selects: 3840x2160, see iboot_pattern_timing_rank(). */
#define IBOOT_PATTERN_WIDTH 3840
#define IBOOT_PATTERN_HEIGHT 2160

enum iboot_query_op {
	IBOOT_SET_SURFACE = 1,
	IBOOT_SET_POWER = 2,
	IBOOT_GET_HPD = 3,
	IBOOT_GET_TIMING_MODES = 4,
	IBOOT_GET_COLOR_MODES = 5,
	IBOOT_SET_MODE = 6,
};

/* Packed layouts from m1n1 src/dcp_iboot.h and swap_set_layer_cmd_v13_3. */
struct iboot_plane {
	__le32 unk1;
	__le64 addr;
	__le32 tile_size;
	__le32 stride;
	__le32 unk2[4];
	__le32 addr_format;
	__le32 unk3;
} __packed;

struct iboot_layer {
	struct iboot_plane planes[3];
	__le32 unk;
	__le32 plane_count;
	__le32 width;
	__le32 height;
	__le32 surface_format;
	__le32 colorspace;
	__le32 eotf;
	u8 transform;
	u8 padding[3];
} __packed;

struct iboot_swap_layer_v13_3 {
	__le32 unk;
	__le32 layer_id;
	struct iboot_layer layer;
	__le32 unk3;
	__le32 unk4;
	__le32 src[4];
	__le32 dst[4];
	__le32 unk2;
} __packed;

static_assert(sizeof(struct iboot_plane) == 44);
static_assert(sizeof(struct iboot_layer) == 164);
static_assert(sizeof(struct iboot_swap_layer_v13_3) == 216);

struct iboot_query {
	struct apple_epic_service *service;
	struct work_struct work;
	atomic_t busy;
	bool stopping;
	bool timing_valid;
	bool color_valid;
	/* Preserve the exact queried records, including firmware-owned padding. */
	u8 timing[IBOOT_MODE_SIZE];
	u8 color[IBOOT_MODE_SIZE];
};

/* Small wire helpers kept separate so malformed replies can be host-tested. */
static int iboot_build_query(u32 op, __le32 request[4])
{
	if (op < IBOOT_GET_HPD || op > IBOOT_GET_COLOR_MODES)
		return -EINVAL;
	request[0] = cpu_to_le32(op);
	request[1] = cpu_to_le32(16);
	request[2] = 0;
	request[3] = 0;
	return 0;
}

static int iboot_reply_payload(const u8 *reply, size_t capacity, u32 op,
			       const u8 **payload, size_t *size)
{
	u32 length;

	if (capacity < 8 || get_unaligned_le32(reply) != op)
		return -EPROTO;
	length = get_unaligned_le32(reply + 4);
	if (length < 8 || length > capacity)
		return -EPROTO;
	*payload = reply + 8;
	*size = length - 8;
	return 0;
}

static int iboot_parse_hpd(const u8 *payload, size_t size, bool *hpd,
			   u32 *timings, u32 *colors)
{
	if (size < 12 || payload[0] > 1)
		return -EPROTO;
	*hpd = payload[0];
	*timings = get_unaligned_le32(payload + 4);
	*colors = get_unaligned_le32(payload + 8);
	/* A complete mode list must fit the fixed, bounded reply buffer. */
	if (*timings > (IBOOT_QUERY_RX_SIZE - 12) / IBOOT_MODE_SIZE ||
	    *colors > (IBOOT_QUERY_RX_SIZE - 12) / IBOOT_MODE_SIZE)
		return -EOVERFLOW;
	return 0;
}

/* A mode list: a count, then as many 24-byte records. */
static int iboot_parse_mode_count(const u8 *payload, size_t size, u32 *count)
{
	if (size < 4)
		return -EPROTO;
	*count = get_unaligned_le32(payload);
	if (*count > (size - 4) / IBOOT_MODE_SIZE)
		return -EPROTO;
	return 0;
}

static int iboot_parse_modes(const u8 *payload, size_t size, u32 *count)
{
	u32 i;
	int ret;

	ret = iboot_parse_mode_count(payload, size, count);
	if (ret)
		return ret;
	for (i = 0; i < *count; i++)
		if (get_unaligned_le32(payload + 4 + i * IBOOT_MODE_SIZE) > 1)
			return -EPROTO;
	return 0;
}

/*
 * 3840x2160 timings the mode query selects, best first: the reduced-blanking
 * 59.9966 Hz timing seen through TB3 docks, then the standard 59.94 Hz and 60 Hz
 * timings that monitors report over faster USB4 links. 59.94 Hz comes before
 * 60 Hz because firmware can resolve "60 Hz" to a DSC timing on 4K120 monitors,
 * and DSC output does not yet produce a picture on this path. Returns 0 for
 * anything else.
 */
static int iboot_pattern_timing_rank(const u8 *mode)
{
	static const u32 fps[] = { 0x003bff23U, 0x003bf0a8U, 0x003c0000U };
	u32 i;

	if (get_unaligned_le32(mode + 4) != IBOOT_PATTERN_WIDTH ||
	    get_unaligned_le32(mode + 8) != IBOOT_PATTERN_HEIGHT)
		return 0;
	for (i = 0; i < ARRAY_SIZE(fps); i++)
		if (get_unaligned_le32(mode + 12) == fps[i])
			return ARRAY_SIZE(fps) - i;
	return 0;
}

static bool iboot_pattern_mode(u32 op, const u8 *mode)
{
	if (get_unaligned_le32(mode) != 1)
		return false;
	if (op == IBOOT_GET_TIMING_MODES)
		return iboot_pattern_timing_rank(mode) > 0;
	if (op == IBOOT_GET_COLOR_MODES)
		return get_unaligned_le32(mode + 4) == 1 && /* BT.601/709 */
		       get_unaligned_le32(mode + 8) == 1 && /* SDR */
		       get_unaligned_le32(mode + 12) == 1 && /* RGB */
		       get_unaligned_le32(mode + 16) == 32;
	return false;
}

static int iboot_build_pattern_request(u32 op, const void *data, size_t data_size,
				       u8 *request, size_t capacity, size_t *size)
{
	size_t expected;

	switch (op) {
	case 1: /* SetSurface */
		expected = sizeof(struct iboot_layer);
		break;
	case 2: expected = 1; break; /* SetPower */
	case 3 ... 5: /* GetHPD, GetTimingModes, GetColorModes */
		expected = 0;
		break;
	case 6: expected = 2 * IBOOT_MODE_SIZE; break; /* SetMode */
	case 15: expected = 0; break; /* SwapBegin */
	case 16: expected = sizeof(struct iboot_swap_layer_v13_3); break;
	case 18: expected = 12; break; /* SwapEnd */
	case 19: /* SwapWait */
		expected = 16;
		break;
	default: return -EINVAL;
	}
	if (data_size != expected || capacity < 16 + expected ||
	    (expected && !data))
		return -EINVAL;
	memset(request, 0, 16 + expected);
	put_unaligned_le32(op, request);
	put_unaligned_le32(16 + expected, request + 4);
	if (expected)
		memcpy(request + 16, data, expected);
	*size = 16 + expected;
	return 0;
}

static int iboot_read_query(struct iboot_query *query, u32 op, u8 *reply,
			    const u8 **payload, size_t *size)
{
	struct apple_epic_service *service = query->service;
	__le32 request[4];
	u32 retcode = 0;
	int ret;

	if (READ_ONCE(query->stopping) || READ_ONCE(service->torndown))
		return -ENODEV;
	ret = iboot_build_query(op, request);
	if (ret)
		return ret;
	memset(reply, 0, IBOOT_QUERY_RX_SIZE);
	ret = afk_send_command(service, EPIC_SUBTYPE_STD_SERVICE, request,
			       sizeof(request), reply, IBOOT_QUERY_RX_SIZE, &retcode);
	if (ret)
		return ret;
	if (retcode) {
		dev_warn(service->ep->dcp->dev, "iBoot query %u returned %#x\n", op, retcode);
		return -EIO;
	}
	ret = iboot_reply_payload(reply, IBOOT_QUERY_RX_SIZE, op, payload, size);
	if (ret)
		dev_warn(service->ep->dcp->dev,
			 "iBoot query %u malformed header: opcode=%#x length=%#x\n",
			 op, get_unaligned_le32(reply), get_unaligned_le32(reply + 4));
	return ret;
}

static int iboot_log_modes(struct iboot_query *query, u32 op, u8 *reply)
{
	struct device *dev = query->service->ep->dcp->dev;
	const u8 *payload;
	size_t size;
	u32 count, i, selected = U32_MAX;
	int ret;

	ret = iboot_read_query(query, op, reply, &payload, &size);
	if (ret)
		return ret;
	ret = iboot_parse_modes(payload, size, &count);
	if (ret)
		return ret;
	for (i = 0; i < count; i++) {
		const u8 *mode = payload + 4 + i * IBOOT_MODE_SIZE;
		int rank;

		if (!iboot_pattern_mode(op, mode))
			continue;
		if (op == IBOOT_GET_TIMING_MODES) {
			/* Best rank wins; among equals the last, since the monitor's own
			 * timings follow the firmware's fixed list. */
			rank = iboot_pattern_timing_rank(mode);
			if (selected != U32_MAX &&
			    rank < iboot_pattern_timing_rank(query->timing))
				continue;
			memcpy(query->timing, mode, IBOOT_MODE_SIZE);
			query->timing_valid = true;
			selected = i;
			continue;
		}
		memcpy(query->color, mode, IBOOT_MODE_SIZE);
		query->color_valid = true;
		selected = i;
		break;
	}
	dev_info(dev, "iBoot %s modes: %u\n",
		 op == IBOOT_GET_TIMING_MODES ? "timing" : "color", count);
	/* Count is bounded by the validated reply length, at most 682 records. */
	for (i = 0; i < count; i++) {
		const u8 *mode = payload + 4 + i * IBOOT_MODE_SIZE;
		u32 valid = get_unaligned_le32(mode);

		dev_info(dev, "iBoot mode op=%u index=%u selected=%u raw24=%*phN\n",
			 op, i, i == selected, IBOOT_MODE_SIZE, mode);

		if (op == IBOOT_GET_TIMING_MODES) {
			u32 fps = get_unaligned_le32(mode + 12);

			dev_info(dev, "iBoot timing %u: valid=%u %ux%u fps=%u.%04u rawfps=%#x\n",
				 i, valid, get_unaligned_le32(mode + 4),
				 get_unaligned_le32(mode + 8), fps >> 16,
				 ((fps & 0xffff) * 10000) >> 16, fps);
		} else {
			dev_info(dev, "iBoot color %u: valid=%u colorimetry=%u eotf=%u encoding=%u bpp=%u\n",
				 i, valid, get_unaligned_le32(mode + 4),
				 get_unaligned_le32(mode + 8), get_unaligned_le32(mode + 12),
				 get_unaligned_le32(mode + 16));
		}
	}
	return 0;
}

static int iboot_refresh_modes(struct iboot_query *query, u8 *reply)
{
	struct device *dev = query->service->ep->dcp->dev;
	const u8 *payload;
	size_t size;
	u32 timings, colors;
	bool hpd;
	int ret;

	query->timing_valid = false;
	query->color_valid = false;
	ret = iboot_read_query(query, IBOOT_GET_HPD, reply, &payload, &size);
	if (ret)
		return ret;
	ret = iboot_parse_hpd(payload, size, &hpd, &timings, &colors);
	if (ret)
		return ret;
	dev_info(dev, "iBoot HPD=%u timing-count=%u color-count=%u\n", hpd, timings, colors);
	if (!hpd)
		return -ENOLINK;
	ret = iboot_log_modes(query, IBOOT_GET_TIMING_MODES, reply);
	if (!ret)
		ret = iboot_log_modes(query, IBOOT_GET_COLOR_MODES, reply);
	return ret;
}

static void iboot_query_work(struct work_struct *work)
{
	struct iboot_query *query = container_of(work, struct iboot_query, work);
	struct device *dev = query->service->ep->dcp->dev;
	u8 *reply;
	int ret;

	reply = kzalloc(IBOOT_QUERY_RX_SIZE, GFP_KERNEL);
	if (!reply) {
		ret = -ENOMEM;
		goto done;
	}
	ret = iboot_refresh_modes(query, reply);
	kfree(reply);
done:
	if (ret && ret != -ENOLINK)
		dev_warn(dev, "iBoot mode query failed: %d\n", ret);
	atomic_set_release(&query->busy, 0);
}

static struct iboot_query *iboot_find_query(struct apple_dcp *dcp)
{
	struct apple_dcp_afkep *ep = READ_ONCE(dcp->ibootep);
	u32 i;

	if ((!dcp->external && !dcp_is_iboot(dcp)) || IS_ERR_OR_NULL(ep))
		return ERR_PTR(-ENODEV);
	for (i = 0; i < AFK_MAX_CHANNEL; i++) {
		struct iboot_query *query = smp_load_acquire(&ep->services[i].cookie);

		if (!query)
			continue;
		if (READ_ONCE(query->stopping) || READ_ONCE(query->service->torndown))
			return ERR_PTR(-ENODEV);
		return query;
	}
	return ERR_PTR(-EAGAIN);
}

bool ibootep_is_ready(struct apple_dcp *dcp)
{
	return !IS_ERR(iboot_find_query(dcp));
}

int ibootep_query_modes(struct apple_dcp *dcp)
{
	struct iboot_query *query = iboot_find_query(dcp);

	if (IS_ERR(query))
		return PTR_ERR(query);
	if (atomic_cmpxchg(&query->busy, 0, 1))
		return -EBUSY;
	/* AFK replies run on ep->wq; waiting on that same queue deadlocks. */
	if (!queue_work(system_dfl_wq, &query->work)) {
		atomic_set_release(&query->busy, 0);
		return -ENODEV;
	}
	return 0;
}

/*
 * One display command of the iBoot interface, with its reply payload copied
 * to @out (at least @min_size bytes of it; returns the bytes copied), or a
 * setter if @out is NULL. On AFKv2 the setters answer with a transport
 * status alone: given a reply buffer, the firmware copies an empty reply
 * into it and asserts, so they go out without one. Only the reply's own
 * length is checked, not that its first word repeats @op.
 */
static int iboot_command(struct apple_dcp *dcp, u32 op, const void *data,
			 size_t size, void *out, size_t out_size, size_t min_size)
{
	struct iboot_query *query = iboot_find_query(dcp);
	u8 request[16 + sizeof(struct iboot_swap_layer_v13_3)];
	size_t len, received = 0;
	u32 retcode = 0, reply_len;
	u8 *reply = NULL;
	int ret;

	if (IS_ERR(query))
		return PTR_ERR(query);
	ret = iboot_build_pattern_request(op, data, size, request,
					  sizeof(request), &len);
	if (ret)
		return ret;
	if (out || !query->service->ep->wire_v2) {
		reply = kzalloc(IBOOT_QUERY_RX_SIZE, GFP_KERNEL);
		if (!reply)
			return -ENOMEM;
	}
	ret = afk_send_command_len(query->service, EPIC_SUBTYPE_STD_SERVICE,
				   request, len, reply,
				   reply ? IBOOT_QUERY_RX_SIZE : 0, &retcode,
				   &received);
	if (!ret && retcode) {
		dev_dbg(dcp->dev, "iBoot command %u returned %#x\n", op, retcode);
		ret = -EIO;
	}
	if (ret || !out)
		goto out;
	reply_len = received >= 8 ? get_unaligned_le32(reply + 4) : 0;
	if (reply_len < 8 || reply_len > received || reply_len - 8 < min_size) {
		dev_err(dcp->dev, "iBoot: bad response length for command %u\n", op);
		ret = -EPROTO;
		goto out;
	}
	ret = min_t(size_t, reply_len - 8, out_size);
	memcpy(out, reply + 8, ret);
out:
	kfree(reply);
	return ret;
}

int ibootep_set_power(struct apple_dcp *dcp, bool on)
{
	u8 power = on;

	return iboot_command(dcp, IBOOT_SET_POWER, &power, sizeof(power), NULL,
			     0, 0);
}

int ibootep_get_hpd(struct apple_dcp *dcp, u32 *timings, u32 *colors)
{
	u8 payload[12];
	u32 timing_count, color_count;
	bool hpd;
	int ret;

	ret = iboot_command(dcp, IBOOT_GET_HPD, NULL, 0, payload, sizeof(payload),
			    sizeof(payload));
	if (ret >= 0)
		ret = iboot_parse_hpd(payload, ret, &hpd, &timing_count,
				      &color_count);
	if (ret)
		return ret;
	if (timings)
		*timings = timing_count;
	if (colors)
		*colors = color_count;
	return hpd;
}

static int iboot_get_modes(struct apple_dcp *dcp, u32 op, void **modes,
			   unsigned int *count)
{
	u32 n;
	u8 *buf;
	int ret;

	buf = kzalloc(IBOOT_QUERY_RX_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	ret = iboot_command(dcp, op, NULL, 0, buf, IBOOT_QUERY_RX_SIZE, 4);
	if (ret >= 0)
		ret = iboot_parse_mode_count(buf, ret, &n);
	if (!ret) {
		*modes = kmemdup(buf + 4, n * IBOOT_MODE_SIZE, GFP_KERNEL);
		if (*modes)
			*count = n;
		else
			ret = -ENOMEM;
	}
	kfree(buf);
	return ret;
}

int ibootep_get_timing_modes(struct apple_dcp *dcp,
			     struct iboot_timing_mode **modes,
			     unsigned int *count)
{
	return iboot_get_modes(dcp, IBOOT_GET_TIMING_MODES, (void **)modes, count);
}

int ibootep_get_color_modes(struct apple_dcp *dcp,
			    struct iboot_color_mode **modes, unsigned int *count)
{
	return iboot_get_modes(dcp, IBOOT_GET_COLOR_MODES, (void **)modes, count);
}

int ibootep_set_mode(struct apple_dcp *dcp, const struct iboot_timing_mode *timing,
		     const struct iboot_color_mode *color)
{
	struct {
		struct iboot_timing_mode timing;
		struct iboot_color_mode color;
	} __packed mode = { *timing, *color };

	return iboot_command(dcp, IBOOT_SET_MODE, &mode, sizeof(mode), NULL, 0, 0);
}

static struct iboot_layer iboot_make_layer(u64 iova, u32 width, u32 height, u32 stride, bool hdr)
{
	/* Layer primaries are independent of SET_MODE's BT.2020 link tag. */
	struct iboot_layer layer = {
		.planes = { {
			.addr = cpu_to_le64(iova),
			.stride = cpu_to_le32(stride),
			.addr_format = cpu_to_le32(1),
		} },
		.plane_count = cpu_to_le32(1),
		.width = cpu_to_le32(width),
		.height = cpu_to_le32(height),
		.surface_format = cpu_to_le32(hdr ? 9 : 1),
		.colorspace = cpu_to_le32(2),
		.eotf = cpu_to_le32(hdr ? 2 : 1),
	};

	return layer;
}

int ibootep_set_surface(struct apple_dcp *dcp, u64 iova, u32 width, u32 height,
			u32 stride, bool hdr)
{
	struct iboot_layer layer = iboot_make_layer(iova, width, height, stride, hdr);

	return iboot_command(dcp, IBOOT_SET_SURFACE, &layer, sizeof(layer), NULL,
			     0, 0);
}

static ssize_t dcpext_modes_query_store(struct device *dev,
				       struct device_attribute *attr,
				       const char *buf, size_t count)
{
	bool query;
	int ret = kstrtobool(buf, &query);

	if (ret || !query)
		return -EINVAL;
	ret = ibootep_query_modes(dev_get_drvdata(dev));
	return ret ?: count;
}
static DEVICE_ATTR_WO(dcpext_modes_query);
static struct attribute *iboot_query_attrs[] = { &dev_attr_dcpext_modes_query.attr, NULL };
static const struct attribute_group iboot_query_group = { .attrs = iboot_query_attrs };

static void iboot_query_stop(struct iboot_query *query)
{
	WRITE_ONCE(query->stopping, true);
	if (query->service) {
		/* Pairs with disp_service_init()'s smp_store_release(). */
		if (smp_load_acquire(&query->service->cookie) == query) {
			/* Pairs with iboot_find_query()'s smp_load_acquire(). */
			smp_store_release(&query->service->cookie, NULL);
		}
	}
	disable_work_sync(&query->work);
}

static void iboot_query_cancel(void *data)
{
	iboot_query_stop(data);
}

static void ibootep_quiesce(struct apple_dcp_afkep *ep)
{
	u32 i;

	for (i = 0; i < AFK_MAX_CHANNEL; i++) {
		struct iboot_query *query;

		/* Pairs with disp_service_init()'s smp_store_release(). */
		query = smp_load_acquire(&ep->services[i].cookie);
		if (query)
			iboot_query_stop(query);
	}
}

static void disp_service_init(struct apple_epic_service *service, const char *name,
			const char *class, s64 unit)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct iboot_query *query;
	int ret;

	if (!dcp->external && !dcp_is_iboot(dcp))
		return;
	query = devm_kzalloc(dcp->dev, sizeof(*query), GFP_KERNEL);
	if (!query)
		return;
	query->service = service;
	atomic_set(&query->busy, 0);
	INIT_WORK(&query->work, iboot_query_work);
	ret = devm_add_action_or_reset(dcp->dev, iboot_query_cancel, query);
	if (ret)
		return;
	/*
	 * A DCP driven through this interface alone has a display driver that
	 * sends every command (the exported ibootep_* calls); it takes no
	 * manual queries next to them.
	 */
	if (dcp_is_iboot(dcp)) {
		/* Published for iboot_find_query()'s acquire. */
		smp_store_release(&service->cookie, query);
		return;
	}
	/* Remove the sysfs entry before cancelling work during device cleanup. */
	ret = devm_device_add_group(dcp->dev, &iboot_query_group);
	if (ret) {
		dev_warn(dcp->dev, "iBoot query interface unavailable: %d\n", ret);
		return;
	}
	smp_store_release(&service->cookie, query);
	dev_info(dcp->dev, "external iBoot disp0 service ready on channel %u; mode queries are manual\n",
		 service->channel);
}


static const struct apple_epic_service_ops ibootep_ops[] = {
	{
		.name = "disp0-service",
		.init = disp_service_init,
	},
	{}
};

/* External display processors and DCP_FIRMWARE_IBOOT may announce either service name. */
static const struct apple_epic_service_ops iboot_variant_ops[] = {
	{
		.name = "disp0-service",
		.init = disp_service_init,
	},
	{
		.name = "dispext-service",
		.init = disp_service_init,
	},
	{}
};

static const struct apple_epic_service_ops *
ibootep_select_ops(const struct apple_dcp *dcp)
{
	if (dcp->hw.external_processor || dcp_is_iboot(dcp))
		return iboot_variant_ops;
	return ibootep_ops;
}

static struct apple_dcp_afkep *
ibootep_afk_init(struct apple_dcp *dcp, u32 endpoint,
		 const struct apple_epic_service_ops *ops)
{
	KUNIT_STATIC_STUB_REDIRECT(ibootep_afk_init, dcp, endpoint, ops);
	return afk_init(dcp, endpoint, ops);
}

static int ibootep_afk_start(struct apple_dcp_afkep *ep)
{
	KUNIT_STATIC_STUB_REDIRECT(ibootep_afk_start, ep);
	return afk_start(ep);
}

static void ibootep_afk_quiesce(struct apple_dcp_afkep *ep)
{
	KUNIT_STATIC_STUB_REDIRECT(ibootep_afk_quiesce, ep);
	afk_quiesce(ep);
}

int ibootep_init(struct apple_dcp *dcp)
{
	struct apple_dcp_afkep *ep;
	int ret;

	/* The T6030 external start path may race a second start. */
	if (READ_ONCE(dcp->ibootep) && dcp->fw_compat == DCP_FIRMWARE_V_14_7)
		return -EBUSY;
	ep = ibootep_afk_init(dcp, DISP0_ENDPOINT, ibootep_select_ops(dcp));
	if (IS_ERR(ep))
		return PTR_ERR(ep);
	ep->quiesce = ibootep_quiesce;
	/* Publish before afk_start() so early RTKit replies reach the endpoint. */
	WRITE_ONCE(dcp->ibootep, ep);

	ret = ibootep_afk_start(ep);
	if (ret) {
		WRITE_ONCE(dcp->ibootep, NULL);
		ibootep_afk_quiesce(ep);
		return ret;
	}
	return 0;
}

#if IS_REACHABLE(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/static_stub.h>
#include <kunit/test.h>

static bool ibootep_ops_has(const struct apple_epic_service_ops *ops,
			    const char *name)
{
	for (; ops->name[0]; ops++)
		if (!strcmp(ops->name, name))
			return true;
	return false;
}

static void ibootep_layer_test(struct kunit *test)
{
	struct iboot_layer layer = iboot_make_layer(0x100000000ULL, 3840, 2160, 15360, true);
	struct iboot_layer sdr = iboot_make_layer(0x100000000ULL, 3840, 2160, 15360, false);

	KUNIT_EXPECT_EQ(test, le32_to_cpu(layer.surface_format), 9U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(layer.colorspace), 2U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(layer.eotf), 2U);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(layer.planes[0].addr), 0x100000000ULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(layer.planes[0].stride), 15360U);
	layer.surface_format = cpu_to_le32(1);
	layer.eotf = cpu_to_le32(1);
	KUNIT_EXPECT_MEMEQ(test, &layer, &sdr, sizeof(layer));
}

static void ibootep_select_ops_test(struct kunit *test)
{
	struct apple_dcp *dcp;
	const struct apple_epic_service_ops *ops;

	dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp);

	/* Internal OS DCP: disp0-service only. */
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	ops = ibootep_select_ops(dcp);
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "disp0-service"));
	KUNIT_EXPECT_FALSE(test, ibootep_ops_has(ops, "dispext-service"));

	/* External OS DCP on v27 (default profile): matches both names. */
	dcp->hw.external_processor = true;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	ops = ibootep_select_ops(dcp);
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "disp0-service"));
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "dispext-service"));

	/* External OS DCP on legacy H17P external profile: matches dispext-service. */
	dcp->fw_compat = DCP_FIRMWARE_H17P;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_H17P_EXTERNAL;
	ops = ibootep_select_ops(dcp);
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "dispext-service"));

	/* Internal iBoot DCP: matches either name. */
	dcp->hw.external_processor = false;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->fw_compat = DCP_FIRMWARE_IBOOT;
	ops = ibootep_select_ops(dcp);
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "disp0-service"));
	KUNIT_EXPECT_TRUE(test, ibootep_ops_has(ops, "dispext-service"));
}

struct ibootep_test_ctx {
	struct apple_dcp_afkep *ep;
	struct apple_dcp_afkep *quiesced_ep;
	bool saw_published_before_start;
	bool saw_quiesce_cb_before_start;
	bool saw_cleared_before_quiesce;
	int start_ret;
	unsigned int quiesce_calls;
};

static struct ibootep_test_ctx *ibootep_test_cur;

static struct apple_dcp_afkep *
ibootep_test_afk_init_stub(struct apple_dcp *dcp, u32 endpoint,
			   const struct apple_epic_service_ops *ops)
{
	return ibootep_test_cur->ep;
}

static int ibootep_test_afk_start_stub(struct apple_dcp_afkep *ep)
{
	struct ibootep_test_ctx *ctx = ibootep_test_cur;

	ctx->saw_published_before_start = READ_ONCE(ep->dcp->ibootep) == ep;
	ctx->saw_quiesce_cb_before_start = !!ep->quiesce;
	return ctx->start_ret;
}

static void ibootep_test_afk_quiesce_stub(struct apple_dcp_afkep *ep)
{
	struct ibootep_test_ctx *ctx = ibootep_test_cur;

	ctx->quiesce_calls++;
	ctx->quiesced_ep = ep;
	ctx->saw_cleared_before_quiesce = !READ_ONCE(ep->dcp->ibootep);
}

/*
 * Failing afk_start() in ibootep_init() must clear dcp->ibootep before
 * quiescing the endpoint so no half-started endpoint remains published.
 */
static void ibootep_init_start_failure_quiesces_and_clears_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_dcp_afkep *ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	struct ibootep_test_ctx ctx = {
		.ep = ep,
		.start_ret = -ETIMEDOUT,
	};

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	ep->dcp = dcp;
	afk_ep_init_state(ep);

	ibootep_test_cur = &ctx;
	kunit_activate_static_stub(test, ibootep_afk_init,
				   ibootep_test_afk_init_stub);
	kunit_activate_static_stub(test, ibootep_afk_start,
				   ibootep_test_afk_start_stub);
	kunit_activate_static_stub(test, ibootep_afk_quiesce,
				   ibootep_test_afk_quiesce_stub);

	KUNIT_EXPECT_EQ(test, ibootep_init(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ctx.saw_published_before_start);
	KUNIT_EXPECT_TRUE(test, ctx.saw_quiesce_cb_before_start);
	KUNIT_EXPECT_EQ(test, ctx.quiesce_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ctx.quiesced_ep, ep);
	KUNIT_EXPECT_TRUE(test, ctx.saw_cleared_before_quiesce);
	KUNIT_EXPECT_NULL(test, READ_ONCE(dcp->ibootep));

	ibootep_test_cur = NULL;
}

struct ibootep_work_probe {
	struct iboot_query query;
	atomic_t runs;
};

static void ibootep_test_noop_work(struct work_struct *work)
{
	struct iboot_query *query = container_of(work, struct iboot_query, work);
	struct ibootep_work_probe *probe =
		container_of(query, struct ibootep_work_probe, query);

	atomic_inc(&probe->runs);
	atomic_set_release(&query->busy, 0);
}

/*
 * afk_quiesce(dcp->ibootep) must invoke the endpoint quiesce callback to clear
 * service->cookie, mark query->stopping, and disable query->work against any
 * racing queue_work().
 */
static void ibootep_quiesce_stops_query_and_prevents_rearm_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_dcp_afkep *ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	struct ibootep_work_probe *probe =
		kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	struct ibootep_test_ctx ctx = {
		.ep = ep,
		.start_ret = 0,
	};
	bool queued;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, probe);

	dcp->external = true;
	ep->dcp = dcp;
	afk_ep_init_state(ep);

	ibootep_test_cur = &ctx;
	kunit_activate_static_stub(test, ibootep_afk_init,
				   ibootep_test_afk_init_stub);
	kunit_activate_static_stub(test, ibootep_afk_start,
				   ibootep_test_afk_start_stub);
	KUNIT_ASSERT_EQ(test, ibootep_init(dcp), 0);
	ibootep_test_cur = NULL;

	ep->services[0].ep = ep;
	ep->services[0].enabled = true;
	probe->query.service = &ep->services[0];
	atomic_set(&probe->query.busy, 0);
	atomic_set(&probe->runs, 0);
	INIT_WORK(&probe->query.work, ibootep_test_noop_work);
	/* Publish for iboot_find_query()'s smp_load_acquire(). */
	smp_store_release(&ep->services[0].cookie, &probe->query);

	KUNIT_ASSERT_TRUE(test, ibootep_is_ready(dcp));

	afk_quiesce(ep);

	/* Pairs with iboot_query_stop()'s smp_store_release(). */
	KUNIT_EXPECT_NULL(test, smp_load_acquire(&ep->services[0].cookie));
	KUNIT_EXPECT_TRUE(test, READ_ONCE(probe->query.stopping));
	KUNIT_EXPECT_FALSE(test, ibootep_is_ready(dcp));

	queued = queue_work(system_dfl_wq, &probe->query.work);
	KUNIT_EXPECT_FALSE(test, queued);
	if (queued)
		flush_work(&probe->query.work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->runs), 0);
}

/*
 * iboot_query_cancel() must clear service->cookie and permanently disable
 * query->work; a racing ibootep_query_modes() whose queue_work() is rejected
 * must reset query->busy and return -ENODEV.
 */
static void ibootep_query_cancel_disables_work_and_resets_busy_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_dcp_afkep *ep = kunit_kzalloc(test, sizeof(*ep), GFP_KERNEL);
	struct ibootep_work_probe *probe =
		kunit_kzalloc(test, sizeof(*probe), GFP_KERNEL);
	bool queued;
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, ep);
	KUNIT_ASSERT_NOT_NULL(test, probe);

	dcp->external = true;
	ep->dcp = dcp;
	afk_ep_init_state(ep);
	WRITE_ONCE(dcp->ibootep, ep);
	ep->services[0].ep = ep;
	ep->services[0].enabled = true;

	probe->query.service = &ep->services[0];
	atomic_set(&probe->query.busy, 0);
	atomic_set(&probe->runs, 0);
	INIT_WORK(&probe->query.work, ibootep_test_noop_work);
	/* Publish for iboot_find_query()'s smp_load_acquire(). */
	smp_store_release(&ep->services[0].cookie, &probe->query);

	iboot_query_cancel(&probe->query);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(probe->query.stopping));
	/* Pairs with iboot_query_stop()'s smp_store_release(). */
	KUNIT_EXPECT_NULL(test, smp_load_acquire(&ep->services[0].cookie));

	queued = queue_work(system_dfl_wq, &probe->query.work);
	KUNIT_EXPECT_FALSE(test, queued);
	if (queued)
		flush_work(&probe->query.work);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->runs), 0);

	/*
	 * Simulate ibootep_query_modes() racing after iboot_find_query()
	 * succeeded while query->work is already disabled.
	 */
	WRITE_ONCE(probe->query.stopping, false);
	/* Re-publish for iboot_find_query()'s smp_load_acquire(). */
	smp_store_release(&ep->services[0].cookie, &probe->query);
	ret = ibootep_query_modes(dcp);
	if (!ret)
		flush_work(&probe->query.work);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->query.busy), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&probe->runs), 0);
}

static struct kunit_case ibootep_test_cases[] = {
	KUNIT_CASE(ibootep_layer_test),
	KUNIT_CASE(ibootep_select_ops_test),
	KUNIT_CASE(ibootep_init_start_failure_quiesces_and_clears_test),
	KUNIT_CASE(ibootep_quiesce_stops_query_and_prevents_rearm_test),
	KUNIT_CASE(ibootep_query_cancel_disables_work_and_resets_busy_test),
	{}
};

static struct kunit_suite ibootep_test_suite = {
	.name = "apple-dcp-ibootep",
	.test_cases = ibootep_test_cases,
};

kunit_test_suite(ibootep_test_suite);
#endif
