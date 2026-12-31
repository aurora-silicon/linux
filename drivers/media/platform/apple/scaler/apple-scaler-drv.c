// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple silicon scaler and colour-space converter (MSR), V4L2 mem2mem.
 *
 * Every Apple silicon SoC has one or more MSR engines: memory-to-memory
 * scalers with a programmable colour-space converter, chroma resampling,
 * flip/rotate and alpha fill. Hardware-version 10 (M1) through 22 (A18 Pro)
 * are programmed directly through MMIO and report completion with an
 * interrupt. Hardware-version 23 (M5) fronts the engine with firmware: the
 * driver builds each job's register image and queues it to the firmware.
 *
 * The OUTPUT queue takes the source image, the CAPTURE queue the result.
 * Every engine converts (Y'CbCr <-> R'G'B' with the colorimetry of the
 * Y'CbCr side, chroma resampling, alpha fill), scales up to 4x either way
 * per axis with generated polyphase filters, reads a crop of the source
 * (OUTPUT crop selection), writes into a rectangle of the destination
 * (CAPTURE compose selection), and rotates in quarter turns and mirrors
 * (V4L2_CID_ROTATE, _HFLIP, _VFLIP: the mirrors apply to the rotated
 * picture).
 */
#include <kunit/static_stub.h>
#include <kunit/visibility.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <linux/firmware.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/dart.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <media/media-device.h>
#include <media/v4l2-common.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>

#include "../apple-video-nr.h"
#include "apple-scaler-hw.h"
#include "apple-scaler-msr23.h"
#include "apple-scaler-regs.h"

#define ASC_NAME		"apple-scaler"
#define ASC_MIN_REG_SIZE	0x28000
#define ASC_STRIDE_ALIGN	128
#define ASC_JOB_TIMEOUT_MS	500
#define ASC_IDLE_TIMEOUT_US	10000
#define MSR23_WIN_SPAN		SZ_2G		/* block words hold offset >> 7 in 24 bits */
#define ASC_PD_ASE		1		/* fw_fronted: index in power-domains */
/*
 * How long the ASE core domain stays off before it is turned on again. Turned
 * on too soon it does not come up: PMGR reads target 0xf, actual state 0 until
 * the request times out. Measured on T6050 (J714c): 5 of 30 power-ons failed
 * 0 to 0.05 ms after the engine went off, none of 120 after 0.2 ms or more.
 */
#define ASC_ASE_MIN_OFF_US	500

/**
 * struct apple_scaler_variant - per-SoC engine description
 * @hw_version: MSR hardware-version of this SoC (from the hardware description)
 * @num_reg: number of register apertures the binding describes
 * @msr10: the engine uses the MSR10 32-bit DMA address register layout
 * @msr20: the engine has the MSR20-generation control block
 * @fw_fronted: hardware-version 23 and later: jobs go through firmware queues
 *	(see asc_v23_probe())
 * @postoffice_mbox: fw_fronted: firmware mailbox is a PostOffice block at
 *	reg[5] + MSR26_MBOX (MSR26 / T8152) rather than the MSR23 A2I/I2A block
 * @fw_name: fw_fronted: the core's image, uploaded only when the SRAM holds none
 * @powerup: fw_fronted: the register writes that prepare the engine before its
 *	core starts
 * @num_powerup: the number of @powerup writes
 */
struct apple_scaler_variant {
	u32 hw_version;
	unsigned int num_reg;
	bool msr10;
	bool msr20;
	bool fw_fronted;
	bool postoffice_mbox;
	bool stay_on;		/* keep the engine powered once it has run a job */
	const char *fw_name;
	const struct msr23_wr *powerup;
	unsigned int num_powerup;
};

struct msr23;
struct msr23_wr;

struct apple_scaler {
	struct device *dev;
	struct msr23 *msr;	/* MSR23 (fw_fronted): firmware core and job queues */
	void __iomem *regs;
	resource_size_t regs_size;
	const struct apple_scaler_variant *variant;
	struct dev_pm_domain_list *pd_list;
	struct device *perf_dev;
	struct reset_control *rst;
	struct device *dart;
	struct mutex lock;	/* serialises ioctls and queue state */
	struct v4l2_device v4l2_dev;
	struct media_device mdev;	/* MSR23: requests carry the film grain */
	bool mc_registered;
	struct video_device vdev;
	struct v4l2_m2m_dev *m2m_dev;
	int irq;
	u32 id;

	spinlock_t hw_lock;	/* protects the fields below */
	struct apple_scaler_ctx *active;
	bool need_init;
	u32 transform_id;
	struct delayed_work watchdog;
	struct asc_reg writes[ASC_JOB_MAX_WRITES];
};

struct apple_scaler_ctx {
	struct v4l2_fh fh;
	struct apple_scaler *asc;
	struct v4l2_pix_format_mplane src;	/* OUTPUT queue */
	struct v4l2_pix_format_mplane dst;	/* CAPTURE queue */
	/*
	 * The CAPTURE colorimetry asked for (an RGB -> YUV target or explicit
	 * V4L2_PIX_FMT_FLAG_SET_CSC override on direct-MMIO), whichever queue
	 * is set first.
	 */
	bool dst_csc_req;
	u32 dst_ycbcr_req, dst_quant_req;
	u32 dst_width_req, dst_height_req;
	u32 sequence;

	/* Selection geometry: the source region read, the destination region written. */
	spinlock_t sel_lock;
	struct v4l2_rect crop, compose;
	struct v4l2_ctrl_handler hdl;
	struct v4l2_ctrl *rotate_ctrl;
	/* fixed while either queue streams: device_run and msr23_work() read without asc->lock */
	struct v4l2_ctrl *job_ctrl[3];
	u16 rotate;
	bool hflip, vflip;
	bool film_grain_set;
	struct v4l2_ctrl_av1_film_grain film_grain;
	struct msr23_fg_cache *fg_cache;
};

static struct apple_scaler_ctx *asc_file_to_ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct apple_scaler_ctx, fh);
}

static u32 asc_read(struct apple_scaler *asc, u32 reg)
{
	return readl_relaxed(asc->regs + reg);
}

static void asc_write(struct apple_scaler *asc, u32 reg, u32 val)
{
	writel_relaxed(val, asc->regs + reg);
}

/* ---- hardware --------------------------------------------------------- */

/*
 * After power-up or a failed job: wait for idle, pulse the engine reset
 * (no register may be read while it is held), clear stale status and
 * enable completion and errors. A completion or error source the reset
 * left set would hold the interrupt line, so that is a failure too.
 */
static int asc_hw_init(struct apple_scaler *asc)
{
	u32 v;
	int ret;

	ret = readl_relaxed_poll_timeout(asc->regs + ASC_IS_RUNNING, v, !(v & BIT(0)),
					 10, ASC_IDLE_TIMEOUT_US);
	if (ret)
		return ret;
	asc_write(asc, ASC_RESET, ASC_RESET_ENGINE);
	asc_write(asc, ASC_RESET, 0);
	ret = readl_relaxed_poll_timeout(asc->regs + ASC_IS_RUNNING, v, !(v & BIT(0)),
					 10, ASC_IDLE_TIMEOUT_US);
	if (ret)
		return ret;
	asc_write(asc, ASC_IRQ_STATUS, asc_read(asc, ASC_IRQ_STATUS));
	if (asc_read(asc, ASC_IRQ_STATUS) & (ASC_IRQ_DONE | ASC_IRQ_ERRORS))
		return -EIO;
	asc_write(asc, ASC_IRQ_ENABLE, ASC_IRQ_DONE | ASC_IRQ_ERRORS);
	asc->need_init = false;
	return 0;
}

/*
 * Reset the engine; if it does not go idle, fall back to the PMGR reset of
 * its power domain and try once more. The scaler's DART shares that PMGR
 * domain, so save its translation state before pulsing the reset and restore
 * it afterwards; otherwise the reset wipes the live TTBRs behind apple-dart's
 * back and the next autosuspend saves zeros until reboot.
 */
VISIBLE_IF_KUNIT int asc_reset_engine(struct apple_scaler *asc)
{
	int ret;
	int rst_ret, dart_ret;

	KUNIT_STATIC_STUB_REDIRECT(asc_reset_engine, asc);
	ret = asc_hw_init(asc);

	if (!ret || !asc->rst || !asc->dart)
		return ret;

	dart_ret = apple_dart_state_save(asc->dart);
	if (dart_ret) {
		dev_err_ratelimited(asc->dev,
				    "failed to save DART state before PMGR reset: %d\n",
				    dart_ret);
		return dart_ret;
	}

	rst_ret = reset_control_reset(asc->rst);
	dart_ret = apple_dart_state_restore(asc->dart);
	if (dart_ret) {
		dev_err_ratelimited(asc->dev,
				    "failed to restore DART state after PMGR reset: %d\n",
				    dart_ret);
		return dart_ret;
	}
	if (rst_ret)
		return rst_ret;

	return asc_hw_init(asc);
}
EXPORT_SYMBOL_IF_KUNIT(asc_reset_engine);

VISIBLE_IF_KUNIT void asc_complete(struct apple_scaler *asc, struct apple_scaler_ctx *ctx, int err,
				   bool powered_off)
{
	struct v4l2_m2m_ctx *m2m;
	enum vb2_buffer_state state;
	struct vb2_v4l2_buffer *src, *dst;
	unsigned int i;

	KUNIT_STATIC_STUB_REDIRECT(asc_complete, asc, ctx, err, powered_off);
	m2m = ctx->fh.m2m_ctx;
	state = err ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE;

	src = v4l2_m2m_src_buf_remove(m2m);
	dst = v4l2_m2m_dst_buf_remove(m2m);
	if (src && dst) {
		for (i = 0; i < dst->vb2_buf.num_planes; i++)
			vb2_set_plane_payload(&dst->vb2_buf, i,
					      err ? 0 : ctx->dst.plane_fmt[i].sizeimage);
		v4l2_m2m_buf_copy_metadata(src, dst);
		dst->sequence = ctx->sequence++;
		/* Completing OUTPUT can wake a request waiter which immediately
		 * dequeues CAPTURE on a nonblocking fd. Publish CAPTURE first.
		 */
		v4l2_m2m_buf_done(dst, state);
		v4l2_m2m_buf_done(src, state);
	}
	if (!powered_off)
		pm_runtime_put_autosuspend(asc->dev);
	v4l2_m2m_job_finish(asc->m2m_dev, m2m);
}
EXPORT_SYMBOL_IF_KUNIT(asc_complete);

VISIBLE_IF_KUNIT void asc_disable_irq(struct apple_scaler *asc)
{
	KUNIT_STATIC_STUB_REDIRECT(asc_disable_irq, asc);
	disable_irq(asc->irq);
}
EXPORT_SYMBOL_IF_KUNIT(asc_disable_irq);

VISIBLE_IF_KUNIT void asc_enable_irq(struct apple_scaler *asc)
{
	KUNIT_STATIC_STUB_REDIRECT(asc_enable_irq, asc);
	enable_irq(asc->irq);
}
EXPORT_SYMBOL_IF_KUNIT(asc_enable_irq);

static void asc_finish(struct apple_scaler *asc, struct apple_scaler_ctx *ctx, int err)
{
	asc_complete(asc, ctx, err, false);
}

/*
 * A failed or timed-out job can leave the engine running on the job's
 * buffers, and its error leaves the interrupt line asserted until the
 * engine is reset. Mask the interrupt and reset the engine so it is idle
 * with no status left; if no reset stops it, power it off. Called with the
 * interrupt line disabled. Returns true if the engine was powered off.
 */
static bool asc_abort(struct apple_scaler *asc)
{
	asc_write(asc, ASC_IRQ_ENABLE, 0);
	if (asc_reset_engine(asc)) {
		dev_err(asc->dev, "engine does not stop after a failed job, powering it off\n");
		asc->need_init = true;
		pm_runtime_put_sync_suspend(asc->dev);
		return true;
	}
	return false;
}

/*
 * Threaded, so the line stays masked until an error has been handled:
 * a failed job's error keeps the line asserted until the engine is reset.
 */
static irqreturn_t asc_irq(int irq, void *data)
{
	struct apple_scaler *asc = data;
	struct apple_scaler_ctx *ctx;
	unsigned long flags;
	u32 status;
	int err = 0;

	if (pm_runtime_get_if_active(asc->dev) <= 0)
		return IRQ_NONE;

	spin_lock_irqsave(&asc->hw_lock, flags);
	status = asc_read(asc, ASC_IRQ_STATUS);
	if (!status) {
		spin_unlock_irqrestore(&asc->hw_lock, flags);
		pm_runtime_put_noidle(asc->dev);
		return IRQ_NONE;
	}
	asc_write(asc, ASC_IRQ_STATUS, status);
	ctx = asc->active;
	if (!ctx || !(status & (ASC_IRQ_DONE | ASC_IRQ_ERRORS))) {
		spin_unlock_irqrestore(&asc->hw_lock, flags);
		dev_warn_ratelimited(asc->dev, "unexpected interrupt, status %#x\n", status);
		pm_runtime_put_noidle(asc->dev);
		return IRQ_HANDLED;
	}
	asc->active = NULL;
	if (status & ASC_IRQ_ERRORS) {
		dev_err_ratelimited(asc->dev, "job failed: status %#x debug %#x\n",
				    status, asc_read(asc, ASC_DEBUG_STATUS));
		err = -EIO;
	}
	spin_unlock_irqrestore(&asc->hw_lock, flags);
	pm_runtime_put_noidle(asc->dev);

	/*
	 * Deadlock-free with asc_watchdog()'s disable_irq(): we only reach
	 * here after claiming asc->active under hw_lock and before
	 * v4l2_m2m_job_finish() can start the next job, so any concurrent
	 * asc_watchdog() sees asc->active == NULL and returns without
	 * calling disable_irq().
	 */
	cancel_delayed_work_sync(&asc->watchdog);
	if (err)
		asc_complete(asc, ctx, err, asc_abort(asc));
	else
		asc_finish(asc, ctx, 0);
	return IRQ_HANDLED;
}

static void asc_watchdog(struct work_struct *work)
{
	struct apple_scaler *asc = container_of(work, struct apple_scaler, watchdog.work);
	struct apple_scaler_ctx *ctx;
	unsigned long flags;
	bool powered_off;

	spin_lock_irqsave(&asc->hw_lock, flags);
	ctx = asc->active;
	asc->active = NULL;
	if (ctx)
		asc_write(asc, ASC_IRQ_ENABLE, 0);
	spin_unlock_irqrestore(&asc->hw_lock, flags);
	if (!ctx)
		return;
	dev_err(asc->dev, "job timed out (running %#x)\n", asc_read(asc, ASC_IS_RUNNING));
	/* Let an interrupt handler already running finish before the reset. */
	asc_disable_irq(asc);
	powered_off = asc_abort(asc);
	asc_enable_irq(asc);
	asc_complete(asc, ctx, -ETIMEDOUT, powered_off);
}

VISIBLE_IF_KUNIT void asc_submit_regs(struct apple_scaler *asc, int n)
{
	KUNIT_STATIC_STUB_REDIRECT(asc_submit_regs, asc, n);
	/* Buffers must be visible to the engine before START, the last write. */
	dma_wmb();
	for (int i = 0; i < n; i++)
		writel(asc->writes[i].val, asc->regs + asc->writes[i].off);
}
EXPORT_SYMBOL_IF_KUNIT(asc_submit_regs);

static int asc_image(struct asc_image *img, const struct v4l2_pix_format_mplane *pix,
		     struct vb2_buffer *vb, const struct v4l2_rect *rect, bool is_dst)
{
	unsigned int i;

	img->fmt = asc_find_format(pix->pixelformat);
	if (!img->fmt)
		return -EINVAL;
	if (rect->left < 0 || rect->top < 0 || !rect->width || !rect->height ||
	    (u64)rect->left + rect->width > pix->width ||
	    (u64)rect->top + rect->height > pix->height ||
	    rect->left % img->fmt->hsub || rect->top % img->fmt->vsub ||
	    rect->width % img->fmt->hsub || rect->height % img->fmt->vsub)
		return -EINVAL;
	if (img->fmt->lossless) {
		struct asc_lossless_geom g;
		u64 base = vb2_dma_contig_plane_dma_addr(vb, 0);

		if (rect->left || rect->top ||
		    rect->width != pix->width || rect->height != pix->height)
			return -EINVAL;
		asc_lossless_geom(pix->width, pix->height, &g);
		img->width = pix->width;
		img->height = pix->height;
		img->buf_width = 0;
		img->buf_height = 0;
		img->left = 0;
		img->top = 0;
		img->dva[0] = base;
		img->dva[1] = base + g.c;
		img->meta[0] = base + g.y_meta;
		img->meta[1] = base + g.c_meta;
		img->stride[0] = g.y_pitch;
		img->stride[1] = g.c_pitch;
		return 0;
	}
	if (img->fmt->interchange) {
		struct asc_interchange_geom g;
		u64 base = vb2_dma_contig_plane_dma_addr(vb, 0);

		if (is_dst && (rect->left || rect->top ||
			       rect->width != pix->width || rect->height != pix->height))
			return -EINVAL;
		asc_interchange_geom(pix->width, pix->height, img->fmt->wide, &g);
		img->width = rect->width;
		img->height = rect->height;
		if (!is_dst) {
			img->buf_width = pix->width;
			img->buf_height = pix->height;
			img->left = rect->left;
			img->top = rect->top;
		} else {
			img->buf_width = 0;
			img->buf_height = 0;
			img->left = 0;
			img->top = 0;
		}
		img->dva[0] = base;
		img->dva[1] = base + g.c;
		img->meta[0] = base + g.y_meta;
		img->meta[1] = base + g.c_meta;
		img->stride[0] = g.y_pitch;
		img->stride[1] = g.c_pitch;
		return 0;
	}
	img->width = rect->width;
	img->height = rect->height;
	if (!is_dst) {
		img->buf_width = pix->width;
		img->buf_height = pix->height;
		img->left = rect->left;
		img->top = rect->top;
	} else {
		img->buf_width = 0;
		img->buf_height = 0;
		img->left = 0;
		img->top = 0;
	}
	for (i = 0; i < img->fmt->planes; i++) {
		if (pix->num_planes > 1) {
			img->dva[i] = vb2_dma_contig_plane_dma_addr(vb, i);
			img->stride[i] = pix->plane_fmt[i].bytesperline;
		} else if (i == 0) {
			img->dva[0] = vb2_dma_contig_plane_dma_addr(vb, 0);
			img->stride[0] = pix->plane_fmt[0].bytesperline;
		} else {
			/* Chroma follows luma in the same buffer; stride scales with bpp / hsub. */
			img->dva[i] = vb2_dma_contig_plane_dma_addr(vb, 0) +
				      (u64)pix->plane_fmt[0].bytesperline * pix->height;
			img->stride[i] = pix->plane_fmt[0].bytesperline * img->fmt->bpp[i] /
					 (img->fmt->hsub * img->fmt->bpp[0]);
		}
	}
	if (is_dst) {
		img->dva[0] += (u64)rect->top * img->stride[0] +
			       (u64)rect->left * img->fmt->bpp[0];
		if (img->fmt->planes > 1)
			img->dva[1] += (u64)(rect->top / img->fmt->vsub) * img->stride[1] +
				       (u64)(rect->left / img->fmt->hsub) * img->fmt->bpp[1];
	}
	return 0;
}

static void msr23_device_run(struct apple_scaler *asc, struct apple_scaler_ctx *ctx);

static void asc_device_run(void *priv)
{
	struct apple_scaler_ctx *ctx = priv;
	struct apple_scaler *asc = ctx->asc;
	struct vb2_v4l2_buffer *src, *dst;
	struct v4l2_rect crop, compose;
	struct asc_job job = {};
	struct asc_csc csc;
	unsigned long flags;
	int n, ret;

	if (asc->variant->fw_fronted) {
		msr23_device_run(asc, ctx);
		return;
	}
	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	ret = pm_runtime_resume_and_get(asc->dev);
	if (ret < 0) {
		pm_runtime_get_noresume(asc->dev);
		asc_finish(asc, ctx, ret);
		return;
	}

	/* Engine reset and interrupt setup, once per power-up and after any failure. */
	if (asc->need_init) {
		ret = asc_reset_engine(asc);
		if (ret) {
			dev_err_ratelimited(asc->dev, "engine does not go idle: %d\n", ret);
			asc_finish(asc, ctx, -EIO);
			return;
		}
	}

	spin_lock(&ctx->sel_lock);
	crop = ctx->crop;
	compose = ctx->compose;
	spin_unlock(&ctx->sel_lock);

	ret = asc_image(&job.src, &ctx->src, &src->vb2_buf, &crop, false);
	if (!ret)
		ret = asc_image(&job.dst, &ctx->dst, &dst->vb2_buf, &compose, true);
	if (ret) {
		asc_finish(asc, ctx, ret);
		return;
	}
	{
		struct asc_csc_desc sdesc = {
			.yuv = job.src.fmt->yuv,
			.enc = ctx->src.ycbcr_enc,
			.quant = ctx->src.quantization,
		};
		struct asc_csc_desc ddesc = {
			.yuv = job.dst.fmt->yuv,
			.enc = ctx->dst.ycbcr_enc,
			.quant = ctx->dst.quantization,
		};

		if (asc_csc_needed(&sdesc, &ddesc)) {
			ret = asc_csc_compute_pair(&sdesc, &ddesc, &csc);
			if (ret) {
				asc_finish(asc, ctx, ret);
				return;
			}
			job.csc = &csc;
		}
	}

	spin_lock_irqsave(&asc->hw_lock, flags);
	/* Job tags as the engine is driven on macOS: a counter above bit 3, bit 2 set. */
	job.transform_id = (++asc->transform_id << 3) | BIT(2);
	job.rotate = ctx->rotate;
	job.hflip = ctx->hflip;
	job.vflip = ctx->vflip;
	job.msr10 = asc->variant->msr10;
	job.msr20 = asc->variant->msr20;
	n = asc_job_build(&job, asc->writes, ARRAY_SIZE(asc->writes));
	if (n < 0) {
		spin_unlock_irqrestore(&asc->hw_lock, flags);
		asc_finish(asc, ctx, n);
		return;
	}
	/* The job list must fit this engine's register aperture. */
	for (int i = 0; i < n; i++) {
		if (asc->writes[i].off + sizeof(u32) > asc->regs_size) {
			spin_unlock_irqrestore(&asc->hw_lock, flags);
			dev_err_ratelimited(asc->dev, "job register %#x is outside the aperture\n",
					    asc->writes[i].off);
			asc_finish(asc, ctx, -EINVAL);
			return;
		}
	}
	asc->active = ctx;
	/*
	 * Arm the watchdog before START under hw_lock so a fast completion
	 * cannot cancel before arming and leave an orphaned timer behind.
	 */
	mod_delayed_work(system_percpu_wq, &asc->watchdog,
			 msecs_to_jiffies(ASC_JOB_TIMEOUT_MS));
	asc_submit_regs(asc, n);
	spin_unlock_irqrestore(&asc->hw_lock, flags);
}

static const struct v4l2_m2m_ops asc_m2m_ops = {
	.device_run = asc_device_run,
};

/* ---- formats ---------------------------------------------------------- */

/*
 * Fill in a format the engine can take. Scale range, rotation, selection and
 * lossless 1:1 bounds are enforced when streaming starts so format, control
 * and selection ioctls may be issued in any order. The Y'CbCr side of a
 * conversion carries the colorimetry; the R'G'B' side is full range with the
 * same primaries and transfer function, since the engine converts only the
 * encoding.
 */
/*
 * MSR23 builds its jobs (apple-scaler-msr23.c) for B,G,R,A, NV12, NV16, NV24,
 * P010, GREY, Apple lossless 4:2:0 (AL8V) and Apple Interchange 4:2:0
 * (AX12, AX03). The older engines never offer the MSR23-only formats.
 */
static bool asc_fmt_ok(const struct apple_scaler *asc, const struct asc_format *f)
{
	if (!f)
		return false;
	if (asc->variant->fw_fronted) {
		switch (f->fourcc) {
		case V4L2_PIX_FMT_ABGR32:
		case V4L2_PIX_FMT_NV12:
		case V4L2_PIX_FMT_NV12M:
		case V4L2_PIX_FMT_NV16:
		case V4L2_PIX_FMT_NV24:
		case V4L2_PIX_FMT_P010:
		case V4L2_PIX_FMT_GREY:
		case V4L2_PIX_FMT_APPLE_L8V0:
		case V4L2_PIX_FMT_APPLE_AX12:
		case V4L2_PIX_FMT_APPLE_AX03:
			return true;
		}
		return false;
	}
	return !f->msr23_only;
}

static void asc_preserve_linear_stride(struct v4l2_pix_format_mplane *pix,
				       const struct v4l2_pix_format_mplane *in,
				       const struct asc_format *f, u32 w, u32 h,
				       u32 max_bpl, u32 max_size)
{
	u32 bpl, min_bpl, align, y_sz, c_bpl, c_sz, total_sz;
	u64 running_sz = 0, rem_default = 0;

	if (in->pixelformat != f->fourcc)
		return;
	if (in->num_planes && in->num_planes != pix->num_planes)
		return;

	if (pix->num_planes == 1) {
		bpl = in->plane_fmt[0].bytesperline;
		min_bpl = w * f->bpp[0];
		align = f->bpp[0] * f->hsub;
		if (bpl < min_bpl || bpl > max_bpl || !IS_ALIGNED(bpl, align) ||
		    check_mul_overflow(bpl, h, &y_sz))
			return;
		if (f->planes == 1) {
			if (y_sz > max_size)
				return;
			pix->plane_fmt[0].bytesperline = bpl;
			pix->plane_fmt[0].sizeimage = y_sz;
			return;
		}
		if (!IS_ALIGNED(y_sz, f->bpp[1]) ||
		    check_mul_overflow(bpl, (u32)f->bpp[1], &c_bpl))
			return;
		c_bpl /= f->hsub * f->bpp[0];
		if (c_bpl > max_bpl ||
		    check_mul_overflow(c_bpl, h / f->vsub, &c_sz) ||
		    check_add_overflow(y_sz, c_sz, &total_sz) ||
		    total_sz > max_size)
			return;
		pix->plane_fmt[0].bytesperline = bpl;
		pix->plane_fmt[0].sizeimage = total_sz;
		return;
	}

	for (unsigned int i = 0; i < pix->num_planes; i++)
		rem_default += pix->plane_fmt[i].sizeimage;

	for (unsigned int i = 0; i < pix->num_planes; i++) {
		u32 hdiv = i ? f->hsub : 1;
		u32 vdiv = i ? f->vsub : 1;
		u32 p_sz;

		rem_default -= pix->plane_fmt[i].sizeimage;
		bpl = in->plane_fmt[i].bytesperline;
		min_bpl = (w / hdiv) * f->bpp[i];
		align = i ? f->bpp[i] : f->bpp[0] * f->hsub;
		if (bpl >= min_bpl && bpl <= max_bpl && IS_ALIGNED(bpl, align) &&
		    !check_mul_overflow(bpl, h / vdiv, &p_sz) &&
		    running_sz + p_sz + rem_default <= max_size) {
			pix->plane_fmt[i].bytesperline = bpl;
			pix->plane_fmt[i].sizeimage = p_sz;
			running_sz += p_sz;
		} else {
			running_sz += pix->plane_fmt[i].sizeimage;
		}
	}
}

static bool asc_ycbcr_enc_ok(u32 enc)
{
	switch (enc) {
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_709:
	case V4L2_YCBCR_ENC_XV601:
	case V4L2_YCBCR_ENC_XV709:
	case V4L2_YCBCR_ENC_BT2020:
		return true;
	default:
		return false;
	}
}

static bool asc_quant_ok(u32 quant)
{
	return quant == V4L2_QUANTIZATION_FULL_RANGE ||
	       quant == V4L2_QUANTIZATION_LIM_RANGE;
}

static int asc_fill(const struct apple_scaler *asc, struct v4l2_pix_format_mplane *pix,
		    const struct v4l2_pix_format_mplane *ref, u32 default_fourcc)
{
	const struct asc_format *f = asc_find_format(pix->pixelformat);
	const struct asc_format *rf = ref ? asc_find_format(ref->pixelformat) : NULL;
	bool mmio_csc = !asc->variant->fw_fronted &&
			(!ref || (pix->flags & V4L2_PIX_FMT_FLAG_SET_CSC));
	u32 w = pix->width, h = pix->height;
	struct v4l2_pix_format_mplane in = *pix;

	if (!asc_fmt_ok(asc, f)) {
		if (asc->variant->fw_fronted && default_fourcc != V4L2_PIX_FMT_ABGR32)
			f = asc_find_format(V4L2_PIX_FMT_NV12);
		else
			f = asc_find_format(default_fourcc);
	}
	if (asc->variant->fw_fronted) {
		/* the builder's range: even sizes, 64 to 4096 */
		w = ALIGN(clamp_t(u32, w, MSR23_MIN_SIZE, MSR23_MAX_WIDTH), 2);
		h = ALIGN(clamp_t(u32, h, MSR23_MIN_SIZE, MSR23_MAX_WIDTH), 2);
	} else {
		w = ALIGN(clamp_t(u32, w, ASC_MIN_SIZE, ASC_MAX_SIZE), f->hsub);
		h = ALIGN(clamp_t(u32, h, ASC_MIN_SIZE, ASC_MAX_SIZE), f->vsub);
	}

	memset(pix, 0, sizeof(*pix));
	if (f->lossless) {
		struct asc_lossless_geom g;

		asc_lossless_geom(w, h, &g);
		pix->pixelformat = f->fourcc;
		pix->width = w;
		pix->height = h;
		pix->num_planes = 1;
		pix->plane_fmt[0].bytesperline = g.y_pitch;
		pix->plane_fmt[0].sizeimage = g.bytes;
	} else if (f->interchange) {
		struct asc_interchange_geom g;

		asc_interchange_geom(w, h, f->wide, &g);
		pix->pixelformat = f->fourcc;
		pix->width = w;
		pix->height = h;
		pix->num_planes = 1;
		pix->plane_fmt[0].bytesperline = g.y_pitch;
		pix->plane_fmt[0].sizeimage = g.bytes;
	} else {
		/*
		 * Default to 16-byte aligned strides on MSR23 and 128-byte
		 * strides on direct-MMIO, while accepting caller-supplied
		 * linear strides that cover the active width (e.g. zero-copy
		 * buffers from apple-avd, apple-isp, or GPU).
		 */
		v4l2_fill_pixfmt_mp_aligned(pix, f->fourcc, w, h,
					    asc->variant->fw_fronted ? 16 : ASC_STRIDE_ALIGN);
		asc_preserve_linear_stride(pix, &in, f, w, h,
					   asc->variant->fw_fronted ? U32_MAX :
								      ASC_MAX_LINEAR_STRIDE,
					   asc->variant->fw_fronted ? MSR23_WIN_SPAN : U32_MAX);
	}
	pix->field = V4L2_FIELD_NONE;

	if (ref && ref->colorspace != V4L2_COLORSPACE_DEFAULT) {
		pix->colorspace = ref->colorspace;
		pix->xfer_func = ref->xfer_func;
	} else {
		pix->colorspace = in.colorspace ?: V4L2_COLORSPACE_REC709;
		pix->xfer_func = in.xfer_func;
	}
	if (f->yuv) {
		u32 def_enc = (rf && rf->yuv) ? ref->ycbcr_enc :
			      V4L2_MAP_YCBCR_ENC_DEFAULT(pix->colorspace);
		u32 def_quant;

		if (!asc_ycbcr_enc_ok(def_enc))
			def_enc = V4L2_YCBCR_ENC_709;
		if (asc->variant->fw_fronted) {
			pix->ycbcr_enc = (rf && rf->yuv) ? ref->ycbcr_enc : in.ycbcr_enc;
			if (pix->ycbcr_enc == V4L2_YCBCR_ENC_DEFAULT)
				pix->ycbcr_enc = def_enc;
			if (!asc_ycbcr_enc_ok(pix->ycbcr_enc))
				pix->ycbcr_enc = V4L2_YCBCR_ENC_709;
		} else if (mmio_csc && asc_ycbcr_enc_ok(in.ycbcr_enc)) {
			pix->ycbcr_enc = in.ycbcr_enc;
		} else {
			pix->ycbcr_enc = def_enc;
		}

		def_quant = (rf && rf->yuv && asc_quant_ok(ref->quantization)) ?
			    ref->quantization :
			    V4L2_MAP_QUANTIZATION_DEFAULT(false, pix->colorspace, pix->ycbcr_enc);
		if (asc->variant->fw_fronted) {
			pix->quantization = (rf && rf->yuv) ? ref->quantization : in.quantization;
			if (!asc_quant_ok(pix->quantization))
				pix->quantization = def_quant;
		} else if (mmio_csc && asc_quant_ok(in.quantization)) {
			pix->quantization = in.quantization;
		} else {
			pix->quantization = def_quant;
		}
	} else {
		u32 def_quant = (!asc->variant->fw_fronted && rf && !rf->yuv &&
				 asc_quant_ok(ref->quantization)) ?
				ref->quantization : V4L2_QUANTIZATION_FULL_RANGE;

		pix->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
		if (mmio_csc && asc_quant_ok(in.quantization))
			pix->quantization = in.quantization;
		else
			pix->quantization = def_quant;
	}
	if (pix->xfer_func == V4L2_XFER_FUNC_DEFAULT)
		pix->xfer_func = V4L2_MAP_XFER_FUNC_DEFAULT(pix->colorspace);
	return 0;
}

#if IS_ENABLED(CONFIG_KUNIT)
int asc_fill_fmt_kunit(struct v4l2_pix_format_mplane *pix,
		       const struct v4l2_pix_format_mplane *ref,
		       u32 default_fourcc, bool fw_fronted)
{
	const struct apple_scaler_variant variant = {
		.fw_fronted = fw_fronted,
	};
	struct apple_scaler *asc;
	int ret;

	asc = kzalloc_obj(*asc);
	if (!asc)
		return -ENOMEM;
	asc->variant = &variant;
	ret = asc_fill(asc, pix, ref, default_fourcc);
	kfree(asc);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(asc_fill_fmt_kunit);
#endif

static struct v4l2_rect asc_full_rect(const struct v4l2_pix_format_mplane *pix)
{
	return (struct v4l2_rect){ 0, 0, pix->width, pix->height };
}

/*
 * After a format change: a rectangle that covered the whole old picture
 * covers the whole new one; one set by the application stays while it fits
 * and stays valid for the new format (v4l2-ctl sets the CAPTURE format again
 * after the selection, when it starts streaming).
 */
static void asc_fit_rect(struct v4l2_rect *r, u32 old_w, u32 old_h,
			 const struct v4l2_pix_format_mplane *pix,
			 const struct asc_format *f, bool reset_lossless,
			 bool reset_interchange)
{
	bool whole = !r->left && !r->top && r->width == old_w && r->height == old_h;
	bool bad_align = f && (r->left % f->hsub || r->top % f->vsub ||
			       r->width % f->hsub || r->height % f->vsub);

	if (whole || bad_align ||
	    (reset_lossless && f && f->lossless) ||
	    (reset_interchange && f && f->interchange) ||
	    (u64)r->left + r->width > pix->width ||
	    (u64)r->top + r->height > pix->height)
		*r = asc_full_rect(pix);
}

static int asc_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, ASC_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Apple scaler/CSC", sizeof(cap->card));
	return 0;
}

static int asc_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	const struct apple_scaler *asc = asc_file_to_ctx(file)->asc;
	const struct asc_format *fmt;
	unsigned int i, n = 0;

	for (i = 0; (fmt = asc_format_by_index(i)); i++) {
		if (!asc_fmt_ok(asc, fmt))
			continue;
		if (n++ == f->index) {
			f->pixelformat = fmt->fourcc;
			if (!asc->variant->fw_fronted && V4L2_TYPE_IS_CAPTURE(f->type)) {
				f->flags |= V4L2_FMT_FLAG_CSC_QUANTIZATION;
				if (fmt->yuv)
					f->flags |= V4L2_FMT_FLAG_CSC_YCBCR_ENC;
			}
			return 0;
		}
	}
	return -EINVAL;
}

static int asc_enum_framesizes(struct file *file, void *priv, struct v4l2_frmsizeenum *fs)
{
	const struct apple_scaler *asc = asc_file_to_ctx(file)->asc;
	const struct asc_format *f = asc_find_format(fs->pixel_format);

	if (fs->index || !asc_fmt_ok(asc, f))
		return -EINVAL;
	fs->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	if (asc->variant->fw_fronted)
		fs->stepwise = (struct v4l2_frmsize_stepwise){
			MSR23_MIN_SIZE, MSR23_MAX_WIDTH, 2, MSR23_MIN_SIZE, MSR23_MAX_WIDTH, 2,
		};
	else
		fs->stepwise = (struct v4l2_frmsize_stepwise){
			ASC_MIN_SIZE, ASC_MAX_SIZE, f->hsub, ASC_MIN_SIZE, ASC_MAX_SIZE, f->vsub,
		};
	return 0;
}

static int asc_g_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = asc_file_to_ctx(file)->src;
	return 0;
}

static int asc_g_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix_mp = asc_file_to_ctx(file)->dst;
	return 0;
}

static int asc_try_fmt_pair(const struct apple_scaler_ctx *ctx,
			    struct v4l2_pix_format_mplane *src,
			    struct v4l2_pix_format_mplane *dst)
{
	int ret;

	ret = asc_fill(ctx->asc, src, NULL, V4L2_PIX_FMT_NV12M);
	if (ret)
		return ret;

	/*
	 * Reapply the original CAPTURE request against the new OUTPUT format.
	 * The old OUTPUT may have supplied different bounds or colorimetry.
	 */
	*dst = ctx->dst;
	dst->flags = ctx->dst_csc_req ? V4L2_PIX_FMT_FLAG_SET_CSC : 0;
	dst->ycbcr_enc = ctx->dst_ycbcr_req;
	dst->quantization = ctx->dst_quant_req;
	if (!ctx->asc->variant->fw_fronted) {
		bool quarter = asc_rotate_quarter(ctx->rotate);

		dst->width = ctx->dst_width_req ?: (quarter ? src->height : src->width);
		dst->height = ctx->dst_height_req ?: (quarter ? src->width : src->height);
		if (dst->width != ctx->dst.width || dst->height != ctx->dst.height)
			memset(dst->plane_fmt, 0, sizeof(dst->plane_fmt));
	}
	return asc_fill(ctx->asc, dst, src, V4L2_PIX_FMT_ABGR32);
}

static int asc_try_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane dst;

	return asc_try_fmt_pair(asc_file_to_ctx(file), &f->fmt.pix_mp, &dst);
}

static int asc_try_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct apple_scaler_ctx *ctx = asc_file_to_ctx(file);

	return asc_fill(ctx->asc, &f->fmt.pix_mp, &ctx->src, V4L2_PIX_FMT_ABGR32);
}

static int asc_s_fmt_out_ctx(struct apple_scaler_ctx *ctx, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane dst;
	int ret;

	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	ret = asc_try_fmt_pair(ctx, &f->fmt.pix_mp, &dst);
	if (ret)
		return ret;

	spin_lock(&ctx->sel_lock);
	asc_fit_rect(&ctx->crop, ctx->src.width, ctx->src.height, &f->fmt.pix_mp,
		     asc_find_format(f->fmt.pix_mp.pixelformat),
		     !ctx->asc->variant->fw_fronted, false);
	asc_fit_rect(&ctx->compose, ctx->dst.width, ctx->dst.height, &dst,
		     asc_find_format(dst.pixelformat), true, true);
	spin_unlock(&ctx->sel_lock);
	ctx->src = f->fmt.pix_mp;
	ctx->dst = dst;
	return 0;
}

static int asc_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	return asc_s_fmt_out_ctx(asc_file_to_ctx(file), f);
}

static int asc_s_fmt_cap_ctx(struct apple_scaler_ctx *ctx, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane req = f->fmt.pix_mp;
	int ret;

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	ret = asc_fill(ctx->asc, &f->fmt.pix_mp, &ctx->src, V4L2_PIX_FMT_ABGR32);
	if (ret)
		return ret;
	if (ctx->asc->variant->fw_fronted) {
		ctx->dst_csc_req = false;
		ctx->dst_ycbcr_req = req.ycbcr_enc;
		ctx->dst_quant_req = req.quantization;
	} else if (req.flags & V4L2_PIX_FMT_FLAG_SET_CSC) {
		ctx->dst_csc_req = true;
		ctx->dst_ycbcr_req = req.ycbcr_enc;
		ctx->dst_quant_req = req.quantization;
	} else {
		ctx->dst_csc_req = false;
		ctx->dst_ycbcr_req = V4L2_YCBCR_ENC_DEFAULT;
		ctx->dst_quant_req = V4L2_QUANTIZATION_DEFAULT;
	}
	ctx->dst_width_req = req.width;
	ctx->dst_height_req = req.height;
	spin_lock(&ctx->sel_lock);
	asc_fit_rect(&ctx->compose, ctx->dst.width, ctx->dst.height, &f->fmt.pix_mp,
		     asc_find_format(f->fmt.pix_mp.pixelformat), true, true);
	spin_unlock(&ctx->sel_lock);
	ctx->dst = f->fmt.pix_mp;
	return 0;
}

static int asc_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	return asc_s_fmt_cap_ctx(asc_file_to_ctx(file), f);
}

static int msr23_job_of_sel(struct apple_scaler_ctx *ctx, struct msr23_job *job,
			    const struct v4l2_rect *crop,
			    const struct v4l2_rect *compose,
			    bool use_fg);

/*
 * Crop on the OUTPUT queue is the part of the source read, compose on the
 * CAPTURE queue the part of the destination written. The engine leaves the
 * rest of the CAPTURE buffer as it is, so COMPOSE_PADDED is the compose
 * rectangle. Rectangles follow each engine's minimum size and format alignment
 * (even and at least 64 pixels on MSR23; hsub/vsub and at least 16 pixels on
 * MMIO). Both may be updated between jobs while streaming; candidate rectangles
 * are validated against the active formats and controls before taking effect.
 */
static int asc_g_selection_ctx(struct apple_scaler_ctx *ctx, struct v4l2_selection *s)
{
	bool out = s->type == V4L2_BUF_TYPE_VIDEO_OUTPUT;

	if (!out && s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	switch (s->target) {
	case V4L2_SEL_TGT_CROP:
		if (!out)
			return -EINVAL;
		spin_lock(&ctx->sel_lock);
		s->r = ctx->crop;
		spin_unlock(&ctx->sel_lock);
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		if (!out)
			return -EINVAL;
		s->r = asc_full_rect(&ctx->src);
		return 0;
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		if (out)
			return -EINVAL;
		spin_lock(&ctx->sel_lock);
		s->r = ctx->compose;
		spin_unlock(&ctx->sel_lock);
		return 0;
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
		if (out)
			return -EINVAL;
		s->r = asc_full_rect(&ctx->dst);
		return 0;
	}
	return -EINVAL;
}

static int asc_g_selection(struct file *file, void *priv, struct v4l2_selection *s)
{
	return asc_g_selection_ctx(asc_file_to_ctx(file), s);
}

static int asc_mmio_sel_ok(struct apple_scaler_ctx *ctx,
			   const struct v4l2_rect *crop_override,
			   const struct v4l2_rect *compose_override)
{
	const struct asc_format *s = asc_find_format(ctx->src.pixelformat);
	const struct asc_format *d = asc_find_format(ctx->dst.pixelformat);
	struct v4l2_rect crop, compose;
	u32 sw, sh;

	if (!s || !d || ctx->rotate % 90 || ctx->rotate > 270)
		return -EINVAL;
	spin_lock(&ctx->sel_lock);
	crop = crop_override ? *crop_override : ctx->crop;
	compose = compose_override ? *compose_override : ctx->compose;
	spin_unlock(&ctx->sel_lock);

	if (crop.left < 0 || crop.top < 0 || compose.left < 0 || compose.top < 0 ||
	    crop.width < ASC_MIN_SIZE || crop.height < ASC_MIN_SIZE ||
	    compose.width < ASC_MIN_SIZE || compose.height < ASC_MIN_SIZE ||
	    (u64)crop.left + crop.width > ctx->src.width ||
	    (u64)crop.top + crop.height > ctx->src.height ||
	    (u64)compose.left + compose.width > ctx->dst.width ||
	    (u64)compose.top + compose.height > ctx->dst.height)
		return -EINVAL;
	if (crop.left % s->hsub || crop.top % s->vsub ||
	    crop.width % s->hsub || crop.height % s->vsub ||
	    compose.left % d->hsub || compose.top % d->vsub ||
	    compose.width % d->hsub || compose.height % d->vsub)
		return -EINVAL;
	sw = asc_rotate_quarter(ctx->rotate) ? crop.height : crop.width;
	sh = asc_rotate_quarter(ctx->rotate) ? crop.width : crop.height;
	if (!asc_scale_ok(sw, compose.width) ||
	    !asc_scale_ok(sh, compose.height))
		return -EINVAL;
	/* Compressed 32x32-tile lossless buffers are full-frame 1:1 only;
	 * compressed Interchange destinations require whole-frame compose.
	 */
	if (s->lossless && (crop.left || crop.top ||
			    crop.width != ctx->src.width ||
			    crop.height != ctx->src.height))
		return -EINVAL;
	if ((d->lossless || d->interchange) && (compose.left || compose.top ||
						compose.width != ctx->dst.width ||
						compose.height != ctx->dst.height))
		return -EINVAL;
	if ((s->lossless || d->lossless) &&
	    (sw != compose.width || sh != compose.height))
		return -EINVAL;
	return 0;
}

static void asc_align_sel_axis(s32 req_start, u32 req_len, u32 bound,
			       u32 min_sz, u32 align, bool le,
			       s32 *out_start, u32 *out_len)
{
	u32 start, end, len, min_aligned = ALIGN(min_sz, align);

	if (le) {
		s64 req_s = req_start;
		s64 req_e = req_s + req_len;

		/*
		 * Clip [req_start, req_start + req_len] to [0, bound] before
		 * aligning inward so V4L2_SEL_FLAG_LE stays within both bounds
		 * whenever a valid aligned sub-rectangle fits in the overlap.
		 */
		if (req_s < bound && req_e > 0) {
			u32 clip_s = req_s < 0 ? 0 : (u32)req_s;
			u32 clip_e = req_e > bound ? bound : (u32)req_e;

			start = ALIGN(clip_s, align);
			end = ALIGN_DOWN(clip_e, align);
			if (end > start && end - start >= min_aligned) {
				*out_start = (s32)start;
				*out_len = end - start;
				return;
			}
			len = min_aligned;
			start = ALIGN_DOWN(min(start, bound - len), align);
			*out_start = (s32)start;
			*out_len = len;
			return;
		}
		len = ALIGN_DOWN(clamp_t(u32, req_len, min_aligned, bound), align);
		start = req_s >= bound ? ALIGN_DOWN(bound - len, align) : 0;
		*out_start = (s32)start;
		*out_len = len;
		return;
	}

	if (req_start < 0)
		start = 0;
	else if ((u32)req_start > bound - min_aligned)
		start = bound - min_aligned;
	else
		start = (u32)req_start;

	len = clamp_t(u32, req_len, min_aligned, bound);
	if (start > bound - len)
		start = bound - len;
	end = start + len;

	start = ALIGN_DOWN(start, align);
	end = min(ALIGN(end, align), bound);
	len = max(end - start, min_aligned);
	if (start > bound - len)
		start = ALIGN_DOWN(bound - len, align);

	*out_start = (s32)start;
	*out_len = len;
}

static int asc_s_selection_ctx(struct apple_scaler_ctx *ctx, struct v4l2_selection *s)
{
	bool out = s->type == V4L2_BUF_TYPE_VIDEO_OUTPUT;
	const struct v4l2_pix_format_mplane *pix = out ? &ctx->src : &ctx->dst;
	const struct asc_format *f = asc_find_format(pix->pixelformat);
	bool fw = ctx->asc->variant->fw_fronted;
	u32 min_sz = fw ? MSR23_MIN_SIZE : ASC_MIN_SIZE;
	u32 align_x = fw || !f ? 2 : f->hsub;
	u32 align_y = fw || !f ? 2 : f->vsub;
	struct v4l2_rect r;
	bool le, exact, streaming;

	if (out ? s->target != V4L2_SEL_TGT_CROP :
		  (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE || s->target != V4L2_SEL_TGT_COMPOSE))
		return -EINVAL;
	/* round outwards, or inwards when only V4L2_SEL_FLAG_LE is set */
	le = (s->flags & (V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE)) == V4L2_SEL_FLAG_LE;
	exact = (s->flags & (V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE)) ==
		(V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE);
	asc_align_sel_axis(s->r.left, s->r.width, pix->width, min_sz, align_x, le,
			   &r.left, &r.width);
	asc_align_sel_axis(s->r.top, s->r.height, pix->height, min_sz, align_y, le,
			   &r.top, &r.height);
	if (exact && (r.left != s->r.left || r.top != s->r.top ||
		      r.width != s->r.width || r.height != s->r.height))
		return -ERANGE;
	streaming = vb2_is_streaming(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
		    vb2_is_streaming(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx));
	if (streaming) {
		int ret;

		if (fw) {
			struct msr23_job job;

			ret = msr23_job_of_sel(ctx, &job, out ? &r : NULL, out ? NULL : &r, true);
		} else {
			ret = asc_mmio_sel_ok(ctx, out ? &r : NULL, out ? NULL : &r);
		}
		if (ret)
			return ret;
	}
	spin_lock(&ctx->sel_lock);
	if (out)
		ctx->crop = r;
	else
		ctx->compose = r;
	spin_unlock(&ctx->sel_lock);
	s->r = r;
	return 0;
}

static int asc_s_selection(struct file *file, void *priv, struct v4l2_selection *s)
{
	return asc_s_selection_ctx(asc_file_to_ctx(file), s);
}

static const struct v4l2_ioctl_ops asc_ioctl_ops = {
	.vidioc_querycap = asc_querycap,
	.vidioc_enum_fmt_vid_out = asc_enum_fmt,
	.vidioc_enum_fmt_vid_cap = asc_enum_fmt,
	.vidioc_enum_framesizes = asc_enum_framesizes,
	.vidioc_g_fmt_vid_out_mplane = asc_g_fmt_out,
	.vidioc_g_fmt_vid_cap_mplane = asc_g_fmt_cap,
	.vidioc_try_fmt_vid_out_mplane = asc_try_fmt_out,
	.vidioc_try_fmt_vid_cap_mplane = asc_try_fmt_cap,
	.vidioc_s_fmt_vid_out_mplane = asc_s_fmt_out,
	.vidioc_s_fmt_vid_cap_mplane = asc_s_fmt_cap,
	.vidioc_g_selection = asc_g_selection,
	.vidioc_s_selection = asc_s_selection,

	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,

	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* ---- queues ----------------------------------------------------------- */

static struct v4l2_pix_format_mplane *asc_q_fmt(struct apple_scaler_ctx *ctx, u32 type)
{
	return V4L2_TYPE_IS_OUTPUT(type) ? &ctx->src : &ctx->dst;
}

static int asc_queue_setup(struct vb2_queue *q, unsigned int *nbufs, unsigned int *nplanes,
			   unsigned int sizes[], struct device *alloc_devs[])
{
	struct v4l2_pix_format_mplane *pix = asc_q_fmt(vb2_get_drv_priv(q), q->type);
	unsigned int i;

	if (*nplanes) {
		if (*nplanes != pix->num_planes)
			return -EINVAL;
		for (i = 0; i < *nplanes; i++)
			if (sizes[i] < pix->plane_fmt[i].sizeimage)
				return -EINVAL;
		return 0;
	}
	*nplanes = pix->num_planes;
	for (i = 0; i < *nplanes; i++)
		sizes[i] = pix->plane_fmt[i].sizeimage;
	return 0;
}

/*
 * The job builders program every plane at its base address, so OUTPUT data
 * must start there (data_offset 0) and cover the whole plane image. All
 * planes are checked before any payload is set: a refused buffer keeps the
 * bytesused values it was queued with.
 */
VISIBLE_IF_KUNIT int asc_prepare_planes(const struct v4l2_pix_format_mplane *pix,
					struct vb2_buffer *vb)
{
	bool output = V4L2_TYPE_IS_OUTPUT(vb->type);
	unsigned int i;

	for (i = 0; i < pix->num_planes; i++) {
		const struct vb2_plane *p = &vb->planes[i];
		u32 size = pix->plane_fmt[i].sizeimage;

		if (vb2_plane_size(vb, i) < size)
			return -EINVAL;
		if (vb2_dma_contig_plane_dma_addr(vb, i) & (ASC_STRIDE_ALIGN - 1))
			return -EINVAL;
		if (output && p->data_offset)
			return -EINVAL;
		if (output && p->bytesused && (p->bytesused < size || p->bytesused > p->length))
			return -EINVAL;
	}
	for (i = 0; i < pix->num_planes; i++) {
		if (!output)
			vb2_set_plane_payload(vb, i, 0);
		else if (!vb->planes[i].bytesused)
			vb2_set_plane_payload(vb, i, pix->plane_fmt[i].sizeimage);
	}
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(asc_prepare_planes);

static int asc_buf_prepare(struct vb2_buffer *vb)
{
	return asc_prepare_planes(asc_q_fmt(vb2_get_drv_priv(vb->vb2_queue), vb->type), vb);
}

static void asc_buf_queue(struct vb2_buffer *vb)
{
	struct apple_scaler_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static void asc_return_bufs(struct vb2_queue *q, enum vb2_buffer_state state)
{
	struct apple_scaler_ctx *ctx = vb2_get_drv_priv(q);
	struct vb2_v4l2_buffer *vbuf;

	for (;;) {
		vbuf = V4L2_TYPE_IS_OUTPUT(q->type) ? v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx) :
						      v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vbuf)
			break;
		if (state != VB2_BUF_STATE_QUEUED && vbuf->vb2_buf.req_obj.req)
			v4l2_ctrl_request_complete(vbuf->vb2_buf.req_obj.req, &ctx->hdl);
		v4l2_m2m_buf_done(vbuf, state);
	}
}

static int msr23_job_of(struct apple_scaler_ctx *ctx, struct msr23_job *job,
			bool use_fg);

static void asc_grab_ctrls(struct apple_scaler_ctx *ctx, bool grab)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ctx->job_ctrl); i++)
		if (ctx->job_ctrl[i])
			v4l2_ctrl_grab(ctx->job_ctrl[i], grab);
}

static int asc_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct apple_scaler_ctx *ctx = vb2_get_drv_priv(q);
	struct vb2_queue *other = V4L2_TYPE_IS_OUTPUT(q->type) ?
				  v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx) :
				  v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx);
	struct msr23_job job;

	/*
	 * Both formats are fixed once both queues stream; refuse here a pair
	 * the job builder does not cover (size ratio, lossless, selection)
	 * rather than fail every job.
	 */
	if (vb2_is_streaming(other)) {
		int ret = ctx->asc->variant->fw_fronted ?
			  msr23_job_of(ctx, &job, true) :
			  asc_mmio_sel_ok(ctx, NULL, NULL);

		if (ret) {
			dev_dbg(ctx->asc->dev, "%.4s %ux%u -> %.4s %ux%u not supported\n",
				(char *)&ctx->src.pixelformat, ctx->src.width, ctx->src.height,
				(char *)&ctx->dst.pixelformat, ctx->dst.width, ctx->dst.height);
			asc_return_bufs(q, VB2_BUF_STATE_QUEUED);
			return -EINVAL;
		}
	}
	/*
	 * Every control a job reads is fixed while either queue streams: a
	 * rotation changes which sizes fit, a mirror can make a checked pair
	 * invalid, and msr23_work() reads them without asc->lock.
	 */
	asc_grab_ctrls(ctx, true);
	if (V4L2_TYPE_IS_OUTPUT(q->type))
		ctx->sequence = 0;
	return 0;
}

static void asc_stop_streaming(struct vb2_queue *q)
{
	struct apple_scaler_ctx *ctx = vb2_get_drv_priv(q);
	struct vb2_queue *other = V4L2_TYPE_IS_OUTPUT(q->type) ?
				  v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx) :
				  v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx);

	asc_return_bufs(q, VB2_BUF_STATE_ERROR);
	if (!vb2_is_streaming(other))
		asc_grab_ctrls(ctx, false);
}

static int asc_buf_out_validate(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	vbuf->field = V4L2_FIELD_NONE;
	return 0;
}

static void asc_buf_request_complete(struct vb2_buffer *vb)
{
	struct apple_scaler_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_ctrl_request_complete(vb->req_obj.req, &ctx->hdl);
}

static const struct vb2_ops asc_qops = {
	.queue_setup = asc_queue_setup,
	.buf_out_validate = asc_buf_out_validate,
	.buf_prepare = asc_buf_prepare,
	.buf_queue = asc_buf_queue,
	.buf_request_complete = asc_buf_request_complete,
	.start_streaming = asc_start_streaming,
	.stop_streaming = asc_stop_streaming,
};

static int asc_init_queue(struct apple_scaler_ctx *ctx, struct vb2_queue *q, u32 type)
{
	q->type = type;
	q->io_modes = VB2_MMAP | VB2_DMABUF;
	q->drv_priv = ctx;
	q->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	q->ops = &asc_qops;
	q->mem_ops = &vb2_dma_contig_memops;
	q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	q->lock = &ctx->asc->lock;
	q->dev = ctx->asc->dev;
	/* MSR23: a request applies one frame's film grain to its OUTPUT buffer */
	if (ctx->asc->variant->fw_fronted && V4L2_TYPE_IS_OUTPUT(type))
		q->supports_requests = true;
	/* vb2 would replace a zero OUTPUT payload with the plane length */
	q->allow_zero_bytesused = V4L2_TYPE_IS_OUTPUT(type);
	return vb2_queue_init(q);
}

VISIBLE_IF_KUNIT int asc_queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	int ret = asc_init_queue(priv, src, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);

	return ret ?: asc_init_queue(priv, dst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
}
EXPORT_SYMBOL_IF_KUNIT(asc_queue_init);

/* ---- controls --------------------------------------------------------- */

static int asc_try_ctrl(struct v4l2_ctrl *c)
{
	if (c->id == V4L2_CID_STATELESS_AV1_FILM_GRAIN)
		return msr23_check_film_grain(c->p_new.p_av1_film_grain);
	return 0;
}

static int asc_s_ctrl(struct v4l2_ctrl *c)
{
	struct apple_scaler_ctx *ctx = container_of(c->handler, struct apple_scaler_ctx, hdl);

	switch (c->id) {
	case V4L2_CID_ROTATE:
		ctx->rotate = c->val;
		return 0;
	case V4L2_CID_HFLIP:
		ctx->hflip = c->val;
		return 0;
	case V4L2_CID_VFLIP:
		ctx->vflip = c->val;
		return 0;
	case V4L2_CID_STATELESS_AV1_FILM_GRAIN:
		memcpy(&ctx->film_grain, c->p_new.p_av1_film_grain, sizeof(ctx->film_grain));
		ctx->film_grain_set = !!(ctx->film_grain.flags &
					 V4L2_AV1_FILM_GRAIN_FLAG_APPLY_GRAIN);
		return 0;
	}
	return -EINVAL;
}

static const struct v4l2_ctrl_ops asc_ctrl_ops = {
	.try_ctrl = asc_try_ctrl,
	.s_ctrl = asc_s_ctrl,
};

/*
 * Rotation in quarter turns and mirroring (of the rotated picture) on every
 * engine, plus AV1 film grain on MSR23. Film grain changes per frame through
 * requests, so it is not among the controls fixed while queues stream
 * (ctx->job_ctrl).
 */
static int asc_ctrls_init(struct apple_scaler_ctx *ctx)
{
	static const struct v4l2_ctrl_config film_grain = {
		.ops = &asc_ctrl_ops,
		.id = V4L2_CID_STATELESS_AV1_FILM_GRAIN,
	};
	struct v4l2_ctrl_handler *hdl = &ctx->hdl;
	bool fw = ctx->asc->variant->fw_fronted;
	struct v4l2_ctrl *ctrl;

	v4l2_ctrl_handler_init(hdl, fw ? 6 : 4);
	ctx->rotate_ctrl = v4l2_ctrl_new_std(hdl, &asc_ctrl_ops, V4L2_CID_ROTATE, 0, 270, 90, 0);
	ctx->job_ctrl[0] = ctx->rotate_ctrl;
	ctx->job_ctrl[1] = v4l2_ctrl_new_std(hdl, &asc_ctrl_ops, V4L2_CID_HFLIP, 0, 1, 1, 0);
	ctx->job_ctrl[2] = v4l2_ctrl_new_std(hdl, &asc_ctrl_ops, V4L2_CID_VFLIP, 0, 1, 1, 0);
	if (fw) {
		/* The core adds the class of a control by itself, but not of a compound one. */
		v4l2_ctrl_new_std(hdl, NULL, V4L2_CID_CODEC_STATELESS_CLASS, 0, 0, 0, 0);
		ctrl = v4l2_ctrl_new_custom(hdl, &film_grain, NULL);
		if (ctrl)
			ctrl->flags |= V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	}
	if (hdl->error) {
		int ret = hdl->error;

		v4l2_ctrl_handler_free(hdl);
		ctx->rotate_ctrl = NULL;
		memset(ctx->job_ctrl, 0, sizeof(ctx->job_ctrl));
		return ret;
	}
	ctx->fh.ctrl_handler = hdl;
	return 0;
}

/* ---- file operations -------------------------------------------------- */

static int asc_open(struct file *file)
{
	struct apple_scaler *asc = video_drvdata(file);
	struct apple_scaler_ctx *ctx;
	int ret;

	ctx = kzalloc_obj(*ctx);
	if (!ctx)
		return -ENOMEM;
	ctx->asc = asc;
	spin_lock_init(&ctx->sel_lock);
	ctx->src.width = 1920;
	ctx->src.height = 1080;
	ctx->src.pixelformat = V4L2_PIX_FMT_NV12M;
	asc_fill(ctx->asc, &ctx->src, NULL, V4L2_PIX_FMT_NV12M);
	ctx->dst.width = 1920;
	ctx->dst.height = 1080;
	ctx->dst.pixelformat = V4L2_PIX_FMT_NV12M;
	asc_fill(ctx->asc, &ctx->dst, &ctx->src, V4L2_PIX_FMT_NV12M);
	ctx->crop = asc_full_rect(&ctx->src);
	ctx->compose = asc_full_rect(&ctx->dst);
	v4l2_fh_init(&ctx->fh, video_devdata(file));
	ret = asc_ctrls_init(ctx);
	if (ret) {
		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		return ret;
	}

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(asc->m2m_dev, ctx, asc_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		v4l2_fh_exit(&ctx->fh);
		v4l2_ctrl_handler_free(&ctx->hdl);
		kfree(ctx);
		return ret;
	}
	v4l2_fh_add(&ctx->fh, file);
	return 0;
}

static int asc_release(struct file *file)
{
	struct apple_scaler_ctx *ctx = asc_file_to_ctx(file);
	struct apple_scaler *asc = ctx->asc;

	mutex_lock(&asc->lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	mutex_unlock(&asc->lock);
	v4l2_fh_del(&ctx->fh, file);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx->fg_cache);
	v4l2_ctrl_handler_free(&ctx->hdl);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations asc_fops = {
	.owner = THIS_MODULE,
	.open = asc_open,
	.release = asc_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

/* ---- power management and probe --------------------------------------- */

static void msr23_runtime_suspend(struct msr23 *m);
static void msr23_runtime_resume(struct msr23 *m);

VISIBLE_IF_KUNIT int asc_runtime_suspend(struct device *dev)
{
	struct apple_scaler *asc = dev_get_drvdata(dev);

	if (asc->variant->fw_fronted && asc->msr)
		msr23_runtime_suspend(asc->msr);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(asc_runtime_suspend);

VISIBLE_IF_KUNIT int asc_runtime_resume(struct device *dev)
{
	struct apple_scaler *asc = dev_get_drvdata(dev);

	if (asc->variant->fw_fronted) {
		if (asc->msr)
			msr23_runtime_resume(asc->msr);
		return 0;
	}

	/* The engine loses its state when powered down. */
	asc->need_init = true;
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(asc_runtime_resume);

static void msr23_flush_work(struct msr23 *m);
static void msr23_unhold(struct msr23 *m);

VISIBLE_IF_KUNIT int asc_force_suspend(struct device *dev)
{
	KUNIT_STATIC_STUB_REDIRECT(asc_force_suspend, dev);
	return pm_runtime_force_suspend(dev);
}
EXPORT_SYMBOL_IF_KUNIT(asc_force_suspend);

VISIBLE_IF_KUNIT int asc_suspend(struct device *dev)
{
	struct apple_scaler *asc = dev_get_drvdata(dev);
	int ret;

	/* MSR23: the core loses its state; asc_runtime_resume() restarts it. */
	if (asc->m2m_dev)
		v4l2_m2m_suspend(asc->m2m_dev);
	cancel_delayed_work_sync(&asc->watchdog);
	if (asc->msr) {
		msr23_flush_work(asc->msr);
		/* Nothing to resume at the wake: the next job turns it on. */
		msr23_unhold(asc->msr);
	}
	if (asc->perf_dev)
		pm_runtime_suspend(asc->perf_dev);
	ret = asc_force_suspend(dev);
	if (ret && asc->m2m_dev)
		v4l2_m2m_resume(asc->m2m_dev);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(asc_suspend);

VISIBLE_IF_KUNIT int asc_resume(struct device *dev)
{
	struct apple_scaler *asc = dev_get_drvdata(dev);
	int ret = pm_runtime_force_resume(dev);

	if (ret)
		return ret;
	if (asc->m2m_dev)
		v4l2_m2m_resume(asc->m2m_dev);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(asc_resume);

static const struct dev_pm_ops asc_pm_ops = {
	RUNTIME_PM_OPS(asc_runtime_suspend, asc_runtime_resume, NULL)
	SYSTEM_SLEEP_PM_OPS(asc_suspend, asc_resume)
};

static int asc_identify(struct apple_scaler *asc)
{
	u32 running, status;
	int ret;

	ret = pm_runtime_resume_and_get(asc->dev);
	if (ret < 0)
		return dev_err_probe(asc->dev, ret, "failed to power up\n");

	asc->id = asc_read(asc, ASC_HW_VERSION);
	running = asc_read(asc, ASC_IS_RUNNING);
	status = asc_read(asc, ASC_IRQ_STATUS);
	/* Masked until the first job enables it. */
	asc_write(asc, ASC_IRQ_ENABLE, 0);
	if (status)
		asc_write(asc, ASC_IRQ_STATUS, status);

	pm_runtime_put_sync_suspend(asc->dev);

	if (running)
		dev_warn(asc->dev, "engine busy at probe (%#x)\n", running);
	dev_info(asc->dev, "MSR hardware-version %u, id %#x, stale status %#x\n",
		 asc->variant->hw_version, asc->id, status);
	return 0;
}

/*
 * MSR23 (M5): firmware-fronted.
 *
 *  - The engine is fronted by a Cortex-M core (the "MSR ASE core", power
 *    domain msr-ase-core). Its code is __TEXT of the "msrf" image (0x11650
 *    bytes, linked at 0x100000) in SRAM at reg[5] + 0x0; its data RAM
 *    (0x10000000 in the core's view) is reg[5] + 0x80000; its mailbox and
 *    control registers (0x50000000) are reg[5] + 0x100000.
 *  - iBoot pre-loads __TEXT (ADT scaler0: pre-loaded = 1, segment-ranges).
 *  - Start-up: the engine's power-up register writes, then the core starts
 *    with reg[5]+0x100028 = 0xe then 0 and reports reg[0]+0x78 = 2, sends a
 *    hello through the mailbox, takes one init message and four shared
 *    pages, and writes "LIVE", later "STAR", to reg[5]+0x80038.
 *
 * The driver checks the image iBoot left in SRAM (S0), uploads the variant's
 * firmware file only when the SRAM holds none and the core has never run
 * (S1), then starts the core (S2) and sends the init pages (S3).
 */

#define MSR23_TEXT_SIZE		0x11650
#define MSR23_SRAM_TEXT_MAX	0x80000
#define MSR23_SP_INIT		0x1000fffc
#define MSR23_TEXT_BASE		0x100000
#define MSR23_DRAM		0x80000		/* reg[5]: core data RAM */
#define MSR23_DRAM_MAGIC	(MSR23_DRAM + 0x38)	/* "LIVE", "STAR" */
#define MSR23_LOG_WPTR		(MSR23_DRAM + 0x80)
#define MSR23_LOG		(MSR23_DRAM + 0x200)
#define MSR23_CPU_START		0x100028
#define MSR23_CPU_HOLD		0xe		/* CPU_START: hold the core, 0 lets it run */
#define MSR23_STATUS		0x100124
#define MSR23_A2I_CTRL		0x108110
#define MSR23_I2A_CTRL		0x108114
#define MSR23_A2I_SEND		0x108800
#define MSR23_I2A_RECV		0x108830
#define MSR23_MBOX_EMPTY	BIT(17)
#define MSR26_MBOX		0x158000	/* reg[5]: MSR-side PostOffice block (T8152) */
#define MSR26_MBOX_STATUS	(MSR26_MBOX + 0x20)
#define MSR26_MBOX_CTRL0	(MSR26_MBOX + 0x30)
#define MSR26_MBOX_CTRL1	(MSR26_MBOX + 0x34)
#define MSR26_MBOX_ENABLE	(MSR26_MBOX + 0x58)
#define MSR26_MBOX_SEND		(MSR26_MBOX + 0x90)
/*
 * T8152 SoC PostOffice mailbox #10 with alias: reg[11] + 2 * 10 * 0x80.
 * Same counted-FIFO layout as apple_mbox_t8152_smc_hw (+0x00..+0x0c RX,
 * +0x20 status with RX occupancy in bits [3:0]).
 */
#define MSR26_SOC_PO_OFF	0xa00
#define MSR26_SOC_PO_SIZE	0x80
#define MSR26_SOC_PO_RECV	0x00
#define MSR26_SOC_PO_STATUS	0x20
#define MSR26_SOC_PO_RX_CNT	GENMASK(3, 0)
#define MSR23_FW_STATE		0x78		/* reg[0] */
#define MSR23_MAGIC_LIVE	0x4556494c
#define MSR23_MAGIC_STAR	0x52415453
#define MSR23_SHMEM_SIZE	SZ_16K
#define MAGIC_FDBE		0xfdbefdbe

struct msr23_wr {
	u8 win;
	u32 off;
	u32 val;
	u16 settle_us;	/* wait this long after the write */
	u32 mask;	/* non-zero: read-modify-write (clear mask, set val & mask) */
};

/*
 * T8142: the writes that prepare the engine before its core starts, in order.
 * The ADT names no fields; by aperture:
 *  - reg[0] (engine control): a reset pulse at +0x4 (the core needs ~1 ms
 *    after it, so the release write carries settle_us), then +0x48/+0x50
 *    and, at the end, +0x28..+0x54 and the +0x10288.. and +0x10688.. tables;
 *  - reg[3]: +0x0..+0x34, +0x100.., +0x300.., +0x404.. and +0x4008..;
 *  - reg[8] and reg[6]: one group each.
 */
static const struct msr23_wr msr23_t8142_powerup[] = {
	{0, 0x00004, 0x00000001}, {0, 0x00004, 0x00000000, 1000}, {0, 0x00050, 0x00000000},
	{0, 0x00048, 0x00000000}, {0, 0x00050, 0x00000003},
	{3, 0x00000, 0x8000001b}, {3, 0x00004, 0x800c000d}, {3, 0x00008, 0x800c000d},
	{3, 0x0000c, 0x800c000d}, {3, 0x00010, 0x80000003}, {3, 0x00014, 0x80000003},
	{3, 0x00018, 0x80000011}, {3, 0x0001c, 0x80000014}, {3, 0x00020, 0x8014000c},
	{3, 0x00024, 0x80000004}, {3, 0x00028, 0x80000004}, {3, 0x0002c, 0x80000015},
	{3, 0x00030, 0x9000000f}, {3, 0x00034, 0x9000000f}, {3, 0x00100, 0x000000ff},
	{3, 0x00104, 0x00010003}, {3, 0x00108, 0x000413b1}, {3, 0x00300, 0x1c000211},
	{3, 0x00304, 0x04040000}, {3, 0x00314, 0x80000002}, {3, 0x0031c, 0x80000009},
	{3, 0x00404, 0x00100071}, {3, 0x00748, 0x00200000}, {3, 0x00848, 0x02000120},
	{3, 0x00a00, 0x7fffffff}, {3, 0x00a04, 0x00000101}, {3, 0x04008, 0x00000000},
	{3, 0x0400c, 0x00000000}, {3, 0x04014, 0x00000000}, {3, 0x04018, 0x00000000},
	{3, 0x0401c, 0x00000001},
	{8, 0x00000, 0x00000000}, {8, 0x00010, 0x0001fbf2}, {8, 0x00014, 0x0001fbf2},
	{8, 0x00018, 0x0001fbf3}, {8, 0x0001c, 0x0001fbf0}, {8, 0x00020, 0x0001fbf0},
	{6, 0x00000, 0x00100011},
	{0, 0x00028, 0x0101005f}, {0, 0x0002c, 0x0000005e}, {0, 0x00030, 0x0000015c},
	{0, 0x0004c, 0x01ffffff}, {0, 0x00050, 0x00000003}, {0, 0x00054, 0x00000003},
	{0, 0x10288, 0x0000000c}, {0, 0x1028c, 0x00000006}, {0, 0x10290, 0x00000004},
	{0, 0x10294, 0x00000002}, {0, 0x10298, 0x00000001},
	{0, 0x10688, 0x00010012}, {0, 0x1068c, 0x0002001c}, {0, 0x10690, 0x00040030},
	{0, 0x10694, 0x00080042}, {0, 0x106a4, 0x4ec20040}, {0, 0x106b8, 0x4ec20040},
	{0, 0x106cc, 0x4ec20040}, {0, 0x106e0, 0x4ec20040}, {0, 0x106e4, 0x00200028},
	{0, 0x106f4, 0x4ec2004c}, {0, 0x106f8, 0x0040003c}, {0, 0x10708, 0x4ec20040},
	{0, 0x1070c, 0x0020000c}, {0, 0x1071c, 0x4ec20010}, {0, 0x10720, 0x0020000c},
	{0, 0x10730, 0x4ec20040}, {0, 0x10744, 0x4ec20040}, {0, 0x10758, 0x4ec2006c},
	{0, 0x1075c, 0x00400054}, {0, 0x1076c, 0x4ec200d8}, {0, 0x10770, 0x008000a4},
	{0, 0x10780, 0x4ec200b0}, {0, 0x10784, 0x00400088}, {0, 0x10794, 0x4ec20040},
	{0, 0x107a8, 0x4ec20040}, {0, 0x107bc, 0x4ec200ac}, {0, 0x107c0, 0x00400084},
	{0, 0x107d0, 0x4ec20040}, {0, 0x107d4, 0x00400024}, {0, 0x107e4, 0x4ec20040},
	{0, 0x107f8, 0x4ec20040}, {0, 0x107fc, 0x00400014}, {0, 0x1080c, 0x4ec20034},
	{0, 0x10810, 0x00400028}, {0, 0x10820, 0x4ec2001c}, {0, 0x10824, 0x00400014},
	{0, 0x10834, 0x4ec20040}, {0, 0x10848, 0x4ec20040},
};

/*
 * T8152 (MSR26): engine reset followed by PIODMA (reg[1]) and MSR (reg[0])
 * RMW tunables before starting the pre-loaded Cortex-M core. AXI2AF (reg[3])
 * is omitted because EL1 writes to that fabric aperture hang the bus on T8152.
 */
static const struct msr23_wr msr26_t8152_powerup[] = {
	{0, 0x00004, 0x00000001}, {0, 0x00004, 0x00000000, 1000}, {0, 0x00050, 0x00000000},
	{0, 0x00048, 0x00000000}, {0, 0x00050, 0x00000003},
	/* PIODMA (reg[1]) */
	{1, 0x00000, 0x00000000, 0, 0x00000002}, {1, 0x00010, 0x00000002, 0, 0x1ff8000f},
	{1, 0x00014, 0x00000002, 0, 0x1ff8000f}, {1, 0x00018, 0x00000003, 0, 0x1ff8000f},
	{1, 0x0001c, 0x00000000, 0, 0x0000000f}, {1, 0x00020, 0x00000000, 0, 0x0000000f},
	/* MSR (reg[0]) */
	{0, 0x00028, 0x0101005f, 0, 0xffff00ff}, {0, 0x0002c, 0x0000005e, 0, 0x000000ff},
	{0, 0x00030, 0x0000015c, 0, 0x00000fff}, {0, 0x0003c, 0x00000000, 0, 0xffffffff},
	{0, 0x00040, 0x00000000, 0, 0xffffffff}, {0, 0x0004c, 0x00ffffff, 0, 0x00ffffff},
	{0, 0x00050, 0x00000003, 0, 0x00000003}, {0, 0x00054, 0x00000003, 0, 0x00000003},
	{0, 0x10308, 0x0000000c, 0, 0x0000003f}, {0, 0x1030c, 0x00000006, 0, 0x0000003f},
	{0, 0x10310, 0x00000004, 0, 0x0000000f}, {0, 0x10314, 0x00000002, 0, 0x0000000f},
	{0, 0x10318, 0x00000001, 0, 0x0000000f},
	{0, 0x10708, 0x00010012, 0, 0x01ff01ff}, {0, 0x1070c, 0x0002001c, 0, 0x01ff01ff},
	{0, 0x10710, 0x00040030, 0, 0x01ff01ff}, {0, 0x10714, 0x00080042, 0, 0x01ff01ff},
	{0, 0x10724, 0x00000040, 0, 0x000007ff}, {0, 0x10738, 0x00000040, 0, 0x000007ff},
	{0, 0x1074c, 0x00000040, 0, 0x000007ff}, {0, 0x10760, 0x00000040, 0, 0x000007ff},
	{0, 0x10764, 0x00000028, 0, 0x000007ff}, {0, 0x10774, 0x0000004c, 0, 0x000007ff},
	{0, 0x10778, 0x0000003c, 0, 0x000007ff}, {0, 0x10788, 0x00000040, 0, 0x000007ff},
	{0, 0x1078c, 0x0000000c, 0, 0x000007ff}, {0, 0x1079c, 0x00000010, 0, 0x000007ff},
	{0, 0x107a0, 0x0000000c, 0, 0x000007ff}, {0, 0x107b0, 0x00000040, 0, 0x000007ff},
	{0, 0x107c4, 0x00000040, 0, 0x000007ff}, {0, 0x107d8, 0x0000006c, 0, 0x000007ff},
	{0, 0x107dc, 0x00000054, 0, 0x000007ff}, {0, 0x107ec, 0x000000d8, 0, 0x000007ff},
	{0, 0x107f0, 0x000000a4, 0, 0x000007ff}, {0, 0x10800, 0x000000b0, 0, 0x000007ff},
	{0, 0x10804, 0x00000088, 0, 0x000007ff}, {0, 0x10814, 0x00000040, 0, 0x000007ff},
	{0, 0x10828, 0x00000040, 0, 0x000007ff}, {0, 0x1083c, 0x000000ac, 0, 0x000007ff},
	{0, 0x10840, 0x00000084, 0, 0x000007ff}, {0, 0x10850, 0x00000040, 0, 0x000007ff},
	{0, 0x10854, 0x00000024, 0, 0x000007ff}, {0, 0x10864, 0x00000040, 0, 0x000007ff},
	{0, 0x10878, 0x00000040, 0, 0x000007ff}, {0, 0x1087c, 0x00000014, 0, 0x000007ff},
	{0, 0x1088c, 0x00000034, 0, 0x000007ff}, {0, 0x10890, 0x00000028, 0, 0x000007ff},
	{0, 0x108a0, 0x0000001c, 0, 0x000007ff}, {0, 0x108a4, 0x00000014, 0, 0x000007ff},
	{0, 0x108b4, 0x00000040, 0, 0x000007ff}, {0, 0x108c8, 0x00000040, 0, 0x000007ff},
};

/*
 * Jobs.
 * Everything the firmware reads is DMA memory addressed by its offset in the
 * DART window that starts at 1 << 40:
 *  - a ring of block-list records in shared page 0x02 (0x400 words); the AP
 *    writes a record, then reg[4]+0x10038 = its write pointer in words
 *    (bit 31 flips on wrap). A record: 0xfdbefdbe, seq << 8 | 2, a job word,
 *    pair count << 16, then (block word, size word) pairs. A block word is
 *    (offset >> 7) << 8 | block id; a size word holds the size in 32-byte
 *    units from bit 20;
 *  - the blocks: a register image (80 KiB) and a spill buffer. The job word
 *    0x72000000 has the firmware tile the job; with bit 31, the AP builds the
 *    tile array (block 15) instead, which this driver does not;
 *  - completion: the status ring at reg[5]+0x83a00 (0x200 words, 20-word
 *    entries), its write pointer reg[4]+0x30008, the AP acknowledges with
 *    reg[4]+0x10010.
 * The driver builds the register image from the job's parameters
 * (apple-scaler-msr23.c).
 */
#define MSR23_WIN		BIT_ULL(40)
#define MSR23_RING_WORDS	0x400
#define MSR23_STS_BASE		0x83a00		/* reg[5] */
#define MSR23_STS_WORDS		0x200
#define MSR23_STS_ENTRY		0x14
#define MSR23_STS_OK0		0x00140007	/* status words 0 and 2 of a job that completed */
#define MSR23_STS_OK2		0x00000200
#define MSR23_Q_SUBMIT		0x10038		/* reg[4], 64-bit */
#define MSR23_Q_STAMP		0x100f8
#define MSR23_Q_STS_READ	0x10010
#define MSR23_Q_STS_WRITE	0x30008
#define MSR23_Q_SUB_DONE	0x30040
#define MSR23_JOB_TIMEOUT_US	1000000
#define MSR23_AUTOSUSPEND_MS	1000
#define MSR23_JOB_INIT_DEFAULT_US	150
#define MSR23_JOB_INIT_MIN_US		80
#define MSR23_JOB_INIT_MAX_US		1500
#define MSR23_JOB_INIT_LEAD_US		50
#define MSR23_JOB_INIT_SLACK_US		25
#define MSR23_JOB_EARLY_STEP_US		20
#define MSR23_JOB_TAIL_STEP_US		5
#define MSR23_JOB_TAIL_LOOPS		10
#define MSR23_JOB_POLL_MIN_US		80
#define MSR23_JOB_POLL_MAX_US		140
#define MSR23_JOB_SLOW_AFTER_US		4000
#define MSR23_JOB_SLOW_MIN_US		200
#define MSR23_JOB_SLOW_MAX_US		400

struct msr23 {
	struct device *dev;
	struct apple_scaler *asc;
	void __iomem *w[10];
	void __iomem *po;	/* MSR26: SoC PostOffice mailbox #10 (reg[11] + 0xa00) */
	void __iomem *dart;	/* read only: the window registers and the error word */
	resource_size_t w5_phys;
	/* shared pages, in the order of S3's messages (ids 0x10, 0x01, 0x02, 0x23) */
	void *page[4];
	dma_addr_t page_iova[4];
	/* reusable per-job register image, cacheable shadow, spill buffer, and FG scratchpad */
	u32 *img;
	u32 *img_shadow;
	struct msr23_fg_scratch *fg_scratch;
	dma_addr_t img_iova;
	void *spill;
	dma_addr_t spill_iova;
	size_t spill_len;
	/* saved copy when S1 uploaded from disk (re-uploaded on cold resume if SRAM clears) */
	u8 *fw_data;
	size_t fw_size;
	bool window;		/* IOVAs are inside the 1 << 40 window */
	bool probed;		/* probe bring-up finished; runtime resume restarts the core */
	bool started;		/* core is powered up and S3 saw LIVE/STAR */
	bool held;		/* stay_on: a runtime PM reference is held between jobs */
	u64 ring_wptr, sts_rptr;
	u32 seq;
	u32 last_hw_us;
	struct work_struct work;
	struct apple_scaler_ctx *ctx;
};

/*
 * The DART window the firmware addresses through: dart+0x300 = 1, +0x308 =
 * 0x10000000 (base 1 << 40 in 4K pages), +0x310 = 0x3fffffff.
 */
static void msr23_dart(struct msr23 *m, const char *when)
{
	if (!m->dart)
		return;
	dev_dbg(m->dev,
		"MSR23 %s: dart +0x300 %#x +0x308 %#x +0x310 %#x error +0x100 %#x tcr0/1 %#x %#x ttbr0/1 %#x %#x\n",
		when, readl(m->dart + 0x300), readl(m->dart + 0x308), readl(m->dart + 0x310),
		readl(m->dart + 0x100), readl(m->dart + 0x1000), readl(m->dart + 0x1004),
		readl(m->dart + 0x1400), readl(m->dart + 0x1404));
}

static bool msr23_text_valid(const u32 *vec)
{
	return vec[0] == MSR23_SP_INIT && vec[1] >= MSR23_TEXT_BASE &&
	       vec[1] < MSR23_TEXT_BASE + MSR23_SRAM_TEXT_MAX;
}

/* S0: what the SRAM holds. Returns 1 (valid, matches the file or no file), 0 (absent/different). */
static int msr23_s0(struct msr23 *m, const struct firmware *fw)
{
	void __iomem *w0 = m->w[0], *w5 = m->w[5];
	size_t len;
	u32 vec[2], crc_sram, crc_file = 0;
	bool valid, same = false;
	void *buf;

	/* a file shorter than the vector or larger than the SRAM is no image: compare nothing */
	if (fw && (fw->size < sizeof(vec) || fw->size > MSR23_SRAM_TEXT_MAX)) {
		dev_warn(m->dev, "MSR23 S0: %s has %zu bytes: not an MSR __TEXT image, ignored\n",
			 m->asc->variant->fw_name, fw->size);
		fw = NULL;
	}
	len = fw ? fw->size : MSR23_TEXT_SIZE;
	buf = kvmalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy_fromio(buf, w5, len);
	memcpy(vec, buf, sizeof(vec));
	valid = msr23_text_valid(vec);
	crc_sram = crc32_le(0, buf, len);
	if (fw) {
		crc_file = crc32_le(0, fw->data, fw->size);
		same = !memcmp(buf, fw->data, fw->size);
	}
	kvfree(buf);

	dev_dbg(m->dev,
		"MSR23 S0: SRAM vector SP %#x reset %#x (%s), crc32 %#x over %#zx; file %s crc32 %#x: %s\n",
		vec[0], vec[1], valid ? "an MSR image" : "no image", crc_sram, len,
		fw ? m->asc->variant->fw_name : "(none)", crc_file,
		!fw ? "no file to compare" :
		same ? "SRAM == file (pre-loaded by iBoot)" :
		valid ? "SRAM holds a different image" : "SRAM empty");
	if (m->asc->variant->postoffice_mbox)
		dev_dbg(m->dev,
			"MSR26 S0: state +0x78 %#x status %#x magic %#x log wptr %#x po_status %#x +0x100058 %#x\n",
			readl(w0 + MSR23_FW_STATE), readl(w5 + MSR23_STATUS),
			readl(w5 + MSR23_DRAM_MAGIC), readl(w5 + MSR23_LOG_WPTR),
			readl(w5 + MSR26_MBOX_STATUS), readl(w5 + 0x100058));
	else
		dev_dbg(m->dev,
			"MSR23 S0: state +0x78 %#x status %#x magic %#x log wptr %#x mbox a2i %#x i2a %#x/%#x %#x/%#x (before the start: 0, -, -, -, 0x20001 x4)\n",
			readl(w0 + MSR23_FW_STATE), readl(w5 + MSR23_STATUS),
			readl(w5 + MSR23_DRAM_MAGIC), readl(w5 + MSR23_LOG_WPTR),
			readl(w5 + MSR23_A2I_CTRL), readl(w5 + MSR23_I2A_CTRL),
			readl(w5 + 0x124110), readl(w5 + 0x124114), readl(w5 + 0x100058));
	return valid && (same || !fw);
}

/* S1: write __TEXT into the SRAM and read it back. */
static int msr23_s1_buf(struct msr23 *m, const u8 *data, size_t size)
{
	void *buf;
	int ret = 0;

	if (size < 2 * sizeof(u32) || size > MSR23_SRAM_TEXT_MAX ||
	    !msr23_text_valid((const u32 *)data)) {
		dev_err(m->dev, "MSR23 S1: %s is not an MSR __TEXT image (%zu bytes)\n",
			m->asc->variant->fw_name, size);
		return -EINVAL;
	}
	memcpy_toio(m->w[5], data, size);
	/* the ring record before the write pointer that hands it over */
	wmb();
	buf = kvmalloc(size, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy_fromio(buf, m->w[5], size);
	if (memcmp(buf, data, size)) {
		size_t i;

		for (i = 0; i < size && ((u8 *)buf)[i] == data[i]; i++)
			;
		dev_err(m->dev,
			"MSR23 S1: upload FAILED: readback differs from %#zx (the SRAM is not AP-writable this way)\n",
			i);
		ret = -EIO;
	} else {
		dev_dbg(m->dev, "MSR23 S1: uploaded %#zx bytes of %s to SRAM, readback ok\n",
			size, m->asc->variant->fw_name);
	}
	kvfree(buf);
	return ret;
}

static void msr23_log_tail(struct msr23 *m, const char *when)
{
	void __iomem *w5 = m->w[5];
	u32 e[4];
	int i;

	dev_dbg(m->dev,
		"MSR23 %s: magic %#x status %#x log wptr %#x/%#x dram+0x18 %#x %#x %#x %#x +0x30 %#x %#x\n",
		when, readl(w5 + MSR23_DRAM_MAGIC), readl(w5 + MSR23_STATUS),
		readl(w5 + MSR23_LOG_WPTR), readl(w5 + MSR23_LOG_WPTR + 4),
		readl(w5 + MSR23_DRAM + 0x18), readl(w5 + MSR23_DRAM + 0x1c),
		readl(w5 + MSR23_DRAM + 0x20), readl(w5 + MSR23_DRAM + 0x24),
		readl(w5 + MSR23_DRAM + 0x30), readl(w5 + MSR23_DRAM + 0x34));
	for (i = 0; i < 8; i++) {
		memcpy_fromio(e, w5 + MSR23_LOG + 16 * i, sizeof(e));
		if (!e[0] && !e[1])
			break;
		dev_dbg(m->dev, "MSR23 %s: log[%d] %08x %08x %08x %08x\n", when, i, e[0], e[1],
			e[2], e[3]);
	}
}

static int msr23_recv(struct msr23 *m, u32 msg[4], unsigned int timeout_us)
{
	u32 ctl;
	int ret;

	if (m->asc->variant->postoffice_mbox) {
		ret = readl_poll_timeout(m->po + MSR26_SOC_PO_STATUS, ctl,
					 (ctl & MSR26_SOC_PO_RX_CNT) != 0,
					 100, timeout_us);
		if (ret)
			return ret;
		msg[0] = readl(m->po + MSR26_SOC_PO_RECV + 0x0);
		msg[1] = readl(m->po + MSR26_SOC_PO_RECV + 0x4);
		msg[2] = readl(m->po + MSR26_SOC_PO_RECV + 0x8);
		msg[3] = readl(m->po + MSR26_SOC_PO_RECV + 0xc);
		return 0;
	}

	ret = readl_poll_timeout(m->w[5] + MSR23_I2A_CTRL, ctl, !(ctl & MSR23_MBOX_EMPTY), 100,
				 timeout_us);
	if (ret)
		return ret;
	msg[0] = readl(m->w[5] + MSR23_I2A_RECV + 0x0);
	msg[1] = readl(m->w[5] + MSR23_I2A_RECV + 0x4);
	msg[2] = readl(m->w[5] + MSR23_I2A_RECV + 0x8);
	msg[3] = readl(m->w[5] + MSR23_I2A_RECV + 0xc);	/* the last read pops */
	return 0;
}

static int msr23_send(struct msr23 *m, u64 msg0, u64 msg1)
{
	u32 ctl;

	if (m->asc->variant->postoffice_mbox) {
		ctl = readl(m->w[5] + MSR26_MBOX_STATUS);
		writel(lower_32_bits(msg0), m->w[5] + MSR26_MBOX_SEND + 0x0);
		writel(upper_32_bits(msg0), m->w[5] + MSR26_MBOX_SEND + 0x4);
		writel(lower_32_bits(msg1), m->w[5] + MSR26_MBOX_SEND + 0x8);
		writel(upper_32_bits(msg1), m->w[5] + MSR26_MBOX_SEND + 0xc);
		dev_dbg(m->dev, "MSR26 S3: sent %#018llx %#llx (status before %#x after %#x)\n",
			msg0, msg1, ctl, readl(m->w[5] + MSR26_MBOX_STATUS));
		return 0;
	}

	ctl = readl(m->w[5] + MSR23_A2I_CTRL);
	writel(lower_32_bits(msg0), m->w[5] + MSR23_A2I_SEND + 0x0);
	writel(upper_32_bits(msg0), m->w[5] + MSR23_A2I_SEND + 0x4);
	writel(lower_32_bits(msg1), m->w[5] + MSR23_A2I_SEND + 0x8);
	writel(upper_32_bits(msg1), m->w[5] + MSR23_A2I_SEND + 0xc);
	dev_dbg(m->dev, "MSR23 S3: sent %#018llx %#llx (a2i before %#x after %#x)\n", msg0, msg1,
		ctl, readl(m->w[5] + MSR23_A2I_CTRL));
	return 0;
}

/* S2: power-up table, then the start handshake. */
static int msr23_s2(struct msr23 *m)
{
	static const u32 mbox[] = { MSR23_A2I_CTRL, MSR23_I2A_CTRL, 0x124110, 0x124114 };
	void __iomem *w0 = m->w[0], *w5 = m->w[5];
	const struct apple_scaler_variant *var = m->asc->variant;
	u32 v, a, b, msg[4];
	unsigned int i;
	int ret;

	for (i = 0; i < var->num_powerup; i++) {
		const struct msr23_wr *wr = &var->powerup[i];

		if (wr->mask) {
			u32 cur = readl(m->w[wr->win] + wr->off);

			writel((cur & ~wr->mask) | (wr->val & wr->mask),
			       m->w[wr->win] + wr->off);
		} else {
			writel(wr->val, m->w[wr->win] + wr->off);
		}
		if (wr->settle_us)
			usleep_range(wr->settle_us, 2 * wr->settle_us);
	}

	if (var->postoffice_mbox) {
		writel(0x111, w5 + MSR26_MBOX_CTRL1);
		(void)readl(w5 + MSR26_MBOX_CTRL1);
		writel(0x101, w5 + MSR26_MBOX_CTRL0);
		writel(1, w5 + MSR26_MBOX_ENABLE);
		/* Drain any stale replies left in the SoC PostOffice RX FIFO. */
		for (i = 0; i < 16 && (readl(m->po + MSR26_SOC_PO_STATUS) & MSR26_SOC_PO_RX_CNT);
		     i++) {
			(void)readl(m->po + MSR26_SOC_PO_RECV + 0x0);
			(void)readl(m->po + MSR26_SOC_PO_RECV + 0x4);
			(void)readl(m->po + MSR26_SOC_PO_RECV + 0x8);
			(void)readl(m->po + MSR26_SOC_PO_RECV + 0xc);
		}
	} else {
		for (i = 0; i < ARRAY_SIZE(mbox); i++) {
			v = readl(w5 + mbox[i]);
			writel(v & ~1U, w5 + mbox[i]);
		}
	}
	v = readl(w0 + MSR23_FW_STATE);
	writel(MSR23_CPU_HOLD, w5 + MSR23_CPU_START);
	a = readl(w5 + 0x100058);
	b = readl(w5 + 0x10005c);
	writel(0, w0 + MSR23_FW_STATE);
	writel(0, w5 + MSR23_CPU_START);
	ret = readl_poll_timeout(w0 + MSR23_FW_STATE, v, v == 2, 100, 200000);
	dev_dbg(m->dev,
		"MSR23 S2: start: +0x58/+0x5c %#x %#x (want 1 1), state +0x78 -> %#x: %s\n", a, b,
		v, ret ? "NO ANSWER in 200 ms" : "core running (2)");
	if (ret) {
		msr23_log_tail(m, "S2");
		return ret;
	}
	ret = msr23_recv(m, msg, 100000);
	if (ret)
		dev_warn(m->dev, "MSR23 S2: no hello in the mailbox (status %#x)\n",
			 var->postoffice_mbox ? readl(m->po + MSR26_SOC_PO_STATUS) :
						readl(w5 + MSR23_I2A_CTRL));
	else
		dev_dbg(m->dev,
			"MSR23 S2: hello %08x %08x %08x %08x (want 00000100 0 0 00100100)\n",
			msg[0], msg[1], msg[2], msg[3]);
	msr23_log_tail(m, "S2");
	return 0;
}

/* S3: the init message and the four shared pages. */
/* The firmware's view of an IOVA: its offset in the 1 << 40 window. */
static u32 msr23_off(dma_addr_t iova)
{
	return lower_32_bits(iova - MSR23_WIN);
}

static bool msr23_in_window(dma_addr_t iova, size_t len)
{
	return iova >= MSR23_WIN && iova + len <= MSR23_WIN + MSR23_WIN_SPAN;
}

/* every plane of a buffer, over its whole mapped length */
static bool msr23_vb_in_window(struct vb2_buffer *vb)
{
	unsigned int p;

	for (p = 0; p < vb->num_planes; p++)
		if (!msr23_in_window(vb2_dma_contig_plane_dma_addr(vb, p), vb2_plane_size(vb, p)))
			return false;
	return true;
}

static int msr23_s3(struct msr23 *m)
{
	static const u8 page_id[] = { 0x10, 0x01, 0x02, 0x23 };
	u64 dram = m->w5_phys + MSR23_DRAM;
	u32 msg[4], v;
	unsigned int i;
	int ret;

	m->window = true;
	for (i = 0; i < ARRAY_SIZE(page_id); i++) {
		if (!m->page[i])	/* a restart after sleep reuses them */
			m->page[i] = dmam_alloc_coherent(m->dev, MSR23_SHMEM_SIZE, &m->page_iova[i],
							 GFP_KERNEL);
		if (!m->page[i])
			return -ENOMEM;
		memset(m->page[i], 0, MSR23_SHMEM_SIZE);
		if (!msr23_in_window(m->page_iova[i], MSR23_SHMEM_SIZE))
			m->window = false;
	}
	/*
	 * Boot 35740333 sent raw IOVAs below 4 GiB (0xffffc000...): the firmware
	 * took them (STAR) but never touched the pages. The job path needs the
	 * window (1 << 40 + 0x0/0x8000/0x10000/0x18000 work).
	 */
	if (!m->window)
		dev_warn(m->dev, "MSR23 S3: pages outside the 1 << 40 window (%pad): no job path\n",
			 &m->page_iova[0]);
	msr23_dart(m, "S3 before");
	/* init message 0x00080200 on endpoint 3; the high word is the core RAM's address. */
	msr23_send(m, ((u64)lower_32_bits(dram) << 32) | 0x00080200, 3);
	for (i = 0; i < ARRAY_SIZE(page_id); i++) {
		u32 off = m->window ? msr23_off(m->page_iova[i]) : lower_32_bits(m->page_iova[i]);

		msr23_send(m, ((u64)off << 32) | 0x40000500 | (page_id[i] << 16), 0x100);
	}
	for (i = 0; i < 4; i++) {
		if (msr23_recv(m, msg, 100000))
			break;
		dev_dbg(m->dev, "MSR23 S3: reply %08x %08x %08x %08x\n", msg[0], msg[1], msg[2],
			msg[3]);
	}
	ret = readl_poll_timeout(m->w[5] + MSR23_DRAM_MAGIC, v,
				 v == MSR23_MAGIC_LIVE || v == MSR23_MAGIC_STAR, 1000, 500000);
	dev_dbg(m->dev, "MSR23 S3: pages %pad %pad %pad %pad (window %s); magic %#x: %s\n",
		&m->page_iova[0], &m->page_iova[1], &m->page_iova[2], &m->page_iova[3],
		m->window ? "yes" : "NO", v,
		ret ? "no LIVE/STAR in 500 ms" : v == MSR23_MAGIC_STAR ? "STAR (started)" : "LIVE");
	msr23_log_tail(m, "S3");
	msr23_dart(m, "S3 after");
	m->started = !ret;
	return ret;
}

/* ---- MSR23 jobs ----------------------------------------------------------- */

static void msr23_cancel_work(void *data)
{
	struct msr23 *m = data;

	cancel_work_sync(&m->work);
	m->asc->msr = NULL;
}

/*
 * Chroma subsampling of a MSR23 format (not v4l2_format_info(): it gives P010
 * vdiv 1). 0: no chroma plane (R'G'B' or grey).
 */
static void msr23_sub(u32 v4l2, u32 *hs, u32 *vs)
{
	switch (v4l2) {
	case V4L2_PIX_FMT_NV12:
	case V4L2_PIX_FMT_NV12M:
	case V4L2_PIX_FMT_P010:
	case V4L2_PIX_FMT_APPLE_L8V0:
	case V4L2_PIX_FMT_APPLE_AX12:
	case V4L2_PIX_FMT_APPLE_AX03:
		*hs = 2;
		*vs = 2;
		return;
	case V4L2_PIX_FMT_NV16:
		*hs = 2;
		*vs = 1;
		return;
	case V4L2_PIX_FMT_NV24:
		*hs = 1;
		*vs = 1;
		return;
	}
	*hs = 0;
	*vs = 0;
}

static void msr23_pic(struct msr23_pic *p, const struct v4l2_pix_format_mplane *f)
{
	const struct asc_format *fmt = asc_find_format(f->pixelformat);
	u32 hs, vs;

	p->fourcc = f->pixelformat;
	p->width = f->width;
	p->height = f->height;
	if (f->pixelformat == V4L2_PIX_FMT_APPLE_L8V0) {
		struct asc_lossless_geom g;

		asc_lossless_geom(f->width, f->height, &g);
		p->stride[0] = g.y_pitch;
		p->stride[1] = g.c_pitch;
		return;
	}
	if (fmt && fmt->interchange) {
		struct asc_interchange_geom g;

		asc_interchange_geom(f->width, f->height, fmt->wide, &g);
		p->stride[0] = g.y_pitch;
		p->stride[1] = g.c_pitch;
		return;
	}
	msr23_sub(f->pixelformat, &hs, &vs);
	p->stride[0] = f->plane_fmt[0].bytesperline;
	if (!hs)
		p->stride[1] = 0;
	else if (f->num_planes > 1)
		p->stride[1] = f->plane_fmt[1].bytesperline;
	else
		p->stride[1] = f->plane_fmt[0].bytesperline * 2 / hs;
}

static enum v4l2_ycbcr_encoding msr23_enc(const struct v4l2_pix_format_mplane *f)
{
	switch (f->ycbcr_enc) {
	case V4L2_YCBCR_ENC_601:
	case V4L2_YCBCR_ENC_XV601:
		return V4L2_YCBCR_ENC_601;
	case V4L2_YCBCR_ENC_BT2020:
		return V4L2_YCBCR_ENC_BT2020;
	default:
		return V4L2_YCBCR_ENC_709;
	}
}

static bool msr23_full(const struct v4l2_pix_format_mplane *f)
{
	return f->quantization == V4L2_QUANTIZATION_FULL_RANGE;
}

/*
 * The job for a context's formats. The Y'CbCr side carries the matrix and the
 * range. Y'CbCr to Y'CbCr only scales: a matrix or range change is a
 * conversion the engine would do through R'G'B', which the builder does not
 * cover.
 */
static int msr23_job_of_sel(struct apple_scaler_ctx *ctx, struct msr23_job *job,
			    const struct v4l2_rect *crop,
			    const struct v4l2_rect *compose,
			    bool use_fg)
{
	const struct v4l2_pix_format_mplane *s = &ctx->src, *d = &ctx->dst;
	const struct asc_format *sf = asc_find_format(s->pixelformat);
	const struct asc_format *df = asc_find_format(d->pixelformat);
	bool ys = sf ? sf->yuv : v4l2_is_format_yuv(v4l2_format_info(s->pixelformat));
	bool yd = df ? df->yuv : v4l2_is_format_yuv(v4l2_format_info(d->pixelformat));
	const struct v4l2_pix_format_mplane *y = ys ? s : d;

	if (ys && yd && (msr23_enc(s) != msr23_enc(d) || msr23_full(s) != msr23_full(d)))
		return -EINVAL;
	memset(job, 0, sizeof(*job));
	msr23_pic(&job->src, s);
	msr23_pic(&job->dst, d);
	job->enc = msr23_enc(y);
	job->full = msr23_full(y);
	spin_lock(&ctx->sel_lock);
	job->crop = crop ? *crop : ctx->crop;
	job->compose = compose ? *compose : ctx->compose;
	spin_unlock(&ctx->sel_lock);
	job->rotate = ctx->rotate;
	job->hflip = ctx->hflip;
	job->vflip = ctx->vflip;
	/* s_ctrl writes the film grain under the handler lock */
	if (use_fg) {
		if (ctx->fh.ctrl_handler)
			mutex_lock(ctx->hdl.lock);
		if (ctx->film_grain_set) {
			job->film_grain_en = true;
			job->film_grain = ctx->film_grain;
		}
		if (ctx->fh.ctrl_handler)
			mutex_unlock(ctx->hdl.lock);
	}
	return msr23_check(job);
}

static int msr23_job_of(struct apple_scaler_ctx *ctx, struct msr23_job *job,
			bool use_fg)
{
	return msr23_job_of_sel(ctx, job, NULL, NULL, use_fg);
}

/*
 * Apply a frame's request controls and snapshot the MSR23 job. A request that
 * omits the film grain control bypasses block 4 without clearing ctx->film_grain,
 * keeping ctx->film_grain_set in sync with VIDIOC_G_EXT_CTRLS and avoiding
 * lock/drop races against concurrent non-request VIDIOC_S_EXT_CTRLS.
 */
static int msr23_prepare_job(struct apple_scaler_ctx *ctx,
			     struct media_request *req,
			     struct msr23_job *job)
{
	bool use_fg = true;
	int ret;

	if (req) {
		struct v4l2_ctrl_handler *req_hdl;

		req_hdl = v4l2_ctrl_request_hdl_find(req, &ctx->hdl);
		use_fg = req_hdl &&
			 v4l2_ctrl_request_hdl_ctrl_find(req_hdl,
							 V4L2_CID_STATELESS_AV1_FILM_GRAIN);
		if (req_hdl)
			v4l2_ctrl_request_hdl_put(req_hdl);
	}
	ret = v4l2_ctrl_request_setup(req, &ctx->hdl);
	if (!ret)
		ret = msr23_job_of(ctx, job, use_fg);
	v4l2_ctrl_request_complete(req, &ctx->hdl);
	return ret;
}

static dma_addr_t msr23_plane(const struct v4l2_pix_format_mplane *pix, struct vb2_buffer *vb,
			      unsigned int p)
{
	if (pix->num_planes > 1)
		return vb2_dma_contig_plane_dma_addr(vb, p);
	return vb2_dma_contig_plane_dma_addr(vb, 0) +
	       (dma_addr_t)p * pix->plane_fmt[0].bytesperline * pix->height;
}

static void msr23_ptr(u32 *img, u32 at, u64 a)
{
	img[at / 4] = lower_32_bits(a);
	img[at / 4 + 1] = upper_32_bits(a);
}

static u64 msr23_advance(u64 ptr, u32 n, u32 size)
{
	u64 idx = (ptr & 0x7fffffff) + n;

	if (idx >= size) {
		idx -= size;
		ptr ^= BIT_ULL(31);
	}
	return (ptr & BIT_ULL(31)) | idx;
}

static void msr23_free_job_bufs(void *data)
{
	struct msr23 *m = data;

	if (m->spill) {
		dma_free_coherent(m->dev, m->spill_len, m->spill, m->spill_iova);
		m->spill = NULL;
		m->spill_len = 0;
	}
	if (m->img) {
		dma_free_coherent(m->dev, MSR23_IMG_LEN, m->img, m->img_iova);
		m->img = NULL;
	}
	kfree(m->img_shadow);
	m->img_shadow = NULL;
	kfree(m->fg_scratch);
	m->fg_scratch = NULL;
}

/*
 * Wait for a submitted job to write its status ring entry. Sleep once for the
 * smoothed hardware duration minus a small lead with tight hrtimer slack, then
 * run a brief bounded 5 us tail poll (at most 50 us) to catch on-time
 * completions without a second timer wakeup before falling back to 80-140 us
 * (and 200-400 us after 4 ms) sleeps for slower jobs.
 */
static int msr23_wait_job(struct msr23 *m)
{
	void __iomem *sts_reg = m->w[4] + MSR23_Q_STS_WRITE;
	ktime_t submit_ts = ktime_get();
	ktime_t deadline = ktime_add_us(submit_ts, MSR23_JOB_TIMEOUT_US);
	u32 init_us;
	unsigned int i;
	s64 hw_us;

	if (readq(sts_reg) != m->sts_rptr)
		return 0;

	if (m->last_hw_us)
		init_us = clamp_t(u32,
				  m->last_hw_us > MSR23_JOB_INIT_LEAD_US ?
				  m->last_hw_us - MSR23_JOB_INIT_LEAD_US :
				  MSR23_JOB_INIT_MIN_US,
				  MSR23_JOB_INIT_MIN_US, MSR23_JOB_INIT_MAX_US);
	else
		init_us = MSR23_JOB_INIT_DEFAULT_US;

	usleep_range(init_us, init_us + MSR23_JOB_INIT_SLACK_US);
	if (readq(sts_reg) != m->sts_rptr) {
		/*
		 * Completed during initial sleep: seed last_hw_us on cold
		 * start or nudge it down gently to avoid upward drift.
		 */
		if (!m->last_hw_us)
			m->last_hw_us = clamp_t(u32,
						ktime_us_delta(ktime_get(),
							       submit_ts),
						MSR23_JOB_INIT_MIN_US,
						MSR23_JOB_INIT_MAX_US);
		else if (m->last_hw_us > MSR23_JOB_INIT_MIN_US)
			m->last_hw_us = max_t(u32,
					      m->last_hw_us -
					      MSR23_JOB_EARLY_STEP_US,
					      MSR23_JOB_INIT_MIN_US);
		return 0;
	}

	if (m->last_hw_us) {
		for (i = 0; i < MSR23_JOB_TAIL_LOOPS; i++) {
			udelay(MSR23_JOB_TAIL_STEP_US);
			if (readq(sts_reg) != m->sts_rptr)
				goto done;
		}
	}

	for (;;) {
		ktime_t now = ktime_get();

		if (ktime_after(now, deadline))
			return readq(sts_reg) != m->sts_rptr ? 0 : -ETIMEDOUT;

		if (ktime_us_delta(now, submit_ts) < MSR23_JOB_SLOW_AFTER_US)
			usleep_range(MSR23_JOB_POLL_MIN_US, MSR23_JOB_POLL_MAX_US);
		else
			usleep_range(MSR23_JOB_SLOW_MIN_US, MSR23_JOB_SLOW_MAX_US);

		if (readq(sts_reg) != m->sts_rptr)
			break;
	}

done:
	hw_us = clamp_t(s64, ktime_us_delta(ktime_get(), submit_ts),
			MSR23_JOB_INIT_MIN_US,
			MSR23_JOB_INIT_MAX_US + MSR23_JOB_INIT_LEAD_US);
	if (m->last_hw_us)
		m->last_hw_us = (m->last_hw_us * 3 + (u32)hw_us) / 4;
	else
		m->last_hw_us = (u32)hw_us;

	return 0;
}

/* One job, synchronous: build it at our IOVAs, submit, wait for its status entry. */
VISIBLE_IF_KUNIT int msr23_run(struct msr23 *m, struct apple_scaler_ctx *ctx,
			       const struct msr23_job *job,
			       struct vb2_buffer *src, struct vb2_buffer *dst)
{
	const struct asc_format *sf = asc_find_format(ctx->src.pixelformat);
	const struct asc_format *df = asc_find_format(ctx->dst.pixelformat);
	void __iomem *w4 = m->w[4], *w5 = m->w[5];
	u32 *ring = m->page[2], *img, st[MSR23_STS_ENTRY], rec[4 + 2 * MSR23_NBLOCKS];
	char id[40];
	struct msr23_built out;
	dma_addr_t img_iova, spill_iova;
	size_t spill_len;
	u32 k, seq, err0, idx, nwords;
	u64 wptr;
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(msr23_run, m, ctx, job, src, dst);

	snprintf(id, sizeof(id), "%.4s %ux%u -> %.4s %ux%u", (char *)&ctx->src.pixelformat,
		 ctx->src.width, ctx->src.height, (char *)&ctx->dst.pixelformat, ctx->dst.width,
		 ctx->dst.height);
	/* Reuse the coherent register image and cacheable shadow across jobs. */
	if (!m->img) {
		m->img = dma_alloc_coherent(m->dev, MSR23_IMG_LEN, &m->img_iova, GFP_KERNEL);
		if (!m->img)
			return -ENOMEM;
		if (!msr23_in_window(m->img_iova, MSR23_IMG_LEN)) {
			dma_free_coherent(m->dev, MSR23_IMG_LEN, m->img, m->img_iova);
			m->img = NULL;
			dev_err_ratelimited(m->dev,
					    "MSR23 job: image buffer is outside the 1 << 40 window\n");
			return -ERANGE;
		}
	}
	if (!m->img_shadow) {
		m->img_shadow = kmalloc(MSR23_IMG_LEN, GFP_KERNEL);
		if (!m->img_shadow)
			return -ENOMEM;
	}
	if (job->film_grain_en &&
	    (job->film_grain.flags & V4L2_AV1_FILM_GRAIN_FLAG_APPLY_GRAIN)) {
		if (!m->fg_scratch) {
			m->fg_scratch = kmalloc_obj(*m->fg_scratch);
			if (!m->fg_scratch)
				return -ENOMEM;
		}
		if (!ctx->fg_cache) {
			ctx->fg_cache = kzalloc_obj(*ctx->fg_cache);
			if (!ctx->fg_cache)
				return -ENOMEM;
		}
	}
	img_iova = m->img_iova;
	img = m->img_shadow;
	memset(img, 0, MSR23_IMG_LEN);
	ret = msr23_build_cached(job, img, &out, ctx->fg_cache, m->fg_scratch);
	if (ret)
		return ret;
	spill_len = (size_t)(out.nc0 + out.nc1) * MSR23_NC_PAGE;
	if (!m->spill || m->spill_len < spill_len) {
		dma_addr_t new_iova;
		void *new_spill;

		new_spill = dma_alloc_coherent(m->dev, spill_len, &new_iova, GFP_KERNEL);
		if (!new_spill)
			return -ENOMEM;
		if (!msr23_in_window(new_iova, spill_len)) {
			dma_free_coherent(m->dev, spill_len, new_spill, new_iova);
			dev_err_ratelimited(m->dev,
					    "MSR23 job: spill buffer is outside the 1 << 40 window\n");
			return -ERANGE;
		}
		if (m->spill)
			dma_free_coherent(m->dev, m->spill_len, m->spill, m->spill_iova);
		m->spill = new_spill;
		m->spill_iova = new_iova;
		m->spill_len = spill_len;
	}
	spill_iova = m->spill_iova;
	if (!msr23_vb_in_window(src) || !msr23_vb_in_window(dst)) {
		dev_err_ratelimited(m->dev, "MSR23 job: a buffer is outside the 1 << 40 window\n");
		return -ERANGE;
	}

	/* NC0 at the start of the spill buffer, NC1 after it */
	msr23_ptr(img, MSR23_PTR_NC0, spill_iova);
	msr23_ptr(img, MSR23_PTR_NC1, spill_iova + (dma_addr_t)out.nc0 * MSR23_NC_PAGE);
	if (ctx->src.pixelformat == V4L2_PIX_FMT_APPLE_L8V0) {
		struct asc_lossless_geom g;
		dma_addr_t base = vb2_dma_contig_plane_dma_addr(src, 0);

		asc_lossless_geom(ctx->src.width, ctx->src.height, &g);
		msr23_ptr(img, MSR23_PTR_SRC(0), base);
		msr23_ptr(img, MSR23_PTR_SRC(1), base + g.c);
		msr23_ptr(img, MSR23_PTR_SRC_META(0), base + g.y_meta);
		msr23_ptr(img, MSR23_PTR_SRC_META(1), base + g.c_meta);
	} else if (sf && sf->interchange) {
		struct asc_interchange_geom g;
		dma_addr_t base = vb2_dma_contig_plane_dma_addr(src, 0);

		asc_interchange_geom(ctx->src.width, ctx->src.height, sf->wide, &g);
		msr23_ptr(img, MSR23_PTR_SRC(0), base);
		msr23_ptr(img, MSR23_PTR_SRC(1), base + g.c);
		msr23_ptr(img, MSR23_PTR_SRC_META(0), base + g.y_meta);
		msr23_ptr(img, MSR23_PTR_SRC_META(1), base + g.c_meta);
	} else {
		for (k = 0; k < out.planes[0]; k++)
			msr23_ptr(img, MSR23_PTR_SRC(k), msr23_plane(&ctx->src, src, k));
	}
	if (ctx->dst.pixelformat == V4L2_PIX_FMT_APPLE_L8V0) {
		struct asc_lossless_geom g;
		dma_addr_t base = vb2_dma_contig_plane_dma_addr(dst, 0);

		asc_lossless_geom(ctx->dst.width, ctx->dst.height, &g);
		msr23_ptr(img, MSR23_PTR_DST(0), base);
		msr23_ptr(img, MSR23_PTR_DST(1), base + g.c);
		msr23_ptr(img, MSR23_PTR_DST_META(0), base + g.y_meta);
		msr23_ptr(img, MSR23_PTR_DST_META(1), base + g.c_meta);
	} else if (df && df->interchange) {
		struct asc_interchange_geom g;
		dma_addr_t base = vb2_dma_contig_plane_dma_addr(dst, 0);

		asc_interchange_geom(ctx->dst.width, ctx->dst.height, df->wide, &g);
		msr23_ptr(img, MSR23_PTR_DST(0), base);
		msr23_ptr(img, MSR23_PTR_DST(1), base + g.c);
		msr23_ptr(img, MSR23_PTR_DST_META(0), base + g.y_meta);
		msr23_ptr(img, MSR23_PTR_DST_META(1), base + g.c_meta);
	} else {
		for (k = 0; k < out.planes[1]; k++)
			msr23_ptr(img, MSR23_PTR_DST(k),
				  msr23_plane(&ctx->dst, dst, k) + out.dst_off[k]);
	}
	/*
	 * Block 0 +0x60 is the frame id too: it must equal the record's word 1
	 * (the tiler refuses a job where they differ).
	 */
	seq = ++m->seq & 0xffffff;
	img[MSR23_FRAME_ID / 4] = seq << 8 | 2;

	/* The record: header, then the block list. */
	rec[0] = MAGIC_FDBE;
	rec[1] = seq << 8 | 2;
	rec[2] = MSR23_HDR2_FW_TILING;
	rec[3] = (2 * MSR23_NBLOCKS) << 16;
	for (k = 0; k < MSR23_NBLOCKS; k++) {
		u32 off = msr23_off(img_iova + msr23_blocks[k].off);

		rec[4 + 2 * k] = (off >> 7) << 8 | msr23_blocks[k].id;
		rec[5 + 2 * k] = msr23_blocks[k].size;
	}
	nwords = ARRAY_SIZE(rec);
	wptr = m->ring_wptr;
	idx = wptr & 0x7fffffff;
	for (k = 0; k < nwords; k++)
		ring[(idx + k) % MSR23_RING_WORDS] = rec[k];

	/* Single sequential copy from cacheable shadow RAM into WC DMA image. */
	memcpy(m->img, img, MSR23_IMG_LEN);
	err0 = m->dart ? readl(m->dart + 0x100) : 0;
	dma_wmb();
	m->ring_wptr = msr23_advance(wptr, nwords, MSR23_RING_WORDS);
	writeq(ktime_get_ns() & 0xffffffff, w4 + MSR23_Q_STAMP);
	writeq(m->ring_wptr, w4 + MSR23_Q_SUBMIT);
	/* around each submission: interrupt acknowledge/unmask */
	writel(0x80000000, w5 + 0x100170);
	writel(1, w5 + 0x100178);
	writel(0x80000000, w5 + 0x100178);

	ret = msr23_wait_job(m);
	if (ret) {
		dev_err(m->dev,
			"MSR23 job %s seq %u: no status in 1 s (submit %#llx, firmware took %#llx, status %#llx/%#llx, dart error %#x, magic %#x)\n",
			id, seq, m->ring_wptr, readq(w4 + MSR23_Q_SUB_DONE),
			readq(w4 + MSR23_Q_STS_WRITE), m->sts_rptr,
			m->dart ? readl(m->dart + 0x100) : 0, readl(w5 + MSR23_DRAM_MAGIC));
		msr23_log_tail(m, "job");
		/*
		 * The firmware may still be working on this job and DMA into its buffers later:
		 * keep them (leak them) and take the core out of service, so no further job reaches
		 * it until a resume restarts it.
		 */
		m->started = false;
		m->img = NULL;
		m->spill = NULL;
		m->spill_len = 0;
		m->last_hw_us = 0;
		dev_err(m->dev,
			"MSR23: job timed out; core out of service, job buffers kept (leaked) until reboot\n");
		return ret;
	}
	for (k = 0; k < MSR23_STS_ENTRY; k++)
		st[k] = readl(w5 + MSR23_STS_BASE +
			      4 * (((m->sts_rptr & 0x7fffffff) + k) % MSR23_STS_WORDS));
	m->sts_rptr = msr23_advance(m->sts_rptr, MSR23_STS_ENTRY, MSR23_STS_WORDS);
	writeq(m->sts_rptr, w4 + MSR23_Q_STS_READ);
	if (m->dart && readl(m->dart + 0x100) != err0) {
		dev_err(m->dev, "MSR23 job %s: DART error %#x\n", id, readl(m->dart + 0x100));
		return -EIO;
	}
	if ((st[1] & 0xffffff00) != (seq << 8)) {
		/*
		 * The firmware is out of step: after a job it aborted, every later
		 * status entry was the previous one or zeros and the outputs were
		 * untouched. It may still own this job's buffers: keep them, as on a
		 * timeout, and take the core out of service rather than return
		 * empty frames as done.
		 */
		dev_err(m->dev,
			"MSR23 job %s: status entry %08x %08x %08x %08x is not for seq %u; core out of service\n",
			id, st[0], st[1], st[2], st[3], seq);
		msr23_log_tail(m, "job");
		m->started = false;
		m->img = NULL;
		m->spill = NULL;
		m->spill_len = 0;
		m->last_hw_us = 0;
		return -EIO;
	}
	if (st[0] != MSR23_STS_OK0 || st[2] != MSR23_STS_OK2) {
		/*
		 * Every completed job ends 00140007 <seq> 00000200. A job the
		 * engine aborted ended 0015000f <seq> 00001201, and the firmware
		 * wrote no status entry after it.
		 */
		dev_err(m->dev,
			"MSR23 job %s seq %u: error status %08x %08x %08x %08x; core out of service\n",
			id, seq, st[0], st[1], st[2], st[3]);
		msr23_log_tail(m, "job");
		m->started = false;
		return -EIO;
	}
	dev_dbg(m->dev, "MSR23 job %s seq %u done (NC %u + %u pages)\n", id, seq,
		out.nc0, out.nc1);
	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(msr23_run);

/*
 * On T6050 the ASE core domain does not always come back after a power-off, and
 * the job that needed it ends with an error. Why is not known. So let a job
 * switch it on once, and off again only for a system sleep, for unbind, or to
 * restart a core that failed.
 */
static void msr23_hold(struct msr23 *m)
{
	if (m->asc->variant->stay_on && !m->held) {
		pm_runtime_get_noresume(m->dev);
		m->held = true;
	}
}

static void msr23_unhold(struct msr23 *m)
{
	if (m->held) {
		m->held = false;
		pm_runtime_put_noidle(m->dev);
	}
}

static void msr23_work(struct work_struct *work)
{
	struct msr23 *m = container_of(work, struct msr23, work);
	struct apple_scaler_ctx *ctx = m->ctx;
	struct vb2_v4l2_buffer *src, *dst;
	bool powered_off = true, perf_held = false;
	int ret;

	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	dst = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);
	if (!src || !dst) {
		ret = -EINVAL;
		goto finish;
	}

	ret = pm_runtime_resume_and_get(m->dev);
	if (ret < 0) {
		struct media_request *req = src->vb2_buf.req_obj.req;

		if (req)
			v4l2_ctrl_request_complete(req, &ctx->hdl);
		goto finish;
	}
	powered_off = false;

	if (!m->started) {
		struct media_request *req = src->vb2_buf.req_obj.req;

		if (req)
			v4l2_ctrl_request_complete(req, &ctx->hdl);
		ret = -EIO;	/* the core did not come back (resume): fail, never touch it */
		goto put_suspend;
	}

	{
		struct media_request *req = src->vb2_buf.req_obj.req;
		struct msr23_job job;

		if (m->asc->perf_dev &&
		    pm_runtime_resume_and_get(m->asc->perf_dev) >= 0)
			perf_held = true;
		/* a request's controls apply to this job only */
		ret = msr23_prepare_job(ctx, req, &job);
		if (ret)
			dev_warn_ratelimited(m->dev,
					     "MSR23 job %.4s %ux%u -> %.4s %ux%u: not supported\n",
					     (char *)&ctx->src.pixelformat, ctx->src.width,
					     ctx->src.height, (char *)&ctx->dst.pixelformat,
					     ctx->dst.width, ctx->dst.height);
		else
			ret = msr23_run(m, ctx, &job, &src->vb2_buf, &dst->vb2_buf);
		if (perf_held) {
			pm_runtime_mark_last_busy(m->asc->perf_dev);
			pm_runtime_put_autosuspend(m->asc->perf_dev);
		}
	}
	if (!m->started) {
put_suspend:
		/*
		 * Core is out of service (restart failed or job aborted/timed out):
		 * power off synchronously before handing buffers back.
		 */
		msr23_unhold(m);
		pm_runtime_put_sync_suspend(m->dev);
		powered_off = true;
	} else {
		msr23_hold(m);
		pm_runtime_mark_last_busy(m->dev);
	}

finish:
	m->ctx = NULL;
	asc_complete(m->asc, ctx, ret, powered_off);
}

static void msr23_flush_work(struct msr23 *m)
{
	flush_work(&m->work);
}

/*
 * After power-off (runtime suspend or system sleep): start the core again from
 * what the SRAM holds, re-uploading a cached disk image only if the core is
 * cold and SRAM lost its copy.
 */
VISIBLE_IF_KUNIT void msr23_restart(struct msr23 *m)
{
	u32 vec[2];

	KUNIT_STATIC_STUB_REDIRECT(msr23_restart, m);
	memcpy_fromio(vec, m->w[5], sizeof(vec));
	if (!msr23_text_valid(vec)) {
		u32 state = readl(m->w[0] + MSR23_FW_STATE);
		u32 magic = readl(m->w[5] + MSR23_DRAM_MAGIC);

		if (!m->fw_data || state || magic ||
		    msr23_s1_buf(m, m->fw_data, m->fw_size)) {
			dev_warn_ratelimited(m->dev,
					     "MSR23: resumed with no image in the SRAM (SP %#x): the core stays down\n",
					     vec[0]);
			m->started = false;
			return;
		}
	}
	if (msr23_s2(m) || msr23_s3(m)) {
		dev_warn_ratelimited(m->dev, "MSR23: restart after resume failed\n");
		m->started = false;
		return;
	}
	m->ring_wptr = readq(m->w[4] + MSR23_Q_SUBMIT);
	m->sts_rptr = readq(m->w[4] + MSR23_Q_STS_READ);
	m->seq = 0;
	m->last_hw_us = 0;
	dev_dbg(m->dev, "MSR23: restarted after resume (submit %#llx, status %#llx)\n",
		m->ring_wptr, m->sts_rptr);
}
EXPORT_SYMBOL_IF_KUNIT(msr23_restart);

/*
 * Hold the core before its power goes off. MSR23_CPU_START keeps its value
 * across a power-off: a core that is left running can start again by itself
 * when the power returns, before msr23_s2() has prepared the engine. Then its
 * power domain may not come up, or the engine reset in msr23_s2() hangs the
 * whole machine.
 */
static void msr23_runtime_suspend(struct msr23 *m)
{
	writel(MSR23_CPU_HOLD, m->w[5] + MSR23_CPU_START);
	/* The write has to arrive before the power domains go off. */
	(void)readl(m->w[5] + MSR23_CPU_START);
	m->started = false;
}

static void msr23_runtime_resume(struct msr23 *m)
{
	if (m->probed)
		msr23_restart(m);
}

static void msr23_device_run(struct apple_scaler *asc, struct apple_scaler_ctx *ctx)
{
	asc->msr->ctx = ctx;
	queue_work(system_dfl_wq, &asc->msr->work);
}

static void asc_rpm_dont_use_autosuspend(void *data)
{
	pm_runtime_dont_use_autosuspend(data);
}

static int asc_init_m2m(struct apple_scaler *asc);
static int asc_register_video(struct apple_scaler *asc);

static int asc_v23_probe(struct apple_scaler *asc, struct platform_device *pdev)
{
	struct device *dev = asc->dev;
	const struct firmware *fw = NULL;
	struct msr23 *m;
	unsigned int i;
	int ret, have;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	m->dev = dev;
	m->asc = asc;
	asc->msr = m;
	INIT_WORK(&m->work, msr23_work);
	/* LIFO devm order: cancel work first, then free cached job DMA buffers. */
	ret = devm_add_action_or_reset(dev, msr23_free_job_bufs, m);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(dev, msr23_cancel_work, m);
	if (ret)
		return ret;
	/* On MSR26 (T8152), reg[8] is PMGR; map reg[0..7] and only mailbox #10 of reg[11]. */
	for (i = 0; i < (asc->variant->postoffice_mbox ? 8 : ARRAY_SIZE(m->w)); i++) {
		struct resource *res = platform_get_resource(pdev, IORESOURCE_MEM, i);

		if (!res)
			return dev_err_probe(dev, -EINVAL, "MSR23: no reg[%u]\n", i);
		/* reg[1] and reg[8] are the same window: map without claiming. */
		m->w[i] = devm_ioremap(dev, res->start, resource_size(res));
		if (!m->w[i])
			return -ENOMEM;
		if (i == 5)
			m->w5_phys = res->start;
	}
	if (asc->variant->postoffice_mbox) {
		struct resource *po_res = platform_get_resource(pdev, IORESOURCE_MEM, 11);

		if (!po_res || resource_size(po_res) < MSR26_SOC_PO_OFF + MSR26_SOC_PO_SIZE)
			return dev_err_probe(dev, -EINVAL, "MSR26: no PostOffice reg[11]\n");
		m->po = devm_ioremap(dev, po_res->start + MSR26_SOC_PO_OFF, MSR26_SOC_PO_SIZE);
		if (!m->po)
			return -ENOMEM;
	}
	{
		struct device_node *dn = of_parse_phandle(dev->of_node, "iommus", 0);
		struct resource dr;

		if (dn && !of_address_to_resource(dn, 0, &dr))
			m->dart = devm_ioremap(dev, dr.start, 0x2000);
		of_node_put(dn);
	}
	/*
	 * Every address a job holds is an offset in the DART window at 1 << 40
	 * (dart +0x308 = 0x10000000), and block words keep offset >> 7 in 24
	 * bits: top-down IOVA allocation below this limit lands in
	 * [1 << 40, 1 << 40 + 2 GiB).
	 */
	ret = dma_set_mask_and_coherent(dev, MSR23_WIN + MSR23_WIN_SPAN - 1);
	if (ret)
		return ret;
	pm_runtime_set_autosuspend_delay(dev, MSR23_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret) {
		pm_runtime_dont_use_autosuspend(dev);
		return ret;
	}
	ret = devm_add_action_or_reset(dev, asc_rpm_dont_use_autosuspend, dev);
	if (ret)
		return ret;
	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		return dev_err_probe(dev, ret, "MSR23: failed to power up\n");

	if (firmware_request_nowarn(&fw, m->asc->variant->fw_name, dev))
		fw = NULL;
	dev_dbg(dev, "MSR23: version %#x, %s %s\n", readl(m->w[0]), m->asc->variant->fw_name,
		fw ? "loaded" : "not found");

	msr23_dart(m, "S0");
	have = msr23_s0(m, fw);
	if (have < 0) {
		ret = have;
		goto out_put;
	}
	if (!have) {
		u32 state = readl(m->w[0] + MSR23_FW_STATE);
		u32 magic = readl(m->w[5] + MSR23_DRAM_MAGIC);

		/*
		 * Never write the SRAM under a core that has run since power-up:
		 * an upload after a module reload (state 2, magic "ABRT") hung
		 * the machine. Only a cold core (state 0, no magic) can take an
		 * image.
		 */
		if (state || magic) {
			dev_warn(dev,
				 "MSR23: the core has run (state %#x magic %#x), not uploading; starting what the SRAM holds\n",
				 state, magic);
			goto start;
		}
		if (!fw) {
			dev_err(dev, "MSR23: the SRAM holds no image and %s is missing\n",
				m->asc->variant->fw_name);
			ret = -ENOENT;
			goto out_put;
		}
		ret = msr23_s1_buf(m, fw->data, fw->size);
		if (ret)
			goto out_put;
		m->fw_data = devm_kmemdup(dev, fw->data, fw->size, GFP_KERNEL);
		if (!m->fw_data) {
			ret = -ENOMEM;
			goto out_put;
		}
		m->fw_size = fw->size;
	}

start:
	ret = msr23_s2(m);
	if (ret)
		goto out_put;
	ret = msr23_s3(m);
	if (ret)
		dev_warn(dev, "MSR23: init incomplete (%d)\n", ret);
	release_firmware(fw);
	if (!m->started || !m->window) {
		dev_warn(dev,
			 "MSR23: firmware core up but not ready (started %d, window %d): no job path\n",
			 m->started, m->window);
		pm_runtime_put_sync_suspend(dev);
		return 0;
	}
	m->ring_wptr = readq(m->w[4] + MSR23_Q_SUBMIT);
	m->sts_rptr = readq(m->w[4] + MSR23_Q_STS_READ);
	dev_dbg(dev,
		"MSR23 queues: submit %#llx (firmware took %#llx), status read %#llx (firmware wrote %#llx)\n",
		m->ring_wptr, readq(m->w[4] + MSR23_Q_SUB_DONE), m->sts_rptr,
		readq(m->w[4] + MSR23_Q_STS_WRITE));
	m->probed = true;
	ret = asc_init_m2m(asc);
	if (ret)
		goto put;
	ret = asc_register_video(asc);
	if (ret)
		goto put;
	dev_info(dev, "MSR23: job path up: %s\n", video_device_node_name(&asc->vdev));
	/*
	 * Drop probe's runtime-PM reference so the scaler and ASE core power
	 * domains gate off at idle; asc_runtime_resume() restarts the core on
	 * demand for the next job. Not before the nodes are registered: adding
	 * the media node resumes this device, its parent, and an ASE core that
	 * went off less than about 0.2 ms ago does not come up again.
	 */
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return 0;

out_put:
	release_firmware(fw);
put:
	pm_runtime_put_sync_suspend(dev);
	return ret;
}

/* The last reference: unbind's, or an open file's on the video node. */
VISIBLE_IF_KUNIT void asc_free(struct v4l2_device *v4l2_dev)
{
	struct apple_scaler *asc = container_of(v4l2_dev, struct apple_scaler, v4l2_dev);

	KUNIT_STATIC_STUB_REDIRECT(asc_free, v4l2_dev);
	if (asc->m2m_dev)
		v4l2_m2m_release(asc->m2m_dev);
	if (asc->v4l2_dev.mdev)
		media_device_cleanup(asc->v4l2_dev.mdev);
	kfree(asc);
}
EXPORT_SYMBOL_IF_KUNIT(asc_free);

VISIBLE_IF_KUNIT void asc_cleanup(void *data)
{
	struct apple_scaler *asc = data;

	cancel_delayed_work_sync(&asc->watchdog);
	v4l2_device_unregister(&asc->v4l2_dev);
	v4l2_device_put(&asc->v4l2_dev);
}
EXPORT_SYMBOL_IF_KUNIT(asc_cleanup);

/*
 * Stop new opens and ioctls, drain any live job, cancel pending work, and
 * mask the direct-MMIO IRQ before devres teardown frees the IRQ, MMIO
 * windows, and power domains. Any file still open keeps asc and m2m_dev
 * alive via v4l2_dev until its final release.
 */
VISIBLE_IF_KUNIT void asc_unbind(struct apple_scaler *asc)
{
	video_unregister_device(&asc->vdev);
	if (asc->mc_registered) {
		media_device_unregister(&asc->mdev);
		v4l2_m2m_unregister_media_controller(asc->m2m_dev);
	}
	/* Ioctls and asc_release() take asc->lock; fence them and drain any live job. */
	mutex_lock(&asc->lock);
	if (asc->m2m_dev)
		v4l2_m2m_suspend(asc->m2m_dev);
	mutex_unlock(&asc->lock);
	cancel_delayed_work_sync(&asc->watchdog);
	if (asc->msr) {
		cancel_work_sync(&asc->msr->work);
		msr23_unhold(asc->msr);
		pm_runtime_dont_use_autosuspend(asc->dev);
		pm_runtime_suspend(asc->dev);
	}
	if (!asc->variant->fw_fronted && asc->irq > 0) {
		asc_disable_irq(asc);
		asc->irq = 0;
	}
	if (asc->perf_dev)
		pm_runtime_suspend(asc->perf_dev);
}
EXPORT_SYMBOL_IF_KUNIT(asc_unbind);

static int asc_init_m2m(struct apple_scaler *asc)
{
	asc->m2m_dev = v4l2_m2m_init(&asc_m2m_ops);
	if (IS_ERR(asc->m2m_dev)) {
		int ret = PTR_ERR(asc->m2m_dev);

		asc->m2m_dev = NULL;
		return ret;
	}
	return 0;
}

static const struct media_device_ops asc_mdev_ops = {
	.req_validate = vb2_request_validate,
	.req_queue = v4l2_m2m_request_queue,
};

/* MSR23: the media device that takes the requests; released by asc_free() */
static void asc_init_mdev(struct apple_scaler *asc)
{
	asc->mdev.dev = asc->dev;
	strscpy(asc->mdev.model, ASC_NAME, sizeof(asc->mdev.model));
	asc->mdev.ops = &asc_mdev_ops;
	media_device_init(&asc->mdev);
	asc->v4l2_dev.mdev = &asc->mdev;
}

static int asc_register_mc(struct apple_scaler *asc)
{
	int ret;

	ret = v4l2_m2m_register_media_controller(asc->m2m_dev, &asc->vdev,
						 MEDIA_ENT_F_PROC_VIDEO_SCALER);
	if (ret)
		return ret;
	ret = media_device_register(&asc->mdev);
	if (ret) {
		v4l2_m2m_unregister_media_controller(asc->m2m_dev);
		return ret;
	}
	asc->mc_registered = true;
	return 0;
}

static int asc_register_video(struct apple_scaler *asc)
{
	struct video_device *vdev = &asc->vdev;
	int ret;

	strscpy(vdev->name, ASC_NAME, sizeof(vdev->name));
	vdev->fops = &asc_fops;
	vdev->ioctl_ops = &asc_ioctl_ops;
	vdev->release = video_device_release_empty;
	vdev->lock = &asc->lock;
	vdev->v4l2_dev = &asc->v4l2_dev;
	vdev->vfl_dir = VFL_DIR_M2M;
	vdev->device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	video_set_drvdata(vdev, asc);
	if (asc->variant->fw_fronted)
		asc_init_mdev(asc);
	ret = video_register_device(vdev, VFL_TYPE_VIDEO, APPLE_M2M_VIDEO_NR);
	if (ret || !asc->variant->fw_fronted)
		return ret;
	ret = asc_register_mc(asc);
	if (ret)
		video_unregister_device(vdev);
	return ret;
}

static void asc_put_device(void *dev)
{
	put_device(dev);
}

static void asc_detach_perf(void *data)
{
	struct apple_scaler *asc = data;
	struct device *perf_dev = asc->perf_dev;

	if (!perf_dev)
		return;
	asc->perf_dev = NULL;
	pm_runtime_dont_use_autosuspend(perf_dev);
	pm_runtime_suspend(perf_dev);
	dev_pm_domain_detach(perf_dev, false);
}

struct asc_ase_pd {
	struct notifier_block nb;
	ktime_t off_at;		/* boot time the domain last went off, 0: not seen */
};

/* What is left at @now of the minimum off time of a domain that went off at @off_at. */
VISIBLE_IF_KUNIT unsigned int asc_ase_off_left_us(ktime_t off_at, ktime_t now)
{
	s64 off_us = ktime_us_delta(now, off_at);

	if (!off_at || off_us >= ASC_ASE_MIN_OFF_US)
		return 0;
	return ASC_ASE_MIN_OFF_US - off_us;
}
EXPORT_SYMBOL_IF_KUNIT(asc_ase_off_left_us);

/*
 * genpd calls this under the domain's spinlock: nothing that sleeps. It waits
 * only when the engine is needed again right after it went off, as by the job
 * queued behind one that failed. A failed power-on ends with GENPD_NOTIFY_OFF
 * as well, which keeps the next attempt away from its rollback.
 */
static int asc_ase_power_event(struct notifier_block *nb, unsigned long action, void *data)
{
	struct asc_ase_pd *ase = container_of(nb, struct asc_ase_pd, nb);

	if (action == GENPD_NOTIFY_OFF)
		ase->off_at = ktime_get_boottime();
	else if (action == GENPD_NOTIFY_PRE_ON)
		udelay(asc_ase_off_left_us(ase->off_at, ktime_get_boottime()));
	return NOTIFY_OK;
}

static void asc_unwatch_ase(void *ase_dev)
{
	dev_pm_genpd_remove_notifier(ase_dev);
}

/*
 * Runtime PM turns the domains on before it calls asc_runtime_resume(), so the
 * minimum off time has to be kept from within genpd.
 */
VISIBLE_IF_KUNIT int asc_watch_ase(struct device *dev, struct device *ase_dev)
{
	struct asc_ase_pd *ase;
	int ret;

	ase = devm_kzalloc(dev, sizeof(*ase), GFP_KERNEL);
	if (!ase)
		return -ENOMEM;
	ase->nb.notifier_call = asc_ase_power_event;
	ret = dev_pm_genpd_add_notifier(ase_dev, &ase->nb);
	if (ret)
		return dev_err_probe(dev, ret, "failed to watch the ASE core domain\n");
	return devm_add_action_or_reset(dev, asc_unwatch_ase, ase_dev);
}
EXPORT_SYMBOL_IF_KUNIT(asc_watch_ase);

static int asc_attach_power_domains(struct apple_scaler *asc)
{
	struct device *dev = asc->dev;
	int num_pds, perf_idx, ret;

	/*
	 * MSR-V and the ASE core domain below it; link both so they are on
	 * exactly while the engine is runtime-active. When a firmware-fronted
	 * scaler also declares an optional "perf" domain (PMP performance
	 * floor), attach only the functional domains to dev and manage "perf"
	 * separately per job so idle does not pin the SoC rail high.
	 */
	num_pds = of_count_phandle_with_args(dev->of_node, "power-domains",
					     "#power-domain-cells");
	if (num_pds <= 1) {
		if (!dev->pm_domain)
			return dev_err_probe(dev, -ENODEV, "requires a power domain\n");
		return 0;
	}

	perf_idx = asc->variant->fw_fronted ?
		of_property_match_string(dev->of_node, "power-domain-names", "perf") : -1;
	if (perf_idx >= 0) {
		static const char *const func_pd_names[] = { "msr", "ase" };
		static const struct dev_pm_domain_attach_data func_pd_data = {
			.pd_names = func_pd_names,
			.num_pd_names = ARRAY_SIZE(func_pd_names),
			.pd_flags = PD_FLAG_DEV_LINK_ON,
		};
		struct device *perf_dev;

		ret = devm_pm_domain_attach_list(dev, &func_pd_data, &asc->pd_list);
		if (ret < 0)
			return dev_err_probe(dev, ret,
					     "failed to attach functional power domains\n");
		ret = asc_watch_ase(dev, asc->pd_list->pd_devs[ASC_PD_ASE]);
		if (ret)
			return ret;
		perf_dev = dev_pm_domain_attach_by_id(dev, perf_idx);
		if (IS_ERR(perf_dev))
			return dev_err_probe(dev, PTR_ERR(perf_dev),
					     "failed to attach perf power domain\n");
		if (perf_dev) {
			pm_runtime_set_autosuspend_delay(perf_dev, 100);
			pm_runtime_use_autosuspend(perf_dev);
			asc->perf_dev = perf_dev;
			ret = devm_add_action_or_reset(dev, asc_detach_perf, asc);
			if (ret)
				return ret;
		}
		return 0;
	}

	{
		static const struct dev_pm_domain_attach_data pd_data = {
			.pd_flags = PD_FLAG_DEV_LINK_ON,
		};

		ret = devm_pm_domain_attach_list(dev, &pd_data, &asc->pd_list);
		if (ret < 0)
			return dev_err_probe(dev, ret, "failed to attach power domains\n");
	}
	if (asc->variant->fw_fronted)
		return asc_watch_ase(dev, asc->pd_list->pd_devs[ASC_PD_ASE]);
	return 0;
}

static int asc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_scaler *asc;
	struct resource *res;
	int ret;

	/* Open files can outlive unbind; asc_free() releases this. */
	asc = kzalloc_obj(*asc);
	if (!asc)
		return -ENOMEM;
	asc->dev = dev;
	mutex_init(&asc->lock);
	spin_lock_init(&asc->hw_lock);
	INIT_DELAYED_WORK(&asc->watchdog, asc_watchdog);
	asc->need_init = true;
	platform_set_drvdata(pdev, asc);
	ret = v4l2_device_register(dev, &asc->v4l2_dev);
	if (ret) {
		kfree(asc);
		return ret;
	}
	asc->v4l2_dev.release = asc_free;
	ret = devm_add_action_or_reset(dev, asc_cleanup, asc);
	if (ret)
		return ret;

	asc->variant = of_device_get_match_data(dev);
	if (!asc->variant)
		return -ENODEV;

	if (!device_iommu_mapped(dev))
		return dev_err_probe(dev, -ENODEV, "no IOMMU\n");

	ret = asc_attach_power_domains(asc);
	if (ret)
		return ret;

	if (!platform_get_resource(pdev, IORESOURCE_MEM, asc->variant->num_reg - 1))
		return dev_err_probe(dev, -EINVAL, "expected %u register ranges\n",
				     asc->variant->num_reg);
	if (asc->variant->fw_fronted)
		return asc_v23_probe(asc, pdev);
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (resource_size(res) < ASC_MIN_REG_SIZE)
		return dev_err_probe(dev, -EINVAL, "MSR aperture too small\n");
	asc->regs = devm_ioremap_resource(dev, res);
	if (IS_ERR(asc->regs))
		return PTR_ERR(asc->regs);
	asc->regs_size = resource_size(res);

	asc->rst = devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(asc->rst))
		return dev_err_probe(dev, PTR_ERR(asc->rst), "failed to get reset\n");
	if (asc->rst) {
		struct of_phandle_args iommu_spec;

		if (!of_parse_phandle_with_args(dev->of_node, "iommus", "#iommu-cells", 0,
						&iommu_spec)) {
			struct platform_device *dart_pdev;

			dart_pdev = of_find_device_by_node(iommu_spec.np);
			of_node_put(iommu_spec.np);
			if (dart_pdev) {
				asc->dart = &dart_pdev->dev;
				ret = devm_add_action_or_reset(dev, asc_put_device, asc->dart);
				if (ret)
					return ret;
			}
		}
		if (!asc->dart)
			dev_warn(dev, "no DART device for PMGR reset recovery\n");
	}

	ret = dma_set_mask_and_coherent(dev,
					asc->variant->msr10 ? DMA_BIT_MASK(32) : DMA_BIT_MASK(64));
	if (ret)
		return ret;

	pm_runtime_set_autosuspend_delay(dev, 100);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = asc_identify(asc);
	if (ret)
		return ret;

	/* Interrupt 0 is the MSR (completion/error); 1 is the PIODMA engine. */
	asc->irq = platform_get_irq(pdev, 0);
	if (asc->irq < 0)
		return asc->irq;

	ret = asc_init_m2m(asc);
	if (ret)
		return ret;

	/*
	 * Request the IRQ after asc_cleanup() and v4l2_m2m_init() so devm LIFO
	 * teardown frees and synchronizes the handler before the watchdog is
	 * cancelled and the last reference can release m2m_dev.
	 */
	ret = devm_request_threaded_irq(dev, asc->irq, NULL, asc_irq, IRQF_ONESHOT,
					dev_name(dev), asc);
	if (ret)
		return ret;

	ret = asc_register_video(asc);
	if (!ret)
		device_enable_async_suspend(dev);
	return ret;
}

static void asc_remove(struct platform_device *pdev)
{
	asc_unbind(platform_get_drvdata(pdev));
}

#if IS_ENABLED(CONFIG_KUNIT)
static const struct apple_scaler_variant asc_kunit_mmio_variant = {
	.hw_version = 12,
	.num_reg = 3,
};

static const struct apple_scaler_variant asc_kunit_fw_variant = {
	.hw_version = 23,
	.num_reg = 10,
	.msr20 = true,
	.fw_fronted = true,
};

static const struct apple_scaler_variant asc_kunit_stay_on_variant = {
	.hw_version = 24,
	.num_reg = 10,
	.msr20 = true,
	.fw_fronted = true,
	.stay_on = true,
};

void asc_kunit_stay_on(struct apple_scaler *asc)
{
	asc->variant = &asc_kunit_stay_on_variant;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_stay_on);

struct apple_scaler *asc_kunit_alloc_dev(struct device *dev,
					 struct v4l2_m2m_dev *m2m_dev,
					 bool fw_fronted, void __iomem *regs,
					 resource_size_t regs_size)
{
	struct apple_scaler *asc;

	asc = kzalloc_obj(*asc);
	if (!asc)
		return NULL;
	asc->dev = dev;
	asc->variant = fw_fronted ? &asc_kunit_fw_variant : &asc_kunit_mmio_variant;
	asc->m2m_dev = m2m_dev;
	asc->regs = regs;
	asc->regs_size = regs_size;
	asc->irq = fw_fronted ? 0 : 42;
	mutex_init(&asc->lock);
	spin_lock_init(&asc->hw_lock);
	INIT_DELAYED_WORK(&asc->watchdog, asc_watchdog);
	dev_set_drvdata(dev, asc);
	return asc;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_alloc_dev);

void asc_kunit_free_dev(struct apple_scaler *asc)
{
	cancel_delayed_work_sync(&asc->watchdog);
	if (asc->msr)
		cancel_work_sync(&asc->msr->work);
	if (asc->dev)
		dev_set_drvdata(asc->dev, NULL);
	kfree(asc);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_free_dev);

struct v4l2_device *asc_kunit_v4l2_dev(struct apple_scaler *asc)
{
	return &asc->v4l2_dev;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_v4l2_dev);

struct mutex *asc_kunit_lock(struct apple_scaler *asc)
{
	return &asc->lock;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_lock);

struct work_struct *asc_kunit_attach_msr23(struct apple_scaler *asc)
{
	struct msr23 *m;
	void *core;

	m = devm_kzalloc(asc->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return NULL;
	/* Plain memory in place of the core's registers, for msr23_runtime_suspend(). */
	core = devm_kzalloc(asc->dev, MSR23_CPU_START + sizeof(u32), GFP_KERNEL);
	if (!core)
		return NULL;
	m->w[5] = (void __iomem __force *)core;
	m->dev = asc->dev;
	m->asc = asc;
	INIT_WORK(&m->work, msr23_work);
	asc->msr = m;
	return &m->work;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_attach_msr23);

struct apple_scaler_ctx *asc_kunit_alloc_ctx(struct apple_scaler *asc,
					     struct v4l2_m2m_ctx *m2m_ctx)
{
	struct apple_scaler_ctx *ctx;

	ctx = devm_kzalloc(asc->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return NULL;
	ctx->asc = asc;
	spin_lock_init(&ctx->sel_lock);
	ctx->fh.m2m_ctx = m2m_ctx;
	ctx->src.width = 640;
	ctx->src.height = 480;
	ctx->src.pixelformat = V4L2_PIX_FMT_ABGR32;
	asc_fill(asc, &ctx->src, NULL, V4L2_PIX_FMT_ABGR32);
	ctx->dst.width = 640;
	ctx->dst.height = 480;
	ctx->dst.pixelformat = V4L2_PIX_FMT_ABGR32;
	asc_fill(asc, &ctx->dst, &ctx->src, V4L2_PIX_FMT_ABGR32);
	ctx->crop = asc_full_rect(&ctx->src);
	ctx->compose = asc_full_rect(&ctx->dst);
	return ctx;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_alloc_ctx);

int asc_kunit_g_selection(struct apple_scaler_ctx *ctx, struct v4l2_selection *s)
{
	return asc_g_selection_ctx(ctx, s);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_g_selection);

int asc_kunit_s_selection(struct apple_scaler_ctx *ctx, struct v4l2_selection *s)
{
	return asc_s_selection_ctx(ctx, s);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_s_selection);

int asc_kunit_s_fmt_out(struct apple_scaler_ctx *ctx, struct v4l2_format *f)
{
	return asc_s_fmt_out_ctx(ctx, f);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_s_fmt_out);

int asc_kunit_s_fmt_cap(struct apple_scaler_ctx *ctx, struct v4l2_format *f)
{
	return asc_s_fmt_cap_ctx(ctx, f);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_s_fmt_cap);

int asc_kunit_image(struct asc_image *img, const struct v4l2_pix_format_mplane *pix,
		    struct vb2_buffer *vb, const struct v4l2_rect *rect, bool is_dst)
{
	return asc_image(img, pix, vb, rect, is_dst);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_image);

struct v4l2_pix_format_mplane *asc_kunit_q_fmt(struct apple_scaler_ctx *ctx, u32 type)
{
	return asc_q_fmt(ctx, type);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_q_fmt);

void asc_kunit_set_active(struct apple_scaler *asc, struct apple_scaler_ctx *ctx)
{
	unsigned long flags;

	spin_lock_irqsave(&asc->hw_lock, flags);
	asc->active = ctx;
	spin_unlock_irqrestore(&asc->hw_lock, flags);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_set_active);

struct apple_scaler_ctx *asc_kunit_get_active(struct apple_scaler *asc)
{
	struct apple_scaler_ctx *ctx;
	unsigned long flags;

	spin_lock_irqsave(&asc->hw_lock, flags);
	ctx = asc->active;
	spin_unlock_irqrestore(&asc->hw_lock, flags);
	return ctx;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_get_active);

struct apple_scaler_ctx *asc_kunit_active_unlocked(struct apple_scaler *asc)
{
	return READ_ONCE(asc->active);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_active_unlocked);

struct delayed_work *asc_kunit_watchdog(struct apple_scaler *asc)
{
	return &asc->watchdog;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_watchdog);

void asc_kunit_device_run(struct apple_scaler_ctx *ctx)
{
	asc_device_run(ctx);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_device_run);

irqreturn_t asc_kunit_irq(struct apple_scaler *asc)
{
	return asc_irq(asc->irq, asc);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_irq);

void asc_kunit_run_watchdog(struct apple_scaler *asc)
{
	cancel_delayed_work_sync(&asc->watchdog);
	asc_watchdog(&asc->watchdog.work);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_run_watchdog);

struct v4l2_ctrl_handler *asc_kunit_init_ctrls(struct apple_scaler_ctx *ctx)
{
	int ret;

	ret = asc_ctrls_init(ctx);
	if (ret)
		return ERR_PTR(ret);
	return &ctx->hdl;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_init_ctrls);

struct v4l2_ctrl_handler *asc_kunit_init_msr23_ctx(struct apple_scaler_ctx *ctx)
{
	int ret;

	ctx->src.width = 1920;
	ctx->src.height = 1080;
	ctx->src.pixelformat = V4L2_PIX_FMT_NV12;
	asc_fill(ctx->asc, &ctx->src, NULL, V4L2_PIX_FMT_NV12);
	ctx->dst.width = 1920;
	ctx->dst.height = 1080;
	ctx->dst.pixelformat = V4L2_PIX_FMT_NV12;
	asc_fill(ctx->asc, &ctx->dst, &ctx->src, V4L2_PIX_FMT_NV12);
	ret = asc_ctrls_init(ctx);
	if (ret)
		return ERR_PTR(ret);
	return &ctx->hdl;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_init_msr23_ctx);

void asc_kunit_free_ctrls(struct apple_scaler_ctx *ctx)
{
	v4l2_ctrl_handler_free(&ctx->hdl);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_free_ctrls);

const struct asc_reg *asc_kunit_writes(struct apple_scaler *asc)
{
	return asc->writes;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_writes);

int asc_kunit_msr23_prepare_job(struct apple_scaler_ctx *ctx,
				struct media_request *req,
				struct msr23_job *job)
{
	return msr23_prepare_job(ctx, req, job);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_msr23_prepare_job);

void asc_kunit_msr23_set_state(struct apple_scaler *asc, bool probed, bool started)
{
	if (!asc->msr)
		return;
	/* As msr23_s2() leaves it, also when the core then does not answer. */
	writel(0, asc->msr->w[5] + MSR23_CPU_START);
	asc->msr->probed = probed;
	asc->msr->started = started;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_msr23_set_state);

bool asc_kunit_msr23_started(struct apple_scaler *asc)
{
	return asc->msr && asc->msr->started;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_msr23_started);

bool asc_kunit_msr23_held(struct apple_scaler *asc)
{
	return readl(asc->msr->w[5] + MSR23_CPU_START) == MSR23_CPU_HOLD;
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_msr23_held);

void asc_kunit_msr23_run_work(struct apple_scaler *asc, struct apple_scaler_ctx *ctx)
{
	asc->msr->ctx = ctx;
	msr23_work(&asc->msr->work);
}
EXPORT_SYMBOL_IF_KUNIT(asc_kunit_msr23_run_work);
#endif

/* M1: one engine with no PIODMA-side register range and 32-bit DMA address slots. */
static const struct apple_scaler_variant apple_scaler_t8103 = {
	.hw_version = 10,
	.num_reg = 2,
	.msr10 = true,
};

static const struct apple_scaler_variant apple_scaler_t6000 = {
	.hw_version = 12,
	.num_reg = 3,
};

static const struct apple_scaler_variant apple_scaler_t8112 = {
	.hw_version = 13,
	.num_reg = 3,
};

/* M2 Pro/Max/Ultra: 0x28000 MSR aperture, three register ranges, pre-MSR20 control block. */
static const struct apple_scaler_variant apple_scaler_t6020 = {
	.hw_version = 14,
	.num_reg = 3,
};

/* M3: 0x30000 MSR aperture, three register ranges, pre-MSR20 control block. */
static const struct apple_scaler_variant apple_scaler_t8122 = {
	.hw_version = 16,
	.num_reg = 3,
};

/* M3 Pro/Max/Ultra: 0x30000 MSR aperture, four register ranges, pre-MSR20 control block. */
static const struct apple_scaler_variant apple_scaler_t6030 = {
	.hw_version = 17,
	.num_reg = 4,
};

/* M4: the first engine with the MSR20 control block. */
static const struct apple_scaler_variant apple_scaler_t8132 = {
	.hw_version = 20,
	.num_reg = 4,
	.msr20 = true,
};

static const struct apple_scaler_variant apple_scaler_t6041 = {
	.hw_version = 21,
	.num_reg = 4,
	.msr20 = true,
};

static const struct apple_scaler_variant apple_scaler_t8140 = {
	.hw_version = 22,
	.num_reg = 4,
	.msr20 = true,
};

/* M5: MSR23, firmware-fronted: the driver builds each job and queues it to the firmware. */
static const struct apple_scaler_variant apple_scaler_t8142 = {
	.hw_version = 23,
	.num_reg = 10,
	.msr20 = true,
	.fw_fronted = true,
	.fw_name = "apple/msr-t8142.bin",
	.powerup = msr23_t8142_powerup,
	.num_powerup = ARRAY_SIZE(msr23_t8142_powerup),
};

/*
 * M5 Pro/Max: MSR hardware-version 24, two engines with T8142's register layout
 * and firmware interface. The pre-loaded core starts after T8142's power-up
 * writes, and jobs built for MSR23 run unchanged.
 */
static const struct apple_scaler_variant apple_scaler_t6050 = {
	.hw_version = 24,
	.num_reg = 10,
	.msr20 = true,
	.fw_fronted = true,
	.stay_on = true,
	.fw_name = "apple/msr-t6050.bin",
	.powerup = msr23_t8142_powerup,
	.num_powerup = ARRAY_SIZE(msr23_t8142_powerup),
};

/*
 * M6 (T8152): MSR hardware-version 26, firmware-fronted with a PostOffice
 * mailbox at reg[5] + 0x158000 and MSR26 AXI2AF/PIODMA/MSR RMW tunables.
 */
static const struct apple_scaler_variant apple_scaler_t8152 = {
	.hw_version = 26,
	.num_reg = 12,
	.msr20 = true,
	.fw_fronted = true,
	.postoffice_mbox = true,
	.fw_name = "apple/msr-t8152.bin",
	.powerup = msr26_t8152_powerup,
	.num_powerup = ARRAY_SIZE(msr26_t8152_powerup),
};

static const struct of_device_id asc_of_match[] = {
	{ .compatible = "apple,t8103-scaler", .data = &apple_scaler_t8103 },
	{ .compatible = "apple,t6000-scaler", .data = &apple_scaler_t6000 },
	{ .compatible = "apple,t8112-scaler", .data = &apple_scaler_t8112 },
	{ .compatible = "apple,t6020-scaler", .data = &apple_scaler_t6020 },
	{ .compatible = "apple,t6021-scaler", .data = &apple_scaler_t6020 },
	{ .compatible = "apple,t6022-scaler", .data = &apple_scaler_t6020 },
	{ .compatible = "apple,t8122-scaler", .data = &apple_scaler_t8122 },
	{ .compatible = "apple,t6030-scaler", .data = &apple_scaler_t6030 },
	{ .compatible = "apple,t6031-scaler", .data = &apple_scaler_t6030 },
	{ .compatible = "apple,t6032-scaler", .data = &apple_scaler_t6030 },
	{ .compatible = "apple,t8132-scaler", .data = &apple_scaler_t8132 },
	{ .compatible = "apple,t6041-scaler", .data = &apple_scaler_t6041 },
	{ .compatible = "apple,t8140-scaler", .data = &apple_scaler_t8140 },
	{ .compatible = "apple,t8142-scaler", .data = &apple_scaler_t8142 },
	{ .compatible = "apple,t6050-scaler", .data = &apple_scaler_t6050 },
	{ .compatible = "apple,t8152-scaler", .data = &apple_scaler_t8152 },
	{ }
};
MODULE_DEVICE_TABLE(of, asc_of_match);

static struct platform_driver asc_driver = {
	.probe = asc_probe,
	.remove = asc_remove,
	.driver = {
		.name = ASC_NAME,
		.of_match_table = asc_of_match,
		.pm = pm_ptr(&asc_pm_ops),
	},
};
module_platform_driver(asc_driver);

MODULE_DESCRIPTION("Apple silicon scaler and colour-space converter");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE("apple/msr-t8142.bin");
MODULE_FIRMWARE("apple/msr-t6050.bin");
