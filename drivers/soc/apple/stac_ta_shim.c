// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Keyboard side of the enclave's trusted-accessory client (stac_client.rs)
 * and Magic Keyboard Touch ID biometric capture channel (sbio.rs).
 */

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/hid.h>
#include <linux/hid-apple-ta.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "shim.h"

#if IS_REACHABLE(CONFIG_HID_APPLE_TA)

#define TA_BIO_IMAGE_BODY_LEN	10817	/* 10752 image + 17 meta + 48 crypto */
#define TA_BIO_REPORT_ERROR	0xb4
#define TA_BIO_REPORT_FINGER	0xb5
#define TA_BIO_REPORT_IMAGE	0xb6
#define TA_BIO_CMD_IDLE		0x78
#define TA_STANDBY_MAX		4

static struct {
	struct mutex lock;
	spinlock_t state_lock;
	struct apple_ta_device *ta;
	struct apple_ta_device *standby[TA_STANDBY_MAX];
	u8 standby_count;
	void *ctx;
	sep_stac_ta_event_fn attached;
	sep_stac_ta_event_fn detached;
	sep_stac_ta_event_fn grace_expired;
	sep_stac_ta_identify_fn identify;
	sep_stac_ta_pair_fn pair;
	sep_stac_ta_session_fn session;
	sep_stac_ta_authorize_fn authorize;
	struct work_struct identify_work;
	struct work_struct bio_work;
	struct delayed_work grace_work;
	bool registered;
} sep_ta = {
	.lock = __MUTEX_INITIALIZER(sep_ta.lock),
	.state_lock = __SPIN_LOCK_UNLOCKED(sep_ta.state_lock),
};

/* One in-flight synchronous TACP command awaiting its reply report ID. */
static struct {
	spinlock_t lock;
	struct completion done;
	u8 want;
	u8 *buf;
	size_t cap;
	size_t len;
	bool detached;
	bool sleeping;
	bool aborted;
} sep_ta_rx = {
	.lock = __SPIN_LOCK_UNLOCKED(sep_ta_rx.lock),
	.done = COMPLETION_INITIALIZER(sep_ta_rx.done),
};

/*
 * A placement brackets the image with two 10-byte reports (including
 * the report ID). See aurora-silicon/linux#4426, comment 7517364670.
 * Never infer lift from elapsed time.
 *
 * The image is 10817 bytes and reaches the host in about a hundred
 * transport segments, while each finger report is one unfragmented
 * sub-record. A finger report can therefore overtake the image it brackets:
 *
 * - A quick lift delivers the closing finger report before the image has
 *   been reassembled. TA_EARLY_UP holds that lift until the image lands.
 * - A light brush gives two finger reports and no image. The next finger
 *   report in TA_EARLY_UP is the down edge of a new placement.
 * - A finger that rested on the sensor across a re-arm gives no down edge
 *   in this arm cycle. The image still needs its closing finger report
 *   before the placement counts as lifted.
 *
 * With that last rule a down edge no longer ties an image to the arm cycle
 * it completes in. sep_ta_report() does that instead: it drops an image whose
 * first segment arrived before the reader was armed, since a capture that a
 * cancelled prompt left in transit would otherwise answer the next prompt.
 *
 * The reports are counted: which edge one carries is not decoded. A lift that
 * arrives only after a re-arm therefore reads as a touch, the touch after it
 * as a quick lift, and the capture can end with that finger still down.
 */
enum ta_touch {
	TA_WAIT_DOWN,
	TA_DOWN,
	TA_EARLY_UP,
	TA_WAIT_UP,
	TA_UP,
	TA_INVALID,
};

static enum ta_touch ta_touch_event(enum ta_touch state, u8 id, size_t len)
{
	if (id == TA_BIO_REPORT_IMAGE) {
		switch (state) {
		case TA_WAIT_DOWN:
		case TA_DOWN:
			return TA_WAIT_UP;
		case TA_EARLY_UP:
			return TA_UP;
		default:
			return TA_INVALID;
		}
	}
	if (id != TA_BIO_REPORT_FINGER || len != 9)
		return state;
	switch (state) {
	case TA_WAIT_DOWN:
		return TA_DOWN;
	case TA_DOWN:
		return TA_EARLY_UP;
	case TA_EARLY_UP:
		return TA_DOWN;
	case TA_WAIT_UP:
		return TA_UP;
	default:
		return TA_INVALID;
	}
}

/* Biometric image capture state from the keyboard's Mesa sensor. */
static struct {
	spinlock_t lock;
	wait_queue_head_t wq;
	/* A single capture owner queues at most one arm or idle command. */
	u8 pending_cmd;
	bool deferred;
	bool armed;
	/* When armed was last set; an image that began earlier is not ours. */
	ktime_t armed_at;
	bool img_ready;
	enum ta_touch touch;
	bool detached;
	u8 *img_buf;
	size_t img_len;
} sep_ta_bio = {
	.lock = __SPIN_LOCK_UNLOCKED(sep_ta_bio.lock),
	.wq = __WAIT_QUEUE_HEAD_INITIALIZER(sep_ta_bio.wq),
};

static void sep_ta_report(void *ctx, struct apple_ta_device *ta, u8 id,
			  const u8 *data, size_t len, ktime_t first)
{
	unsigned long flags;

	/* Ignore reports from standby transports not currently active. */
	if (ta != READ_ONCE(sep_ta.ta))
		return;

	/* Biometric sensor reports (0xb4..0xb7). */
	if (id == TA_BIO_REPORT_IMAGE) {
		bool bad_len = false;

		spin_lock_irqsave(&sep_ta_bio.lock, flags);
		if (sep_ta_bio.armed && !sep_ta_bio.img_ready && sep_ta_bio.img_buf &&
		    ktime_compare(first, sep_ta_bio.armed_at) >= 0) {
			if (len == TA_BIO_IMAGE_BODY_LEN) {
				sep_ta_bio.touch = ta_touch_event(sep_ta_bio.touch, id, len);
				memcpy(sep_ta_bio.img_buf, data, len);
				sep_ta_bio.img_len = len;
				sep_ta_bio.img_ready = true;
				wake_up_all(&sep_ta_bio.wq);
			} else {
				bad_len = true;
			}
		}
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
		if (bad_len)
			pr_warn_ratelimited("apple-sep: ta bio image unexpected len %zu (expected %u)\n",
					    len, TA_BIO_IMAGE_BODY_LEN);
		return;
	}
	if (id == TA_BIO_REPORT_FINGER) {
		spin_lock_irqsave(&sep_ta_bio.lock, flags);
		if ((sep_ta_bio.armed && !sep_ta_bio.img_ready) ||
		    sep_ta_bio.touch == TA_WAIT_UP) {
			sep_ta_bio.touch = ta_touch_event(sep_ta_bio.touch, id, len);
			if (sep_ta_bio.touch == TA_UP)
				wake_up_all(&sep_ta_bio.wq);
		}
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
		return;
	}
	if (id == TA_BIO_REPORT_ERROR) {
		pr_debug("apple-sep: ta bio error report (len=%zu)\n", len);
		return;
	}

	/* Synchronous TACP reply delivery. */
	{
		size_t overflow_got = 0, overflow_cap = 0;

		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		if (sep_ta_rx.want && id == sep_ta_rx.want && sep_ta_rx.buf) {
			size_t total = len + 1;

			if (total <= sep_ta_rx.cap) {
				sep_ta_rx.buf[0] = id;
				memcpy(sep_ta_rx.buf + 1, data, len);
				sep_ta_rx.len = total;
			} else {
				overflow_got = total;
				overflow_cap = sep_ta_rx.cap;
				sep_ta_rx.len = 0;
			}
			sep_ta_rx.want = 0;
			complete(&sep_ta_rx.done);
		}
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
		if (overflow_got)
			pr_warn_ratelimited("apple-sep: stac: reply 0x%02x overflow (%zu > %zu)\n",
					    id, overflow_got, overflow_cap);
	}
}

static void sep_ta_identify_work(struct work_struct *work)
{
	mutex_lock(&sep_ta.lock);
	if (READ_ONCE(sep_ta.registered) && sep_ta.ta && sep_ta.identify)
		sep_ta.identify(sep_ta.ctx);
	mutex_unlock(&sep_ta.lock);
}

static void sep_ta_grace_work(struct work_struct *work)
{
	sep_stac_ta_event_fn fn = NULL;
	void *ctx = NULL;
	unsigned long flags;

	spin_lock_irqsave(&sep_ta.state_lock, flags);
	if (sep_ta.registered) {
		fn = sep_ta.grace_expired;
		ctx = sep_ta.ctx;
	}
	spin_unlock_irqrestore(&sep_ta.state_lock, flags);

	if (fn)
		fn(ctx);
}

/*
 * Only command traffic resumes on attach. A waiter for the old capture
 * must still see detached after a fast reconnect or standby promotion.
 * Only arming a new capture clears the biometric disconnect.
 */
static void sep_ta_resume_commands(void)
{
	unsigned long flags;

	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	sep_ta_rx.detached = false;
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
}

static void sep_ta_attach(void *ctx, struct apple_ta_device *ta)
{
	sep_stac_ta_event_fn attached_fn = NULL;

	mutex_lock(&sep_ta.lock);
	if (!READ_ONCE(sep_ta.registered)) {
		mutex_unlock(&sep_ta.lock);
		return;
	}
	if (sep_ta.ta) {
		u8 i;
		bool queued = false;

		for (i = 0; i < sep_ta.standby_count; i++) {
			if (sep_ta.standby[i] == ta) {
				queued = true;
				break;
			}
		}
		if (!queued && sep_ta.standby_count < TA_STANDBY_MAX) {
			sep_ta.standby[sep_ta.standby_count++] = ta;
			pr_info("apple-sep: stac: secondary Touch ID transport queued as standby\n");
		} else if (!queued) {
			pr_info("apple-sep: stac: standby queue full, ignoring extra Touch ID transport\n");
		}
		mutex_unlock(&sep_ta.lock);
		return;
	}
	WRITE_ONCE(sep_ta.ta, ta);
	sep_ta_resume_commands();
	attached_fn = sep_ta.attached;
	mutex_unlock(&sep_ta.lock);

	if (attached_fn)
		attached_fn(ctx);
}

static void sep_ta_detach(void *ctx, struct apple_ta_device *ta)
{
	unsigned long flags;
	bool ours = false;
	sep_stac_ta_event_fn detached_fn = NULL;
	sep_stac_ta_event_fn attached_fn = NULL;

	/*
	 * Wake any in-flight command, authorization poll, or biometric capture
	 * BEFORE taking sep_ta.lock so disconnect never stalls on timeouts.
	 */
	if (READ_ONCE(sep_ta.ta) == ta) {
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		sep_ta_rx.detached = true;
		if (sep_ta_rx.want) {
			sep_ta_rx.want = 0;
			sep_ta_rx.len = 0;
			complete(&sep_ta_rx.done);
		}
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);

		sep_ta_bio_notify_detach();
	}

	mutex_lock(&sep_ta.lock);
	if (sep_ta.ta == ta) {
		WRITE_ONCE(sep_ta.ta, NULL);
		/*
		 * Re-notify under sep_ta.lock so a racing sep_ta_bio_arm_locked() that
		 * ran between our pre-lock wake and lock acquisition cannot leave
		 * sep_ta_bio.detached cleared or armed set.
		 */
		sep_ta_bio_notify_detach();
		ours = true;
		detached_fn = sep_ta.detached;
	} else {
		u8 i;

		for (i = 0; i < sep_ta.standby_count; i++) {
			if (sep_ta.standby[i] == ta) {
				sep_ta.standby_count--;
				for (; i < sep_ta.standby_count; i++)
					sep_ta.standby[i] = sep_ta.standby[i + 1];
				sep_ta.standby[sep_ta.standby_count] = NULL;
				break;
			}
		}
	}
	mutex_unlock(&sep_ta.lock);

	if (!ours)
		return;

	if (detached_fn)
		detached_fn(ctx);

	/* Promote a standby transport (e.g. USB <-> BT switch) if still live. */
	mutex_lock(&sep_ta.lock);
	if (READ_ONCE(sep_ta.registered) && !sep_ta.ta &&
	    sep_ta.standby_count > 0) {
		struct apple_ta_device *next = sep_ta.standby[0];
		u8 i;

		sep_ta.standby_count--;
		for (i = 0; i < sep_ta.standby_count; i++)
			sep_ta.standby[i] = sep_ta.standby[i + 1];
		sep_ta.standby[sep_ta.standby_count] = NULL;

		WRITE_ONCE(sep_ta.ta, next);
		sep_ta_resume_commands();
		attached_fn = sep_ta.attached;
		pr_info("apple-sep: stac: promoting standby Touch ID transport\n");
	}
	mutex_unlock(&sep_ta.lock);

	if (attached_fn)
		attached_fn(ctx);
}

/* A command waiter can hold both the transport and lifecycle mutexes. */
void sep_stac_ta_sleep(bool entering)
{
	unsigned long flags;

	spin_lock_irqsave(&sep_ta_rx.lock, flags);
	WRITE_ONCE(sep_ta_rx.sleeping, entering);
	if (entering && sep_ta_rx.want) {
		/* A fast suspend abort must not revive the cancelled request. */
		sep_ta_rx.want = 0;
		sep_ta_rx.aborted = true;
		complete(&sep_ta_rx.done);
	}
	spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
}

ssize_t sep_stac_ta_command(const u8 *cmd, size_t len, u8 reply_id, u8 *reply,
			    size_t cap, unsigned int timeout_ms)
{
	unsigned long flags;
	ssize_t ret;

	lockdep_assert_held(&sep_ta.lock);
	if (READ_ONCE(sep_ta_rx.sleeping))
		return -EHOSTDOWN;
	if (!sep_ta.ta || READ_ONCE(sep_ta_rx.detached))
		return -ENODEV;
	if (reply_id) {
		if (!reply || cap < 1)
			return -EINVAL;
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		if (sep_ta_rx.detached) {
			spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
			return -ENODEV;
		}
		if (sep_ta_rx.sleeping) {
			spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
			return -EHOSTDOWN;
		}
		sep_ta_rx.aborted = false;
		reinit_completion(&sep_ta_rx.done);
		sep_ta_rx.buf = reply;
		sep_ta_rx.cap = cap;
		sep_ta_rx.len = 0;
		sep_ta_rx.want = reply_id;
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	}
	ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, len);
	if (ret >= 0 && ret != (ssize_t)len)
		ret = -EIO;
	if (ret >= 0 && reply_id &&
	    !wait_for_completion_timeout(&sep_ta_rx.done,
					 msecs_to_jiffies(timeout_ms)))
		ret = -ETIMEDOUT;

	if (reply_id) {
		spin_lock_irqsave(&sep_ta_rx.lock, flags);
		sep_ta_rx.want = 0;
		sep_ta_rx.buf = NULL;
		if (ret >= 0) {
			if (sep_ta_rx.aborted)
				ret = -EHOSTDOWN;
			else if (sep_ta_rx.len)
				ret = (ssize_t)sep_ta_rx.len;
			else if (sep_ta_rx.detached)
				ret = -ENODEV;
			else
				ret = -EOVERFLOW;
		}
		spin_unlock_irqrestore(&sep_ta_rx.lock, flags);
	} else if (ret > 0) {
		ret = 0;
	}
	return ret;
}

ssize_t sep_stac_ta_read(u8 id, u8 *buf, size_t len)
{
	int ret;

	lockdep_assert_held(&sep_ta.lock);
	if (READ_ONCE(sep_ta_rx.sleeping))
		return -EHOSTDOWN;
	if (!sep_ta.ta || READ_ONCE(sep_ta_rx.detached))
		return -ENODEV;
	if (!buf || len < 1)
		return -EINVAL;
	buf[0] = id;
	ret = apple_ta_get(sep_ta.ta, buf, len);
	if (ret > 0 && buf[0] != id)
		ret = -EPROTO;
	return ret;
}

/* Biometric sensor control & capture API for sbio.rs. */
static void sep_ta_bio_clear_locked(void)
{
	lockdep_assert_held(&sep_ta_bio.lock);
	sep_ta_bio.touch = TA_WAIT_DOWN;
	sep_ta_bio.armed = false;
	sep_ta_bio.img_ready = false;
	if (sep_ta_bio.img_buf && sep_ta_bio.img_len) {
		memzero_explicit(sep_ta_bio.img_buf, sep_ta_bio.img_len);
		sep_ta_bio.img_len = 0;
	}
}

static void sep_ta_bio_send_pending_locked(void)
{
	u8 cmd[2] = {};
	unsigned long flags;

	lockdep_assert_held(&sep_ta.lock);
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	cmd[0] = sep_ta_bio.pending_cmd;
	sep_ta_bio.pending_cmd = 0;
	if (!cmd[0] || sep_ta_bio.detached || !sep_ta.ta ||
	    !READ_ONCE(sep_ta.registered) || READ_ONCE(sep_ta_rx.detached) ||
	    READ_ONCE(sep_ta_rx.sleeping)) {
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
		return;
	}
	sep_ta_bio.armed = cmd[0] != TA_BIO_CMD_IDLE;
	sep_ta_bio.armed_at = ktime_get();
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	if (apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, sizeof(cmd)) < 0 &&
	    cmd[0] != TA_BIO_CMD_IDLE)
		sep_ta_bio_notify_detach();
}

static void sep_ta_bio_work(struct work_struct *work)
{
	mutex_lock(&sep_ta.lock);
	sep_ta_bio_send_pending_locked();
	mutex_unlock(&sep_ta.lock);
}

void sep_ta_bio_lock(void)
{
	mutex_lock(&sep_ta.lock);
	/* A keyboard-only capture must follow any preceding deferred idle. */
	sep_ta_bio_send_pending_locked();
}

bool sep_ta_bio_trylock(void)
{
	unsigned long flags;
	bool busy;

	if (!mutex_trylock(&sep_ta.lock))
		return false;
	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	busy = sep_ta_bio.pending_cmd != 0;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	if (busy)
		mutex_unlock(&sep_ta.lock);
	return !busy;
}

int sep_ta_bio_queue_locked(u8 mode)
{
	unsigned long flags;

	lockdep_assert_held(&sep_ta.lock);
	if (!READ_ONCE(sep_ta.registered) || !sep_ta.ta ||
	    READ_ONCE(sep_ta_rx.detached) || READ_ONCE(sep_ta_rx.sleeping))
		return -ENODEV;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.detached = false;
	sep_ta_bio.deferred = true;
	sep_ta_bio.pending_cmd = mode;
	queue_work(system_freezable_wq, &sep_ta.bio_work);
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	return 0;
}

void sep_ta_bio_unlock(void)
{
	mutex_unlock(&sep_ta.lock);
}

int sep_ta_bio_arm_locked(u8 mode)
{
	u8 cmd[2] = { mode, 0x00 };
	unsigned long flags;
	int ret;

	lockdep_assert_held(&sep_ta.lock);
	if (!sep_ta.ta || READ_ONCE(sep_ta_rx.detached))
		return -ENODEV;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.detached = false;
	sep_ta_bio.deferred = false;
	sep_ta_bio.armed = true;
	sep_ta_bio.armed_at = ktime_get();
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	ret = apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, sizeof(cmd));
	if (ret < 0) {
		spin_lock_irqsave(&sep_ta_bio.lock, flags);
		sep_ta_bio_clear_locked();
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	} else {
		ret = 0;
	}
	return ret;
}

void sep_ta_bio_idle(void)
{
	u8 cmd[2] = { TA_BIO_CMD_IDLE, 0x00 };
	unsigned long flags;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	if (sep_ta_bio.deferred || sep_ta_bio.detached) {
		/* Cancel an unsent arm. Otherwise idle after the in-flight send. */
		if (sep_ta_bio.pending_cmd || sep_ta_bio.detached ||
		    !READ_ONCE(sep_ta.registered)) {
			sep_ta_bio.pending_cmd = 0;
		} else {
			sep_ta_bio.pending_cmd = TA_BIO_CMD_IDLE;
			queue_work(system_freezable_wq, &sep_ta.bio_work);
		}
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
		return;
	}
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	mutex_lock(&sep_ta.lock);
	if (sep_ta.ta && !READ_ONCE(sep_ta_bio.detached))
		apple_ta_send(sep_ta.ta, HID_FEATURE_REPORT, cmd, sizeof(cmd));
	mutex_unlock(&sep_ta.lock);
}

void sep_ta_bio_notify_detach(void)
{
	unsigned long flags;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio_clear_locked();
	sep_ta_bio.pending_cmd = 0;
	sep_ta_bio.detached = true;
	wake_up_all(&sep_ta_bio.wq);
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
}

bool sep_stac_ta_is_detached(void)
{
	return READ_ONCE(sep_ta_rx.detached) || !READ_ONCE(sep_ta.ta);
}

bool sep_ta_bio_is_detached(void)
{
	return READ_ONCE(sep_ta_bio.detached);
}

bool sep_ta_bio_has_image(void)
{
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	ready = sep_ta_bio.img_ready;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	return ready;
}

ssize_t sep_ta_bio_take_image(u8 *out, size_t max)
{
	unsigned long flags;
	ssize_t ret = -EAGAIN;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	if (sep_ta_bio.img_ready && sep_ta_bio.img_buf) {
		if (sep_ta_bio.img_len <= max) {
			memcpy(out, sep_ta_bio.img_buf, sep_ta_bio.img_len);
			ret = (ssize_t)sep_ta_bio.img_len;
		} else {
			ret = -EOVERFLOW;
		}
		memzero_explicit(sep_ta_bio.img_buf, sep_ta_bio.img_len);
		sep_ta_bio.img_len = 0;
		sep_ta_bio.img_ready = false;
		sep_ta_bio.armed = false;
	}
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	return ret;
}

/* Reports that do not form one placement cannot be repaired after the fact. */
bool sep_ta_bio_lift_failed(void)
{
	unsigned long flags;
	bool failed;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	failed = sep_ta_bio.detached || sep_ta_bio.touch == TA_INVALID;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	return failed;
}

static bool sep_ta_lift_done(void)
{
	unsigned long flags;
	bool done;

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	done = sep_ta_bio.touch == TA_UP || sep_ta_bio.detached;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
	return done;
}

bool sep_ta_bio_wait_lift_ms(unsigned int ms)
{
	wait_event_timeout(sep_ta_bio.wq, sep_ta_lift_done(), msecs_to_jiffies(ms));
	return sep_ta_lift_done() && !sep_ta_bio_is_detached();
}

bool sep_ta_bio_wait_ms(unsigned int ms)
{
	wait_event_timeout(sep_ta_bio.wq,
			   sep_ta_bio_has_image() || READ_ONCE(sep_ta_bio.detached),
			   msecs_to_jiffies(ms));
	return sep_ta_bio_has_image();
}

/* Per-device sysfs control callbacks (/sys/bus/hid/devices/.../touchid/). */
static int sep_ta_pair_op(void *ctx, struct apple_ta_device *ta)
{
	int ret;

	ret = mutex_lock_interruptible(&sep_ta.lock);
	if (ret)
		return ret;
	ret = (READ_ONCE(sep_ta.registered) && sep_ta.ta == ta && sep_ta.pair) ?
		sep_ta.pair(ctx) : -ENODEV;
	mutex_unlock(&sep_ta.lock);
	return ret;
}

static int sep_ta_authorize_op(void *ctx, struct apple_ta_device *ta)
{
	int ret;

	ret = mutex_lock_interruptible(&sep_ta.lock);
	if (ret)
		return ret;
	ret = (READ_ONCE(sep_ta.registered) && sep_ta.ta == ta && sep_ta.authorize) ?
		sep_ta.authorize(ctx) : -ENODEV;
	mutex_unlock(&sep_ta.lock);
	return ret;
}

static int sep_ta_session_op(void *ctx, struct apple_ta_device *ta)
{
	int ret;

	ret = mutex_lock_interruptible(&sep_ta.lock);
	if (ret)
		return ret;
	ret = (READ_ONCE(sep_ta.registered) && sep_ta.ta == ta && sep_ta.session) ?
		sep_ta.session(ctx) : -ENODEV;
	mutex_unlock(&sep_ta.lock);
	return ret;
}

/* A USB reset is a new channel on the same transport. Keep standby order. */
static void sep_ta_reset(void *ctx, struct apple_ta_device *ta)
{
	mutex_lock(&sep_ta.lock);
	if (READ_ONCE(sep_ta.registered) && sep_ta.ta == ta) {
		sep_ta_bio_notify_detach();
		if (sep_ta.detached)
			sep_ta.detached(ctx);
		if (sep_ta.attached)
			sep_ta.attached(ctx);
	}
	mutex_unlock(&sep_ta.lock);
}

static const struct apple_ta_client_ops sep_ta_ops = {
	.attach = sep_ta_attach,
	.detach = sep_ta_detach,
	.reset = sep_ta_reset,
	.report = sep_ta_report,
	.pair = sep_ta_pair_op,
	.authorize = sep_ta_authorize_op,
	.session = sep_ta_session_op,
};

int sep_stac_ta_register(void *ctx, sep_stac_ta_event_fn attached,
			 sep_stac_ta_event_fn detached,
			 sep_stac_ta_event_fn grace_expired,
			 sep_stac_ta_identify_fn identify,
			 sep_stac_ta_pair_fn pair,
			 sep_stac_ta_session_fn session,
			 sep_stac_ta_authorize_fn authorize)
{
	unsigned long flags;
	u8 *buf;
	int ret;

	buf = kzalloc(TA_BIO_IMAGE_BODY_LEN, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&sep_ta.lock);
	if (READ_ONCE(sep_ta.registered)) {
		mutex_unlock(&sep_ta.lock);
		kfree(buf);
		return -EBUSY;
	}

	INIT_WORK(&sep_ta.bio_work, sep_ta_bio_work);
	INIT_WORK(&sep_ta.identify_work, sep_ta_identify_work);
	INIT_DELAYED_WORK(&sep_ta.grace_work, sep_ta_grace_work);
	reinit_completion(&sep_ta_rx.done);

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	sep_ta_bio.img_buf = buf;
	sep_ta_bio.img_len = 0;
	sep_ta_bio.img_ready = false;
	sep_ta_bio.armed = false;
	sep_ta_bio.detached = false;
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	spin_lock_irqsave(&sep_ta.state_lock, flags);
	sep_ta.pair = pair;
	sep_ta.session = session;
	sep_ta.authorize = authorize;
	sep_ta.ctx = ctx;
	sep_ta.attached = attached;
	sep_ta.detached = detached;
	sep_ta.grace_expired = grace_expired;
	sep_ta.identify = identify;
	sep_ta.standby_count = 0;
	WRITE_ONCE(sep_ta.registered, true);
	spin_unlock_irqrestore(&sep_ta.state_lock, flags);
	mutex_unlock(&sep_ta.lock);

	ret = apple_ta_register_client(&sep_ta_ops, ctx);
	if (ret) {
		spin_lock_irqsave(&sep_ta.state_lock, flags);
		WRITE_ONCE(sep_ta.registered, false);
		spin_unlock_irqrestore(&sep_ta.state_lock, flags);

		spin_lock_irqsave(&sep_ta_bio.lock, flags);
		buf = sep_ta_bio.img_buf;
		sep_ta_bio.img_buf = NULL;
		spin_unlock_irqrestore(&sep_ta_bio.lock, flags);
		kfree(buf);
	}
	return ret;
}

void sep_stac_ta_unregister(void)
{
	unsigned long flags;
	u8 *buf;

	/* Stop any new work queueing or param invocations before teardown. */
	spin_lock_irqsave(&sep_ta.state_lock, flags);
	if (!sep_ta.registered) {
		spin_unlock_irqrestore(&sep_ta.state_lock, flags);
		return;
	}
	WRITE_ONCE(sep_ta.registered, false);
	spin_unlock_irqrestore(&sep_ta.state_lock, flags);

	apple_ta_unregister_client(&sep_ta_ops);
	cancel_work_sync(&sep_ta.bio_work);
	cancel_work_sync(&sep_ta.identify_work);
	cancel_delayed_work_sync(&sep_ta.grace_work);

	mutex_lock(&sep_ta.lock);
	WRITE_ONCE(sep_ta.ta, NULL);
	sep_ta.standby_count = 0;
	sep_ta.pair = NULL;
	sep_ta.session = NULL;
	sep_ta.authorize = NULL;
	sep_ta.identify = NULL;
	sep_ta.attached = NULL;
	sep_ta.detached = NULL;
	sep_ta.grace_expired = NULL;
	sep_ta.ctx = NULL;
	mutex_unlock(&sep_ta.lock);

	spin_lock_irqsave(&sep_ta_bio.lock, flags);
	buf = sep_ta_bio.img_buf;
	sep_ta_bio.img_buf = NULL;
	sep_ta_bio.img_len = 0;
	sep_ta_bio.img_ready = false;
	sep_ta_bio.armed = false;
	sep_ta_bio.pending_cmd = 0;
	sep_ta_bio.detached = true;
	wake_up_all(&sep_ta_bio.wq);
	spin_unlock_irqrestore(&sep_ta_bio.lock, flags);

	if (buf) {
		memzero_explicit(buf, TA_BIO_IMAGE_BODY_LEN);
		kfree(buf);
	}
}

/* Pairing here can replace another OS's pairing for the same Mac. */
static bool ta_autopair;
module_param(ta_autopair, bool, 0644);
MODULE_PARM_DESC(ta_autopair,
		 "Pair unpaired Touch ID keyboards on attach (may replace the macOS pairing)");

bool sep_stac_ta_autopair(void)
{
	return READ_ONCE(ta_autopair);
}

void sep_stac_ta_identify(void)
{
	unsigned long flags;

	spin_lock_irqsave(&sep_ta.state_lock, flags);
	if (sep_ta.registered)
		queue_work(system_freezable_wq, &sep_ta.identify_work);
	spin_unlock_irqrestore(&sep_ta.state_lock, flags);
}

void sep_stac_ta_grace_start(unsigned int delay_ms)
{
	unsigned long flags;

	spin_lock_irqsave(&sep_ta.state_lock, flags);
	if (sep_ta.registered)
		mod_delayed_work(system_freezable_wq, &sep_ta.grace_work,
				 msecs_to_jiffies(delay_ms));
	spin_unlock_irqrestore(&sep_ta.state_lock, flags);
}

void sep_stac_ta_grace_cancel(void)
{
	cancel_delayed_work(&sep_ta.grace_work);
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_ENABLED(CONFIG_APPLE_SEP_KUNIT_TEST)
#include "stac_ta_shim_test.c"
#endif

#else /* !IS_REACHABLE(CONFIG_HID_APPLE_TA) */

int sep_stac_ta_register(void *ctx, sep_stac_ta_event_fn attached,
			 sep_stac_ta_event_fn detached,
			 sep_stac_ta_event_fn grace_expired,
			 sep_stac_ta_identify_fn identify,
			 sep_stac_ta_pair_fn pair,
			 sep_stac_ta_session_fn session,
			 sep_stac_ta_authorize_fn authorize)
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

void sep_stac_ta_unregister(void) {}
bool sep_stac_ta_autopair(void)
{
	return false;
}

void sep_stac_ta_sleep(bool entering) {}
void sep_stac_ta_identify(void) {}
void sep_stac_ta_grace_start(unsigned int delay_ms) {}
void sep_stac_ta_grace_cancel(void) {}
bool sep_stac_ta_is_detached(void) { return true; }
bool sep_ta_bio_trylock(void) { return false; }
int sep_ta_bio_queue_locked(u8 mode) { return -ENODEV; }
void sep_ta_bio_lock(void) {}
void sep_ta_bio_unlock(void) {}
int sep_ta_bio_arm_locked(u8 mode) { return -ENODEV; }
void sep_ta_bio_idle(void) {}
void sep_ta_bio_notify_detach(void) {}
bool sep_ta_bio_is_detached(void) { return true; }
bool sep_ta_bio_has_image(void) { return false; }
ssize_t sep_ta_bio_take_image(u8 *out, size_t max) { return -ENODEV; }
bool sep_ta_bio_lift_failed(void) { return true; }
bool sep_ta_bio_wait_lift_ms(unsigned int ms) { return false; }
bool sep_ta_bio_wait_ms(unsigned int ms) { return false; }

#endif
