// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2026 Aurora Silicon */

/*
 * Firmware 27 is selected by the firmware-compat a DCP reports, on every SoC:
 * 27 or later runs the firmware-27 instance when the build has a complete
 * method table and is not started otherwise; older firmware is left to the
 * older interfaces. These tests cover that rule and the in-tree tables.
 */

#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_encoder.h>
#include <drm/drm_file.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_kunit_helpers.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kref.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "dcp-edr.h"
#include "dcp-link.h"
#include "dcp.h"
#include "dcp-internal.h"
#include "iomfb.h"
#include "iomfb-dfb.h"
#include "iomfb_h17p.h"
#include "iomfb_internal.h"
#include "iomfb_v27.h"
#include "plane.h"

#define V27_IDLE_TEST_SWAP_ID	77

struct v27_idle_test {
	struct drm_device drm;
	struct device *dev;
	struct apple_dcp dcp;
	struct apple_crtc crtc;
	struct apple_connector connector;
	struct drm_framebuffer replay_fb;
	unsigned int replay_freed;
	struct work_struct ack_work;
	u64 pending_ack;
	bool has_pending_ack;
	bool fail_submit;
	bool invalidate_on_submit;
	bool hold_submit_ack;
	bool unwritten_submit_resp;
	bool bad_wire;
	u32 reject_submit_ret;
	bool saw_negotiate;
	bool saw_swap_start;
	bool saw_swap_submit;
	bool submit_a407;
	bool submit_ch_armed;
	struct dcp_swap_v27 submit_swap;
	struct dcp_surface submit_surf;
	dma_addr_t submit_iova;
	u8 submit_surf_null[SWAP_SURFACES];
	u8 submit_surf2_null[DCP_V27_SURF2_COUNT];
	u8 submit_unknown_ptr_null;
	u8 submit_unknown_out_null;
	unsigned int sentinel_calls;
	void *sentinel_cookie;
};

static const struct dcp_surface v27_test_surf = {
	.width = 64,
	.height = 64,
	.format = DCP_FORMAT_BGRA,
	.pix_size = 4,
	.pel_w = 1,
	.pel_h = 1,
	.stride = 256,
	.buf_size = 64 * 256,
	.plane_cnt = 1,
	.plane_cnt2 = 1,
	.has_planes = 1,
	.planes = {
		[0] = {
			.width = 64,
			.height = 64,
			.stride = 256,
			.size = 64 * 256,
			.address_fmt = DCP_ADDR_FMT_LINEAR,
		},
	},
};

static const struct dcp_rect v27_test_rect = { .w = 64, .h = 64 };

static void v27_idle_test_noop(struct work_struct *work)
{
}

static void v27_idle_test_deliver_ack(struct v27_idle_test *t)
{
	if (t->has_pending_ack) {
		t->has_pending_ack = false;
		iomfb_recv_msg(&t->dcp, t->pending_ack);
	}
}

static void v27_idle_test_ack_work(struct work_struct *work)
{
	struct v27_idle_test *t = container_of(work, struct v27_idle_test, ack_work);

	v27_idle_test_deliver_ack(t);
}

static bool v27_idle_test_tag_eq(const u8 wire_tag[4], const char method_tag[4])
{
	return get_unaligned_le32(wire_tag) == get_unaligned_be32(method_tag);
}

static int v27_idle_test_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct v27_idle_test *t = container_of(dcp, struct v27_idle_test, dcp);
	enum dcp_context_id ctx = FIELD_GET(IOMFB_MSG_CONTEXT, message);
	u16 offset = FIELD_GET(IOMFB_MSG_OFFSET, message);
	struct dcp_packet_header *hdr;
	void *in, *out;
	bool defer_ack = false;

	if (endpoint != IOMFB_ENDPOINT || ctx != DCP_CONTEXT_CMD)
		return 0;

	hdr = (struct dcp_packet_header *)(dcp->shmem + offset);
	in = hdr + 1;
	out = (u8 *)in + hdr->in_len;

	if (v27_idle_test_tag_eq(hdr->tag, dcp->v27_methods[dcpep_pipe_set_352].tag)) {
		if (hdr->in_len != 2 * sizeof(__le32) ||
		    hdr->out_len != sizeof(u32)) {
			t->bad_wire = true;
			return -EINVAL;
		}
		if (get_unaligned_le32(in) == 138)
			t->saw_negotiate = true;
		put_unaligned_le32(0, out);
	} else if (v27_idle_test_tag_eq(hdr->tag, dcp->v27_methods[dcpep_swap_start].tag)) {
		struct dcp_swap_start_resp_h17p resp = {
			.swap_id = V27_IDLE_TEST_SWAP_ID,
			.ret = 0,
		};

		if (hdr->in_len != sizeof(struct dcp_swap_start_req_h17p) ||
		    hdr->out_len != sizeof(resp)) {
			t->bad_wire = true;
			return -EINVAL;
		}
		t->saw_swap_start = true;
		memcpy(out, &resp, sizeof(resp));
	} else if (v27_idle_test_tag_eq(hdr->tag, dcp->v27_methods[dcpep_swap_submit].tag)) {
		u32 expected_in = dcp->v27_a407 ?
			sizeof(struct dcp_swap_submit_req_v27_a407) :
			sizeof(struct dcp_swap_submit_req_v27);
		struct dcp_swap_submit_resp_v27 resp = {
			.ret = t->reject_submit_ret,
		};

		if (hdr->in_len != expected_in || hdr->out_len != sizeof(resp)) {
			t->bad_wire = true;
			return -EINVAL;
		}
		t->saw_swap_submit = true;
		t->submit_a407 = dcp->v27_a407;
		if (dcp->v27_a407) {
			const struct dcp_swap_submit_req_v27_a407 *req = in;

			t->submit_swap = req->swap;
			t->submit_surf = req->surf[0].base;
			t->submit_iova = req->surf_iova[0];
			memcpy(t->submit_surf_null, req->surf_null, sizeof(req->surf_null));
			memcpy(t->submit_surf2_null, req->surf2_null, sizeof(req->surf2_null));
			t->submit_unknown_ptr_null = req->unknown_pointer_null;
			t->submit_unknown_out_null = req->unknown_output_null;
		} else {
			const struct dcp_swap_submit_req_v27 *req = in;

			t->submit_swap = req->swap;
			t->submit_surf = req->surf[0].base;
			t->submit_iova = req->surf_iova[0];
			memcpy(t->submit_surf_null, req->surf_null, sizeof(req->surf_null));
			t->submit_unknown_ptr_null = req->unknown_pointer_null;
			t->submit_unknown_out_null = req->unknown_output_null;
		}
		t->submit_ch_armed = dcp->ch_cmd.depth == 1 &&
				     dcp->ch_cmd.callbacks[0];
		if (t->invalidate_on_submit) {
			t->invalidate_on_submit = false;
			iomfb_v27_idle_cache_invalidate(dcp);
			drm_framebuffer_put(&t->replay_fb);
		}
		if (t->fail_submit)
			return -EAGAIN;
		if (!t->unwritten_submit_resp)
			memcpy(out, &resp, sizeof(resp));
		defer_ack = t->hold_submit_ack;
	} else {
		t->bad_wire = true;
		return -EINVAL;
	}

	t->pending_ack = FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
			 FIELD_PREP(IOMFB_MSG_CONTEXT, ctx) | IOMFB_MSG_ACK;
	t->has_pending_ack = true;
	if (!defer_ack)
		schedule_work(&t->ack_work);
	return 0;
}

static int v27_idle_test_send_no_ack(struct apple_dcp *dcp, u8 endpoint,
				     u64 message)
{
	(void)dcp;
	(void)endpoint;
	(void)message;
	return 0;
}

static void v27_idle_test_sentinel_cb(struct apple_dcp *dcp, void *out, void *cookie)
{
	struct v27_idle_test *t = container_of(dcp, struct v27_idle_test, dcp);

	t->sentinel_calls++;
	t->sentinel_cookie = cookie;
}

static void v27_idle_test_exit(void *data)
{
	struct v27_idle_test *t = data;
	struct apple_dcp *dcp = &t->dcp;

	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	cancel_work_sync(&t->ack_work);
	iomfb_v27_idle_cache_cancel(dcp);
	iomfb_queue_stop(dcp);
	dcp_test_release_retained_session(dcp->dev);
	WRITE_ONCE(dcp->retain_dma, false);
	iomfb_v27_idle_cache_reset(dcp);
	iomfb_v27_idle_cache_release_obj(dcp);
}

static void v27_test_queue_init(struct apple_dcp *dcp)
{
	/* Queue completion checks for a pending backlight update. */
	spin_lock_init(&dcp->backlight.lock);
	iomfb_queue_init(dcp);
}

static struct v27_idle_test *v27_idle_test_init(struct kunit *test, bool fail_submit)
{
	struct v27_idle_test *t;
	struct apple_dcp *dcp;
	struct device *dev;
	int ret;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64));
	KUNIT_ASSERT_EQ(test, ret, 0);

	t = drm_kunit_helper_alloc_drm_device(test, dev, struct v27_idle_test, drm,
					      DRIVER_GEM | DRIVER_MODESET |
					      DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	t->dev = dev;
	t->fail_submit = fail_submit;
	INIT_WORK(&t->ack_work, v27_idle_test_ack_work);

	dcp = &t->dcp;
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_idle_cache = true;
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->main_display = true;
	dcp->panel.width_mm = 300;
	dcp->active = true;
	t->crtc.base.dev = &t->drm;
	dcp->crtc = &t->crtc;
	t->connector.connected = true;
	dcp->connector = &t->connector;
	dcp->mode_state.valid = true;
	dcp->shmem = kunit_kzalloc(test, 0x10000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);

	v27_test_queue_init(dcp);
	INIT_WORK(&dcp->vblank_wq, v27_idle_test_noop);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, v27_idle_test_noop);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, v27_idle_test_noop);
	dcp->test_send = v27_idle_test_send;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_idle_test_exit, t), 0);
	return t;
}

static void v27_idle_test_trigger_worker(struct apple_dcp *dcp)
{
	unsigned long flags;

	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_idle_deadline = jiffies;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	mod_delayed_work(system_dfl_wq, &dcp->v27_idle_cache_work, 0);
	flush_delayed_work(&dcp->v27_idle_cache_work);
}

static void v27_idle_test_present_static(struct v27_idle_test *t)
{
	iomfb_v27_idle_cache_on_present(&t->dcp, &v27_test_surf,
					&v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(&t->dcp);
}

/*
 * Injecting a failed mailbox send on swap_submit after the cache DMA surface
 * and session retention are prepared must unwind the command channel, release
 * the uncommitted session references, leave DMA unretained, and preserve
 * subsequent channel callbacks and DMA ownership cleanup.
 */
static void v27_idle_failed_submit_unwind_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, true);
	struct apple_dcp *dcp = &t->dcp;
	unsigned int base_dev_refs = kref_read(&dcp->dev->kobj.kref);
	int sentinel_cookie = 0x5150;
	u32 prop = 0;

	v27_idle_test_present_static(t);

	/* Phase 1: negotiate replay support. */
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_ASSERT_TRUE(test, t->saw_negotiate);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_method_set);

	/* Phase 2: prepare DMA/IOVA + session, send swap_start, fail swap_submit. */
	v27_idle_test_trigger_worker(dcp);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);

	KUNIT_EXPECT_FALSE(test, t->bad_wire);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_start);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_TRUE(test, t->submit_ch_armed);
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_id, V27_IDLE_TEST_SWAP_ID);
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_intent, 8U);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_EQ(test, t->submit_iova, dcp->v27_idle_obj->dma_addr);

	/* Channel slot 0 was unwound cleanly and the active tx was retired. */
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 0);
	KUNIT_EXPECT_NULL(test, dcp->ch_cmd.callbacks[0]);
	KUNIT_EXPECT_PTR_EQ(test, dcp->ch_cmd.cookies[0], NULL);
	KUNIT_EXPECT_PTR_EQ(test, dcp->ch_cmd.output[0], NULL);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.end[0], 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->iomfb.active, NULL);

	/* Idle-cache and session state rolled back; no sticky swap filter. */
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_in_flight);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_submitting);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_swap_pending);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_swap_id, 0U);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_dma_pinned);
	KUNIT_EXPECT_FALSE(test, dcp->retain_dma);
	KUNIT_EXPECT_FALSE(test, dcp_test_session_retained(dcp->dev));
	KUNIT_EXPECT_EQ(test, kref_read(&dcp->dev->kobj.kref), base_dev_refs);

	/* Subsequent commands on the unwound channel preserve callback delivery. */
	dcp->test_send = v27_idle_test_send_no_ack;
	mutex_lock(&dcp->iomfb.lock);
	WRITE_ONCE(dcp->iomfb.owner, current);
	dcp_push(dcp, false, &dcp->v27_methods[dcpep_pipe_set_352],
		 sizeof(prop), sizeof(prop), &prop,
		 v27_idle_test_sentinel_cb, &sentinel_cookie);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 1);
	iomfb_recv_msg(dcp, FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
			    FIELD_PREP(IOMFB_MSG_CONTEXT, DCP_CONTEXT_CMD) |
			    IOMFB_MSG_ACK);
	KUNIT_EXPECT_EQ(test, t->sentinel_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, t->sentinel_cookie, &sentinel_cookie);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 0);

	/* Closing admission releases the unpinned DMA surface cleanly. */
	iomfb_v27_idle_cache_cancel(dcp);
	iomfb_queue_stop(dcp);
	iomfb_v27_idle_cache_release_obj(dcp);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, NULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_obj_size, (size_t)0);
}

static int v27_idle_test_fail_second_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct v27_idle_test *t = container_of(dcp, struct v27_idle_test, dcp);

	(void)endpoint;
	(void)message;
	if (t->saw_swap_submit)
		return -EAGAIN;
	t->saw_swap_submit = true;
	return 0;
}

/*
 * Unwinding a nested command failure at depth > 0 must preserve an outer slot's
 * callback and cookie, and a prior DMA pin must survive a failed re-submit
 * until reset while a clean submit commits session retention.
 */
static void v27_idle_unwind_preserves_outer_callback_and_pin_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, true);
	struct apple_dcp *dcp = &t->dcp;
	unsigned int base_dev_refs;
	int outer_cookie = 0x1111, inner_cookie = 0x2222;
	u32 prop = 0;
	int outer_ret, ret = 0;
	u8 outer_depth;

	/* Outer slot 0 stays intact when inner slot 1 unwinds on send error. */
	dcp->test_send = v27_idle_test_fail_second_send;
	mutex_lock(&dcp->iomfb.lock);
	WRITE_ONCE(dcp->iomfb.owner, current);
	outer_ret = iomfb_test_push_context(dcp, DCP_CONTEXT_CMD,
					    &dcp->v27_methods[dcpep_pipe_set_352],
					    sizeof(prop), sizeof(prop), &prop,
					    v27_idle_test_sentinel_cb,
					    &outer_cookie, true);
	outer_depth = dcp->ch_cmd.depth;
	if (!outer_ret && outer_depth == 1)
		ret = iomfb_test_push_context(dcp, DCP_CONTEXT_CMD,
					      &dcp->v27_methods[dcpep_pipe_set_352],
					      sizeof(prop), sizeof(prop), &prop,
					      v27_idle_test_sentinel_cb,
					      &inner_cookie, true);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_ASSERT_EQ(test, outer_ret, 0);
	KUNIT_ASSERT_EQ(test, outer_depth, 1);
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 1);
	KUNIT_EXPECT_NULL(test, dcp->ch_cmd.callbacks[1]);
	KUNIT_EXPECT_PTR_EQ(test, dcp->ch_cmd.cookies[1], NULL);
	KUNIT_EXPECT_PTR_EQ(test, dcp->ch_cmd.output[1], NULL);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.end[1], 0);
	KUNIT_EXPECT_TRUE(test, dcp->ch_cmd.callbacks[0] == v27_idle_test_sentinel_cb);
	KUNIT_EXPECT_PTR_EQ(test, dcp->ch_cmd.cookies[0], &outer_cookie);

	iomfb_recv_msg(dcp, FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
			    FIELD_PREP(IOMFB_MSG_CONTEXT, DCP_CONTEXT_CMD) |
			    IOMFB_MSG_ACK);
	KUNIT_EXPECT_EQ(test, t->sentinel_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, t->sentinel_cookie, &outer_cookie);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 0);

	/* Prior DMA pin survives failed submit, while new session refs are aborted. */
	t->saw_swap_submit = false;
	dcp->test_send = v27_idle_test_send;
	dcp->v27_idle_method_set = true;
	dcp->v27_idle_dma_pinned = true;
	v27_idle_test_present_static(t);
	base_dev_refs = kref_read(&dcp->dev->kobj.kref);

	v27_idle_test_trigger_worker(dcp);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);

	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_dma_pinned);
	KUNIT_EXPECT_FALSE(test, dcp->retain_dma);
	KUNIT_EXPECT_EQ(test, kref_read(&dcp->dev->kobj.kref), base_dev_refs);
	iomfb_v27_idle_cache_release_obj(dcp);
	KUNIT_EXPECT_NOT_NULL(test, dcp->v27_idle_obj);

	/* Clean submit commits session retention and keeps DMA ownership on unbind. */
	t->fail_submit = false;
	t->saw_swap_submit = false;
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_TRUE(test, dcp->retain_dma);
	KUNIT_EXPECT_TRUE(test, dcp_test_session_retained(dcp->dev));
	KUNIT_EXPECT_GT(test, kref_read(&dcp->dev->kobj.kref), base_dev_refs);
	iomfb_v27_idle_cache_release_obj(dcp);
	KUNIT_EXPECT_NOT_NULL(test, dcp->v27_idle_obj);
}

static void v27_replay_fb_free(struct kref *ref)
{
	struct v27_idle_test *t = container_of(ref, struct v27_idle_test,
					      replay_fb.base.refcount);

	lockdep_assert_not_held(&t->dcp.v27_idle_lock);
	t->replay_freed++;
}

static struct v27_idle_test *v27_replay_test_setup(struct kunit *test,
						   bool a407, bool fail_submit,
						   bool seed_inflight)
{
	struct v27_idle_test *t = v27_idle_test_init(test, fail_submit);
	struct apple_dcp *dcp = &t->dcp;
	const char *missing;
	unsigned int num_missing;

	if (a407) {
		const struct dcp_method_entry *j714s =
			iomfb_v27_methods_j714s(dcp->dev, iomfb_v27_methods("27.0.0"));

		KUNIT_ASSERT_NOT_NULL(test, j714s);
		dcp->v27_methods = j714s;
		dcp->v27_a407 = true;
	} else {
		KUNIT_ASSERT_EQ(test, dcp_v27_admission("27.2.0", &dcp->v27_methods,
							&missing, &num_missing),
				DCP_V27_ADMITTED);
	}
	dcp->panel.has_mini_led = true;
	kref_init(&t->replay_fb.base.refcount);
	t->replay_fb.base.free_cb = v27_replay_fb_free;
	if (seed_inflight) {
		dcp->v27_blm_inflight_fb = &t->replay_fb;
		dcp->v27_blm_swap_pending = true;
		dcp->v27_idle_swap_pending = true;
		dcp->v27_idle_swap_id = V27_IDLE_TEST_SWAP_ID;
	}
	return t;
}

static void v27_replay_late_completion_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, true);
	struct apple_dcp *dcp = &t->dcp;

	/* The displayed frame is also the one submitted for backlight settling. */
	drm_framebuffer_get(&t->replay_fb);
	dcp->v27_blm_fb = &t->replay_fb;
	dcp->v27_blm_valid = true;
	dcp->v27_blm_iova = 0x4000;
	dcp->v27_idle_template_valid = true;
	iomfb_v27_idle_cache_invalidate(dcp);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 1U);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_iova, 0);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_closed);

	iomfb_v27_idle_cache_cancel(dcp);
	iomfb_v27_idle_cache_release_obj(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_closed);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_inflight_fb, &t->replay_fb);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_swap_complete(dcp, 0));
	KUNIT_EXPECT_EQ(test, t->replay_freed, 0U);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_inflight_fb);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

static void v27_replay_reset_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, true);
	struct apple_dcp *dcp = &t->dcp;

	drm_framebuffer_get(&t->replay_fb);
	dcp->v27_blm_pending_fb = &t->replay_fb;
	dcp->v27_blm_pending_valid = true;
	dcp->v27_blm_pending_iova = 0x4000;
	iomfb_v27_idle_cache_cancel(dcp);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_pending_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_pending_valid);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_pending_iova, 0);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 1U);

	iomfb_v27_idle_cache_reset(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_closed);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_swap_pending);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_swap_pending);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_swap_id, 0U);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

static void v27_blm_arm_frame(struct v27_idle_test *t, dma_addr_t iova)
{
	iomfb_v27_blm_on_present(&t->dcp, &t->replay_fb, iova, &v27_test_surf,
				 &v27_test_rect, &v27_test_rect, 120, true,
				 false, 0, iomfb_v27_blm_dirty_gen(&t->dcp));
	iomfb_v27_blm_on_displayed(&t->dcp);
}

/* Drive swap_start -> swap_submit deterministically through the mock transport. */
static void v27_replay_drive_submit(struct v27_idle_test *t)
{
	v27_idle_test_trigger_worker(&t->dcp);
	flush_work(&t->dcp.iomfb.work);
	flush_work(&t->ack_work);
	if (!t->fail_submit && !t->hold_submit_ack)
		flush_work(&t->ack_work);
}

static void v27_blm_expect_unwound(struct kunit *test, struct v27_idle_test *t)
{
	struct apple_dcp *dcp = &t->dcp;

	KUNIT_EXPECT_FALSE(test, t->bad_wire);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_start);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_inflight_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_swap_pending);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_swap_pending);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_swap_id, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_swaps, 0ULL);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

static void v27_blm_submit_failure_unwind_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, true, false);

	/* Drop non-inflight refs before -EAGAIN so unwind puts the last ref. */
	t->invalidate_on_submit = true;
	v27_blm_arm_frame(t, 0x8000);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 2U);

	v27_replay_drive_submit(t);
	KUNIT_EXPECT_FALSE(test, t->submit_a407);
	KUNIT_EXPECT_EQ(test, t->submit_iova, (dma_addr_t)0x8000);
	v27_blm_expect_unwound(test, t);
}

static void v27_blm_reject_reply_unwind_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;

	t->reject_submit_ret = 5;
	t->hold_submit_ack = true;
	v27_blm_arm_frame(t, 0x9000);
	v27_replay_drive_submit(t);
	KUNIT_ASSERT_TRUE(test, t->has_pending_ack);
	KUNIT_ASSERT_PTR_EQ(test, dcp->v27_blm_inflight_fb, &t->replay_fb);

	/* Drop active and test refs so the reject callback puts the final ref. */
	iomfb_v27_idle_cache_invalidate(dcp);
	drm_framebuffer_put(&t->replay_fb);
	KUNIT_ASSERT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 1U);

	v27_idle_test_deliver_ack(t);
	v27_blm_expect_unwound(test, t);
}

static void v27_blm_ambiguous_reply_retains_fb_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;

	/* Leave the reply buffer unwritten so transport 0xff prefill yields U32_MAX. */
	t->unwritten_submit_resp = true;
	v27_blm_arm_frame(t, 0x9800);
	v27_replay_drive_submit(t);

	KUNIT_EXPECT_FALSE(test, t->bad_wire);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_swaps, 0ULL);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_inflight_fb, &t->replay_fb);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_swap_pending);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_swap_pending);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_swap_id, V27_IDLE_TEST_SWAP_ID);

	iomfb_v27_idle_cache_cancel(dcp);
	drm_framebuffer_put(&t->replay_fb);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 0U);

	/* Late completion retires the pinned swap ID and releases the last ref. */
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_inflight_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_swap_pending);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_swap_pending);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_swap_id, 0U);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

static void v27_expect_replay_geometry(struct kunit *test, struct v27_idle_test *t,
				       dma_addr_t iova, u32 intent, u32 surf_id,
				       bool expect_a407)
{
	int i;

	KUNIT_EXPECT_FALSE(test, t->bad_wire);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_start);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_a407, expect_a407);
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_id, V27_IDLE_TEST_SWAP_ID);
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_enabled, (u32)BIT(0));
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_completed, (u32)BIT(0));
	KUNIT_EXPECT_EQ(test, t->submit_swap.swap_intent, intent);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], surf_id);
	KUNIT_EXPECT_MEMEQ(test, &t->submit_swap.src_rect[0], &v27_test_rect,
			   sizeof(v27_test_rect));
	KUNIT_EXPECT_MEMEQ(test, &t->submit_swap.dst_rect[0], &v27_test_rect,
			   sizeof(v27_test_rect));
	KUNIT_EXPECT_EQ(test, t->submit_surf.width, v27_test_surf.width);
	KUNIT_EXPECT_EQ(test, t->submit_surf.height, v27_test_surf.height);
	KUNIT_EXPECT_EQ(test, t->submit_surf.format, v27_test_surf.format);
	KUNIT_EXPECT_EQ(test, t->submit_surf.stride, v27_test_surf.stride);
	KUNIT_EXPECT_EQ(test, t->submit_iova, iova);
	KUNIT_EXPECT_EQ(test, t->submit_surf_null[0], 0);
	for (i = 1; i < SWAP_SURFACES; i++)
		KUNIT_EXPECT_EQ(test, t->submit_surf_null[i], 1);
	if (expect_a407) {
		for (i = 0; i < DCP_V27_SURF2_COUNT; i++)
			KUNIT_EXPECT_EQ(test, t->submit_surf2_null[i], 1);
	}
	KUNIT_EXPECT_EQ(test, t->submit_unknown_ptr_null, 1);
	KUNIT_EXPECT_EQ(test, t->submit_unknown_out_null, 1);
}

static void v27_blm_a407_replay_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, true, false, false);
	struct apple_dcp *dcp = &t->dcp;
	unsigned long flags;

	dcp->use_timestamps = true;
	dcp->swap_submit_timestamp = 1;
	v27_blm_arm_frame(t, 0xa000);
	v27_replay_drive_submit(t);

	v27_expect_replay_geometry(test, t, 0xa000, 0, 0, true);
	KUNIT_EXPECT_GT(test, t->submit_swap.timestamp[0], 0ULL);
	KUNIT_EXPECT_EQ(test, t->submit_swap.timestamp[6], t->submit_swap.timestamp[0]);
	KUNIT_EXPECT_GT(test, t->submit_swap.timestamp[1], 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_swaps, 1ULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD - 1);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_inflight_fb, &t->replay_fb);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 3U);

	/* Push the next settle window far out so rearming cannot race assertions. */
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_next = jiffies + 60 * HZ;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_inflight_fb);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 2U);

	iomfb_v27_idle_cache_cancel(dcp);
	KUNIT_EXPECT_EQ(test, drm_framebuffer_read_refcount(&t->replay_fb), 1U);
	drm_framebuffer_put(&t->replay_fb);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

/* A scaled mode arms the cache with the panel's surface, not the framebuffer's. */
static void v27_idle_flush_scaled_mode_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, true, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct drm_framebuffer *fb = kunit_kzalloc(test, sizeof(*fb), GFP_KERNEL);
	struct dcp_swap_submit_req_h17p *req =
		kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	const struct drm_display_mode panel = { .hdisplay = 64, .vdisplay = 64 };
	struct drm_display_mode mode = { .hdisplay = 96, .vdisplay = 96 };
	struct dcp_surface *surf;

	KUNIT_ASSERT_NOT_NULL(test, fb);
	KUNIT_ASSERT_NOT_NULL(test, req);
	kref_init(&fb->base.refcount);
	dcp->panel.has_mini_led = false;
	dcp->v27_idle_method_set = true;

	surf = &req->surf[0].base;
	*surf = v27_test_surf;
	surf->width = 96;
	surf->height = 96;
	surf->stride = 96 * 4;
	surf->buf_size = 96 * 96 * 4;
	surf->planes[0].width = 96;
	surf->planes[0].height = 96;
	surf->planes[0].stride = 96 * 4;
	surf->planes[0].size = 96 * 96 * 4;
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;
	req->swap.swap_enabled = BIT(0);
	req->swap.src_rect[0] = (struct dcp_rect){ .w = 96, .h = 96 };

	/* Part of the framebuffer, or output beyond the panel. */
	req->swap.src_rect[0].w = 80;
	req->swap.dst_rect[0] = v27_test_rect;
	iomfb_v27_flush_idle_blm(dcp, &mode, &panel, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	req->swap.src_rect[0].w = 96;
	req->swap.dst_rect[0].x = 1;
	iomfb_v27_flush_idle_blm(dcp, &mode, &panel, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	req->swap.dst_rect[0] = v27_test_rect;
	req->swap.dst_rect[0].y = U32_MAX;
	iomfb_v27_flush_idle_blm(dcp, &mode, &panel, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);

	/* A letterboxed frame is cached with its borders. */
	req->swap.dst_rect[0] = (struct dcp_rect){ .y = 8, .w = 64, .h = 48 };
	iomfb_v27_flush_idle_blm(dcp, &mode, &panel, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_MEMEQ(test, &dcp->v27_idle_pending_dst, &v27_test_rect,
			   sizeof(v27_test_rect));

	/* The full-screen frame goes out as the native replay does. */
	req->swap.dst_rect[0] = v27_test_rect;
	iomfb_v27_flush_idle_blm(dcp, &mode, &panel, true,
				 false, false, 0, 0, fb, req);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_pending_valid);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_obj_size, (size_t)v27_test_surf.buf_size);
	v27_expect_replay_geometry(test, t, dcp->v27_idle_obj->dma_addr, 8, 2, true);
	KUNIT_EXPECT_EQ(test, t->submit_surf.buf_size, v27_test_surf.buf_size);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].width, v27_test_surf.width);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].size, v27_test_surf.buf_size);
	drm_framebuffer_put(&t->replay_fb);
}

static void v27_idle_a407_replay_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, true, false, false);
	struct apple_dcp *dcp = &t->dcp;

	dcp->panel.has_mini_led = false;
	dcp->v27_idle_method_set = true;
	v27_idle_test_present_static(t);
	v27_replay_drive_submit(t);

	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	v27_expect_replay_geometry(test, t, dcp->v27_idle_obj->dma_addr, 8, 2, true);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_comp, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_w, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_h, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_size, 4U);
	KUNIT_EXPECT_EQ(test, t->submit_swap.timestamp[0], 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 1ULL);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_registered);
	drm_framebuffer_put(&t->replay_fb);
}

static int v27_idle_test_fb_dirty(struct drm_framebuffer *fb,
				  struct drm_file *file, unsigned int flags,
				  unsigned int color, struct drm_clip_rect *clips,
				  unsigned int num_clips)
{
	return 0;
}

/*
 * Unverified firmware-27 profiles default to idle caching off (hw.v27_idle_cache
 * false) and must never negotiate, allocate, or retain a session until enabled
 * on a verified hardware profile.
 */
static void v27_idle_profile_default_off_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, false);
	struct apple_dcp *dcp = &t->dcp;
	struct apple_dcp_hw_data unverified_hw = {
		.firmware_compat = DCP_FIRMWARE_V_27_0,
	};
	unsigned int base_dev_refs = kref_read(&dcp->dev->kobj.kref);

	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_supported(dcp));

	dcp->hw = unverified_hw;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_supported(dcp));

	v27_idle_test_present_static(t);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);

	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);

	KUNIT_EXPECT_FALSE(test, t->saw_negotiate);
	KUNIT_EXPECT_FALSE(test, t->saw_swap_start);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, NULL);
	KUNIT_EXPECT_FALSE(test, dcp->retain_dma);
	KUNIT_EXPECT_FALSE(test, dcp_test_session_retained(dcp->dev));
	KUNIT_EXPECT_EQ(test, kref_read(&dcp->dev->kobj.kref), base_dev_refs);
}

/*
 * Headless in-kernel client framebuffers (apple_drm_client_fb_funcs without a
 * dirty hook) draw directly in place without KMS commits and must skip
 * idle-cache admission without touching dev->fb_helper, while shadowed fbdev
 * and compositor framebuffers stay eligible.
 */
static void v27_idle_skips_unshadowed_fbdev_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, false);
	struct apple_dcp *dcp = &t->dcp;
	struct drm_framebuffer_funcs plain_funcs = {};
	struct drm_framebuffer_funcs dirty_funcs = {
		.dirty = v27_idle_test_fb_dirty,
	};
	struct drm_framebuffer fbdev_fb = {
		.dev = &t->drm,
		.funcs = &apple_drm_client_fb_funcs,
	};
	struct drm_framebuffer kms_fb = {
		.dev = &t->drm,
		.funcs = &plain_funcs,
	};
	struct dcp_surface surf = {
		.width = 64,
		.height = 64,
		.format = DCP_FORMAT_BGRA,
		.pix_size = 4,
		.pel_w = 1,
		.pel_h = 1,
		.stride = 256,
		.buf_size = 64 * 256,
		.plane_cnt = 1,
		.plane_cnt2 = 1,
		.has_planes = true,
		.planes = { [0] = { .width = 64, .height = 64, .stride = 256, .size = 64 * 256 } },
	};
	struct dcp_rect rect = { .w = 64, .h = 64 };

	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_fb_eligible(NULL));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_fb_eligible(&fbdev_fb));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_fb_eligible(&kms_fb));

	fbdev_fb.funcs = &dirty_funcs;
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_fb_eligible(&fbdev_fb));
	fbdev_fb.funcs = &apple_drm_client_fb_funcs;

	/* Switching from a compositor FB to unshadowed fbdev clears the template. */
	v27_idle_test_present_static(t);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	iomfb_v27_idle_cache_on_present(dcp, &surf, &rect, &rect,
					iomfb_v27_idle_cache_fb_eligible(&fbdev_fb));
	iomfb_v27_idle_cache_on_displayed(dcp);
	iomfb_v27_idle_cache_kick(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);

	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_FALSE(test, t->saw_negotiate);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, NULL);
}

static void v27_idle_skips_scaled_geometry_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, false);
	struct apple_dcp *dcp = &t->dcp;
	struct drm_crtc_state *cs = kunit_kzalloc(test, sizeof(*cs), GFP_KERNEL);
	struct dcp_surface *surf = kunit_kzalloc(test, sizeof(*surf), GFP_KERNEL);
	struct dcp_rect native_rect = { .w = 2560, .h = 1664 };
	struct dcp_rect notch_rect = { .w = 2560, .h = 1600 };
	struct dcp_rect small_rect = { .w = 2048, .h = 1332 };
	struct dcp_rect big_rect = { .w = 5120, .h = 3328 };
	struct dcp_rect center_rect = { .x = 320, .y = 292, .w = 1920, .h = 1080 };

	KUNIT_ASSERT_NOT_NULL(test, cs);
	KUNIT_ASSERT_NOT_NULL(test, surf);

	*surf = (struct dcp_surface){
		.width = 2560,
		.height = 1664,
		.format = DCP_FORMAT_BGRA,
		.pix_size = 4,
		.pel_w = 1,
		.pel_h = 1,
		.stride = 2560 * 4,
		.buf_size = 2560 * 1664 * 4,
		.plane_cnt = 1,
		.plane_cnt2 = 1,
		.has_planes = true,
		.planes = { [0] = { .width = 2560, .height = 1664,
				    .stride = 2560 * 4, .size = 2560 * 1664 * 4 } },
	};

	/* Native 1:1 full-panel and notch-free modes are eligible. */
	cs->mode.hdisplay = 2560;
	cs->mode.vdisplay = 1664;
	cs->adjusted_mode = cs->mode;
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								   &native_rect,
								   &native_rect, 0));

	surf->height = 1600;
	surf->buf_size = 2560 * 1600 * 4;
	surf->planes[0].height = 1600;
	surf->planes[0].size = 2560 * 1600 * 4;
	cs->mode.vdisplay = 1600;
	cs->adjusted_mode = cs->mode;
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								   &notch_rect,
								   &notch_rect, 0));

	/* Upscaled (<1x), downscaled (>1x), and centered sub-panel virtual modes are skipped. */
	cs->adjusted_mode.hdisplay = 2560;
	cs->adjusted_mode.vdisplay = 1664;
	cs->mode.hdisplay = 2048;
	cs->mode.vdisplay = 1332;
	surf->width = 2048;
	surf->height = 1332;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &small_rect,
								    &native_rect, 0));

	cs->mode.hdisplay = 5120;
	cs->mode.vdisplay = 3328;
	surf->width = 5120;
	surf->height = 3328;
	surf->stride = 5120 * 4;
	surf->buf_size = 5120 * 3328 * 4;
	surf->planes[0].width = 5120;
	surf->planes[0].height = 3328;
	surf->planes[0].stride = 5120 * 4;
	surf->planes[0].size = 5120 * 3328 * 4;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &big_rect,
								    &native_rect, 0));

	cs->mode.hdisplay = 1920;
	cs->mode.vdisplay = 1080;
	surf->width = 1920;
	surf->height = 1080;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &center_rect,
								    &center_rect, 0));

	/* Plane scaling inside a native mode is also skipped. */
	cs->mode = cs->adjusted_mode;
	surf->width = 2048;
	surf->height = 1332;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &small_rect,
								    &native_rect, 0));

	/* Presenting a scaled frame clears the template without latching unavailable. */
	v27_idle_test_present_static(t);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	cs->mode.hdisplay = 5120;
	cs->mode.vdisplay = 3328;
	surf->width = 5120;
	surf->height = 3328;
	surf->stride = 5120 * 4;
	surf->buf_size = 5120 * 3328 * 4;
	surf->planes[0].width = 5120;
	surf->planes[0].height = 3328;
	surf->planes[0].stride = 5120 * 4;
	surf->planes[0].size = 5120 * 3328 * 4;
	iomfb_v27_idle_cache_on_present(dcp, surf, &big_rect, &native_rect,
					iomfb_v27_idle_cache_geom_eligible(cs, surf,
									   &big_rect,
									   &native_rect, 0));
	iomfb_v27_idle_cache_on_displayed(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));

	/* Returning to native 1:1 re-arms idle caching cleanly. */
	cs->mode = cs->adjusted_mode;
	surf->width = 2560;
	surf->height = 1664;
	surf->stride = 2560 * 4;
	surf->buf_size = 2560 * 1664 * 4;
	surf->planes[0].width = 2560;
	surf->planes[0].height = 1664;
	surf->planes[0].stride = 2560 * 4;
	surf->planes[0].size = 2560 * 1664 * 4;
	iomfb_v27_idle_cache_on_present(dcp, surf, &native_rect, &native_rect,
					iomfb_v27_idle_cache_geom_eligible(cs, surf,
									   &native_rect,
									   &native_rect, 0));
	iomfb_v27_idle_cache_on_displayed(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));
}

/* KWin can put a cursor-sized, cropped, or offset framebuffer on the primary plane. */
static void v27_idle_skips_partial_surface_test(struct kunit *test)
{
	struct drm_crtc_state *cs = kunit_kzalloc(test, sizeof(*cs), GFP_KERNEL);
	struct dcp_surface *surf = kunit_kzalloc(test, sizeof(*surf), GFP_KERNEL);
	struct dcp_rect full = { .w = 2560, .h = 1600 };
	struct dcp_rect below_notch = { .y = 64, .w = 2560, .h = 1600 };
	struct dcp_rect src_shift_x = { .x = 16, .w = 2560, .h = 1600 };
	struct dcp_rect src_shift_y = { .y = 64, .w = 2560, .h = 1600 };
	struct dcp_rect dst_shift_x = { .x = 16, .w = 2560, .h = 1600 };
	struct dcp_rect dst_shift_y = { .y = 128, .w = 2560, .h = 1600 };
	struct dcp_rect cursor_src = { .w = 55, .h = 55 };
	struct dcp_rect cursor_dst = { .x = 1252, .y = 836, .w = 55, .h = 55 };
	struct dcp_rect narrow = { .w = 2559, .h = 1600 };
	struct dcp_rect low = { .w = 2560, .h = 1599 };

	KUNIT_ASSERT_NOT_NULL(test, cs);
	KUNIT_ASSERT_NOT_NULL(test, surf);

	cs->mode.hdisplay = 2560;
	cs->mode.vdisplay = 1600;
	cs->adjusted_mode = cs->mode;
	surf->width = 2560;
	surf->height = 1600;

	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								   &full, &full, 0));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								   &full, &below_notch, 64));
	/* Unexpected dst_rect.y or non-zero src/dst origin must be rejected. */
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &below_notch, 0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &full, 64));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &dst_shift_y, 64));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &src_shift_x, &full, 0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &src_shift_y, &full, 0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &dst_shift_x, 0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &narrow, &narrow, 0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &low, &low, 0));
	/* Cropped oversized framebuffers must be rejected even when rects match mode. */
	surf->width = 2560;
	surf->height = 1664;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &below_notch, 64));
	surf->width = 2564;
	surf->height = 1600;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &full, &full, 0));
	surf->width = 55;
	surf->height = 55;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_idle_cache_geom_eligible(cs, surf,
								    &cursor_src, &cursor_dst, 0));
}

struct v27_dirtyfb_test {
	struct drm_device drm;
	struct apple_dcp dcp;
	struct platform_device *pdev;
	struct drm_plane *plane;
	struct drm_crtc *crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;
	struct drm_display_mode *mode;
	unsigned int flushes;
	bool track_idle_on_flush;
};

static struct v27_dirtyfb_test *v27_dirtyfb_to_test(struct drm_device *drm)
{
	return container_of(drm, struct v27_dirtyfb_test, drm);
}

static void v27_dirtyfb_plane_update(struct drm_plane *plane,
				     struct drm_atomic_commit *state)
{
}

static const struct drm_plane_helper_funcs v27_dirtyfb_plane_helpers = {
	.atomic_update = v27_dirtyfb_plane_update,
};

static void v27_dirtyfb_crtc_flush(struct drm_crtc *crtc,
				   struct drm_atomic_commit *state)
{
	struct v27_dirtyfb_test *t = v27_dirtyfb_to_test(crtc->dev);
	struct drm_plane_state *plane_state;
	struct dcp_surface surf = {
		.width = 64,
		.height = 64,
		.format = DCP_FORMAT_BGRA,
		.pix_size = 4,
		.pel_w = 1,
		.pel_h = 1,
		.stride = 256,
		.buf_size = 64 * 256,
		.plane_cnt = 1,
		.plane_cnt2 = 1,
		.has_planes = true,
		.planes = { [0] = { .width = 64, .height = 64, .stride = 256, .size = 64 * 256 } },
	};
	struct dcp_rect rect = { .w = 64, .h = 64 };

	t->flushes++;
	if (!t->track_idle_on_flush)
		return;
	plane_state = drm_atomic_get_new_plane_state(state, t->plane);
	if (!plane_state || !plane_state->fb)
		return;
	iomfb_v27_idle_cache_on_present(&t->dcp, &surf, &rect, &rect,
					iomfb_v27_idle_cache_fb_eligible(plane_state->fb));
	iomfb_v27_idle_cache_on_displayed(&t->dcp);
}

static const struct drm_crtc_funcs v27_dirtyfb_crtc_funcs = {
	.atomic_create_state	= drm_atomic_helper_crtc_create_state,
	.atomic_duplicate_state	= drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_crtc_helper_funcs v27_dirtyfb_crtc_helpers = {
	.atomic_flush = v27_dirtyfb_crtc_flush,
};

static const struct drm_connector_helper_funcs v27_dirtyfb_connector_helpers = {
};

static const struct drm_connector_funcs v27_dirtyfb_connector_funcs = {
	.fill_modes		= drm_helper_probe_single_connector_modes,
	.reset			= drm_atomic_helper_connector_reset,
	.atomic_duplicate_state	= drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state	= drm_atomic_helper_connector_destroy_state,
};

DEFINE_DRM_GEM_DMA_FOPS(v27_dirtyfb_fops);

static const struct drm_driver v27_dirtyfb_drm_driver = {
	.driver_features	= DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops			= &v27_dirtyfb_fops,
	.name			= "v27-dirtyfb-test",
	.desc			= "Apple DCP v27 dirtyfb KUnit test",
	.major			= 1,
	.minor			= 0,
};

static const struct drm_mode_config_funcs v27_dirtyfb_mode_config_funcs = {
	.atomic_check	= drm_atomic_helper_check,
	.atomic_commit	= drm_atomic_helper_commit,
	.fb_create	= apple_test_fb_create,
};

struct v27_dirtyfb_cleanup {
	struct file *filp;
	struct drm_gem_dma_object *dma_obj;
	struct drm_framebuffer *fb;
	struct drm_framebuffer *plain_fb;
	struct drm_framebuffer *headless_fb;
	u32 handle;
};

static void v27_dirtyfb_test_exit(void *data)
{
	struct v27_dirtyfb_test *t = data;

	cancel_delayed_work_sync(&t->dcp.v27_idle_cache_work);
	iomfb_v27_idle_cache_cancel(&t->dcp);
	iomfb_queue_stop(&t->dcp);
	iomfb_v27_idle_cache_reset(&t->dcp);
	drm_atomic_helper_shutdown(&t->drm);
}

static void v27_dirtyfb_cleanup_action(void *data)
{
	struct v27_dirtyfb_cleanup *c = data;

	if (c->headless_fb)
		drm_framebuffer_put(c->headless_fb);
	if (c->plain_fb)
		drm_framebuffer_put(c->plain_fb);
	if (c->fb)
		drm_framebuffer_put(c->fb);
	if (c->handle && !IS_ERR_OR_NULL(c->filp))
		drm_gem_handle_delete(c->filp->private_data, c->handle);
	if (c->dma_obj)
		drm_gem_object_put(&c->dma_obj->base);
	if (!IS_ERR_OR_NULL(c->filp))
		fput(c->filp);
}

/*
 * Replay-capable firmware 27 scanout must hand userspace framebuffers a dirty
 * hook so front-buffer DIRTYFB commits through the atomic pipeline rather than
 * returning an unsupported-op error, while non-caching profiles keep plain and
 * headless client ops.
 */
static void v27_idle_dirtyfb_commits_on_replay_capable_fb_test(struct kunit *test)
{
	struct v27_dirtyfb_test *t;
	struct v27_dirtyfb_cleanup *c;
	struct apple_crtc *apple_crtc;
	struct apple_dcp *dcp;
	struct device *dev;
	struct drm_device *drm;
	struct drm_file *file;
	struct drm_mode_fb_cmd2 cmd = {};
	const struct drm_format_info *info;
	struct drm_modeset_acquire_ctx ctx;
	struct drm_atomic_commit *state;
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;
	struct drm_plane_state *plane_state;
	struct drm_clip_rect clip = { .x1 = 0, .y1 = 0, .x2 = 32, .y2 = 32 };
	struct file *saved_filp;
	u64 before_gen;
	int ret;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64)), 0);

	t = drm_kunit_helper_alloc_drm_device_with_driver(test, dev,
							  struct v27_dirtyfb_test,
							  drm,
							  &v27_dirtyfb_drm_driver);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	drm = &t->drm;
	dcp = &t->dcp;

	t->pdev = kunit_platform_device_alloc(test, "dcp-v27-dirtyfb",
					      PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev), 0);
	platform_set_drvdata(t->pdev, dcp);

	dcp->dev = &t->pdev->dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_idle_cache = true;
	dcp->main_display = true;
	dcp->panel.width_mm = 300;
	v27_test_queue_init(dcp);
	INIT_WORK(&dcp->vblank_wq, v27_idle_test_noop);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, v27_idle_test_noop);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, v27_idle_test_noop);

	drm->mode_config.funcs = &v27_dirtyfb_mode_config_funcs;
	drm->mode_config.min_width = 32;
	drm->mode_config.min_height = 32;
	drm->mode_config.max_width = 16384;
	drm->mode_config.max_height = 16384;

	t->plane = drm_kunit_helper_create_primary_plane(test, drm, NULL,
							 &v27_dirtyfb_plane_helpers,
							 NULL, 0, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->plane);

	apple_crtc = drmm_kzalloc(drm, sizeof(*apple_crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, apple_crtc);
	apple_crtc->dcp = t->pdev;
	t->crtc = &apple_crtc->base;
	ret = drmm_crtc_init_with_planes(drm, t->crtc, t->plane, NULL,
					 &v27_dirtyfb_crtc_funcs, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_crtc_helper_add(t->crtc, &v27_dirtyfb_crtc_helpers);

	ret = drmm_encoder_init(drm, &t->encoder, NULL, DRM_MODE_ENCODER_TMDS, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	t->encoder.possible_crtcs = drm_crtc_mask(t->crtc);

	ret = drmm_connector_init(drm, &t->connector, &v27_dirtyfb_connector_funcs,
				  DRM_MODE_CONNECTOR_eDP, NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	drm_connector_helper_add(&t->connector, &v27_dirtyfb_connector_helpers);
	KUNIT_ASSERT_EQ(test, drm_connector_attach_encoder(&t->connector, &t->encoder), 0);
	drm_mode_config_reset(drm);
	dev_set_uevent_suppress(drm->primary->kdev, true);

	t->mode = drm_mode_create(drm);
	KUNIT_ASSERT_NOT_NULL(test, t->mode);
	t->mode->clock = 1000;
	t->mode->hdisplay = 128;
	t->mode->hsync_start = 136;
	t->mode->hsync_end = 144;
	t->mode->htotal = 160;
	t->mode->vdisplay = 128;
	t->mode->vsync_start = 136;
	t->mode->vsync_end = 144;
	t->mode->vtotal = 160;
	t->mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(t->mode);
	KUNIT_ASSERT_EQ(test, drm_kunit_add_mode_destroy_action(test, t->mode), 0);

	c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_dirtyfb_cleanup_action, c), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_dirtyfb_test_exit, t), 0);

	c->filp = mock_drm_getfile(drm->primary, O_RDWR);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->filp);
	file = c->filp->private_data;

	c->dma_obj = drm_gem_dma_create(drm, PAGE_ALIGN(t->mode->hdisplay * 4 * t->mode->vdisplay));
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->dma_obj);
	KUNIT_ASSERT_EQ(test, drm_gem_handle_create(file, &c->dma_obj->base, &c->handle), 0);

	cmd.width = t->mode->hdisplay;
	cmd.height = t->mode->vdisplay;
	cmd.pixel_format = DRM_FORMAT_XRGB8888;
	cmd.pitches[0] = t->mode->hdisplay * 4;
	cmd.handles[0] = c->handle;
	cmd.flags = DRM_MODE_FB_MODIFIERS;
	cmd.modifier[0] = DRM_FORMAT_MOD_LINEAR;
	info = drm_get_format_info(drm, cmd.pixel_format, cmd.modifier[0]);
	KUNIT_ASSERT_NOT_NULL(test, info);

	KUNIT_ASSERT_TRUE(test, dcp_v27_idle_cache_supported(dcp));
	KUNIT_ASSERT_TRUE(test, dcp_caches_scanout(t->pdev));

	c->fb = drm->mode_config.funcs->fb_create(drm, file, info, &cmd);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->fb);
	KUNIT_ASSERT_NOT_NULL(test, c->fb->funcs->dirty);
	KUNIT_EXPECT_TRUE(test, c->fb->funcs->dirty == drm_atomic_helper_dirtyfb);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_fb_eligible(c->fb));

	drm_modeset_acquire_init(&ctx, 0);
retry:
	state = drm_atomic_commit_alloc(drm);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->acquire_ctx = &ctx;
	conn_state = drm_atomic_get_connector_state(state, &t->connector);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, conn_state);
	crtc_state = drm_atomic_get_crtc_state(state, t->crtc);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, crtc_state);
	plane_state = drm_atomic_get_plane_state(state, t->plane);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, plane_state);
	ret = drm_atomic_set_crtc_for_connector(conn_state, t->crtc) ?:
	      drm_atomic_set_mode_for_crtc(crtc_state, t->mode) ?:
	      drm_atomic_set_crtc_for_plane(plane_state, t->crtc);
	KUNIT_ASSERT_EQ(test, ret, 0);
	crtc_state->enable = true;
	crtc_state->active = true;
	drm_atomic_set_fb_for_plane(plane_state, c->fb);
	plane_state->crtc_w = t->mode->hdisplay;
	plane_state->crtc_h = t->mode->vdisplay;
	plane_state->src_w = t->mode->hdisplay << 16;
	plane_state->src_h = t->mode->vdisplay << 16;
	ret = drm_atomic_commit(state);
	drm_atomic_commit_put(state);
	if (ret == -EDEADLK) {
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	KUNIT_ASSERT_EQ(test, ret, 0);

	/* Simulate active replay, then dispatch the DIRTYFB hook. */
	dcp->v27_idle_state = DCP_V27_IDLE_STATE_ACTIVE;
	dcp->v27_idle_template_valid = true;
	before_gen = dcp->v27_idle_gen;
	t->flushes = 0;
	t->track_idle_on_flush = true;

	ret = c->fb->funcs->dirty(c->fb, file, 0, 0, &clip, 1);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, t->flushes, 1U);
	KUNIT_EXPECT_GT(test, dcp->v27_idle_gen, before_gen);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);

	/* Non-caching profiles keep plain GEM FBs and headless client FBs. */
	dcp->hw.v27_idle_cache = false;
	KUNIT_EXPECT_FALSE(test, dcp_caches_scanout(t->pdev));

	c->plain_fb = drm->mode_config.funcs->fb_create(drm, file, info, &cmd);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->plain_fb);
	KUNIT_EXPECT_NULL(test, c->plain_fb->funcs->dirty);

	saved_filp = file->filp;
	file->filp = NULL;
	c->headless_fb = drm->mode_config.funcs->fb_create(drm, file, info, &cmd);
	file->filp = saved_filp;
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, c->headless_fb);
	KUNIT_EXPECT_PTR_EQ(test, c->headless_fb->funcs, &apple_drm_client_fb_funcs);
	KUNIT_EXPECT_NULL(test, c->headless_fb->funcs->dirty);
}

static enum dcp_v27_admission admission(const char *compat)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	return dcp_v27_admission(compat, &methods, &missing, &num_missing);
}

/* Builds with a complete table start, whatever SoC reports them. */
static void v27_complete_table_admits_test(struct kunit *test)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	KUNIT_EXPECT_EQ(test, dcp_v27_admission("27.2.0", &methods, &missing,
						&num_missing),
			DCP_V27_ADMITTED);
	KUNIT_EXPECT_PTR_EQ(test, methods, iomfb_v27_methods("27.2.0"));
	KUNIT_EXPECT_PTR_EQ(test, missing, NULL);
	KUNIT_EXPECT_EQ(test, num_missing, 0U);
	KUNIT_EXPECT_EQ(test, admission("27.0.0"), DCP_V27_ADMITTED);
}

/* 27 or later without a usable table is refused, never handed down. */
static void v27_unusable_table_refuses_test(struct kunit *test)
{
	const struct dcp_method_entry *methods;
	unsigned int num_missing;
	const char *missing;

	KUNIT_EXPECT_EQ(test, admission("27.1.0"), DCP_V27_NO_TABLE);
	KUNIT_EXPECT_EQ(test, admission("28.0.0"), DCP_V27_NO_TABLE);
	KUNIT_EXPECT_EQ(test, dcp_v27_admission("27.3.0", &methods, &missing,
						&num_missing),
			DCP_V27_INCOMPLETE);
	KUNIT_EXPECT_NOT_NULL(test, missing);
	KUNIT_EXPECT_GT(test, num_missing, 0U);
}

/* Older firmware keeps the 26.x, 14.x and 13.x selection. */
static void v27_older_firmware_not_v27_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, admission("26.6.2"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("26.5.2"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("14.7.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("13.5.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("12.3.0"), DCP_V27_NOT_V27);
	KUNIT_EXPECT_EQ(test, admission("UNKNOWN"), DCP_V27_NOT_V27);
}

/*
 * H17P 27.2 table = the common 27.2 table with the platform range A023-A044
 * numbered three lower (A020-A022 of the common build have no H17P
 * counterpart); every other ID is the common one. Checked entry by entry, so
 * an edit to either table that breaks the rule fails here.
 */
static void v27_h17p_27_2_table_test(struct kunit *test)
{
	const struct dcp_method_entry *common = iomfb_v27_methods("27.2.0");
	const struct dcp_method_entry *h17p =
		iomfb_v27_variant_methods("27.2.0", DCP_V27_VARIANT_H17P);
	unsigned int i, shifted = 0, num_missing;

	KUNIT_ASSERT_NOT_NULL(test, common);
	KUNIT_ASSERT_NOT_NULL(test, h17p);
	KUNIT_EXPECT_PTR_NE(test, h17p, common);
	for (i = 0; i < dcpep_num_methods; i++) {
		char want[4];
		unsigned int id;

		memcpy(want, common[i].tag, 4);
		if (want[0] == 'A' && want[1] == '0') {
			id = (want[2] - '0') * 10 + (want[3] - '0');
			KUNIT_EXPECT_FALSE(test, id >= 20 && id <= 22);
			if (id >= 23 && id <= 44) {
				id -= 3;
				want[2] = '0' + id / 10;
				want[3] = '0' + id % 10;
				shifted++;
			}
		}
		KUNIT_EXPECT_MEMEQ_MSG(test, h17p[i].tag, want, 4, "method %u", i);
	}
	KUNIT_EXPECT_EQ(test, shifted, 5U);

	/* The five that move, by name. */
	KUNIT_EXPECT_MEMEQ(test, h17p[dcpep_setup_video_limits].tag, "A024", 4);
	KUNIT_EXPECT_MEMEQ(test, h17p[dcpep_pipe_cfg_031].tag, "A030", 4);
	KUNIT_EXPECT_MEMEQ(test, h17p[dcpep_dfb_query].tag, "A032", 4);
	KUNIT_EXPECT_MEMEQ(test, h17p[dcpep_get_dfb_info].tag, "A033", 4);
	KUNIT_EXPECT_MEMEQ(test, h17p[dcpep_get_dfb_compression_info].tag, "A034", 4);

	KUNIT_EXPECT_PTR_EQ(test, iomfb_v27_missing_method(h17p, &num_missing), NULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_methods_renumbered(h17p));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_sleep_methods_complete(h17p));
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_property(h17p), 0x4fU);
}

/* Only 27.2 has an H17P table; the common variant is the compat lookup. */
static void v27_variant_lookup_test(struct kunit *test)
{
	static const char *const builds[] = { "27.0.0", "27.2.0", "27.3.0", "28.0.0" };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(builds); i++)
		KUNIT_EXPECT_PTR_EQ(test,
				    iomfb_v27_variant_methods(builds[i], DCP_V27_VARIANT_COMMON),
				    iomfb_v27_methods(builds[i]));
	KUNIT_EXPECT_NULL(test, iomfb_v27_variant_methods("27.0.0", DCP_V27_VARIANT_H17P));
	KUNIT_EXPECT_NULL(test, iomfb_v27_variant_methods("27.3.0", DCP_V27_VARIANT_H17P));
	KUNIT_EXPECT_NULL(test, iomfb_v27_variant_methods("28.0.0", DCP_V27_VARIANT_H17P));
	KUNIT_EXPECT_NULL(test, iomfb_v27_variant_methods("27.2.0", DCP_V27_VARIANT_NONE));
}

/*
 * The opaque-X property id comes with the build's method table: 0x4f on
 * 27.3 (measured, linux#1878) and on 27.2 (measured on the K114s,
 * linux#4663), none on 27.0.
 */
static void v27_opaque_x_property_test(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_property(iomfb_v27_methods("27.2.0")),
			0x4fU);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_property(iomfb_v27_methods("27.3.0")),
			0x4fU);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_property(iomfb_v27_methods("27.0.0")),
			0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_property(NULL), 0U);
}

static struct apple_dcp *v27_opaque_x_dcp(struct kunit *test, const char *compat,
					  enum dcp_iomfb_method_profile profile)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	v27_test_queue_init(dcp);
	dcp->panel_identity = kunit_kzalloc(test, sizeof(*dcp->panel_identity),
					    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->panel_identity);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.iomfb_method_profile = profile;
	dcp->v27_methods = iomfb_v27_methods(compat);
	dcp->xrgb_alpha_only = true;
	dcp->xrgb_x_alpha = true;
	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_WAITING);
	return dcp;
}

/* Only a firmware 27 pipe with a known id and an A352 ID sends one. */
static void v27_opaque_x_id_gate_test(struct kunit *test)
{
	struct apple_dcp *dcp;

	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0x4fU);
	/* Queueless pipes have no sender. */
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_H17G;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);

	/* External pipes keep their path. */
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_H17P_EXTERNAL;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
	if (IS_ENABLED(CONFIG_APPLE_T8122_FW26)) {
		dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_J613_EXT26;
		KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
	}
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->panel_identity = NULL;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
	/* External processors flagged xrgb_x_alpha send 0x4f without panel_identity. */
	dcp->hw.external_processor = true;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0x4fU);
	dcp->xrgb_x_alpha = false;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);

	/* Only panels whose firmware is known to blend X as alpha. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->xrgb_alpha_only = false;
	dcp->xrgb_x_alpha = false;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
	/* The T6050 panel: XRGB offered, property sent. */
	dcp->xrgb_x_alpha = true;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0x4fU);

	/* H17P keeps its own 0x49 send. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->fw_compat = DCP_FIRMWARE_H17P;
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);

	/* 27.0 has no id; 27.3's partial table has no A352 to send it with. */
	dcp = v27_opaque_x_dcp(test, "27.0.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
	dcp = v27_opaque_x_dcp(test, "27.3.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0U);
}

/* A firmware 27 refusal leaves X as alpha but the pipe running. */
static void v27_opaque_x_refusal_not_fatal_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	u32 status = 4;

	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_QUEUED);
	iomfb_opaque_x_complete(dcp, &status, NULL);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_REFUSED);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));

	/* A power-on tries again; an accepted property is ready. */
	iomfb_opaque_x_reset_h17p(dcp);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_WAITING);
	status = 0;
	/* A reply to a send from before the restart no longer counts. */
	iomfb_opaque_x_complete(dcp, &status, NULL);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_WAITING);
	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_QUEUED);
	iomfb_opaque_x_complete(dcp, &status, NULL);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_READY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));

	/* No status at all (transport gone) is sent again, not refused. */
	atomic_set(&dcp->iomfb.opaque_x_state, IOMFB_OPAQUE_X_QUEUED);
	iomfb_opaque_x_complete(dcp, NULL, NULL);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_WAITING);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
}

static bool v27_has_format(const u32 *fmts, u32 n, u32 format)
{
	for (u32 i = 0; i < n; i++)
		if (fmts[i] == format)
			return true;
	return false;
}

/*
 * 27.2 is verified: an alpha-only primary (T8142, T6041) offers XRGB and
 * XBGR again next to its alpha formats. 27.0 and an unknown build are not.
 */
static void v27_opaque_x_verified_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	const u32 *fmts;
	u32 n;

	KUNIT_EXPECT_TRUE(test, iomfb_v27_opaque_x_verified(iomfb_v27_methods("27.2.0")));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_verified(iomfb_v27_methods("27.0.0")));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_verified(NULL));
	KUNIT_EXPECT_EQ(test, iomfb_v27_opaque_x_id(dcp), 0x4fU);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));

	/* What apple_drv.c builds the T8142/T6041 primary with. */
	fmts = apple_plane_primary_formats(true, true, dcp->xrgb_alpha_only,
					   iomfb_v27_opaque_x_offers_xrgb(dcp),
					   false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XBGR8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ARGB8888));

	/* The T6050 primary keeps XRGB, as before. */
	dcp->xrgb_alpha_only = false;
	fmts = apple_plane_primary_formats(true, true, dcp->xrgb_alpha_only,
					   iomfb_v27_opaque_x_offers_xrgb(dcp),
					   false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XBGR8888));

	/* Without a known id (27.0) the alpha-only primary stays alpha only. */
	dcp = v27_opaque_x_dcp(test, "27.0.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	fmts = apple_plane_primary_formats(true, true, true,
					   iomfb_v27_opaque_x_offers_xrgb(dcp),
					   false, &n);
	KUNIT_EXPECT_FALSE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
}

/*
 * A DCP whose A352 sends go through the real command channel: test_send
 * records them, and the test answers with an ack.
 */
struct v27_ox_wire {
	struct apple_dcp dcp;
	int fail;
	unsigned int sends;
	u32 id;
	u32 value;
	u32 status;
	u64 ack;
};

static int v27_ox_wire_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct v27_ox_wire *w = container_of(dcp, struct v27_ox_wire, dcp);
	enum dcp_context_id ctx = FIELD_GET(IOMFB_MSG_CONTEXT, message);
	u16 offset = FIELD_GET(IOMFB_MSG_OFFSET, message);
	struct dcp_packet_header *hdr;
	u8 *in;

	/* A352 goes out on the command context, at shmem offset 0. */
	if (endpoint != IOMFB_ENDPOINT || ctx != DCP_CONTEXT_CMD)
		return 0;
	hdr = (struct dcp_packet_header *)(dcp->shmem + offset);
	if (memcmp(hdr->tag, "253A", 4))
		return 0;
	in = (u8 *)(hdr + 1);
	w->sends++;
	w->id = get_unaligned_le32(in);
	w->value = get_unaligned_le32(in + 4);
	if (w->fail)
		return w->fail;
	put_unaligned_le32(w->status, in + hdr->in_len);
	w->ack = FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
		 FIELD_PREP(IOMFB_MSG_CONTEXT, ctx) | IOMFB_MSG_ACK;
	return 0;
}

static void v27_ox_wire_ack(struct v27_ox_wire *w)
{
	u64 ack = w->ack;

	w->ack = 0;
	if (ack)
		iomfb_recv_msg(&w->dcp, ack);
}

static void v27_ox_wire_noop(struct work_struct *work)
{
}

static void v27_ox_wire_exit(void *data)
{
	struct v27_ox_wire *w = data;

	iomfb_queue_stop(&w->dcp);
}

static struct v27_ox_wire *v27_ox_wire_init(struct kunit *test,
					    enum dcp_iomfb_method_profile profile)
{
	struct v27_ox_wire *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct apple_dcp *dcp;
	struct device *dev;

	KUNIT_ASSERT_NOT_NULL(test, w);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dcp = &w->dcp;
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.iomfb_method_profile = profile;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->xrgb_alpha_only = true;
	dcp->xrgb_x_alpha = true;
	dcp->panel_identity = kunit_kzalloc(test, sizeof(*dcp->panel_identity),
					    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->panel_identity);
	dcp->shmem = kunit_kzalloc(test, 0x10000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	v27_test_queue_init(dcp);
	INIT_WORK(&dcp->vblank_wq, v27_ox_wire_noop);
	INIT_DELAYED_WORK(&dcp->swap_watchdog_wq, v27_ox_wire_noop);
	INIT_DELAYED_WORK(&dcp->backlight.retry_work, v27_ox_wire_noop);
	dcp->test_send = v27_ox_wire_send;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_ox_wire_exit, w), 0);
	return w;
}

/* A present arms the property; the queue sends it once. */
static void v27_ox_wire_present(struct v27_ox_wire *w)
{
	struct apple_dcp *dcp = &w->dcp;

	mutex_lock(&dcp->iomfb.lock);
	iomfb_present_complete_h17p(dcp, 0, true);
	iomfb_enqueue_opaque_x(dcp);
	mutex_unlock(&dcp->iomfb.lock);
	schedule_work(&dcp->iomfb.work);
	flush_work(&dcp->iomfb.work);
}

/*
 * Queue pipes: after a present, A352 0x4f = 0 goes out on the IOMFB queue;
 * its status is kept; a firmware restart sends it again.
 */
static void v27_opaque_x_queue_path_test(struct kunit *test)
{
	struct v27_ox_wire *w = v27_ox_wire_init(test, DCP_IOMFB_METHODS_DEFAULT);
	struct apple_dcp *dcp = &w->dcp;

	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 1U);
	KUNIT_EXPECT_EQ(test, w->id, 0x4fU);
	KUNIT_EXPECT_EQ(test, w->value, 0U);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_QUEUED);
	v27_ox_wire_ack(w);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_READY);

	/* Presents while it holds send nothing more. */
	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 1U);

	/* A warm restart, DPMS on or sleep wake: sent again. */
	iomfb_opaque_x_restarted(dcp);
	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 2U);
	v27_ox_wire_ack(w);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_READY);

	/* A refusal holds until the next restart, and does not crash the DCP. */
	iomfb_opaque_x_restarted(dcp);
	w->status = 4;
	v27_ox_wire_present(w);
	v27_ox_wire_ack(w);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_REFUSED);
	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 3U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
}

/* A queue send that does not go out is unwound and tried after the next present. */
static void v27_opaque_x_queue_send_failure_test(struct kunit *test)
{
	struct v27_ox_wire *w = v27_ox_wire_init(test, DCP_IOMFB_METHODS_DEFAULT);
	struct apple_dcp *dcp = &w->dcp;

	w->fail = -EIO;
	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 1U);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_WAITING);
	KUNIT_EXPECT_EQ(test, dcp->ch_cmd.depth, 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));

	w->fail = 0;
	v27_ox_wire_present(w);
	KUNIT_EXPECT_EQ(test, w->sends, 2U);
	v27_ox_wire_ack(w);
	KUNIT_EXPECT_EQ(test, iomfb_opaque_x_state(dcp), IOMFB_OPAQUE_X_READY);
}


/*
 * XRGB on the primary: offered where X is opaque or made so, never on an
 * X-as-alpha pipe without the property.
 */
static void v27_opaque_x_primary_formats_test(struct kunit *test)
{
	const u32 *fmts;
	u32 n;

	/*
	 * X as alpha, property sent and verified: full primary format list
	 * including XR30 when supports_xrgb2101010 is true, and still without
	 * XR30 when supports_xrgb2101010 is false.
	 */
	fmts = apple_plane_primary_formats(true, true, true, true, false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XBGR8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ARGB8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ABGR8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ARGB2101010));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB2101010));

	fmts = apple_plane_primary_formats(true, false, true, true, false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ARGB2101010));
	KUNIT_EXPECT_FALSE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB2101010));

	/* X as alpha, no property or unverified: alpha only, as before. */
	fmts = apple_plane_primary_formats(true, true, true, false, false, &n);
	KUNIT_EXPECT_FALSE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	KUNIT_EXPECT_FALSE(test, v27_has_format(fmts, n, DRM_FORMAT_XBGR8888));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_ARGB8888));

	/* Pipes that never blend X keep their lists. */
	fmts = apple_plane_primary_formats(true, true, false, false, false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB2101010));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	fmts = apple_plane_primary_formats(true, true, false, true, false, &n);
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB2101010));
	fmts = apple_plane_primary_formats(true, false, false, false, false, &n);
	KUNIT_EXPECT_FALSE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB2101010));
	KUNIT_EXPECT_TRUE(test, v27_has_format(fmts, n, DRM_FORMAT_XRGB8888));
	fmts = apple_plane_primary_formats(true, true, true, true, true, &n);
	KUNIT_EXPECT_EQ(test, n, 1U);
	KUNIT_EXPECT_EQ(test, fmts[0], (u32)DRM_FORMAT_XRGB8888);
}

/* D003 bandwidth replies: a scratch slot at 0x40 in a 0x100-byte window */
#define V27_BW_SCRATCH 0x2a0040ULL
#define V27_BW_OFFSET 0x40
#define V27_BW_WINDOW 0x100

static void v27_rt_bw_fill(u8 *out, size_t size)
{
	memset(out, 0xa5, size);
}

/* The short layout carries the slot address and a zero status. */
static void v27_rt_bw_short_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct apple_dcp_h17p_rt_bw_reply reply;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_OFFSET, V27_BW_WINDOW,
						  false), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);
}

/* The extended layout also names the slot's offset in its window and size. */
static void v27_rt_bw_extended_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_OFFSET, V27_BW_WINDOW,
						  false), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), V27_BW_OFFSET);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 8U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);

	/* The last 8 bytes of the window are still a whole slot. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 8, V27_BW_WINDOW,
						  false), 0);
}

/* Doorbell-backed 4-byte scratch slots leave the extended slot fields clear. */
static void v27_rt_bw_doorbell_reply_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply, before;

	/* 4-byte aligned offset (e.g. 0x14) succeeds with zero slot offset/size. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x14, V27_BW_WINDOW, true), 0);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.scratch), V27_BW_SCRATCH);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(reply.config.clock_request), 0ULL);
	KUNIT_EXPECT_EQ(test, reply.unknown_10, 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_18, 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_20[0], 0U);
	KUNIT_EXPECT_EQ(test, reply.unknown_20[1], 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.status), 0U);

	/* 8-byte aligned doorbell slot (e.g. 0x18) also leaves slot fields clear. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	KUNIT_ASSERT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x18, V27_BW_WINDOW, true), 0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_offset), 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(reply.scratch_size), 0U);

	/* The last 4 bytes of the window still fit a 4-byte register. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 4, V27_BW_WINDOW,
						  true), 0);

	/* Misaligned or out-of-window doorbell slots fail without writing out. */
	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	before = reply;
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x12, V27_BW_WINDOW, true),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0, 2, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW, V27_BW_WINDOW,
						  true), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, &reply, &before, sizeof(reply));
}

/* A short request, an unknown reply size or a null config writes nothing. */
static void v27_rt_bw_malformed_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct apple_dcp_h17p_rt_bw_request null_config = {
		.config_null = cpu_to_le32(1),
	};
	u8 out[0x40], before[0x40];
	static const u32 bad_out[] = { 0, 0x10, 0x18, 0x28, 0x30, 0x40 };
	unsigned int i;

	v27_rt_bw_fill(out, sizeof(out));
	memcpy(before, out, sizeof(out));

	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x2c, &request, 0,
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x14, &request, 3,
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	for (i = 0; i < ARRAY_SIZE(bad_out); i++)
		KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, bad_out[i], &request,
							  sizeof(request),
							  V27_BW_SCRATCH,
							  V27_BW_OFFSET,
							  V27_BW_WINDOW, false),
				-EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x14, &null_config,
						  sizeof(null_config),
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(out, 0x2c, &null_config,
						  sizeof(null_config),
						  V27_BW_SCRATCH, V27_BW_OFFSET,
						  V27_BW_WINDOW, false), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, out, before, sizeof(out));
}

/* The extended reply refuses slots that are unaligned or under 8 bytes. */
static void v27_rt_bw_short_slot_test(struct kunit *test)
{
	struct apple_dcp_h17p_rt_bw_request request = { 0 };
	struct dcp_v27_rt_bw_extended_reply reply, before;

	v27_rt_bw_fill((u8 *)&reply, sizeof(reply));
	before = reply;

	/* A 4-byte aligned offset cannot hold an 8-byte slot in device memory. */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0x14, V27_BW_WINDOW, false),
			-EINVAL);
	/* A 4-byte slot at the end of the window */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW - 4, V27_BW_WINDOW,
						  false), -EINVAL);
	/* A window of only 4 bytes, and an offset past the window */
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  0, 4, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, dcp_v27_rt_bw_reply(&reply, sizeof(reply), &request,
						  sizeof(request), V27_BW_SCRATCH,
						  V27_BW_WINDOW, V27_BW_WINDOW,
						  false), -EINVAL);
	KUNIT_EXPECT_MEMEQ(test, &reply, &before, sizeof(reply));
}

/*
 * The HDMI PQ element goes through SDR first only on a 27.x HDMI link that
 * is not settled or lost its mode, and only when PQ is asked for.
 */
static void v27_hdmi_pq_from_sdr_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hdmi_hpd = (struct gpio_desc *)dcp;	/* any non-NULL descriptor */
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->pq_requested = true;

	/* Boot, wake or HPD low: not settled. */
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_pq_from_sdr(dcp, false));
	/* A running link that a compositor switches to HDR. */
	dcp->hdmi_link_settled = true;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, false));
	/* The firmware set the link up again itself and dropped the mode. */
	KUNIT_EXPECT_TRUE(test, dcp_hdmi_pq_from_sdr(dcp, true));

	dcp->hdmi_link_settled = false;
	dcp->pq_requested = false;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->pq_requested = true;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_USB;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->hdmi_hpd = NULL;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
	dcp->hdmi_hpd = (struct gpio_desc *)dcp;
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	KUNIT_EXPECT_FALSE(test, dcp_hdmi_pq_from_sdr(dcp, true));
}

/*
 * VRR_ENABLED alone sets the mode of a 27.x external output again: not with
 * a mode set of its own, without a display, or on a panel or older firmware.
 */
static void v27_vrr_reselect_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_connector *con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	struct drm_crtc_state *old = kunit_kzalloc(test, sizeof(*old), GFP_KERNEL);
	struct drm_crtc_state *new = kunit_kzalloc(test, sizeof(*new), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, con);
	KUNIT_ASSERT_NOT_NULL(test, old);
	KUNIT_ASSERT_NOT_NULL(test, new);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->fixed_connector_type = DRM_MODE_CONNECTOR_HDMIA;
	dcp->connector = con;
	con->connected = true;
	dcp->mode_state.valid = true;
	old->active = true;
	new->active = true;

	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	/* Fullscreen: on, and off again. */
	new->vrr_enabled = true;
	KUNIT_EXPECT_TRUE(test, dcp_vrr_reselect_due(dcp, old, new));
	KUNIT_EXPECT_TRUE(test, dcp_vrr_reselect_due(dcp, new, old));
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, NULL, new));

	new->mode_changed = true;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	new->mode_changed = false;
	new->active = false;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	new->active = true;
	con->connected = false;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	con->connected = true;
	dcp->mode_state.valid = false;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	dcp->mode_state.valid = true;

	dcp->main_display = true;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	dcp->main_display = false;
	dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	KUNIT_EXPECT_FALSE(test, dcp_vrr_reselect_due(dcp, old, new));
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	KUNIT_EXPECT_TRUE(test, dcp_vrr_reselect_due(dcp, old, new));
}

static void v27_external_backlight_apply_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_connector *con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	struct dcp_swap_submit_req_h17p *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct dcp_present_h17p *wire = kunit_kzalloc(test, sizeof(*wire), GFP_KERNEL);
	u64 expected;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, con);
	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_ASSERT_NOT_NULL(test, wire);

	mutex_init(&dcp->iomfb.lock);
	dcp->connector = con;
	dcp->ext_backlight = true;
	dcp->ext_bl_min = 4U << 16;
	dcp->ext_bl_max = 600U << 16;
	con->bl_level = 500;
	KUNIT_ASSERT_TRUE(test, dcp_ext_backlight_nits(dcp, &expected));

	/* Unverified H17P external swaps are left untouched. */
	dcp->fw_compat = DCP_FIRMWARE_H17P;
	dcp->brightness.update = true;
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;
	memset(wire, 0xa5, sizeof(*wire));
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_h17p(dcp, req, wire));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, wire->swap[0x354], (u8)0xa5);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* Firmware 27 surface-less swap keeps the update pending for a surface. */
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	req->surf_null[0] = 1;
	memset(wire, 0xa5, sizeof(*wire));
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_h17p(dcp, req, wire));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, wire->swap[0x354], (u8)0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(wire->swap + 0x35e), 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* Firmware 27 swap with a surface encodes brightness_update and nits. */
	req->surf_null[0] = 0;
	memset(wire, 0xa5, sizeof(*wire));
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_h17p(dcp, req, wire));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, wire->swap[0x354], (u8)1);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(wire->swap + 0x35e), expected);
	KUNIT_EXPECT_FALSE(test, dcp->brightness.update);

	/* Missing DisplayAttributes range keeps a chosen level armed. */
	dcp->ext_bl_max = 0;
	dcp->brightness.update = true;
	memset(wire, 0xa5, sizeof(*wire));
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_h17p(dcp, req, wire));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, wire->swap[0x354], (u8)0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(wire->swap + 0x35e), 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* Before userspace chooses a level, send nothing and clear update. */
	con->bl_level = -1;
	memset(wire, 0xa5, sizeof(*wire));
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_h17p(dcp, req, wire));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, wire->swap[0x354], (u8)0);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(wire->swap + 0x35e), 0ULL);
	KUNIT_EXPECT_FALSE(test, dcp->brightness.update);
}

struct v27_panel_curve_wire {
	struct apple_dcp dcp;
	struct work_struct ack_work;
	u64 pending_ack;
	struct iomfb_transaction tx;
	struct completion released;
	unsigned int finished;
	int result;
	unsigned int reset_on_read;
	unsigned int corrupt_read;
	unsigned int starts;
	unsigned int cancels;
	unsigned int writes;
	unsigned int first_verify;
	bool refuse_start;
	bool zero_id;
	bool refuse_cancel;
	u32 reservation;
	u32 handed_off;
	u32 cancelled;
	u32 last_write;
	bool submit_wire;
	bool accept_wire;
	bool cursor_only;
	bool drop;
	u32 drop_id;
	struct completion replayed;
	u32 complete_after_ack;
	u32 completed;
	bool lose_backlight;
	bool reset_on_start;
	bool restart_on_start;
	bool disconnect_on_start;
	bool poweroff_on_submit;
	bool relight_on_submit;
	u32 hm_at_submit;
	bool fail_start;
	bool fail_submit;
	bool fail_first;
	bool fail_second;
	bool fail_verify;
	u32 submitted;
	u32 submitted_format;
	u32 submitted_xfer;
	bool bad_request;
	u8 slot[0x290];
	u8 matrix[4][64];
	unsigned int peer_matrix_reads;
	unsigned int failed_peer_matrix;
	unsigned int matrix_reads;
	unsigned int matrix_writes;
	unsigned int refuse_matrix;
	unsigned int reset_matrix;
	unsigned int corrupt_matrix;
	unsigned int peer_reads;
	unsigned long peers;
	unsigned int occupied_peer;
	unsigned int contrast_reads;
	bool inspecting;
	bool hold_reply;
	bool active_contrast;
	bool manual_contrast;
	bool no_contrast;
	u64 strength;
	unsigned int failed_peer;
	u32 reply_version;
	u32 reply_curve_type;
	u32 get_status;
	u32 set_status;
	unsigned int get_calls;
	unsigned int set_calls;
	u64 set_masks[8];
	u32 set_stages[8];
	u32 set_types[8];
	u32 set_params[8][5];
	/* Refuse this A119 call, counted from 1. */
	unsigned int refuse_call;
	u32 last_in_len;
	u32 last_out_len;
	u32 last_block_type;
	u32 last_param_count;
	u64 last_data_size;
	u32 last_curve_version;
	u32 last_curve_type;
};

static void v27_trc_shown(struct apple_dcp *dcp, void *data, void *cookie)
{
	struct v27_panel_curve_wire *w = container_of(dcp, struct v27_panel_curve_wire, dcp);
	u32 id = get_unaligned((u32 *)data);

	if (!dcp_present_complete_h17p(&dcp->present_state_h17p, id)) {
		w->bad_request = true;
		return;
	}
	iomfb_present_complete_h17p(dcp, id, !w->drop && id != w->drop_id);
	w->completed = id;
	if (w->drop_id && id > w->drop_id)
		complete(&w->replayed);
}

static void v27_panel_curve_ack_work(struct work_struct *work)
{
	struct v27_panel_curve_wire *w =
		container_of(work, struct v27_panel_curve_wire, ack_work);
	u64 ack = xchg(&w->pending_ack, 0);
	u32 id = xchg(&w->complete_after_ack, 0);

	if (ack)
		iomfb_recv_msg(&w->dcp, ack);
	if (id && iomfb_queue_callback(&w->dcp, v27_trc_shown, &id, sizeof(id), NULL))
		w->bad_request = true;
}

static void v27_panel_matrix_msg(struct v27_panel_curve_wire *w, u8 *in, u8 *out, bool read)
{
	u64 slot = get_unaligned_le64(in + 0x18);
	size_t size = sizeof(w->matrix[0]);

	if (slot >= ARRAY_SIZE(w->matrix) || get_unaligned_le32(in + 0x50) != 3 ||
	    get_unaligned_le64(in + 0x20) ||
	    get_unaligned_le64(in + (read ? 0x54 : 0x1054)) != size) {
		w->bad_request = true;
		return;
	}
	if (slot >= 2) {
		if (!read || w->last_in_len != 0x5c || w->last_out_len != 0x1004 ||
		    w->reservation) {
			w->bad_request = true;
			return;
		}
		w->peer_matrix_reads++;
		if (w->failed_peer_matrix == slot)
			put_unaligned_le32(1, out + 0x1000);
		else
			memcpy(out, w->matrix[slot], size);
		return;
	}
	if (read) {
		memcpy(out, w->matrix[slot], size);
		if (++w->matrix_reads == w->corrupt_matrix)
			out[16] ^= 1;
		if (w->matrix_reads == w->reset_matrix)
			dcp_panel_curve_reset(&w->dcp);
		return;
	}
	if (++w->matrix_writes == w->refuse_matrix) {
		put_unaligned_le32(1, out);
		return;
	}
	if (get_unaligned_le32(in + 0x54) != 1 || memchr_inv(in + 0x58, 0, 12) ||
	    memchr_inv(in + 0x88, 0, 12))
		w->bad_request = true;
	memcpy(w->matrix[slot], in + 0x54, size);
}

static int v27_panel_curve_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct v27_panel_curve_wire *w =
		container_of(dcp, struct v27_panel_curve_wire, dcp);
	enum dcp_context_id ctx = FIELD_GET(IOMFB_MSG_CONTEXT, message);
	u16 offset = FIELD_GET(IOMFB_MSG_OFFSET, message);
	struct dcp_packet_header *hdr;
	u8 *in, *out;

	if (endpoint != IOMFB_ENDPOINT || ctx != DCP_CONTEXT_CMD)
		return 0;
	hdr = (struct dcp_packet_header *)(dcp->shmem + offset);
	in = (u8 *)(hdr + 1);
	out = in + hdr->in_len;
	if (dcp->panel_trc && !memcmp(hdr->tag, "654A", 4)) {
		struct dcp_swap_start_resp_h17p resp = {};

		if (w->reservation || hdr->in_len != 16 || hdr->out_len != 8 ||
		    memchr_inv(in, 0, 16))
			w->bad_request = true;
		if (w->fail_start) {
			w->fail_start = false;
			return -ETIMEDOUT;
		}
		w->starts++;
		w->writes = 0;
		w->first_verify = 0;
		resp.ret = w->refuse_start;
		if (!resp.ret && !w->zero_id)
			resp.swap_id = 0x80000000U | w->starts;
		if (w->reset_on_start)
			dcp_panel_curve_reset(dcp);
		if (w->restart_on_start)
			dcp_panel_curve_restart(dcp);
		if (w->disconnect_on_start)
			dcp->connector->connected = false;
		w->reservation = resp.swap_id;
		memcpy(out, &resp, sizeof(resp));
		goto ack;
	}
	if (w->submit_wire && !memcmp(hdr->tag, "854A", 4)) {
		const struct dcp_swap_submit_req_v27 *wire = (const void *)in;
		struct dcp_swap_submit_resp_h17p resp = { .ret = 1 };

		if (!w->reservation || w->reservation != wire->swap.swap_id ||
		    hdr->in_len != sizeof(*wire) || hdr->out_len != sizeof(resp))
			w->bad_request = true;
		if (w->cursor_only) {
			if (!wire->surf_null[0] || wire->surf_null[1] ||
			    wire->swap.swap_enabled != BIT(1))
				w->bad_request = true;
		} else if (wire->surf_null[0] || !(wire->swap.swap_enabled & BIT(0))) {
			w->bad_request = true;
		}
		w->hm_at_submit = dcp->edr_hm;
		if (w->poweroff_on_submit)
			iomfb_edr_poweroff_v27(dcp);
		if (w->relight_on_submit)
			WRITE_ONCE(dcp->edr_bl_off, false);
		if (w->fail_submit) {
			w->fail_submit = false;
			return -ETIMEDOUT;
		}
		if (w->accept_wire) {
			resp.ret = 0;
			WRITE_ONCE(w->complete_after_ack, wire->swap.swap_id);
		}
		w->submitted = wire->swap.swap_id;
		w->submitted_format = wire->surf[0].base.format;
		w->submitted_xfer = wire->surf[0].base.xfer_func;
		w->reservation = 0;
		memcpy(out, &resp, sizeof(resp));
		goto ack;
	}
	if (dcp->panel_trc && !memcmp(hdr->tag, "584A", 4)) {
		if (hdr->in_len != 4 || hdr->out_len != 4 || !w->reservation ||
		    get_unaligned_le32(in) != w->reservation)
			w->bad_request = true;
		w->cancelled = get_unaligned_le32(in);
		w->cancels++;
		w->reservation = 0;
		put_unaligned_le32(w->refuse_cancel, out);
		goto ack;
	}
	if (dcp->panel_trc && !memcmp(hdr->tag, "911A", 4)) {
		if (!w->reservation || get_unaligned_le64(in + 0x10) != w->reservation)
			w->bad_request = true;
		/* All panel input records are inline. Never send a side buffer. */
		if (hdr->in_len != sizeof(struct dcp_iomfb_set_block_req) ||
		    memchr_inv(in + 0x105c, 0, 16) ||
		    (get_unaligned_le32(in + 8) == 0x34 &&
		     memchr_inv(in + 0x54 + 0x2c, 0, 16)))
			w->bad_request = true;
		if (w->fail_first && !w->writes) {
			w->fail_first = false;
			return -ETIMEDOUT;
		}
		if (w->fail_second && w->writes == 1) {
			w->fail_second = false;
			return -ETIMEDOUT;
		}
		w->writes++;
		w->last_write = w->reservation;
	} else if (dcp->panel_trc) {
		if (get_unaligned_le64(in + 0x10))
			w->bad_request = true;
		if (w->fail_verify && w->reservation && w->writes) {
			w->fail_verify = false;
			return -ETIMEDOUT;
		}
		if (w->writes && !w->first_verify)
			w->first_verify = w->writes;
	}
	w->last_in_len = hdr->in_len;
	w->last_out_len = hdr->out_len;
	w->last_block_type = get_unaligned_le32(in + 8);
	if (w->last_block_type == 0x8d) {
		memset(out, 0, hdr->out_len);
		if (memcmp(hdr->tag, "021A", 4) || hdr->in_len != 0x5c ||
		    hdr->out_len != 0x1004 || memchr_inv(in + 0x10, 0, 0x44) ||
		    get_unaligned_le64(in + 0x54) != 64 || w->reservation)
			w->bad_request = true;
		w->contrast_reads++;
		out[0] = w->active_contrast;
		out[1] = !w->no_contrast;
		put_unaligned_le64(w->strength, out + 8);
		out[16] = w->manual_contrast;
		goto ack;
	}
	if ((dcp->panel_trc || w->inspecting) && w->last_block_type == 0x33) {
		memset(out, 0, hdr->out_len);
		v27_panel_matrix_msg(w, in, out, !memcmp(hdr->tag, "021A", 4));
		goto ack;
	}
	if ((dcp->panel_trc || w->inspecting) && get_unaligned_le64(in + 0x18)) {
		u64 stage = get_unaligned_le64(in + 0x18);

		memset(out, 0, hdr->out_len);
		if (memcmp(hdr->tag, "021A", 4) || w->last_block_type != 0x34 ||
		    (stage > 11 && stage != 14) || get_unaligned_le64(in + 0x10) ||
		    get_unaligned_le64(in + 0x20) != 7 || get_unaligned_le64(in + 0x28) ||
		    get_unaligned_le32(in + 0x50) != 4 || hdr->out_len != 0x1004 ||
		    get_unaligned_le64(in + 0x54) != sizeof(w->slot)) {
			w->bad_request = true;
			goto ack;
		}
		w->peers |= BIT(stage);
		w->peer_reads++;
		if (stage == w->occupied_peer) {
			put_unaligned_le32(1, out);
			put_unaligned_le32(4, out + 8);
		}
		if (stage == w->failed_peer)
			put_unaligned_le32(1, out + 0x1000);
		goto ack;
	}
	if ((dcp->panel_trc || w->inspecting) &&
	    (w->last_block_type != 0x34 || get_unaligned_le32(in + 0x50) != 4 ||
	     get_unaligned_le64(in + 0x18) || get_unaligned_le64(in + 0x20) != 7 ||
	     get_unaligned_le64(in + 0x28)))
		w->bad_request = true;
	w->last_param_count = get_unaligned_le32(in + 0x50);

	if (!memcmp(hdr->tag, "021A", 4)) {
		w->get_calls++;
		w->last_data_size = get_unaligned_le64(in + 0x54);
		memset(out, 0, hdr->out_len);
		put_unaligned_le32(w->reply_version, out);
		put_unaligned_le32(w->reply_curve_type, out + 8);
		put_unaligned_le32(w->get_status, out + DCP_IOMFB_BLOCK_MAX_DATA);
		if ((dcp->panel_trc || w->inspecting)) {
			memcpy(out, w->slot, sizeof(w->slot));
			if (w->get_calls == w->corrupt_read)
				out[0x20] ^= 1;
			if (w->get_calls == w->reset_on_read)
				dcp_panel_curve_reset(dcp);
		}
	} else if (!memcmp(hdr->tag, "911A", 4)) {
		if (w->set_calls < ARRAY_SIZE(w->set_masks)) {
			w->set_masks[w->set_calls] = get_unaligned_le64(in + 0x20);
			w->set_stages[w->set_calls] = get_unaligned_le64(in + 0x18);
			w->set_types[w->set_calls] = get_unaligned_le32(in + 0x5c);
			for (int i = 0; i < 5; i++)
				w->set_params[w->set_calls][i] =
					get_unaligned_le32(in + 0x60 + 4 * i);
		}
		w->set_calls++;
		w->last_data_size = get_unaligned_le64(in + 0x1054);
		w->last_curve_version = get_unaligned_le32(in + 0x54);
		w->last_curve_type = get_unaligned_le32(in + 0x5c);
		if (dcp->panel_trc && w->set_calls != w->refuse_call && !w->set_status)
			memcpy(w->slot, in + 0x54, sizeof(w->slot));
		put_unaligned_le32(w->set_calls == w->refuse_call ? 1 : w->set_status, out);
	} else {
		return 0;
	}

ack:
	WRITE_ONCE(w->pending_ack,
		   FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
		   FIELD_PREP(IOMFB_MSG_CONTEXT, ctx) | IOMFB_MSG_ACK);
	if (!w->hold_reply)
		schedule_work(&w->ack_work);
	return 0;
}

static void v27_panel_curve_exit(void *data)
{
	struct v27_panel_curve_wire *w = data;
	struct iomfb_transaction *active;

	/* Stop the queue before cancelling the ACK it can schedule. */
	iomfb_queue_stop(&w->dcp);
	cancel_work_sync(&w->ack_work);
	mutex_lock(&w->dcp.iomfb.lock);
	active = w->dcp.iomfb.active;
	w->dcp.iomfb.active = NULL;
	mutex_unlock(&w->dcp.iomfb.lock);
	if (active && active->release)
		active->release(active);
}

static struct v27_panel_curve_wire *v27_panel_curve_init(struct kunit *test)
{
	struct v27_panel_curve_wire *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct apple_dcp *dcp;
	struct device *dev;

	KUNIT_ASSERT_NOT_NULL(test, w);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dcp = &w->dcp;
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->panel.width_mm = 345;
	dcp->panel.edr_ceiling = 8000;
	dcp->panel.peak_nits = 1600;
	dcp->shmem = kunit_kzalloc(test, 0x10000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	v27_test_queue_init(dcp);
	INIT_WORK(&w->ack_work, v27_panel_curve_ack_work);
	dcp->test_send = v27_panel_curve_send;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_panel_curve_exit, w), 0);
	return w;
}

static void v27_panel_curve_clear_active_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	w->reply_version = 1;
	w->reply_curve_type = 2;

	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
	KUNIT_EXPECT_EQ(test, w->set_masks[0], 7ULL);
	KUNIT_EXPECT_EQ(test, w->set_masks[1], 1ULL);
	KUNIT_EXPECT_EQ(test, w->last_in_len, 4204U);
	KUNIT_EXPECT_EQ(test, w->last_out_len, 4U);
	KUNIT_EXPECT_EQ(test, w->last_block_type, 0x34U);
	KUNIT_EXPECT_EQ(test, w->last_param_count, 4U);
	KUNIT_EXPECT_EQ(test, w->last_data_size, 0x290ULL);
	KUNIT_EXPECT_EQ(test, w->last_curve_version, 1U);
	KUNIT_EXPECT_EQ(test, w->last_curve_type, 0U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->panel_curve_checked));

	/* Cached on subsequent EDR transitions. */
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
}

static void v27_panel_curve_clear_absent_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	/* No saved curve (version 0): read-only query, no A119 writes. */
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_EQ(test, w->last_in_len, 92U);
	KUNIT_EXPECT_EQ(test, w->last_out_len, 4100U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->panel_curve_checked));

	/* Already-cleared curve (version 1, type 0): also read-only. */
	WRITE_ONCE(dcp->panel_curve_checked, false);
	w->reply_version = 1;
	w->reply_curve_type = 0;
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->panel_curve_checked));

	/* A table without the block methods (27.0) sends nothing. */
	WRITE_ONCE(dcp->panel_curve_checked, false);
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 2U);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->panel_curve_checked));
}

/* Retry a failed read on the next EDR entry, never on every flush. */
static void v27_panel_curve_read_error_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct hdr_output_metadata hdr = {
		.hdmi_metadata_type1.eotf = HDMI_EOTF_SMPTE_ST2084,
	};
	struct drm_property_blob blob = { .data = &hdr, .length = sizeof(hdr) };
	struct drm_connector_state state = {
		.colorspace = DRM_MODE_COLORIMETRY_BT2020_RGB,
		.hdr_output_metadata = &blob,
	};
	struct drm_atomic_commit commit = {};

	dcp->connector = kunit_kzalloc(test, sizeof(*dcp->connector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->connector);
	state.crtc = kunit_kzalloc(test, sizeof(*state.crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state.crtc);
	dcp->connector->base.state = &state;
	w->reply_version = 1;
	w->reply_curve_type = 2;
	w->get_status = 1;

	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_ASSERT_TRUE(test, dcp->output_edr);
	w->get_status = 0;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);

	state.colorspace = DRM_MODE_COLORIMETRY_DEFAULT;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_ASSERT_FALSE(test, dcp->output_edr);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);

	state.colorspace = DRM_MODE_COLORIMETRY_BT2020_RGB;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_EXPECT_EQ(test, w->get_calls, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
	KUNIT_EXPECT_EQ(test, w->set_masks[0], 7ULL);
	KUNIT_EXPECT_EQ(test, w->set_masks[1], 1ULL);

	/* A successful check stays cached across later toggles. */
	state.hdr_output_metadata = NULL;
	dcp_edr_sync(dcp, state.crtc, &commit);
	state.hdr_output_metadata = &blob;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_EXPECT_EQ(test, w->get_calls, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);

	/* A new session accepts the first write but refuses the second. */
	WRITE_ONCE(dcp->panel_curve_checked, false);
	w->refuse_call = 4;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_ASSERT_EQ(test, w->set_calls, 4U);
	state.hdr_output_metadata = NULL;
	dcp_edr_sync(dcp, state.crtc, &commit);
	state.hdr_output_metadata = &blob;
	dcp_edr_sync(dcp, state.crtc, &commit);
	KUNIT_EXPECT_EQ(test, w->get_calls, 3U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 4U);
}

/* A refused write is not sent again until the next firmware session. */
static void v27_panel_curve_clear_error_once_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	w->reply_version = 1;
	w->reply_curve_type = 2;
	w->set_status = 1;

	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->panel_curve_checked));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->crashed));
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);

	w->set_status = 0;
	WRITE_ONCE(dcp->panel_curve_checked, false);
	KUNIT_EXPECT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 3U);
}

static void v27_expect_curve(struct kunit *test, const struct v27_panel_curve_wire *w,
			     unsigned int call, u32 stage, u64 mask, u32 type)
{
	KUNIT_EXPECT_EQ(test, w->set_stages[call], stage);
	KUNIT_EXPECT_EQ(test, w->set_masks[call], mask);
	KUNIT_EXPECT_EQ(test, w->set_types[call], type);
}

/* PQ sets the blend and output curves; the next mode set clears both once. */
static void v27_pq_curves_set_clear_test(struct kunit *test)
{
	/* 2.4, 1 / 1.055, 0.055 / 1.055, 1 / 12.92, 0.04045 */
	static const u32 srgb[] = { 0x4019999a, 0x3f72a76e, 0x3d558919, 0x3d9e8391, 0x3d25aee6 };
	static const u32 none[5];
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	/* No PQ mode was set: an SDR mode set sends nothing. */
	KUNIT_EXPECT_EQ(test, dcp_clear_pq_curves(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);

	KUNIT_EXPECT_EQ(test, dcp_set_pq_curves(dcp), 0);
	KUNIT_ASSERT_EQ(test, w->set_calls, 2U);
	v27_expect_curve(test, w, 0, 0xc, 7, 4);
	KUNIT_EXPECT_MEMEQ(test, w->set_params[0], srgb, sizeof(srgb));
	v27_expect_curve(test, w, 1, 0xf, 7, 6);
	KUNIT_EXPECT_MEMEQ(test, w->set_params[1], none, sizeof(none));
	KUNIT_EXPECT_EQ(test, w->last_block_type, 0x34U);
	KUNIT_EXPECT_EQ(test, w->last_param_count, 4U);
	KUNIT_EXPECT_EQ(test, w->last_data_size, 0x290ULL);
	KUNIT_EXPECT_EQ(test, w->last_curve_version, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->pq_curves);

	KUNIT_EXPECT_EQ(test, dcp_clear_pq_curves(dcp), 0);
	KUNIT_ASSERT_EQ(test, w->set_calls, 6U);
	v27_expect_curve(test, w, 2, 0xf, 7, 0);
	v27_expect_curve(test, w, 3, 0xf, 1, 0);
	v27_expect_curve(test, w, 4, 0xc, 7, 0);
	v27_expect_curve(test, w, 5, 0xc, 1, 0);
	KUNIT_EXPECT_FALSE(test, dcp->pq_curves);

	KUNIT_EXPECT_EQ(test, dcp_clear_pq_curves(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 6U);
}

/* A lone blend curve garbles the picture: a refused output curve removes it. */
static void v27_pq_curves_refused_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	w->refuse_call = 2;
	KUNIT_EXPECT_EQ(test, dcp_set_pq_curves(dcp), 0);
	KUNIT_ASSERT_EQ(test, w->set_calls, 6U);
	v27_expect_curve(test, w, 5, 0xc, 1, 0);
	KUNIT_EXPECT_FALSE(test, dcp->pq_curves);
}

/* Curves that may be left behind fail the mode set and are cleared later. */
static void v27_pq_curves_clear_error_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	w->set_status = 1;
	KUNIT_EXPECT_EQ(test, dcp_set_pq_curves(dcp), -EREMOTEIO);
	KUNIT_EXPECT_TRUE(test, dcp->pq_curves);
	KUNIT_EXPECT_EQ(test, dcp_clear_pq_curves(dcp), -EREMOTEIO);

	w->set_status = 0;
	KUNIT_EXPECT_EQ(test, dcp_clear_pq_curves(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->pq_curves);
}

/* Without the block methods or a queue the firmware's own mode stays. */
static void v27_pq_curves_unsupported_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_H17G;
	KUNIT_EXPECT_EQ(test, dcp_set_pq_curves(dcp), 0);
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->v27_methods = iomfb_v27_methods("27.3.0");
	KUNIT_EXPECT_EQ(test, dcp_set_pq_curves(dcp), 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->pq_curves);
}

static void v27_external_backlight_update_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;

	/* An external v27 DCP is not gated on the panel takeover policy. */
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), 0);

	/* An internal v27 panel without takeover still returns -ENODATA. */
	dcp->panel.width_mm = 300;
	KUNIT_EXPECT_EQ(test, dcp_backlight_update(dcp), -ENODATA);
}

static void v27_edr_test_noop_tick(struct work_struct *work)
{
}

static struct apple_dcp *v27_edr_test_dcp(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->panel.width_mm = 345;
	dcp->panel.height_mm = 223;
	dcp->panel.peak_nits = 1600;
	dcp->panel.edr_ceiling = 16000;
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, v27_edr_test_noop_tick);
	return dcp;
}

static void v27_surface_fixture(struct apple_dcp *dcp, struct dcp_swap_submit_req_h17p *src)
{
	dcp->main_display = true;
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->output_edr = true;
	dcp->edr_sent = true;
	memset(src->surf_null, 1, sizeof(src->surf_null));
	src->surf_null[0] = 0;
	src->swap.swap_enabled = BIT(0);
	src->surf[0].base.format = DCP_FORMAT_L10R;
	src->surf[0].base.xfer_func = DCP_XFER_FUNC_PQ;
	src->surf[0].base.colorspace = DCP_COLORSPACE_BT2020;
}

static void v27_trc_done(struct apple_dcp *dcp, int ret, u32 swap_id)
{
	struct v27_panel_curve_wire *w = container_of(dcp, struct v27_panel_curve_wire, dcp);

	if (swap_id != w->reservation || (ret && swap_id))
		w->bad_request = true;
	w->handed_off = swap_id;
	w->result = ret;
	w->finished++;
	if (w->lose_backlight)
		dcp->brightness.maximum = 0;
	if (w->submit_wire && !ret)
		dcp_panel_trc_ready(dcp, 0, swap_id);
	else
		w->reservation = 0;
}

static void v27_trc_start(struct apple_dcp *dcp, struct iomfb_transaction *tx)
{
	dcp_panel_trc_chain(dcp, v27_trc_done);
}

static void v27_trc_release(struct iomfb_transaction *tx)
{
	struct v27_panel_curve_wire *w = container_of(tx, struct v27_panel_curve_wire, tx);

	complete(&w->released);
}

static struct v27_panel_curve_wire *v27_trc_init(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_surface_fixture(dcp, &dcp->swap.h17p);
	dcp->mode_state.valid = true;
	dcp->brightness.maximum = 600;
	dcp->connector = kunit_kzalloc(test, sizeof(*dcp->connector), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->connector);
	dcp->connector->connected = true;
	KUNIT_ASSERT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	w->inspecting = true;
	KUNIT_ASSERT_EQ(test, dcp_panel_trc_init(dcp, true), 0);
	w->inspecting = false;
	KUNIT_ASSERT_EQ(test, w->contrast_reads, 1U);
	KUNIT_ASSERT_EQ(test, w->peer_reads, 12U);
	KUNIT_ASSERT_EQ(test, w->peer_matrix_reads, 2U);
	KUNIT_ASSERT_EQ(test, w->matrix_reads, 2U);
	KUNIT_ASSERT_EQ(test, w->get_calls, 1U);
	KUNIT_ASSERT_EQ(test, w->set_calls + w->matrix_writes + w->starts, 0U);
	KUNIT_ASSERT_FALSE(test, w->bad_request);
	w->peers = 0;
	w->peer_reads = 0;
	w->peer_matrix_reads = 0;
	w->contrast_reads = 0;
	w->matrix_reads = 0;
	w->get_calls = 0;
	KUNIT_ASSERT_NOT_NULL(test, dcp->panel_trc);
	KUNIT_ASSERT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	init_completion(&w->released);
	w->tx.start = v27_trc_start;
	w->tx.release = v27_trc_release;
	return w;
}

static void v27_trc_tagged(struct kunit *test, struct v27_panel_curve_wire *w,
			   bool pq, u32 space, int expected)
{
	struct dcp_surface *p = &w->dcp.swap.h17p.surf[0].base;
	unsigned int before = w->finished;

	p->xfer_func = pq ? DCP_XFER_FUNC_PQ : DCP_XFER_FUNC_SRGB;
	p->colorspace = space;
	reinit_completion(&w->released);
	KUNIT_ASSERT_EQ(test, iomfb_queue(&w->dcp, &w->tx), 0);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&w->released, HZ), 0UL);
	KUNIT_EXPECT_EQ(test, w->finished, before + 1);
	KUNIT_EXPECT_EQ(test, w->result, expected);
	KUNIT_EXPECT_FALSE(test, w->bad_request);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(w->dcp.crashed));
}

static void v27_trc_present(struct kunit *test, struct v27_panel_curve_wire *w,
			    bool pq, int expected)
{
	v27_trc_tagged(test, w, pq, pq ? DCP_COLORSPACE_BT2020 : DCP_COLORSPACE_BT709, expected);
}

static void v27_trc_complete(struct v27_panel_curve_wire *w, u32 sent, u32 completed, bool shown)
{
	struct apple_dcp *dcp = &w->dcp;

	mutex_lock(&dcp->iomfb.lock);
	dcp->swap.h17p.swap.swap_id = sent;
	iomfb_present_sent_h17p(dcp, &dcp->swap.h17p, NULL);
	iomfb_present_complete_h17p(dcp, completed, shown);
	mutex_unlock(&dcp->iomfb.lock);
}

static void v27_trc_round_trip_test(struct kunit *test)
{
	static const u32 srgb[] = { 0x4019999a, 0x3f72a76e, 0x3d558919, 0x3d9e8391, 0x3d25aee6 };
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;

	KUNIT_ASSERT_EQ(test, dcp_panel_clear_layer0_curve(dcp), 0);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->get_calls, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	dcp->edr_hm = 4000;
	dcp->edr_sdr = 80 * DCP_BL_NIT;
	for (int i = 0; i < 2; i++) {
		req->surf[0].base.format = i ? DCP_FORMAT_L10R : DCP_FORMAT_AhGR;
		v27_trc_present(test, w, true, 0);
		iomfb_serialize_present_v27(wire, req);
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_num, 4000U);
		v27_trc_present(test, w, true, 0);
		v27_trc_complete(w, i + 1, i + 1, true);
		req->surf_null[0] = true;
		v27_trc_present(test, w, false, 0);
		req->surf_null[0] = false;
		KUNIT_EXPECT_EQ(test, w->set_calls, 2U * i + 1);
		v27_trc_present(test, w, false, 0);
		v27_trc_present(test, w, false, 0);
		v27_expect_curve(test, w, 2 * i, 0, 7, 7);
		v27_expect_curve(test, w, 2 * i + 1, 0, 7, 4);
		KUNIT_EXPECT_MEMEQ(test, w->set_params[2 * i + 1], srgb, sizeof(srgb));
	}
	KUNIT_EXPECT_EQ(test, w->get_calls, 8U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 4U);
}

static void v27_trc_probe_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_surface_fixture(dcp, &dcp->swap.h17p);
	w->inspecting = true;
	w->occupied_peer = 1;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	w->occupied_peer = 0;
	w->failed_peer = 14;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EREMOTEIO);
	w->failed_peer = 0;
	w->active_contrast = true;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->active_contrast = false;
	w->manual_contrast = true;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->manual_contrast = false;
	w->no_contrast = true;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->no_contrast = false;
	w->strength = dcp_binary64_ratio(1, 1);
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->strength = 0;
	w->matrix[1][0] = 1;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->matrix[1][0] = 0;
	w->slot[0] = 1;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -EBUSY);
	w->slot[0] = 0;
	w->reset_on_read = w->get_calls + 1;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), -ESTALE);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	KUNIT_EXPECT_EQ(test, w->set_calls + w->matrix_writes + w->starts, 0U);
	KUNIT_EXPECT_FALSE(test, w->bad_request);
}

static void v27_trc_probe_timeout_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_surface_fixture(dcp, &dcp->swap.h17p);
	w->inspecting = true;
	w->hold_reply = true;
	KUNIT_ASSERT_EQ(test, dcp_panel_trc_init(dcp, true), -ETIMEDOUT);
	KUNIT_ASSERT_NE(test, READ_ONCE(w->pending_ack), 0ULL);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
	w->hold_reply = false;
	schedule_work(&w->ack_work);
	flush_work(&w->ack_work);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	KUNIT_EXPECT_EQ(test, w->peer_reads, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls + w->matrix_writes + w->starts, 0U);
	KUNIT_EXPECT_FALSE(test, w->bad_request);
}

static void v27_trc_contrast_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->active_contrast = true;
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->set_calls + w->matrix_writes + w->starts, 0U);
	w->active_contrast = false;
	/* No polling on consecutive frames. A new PQ interval is eligible. */
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->contrast_reads, 1U);
	v27_trc_present(test, w, false, 0);
	v27_trc_present(test, w, true, 0);
	v27_trc_complete(w, 1, 1, true);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->contrast_reads, 2U);
	w->active_contrast = true;
	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, 2, 2, true);
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->contrast_reads, 3U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
}

static void v27_trc_busy_notify_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct apple_connector *con = dcp->connector;

	dcp->fixed_connector = con;
	INIT_WORK(&con->hotplug_wq, v27_edr_test_noop_tick);
	w->active_contrast = true;
	v27_trc_present(test, w, true, -EBUSY);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_TRUE(test, dcp->panel_input_blocked);
	KUNIT_EXPECT_NE(test, atomic_xchg(&con->hotplug_reasons, 0), 0);

	/* A modeset can recheck ownership, but must not trigger another modeset. */
	dcp_panel_input_modeset(dcp);
	v27_trc_present(test, w, true, -EBUSY);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_EQ(test, atomic_read(&con->hotplug_reasons), 0);
	KUNIT_EXPECT_EQ(test, w->contrast_reads, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls + w->matrix_writes + w->starts, 0U);

	/* Only a displayed primary ends this incident. */
	w->active_contrast = false;
	dcp_panel_input_modeset(dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_TRUE(test, dcp->panel_input_blocked);
	v27_trc_complete(w, 1, 1, true);
	KUNIT_EXPECT_FALSE(test, dcp->panel_input_blocked);
	dcp_panel_curve_reset(dcp);
	w->occupied_peer = 1;
	v27_trc_present(test, w, true, -EBUSY);
	flush_work(&con->hotplug_wq);
	KUNIT_EXPECT_NE(test, atomic_read(&con->hotplug_reasons), 0);
}

static void v27_trc_peer_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->peer_reads, 0U);
	w->occupied_peer = 11;
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->peer_reads, 11U);
	dcp_panel_curve_reset(&w->dcp);
	w->occupied_peer = 14;
	v27_trc_present(test, w, true, -EBUSY);
	dcp_panel_curve_reset(&w->dcp);
	w->occupied_peer = 0;
	w->failed_peer = 1;
	v27_trc_present(test, w, true, -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, w->peer_reads, 24U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	w->failed_peer = 0;
	w->peers = 0;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->peers, GENMASK(11, 1) | BIT(14));
	KUNIT_EXPECT_EQ(test, w->peer_reads, 36U);
	v27_trc_complete(w, 1, 1, true);
	dcp_panel_curve_reset(&w->dcp);
	w->occupied_peer = 1;
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->peer_reads, 37U);
	v27_trc_present(test, w, false, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->peer_reads, 38U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 2U);
}

static void v27_trc_peer_matrix_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	unsigned int slot;

	/* A colour transform in either later slot survives an input rewrite. */
	for (slot = 2; slot <= 3; slot++) {
		u8 *m = w->matrix[slot];

		put_unaligned_le32(1, m);
		put_unaligned_le32(0x3f800000, m + 16);
		put_unaligned_le32(0x3f000000, m + 32);
		put_unaligned_le32(0x3f800000, m + 48);
		dcp_panel_curve_reset(&w->dcp);
		v27_trc_present(test, w, true, -EBUSY);
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(m + 32), 0x3f000000U);
		put_unaligned_le32(0x3f800000, m + 32);
	}
	w->failed_peer_matrix = 3;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, w->starts, 0U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
}

static void v27_trc_peer_identity_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	u8 *m = w->matrix[3];

	put_unaligned_le32(1, m);
	for (unsigned int i = 1; i <= 3; i++)
		put_unaligned_le32(0x3f800000, m + 16 * i);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->peer_matrix_reads, 0U);
	v27_trc_present(test, w, true, 0);
	v27_trc_complete(w, 1, 1, true);
	v27_trc_present(test, w, true, 0);
	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, 2, 2, true);
	KUNIT_EXPECT_EQ(test, w->peer_matrix_reads, 2U);

	/* An offset or a new record version invalidates a cached identity. */
	m[60] = 1;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, false, -EBUSY);
	m[60] = 0;
	m[0] = 2;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->peer_matrix_reads, 6U);
	KUNIT_EXPECT_EQ(test, w->starts, 2U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 3U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
}

static void v27_trc_gain_test(struct kunit *test)
{
	static const u32 white[] = { 100, 124, 400, 600 };
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;
	struct dcp_swap_v27 *s = &wire->swap;

	dcp->panel.edr_ceiling = 16000;
	dcp->panel.peak_nits = 1600;
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, v27_edr_test_noop_tick);
	for (int i = 0; i < ARRAY_SIZE(white) * 2; i++) {
		u32 nits = white[i / 2];
		u32 hm = 1600000U / nits;

		req->surf[0].base.format = i & 1 ? DCP_FORMAT_L10R : DCP_FORMAT_AhGR;
		v27_trc_present(test, w, true, 0);
		dcp->edr_hm = hm;
		dcp->edr_sdr = nits * DCP_BL_NIT;
		iomfb_serialize_present_v27(wire, req);
		dcp_edr_prepare_v27(dcp, s, true, dcp->edr_sdr);
		cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_EXPECT_EQ(test, s->edr_scale, dcp_binary64_ratio(1, 1));
		KUNIT_EXPECT_EQ(test, s->edr_headroom, dcp_binary64_ratio(hm, 1000));
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_num, hm);
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_denom, 1000U);
		/* No power-law scaling of the encoded PQ samples. */
		KUNIT_EXPECT_PTR_EQ(test, memchr_inv((u8 *)s + 0x544, 0, 9 * SWAP_SURFACES), NULL);
		v27_trc_complete(w, i + 1, i + 1, true);
	}
	KUNIT_EXPECT_EQ(test, w->peer_reads, 12U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 7U);
}

static void v27_trc_inherited_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	put_unaligned_le32(1, w->slot);
	put_unaligned_le32(7, w->slot + 8);
	v27_trc_present(test, w, true, -EBUSY);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	dcp_panel_curve_reset(&w->dcp);
	memset(w->slot, 0, sizeof(w->slot));
	v27_trc_present(test, w, true, 0);
	w->slot[0x10] = 1;
	v27_trc_present(test, w, false, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
	/* Even an exact match after a firmware restart is foreign. */
	w->slot[0x10] = 0;
	dcp_panel_curve_restart(&w->dcp);
	v27_trc_present(test, w, false, 0);
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
}

static void v27_trc_reset_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->reset_on_read = 1;
	v27_trc_present(test, w, true, -ESTALE);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	v27_trc_present(test, w, true, 0);
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
	KUNIT_EXPECT_EQ(test, w->get_calls, 4U);
	memset(w->slot, 0, sizeof(w->slot));
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
	dcp_panel_curve_reset(&w->dcp);
	memset(w->slot, 0, sizeof(w->slot));
	v27_trc_present(test, w, false, 0);
	/* The matrix slots survived. Re-establish the missing SDR curve. */
	KUNIT_EXPECT_EQ(test, w->set_calls, 3U);
	v27_expect_curve(test, w, 2, 0, 7, 4);
}

static void v27_trc_uncertain_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->refuse_call = 1;
	v27_trc_present(test, w, true, -EREMOTEIO);
	v27_trc_present(test, w, false, 0);
	v27_expect_curve(test, w, 1, 0, 7, 4);
	w->corrupt_read = w->get_calls + 2;
	v27_trc_present(test, w, true, -EIO);
	v27_trc_present(test, w, false, 0);
	v27_expect_curve(test, w, 3, 0, 7, 4);
	v27_trc_present(test, w, true, 0);
	w->refuse_call = w->set_calls + 1;
	v27_trc_present(test, w, false, -EREMOTEIO);
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->set_calls, 7U);
	v27_expect_curve(test, w, 6, 0, 7, 4);
	KUNIT_EXPECT_EQ(test, w->cancels, 3U);
}

static void v27_trc_matrix_pair_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	u8 dest[64];

	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_reads, 0U);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_reads, 4U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 2U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3f230fafU);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[1] + 16), 0x401f9574U);
	memcpy(dest, w->matrix[1], sizeof(dest));
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_reads, 4U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 3U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ed324e3U);
	v27_trc_tagged(test, w, false, DCP_COLORSPACE_P3_D65, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 4U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ef91fd4U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
	KUNIT_EXPECT_MEMEQ(test, dest, w->matrix[1], sizeof(dest));
	v27_trc_tagged(test, w, false, DCP_COLORSPACE_UNSPECIFIED, -EOPNOTSUPP);
	v27_trc_tagged(test, w, true, DCP_COLORSPACE_P3_D65, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 4U);
}

static void v27_trc_matrix_foreign_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->matrix[1][0] = 1;
	v27_trc_present(test, w, true, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	w->matrix[1][0] = 0;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	w->matrix[1][32] ^= 1;
	v27_trc_present(test, w, false, -EBUSY);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 2U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 1U);
}

static void v27_trc_matrix_recovery_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->refuse_matrix = 2;
	v27_trc_present(test, w, true, -EREMOTEIO);
	w->dcp.swap.h17p.surf_null[0] = true;
	v27_trc_present(test, w, false, -EAGAIN);
	w->dcp.swap.h17p.surf_null[0] = false;
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 2U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 4U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ed324e3U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[1] + 16), 0x401f9574U);
	v27_expect_curve(test, w, 0, 0, 7, 4);
	w->corrupt_matrix = w->matrix_reads + 3;
	v27_trc_present(test, w, true, -EIO);
	/* Both writes precede verification. Neither may release the frame. */
	v27_expect_curve(test, w, 1, 0, 7, 7);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0U);
	v27_trc_present(test, w, false, 0);
	v27_expect_curve(test, w, 2, 0, 7, 4);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 7U);
	w->reset_matrix = w->matrix_reads + 3;
	v27_trc_present(test, w, true, -ESTALE);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0U);
	KUNIT_EXPECT_EQ(test, w->cancels, 3U);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 10U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 5U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 7U);
}

static void v27_trc_partial_swap_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct dcp_swap_submit_req_h17p *req = &w->dcp.swap.h17p;

	v27_trc_present(test, w, true, 0);
	req->swap.swap_enabled = BIT(1);
	v27_trc_present(test, w, true, -EAGAIN);
	req->swap.swap_enabled = BIT(0);
	v27_trc_complete(w, 5, 4, true);
	req->surf_null[0] = true;
	v27_trc_present(test, w, true, -EAGAIN);
	req->surf_null[0] = false;
	v27_trc_complete(w, 5, 5, false);
	req->surf_null[0] = true;
	v27_trc_present(test, w, true, -EAGAIN);
	req->surf_null[0] = false;
	v27_trc_present(test, w, true, 0);
	v27_trc_complete(w, 6, 6, true);
	req->surf_null[0] = true;
	v27_trc_present(test, w, true, 0);
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, -EAGAIN);
	/* The dropped transition must be resent on the next full frame. */
	KUNIT_EXPECT_EQ(test, w->starts, 2U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 4U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 2U);
}

static void v27_trc_reservation_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->refuse_start = true;
	v27_trc_present(test, w, true, -EREMOTEIO);
	w->refuse_start = false;
	w->zero_id = true;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_EQ(test, w->cancels, 0U);
	w->zero_id = false;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->starts, 3U);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0x80000003U);
	KUNIT_EXPECT_EQ(test, w->last_write, w->handed_off);
	KUNIT_EXPECT_EQ(test, w->first_verify, 3U);
	v27_trc_complete(w, w->handed_off, w->handed_off, true);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->starts, 3U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0x80000004U);
	KUNIT_EXPECT_EQ(test, w->last_write, w->handed_off);
	KUNIT_EXPECT_EQ(test, w->first_verify, 2U);
	v27_expect_curve(test, w, 1, 0, 7, 4);
}

static void v27_trc_restore_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	u8 pq[64];

	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, 1, 1, true);
	w->refuse_matrix = 2;
	v27_trc_present(test, w, true, -EREMOTEIO);
	/* A failed transition repairs the last shown space without a new frame. */
	KUNIT_EXPECT_EQ(test, w->starts, 1U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000001U);
	KUNIT_EXPECT_EQ(test, w->last_write, w->cancelled);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ed324e3U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[1] + 16), 0x401f9574U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 4U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0x80000002U);
	KUNIT_EXPECT_EQ(test, w->first_verify, 3U);
	v27_trc_complete(w, w->handed_off, w->handed_off, true);
	v27_trc_present(test, w, true, 0);
	v27_trc_complete(w, w->handed_off, w->handed_off, true);
	memcpy(pq, w->matrix[0], sizeof(pq));
	w->corrupt_read = w->get_calls + 2;
	v27_trc_present(test, w, false, -EIO);
	KUNIT_EXPECT_EQ(test, w->handed_off, 0U);
	KUNIT_EXPECT_EQ(test, w->cancels, 2U);
	KUNIT_EXPECT_EQ(test, w->cancelled, w->last_write);
	KUNIT_EXPECT_MEMEQ(test, pq, w->matrix[0], sizeof(pq));
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 7U);
}

static void v27_trc_cancel_failed_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->refuse_matrix = 1;
	w->refuse_cancel = true;
	v27_trc_present(test, w, true, -EREMOTEIO);
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, false, -EIO);
	v27_trc_present(test, w, true, -EIO);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
	KUNIT_EXPECT_EQ(test, w->starts, 1U);
	KUNIT_EXPECT_EQ(test, w->cancelled, w->last_write);
	dcp_panel_curve_restart(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->starts, 2U);
}

static void v27_trc_wire_reject_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;

	/* Exercise the real submit and rejection handlers with no DRM event. */
	w->tx.brightness_only = true;
	w->submit_wire = true;
	for (int i = 0; i < 4; i++) {
		u32 format = i & 1 ? DCP_FORMAT_L10R : DCP_FORMAT_AhGR;
		bool pq = i < 2;

		dcp->swap.h17p.surf[0].base.format = format;
		v27_trc_present(test, w, pq, 0);
		KUNIT_EXPECT_EQ(test, w->starts, i + 1U);
		KUNIT_EXPECT_EQ(test, w->first_verify, 3U);
		KUNIT_EXPECT_EQ(test, w->submitted, w->handed_off);
		KUNIT_EXPECT_EQ(test, w->submitted, w->last_write);
		KUNIT_EXPECT_EQ(test, w->submitted_format, format);
		KUNIT_EXPECT_EQ(test, w->submitted_xfer,
				pq ? DCP_XFER_FUNC_PQ : DCP_XFER_FUNC_SRGB);
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), pq ? 7U : 4U);
		KUNIT_EXPECT_FALSE(test, dcp->present_state_h17p.pending);
		KUNIT_EXPECT_EQ(test, w->cancels, 0U);
	}
}

static void v27_trc_wire_accept_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;

	/* Same transport as the rejection test, plus an asynchronous completion. */
	w->tx.brightness_only = true;
	w->submit_wire = true;
	w->accept_wire = true;
	for (int i = 0; i < 4; i++) {
		u32 format = i & 2 ? DCP_FORMAT_L10R : DCP_FORMAT_AhGR;
		bool pq = !(i & 1);

		dcp->swap.h17p.surf[0].base.format = format;
		v27_trc_present(test, w, pq, 0);
		KUNIT_EXPECT_EQ(test, w->submitted_format, format);
		KUNIT_EXPECT_EQ(test, w->submitted_xfer,
				pq ? DCP_XFER_FUNC_PQ : DCP_XFER_FUNC_SRGB);
		KUNIT_EXPECT_EQ(test, w->submitted, w->last_write);
		KUNIT_EXPECT_EQ(test, w->submitted, w->handed_off);
		KUNIT_EXPECT_EQ(test, w->completed, 0x80000001U + i);
		KUNIT_EXPECT_EQ(test, w->first_verify, i ? 2U : 3U);
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), pq ? 7U : 4U);
		KUNIT_EXPECT_FALSE(test, dcp->present_state_h17p.pending);
	}
	w->drop = true;
	v27_trc_present(test, w, true, 0);
	/* Rollback has its own ID. The submitted ID can no longer be cancelled. */
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000005U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000006U);
	KUNIT_EXPECT_EQ(test, w->last_write, w->cancelled);
	KUNIT_EXPECT_EQ(test, w->first_verify, 2U);
	w->drop = false;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->first_verify, 3U);
	KUNIT_EXPECT_EQ(test, w->completed, w->last_write);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->writes, 0U);
	KUNIT_EXPECT_EQ(test, w->completed, 0x80000008U);
	KUNIT_EXPECT_EQ(test, w->starts, 8U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
}

static void v27_trc_local_abort_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->tx.brightness_only = true;
	w->submit_wire = true;
	w->dcp.brightness.maximum = 0;
	v27_trc_present(test, w, true, -EAGAIN);
	KUNIT_EXPECT_EQ(test, w->starts, 0U);
	v27_trc_present(test, w, true, -EAGAIN);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
	/* Readiness alone must let the next complete primary proceed. */
	w->dcp.brightness.maximum = 600;
	w->lose_backlight = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000001U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
	KUNIT_EXPECT_FALSE(test, w->dcp.present_state_h17p.pending);
	w->lose_backlight = false;
	w->dcp.brightness.maximum = 600;
	dcp_panel_curve_reset(&w->dcp);
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000002U);
	KUNIT_EXPECT_EQ(test, w->first_verify, 3U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
}

static void v27_trc_dropped_handoff_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	u8 matrix[2][64], curve[sizeof(w->slot)];

	w->tx.brightness_only = true;
	w->submit_wire = true;
	for (int i = 0; i < 2; i++) {
		bool pq = !i;

		w->accept_wire = true;
		w->drop = false;
		v27_trc_present(test, w, pq, 0);
		memcpy(matrix, w->matrix, sizeof(matrix));
		memcpy(curve, w->slot, sizeof(curve));

		/* Rejection and accepted-but-dropped both leave the old pixels. */
		w->accept_wire = i;
		w->drop = i;
		v27_trc_present(test, w, !pq, 0);
		KUNIT_EXPECT_MEMEQ(test, w->matrix, matrix, sizeof(matrix));
		KUNIT_EXPECT_MEMEQ(test, w->slot, curve, sizeof(curve));
		KUNIT_EXPECT_EQ(test, w->reservation, 0U);
		KUNIT_EXPECT_FALSE(test, w->dcp.present_state_h17p.pending);
	}
}

static void v27_trc_first_timeout_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->fail_first = true;
	v27_trc_present(test, w, true, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	/* The untouched SDR path needs no reads or writes. */
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->matrix_reads, 2U);
	KUNIT_EXPECT_EQ(test, w->get_calls, 1U);
}

static void v27_trc_block_timeout_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, 1, 1, true);
	/* Matrix zero reached the controller. Matrix one never left the host. */
	w->fail_second = true;
	v27_trc_present(test, w, true, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000001U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ed324e3U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 4U);
	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, w->handed_off, w->handed_off, true);
	/* All writes landed, but the first verification could not be posted. */
	w->fail_verify = true;
	v27_trc_present(test, w, true, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000003U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->matrix[0] + 16), 0x3ed324e3U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 4U);
	KUNIT_EXPECT_EQ(test, w->dcp.ch_cmd.depth, 0);
}

static void v27_trc_submit_timeout_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->tx.brightness_only = true;
	v27_trc_present(test, w, false, 0);
	v27_trc_complete(w, 1, 1, true);
	w->submit_wire = true;
	w->fail_submit = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_ASSERT_EQ(test, w->dcp.ch_cmd.depth, 0);
	KUNIT_EXPECT_FALSE(test, w->dcp.present_state_h17p.pending);
	KUNIT_EXPECT_EQ(test, w->submitted, 0U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000001U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(w->slot + 8), 4U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000002U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
}

static void v27_trc_plain_timeout_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->tx.brightness_only = true;
	w->submit_wire = true;
	w->fail_start = true;
	v27_trc_present(test, w, false, 0);
	KUNIT_ASSERT_EQ(test, w->dcp.ch_cmd.depth, 0);
	KUNIT_EXPECT_EQ(test, w->cancels, 0U);
	w->fail_submit = true;
	v27_trc_present(test, w, false, 0);
	KUNIT_ASSERT_EQ(test, w->dcp.ch_cmd.depth, 0);
	KUNIT_EXPECT_FALSE(test, w->dcp.present_state_h17p.pending);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000001U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
	KUNIT_EXPECT_EQ(test, w->set_calls, 0U);
	KUNIT_EXPECT_EQ(test, w->matrix_writes, 0U);
}

static void v27_trc_late_start_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);

	w->tx.brightness_only = true;
	w->submit_wire = true;
	w->accept_wire = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_ASSERT_EQ(test, w->completed, 0x80000001U);
	/* A cache hit still needs a valid link when SwapStart returns. */
	w->reset_on_start = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000001U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000002U);
	w->reset_on_start = false;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->completed, 0x80000003U);
	w->disconnect_on_start = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000003U);
	KUNIT_EXPECT_EQ(test, w->cancelled, 0x80000004U);
	w->disconnect_on_start = false;
	w->dcp.connector->connected = true;
	w->restart_on_start = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_EQ(test, w->submitted, 0x80000003U);
	/* A different session can reuse that ID. Do not cancel it there. */
	KUNIT_EXPECT_EQ(test, w->cancels, 2U);
}

static void v27_trc_clear_primary_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct dcp_swap_submit_req_h17p *req = &w->dcp.swap.h17p;

	v27_trc_present(test, w, true, 0);
	v27_trc_complete(w, 1, 1, true);
	req->surf_null[0] = 1;
	req->swap.swap_enabled = BIT(0);
	v27_trc_complete(w, 2, 2, true);
	req->surf_null[0] = 0;
	/* No primary remains to restore if the next colour change fails. */
	w->fail_second = true;
	v27_trc_present(test, w, false, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, w->writes, 1U);
	KUNIT_EXPECT_EQ(test, w->cancels, 1U);
}

static void v27_trc_lit_panel(struct v27_panel_curve_wire *w)
{
	struct apple_dcp *dcp = &w->dcp;

	w->tx.brightness_only = true;
	w->submit_wire = true;
	w->accept_wire = true;
	dcp->backlight.state.ready = true;
	dcp->backlight.state.actual_q16 = 200 * DCP_BL_NIT;
	dcp->backlight.state.level_q16 = 200 * DCP_BL_NIT;
	dcp->backlight.state.target = 200;
	dcp->edr_sdr = 200 * DCP_BL_NIT;
	dcp->edr_sent = true;
}

/* Leaving PQ changes the transfer immediately, but the gain falls over many swaps. */
static void v27_trc_sdr_fade_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;
	struct dcp_surface *p = &wire->surf[0].base;
	struct dcp_swap_v27 *s = &wire->swap;

	v27_trc_lit_panel(w);
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, v27_edr_test_noop_tick);
	for (int i = 0; i < 2; i++) {
		u32 space = i ? DCP_COLORSPACE_P3_D65 : DCP_COLORSPACE_BT709;
		u32 start = dcp->panel.edr_ceiling;
		u32 next;

		dcp->swap.h17p.surf[0].base.format = i ? DCP_FORMAT_L10R : DCP_FORMAT_AhGR;
		dcp->edr_hm = start;
		dcp->output_edr = true;
		v27_trc_present(test, w, true, 0);
		KUNIT_ASSERT_EQ(test, p->unk_num, start);

		dcp->output_edr = false;
		w->drop = true;
		v27_trc_tagged(test, w, false, space, 0);
		KUNIT_EXPECT_EQ(test, dcp->edr_hm, start);
		w->drop = false;
		v27_trc_tagged(test, w, false, space, 0);
		cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
		next = dcp->edr_hm;
		KUNIT_EXPECT_GT(test, next, DCP_EDR_UNITY);
		KUNIT_EXPECT_LT(test, next, start);
		KUNIT_EXPECT_EQ(test, p->xfer_func, DCP_XFER_FUNC_SRGB);
		KUNIT_EXPECT_EQ(test, p->unk_num, next);
		KUNIT_EXPECT_EQ(test, p->unk_denom, DCP_EDR_UNITY);
		KUNIT_EXPECT_EQ(test, s->edr_scale, dcp_binary64_ratio(1, 1));
		KUNIT_EXPECT_EQ(test, s->edr_headroom, dcp_binary64_ratio(next, DCP_EDR_UNITY));
		KUNIT_EXPECT_EQ(test, dcp->swap.h17p.surf[0].base.unk_num, 0U);
	}
}

static void v27_trc_retained_sdr_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct iomfb_scanout_h17p *shown;
	struct dcp_surface *p;

	shown = kunit_kzalloc(test, sizeof(*shown), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown);
	shown->fb[0] = kunit_kzalloc(test, sizeof(*shown->fb[0]), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown->fb[0]);
	p = &shown->request.surf[0].base;
	p->format = DCP_FORMAT_AhGR;
	p->xfer_func = DCP_XFER_FUNC_SRGB;
	p->colorspace = DCP_COLORSPACE_BT709;
	dcp->output_edr = false;
	dcp->edr_hm = 2000;
	guard(mutex)(&dcp->iomfb.lock);
	dcp->iomfb.scanout = shown;
	KUNIT_EXPECT_TRUE(test, iomfb_v27_retains_gain(dcp, BIT(1)));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_retains_gain(dcp, BIT(0)));
	dcp->edr_hm = 0;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_retains_gain(dcp, BIT(1)));
	dcp->iomfb.scanout = NULL;
}

static void v27_trc_replay_space_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_trc_lit_panel(w);
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, v27_edr_test_noop_tick);
	for (int i = 0; i < 2; i++) {
		bool pq = i;
		u32 gain = pq ? dcp->panel.edr_ceiling : 0;

		dcp->output_edr = pq;
		dcp->edr_hm = gain;
		dcp->edr_sent = pq;
		v27_trc_present(test, w, pq, 0);

		/* The connector changed, but the new primary was rejected. */
		dcp->output_edr = !pq;
		w->accept_wire = false;
		v27_trc_present(test, w, !pq, 0);
		w->accept_wire = true;
		v27_trc_present(test, w, pq, 0);
		cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
		KUNIT_EXPECT_EQ(test, dcp->edr_hm, gain);
		KUNIT_EXPECT_EQ(test, dcp->edr_sent, pq);
		KUNIT_EXPECT_EQ(test, dcp->output_edr, !pq);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_ramping));
	}
}

static void v27_trc_retained_pq_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct iomfb_scanout_h17p *shown;

	v27_trc_lit_panel(w);
	INIT_DELAYED_WORK(&dcp->iomfb.edr_tick, v27_edr_test_noop_tick);
	/* The first lit PQ frame carries unity. Reject the switch back to SDR. */
	dcp->edr_restart = true;
	v27_trc_present(test, w, true, 0);
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
	KUNIT_ASSERT_EQ(test, dcp->edr_hm, DCP_EDR_UNITY);
	shown = kunit_kzalloc(test, sizeof(*shown), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown);
	shown->fb[0] = kunit_kzalloc(test, sizeof(*shown->fb[0]), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown->fb[0]);
	shown->request = *req;
	dcp->iomfb.scanout = shown;
	dcp->output_edr = false;
	w->accept_wire = false;
	v27_trc_present(test, w, false, 0);

	/* A cursor cannot refresh the retained primary's reciprocal scale. */
	dcp->edr_step = 0;
	req->swap.swap_enabled = BIT(1);
	req->surf_null[0] = 1;
	req->surf_null[1] = 0;
	req->surf[1].base.format = DCP_FORMAT_BGRA;
	w->accept_wire = true;
	w->cursor_only = true;
	v27_trc_present(test, w, false, 0);
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
	KUNIT_EXPECT_EQ(test, w->completed, w->submitted);
	KUNIT_EXPECT_EQ(test, dcp->present_v27.swap.brightness_update, 0);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, DCP_EDR_UNITY);

	/* A replay with the PQ primary can advance both together. */
	w->cursor_only = false;
	*req = shown->request;
	v27_trc_present(test, w, true, 0);
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
	KUNIT_EXPECT_GT(test, dcp->edr_hm, DCP_EDR_UNITY);
	KUNIT_EXPECT_EQ(test, dcp->present_v27.surf[0].base.unk_num, dcp->edr_hm);
	dcp->iomfb.scanout = NULL;
}

static void v27_trc_dropped_tick_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct iomfb_scanout_h17p *shown;

	v27_trc_lit_panel(w);
	dcp->edr_hm = 7999;
	dcp->panel.edr_ceiling = 7999;
	v27_trc_present(test, w, true, 0);
	shown = kunit_kzalloc(test, sizeof(*shown), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown);
	shown->fb[0] = kunit_kzalloc(test, sizeof(*shown->fb[0]), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown->fb[0]);
	shown->request = dcp->swap.h17p;

	dcp->iomfb.scanout = shown;
	dcp->panel.edr_ceiling = 8000;
	init_completion(&w->replayed);
	for (int i = 0; i < 2; i++) {
		u32 gain = dcp->edr_hm;

		w->drop_id = w->completed + 1;
		if (!i) {
			/* Lose the last step of an existing ramp. */
			WRITE_ONCE(dcp->edr_ramping, true);
			mod_delayed_work(system_dfl_wq, &dcp->iomfb.edr_tick, 0);
		} else {
			/* Lose the first gain change on a settled display. */
			dcp->backlight.state.target = 400;
			dcp_bl_jump(&dcp->backlight.state);
			v27_trc_present(test, w, true, 0);
		}
		/* No further present or brightness request comes from the test. */
		KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&w->replayed, HZ), 0UL);
		guard(mutex)(&dcp->iomfb.lock);
		KUNIT_EXPECT_EQ(test, w->completed, w->drop_id + 1);
		KUNIT_EXPECT_EQ(test, w->hm_at_submit, gain);
		KUNIT_EXPECT_EQ(test, dcp->edr_hm, i ? 4000U : 8000U);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_ramping));
		KUNIT_EXPECT_FALSE(test, w->bad_request);
	}
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
	guard(mutex)(&dcp->iomfb.lock);
	dcp->iomfb.scanout = NULL;
}

static void v27_trc_displayed_gain_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;

	v27_trc_lit_panel(w);
	dcp->edr_hm = 1999;
	dcp->panel.edr_ceiling = 2000;
	dcp->swap.h17p.surf[0].base.format = DCP_FORMAT_AhGR;
	for (int i = 0; i < 2; i++) {
		w->drop = !i;
		v27_trc_present(test, w, true, 0);
		/* Serialize the new gain, publish it only on display. */
		KUNIT_EXPECT_EQ(test, w->hm_at_submit, 1999U);
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_num, 2000U);
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_denom, DCP_EDR_UNITY);
		KUNIT_EXPECT_EQ(test, wire->swap.edr_scale, dcp_binary64_ratio(1, 1));
		KUNIT_EXPECT_EQ(test, dcp->edr_hm, i ? 2000U : 1999U);
	}
	w->poweroff_on_submit = true;
	dcp->output_edr = false;
	dcp->edr_hm = DCP_EDR_UNITY + 1;
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_TRUE(test, dcp->edr_bl_off);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, DCP_EDR_UNITY + 1);
}

/* The old frame completes after the panel has already lit up again. */
static void v27_trc_power_cycle_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_trc_lit_panel(w);
	dcp->edr_hm = 1999;
	dcp->panel.edr_ceiling = 2000;
	w->poweroff_on_submit = true;
	w->relight_on_submit = true;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_FALSE(test, dcp->edr_bl_off);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, 1999U);

	/* Start the new ramp from unity, regardless of the stale completion. */
	w->poweroff_on_submit = false;
	w->relight_on_submit = false;
	v27_trc_present(test, w, true, 0);
	KUNIT_EXPECT_FALSE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, DCP_EDR_UNITY);
}

static void v27_trc_unity_retry_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_trc_init(test);
	struct apple_dcp *dcp = &w->dcp;
	struct dcp_swap_v27 *s = &dcp->present_v27.swap;

	v27_trc_lit_panel(w);
	dcp->panel.edr_ceiling = DCP_EDR_UNITY + 1;
	dcp->edr_hm = DCP_EDR_UNITY + 1;
	v27_trc_present(test, w, true, 0);
	dcp->output_edr = false;

	/* The final unity step is due until an SDR frame is actually shown. */
	for (int i = 0; i < 4; i++) {
		w->fail_submit = i == 0;
		w->accept_wire = i != 1;
		w->drop = i == 2;
		v27_trc_present(test, w, false, 0);
		KUNIT_EXPECT_EQ(test, s->brightness_update, 1);
		KUNIT_EXPECT_EQ(test, s->bl_flags[4], 1);
		KUNIT_EXPECT_EQ(test, s->edr_headroom, dcp_binary64_ratio(1, 1));
		if (i < 3) {
			KUNIT_EXPECT_EQ(test, dcp->edr_hm, DCP_EDR_UNITY + 1);
			KUNIT_EXPECT_TRUE(test, dcp->edr_sent);
			KUNIT_EXPECT_EQ(test, dcp->edr_step, 0);
		}
		if (!i)
			dcp_panel_curve_reset(dcp);
	}
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->edr_sent);
	KUNIT_EXPECT_EQ(test, w->completed, 0x80000005U);
	v27_trc_present(test, w, false, 0);
	KUNIT_EXPECT_EQ(test, s->brightness_update, 0);
}

static void v27_trc_scope_test(struct kunit *test)
{
	struct v27_panel_curve_wire *w = v27_panel_curve_init(test);
	struct apple_dcp *dcp = &w->dcp;

	v27_surface_fixture(dcp, &dcp->swap.h17p);
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, false), 0);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
	dcp->external = true;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), 0);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
	dcp->external = false;
	dcp->v27_a407 = true;
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), 0);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
	dcp->v27_a407 = false;
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_EQ(test, dcp_panel_trc_init(dcp, true), 0);
	KUNIT_EXPECT_NULL(test, dcp->panel_trc);
}

static void v27_panel_edr_reference_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_submit_req_h17p *src;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;
	struct dcp_swap_v27 *swap = &wire->swap;
	struct dcp_surface *p = &wire->surf[0].base;
	u32 i;

	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	v27_surface_fixture(dcp, src);
	dcp->edr_hm = 16000;
	dcp->edr_sdr = 88 * DCP_BL_NIT;
	for (i = 0; i < 2; ++i) {
		iomfb_serialize_present_v27(wire, src);
		dcp_edr_prepare_v27(dcp, swap, !i, dcp->edr_sdr);
		KUNIT_EXPECT_EQ(test, swap->brightness_update, !i);
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_EXPECT_EQ(test, p->unk_num, 16000U);
		KUNIT_EXPECT_EQ(test, p->unk_denom, 1000U);
		KUNIT_EXPECT_EQ(test, src->surf[0].base.unk_num, 0U);
		KUNIT_EXPECT_EQ(test, swap->brightness_nits, i ? 0 : dcp_binary64_ratio(1408, 1));
		KUNIT_EXPECT_EQ(test, swap->edr_scale, i ? 0 : dcp_binary64_ratio(1, 1));
		KUNIT_EXPECT_EQ(test, swap->edr_headroom, i ? 0 : dcp_binary64_ratio(16, 1));
	}
}

static void v27_surface_sweep(struct kunit *test, u32 format)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_submit_req_h17p *src;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;
	struct dcp_swap_v27 *s = &wire->swap;
	struct dcp_surface *p = &wire->surf[0].base;
	u32 w;

	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	v27_surface_fixture(dcp, src);
	src->surf[0].base.format = format;
	for (w = 1; w <= 600; ++w) {
		u32 sdr = w * DCP_BL_NIT;
		u32 hm = min(16000U, 1600000U / w);
		u64 b = (u64)sdr * hm / 1000;

		dcp->edr_hm = hm;
		dcp->edr_sdr = sdr;
		iomfb_serialize_present_v27(wire, src);
		dcp_edr_prepare_v27(dcp, s, true, sdr);
		cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
		KUNIT_ASSERT_EQ(test, dcp->edr_hm, hm);
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_ASSERT_EQ(test, p->unk_num, hm);
		KUNIT_ASSERT_EQ(test, p->unk_denom, 1000U);
		KUNIT_ASSERT_EQ(test, s->edr_scale, dcp_binary64_ratio(1, 1));
		KUNIT_ASSERT_EQ(test, s->edr_headroom, dcp_binary64_ratio(hm, 1000));
		KUNIT_ASSERT_EQ(test, s->brightness_nits, dcp_binary64_ratio(b, DCP_BL_NIT));
		KUNIT_ASSERT_FALSE(test, iomfb_v27_scale_pq(dcp, wire));
	}
}

static void v27_surface_sweep_test(struct kunit *test)
{
	v27_surface_sweep(test, DCP_FORMAT_AhGR);
	v27_surface_sweep(test, DCP_FORMAT_L10R);
}

static void v27_surface_formats_test(struct kunit *test)
{
	static const u32 formats[] = {
		DCP_FORMAT_AhGR, DCP_FORMAT_L10R, DCP_FORMAT_BGRA, DCP_FORMAT_RGBA,
	};
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_submit_req_h17p *src;
	struct dcp_swap_submit_req_v27 *wire = &dcp->present_v27;
	unsigned int i;

	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	v27_surface_fixture(dcp, src);
	dcp->edr_sdr = 50 * DCP_BL_NIT;
	dcp->edr_hm = 32000;
	dcp->panel.edr_ceiling = 32000;
	for (i = 0; i < ARRAY_SIZE(formats); i++) {
		src->surf[0].base.format = formats[i];
		src->surf[1] = src->surf[0];
		src->surf[1].base.format = DCP_FORMAT_BGRA;
		src->surf[2] = src->surf[1];
		src->surf[2].base.xfer_func = DCP_XFER_FUNC_SRGB;
		src->surf_null[1] = 0;
		src->surf_null[2] = 0;
		src->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2);
		iomfb_serialize_present_v27(wire, src);
		dcp_edr_prepare_v27(dcp, &wire->swap, true, dcp->edr_sdr);
		cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
		wire->surf[1].base.unk_num = 1;
		KUNIT_EXPECT_FALSE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_num, 0U);
		KUNIT_EXPECT_EQ(test, wire->swap.edr_scale, dcp_binary64_ratio(1, 32));
		wire->surf[1].base.unk_num = 0;
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		KUNIT_EXPECT_EQ(test, wire->surf[0].base.unk_num, 32000U);
		KUNIT_EXPECT_EQ(test, wire->surf[1].base.unk_num, 32000U);
		KUNIT_EXPECT_EQ(test, wire->surf[1].base.unk_denom, 1000U);
		KUNIT_EXPECT_MEMEQ(test, &wire->surf[2].base, &src->surf[2].base,
				   sizeof(struct dcp_surface));
		KUNIT_EXPECT_EQ(test, wire->swap.edr_scale, dcp_binary64_ratio(1, 1));
		KUNIT_EXPECT_EQ(test, wire->swap.brightness_nits, dcp_binary64_ratio(1600, 1));
	}
}

static void v27_fp16_headroom_test(struct kunit *test)
{
	static const u32 ramp[] = { 1066, 2035, 4000, 11594, 16000, 2395 };
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_submit_req_h17p *src;
	struct dcp_swap_submit_req_v27 *wire;
	unsigned int i;

	src = kunit_kzalloc(test, sizeof(*src), GFP_KERNEL);
	wire = kunit_kzalloc(test, sizeof(*wire), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, src);
	KUNIT_ASSERT_NOT_NULL(test, wire);
	v27_surface_fixture(dcp, src);
	src->surf[0].base.format = DCP_FORMAT_AhGR;
	dcp->edr_sdr = 43 * DCP_BL_NIT;
	for (i = 0; i < ARRAY_SIZE(ramp); i++) {
		dcp->edr_hm = ramp[i];
		iomfb_serialize_present_v27(wire, src);
		KUNIT_ASSERT_TRUE(test, iomfb_v27_scale_pq(dcp, wire));
		apple_panel_publish_headroom(dcp, true);
		KUNIT_EXPECT_EQ(test, dcp->fp16_hm, (u32)wire->surf[0].base.unk_num);
		KUNIT_EXPECT_EQ(test, dcp->fp16_hm, ramp[i]);
		apple_panel_publish_headroom(dcp, false);
		KUNIT_EXPECT_EQ(test, dcp->fp16_hm, ramp[i]);
	}
	iomfb_serialize_present_v27(wire, src);
	dcp->edr_bl_off = true;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_scale_pq(dcp, wire));
	dcp->edr_bl_off = false;
	dcp->edr_restart = true;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_scale_pq(dcp, wire));
	apple_panel_publish_headroom(dcp, false);
	KUNIT_EXPECT_EQ(test, dcp->fp16_hm, 1000U);
	dcp->edr_restart = false;
	apple_panel_publish_headroom(dcp, true);
	KUNIT_EXPECT_EQ(test, dcp->fp16_hm, 2395U);
	dcp->output_edr = false;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_scale_pq(dcp, wire));
	apple_panel_publish_headroom(dcp, false);
	KUNIT_EXPECT_EQ(test, dcp->fp16_hm, 1000U);
	dcp->output_edr = true;
	dcp->external = true;
	apple_panel_publish_headroom(dcp, true);
	KUNIT_EXPECT_EQ(test, dcp->fp16_hm, 1000U);
}

static void v27_linear_fp16_scope_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);

	/* Planes register before any PQ commit or is_main_display reply. */
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_EXPECT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, false));
	/* The same panel protocol with different platform methods. */
	dcp->v27_methods = iomfb_v27_variant_methods("27.2.0", DCP_V27_VARIANT_H17P);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->external = true;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->external = false;
	dcp->connector_type = DRM_MODE_CONNECTOR_HDMIA;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->connector_type = DRM_MODE_CONNECTOR_DisplayPort;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->v27_a407 = true;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->v27_a407 = false;
	dcp->v27_methods = iomfb_v27_methods("27.3.0");
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
	dcp->v27_methods = NULL;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_linear_fp16(dcp, true));
}

/*
 * A cursor-only present must not consume a pending backlight change:
 * the retained FP16 plane still has the old surface divisor. A full
 * replay can change both in the same transaction.
 */
static void v27_fp16_retained_backlight_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct iomfb_transaction tx = {};
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct iomfb_scanout_h17p *shown;
	u64 nits;
	u8 update;

	shown = kunit_kzalloc(test, sizeof(*shown), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown);
	shown->fb[0] = kunit_kzalloc(test, sizeof(*shown->fb[0]), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shown->fb[0]);
	shown->request.surf[0].base.format = DCP_FORMAT_AhGR;
	shown->request.surf[0].base.xfer_func = DCP_XFER_FUNC_PQ;
	shown->request.surf[0].base.colorspace = DCP_COLORSPACE_BT2020;
	dcp->dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dcp->dev);
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->main_display = true;
	dcp->output_edr = true;
	dcp->edr_sent = true;
	dcp->edr_hm = 4000;
	dcp->edr_sdr = 200 * DCP_BL_NIT;
	dcp->edr_present_sdr = dcp->edr_sdr;
	dcp->brightness.maximum = 600;
	dcp->backlight.state.ready = true;
	dcp->backlight.state.dirty = true;
	dcp->backlight.state.level_q16 = 250 * DCP_BL_NIT;
	dcp->backlight.state.target = 250;
	dcp->backlight.state.actual_q16 = dcp->edr_sdr;
	dcp->iomfb.active = &tx;
	dcp->iomfb.scanout = shown;
	spin_lock_init(&dcp->backlight.lock);
	mutex_init(&dcp->iomfb.lock);
	guard(mutex)(&dcp->iomfb.lock);

	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->swap.swap_enabled = BIT(1);
	req->surf_null[1] = 0;
	req->surf[1].base.format = DCP_FORMAT_BGRA;
	KUNIT_ASSERT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	KUNIT_EXPECT_EQ(test, update, 0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->backlight.state.dirty);
	KUNIT_ASSERT_FALSE(test, tx.backlight_reserved);
	KUNIT_EXPECT_EQ(test, dcp->backlight.last_frame, 0);

	/* A replay applies the level without suppressing the next fade step. */
	tx.brightness_only = true;
	req->swap.swap_enabled |= BIT(0);
	req->surf_null[0] = 0;
	req->surf[0].base = shown->request.surf[0].base;
	KUNIT_ASSERT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	KUNIT_EXPECT_EQ(test, update, 1);
	KUNIT_EXPECT_EQ(test, nits, dcp_binary64_ratio(250, 1));
	KUNIT_EXPECT_TRUE(test, tx.backlight_reserved);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 250 * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, dcp->backlight.last_frame, 0);
	KUNIT_ASSERT_TRUE(test, dcp_backlight_complete(dcp, tx.backlight.sequence, true));

	/* An ordinary frame can carry the next level even if none is due yet. */
	tx = (struct iomfb_transaction){};
	KUNIT_ASSERT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	KUNIT_EXPECT_EQ(test, update, 0);
	KUNIT_EXPECT_GT(test, dcp->backlight.last_frame, 0);
}

static void v27_panel_edr_wind_down_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_v27 swap = {};

	dcp->output_edr = true;
	dcp->edr_hm = 11594;
	dcp->edr_sdr = 138 * DCP_BL_NIT;
	dcp->edr_sent = true;
	WRITE_ONCE(dcp->edr_wind_down, true);

	dcp_edr_prepare_v27(dcp, &swap, false, 138 * DCP_BL_NIT);

	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_wind_down));
	KUNIT_EXPECT_EQ(test, swap.brightness_update, 1);
	KUNIT_EXPECT_EQ(test, swap.brightness_nits, dcp_binary64_ratio(138, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[2], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_scale, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[4], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_headroom, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_FALSE(test, dcp->edr_sent);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_ramping));
}

static void v27_panel_edr_hold_until_backlight_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_v27 swap = {};

	dcp->output_edr = true;
	dcp->edr_hm = 11594;
	dcp->edr_sdr = 138 * DCP_BL_NIT;
	dcp->edr_sent = true;

	iomfb_edr_poweroff_v27(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_bl_off));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_ramping));

	/* Blanked (0-nit) presents must preserve edr_restart and the D598 hold. */
	dcp->edr_step = ktime_sub_ms(ktime_get(), 100);
	dcp_edr_prepare_v27(dcp, &swap, true, 0);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_bl_off));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[2], 0);
	KUNIT_EXPECT_EQ(test, swap.bl_flags[4], 0);

	/* Wake presents before D598 hold brightness at SDR white and EDR at 1.0. */
	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, true, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_EQ(test, swap.brightness_update, 1);
	KUNIT_EXPECT_EQ(test, swap.brightness_nits, dcp_binary64_ratio(138, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[2], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_scale, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[4], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_headroom, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->edr_ramping));

	/*
	 * Once D598 reports backlight on, a 0-nit present still preserves
	 * edr_restart until the first lit present emits one unity (1.0) frame
	 * and schedules edr_tick; the following present then ramps from 1.0.
	 */
	WRITE_ONCE(dcp->edr_bl_off, false);
	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, true, 0);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);

	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, false, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, swap.brightness_nits, dcp_binary64_ratio(138, 1));
	KUNIT_EXPECT_EQ(test, swap.edr_scale, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, swap.edr_headroom, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_ramping));

	dcp->edr_step = ktime_sub_ms(ktime_get(), 100);
	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, false, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_GT(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_TRUE(test, dcp->edr_sent);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_ramping));
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
}

static void v27_panel_edr_s2idle_zero_before_d598_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_v27 swap = {};

	dcp->output_edr = true;
	dcp->edr_hm = 11594;
	dcp->edr_sdr = 138 * DCP_BL_NIT;
	dcp->edr_sent = true;

	iomfb_edr_poweroff_v27(dcp);

	/*
	 * s2idle wake: blanked (0-nit) presents arrive around D598 while the
	 * backlight core is still suspended. The first lit present afterwards
	 * must still emit unity (138 nits, 1/1) rather than jumping to 147.
	 */
	dcp->edr_step = ktime_sub_ms(ktime_get(), 100);
	dcp_edr_prepare_v27(dcp, &swap, true, 0);
	WRITE_ONCE(dcp->edr_bl_off, false);
	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, true, 0);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);

	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, true, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, swap.brightness_update, 1);
	KUNIT_EXPECT_EQ(test, swap.brightness_nits, dcp_binary64_ratio(138, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[2], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_scale, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, swap.bl_flags[4], 1);
	KUNIT_EXPECT_EQ(test, swap.edr_headroom, dcp_binary64_ratio(1, 1));
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_ramping));

	dcp->edr_step = ktime_sub_ms(ktime_get(), 100);
	memset(&swap, 0, sizeof(swap));
	dcp_edr_prepare_v27(dcp, &swap, false, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_GT(test, dcp->edr_hm, (u32)DCP_EDR_UNITY);
	KUNIT_EXPECT_TRUE(test, dcp->edr_sent);
	cancel_delayed_work_sync(&dcp->iomfb.edr_tick);
}

static void v27_panel_edr_poweroff_sdr_no_boost_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_edr_test_dcp(test);
	struct dcp_swap_v27 swap = {};

	dcp->output_edr = false;
	dcp->edr_hm = 0;

	iomfb_edr_poweroff_v27(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->edr_restart);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(dcp->edr_bl_off));

	/* An SDR-only wake present leaves the EDR fields untouched. */
	dcp_edr_prepare_v27(dcp, &swap, true, 138 * DCP_BL_NIT);
	KUNIT_EXPECT_FALSE(test, dcp->edr_restart);
	KUNIT_EXPECT_EQ(test, swap.bl_flags[2], 0);
	KUNIT_EXPECT_EQ(test, swap.bl_flags[4], 0);
	KUNIT_EXPECT_EQ(test, dcp->edr_hm, 0U);
}

struct v27_matrix_wire {
	struct apple_dcp dcp;
	struct apple_crtc crtc;		/* the swap after the matrix ends in its vblank */
	struct work_struct ack_work;
	u64 pending_ack;
	unsigned int calls;
	unsigned int corrections;
	bool bad_wire;
	struct iomfb_set_matrix_req last_req;
};

static void v27_matrix_ack_work(struct work_struct *work)
{
	struct v27_matrix_wire *w = container_of(work, struct v27_matrix_wire, ack_work);
	u64 ack = xchg(&w->pending_ack, 0);

	if (ack)
		iomfb_recv_msg(&w->dcp, ack);
}

static int v27_matrix_test_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct v27_matrix_wire *w = container_of(dcp, struct v27_matrix_wire, dcp);
	enum dcp_context_id ctx = FIELD_GET(IOMFB_MSG_CONTEXT, message);
	u16 offset = FIELD_GET(IOMFB_MSG_OFFSET, message);
	struct dcp_packet_header *hdr;
	u8 *in;

	if (endpoint != IOMFB_ENDPOINT || ctx != DCP_CONTEXT_CMD)
		return 0;
	hdr = (struct dcp_packet_header *)(dcp->shmem + offset);
	in = (u8 *)(hdr + 1);
	if (v27_idle_test_tag_eq(hdr->tag, dcp->v27_methods[iomfbep_set_matrix].tag) &&
	    hdr->in_len == sizeof(struct iomfb_set_matrix_req) &&
	    hdr->out_len == sizeof(struct iomfb_set_matrix_resp)) {
		memcpy(&w->last_req, in, sizeof(w->last_req));
		w->calls++;
	} else if (v27_idle_test_tag_eq(hdr->tag,
					dcp->v27_methods[iomfbep_set_brightness_correction].tag) &&
		   hdr->in_len == sizeof(u32) && get_unaligned_le32(in) == 0x10000) {
		/* The identity correction that follows every matrix */
		w->corrections++;
	} else {
		w->bad_wire = true;
	}
	memset(in + hdr->in_len, 0, hdr->out_len);
	WRITE_ONCE(w->pending_ack,
		   FIELD_PREP(IOMFB_MESSAGE_TYPE, IOMFB_MESSAGE_TYPE_MSG) |
		   FIELD_PREP(IOMFB_MSG_CONTEXT, ctx) | IOMFB_MSG_ACK);
	schedule_work(&w->ack_work);
	return 0;
}

static void v27_matrix_exit(void *data)
{
	struct v27_matrix_wire *w = data;
	struct iomfb_transaction *active;

	/* Stop the queue before cancelling the ACK it can schedule. */
	iomfb_queue_stop(&w->dcp);
	cancel_work_sync(&w->ack_work);
	mutex_lock(&w->dcp.iomfb.lock);
	active = w->dcp.iomfb.active;
	w->dcp.iomfb.active = NULL;
	mutex_unlock(&w->dcp.iomfb.lock);
	if (active && active->release)
		active->release(active);
}

/* Present the matrix and wait until the queue has sent it and taken its answer. */
static void v27_matrix_present(struct kunit *test, struct v27_matrix_wire *w)
{
	struct apple_dcp *dcp = &w->dcp;
	unsigned int calls = w->calls;
	bool idle = false;

	iomfb_present_matrix_v27(dcp);
	for (int i = 0; i < 1000 && !idle; i++) {
		flush_work(&dcp->iomfb.work);
		flush_work(&w->ack_work);
		mutex_lock(&dcp->iomfb.lock);
		idle = !dcp->iomfb.active && list_empty(&dcp->iomfb.pending);
		mutex_unlock(&dcp->iomfb.lock);
		if (!idle)
			usleep_range(1000, 2000);
	}
	KUNIT_ASSERT_TRUE(test, idle);
	KUNIT_ASSERT_FALSE(test, w->bad_wire);
	KUNIT_ASSERT_EQ(test, w->calls, calls + 1);
	KUNIT_ASSERT_EQ(test, w->corrections, w->calls);
}

static void v27_ctm_only_commit_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct drm_crtc *crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	struct drm_plane *primary = kunit_kzalloc(test, sizeof(*primary), GFP_KERNEL);
	struct drm_crtc_state *cs = kunit_kzalloc(test, sizeof(*cs), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	KUNIT_ASSERT_NOT_NULL(test, primary);
	KUNIT_ASSERT_NOT_NULL(test, cs);
	primary->index = 1;
	crtc->primary = primary;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	cs->color_mgmt_changed = true;
	cs->plane_mask = drm_plane_mask(primary);

	/* A colour change alone takes the standing frame along. */
	KUNIT_EXPECT_TRUE(test, dcp_v27_ctm_only_commit(dcp, crtc, cs));

	/* Not without a frame, with a plane already in, or without new colours. */
	cs->plane_mask = 0;
	KUNIT_EXPECT_FALSE(test, dcp_v27_ctm_only_commit(dcp, crtc, cs));
	cs->plane_mask = drm_plane_mask(primary);
	cs->planes_changed = true;
	KUNIT_EXPECT_FALSE(test, dcp_v27_ctm_only_commit(dcp, crtc, cs));
	cs->planes_changed = false;
	cs->color_mgmt_changed = false;
	KUNIT_EXPECT_FALSE(test, dcp_v27_ctm_only_commit(dcp, crtc, cs));
	cs->color_mgmt_changed = true;

	/* Older firmware and a CRTC without a display processor stay as they were. */
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	KUNIT_EXPECT_FALSE(test, dcp_v27_ctm_only_commit(dcp, crtc, cs));
	KUNIT_EXPECT_FALSE(test, dcp_v27_ctm_only_commit(NULL, crtc, cs));
}

static void v27_present_matrix_restores_cached_ctm_test(struct kunit *test)
{
	struct v27_matrix_wire *w = kunit_kzalloc(test, sizeof(*w), GFP_KERNEL);
	struct apple_dcp *dcp;
	struct drm_device *drm;
	struct device *dev;
	struct drm_color_ctm warm = {
		.matrix = {
			1ULL << 32, 0, 0,
			0, 0xc0000000ULL, 0,
			BIT_ULL(63) | 0x10000000ULL, 0, 0x80000000ULL,
		},
	};

	KUNIT_ASSERT_NOT_NULL(test, w);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	drm = __drm_kunit_helper_alloc_drm_device(test, dev, sizeof(*drm), 0,
						  DRIVER_MODESET);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drm);
	dcp = &w->dcp;
	dcp->dev = dev;
	w->crtc.base.dev = drm;
	dcp->crtc = &w->crtc;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	dcp->shmem = kunit_kzalloc(test, 0x10000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dcp->shmem);
	v27_test_queue_init(dcp);
	INIT_WORK(&w->ack_work, v27_matrix_ack_work);
	dcp->test_send = v27_matrix_test_send;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_matrix_exit, w), 0);

	/* Without a cached CTM, wake present sends the identity matrix at location 9. */
	v27_matrix_present(test, w);
	KUNIT_EXPECT_EQ(test, w->last_req.location, 9U);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix_null, 0);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[0], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[4], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[8], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[6], 0ULL);

	/* With a cached CTM, wake present restores it in two's-complement Q32.32. */
	dcp->ctm_active = true;
	dcp->ctm_cached = warm;
	v27_matrix_present(test, w);
	KUNIT_EXPECT_EQ(test, w->last_req.location, 9U);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[0], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[4], 0xc0000000ULL);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[6], (u64)(-0x10000000LL));
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[8], 0x80000000ULL);

	/* Clearing the cached CTM returns wake present to identity. */
	dcp->ctm_active = false;
	v27_matrix_present(test, w);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[0], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[4], 1ULL << 32);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[6], 0ULL);
	KUNIT_EXPECT_EQ(test, w->last_req.matrix[8], 1ULL << 32);
}

static void v27_apply_backlight_test(struct kunit *test)
{
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);
	struct apple_connector *con = kunit_kzalloc(test, sizeof(*con), GFP_KERNEL);
	struct dcp_swap_submit_req_h17p *req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct iomfb_transaction tx = {};
	struct device *dev;
	u64 expected, nits;
	u8 update;

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, con);
	KUNIT_ASSERT_NOT_NULL(test, req);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	dcp->dev = dev;
	mutex_init(&dcp->iomfb.lock);
	spin_lock_init(&dcp->backlight.lock);
	dcp->connector = con;
	dcp->ext_backlight = true;
	dcp->ext_bl_min = 4U << 16;
	dcp->ext_bl_max = 600U << 16;
	con->bl_level = 500;
	KUNIT_ASSERT_TRUE(test, dcp_ext_backlight_nits(dcp, &expected));

	/* External non-v27 swaps leave brightness output zeroed and flag intact. */
	dcp->fw_compat = DCP_FIRMWARE_H17P;
	dcp->brightness.update = true;
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;
	update = 0xa5;
	nits = 0xa5a5a5a5a5a5a5a5ULL;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* External FW 27 surface-less swap keeps the update pending. */
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	req->surf_null[0] = 1;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* External FW 27 swap with a surface emits brightness_update and nits. */
	req->surf_null[0] = 0;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)1);
	KUNIT_EXPECT_EQ(test, nits, expected);
	KUNIT_EXPECT_FALSE(test, dcp->brightness.update);

	/* External FW 27 with pending DisplayAttributes re-arms update if level chosen. */
	dcp->ext_bl_max = 0;
	dcp->brightness.update = true;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_TRUE(test, dcp->brightness.update);

	/* External FW 27 without a chosen level clears update. */
	con->bl_level = -1;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_FALSE(test, dcp->brightness.update);

	/* Internal FW 27 panel without active backlight policy needs maximum > 0. */
	dcp->panel.width_mm = 300;
	dcp->hw.iomfb_method_profile = DCP_IOMFB_METHODS_DEFAULT;
	dcp->edr_present_sdr = 123;
	dcp->brightness.maximum = 0;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_FALSE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	dcp->brightness.maximum = 500;
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 0U);

	/* Active internal policy: missing active transaction drops the present. */
	dcp->backlight.state.ready = true;
	dcp->backlight.state.level_q16 = 250 * DCP_BL_NIT;
	dcp->backlight.state.target = 250;
	dcp->backlight.state.actual_q16 = 200 * DCP_BL_NIT;
	dcp->backlight.state.dirty = true;
	dcp->iomfb.active = NULL;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_FALSE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);

	/* Active internal FW 27 surface-less swap leaves dirty armed and SDR at 0. */
	dcp->iomfb.active = &tx;
	dcp->edr_present_sdr = 200;
	req->surf_null[0] = 1;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 0U);
	KUNIT_EXPECT_FALSE(test, tx.backlight_reserved);
	KUNIT_EXPECT_TRUE(test, dcp->backlight.state.dirty);

	/* Active internal FW 27 swap with surface reserves and encodes nits. */
	req->surf_null[0] = 0;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)1);
	KUNIT_EXPECT_EQ(test, nits, dcp_binary64_ratio(250, 1));
	KUNIT_EXPECT_TRUE(test, tx.backlight_reserved);
	KUNIT_EXPECT_EQ(test, tx.backlight.nits, 250U);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 250 * DCP_BL_NIT);

	/* After completion, -EALREADY skips wire update while carrying actual nits. */
	KUNIT_ASSERT_TRUE(test, dcp_backlight_complete(dcp, tx.backlight.sequence, true));
	memset(&tx, 0, sizeof(tx));
	dcp->edr_present_sdr = 0;
	mutex_lock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req, &update, &nits));
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_EQ(test, update, (u8)0);
	KUNIT_EXPECT_EQ(test, nits, 0ULL);
	KUNIT_EXPECT_FALSE(test, tx.backlight_reserved);
	KUNIT_EXPECT_EQ(test, dcp->edr_present_sdr, 250 * DCP_BL_NIT);
}

static void v27_multi_surface_fb_destroy(struct drm_framebuffer *fb)
{
}

static const struct drm_framebuffer_funcs v27_multi_surface_fb_funcs = {
	.destroy = v27_multi_surface_fb_destroy,
};

static void v27_multi_surface_idle_blm_disarm_test(struct kunit *test)
{
	struct v27_idle_test *t;
	struct apple_dcp *dcp;
	struct dcp_swap_submit_req_h17p *req;
	struct drm_crtc_state *cs;
	struct drm_framebuffer *fb;

	/*
	 * Allocate fb before v27_idle_test_init() registers its exit action:
	 * KUnit runs actions LIFO, so v27_idle_test_exit() must drop
	 * dcp->v27_blm_fb and dcp->v27_blm_pending_fb before fb is freed.
	 */
	fb = kunit_kzalloc(test, sizeof(*fb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb);

	t = v27_idle_test_init(test, false);
	dcp = &t->dcp;
	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	cs = kunit_kzalloc(test, sizeof(*cs), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_ASSERT_NOT_NULL(test, cs);

	fb->funcs = &v27_multi_surface_fb_funcs;
	kref_init(&fb->base.refcount);
	dcp->panel.has_mini_led = true;
	dcp->prc_cal_uploaded = true;

	cs->mode.hdisplay = 2560;
	cs->mode.vdisplay = 1664;
	cs->mode.htotal = 2560;
	cs->mode.vtotal = 1664;
	cs->mode.clock = 255590;
	cs->adjusted_mode = cs->mode;

	req->surf[0].base.width = 2560;
	req->surf[0].base.height = 1664;
	req->surf[0].base.format = DCP_FORMAT_BGRA;
	req->surf[0].base.pix_size = 4;
	req->surf[0].base.pel_w = 1;
	req->surf[0].base.pel_h = 1;
	req->surf[0].base.stride = 2560 * 4;
	req->surf[0].base.buf_size = 2560 * 1664 * 4;
	req->surf[0].base.plane_cnt = 1;
	req->surf[0].base.plane_cnt2 = 1;
	req->surf[0].base.has_planes = true;
	req->surf[0].base.planes[0].width = 2560;
	req->surf[0].base.planes[0].height = 1664;
	req->surf[0].base.planes[0].stride = 2560 * 4;
	req->surf[0].base.planes[0].size = 2560 * 1664 * 4;
	req->swap.src_rect[0].w = 2560;
	req->swap.src_rect[0].h = 1664;
	req->swap.dst_rect[0].w = 2560;
	req->swap.dst_rect[0].h = 1664;
	req->swap.swap_enabled = BIT(0);
	req->surf_iova[0] = 0x100000;
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;

	/* Single primary plane arms both idle cache and BLM settle. */
	iomfb_v27_flush_idle_blm(dcp, &cs->mode, &cs->adjusted_mode, true,
				 false, false, 0, 0, fb, req);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_pending_valid);
	KUNIT_ASSERT_TRUE(test, dcp->v27_blm_pending_valid);
	KUNIT_ASSERT_PTR_EQ(test, dcp->v27_blm_pending_fb, fb);
	iomfb_v27_idle_cache_on_displayed(dcp);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_ASSERT_TRUE(test, dcp->v27_blm_valid);

	/* Multi-plane state (primary_only == false) disarms both idle cache and BLM settle. */
	iomfb_v27_flush_idle_blm(dcp, &cs->mode, &cs->adjusted_mode, false,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_pending_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_pending_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);

	/* Re-arm single-surface, then verify surf_null[2] == false disarms both. */
	iomfb_v27_flush_idle_blm(dcp, &cs->mode, &cs->adjusted_mode, true,
				 false, false, 0, 0, fb, req);
	iomfb_v27_idle_cache_on_displayed(dcp);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_ASSERT_TRUE(test, dcp->v27_blm_valid);

	req->surf_null[2] = 0;
	iomfb_v27_flush_idle_blm(dcp, &cs->mode, &cs->adjusted_mode, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_pending_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_pending_fb);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
}

static void v27_blm_subzone_fb2_free(struct kref *ref)
{
}

static void v27_blm_set_damage_blob(struct kunit *test, struct drm_device *drm,
				    struct drm_plane_state *ps,
				    const struct drm_mode_rect *clips,
				    size_t num_clips)
{
	struct drm_property_blob *blob = NULL;

	if (ps->fb_damage_clips) {
		drm_property_blob_put(ps->fb_damage_clips);
		ps->fb_damage_clips = NULL;
	}
	if (clips) {
		blob = drm_property_create_blob(drm,
						num_clips * sizeof(*clips),
						clips);
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, blob);
		ps->fb_damage_clips = blob;
	}
}

/*
 * Sub-zone FB_DAMAGE_CLIPS (each clip <= 128x64 and total <= 3072 px) on an
 * already-converged single-surface mini-LED frame must keep v27_blm_rem == 0
 * (0 synthetic swaps) while refreshing v27_blm_fb, whereas full-width thin
 * lines (> 128 px wide), cumulative tiny clips exceeding 3072 px, dropped/-EAGAIN
 * commits, missing clips, large clips, multi-clip sums > 3072 px, color
 * management changes, scrolling/src changes, and unconverged BLM states must
 * run the full 9-swap settle.
 */
static void v27_blm_subzone_damage_skip_test(struct kunit *test)
{
	struct drm_framebuffer *fb2;
	struct dcp_swap_submit_req_h17p *req;
	struct v27_idle_test *t;
	struct apple_dcp *dcp;
	struct drm_plane *plane;
	struct drm_crtc_state cs = {};
	struct drm_plane_state old_ps = {}, new_ps = {};
	const struct drm_format_info *fmt = drm_format_info(DRM_FORMAT_XRGB8888);
	const struct drm_mode_rect caret_clip[] = {
		{ .x1 = 100, .y1 = 200, .x2 = 102, .y2 = 220 },
	};
	const struct drm_mode_rect widget_clip[] = {
		{ .x1 = 2400, .y1 = 4, .x2 = 2500, .y2 = 24 },
	};
	const struct drm_mode_rect full_width_line_clip[] = {
		{ .x1 = 0, .y1 = 400, .x2 = 2560, .y2 = 404 },
	};
	const struct drm_mode_rect wide_129_clip[] = {
		{ .x1 = 0, .y1 = 0, .x2 = 129, .y2 = 1 },
	};
	const struct drm_mode_rect tall_65_clip[] = {
		{ .x1 = 0, .y1 = 0, .x2 = 1, .y2 = 65 },
	};
	const struct drm_mode_rect exact_3072_clip[] = {
		{ .x1 = 0, .y1 = 0, .x2 = 128, .y2 = 24 },
	};
	const struct drm_mode_rect step_512_clip[] = {
		{ .x1 = 10, .y1 = 10, .x2 = 42, .y2 = 26 },
	};
	const struct drm_mode_rect popup_clip[] = {
		{ .x1 = 100, .y1 = 100, .x2 = 300, .y2 = 300 },
	};
	const struct drm_mode_rect multi_over_clips[] = {
		{ .x1 = 0, .y1 = 0, .x2 = 32, .y2 = 32 },
		{ .x1 = 100, .y1 = 0, .x2 = 132, .y2 = 32 },
		{ .x1 = 200, .y1 = 0, .x2 = 232, .y2 = 32 },
		{ .x1 = 300, .y1 = 0, .x2 = 301, .y2 = 1 },
	};
	const struct drm_mode_rect clamped_small_clip[] = {
		{ .x1 = -100, .y1 = -100, .x2 = 10, .y2 = 10 },
	};
	const struct drm_mode_rect huge_clip[] = {
		{ .x1 = 0, .y1 = 0, .x2 = INT_MAX, .y2 = INT_MAX },
	};
	const struct drm_mode_rect empty_clip[] = {
		{ .x1 = 10, .y1 = 10, .x2 = 10, .y2 = 20 },
	};
	const struct drm_mode_rect inverted_clip[] = {
		{ .x1 = 20, .y1 = 20, .x2 = 10, .y2 = 10 },
	};
	const struct drm_mode_rect oob_clip[] = {
		{ .x1 = 3000, .y1 = 3000, .x2 = 3010, .y2 = 3010 },
	};
	struct drm_property *damage_prop;
	unsigned long flags;
	u64 prop_val = 0;
	u32 damage_px;
	unsigned int i;
	bool subzone;

	KUNIT_ASSERT_NOT_NULL(test, fmt);
	/* Allocate fb2 before setup so KUnit LIFO teardown puts it before freeing. */
	fb2 = kunit_kzalloc(test, sizeof(*fb2), GFP_KERNEL);
	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb2);
	KUNIT_ASSERT_NOT_NULL(test, req);
	kref_init(&fb2->base.refcount);
	fb2->base.free_cb = v27_blm_subzone_fb2_free;
	fb2->width = 2560;
	fb2->height = 1664;
	fb2->format = fmt;

	t = v27_replay_test_setup(test, false, false, false);
	dcp = &t->dcp;

	dcp->hw.v27_idle_cache = false;
	plane = apple_plane_init(&t->drm, 1U, 0, true, true, false, false,
				 DRM_PLANE_TYPE_PRIMARY, false, true, false,
				 false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, plane);
	damage_prop = t->drm.mode_config.prop_fb_damage_clips;
	KUNIT_ASSERT_NOT_NULL(test, damage_prop);
	KUNIT_EXPECT_EQ(test,
			drm_object_property_get_default_value(&plane->base,
							      damage_prop,
							      &prop_val),
			0);
	KUNIT_EXPECT_EQ(test, prop_val, 0ULL);

	t->replay_fb.width = 2560;
	t->replay_fb.height = 1664;
	t->replay_fb.format = fmt;

	cs.mode.hdisplay = 2560;
	cs.mode.vdisplay = 1664;
	cs.mode.htotal = 2560;
	cs.mode.vtotal = 1664;
	cs.mode.clock = 511180;
	cs.adjusted_mode = cs.mode;

	old_ps.plane = plane;
	old_ps.crtc = &t->crtc.base;
	old_ps.fb = &t->replay_fb;
	old_ps.visible = true;
	old_ps.src_w = 2560 << 16;
	old_ps.src_h = 1664 << 16;
	old_ps.src = DRM_RECT_INIT(0, 0, 2560 << 16, 1664 << 16);
	old_ps.dst = DRM_RECT_INIT(0, 0, 2560, 1664);

	new_ps = old_ps;
	new_ps.fb = fb2;

	req->surf[0].base = v27_test_surf;
	req->swap.src_rect[0] = v27_test_rect;
	req->swap.dst_rect[0] = v27_test_rect;
	req->swap.swap_enabled = BIT(0);
	req->surf_iova[0] = 0x200000;
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;

	/* Seed an already-converged BLM frame on replay_fb. */
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, false, 0, iomfb_v27_blm_dirty_gen(dcp),
				 &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_ASSERT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_ASSERT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* (a) 2x20 px caret on converged BLM: rem stays 0, 0 synthetic swaps. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, caret_clip,
				ARRAY_SIZE(caret_clip));
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_EXPECT_TRUE(test, subzone);
	KUNIT_EXPECT_EQ(test, damage_px, 40U);
	req->surf_iova[0] = 0x210000;
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_skipped_area, 40U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_fb, fb2);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_iova, (dma_addr_t)0x210000);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_swaps, 0ULL);
	KUNIT_EXPECT_FALSE(test, t->saw_swap_submit);

	/* Subsequent brightness kick still re-arms full 9-swap settle and resets area. */
	iomfb_v27_blm_kick(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_skipped_area, 0U);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* Caret frame carrying a pending brightness update must still run full settle. */
	{
		struct iomfb_transaction bl_tx = {};
		u64 bl_nits = 0;
		u8 bl_update = 0;
		bool bl_done;

		dcp->brightness.maximum = 500;
		dcp->backlight.state.ready = true;
		dcp->backlight.state.level_q16 = 250 * DCP_BL_NIT;
		dcp->backlight.state.target = 250;
		dcp->backlight.state.actual_q16 = 200 * DCP_BL_NIT;
		dcp->backlight.state.dirty = true;
		dcp->iomfb.active = &bl_tx;

		iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
					 false, subzone, damage_px,
					 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
		KUNIT_EXPECT_TRUE(test, dcp->v27_blm_pending_skip);
		mutex_lock(&dcp->iomfb.lock);
		KUNIT_EXPECT_TRUE(test, iomfb_apply_backlight_v27(dcp, req,
								  &bl_update,
								  &bl_nits));
		mutex_unlock(&dcp->iomfb.lock);
		KUNIT_EXPECT_EQ(test, bl_update, (u8)1);
		KUNIT_EXPECT_FALSE(test, dcp->v27_blm_pending_skip);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_skipped_area, 0U);
		iomfb_v27_blm_on_displayed(dcp);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem,
				DCP_V27_PCC_STABILITY_THRESHOLD);
		bl_done = dcp_backlight_complete(dcp, bl_tx.backlight.sequence,
						 true);
		dcp->iomfb.active = NULL;
		KUNIT_ASSERT_TRUE(test, bl_done);
		dcp->backlight.state.ready = false;
		dcp->brightness.maximum = 0;
		cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
		spin_lock_irqsave(&dcp->v27_idle_lock, flags);
		dcp->v27_blm_rem = 0;
		spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	}

	/* Shape & boundary checks: <= 128x64 and <= 3072 px; > 128 px wide rejected. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, widget_clip,
				ARRAY_SIZE(widget_clip));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							    &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, 2000U);

	v27_blm_set_damage_blob(test, &t->drm, &new_ps, exact_3072_clip,
				ARRAY_SIZE(exact_3072_clip));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							    &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, DCP_V27_BLM_SUBZONE_DAMAGE_PX);

	v27_blm_set_damage_blob(test, &t->drm, &new_ps, full_width_line_clip,
				ARRAY_SIZE(full_width_line_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, wide_129_clip,
				ARRAY_SIZE(wide_129_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, tall_65_clip,
				ARRAY_SIZE(tall_65_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));

	v27_blm_set_damage_blob(test, &t->drm, &new_ps, clamped_small_clip,
				ARRAY_SIZE(clamped_small_clip));
	KUNIT_EXPECT_TRUE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							    &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, 100U);

	/* Huge overflow-hazard clip clamps to FB bounds and triggers full settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, huge_clip,
				ARRAY_SIZE(huge_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));

	/* Viewport scroll with tiny clip must trigger full settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, caret_clip,
				ARRAY_SIZE(caret_clip));
	new_ps.src_y = 1 << 16;
	new_ps.src = DRM_RECT_INIT(0, 1 << 16, 2560 << 16, 1665 << 16);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	new_ps.src_y = 0;
	new_ps.src = old_ps.src;

	/* Cumulative tiny clips: 6 x 512 px (3072 px) stays skipped, 7th forces full settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, step_512_clip,
				ARRAY_SIZE(step_512_clip));
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_ASSERT_TRUE(test, subzone);
	KUNIT_ASSERT_EQ(test, damage_px, 512U);
	for (i = 1; i <= 6; i++) {
		iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
					 false, subzone, damage_px,
					 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
		iomfb_v27_blm_on_displayed(dcp);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, 0U);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_skipped_area, i * 512U);
	}
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, caret_clip,
				ARRAY_SIZE(caret_clip));
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_ASSERT_TRUE(test, subzone);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_skipped_area, 0U);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* Dropped/-EAGAIN primary commit forces full settle on the next tiny clip. */
	WRITE_ONCE(dcp->iomfb.presentation_paused, true);
	iomfb_queue_atomic(dcp, &t->crtc.base, NULL, 0, false, 0, false);
	WRITE_ONCE(dcp->iomfb.presentation_paused, false);
	flush_work(&dcp->vblank_wq);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
	/*
	 * A kick (e.g. brightness/non-primary replay) only re-settles stale
	 * v27_blm_fb and must NOT clear v27_blm_needs_full_settle.
	 */
	iomfb_v27_blm_kick(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	/* Next tiny clip after the kicked stale frame converged must still full-settle. */
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_needs_full_settle);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/*
	 * Older in-flight or queued commit completing after a newer commit was
	 * dropped must not clear v27_blm_needs_full_settle.
	 */
	{
		u64 old_gen = iomfb_v27_blm_dirty_gen(dcp);

		/* Commit 1 (old_gen) is presented in-flight before Commit 2 is dropped. */
		iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
					 false, false, 0, old_gen,
					 &t->replay_fb, req);
		/* Commit 2 is dropped, bumping v27_blm_dirty_gen to old_gen + 1. */
		iomfb_v27_blm_mark_dirty(dcp);
		KUNIT_EXPECT_EQ(test, iomfb_v27_blm_dirty_gen(dcp), old_gen + 1);
		KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
		/* Older Commit 1 finishes displaying: must keep needs_full_settle set. */
		iomfb_v27_blm_on_displayed(dcp);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem,
				DCP_V27_PCC_STABILITY_THRESHOLD);
		KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
		cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
		spin_lock_irqsave(&dcp->v27_idle_lock, flags);
		dcp->v27_blm_rem = 0;
		spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
		/* Stale queued commit with old_gen also refuses skip and keeps dirty. */
		iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
					 false, subzone, damage_px, old_gen,
					 &t->replay_fb, req);
		iomfb_v27_blm_on_displayed(dcp);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem,
				DCP_V27_PCC_STABILITY_THRESHOLD);
		KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
		cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
		spin_lock_irqsave(&dcp->v27_idle_lock, flags);
		dcp->v27_blm_rem = 0;
		spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
		/* Commit 3 (current dirty_gen) forces full settle and clears dirty on display. */
		iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
					 false, subzone, damage_px,
					 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
		iomfb_v27_blm_on_displayed(dcp);
		KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem,
				DCP_V27_PCC_STABILITY_THRESHOLD);
		KUNIT_EXPECT_FALSE(test, dcp->v27_blm_needs_full_settle);
		cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
		spin_lock_irqsave(&dcp->v27_idle_lock, flags);
		dcp->v27_blm_rem = 0;
		spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	}

	/* (b) Missing fb_damage_clips arms full 9-swap settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, NULL, 0);
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_EXPECT_FALSE(test, subzone);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* (c) Large 200x200 popup arms full 9-swap settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, popup_clip,
				ARRAY_SIZE(popup_clip));
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_EXPECT_FALSE(test, subzone);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* (d) Multiple small clips summing to 3073 px (> 3072) arms full 9-swap settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, multi_over_clips,
				ARRAY_SIZE(multi_over_clips));
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_EXPECT_FALSE(test, subzone);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* Empty, inverted, or out-of-bounds clips must not yield a 0-px skip. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, empty_clip,
				ARRAY_SIZE(empty_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, 0U);
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, inverted_clip,
				ARRAY_SIZE(inverted_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, 0U);
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, oob_clip,
				ARRAY_SIZE(oob_clip));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	KUNIT_EXPECT_EQ(test, damage_px, 0U);

	/* Sub-pixel (zero integer) source or non-positive dst extent must be rejected. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, caret_clip,
				ARRAY_SIZE(caret_clip));
	old_ps.src = DRM_RECT_INIT(0, 0, 1, 1664 << 16);
	new_ps.src = old_ps.src;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	old_ps.src = DRM_RECT_INIT(0, 0, 2560 << 16, 1664 << 16);
	new_ps.src = old_ps.src;
	old_ps.dst = DRM_RECT_INIT(0, 0, 0, 1664);
	new_ps.dst = old_ps.dst;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	old_ps.dst = DRM_RECT_INIT(0, 0, 2560, 1664);
	new_ps.dst = old_ps.dst;

	/* DCP hardware mode upscaling (dst_rect > src_rect) forces full settle. */
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_ASSERT_TRUE(test, subzone);
	req->swap.src_rect[0] = v27_test_rect;
	req->swap.dst_rect[0] = (struct dcp_rect){ .w = 128, .h = 128 };
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	/* Even once converged at upscaled geometry, sub-zone clip still forces full settle. */
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	req->swap.dst_rect[0] = v27_test_rect;
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, false, 0,
				 iomfb_v27_blm_dirty_gen(dcp), &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 0;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);

	/* (e) color_mgmt_changed == true with tiny clip arms full 9-swap settle. */
	v27_blm_set_damage_blob(test, &t->drm, &new_ps, caret_clip,
				ARRAY_SIZE(caret_clip));
	cs.color_mgmt_changed = true;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps,
							     &damage_px));
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 true, true, 40,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	cs.color_mgmt_changed = false;
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);

	/* (f) Unconverged v27_blm_rem == 3 with tiny clip continues settling. */
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_rem = 3;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	subzone = iomfb_v27_damage_is_subzone(&cs, &old_ps, &new_ps, &damage_px);
	KUNIT_ASSERT_TRUE(test, subzone);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), &t->replay_fb, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	v27_replay_drive_submit(t);
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_next = jiffies + 60 * HZ;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	KUNIT_EXPECT_TRUE(test,
			  iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_swaps, 1ULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD - 1);

	/* Aborted settle sets needs_full_settle so the next tiny clip cannot skip. */
	t->reject_submit_ret = 5;
	spin_lock_irqsave(&dcp->v27_idle_lock, flags);
	dcp->v27_blm_next = jiffies;
	spin_unlock_irqrestore(&dcp->v27_idle_lock, flags);
	v27_replay_drive_submit(t);
	t->reject_submit_ret = 0;
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, 0U);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_needs_full_settle);
	iomfb_v27_flush_idle_blm(dcp, &cs.mode, &cs.adjusted_mode, true,
				 false, subzone, damage_px,
				 iomfb_v27_blm_dirty_gen(dcp), fb2, req);
	iomfb_v27_blm_on_displayed(dcp);
	KUNIT_EXPECT_EQ(test, dcp->v27_blm_rem, DCP_V27_PCC_STABILITY_THRESHOLD);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_needs_full_settle);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);

	v27_blm_set_damage_blob(test, &t->drm, &new_ps, NULL, 0);
	iomfb_v27_idle_cache_cancel(dcp);
	drm_framebuffer_put(&t->replay_fb);
	KUNIT_EXPECT_EQ(test, t->replay_freed, 1U);
}

static void v27_idle_cache_disable_prc_gating_test(struct kunit *test)
{
	const struct dcp_method_entry *m272 = iomfb_v27_methods("27.2.0");
	const struct dcp_method_entry *m272_h17p =
		iomfb_v27_variant_methods("27.2.0", DCP_V27_VARIANT_H17P);
	const struct dcp_method_entry *m270 = iomfb_v27_methods("27.0.0");
	const struct dcp_method_entry *m273 = iomfb_v27_methods("27.3.0");
	struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, dcp);
	KUNIT_ASSERT_NOT_NULL(test, m272);
	KUNIT_ASSERT_NOT_NULL(test, m272_h17p);
	KUNIT_ASSERT_NOT_NULL(test, m270);
	KUNIT_ASSERT_NOT_NULL(test, m273);

	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_idle_cache = true;
	dcp->main_display = true;
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->panel.width_mm = 345;
	dcp->panel.has_mini_led = true;
	dcp->v27_methods = m272;

	/* Property id lookup is restricted to builds where 114 is verified. */
	KUNIT_EXPECT_EQ(test, iomfb_v27_prc_property(m272), 114U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_prc_property(m272_h17p), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_prc_property(m270), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_prc_property(m273), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_prc_property(NULL), 0U);

	/* So is the dither's. */
	KUNIT_EXPECT_EQ(test, iomfb_v27_dither_property(m272), 31U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_dither_property(m272_h17p), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_dither_property(m270), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_dither_property(m273), 0U);
	KUNIT_EXPECT_EQ(test, iomfb_v27_dither_property(NULL), 0U);

	/* Fallback path when no calibration has been uploaded. */
	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_supported(dcp));
	{
		u32 prop_id = 0, val = 99;

		KUNIT_EXPECT_TRUE(test,
				  dcp_v27_prc_poweron_update(dcp, &prop_id, &val));
		KUNIT_EXPECT_EQ(test, prop_id, 114U);
		KUNIT_EXPECT_EQ(test, val, 0U);
	}

	/* Once calibration is uploaded after prior disable, power-on re-enables PRC. */
	dcp->prc_cal_uploaded = true;
	dcp->prc_disabled_in_fw = true;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_supported(dcp));
	{
		u32 prop_id = 0, val = 99;

		KUNIT_EXPECT_TRUE(test,
				  dcp_v27_prc_poweron_update(dcp, &prop_id, &val));
		KUNIT_EXPECT_EQ(test, prop_id, 114U);
		KUNIT_EXPECT_EQ(test, val, 1U);
	}
	/* Once PRC is active in firmware, no further power-on A352 is needed. */
	dcp->prc_disabled_in_fw = false;
	{
		u32 prop_id = 0, val = 99;

		KUNIT_EXPECT_FALSE(test,
				   dcp_v27_prc_poweron_update(dcp, &prop_id, &val));
	}
	dcp->prc_cal_uploaded = false;

	dcp->panel.has_mini_led = false;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_supported(dcp));
	dcp->panel.has_mini_led = true;

	dcp->hw.v27_idle_cache = false;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_supported(dcp));
	dcp->hw.v27_idle_cache = true;

	dcp->external = true;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	dcp->external = false;

	/* Builds without verified PRC property id neither clear it nor claim replay without cal. */
	dcp->v27_methods = m270;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_supported(dcp));

	dcp->v27_methods = m273;
	KUNIT_EXPECT_FALSE(test, dcp_v27_prc_cal_needed(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_supported(dcp));
	dcp->v27_methods = m272;

	dcp->fw_compat = DCP_FIRMWARE_H17P;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_disable_prc(dcp));
}

static void v27_prc_write_chunk(u8 *dst, u32 ver_major, u16 temp, u16 dur,
				u16 bl, u16 pol, u16 skip_flag, u16 seed)
{
	u32 words = ver_major == 1 ? 392 : 393;
	u8 *lut;

	put_unaligned_le32(0x20505243U, dst);
	put_unaligned_le32(ver_major << 16, dst + 4);
	put_unaligned_le32(words, dst + 8);
	if (ver_major == 1) {
		put_unaligned_le16(temp, dst + 12);
		put_unaligned_le16(dur, dst + 14);
		put_unaligned_le16(bl, dst + 16);
		put_unaligned_le16(pol, dst + 18);
		lut = dst + 20;
	} else {
		put_unaligned_le16(0, dst + 12);
		put_unaligned_le16(temp, dst + 14);
		put_unaligned_le16(dur, dst + 16);
		put_unaligned_le16(bl, dst + 18);
		put_unaligned_le16(pol, dst + 20);
		put_unaligned_le16(skip_flag, dst + 22);
		lut = dst + 24;
	}
	for (u32 ch = 0; ch < DCP_PRC_LUT_CHANNELS; ch++) {
		for (u32 i = 0; i < DCP_PRC_LUT_ENTRIES; i++)
			put_unaligned_le16(seed + ch * 1000 + i,
					   lut + (ch * 258 + i) * 2);
		/* Trailing pad word stripped on wire. */
		put_unaligned_le16(0xbeef, lut + (ch * 258 + 257) * 2);
	}
}

static size_t v27_prc_der_len(u8 *dst, size_t len)
{
	if (len < 0x80) {
		dst[0] = len;
		return 1;
	}
	if (len <= 0xff) {
		dst[0] = 0x81;
		dst[1] = len;
		return 2;
	}
	dst[0] = 0x82;
	dst[1] = len >> 8;
	dst[2] = len & 0xff;
	return 3;
}

static void v27_prc_cal_parse_test(struct kunit *test)
{
	const size_t chunk_sz = 393 * 4;
	const size_t lcda_sz = 12 + 5 * chunk_sz;
	u8 *lcda, *env;
	struct dcp_prc_cal *cal = NULL;
	struct dcp_iomfb_set_block_req *req;
	size_t off, im4p_len, img4_len;

	lcda = kunit_kzalloc(test, lcda_sz, GFP_KERNEL);
	req = kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lcda);
	KUNIT_ASSERT_NOT_NULL(test, req);

	put_unaligned_le32(0x4144434cU, lcda);
	put_unaligned_le32(0x00030000U, lcda + 4);
	put_unaligned_le32(lcda_sz / 4, lcda + 8);
	/* Unsorted 2x1x2x1 grid plus one skipped v2 chunk. */
	v27_prc_write_chunk(lcda + 12 + 0 * chunk_sz, 2, 300, 4, 100, 1, 0, 10);
	v27_prc_write_chunk(lcda + 12 + 1 * chunk_sz, 2, 200, 2, 100, 1, 0, 20);
	v27_prc_write_chunk(lcda + 12 + 2 * chunk_sz, 2, 300, 2, 100, 1, 0, 30);
	v27_prc_write_chunk(lcda + 12 + 3 * chunk_sz, 2, 200, 4, 100, 1, 0, 40);
	v27_prc_write_chunk(lcda + 12 + 4 * chunk_sz, 2, 999, 9, 100, 1, 1, 50);

	/* Raw LCDA payload. */
	KUNIT_ASSERT_EQ(test, dcp_prc_cal_parse(lcda, lcda_sz, &cal), 0);
	KUNIT_ASSERT_NOT_NULL(test, cal);
	KUNIT_EXPECT_EQ(test, cal->nr_luts, 4U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.version), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.temp_cnt), 2U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.temperatures[0]), 200U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.temperatures[1]), 300U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.bl_cnt), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.backlight_levels[0]), 100U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.dur_cnt), 2U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.durations[0]), 2U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.durations[1]), 4U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->config.polarity_cnt), 1U);

	/* First entry is (temp=300->idx 1, dur=4->idx 1, bl=100->idx 0, pol=1). */
	dcp_prc_cal_fill_config_req(cal, req);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(req->args.block_type),
			DCP_IOMFB_BLOCK_PRC_CONFIG);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(req->args.param_count), 0U);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->data_size), 0x134ULL);

	dcp_prc_cal_fill_lut_req(cal, 0, req);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(req->args.block_type),
			DCP_IOMFB_BLOCK_PRC_LUTS);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(req->args.param_count), 5U);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->args.params[0]), 0ULL);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->args.params[1]), 1ULL);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->args.params[2]), 1ULL);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->args.params[3]), 0ULL);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->args.params[4]), 1ULL);
	KUNIT_EXPECT_EQ(test, le64_to_cpu(req->data_size), 0x60cULL);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(cal->luts[0].wire.version), 2U);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(cal->luts[0].wire.lut[0][0]), 10);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(cal->luts[0].wire.lut[2][256]),
			10 + 2000 + 256);
	kvfree(cal);
	cal = NULL;

	/* IMG4 -> IM4P -> ADCL DER wrapper. */
	im4p_len = (2 + 4) + (2 + 4) + (2 + 3) + (1 + 3 + lcda_sz);
	img4_len = (2 + 4) + (1 + 3 + im4p_len);
	env = kunit_kzalloc(test, 1 + 3 + img4_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	off = 0;
	env[off++] = 0x30;
	off += v27_prc_der_len(env + off, img4_len);
	memcpy(env + off, "\x16\x04IMG4", 6);
	off += 6;
	env[off++] = 0x30;
	off += v27_prc_der_len(env + off, im4p_len);
	memcpy(env + off, "\x16\x04" "IM4P" "\x16\x04" "ADCL" "\x16\x03" "1.0", 17);
	off += 17;
	env[off++] = 0x04;
	off += v27_prc_der_len(env + off, lcda_sz);
	memcpy(env + off, lcda, lcda_sz);
	off += lcda_sz;

	KUNIT_ASSERT_EQ(test, dcp_prc_cal_parse(env, off, &cal), 0);
	KUNIT_EXPECT_EQ(test, cal->nr_luts, 4U);
	kvfree(cal);
	cal = NULL;

	/* Truncated DER or incomplete grid is rejected cleanly. */
	KUNIT_EXPECT_LT(test, dcp_prc_cal_parse(env, off - 5, &cal), 0);
	KUNIT_EXPECT_NULL(test, cal);
	/* Corrupt chunk 3 into a duplicate of chunk 0 -> rejected. */
	v27_prc_write_chunk(lcda + 12 + 3 * chunk_sz, 2, 300, 4, 100, 1, 0, 40);
	KUNIT_EXPECT_LT(test, dcp_prc_cal_parse(lcda, lcda_sz, &cal), 0);
	KUNIT_EXPECT_NULL(test, cal);
}

struct v27_prc_upload_ctx {
	struct apple_dcp dcp;
	unsigned int calls;
	u32 reply_status;
	bool unwind;
};

static void v27_prc_upload_test_push(struct apple_dcp *dcp,
				     const struct dcp_method_entry *call,
				     dcp_callback_t cb, void *cookie)
{
	struct v27_prc_upload_ctx *ctx =
		container_of(dcp, struct v27_prc_upload_ctx, dcp);
	__le32 reply = cpu_to_le32(ctx->reply_status);

	ctx->calls++;
	if (cb)
		cb(dcp, ctx->unwind ? NULL : &reply, cookie);
}

static void v27_prc_upload_test_exit(void *data)
{
	struct v27_prc_upload_ctx *ctx = data;

	iomfb_queue_stop(&ctx->dcp);
}

static void v27_prc_restart_and_dpms_guard_test(struct kunit *test)
{
	struct v27_prc_upload_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	struct dcp_prc_cal *cal;
	struct apple_dcp *dcp;
	struct device *dev;
	u32 prop_id = 0, val = 99;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	cal = kunit_kzalloc(test, struct_size(cal, luts, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cal);
	cal->nr_luts = 1;

	dcp = &ctx->dcp;
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_idle_cache = true;
	dcp->main_display = true;
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->panel.width_mm = 345;
	dcp->panel.has_mini_led = true;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->prc_cal = cal;
	mutex_init(&dcp->s2r_prewarm_lock);
	mutex_init(&dcp->prc_cal_lock);
	v27_test_queue_init(dcp);
	dcp->test_push = v27_prc_upload_test_push;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_prc_upload_test_exit, ctx), 0);

	/* Background upload skips with -EAGAIN across DPMS off / sleep / fw-down states. */
	dcp->v27_dpms_soft_off = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EAGAIN);
	dcp->v27_dpms_soft_off = false;

	dcp->dpms_powered_off = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EAGAIN);
	dcp->dpms_powered_off = false;

	dcp->s2r_fw_down = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EAGAIN);
	dcp->s2r_fw_down = false;

	dcp->v27_dpms_pm_suspend = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EAGAIN);
	dcp->v27_dpms_pm_suspend = false;

	dcp->sleep_v27_closed = DCP_V27_TX_PANEL_OPEN;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EAGAIN);
	dcp->sleep_v27_closed = DCP_V27_TX_LIVE;
	KUNIT_EXPECT_EQ(test, ctx->calls, 0U);
	KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);

	/* Failed upload (non-zero status or unwound) keeps prc_cal_uploaded false for retry. */
	ctx->reply_status = 1;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EREMOTEIO);
	KUNIT_EXPECT_EQ(test, ctx->calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);

	ctx->reply_status = 0;
	ctx->unwind = true;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), -EIO);
	KUNIT_EXPECT_EQ(test, ctx->calls, 2U);
	KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);

	/* Retry succeeds once firmware answers 0, sending config + 1 LUT. */
	ctx->unwind = false;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal(dcp), 0);
	KUNIT_EXPECT_EQ(test, ctx->calls, 4U);
	KUNIT_EXPECT_TRUE(test, dcp->prc_cal_uploaded);

	/* Warm restart clears uploaded + disabled flags so wake must re-upload or disable PRC. */
	dcp->prc_disabled_in_fw = true;
	iomfb_v27_prc_restarted(dcp);
	KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);
	KUNIT_EXPECT_FALSE(test, dcp->prc_disabled_in_fw);
	KUNIT_EXPECT_TRUE(test, dcp_v27_prc_poweron_update(dcp, &prop_id, &val));
	KUNIT_EXPECT_EQ(test, prop_id, 114U);
	KUNIT_EXPECT_EQ(test, val, 0U);

	/* Wake-path re-upload succeeds even while sleep_v27_closed == DCP_V27_TX_PANEL_OPEN. */
	dcp->sleep_v27_closed = DCP_V27_TX_PANEL_OPEN;
	KUNIT_EXPECT_EQ(test, dcp_v27_upload_prc_cal_locked(dcp, true), 0);
	KUNIT_EXPECT_EQ(test, ctx->calls, 6U);
	KUNIT_EXPECT_TRUE(test, dcp->prc_cal_uploaded);
	KUNIT_EXPECT_FALSE(test, dcp_v27_prc_poweron_update(dcp, &prop_id, &val));
}

struct v27_prc_s2r_ctx {
	struct apple_dcp dcp;
	unsigned int a119_calls;
	unsigned int a352_calls;
	unsigned int a473_calls;
	unsigned int a119_before_a473;
	unsigned int a352_before_a473;
	u32 a119_reply_status;
};

static void v27_prc_s2r_test_push(struct apple_dcp *dcp,
				  const struct dcp_method_entry *call,
				  dcp_callback_t cb, void *cookie)
{
	struct v27_prc_s2r_ctx *ctx =
		container_of(dcp, struct v27_prc_s2r_ctx, dcp);
	u8 reply[16] = {};

	if (call == &dcp->v27_methods[dcpep_v27_set_block_a119]) {
		ctx->a119_calls++;
		if (!ctx->a473_calls)
			ctx->a119_before_a473++;
		put_unaligned_le32(ctx->a119_reply_status, reply);
	} else if (call == &dcp->v27_methods[dcpep_pipe_set_352]) {
		ctx->a352_calls++;
		if (!ctx->a473_calls)
			ctx->a352_before_a473++;
	} else if (call == &dcp->v27_methods[dcpep_set_power_state]) {
		ctx->a473_calls++;
		put_unaligned_le64(1, reply);
	}

	if (cb)
		cb(dcp, reply, cookie);
}

static void v27_prc_s2r_test_exit(void *data)
{
	struct v27_prc_s2r_ctx *ctx = data;

	iomfb_queue_stop(&ctx->dcp);
}

/*
 * Verify that iomfb_s2r_power_v27(on=true) re-uploads parsed PRC calibration
 * before DCP_S2R_A352_PRC / A473(1) across DPMS/S2R warm restarts (matching
 * T6041 dcp_t6041_display_poweron()), re-enables property 114 when calibration
 * was uploaded after an earlier uncalibrated boot, and falls back to disabling
 * property 114 only when A119 upload fails.
 */
static void v27_prc_s2r_power_wake_test(struct kunit *test)
{
	struct v27_prc_s2r_ctx *ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	struct dcp_prc_cal *cal;
	struct apple_dcp *dcp;
	struct device *dev;

	KUNIT_ASSERT_NOT_NULL(test, ctx);
	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	cal = kunit_kzalloc(test, struct_size(cal, luts, 2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cal);
	cal->nr_luts = 2;

	dcp = &ctx->dcp;
	dcp->dev = dev;
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
	dcp->hw.v27_idle_cache = true;
	dcp->main_display = true;
	dcp->connector_type = DRM_MODE_CONNECTOR_eDP;
	dcp->panel.width_mm = 345;
	dcp->panel.has_mini_led = true;
	dcp->v27_methods = iomfb_v27_methods("27.2.0");
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_methods);
	dcp->prc_cal = cal;
	dcp->prc_cal_uploaded = true;
	mutex_init(&dcp->s2r_prewarm_lock);
	mutex_init(&dcp->prc_cal_lock);
	v27_test_queue_init(dcp);
	dcp->test_push = v27_prc_s2r_test_push;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_prc_s2r_test_exit, ctx), 0);

	/* Power-off never uploads PRC or touches property 114. */
	KUNIT_EXPECT_EQ(test, iomfb_s2r_power_v27(dcp, false, true, false), 0);
	KUNIT_EXPECT_EQ(test, ctx->a119_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->a352_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->a473_calls, 1U);

	/*
	 * Two consecutive DPMS/S2R warm-restart + power-on cycles must each
	 * re-upload config + 2 LUTs before A473(1) without sending A352(114, 0),
	 * keeping prc_cal=1 (prc_cal_uploaded && !prc_disabled_in_fw).
	 */
	for (unsigned int cycle = 0; cycle < 2; cycle++) {
		ctx->a119_calls = 0;
		ctx->a352_calls = 0;
		ctx->a473_calls = 0;
		ctx->a119_before_a473 = 0;
		ctx->a352_before_a473 = 0;

		iomfb_v27_prc_restarted(dcp);
		KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);
		KUNIT_EXPECT_EQ(test, iomfb_s2r_power_v27(dcp, true, true, true), 0);
		KUNIT_EXPECT_EQ(test, ctx->a119_calls, 3U);
		KUNIT_EXPECT_EQ(test, ctx->a119_before_a473, 3U);
		KUNIT_EXPECT_EQ(test, ctx->a352_calls, 0U);
		KUNIT_EXPECT_EQ(test, ctx->a473_calls, 1U);
		KUNIT_EXPECT_TRUE(test, dcp->prc_cal_uploaded);
		KUNIT_EXPECT_FALSE(test, dcp->prc_disabled_in_fw);
	}

	/*
	 * Running firmware with PRC previously disabled (deferred rootfs load)
	 * uploads LUTs and re-enables property 114 before A473(1).
	 */
	ctx->a119_calls = 0;
	ctx->a352_calls = 0;
	ctx->a473_calls = 0;
	ctx->a119_before_a473 = 0;
	ctx->a352_before_a473 = 0;
	dcp->prc_cal_uploaded = false;
	dcp->prc_disabled_in_fw = true;
	KUNIT_EXPECT_EQ(test, iomfb_s2r_power_v27(dcp, true, true, true), 0);
	KUNIT_EXPECT_EQ(test, ctx->a119_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx->a119_before_a473, 3U);
	KUNIT_EXPECT_EQ(test, ctx->a352_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a352_before_a473, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a473_calls, 1U);
	KUNIT_EXPECT_TRUE(test, dcp->prc_cal_uploaded);
	KUNIT_EXPECT_FALSE(test, dcp->prc_disabled_in_fw);

	/*
	 * Failed A119 upload after warm restart falls back to A352(114, 0)
	 * before A473(1) so uncalibrated idle cache still works.
	 */
	ctx->a119_calls = 0;
	ctx->a352_calls = 0;
	ctx->a473_calls = 0;
	ctx->a119_before_a473 = 0;
	ctx->a352_before_a473 = 0;
	ctx->a119_reply_status = 1;
	iomfb_v27_prc_restarted(dcp);
	KUNIT_EXPECT_EQ(test, iomfb_s2r_power_v27(dcp, true, true, true), 0);
	KUNIT_EXPECT_EQ(test, ctx->a119_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a352_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a352_before_a473, 1U);
	KUNIT_EXPECT_EQ(test, ctx->a473_calls, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->prc_cal_uploaded);
	KUNIT_EXPECT_TRUE(test, dcp->prc_disabled_in_fw);
}

/*
 * A firmware 27 pipe only advertises a cursor plane when an 8-bit XRGB/XBGR
 * primary cannot have its X byte blended as alpha by the second surface:
 * either the primary offers alpha-only formats or the DCP sends the verified
 * opaque-X property.
 */
static void v27_cursor_plane_opaque_x_test(struct kunit *test)
{
	DECLARE_BITMAP(surfaces, DCP_MAX_PLANES);
	struct apple_dcp *dcp;
	struct device *dev;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	bitmap_zero(surfaces, DCP_MAX_PLANES);
	set_bit(0, surfaces);
	set_bit(1, surfaces);

	/* Verified 27.2 panel with alpha-only match data (T8142/T6041): allowed. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* T6030, T6050 and T8132 keep XRGB and send opaque-X on 27.2. */
	dcp->hw.fw27_xrgb_x_alpha = true;
	dcp_set_xrgb_alpha(dcp, dcp->fw_compat);
	KUNIT_EXPECT_FALSE(test, dcp->xrgb_alpha_only);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* Unverified 27.0 panel with alpha-only primary: allowed (no XRGB offered). */
	dcp = v27_opaque_x_dcp(test, "27.0.0", DCP_IOMFB_METHODS_DEFAULT);
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* Unverified 27.0 panel offering XRGB (T6050 on unverified build): withheld. */
	dcp->xrgb_alpha_only = false;
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* 27.2 panel offering XRGB without opaque-X (T8112): withheld. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->xrgb_alpha_only = false;
	dcp->xrgb_x_alpha = false;
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* 27.2 external pipe offering XRGB without opaque-X (J604/T6050 ext): withheld. */
	dcp->panel_identity = NULL;
	dcp->hw.external_processor = true;
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* 27.2 external pipe keeping XRGB with opaque-X (T8142 ext): allowed on 27.2 only. */
	dcp->hw.fw27_xrgb_x_alpha = true;
	dcp_set_xrgb_alpha(dcp, dcp->fw_compat);
	KUNIT_EXPECT_FALSE(test, dcp->xrgb_alpha_only);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_FALSE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));
	dcp->v27_methods = iomfb_v27_methods("27.2.0");

	/* 27.2 external pipe with alpha-only primary (T6041 ext): allowed. */
	dcp->xrgb_alpha_only = true;
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));

	/* Existing DT layout and indicator ordering guards still hold. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->iomfb_surfaces_synth = true;
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));
	dcp->iomfb_surfaces_synth = false;
	dcp->camera_ind.has_surf = true;
	dcp->camera_ind.surf = 1;
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));
	dcp->camera_ind.surf = 2;
	KUNIT_EXPECT_TRUE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 1));
	clear_bit(1, surfaces);
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 0));
}

struct v27_overlay_test {
	struct drm_device drm;
	struct apple_dcp *dcp;
	struct platform_device *pdev;
	struct drm_plane *primary, *overlay;
	struct drm_crtc *crtc;
	struct drm_display_mode *mode;
	struct drm_gem_dma_object obj;
	struct drm_framebuffer xr24, xb24, ar24, xr30;
};

/* No route is under test, so no connector: only the planes and the CRTC. */
static int v27_overlay_atomic_check(struct drm_device *drm,
				    struct drm_atomic_commit *state)
{
	return drm_atomic_helper_check_planes(drm, state);
}

static const struct drm_mode_config_funcs v27_overlay_mode_config_funcs = {
	.atomic_check = v27_overlay_atomic_check,
};

static const struct drm_crtc_helper_funcs v27_overlay_crtc_helpers = {
	.atomic_check = dcp_crtc_atomic_check,
};

static void v27_overlay_fb_destroy(struct drm_framebuffer *fb)
{
	drm_framebuffer_cleanup(fb);
}

static const struct drm_framebuffer_funcs v27_overlay_fb_funcs = {
	.destroy = v27_overlay_fb_destroy,
};

static void v27_overlay_fb_put(void *fb)
{
	drm_framebuffer_put(fb);
}

static void v27_overlay_fb_init(struct kunit *test, struct v27_overlay_test *t,
				struct drm_framebuffer *fb, u32 format)
{
	fb->dev = &t->drm;
	fb->format = drm_format_info(format);
	fb->width = t->mode->hdisplay;
	fb->height = t->mode->vdisplay;
	fb->pitches[0] = t->mode->hdisplay * 4;
	fb->modifier = DRM_FORMAT_MOD_LINEAR;
	fb->obj[0] = &t->obj.base;
	KUNIT_ASSERT_EQ(test, drm_framebuffer_init(&t->drm, fb, &v27_overlay_fb_funcs), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, v27_overlay_fb_put, fb), 0);
}

static struct v27_overlay_test *v27_overlay_init(struct kunit *test)
{
	struct v27_overlay_test *t;
	struct apple_crtc *crtc;
	struct drm_device *drm;
	struct device *dev;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t = drm_kunit_helper_alloc_drm_device(test, dev, struct v27_overlay_test, drm,
					      DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t);
	drm = &t->drm;
	drm->mode_config.funcs = &v27_overlay_mode_config_funcs;

	t->pdev = kunit_platform_device_alloc(test, "dcp-v27-overlay", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, t->pdev), 0);

	/* As apple_probe_per_dcp() makes them for a pipe that offers XRGB. */
	t->primary = apple_plane_init(drm, 1, 0, true, true, false, false,
				      DRM_PLANE_TYPE_PRIMARY, true, true, false, true);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->primary);
	t->overlay = apple_plane_init(drm, 1, 1, true, true, false, false,
				      DRM_PLANE_TYPE_OVERLAY, true, true, false, true);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->overlay);
	crtc = drmm_kzalloc(drm, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, crtc);
	crtc->dcp = t->pdev;
	t->crtc = &crtc->base;
	KUNIT_ASSERT_EQ(test, drmm_crtc_init_with_planes(drm, t->crtc, t->primary, NULL,
							 &v27_dirtyfb_crtc_funcs, NULL), 0);
	drm_crtc_helper_add(t->crtc, &v27_overlay_crtc_helpers);
	drm_mode_config_reset(drm);

	t->mode = drm_kunit_display_mode_from_cea_vic(test, drm, 16);
	KUNIT_ASSERT_NOT_NULL(test, t->mode);
	t->obj.base.dev = drm;
	t->obj.base.size = t->mode->hdisplay * 4 * t->mode->vdisplay;
	v27_overlay_fb_init(test, t, &t->xr24, DRM_FORMAT_XRGB8888);
	v27_overlay_fb_init(test, t, &t->xb24, DRM_FORMAT_XBGR8888);
	v27_overlay_fb_init(test, t, &t->ar24, DRM_FORMAT_ARGB8888);
	v27_overlay_fb_init(test, t, &t->xr30, DRM_FORMAT_XRGB2101010);
	return t;
}

/* The planes a commit has; the ones it leaves out keep their state. */
#define V27_PRIMARY	BIT(0)
#define V27_OVERLAY	BIT(1)

static int v27_overlay_set(struct drm_atomic_commit *state, struct v27_overlay_test *t,
			   struct drm_plane *plane, struct drm_framebuffer *fb, u32 w, u32 h)
{
	struct drm_plane_state *plane_state = drm_atomic_get_plane_state(state, plane);
	int ret;

	if (IS_ERR(plane_state))
		return PTR_ERR(plane_state);
	ret = drm_atomic_set_crtc_for_plane(plane_state, fb ? t->crtc : NULL);
	if (ret)
		return ret;
	drm_atomic_set_fb_for_plane(plane_state, fb);
	plane_state->crtc_w = fb ? w : 0;
	plane_state->crtc_h = fb ? h : 0;
	plane_state->src_w = plane_state->crtc_w << 16;
	plane_state->src_h = plane_state->crtc_h << 16;
	return 0;
}

/*
 * What a commit of the planes in @planes gets. An accepted one with @keep
 * becomes the state the next one starts from, with no hardware commit.
 */
static int v27_overlay_try(struct v27_overlay_test *t, struct apple_dcp *dcp,
			   unsigned int planes, struct drm_framebuffer *primary,
			   struct drm_framebuffer *overlay, bool keep)
{
	struct drm_modeset_acquire_ctx ctx;
	struct drm_crtc_state *crtc_state;
	struct drm_atomic_commit *state;
	int ret;

	platform_set_drvdata(t->pdev, dcp);
	drm_modeset_acquire_init(&ctx, 0);
	state = drm_atomic_commit_alloc(&t->drm);
	if (!state) {
		ret = -ENOMEM;
		goto out;
	}
	state->acquire_ctx = &ctx;
retry:
	crtc_state = drm_atomic_get_crtc_state(state, t->crtc);
	ret = PTR_ERR_OR_ZERO(crtc_state);
	if (!ret)
		ret = drm_atomic_set_mode_for_crtc(crtc_state, t->mode);
	if (!ret) {
		crtc_state->active = true;
		if (planes & V27_PRIMARY)
			ret = v27_overlay_set(state, t, t->primary, primary,
					      t->mode->hdisplay, t->mode->vdisplay);
	}
	if (!ret && (planes & V27_OVERLAY))
		ret = v27_overlay_set(state, t, t->overlay, overlay, 640, 360);
	if (!ret)
		ret = drm_atomic_check_only(state);
	if (ret == -EDEADLK) {
		drm_atomic_commit_clear(state);
		drm_modeset_backoff(&ctx);
		goto retry;
	}
	if (!ret && keep)
		ret = drm_atomic_helper_swap_state(state, false);
	drm_atomic_commit_put(state);
out:
	drm_modeset_drop_locks(&ctx);
	drm_modeset_acquire_fini(&ctx);
	return ret;
}

/*
 * An overlay is a second surface too, so a firmware 27 pipe that does not send
 * the opaque-X property refuses it over an XRGB8888 or XBGR8888 primary,
 * whichever of the two planes a commit changes, and takes it over any other
 * format (linux#7089).
 */
static void v27_overlay_over_xrgb_test(struct kunit *test)
{
	const unsigned int both = V27_PRIMARY | V27_OVERLAY;
	struct v27_overlay_test *t = v27_overlay_init(test);
	struct apple_dcp *dcp;

	/* A 27.2 panel without the property (T8112). */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->dev = &t->pdev->dev;
	dcp->xrgb_alpha_only = false;
	dcp->xrgb_x_alpha = false;
	KUNIT_ASSERT_FALSE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr24, NULL, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xb24, NULL, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr24, &t->ar24, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xb24, &t->ar24, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->ar24, &t->ar24, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr30, &t->ar24, false), 0);

	/* An overlay already shown: the primary cannot change to XRGB under it. */
	KUNIT_ASSERT_EQ(test, v27_overlay_try(t, dcp, both, &t->ar24, &t->ar24, true), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_PRIMARY, &t->xr24, NULL, false),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_PRIMARY, &t->xr30, NULL, false), 0);
	/* It can in the commit that takes the overlay off. */
	KUNIT_ASSERT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr24, NULL, true), 0);
	/* An XRGB primary already shown: no overlay goes over it. */
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false),
			-EINVAL);

	/* An internal pipe without a panel identity never sends the property. */
	dcp->xrgb_x_alpha = true;
	dcp->panel_identity = NULL;
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false),
			-EINVAL);

	/* An unflagged external pipe (J773g, T6050 ext) stays off; T8142 ext sends on 27.2. */
	dcp->hw.external_processor = true;
	dcp->xrgb_x_alpha = false;
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false),
			-EINVAL);
	dcp->hw.fw27_xrgb_x_alpha = true;
	dcp_set_xrgb_alpha(dcp, dcp->fw_compat);
	KUNIT_ASSERT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr24, &t->ar24, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xb24, &t->ar24, false), 0);
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false),
			-EINVAL);

	/* T6030, T6050 and T8132 send it on 27.2; 27.0 has no id to send. */
	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->dev = &t->pdev->dev;
	dcp->hw.fw27_xrgb_x_alpha = true;
	dcp_set_xrgb_alpha(dcp, dcp->fw_compat);
	KUNIT_ASSERT_TRUE(test, iomfb_v27_opaque_x_offers_xrgb(dcp));
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xr24, &t->ar24, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xb24, &t->ar24, false), 0);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false), 0);
	dcp->v27_methods = iomfb_v27_methods("27.0.0");
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, both, &t->xb24, &t->ar24, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false),
			-EINVAL);

	/* Other firmware is left as it was. */
	dcp->fw_compat = DCP_FIRMWARE_V_13_5;
	KUNIT_EXPECT_EQ(test, v27_overlay_try(t, dcp, V27_OVERLAY, NULL, &t->ar24, false), 0);
}

/*
 * Firmware 27's default-framebuffer registration call stores a 1-byte boolean
 * in byte 0 of its 4-byte reply and leaves bytes 1..3 untouched.
 */
static void v27_dfb_register_reply_test(struct kunit *test)
{
	static const u8 ok_clean[4] = { 0x01, 0x00, 0x00, 0x00 };
	static const u8 ok_dirty_pad[4] = { 0x01, 0xaa, 0xaa, 0xaa };
	static const u8 fail_clean[4] = { 0x00, 0x00, 0x00, 0x00 };
	static const u8 fail_dirty_pad[4] = { 0x00, 0xaa, 0xaa, 0xaa };
	static const u8 fail_bit1_only[4] = { 0x02, 0x00, 0x00, 0x00 };

	KUNIT_EXPECT_FALSE(test, apple_dcp_dfb_register_ok(NULL));
	KUNIT_EXPECT_TRUE(test, apple_dcp_dfb_register_ok(ok_clean));
	KUNIT_EXPECT_TRUE(test, apple_dcp_dfb_register_ok(ok_dirty_pad));
	KUNIT_EXPECT_FALSE(test, apple_dcp_dfb_register_ok(fail_clean));
	KUNIT_EXPECT_FALSE(test, apple_dcp_dfb_register_ok(fail_dirty_pad));
	KUNIT_EXPECT_FALSE(test, apple_dcp_dfb_register_ok(fail_bit1_only));
}

static void v27_notification_callbacks_test(struct kunit *test)
{
	/* D593: 8-byte HDCP encryption-status notification, 0-byte reply. */
	KUNIT_EXPECT_TRUE(test, iomfb_v27_callback_size_valid(593, 0x8, 0x0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_callback_size_valid(593, 0x4, 0x0));

	/* D600: 4-byte gated console-mode notification, 0-byte reply. */
	KUNIT_EXPECT_TRUE(test, iomfb_v27_callback_size_valid(600, 0x4, 0x0));
	KUNIT_EXPECT_FALSE(test, iomfb_v27_callback_size_valid(600, 0x2, 0x0));
}

/*
 * FW 27 linear surfaces carry element-geometry metadata (has_comp = 1 and
 * plane 0 tile_w/tile_h/tile_size), even when constructed from a compressed
 * primary surface or 64-bpp FP16 input.
 */
static void v27_idle_linear_element_geometry_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct dcp_surface compressed = v27_test_surf;
	struct dcp_surface fp16 = {
		.width = 64,
		.height = 64,
		.format = DCP_FORMAT_AhGR,
		.pix_size = 8,
		.pel_w = 1,
		.pel_h = 1,
		.stride = 64 * 8,
		.buf_size = 64 * 64 * 8,
		.plane_cnt = 1,
		.plane_cnt2 = 1,
		.has_planes = 1,
		.has_comp = 1,
		.planes = {
			[0] = {
				.width = 64,
				.height = 64,
				.tile_w = 1,
				.tile_h = 1,
				.stride = 64 * 8,
				.size = 64 * 64 * 8,
				.tile_size = 8,
				.address_fmt = DCP_ADDR_FMT_LINEAR,
			},
		},
	};

	dcp->panel.has_mini_led = false;
	dcp->v27_idle_method_set = true;

	compressed.has_compr_info = 1;
	compressed.planes[0].address_fmt = DCP_ADDR_FMT_INTERCHANGE_TILED;
	iomfb_v27_idle_cache_on_present(dcp, &compressed, &v27_test_rect,
					&v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);

	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_comp, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_planes, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_compr_info, 0U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].address_fmt,
			DCP_ADDR_FMT_LINEAR);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_w, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_h, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_size, 4U);

	/* Release via D581, then verify 64-bpp FP16 sets tile_size = 8. */
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	dcpep_cb_idle_surface_release_v27(dcp, 581, NULL, NULL);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, &fp16, &v27_test_rect,
					&v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);

	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_surf.format, DCP_FORMAT_AhGR);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_comp, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_w, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_h, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_size, 8U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.stride, 512U);
	drm_framebuffer_put(&t->replay_fb);
}

/*
 * Dynamic-notch flush eligibility checks the exact expected notch offset and
 * rejects cropped oversized framebuffers or shifted origins.
 */
static void v27_idle_flush_notch_geometry_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, false);
	struct apple_dcp *dcp = &t->dcp;
	struct drm_framebuffer *fb = kunit_kzalloc(test, sizeof(*fb), GFP_KERNEL);
	struct dcp_swap_submit_req_h17p *req =
		kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct drm_display_mode mode_hidden = { .hdisplay = 2560, .vdisplay = 1600 };
	struct drm_display_mode mode_shown = { .hdisplay = 2560, .vdisplay = 1664 };

	KUNIT_ASSERT_NOT_NULL(test, fb);
	KUNIT_ASSERT_NOT_NULL(test, req);
	kref_init(&fb->base.refcount);
	dcp->notch_rows = 64;
	dcp->notch_panel_rows = 1664;

	req->surf[0].base.width = 2560;
	req->surf[0].base.height = 1600;
	req->surf[0].base.format = DCP_FORMAT_BGRA;
	req->surf[0].base.pix_size = 4;
	req->surf[0].base.pel_w = 1;
	req->surf[0].base.pel_h = 1;
	req->surf[0].base.stride = 2560 * 4;
	req->surf[0].base.buf_size = 2560 * 1600 * 4;
	req->surf[0].base.plane_cnt = 1;
	req->surf[0].base.plane_cnt2 = 1;
	req->surf[0].base.has_planes = 1;
	req->surf[0].base.planes[0].width = 2560;
	req->surf[0].base.planes[0].height = 1600;
	req->surf[0].base.planes[0].stride = 2560 * 4;
	req->surf[0].base.planes[0].size = 2560 * 1600 * 4;
	req->swap.src_rect[0] = (struct dcp_rect){ .w = 2560, .h = 1600 };
	req->swap.dst_rect[0] = (struct dcp_rect){ .y = 64, .w = 2560, .h = 1600 };
	req->swap.swap_enabled = BIT(0);
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->surf_null[0] = 0;

	/* Notch-hidden 2560x1600 at y = 64 arms. */
	iomfb_v27_flush_idle_blm(dcp, &mode_hidden, &mode_hidden, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_pending_valid);

	/* Notch-hidden at wrong y = 0 is rejected. */
	req->swap.dst_rect[0].y = 0;
	iomfb_v27_flush_idle_blm(dcp, &mode_hidden, &mode_hidden, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);

	/* Cropped oversized 2560x1664 FB on a 2560x1600 mode is rejected. */
	req->swap.dst_rect[0].y = 64;
	req->surf[0].base.height = 1664;
	req->surf[0].base.buf_size = 2560 * 1664 * 4;
	req->surf[0].base.planes[0].height = 1664;
	req->surf[0].base.planes[0].size = 2560 * 1664 * 4;
	iomfb_v27_flush_idle_blm(dcp, &mode_hidden, &mode_hidden, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);

	/* Notch-shown 2560x1664 at y = 0 arms; y = 64 is rejected. */
	req->swap.src_rect[0] = (struct dcp_rect){ .w = 2560, .h = 1664 };
	req->swap.dst_rect[0] = (struct dcp_rect){ .y = 0, .w = 2560, .h = 1664 };
	iomfb_v27_flush_idle_blm(dcp, &mode_shown, &mode_shown, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_pending_valid);

	req->swap.dst_rect[0].y = 64;
	iomfb_v27_flush_idle_blm(dcp, &mode_shown, &mode_shown, true,
				 false, false, 0, 0, fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
}

static void v27_clear_start_arm_both(struct kunit *test, struct v27_idle_test *t)
{
	struct apple_dcp *dcp = &t->dcp;

	iomfb_v27_idle_cache_on_present(dcp, &v27_test_surf,
					&v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_blm_arm_frame(t, 0x20000);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_ASSERT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_ASSERT_PTR_EQ(test, dcp->v27_blm_fb, &t->replay_fb);
}

/*
 * iomfb_clear_start() must invalidate idle cache and BLM settle when slot 0 is
 * cleared to NULL (no retained scanout or s2r hold), and kick both otherwise.
 */
static void v27_clear_start_invalidates_slot0_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct iomfb_scanout_h17p *dropped;
	struct iomfb_scanout_h17p *scanout;
	struct drm_framebuffer *dummy_fbs;
	unsigned int i;

	dropped = kunit_kcalloc(test, IOMFB_DROPPED_MAX, sizeof(*dropped), GFP_KERNEL);
	scanout = kunit_kzalloc(test, sizeof(*scanout), GFP_KERNEL);
	dummy_fbs = kunit_kcalloc(test, IOMFB_DROPPED_MAX, sizeof(*dummy_fbs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dropped);
	KUNIT_ASSERT_NOT_NULL(test, scanout);
	KUNIT_ASSERT_NOT_NULL(test, dummy_fbs);

	/* Fill both slot 0 and slot 1 dropped budgets so iomfb_clear_start() runs. */
	for (i = 0; i < IOMFB_DROPPED_MAX; i++) {
		dropped[i].fb[0] = &dummy_fbs[i];
		dropped[i].fb[1] = &dummy_fbs[i];
		list_add_tail(&dropped[i].link, &dcp->iomfb.dropped);
	}
	dcp->test_send = v27_idle_test_send_no_ack;

	/* Slot 0 cleared with no scanout -> invalidates idle cache and BLM. */
	v27_clear_start_arm_both(test, t);
	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.scanout = NULL;
	dcp->iomfb.clear_slots = BIT(0);
	WRITE_ONCE(dcp->iomfb.owner, current);
	iomfb_clear_start(dcp, NULL);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.surf_null[0]);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	dcp->ch_cmd.depth = 0;

	/* Slot 0 cleared under s2r_scanout_hold -> invalidates idle cache and BLM. */
	v27_clear_start_arm_both(test, t);
	memset(scanout->request.surf_null, 1, sizeof(scanout->request.surf_null));
	scanout->request.surf_null[0] = 0;
	scanout->fb[0] = &t->replay_fb;
	WRITE_ONCE(dcp->s2r_scanout_hold, true);
	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.scanout = scanout;
	dcp->iomfb.clear_slots = BIT(0);
	WRITE_ONCE(dcp->iomfb.owner, current);
	iomfb_clear_start(dcp, NULL);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	WRITE_ONCE(dcp->s2r_scanout_hold, false);
	KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.surf_null[0]);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	dcp->ch_cmd.depth = 0;

	/* Retained slot 0 re-presented without hold -> kicks instead of invalidating. */
	v27_clear_start_arm_both(test, t);
	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.scanout = scanout;
	dcp->iomfb.clear_slots = BIT(0);
	WRITE_ONCE(dcp->iomfb.owner, current);
	iomfb_clear_start(dcp, NULL);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_FALSE(test, dcp->swap.h17p.surf_null[0]);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_fb, &t->replay_fb);
	dcp->ch_cmd.depth = 0;

	/* Slot 1 clear while slot 0 stands -> kicks instead of invalidating. */
	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.clear_slots = BIT(1);
	WRITE_ONCE(dcp->iomfb.owner, current);
	iomfb_clear_start(dcp, NULL);
	WRITE_ONCE(dcp->iomfb.owner, NULL);
	mutex_unlock(&dcp->iomfb.lock);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_fb, &t->replay_fb);

	/* Detach test scanout/dropped nodes before exit cleanup. */
	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.scanout = NULL;
	INIT_LIST_HEAD(&dcp->iomfb.dropped);
	mutex_unlock(&dcp->iomfb.lock);
	dcp->ch_cmd.depth = 0;
	iomfb_v27_idle_cache_cancel(dcp);
	drm_framebuffer_put(&t->replay_fb);
}

/*
 * Zero-plane CRTC states must not set primary_only, and a background-clear
 * flush lacking BIT(0) must invalidate idle cache and BLM rather than kick.
 */
static void v27_primary_only_and_clear_flush_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct drm_crtc *crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	struct drm_plane *primary = kunit_kzalloc(test, sizeof(*primary), GFP_KERNEL);
	struct drm_plane *overlay = kunit_kzalloc(test, sizeof(*overlay), GFP_KERNEL);
	struct drm_crtc_state *cs = kunit_kzalloc(test, sizeof(*cs), GFP_KERNEL);
	struct drm_atomic_commit *commit = kunit_kzalloc(test, sizeof(*commit), GFP_KERNEL);
	struct __drm_crtcs_state *crtcs = kunit_kzalloc(test, sizeof(*crtcs), GFP_KERNEL);
	struct __drm_planes_state *planes = kunit_kcalloc(test, 2, sizeof(*planes), GFP_KERNEL);
	struct dcp_swap_submit_req_h17p *req =
		kunit_kzalloc(test, sizeof(*req), GFP_KERNEL);
	struct iomfb_atomic_input *in = kunit_kzalloc(test, sizeof(*in), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, crtc);
	KUNIT_ASSERT_NOT_NULL(test, primary);
	KUNIT_ASSERT_NOT_NULL(test, overlay);
	KUNIT_ASSERT_NOT_NULL(test, cs);
	KUNIT_ASSERT_NOT_NULL(test, commit);
	KUNIT_ASSERT_NOT_NULL(test, crtcs);
	KUNIT_ASSERT_NOT_NULL(test, planes);
	KUNIT_ASSERT_NOT_NULL(test, req);
	KUNIT_ASSERT_NOT_NULL(test, in);

	crtc->index = 0;
	crtc->dev = &t->drm;
	primary->index = 0;
	overlay->index = 1;
	crtc->primary = primary;
	t->drm.mode_config.num_crtc = 1;
	t->drm.mode_config.num_total_plane = 2;
	commit->dev = &t->drm;
	commit->crtcs = crtcs;
	commit->planes = planes;
	crtcs[0].ptr = crtc;
	crtcs[0].new_state = cs;

	/* plane_mask == 0 must evaluate primary_only == false. */
	cs->plane_mask = 0;
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(dcp, in, crtc, commit), 0);
	KUNIT_EXPECT_FALSE(test, in->primary_only);
	iomfb_atomic_input_put(in);

	/* Primary plane alone sets primary_only == true and snapshots dirty_gen. */
	cs->plane_mask = drm_plane_mask(primary);
	iomfb_v27_blm_mark_dirty(dcp);
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(dcp, in, crtc, commit), 0);
	KUNIT_EXPECT_TRUE(test, in->primary_only);
	KUNIT_EXPECT_EQ(test, in->v27_blm_dirty_gen, iomfb_v27_blm_dirty_gen(dcp));
	KUNIT_EXPECT_EQ(test, in->v27_blm_dirty_gen, 1ULL);
	iomfb_atomic_input_put(in);

	/* Primary + overlay and overlay-only both set primary_only == false. */
	cs->plane_mask = drm_plane_mask(primary) | drm_plane_mask(overlay);
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(dcp, in, crtc, commit), 0);
	KUNIT_EXPECT_FALSE(test, in->primary_only);
	iomfb_atomic_input_put(in);

	cs->plane_mask = drm_plane_mask(overlay);
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(dcp, in, crtc, commit), 0);
	KUNIT_EXPECT_FALSE(test, in->primary_only);
	iomfb_atomic_input_put(in);

	/* Background clear without BIT(0) invalidates both idle cache and BLM. */
	v27_clear_start_arm_both(test, t);
	memset(req->surf_null, 1, sizeof(req->surf_null));
	req->swap.swap_enabled = IOMFB_SET_BACKGROUND;
	req->swap.bg_color = 0xFF000000;
	req->clear = 1;
	cs->mode.hdisplay = 64;
	cs->mode.vdisplay = 64;
	cs->adjusted_mode = cs->mode;

	iomfb_v27_flush_idle_blm(dcp, &cs->mode, &cs->adjusted_mode, true,
				 false, false, 0, 0, &t->replay_fb, req);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	drm_framebuffer_put(&t->replay_fb);
}

/*
 * FW 27 idle cache must be skipped while EDR output is active or headroom
 * remains above unity, and resume cleanly once EDR winds back to unity.
 */
static void v27_idle_edr_skip_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;

	dcp->panel.has_mini_led = false;
	dcp->v27_idle_method_set = true;

	/* output_edr == true prevents arming on present. */
	WRITE_ONCE(dcp->output_edr, true);
	v27_idle_test_present_static(t);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_FALSE(test, t->saw_swap_submit);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));

	/* edr_hm > DCP_EDR_UNITY blocks both arming and worker entry. */
	WRITE_ONCE(dcp->output_edr, false);
	WRITE_ONCE(dcp->edr_hm, DCP_EDR_UNITY + 500);
	v27_idle_test_present_static(t);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);

	/* Even if armed before headroom rose, worker skips entry without latching unavailable. */
	WRITE_ONCE(dcp->edr_hm, 0);
	v27_idle_test_present_static(t);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	WRITE_ONCE(dcp->edr_hm, DCP_EDR_UNITY + 250);
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_FALSE(test, t->saw_swap_submit);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));

	/* Returning to unity headroom allows idle cache entry again. */
	WRITE_ONCE(dcp->edr_hm, DCP_EDR_UNITY);
	v27_idle_test_present_static(t);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_template_valid);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 1ULL);
	drm_framebuffer_put(&t->replay_fb);
}

/*
 * While firmware keeps surface ID 2 pinned, idle cache must never reuse a
 * pinned surface ID or backing object for a different pixel format, color tag,
 * origin or geometry. Instead it rotates to a fresh surface ID with a newly
 * allocated backing buffer (keeping prior pinned objects alive until D581 or
 * reset), up to DCP_V27_IDLE_MAX_RETIRED transitions. Once the retired budget
 * is full, further descriptor changes skip safely until D581 or reset releases
 * the pins and resets surface IDs back to 2.
 */
static void v27_idle_pinned_descriptor_change_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct dcp_surface *surf = kunit_kzalloc(test, sizeof(*surf), GFP_KERNEL);
	struct dcp_rect shifted_dst = { .y = 64, .w = 64, .h = 64 };
	struct dcp_rect shorter_rect = { .w = 64, .h = 48 };
	struct drm_gem_dma_object *orig_obj, *l10r_obj, *hdr_obj;
	struct drm_gem_dma_object *notch_obj, *fp16_obj;
	size_t orig_size, fp16_size;

	KUNIT_ASSERT_NOT_NULL(test, surf);

	dcp->panel.has_mini_led = false;
	dcp->v27_idle_method_set = true;

	/* Initial BGRA 64x64 registration pins surface ID 2. */
	v27_idle_test_present_static(t);
	v27_replay_drive_submit(t);
	KUNIT_ASSERT_TRUE(test, t->saw_swap_submit);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_registered);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_reg_valid);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 1ULL);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 0U);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	orig_obj = dcp->v27_idle_obj;
	orig_size = dcp->v27_idle_obj_size;

	/* Identical BGRA 64x64 descriptor reuses surface ID 2 without rotating. */
	t->saw_swap_submit = false;
	v27_idle_test_present_static(t);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, orig_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 2ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));

	/*
	 * Explicit firmware rejection of a rotated surface ID rolls back to
	 * surface ID 2 and orig_obj without consuming a retired slot.
	 */
	*surf = v27_test_surf;
	surf->format = DCP_FORMAT_L10R;
	t->saw_swap_submit = false;
	t->reject_submit_ret = 1;
	iomfb_v27_idle_cache_on_present(dcp, surf, &v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	t->reject_submit_ret = 0;
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 3U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, orig_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_surf_id, 2U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 0U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 2ULL);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));

	/* Rotation 1: 10-bit L10R rotates to surface ID 3 and retains orig_obj. */
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 3U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.format, DCP_FORMAT_L10R);
	KUNIT_EXPECT_PTR_NE(test, dcp->v27_idle_obj, orig_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 1U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_retired_objs[0], orig_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 3ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	l10r_obj = dcp->v27_idle_obj;

	/* Rotation 2: colorspace/transfer tag change rotates to surface ID 4. */
	*surf = v27_test_surf;
	surf->colorspace = DCP_COLORSPACE_BT2020;
	surf->xfer_func = DCP_XFER_FUNC_PQ;
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 4U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 2U);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_retired_objs[1], l10r_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 4ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	hdr_obj = dcp->v27_idle_obj;

	/* Rotation 3: shifted dst_rect.y (notch origin change) rotates to surface ID 5. */
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, &v27_test_surf, &v27_test_rect,
					&shifted_dst, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 5U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, DCP_V27_IDLE_MAX_RETIRED);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_retired_objs[2], hdr_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 5ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	notch_obj = dcp->v27_idle_obj;

	/* Retired budget full: further descriptor change skips safely without freeing. */
	*surf = v27_test_surf;
	surf->height = 48;
	surf->buf_size = 48 * 256;
	surf->planes[0].height = 48;
	surf->planes[0].size = 48 * 256;
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &shorter_rect,
					&shorter_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_EXPECT_FALSE(test, t->saw_swap_submit);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(dcp->v27_idle_unavailable));
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_idle_obj, notch_obj);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, DCP_V27_IDLE_MAX_RETIRED);

	/* D581 release clears pins, frees retired buffers on next idle, and resets ID to 2. */
	dcpep_cb_idle_surface_release_v27(dcp, 581, NULL, NULL);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_registered);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_dma_pinned);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_reg_valid);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_surf_id, 0U);

	*surf = v27_test_surf;
	surf->format = DCP_FORMAT_L10R;
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_retired_cnt, 0U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.format, DCP_FORMAT_L10R);
	KUNIT_EXPECT_EQ(test, t->submit_surf.has_comp, 1U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.planes[0].tile_size, 4U);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 6ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));

	/*
	 * After D581, larger FP16 (64 bpp) reallocates cleanly; then smaller
	 * BGRA shrinks cleanly.
	 */
	dcpep_cb_idle_surface_release_v27(dcp, 581, NULL, NULL);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	*surf = v27_test_surf;
	surf->format = DCP_FORMAT_AhGR;
	surf->pix_size = 8;
	surf->stride = 64 * 8;
	surf->buf_size = 64 * 64 * 8;
	surf->planes[0].stride = 64 * 8;
	surf->planes[0].size = 64 * 64 * 8;
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &v27_test_rect, &v27_test_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.format, DCP_FORMAT_AhGR);
	KUNIT_EXPECT_GT(test, dcp->v27_idle_obj_size, orig_size);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_obj_size,
			PAGE_ALIGN((size_t)surf->buf_size));
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 7ULL);
	KUNIT_EXPECT_TRUE(test, iomfb_v27_idle_cache_swap_complete(dcp, V27_IDLE_TEST_SWAP_ID));
	fp16_obj = dcp->v27_idle_obj;
	fp16_size = dcp->v27_idle_obj_size;

	dcpep_cb_idle_surface_release_v27(dcp, 581, NULL, NULL);
	cancel_delayed_work_sync(&dcp->v27_idle_cache_work);
	*surf = v27_test_surf;
	surf->height = 48;
	surf->buf_size = 48 * 256;
	surf->planes[0].height = 48;
	surf->planes[0].size = 48 * 256;
	t->saw_swap_submit = false;
	iomfb_v27_idle_cache_on_present(dcp, surf, &shorter_rect,
					&shorter_rect, true);
	iomfb_v27_idle_cache_on_displayed(dcp);
	v27_replay_drive_submit(t);
	KUNIT_EXPECT_TRUE(test, t->saw_swap_submit);
	KUNIT_EXPECT_EQ(test, t->submit_swap.surf_ids[0], 2U);
	KUNIT_EXPECT_EQ(test, t->submit_surf.height, 48U);
	KUNIT_EXPECT_PTR_NE(test, dcp->v27_idle_obj, fp16_obj);
	KUNIT_EXPECT_LT(test, dcp->v27_idle_obj_size, fp16_size);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_obj_size,
			PAGE_ALIGN((size_t)surf->buf_size));
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 8ULL);
	drm_framebuffer_put(&t->replay_fb);
}

/*
 * Notch-twin fastsets (mode_changed == false) and phys_mode fastsets bypass
 * dcp_crtc_modeset() and must invalidate armed idle cache and BLM settle
 * state before planes commit.
 */
static void v27_fastset_invalidates_idle_and_blm_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_replay_test_setup(test, false, false, false);
	struct apple_dcp *dcp = &t->dcp;
	struct platform_device *pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	struct drm_atomic_commit *state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	struct __drm_crtcs_state *crtcs = kunit_kzalloc(test, sizeof(*crtcs), GFP_KERNEL);
	struct drm_crtc_state *old_cs = kunit_kzalloc(test, sizeof(*old_cs), GFP_KERNEL);
	struct drm_crtc_state *new_cs = kunit_kzalloc(test, sizeof(*new_cs), GFP_KERNEL);
	struct drm_display_mode mode_hidden = {
		.clock = 255590,
		.hdisplay = 2560, .hsync_start = 2568, .hsync_end = 2600, .htotal = 2640,
		.vdisplay = 1600, .vsync_start = 1604, .vsync_end = 1672, .vtotal = 1700,
	};
	struct drm_display_mode mode_shown = {
		.clock = 255590,
		.hdisplay = 2560, .hsync_start = 2568, .hsync_end = 2600, .htotal = 2640,
		.vdisplay = 1664, .vsync_start = 1668, .vsync_end = 1672, .vtotal = 1700,
	};

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_ASSERT_NOT_NULL(test, crtcs);
	KUNIT_ASSERT_NOT_NULL(test, old_cs);
	KUNIT_ASSERT_NOT_NULL(test, new_cs);

	platform_set_drvdata(pdev, dcp);
	dcp->notch_rows = 64;
	t->crtc.dcp = pdev;
	t->crtc.base.index = 0;
	t->drm.mode_config.num_crtc = 1;
	state->dev = &t->drm;
	state->crtcs = crtcs;

	crtcs[0].ptr = &t->crtc.base;
	crtcs[0].old_state = old_cs;
	crtcs[0].new_state = new_cs;

	/* Notch-twin fastset (1600 -> 1664 with mode_changed == false) invalidates. */
	old_cs->active = true;
	new_cs->active = true;
	old_cs->mode = mode_hidden;
	old_cs->adjusted_mode = mode_hidden;
	new_cs->mode = mode_shown;
	new_cs->adjusted_mode = mode_shown;
	new_cs->mode_changed = false;

	v27_clear_start_arm_both(test, t);
	apple_v27_fastset_invalidate_idle(state);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->v27_idle_cache_work));

	/* Ordinary flip with identical mode/phys_mode preserves armed state. */
	old_cs->mode = mode_shown;
	old_cs->adjusted_mode = mode_shown;
	v27_clear_start_arm_both(test, t);
	apple_v27_fastset_invalidate_idle(state);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_TRUE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_PTR_EQ(test, dcp->v27_blm_fb, &t->replay_fb);

	/* Reverse notch-twin fastset (1664 -> 1600, mode_changed == false) also invalidates. */
	new_cs->mode = mode_hidden;
	new_cs->adjusted_mode = mode_hidden;
	apple_v27_fastset_invalidate_idle(state);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_blm_valid);
	KUNIT_EXPECT_NULL(test, dcp->v27_blm_fb);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&dcp->v27_idle_cache_work));
	drm_framebuffer_put(&t->replay_fb);
}

static bool v27_plane_has_format(const struct drm_plane *plane, u32 fmt)
{
	unsigned int i;

	for (i = 0; i < plane->format_count; i++)
		if (plane->format_types[i] == fmt)
			return true;
	return false;
}

static bool v27_plane_has_modifier(const struct drm_plane *plane, u64 mod)
{
	unsigned int i;

	for (i = 0; i < plane->modifier_count; i++)
		if (plane->modifiers[i] == mod)
			return true;
	return false;
}

/*
 * Two-surface layouts (<1 1 0 0>) map surface 0 to PRIMARY (zpos 0) and
 * surface 1 to linear-only CURSOR (zpos 1). Three-surface firmware-27 layouts
 * (<1 1 1 0>, J616c) advertise true hardware blend order: surface 2 as a
 * linear-only OVERLAY underlay (zpos 0), surface 0 as PRIMARY (zpos 1,
 * Interchange), and surface 1 as linear-only CURSOR (zpos 2) below the camera
 * indicator on surface 3. When no cursor plane is enabled, surface 2 is
 * dropped so two-surface behavior is preserved. Auxiliary slot 2 is only bound
 * into swap commits when it carries an active visible framebuffer or retires
 * one (never due to a detached cursor commit).
 */
static void v27_3plane_overlay_and_cursor_test(struct kunit *test)
{
	DECLARE_BITMAP(surfaces, DCP_MAX_PLANES);
	struct drm_device *drm;
	struct device *dev;
	struct apple_dcp *dcp;
	struct drm_plane *overlay, *cursor_plane;
	struct {
		struct drm_crtc crtc;
		struct drm_crtc_state cs;
		struct __drm_crtcs_state crtcs;
		struct apple_plane p[3];
		struct apple_plane_state old_ps[3], new_ps[3];
		struct __drm_planes_state pstates[3];
		struct drm_framebuffer fb_primary, fb_cursor, fb_overlay;
		struct drm_atomic_commit commit;
		struct iomfb_atomic_input in;
	} *f;
	enum drm_plane_type type;
	unsigned int zpos;
	bool cursor, ix;
	unsigned int i;

	dev = drm_kunit_helper_alloc_device(test);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	drm = __drm_kunit_helper_alloc_drm_device(test, dev, sizeof(*drm), 0,
						  DRIVER_GEM | DRIVER_MODESET |
						  DRIVER_ATOMIC);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, drm);

	dcp = v27_opaque_x_dcp(test, "27.2.0", DCP_IOMFB_METHODS_DEFAULT);
	dcp->camera_ind.has_surf = true;
	dcp->camera_ind.surf = 3;

	/* <1 1 0 0> with cursor: PRIMARY=0 (zpos 0, ix) + CURSOR=1 (zpos 1, linear). */
	bitmap_zero(surfaces, DCP_MAX_PLANES);
	set_bit(0, surfaces);
	set_bit(1, surfaces);
	cursor = apple_dcp_cursor_plane(dev, dcp, surfaces,
					find_last_bit(surfaces, DCP_MAX_PLANES));
	KUNIT_EXPECT_TRUE(test, cursor);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(cursor, surfaces, 0, 0,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_PRIMARY);
	KUNIT_EXPECT_EQ(test, zpos, 0U);
	KUNIT_EXPECT_TRUE(test, ix);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(cursor, surfaces, 1, 1,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_CURSOR);
	KUNIT_EXPECT_EQ(test, zpos, 1U);
	KUNIT_EXPECT_FALSE(test, ix);

	/*
	 * <1 1 1 0> with cursor: true hardware z-order
	 * OVERLAY=2 (zpos 0, linear) < PRIMARY=0 (zpos 1, ix) < CURSOR=1 (zpos 2, linear).
	 */
	set_bit(2, surfaces);
	cursor = apple_dcp_cursor_plane(dev, dcp, surfaces,
					find_last_bit(surfaces, DCP_MAX_PLANES));
	KUNIT_EXPECT_TRUE(test, cursor);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(cursor, surfaces, 0, 0,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_PRIMARY);
	KUNIT_EXPECT_EQ(test, zpos, 1U);
	KUNIT_EXPECT_TRUE(test, ix);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(cursor, surfaces, 1, 1,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_CURSOR);
	KUNIT_EXPECT_EQ(test, zpos, 2U);
	KUNIT_EXPECT_FALSE(test, ix);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(cursor, surfaces, 2, 2,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_OVERLAY);
	KUNIT_EXPECT_EQ(test, zpos, 0U);
	KUNIT_EXPECT_FALSE(test, ix);

	/*
	 * <1 1 1 0> without cursor: drop surface 2 so two-surface behavior stays
	 * intact (prevents Interchange surface 1 over a third surface).
	 */
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(false, surfaces, 0, 0,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_PRIMARY);
	KUNIT_EXPECT_EQ(test, zpos, 0U);
	KUNIT_EXPECT_TRUE(test, ix);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(false, surfaces, 1, 1,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_OVERLAY);
	KUNIT_EXPECT_EQ(test, zpos, 1U);
	KUNIT_EXPECT_TRUE(test, ix);
	KUNIT_EXPECT_FALSE(test,
			   apple_dcp_plane_config_for_surf(false, surfaces, 2, 2,
							   true, &type, &zpos, &ix));

	/* Legacy <1 1 0 1> without cursor keeps surface 3 as linear overlay at zpos 2. */
	clear_bit(2, surfaces);
	set_bit(3, surfaces);
	KUNIT_EXPECT_TRUE(test,
			  apple_dcp_plane_config_for_surf(false, surfaces, 3, 2,
							  true, &type, &zpos, &ix));
	KUNIT_EXPECT_EQ(test, type, DRM_PLANE_TYPE_OVERLAY);
	KUNIT_EXPECT_EQ(test, zpos, 2U);
	KUNIT_EXPECT_FALSE(test, ix);
	clear_bit(3, surfaces);
	set_bit(2, surfaces);

	/* Verify initialized CURSOR=1 and OVERLAY=2 capabilities directly. */
	cursor_plane = apple_plane_init_cursor(drm, 1U, 1);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cursor_plane);
	KUNIT_EXPECT_EQ(test, cursor_plane->type, DRM_PLANE_TYPE_CURSOR);
	KUNIT_EXPECT_EQ(test, to_apple_plane(cursor_plane)->iomfb_surf, 1U);
	KUNIT_EXPECT_FALSE(test, v27_plane_has_modifier(cursor_plane,
							DRM_FORMAT_MOD_APPLE_INTERCHANGE));
	KUNIT_EXPECT_TRUE(test, v27_plane_has_modifier(cursor_plane,
						       DRM_FORMAT_MOD_LINEAR));

	overlay = apple_plane_init(drm, 1U, 2, true, true, true, false,
				   DRM_PLANE_TYPE_OVERLAY, false, true, false, false);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, overlay);
	KUNIT_EXPECT_EQ(test, overlay->type, DRM_PLANE_TYPE_OVERLAY);
	KUNIT_EXPECT_EQ(test, to_apple_plane(overlay)->iomfb_surf, 2U);
	KUNIT_EXPECT_TRUE(test, v27_plane_has_format(overlay, DRM_FORMAT_NV12));
	KUNIT_EXPECT_TRUE(test, v27_plane_has_format(overlay, DRM_FORMAT_P010));
	KUNIT_EXPECT_FALSE(test, v27_plane_has_modifier(overlay,
							DRM_FORMAT_MOD_APPLE_INTERCHANGE));
	KUNIT_EXPECT_TRUE(test, v27_plane_has_modifier(overlay, DRM_FORMAT_MOD_LINEAR));

	/* Missing slot 1, indicator at slot 2, or top_surf > 2 must refuse cursor. */
	clear_bit(1, surfaces);
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 2));
	set_bit(1, surfaces);
	dcp->camera_ind.surf = 2;
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 2));
	dcp->camera_ind.has_surf = false;
	set_bit(3, surfaces);
	KUNIT_EXPECT_FALSE(test, apple_dcp_cursor_plane(dev, dcp, surfaces, 3));

	/*
	 * Verify slot-2 binding in iomfb_atomic_input_get(): inactive overlay
	 * stays out of in.slots (including during detached-cursor commits);
	 * active overlay binds BIT(2); retiring an active overlay sends BIT(2)
	 * with in.shown cleared.
	 */
	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	kref_init(&f->fb_primary.base.refcount);
	kref_init(&f->fb_cursor.base.refcount);
	kref_init(&f->fb_overlay.base.refcount);
	drm->mode_config.num_total_plane = 3;
	drm->mode_config.num_crtc = 1;
	f->crtc.dev = drm;
	f->crtc.index = 0;
	f->crtc.primary = &f->p[0].base;
	f->cs.crtc = &f->crtc;
	f->cs.enable = true;
	f->cs.active = true;
	f->crtcs.ptr = &f->crtc;
	f->crtcs.new_state = &f->cs;
	for (i = 0; i < 3; i++) {
		f->p[i].base.dev = drm;
		f->p[i].base.index = i;
		f->p[i].base.possible_crtcs = 1U;
		f->p[i].iomfb_surf = i;
		f->old_ps[i].base.plane = &f->p[i].base;
		f->new_ps[i].base.plane = &f->p[i].base;
		f->pstates[i].ptr = &f->p[i].base;
		f->pstates[i].old_state = &f->old_ps[i].base;
		f->pstates[i].new_state = &f->new_ps[i].base;
	}
	f->p[0].base.type = DRM_PLANE_TYPE_PRIMARY;
	f->p[1].base.type = DRM_PLANE_TYPE_CURSOR;
	f->p[1].cursor = true;
	f->p[2].base.type = DRM_PLANE_TYPE_OVERLAY;
	f->commit.dev = drm;
	f->commit.crtcs = &f->crtcs;
	f->commit.planes = f->pstates;

	/* Primary + Cursor active, Overlay inactive (even if attached to CRTC): no BIT(2). */
	f->new_ps[0].base.crtc = &f->crtc;
	f->new_ps[0].base.fb = &f->fb_primary;
	f->new_ps[0].base.visible = true;
	f->new_ps[1].base.crtc = &f->crtc;
	f->new_ps[1].base.fb = &f->fb_cursor;
	f->new_ps[1].base.visible = true;
	f->new_ps[1].direct = true;
	f->new_ps[2].base.crtc = &f->crtc;
	f->new_ps[2].base.fb = NULL;
	f->new_ps[2].base.visible = false;
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(NULL, &f->in, &f->crtc, &f->commit), 0);
	KUNIT_EXPECT_EQ(test, f->in.slots, (u32)(BIT(0) | BIT(1)));
	KUNIT_EXPECT_EQ(test, f->in.shown, (u32)(BIT(0) | BIT(1)));
	iomfb_atomic_input_put(&f->in);

	/* Detached cursor commit must not accidentally bind inactive slot 2. */
	f->old_ps[1].base.crtc = NULL;
	f->new_ps[1].base.crtc = NULL;
	f->new_ps[1].base.fb = NULL;
	f->new_ps[1].base.visible = false;
	f->new_ps[1].publish = true;
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(NULL, &f->in, &f->crtc, &f->commit), 0);
	KUNIT_EXPECT_EQ(test, f->in.slots, (u32)(BIT(0) | BIT(1)));
	KUNIT_EXPECT_EQ(test, f->in.shown, (u32)BIT(0));
	iomfb_atomic_input_put(&f->in);
	f->new_ps[1].publish = false;
	f->new_ps[1].base.crtc = &f->crtc;
	f->new_ps[1].base.fb = &f->fb_cursor;
	f->new_ps[1].base.visible = true;

	/* Overlay active: binds BIT(2) in both slots and shown. */
	f->new_ps[2].base.fb = &f->fb_overlay;
	f->new_ps[2].base.visible = true;
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(NULL, &f->in, &f->crtc, &f->commit), 0);
	KUNIT_EXPECT_EQ(test, f->in.slots, (u32)(BIT(0) | BIT(1) | BIT(2)));
	KUNIT_EXPECT_EQ(test, f->in.shown, (u32)(BIT(0) | BIT(1) | BIT(2)));
	iomfb_atomic_input_put(&f->in);

	/* Overlay retiring (was active -> now disabled): binds BIT(2) to clear it. */
	f->old_ps[2].base.crtc = &f->crtc;
	f->old_ps[2].base.fb = &f->fb_overlay;
	f->old_ps[2].base.visible = true;
	f->new_ps[2].base.crtc = NULL;
	f->new_ps[2].base.fb = NULL;
	f->new_ps[2].base.visible = false;
	KUNIT_ASSERT_EQ(test, iomfb_atomic_input_get(NULL, &f->in, &f->crtc, &f->commit), 0);
	KUNIT_EXPECT_EQ(test, f->in.slots, (u32)(BIT(0) | BIT(1) | BIT(2)));
	KUNIT_EXPECT_EQ(test, f->in.shown, (u32)(BIT(0) | BIT(1)));
	KUNIT_EXPECT_NULL(test, f->in.fb[2]);
	iomfb_atomic_input_put(&f->in);
}

/*
 * An auxiliary slot-2 overlay detached while the CRTC is off must be nulled on
 * wake/brightness replays and retired from dcp->iomfb.scanout on completion so
 * no stale video frame replays on wake and subsequent primary-only swaps leave
 * slot 2 untouched.
 */
static void v27_3plane_overlay_retire_on_wake_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	struct drm_framebuffer *fb_primary, *fb_overlay;
	struct iomfb_scanout_h17p *retained, *next;

	fb_primary = kunit_kzalloc(test, sizeof(*fb_primary), GFP_KERNEL);
	fb_overlay = kunit_kzalloc(test, sizeof(*fb_overlay), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb_primary);
	KUNIT_ASSERT_NOT_NULL(test, fb_overlay);
	kref_init(&fb_primary->base.refcount);
	kref_init(&fb_overlay->base.refcount);

	dcp->cursor_has_surf = true;
	dcp->cursor_surf = 1;
	dcp->cursor_off = true;
	dcp->overlay_has_surf = true;
	dcp->overlay_surf = 2;
	dcp->overlay_off = false;

	retained = kzalloc_obj(*retained);
	KUNIT_ASSERT_NOT_NULL(test, retained);
	INIT_LIST_HEAD(&retained->link);
	retained->fb[0] = fb_primary;
	drm_framebuffer_get(fb_primary);
	retained->fb[2] = fb_overlay;
	drm_framebuffer_get(fb_overlay);
	retained->request.surf_null[0] = false;
	retained->request.surf_null[1] = true;
	retained->request.surf_null[2] = false;
	retained->request.surf_null[3] = true;
	retained->request.swap.swap_enabled = BIT(0) | BIT(2);
	retained->request.swap.swap_completed = BIT(0) | BIT(2);
	dcp->iomfb.scanout = retained;

	/* Slot 2 detached while CRTC is off -> overlay_off becomes true. */
	iomfb_overlay_off_h17p(dcp, 2, true);
	KUNIT_EXPECT_TRUE(test, dcp->overlay_off);

	/* Wake/brightness replay must null slot 2 instead of replaying stale video. */
	mutex_lock(&dcp->iomfb.lock);
	dcp->swap.h17p = retained->request;
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.surf_null[2]);
	KUNIT_EXPECT_TRUE(test, !!(dcp->swap.h17p.swap.swap_enabled & BIT(2)));

	/*
	 * Next primary-only commit after wake copies retained->fb[2] into
	 * next_scanout: slot 2 does not count as keeping a surface on screen,
	 * iomfb_prepare_cursor_h17p() nulls slot 2, and completion retires it.
	 */
	next = kzalloc_obj(*next);
	KUNIT_ASSERT_NOT_NULL(test, next);
	INIT_LIST_HEAD(&next->link);
	next->fb[0] = fb_primary;
	drm_framebuffer_get(fb_primary);
	next->fb[2] = fb_overlay;
	drm_framebuffer_get(fb_overlay);
	dcp->iomfb.next_scanout = next;

	KUNIT_EXPECT_FALSE(test, iomfb_scanout_keeps_surface_h17p(dcp, BIT(0)));

	memset(&dcp->swap.h17p, 0, sizeof(dcp->swap.h17p));
	dcp->swap.h17p.surf_null[0] = false;
	dcp->swap.h17p.surf_null[1] = true;
	dcp->swap.h17p.surf_null[2] = true;
	dcp->swap.h17p.surf_null[3] = true;
	dcp->swap.h17p.swap.swap_enabled = BIT(0);
	dcp->swap.h17p.swap.swap_completed = BIT(0);

	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_TRUE(test, dcp->swap.h17p.surf_null[2]);
	KUNIT_EXPECT_TRUE(test, !!(dcp->swap.h17p.swap.swap_enabled & BIT(2)));

	iomfb_scanout_complete_h17p(dcp, true);
	KUNIT_EXPECT_PTR_EQ(test, dcp->iomfb.scanout, next);
	KUNIT_EXPECT_NULL(test, dcp->iomfb.scanout->fb[2]);
	KUNIT_EXPECT_FALSE(test,
			   !!(dcp->iomfb.scanout->request.swap.swap_enabled & BIT(2)));
	KUNIT_EXPECT_EQ(test, kref_read(&fb_overlay->base.refcount), 1U);

	/* Once retired, subsequent primary-only commits leave slot 2 untouched. */
	memset(&dcp->swap.h17p, 0, sizeof(dcp->swap.h17p));
	dcp->swap.h17p.surf_null[0] = false;
	dcp->swap.h17p.surf_null[1] = true;
	dcp->swap.h17p.surf_null[2] = true;
	dcp->swap.h17p.surf_null[3] = true;
	dcp->swap.h17p.swap.swap_enabled = BIT(0);
	dcp->swap.h17p.swap.swap_completed = BIT(0);

	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, !!(dcp->swap.h17p.swap.swap_enabled & BIT(2)));

	drm_framebuffer_put(dcp->iomfb.scanout->fb[0]);
	kfree(dcp->iomfb.scanout);
	dcp->iomfb.scanout = NULL;
	mutex_unlock(&dcp->iomfb.lock);
}

static void v27_layer_fb_free(struct kref *kref)
{
}

/*
 * DCP blends three layers: a present that shows the capture indicator nulls
 * the auxiliary overlay's slot, whether it sets the indicator itself or leaves
 * the image of the retained scanout, and the next one without the indicator
 * shows the overlay again. The primary and the cursor stay.
 */
static void v27_3plane_indicator_takes_layer_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct iomfb_scanout_h17p *first, *next;
	struct drm_framebuffer *fb;
	unsigned int i;

	/* One framebuffer per slot. */
	fb = kunit_kcalloc(test, 4, sizeof(*fb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fb);
	for (i = 0; i < 4; i++) {
		kref_init(&fb[i].base.refcount);
		fb[i].base.free_cb = v27_layer_fb_free;
	}

	dcp->cursor_has_surf = true;
	dcp->cursor_surf = 1;
	dcp->cursor_off = false;
	dcp->overlay_has_surf = true;
	dcp->overlay_surf = 2;
	dcp->overlay_off = false;
	spin_lock_init(&dcp->camera_ind.lock);
	dcp->camera_ind.has_surf = true;
	dcp->camera_ind.surf = 3;

	first = kzalloc_obj(*first);
	next = kzalloc_obj(*next);
	KUNIT_ASSERT_TRUE(test, first && next);
	INIT_LIST_HEAD(&first->link);
	INIT_LIST_HEAD(&next->link);
	/* On the panel: primary, cursor and overlay. */
	for (i = 0; i < 3; i++) {
		first->fb[i] = &fb[i];
		drm_framebuffer_get(&fb[i]);
		next->fb[i] = &fb[i];
		drm_framebuffer_get(&fb[i]);
	}
	next->fb[3] = &fb[3];
	drm_framebuffer_get(&fb[3]);

	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.scanout = first;

	/* Without the indicator the overlay's slot is sent as it was built. */
	memset(req, 0, sizeof(*req));
	req->surf_null[3] = true;
	req->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2);
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, req->surf_null[2]);
	KUNIT_EXPECT_EQ(test, req->swap.swap_enabled, (u32)(BIT(0) | BIT(1) | BIT(2)));

	/* All four in one present: checked before the indicator was asked for. */
	dcp->iomfb.next_scanout = next;
	memset(req, 0, sizeof(*req));
	req->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2) | BIT(3);
	req->swap.swap_completed = req->swap.swap_enabled;
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, req->surf_null[0]);
	KUNIT_EXPECT_FALSE(test, req->surf_null[1]);
	KUNIT_EXPECT_TRUE(test, req->surf_null[2]);
	KUNIT_EXPECT_FALSE(test, req->surf_null[3]);
	KUNIT_EXPECT_TRUE(test, !!(req->swap.swap_enabled & BIT(2)));
	/* Nothing of the overlay stays on the panel. */
	KUNIT_EXPECT_FALSE(test, iomfb_scanout_keeps_surface_h17p(dcp, BIT(0) | BIT(1) | BIT(3)));

	/* Its completion lets go of the overlay's framebuffer. */
	next->fb[3] = NULL;
	drm_framebuffer_put(&fb[3]);
	dcp->camera_ind.has_surf = false;
	iomfb_scanout_complete_h17p(dcp, true);
	dcp->camera_ind.has_surf = true;
	KUNIT_ASSERT_PTR_EQ(test, dcp->iomfb.scanout, next);
	KUNIT_EXPECT_NULL(test, next->fb[2]);
	KUNIT_EXPECT_EQ(test, kref_read(&fb[2].base.refcount), 1U);

	/* A replay (brightness) while the panel still has the indicator. */
	next->fb[3] = &fb[3];
	drm_framebuffer_get(&fb[3]);
	next->fb[2] = &fb[2];
	drm_framebuffer_get(&fb[2]);
	memset(req, 0, sizeof(*req));
	req->swap.swap_enabled = BIT(0);
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_TRUE(test, req->surf_null[2]);
	KUNIT_EXPECT_TRUE(test, !!(req->swap.swap_enabled & BIT(2)));

	/* The indicator is gone and the commit carries the overlay again. */
	next->fb[3] = NULL;
	drm_framebuffer_put(&fb[3]);
	next->fb[2] = NULL;
	drm_framebuffer_put(&fb[2]);
	memset(req, 0, sizeof(*req));
	req->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2);
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, req->surf_null[2]);
	KUNIT_EXPECT_TRUE(test, !!(req->swap.swap_enabled & BIT(2)));

	for (i = 0; i < 2; i++)
		drm_framebuffer_put(next->fb[i]);
	kfree(next);
	dcp->iomfb.scanout = NULL;
	mutex_unlock(&dcp->iomfb.lock);
	for (i = 0; i < 4; i++)
		KUNIT_EXPECT_EQ(test, kref_read(&fb[i].base.refcount), 1U);
}

/*
 * The calls of one present in their order: the swap builder puts the indicator
 * into the snapshot, then the start of the swap nulls the overlay, and the
 * completion retires it. The present after the indicator has both slots free.
 */
static void v27_3plane_indicator_present_test(struct kunit *test)
{
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	struct iomfb_scanout_h17p *with, *without;
	struct dcp_indicator_frame *ind;
	struct drm_framebuffer *fb;
	bool was_shown = true;
	unsigned int i;

	fb = kunit_kcalloc(test, 3, sizeof(*fb), GFP_KERNEL);
	ind = kunit_kzalloc(test, sizeof(*ind), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, fb && ind);
	for (i = 0; i < 3; i++) {
		kref_init(&fb[i].base.refcount);
		fb[i].base.free_cb = v27_layer_fb_free;
	}
	kref_init(&ind->fb.base.refcount);
	ind->fb.base.free_cb = v27_layer_fb_free;

	dcp->cursor_has_surf = true;
	dcp->cursor_surf = 1;
	dcp->overlay_has_surf = true;
	dcp->overlay_surf = 2;
	spin_lock_init(&dcp->camera_ind.lock);
	dcp->camera_ind.has_surf = true;
	dcp->camera_ind.surf = 3;

	with = kzalloc_obj(*with);
	without = kzalloc_obj(*without);
	KUNIT_ASSERT_TRUE(test, with && without);
	INIT_LIST_HEAD(&with->link);
	INIT_LIST_HEAD(&without->link);
	for (i = 0; i < 3; i++) {
		with->fb[i] = &fb[i];
		drm_framebuffer_get(&fb[i]);
		without->fb[i] = &fb[i];
		drm_framebuffer_get(&fb[i]);
	}

	mutex_lock(&dcp->iomfb.lock);
	dcp->iomfb.next_scanout = with;
	memset(req, 0, sizeof(*req));
	req->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2) | BIT(3);
	req->swap.swap_completed = req->swap.swap_enabled;
	/* The snapshot takes the caller's reference of the image. */
	drm_framebuffer_get(&ind->fb);
	KUNIT_EXPECT_TRUE(test, iomfb_scanout_set_indicator_h17p(dcp, ind, &was_shown));
	KUNIT_EXPECT_FALSE(test, was_shown);
	KUNIT_EXPECT_PTR_EQ(test, with->fb[3], &ind->fb);
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, req->surf_null[0]);
	KUNIT_EXPECT_FALSE(test, req->surf_null[1]);
	KUNIT_EXPECT_TRUE(test, req->surf_null[2]);
	KUNIT_EXPECT_FALSE(test, req->surf_null[3]);
	iomfb_scanout_complete_h17p(dcp, true);
	KUNIT_ASSERT_PTR_EQ(test, dcp->iomfb.scanout, with);
	KUNIT_EXPECT_NULL(test, with->fb[2]);
	KUNIT_EXPECT_PTR_EQ(test, with->fb[3], &ind->fb);

	/* The indicator goes: this present shows the overlay again. */
	dcp->iomfb.next_scanout = without;
	memset(req, 0, sizeof(*req));
	req->swap.swap_enabled = BIT(0) | BIT(1) | BIT(2) | BIT(3);
	req->swap.swap_completed = req->swap.swap_enabled;
	req->surf_null[3] = true;
	KUNIT_EXPECT_FALSE(test, iomfb_scanout_set_indicator_h17p(dcp, NULL, &was_shown));
	KUNIT_EXPECT_TRUE(test, was_shown);
	iomfb_prepare_cursor_h17p(dcp);
	KUNIT_EXPECT_FALSE(test, req->surf_null[2]);
	iomfb_scanout_complete_h17p(dcp, true);
	KUNIT_ASSERT_PTR_EQ(test, dcp->iomfb.scanout, without);
	KUNIT_EXPECT_PTR_EQ(test, without->fb[2], &fb[2]);
	KUNIT_EXPECT_NULL(test, without->fb[3]);
	KUNIT_EXPECT_EQ(test, kref_read(&ind->fb.base.refcount), 1U);

	for (i = 0; i < 3; i++) {
		KUNIT_EXPECT_EQ(test, kref_read(&fb[i].base.refcount), 2U);
		drm_framebuffer_put(without->fb[i]);
	}
	kfree(without);
	dcp->iomfb.scanout = NULL;
	mutex_unlock(&dcp->iomfb.lock);
}

/*
 * While the capture indicator is wanted, a commit cannot turn the auxiliary
 * overlay on, move it or give it a new picture. The same picture in the same
 * place (the driver's own commits, a mode set) and resume pass, as do the
 * other planes.
 */
static void v27_3plane_indicator_refuses_overlay_test(struct kunit *test)
{
	struct {
		struct apple_plane plane;
		struct apple_plane_state old, new;
		struct drm_atomic_commit commit;
	} *f;
	struct apple_dcp *dcp = v27_opaque_x_dcp(test, "27.2.0",
						 DCP_IOMFB_METHODS_DEFAULT);
	struct drm_framebuffer *fb;
	struct drm_crtc *crtc;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	fb = kunit_kcalloc(test, 2, sizeof(*fb), GFP_KERNEL);
	crtc = kunit_kzalloc(test, sizeof(*crtc), GFP_KERNEL);
	KUNIT_ASSERT_TRUE(test, f && fb && crtc);
	spin_lock_init(&dcp->camera_ind.lock);
	dcp->camera_ind.has_surf = true;
	dcp->camera_ind.surf = 3;
	dcp->overlay_has_surf = true;
	dcp->overlay_surf = 2;
	f->plane.base.type = DRM_PLANE_TYPE_OVERLAY;
	f->plane.iomfb_surf = 2;
	f->old.base.crtc = crtc;
	f->old.base.fb = &fb[0];
	f->old.base.visible = true;
	f->new.base.plane = &f->plane.base;
	f->new.base.crtc = crtc;
	f->new.base.fb = &fb[1];
	f->new.base.visible = true;

	/* Not wanted: free to use. */
	KUNIT_EXPECT_FALSE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						       &f->new.base));
	dcp->camera_ind.want.mask = 1;
	KUNIT_EXPECT_TRUE(test, dcp_indicator_wanted(dcp));
	/* A new picture, then turning it on. */
	KUNIT_EXPECT_TRUE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						      &f->new.base));
	f->old.base.fb = &fb[1];
	f->old.base.visible = false;
	KUNIT_EXPECT_TRUE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						      &f->new.base));
	/* The same picture. */
	f->old.base.visible = true;
	KUNIT_EXPECT_FALSE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						       &f->new.base));
	/* The same picture moved, resized or cropped differently. */
	f->new.base.crtc_x = 8;
	KUNIT_EXPECT_TRUE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						      &f->new.base));
	f->new.base.crtc_x = 0;
	f->new.base.crtc_w = 640;
	KUNIT_EXPECT_TRUE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						      &f->new.base));
	f->new.base.crtc_w = 0;
	f->new.base.src_h = 360 << 16;
	KUNIT_EXPECT_TRUE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						      &f->new.base));
	f->new.base.src_h = 0;
	/* Resume puts back what the suspend took off. */
	f->old.base.visible = false;
	f->commit.duplicated = true;
	KUNIT_EXPECT_FALSE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						       &f->new.base));
	f->commit.duplicated = false;
	/* Another surface, and a display without the indicator's surface. */
	f->plane.iomfb_surf = 1;
	KUNIT_EXPECT_FALSE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						       &f->new.base));
	f->plane.iomfb_surf = 2;
	dcp->camera_ind.has_surf = false;
	KUNIT_EXPECT_FALSE(test, apple_overlay_blocked(dcp, &f->commit, &f->old.base,
						       &f->new.base));
}

/*
 * T6041 (M4 Pro/Max) internal mini-LED panels on firmware 27.2 enable
 * static-frame idle caching with PRC property-114 gating and BLM settling,
 * enter idle replay cleanly on static single-surface frames, disarm when a
 * secondary surface is present, and stay disabled on desktop 26.6 firmware.
 */
static void v27_idle_t6041_panel_test(struct kunit *test)
{
	struct v27_idle_test *t = v27_idle_test_init(test, false);
	struct apple_dcp *dcp = &t->dcp;
	const struct dcp_method_entry *m272;
	const char *missing;
	unsigned int num_missing;

	KUNIT_ASSERT_EQ(test, dcp_v27_admission("27.2.0", &m272,
						&missing, &num_missing),
			DCP_V27_ADMITTED);

	dcp->hw = apple_dcp_hw_t6041;
	dcp->panel.has_mini_led = true;
	dcp->v27_methods = m272;

	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_supported(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_prc_cal_needed(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_idle_cache_disable_prc(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_v27_blm_settle_supported(dcp));

	/* Static single-surface present negotiates and enters idle cache replay. */
	v27_idle_test_present_static(t);
	v27_idle_test_trigger_worker(dcp);
	flush_work(&dcp->iomfb.work);
	flush_work(&t->ack_work);
	KUNIT_ASSERT_TRUE(test, t->saw_negotiate);
	KUNIT_ASSERT_TRUE(test, dcp->v27_idle_method_set);

	v27_replay_drive_submit(t);
	KUNIT_ASSERT_NOT_NULL(test, dcp->v27_idle_obj);
	v27_expect_replay_geometry(test, t, dcp->v27_idle_obj->dma_addr,
				   8, 2, false);
	KUNIT_EXPECT_EQ(test, dcp->v27_idle_entries, 1ULL);
	KUNIT_EXPECT_TRUE(test, dcp->v27_idle_registered);

	/* Multi-surface present (e.g. active cursor) disarms idle cache cleanly. */
	iomfb_v27_idle_cache_on_present(dcp, &v27_test_surf,
					&v27_test_rect, &v27_test_rect, false);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_pending_valid);
	KUNIT_EXPECT_FALSE(test, dcp->v27_idle_template_valid);

	/* Desktop 26.6 firmware keeps firmware-27 idle caching off. */
	dcp->fw_compat = DCP_FIRMWARE_V_26_6_DESKTOP;
	KUNIT_EXPECT_FALSE(test, dcp_v27_idle_cache_supported(dcp));
	KUNIT_EXPECT_FALSE(test, dcp_v27_prc_cal_needed(dcp));
	dcp->fw_compat = DCP_FIRMWARE_V_27_0;
}

static struct kunit_case v27_cases[] = {
	KUNIT_CASE(v27_complete_table_admits_test),
	KUNIT_CASE(v27_unusable_table_refuses_test),
	KUNIT_CASE(v27_older_firmware_not_v27_test),
	KUNIT_CASE(v27_opaque_x_property_test),
	KUNIT_CASE(v27_h17p_27_2_table_test),
	KUNIT_CASE(v27_variant_lookup_test),
	KUNIT_CASE(v27_opaque_x_id_gate_test),
	KUNIT_CASE(v27_opaque_x_refusal_not_fatal_test),
	KUNIT_CASE(v27_opaque_x_primary_formats_test),
	KUNIT_CASE(v27_opaque_x_verified_test),
	KUNIT_CASE(v27_opaque_x_queue_path_test),
	KUNIT_CASE(v27_opaque_x_queue_send_failure_test),
	KUNIT_CASE(v27_rt_bw_short_reply_test),
	KUNIT_CASE(v27_rt_bw_extended_reply_test),
	KUNIT_CASE(v27_rt_bw_doorbell_reply_test),
	KUNIT_CASE(v27_rt_bw_malformed_test),
	KUNIT_CASE(v27_rt_bw_short_slot_test),
	KUNIT_CASE(v27_idle_failed_submit_unwind_test),
	KUNIT_CASE(v27_idle_unwind_preserves_outer_callback_and_pin_test),
	KUNIT_CASE(v27_replay_late_completion_test),
	KUNIT_CASE(v27_replay_reset_test),
	KUNIT_CASE(v27_blm_submit_failure_unwind_test),
	KUNIT_CASE(v27_blm_reject_reply_unwind_test),
	KUNIT_CASE(v27_blm_ambiguous_reply_retains_fb_test),
	KUNIT_CASE(v27_blm_a407_replay_test),
	KUNIT_CASE(v27_idle_a407_replay_test),
	KUNIT_CASE(v27_prc_s2r_power_wake_test),
	KUNIT_CASE(v27_idle_profile_default_off_test),
	KUNIT_CASE(v27_idle_skips_unshadowed_fbdev_test),
	KUNIT_CASE(v27_idle_skips_scaled_geometry_test),
	KUNIT_CASE(v27_idle_skips_partial_surface_test),
	KUNIT_CASE(v27_idle_dirtyfb_commits_on_replay_capable_fb_test),
	KUNIT_CASE(v27_hdmi_pq_from_sdr_test),
	KUNIT_CASE(v27_vrr_reselect_test),
	KUNIT_CASE(v27_external_backlight_apply_test),
	KUNIT_CASE(v27_external_backlight_update_test),
	KUNIT_CASE(v27_panel_edr_reference_test),
	KUNIT_CASE(v27_surface_sweep_test),
	KUNIT_CASE(v27_surface_formats_test),
	KUNIT_CASE(v27_fp16_headroom_test),
	KUNIT_CASE(v27_linear_fp16_scope_test),
	KUNIT_CASE(v27_trc_round_trip_test),
	KUNIT_CASE(v27_trc_probe_test),
	KUNIT_CASE(v27_trc_probe_timeout_test),
	KUNIT_CASE(v27_trc_contrast_test),
	KUNIT_CASE(v27_trc_busy_notify_test),
	KUNIT_CASE(v27_trc_peer_test),
	KUNIT_CASE(v27_trc_peer_matrix_test),
	KUNIT_CASE(v27_trc_peer_identity_test),
	KUNIT_CASE(v27_trc_gain_test),
	KUNIT_CASE(v27_trc_inherited_test),
	KUNIT_CASE(v27_trc_reset_test),
	KUNIT_CASE(v27_trc_uncertain_test),
	KUNIT_CASE(v27_trc_reservation_test),
	KUNIT_CASE(v27_trc_restore_test),
	KUNIT_CASE(v27_trc_cancel_failed_test),
	KUNIT_CASE(v27_trc_wire_reject_test),
	KUNIT_CASE(v27_trc_wire_accept_test),
	KUNIT_CASE(v27_trc_dropped_handoff_test),
	KUNIT_CASE(v27_trc_replay_space_test),
	KUNIT_CASE(v27_trc_retained_pq_test),
	KUNIT_CASE(v27_trc_local_abort_test),
	KUNIT_CASE(v27_trc_first_timeout_test),
	KUNIT_CASE(v27_trc_block_timeout_test),
	KUNIT_CASE(v27_trc_submit_timeout_test),
	KUNIT_CASE(v27_trc_plain_timeout_test),
	KUNIT_CASE(v27_trc_late_start_test),
	KUNIT_CASE(v27_trc_clear_primary_test),
	KUNIT_CASE(v27_trc_displayed_gain_test),
	KUNIT_CASE(v27_trc_dropped_tick_test),
	KUNIT_CASE(v27_trc_sdr_fade_test),
	KUNIT_CASE(v27_trc_retained_sdr_test),
	KUNIT_CASE(v27_trc_power_cycle_test),
	KUNIT_CASE(v27_trc_unity_retry_test),
	KUNIT_CASE(v27_trc_scope_test),
	KUNIT_CASE(v27_trc_matrix_pair_test),
	KUNIT_CASE(v27_trc_matrix_foreign_test),
	KUNIT_CASE(v27_trc_matrix_recovery_test),
	KUNIT_CASE(v27_trc_partial_swap_test),
	KUNIT_CASE(v27_panel_curve_clear_active_test),
	KUNIT_CASE(v27_panel_curve_clear_absent_test),
	KUNIT_CASE(v27_panel_curve_read_error_test),
	KUNIT_CASE(v27_panel_curve_clear_error_once_test),
	KUNIT_CASE(v27_pq_curves_set_clear_test),
	KUNIT_CASE(v27_pq_curves_refused_test),
	KUNIT_CASE(v27_pq_curves_clear_error_test),
	KUNIT_CASE(v27_pq_curves_unsupported_test),
	KUNIT_CASE(v27_fp16_retained_backlight_test),
	KUNIT_CASE(v27_panel_edr_wind_down_test),
	KUNIT_CASE(v27_panel_edr_hold_until_backlight_test),
	KUNIT_CASE(v27_panel_edr_s2idle_zero_before_d598_test),
	KUNIT_CASE(v27_panel_edr_poweroff_sdr_no_boost_test),
	KUNIT_CASE(v27_present_matrix_restores_cached_ctm_test),
	KUNIT_CASE(v27_ctm_only_commit_test),
	KUNIT_CASE(v27_apply_backlight_test),
	KUNIT_CASE(v27_multi_surface_idle_blm_disarm_test),
	KUNIT_CASE(v27_blm_subzone_damage_skip_test),
	KUNIT_CASE(v27_idle_cache_disable_prc_gating_test),
	KUNIT_CASE(v27_prc_cal_parse_test),
	KUNIT_CASE(v27_prc_restart_and_dpms_guard_test),
	KUNIT_CASE(v27_cursor_plane_opaque_x_test),
	KUNIT_CASE(v27_overlay_over_xrgb_test),
	KUNIT_CASE(v27_dfb_register_reply_test),
	KUNIT_CASE(v27_notification_callbacks_test),
	KUNIT_CASE(v27_idle_linear_element_geometry_test),
	KUNIT_CASE(v27_idle_flush_notch_geometry_test),
	KUNIT_CASE(v27_idle_flush_scaled_mode_test),
	KUNIT_CASE(v27_clear_start_invalidates_slot0_test),
	KUNIT_CASE(v27_primary_only_and_clear_flush_test),
	KUNIT_CASE(v27_idle_edr_skip_test),
	KUNIT_CASE(v27_idle_pinned_descriptor_change_test),
	KUNIT_CASE(v27_fastset_invalidates_idle_and_blm_test),
	KUNIT_CASE(v27_3plane_overlay_and_cursor_test),
	KUNIT_CASE(v27_3plane_overlay_retire_on_wake_test),
	KUNIT_CASE(v27_3plane_indicator_takes_layer_test),
	KUNIT_CASE(v27_3plane_indicator_present_test),
	KUNIT_CASE(v27_3plane_indicator_refuses_overlay_test),
	KUNIT_CASE(v27_idle_t6041_panel_test),
	{}
};

static struct kunit_suite v27_suite = {
	.name = "apple-dcp-v27",
	.test_cases = v27_cases,
};

kunit_test_suite(v27_suite);

MODULE_LICENSE("Dual MIT/GPL");
