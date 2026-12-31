// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Queued transport for the open AVD firmware (avd-fw queue ABI 2).
 *
 * The codec's CPU builder still produces the per-frame instruction program.
 * Instead of writing it word by word into the VP FIFO register and kicking
 * the PP from the VP-done interrupt, the host streams the program into a word
 * ring in CM3 SRAM and posts one descriptor per frame. The firmware feeds the
 * VP FIFO from SRAM, starts PP itself when the VP is done, and posts a tagged
 * completion. No PIODMA (and so no second DART stream) is involved.
 */
#include <kunit/static_stub.h>
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/limits.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include "avd.h"
#include "avd-inst.h"
#include "avd-regs.h"

#define AVDQ_MAGIC		0x41565131	/* "AVQ1" */
#define AVDQ_VERSION		2
#define AVDQ_COUNT		16
#define AVDQ_DESC_BYTES		64
#define AVDQ_RING_OFFSET	0x8000
#define AVDQ_INFO		0x7fc0
/* Firmware private state starts here; the SRAM ring must end before it. */
#define AVDQ_RING_LIMIT		0x6000
#define AVDQ_INFO_RP		(AVDQ_INFO + 0x38)
#define AVDQ_INFO_WP		(AVDQ_INFO + 0x3c)
#define AVDQ_FEAT_SRAM_RING	BIT(0)
#define AVDQ_FEAT_MULTI_KICK	BIT(1)
#define AVDQ_FEAT_VP_DONE	BIT(2)
#define AVDQ_FEAT_MULTI_VP	BIT(3)
#define AVDQ_POOL_OFFSET	0x7f80
#define AVDQ_POOL_MAGIC		0x41564d32 /* AVM2 */
#define AVDQ_POOL_VERSION	1
#define AVDQ_MAX_VPS		12
#define AVDQ_FLAG_VP_DONE	BIT(1)
#define AVDQ_VP_NOTIFY		0x54540000
#define AVDQ_FLAG_SRAM		BIT(0)
#define AVDQ_MAX_PP_EXTRA	255
#define AVDQ_STATE_SUBMITTED	1
#define AVDQ_STATE_COMPLETE	2
/* The decoder failed on this frame; any other error doesn't tell which one. */
#define AVDQ_STATUS_DECODE	3
#define AVDQ_NOTIFY_MASK	0xffff0000
#define AVDQ_NOTIFY		0x54530000
/* SRAM addresses as the CM3 doorbell sees them: 0x01000000 + offset from AVD base. */
#define AVDQ_CM3_APERTURE(off)	(0x01000000 + (off))
#define AVD_REG_MBOX0_STATUS	0x50
#define AVD_REG_MBOX0_SEND	0x54
#define AVDQ_MBOX_STATUS_EMPTY	BIT(17)
#define AVDQ_STREAM_TIMEOUT_US	(1000 * USEC_PER_MSEC)

/* Descriptor word offsets (bytes), avd-fw docs/queue.md. */
enum {
	D_MAGIC = 0x00, D_TAG = 0x04, D_CODEC = 0x08, D_VP = 0x0c,
	D_PROG_LO = 0x10, D_PROG_HI = 0x14, D_WORDS = 0x18, D_KICK = 0x1c,
	D_STATE = 0x20, D_STATUS = 0x24, D_CTAG = 0x28, D_FLAGS = 0x2c,
	D_PP_EXTRA = 0x30, D_PP_CONT = 0x34, D_RSVD0 = 0x38, D_RSVD1 = 0x3c,
};

struct avd_qfw {
	void __iomem *sram;
	resource_size_t sram_size;
	u32 aperture;		/* expected CM3 address of SRAM byte 0 */
	u32 ring_off;
	u32 ring_words;
	u32 wp;			/* host write count, free-running */
	u32 fifo_slots;
	u32 codec_mask;		/* info+0x24, bit n = codec n */
	u32 vp_pool[4];		/* firmware masks of hardware VP indices */
	u32 next_vp[4];		/* per-codec rotation; queue_mutex owns submission */
	bool multi_vp;
	bool vp_done;
	bool usable;		/* last boot found a matching ABI 2 image */
	bool failed;		/* fatal error seen; hold off until reset */
};

static bool avd_qfw_pool_valid(const u32 *pool, u32 limit, u32 codecs)
{
	u32 used = 0;
	unsigned int codec;

	if (pool[0] != AVDQ_POOL_MAGIC || pool[1] != AVDQ_POOL_VERSION ||
	    !limit || limit > AVDQ_MAX_VPS || pool[7] || (pool[6] & ~codecs))
		return false;
	for (codec = 0; codec < 4; codec++) {
		u32 mask = pool[2 + codec];

		if (!!mask != !!(codecs & BIT(codec)) ||
		    mask >> limit || (mask & used))
			return false;
		used |= mask;
	}
	return true;
}

static unsigned int avd_qfw_pick_vp(struct avd_qfw *q, u32 codec, u32 fallback)
{
	unsigned int n;

	if (!q->multi_vp)
		return fallback;
	for (n = 0; n < AVDQ_MAX_VPS; n++) {
		unsigned int vp = (q->next_vp[codec] + n) % AVDQ_MAX_VPS;

		if (q->vp_pool[codec] & BIT(vp)) {
			q->next_vp[codec] = (vp + 1) % AVDQ_MAX_VPS;
			return vp;
		}
	}
	return fallback;
}

static unsigned int avd_qfw_bank_limit(struct avd_qfw *q, unsigned int codec)
{
	unsigned int banks = 1;
	u32 pool;

	/* Old queue firmware and VP9 retain the two-bank overlap path. */
	if (!q->multi_vp || codec == AVD_CODEC_VP9 || codec > AVD_CODEC_AV1)
		return min_t(unsigned int, 2, q->fifo_slots);
	/* One bank per VP plus one retained by PP. No SoC counts in the host. */
	for (pool = q->vp_pool[codec]; pool; pool &= pool - 1)
		banks++;
	return min_t(unsigned int, banks, q->fifo_slots);
}

static void __iomem *avd_qfw_desc(struct avd_qfw *q, unsigned int idx)
{
	return q->sram + AVDQ_RING_OFFSET + idx * AVDQ_DESC_BYTES;
}

#ifdef __KERNEL__
static bool avd_qfw_pop(struct avd_dev *avd, u32 *msg)
{
	KUNIT_STATIC_STUB_REDIRECT(avd_qfw_pop, avd, msg);
	return avd_mbox_pop(avd, msg);
}
#else
#define avd_qfw_pop(avd, msg) avd_mbox_pop(avd, msg)
#endif

/* Arguments of dev_dbg() are evaluated only when dynamic debug is enabled. */
void avd_qfw_debug(struct avd_dev *avd, struct avd_frame *f, const char *where)
{
	struct avd_qfw *q = avd->qfw;
	void __iomem *d;

	if (!avd_backend_is_qfw(avd))
		return;
	d = avd_qfw_desc(q, f->idx);
	dev_dbg(avd->dev,
		"queue %s: tag %#x slot %u host %u desc %u status %u ctag %#x rp %#x wp %#x mbox0 %#x mbox1 %#x\n",
		where, f->tag, f->idx, f->state, readl(d + D_STATE),
		readl(d + D_STATUS), readl(d + D_CTAG),
		readl(q->sram + AVDQ_INFO_RP), readl(q->sram + AVDQ_INFO_WP),
		readl(avd->mbox + AVD_REG_MBOX0_STATUS),
		readl(avd->mbox + AVD_REG_MBOX1_STATUS));
}

int avd_qfw_probe(struct avd_dev *avd)
{
	struct resource *code, *sram;
	struct avd_qfw *q;

	code = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "code");
	sram = platform_get_resource_byname(avd->pdev, IORESOURCE_MEM, "sram");
	if (!code || !sram || sram->start < code->start ||
	    sram->start - code->start > U32_MAX - AVDQ_CM3_APERTURE(0x80000) ||
	    resource_size(sram) < AVDQ_RING_OFFSET + AVDQ_COUNT * AVDQ_DESC_BYTES)
		return 0;	/* no queue mode on this node: legacy transport only */
	q = devm_kzalloc(avd->dev, sizeof(*q), GFP_KERNEL);
	if (!q)
		return -ENOMEM;
	if (!avd->sram) {
		avd->sram = devm_ioremap_resource(avd->dev, sram);
		if (IS_ERR(avd->sram)) {
			int ret = PTR_ERR(avd->sram);

			avd->sram = NULL;
			return ret;
		}
		avd->sram_size = resource_size(sram);
	}
	q->sram = avd->sram;
	q->sram_size = avd->sram_size;
	/* The code window sits at +0x80000 from the decoder base on every SoC. */
	q->aperture = AVDQ_CM3_APERTURE(0x80000 + (u32)(sram->start - code->start));
	avd->qfw = q;
	return 0;
}

/* Read the firmware's info block after boot; true when ABI 2 queue mode fits. */
static bool avd_qfw_check(struct avd_dev *avd)
{
	struct avd_qfw *q = avd->qfw;
	unsigned long flags;
	u32 info[16];
	unsigned int i;

	if (!q)
		return false;
	for (i = 0; i < ARRAY_SIZE(info); i++)
		info[i] = readl(q->sram + AVDQ_INFO + 4 * i);
	spin_lock_irqsave(&avd->queue_lock, flags);
	q->failed = false;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	q->usable = false;
	q->vp_done = false;
	q->multi_vp = false;
	for (i = 0; i < 4; i++) {
		q->vp_pool[i] = 0;
		q->next_vp[i] = 0;
	}
	if (info[0] != AVDQ_MAGIC) {
		/*
		 * A legacy image writes no block. An ABI 2 image writes it at its own
		 * SRAM address, so a DT sram window that does not match lands here too.
		 */
		dev_info_once(avd->dev, "no queue info block at sram +%#x, using legacy transport\n",
			      AVDQ_INFO);
		return false;
	}
	if (info[1] != AVDQ_VERSION || info[2] != AVDQ_COUNT ||
	    info[3] != AVDQ_DESC_BYTES || info[5] != AVDQ_RING_OFFSET ||
	    !(info[11] & AVDQ_FEAT_SRAM_RING) ||
	    !(info[11] & AVDQ_FEAT_MULTI_KICK)) {
		dev_info_once(avd->dev, "open firmware queue ABI %u not supported, using legacy transport\n",
			      info[1]);
		return false;
	}
	if (info[4] != q->aperture) {
		dev_warn_once(avd->dev, "firmware SRAM aperture %#x, node needs %#x: wrong image tier, using legacy transport\n",
			      info[4], q->aperture);
		return false;
	}
	if (info[13] < 1024 || info[12] % 4 ||
	    (u64)info[12] + 4ULL * info[13] > AVDQ_RING_LIMIT ||
	    !info[10] || info[10] > AVDQ_COUNT || info[14] || info[15]) {
		dev_warn_once(avd->dev, "firmware SRAM ring geometry invalid, using legacy transport\n");
		return false;
	}
	q->vp_done = info[11] & AVDQ_FEAT_VP_DONE;
	q->ring_off = info[12];
	q->ring_words = info[13];
	q->fifo_slots = min_t(u32, info[10], avd->variant->fifo_slots ?: 1);
	q->codec_mask = info[9];
	if (info[11] & AVDQ_FEAT_MULTI_VP) {
		u32 pool[8];

		for (i = 0; i < ARRAY_SIZE(pool); i++)
			pool[i] = readl(q->sram + AVDQ_POOL_OFFSET + 4 * i);
		if (avd_qfw_pool_valid(pool, info[8], info[9])) {
			for (i = 0; i < 4; i++)
				q->vp_pool[i] = pool[2 + i];
			q->multi_vp = true;
		} else {
			dev_warn_once(avd->dev, "invalid firmware VP pool, using one VP per codec\n");
		}
	}
	q->wp = 0;
	q->usable = true;
	dev_dbg(avd->dev, "queue ABI %u: aperture %#x ring %#x/%u words FIFO slots %u codecs %#x\n",
		info[1], info[4], q->ring_off, q->ring_words, q->fifo_slots, q->codec_mask);
	return true;
}

static int avd_qfw_boot(struct avd_dev *avd)
{
	unsigned long flags;
	int ret = avd_boot(avd);

	if (ret)
		return ret;
	if (avd->qfw) {
		spin_lock_irqsave(&avd->queue_lock, flags);
		avd->qfw->failed = false;
		spin_unlock_irqrestore(&avd->queue_lock, flags);
	}
	/* AP -> CM3 doorbells use mailbox 0; completions stay on mailbox 1. */
	writel_relaxed(AVD_MBOX_ENABLE, avd->mbox + AVD_REG_MBOX0_STATUS);
	return 0;
}

static unsigned int avd_qfw_max_inflight(struct avd_dev *avd)
{
	/* Each frame in flight owns one hardware instruction FIFO (EXEC 7:4). */
	return min_t(unsigned int, AVD_MAX_FRAMES, avd->qfw->fifo_slots);
}

/*
 * ABI: any fatal word or I/O status needs a whole-queue reset. @culprit is the
 * frame the decoder failed on, or NULL if the firmware doesn't tell. The
 * watchdog blames the frame due first, so that one is due just before the
 * others that the reset cuts off.
 */
static void avd_qfw_fail_all(struct avd_dev *avd, const struct avd_frame *culprit)
{
	unsigned long flags, now;
	unsigned int i;

	spin_lock_irqsave(&avd->queue_lock, flags);
	avd->qfw->failed = true;
	now = jiffies;
	for (i = 0; i < AVD_MAX_FRAMES; i++) {
		struct avd_frame *f = &avd->frames[i];

		if (f->state == AVD_FRAME_SUBMITTED)
			f->deadline = f == culprit ? now - 1 : now;
	}
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
}

static int avd_qfw_stream(struct avd_dev *avd, const u32 *words, u32 count)
{
	struct avd_qfw *q = avd->qfw;
	unsigned long timeout = jiffies + usecs_to_jiffies(AVDQ_STREAM_TIMEOUT_US);
	u32 done = 0;

	while (done < count) {
		u32 rp = readl(q->sram + AVDQ_INFO_RP);
		u32 used = q->wp - rp, space, pos, chunk;

		if (used > q->ring_words)
			return -EIO;
		space = q->ring_words - used;
		/*
		 * Both sides place word n at n % ring_words, and ring_words does
		 * not divide 2^32: the lap that ends at the counter wrap has only
		 * 2^32 % ring_words slots, and the next lap starts again at slot 0.
		 * While the writer has wrapped and the reader has not, the slots
		 * that lap skipped do not separate them.
		 */
		if (rp > q->wp) {
			u32 skip = (q->ring_words - (u32)((1ULL << 32) % q->ring_words)) %
				   q->ring_words;

			space = space > skip ? space - skip : 0;
		}
		if (!space) {
			if (time_after(jiffies, timeout))
				return -ETIMEDOUT;
			usleep_range(20, 50);
			continue;
		}
		pos = q->wp % q->ring_words;
		chunk = min3(space, count - done, q->ring_words - pos);
		/* The free-running u32 counter can wrap before the word ring does. */
		chunk = min_t(u64, chunk, (1ULL << 32) - q->wp);
		/*
		 * Word stores only: memcpy_toio() would use 64-bit and byte
		 * stores, and the CM3 data SRAM is only ever accessed with
		 * 32-bit ones elsewhere (info block, descriptors).
		 */
		__iowrite32_copy(q->sram + q->ring_off + 4 * pos, words + done, chunk);
		q->wp += chunk;
		done += chunk;
		/* Words before the count that publishes them. */
		wmb();
		writel(q->wp, q->sram + AVDQ_INFO_WP);
	}
	return 0;
}

static int avd_qfw_submit(struct avd_dev *avd, struct avd_frame *f)
{
	struct avd_qfw *q = avd->qfw;
	struct avd_ctx *ctx = f->ctx;
	u32 codec = f->cmd[0], vp = 0, kick, cont, mask, extra = f->cmd[1];
	u32 *words = f->prog->cpu;
	void __iomem *d = avd_qfw_desc(q, f->idx);
	unsigned long flags, now;
	unsigned int i;
	bool failed;
	int ret;

	if (ctx->coded_fmt_desc->frame_ops && !ctx->coded_fmt_desc->ops)
		return -EOPNOTSUPP;
	if (codec > AVD_CODEC_AV1 || !words || !f->prog_words ||
	    (u64)f->prog_words > (u32)~0U ||
	    f->prog_words > f->prog->size / sizeof(u32))
		return -EINVAL;
	if (!(avd->capabilities & BIT(codec)))
		return -EOPNOTSUPP;
	/* The program's EXEC words name FIFO f->idx; it must be a real FIFO. */
	if (f->idx >= q->fifo_slots)
		return -EINVAL;
	/* The prepared picture owns this FIFO, including across inbox retries. */
	if (!f->fifo_iova)
		return -EINVAL;
	/* Once fatal/stream recovery is pending, do not jam more frames into SRAM. */
	spin_lock_irqsave(&avd->queue_lock, flags);
	failed = q->failed;
	if (failed)
		f->deadline = jiffies;
	spin_unlock_irqrestore(&avd->queue_lock, flags);
	if (failed) {
		mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
		return -EBUSY;
	}
	/* A busy inbox owns nothing; retry this same prepared frame later. */
	if (!(readl(avd->mbox + AVD_REG_MBOX0_STATUS) & AVDQ_MBOX_STATUS_EMPTY))
		return -EBUSY;
	for (i = 0; i < codec; i++)
		vp += avd->variant->vp_slots[i];
	if (avd->variant->vp_slot_base[codec])
		vp = avd->variant->vp_slot_base[codec];
	if (extra > AVDQ_MAX_PP_EXTRA)
		return -E2BIG;
	/* Advance only after all retry/error exits; prepared programs are VP-neutral. */
	vp = avd_qfw_pick_vp(q, codec, vp);

	mask = codec == AVD_CODEC_VP9 && avd->variant->revision == 3 ?
		AVD_OP_EXEC_REV3_VP9_MASK : 0;
	cont = AVD_OP_EXEC | mask | AVD_OP_EXEC_FIFO_IDX(f->idx) |
	       AVD_OP_EXEC_FIFO_MASK(avd->variant->fifo_slots);
	kick = cont | AVD_OP_EXEC_FLAG_START_REV4(avd->variant->revision == 4) |
	       AVD_OP_EXEC_FLAG_START_REV3(avd->variant->revision == 3 &&
					   codec != AVD_CODEC_AV1);

	/* FIFO registers of other live frames are never touched. */
	avd->variant->configure_stream(avd, f->fifo_iova, f->idx, vp);

	writel_relaxed(AVDQ_MAGIC, d + D_MAGIC);
	writel_relaxed(f->tag, d + D_TAG);
	writel_relaxed(codec, d + D_CODEC);
	writel_relaxed(vp, d + D_VP);
	writel_relaxed(q->wp, d + D_PROG_LO);
	writel_relaxed(0, d + D_PROG_HI);
	writel_relaxed(f->prog_words, d + D_WORDS);
	writel_relaxed(kick, d + D_KICK);
	writel_relaxed(0, d + D_STATUS);
	writel_relaxed(0, d + D_CTAG);
	writel_relaxed(AVDQ_FLAG_SRAM |
		       (q->vp_done && ctx->coded_fmt_desc->ops->vp_done &&
			!f->skip_vp_done ? AVDQ_FLAG_VP_DONE : 0),
		       d + D_FLAGS);
	writel_relaxed(extra, d + D_PP_EXTRA);
	writel_relaxed(extra ? cont : 0, d + D_PP_CONT);
	writel_relaxed(0, d + D_RSVD0);
	writel_relaxed(0, d + D_RSVD1);
	writel_relaxed(AVDQ_STATE_SUBMITTED, d + D_STATE);
	/* Descriptor before the doorbell that hands it to the firmware. */
	wmb();
	(void)readl(d + D_STATE);	/* flush posted aperture writes */
	avd_qfw_debug(avd, f, "doorbell");
	dev_dbg(avd->dev, "queue program: tag %#x vp %u fifo %pad words %zu kick %#x start %#x end %#x\n",
		f->tag, vp, &f->fifo_iova, f->prog_words, kick, words[0],
		words[f->prog_words - 1]);
	writel(q->aperture + AVDQ_RING_OFFSET + f->idx * AVDQ_DESC_BYTES,
	       avd->mbox + AVD_REG_MBOX0_SEND);

	/* The firmware may start feeding while the rest of the program streams in. */
	ret = avd_qfw_stream(avd, words, f->prog_words);
	avd_qfw_debug(avd, f, "streamed");
	if (ret) {
		dev_err_ratelimited(avd->dev, "queue: program stream failed: %d\n", ret);
		/* The descriptor is already posted: only a reset releases it. */
		spin_lock_irqsave(&avd->queue_lock, flags);
		q->failed = true;
		now = jiffies;
		f->deadline = now;
		for (i = 0; i < AVD_MAX_FRAMES; i++)
			if (avd->frames[i].state == AVD_FRAME_SUBMITTED)
				avd->frames[i].deadline = now;
		spin_unlock_irqrestore(&avd->queue_lock, flags);
		mod_delayed_work(system_dfl_wq, &avd->queue_work, 0);
	}
	return 0;
}

static irqreturn_t avd_qfw_irq(struct avd_dev *avd)
{
	struct avd_qfw *q = avd->qfw;
	unsigned long flags;
	unsigned int n;
	bool failed;
	u32 word;

	spin_lock_irqsave(&avd->queue_lock, flags);
	failed = q->failed;
	spin_unlock_irqrestore(&avd->queue_lock, flags);

	/* At most one VP and PP token per slot, plus one fatal token. */
	for (n = 0; n < 2 * AVDQ_COUNT + 1 && avd_qfw_pop(avd, &word); n++) {
		struct avd_frame *f;
		void __iomem *d;
		u32 state, status, ctag;
		unsigned int idx;
		bool match;

		if (failed)
			continue;

		if ((word & AVDQ_NOTIFY_MASK) == AVDQ_VP_NOTIFY && q->vp_done) {
			idx = word & 15;
			d = avd_qfw_desc(q, idx);
			/* Separate record: PP completion may already have been published. */
			state = readl(d + D_RSVD1);
			ctag = readl(d + D_RSVD0);
			f = &avd->frames[idx];
			if (state == 1 && !((ctag ^ word) & 0xfff0)) {
				spin_lock_irqsave(&avd->queue_lock, flags);
				match = !q->failed &&
					f->state == AVD_FRAME_SUBMITTED &&
					ctag == f->tag;
				spin_unlock_irqrestore(&avd->queue_lock, flags);
				if (match)
					avd_frame_vp_complete(avd, ctag);
			}
			continue;
		}
		if ((word & AVDQ_NOTIFY_MASK) != AVDQ_NOTIFY) {
			dev_err_ratelimited(avd->dev,
					    "queue: firmware reported %#x, resetting\n", word);
			avd_qfw_fail_all(avd, NULL);
			failed = true;
			continue;
		}
		idx = word & 15;
		d = avd_qfw_desc(q, idx);
		state = readl(d + D_STATE);
		status = readl(d + D_STATUS);
		ctag = readl(d + D_CTAG);
		f = &avd->frames[idx];
		avd_qfw_debug(avd, f, "completion");
		if (state != AVDQ_STATE_COMPLETE || ((ctag ^ word) & 0xfff0)) {
			dev_warn_ratelimited(avd->dev, "queue: stale completion %#x (state %u tag %#x)\n",
					     word, state, ctag);
			continue;
		}
		spin_lock_irqsave(&avd->queue_lock, flags);
		if (q->failed) {
			failed = true;
			spin_unlock_irqrestore(&avd->queue_lock, flags);
			continue;
		}
		match = f->state == AVD_FRAME_SUBMITTED && ctag == f->tag;
		if (match && status <= 1)
			writel(0, d + D_STATE);
		spin_unlock_irqrestore(&avd->queue_lock, flags);
		if (!match) {
			dev_warn_ratelimited(avd->dev, "queue: stale completion %#x (state %u tag %#x)\n",
					     word, state, ctag);
			continue;
		}
		if (status > 1) {
			/*
			 * An I/O error is not proof of quiescence, even for one
			 * frame. All unfinished frames get it, the oldest first.
			 */
			avd_qfw_fail_all(avd, status == AVDQ_STATUS_DECODE ? f : NULL);
			dev_err_ratelimited(avd->dev,
					    "queue: fatal completion, reset requested\n");
			failed = true;
			continue;
		}
		avd_frame_complete(avd, ctag, status ? -EINVAL : 0);
	}
	return IRQ_HANDLED;
}

const struct avd_backend_ops avd_qfw_backend = {
	.name = "open-queue",
	.boot = avd_qfw_boot,
	.shutdown = avd_shutdown,
	.max_inflight = avd_qfw_max_inflight,
	.submit = avd_qfw_submit,
	.irq = avd_qfw_irq,
	.suspend = avd_pm_backend_suspend,
	.resume = avd_pm_backend_resume,
};

bool avd_backend_is_qfw(const struct avd_dev *avd)
{
	return avd->backend == &avd_qfw_backend;
}

bool avd_qfw_has_vp_done(const struct avd_dev *avd)
{
	return avd_backend_is_qfw(avd) && avd->qfw->vp_done;
}

unsigned int avd_qfw_picture_banks(const struct avd_dev *avd, unsigned int codec)
{
	return avd_backend_is_qfw(avd) ? avd_qfw_bank_limit(avd->qfw, codec) : 1;
}

/*
 * SRAM survives a CM3 reload, so a stale info block from an earlier ABI 2
 * image could make a legacy image look queue capable. Clear the magic before
 * every open-firmware boot; only an image that publishes it again qualifies.
 */
void avd_qfw_prepare_boot(struct avd_dev *avd)
{
	unsigned long flags;

	if (avd->qfw) {
		spin_lock_irqsave(&avd->queue_lock, flags);
		avd->qfw->failed = false;
		spin_unlock_irqrestore(&avd->queue_lock, flags);
		writel(0, avd->qfw->sram + AVDQ_INFO);
	}
}

/*
 * Called after every successful open-firmware boot (probe, resume, reset),
 * with no frame owned by the firmware. Picks the queued transport when the
 * loaded image speaks ABI 2 for this node, else the legacy one.
 */
void avd_qfw_select(struct avd_dev *avd)
{
	const struct avd_backend_ops *old = avd->backend;

	if (old != &avd_open_backend && old != &avd_qfw_backend)
		return;
	if (avd_qfw_check(avd)) {
		/* Legacy boot left mailbox 0 disabled. */
		writel_relaxed(AVD_MBOX_ENABLE, avd->mbox + AVD_REG_MBOX0_STATUS);
		avd->backend = &avd_qfw_backend;
		/*
		 * Codecs held back for a newer firmware (T6040 HEVC) are
		 * enabled by a queue image that lists them in its codec mask.
		 */
		avd->capabilities = avd->fw_capabilities |
			(avd->variant->capabilities & avd->qfw->codec_mask);
	} else {
		avd->backend = &avd_open_backend;
		avd->capabilities = avd->fw_capabilities;
	}
	if (avd->backend != old)
		dev_info(avd->dev, "using %s transport (%u frames in flight)\n",
			 avd->backend->name, avd->backend->max_inflight(avd));
}

#if IS_ENABLED(CONFIG_VIDEO_APPLE_AVD_KUNIT_TEST)
int avd_qfw_kunit_submit_flags(struct avd_dev *avd, struct avd_frame *f,
			       bool qfw_vp_done, u32 *flags_out)
{
	struct avd_qfw *q;
	void *sram, *mbox;
	int ret;

	sram = kzalloc(0x10000, GFP_KERNEL);
	mbox = kzalloc(0x100, GFP_KERNEL);
	q = kzalloc_obj(*q, GFP_KERNEL);
	if (!sram || !mbox || !q) {
		kfree(q);
		kfree(mbox);
		kfree(sram);
		return -ENOMEM;
	}
	q->sram = (__force void __iomem *)sram;
	q->sram_size = 0x10000;
	q->aperture = 0x01090000;
	q->ring_off = 0;
	q->ring_words = 0x1800;
	q->fifo_slots = 15;
	q->vp_done = qfw_vp_done;
	q->usable = true;
	writel(AVDQ_MBOX_STATUS_EMPTY, (__force void __iomem *)mbox + AVD_REG_MBOX0_STATUS);
	avd->qfw = q;
	avd->mbox = (__force void __iomem *)mbox;

	ret = avd_qfw_submit(avd, f);
	if (!ret && flags_out)
		*flags_out = readl(avd_qfw_desc(q, f->idx) + D_FLAGS);

	avd->qfw = NULL;
	avd->mbox = NULL;
	kfree(q);
	kfree(mbox);
	kfree(sram);
	return ret;
}

#if IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/device.h>
#include <kunit/test.h>

struct avd_qfw_kunit_mbox {
	u32 words[8];
	unsigned int read;
	unsigned int count;
};

static struct avd_qfw_kunit_mbox *avd_qfw_kunit_cur_mbox;

static bool avd_qfw_kunit_pop(struct avd_dev *avd, u32 *msg)
{
	struct avd_qfw_kunit_mbox *mb = avd_qfw_kunit_cur_mbox;

	if (!mb || mb->read >= mb->count)
		return false;
	*msg = mb->words[mb->read++];
	return true;
}

static void avd_qfw_kunit_dummy_work(struct work_struct *work)
{
}

static void avd_qfw_kunit_configure_stream(struct avd_dev *avd, dma_addr_t addr,
					   u8 fifo_idx, u32 vp_slot)
{
}

static void avd_qfw_kunit_cancel_work(void *data)
{
	cancel_delayed_work_sync(data);
}

static struct avd_dev *avd_qfw_kunit_alloc(struct kunit *test)
{
	static const struct avd_variant variant = {
		.revision = 4,
		.fifo_slots = 7,
		.vp_slots = { 4, 4, 1, 0 },
		.configure_stream = avd_qfw_kunit_configure_stream,
	};
	struct avd_dev *avd;
	struct avd_qfw *q;
	void *sram, *mbox;

	avd = kunit_kzalloc(test, sizeof(*avd), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, avd);
	avd->dev = kunit_device_register(test, "apple-avd-qfw-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, avd->dev);
	spin_lock_init(&avd->queue_lock);
	INIT_DELAYED_WORK(&avd->queue_work, avd_qfw_kunit_dummy_work);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, avd_qfw_kunit_cancel_work,
						  &avd->queue_work),
			0);
	avd->variant = &variant;
	avd->capabilities = AVD_CAPABILITY_H264;

	q = kunit_kzalloc(test, sizeof(*q), GFP_KERNEL);
	sram = kunit_kzalloc(test, 0x10000, GFP_KERNEL);
	mbox = kunit_kzalloc(test, 0x100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q);
	KUNIT_ASSERT_NOT_NULL(test, sram);
	KUNIT_ASSERT_NOT_NULL(test, mbox);

	q->sram = (__force void __iomem *)sram;
	q->sram_size = 0x10000;
	q->aperture = 0x01090000;
	q->ring_off = 0;
	q->ring_words = 0x1800;
	q->fifo_slots = 7;
	q->usable = true;
	writel(AVDQ_MBOX_STATUS_EMPTY,
	       (__force void __iomem *)mbox + AVD_REG_MBOX0_STATUS);

	avd->qfw = q;
	avd->mbox = (__force void __iomem *)mbox;
	for (unsigned int i = 0; i < AVD_MAX_FRAMES; i++)
		avd->frames[i].idx = i;
	return avd;
}

static void avd_qfw_kunit_fatal_irq_stops_completions(struct kunit *test)
{
	struct avd_dev *avd = avd_qfw_kunit_alloc(test);
	struct avd_qfw *q = avd->qfw;
	struct avd_qfw_kunit_mbox mb = {};
	void __iomem *d0 = avd_qfw_desc(q, 0);
	void __iomem *d1 = avd_qfw_desc(q, 1);
	unsigned long future = jiffies + msecs_to_jiffies(5000);

	avd->frames[0].state = AVD_FRAME_SUBMITTED;
	avd->frames[0].tag = 0x10;
	avd->frames[0].deadline = future;
	avd->frames[1].state = AVD_FRAME_SUBMITTED;
	avd->frames[1].tag = 0x21;
	avd->frames[1].deadline = future;

	/* Slot 1 has a valid completion queued behind a fatal mailbox token. */
	writel(AVDQ_STATE_COMPLETE, d1 + D_STATE);
	writel(0, d1 + D_STATUS);
	writel(0x21, d1 + D_CTAG);

	mb.words[0] = 0xdead0000;
	mb.words[1] = AVDQ_NOTIFY | 0x21;
	mb.count = 2;
	avd_qfw_kunit_cur_mbox = &mb;
	kunit_activate_static_stub(test, avd_qfw_pop, avd_qfw_kunit_pop);

	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_TRUE(test, q->failed);
	KUNIT_EXPECT_EQ(test, mb.read, 2U);
	KUNIT_EXPECT_EQ(test, avd->frames[0].state, AVD_FRAME_SUBMITTED);
	KUNIT_EXPECT_EQ(test, avd->frames[1].state, AVD_FRAME_SUBMITTED);
	KUNIT_EXPECT_TRUE(test, time_after_eq(jiffies, avd->frames[0].deadline));
	KUNIT_EXPECT_TRUE(test, time_after_eq(jiffies, avd->frames[1].deadline));
	KUNIT_EXPECT_EQ(test, readl(d1 + D_STATE), AVDQ_STATE_COMPLETE);

	/* A follow-up IRQ before firmware reset must also refuse completions. */
	mb.words[0] = AVDQ_NOTIFY | 0x21;
	mb.read = 0;
	mb.count = 1;
	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, mb.read, 1U);
	KUNIT_EXPECT_EQ(test, avd->frames[1].state, AVD_FRAME_SUBMITTED);

	/* Rebooting clears q->failed; status > 1 also stops trailing completions. */
	avd_qfw_prepare_boot(avd);
	KUNIT_EXPECT_FALSE(test, q->failed);
	avd->frames[0].deadline = future;
	avd->frames[1].deadline = future;
	writel(AVDQ_STATE_COMPLETE, d0 + D_STATE);
	writel(2, d0 + D_STATUS);
	writel(0x10, d0 + D_CTAG);

	mb.words[0] = AVDQ_NOTIFY | 0x10;
	mb.words[1] = AVDQ_NOTIFY | 0x21;
	mb.read = 0;
	mb.count = 2;
	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_TRUE(test, q->failed);
	KUNIT_EXPECT_EQ(test, avd->frames[0].state, AVD_FRAME_SUBMITTED);
	KUNIT_EXPECT_EQ(test, avd->frames[1].state, AVD_FRAME_SUBMITTED);
	KUNIT_EXPECT_EQ(test, readl(d0 + D_STATE), AVDQ_STATE_COMPLETE);
	KUNIT_EXPECT_EQ(test, readl(d1 + D_STATE), AVDQ_STATE_COMPLETE);

	/* All unfinished frames get status 2: the first one is not to blame. */
	KUNIT_EXPECT_EQ(test, avd->frames[0].deadline, avd->frames[1].deadline);

	/* Status 3 names the frame, here the younger one: it is due first. */
	avd_qfw_prepare_boot(avd);
	writel(AVDQ_STATE_COMPLETE, d1 + D_STATE);
	writel(AVDQ_STATUS_DECODE, d1 + D_STATUS);
	writel(0x21, d1 + D_CTAG);
	mb.words[0] = AVDQ_NOTIFY | 0x21;
	mb.words[1] = AVDQ_NOTIFY | 0x10;
	mb.read = 0;
	mb.count = 2;
	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_TRUE(test, q->failed);
	KUNIT_EXPECT_TRUE(test, time_before(avd->frames[1].deadline,
					    avd->frames[0].deadline));
	KUNIT_EXPECT_TRUE(test, time_after_eq(jiffies, avd->frames[0].deadline));

	/* Stale completion with mismatched tag must not clear D_STATE. */
	avd_qfw_prepare_boot(avd);
	writel(AVDQ_STATE_COMPLETE, d0 + D_STATE);
	writel(0, d0 + D_STATUS);
	writel(0x30, d0 + D_CTAG);
	mb.words[0] = AVDQ_NOTIFY | 0x30;
	mb.read = 0;
	mb.count = 1;
	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(d0 + D_STATE), AVDQ_STATE_COMPLETE);
	KUNIT_EXPECT_EQ(test, avd->frames[0].state, AVD_FRAME_SUBMITTED);

	/* Matching valid completion clears D_STATE and completes the slot. */
	writel(0x10, d0 + D_CTAG);
	mb.words[0] = AVDQ_NOTIFY | 0x10;
	mb.read = 0;
	mb.count = 1;
	KUNIT_EXPECT_EQ(test, avd_qfw_irq(avd), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, readl(d0 + D_STATE), 0U);
	KUNIT_EXPECT_EQ(test, avd->frames[0].state, AVD_FRAME_DONE);
	KUNIT_EXPECT_EQ(test, avd->frames[0].status, 0);
	avd_qfw_kunit_cur_mbox = NULL;
}

static void avd_qfw_kunit_stream_error_latches_and_bounds(struct kunit *test)
{
	static const struct avd_coded_fmt_ops fmt_ops = {};
	static const struct avd_coded_fmt_desc fmt_desc = { .ops = &fmt_ops };
	struct avd_dev *avd = avd_qfw_kunit_alloc(test);
	struct avd_qfw *q = avd->qfw;
	struct avd_ctx *ctx;
	u32 prog_words[4] = { 0x11, 0x22, 0x33, 0x44 };
	struct avd_buf prog = {
		.cpu = prog_words,
		.size = sizeof(prog_words),
	};
	unsigned long future = jiffies + msecs_to_jiffies(5000);
	struct avd_frame *f0 = &avd->frames[0];
	struct avd_frame *f1 = &avd->frames[1];

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->dev = avd;
	ctx->coded_fmt_desc = &fmt_desc;

	/* Bank limit clamps legacy/VP9 two-bank path by fifo_slots. */
	q->fifo_slots = 1;
	KUNIT_EXPECT_EQ(test, avd_qfw_bank_limit(q, AVD_CODEC_H264), 1U);
	KUNIT_EXPECT_EQ(test, avd_qfw_bank_limit(q, AVD_CODEC_VP9), 1U);
	q->fifo_slots = 7;
	KUNIT_EXPECT_EQ(test, avd_qfw_bank_limit(q, AVD_CODEC_H264), 2U);

	/* Reject prog_words exceeding U32_MAX before truncating to u32. */
	if (sizeof(size_t) > sizeof(u32)) {
		struct avd_buf huge_prog = {
			.cpu = prog_words,
			.size = ((size_t)U32_MAX + 2) * sizeof(u32),
		};
		struct avd_frame *bad;

		bad = kunit_kzalloc(test, sizeof(*bad), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, bad);
		bad->idx = 0;
		bad->ctx = ctx;
		bad->prog = &huge_prog;
		bad->prog_words = (size_t)U32_MAX + 1;
		bad->fifo_iova = 0x100000;
		bad->cmd[0] = AVD_CODEC_H264;

		KUNIT_EXPECT_EQ(test, avd_qfw_submit(avd, bad), -EINVAL);
	}

	/* Force avd_qfw_stream() to fail immediately with -EIO (used > ring_words). */
	writel(0x10000, q->sram + AVDQ_INFO_RP);
	f0->ctx = ctx;
	f0->prog = &prog;
	f0->prog_words = ARRAY_SIZE(prog_words);
	f0->fifo_iova = 0x100000;
	f0->cmd[0] = AVD_CODEC_H264;
	f0->tag = 0x10;
	f0->state = AVD_FRAME_SUBMITTED;
	f0->deadline = future;

	f1->ctx = ctx;
	f1->prog = &prog;
	f1->prog_words = ARRAY_SIZE(prog_words);
	f1->fifo_iova = 0x200000;
	f1->cmd[0] = AVD_CODEC_H264;
	f1->tag = 0x21;
	f1->state = AVD_FRAME_RESERVED;
	f1->deadline = future;

	/* First frame was doorbelled -> returns 0, latches failed, expires deadline. */
	KUNIT_EXPECT_EQ(test, avd_qfw_submit(avd, f0), 0);
	KUNIT_EXPECT_TRUE(test, q->failed);
	KUNIT_EXPECT_TRUE(test, time_after_eq(jiffies, f0->deadline));

	/* Second frame must immediately fail with -EBUSY without ringing doorbell. */
	writel(0, avd->mbox + AVD_REG_MBOX0_SEND);
	KUNIT_EXPECT_EQ(test, avd_qfw_submit(avd, f1), -EBUSY);
	KUNIT_EXPECT_EQ(test, readl(avd->mbox + AVD_REG_MBOX0_SEND), 0U);
	KUNIT_EXPECT_TRUE(test, time_after_eq(jiffies, f1->deadline));
}

static void avd_qfw_kunit_probe_sram_offset_overflow(struct kunit *test)
{
	struct avd_dev *avd = avd_qfw_kunit_alloc(test);
	resource_size_t max_off = U32_MAX - AVDQ_CM3_APERTURE(0x80000);
	struct resource res[2] = {
		{
			.name = "code",
			.flags = IORESOURCE_MEM,
			.start = 0x100000,
			.end = 0x1fffff,
		},
		{
			.name = "sram",
			.flags = IORESOURCE_MEM,
			.start = 0x100000 + max_off + 1,
			.end = 0x100000 + max_off + 0x10000,
		},
	};
	struct platform_device *pdev;

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->num_resources = ARRAY_SIZE(res);
	pdev->resource = res;

	avd->qfw = NULL;
	avd->pdev = pdev;
	KUNIT_EXPECT_EQ(test, avd_qfw_probe(avd), 0);
	KUNIT_EXPECT_NULL(test, avd->qfw);
}

static struct kunit_case avd_qfw_kunit_cases[] = {
	KUNIT_CASE(avd_qfw_kunit_fatal_irq_stops_completions),
	KUNIT_CASE(avd_qfw_kunit_stream_error_latches_and_bounds),
	KUNIT_CASE(avd_qfw_kunit_probe_sram_offset_overflow),
	{}
};

static struct kunit_suite avd_qfw_kunit_suite = {
	.name = "apple-avd-qfw",
	.test_cases = avd_qfw_kunit_cases,
};

kunit_test_suite(avd_qfw_kunit_suite);
#endif
#endif
