// SPDX-License-Identifier: GPL-2.0-only
/* Included by dcp.c to exercise the firmware-27 allocator and atomic check. */
#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

struct dcp_peer_fixture {
	struct drm_device drm;
	struct apple_connector connector;
	struct platform_device pdev[2];
	struct apple_crtc crtc[2];
	struct drm_crtc_state state[2];
	struct drm_atomic_commit commit;
	struct __drm_crtcs_state crtcs[2];
	struct apple_dcp *primary, *peer;
	struct dcp_display_hints request, reply;
	struct dcp_peer_video_wait *late;
	bool merge, reject_insert, reject_mode, strand_primary, stop_timeout;
	unsigned int inserted, stopped, selected, powered, dsc_calls;
	bool withdraw_video, withdraw_insert, withdraw_power, dsc;
	bool fail_prepare, fail_finish, fail_manage;
	struct delayed_work start;
};

/* Tests advance the worker explicitly, after injecting the next callback. */
static void dcp_peer_test_withdraw(struct apple_dcp *dcp)
{
}

static int dcp_peer_fixture_init(struct kunit *test)
{
	struct dcp_peer_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	if (!f)
		return -ENOMEM;
	test->priv = f;
	kunit_activate_static_stub(test, dcp_peer_queue_withdraw_locked, dcp_peer_test_withdraw);
	INIT_LIST_HEAD(&f->drm.mode_config.crtc_list);
	f->commit.crtcs = f->crtcs;
	for (int i = 0; i < 2; i++) {
		struct apple_dcp *dcp = kunit_kzalloc(test, sizeof(*dcp), GFP_KERNEL);

		if (!dcp)
			return -ENOMEM;
		dcp->dev = kunit_device_register(test, i ? "secondary" : "primary");
		if (IS_ERR(dcp->dev))
			return PTR_ERR(dcp->dev);
		spin_lock_init(&dcp->mode_state.lock);
		mutex_init(&dcp->peer_link_lock);
		iomfb_queue_init(dcp);
		dcp->v27_methods = iomfb_v27_methods("27.2.0");
		dcp->pmp_display_acked = true;
		platform_set_drvdata(&f->pdev[i], dcp);
		dcp->crtc = &f->crtc[i];
		dcp->crtc->dcp = &f->pdev[i];
		dcp->crtc->base.dev = &f->drm;
		dcp->crtc->base.index = i;
		dcp->crtc->base.state = &f->state[i];
		list_add_tail(&dcp->crtc->base.head, &f->drm.mode_config.crtc_list);
		dcp->hw = apple_dcp_hw_t6031_dcpext;
		dcp->hw.v27_peer_role = i ? DCP_PEER_SECONDARY : DCP_PEER_PRIMARY;
		dcp->index = i + 1;
		dcp->fw_compat = DCP_FIRMWARE_V_27_0;
		dcp->active = true;
		dcp->ext_idle_state = DCP_EXT_IDLE_ON;
		dcp->dptxport[0].enabled = true;
		dcp->dptxport[0].caps = (struct dcp_dptx_caps) {
			.width = 6144, .total_rate = 1438000000, .active_rate = 1274019840,
		};
	}

	f->primary = platform_get_drvdata(&f->pdev[0]);
	f->peer = platform_get_drvdata(&f->pdev[1]);
	f->primary->fixed_phy = (struct phy *)f;
	f->primary->nr_typec_routes = 3;
	f->primary->dptxport[0].connected = true;
	f->primary->peer_link = DCP_PEER_ATTACHED;
	f->primary->peer_generation = 1;
	f->state[0].enable = true;
	f->state[0].active = true;
	f->state[0].mode_changed = true;
	f->state[0].mode.hdisplay = 5120;
	f->state[0].mode.vdisplay = 2160;
	f->state[0].mode.clock = 2070420;
	f->request.hints[0] = 1;
	put_unaligned_le32(5120, f->request.hints + 0x38);
	put_unaligned_le32(2160, f->request.hints + 0x3c);
	put_unaligned_le32(2070420000, f->request.hints + 0x40);
	put_unaligned_le32(1824768000, f->request.hints + 0x44);
	return 0;
}

static int dcp_peer_allocate(struct dcp_peer_fixture *f)
{
	return dcp_peer_hints_v27(f->primary, &f->primary->dptxport[0],
				  &f->request, sizeof(f->request), &f->reply, sizeof(f->reply));
}

static void dcp_peer_budget_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	KUNIT_EXPECT_FALSE(test, dcp_peer_needs_pair_v27(dcp, 3840, 1438000));
	KUNIT_EXPECT_TRUE(test, dcp_peer_needs_pair_v27(dcp, 3840, 1438001));
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2070420));
	f->state[0].active_changed = true;
	f->state[0].active = false;
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
	f->state[0].active = true;
	dcp->dptxport[0].connected = false;
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
	dcp->dptxport[0].connected = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), -EINVAL);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_PTR_EQ(test, f->peer->peer_owner, dcp);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->reply.primary_id), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->reply.peer_id), 2U);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 1);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2070420));
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), -EINVAL);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2876001));
	f->state[1].enable = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(f->peer, &f->commit, &f->state[1]), -EINVAL);
	f->state[1].enable = false;
	f->state[1].active = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), -EINVAL);
	f->state[1].active = false;

	/* Firmware releases the reservation for the 100 Hz timing. */
	put_unaligned_le32(1196340000, f->request.hints + 0x40);
	put_unaligned_le32(1105920000, f->request.hints + 0x44);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);
	f->state[0].mode.clock = 1196340;
	KUNIT_EXPECT_FALSE(test, dcp_peer_needs_pair_v27(dcp, 3840, 1196340));
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
}

static void dcp_peer_reallocation_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	dcp->peer_transition_active = true;
	f->request.hints[0] = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_TRUE(test, dcp_peer_link_busy_v27(dcp));
	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_TRUE(test, dcp->peer_release_pending);
	dcp_peer_transition_end(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_FALSE(test, dcp_peer_link_busy_v27(dcp));

	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_FALSE(test, f->peer->peer_tiling.display_id_valid);
	f->request.hints[0] |= 2;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);

	/* A dedicated secondary cannot be borrowed by the automatic pool. */
	dcp->hw.v27_peer_role = DCP_PEER_AUTO;
	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	f->peer->hw.v27_peer_role = DCP_PEER_AUTO;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
}

static void dcp_peer_refusal_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *p = f->peer;

#define REFUSE(field, value) do {						\
	typeof(p->field) saved = p->field;					\
	p->field = value;							\
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);				\
	KUNIT_EXPECT_EQ_MSG(test, f->reply.extra_pipes, 0, #field);		\
	KUNIT_ASSERT_NULL(test, f->primary->peer_reserved);			\
	p->field = saved;							\
} while (0)
	REFUSE(hw.v27_peer_role, DCP_PEER_AUTO);
	REFUSE(index, 1);
	REFUSE(dptx_die, 1);
	REFUSE(fixed_phy, (struct phy *)f);
	REFUSE(nr_typec_routes, 1);
	REFUSE(connector, &f->connector);
	REFUSE(ext_idle_state, DCP_EXT_IDLE_CLOSED);
	REFUSE(sleep_v27_closed, true);
	REFUSE(dptxport[0].enabled, false);
	REFUSE(dptxport[0].caps.total_rate, 1437999999);
	REFUSE(dptxport[1].connected, true);
	REFUSE(crashed, true);
	REFUSE(pmp_display_acked, false);
	REFUSE(peer_unbinding, true);
	REFUSE(active, false);
	REFUSE(dptxport[0].release_owed, true);
#undef REFUSE
	f->request.hints[0] |= 2;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
}

/* Emulate the transport after the real 27.2 method translation. */
static int dcp_peer_test_push(struct apple_dcp *dcp, bool independent,
			      const struct dcp_method_entry *method, void *in,
			      size_t in_size, struct dcp_peer_video_wait *wait)
{
	struct kunit *test = kunit_get_current_test();
	struct dcp_peer_fixture *f = test->priv;
	const char *tag = method->tag;
	u8 reply[sizeof(wait->reply)] = {};

	if (!memcmp(tag, "A364", 4)) {
		struct dcp_peer_get_video_resp_v27 *video = (void *)reply;

		if (f->withdraw_video) {
			f->request.hints[0] = 0;
			KUNIT_EXPECT_EQ(test, dcp_peer_allocate(f), 0);
		}
		video->success = 1;
		video->requires_merge = f->merge;
		put_unaligned_le32(5120, video->video.timing + 8);
		put_unaligned_le32(2160, video->video.timing + 0x28);
		put_unaligned_le32(2070420000, video->video.timing + 0x44);
	} else if (!memcmp(tag, "A365", 4)) {
		struct dcp_peer_insert_video_req_v27 *req = in;
		struct dcp_peer_insert_video_resp_v27 *resp = (void *)reply;

		f->inserted++;
		KUNIT_EXPECT_EQ(test, get_unaligned_le32(req->video.timing + 8), 2560U);
		resp->video = req->video;
		resp->success = !(f->reject_insert && dcp == f->peer);
		if (f->withdraw_insert && dcp == f->peer) {
			f->request.hints[0] = 0;
			KUNIT_EXPECT_EQ(test, dcp_peer_allocate(f), 0);
		}
	} else if (!memcmp(tag, "A463", 4)) {
		u32 phase = 2;

		f->selected++;
		if (dcp == f->primary) {
			KUNIT_EXPECT_TRUE(test, dcp_peer_tiling_state_v27(dcp, true, 1, 10,
									   &phase));
			if (f->strand_primary) {
				kref_get(&wait->refs);
				f->late = wait;
				return 0;
			}
			reply[0] = f->reject_mode;
		} else {
			reply[0] = f->strand_primary;
		}
	} else if (!memcmp(tag, "A534", 4) && !get_unaligned_le64(in)) {
		f->stopped++;
		if (f->stop_timeout && dcp == f->peer)
			return -ETIMEDOUT;
	} else if (!memcmp(tag, "A534", 4)) {
		f->powered++;
		if (f->withdraw_power && dcp == f->peer)
			dcp_peer_retire_link(f->primary);
	} else if (!memcmp(tag, "A369", 4)) {
		KUNIT_EXPECT_TRUE(test, independent);
		reply[0] = f->dsc;
	} else if (!memcmp(tag, "A367", 4) || !memcmp(tag, "A370", 4) ||
		   !memcmp(tag, "A372", 4)) {
		KUNIT_EXPECT_TRUE(test, independent);
		reply[0] = 0x51;
		f->dsc_calls++;
	} else if (!memcmp(tag, "A368", 4) || !memcmp(tag, "A371", 4) ||
		   !memcmp(tag, "A373", 4)) {
		KUNIT_EXPECT_FALSE(test, independent);
		KUNIT_EXPECT_EQ(test, *(u8 *)in, 0x51);
		f->dsc_calls++;
	} else if ((!memcmp(tag, "A362", 4) && f->fail_manage && dcp == f->peer) ||
		   (!memcmp(tag, "A461", 4) && f->fail_prepare) ||
		   (!memcmp(tag, "A499", 4) && f->fail_finish)) {
		return -EIO;
	}

	kref_get(&wait->refs);
	dcp_peer_video_done(dcp, reply, wait);
	return 0;
}

static void dcp_peer_partial_stop_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 0);
	f->merge = true;
	f->reject_insert = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -EIO);
	KUNIT_EXPECT_EQ(test, f->inserted, 2U);
	KUNIT_EXPECT_TRUE(test, dcp->peer_session && f->peer->peer_session);
	KUNIT_EXPECT_FALSE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_TRUE(test, IS_ERR(dcp_peer_scanout_v27(dcp)));
	f->request.hints[0] = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2070420));
	KUNIT_ASSERT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_EQ(test, f->stopped, 4U);
	KUNIT_EXPECT_NULL(test, dcp->peer_session);
	KUNIT_EXPECT_NULL(test, f->peer->peer_session);
	KUNIT_EXPECT_FALSE(test, dcp_peer_stop_needed_v27(dcp));
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);

	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_FALSE(test, dcp->peer_tiling.display_id_valid);
	KUNIT_EXPECT_FALSE(test, f->peer->peer_tiling.display_id_valid);
}

static void dcp_peer_modeset_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	/* Even with a reservation, only A364 can select a merged timing. */
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 6, 2, 0, 3840, 2070420), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->inserted, 0U);
	KUNIT_EXPECT_EQ(test, f->selected, 0U);
	f->merge = true;
	f->reject_mode = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -EIO);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_ASSERT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	f->reject_mode = false;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), 0);
	KUNIT_EXPECT_EQ(test, f->selected, 4U);
	KUNIT_EXPECT_PTR_EQ(test, dcp_peer_scanout_v27(dcp), f->peer);
	f->stop_timeout = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, f->peer->crashed);
	KUNIT_EXPECT_TRUE(test, dcp_test_session_retained(dcp->dev));
	KUNIT_EXPECT_TRUE(test, dcp_test_session_retained(f->peer->dev));
	KUNIT_EXPECT_TRUE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_TRUE(test, dcp_peer_link_busy_v27(dcp));
	KUNIT_EXPECT_TRUE(test, IS_ERR(dcp_peer_scanout_v27(dcp)));
	KUNIT_EXPECT_EQ(test, dcp_peer_allocate(f), -ENODEV);
}

static void dcp_peer_missing_reply_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;
	u32 status = 0;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = true;
	f->strand_primary = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ETIMEDOUT);
	KUNIT_ASSERT_NOT_NULL(test, f->late);
	dcp_peer_video_done(dcp, &status, f->late);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
	KUNIT_EXPECT_TRUE(test, f->peer->crashed);
	KUNIT_EXPECT_TRUE(test, dcp_peer_stop_needed_v27(dcp));
	KUNIT_EXPECT_FALSE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_TRUE(test, IS_ERR(dcp_peer_scanout_v27(dcp)));
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), -EIO);
	KUNIT_EXPECT_PTR_EQ(test, f->peer->peer_owner, dcp);
}

static void dcp_peer_split_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct dcp_swap_submit_req_v27 *left = &f->primary->present_v27;
	struct dcp_swap_submit_req_v27 *right = &f->primary->peer_present_v27;
	struct dcp_peer_frames_v27 frames = { .active = true };
	struct dcp_peer_video_data_v27 video = {};
	u32 done;
	bool shown;

	put_unaligned_le32(5120, video.timing + 8);
	put_unaligned_le32(2160, video.timing + 0x28);
	put_unaligned_le32(2070420000, video.timing + 0x44);
	dcp_peer_split_timing_v27(&video);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(video.timing + 8), 2560U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(video.timing + 0x28), 2160U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(video.timing + 0x44), 1035210000U);

	left->swap.src_rect[0] = (struct dcp_rect){ .w = 5120, .h = 2160 };
	left->swap.dst_rect[0] = left->swap.src_rect[0];
	left->surf_iova[0] = 0x10000000000ULL;
	dcp_peer_split_swap_v27(left, right, 2560);
	KUNIT_EXPECT_EQ(test, left->swap.src_rect[0].w, 2560U);
	KUNIT_EXPECT_EQ(test, right->swap.src_rect[0].x, 2560U);
	KUNIT_EXPECT_EQ(test, right->swap.dst_rect[0].x, 0U);
	KUNIT_EXPECT_EQ(test, right->surf_iova[0], left->surf_iova[0]);

	dcp_peer_frame_submit_v27(&frames, 42);
	KUNIT_EXPECT_FALSE(test, dcp_peer_frame_complete_v27(&frames, 1, 42, true, &done, &shown));
	KUNIT_EXPECT_TRUE(test, dcp_peer_frame_complete_v27(&frames, 0, 42, true, &done, &shown));
	KUNIT_EXPECT_EQ(test, done, 42U);
	KUNIT_EXPECT_TRUE(test, shown);
}

/* Unlike the sequence fixture, go through the actual method and push path. */
static void dcp_peer_test_method(struct apple_dcp *dcp, const struct dcp_method_entry *method,
				 dcp_callback_t cb, void *cookie)
{
	struct kunit *test = kunit_get_current_test();
	u32 reply = 0x42;

	KUNIT_EXPECT_EQ(test, memcmp(method->tag, "A461", 4), 0);
	cb(dcp, &reply, cookie);
}

static void dcp_peer_dispatch_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;
	u32 input = 2, output = 0;
	int ret;

	dcp->test_push = dcp_peer_test_method;
	scoped_guard(mutex, &dcp->iomfb.lock) {
		dcp->iomfb.owner = current;
		ret = dcp_peer_video_call(dcp, "A411", &input, 4, &output, 4);
		dcp->iomfb.owner = NULL;
	}
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, output, 0x42U);
	dcp->iomfb.stopped = true;
	ret = dcp_peer_video_call(dcp, "A411", &input, 4, &output, 4);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	dcp->hw.v27_peer_role = DCP_PEER_AUTO;
	ret = dcp_peer_video_call(dcp, "A411", &input, 4, &output, 4);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, dcp->crashed);
}

static void dcp_peer_preparation_failure_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = f->fail_manage = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -EIO);
	KUNIT_EXPECT_FALSE(test, dcp->peer_tiling.vftg);
	KUNIT_EXPECT_TRUE(test, dcp_peer_link_busy_v27(dcp));
	KUNIT_EXPECT_TRUE(test, dcp->peer_session && f->peer->peer_session);
	dcp_peer_retire_link(dcp);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), -EIO);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	f->fail_manage = false;
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_NULL(test, dcp->peer_session);
	KUNIT_EXPECT_NULL(test, f->peer->peer_session);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
}

static void dcp_peer_stale_recovery_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	/* IRQ recovery lost admission after retiring an already detached link. */
	dcp->dptxport[0].connected = false;
	dcp_peer_retire_link(dcp);
	guard(mutex)(&dcp->peer_link_lock);
	KUNIT_ASSERT_EQ(test, dcp_peer_finish_release_locked(dcp), 0);
	KUNIT_EXPECT_EQ(test, dcp->peer_link, DCP_PEER_DOWN);
}

static void dcp_peer_link_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	dcp_peer_retire_link(dcp);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ENODEV);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	dcp->peer_generation++;
	dcp->peer_link = DCP_PEER_TRAINING;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp->peer_link = DCP_PEER_ATTACHED;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ENODEV);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 6, 2, 0, 3840, 1196340), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->stopped, 0U);
	dcp_peer_display_ids_v27(dcp, 13, 14);
	f->merge = true;
	f->withdraw_video = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->stopped, 0U);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, dcp->peer_session);
	f->withdraw_video = false;
	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 13, 14);
	f->withdraw_insert = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->powered, 0U);
	KUNIT_EXPECT_EQ(test, f->selected, 0U);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	f->withdraw_insert = false;
	f->withdraw_power = true;
	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 13, 14);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -ENODEV);
	KUNIT_EXPECT_EQ(test, f->selected, 0U);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
}

static void dcp_peer_withdraw_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = f->dsc = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), 0);
	KUNIT_EXPECT_EQ(test, f->dsc_calls, 6U);
	KUNIT_EXPECT_TRUE(test, dcp_peer_present_allowed_v27(dcp));
	f->request.hints[0] = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_FALSE(test, dcp_peer_present_allowed_v27(dcp));
	KUNIT_EXPECT_PTR_EQ(test, dcp_peer_scanout_v27(dcp), f->peer);
	f->request.hints[0] = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_ASSERT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_FALSE(test, dcp->crashed);
	KUNIT_EXPECT_FALSE(test, f->peer->crashed);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 6, 2, 0, 3840, 1196340), -EOPNOTSUPP);
	KUNIT_EXPECT_TRUE(test, dcp_peer_present_allowed_v27(dcp));
	KUNIT_EXPECT_EQ(test, f->powered, 3U);
	dcp->dptxport[0].caps.total_rate = 0;
	KUNIT_EXPECT_FALSE(test, dcp_peer_needs_pair_v27(dcp, 3840, 1196340));
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2070420));
}

static void dcp_peer_auto_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = f->primary;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	dcp->hw.v27_peer_role = f->peer->hw.v27_peer_role = DCP_PEER_AUTO;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->fail_prepare = true;
	dcp->mode_state.valid = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp->mode_state.valid);
	f->fail_prepare = false;
	f->merge = f->dsc = f->fail_finish = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2070420), 0);
	KUNIT_EXPECT_EQ(test, f->dsc_calls, 6U);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
}

static void dcp_peer_fixture_exit(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;

	dcp_test_release_retained_session(f->primary->dev);
	dcp_test_release_retained_session(f->peer->dev);
}

static void dcp_peer_test_hotplug(struct work_struct *work) { }

static unsigned int dcp_peer_test_returns;

static void dcp_peer_test_returned(struct apple_dcp *dcp)
{
	dcp_peer_test_returns++;
}

static unsigned long dcp_peer_test_delay;

static void dcp_peer_test_returned_after(struct apple_dcp *dcp, unsigned long delay)
{
	dcp_peer_test_returns++;
	dcp_peer_test_delay = delay;
}

/* M3 Pro: both engines have outputs of their own, and a 4K display at 240 Hz. */
static struct apple_dcp *dcp_peer_shared_setup(struct dcp_peer_fixture *f)
{
	for (int i = 0; i < 2; i++) {
		struct apple_dcp *dcp = platform_get_drvdata(&f->pdev[i]);

		dcp->hw.v27_peer_role = DCP_PEER_SHARED;
		dcp->hw.v27_fallback_clock_khz = 0;
		dcp->nr_typec_routes = 3;
	}
	put_unaligned_le32(3840, f->request.hints + 0x38);
	put_unaligned_le32(2160, f->request.hints + 0x3c);
	put_unaligned_le32(2300000000U, f->request.hints + 0x40);
	put_unaligned_le32(1990656000, f->request.hints + 0x44);
	f->state[0].mode.hdisplay = 3840;
	f->state[0].mode.clock = 2300000;
	return f->primary;
}

static void dcp_peer_shared_lend_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);
	struct apple_dcp *p = f->peer;

	kunit_activate_static_stub(test, dcp_fabric_peer_returned_after,
				   dcp_peer_test_returned_after);
#define REFUSE(field, value) do {						\
	typeof(p->field) saved = p->field;					\
	p->field = value;							\
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);				\
	KUNIT_EXPECT_EQ_MSG(test, f->reply.extra_pipes, 0, #field);		\
	KUNIT_ASSERT_NULL(test, dcp->peer_reserved);				\
	p->field = saved;							\
} while (0)
	/* Any use of its outputs keeps an engine for its own display. */
	REFUSE(active_typec_route, &p->typec_routes[0]);
	REFUSE(typec_cable_connected, true);
	REFUSE(fixed_phy, (struct phy *)f);
	f->connector.connected = true;
	REFUSE(connector, &f->connector);
	REFUSE(peer_promised, jiffies + HZ);
	REFUSE(hw.v27_peer_role, DCP_PEER_AUTO);
#undef REFUSE
	/* Only the lower engine leads. */
	dcp->index = 2;
	p->index = 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	dcp->index = 1;
	p->index = 2;

	/* One engine drives 4K at 144 Hz. */
	put_unaligned_le32(1327000000, f->request.hints + 0x40);
	put_unaligned_le32(1194393600, f->request.hints + 0x44);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);

	dcp_peer_shared_setup(f);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 1);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, p);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
}

/* 7680x2160 up to 240 Hz: always wider than one engine, too fast for two at the top. */
static void dcp_peer_shared_wide_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	KUNIT_EXPECT_FALSE(test, dcp_peer_needs_pair_v27(dcp, 6144, 1100000));
	KUNIT_EXPECT_TRUE(test, dcp_peer_needs_pair_v27(dcp, 7680, 1100000));

	put_unaligned_le32(7680, f->request.hints + 0x38);
	put_unaligned_le32(4200000000U, f->request.hints + 0x40);
	put_unaligned_le32(3981312000U, f->request.hints + 0x44);
	KUNIT_ASSERT_GT(test, dcp_peer_extra_pipes(f->request.hints, &dcp->dptxport[0].caps), 1);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 1);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	/* 60 and 120 Hz fit two engines, 240 Hz doesn't. */
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 7680, 1100000));
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 7680, 2200000));
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 7680, 4200000));

	/* A second display wants the lent engine: no wide mode, however slow. */
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 7680, 1100000));
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 1100000));
}

static void dcp_peer_test_start(struct work_struct *work)
{
	struct dcp_peer_fixture *f = container_of(to_delayed_work(work), struct dcp_peer_fixture,
						  start);

	WRITE_ONCE(f->peer->active, true);
}

static void dcp_peer_shared_start_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);
	unsigned long begin;

	/* The display is described before its peer is up. */
	f->peer->active = false;
	INIT_DELAYED_WORK(&f->start, dcp_peer_test_start);
	schedule_delayed_work(&f->start, msecs_to_jiffies(100));
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	cancel_delayed_work_sync(&f->start);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 1);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);

	/* One that never starts costs a bounded wait, then one engine's modes. */
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_release_locked(dcp);
	f->peer->active = false;
	begin = jiffies;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_TRUE(test, time_before(jiffies, begin + 5 * HZ));

	/* No wait for an engine that crashed or drives a display. */
	f->peer->crashed = true;
	KUNIT_EXPECT_FALSE(test, dcp_peer_starting(dcp));
	f->peer->crashed = false;
	f->peer->active_typec_route = &f->peer->typec_routes[0];
	KUNIT_EXPECT_FALSE(test, dcp_peer_starting(dcp));
}

/* Take the pair up at the paired mode, as the desktop does. */
static struct apple_dcp *dcp_peer_shared_pair(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	dcp_peer_test_returns = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = true;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
	KUNIT_ASSERT_TRUE(test, dcp->peer_frames.active);
	return dcp;
}

static void dcp_peer_shared_recall_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_pair(test);
	struct apple_dcp *p = f->peer;
	unsigned int stopped = f->stopped;

	/* A second display never gets an engine that still scans out. */
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(p));
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(p));
	KUNIT_EXPECT_TRUE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_EQ(test, f->stopped, stopped);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 1327000));
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), -EINVAL);

	/* The desktop sets a mode one engine drives: the pair stops for it. */
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, f->stopped, stopped + 2);
	KUNIT_EXPECT_FALSE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_FALSE(test, dcp->crashed || p->crashed);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, p->peer_owner);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);

	/* It stays with the display that waits, also before that is routed. */
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_GT(test, dcp_peer_lend_check_v27(dcp), 0UL);
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(p));
	/* Nor may the pair have it back while its route comes up. */
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	p->active_typec_route = &p->typec_routes[0];
	dcp_peer_taken_v27(p, true);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));

	/* That display left: the pair is offered again and comes up. */
	p->active_typec_route = NULL;
	dcp_peer_freed_v27(p);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 2U);
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, p);
	KUNIT_EXPECT_EQ(test, dcp->peer_tiling.display_id, 11U);
	KUNIT_EXPECT_EQ(test, p->peer_tiling.display_id, 12U);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), 0);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
	KUNIT_EXPECT_TRUE(test, dcp->peer_frames.active);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
}

static void dcp_peer_shared_unused_recall_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	/* The fast display runs a slower mode: its peer goes at once. */
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	/* Its route failed: the first display is looked at again. */
	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	kunit_activate_static_stub(test, dcp_fabric_peer_returned_after,
				   dcp_peer_test_returned_after);
	dcp_peer_test_returns = 0;
	/* Tried again a few times, never at once, then left alone. */
	for (unsigned int i = 0; i < DCP_PEER_REFUSALS + 2; i++) {
		KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
		dcp_peer_taken_v27(f->peer, false);
		KUNIT_EXPECT_EQ(test, !!f->peer->peer_promised, i < DCP_PEER_REFUSALS);
	}
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, DCP_PEER_REFUSALS);
	KUNIT_EXPECT_GE(test, dcp_peer_test_delay, HZ);
	/* Without display IDs a pair needs a new link to be offered again. */
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	dcp->peer_tiling.display_id_valid = false;
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
}

static void dcp_peer_shared_off_recall_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_pair(test);

	/* The fast display goes off or away while its peer is recalled. */
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);

	/* The display it was recalled for never comes: not kept for good. */
	KUNIT_EXPECT_GT(test, dcp_peer_lend_check_v27(dcp), 0UL);
	f->peer->peer_promised = (jiffies - 1) ?: 1;
	KUNIT_EXPECT_EQ(test, dcp_peer_lend_check_v27(dcp), 0UL);

	/* A stop without a recall keeps the reservation for the next mode set. */
	scoped_guard(mutex, &dcp_peer_lock)
		dcp_peer_lend_again_locked(dcp);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);
}

static void dcp_peer_shared_crash_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_pair(test);

	/* The peer may still scan out its half: no display gets it. */
	dcp_peer_drop(dcp);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);
	KUNIT_EXPECT_TRUE(test, f->peer->crashed);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 0U);
}

static void dcp_peer_shared_idle_crash_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	/* Reserved but unused: it goes to a display that waits. */
	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	dcp_peer_test_returns = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_drop(dcp);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);
	KUNIT_EXPECT_FALSE(test, f->peer->crashed);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);
	KUNIT_EXPECT_FALSE(test, dcp_peer_unusable_v27(f->peer));
}

/* The lent engine does not come back from a sleep: the other one goes on alone. */
static void dcp_peer_shared_peer_lost_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	f->peer->crashed = true;
	dcp_peer_drop(f->peer);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_TRUE(test, dcp_peer_unusable_v27(f->peer));
	KUNIT_EXPECT_FALSE(test, dcp_peer_unusable_v27(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 1327000));
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EOPNOTSUPP);
}

static int dcp_peer_test_wake_ret;

static int dcp_peer_test_wake(struct apple_dcp *peer)
{
	if (!dcp_peer_test_wake_ret)
		WRITE_ONCE(peer->ext_idle_state, DCP_EXT_IDLE_ON);
	return dcp_peer_test_wake_ret;
}

/* T604x: engines known by apple,dcp-endpoint, off while nothing uses them. */
static void dcp_peer_shared_t604x_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);
	struct drm_device *drm = dcp->crtc->base.dev;

	kunit_activate_static_stub(test, dcp_peer_wake_v27, dcp_peer_test_wake);
	drm->mode_config.num_crtc = 2;
	dcp->index = f->peer->index = 0;
	dcp->peer_endpoint = 1;
	f->peer->peer_endpoint = 2;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->reply.primary_id), 1U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(f->reply.peer_id), 2U);
	KUNIT_ASSERT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	dcp_peer_display_ids_v27(dcp, 11, 12);

	/* The second display left and the engine went idle: on before it is lent. */
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	dcp_peer_taken_v27(f->peer, true);
	WRITE_ONCE(f->peer->ext_idle_state, DCP_EXT_IDLE_OFF);
	dcp_peer_test_wake_ret = 0;
	dcp_peer_limit_update_v27(drm);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	KUNIT_EXPECT_EQ(test, (int)f->peer->ext_idle_state, (int)DCP_EXT_IDLE_ON);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));

	/* It doesn't start: one engine's modes, and no reservation left. */
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	dcp_peer_taken_v27(f->peer, true);
	WRITE_ONCE(f->peer->ext_idle_state, DCP_EXT_IDLE_OFF);
	dcp_peer_test_wake_ret = -EIO;
	dcp_peer_limit_update_v27(drm);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_EQ(test, f->peer->peer_idle_users, 0);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 1327000));
	/* As dcp_ext_idle_wake_locked() leaves it. The next hotplug changes nothing. */
	WRITE_ONCE(f->peer->ext_idle_state, DCP_EXT_IDLE_FAILED);
	dcp_peer_limit_update_v27(drm);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
}

/* A deep sleep: the pair stops before either engine, and is not kept over it. */
static void dcp_peer_shared_sleep_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_pair(test);
	unsigned int stopped = f->stopped;

	INIT_WORK(&f->connector.hotplug_wq, dcp_peer_test_hotplug);
	f->connector.connected = true;
	dcp->connector = &f->connector;
	KUNIT_EXPECT_EQ(test, dcp_peer_sleep_stop_v27(f->peer), 0);
	KUNIT_EXPECT_EQ(test, f->stopped, stopped);
	KUNIT_EXPECT_EQ(test, dcp_peer_sleep_stop_v27(dcp), 0);
	KUNIT_EXPECT_EQ(test, f->stopped, stopped + 2);
	KUNIT_EXPECT_FALSE(test, dcp->peer_frames.active);

	/* Refused after that: the pair may come up again, and the display is told. */
	atomic_set(&f->connector.hotplug_reasons, 0);
	dcp_peer_sleep_end_v27(dcp, false);
	KUNIT_EXPECT_NE(test, atomic_read(&f->connector.hotplug_reasons), 0);
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	flush_work(&f->connector.hotplug_wq);

	/* Refused as the pair stopped only half-way: told as well. */
	dcp->mode_state.valid = true;
	dcp->peer_frames.active = true;
	device_lock(dcp->dev);
	KUNIT_EXPECT_NE(test, dcp_peer_sleep_stop_v27(dcp), 0);
	KUNIT_EXPECT_FALSE(test, dcp->peer_slept);
	dcp->mode_state.valid = false;
	KUNIT_EXPECT_NE(test, dcp_peer_sleep_stop_v27(dcp), 0);
	KUNIT_EXPECT_TRUE(test, dcp->peer_slept);
	device_unlock(dcp->dev);
	atomic_set(&f->connector.hotplug_reasons, 0);
	dcp_peer_sleep_end_v27(dcp, false);
	KUNIT_EXPECT_NE(test, atomic_read(&f->connector.hotplug_reasons), 0);
	flush_work(&f->connector.hotplug_wq);
	dcp->peer_frames.active = false;

	/* Asleep: a lent engine that never comes back can't hold the display. */
	KUNIT_EXPECT_EQ(test, dcp_peer_sleep_stop_v27(dcp), 0);
	dcp_peer_sleep_end_v27(dcp, true);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_NULL(test, f->peer->peer_owner);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EOPNOTSUPP);
	/* One that is still restarting is waited for, briefly. */
	f->peer->crashed = f->peer->s2r_fw_down = true;
	KUNIT_EXPECT_TRUE(test, dcp_peer_starting(dcp));
	f->peer->s2r_fw_down = false;
	KUNIT_EXPECT_FALSE(test, dcp_peer_starting(dcp));
	dcp->connector = NULL;
}

/* The display sits on the upper engine, which no pair can start from. */
static void dcp_peer_shared_upper_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_fabric_peer_returned_after,
				   dcp_peer_test_returned_after);
	dcp_peer_test_returns = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_hints_v27(f->peer, &f->peer->dptxport[0], &f->request,
						 sizeof(f->request), &f->reply,
						 sizeof(f->reply)), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_TRUE(test, f->peer->peer_starved);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);

	/* On the lower one a peer in use is no reason to move. */
	f->peer->active_typec_route = &f->peer->typec_routes[0];
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_EQ(test, f->reply.extra_pipes, 0);
	KUNIT_EXPECT_FALSE(test, dcp->peer_starved);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);

	/* Nor is a display one engine drives. */
	f->peer->active_typec_route = NULL;
	f->peer->peer_starved = false;
	put_unaligned_le32(1188000000, f->request.hints + 0x40);
	put_unaligned_le32(995328000, f->request.hints + 0x44);
	KUNIT_ASSERT_EQ(test, dcp_peer_hints_v27(f->peer, &f->peer->dptxport[0], &f->request,
						 sizeof(f->request), &f->reply,
						 sizeof(f->reply)), 0);
	KUNIT_EXPECT_FALSE(test, f->peer->peer_starved);
}

/* Recalled during a mode set that ends without a pair: nothing would stop. */
static void dcp_peer_shared_transition_recall_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	dcp_peer_test_returns = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp->peer_transition_active = true;
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_PTR_EQ(test, dcp->peer_reserved, f->peer);
	dcp_peer_transition_end(dcp);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);
}

/* A half-made pair left by a timeout: its display's unplug still ends it. */
static void dcp_peer_shared_stranded_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_pair(test);

	dcp->peer_frames.active = false;
	KUNIT_EXPECT_NULL(test, dcp_peer_scanout_v27(dcp));
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_EQ(test, dcp_peer_stop_v27(dcp), 1);
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_returns, 1U);
}

/* The paired mode set fails half-way: the lent engine is free to recall. */
static void dcp_peer_shared_failed_mode_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = true;
	f->reject_insert = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), -EIO);
	KUNIT_EXPECT_FALSE(test, dcp->peer_tiling.vftg || f->peer->peer_tiling.vftg);
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	KUNIT_EXPECT_NULL(test, dcp->peer_reserved);
}

static unsigned int dcp_peer_test_reports, dcp_peer_test_bad;

static void dcp_peer_test_report(struct apple_connector *con, bool bad)
{
	dcp_peer_test_reports++;
	dcp_peer_test_bad += bad;
}

/* A refused pair must not leave a black screen: the desktop gets a slower mode. */
static void dcp_peer_shared_refused_mode_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	kunit_activate_static_stub(test, dcp_peer_report_v27, dcp_peer_test_report);
	INIT_WORK(&f->connector.hotplug_wq, dcp_peer_test_hotplug);
	f->connector.connected = true;
	dcp->connector = &f->connector;
	f->drm.mode_config.num_crtc = 2;
	f->merge = true;

	for (unsigned int i = 1; i <= DCP_PEER_FAILURES; i++) {
		dcp_peer_test_reports = dcp_peer_test_bad = 0;
		KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
		dcp_peer_display_ids_v27(dcp, 11, 12);
		dcp_peer_limit_update_v27(&f->drm);
		/* The next allocation may try the pair again. */
		KUNIT_ASSERT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
		KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, 0U);

		f->reject_insert = true;
		/* Once more by the hotplug work, which an invalid mode set queues. */
		dcp->mode_state.changing = true;
		dcp->mode_state.invalidated = false;
		KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), -EIO);
		dcp->mode_state.changing = false;
		KUNIT_EXPECT_TRUE(test, dcp->mode_state.invalidated);
		KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
		KUNIT_EXPECT_EQ(test, dcp->peer_failures, i - 1);
		KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), -EIO);
		KUNIT_EXPECT_EQ(test, dcp->peer_failures, i);
		f->reject_insert = false;
		KUNIT_EXPECT_TRUE(test, flush_work(&f->connector.hotplug_wq) ||
				  atomic_read(&f->connector.hotplug_reasons));
		KUNIT_EXPECT_TRUE(test, dcp_peer_mode_dropped_v27(dcp, 3840, 2300000));
		KUNIT_EXPECT_FALSE(test, dcp_peer_mode_dropped_v27(dcp, 3840, 1327000));
		KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
		KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 1327000));
		KUNIT_EXPECT_EQ(test, dcp_peer_check_v27(dcp, &f->commit, &f->state[0]), -EINVAL);

		/* Reported once with a bad link, not again and again. */
		dcp_peer_limit_update_v27(&f->drm);
		KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, 1U);
		dcp_peer_limit_update_v27(&f->drm);
		KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, 1U);
		/* The slower mode goes to this engine alone. */
		KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EOPNOTSUPP);
		KUNIT_EXPECT_FALSE(test, dcp->crashed);
	}
	/* Not tried without end, but again some time later, as with a new cable. */
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	dcp->peer_failed_at = jiffies - msecs_to_jiffies(DCP_PEER_FAILED_MS) - 1;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	dcp_peer_display_ids_v27(dcp, 11, 12);

	/* The work doesn't retry during an enable: withdrawn at once. */
	dcp->typec_enable_pending = true;
	f->reject_insert = true;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), -EIO);
	KUNIT_EXPECT_TRUE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	flush_work(&f->connector.hotplug_wq);
	dcp->connector = NULL;
}

/* What only got in the way costs a retry, not the fast mode. */
static void dcp_peer_shared_busy_mode_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	f->merge = true;
	dcp->mode_state.changing = true;
	device_lock(f->peer->dev);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), -EBUSY);
	device_unlock(f->peer->dev);
	KUNIT_EXPECT_TRUE(test, dcp->mode_state.invalidated);
	KUNIT_EXPECT_FALSE(test, dcp_peer_mode_limited_v27(dcp, 3840, 2300000));
	dcp->mode_state.changing = false;
	KUNIT_ASSERT_EQ(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
	KUNIT_EXPECT_FALSE(test, dcp->pair_retried || dcp->peer_dark);

	/* The slower mode has to stop the pair first and can't: set it again. */
	dcp->mode_state.changing = true;
	dcp->mode_state.invalidated = false;
	KUNIT_EXPECT_TRUE(test, dcp_peer_recall_v27(f->peer));
	device_lock(f->peer->dev);
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EBUSY);
	device_unlock(f->peer->dev);
	KUNIT_EXPECT_TRUE(test, dcp->mode_state.invalidated);
	dcp->mode_state.changing = false;
	KUNIT_EXPECT_EQ(test, dcp_peer_modeset_v27(dcp, 3, 2, 0, 3840, 1327000), -EOPNOTSUPP);
}

/* A sink that reconnects after each failed try doesn't get tries without end. */
static void dcp_peer_shared_reconnect_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);
	unsigned int tries = 0;

	kunit_activate_static_stub(test, dcp_peer_video_push, dcp_peer_test_push);
	f->merge = true;
	f->reject_insert = true;
	for (unsigned int i = 0; i < 20; i++) {
		KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
		dcp_peer_display_ids_v27(dcp, 11, 12);
		if (dcp_peer_mode_limited_v27(dcp, 3840, 2300000))
			break;
		KUNIT_EXPECT_NE(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
		tries++;
	}
	KUNIT_EXPECT_EQ(test, tries, 2 * DCP_PEER_FAILURES);

	/* Nor does a slower mode that never works, once the work gave up. */
	dcp->mode_state.invalidated = false;
	dcp_peer_mode_failed_v27(dcp, false);
	KUNIT_EXPECT_TRUE(test, dcp->mode_state.invalidated);
	dcp->mode_state.invalidated = false;
	dcp->hotplug_retrain_stopped = true;
	dcp_peer_mode_failed_v27(dcp, false);
	KUNIT_EXPECT_FALSE(test, dcp->mode_state.invalidated);
}

/* The link of an enable lists no fast mode after all. */
static void dcp_peer_shared_lost_mode_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_report_v27, dcp_peer_test_report);
	INIT_WORK(&f->connector.hotplug_wq, dcp_peer_test_hotplug);
	f->connector.connected = true;
	dcp->connector = &f->connector;
	f->drm.mode_config.num_crtc = 2;
	dcp_peer_test_reports = dcp_peer_test_bad = 0;
	for (unsigned int i = 0; i < 2 * DCP_PEER_LOST_MODES; i++) {
		dcp_peer_mode_lost_v27(dcp);
		dcp_peer_limit_update_v27(&f->drm);
	}
	KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, DCP_PEER_LOST_MODES);
	/* Nor does a new link start the count again, only time does. */
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	KUNIT_ASSERT_TRUE(test, dcp->peer_granted);
	dcp_peer_mode_lost_v27(dcp);
	dcp_peer_limit_update_v27(&f->drm);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, DCP_PEER_LOST_MODES);
	dcp->peer_lost_at = jiffies - msecs_to_jiffies(DCP_PEER_FAILED_MS) - 1;
	dcp_peer_mode_lost_v27(dcp);
	dcp_peer_limit_update_v27(&f->drm);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, DCP_PEER_LOST_MODES + 1);
	flush_work(&f->connector.hotplug_wq);
	dcp->connector = NULL;
}

/* A second display took the peer after the check: dark too, but no failure. */
static void dcp_peer_shared_late_recall_test(struct kunit *test)
{
	struct dcp_peer_fixture *f = test->priv;
	struct apple_dcp *dcp = dcp_peer_shared_setup(f);

	kunit_activate_static_stub(test, dcp_peer_report_v27, dcp_peer_test_report);
	kunit_activate_static_stub(test, dcp_fabric_peer_returned, dcp_peer_test_returned);
	dcp_peer_test_reports = dcp_peer_test_bad = 0;
	KUNIT_ASSERT_EQ(test, dcp_peer_allocate(f), 0);
	dcp_peer_display_ids_v27(dcp, 11, 12);
	KUNIT_EXPECT_FALSE(test, dcp_peer_recall_v27(f->peer));
	f->peer->active_typec_route = &f->peer->typec_routes[0];
	dcp_peer_taken_v27(f->peer, true);
	INIT_WORK(&f->connector.hotplug_wq, dcp_peer_test_hotplug);
	f->connector.connected = true;
	dcp->connector = &f->connector;
	f->drm.mode_config.num_crtc = 2;
	dcp_peer_limit_update_v27(&f->drm);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, 0U);

	KUNIT_EXPECT_NE(test, dcp_peer_modeset_v27(dcp, 7, 2, 0, 3840, 2300000), 0);
	dcp_peer_limit_update_v27(&f->drm);
	KUNIT_EXPECT_EQ(test, dcp_peer_test_bad, 1U);
	KUNIT_EXPECT_FALSE(test, dcp->pair_failed);
	flush_work(&f->connector.hotplug_wq);
	dcp->connector = NULL;
}

static struct kunit_case dcp_peer_v27_cases[] = {
	KUNIT_CASE(dcp_peer_dispatch_test),
	KUNIT_CASE(dcp_peer_preparation_failure_test),
	KUNIT_CASE(dcp_peer_link_test),
	KUNIT_CASE(dcp_peer_stale_recovery_test),
	KUNIT_CASE(dcp_peer_withdraw_test),
	KUNIT_CASE(dcp_peer_auto_test),
	KUNIT_CASE(dcp_peer_split_test),
	KUNIT_CASE(dcp_peer_budget_test),
	KUNIT_CASE(dcp_peer_shared_lend_test),
	KUNIT_CASE(dcp_peer_shared_wide_test),
	KUNIT_CASE(dcp_peer_shared_start_test),
	KUNIT_CASE(dcp_peer_shared_recall_test),
	KUNIT_CASE(dcp_peer_shared_unused_recall_test),
	KUNIT_CASE(dcp_peer_shared_off_recall_test),
	KUNIT_CASE(dcp_peer_shared_crash_test),
	KUNIT_CASE(dcp_peer_shared_idle_crash_test),
	KUNIT_CASE(dcp_peer_shared_peer_lost_test),
	KUNIT_CASE(dcp_peer_shared_t604x_test),
	KUNIT_CASE(dcp_peer_shared_sleep_test),
	KUNIT_CASE(dcp_peer_shared_upper_test),
	KUNIT_CASE(dcp_peer_shared_transition_recall_test),
	KUNIT_CASE(dcp_peer_shared_stranded_test),
	KUNIT_CASE(dcp_peer_shared_failed_mode_test),
	KUNIT_CASE(dcp_peer_shared_refused_mode_test),
	KUNIT_CASE(dcp_peer_shared_late_recall_test),
	KUNIT_CASE(dcp_peer_shared_busy_mode_test),
	KUNIT_CASE(dcp_peer_shared_lost_mode_test),
	KUNIT_CASE(dcp_peer_shared_reconnect_test),
	KUNIT_CASE(dcp_peer_reallocation_test),
	KUNIT_CASE(dcp_peer_refusal_test),
	KUNIT_CASE(dcp_peer_partial_stop_test),
	KUNIT_CASE(dcp_peer_modeset_test),
	KUNIT_CASE(dcp_peer_missing_reply_test),
	{}
};

static struct kunit_suite dcp_peer_v27_suite = {
	.name = "apple-dcp-peer-v27",
	.init = dcp_peer_fixture_init,
	.exit = dcp_peer_fixture_exit,
	.test_cases = dcp_peer_v27_cases,
};
kunit_test_suite(dcp_peer_v27_suite);
