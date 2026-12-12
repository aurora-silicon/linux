// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The keyboard side of the enclave's trusted-accessory client (see
 * stac_client.rs): registers with hid-apple-ta as its one client and drives
 * what identifies a Magic Keyboard with Touch ID.
 *
 * On attach it runs the accessory handshake on the Rust side (the identify
 * callback), under the client lock this work holds: the Rust code reads the
 * protocol tag, identity and connection nonce and writes the two
 * protocol-handshake reports that bring a cold keyboard to where it answers.
 * Those bodies go to the Rust side and are never logged.
 *
 * Pairing writes to the keyboard and runs only when root asks for it through
 * the write-only ta_pair parameter (off unless written). For a keyboard the
 * enclave reports paired, the per-connection session runs after identify;
 * writing 1 to ta_session re-runs it by hand. The Rust side drives each
 * exchange through sep_stac_ta_command() and sep_stac_ta_read(), under the
 * client lock, so the keyboard cannot go away in the middle. Commands longer
 * than the keyboard's 42-byte native report are split into 0xfe frames, and
 * replies spread over 0x21 carriers or 0xfe pieces are reassembled first.
 * Input reports arriving while no reply is awaited are counted and dropped.
 *
 * ta_research=1 (off by default) adds a root-only debugfs file that runs one
 * raw operation of the enclave's trusted-accessory service per write, for
 * pairing from user space and for research.
 *
 * Copyright 2026 Ryan Murray
 */

#include <linux/atomic.h>
#include <linux/hid.h>
#include <linux/hid-apple-ta.h>
#include <linux/completion.h>
#include <linux/debugfs.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/moduleparam.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "shim.h"

#if IS_REACHABLE(CONFIG_HID_APPLE_TA)

static struct {
	struct mutex lock;	/* ta, against the identify work */
	struct apple_ta_device *ta;
	void *ctx;
	sep_stac_ta_event_fn attached;
	sep_stac_ta_event_fn detached;
	sep_stac_ta_identify_fn identify;
	sep_stac_ta_pair_fn pair;
	sep_stac_ta_session_fn session;
	sep_stac_ta_raw_fn raw;
	struct dentry *debugfs;
	ktime_t synced;		/* last 0xfa clock sync */
	bool sync_ok;
	struct work_struct identify_work;
	atomic_t dropped;
	bool registered;
} sep_ta = {
	.lock = __MUTEX_INITIALIZER(sep_ta.lock),
};

#define SEP_TA_REASM_MAX	16384
#define SEP_TA_B6_ID		0xb6
#define SEP_TA_B6_LEN		10818
#define SEP_TA_DIRECT_MAX	42
#define SEP_TA_CHUNK_OUT	39

/* The one reply awaited, plus reassembler and 0xb6 capture slot. */
static struct {
	spinlock_t lock;	/* all of it, against the report callback */
	u8 want;		/* the reply's report ID; 0 while none is awaited */
	u8 *buf;
	size_t cap;
	ssize_t len;		/* bytes taken with the ID, or -EMSGSIZE */
	struct completion done;
	/* 0xfe multi-piece input reassembler */
	bool reasm_active;
	u8 reasm_lid;
	u16 reasm_total;
	u16 reasm_got;
	size_t reasm_len;
	size_t reasm_tail_len;
	u8 reasm_tail[108];
	u8 reasm_buf[SEP_TA_REASM_MAX];
	/* Unsolicited 0xb6 Touch ID capture buffer */
	bool cap_armed;
	bool cap_ready;
	u8 cap_buf[SEP_TA_B6_LEN];
} sep_ta_rx = {
	.lock = __SPIN_LOCK_UNLOCKED(sep_ta_rx.lock),
};

/*
 * Lower-transport bring-up, as tracd does before anything else talks to the
 * keyboard: read the transport limits (feature 0xff), then set the keyboard's
 * clock twice (feature 0xfa: the time in microseconds, then zeroes). A single
 * 0xfa is sent again whenever 15 s have passed since the last one.
 */
#define SEP_TA_SYNC_LEN		33
#define SEP_TA_RESYNC_MS	15000

static bool ta_research;
module_param(ta_research, bool, 0444);
MODULE_PARM_DESC(ta_research, "Research interface for the trusted-accessory service (debugfs)");

/*
 * Off by default. When on, a keyboard the enclave reports unpaired is paired
 * as soon as it is identified, as macOS does, provided the host chain
 * firmware is installed. Another OS on the same Mac keeps its own enclave
 * pairing record, so after it paired the keyboard, the keyboard comes back
 * unpaired here; this pairs it again without a write to ta_pair.
 *
 * The keyboard holds one pairing for the Mac's host key, so pairing here
 * replaces the other OS's: on a dual-boot Mac each OS pairs again after
 * every switch (macOS does so at login), and macOS loses its pairing each
 * time Linux pairs.
 */
static bool ta_autopair;
module_param(ta_autopair, bool, 0644);
MODULE_PARM_DESC(ta_autopair,
		 "Pair an unpaired Magic Keyboard with Touch ID automatically (needs apple/stac-host-chain.der)");

bool sep_stac_ta_autopair(void)
{
	return READ_ONCE(ta_autopair);
}

static int sep_ta_clock(bool zero)
{
	u8 buf[SEP_TA_SYNC_LEN] = { 0xfa };
	int ret;

	if (!zero)
		put_unaligned_le64(ktime_to_us(ktime_get_real()), buf + 1);
	ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, buf, sizeof(buf));
	if (ret >= 0)
		sep_ta.synced = ktime_get();
	return ret < 0 ? ret : 0;
}

static void sep_ta_transport_init(void)
{
	u8 lim[12] = { 0xff };
	int ret, a, b;

	ret = apple_ta_get(sep_ta.ta, lim, sizeof(lim));
	if (ret == sizeof(lim) && lim[1] == 0xa5)
		pr_info("apple-sep: stac: keyboard transport v%u: set %u, get %u, report %u bytes\n",
			lim[3], get_unaligned_le16(lim + 4),
			get_unaligned_le16(lim + 6), get_unaligned_le32(lim + 8));
	else
		pr_info("apple-sep: stac: keyboard transport limits not read (%d)\n", ret);
	a = sep_ta_clock(false);
	b = sep_ta_clock(true);
	sep_ta.sync_ok = !a && !b;
	pr_info("apple-sep: stac: keyboard clock sync %d/%d\n", a, b);
}

static void sep_ta_resync(void)
{
	if (sep_ta.sync_ok &&
	    ktime_ms_delta(ktime_get(), sep_ta.synced) >= SEP_TA_RESYNC_MS)
		sep_ta_clock(false);
}

static void sep_ta_identify_work(struct work_struct *work)
{
	/*
	 * The Rust identify callback runs the accessory handshake through
	 * sep_stac_ta_command()/sep_stac_ta_read() (which assert this lock) and
	 * feeds the lifecycle. Under the lock a detach waits until it is done.
	 */
	mutex_lock(&sep_ta.lock);
	if (sep_ta.ta && !sep_ta.sync_ok)
		sep_ta_transport_init();
	if (sep_ta.ta)
		sep_ta.identify(sep_ta.ctx);
	mutex_unlock(&sep_ta.lock);
}

static void sep_ta_attach(void *ctx, struct apple_ta_device *ta)
{
	unsigned long flags;

	mutex_lock(&sep_ta.lock);
	sep_ta.ta = ta;
	sep_ta.sync_ok = false;
	atomic_set(&sep_ta.dropped, 0);
	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	sep_ta_rx.reasm_active = false;
	sep_ta_rx.cap_armed = false;
	WRITE_ONCE(sep_ta_rx.cap_ready, false);
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	mutex_unlock(&sep_ta.lock);
	sep_ta.attached(ctx);
}

static void sep_ta_detach(void *ctx, struct apple_ta_device *ta)
{
	unsigned long flags;
	bool armed;
	int dropped;

	mutex_lock(&sep_ta.lock);
	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	armed = sep_ta_rx.cap_armed;
	sep_ta_rx.reasm_active = false;
	sep_ta_rx.cap_armed = false;
	WRITE_ONCE(sep_ta_rx.cap_ready, false);
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	if (sep_ta.ta == ta) {
		/*
		 * A capture armed when the channel goes away (an unbind of the
		 * enclave driver, a transport switch): pause the sensor if the
		 * device is still there. On an unplug the send just fails.
		 */
		if (armed) {
			u8 pause[2] = { 0x78, 0x00 };

			apple_ta_send(ta, HID_FEATURE_REPORT, pause, sizeof(pause));
		}
		sep_ta.ta = NULL;
	}
	mutex_unlock(&sep_ta.lock);
	dropped = atomic_xchg(&sep_ta.dropped, 0);
	if (dropped)
		pr_info("apple-sep: stac: %d keyboard reports dropped while attached\n",
			dropped);
	sep_ta.detached(ctx);
}

static bool sep_ta_deliver_logical(const u8 *rep, size_t rlen)
{
	if (!rlen)
		return false;
	if (sep_ta_rx.want && rep[0] == sep_ta_rx.want) {
		if (rlen > sep_ta_rx.cap) {
			sep_ta_rx.len = -EMSGSIZE;
		} else {
			memcpy(sep_ta_rx.buf, rep, rlen);
			sep_ta_rx.len = rlen;
		}
		sep_ta_rx.want = 0;
		complete(&sep_ta_rx.done);
		return true;
	}
	if (sep_ta_rx.cap_armed && rep[0] == SEP_TA_B6_ID &&
	    rlen == SEP_TA_B6_LEN) {
		memcpy(sep_ta_rx.cap_buf, rep, SEP_TA_B6_LEN);
		WRITE_ONCE(sep_ta_rx.cap_ready, true);
		return true;
	}
	return false;
}

static bool sep_ta_feed_piece(const u8 *p, size_t plen)
{
	u8 lid;
	u16 word;
	const u8 *pdata;
	size_t dlen;

	if (!plen)
		return false;
	if (p[0] != 0xfe)
		return sep_ta_deliver_logical(p, plen);
	if (plen < 5)
		return false;
	lid = p[1];
	word = get_unaligned_le16(p + 3);
	pdata = p + 5;
	dlen = plen - 5;
	if (word & 0x4000) {
		sep_ta_rx.reasm_active = true;
		sep_ta_rx.reasm_lid = lid;
		sep_ta_rx.reasm_total = word & 0x3fff;
		sep_ta_rx.reasm_got = 0;
		sep_ta_rx.reasm_len = 0;
		sep_ta_rx.reasm_tail_len = min(dlen, sizeof(sep_ta_rx.reasm_tail));
		memcpy(sep_ta_rx.reasm_tail, pdata, sep_ta_rx.reasm_tail_len);
	} else if (sep_ta_rx.reasm_active && sep_ta_rx.reasm_lid == lid &&
		   word == sep_ta_rx.reasm_got) {
		if (sep_ta_rx.reasm_len + dlen <= SEP_TA_REASM_MAX) {
			memcpy(sep_ta_rx.reasm_buf + sep_ta_rx.reasm_len, pdata, dlen);
			sep_ta_rx.reasm_len += dlen;
			sep_ta_rx.reasm_got++;
		} else {
			sep_ta_rx.reasm_active = false;
		}
	}
	if (sep_ta_rx.reasm_active && sep_ta_rx.reasm_got == sep_ta_rx.reasm_total) {
		sep_ta_rx.reasm_active = false;
		if (sep_ta_rx.reasm_len + sep_ta_rx.reasm_tail_len <= SEP_TA_REASM_MAX) {
			memcpy(sep_ta_rx.reasm_buf + sep_ta_rx.reasm_len,
			       sep_ta_rx.reasm_tail, sep_ta_rx.reasm_tail_len);
			sep_ta_rx.reasm_len += sep_ta_rx.reasm_tail_len;
			return sep_ta_deliver_logical(sep_ta_rx.reasm_buf,
						      sep_ta_rx.reasm_len);
		}
	}
	return true;
}

static void sep_ta_report(void *ctx, struct apple_ta_device *ta, u8 id,
			  const u8 *data, size_t len)
{
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	if (id == 0x21 && len >= 1) {
		size_t max_slots = (len - 1) / 108;
		size_t count = min_t(size_t, data[0], max_slots);
		size_t k;

		for (k = 0; k < count; k++) {
			const u8 *slot = data + 1 + 108 * k;

			if (slot[1] >= 1 && slot[1] <= 106)
				taken |= sep_ta_feed_piece(slot + 2, slot[1]);
		}
	} else if (len >= 2 && data[0] >= 1 && (size_t)data[0] + 1 <= len) {
		taken = sep_ta_feed_piece(data + 1, data[0]);
	}
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	if (!taken)
		atomic_inc(&sep_ta.dropped);
}

static ssize_t sep_ta_send_logical(const u8 *cmd, size_t len)
{
	u8 frame[4 + SEP_TA_CHUNK_OUT];
	u8 prev[SEP_TA_CHUNK_OUT] = { 0 };
	size_t blen, n, k;
	int ret;

	if (len < 1)
		return -EINVAL;
	blen = len - 1;
	if (blen <= SEP_TA_DIRECT_MAX) {
		ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, len);
		return ret >= 0 && ret != len ? -EIO : ret;
	}
	n = DIV_ROUND_UP(blen, SEP_TA_CHUNK_OUT);
	for (k = 0; k < n; k++) {
		size_t off = k * SEP_TA_CHUNK_OUT;
		size_t plen = min_t(size_t, SEP_TA_CHUNK_OUT, blen - off);
		u16 word = (k == 0) ? (0x4000 | n) :
			   (k == n - 1) ? (0x8000 | plen) : k;

		frame[0] = 0xfe;
		frame[1] = cmd[0];
		put_unaligned_le16(word, frame + 2);
		memcpy(frame + 4, cmd + 1 + off, plen);
		if (plen < SEP_TA_CHUNK_OUT)
			memcpy(frame + 4 + plen, prev + plen,
			       SEP_TA_CHUNK_OUT - plen);
		memcpy(prev, frame + 4, SEP_TA_CHUNK_OUT);
		ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, frame,
				    sizeof(frame));
		if (ret < 0)
			return ret;
		if (ret != sizeof(frame))
			return -EIO;
	}
	return len;
}

/*
 * Sends one feature report (@cmd[0] is its ID) and, unless @reply_id is 0,
 * waits up to @timeout_ms for the input report with that ID. Returns the
 * reply's length with its ID first, 0 when none was awaited, or an error.
 * Only from the pair callback, which holds sep_ta.lock.
 */
ssize_t sep_stac_ta_command(const u8 *cmd, size_t len, u8 reply_id, u8 *reply,
			    size_t cap, unsigned int timeout_ms)
{
	unsigned long flags;
	ssize_t ret;

	lockdep_assert_held(&sep_ta.lock);
	if (!sep_ta.ta)
		return -ENODEV;
	if (reply_id) {
		if (cap < 1)
			return -EINVAL;
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		reinit_completion(&sep_ta_rx.done);
		sep_ta_rx.buf = reply;
		sep_ta_rx.cap = cap;
		sep_ta_rx.len = 0;
		sep_ta_rx.want = reply_id;
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	}
	sep_ta_resync();
	ret = sep_ta_send_logical(cmd, len);
	if (ret >= 0 && reply_id &&
	    !wait_for_completion_timeout(&sep_ta_rx.done,
					 msecs_to_jiffies(timeout_ms)))
		ret = -ETIMEDOUT;

	if (reply_id) {
		/* No report may land in @reply after this. */
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		sep_ta_rx.want = 0;
		sep_ta_rx.buf = NULL;
		if (ret >= 0)
			ret = sep_ta_rx.len;
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	} else if (ret > 0) {
		ret = 0;
	}
	return ret;
}

/*
 * Reads one feature report into @buf (@len bytes, ID first). Returns the
 * length read. Only from the pair callback.
 */
ssize_t sep_stac_ta_read(u8 id, u8 *buf, size_t len)
{
	int ret;

	lockdep_assert_held(&sep_ta.lock);
	if (!sep_ta.ta)
		return -ENODEV;
	if (len < 1)
		return -EINVAL;
	buf[0] = id;
	ret = apple_ta_get(sep_ta.ta, buf, len);
	if (ret > 0 && buf[0] != id)
		ret = -EPROTO;
	return ret;
}

/*
 * Writing 1 to /sys/module/apple_sep/parameters/ta_pair pairs the attached
 * keyboard, if the enclave reports it unpaired. Nothing pairs otherwise.
 */
static int sep_ta_pair_set(const char *val, const struct kernel_param *kp)
{
	bool go;
	int ret;

	ret = kstrtobool(val, &go);
	if (ret || !go)
		return ret;
	if (!sep_ta.registered)
		return -ENODEV;
	ret = mutex_lock_interruptible(&sep_ta.lock);
	if (ret)
		return ret;
	ret = sep_ta.ta ? sep_ta.pair(sep_ta.ctx) : -ENODEV;
	mutex_unlock(&sep_ta.lock);
	return ret;
}

static const struct kernel_param_ops sep_ta_pair_ops = {
	.set = sep_ta_pair_set,
};
module_param_cb(ta_pair, &sep_ta_pair_ops, NULL, 0200);
MODULE_PARM_DESC(ta_pair, "Write 1 to pair the attached Magic Keyboard with Touch ID");

/*
 * Writing 1 to /sys/module/apple_sep/parameters/ta_session runs the
 * per-connection session for the attached keyboard again, if the enclave
 * reports it paired. It normally runs by itself after identify.
 */
static int sep_ta_session_set(const char *val, const struct kernel_param *kp)
{
	bool go;
	int ret;

	ret = kstrtobool(val, &go);
	if (ret || !go)
		return ret;
	if (!sep_ta.registered)
		return -ENODEV;
	ret = mutex_lock_interruptible(&sep_ta.lock);
	if (ret)
		return ret;
	ret = sep_ta.ta ? sep_ta.session(sep_ta.ctx) : -ENODEV;
	mutex_unlock(&sep_ta.lock);
	return ret;
}

static const struct kernel_param_ops sep_ta_session_ops = {
	.set = sep_ta_session_set,
};
module_param_cb(ta_session, &sep_ta_session_ops, NULL, 0200);
MODULE_PARM_DESC(ta_session,
		 "Write 1 to run the per-connection session for the attached Magic Keyboard with Touch ID");

/*
 * Research interface (ta_research=1 only): one raw operation of the enclave's
 * trusted-accessory service per write of [u16 opcode][u16 reply_max][body];
 * the following read returns [u32 kind][u32 status][body].
 */
#define SEP_TA_RAW_MAX	0x8000

struct sep_ta_raw {
	struct mutex lock;
	size_t len;
	u8 out[SEP_TA_RAW_MAX + 8];
};

static int sep_ta_raw_open(struct inode *inode, struct file *file)
{
	struct sep_ta_raw *r = kvzalloc(sizeof(*r), GFP_KERNEL);

	if (!r)
		return -ENOMEM;
	mutex_init(&r->lock);
	file->private_data = r;
	return 0;
}

static int sep_ta_raw_release(struct inode *inode, struct file *file)
{
	kvfree(file->private_data);
	return 0;
}

static ssize_t sep_ta_raw_write(struct file *file, const char __user *ubuf,
				size_t len, loff_t *ppos)
{
	struct sep_ta_raw *r = file->private_data;
	ssize_t ret;
	u16 max;
	u8 *req;

	if (len < 4 || len > SEP_TA_RAW_MAX)
		return -EINVAL;
	req = memdup_user(ubuf, len);
	if (IS_ERR(req))
		return PTR_ERR(req);
	max = get_unaligned_le16(req + 2);
	if (max > SEP_TA_RAW_MAX - 64) {
		kfree(req);
		return -EINVAL;
	}
	mutex_lock(&r->lock);
	ret = sep_ta.raw(sep_ta.ctx, get_unaligned_le16(req), req + 4, len - 4,
			 r->out, (size_t)max + 8);
	r->len = ret > 0 ? ret : 0;
	mutex_unlock(&r->lock);
	kfree(req);
	return ret < 0 ? ret : len;
}

static ssize_t sep_ta_raw_read(struct file *file, char __user *ubuf,
			       size_t len, loff_t *ppos)
{
	struct sep_ta_raw *r = file->private_data;
	ssize_t ret;

	mutex_lock(&r->lock);
	ret = min(len, r->len);
	if (copy_to_user(ubuf, r->out, ret))
		ret = -EFAULT;
	mutex_unlock(&r->lock);
	return ret;
}

static const struct file_operations sep_ta_raw_fops = {
	.owner = THIS_MODULE,
	.open = sep_ta_raw_open,
	.release = sep_ta_raw_release,
	.write = sep_ta_raw_write,
	.read = sep_ta_raw_read,
	.llseek = noop_llseek,
};

static const struct apple_ta_client_ops sep_ta_ops = {
	.attach = sep_ta_attach,
	.detach = sep_ta_detach,
	.report = sep_ta_report,
};

int sep_stac_ta_register(void *ctx, sep_stac_ta_event_fn attached,
			 sep_stac_ta_event_fn detached,
			 sep_stac_ta_identify_fn identify,
			 sep_stac_ta_pair_fn pair,
			 sep_stac_ta_session_fn session,
			 sep_stac_ta_raw_fn raw)
{
	int ret;

	if (sep_ta.registered)
		return -EBUSY;
	INIT_WORK(&sep_ta.identify_work, sep_ta_identify_work);
	init_completion(&sep_ta_rx.done);
	sep_ta.pair = pair;
	sep_ta.session = session;
	sep_ta.raw = raw;
	sep_ta.ctx = ctx;
	sep_ta.attached = attached;
	sep_ta.detached = detached;
	sep_ta.identify = identify;
	sep_ta.registered = true;
	ret = apple_ta_register_client(&sep_ta_ops, ctx);
	if (ret)
		sep_ta.registered = false;
	else if (ta_research) {
		sep_ta.debugfs = debugfs_create_dir("apple-sep-stac", NULL);
		debugfs_create_file("raw", 0600, sep_ta.debugfs, NULL,
				    &sep_ta_raw_fops);
	}
	return ret;
}

void sep_stac_ta_unregister(void)
{
	if (!sep_ta.registered)
		return;
	debugfs_remove_recursive(sep_ta.debugfs);
	sep_ta.debugfs = NULL;
	/* Detaches every keyboard; the work then finds none. */
	apple_ta_unregister_client(&sep_ta_ops);
	cancel_work_sync(&sep_ta.identify_work);
	sep_ta.registered = false;
}

void sep_stac_ta_identify(void)
{
	if (sep_ta.registered)
		queue_work(system_freezable_wq, &sep_ta.identify_work);
}

int sep_stac_ta_capture_arm(bool enable)
{
	u8 cmd[2] = { enable ? 0x7a : 0x78, 0x00 };
	unsigned long flags;
	int ret;

	mutex_lock(&sep_ta.lock);
	if (!sep_ta.ta) {
		mutex_unlock(&sep_ta.lock);
		return -ENODEV;
	}
	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	sep_ta_rx.cap_armed = enable;
	if (enable)
		WRITE_ONCE(sep_ta_rx.cap_ready, false);
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	if (enable)
		sep_ta_resync();
	ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, sizeof(cmd));
	if (ret < 0 && enable) {
		/* The keyboard was not armed: take no frames for a verify. */
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		sep_ta_rx.cap_armed = false;
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	}
	mutex_unlock(&sep_ta.lock);
	return ret < 0 ? ret : 0;
}

size_t sep_stac_ta_capture_len(void)
{
	return SEP_TA_B6_LEN;
}

bool sep_stac_ta_capture_ready(void)
{
	return READ_ONCE(sep_ta_rx.cap_ready);
}

ssize_t sep_stac_ta_capture_take(u8 *out, size_t cap)
{
	unsigned long flags;
	ssize_t ret = 0;

	if (cap < SEP_TA_B6_LEN)
		return -EINVAL;
	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	if (READ_ONCE(sep_ta_rx.cap_ready)) {
		memcpy(out, sep_ta_rx.cap_buf, SEP_TA_B6_LEN);
		WRITE_ONCE(sep_ta_rx.cap_ready, false);
		ret = SEP_TA_B6_LEN;
	}
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	return ret;
}

#else /* !IS_REACHABLE(CONFIG_HID_APPLE_TA) */

int sep_stac_ta_register(void *ctx, sep_stac_ta_event_fn attached,
			 sep_stac_ta_event_fn detached,
			 sep_stac_ta_identify_fn identify,
			 sep_stac_ta_pair_fn pair,
			 sep_stac_ta_session_fn session,
			 sep_stac_ta_raw_fn raw)
{
	return -EOPNOTSUPP;
}

ssize_t sep_stac_ta_command(const u8 *cmd, size_t len, u8 reply_id, u8 *reply,
			    size_t cap, unsigned int timeout_ms)
{
	return -ENODEV;
}

ssize_t sep_stac_ta_read(u8 id, u8 *buf, size_t len)
{
	return -ENODEV;
}

void sep_stac_ta_unregister(void)
{
}

void sep_stac_ta_identify(void)
{
}

bool sep_stac_ta_autopair(void)
{
	return false;
}

int sep_stac_ta_capture_arm(bool enable)
{
	return -ENODEV;
}

bool sep_stac_ta_capture_ready(void)
{
	return false;
}

size_t sep_stac_ta_capture_len(void)
{
	return 0;
}

ssize_t sep_stac_ta_capture_take(u8 *out, size_t cap)
{
	return 0;
}

#endif
