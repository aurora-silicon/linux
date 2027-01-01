/* SPDX-License-Identifier: GPL-2.0-only */
/* Real QBUF wrapper and encode_one, without DMA or firmware. */
struct file { struct ave_ctx *ctx; bool reject; };
struct v4l2_buffer { unsigned int type, index; };
struct v4l2_m2m_buffer { struct vb2_v4l2_buffer vb; };
static struct vb2_buffer *test_src[3];
static bool process_key;

#define VB2_BUF_STATE_DEQUEUED 0
#define ave_file_to_ctx(file) ((file)->ctx)

static struct vb2_buffer *vb2_get_buffer(struct vb2_queue *q, unsigned int index)
{
	return index < ARRAY_SIZE(test_src) ? test_src[index] : NULL;
}

static int v4l2_m2m_ioctl_qbuf(struct file *file, void *priv, struct v4l2_buffer *b)
{
	if (!V4L2_TYPE_IS_OUTPUT(b->type))
		return 0;
	if (file->reject || b->index >= ARRAY_SIZE(test_src) || test_src[b->index]->state)
		return -EINVAL;
	test_src[b->index]->state = 1;
	return 0;
}

#define xchg(p, v) __atomic_exchange_n(p, v, __ATOMIC_SEQ_CST)
#define ave_sess_free_slot(...) 0
#define ave_deliver(...) ((void)0)
#define ave_perf_frame(...) ((void)0)
#define ave_ipc_pump(...) 0
#define ave_cmd_process test_process_key

static int ave_sess_input(struct ave_ctx *ctx, int slot, struct vb2_v4l2_buffer *src,
			  dma_addr_t *y, dma_addr_t *uv)
{
	*y = *uv = 0;
	return 0;
}

static int test_process_key(struct ave_ctx *ctx, int slot, struct vb2_v4l2_buffer *src,
			    dma_addr_t y, dma_addr_t uv, u32 rate, bool key, bool last)
{
	process_key = key;
	return 0;
}
