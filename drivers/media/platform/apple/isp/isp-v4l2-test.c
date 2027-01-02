// SPDX-License-Identifier: GPL-2.0-only
/*
 * KUnit tests for the videobuf2 queue of the Apple ISP driver, built into
 * isp-v4l2.c. They check queue parameters, buffer limits and suspended
 * return ownership and error wakeups without any hardware.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <kunit/static_stub.h>
#include <linux/bitmap.h>
#include <linux/completion.h>
#include <linux/kthread.h>

#define ISP_TEST_FRAME_SIZE 0x1000

static struct apple_isp *isp_test_alloc(struct kunit *test)
{
	struct apple_isp *isp;

	isp = kunit_kzalloc(test, sizeof(*isp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp);

	mutex_init(&isp->video_lock);
	spin_lock_init(&isp->buf_lock);
	INIT_LIST_HEAD(&isp->bufs_returned);
	INIT_LIST_HEAD(&isp->bufs_held);
	isp_get_current_format(isp)->total_size = ISP_TEST_FRAME_SIZE;

	return isp;
}

/* Exercise the memory checks on the actual REQBUFS path, before any QBUF. */
static void isp_test_import_slots(struct kunit *test, struct vb2_queue *q)
{
	struct v4l2_requestbuffers req = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = V4L2_MEMORY_DMABUF,
		.count = 4,
	};

	KUNIT_EXPECT_EQ(test, vb2_reqbufs(q, &req), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_num_buffers(q), 4U);
	KUNIT_EXPECT_TRUE(test, req.capabilities & V4L2_BUF_CAP_SUPPORTS_DMABUF);
	KUNIT_EXPECT_TRUE(test, req.capabilities & V4L2_BUF_CAP_SUPPORTS_MMAP);
	KUNIT_EXPECT_FALSE(test, req.capabilities & V4L2_BUF_CAP_SUPPORTS_USERPTR);

	req.count = 0;
	KUNIT_EXPECT_EQ(test, vb2_reqbufs(q, &req), 0);
	KUNIT_EXPECT_EQ(test, vb2_get_num_buffers(q), 0U);
	KUNIT_EXPECT_EQ(test, vb2_verify_memory_type(q, VB2_MEMORY_MMAP, q->type), 0);
}

/* The queue must initialise with the parameters the driver probes with. */
static void isp_test_queue_init(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);

	isp->dev = kunit_device_register(test, "apple-isp-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);

	KUNIT_ASSERT_EQ(test, isp_vb2_queue_init(isp), 0);
	KUNIT_EXPECT_GE(test, isp->vbq.max_num_buffers, VB2_MAX_FRAME);
	KUNIT_EXPECT_EQ(test, isp->vbq.type, V4L2_BUF_TYPE_VIDEO_CAPTURE);
	KUNIT_EXPECT_FALSE(test, isp->vbq.is_multiplanar);
	isp_test_import_slots(test, &isp->vbq);
	vb2_queue_release(&isp->vbq);
}

/* Pretend the queue already has @num buffers, as vb2_get_num_buffers() sees. */
static void isp_test_set_num_buffers(struct kunit *test, struct vb2_queue *q,
				     unsigned int num)
{
	q->max_num_buffers = VB2_MAX_FRAME;
	q->bufs_bitmap = kunit_kzalloc(test,
				       BITS_TO_LONGS(VB2_MAX_FRAME) *
					       sizeof(unsigned long),
				       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q->bufs_bitmap);
	bitmap_set(q->bufs_bitmap, 0, num);
}

static int isp_test_setup(struct kunit *test, unsigned int existing,
			  unsigned int *nbuffers, unsigned int *num_planes,
			  unsigned int sizes[])
{
	struct apple_isp *isp = isp_test_alloc(test);

	isp->vbq.drv_priv = isp;
	isp_test_set_num_buffers(test, &isp->vbq, existing);

	return isp_vb2_queue_setup(&isp->vbq, nbuffers, num_planes, sizes,
				   NULL);
}

/* REQBUFS: an empty queue gets at most one pool of buffers. */
static void isp_test_reqbufs_limit(struct kunit *test)
{
	unsigned int sizes[VB2_MAX_PLANES] = {};
	unsigned int nbuffers = VB2_MAX_FRAME, num_planes = 0;

	KUNIT_ASSERT_EQ(test, isp_test_setup(test, 0, &nbuffers, &num_planes,
					     sizes), 0);
	KUNIT_EXPECT_EQ(test, nbuffers, ISP_MAX_BUFFERS);
	KUNIT_EXPECT_EQ(test, num_planes, 1);
	KUNIT_EXPECT_EQ(test, sizes[0], ISP_TEST_FRAME_SIZE);

	nbuffers = 4;
	num_planes = 0;
	KUNIT_ASSERT_EQ(test, isp_test_setup(test, 0, &nbuffers, &num_planes,
					     sizes), 0);
	KUNIT_EXPECT_EQ(test, nbuffers, 4);
}

/* CREATE_BUFS: the buffers the queue has count against the pool. */
static void isp_test_create_bufs_limit(struct kunit *test)
{
	unsigned int sizes[VB2_MAX_PLANES] = { ISP_TEST_FRAME_SIZE };
	unsigned int nbuffers, num_planes;

	nbuffers = 10;
	num_planes = 1;
	KUNIT_ASSERT_EQ(test, isp_test_setup(test, 10, &nbuffers, &num_planes,
					     sizes), 0);
	KUNIT_EXPECT_EQ(test, nbuffers, ISP_MAX_BUFFERS - 10);

	nbuffers = 1;
	num_planes = 1;
	KUNIT_EXPECT_EQ(test, isp_test_setup(test, ISP_MAX_BUFFERS, &nbuffers,
					     &num_planes, sizes), -ENOBUFS);

	/* The contiguous API must refuse a second independent memory plane. */
	nbuffers = 1;
	num_planes = 2;
	KUNIT_EXPECT_EQ(test, isp_test_setup(test, 0, &nbuffers, &num_planes,
					     sizes), -EINVAL);

	/* A plane smaller than a frame is still refused. */
	nbuffers = 1;
	num_planes = 1;
	sizes[0] = ISP_TEST_FRAME_SIZE - 1;
	KUNIT_EXPECT_EQ(test, isp_test_setup(test, 0, &nbuffers, &num_planes,
					     sizes), -EINVAL);
}

static const struct apple_isp_hw isp_test_t6040 = {
	.gen = ISP_GEN_T6040,
	.fw_abi = ISP_FW_ABI_H17,
};

static void isp_test_p010_format(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_preset preset = { .output_dim = { 1920, 1080 }, .p010 = true };
	struct v4l2_format f = {};
	unsigned int sizes[VB2_MAX_PLANES] = {};
	unsigned int nbuffers = 16, num_planes = 0;

	isp->hw = &isp_test_t6040;
	fmt->version = 0x958;
	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, fmt, &preset, V4L2_PIX_FMT_P010), 0);
	isp_get_sp_pix_format(isp, &f, fmt);
	KUNIT_EXPECT_EQ(test, f.fmt.pix.pixelformat, V4L2_PIX_FMT_P010);
	KUNIT_EXPECT_EQ(test, f.fmt.pix.bytesperline, 3840);
	KUNIT_EXPECT_EQ(test, f.fmt.pix.sizeimage, 6220800);
	KUNIT_EXPECT_EQ(test, fmt->plane_size[0], (size_t)4147200);
	KUNIT_EXPECT_EQ(test, fmt->plane_size[1], (size_t)2073600);
	KUNIT_EXPECT_EQ(test, f.fmt.pix.quantization, V4L2_QUANTIZATION_LIM_RANGE);

	isp->vbq.drv_priv = isp;
	isp_test_set_num_buffers(test, &isp->vbq, 0);
	KUNIT_ASSERT_EQ(test,
			isp_vb2_queue_setup(&isp->vbq, &nbuffers, &num_planes, sizes, NULL), 0);
	KUNIT_EXPECT_EQ(test, nbuffers, 2);
	KUNIT_EXPECT_EQ(test, num_planes, 1);
	KUNIT_EXPECT_EQ(test, sizes[0], 6220800);
	KUNIT_EXPECT_EQ(test, isp_num_meta(isp), 8);

	preset.output_dim = (struct coord){1280, 720};
	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, fmt, &preset, V4L2_PIX_FMT_P010), 0);
	KUNIT_EXPECT_EQ(test, fmt->strides[0], 2560);
	KUNIT_EXPECT_EQ(test, fmt->total_size, (size_t)2764800);
	/* NV12 remains the default and restores the existing pool capacity. */
	f.fmt.pix.quantization = V4L2_QUANTIZATION_FULL_RANGE;
	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, fmt, &preset, V4L2_PIX_FMT_NV12), 0);
	isp_get_sp_pix_format(isp, &f, fmt);
	KUNIT_EXPECT_EQ(test, fmt->pixelformat, V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, f.fmt.pix.quantization, V4L2_QUANTIZATION_LIM_RANGE);
	KUNIT_EXPECT_EQ(test, fmt->total_size, (size_t)1382400);
	KUNIT_EXPECT_EQ(test, isp_num_rendered(isp), ISP_MAX_BUFFERS);
	KUNIT_EXPECT_EQ(test, isp_num_meta(isp), ISP_MAX_BUFFERS);

}

static void isp_test_p010_admission(struct kunit *test)
{
	static const struct apple_isp_hw neo = { .gen = ISP_GEN_T8140 };
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_preset preset = { .output_dim = {1280, 720}, .p010 = true };
	struct v4l2_fmtdesc desc = { .index = 0 };

	isp->presets = &preset;
	isp->num_presets = 1;
	isp->hw = &isp_test_t6040;
	fmt->version = 0x958;
	KUNIT_ASSERT_EQ(test, isp_enum_pixelformat(isp, &desc), 0);
	KUNIT_EXPECT_EQ(test, desc.pixelformat, V4L2_PIX_FMT_NV12);
	desc.index = 1;
	KUNIT_ASSERT_EQ(test, isp_enum_pixelformat(isp, &desc), 0);
	KUNIT_EXPECT_EQ(test, desc.pixelformat, V4L2_PIX_FMT_P010);
	desc.index = 2;
	KUNIT_EXPECT_EQ(test, isp_enum_pixelformat(isp, &desc), -EINVAL);
	desc.index = 1;
	isp->hw = &neo;
	KUNIT_EXPECT_EQ(test, isp_enum_pixelformat(isp, &desc), -EINVAL);
	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, fmt, &preset, V4L2_PIX_FMT_P010), 0);
	KUNIT_EXPECT_EQ(test, fmt->pixelformat, V4L2_PIX_FMT_NV12);
	KUNIT_EXPECT_EQ(test, fmt->strides[0], 1280);
}

static void isp_test_p010_completion_identity(struct kunit *test)
{
	struct isp_format fmt = { .plane_size = {4147200, 2073600} };
	struct isp_buffer buf = { .surfs = {{ .iova = 0x10020000000ULL }}, .tag = 42 };
	struct isp_buflist_buffer desc = {
		.iovas = {0x20000000, 0x203f4800},
		.num_planes = 2, .pool_type = CISP_POOL_TYPE_RENDERED_SCL1, .tag = 42,
	};

	KUNIT_EXPECT_TRUE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.tag--;
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.tag++;
	desc.iovas[1]++;
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.iovas[1]--;
	desc.iovas[0] |= BIT_ULL(40);
	/* Reject mixed encodings, accept both exact full submitted addresses. */
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.iovas[1] |= BIT_ULL(40);
	KUNIT_EXPECT_TRUE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.iovas[0] |= BIT_ULL(41);
	desc.iovas[1] |= BIT_ULL(41);
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.iovas[0] = (u32)desc.iovas[0];
	desc.iovas[1] = (u32)desc.iovas[1];
	desc.pool_type = CISP_POOL_TYPE_RENDERED;
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
	desc.pool_type = CISP_POOL_TYPE_RENDERED_SCL1;
	desc.num_planes = 1;
	KUNIT_EXPECT_FALSE(test, isp_p010_buffer_matches(&fmt, &buf, &desc));
}

static void isp_test_p010_report_defers_completion(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_buffer *buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	struct {
		u64 type, count;
		struct isp_buflist_buffer desc;
	} report = {
		.type = 2, .count = 1,
		.desc = { .iovas = {0x20000000, 0x203f4800},
			  .num_planes = 2, .pool_type = 9, .tag = 42 },
	};
	struct isp_surf report_surf = {
		.iova = 0x30000000, .size = sizeof(report), .virt = &report,
	};
	struct isp_channel chan = {
		.req = { .arg0 = report_surf.iova, .arg1 = sizeof(report),
			 .arg2 = ISP_IPC_BUFEXC_FLAG_RENDER },
	};

	KUNIT_ASSERT_NOT_NULL(test, buf);
	fmt->pixelformat = V4L2_PIX_FMT_P010;
	fmt->plane_size[0] = 4147200;
	isp->fw_iova_mask = U64_MAX;
	isp->bt_surf = &report_surf;
	buf->surfs[0].iova = 0x10020000000ULL;
	buf->tag = 42;
	INIT_LIST_HEAD(&isp->bufs_submitted);
	list_add(&buf->link, &isp->bufs_submitted);
	/* There is no vb2 queue: completing it before the ACK would fault. */
	KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	KUNIT_EXPECT_PTR_EQ(test,
			    list_first_entry(&isp->bufs_returned, struct isp_buffer, link), buf);
	KUNIT_EXPECT_EQ(test, buf->return_state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, chan.rsp.arg0, report_surf.iova | ISP_IPC_FLAG_ACK);
}

static void isp_test_p010_mode_selection(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_preset presets[] = {
		{ .index = 5, .output_dim = {1920, 1080} },
		{ .index = 5, .output_dim = {1280, 720}, .p010 = true },
		{ .index = 1, .output_dim = {4096, 3072} },
	};

	isp->hw = &isp_test_t6040;
	isp_get_current_format(isp)->version = 0x958;
	isp->presets = presets;
	isp->num_presets = ARRAY_SIZE(presets);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 0, 0, V4L2_PIX_FMT_P010), &presets[1]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 1920, 1080, V4L2_PIX_FMT_P010),
			    &presets[1]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 4096, 3072, V4L2_PIX_FMT_P010),
			    &presets[1]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 1920, 1080, V4L2_PIX_FMT_NV12),
			    &presets[0]);
	/* Only a matching firmware output enables the larger P010 size. */
	presets[2].p010 = true;
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 4096, 3072, V4L2_PIX_FMT_P010),
			    &presets[2]);
}

static int isp_test_buffer_ack(struct apple_isp *isp, struct isp_channel *chan,
			       unsigned long timeout)
{
	unsigned int *calls = kunit_get_current_test()->priv;

	(*calls)++;
	return 0;
}

static void isp_test_imx958_last_lease_requeue(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_buffer *buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	struct isp_buffer *submitted;
	unsigned int calls = 0;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	isp->hw = &isp_test_t6040;
	fmt->version = 0x958;
	fmt->pixelformat = V4L2_PIX_FMT_P010;
	fmt->num_planes = 2;
	fmt->plane_size[0] = 1843200;
	fmt->plane_size[1] = 921600;
	INIT_LIST_HEAD(&isp->bufs_pending);
	INIT_LIST_HEAD(&isp->bufs_submitted);
	isp->cmd_virt = kunit_kzalloc(test, ISP_CMD_AREA_SIZE(0), GFP_KERNEL);
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->submitted = true;
	}
	isp->vbq.drv_priv = isp;
	buf->vb.vb2_buf.vb2_queue = &isp->vbq;
	buf->surfs[0].iova = 0x20000000;
	set_bit(ISP_STATE_STREAMING, &isp->state);
	test->priv = &calls;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_buffer_ack);
	for (unsigned int format = 0; format < 2; format++) {
		fmt->pixelformat = format ? V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_P010;
		calls = 0;
		for (unsigned int i = 1; i <= 10000; i++) {
			/* Both lists empty, as after the last completion was dequeued. */
			isp_vb2_buf_queue(&buf->vb.vb2_buf);
			KUNIT_ASSERT_EQ(test, calls, i);
			if (!format)
				KUNIT_ASSERT_EQ(test, buf->tag, (u64)i);
			KUNIT_ASSERT_TRUE(test, list_empty(&isp->bufs_pending));
			submitted = list_first_entry(&isp->bufs_submitted, struct isp_buffer, link);
			KUNIT_ASSERT_PTR_EQ(test, submitted, buf);
			list_del(&buf->link);
		}
	}
}

/*
 * On T8103 NV12 ISPs without discard reserves or P010 support,
 * requeuing a buffer while both pending and submitted lists are empty
 * (e.g. after userspace holds all buffers or after resume) must still
 * submit immediately once streaming is active.
 */
static void isp_test_nv12_t8103_last_lease_requeue(struct kunit *test)
{
	static const struct apple_isp_hw hw = {
		.gen = ISP_GEN_T8103,
		.fw_abi = ISP_FW_ABI_LEGACY,
	};
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_buffer *buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	struct vb2_queue *other_vbq =
		kunit_kzalloc(test, sizeof(*other_vbq), GFP_KERNEL);
	struct isp_buffer *submitted;
	unsigned int calls = 0;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	KUNIT_ASSERT_NOT_NULL(test, other_vbq);
	isp->hw = &hw;
	fmt->pixelformat = V4L2_PIX_FMT_NV12;
	fmt->num_planes = 2;
	fmt->plane_size[0] = 1280 * 720;
	fmt->plane_size[1] = 1280 * 360;
	INIT_LIST_HEAD(&isp->bufs_pending);
	INIT_LIST_HEAD(&isp->bufs_submitted);
	isp->cmd_virt = kunit_kzalloc(test, ISP_CMD_AREA_SIZE(0), GFP_KERNEL);
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf),
						   GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->submitted = true;
	}
	KUNIT_ASSERT_FALSE(test, isp_supports_p010(isp));
	KUNIT_ASSERT_NULL(test, isp->discard[0]);

	isp->vbq.drv_priv = isp;
	isp->active_vbq = &isp->vbq;
	other_vbq->drv_priv = isp;
	buf->vb.vb2_buf.vb2_queue = &isp->vbq;
	buf->surfs[0].iova = 0x20000000;
	test->priv = &calls;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_buffer_ack);

	/* Before streaming starts, QBUF must only enqueue onto bufs_pending. */
	isp_vb2_buf_queue(&buf->vb.vb2_buf);
	KUNIT_EXPECT_EQ(test, calls, 0U);
	KUNIT_ASSERT_FALSE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	list_del(&buf->link);

	/* Once streaming, queueing into empty lists must submit immediately. */
	set_bit(ISP_STATE_STREAMING, &isp->state);
	for (unsigned int i = 1; i <= 16; i++) {
		KUNIT_ASSERT_TRUE(test, list_empty(&isp->bufs_pending));
		KUNIT_ASSERT_TRUE(test, list_empty(&isp->bufs_submitted));
		isp_vb2_buf_queue(&buf->vb.vb2_buf);
		KUNIT_ASSERT_EQ(test, calls, i);
		KUNIT_ASSERT_TRUE(test, list_empty(&isp->bufs_pending));
		submitted = list_first_entry(&isp->bufs_submitted,
					     struct isp_buffer, link);
		KUNIT_ASSERT_PTR_EQ(test, submitted, buf);
		list_del(&buf->link);
	}

	/* Queueing on a non-active vb2_queue must not trigger submission. */
	buf->vb.vb2_buf.vb2_queue = other_vbq;
	isp_vb2_buf_queue(&buf->vb.vb2_buf);
	KUNIT_EXPECT_EQ(test, calls, 16U);
	KUNIT_EXPECT_FALSE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	list_del(&buf->link);
}

static int isp_test_send_result;

static int isp_test_buffer_send(struct apple_isp *isp, struct isp_channel *chan,
				unsigned long timeout)
{
	unsigned int *calls = kunit_get_current_test()->priv;

	(*calls)++;
	return isp_test_send_result;
}

/* Check @n descriptors from @first: surfaces @idx[] of @surfs, in @pool. */
static void isp_test_expect_meta(struct kunit *test,
				 const struct isp_buflist_buffer *first,
				 struct isp_surf **surfs, const unsigned int *idx,
				 unsigned int n, u32 pool)
{
	for (unsigned int k = 0; k < n; k++) {
		const struct isp_buflist_buffer *d = &first[k];

		KUNIT_EXPECT_EQ(test, d->num_planes, 1U);
		KUNIT_EXPECT_EQ(test, d->pool_type, pool);
		KUNIT_EXPECT_EQ(test, d->iovas[0], surfs[idx[k]]->iova);
		KUNIT_EXPECT_EQ(test, d->flags[0], 0x40000000U);
		KUNIT_EXPECT_TRUE(test, surfs[idx[k]]->submitted);
	}
}

/*
 * Metadata surfaces go out once, in index order, each pool with its own type;
 * the batch before the start holds no capture metadata and no frame.
 */
static void isp_test_submit_meta_pools(struct kunit *test)
{
	static const struct apple_isp_hw hw = { .capture_meta_size = 1 };
	static const struct apple_isp_hw hw_nocap = { };
	static const unsigned int meta_idx[] = { 0, 2, 3, 15 };
	static const unsigned int cap_idx[] = { 1, 6, 7 };
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_buffer *buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	struct isp_buflist *bl;
	unsigned int calls = 0;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	isp->hw = &hw;
	fmt->pixelformat = V4L2_PIX_FMT_NV12;
	fmt->num_planes = 1;
	INIT_LIST_HEAD(&isp->bufs_pending);
	INIT_LIST_HEAD(&isp->bufs_submitted);
	isp->cmd_virt = kunit_kzalloc(test, ISP_CMD_AREA_SIZE(ISP_CAPMETA_BUFFERS),
				      GFP_KERNEL);
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	bl = isp->cmd_virt;
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->iova = 0x1000000 + i * 0x10000;
		isp->meta_surfs[i]->submitted = true;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(meta_idx); i++)
		isp->meta_surfs[meta_idx[i]]->submitted = false;
	for (unsigned int i = 0; i < ISP_CAPMETA_BUFFERS; i++) {
		isp->capmeta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->capmeta_surfs[i]);
		isp->capmeta_surfs[i]->iova = 0x2000000 + i * 0x10000;
		isp->capmeta_surfs[i]->submitted = true;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(cap_idx); i++)
		isp->capmeta_surfs[cap_idx[i]]->submitted = false;
	buf->surfs[0].iova = 0x30000000;
	list_add_tail(&buf->link, &isp->bufs_pending);
	isp_test_send_result = 0;
	test->priv = &calls;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_buffer_send);

	/* Before the start: frame metadata only. */
	KUNIT_ASSERT_EQ(test, isp_submit_buffers(isp, true), 0);
	KUNIT_EXPECT_EQ(test, calls, 1U);
	KUNIT_ASSERT_EQ(test, bl->num_buffers, (u64)ARRAY_SIZE(meta_idx));
	isp_test_expect_meta(test, bl->buffers, isp->meta_surfs, meta_idx,
			     ARRAY_SIZE(meta_idx), 0);
	for (unsigned int i = 0; i < ARRAY_SIZE(cap_idx); i++)
		KUNIT_EXPECT_FALSE(test, isp->capmeta_surfs[cap_idx[i]]->submitted);
	KUNIT_EXPECT_FALSE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, isp->chan_bh->req.arg1, (u64)ISP_IPC_BUFEXC_STAT_SIZE);

	/* Then capture metadata, then the frame; frame metadata is not resent. */
	isp_test_send_result = -ETIME;
	KUNIT_EXPECT_EQ(test, isp_submit_buffers(isp, false), -ETIME);
	KUNIT_EXPECT_EQ(test, calls, 2U);
	KUNIT_ASSERT_EQ(test, bl->num_buffers, (u64)ARRAY_SIZE(cap_idx) + 1);
	isp_test_expect_meta(test, bl->buffers, isp->capmeta_surfs, cap_idx,
			     ARRAY_SIZE(cap_idx), ISP_BUFLIST_POOL_CAPTURE_META);
	KUNIT_EXPECT_EQ(test, bl->buffers[ARRAY_SIZE(cap_idx)].iovas[0], 0x30000000ULL);
	KUNIT_EXPECT_EQ(test, bl->buffers[ARRAY_SIZE(cap_idx)].pool_type,
			(u32)CISP_POOL_TYPE_RENDERED);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
	/* A failed send keeps the ownership record: nothing is sent twice. */
	isp_test_send_result = 0;
	KUNIT_ASSERT_EQ(test, isp_submit_buffers(isp, false), 0);
	KUNIT_EXPECT_EQ(test, bl->num_buffers, 0ULL);

	/* Without capture metadata the batch before the start carries the frame. */
	isp->hw = &hw_nocap;
	isp->meta_surfs[5]->submitted = false;
	list_move_tail(&buf->link, &isp->bufs_pending);
	KUNIT_ASSERT_EQ(test, isp_submit_buffers(isp, true), 0);
	KUNIT_ASSERT_EQ(test, bl->num_buffers, 2ULL);
	KUNIT_EXPECT_EQ(test, bl->buffers[0].iovas[0], isp->meta_surfs[5]->iova);
	KUNIT_EXPECT_EQ(test, bl->buffers[0].pool_type, 0U);
	KUNIT_EXPECT_EQ(test, bl->buffers[1].iovas[0], 0x30000000ULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
}

/* The exposure report is found through the section table, never past it. */
static void isp_test_meta_exposure(struct kunit *test)
{
	static const struct apple_isp_hw hw = { .meta_exposure = true };
	static const struct apple_isp_hw hw_none = { };
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_surf meta = { .size = 0x2000 };
	u8 *virt = kunit_kzalloc(test, meta.size, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, virt);
	meta.virt = virt;
	isp->hw = &hw;
	isp->frame_gain = 256;

	/* fourth table entry: the section at 0x1870 */
	put_unaligned_le32(0x1870, virt + 0x1c);
	put_unaligned_le32(32475, virt + 0x1870);
	put_unaligned_le16(0x0800, virt + 0x1874);
	put_unaligned_le16(3253, virt + 0x1876);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 32475);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 3253);

	/* A short header cannot supply the section-table entry. */
	put_unaligned_le16(700, virt + 0x1876);
	meta.size = 0x1f;
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 3253);
	meta.size = 0x2000;
	put_unaligned_le16(3253, virt + 0x1876);

	/* a section that would end past the buffer is ignored */
	put_unaligned_le32(meta.size - 4, virt + 0x1c);
	put_unaligned_le32(1000, virt + meta.size - 4);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 3253);

	/* so is an unwritten section */
	put_unaligned_le32(0x1000, virt + 0x1c);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 32475);

	/* and firmware without the report */
	put_unaligned_le32(0x1870, virt + 0x1c);
	put_unaligned_le16(600, virt + 0x1876);
	isp->hw = &hw_none;
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 3253);
	isp->hw = &hw;
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 600);
}

static void isp_test_t8103_meta_exposure(struct kunit *test)
{
	static const struct apple_isp_hw hw = {
		.gen = ISP_GEN_T8103,
		.fw_abi = ISP_FW_ABI_LEGACY,
		.meta_size = ISP_META_SIZE_T8103,
		.meta_exposure = true,
	};
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_surf meta = { .size = ISP_META_SIZE_T8103 };
	u8 *virt = kunit_kzalloc(test, ISP_META_SIZE_T8103, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, virt);
	meta.virt = virt;
	isp->hw = &hw;
	v4l2_ctrl_handler_init(&isp->ctrl_handler, 3);
	isp_init_exposure_ctrls(isp);
	KUNIT_ASSERT_EQ(test, isp->ctrl_handler.error, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->gain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->exposure);

	/* T8103 13.5 section 3 at 0x1634: 50 Hz snapped exposure + gain */
	put_unaligned_le32(0x1634, virt + 0x1c);
	put_unaligned_le32(29973, virt + 0x1634);
	put_unaligned_le16(2184, virt + 0x163a);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 29973);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 2184);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->exposure), 300);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->gain), 2184);

	v4l2_ctrl_handler_free(&isp->ctrl_handler);
}

static void isp_test_t6031_meta_exposure(struct kunit *test)
{
	static const struct apple_isp_hw hw = {
		.gen = ISP_GEN_T6031,
		.fw_abi = ISP_FW_ABI_LEGACY,
		.meta_size = ISP_META_SIZE_T6031,
		.meta_exposure = true,
	};
	const u32 tail = ISP_META_SIZE_T6031 - ISP_META_EXPOSURE_SIZE;
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_surf meta = { .size = ISP_META_SIZE_T6031 };
	u8 *virt = kunit_kzalloc(test, ISP_META_SIZE_T6031, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, virt);
	meta.virt = virt;
	isp->hw = &hw;
	v4l2_ctrl_handler_init(&isp->ctrl_handler, 3);
	isp_init_exposure_ctrls(isp);
	KUNIT_ASSERT_EQ(test, isp->ctrl_handler.error, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->gain);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->exposure);

	/* T6031 27.2 section 3 in 0x4a40 metadata: 50 Hz snapped 20 ms + gain */
	put_unaligned_le32(0x1740, virt + 0x1c);
	put_unaligned_le32(19982, virt + 0x1740);
	put_unaligned_le16(1536, virt + 0x1746);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 19982U);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 1536U);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->exposure), 200);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->gain), 1536);

	/* Last valid 8-byte record inside ISP_META_SIZE_T6031 succeeds. */
	put_unaligned_le32(tail, virt + 0x1c);
	put_unaligned_le32(9991, virt + tail);
	put_unaligned_le16(512, virt + tail + ISP_META_EXPOSURE_GAIN);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 9991U);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 512U);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->exposure), 100);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->gain), 512);

	/* One byte past the 0x4a40 tail is rejected without overwriting. */
	put_unaligned_le32(tail + 1, virt + 0x1c);
	isp_meta_read_exposure(isp, &meta);
	KUNIT_EXPECT_EQ(test, isp->frame_exposure_us, 9991U);
	KUNIT_EXPECT_EQ(test, isp->frame_gain, 512U);

	v4l2_ctrl_handler_free(&isp->ctrl_handler);
}

/* Returned suspended buffers remain queued, but no longer outstanding. */
static void isp_test_suspended_return(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct apple_isp_hw hw = {};
	struct isp_surf surface = {};
	struct isp_channel chan = {};
	struct isp_buffer *buf;
	struct isp_buflist *bl;

	isp->hw = &hw;
	isp->fw_iova_mask = U64_MAX;
	spin_lock_init(&isp->buf_lock);
	INIT_LIST_HEAD(&isp->bufs_pending);
	INIT_LIST_HEAD(&isp->bufs_submitted);
	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	buf->surfs[0].iova = 0x300000;
	list_add_tail(&buf->link, &isp->bufs_submitted);
	bl = kunit_kzalloc(test, sizeof(*bl) + sizeof(bl->buffers[0]), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bl);
	bl->num_buffers = 1;
	bl->buffers[0].iovas[0] = buf->surfs[0].iova;
	bl->buffers[0].pool_type = CISP_POOL_TYPE_RENDERED;
	surface.iova = 0x1000;
	surface.virt = bl;
	surface.size = sizeof(*bl) + sizeof(bl->buffers[0]);
	isp->bt_surf = &surface;
	chan.req.arg0 = surface.iova;
	chan.req.arg1 = surface.size;
	set_bit(ISP_STATE_SLEEPING, &isp->state);
	KUNIT_EXPECT_EQ(test, ipc_bt_handle(isp, &chan), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	KUNIT_EXPECT_PTR_EQ(test, isp->bufs_pending.next, &buf->link);
	KUNIT_EXPECT_EQ(test, isp->sequence, 0);
}

struct isp_test_wait {
	struct vb2_queue *queue;
	struct completion entered;
	struct completion exited;
	long remaining;
};

static int isp_test_queue_waiter(void *arg)
{
	struct isp_test_wait *w = arg;
	DEFINE_WAIT(wait);

	prepare_to_wait(&w->queue->done_wq, &wait, TASK_UNINTERRUPTIBLE);
	complete(&w->entered);
	w->remaining = schedule_timeout(5 * HZ);
	finish_wait(&w->queue->done_wq, &wait);
	complete(&w->exited);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(HZ);
	return 0;
}

/* Use the real vb2 error wakeup, waitqueue and startup notification lock. */
static void isp_test_error_wakeup(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_test_wait w = { .queue = &isp->vbq };
	struct task_struct *task;

	spin_lock_init(&isp->buf_lock);
	init_waitqueue_head(&isp->vbq.done_wq);
	isp->ipc_error = -EIO;
	apple_isp_video_error(isp);
	KUNIT_EXPECT_FALSE(test, isp->vbq.error);
	set_bit(ISP_STATE_STREAMING, &isp->state);
	isp->ipc_error = 0;
	apple_isp_video_error(isp);
	KUNIT_EXPECT_FALSE(test, isp->vbq.error);
	init_completion(&w.entered);
	init_completion(&w.exited);
	task = kthread_run(isp_test_queue_waiter, &w, "isp-test-wait");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	wait_for_completion(&w.entered);
	isp->ipc_error = -EIO;
	apple_isp_video_error(isp);
	wait_for_completion(&w.exited);
	kthread_stop(task);
	KUNIT_EXPECT_TRUE(test, isp->vbq.error);
	KUNIT_EXPECT_GT(test, w.remaining, 0L);
}

static void isp_test_exposure_control_gate(struct kunit *test)
{
	static const struct apple_isp_hw hw_none = { };
	static const struct apple_isp_hw hw = { .meta_exposure = true };
	struct apple_isp *isp = isp_test_alloc(test);

	v4l2_ctrl_handler_init(&isp->ctrl_handler, 3);
	isp->hw = &hw_none;
	isp_init_exposure_ctrls(isp);
	KUNIT_EXPECT_PTR_EQ(test, isp->gain, NULL);
	KUNIT_EXPECT_PTR_EQ(test, isp->exposure, NULL);
	isp->hw = &hw;
	isp_init_exposure_ctrls(isp);
	KUNIT_EXPECT_EQ(test, isp->ctrl_handler.error, 0);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, isp->gain);
	KUNIT_EXPECT_NOT_ERR_OR_NULL(test, isp->exposure);
	if (isp->gain)
		KUNIT_EXPECT_EQ(test, isp->gain->flags &
			(V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE),
			(u32)(V4L2_CTRL_FLAG_READ_ONLY | V4L2_CTRL_FLAG_VOLATILE));
	v4l2_ctrl_handler_free(&isp->ctrl_handler);
}

static void isp_test_card_name(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	char card[32];

	/* Older FaceTime HD Macs (and MacBook Neo) keep "FaceTime HD Camera". */
	apple_isp_format_card_name("Apple MacBook Air (13-inch, M2, 2022)",
				   false, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");

	apple_isp_format_card_name("Apple MacBook Neo (A18 Pro, 2026)",
				   false, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");

	/* Center Stage Macs derive "<Mac model> Camera" from DT root /model. */
	apple_isp_format_card_name("Apple MacBook Pro (14-inch, M5 Pro, 2026)",
				   true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "MacBook Pro Camera");

	apple_isp_format_card_name("Apple MacBook Air (13-inch, M4, 2025)",
				   true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "MacBook Air Camera");

	apple_isp_format_card_name("Apple iMac (24-inch, M4, 2024)",
				   true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "iMac Camera");

	/* Missing, empty, or over-long model falls back safely. */
	apple_isp_format_card_name(NULL, true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");
	apple_isp_format_card_name("Apple ", true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");
	apple_isp_format_card_name("Apple (2025)", true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");
	apple_isp_format_card_name("Apple VeryLongModelNameThatExceedsCard",
				   true, card, sizeof(card));
	KUNIT_EXPECT_STREQ(test, card, "FaceTime HD Camera");

	/* Both DT apple,center-stage and detected IMX958 trigger Center Stage. */
	KUNIT_EXPECT_FALSE(test, apple_isp_is_center_stage(isp));
	isp->center_stage = true;
	KUNIT_EXPECT_TRUE(test, apple_isp_is_center_stage(isp));
	isp->center_stage = false;
	isp_get_current_format(isp)->version = 0x958;
	KUNIT_EXPECT_FALSE(test, apple_isp_is_center_stage(isp));
	isp->camera_detected = true;
	KUNIT_EXPECT_TRUE(test, apple_isp_is_center_stage(isp));
}

static void isp_test_select_preset_large_dims(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_preset presets[] = {
		{ .index = 0, .output_dim = { 320, 180 } },
		{ .index = 1, .output_dim = { 640, 480 } },
		{ .index = 2, .output_dim = { 1280, 720 } },
	};

	isp->presets = presets;
	isp->num_presets = ARRAY_SIZE(presets);

	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 320, 180, V4L2_PIX_FMT_NV12),
			    &presets[0]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 640, 480, V4L2_PIX_FMT_NV12),
			    &presets[1]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 1280, 720, V4L2_PIX_FMT_NV12),
			    &presets[2]);

	/* U32_MAX must pick the largest preset, not wrap to -1 near 320x180. */
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, U32_MAX, U32_MAX, V4L2_PIX_FMT_NV12),
			    &presets[2]);
	/* Sum of two >0x40000000 deltas must not overflow signed int. */
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 0x40000500U, 0x40000500U,
						    V4L2_PIX_FMT_NV12),
			    &presets[2]);
	/* Difference of 0x80000000 must not hit abs(INT_MIN) undefined behaviour. */
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 0x80000000U + 320,
						    0x80000000U + 180, V4L2_PIX_FMT_NV12),
			    &presets[2]);
	KUNIT_EXPECT_PTR_EQ(test, isp_select_preset(isp, 0x80000000U + 1280,
						    0x80000000U + 720, V4L2_PIX_FMT_NV12),
			    &presets[2]);
}

static void isp_test_desk_view_queue(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *main_fmt = isp_get_current_format(isp);
	struct isp_preset main_preset = { .output_dim = { 640, 480 } };
	unsigned int sizes[VB2_MAX_PLANES] = {};
	unsigned int nbuffers = VB2_MAX_FRAME, num_planes = 0;

	isp->dev = kunit_device_register(test, "apple-isp-desk-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);
	isp->hw = &isp_test_t6040;
	isp->has_desk_view = true;
	isp->desk_preset = (struct isp_preset){
		.index = 6,
		.input_dim = { 3040, 5760 },
		.crop_offset = { 240, 960 },
		.crop_size = { 2560, 1920 },
		.output_dim = { 1920, 1440 },
	};
	isp->frame_rate = 30;
	isp->desk_frame_rate = 25;

	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, main_fmt, &main_preset,
					     V4L2_PIX_FMT_NV12), 0);
	KUNIT_ASSERT_EQ(test, isp_set_preset(isp, &isp->desk_fmt,
					     &isp->desk_preset,
					     V4L2_PIX_FMT_NV12), 0);
	KUNIT_ASSERT_EQ(test, isp_vb2_queue_init(isp), 0);
	KUNIT_ASSERT_EQ(test, isp_vb2_init_queue(isp, &isp->desk_vbq), 0);
	isp_test_import_slots(test, &isp->desk_vbq);

	/* Desk queue uses its own 1920x1440 NV12 format without touching main. */
	KUNIT_EXPECT_PTR_EQ(test, isp_get_queue_format(isp, &isp->vbq), main_fmt);
	KUNIT_EXPECT_PTR_EQ(test, isp_get_queue_format(isp, &isp->desk_vbq),
			    &isp->desk_fmt);
	KUNIT_EXPECT_PTR_EQ(test, isp_other_vbq(isp, &isp->vbq), &isp->desk_vbq);
	KUNIT_EXPECT_PTR_EQ(test, isp_other_vbq(isp, &isp->desk_vbq), &isp->vbq);

	KUNIT_ASSERT_EQ(test, isp_vb2_queue_setup(&isp->desk_vbq, &nbuffers,
						  &num_planes, sizes, NULL), 0);
	KUNIT_EXPECT_EQ(test, nbuffers, ISP_MAX_BUFFERS);
	KUNIT_EXPECT_EQ(test, num_planes, 1);
	KUNIT_EXPECT_EQ(test, sizes[0], 1920U * 1440U * 3U / 2U);
	KUNIT_EXPECT_EQ(test, main_fmt->total_size, (size_t)(640U * 480U * 3U / 2U));

	/* Active queue selects stream format/rate and excludes the other node. */
	isp->active_vbq = &isp->vbq;
	KUNIT_EXPECT_FALSE(test, isp_stream_is_desk(isp));
	KUNIT_EXPECT_PTR_EQ(test, isp_get_stream_format(isp), main_fmt);
	KUNIT_EXPECT_EQ(test, isp_get_stream_frame_rate(isp), 30U);
	KUNIT_EXPECT_EQ(test, isp_vb2_start_streaming(&isp->desk_vbq, 2), -EBUSY);

	isp->active_vbq = &isp->desk_vbq;
	KUNIT_EXPECT_TRUE(test, isp_stream_is_desk(isp));
	KUNIT_EXPECT_PTR_EQ(test, isp_get_stream_format(isp), &isp->desk_fmt);
	KUNIT_EXPECT_EQ(test, isp_get_stream_frame_rate(isp), 25U);
	KUNIT_EXPECT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), -EBUSY);

	isp->active_vbq = NULL;
	vb2_queue_release(&isp->desk_vbq);
	vb2_queue_release(&isp->vbq);
}

static void isp_test_frame_rate_order(struct kunit *test)
{
	static const unsigned int expected[] = { 30, 25, 24, 20, 15, 60 };
	struct v4l2_fract tpf;

	KUNIT_ASSERT_EQ(test, isp_num_rates(60), ARRAY_SIZE(expected));
	for (unsigned int i = 0; i < ARRAY_SIZE(expected); i++)
		KUNIT_EXPECT_EQ(test, isp_rate_at(60, i), expected[i]);

	tpf = (struct v4l2_fract){ 1, 30 };
	KUNIT_EXPECT_EQ(test, isp_closest_frame_rate(&tpf, 60), 30U);
	tpf = (struct v4l2_fract){ 1, 60 };
	KUNIT_EXPECT_EQ(test, isp_closest_frame_rate(&tpf, 60), 60U);
}

struct isp_test_stream_ops_state {
	unsigned int start_calls;
	unsigned int stop_calls;
	int start_ret;
	bool fail_ipc_on_send;
};

static int isp_test_stub_start_streaming(struct apple_isp *isp)
{
	struct isp_test_stream_ops_state *st = kunit_get_current_test()->priv;

	st->start_calls++;
	if (!st->start_ret)
		set_bit(ISP_STATE_STREAMING, &isp->state);
	return st->start_ret;
}

static void isp_test_stub_stop_streaming_hw(struct apple_isp *isp)
{
	struct isp_test_stream_ops_state *st = kunit_get_current_test()->priv;

	st->stop_calls++;
}

static int isp_test_stub_send_ipc_failed(struct apple_isp *isp,
					 struct isp_channel *chan,
					 unsigned long timeout)
{
	struct isp_test_stream_ops_state *st = kunit_get_current_test()->priv;

	if (st->fail_ipc_on_send)
		isp->ipc_failed = true;
	return -EIO;
}

static struct isp_buffer *isp_test_init_active_buf(struct kunit *test,
						   struct apple_isp *isp,
						   struct vb2_queue *q)
{
	struct isp_buffer *buf;

	buf = kunit_kzalloc(test, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	buf->vb.vb2_buf.vb2_queue = q;
	buf->vb.vb2_buf.state = VB2_BUF_STATE_ACTIVE;
	buf->surfs[0].iova = 0x20000000;
	atomic_inc(&q->owned_by_drv_count);
	return buf;
}

static void isp_test_init_mock_vbq(struct apple_isp *isp, struct vb2_queue *q)
{
	q->drv_priv = isp;
	spin_lock_init(&q->done_lock);
	INIT_LIST_HEAD(&q->done_list);
	init_waitqueue_head(&q->done_wq);
	atomic_set(&q->owned_by_drv_count, 0);
	INIT_LIST_HEAD(&isp->bufs_pending);
	INIT_LIST_HEAD(&isp->bufs_submitted);
}

/*
 * Suspending a stream that was already revoked or errored must stop hardware
 * and retire buffers without setting ISP_STATE_SLEEPING, so resume never
 * restarts the ISP or reacquires the capture privacy indicator.
 */
static void isp_test_suspend_skips_restart_on_broken_stream(struct kunit *test)
{
	struct isp_test_stream_ops_state st = {};

	test->priv = &st;
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_stub_start_streaming);
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_stub_stop_streaming_hw);

	for (unsigned int mode = 0; mode < 4; mode++) {
		struct apple_isp *isp = isp_test_alloc(test);
		struct isp_buffer *buf;

		isp_test_init_mock_vbq(isp, &isp->vbq);
		isp->active_vbq = &isp->vbq;
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		list_add_tail(&buf->link, &isp->bufs_submitted);
		set_bit(ISP_STATE_STREAMING, &isp->state);
		st.start_calls = 0;
		st.stop_calls = 0;

		if (mode == 1)
			WRITE_ONCE(isp->privacy_revoked, true);
		else if (mode == 2)
			WRITE_ONCE(isp->ipc_error, -EIO);
		else if (mode == 3)
			isp->vbq.error = 1;

		KUNIT_ASSERT_EQ(test, apple_isp_video_suspend(isp), 0);
		KUNIT_EXPECT_EQ(test, st.stop_calls, 1U);
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));

		if (mode == 0) {
			/* Healthy stream suspends and restarts on resume. */
			KUNIT_EXPECT_TRUE(test, test_bit(ISP_STATE_SLEEPING, &isp->state));
			KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
			KUNIT_EXPECT_FALSE(test, list_empty(&isp->bufs_pending));
			KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);

			KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
			KUNIT_EXPECT_EQ(test, st.start_calls, 1U);
			KUNIT_EXPECT_TRUE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
			KUNIT_EXPECT_FALSE(test, isp->vbq.error);
		} else {
			/* Revoked or errored stream must never restart on resume. */
			KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_SLEEPING, &isp->state));
			KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
			KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
			KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
			KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
			KUNIT_EXPECT_TRUE(test, isp->vbq.error);

			KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
			KUNIT_EXPECT_EQ(test, st.start_calls, 0U);
			KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
		}
	}
}

/*
 * Even if privacy revocation or an IPC/queue error arrives after suspend
 * marks ISP_STATE_SLEEPING, resume must retire buffers and stay stopped.
 */
/*
 * Stopping the camera for system sleep halts non-resident (or fw_restart)
 * firmware cleanly, which sets ipc_error = -ESHUTDOWN and leaves fw_state at
 * ISP_FW_OFF. Resume must restart such a stream, while still refusing to
 * restart if firmware is ISP_FW_DEAD or if a real IPC error occurred.
 */
static void isp_test_resume_restarts_after_clean_shutdown(struct kunit *test)
{
	struct isp_test_stream_ops_state st = {};

	test->priv = &st;
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_stub_start_streaming);

	/* Clean shutdown (-ESHUTDOWN + ISP_FW_OFF) restarts streaming. */
	{
		struct apple_isp *isp = isp_test_alloc(test);
		struct isp_buffer *buf;

		isp_test_init_mock_vbq(isp, &isp->vbq);
		isp->active_vbq = &isp->vbq;
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		list_add_tail(&buf->link, &isp->bufs_pending);
		set_bit(ISP_STATE_SLEEPING, &isp->state);
		isp->fw_state = ISP_FW_OFF;
		WRITE_ONCE(isp->ipc_error, -ESHUTDOWN);
		st.start_calls = 0;

		KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
		KUNIT_EXPECT_EQ(test, st.start_calls, 1U);
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_SLEEPING, &isp->state));
		KUNIT_EXPECT_TRUE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
		KUNIT_EXPECT_FALSE(test, isp->vbq.error);
		KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);
	}

	/* Dead non-restartable firmware (-ESHUTDOWN + ISP_FW_DEAD) stays stopped. */
	{
		struct apple_isp *isp = isp_test_alloc(test);
		struct isp_buffer *buf;

		isp_test_init_mock_vbq(isp, &isp->vbq);
		isp->active_vbq = &isp->vbq;
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		list_add_tail(&buf->link, &isp->bufs_pending);
		set_bit(ISP_STATE_SLEEPING, &isp->state);
		isp->fw_state = ISP_FW_DEAD;
		WRITE_ONCE(isp->ipc_error, -ESHUTDOWN);
		st.start_calls = 0;

		KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
		KUNIT_EXPECT_EQ(test, st.start_calls, 0U);
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_SLEEPING, &isp->state));
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
		KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
		KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
		KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
		KUNIT_EXPECT_TRUE(test, isp->vbq.error);
	}
}

static void isp_test_resume_skips_restart_if_broken_during_sleep(struct kunit *test)
{
	struct isp_test_stream_ops_state st = {};

	test->priv = &st;
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_stub_start_streaming);

	for (unsigned int mode = 0; mode < 3; mode++) {
		struct apple_isp *isp = isp_test_alloc(test);
		struct isp_buffer *buf;

		isp_test_init_mock_vbq(isp, &isp->vbq);
		isp->active_vbq = &isp->vbq;
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		list_add_tail(&buf->link, &isp->bufs_pending);
		set_bit(ISP_STATE_SLEEPING, &isp->state);
		st.start_calls = 0;

		if (mode == 0)
			WRITE_ONCE(isp->privacy_revoked, true);
		else if (mode == 1)
			WRITE_ONCE(isp->ipc_error, -EIO);
		else
			isp->vbq.error = 1;

		KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
		KUNIT_EXPECT_EQ(test, st.start_calls, 0U);
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_SLEEPING, &isp->state));
		KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
		KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
		KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
		KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
		KUNIT_EXPECT_TRUE(test, isp->vbq.error);
	}
}

/*
 * When isp_vb2_buf_queue() hits an unrecoverable IPC failure (ipc_failed),
 * it must stop streaming (clearing ISP_STATE_STREAMING and tearing down
 * hardware/privacy state) before releasing buffers and signalling queue error.
 */
static void isp_test_buf_queue_ipc_failed_stops_streaming(struct kunit *test)
{
	static const struct apple_isp_hw hw = {};
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_test_stream_ops_state st = { .fail_ipc_on_send = true };
	struct isp_buffer *buf_prev, *buf_new;

	isp->hw = &hw;
	fmt->pixelformat = V4L2_PIX_FMT_NV12;
	fmt->num_planes = 1;
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;
	isp->cmd_virt = kunit_kzalloc(test, ISP_CMD_AREA_SIZE(0), GFP_KERNEL);
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->submitted = true;
	}

	buf_prev = isp_test_init_active_buf(test, isp, &isp->vbq);
	list_add_tail(&buf_prev->link, &isp->bufs_submitted);
	buf_new = isp_test_init_active_buf(test, isp, &isp->vbq);
	set_bit(ISP_STATE_STREAMING, &isp->state);

	test->priv = &st;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_stub_send_ipc_failed);
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_stub_stop_streaming_hw);

	isp_vb2_buf_queue(&buf_new->vb.vb2_buf);

	KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
	KUNIT_EXPECT_EQ(test, st.stop_calls, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, buf_prev->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, buf_new->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
	KUNIT_EXPECT_TRUE(test, isp->vbq.error);
}

/* A stream whose admission was revoked while it started must not run. */
static void isp_test_revoke_during_start(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);

	KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(ISP_STATE_STREAMING, &isp->state));

	clear_bit(ISP_STATE_STREAMING, &isp->state);
	isp->capture_indicator_asserted = true;
	KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), 0);
	KUNIT_EXPECT_TRUE(test, test_bit(ISP_STATE_STREAMING, &isp->state));

	clear_bit(ISP_STATE_STREAMING, &isp->state);
	WRITE_ONCE(isp->privacy_revoked, true);
	KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), -EIO);
	KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));

	WRITE_ONCE(isp->privacy_revoked, false);
	WRITE_ONCE(isp->ipc_error, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, test_bit(ISP_STATE_STREAMING, &isp->state));
}

/* A frame that comes back while the stream starts belongs to that start. */
static void isp_test_return_during_start(struct kunit *test)
{
	for (unsigned int fail = 0; fail < 2; fail++) {
		struct apple_isp *isp = isp_test_alloc(test);
		struct isp_surf surface = { .iova = 0x1000 };
		struct isp_channel chan = {
			.req.arg2 = ISP_IPC_BUFEXC_FLAG_RENDER,
		};
		struct isp_buflist *bl;
		struct isp_buffer *buf;

		isp_get_current_format(isp)->pixelformat = V4L2_PIX_FMT_NV12;
		isp->hw = &isp_test_t6040;
		isp->fw_iova_mask = U64_MAX;
		isp_test_init_mock_vbq(isp, &isp->vbq);
		isp->active_vbq = &isp->vbq;
		isp->capture_indicator_asserted = true;
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		list_add_tail(&buf->link, &isp->bufs_submitted);

		surface.size = sizeof(*bl) + sizeof(bl->buffers[0]);
		bl = kunit_kzalloc(test, surface.size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, bl);
		bl->num_buffers = 1;
		bl->buffers[0].iovas[0] = buf->surfs[0].iova;
		bl->buffers[0].pool_type = CISP_POOL_TYPE_RENDERED;
		surface.virt = bl;
		isp->bt_surf = &surface;
		chan.req.arg0 = surface.iova;
		chan.req.arg1 = surface.size;

		KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
		ipc_bt_complete(isp);
		KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);
		KUNIT_EXPECT_TRUE(test, list_empty(&isp->vbq.done_list));

		if (fail) {
			WRITE_ONCE(isp->privacy_revoked, true);
			KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), -EIO);
			isp_vb2_release_buffers(isp, VB2_BUF_STATE_QUEUED);
			KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_QUEUED);
			KUNIT_EXPECT_TRUE(test, list_empty(&isp->vbq.done_list));
		} else {
			KUNIT_EXPECT_EQ(test, isp_stream_set_running(isp), 0);
			KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_DONE);
			KUNIT_EXPECT_TRUE(test, list_is_singular(&isp->vbq.done_list));
		}
		KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_held));
		KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
	}
}

/* Without a reserve too, a revoked stream sends no buffer and keeps it for STREAMOFF. */
static void isp_test_buf_queue_revoked(struct kunit *test)
{
	static const struct apple_isp_hw hw = {};
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_buffer *buf_prev, *buf_new;
	unsigned int calls = 0;

	isp->hw = &hw;
	fmt->pixelformat = V4L2_PIX_FMT_NV12;
	fmt->num_planes = 1;
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;
	isp->cmd_virt = kunit_kzalloc(test, ISP_CMD_AREA_SIZE(0), GFP_KERNEL);
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->submitted = true;
	}
	buf_prev = isp_test_init_active_buf(test, isp, &isp->vbq);
	list_add_tail(&buf_prev->link, &isp->bufs_submitted);
	buf_new = isp_test_init_active_buf(test, isp, &isp->vbq);
	set_bit(ISP_STATE_STREAMING, &isp->state);
	WRITE_ONCE(isp->privacy_revoked, true);
	test->priv = &calls;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_buffer_ack);

	isp_vb2_buf_queue(&buf_new->vb.vb2_buf);

	KUNIT_EXPECT_EQ(test, calls, 0U);
	KUNIT_EXPECT_TRUE(test, list_is_singular(&isp->bufs_submitted));
	KUNIT_EXPECT_TRUE(test, list_is_singular(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, buf_new->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);
}

static void isp_test_refill_wakeup(struct work_struct *work)
{
	struct apple_isp *isp = container_of(work, struct apple_isp, refill_work);

	complete(dev_get_drvdata(isp->dev));
}

/* Exercise the real batch, return, ACK and refill paths with no sensor. */
static void isp_test_nv12_starvation(struct kunit *test)
{
	static const struct apple_isp_hw hw = { .scl1 = true };
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	DECLARE_COMPLETION_ONSTACK(refill);
	struct isp_surf report = { .iova = 0x1000, .size = ISP_CMD_AREA_SIZE(0) };
	struct isp_channel chan = {
		.req = { .arg0 = report.iova, .arg1 = report.size,
			 .arg2 = ISP_IPC_BUFEXC_FLAG_RENDER },
	};
	struct isp_buflist *bl;
	struct isp_buffer *buf;
	unsigned int calls = 0;

	isp->hw = &hw;
	fmt->pixelformat = V4L2_PIX_FMT_NV12;
	fmt->num_planes = 2;
	fmt->plane_size[0] = 2048;
	fmt->plane_size[1] = 1024;
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;
	isp->fw_iova_mask = U64_MAX;
	isp->bt_surf = &report;
	bl = kunit_kzalloc(test, report.size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bl);
	isp->cmd_virt = bl;
	report.virt = bl;
	isp->chan_bh = kunit_kzalloc(test, sizeof(*isp->chan_bh), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->iova = 0x100000 + i * 4096;
		isp->meta_surfs[i]->submitted = true;
	}
	INIT_LIST_HEAD(&isp->recycle);
	for (unsigned int i = 0; i < ISP_MIN_FRAMES; i++) {
		isp->discard[i] = kunit_kzalloc(test, sizeof(struct isp_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->discard[i]);
		isp->discard[i]->iova = 0x10021000000ULL + i * 4096;
	}

	/* Check the IRQ wakeup, then run the task-local IPC stub in this thread. */
	isp->dev = kunit_device_register(test, "apple-isp-refill");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);
	dev_set_drvdata(isp->dev, &refill);
	INIT_WORK(&isp->refill_work, isp_test_refill_wakeup);
	test->priv = &calls;
	kunit_activate_static_stub(test, ipc_chan_send, isp_test_buffer_ack);
	set_bit(ISP_STATE_STREAMING, &isp->state);
	buf = isp_test_init_active_buf(test, isp, &isp->vbq);
	isp_vb2_buf_queue(&buf->vb.vb2_buf);
	KUNIT_ASSERT_EQ(test, bl->num_buffers, 2ULL);
	KUNIT_EXPECT_EQ(test, bl->buffers[0].iovas[0], buf->surfs[0].iova);
	KUNIT_EXPECT_EQ(test, bl->buffers[1].iovas[0], isp->discard[0]->iova);
	KUNIT_EXPECT_EQ(test, bl->buffers[1].iovas[1], isp->discard[0]->iova + 2048);
	KUNIT_EXPECT_EQ(test, bl->buffers[1].pool_type, (u32)CISP_POOL_TYPE_RENDERED_SCL1);
	KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
	KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);
	KUNIT_EXPECT_TRUE(test, isp->discard[0]->submitted);
	KUNIT_EXPECT_EQ(test, isp_rendered_in_flight(isp), 2U);
	ipc_bt_complete(isp);
	flush_work(&isp->refill_work);
	KUNIT_ASSERT_TRUE(test, try_wait_for_completion(&refill));
	disable_work_sync(&isp->refill_work);
	KUNIT_EXPECT_EQ(test, buf->vb.vb2_buf.state, VB2_BUF_STATE_DONE);
	KUNIT_EXPECT_EQ(test, buf->vb.sequence, 0U);
	KUNIT_EXPECT_FALSE(test, isp->discard[0]->submitted);

	/* No more QBUF. Return both spare frames and a metadata surface. */
	for (unsigned int i = 0; i < 64; i++) {
		isp_refill_work(&isp->refill_work);
		KUNIT_ASSERT_EQ(test, bl->num_buffers, i ? 3ULL : 2ULL);
		KUNIT_EXPECT_EQ(test, calls, i + 2);
		KUNIT_EXPECT_EQ(test, isp_rendered_in_flight(isp), 2U);
		if (!i) {
			bl->buffers[2].iovas[0] = isp->meta_surfs[0]->iova;
			bl->num_buffers++;
		}
		for (unsigned int j = 0; j < bl->num_buffers; j++)
			bl->buffers[j].iovas[0] = (u32)bl->buffers[j].iovas[0];
		KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
		KUNIT_EXPECT_TRUE(test, isp->meta_surfs[0]->submitted);
		ipc_bt_complete(isp);
		KUNIT_EXPECT_FALSE(test, isp->meta_surfs[0]->submitted);
		KUNIT_EXPECT_EQ(test, isp->sequence, 2U + (i + 1) * 2);
		KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
	}

	/* A return cannot claim a target again until the next submission. */
	bl->num_buffers = 1;
	bl->buffers[0] = bl->buffers[1];
	KUNIT_EXPECT_EQ(test, ipc_bt_handle(isp, &chan), -EIO);
	KUNIT_EXPECT_EQ(test, isp_rendered_in_flight(isp), 0U);

	/* Both spares still out when userspace returns the entire pool. */
	isp_refill_work(&isp->refill_work);
	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		buf = isp_test_init_active_buf(test, isp, &isp->vbq);
		buf->surfs[0].iova = 0x30000000 + i * 4096;
		list_add_tail(&buf->link, &isp->bufs_pending);
	}
	isp_refill_work(&isp->refill_work);
	KUNIT_EXPECT_EQ(test, bl->num_buffers, (u64)(ISP_MAX_BUFFERS - ISP_MIN_FRAMES));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&isp->bufs_pending), (size_t)ISP_MIN_FRAMES);
	KUNIT_EXPECT_EQ(test, isp_rendered_in_flight(isp), (unsigned int)ISP_MAX_BUFFERS);
	bl->num_buffers = 2;
	for (unsigned int i = 0; i < 2; i++)
		bl->buffers[i].iovas[0] = isp->discard[i]->iova;
	KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
	ipc_bt_complete(isp);
	clear_bit(ISP_STATE_STREAMING, &isp->state);
	isp_refill_work(&isp->refill_work);
	KUNIT_EXPECT_FALSE(test, list_empty(&isp->bufs_pending));
	set_bit(ISP_STATE_STREAMING, &isp->state);
	isp->privacy_revoked = true;
	isp_refill_work(&isp->refill_work);
	KUNIT_EXPECT_FALSE(test, list_empty(&isp->bufs_pending));
	isp->privacy_revoked = false;
	isp_refill_work(&isp->refill_work);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, isp_rendered_in_flight(isp), (unsigned int)ISP_MAX_BUFFERS);
}

/*
 * Deferred P010/discard returns sitting on bufs_returned and meta_returned
 * must be retired when streaming stops, so vb2 ownership is not leaked and
 * no stale buffer or metadata bit survives into a later stream.
 */
static void isp_test_stop_streaming_releases_returned_buffers(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_format *fmt = isp_get_current_format(isp);
	struct isp_test_stream_ops_state st = {};
	struct isp_buffer *buf_ret, *buf_sub;
	struct {
		u64 type, count;
		struct isp_buflist_buffer desc[2];
	} report = {
		.type = 2,
		.count = 2,
		.desc = {
			{
				.iovas = { 0x20000000, 0x203f4800 },
				.num_planes = 2,
				.pool_type = CISP_POOL_TYPE_RENDERED_SCL1,
				.tag = 7,
			},
			{
				.iovas = { 0x100000 },
				.num_planes = 1,
				.pool_type = CISP_POOL_TYPE_META,
			},
		},
	};
	struct isp_surf report_surf = {
		.iova = 0x30000000,
		.size = sizeof(report),
		.virt = &report,
	};
	struct isp_channel chan = {
		.req = {
			.arg0 = report_surf.iova,
			.arg1 = sizeof(report),
			.arg2 = ISP_IPC_BUFEXC_FLAG_RENDER,
		},
	};

	isp->hw = &isp_test_t6040;
	fmt->version = 0x958;
	fmt->pixelformat = V4L2_PIX_FMT_P010;
	fmt->plane_size[0] = 4147200;
	isp->fw_iova_mask = U64_MAX;
	isp->bt_surf = &report_surf;
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;

	for (unsigned int i = 0; i < ISP_MAX_BUFFERS; i++) {
		isp->meta_surfs[i] = kunit_kzalloc(test, sizeof(struct isp_surf),
						   GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, isp->meta_surfs[i]);
		isp->meta_surfs[i]->iova = 0x100000 + i * 0x1000;
		isp->meta_surfs[i]->submitted = true;
	}

	buf_ret = isp_test_init_active_buf(test, isp, &isp->vbq);
	buf_ret->surfs[0].iova = 0x10020000000ULL;
	buf_ret->tag = 7;
	list_add_tail(&buf_ret->link, &isp->bufs_submitted);

	buf_sub = isp_test_init_active_buf(test, isp, &isp->vbq);
	buf_sub->surfs[0].iova = 0x10021000000ULL;
	buf_sub->tag = 8;
	list_add_tail(&buf_sub->link, &isp->bufs_submitted);

	set_bit(ISP_STATE_STREAMING, &isp->state);
	KUNIT_ASSERT_EQ(test, ipc_bt_handle(isp, &chan), 0);
	KUNIT_ASSERT_FALSE(test, list_empty(&isp->bufs_returned));
	KUNIT_ASSERT_TRUE(test, test_bit(0, &isp->meta_returned));
	KUNIT_ASSERT_EQ(test, buf_ret->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);

	test->priv = &st;
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_stub_stop_streaming_hw);

	isp_vb2_stop_streaming(&isp->vbq);

	KUNIT_EXPECT_EQ(test, st.stop_calls, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_returned));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, isp->meta_returned, 0UL);
	KUNIT_EXPECT_EQ(test, buf_ret->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, buf_sub->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);

	/*
	 * A late or next-stream ipc_bt_complete() must not clear submitted on
	 * a freshly submitted metadata surface using a stale meta_returned bit.
	 */
	isp->meta_surfs[0]->submitted = true;
	ipc_bt_complete(isp);
	KUNIT_EXPECT_TRUE(test, isp->meta_surfs[0]->submitted);
}

/*
 * System suspend must move any deferred buffers on bufs_returned back to
 * bufs_pending on healthy suspend (so resume resubmits or releases them),
 * and retire them on broken-stream suspend.
 */
static void isp_test_suspend_handles_returned_buffers(struct kunit *test)
{
	struct isp_test_stream_ops_state st = {};
	struct apple_isp *isp;
	struct isp_buffer *buf_ret, *buf_sub;

	test->priv = &st;
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_stub_start_streaming);
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_stub_stop_streaming_hw);

	/* Healthy suspend followed by a failed resume. */
	isp = isp_test_alloc(test);
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;
	buf_ret = isp_test_init_active_buf(test, isp, &isp->vbq);
	buf_sub = isp_test_init_active_buf(test, isp, &isp->vbq);
	list_add_tail(&buf_ret->link, &isp->bufs_returned);
	list_add_tail(&buf_sub->link, &isp->bufs_submitted);
	__set_bit(1, &isp->meta_returned);
	set_bit(ISP_STATE_STREAMING, &isp->state);

	KUNIT_ASSERT_EQ(test, apple_isp_video_suspend(isp), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_returned));
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_submitted));
	KUNIT_EXPECT_EQ(test, list_count_nodes(&isp->bufs_pending), (size_t)2);
	KUNIT_EXPECT_PTR_EQ(test,
			    list_first_entry(&isp->bufs_pending,
					     struct isp_buffer, link),
			    buf_ret);
	KUNIT_EXPECT_EQ(test, isp->meta_returned, 0UL);
	KUNIT_EXPECT_EQ(test, buf_ret->vb.vb2_buf.state, VB2_BUF_STATE_ACTIVE);
	KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 2);

	st.start_ret = -EIO;
	KUNIT_ASSERT_EQ(test, apple_isp_video_resume(isp), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_pending));
	KUNIT_EXPECT_EQ(test, buf_ret->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, buf_sub->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);

	/* Broken-stream suspend must immediately retire bufs_returned too. */
	isp = isp_test_alloc(test);
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp->active_vbq = &isp->vbq;
	buf_ret = isp_test_init_active_buf(test, isp, &isp->vbq);
	list_add_tail(&buf_ret->link, &isp->bufs_returned);
	__set_bit(2, &isp->meta_returned);
	set_bit(ISP_STATE_STREAMING, &isp->state);
	WRITE_ONCE(isp->ipc_error, -EIO);

	KUNIT_ASSERT_EQ(test, apple_isp_video_suspend(isp), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&isp->bufs_returned));
	KUNIT_EXPECT_EQ(test, isp->meta_returned, 0UL);
	KUNIT_EXPECT_EQ(test, buf_ret->vb.vb2_buf.state, VB2_BUF_STATE_ERROR);
	KUNIT_EXPECT_EQ(test, atomic_read(&isp->vbq.owned_by_drv_count), 0);
}

/*
 * Tearing down discard reserve surfaces must drain isp->recycle before
 * releasing the surfaces so no freed discard surface remains linked on
 * isp->recycle and any pending recycled metadata surface is unsubmitted.
 */
static void isp_test_free_discard_drains_recycle(struct kunit *test)
{
	struct apple_isp *isp = isp_test_alloc(test);
	struct isp_surf *discard[ISP_MIN_FRAMES];
	struct isp_surf *meta;

	INIT_LIST_HEAD(&isp->recycle);
	for (unsigned int i = 0; i < ISP_MIN_FRAMES; i++) {
		discard[i] = kunit_kzalloc(test, sizeof(*discard[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, discard[i]);
		refcount_set(&discard[i]->refcount, 2);
		discard[i]->submitted = true;
		isp->discard[i] = discard[i];
	}
	meta = kunit_kzalloc(test, sizeof(*meta), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, meta);
	meta->submitted = true;

	list_add_tail(&discard[0]->head, &isp->recycle);
	list_add_tail(&meta->head, &isp->recycle);

	isp_free_discard(isp);

	KUNIT_EXPECT_TRUE(test, list_empty(&isp->recycle));
	KUNIT_EXPECT_FALSE(test, discard[0]->submitted);
	KUNIT_EXPECT_FALSE(test, meta->submitted);
	for (unsigned int i = 0; i < ISP_MIN_FRAMES; i++) {
		KUNIT_EXPECT_NULL(test, isp->discard[i]);
		KUNIT_EXPECT_EQ(test, refcount_read(&discard[i]->refcount), 1U);
	}
}

struct isp_test_live_ctrl_ctx {
	unsigned int calls;
	u32 opcodes[16];
	u32 arg0[16];
	u32 arg1[16];
	int fail_err;
	int set_ipc_error;
	u32 reply_cct;
};

static int isp_test_live_ctrl_cmd_stub(struct apple_isp *isp, void *args,
				       u32 insize, u32 outsize, int timeout)
{
	struct isp_test_live_ctrl_ctx *ctx = kunit_get_current_test()->priv;
	const u32 *words = args;

	if (ctx->calls < ARRAY_SIZE(ctx->opcodes)) {
		ctx->opcodes[ctx->calls] = words[1];
		ctx->arg0[ctx->calls] = insize >= 16 ? words[3] : 0;
		ctx->arg1[ctx->calls] = insize >= 20 ? words[4] : 0;
	}
	ctx->calls++;
	if (ctx->set_ipc_error)
		WRITE_ONCE(isp->ipc_error, ctx->set_ipc_error);
	if (!ctx->fail_err && words[1] == CISP_CMD_CH_AWB_CCT_GET &&
	    isp->cmd_virt && outsize >= sizeof(struct cmd_ch_awb_cct_get)) {
		struct cmd_ch_awb_cct_get *r = isp->cmd_virt;

		memcpy(r, args, sizeof(*r));
		r->cct = ctx->reply_cct;
	}
	return ctx->fail_err;
}

static int isp_test_live_ctrl_start_stub(struct apple_isp *isp)
{
	set_bit(ISP_STATE_STREAMING, &isp->state);
	isp->fw_state = ISP_FW_RUNNING;
	return 0;
}

static void isp_test_live_ctrl_stop_stub(struct apple_isp *isp)
{
	isp->fw_state = ISP_FW_OFF;
}

static void isp_test_init_live_ctrls(struct kunit *test, struct apple_isp *isp)
{
	v4l2_ctrl_handler_init(&isp->ctrl_handler, 5);
	isp->exposure_priority =
		v4l2_ctrl_new_std(&isp->ctrl_handler, &isp_ctrl_ops,
				  V4L2_CID_EXPOSURE_AUTO_PRIORITY, 0, 1, 1, 0);
	isp->power_line_frequency =
		v4l2_ctrl_new_std_menu(&isp->ctrl_handler, &isp_ctrl_ops,
				       V4L2_CID_POWER_LINE_FREQUENCY,
				       V4L2_CID_POWER_LINE_FREQUENCY_60HZ,
				       BIT(V4L2_CID_POWER_LINE_FREQUENCY_DISABLED),
				       V4L2_CID_POWER_LINE_FREQUENCY_50HZ);
	isp->sharpness =
		v4l2_ctrl_new_std(&isp->ctrl_handler, &isp_ctrl_ops,
				  V4L2_CID_SHARPNESS, 0, 255, 1, 0x80);
	isp->ae_bias =
		v4l2_ctrl_new_int_menu(&isp->ctrl_handler, &isp_ctrl_ops,
				       V4L2_CID_AUTO_EXPOSURE_BIAS,
				       ISP_AE_BIAS_NUM - 1,
				       ISP_AE_BIAS_DEFAULT,
				       isp_ae_bias_qmenu);
	isp->face_detect =
		v4l2_ctrl_new_custom(&isp->ctrl_handler, &isp_face_detect_ctrl,
				     NULL);
	KUNIT_ASSERT_EQ(test, isp->ctrl_handler.error, 0);
}

static void isp_test_live_ctrls_dispatch_and_grab(struct kunit *test)
{
	static const struct apple_isp_hw hw_live = {
		.gen = ISP_GEN_T8103,
		.fw_abi = ISP_FW_ABI_LEGACY,
		.power_line_freq = true,
		.sharpness_ctrl = true,
		.ae_bias_ctrl = true,
		.live_ctrls = true,
	};
	static const struct apple_isp_hw hw_static = {
		.gen = ISP_GEN_T6040,
		.fw_abi = ISP_FW_ABI_H17,
		.ae_bias_ctrl = true,
		.live_ctrls = false,
	};
	struct isp_test_live_ctrl_ctx ctx = {};
	struct apple_isp *isp = isp_test_alloc(test);

	isp->hw = &hw_live;
	isp->frame_rate = ISP_FRAME_RATE_DEFAULT;
	isp_get_current_format(isp)->pixelformat = V4L2_PIX_FMT_NV12;
	isp_test_init_mock_vbq(isp, &isp->vbq);
	isp_test_init_live_ctrls(test, isp);

	test->priv = &ctx;
	kunit_activate_static_stub(test, isp_cmd_send,
				   isp_test_live_ctrl_cmd_stub);
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_live_ctrl_start_stub);
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_live_ctrl_stop_stub);

	/* Idle updates record values with zero firmware commands. */
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 3), 0);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->sharpness, 0xa0), 0);
	KUNIT_EXPECT_EQ(test,
			v4l2_ctrl_s_ctrl(isp->power_line_frequency,
					 V4L2_CID_POWER_LINE_FREQUENCY_60HZ),
			0);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->exposure_priority, 1), 0);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);

	/* Starting a live-capable NV12 stream keeps the 4 controls ungrabbed. */
	mutex_lock(&isp->video_lock);
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_FALSE(test,
			   isp->exposure_priority->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_FALSE(test,
			   isp->power_line_frequency->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_FALSE(test,
			   isp->sharpness->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_FALSE(test,
			   isp->ae_bias->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test,
			  isp->face_detect->flags & V4L2_CTRL_FLAG_GRABBED);

	/* Live updates dispatch directly to the running firmware. */
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 9), 0);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->sharpness, 0xc0), 0);
	KUNIT_EXPECT_EQ(test,
			v4l2_ctrl_s_ctrl(isp->power_line_frequency,
					 V4L2_CID_POWER_LINE_FREQUENCY_50HZ),
			0);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->exposure_priority, 0), 0);
	KUNIT_ASSERT_EQ(test, ctx.calls, 6U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0],
			(u32)CISP_CMD_CH_AE_BIAS_EXPOSURE_SET);
	KUNIT_EXPECT_EQ(test, ctx.arg0[0], 0x0200U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[1],
			(u32)CISP_CMD_CH_KNOB_MANUAL_CONTROL_ENABLE);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[2], (u32)CISP_CMD_CH_SHARPNESS_SET);
	KUNIT_EXPECT_EQ(test, ctx.arg1[2], 0xc0U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[3],
			(u32)CISP_CMD_CH_KNOB_MANUAL_CONTROL_DISABLE);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[4],
			(u32)CISP_CMD_APPLE_CH_AE_FLICKER_FREQ_UPDATE_CURRENT_SET);
	KUNIT_EXPECT_EQ(test, ctx.arg0[4], 50U << 16);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[5],
			(u32)CISP_CMD_CH_AE_FRAME_RATE_MIN_SET);
	KUNIT_EXPECT_EQ(test, ctx.arg0[5],
			(u32)(ISP_FRAME_RATE_DEFAULT * ISP_FRAME_RATE_SCALE));

	/* Revoked stream rejects live commands without touching firmware. */
	ctx.calls = 0;
	WRITE_ONCE(isp->privacy_revoked, true);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 6), -EIO);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->ae_bias), 9);
	WRITE_ONCE(isp->privacy_revoked, false);

	/* Fatal IPC error wakes vb2 queue and preserves previous control value. */
	ctx.fail_err = -ETIME;
	ctx.set_ipc_error = -ETIME;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 0), -ETIME);
	KUNIT_EXPECT_TRUE(test, isp->vbq.error);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->ae_bias), 9);

	isp_vb2_stop_streaming(&isp->vbq);
	KUNIT_EXPECT_FALSE(test,
			   isp->face_detect->flags & V4L2_CTRL_FLAG_GRABBED);

	/* Non-live SoCs keep all 5 controls grabbed while streaming. */
	memset(&ctx, 0, sizeof(ctx));
	isp->hw = &hw_static;
	isp->vbq.error = 0;
	WRITE_ONCE(isp->ipc_error, 0);
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_TRUE(test,
			  isp->exposure_priority->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test,
			  isp->power_line_frequency->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test,
			  isp->sharpness->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test,
			  isp->ae_bias->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 6), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	isp_vb2_stop_streaming(&isp->vbq);
	KUNIT_EXPECT_FALSE(test,
			   isp->ae_bias->flags & V4L2_CTRL_FLAG_GRABBED);

	/* P010 streams grab controls even when live_ctrls is enabled. */
	isp->hw = &hw_live;
	isp_get_current_format(isp)->pixelformat = V4L2_PIX_FMT_P010;
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_TRUE(test,
			  isp->ae_bias->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->ae_bias, 6), -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	isp_vb2_stop_streaming(&isp->vbq);
	mutex_unlock(&isp->video_lock);

	v4l2_ctrl_handler_free(&isp->ctrl_handler);
}

static void isp_test_wb_and_3a_lock_v4l2(struct kunit *test)
{
	static const struct apple_isp_hw hw_live = {
		.gen = ISP_GEN_T8103,
		.fw_abi = ISP_FW_ABI_LEGACY,
		.meta_exposure = true,
		.wb_ctrl = true,
		.lock_3a_ctrl = true,
		.live_ctrls = true,
	};
	static const struct apple_isp_hw hw_static = {
		.gen = ISP_GEN_T6040,
		.fw_abi = ISP_FW_ABI_H17,
		.wb_ctrl = true,
		.lock_3a_ctrl = true,
		.live_ctrls = false,
	};
	struct isp_test_live_ctrl_ctx ctx = {};
	struct apple_isp *isp = isp_test_alloc(test);

	isp->hw = &hw_live;
	isp->frame_rate = ISP_FRAME_RATE_DEFAULT;
	isp->cmd_virt = kunit_kzalloc(test, 0x40, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp->cmd_virt);
	isp_get_current_format(isp)->pixelformat = V4L2_PIX_FMT_NV12;
	isp_test_init_mock_vbq(isp, &isp->vbq);

	v4l2_ctrl_handler_init(&isp->ctrl_handler, 5);
	isp->frame_cct = ISP_WB_TEMP_DEFAULT;
	isp->auto_wb = v4l2_ctrl_new_std(&isp->ctrl_handler, &isp_wb_ctrl_ops,
					 V4L2_CID_AUTO_WHITE_BALANCE,
					 0, 1, 1, 1);
	isp->wb_temp = v4l2_ctrl_new_std(&isp->ctrl_handler, &isp_wb_ctrl_ops,
					 V4L2_CID_WHITE_BALANCE_TEMPERATURE,
					 ISP_WB_TEMP_MIN, ISP_WB_TEMP_MAX,
					 1, ISP_WB_TEMP_DEFAULT);
	KUNIT_ASSERT_NOT_NULL(test, isp->auto_wb);
	KUNIT_ASSERT_NOT_NULL(test, isp->wb_temp);
	v4l2_ctrl_auto_cluster(2, &isp->auto_wb, 0, true);
	isp->lock_3a = v4l2_ctrl_new_std(&isp->ctrl_handler, &isp_ctrl_ops,
					 V4L2_CID_3A_LOCK, 0,
					 V4L2_LOCK_EXPOSURE |
					 V4L2_LOCK_WHITE_BALANCE, 0, 0);
	isp_init_exposure_ctrls(isp);
	KUNIT_ASSERT_EQ(test, isp->ctrl_handler.error, 0);

	/* Exposure telemetry keeps RO + VOLATILE for userspace denoisers. */
	KUNIT_ASSERT_NOT_NULL(test, isp->gain);
	KUNIT_ASSERT_NOT_NULL(test, isp->exposure);
	KUNIT_EXPECT_EQ(test,
			isp->gain->flags & (V4L2_CTRL_FLAG_READ_ONLY |
					    V4L2_CTRL_FLAG_VOLATILE),
			(unsigned long)(V4L2_CTRL_FLAG_READ_ONLY |
					V4L2_CTRL_FLAG_VOLATILE));
	KUNIT_EXPECT_EQ(test,
			isp->exposure->flags & (V4L2_CTRL_FLAG_READ_ONLY |
						V4L2_CTRL_FLAG_VOLATILE),
			(unsigned long)(V4L2_CTRL_FLAG_READ_ONLY |
					V4L2_CTRL_FLAG_VOLATILE));

	test->priv = &ctx;
	kunit_activate_static_stub(test, isp_cmd_send,
				   isp_test_live_ctrl_cmd_stub);
	kunit_activate_static_stub(test, apple_isp_start_streaming,
				   isp_test_live_ctrl_start_stub);
	kunit_activate_static_stub(test, apple_isp_stop_streaming_hw,
				   isp_test_live_ctrl_stop_stub);

	/* Auto cluster starts inactive/volatile and returns cached CCT idle. */
	KUNIT_EXPECT_TRUE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_INACTIVE);
	KUNIT_EXPECT_TRUE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_VOLATILE);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp),
			ISP_WB_TEMP_DEFAULT);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);

	/* Live NV12 stream keeps WB and 3A lock ungrabbed and queries CCT. */
	mutex_lock(&isp->video_lock);
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_FALSE(test, isp->auto_wb->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_FALSE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_FALSE(test, isp->lock_3a->flags & V4L2_CTRL_FLAG_GRABBED);

	ctx.reply_cct = 3310;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 3310);
	KUNIT_ASSERT_EQ(test, ctx.calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0], (u32)CISP_CMD_CH_AWB_CCT_GET);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->frame_cct), 3310U);

	/*
	 * Transitioning auto -> manual invokes g_volatile_ctrl first to carry
	 * over the current live Kelvin CCT, then SUSPEND + CCT_MANUAL.
	 */
	ctx.calls = 0;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->auto_wb, 0), 0);
	KUNIT_EXPECT_FALSE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_VOLATILE);
	KUNIT_EXPECT_EQ(test, ctx.calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0], (u32)CISP_CMD_CH_AWB_CCT_GET);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[1],
			(u32)CISP_CMD_CH_AWB_UPDATE_SUSPEND);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[2], (u32)CISP_CMD_CH_AWB_CCT_MANUAL);
	KUNIT_EXPECT_EQ(test, ctx.arg0[2], 3310U);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 3310);

	ctx.calls = 0;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->wb_temp, 2900), 0);
	KUNIT_EXPECT_EQ(test, ctx.calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0],
			(u32)CISP_CMD_CH_AWB_UPDATE_SUSPEND);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[1], (u32)CISP_CMD_CH_AWB_CCT_MANUAL);
	KUNIT_EXPECT_EQ(test, ctx.arg0[1], 2900U);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 2900);
	KUNIT_EXPECT_EQ(test, ctx.calls, 2U);

	/* 3A lock while in manual WB updates AE only and preserves manual WB. */
	ctx.calls = 0;
	KUNIT_EXPECT_EQ(test,
			v4l2_ctrl_s_ctrl(isp->lock_3a,
					 V4L2_LOCK_EXPOSURE |
					 V4L2_LOCK_WHITE_BALANCE),
			0);
	KUNIT_ASSERT_EQ(test, ctx.calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0],
			(u32)CISP_CMD_CH_AE_UPDATE_SUSPEND);

	/* Returning to auto WB while WB lock bit is set holds AWB suspended. */
	ctx.calls = 0;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->auto_wb, 1), 0);
	KUNIT_ASSERT_EQ(test, ctx.calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0],
			(u32)CISP_CMD_CH_AWB_UPDATE_SUSPEND);

	/* Clearing 3A lock resumes both AE and AWB. */
	ctx.calls = 0;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->lock_3a, 0), 0);
	KUNIT_ASSERT_EQ(test, ctx.calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[0],
			(u32)CISP_CMD_CH_AE_UPDATE_RESUME);
	KUNIT_EXPECT_EQ(test, ctx.opcodes[1],
			(u32)CISP_CMD_CH_AWB_UPDATE_RESUME);

	/* Fatal IPC error during volatile CCT readback marks vb2 error. */
	ctx.calls = 0;
	ctx.fail_err = -ETIME;
	ctx.set_ipc_error = -ETIME;
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 3310);
	KUNIT_EXPECT_TRUE(test, isp->vbq.error);

	isp_vb2_stop_streaming(&isp->vbq);

	/* Non-live SoCs and P010 grab WB and 3A lock and skip live CCT IPC. */
	memset(&ctx, 0, sizeof(ctx));
	isp->hw = &hw_static;
	isp->vbq.error = 0;
	WRITE_ONCE(isp->ipc_error, 0);
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_TRUE(test, isp->auto_wb->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test, isp->lock_3a->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_s_ctrl(isp->lock_3a, 1), -EBUSY);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 3310);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	isp_vb2_stop_streaming(&isp->vbq);

	isp->hw = &hw_live;
	isp_get_current_format(isp)->pixelformat = V4L2_PIX_FMT_P010;
	KUNIT_ASSERT_EQ(test, isp_vb2_start_streaming(&isp->vbq, 2), 0);
	KUNIT_EXPECT_TRUE(test, isp->auto_wb->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test, isp->wb_temp->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_TRUE(test, isp->lock_3a->flags & V4L2_CTRL_FLAG_GRABBED);
	KUNIT_EXPECT_EQ(test, v4l2_ctrl_g_ctrl(isp->wb_temp), 3310);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	isp_vb2_stop_streaming(&isp->vbq);
	mutex_unlock(&isp->video_lock);

	v4l2_ctrl_handler_free(&isp->ctrl_handler);
}

static struct kunit_case isp_v4l2_test_cases[] = {
	KUNIT_CASE(isp_test_revoke_during_start),
	KUNIT_CASE(isp_test_return_during_start),
	KUNIT_CASE(isp_test_buf_queue_revoked),
	KUNIT_CASE(isp_test_nv12_starvation),
	KUNIT_CASE(isp_test_stop_streaming_releases_returned_buffers),
	KUNIT_CASE(isp_test_suspend_handles_returned_buffers),
	KUNIT_CASE(isp_test_free_discard_drains_recycle),
	KUNIT_CASE(isp_test_suspend_skips_restart_on_broken_stream),
	KUNIT_CASE(isp_test_resume_restarts_after_clean_shutdown),
	KUNIT_CASE(isp_test_resume_skips_restart_if_broken_during_sleep),
	KUNIT_CASE(isp_test_buf_queue_ipc_failed_stops_streaming),
	KUNIT_CASE(isp_test_card_name),
	KUNIT_CASE(isp_test_meta_exposure),
	KUNIT_CASE(isp_test_t8103_meta_exposure),
	KUNIT_CASE(isp_test_t6031_meta_exposure),
	KUNIT_CASE(isp_test_exposure_control_gate),
	KUNIT_CASE(isp_test_live_ctrls_dispatch_and_grab),
	KUNIT_CASE(isp_test_wb_and_3a_lock_v4l2),
	KUNIT_CASE(isp_test_imx958_last_lease_requeue),
	KUNIT_CASE(isp_test_nv12_t8103_last_lease_requeue),
	KUNIT_CASE(isp_test_submit_meta_pools),
	KUNIT_CASE(isp_test_p010_report_defers_completion),
	KUNIT_CASE(isp_test_p010_mode_selection),
	KUNIT_CASE(isp_test_select_preset_large_dims),
	KUNIT_CASE(isp_test_p010_format),
	KUNIT_CASE(isp_test_p010_admission),
	KUNIT_CASE(isp_test_p010_completion_identity),

	KUNIT_CASE(isp_test_suspended_return),
	KUNIT_CASE(isp_test_error_wakeup),
	KUNIT_CASE(isp_test_queue_init),
	KUNIT_CASE(isp_test_reqbufs_limit),
	KUNIT_CASE(isp_test_create_bufs_limit),
	KUNIT_CASE(isp_test_desk_view_queue),
	KUNIT_CASE(isp_test_frame_rate_order),
	{}
};

static struct kunit_suite isp_v4l2_test_suite = {
	.name = "apple-isp-v4l2",
	.test_cases = isp_v4l2_test_cases,
};

kunit_test_suite(isp_v4l2_test_suite);
