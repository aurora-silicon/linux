/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * LAB ONLY (K114S-DISPLAY 12-01, not for merge): replay the once-per-boot fw27 A491 sequence
 * macOS 27.2.1 sends the K114s internal panel's DCP at WindowServer start (objects 7a, 7b, 76,
 * 1c, 1b x324, 08, 25, 73, 74, 77, 42, 3e, 88, 89), after which its firmware logs set_lut_cdi,
 * set_v3 rr_mode 0/1/2, set_rr_mode valid and PTUC normal_mode. The inputs (0x106c bytes each,
 * in order) come from a lab file on the Mac, never from this source. Write 1 to keep the
 * captured 16 KiB address in the obj 0x1b / 0x25 descriptors, 2 to use a buffer of ours,
 * 3 to zero it. Flags: 0x10 keep the captured first qword (macOS's client cookie), 0x20 send
 * A352(0x7c) first, as macOS does right before the sequence; 0x40 macOS's other post-start
 * calls first; 0x80 the out-of-band context (Linux's A442/A492 go there, as macOS). Without 0x10
 * the first qword is 0, as in Linux's A442/A492. 0x100: each A491 as its own transaction with the
 * 4-byte output prefilled (0), in case the firmware reads it as input.
 */
#include <linux/firmware.h>

#define LAB_LUT_IN   0x106c
#define LAB_LUT_FW   "apple/lab-k114s-lut.bin"

struct dcp_lab_lut {
	struct kref refs;
	struct completion done;
	const struct firmware *fw;
	unsigned int n, idx, bad;
	int mode, flags;
	u64 addr;
};

static void dcp_lab_lut_free(struct kref *ref)
{
	struct dcp_lab_lut *l = container_of(ref, struct dcp_lab_lut, refs);

	release_firmware(l->fw);
	kfree(l);
}


/* flag 0x100: each A491 as its own IOMFB transaction whose output is prefilled (inout test) */
struct dcp_lab_txn {
	struct iomfb_transaction t;
	struct dcp_lab_lut *l;
	bool oob;
	u8 in[LAB_LUT_IN];
};

static void dcp_lab_lut_next(struct apple_dcp *dcp, void *out, void *cookie);

static void dcp_lab_txn_start(struct apple_dcp *dcp, struct iomfb_transaction *t)
{
	static const struct dcp_method_entry a491 = {
		.name = "lab_a491", .tag = { 'A', '4', '9', '1' },
	};
	static const u8 zero4[4];
	struct dcp_lab_txn *x = container_of(t, struct dcp_lab_txn, t);

	dcp->push_out_prefill = zero4;
	dcp_push(dcp, x->oob, &a491, LAB_LUT_IN, 4, x->in, dcp_lab_lut_next, x->l);
	dcp->push_out_prefill = NULL;
}

static void dcp_lab_txn_release(struct iomfb_transaction *t)
{
	kfree(container_of(t, struct dcp_lab_txn, t));
}

static void dcp_lab_lut_next(struct apple_dcp *dcp, void *out, void *cookie)
{
	static const struct dcp_method_entry a491 = {
		.name = "lab_a491", .tag = { 'A', '4', '9', '1' },
	};
	struct dcp_lab_lut *l = cookie;
	u8 *in;
	u32 obj;

	if (out && l->idx) {
		u32 st = get_unaligned_le32(out);

		if (st && l->bad++ < 16)
			dev_info(dcp->dev, "lab lut: call %u status 0x%x\n", l->idx - 1, st);
	}
	if (l->idx >= l->n || READ_ONCE(dcp->crashed)) {
		dev_info(dcp->dev, "lab lut: replay done, %u of %u calls, %u nonzero\n",
			 l->idx, l->n, l->bad);
		complete(&l->done);
		kref_put(&l->refs, dcp_lab_lut_free);
		return;
	}
	in = kmemdup(l->fw->data + (size_t)l->idx * LAB_LUT_IN, LAB_LUT_IN, GFP_KERNEL);
	if (!in) {
		l->idx = l->n;
		dcp_lab_lut_next(dcp, NULL, l);
		return;
	}
	if (!(l->flags & 0x10))
		put_unaligned_le64(0, in);	/* as Linux's A442/A492 */
	obj = get_unaligned_le32(in + 8);
	if (l->mode != 1 && obj == 0x1b)
		put_unaligned_le64(l->addr, in + 0x6c);
	if (l->mode != 1 && obj == 0x25)
		put_unaligned_le64(l->addr, in + 0x244);
	l->idx++;
	if ((l->flags & 0x100) && READ_ONCE(dcp->iomfb.owner) == current) {
		/* on the serialized receiver (iomfb.lock held): direct push, output prefilled */
		static const u8 zero4[4];

		dcp->push_out_prefill = zero4;
		dcp_push(dcp, !!(l->flags & 0x80), &a491, LAB_LUT_IN, 4, in, dcp_lab_lut_next, l);
		dcp->push_out_prefill = NULL;
	} else if (l->flags & 0x100) {
		/* from outside (sysfs): our own transaction, never iomfb_queue() under iomfb.lock */
		struct dcp_lab_txn *x = kzalloc(sizeof(*x), GFP_KERNEL);

		if (!x || (memcpy(x->in, in, LAB_LUT_IN), x->l = l, x->oob = !!(l->flags & 0x80),
			   x->t.start = dcp_lab_txn_start, x->t.release = dcp_lab_txn_release,
			   iomfb_queue(dcp, &x->t))) {
			kfree(x);
			l->idx = l->n;
			kfree(in);
			dcp_lab_lut_next(dcp, NULL, l);
			return;
		}
	} else {
		dcp_push(dcp, !!(l->flags & 0x80), &a491, LAB_LUT_IN, 4, in, dcp_lab_lut_next, l);
	}
	kfree(in);
}

static ssize_t lab_lut_replay_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct apple_dcp *dcp = dev_get_drvdata(dev);
	static void *lab_buf;
	static dma_addr_t lab_dva;
	struct dcp_lab_lut *l;
	int mode, ret;

	int flags;

	if (kstrtoint(buf, 0, &mode))
		return -EINVAL;
	flags = mode & 0x1f0;
	mode &= 0xf;
	if (mode < 1 || mode > 3)
		return -EINVAL;
	if (!dcp || dcp->crashed || !dcp->active || dcp->fw_compat != DCP_FIRMWARE_V_27_0 ||
	    !dcp_has_panel(dcp))
		return -EOPNOTSUPP;
	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;
	kref_init(&l->refs);
	init_completion(&l->done);
	ret = request_firmware(&l->fw, LAB_LUT_FW, dev);
	if (ret || !l->fw->size || l->fw->size % LAB_LUT_IN) {
		dev_err(dev, "lab lut: %s: %d (size %zu)\n", LAB_LUT_FW, ret,
			ret ? 0 : l->fw->size);
		kref_put(&l->refs, dcp_lab_lut_free);
		return ret ?: -EINVAL;
	}
	l->n = l->fw->size / LAB_LUT_IN;
	l->mode = mode;
	l->flags = flags;
	if (mode == 2) {
		if (!lab_buf)
			lab_buf = dma_alloc_coherent(dcp->dev, SZ_16K, &lab_dva, GFP_KERNEL);
		if (!lab_buf) {
			kref_put(&l->refs, dcp_lab_lut_free);
			return -ENOMEM;
		}
		l->addr = lab_dva;
	}
	dev_info(dev, "lab lut: replaying %u A491 calls, mode %d flags 0x%x addr 0x%llx\n", l->n,
		 mode, flags, l->addr);
	kref_get(&l->refs);
	if (flags & 0x40) {
		/* macOS's post-start calls Linux never sends (captured inputs), one at a time */
		static const struct { char tag[4]; u32 in, out; u8 data[8]; } pre[] = {
			{ { 'A', '0', '3', '4' }, 0, 4, {} },
			{ { 'A', '5', '1', '5' }, 8, 0, { 0x00, 0x08, 0, 0, 0x20, 0, 0, 0 } },
			{ { 'A', '4', '0', '0' }, 0, 4, {} },
			{ { 'A', '3', '7', '9' }, 0, 4, {} },
			{ { 'A', '3', '7', '8' }, 0x2c, 0x28, {} },
		};
		for (int i = 0; i < ARRAY_SIZE(pre); i++) {
			struct dcp_method_entry m = { .name = "lab_pre" };
			struct dcp_lab_lut *w = kzalloc(sizeof(*w), GFP_KERNEL);
			u8 in[0x2c] = {};

			if (!w)
				break;
			memcpy(m.tag, pre[i].tag, 4);
			memcpy(in, pre[i].data, sizeof(pre[i].data));
			kref_init(&w->refs);
			init_completion(&w->done);
			kref_get(&w->refs);
			dcp_push(dcp, false, &m, pre[i].in, pre[i].out, in, dcp_lab_lut_next, w);
			ret = wait_for_completion_timeout(&w->done, msecs_to_jiffies(2000));
			kref_put(&w->refs, dcp_lab_lut_free);
			dev_info(dev, "lab lut: pre %c%c%c%c %s\n", pre[i].tag[0], pre[i].tag[1],
				 pre[i].tag[2], pre[i].tag[3], ret ? "returned" : "timed out");
			if (!ret || READ_ONCE(dcp->crashed))
				break;
		}
	}
	if (flags & 0x20) {
		static const struct dcp_method_entry a352 = {
			.name = "lab_a352", .tag = { 'A', '3', '5', '2' },
		};
		struct dcp_lab_lut *w = kzalloc(sizeof(*w), GFP_KERNEL);
		__le64 v = cpu_to_le64(0x7c);

		if (!w) {
			kref_put(&l->refs, dcp_lab_lut_free);
			kref_put(&l->refs, dcp_lab_lut_free);
			return -ENOMEM;
		}
		/* w: a bare completion for A352 (n = 0 completes on its reply) */
		kref_init(&w->refs);
		init_completion(&w->done);
		kref_get(&w->refs);
		dcp_push(dcp, !!(flags & 0x80), &a352, sizeof(v), 4, &v, dcp_lab_lut_next, w);
		ret = wait_for_completion_timeout(&w->done, msecs_to_jiffies(2000));
		kref_put(&w->refs, dcp_lab_lut_free);
		dev_info(dev, "lab lut: A352(0x7c) %s, waiting 300 ms\n", ret ? "returned" : "timed out");
		msleep(300);
	}
	dcp_lab_lut_next(dcp, NULL, l);
	ret = wait_for_completion_timeout(&l->done, msecs_to_jiffies(30000));
	kref_put(&l->refs, dcp_lab_lut_free);
	return ret ? count : -ETIMEDOUT;
}
static DEVICE_ATTR_WO(lab_lut_replay);
