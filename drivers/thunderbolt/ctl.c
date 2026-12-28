// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - control channel and configuration commands
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

#include <linux/atomic.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/slab.h>
#include <linux/pci.h>
#include <linux/dmapool.h>
#include <linux/workqueue.h>
#include <linux/kobject.h>
#include <linux/moduleparam.h>
#include <linux/sched/clock.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "ctl.h"

#define CREATE_TRACE_POINTS
#include "trace.h"

#define TB_CTL_RX_PKG_COUNT	10
#define TB_CTL_RETRIES		4
#define TB_CFG_MAX_DWORDS	((TB_FRAME_SIZE - 4 - sizeof(struct cfg_read_pkg)) / sizeof(u32))
static_assert(TB_CFG_MAX_DWORDS == 60);
static_assert(sizeof(struct cfg_error_pkg) == sizeof(struct cfg_read_pkg));

/**
 * struct tb_ctl - Thunderbolt control channel
 * @nhi: Pointer to the NHI structure
 * @tx: Transmit ring
 * @rx: Receive ring
 * @frame_pool: DMA pool for control messages
 * @rx_packets: Received control messages
 * @request_queue_lock: Lock protecting @request_queue
 * @request_queue: List of outstanding requests
 * @running: Is the control channel running at the moment
 * @timeout_msec: Default timeout for non-raw control messages
 * @callback: Callback called when hotplug message is received
 * @callback_data: Data passed to @callback
 * @index: Domain number. This will be output with the trace record.
 * @seq: Next 2-bit sequence number for config read/write requests
 */
struct tb_ctl {
	struct tb_nhi *nhi;
	struct tb_ring *tx;
	struct tb_ring *rx;

	struct dma_pool *frame_pool;
	struct ctl_pkg *rx_packets[TB_CTL_RX_PKG_COUNT];
	struct mutex request_queue_lock;
	struct list_head request_queue;
	bool running;

	int timeout_msec;
	event_cb callback;
	void *callback_data;

	int index;
	atomic_t seq;
};

static u32 tb_ctl_next_seq(struct tb_ctl *ctl)
{
	return (u32)atomic_fetch_inc(&ctl->seq) & 3;
}


#define tb_ctl_WARN(ctl, format, arg...) \
	dev_WARN((ctl)->nhi->dev, format, ## arg)

#define tb_ctl_err(ctl, format, arg...) \
	dev_err((ctl)->nhi->dev, format, ## arg)

#define tb_ctl_warn(ctl, format, arg...) \
	dev_warn((ctl)->nhi->dev, format, ## arg)

#define tb_ctl_info(ctl, format, arg...) \
	dev_info((ctl)->nhi->dev, format, ## arg)

#define tb_ctl_dbg(ctl, format, arg...) \
	dev_dbg((ctl)->nhi->dev, format, ## arg)

#define tb_ctl_dbg_once(ctl, format, arg...) \
	dev_dbg_once((ctl)->nhi->dev, format, ## arg)

/*
 * TEST: a record of the control frames, for kernels built without the tracepoints' file
 * system. Writing 1 to the module parameter cio_frames starts a new record (the first
 * TB_CFR_MAX frames of every domain, sent and received, at most TB_CFR_WORDS words of each,
 * in CPU order, without the checksum); writing 0 stops it and makes the text read from
 * /sys/kernel/thunderbolt_cio_frames: one line a frame,
 *	<kernel clock> d<domain> TX|RX|EV t<frame type> <bytes> <words...>
 * Nothing is printed while frames are recorded.
 */
#define TB_CFR_MAX	16384
#define TB_CFR_WORDS	32

struct tb_cfr {
	u64 ns;
	u16 size;
	u8 index;
	u8 dir;
	u8 type;
	u32 w[TB_CFR_WORDS];
};

static DEFINE_SPINLOCK(tb_cfr_lock);
static DEFINE_MUTEX(tb_cfr_text_lock);
static struct tb_cfr *tb_cfr;
static unsigned int tb_cfr_n, tb_cfr_lost;
static bool tb_cfr_on, tb_cfr_file;
static char *tb_cfr_text;
static size_t tb_cfr_len;

enum { TB_CFR_TX, TB_CFR_RX, TB_CFR_EV };

static void tb_cfr_add(const struct tb_ctl *ctl, u8 dir, u8 type, const void *data, size_t size)
{
	struct tb_cfr *r;
	unsigned long flags;

	if (!READ_ONCE(tb_cfr_on))
		return;
	spin_lock_irqsave(&tb_cfr_lock, flags);
	if (!tb_cfr_on || !tb_cfr) {
		spin_unlock_irqrestore(&tb_cfr_lock, flags);
		return;
	}
	if (tb_cfr_n >= TB_CFR_MAX) {
		tb_cfr_lost++;
		spin_unlock_irqrestore(&tb_cfr_lock, flags);
		return;
	}
	r = &tb_cfr[tb_cfr_n++];
	r->ns = local_clock();
	r->size = size;
	r->index = ctl->index;
	r->dir = dir;
	r->type = type;
	memcpy(r->w, data, min_t(size_t, size, sizeof(r->w)));
	spin_unlock_irqrestore(&tb_cfr_lock, flags);
}

static ssize_t tb_cfr_read(struct file *file, struct kobject *kobj, const struct bin_attribute *attr,
			   char *buf, loff_t off, size_t count)
{
	guard(mutex)(&tb_cfr_text_lock);
	if (!tb_cfr_text)
		return 0;
	return memory_read_from_buffer(buf, count, &off, tb_cfr_text, tb_cfr_len);
}

static const struct bin_attribute tb_cfr_attr = {
	.attr = { .name = "thunderbolt_cio_frames", .mode = 0400 },
	.read = tb_cfr_read,
};

/* Called with the record stopped. */
static void tb_cfr_format(void)
{
	static const char * const dir[] = { "TX", "RX", "EV" };
	size_t max = (size_t)tb_cfr_n * (48 + 9 * TB_CFR_WORDS) + 128, len = 0;
	char *text = vmalloc(max);

	if (!text)
		return;
	for (unsigned int i = 0; i < tb_cfr_n; i++) {
		const struct tb_cfr *r = &tb_cfr[i];
		unsigned int words = min_t(unsigned int, r->size / 4, TB_CFR_WORDS);

		len += scnprintf(text + len, max - len, "%llu.%06llu d%u %s t%u %u",
				 r->ns / NSEC_PER_SEC, (r->ns % NSEC_PER_SEC) / NSEC_PER_USEC,
				 r->index, dir[r->dir], r->type, r->size);
		for (unsigned int j = 0; j < words; j++)
			len += scnprintf(text + len, max - len, " %08x", r->w[j]);
		len += scnprintf(text + len, max - len, "\n");
	}
	len += scnprintf(text + len, max - len, "# %u frames, %u more not recorded\n",
			 tb_cfr_n, tb_cfr_lost);
	vfree(tb_cfr_text);
	tb_cfr_text = text;
	tb_cfr_len = len;
}

static int tb_cfr_set(const char *val, const struct kernel_param *kp)
{
	struct tb_cfr *new = NULL;
	bool on;
	int ret;

	ret = kstrtobool(val, &on);
	if (ret)
		return ret;
	guard(mutex)(&tb_cfr_text_lock);
	if (on) {
		if (!tb_cfr) {
			new = vzalloc(array_size(TB_CFR_MAX, sizeof(*new)));
			if (!new)
				return -ENOMEM;
		}
		if (!tb_cfr_file) {
			ret = sysfs_create_bin_file(kernel_kobj, &tb_cfr_attr);
			if (ret) {
				vfree(new);
				return ret;
			}
			tb_cfr_file = true;
		}
	}
	scoped_guard(spinlock_irqsave, &tb_cfr_lock) {
		if (new)
			tb_cfr = new;
		if (on) {
			tb_cfr_n = 0;
			tb_cfr_lost = 0;
		}
		tb_cfr_on = on;
	}
	if (!on && tb_cfr)
		tb_cfr_format();
	return 0;
}

static int tb_cfr_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%d %u %u\n", READ_ONCE(tb_cfr_on), READ_ONCE(tb_cfr_n),
			  READ_ONCE(tb_cfr_lost));
}

static const struct kernel_param_ops tb_cfr_ops = { .set = tb_cfr_set, .get = tb_cfr_get };
module_param_cb(cio_frames, &tb_cfr_ops, NULL, 0644);
MODULE_PARM_DESC(cio_frames,
		 "TEST: 1 starts a record of the control frames, 0 stops it; the text is /sys/kernel/thunderbolt_cio_frames (read back: on, frames, frames not recorded)");

void tb_ctl_frames_exit(void)
{
	guard(mutex)(&tb_cfr_text_lock);
	scoped_guard(spinlock_irqsave, &tb_cfr_lock)
		tb_cfr_on = false;
	if (tb_cfr_file)
		sysfs_remove_bin_file(kernel_kobj, &tb_cfr_attr);
	tb_cfr_file = false;
	vfree(tb_cfr_text);
	tb_cfr_text = NULL;
	vfree(tb_cfr);
	tb_cfr = NULL;
}

/* Serializes access to request kref_get/put */
static DEFINE_MUTEX(tb_cfg_request_lock);

/**
 * tb_cfg_request_alloc() - Allocates a new config request
 *
 * This is refcounted object so when you are done with this, call
 * tb_cfg_request_put() to it.
 *
 * Return: &struct tb_cfg_request on success, %NULL otherwise.
 */
struct tb_cfg_request *tb_cfg_request_alloc(void)
{
	struct tb_cfg_request *req;

	req = kzalloc_obj(*req);
	if (!req)
		return NULL;

	kref_init(&req->kref);

	return req;
}

/**
 * tb_cfg_request_get() - Increase refcount of a request
 * @req: Request whose refcount is increased
 */
void tb_cfg_request_get(struct tb_cfg_request *req)
{
	mutex_lock(&tb_cfg_request_lock);
	kref_get(&req->kref);
	mutex_unlock(&tb_cfg_request_lock);
}

static void tb_cfg_request_destroy(struct kref *kref)
{
	struct tb_cfg_request *req = container_of(kref, typeof(*req), kref);

	kfree(req);
}

/**
 * tb_cfg_request_put() - Decrease refcount and possibly release the request
 * @req: Request whose refcount is decreased
 *
 * Call this function when you are done with the request. When refcount
 * goes to %0 the object is released.
 */
void tb_cfg_request_put(struct tb_cfg_request *req)
{
	mutex_lock(&tb_cfg_request_lock);
	kref_put(&req->kref, tb_cfg_request_destroy);
	mutex_unlock(&tb_cfg_request_lock);
}

static int tb_cfg_request_enqueue_locked(struct tb_ctl *ctl,
					 struct tb_cfg_request *req)
{
	lockdep_assert_held(&ctl->request_queue_lock);

	WARN_ON(test_bit(TB_CFG_REQUEST_ACTIVE, &req->flags));
	WARN_ON(req->ctl);

	if (!ctl->running)
		return -ENOTCONN;

	tb_cfg_request_get(req);
	req->ctl = ctl;
	list_add_tail(&req->list, &ctl->request_queue);
	set_bit(TB_CFG_REQUEST_ACTIVE, &req->flags);
	return 0;
}

static bool tb_cfg_request_is_active(struct tb_cfg_request *req)
{
	return test_bit(TB_CFG_REQUEST_ACTIVE, &req->flags);
}

static bool tb_cfg_request_is_canceled(struct tb_cfg_request *req)
{
	return test_bit(TB_CFG_REQUEST_CANCELED, &req->flags);
}

static void tb_cfg_request_dequeue_locked(struct tb_cfg_request *req)
{
	lockdep_assert_held(&req->ctl->request_queue_lock);

	if (tb_cfg_request_is_active(req)) {
		list_del_init(&req->list);
		clear_bit(TB_CFG_REQUEST_ACTIVE, &req->flags);
		tb_cfg_request_put(req);
	}
}

static struct tb_cfg_request *
tb_cfg_request_find_locked(struct tb_ctl *ctl, struct ctl_pkg *pkg)
{
	struct tb_cfg_request *iter;

	lockdep_assert_held(&ctl->request_queue_lock);

	list_for_each_entry(iter, &ctl->request_queue, list) {
		if (!iter->response || !iter->match || !iter->copy ||
		    !tb_cfg_request_is_active(iter) ||
		    tb_cfg_request_is_canceled(iter))
			continue;
		if (iter->match(iter, pkg))
			return iter;
	}

	return NULL;
}

/* utility functions */


static int check_header(const struct ctl_pkg *pkg, u32 len,
			enum tb_cfg_pkg_type type, u64 route)
{
	struct tb_cfg_header *header = pkg->buffer;

	/* check frame, TODO: frame flags */
	if (WARN(len != pkg->frame.size,
			"wrong framesize (expected %#x, got %#x)\n",
			len, pkg->frame.size))
		return -EIO;
	if (WARN(type != pkg->frame.eof, "wrong eof (expected %#x, got %#x)\n",
			type, pkg->frame.eof))
		return -EIO;
	if (WARN(pkg->frame.sof, "wrong sof (expected 0x0, got %#x)\n",
			pkg->frame.sof))
		return -EIO;

	/* check header */
	if (WARN(header->unknown != 1 << 9,
			"header->unknown is %#x\n", header->unknown))
		return -EIO;
	if (WARN(route != tb_cfg_get_route(header),
			"wrong route (expected %llx, got %llx)",
			route, tb_cfg_get_route(header)))
		return -EIO;
	return 0;
}

static int check_config_address(struct tb_cfg_address addr,
				enum tb_cfg_space space, u32 offset,
				u32 length)
{
	if (WARN(addr.zero, "addr.zero is %#x\n", addr.zero))
		return -EIO;
	if (WARN(space != addr.space, "wrong space (expected %x, got %x\n)",
			space, addr.space))
		return -EIO;
	if (WARN(offset != addr.offset, "wrong offset (expected %x, got %x\n)",
			offset, addr.offset))
		return -EIO;
	if (WARN(length != addr.length, "wrong space (expected %x, got %x\n)",
			length, addr.length))
		return -EIO;
	/*
	 * We cannot check addr->port as it is set to the upstream port of the
	 * sender.
	 */
	return 0;
}

static struct tb_cfg_result decode_error(const struct ctl_pkg *response)
{
	struct cfg_error_pkg *pkg = response->buffer;
	struct tb_cfg_result res = { 0 };

	if (response->frame.size < sizeof(*pkg)) {
		res.err = -EIO;
		return res;
	}
	res.response_route = tb_cfg_get_route(&pkg->header);
	res.response_port = 0;
	res.err = check_header(response, sizeof(*pkg), TB_CFG_PKG_ERROR,
			       res.response_route);
	if (res.err)
		return res;

	res.err = 1;
	res.tb_error = pkg->error;
	res.response_port = pkg->port;
	return res;

}

static struct tb_cfg_result parse_header(const struct ctl_pkg *pkg, u32 len,
					 enum tb_cfg_pkg_type type, u64 route)
{
	struct tb_cfg_header *header = pkg->buffer;
	struct tb_cfg_result res = { 0 };

	if (pkg->frame.eof == TB_CFG_PKG_ERROR)
		return decode_error(pkg);

	if (pkg->frame.size < sizeof(*header)) {
		res.err = -EIO;
		return res;
	}
	res.response_port = 0; /* will be updated later for cfg_read/write */
	res.response_route = tb_cfg_get_route(header);
	res.err = check_header(pkg, len, type, route);
	return res;
}

static void tb_cfg_print_error(struct tb_ctl *ctl, enum tb_cfg_space space,
			       const struct tb_cfg_result *res)
{
	WARN_ON(res->err != 1);
	switch (res->tb_error) {
	case TB_CFG_ERROR_PORT_NOT_CONNECTED:
		/* Port is not connected. This can happen during surprise
		 * removal. Do not warn. */
		return;
	case TB_CFG_ERROR_INVALID_CONFIG_SPACE:
		/*
		 * Invalid cfg_space/offset/length combination in
		 * cfg_read/cfg_write.
		 */
		tb_ctl_dbg_once(ctl, "%llx:%x: invalid config space (%u) or offset\n",
				res->response_route, res->response_port, space);
		return;
	case TB_CFG_ERROR_NO_SUCH_PORT:
		/*
		 * - The route contains a non-existent port.
		 * - The route contains a non-PHY port (e.g. PCIe).
		 * - The port in cfg_read/cfg_write does not exist.
		 */
		tb_ctl_WARN(ctl, "CFG_ERROR(%llx:%x): Invalid port\n",
			res->response_route, res->response_port);
		return;
	case TB_CFG_ERROR_LOOP:
		tb_ctl_WARN(ctl, "CFG_ERROR(%llx:%x): Route contains a loop\n",
			res->response_route, res->response_port);
		return;
	case TB_CFG_ERROR_LOCK:
		tb_ctl_warn(ctl, "%llx:%x: downstream port is locked\n",
			    res->response_route, res->response_port);
		return;
	default:
		/* 5,6,7,9 and 11 are also valid error codes */
		tb_ctl_WARN(ctl, "CFG_ERROR(%llx:%x): Unknown error\n",
			res->response_route, res->response_port);
		return;
	}
}

static __be32 tb_crc(const void *data, size_t len)
{
	return cpu_to_be32(~crc32c(~0, data, len));
}

static void tb_ctl_pkg_free(struct ctl_pkg *pkg)
{
	if (pkg) {
		dma_pool_free(pkg->ctl->frame_pool,
			      pkg->buffer, pkg->frame.buffer_phy);
		kfree(pkg);
	}
}

static struct ctl_pkg *tb_ctl_pkg_alloc(struct tb_ctl *ctl)
{
	struct ctl_pkg *pkg = kzalloc_obj(*pkg);
	if (!pkg)
		return NULL;
	pkg->ctl = ctl;
	pkg->buffer = dma_pool_alloc(ctl->frame_pool, GFP_KERNEL,
				     &pkg->frame.buffer_phy);
	if (!pkg->buffer) {
		kfree(pkg);
		return NULL;
	}
	return pkg;
}


/* RX/TX handling */

static void tb_ctl_tx_callback(struct tb_ring *ring, struct ring_frame *frame,
			       bool canceled)
{
	struct ctl_pkg *pkg = container_of(frame, typeof(*pkg), frame);
	tb_ctl_pkg_free(pkg);
}

/*
 * tb_cfg_tx() - transmit a packet on the control channel
 *
 * len must be a multiple of four.
 *
 * Return: %0 on success, negative errno otherwise.
 */
static int tb_ctl_tx(struct tb_ctl *ctl, const void *data, size_t len,
		     enum tb_cfg_pkg_type type)
{
	int res;
	struct ctl_pkg *pkg;

	KUNIT_STATIC_STUB_REDIRECT(tb_ctl_tx, ctl, data, len, type);

	if (len % 4 != 0) { /* required for le->be conversion */
		tb_ctl_WARN(ctl, "TX: invalid size: %zu\n", len);
		return -EINVAL;
	}
	if (len > TB_FRAME_SIZE - 4) { /* checksum is 4 bytes */
		tb_ctl_WARN(ctl, "TX: packet too large: %zu/%d\n",
			    len, TB_FRAME_SIZE - 4);
		return -EINVAL;
	}
	pkg = tb_ctl_pkg_alloc(ctl);
	if (!pkg)
		return -ENOMEM;
	pkg->frame.callback = tb_ctl_tx_callback;
	pkg->frame.size = len + 4;
	pkg->frame.sof = type;
	pkg->frame.eof = type;

	trace_tb_tx(ctl->index, type, data, len);
	tb_cfr_add(ctl, TB_CFR_TX, type, data, len);

	cpu_to_be32_array(pkg->buffer, data, len / 4);
	*(__be32 *) (pkg->buffer + len) = tb_crc(pkg->buffer, len);

	res = tb_ring_tx(ctl->tx, &pkg->frame);
	if (res) /* ring is stopped */
		tb_ctl_pkg_free(pkg);
	return res;
}

/*
 * tb_ctl_handle_event() - acknowledge a plug event, invoke ctl->callback
 */
static bool tb_ctl_handle_event(struct tb_ctl *ctl, enum tb_cfg_pkg_type type,
				struct ctl_pkg *pkg, size_t size)
{
	trace_tb_event(ctl->index, type, pkg->buffer, size);
	tb_cfr_add(ctl, TB_CFR_EV, type, pkg->buffer, size);
	return ctl->callback(ctl->callback_data, type, pkg->buffer, size);
}

static void tb_ctl_rx_submit(struct ctl_pkg *pkg)
{
	tb_ring_rx(pkg->ctl->rx, &pkg->frame); /*
					     * We ignore failures during stop.
					     * All rx packets are referenced
					     * from ctl->rx_packets, so we do
					     * not lose them.
					     */
}

static int tb_async_error(const struct ctl_pkg *pkg)
{
	const struct cfg_error_pkg *error = pkg->buffer;

	if (pkg->frame.eof != TB_CFG_PKG_ERROR ||
	    pkg->frame.size < sizeof(*error))
		return false;

	switch (error->error) {
	case TB_CFG_ERROR_LINK_ERROR:
	case TB_CFG_ERROR_HEC_ERROR_DETECTED:
	case TB_CFG_ERROR_FLOW_CONTROL_ERROR:
	case TB_CFG_ERROR_DP_BW:
	case TB_CFG_ERROR_ROP_CMPLT:
	case TB_CFG_ERROR_POP_CMPLT:
	case TB_CFG_ERROR_PCIE_WAKE:
	case TB_CFG_ERROR_DP_CON_CHANGE:
	case TB_CFG_ERROR_DPTX_DISCOVERY:
	case TB_CFG_ERROR_LINK_RECOVERY:
	case TB_CFG_ERROR_ASYM_LINK:
		return true;

	default:
		return false;
	}
}

static void tb_ctl_rx_callback(struct tb_ring *ring, struct ring_frame *frame,
			       bool canceled)
{
	struct ctl_pkg *pkg = container_of(frame, typeof(*pkg), frame);
	struct tb_cfg_request *req;
	__be32 crc32;

	if (canceled)
		return; /*
			 * ring is stopped, packet is referenced from
			 * ctl->rx_packets.
			 */

	if (frame->size < 4 || frame->size > TB_FRAME_SIZE || frame->size % 4 != 0) {
		tb_ctl_err(pkg->ctl, "RX: invalid size %#x, dropping packet\n",
			   frame->size);
		goto rx;
	}

	frame->size -= 4; /* remove checksum */
	crc32 = tb_crc(pkg->buffer, frame->size);
	be32_to_cpu_array(pkg->buffer, pkg->buffer, frame->size / 4);

	switch (frame->eof) {
	case TB_CFG_PKG_READ:
	case TB_CFG_PKG_WRITE:
	case TB_CFG_PKG_ERROR:
	case TB_CFG_PKG_OVERRIDE:
	case TB_CFG_PKG_RESET: {
		size_t min_size = sizeof(struct tb_cfg_header);

		if (*(__be32 *)(pkg->buffer + frame->size) != crc32) {
			tb_ctl_err(pkg->ctl,
				   "RX: checksum mismatch, dropping packet\n");
			goto rx;
		}
		if (frame->eof == TB_CFG_PKG_ERROR)
			min_size = sizeof(struct cfg_error_pkg);
		else if (frame->eof == TB_CFG_PKG_READ ||
			 frame->eof == TB_CFG_PKG_WRITE)
			min_size = sizeof(struct cfg_read_pkg);
		if (frame->size < min_size) {
			tb_ctl_err(pkg->ctl,
				   "RX: short packet %#x for type %#x, dropping packet\n",
				   frame->size, frame->eof);
			goto rx;
		}
		if (tb_async_error(pkg)) {
			tb_ctl_handle_event(pkg->ctl, frame->eof,
					    pkg, frame->size);
			goto rx;
		}
		break;
	}

	case TB_CFG_PKG_EVENT:
	case TB_CFG_PKG_XDOMAIN_RESP:
	case TB_CFG_PKG_XDOMAIN_REQ:
		if (*(__be32 *)(pkg->buffer + frame->size) != crc32) {
			tb_ctl_err(pkg->ctl,
				   "RX: checksum mismatch, dropping packet\n");
			goto rx;
		}
		fallthrough;
	case TB_CFG_PKG_ICM_EVENT:
		if (tb_ctl_handle_event(pkg->ctl, frame->eof, pkg, frame->size))
			goto rx;
		break;

	default:
		break;
	}

	/*
	 * The received packet will be processed only if there is an
	 * active request and that the packet is what is expected. This
	 * prevents packets such as replies coming after timeout has
	 * triggered from messing with the active requests.
	 */
	scoped_guard(mutex, &pkg->ctl->request_queue_lock) {
		req = tb_cfg_request_find_locked(pkg->ctl, pkg);

		trace_tb_rx(pkg->ctl->index, frame->eof, pkg->buffer,
			    frame->size, !req);
		tb_cfr_add(pkg->ctl, TB_CFR_RX, frame->eof, pkg->buffer,
			   frame->size);

		if (req && req->copy(req, pkg)) {
			list_del_init(&req->list);
			clear_bit(TB_CFG_REQUEST_ACTIVE, &req->flags);
			/* Transfer the queue's reference to req->work. */
			if (!schedule_work(&req->work))
				tb_cfg_request_put(req);
		}
	}

rx:
	tb_ctl_rx_submit(pkg);
}

static void tb_cfg_request_work(struct work_struct *work)
{
	struct tb_cfg_request *req = container_of(work, typeof(*req), work);

	if (!tb_cfg_request_is_canceled(req))
		req->callback(req->callback_data);

	tb_cfg_request_put(req);
}

/**
 * tb_cfg_request() - Start control request not waiting for it to complete
 * @ctl: Control channel to use
 * @req: Request to start
 * @callback: Callback called when the request is completed
 * @callback_data: Data to be passed to @callback
 *
 * This queues @req on the given control channel without waiting for it
 * to complete. When the request completes @callback is called.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_cfg_request(struct tb_ctl *ctl, struct tb_cfg_request *req,
		   void (*callback)(void *), void *callback_data)
{
	int ret;

	req->flags = 0;
	req->callback = callback;
	req->callback_data = callback_data;
	INIT_WORK(&req->work, tb_cfg_request_work);
	INIT_LIST_HEAD(&req->list);

	guard(mutex)(&ctl->request_queue_lock);
	if (!ctl->running)
		return -ENOTCONN;

	ret = tb_ctl_tx(ctl, req->request, req->request_size,
			req->request_type);
	if (ret)
		return ret;

	if (!req->response) {
		tb_cfg_request_get(req);
		if (!schedule_work(&req->work))
			tb_cfg_request_put(req);
		return 0;
	}

	return tb_cfg_request_enqueue_locked(ctl, req);
}

/**
 * tb_cfg_request_cancel() - Cancel a control request
 * @req: Request to cancel
 * @err: Error to assign to the request
 *
 * This function can be used to cancel ongoing request. It will wait
 * until the request is not active anymore.
 */
void tb_cfg_request_cancel(struct tb_cfg_request *req, int err)
{
	if (req->ctl) {
		scoped_guard(mutex, &req->ctl->request_queue_lock) {
			set_bit(TB_CFG_REQUEST_CANCELED, &req->flags);
			tb_cfg_request_dequeue_locked(req);
		}
	} else {
		set_bit(TB_CFG_REQUEST_CANCELED, &req->flags);
	}

	if (cancel_work_sync(&req->work))
		tb_cfg_request_put(req);
	req->result.err = err;
}

static void tb_cfg_request_complete(void *data)
{
	complete(data);
}

/**
 * tb_cfg_request_sync() - Start control request and wait until it completes
 * @ctl: Control channel to use
 * @req: Request to start
 * @timeout_msec: Timeout how long to wait @req to complete
 *
 * Starts a control request and waits until it completes. If timeout
 * triggers the request is canceled before function returns. Note the
 * caller needs to make sure only one message for given switch is active
 * at a time.
 *
 * Return: &struct tb_cfg_result with non-zero @err field if error
 * has occurred.
 */
struct tb_cfg_result tb_cfg_request_sync(struct tb_ctl *ctl,
					 struct tb_cfg_request *req,
					 int timeout_msec)
{
	unsigned long timeout = msecs_to_jiffies(timeout_msec);
	struct tb_cfg_result res = { 0 };
	DECLARE_COMPLETION_ONSTACK(done);
	int ret;

	/* The KUnit tests answer requests without hardware */
	KUNIT_STATIC_STUB_REDIRECT(tb_cfg_request_sync, ctl, req, timeout_msec);

	ret = tb_cfg_request(ctl, req, tb_cfg_request_complete, &done);
	if (ret) {
		res.err = ret;
		return res;
	}

	if (!wait_for_completion_timeout(&done, timeout))
		tb_cfg_request_cancel(req, -ETIMEDOUT);

	flush_work(&req->work);

	return req->result;
}

/* public interface, alloc/start/stop/free */

/**
 * tb_ctl_alloc() - allocate a control channel
 * @nhi: Pointer to NHI
 * @index: Domain number
 * @timeout_msec: Default timeout used with non-raw control messages
 * @cb: Callback called for plug events
 * @cb_data: Data passed to @cb
 *
 * cb will be invoked once for every hot plug event.
 *
 * Return: Pointer to &struct tb_ctl, %NULL on failure.
 */
struct tb_ctl *tb_ctl_alloc(struct tb_nhi *nhi, int index, int timeout_msec,
			    event_cb cb, void *cb_data)
{
	int i;
	struct tb_ctl *ctl = kzalloc_obj(*ctl);
	if (!ctl)
		return NULL;

	ctl->nhi = nhi;
	ctl->index = index;
	ctl->timeout_msec = timeout_msec;
	ctl->callback = cb;
	ctl->callback_data = cb_data;

	mutex_init(&ctl->request_queue_lock);
	INIT_LIST_HEAD(&ctl->request_queue);
	ctl->frame_pool = dma_pool_create("thunderbolt_ctl", nhi->dev,
					  TB_FRAME_SIZE, 4, 0);
	if (!ctl->frame_pool)
		goto err;

	ctl->tx = tb_ring_alloc_tx(nhi, 0, 10, RING_FLAG_NO_SUSPEND);
	if (!ctl->tx)
		goto err;

	ctl->rx = tb_ring_alloc_rx(nhi, 0, 10, RING_FLAG_NO_SUSPEND, 0, 0xffff,
				   0xffff, NULL, NULL);
	if (!ctl->rx)
		goto err;

	for (i = 0; i < TB_CTL_RX_PKG_COUNT; i++) {
		ctl->rx_packets[i] = tb_ctl_pkg_alloc(ctl);
		if (!ctl->rx_packets[i])
			goto err;
		ctl->rx_packets[i]->frame.callback = tb_ctl_rx_callback;
	}

	tb_ctl_dbg(ctl, "control channel created\n");
	return ctl;
err:
	tb_ctl_free(ctl);
	return NULL;
}

/**
 * tb_ctl_free() - free a control channel
 * @ctl: Control channel to free
 *
 * Must be called after tb_ctl_stop.
 *
 * Must NOT be called from ctl->callback.
 */
void tb_ctl_free(struct tb_ctl *ctl)
{
	int i;

	if (!ctl)
		return;

	if (ctl->rx)
		tb_ring_free(ctl->rx);
	if (ctl->tx)
		tb_ring_free(ctl->tx);

	/* free RX packets */
	for (i = 0; i < TB_CTL_RX_PKG_COUNT; i++)
		tb_ctl_pkg_free(ctl->rx_packets[i]);


	dma_pool_destroy(ctl->frame_pool);
	kfree(ctl);
}

/**
 * tb_ctl_start() - start/resume the control channel
 * @ctl: Control channel to start
 */
void tb_ctl_start(struct tb_ctl *ctl)
{
	int i;
	tb_ctl_dbg(ctl, "control channel starting...\n");
	tb_ring_start(ctl->tx); /* is used to ack hotplug packets, start first */
	tb_ring_start(ctl->rx);
	for (i = 0; i < TB_CTL_RX_PKG_COUNT; i++)
		tb_ctl_rx_submit(ctl->rx_packets[i]);

	ctl->running = true;
}

static unsigned int tb_ctl_drain_requests(struct tb_ctl *ctl)
{
	struct tb_cfg_request *req, *tmp;
	unsigned int drained = 0;

	guard(mutex)(&ctl->request_queue_lock);
	list_for_each_entry_safe(req, tmp, &ctl->request_queue, list) {
		list_del_init(&req->list);
		clear_bit(TB_CFG_REQUEST_ACTIVE, &req->flags);
		tb_cfg_request_put(req);
		drained++;
	}
	return drained;
}

/**
 * tb_ctl_stop() - pause the control channel
 * @ctl: Control channel to stop
 *
 * All invocations of ctl->callback will have finished after this method
 * returns.
 *
 * Must NOT be called from ctl->callback.
 */
void tb_ctl_stop(struct tb_ctl *ctl)
{
	mutex_lock(&ctl->request_queue_lock);
	ctl->running = false;
	mutex_unlock(&ctl->request_queue_lock);

	tb_ring_stop(ctl->rx);
	tb_ring_stop(ctl->tx);

	if (tb_ctl_drain_requests(ctl))
		tb_ctl_WARN(ctl, "dangling request in request_queue\n");
	tb_ctl_dbg(ctl, "control channel stopped\n");
}

/* public interface, commands */

/**
 * tb_cfg_ack_notification() - Ack notification
 * @ctl: Control channel to use
 * @route: Router that originated the event
 * @error: Pointer to the notification package
 *
 * Call this as a response for non-plug notification to ack it.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_cfg_ack_notification(struct tb_ctl *ctl, u64 route,
			    const struct cfg_error_pkg *error)
{
	struct cfg_ack_pkg pkg = {
		.header = tb_cfg_make_header(route),
	};
	const char *name;

	switch (error->error) {
	case TB_CFG_ERROR_LINK_ERROR:
		name = "link error";
		break;
	case TB_CFG_ERROR_HEC_ERROR_DETECTED:
		name = "HEC error";
		break;
	case TB_CFG_ERROR_FLOW_CONTROL_ERROR:
		name = "flow control error";
		break;
	case TB_CFG_ERROR_DP_BW:
		name = "DP_BW";
		break;
	case TB_CFG_ERROR_ROP_CMPLT:
		name = "router operation completion";
		break;
	case TB_CFG_ERROR_POP_CMPLT:
		name = "port operation completion";
		break;
	case TB_CFG_ERROR_PCIE_WAKE:
		name = "PCIe wake";
		break;
	case TB_CFG_ERROR_DP_CON_CHANGE:
		name = "DP connector change";
		break;
	case TB_CFG_ERROR_DPTX_DISCOVERY:
		name = "DPTX discovery";
		break;
	case TB_CFG_ERROR_LINK_RECOVERY:
		name = "link recovery";
		break;
	case TB_CFG_ERROR_ASYM_LINK:
		name = "asymmetric link";
		break;
	default:
		name = "unknown";
		break;
	}

	tb_ctl_dbg(ctl, "acking %s (%#x) notification on %llx\n", name,
		   error->error, route);

	return tb_ctl_tx(ctl, &pkg, sizeof(pkg), TB_CFG_PKG_NOTIFY_ACK);
}

/**
 * tb_cfg_ack_plug() - Ack hot plug/unplug event
 * @ctl: Control channel to use
 * @route: Router that originated the event
 * @port: Port where the hot plug/unplug happened
 * @unplug: Ack hot plug or unplug
 *
 * Call this as a response for hot plug/unplug event to ack it.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_cfg_ack_plug(struct tb_ctl *ctl, u64 route, u32 port, bool unplug)
{
	struct cfg_error_pkg pkg = {
		.header = tb_cfg_make_header(route),
		.port = port,
		.error = TB_CFG_ERROR_ACK_PLUG_EVENT,
		.pg = unplug ? TB_CFG_ERROR_PG_HOT_UNPLUG
			     : TB_CFG_ERROR_PG_HOT_PLUG,
	};
	tb_ctl_dbg(ctl, "acking hot %splug event on %llx:%u\n",
		   unplug ? "un" : "", route, port);
	return tb_ctl_tx(ctl, &pkg, sizeof(pkg), TB_CFG_PKG_ERROR);
}

VISIBLE_IF_KUNIT bool tb_cfg_match(const struct tb_cfg_request *req,
				   const struct ctl_pkg *pkg)
{
	u64 route;

	/* cfg_error_pkg is 12 bytes, matching cfg_read_pkg. */
	if (pkg->frame.eof == TB_CFG_PKG_ERROR)
		return pkg->frame.size >= sizeof(struct cfg_read_pkg);

	if (pkg->frame.eof != req->response_type)
		return false;
	if (pkg->frame.size < sizeof(struct tb_cfg_header) ||
	    pkg->frame.size != req->response_size)
		return false;

	route = tb_cfg_get_route(pkg->buffer) & ~BIT_ULL(63);
	if (route != tb_cfg_get_route(req->request))
		return false;

	if (pkg->frame.eof == TB_CFG_PKG_READ ||
	    pkg->frame.eof == TB_CFG_PKG_WRITE) {
		const struct cfg_read_pkg *req_hdr = req->request;
		const struct cfg_read_pkg *res_hdr = pkg->buffer;

		if (pkg->frame.size < sizeof(*res_hdr))
			return false;
		if (req_hdr->addr.seq != res_hdr->addr.seq)
			return false;
		if (req_hdr->addr.space != res_hdr->addr.space)
			return false;
		if (req_hdr->addr.offset != res_hdr->addr.offset)
			return false;
		if (req_hdr->addr.length != res_hdr->addr.length)
			return false;
	}

	return true;
}

static bool tb_cfg_copy(struct tb_cfg_request *req, const struct ctl_pkg *pkg)
{
	struct tb_cfg_result res;

	/* Now make sure it is in expected format */
	res = parse_header(pkg, req->response_size, req->response_type,
			   tb_cfg_get_route(req->request));
	if (!res.err)
		memcpy(req->response, pkg->buffer, req->response_size);

	req->result = res;

	/* Always complete when first response is received */
	return true;
}

/**
 * tb_cfg_reset() - send a reset packet and wait for a response
 * @ctl: Control channel pointer
 * @route: Router string for the router to send reset
 *
 * If the switch at route is incorrectly configured then we will not receive a
 * reply (even though the switch will reset). The caller should check for
 * -ETIMEDOUT and attempt to reconfigure the switch.
 *
 * Return: &struct tb_cfg_result with non-zero @err field if error
 * has occurred.
 */
struct tb_cfg_result tb_cfg_reset(struct tb_ctl *ctl, u64 route)
{
	struct cfg_reset_pkg request = { .header = tb_cfg_make_header(route) };
	struct tb_cfg_result res = { 0 };
	struct tb_cfg_header reply;
	struct tb_cfg_request *req;

	req = tb_cfg_request_alloc();
	if (!req) {
		res.err = -ENOMEM;
		return res;
	}

	req->match = tb_cfg_match;
	req->copy = tb_cfg_copy;
	req->request = &request;
	req->request_size = sizeof(request);
	req->request_type = TB_CFG_PKG_RESET;
	req->response = &reply;
	req->response_size = sizeof(reply);
	req->response_type = TB_CFG_PKG_RESET;

	res = tb_cfg_request_sync(ctl, req, ctl->timeout_msec);

	tb_cfg_request_put(req);

	return res;
}

/**
 * tb_cfg_read_raw() - read from config space into buffer
 * @ctl: Pointer to the control channel
 * @buffer: Buffer where the data is read
 * @route: Route string of the router
 * @port: Port number when reading from %TB_CFG_PORT, %0 otherwise
 * @space: Config space selector
 * @offset: Dword word offset of the register to start reading
 * @length: Number of dwords to read
 * @timeout_msec: Timeout in ms how long to wait for the response
 *
 * Reads from router config space without translating the possible error.
 *
 * Return: &struct tb_cfg_result with non-zero @err field if error
 * has occurred.
 */
struct tb_cfg_result tb_cfg_read_raw(struct tb_ctl *ctl, void *buffer,
		u64 route, u32 port, enum tb_cfg_space space,
		u32 offset, u32 length, int timeout_msec)
{
	struct tb_cfg_result res = { 0 };
	struct cfg_read_pkg request;
	struct cfg_write_pkg reply;
	int retries = 0;

	/* Max 60 dwords fit in a 256-byte frame (12-byte header + 4-byte CRC). */
	if (!buffer || !length || length > 60) {
		res.err = -EINVAL;
		return res;
	}

	request = (struct cfg_read_pkg) {
		.header = tb_cfg_make_header(route),
		.addr = {
			.port = port,
			.space = space,
			.offset = offset,
			.length = length,
		},
	};

	while (retries < TB_CTL_RETRIES) {
		struct tb_cfg_request *req;

		req = tb_cfg_request_alloc();
		if (!req) {
			res.err = -ENOMEM;
			return res;
		}

		request.addr.seq = tb_ctl_next_seq(ctl);
		retries++;

		req->match = tb_cfg_match;
		req->copy = tb_cfg_copy;
		req->request = &request;
		req->request_size = sizeof(request);
		req->request_type = TB_CFG_PKG_READ;
		req->response = &reply;
		req->response_size = 12 + 4 * length;
		req->response_type = TB_CFG_PKG_READ;

		res = tb_cfg_request_sync(ctl, req, timeout_msec);

		tb_cfg_request_put(req);

		if (res.err != -ETIMEDOUT)
			break;

		/* Wait a bit (arbitrary time) until we send a retry */
		usleep_range(10, 100);
	}

	if (res.err)
		return res;

	res.response_port = reply.addr.port;
	res.err = check_config_address(reply.addr, space, offset, length);
	if (!res.err)
		memcpy(buffer, &reply.data, 4 * length);
	return res;
}

/**
 * tb_cfg_write_raw() - write from buffer into config space
 * @ctl: Pointer to the control channel
 * @buffer: Data to write
 * @route: Route string of the router
 * @port: Port number when writing to %TB_CFG_PORT, %0 otherwise
 * @space: Config space selector
 * @offset: Dword word offset of the register to start writing
 * @length: Number of dwords to write
 * @timeout_msec: Timeout in ms how long to wait for the response
 *
 * Writes to router config space without translating the possible error.
 *
 * Return: &struct tb_cfg_result with non-zero @err field if error
 * has occurred.
 */
struct tb_cfg_result tb_cfg_write_raw(struct tb_ctl *ctl, const void *buffer,
		u64 route, u32 port, enum tb_cfg_space space,
		u32 offset, u32 length, int timeout_msec)
{
	struct tb_cfg_result res = { 0 };
	struct cfg_write_pkg request;
	struct cfg_read_pkg reply;
	int retries = 0;

	/* Max 60 dwords fit in a 256-byte frame (12-byte header + 4-byte CRC). */
	if (!buffer || !length || length > 60) {
		res.err = -EINVAL;
		return res;
	}

	request = (struct cfg_write_pkg) {
		.header = tb_cfg_make_header(route),
		.addr = {
			.port = port,
			.space = space,
			.offset = offset,
			.length = length,
		},
	};

	memcpy(&request.data, buffer, length * 4);

	while (retries < TB_CTL_RETRIES) {
		struct tb_cfg_request *req;

		req = tb_cfg_request_alloc();
		if (!req) {
			res.err = -ENOMEM;
			return res;
		}

		request.addr.seq = tb_ctl_next_seq(ctl);
		retries++;

		req->match = tb_cfg_match;
		req->copy = tb_cfg_copy;
		req->request = &request;
		req->request_size = 12 + 4 * length;
		req->request_type = TB_CFG_PKG_WRITE;
		req->response = &reply;
		req->response_size = sizeof(reply);
		req->response_type = TB_CFG_PKG_WRITE;

		res = tb_cfg_request_sync(ctl, req, timeout_msec);

		tb_cfg_request_put(req);

		if (res.err != -ETIMEDOUT)
			break;

		/* Wait a bit (arbitrary time) until we send a retry */
		usleep_range(10, 100);
	}

	if (res.err)
		return res;

	res.response_port = reply.addr.port;
	res.err = check_config_address(reply.addr, space, offset, length);
	return res;
}

static int tb_cfg_get_error(struct tb_ctl *ctl, enum tb_cfg_space space,
			    const struct tb_cfg_result *res)
{
	/*
	 * For unimplemented ports access to port config space may return
	 * TB_CFG_ERROR_INVALID_CONFIG_SPACE (alternatively their type is
	 * set to TB_TYPE_INACTIVE). In the former case return -ENODEV so
	 * that the caller can mark the port as disabled.
	 */
	if (space == TB_CFG_PORT &&
	    res->tb_error == TB_CFG_ERROR_INVALID_CONFIG_SPACE)
		return -ENODEV;

	tb_cfg_print_error(ctl, space, res);

	if (res->tb_error == TB_CFG_ERROR_LOCK)
		return -EACCES;
	if (res->tb_error == TB_CFG_ERROR_PORT_NOT_CONNECTED)
		return -ENOTCONN;

	return -EIO;
}

int tb_cfg_read(struct tb_ctl *ctl, void *buffer, u64 route, u32 port,
		enum tb_cfg_space space, u32 offset, u32 length)
{
	struct tb_cfg_result res;

	/* The KUnit tests read adapter registers without hardware */
	KUNIT_STATIC_STUB_REDIRECT(tb_cfg_read, ctl, buffer, route, port, space, offset,
				   length);

	res = tb_cfg_read_raw(ctl, buffer, route, port, space, offset, length,
			      ctl->timeout_msec);
	switch (res.err) {
	case 0:
		/* Success */
		break;

	case 1:
		/* Thunderbolt error, tb_error holds the actual number */
		return tb_cfg_get_error(ctl, space, &res);

	case -ETIMEDOUT:
		tb_ctl_warn(ctl, "%llx: timeout reading config space %u from %#x\n",
			    route, space, offset);
		break;

	default:
		WARN(1, "tb_cfg_read: %d\n", res.err);
		break;
	}
	return res.err;
}
EXPORT_SYMBOL_FOR_MODULES(tb_cfg_read, "thunderbolt_apple");

int tb_cfg_write(struct tb_ctl *ctl, const void *buffer, u64 route, u32 port,
		 enum tb_cfg_space space, u32 offset, u32 length)
{
	struct tb_cfg_result res = tb_cfg_write_raw(ctl, buffer, route, port,
			space, offset, length, ctl->timeout_msec);
	switch (res.err) {
	case 0:
		/* Success */
		break;

	case 1:
		/* Thunderbolt error, tb_error holds the actual number */
		return tb_cfg_get_error(ctl, space, &res);

	case -ETIMEDOUT:
		tb_ctl_warn(ctl, "%llx: timeout writing config space %u to %#x\n",
			    route, space, offset);
		break;

	default:
		WARN(1, "tb_cfg_write: %d\n", res.err);
		break;
	}
	return res.err;
}
EXPORT_SYMBOL_FOR_MODULES(tb_cfg_write, "thunderbolt_apple");

/**
 * tb_cfg_get_upstream_port() - get upstream port number of switch at route
 * @ctl: Pointer to the control channel
 * @route: Route string of the router
 *
 * Reads the first dword from the switches TB_CFG_SWITCH config area and
 * returns the port number from which the reply originated.
 *
 * Return: Upstream port number on success or negative error code on failure.
 */
int tb_cfg_get_upstream_port(struct tb_ctl *ctl, u64 route)
{
	u32 dummy;
	struct tb_cfg_result res = tb_cfg_read_raw(ctl, &dummy, route, 0,
						   TB_CFG_SWITCH, 0, 1,
						   ctl->timeout_msec);
	if (res.err == 1)
		return -EIO;
	if (res.err)
		return res.err;
	return res.response_port;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

size_t tb_test_ctl_size(void)
{
	return sizeof(struct tb_ctl);
}

static struct tb_cfg_result tb_ctl_test_sync_stub(struct tb_ctl *ctl,
						  struct tb_cfg_request *req,
						  int timeout_msec)
{
	const struct cfg_read_pkg *hdr = req->request;
	struct tb_cfg_result res = { 0 };

	if (req->response_type == TB_CFG_PKG_READ) {
		struct cfg_write_pkg *reply = req->response;

		memset(reply, 0, req->response_size);
		reply->header = hdr->header;
		reply->addr = hdr->addr;
		reply->data[0] = 0xdeadbeef;
		reply->data[TB_CFG_MAX_DWORDS - 1] = 0xfeedface;
	} else {
		struct cfg_read_pkg *reply = req->response;

		memset(reply, 0, req->response_size);
		reply->header = hdr->header;
		reply->addr = hdr->addr;
	}
	return res;
}

static void tb_ctl_test_cfg_rw_length_bounds(struct kunit *test)
{
	struct tb_ctl *ctl;
	struct tb_cfg_result res;
	u32 *buf;

	static_assert(TB_CFG_MAX_DWORDS == 60);

	ctl = kunit_kzalloc(test, sizeof(*ctl), GFP_KERNEL);
	buf = kunit_kcalloc(test, TB_CFG_MAX_DWORDS, sizeof(*buf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctl);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	kunit_activate_static_stub(test, tb_cfg_request_sync, tb_ctl_test_sync_stub);

	/* Reject zero, oversized (> 60 dwords), overflow, and NULL buffer. */
	res = tb_cfg_read_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, 0, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_read_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, TB_CFG_MAX_DWORDS + 1, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_read_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, 65, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_read_raw(ctl, NULL, 0, 0, TB_CFG_SWITCH, 0, 1, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);

	res = tb_cfg_write_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, 0, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_write_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, TB_CFG_MAX_DWORDS + 1, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_write_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, 65, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);
	res = tb_cfg_write_raw(ctl, NULL, 0, 0, TB_CFG_SWITCH, 0, 1, 100);
	KUNIT_EXPECT_EQ(test, res.err, -EINVAL);

	/* Maximum valid 60-dword read and write succeed. */
	res = tb_cfg_read_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, TB_CFG_MAX_DWORDS, 100);
	KUNIT_EXPECT_EQ(test, res.err, 0);
	KUNIT_EXPECT_EQ(test, buf[0], 0xdeadbeefU);
	KUNIT_EXPECT_EQ(test, buf[TB_CFG_MAX_DWORDS - 1], 0xfeedfaceU);

	res = tb_cfg_write_raw(ctl, buf, 0, 0, TB_CFG_SWITCH, 0, TB_CFG_MAX_DWORDS, 100);
	KUNIT_EXPECT_EQ(test, res.err, 0);
}

static void tb_ctl_test_short_rx_frames(struct kunit *test)
{
	struct cfg_read_pkg read_req = {
		.header = tb_cfg_make_header(0),
		.addr = { .space = TB_CFG_SWITCH, .length = 1 },
	};
	struct tb_cfg_request req = {
		.request = &read_req,
		.request_size = sizeof(read_req),
		.request_type = TB_CFG_PKG_READ,
		.response_size = 8,
		.response_type = TB_CFG_PKG_READ,
	};
	struct cfg_error_pkg full_err = {
		.header = tb_cfg_make_header(0),
		.error = TB_CFG_ERROR_LINK_ERROR,
	};
	u32 *buf4 = kunit_kzalloc(test, 4, GFP_KERNEL);
	u32 *buf8 = kunit_kzalloc(test, 8, GFP_KERNEL);
	struct ctl_pkg pkg = {};
	struct tb_cfg_result res;

	KUNIT_ASSERT_NOT_NULL(test, buf4);
	KUNIT_ASSERT_NOT_NULL(test, buf8);

	/* 0/4/8-byte TB_CFG_PKG_ERROR must not read past buffer. */
	pkg.frame.eof = TB_CFG_PKG_ERROR;
	pkg.buffer = buf4;
	pkg.frame.size = 0;
	KUNIT_EXPECT_FALSE(test, tb_async_error(&pkg));
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));
	res = decode_error(&pkg);
	KUNIT_EXPECT_EQ(test, res.err, -EIO);

	pkg.frame.size = 4;
	KUNIT_EXPECT_FALSE(test, tb_async_error(&pkg));
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));
	res = decode_error(&pkg);
	KUNIT_EXPECT_EQ(test, res.err, -EIO);

	pkg.buffer = buf8;
	pkg.frame.size = 8;
	KUNIT_EXPECT_FALSE(test, tb_async_error(&pkg));
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));
	res = decode_error(&pkg);
	KUNIT_EXPECT_EQ(test, res.err, -EIO);

	/* Full 12-byte async error is accepted. */
	pkg.buffer = &full_err;
	pkg.frame.size = sizeof(full_err);
	KUNIT_EXPECT_TRUE(test, tb_async_error(&pkg));
	KUNIT_EXPECT_TRUE(test, tb_cfg_match(&req, &pkg));

	/* Short READ/WRITE/RESET packets fail match and parse_header safely. */
	pkg.frame.eof = TB_CFG_PKG_READ;
	pkg.buffer = buf8;
	pkg.frame.size = 8;
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));

	pkg.buffer = buf4;
	pkg.frame.size = 4;
	req.response_size = 4;
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));
	res = parse_header(&pkg, 4, TB_CFG_PKG_READ, 0);
	KUNIT_EXPECT_EQ(test, res.err, -EIO);

	pkg.frame.eof = TB_CFG_PKG_RESET;
	req.response_type = TB_CFG_PKG_RESET;
	KUNIT_EXPECT_FALSE(test, tb_cfg_match(&req, &pkg));
}

struct tb_ctl_test_ev_state {
	unsigned int events;
};

static bool tb_ctl_test_event_cb(void *data, enum tb_cfg_pkg_type type,
				 const void *buf, size_t size)
{
	struct tb_ctl_test_ev_state *st = data;

	st->events++;
	return true;
}

static void tb_ctl_test_rx_callback_drops_invalid_sizes(struct kunit *test)
{
	static const unsigned int bad_sizes[] = { 0, 3, 4, 5, 8, 12, TB_FRAME_SIZE + 4 };
	struct tb_ctl_test_ev_state ev = {};
	struct device *dev = kunit_device_register(test, "tb_ctl_rx_test");
	struct tb_nhi *nhi;
	struct tb_ring *rx;
	struct tb_ctl *ctl;
	struct ctl_pkg *pkg;
	u8 *buf;
	unsigned int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	rx = kunit_kzalloc(test, sizeof(*rx), GFP_KERNEL);
	ctl = kunit_kzalloc(test, sizeof(*ctl), GFP_KERNEL);
	pkg = kunit_kzalloc(test, sizeof(*pkg), GFP_KERNEL);
	buf = kunit_kzalloc(test, TB_FRAME_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, rx);
	KUNIT_ASSERT_NOT_NULL(test, ctl);
	KUNIT_ASSERT_NOT_NULL(test, pkg);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	nhi->dev = dev;
	spin_lock_init(&rx->lock);
	rx->running = false;
	ctl->nhi = nhi;
	ctl->rx = rx;
	ctl->callback = tb_ctl_test_event_cb;
	ctl->callback_data = &ev;
	mutex_init(&ctl->request_queue_lock);
	INIT_LIST_HEAD(&ctl->request_queue);

	pkg->ctl = ctl;
	pkg->buffer = buf;

	for (i = 0; i < ARRAY_SIZE(bad_sizes); i++) {
		unsigned int sz = bad_sizes[i];

		memset(buf, 0, TB_FRAME_SIZE);
		if (sz >= 4 && sz <= TB_FRAME_SIZE && (sz % 4) == 0) {
			/* Write a valid CRC so only the length guard rejects it. */
			*(__be32 *)(buf + sz - 4) = tb_crc(buf, sz - 4);
		}
		pkg->frame.eof = TB_CFG_PKG_ERROR;
		pkg->frame.size = sz;
		tb_ctl_rx_callback(rx, &pkg->frame, false);
		KUNIT_EXPECT_EQ(test, ev.events, 0U);
	}
}

static void tb_ctl_test_drain_requests_clears_active_and_krefs(struct kunit *test)
{
	struct tb_ctl *ctl;
	struct tb_cfg_request *r1, *r2;

	ctl = kunit_kzalloc(test, sizeof(*ctl), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctl);
	mutex_init(&ctl->request_queue_lock);
	INIT_LIST_HEAD(&ctl->request_queue);
	ctl->running = true;

	r1 = tb_cfg_request_alloc();
	r2 = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, r1);
	KUNIT_ASSERT_NOT_NULL(test, r2);

	scoped_guard(mutex, &ctl->request_queue_lock) {
		KUNIT_ASSERT_EQ(test, tb_cfg_request_enqueue_locked(ctl, r1), 0);
		KUNIT_ASSERT_EQ(test, tb_cfg_request_enqueue_locked(ctl, r2), 0);
	}
	KUNIT_EXPECT_EQ(test, kref_read(&r1->kref), 2U);
	KUNIT_EXPECT_EQ(test, kref_read(&r2->kref), 2U);

	KUNIT_EXPECT_EQ(test, tb_ctl_drain_requests(ctl), 2U);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctl->request_queue));
	KUNIT_EXPECT_TRUE(test, list_empty(&r1->list));
	KUNIT_EXPECT_TRUE(test, list_empty(&r2->list));
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(r1));
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(r2));
	KUNIT_EXPECT_EQ(test, kref_read(&r1->kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&r2->kref), 1U);

	/* Subsequent dequeue on drained requests must be a safe no-op. */
	scoped_guard(mutex, &ctl->request_queue_lock) {
		tb_cfg_request_dequeue_locked(r1);
		tb_cfg_request_dequeue_locked(r2);
	}
	KUNIT_EXPECT_EQ(test, kref_read(&r1->kref), 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&r2->kref), 1U);

	tb_cfg_request_put(r1);
	tb_cfg_request_put(r2);
}

struct tb_ctl_test_req_ctx {
	unsigned int match_calls;
	unsigned int copy_calls;
	unsigned int copy_complete_on;
	unsigned int callback_calls;
	struct completion done;
	struct tb_cfg_request *put_in_cb;
	int tx_ret;
};

static int tb_ctl_test_tx_stub(struct tb_ctl *ctl, const void *data,
			       size_t len, enum tb_cfg_pkg_type type)
{
	struct tb_ctl_test_req_ctx *ctx = kunit_get_current_test()->priv;

	return ctx->tx_ret;
}

static bool tb_ctl_test_req_match(const struct tb_cfg_request *req,
				  const struct ctl_pkg *pkg)
{
	struct tb_ctl_test_req_ctx *ctx = req->response;

	ctx->match_calls++;
	return true;
}

static bool tb_ctl_test_req_copy(struct tb_cfg_request *req,
				 const struct ctl_pkg *pkg)
{
	struct tb_ctl_test_req_ctx *ctx = req->response;

	ctx->copy_calls++;
	return ctx->copy_calls >= ctx->copy_complete_on;
}

static void tb_ctl_test_req_cb(void *data)
{
	struct tb_ctl_test_req_ctx *ctx = data;

	ctx->callback_calls++;
	if (ctx->put_in_cb)
		tb_cfg_request_put(ctx->put_in_cb);
	complete(&ctx->done);
}

static void tb_ctl_test_deliver_rx_read(struct tb_ring *rx,
					struct ctl_pkg *pkg, u8 *buf)
{
	struct cfg_read_pkg read_pkg = {
		.header = tb_cfg_make_header(0),
	};

	memset(buf, 0, TB_FRAME_SIZE);
	cpu_to_be32_array((__be32 *)buf, (const u32 *)&read_pkg,
			  sizeof(read_pkg) / 4);
	*(__be32 *)(buf + sizeof(read_pkg)) = tb_crc(buf, sizeof(read_pkg));
	pkg->frame.eof = TB_CFG_PKG_READ;
	pkg->frame.size = sizeof(read_pkg) + 4;
	tb_ctl_rx_callback(rx, &pkg->frame, false);
}

static struct tb_ctl *tb_ctl_test_alloc_ctl(struct kunit *test,
					    const char *name,
					    struct tb_ring **rx_out,
					    struct ctl_pkg **pkg_out,
					    u8 **buf_out)
{
	struct device *dev = kunit_device_register(test, name);
	struct tb_nhi *nhi;
	struct tb_ring *rx;
	struct tb_ctl *ctl;
	struct ctl_pkg *pkg;
	u8 *buf;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	rx = kunit_kzalloc(test, sizeof(*rx), GFP_KERNEL);
	ctl = kunit_kzalloc(test, sizeof(*ctl), GFP_KERNEL);
	pkg = kunit_kzalloc(test, sizeof(*pkg), GFP_KERNEL);
	buf = kunit_kzalloc(test, TB_FRAME_SIZE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, rx);
	KUNIT_ASSERT_NOT_NULL(test, ctl);
	KUNIT_ASSERT_NOT_NULL(test, pkg);
	KUNIT_ASSERT_NOT_NULL(test, buf);

	nhi->dev = dev;
	spin_lock_init(&rx->lock);
	rx->running = false;
	ctl->nhi = nhi;
	ctl->rx = rx;
	ctl->running = true;
	mutex_init(&ctl->request_queue_lock);
	INIT_LIST_HEAD(&ctl->request_queue);

	pkg->ctl = ctl;
	pkg->buffer = buf;

	*rx_out = rx;
	*pkg_out = pkg;
	*buf_out = buf;
	return ctl;
}

static void tb_ctl_test_rx_callback_single_completion(struct kunit *test)
{
	struct tb_ctl_test_req_ctx *ctx;
	struct tb_cfg_request *req;
	struct tb_ring *rx;
	struct ctl_pkg *pkg;
	struct tb_ctl *ctl;
	u8 *buf;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->done);
	ctx->copy_complete_on = 1;
	test->priv = ctx;
	kunit_activate_static_stub(test, tb_ctl_tx, tb_ctl_test_tx_stub);

	ctl = tb_ctl_test_alloc_ctl(test, "tb_ctl_dup_rx", &rx, &pkg, &buf);
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = ctx;

	KUNIT_ASSERT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx), 0);
	KUNIT_EXPECT_TRUE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 2U);

	/* First RX completes and atomically unlinks req before work runs. */
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 1U);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, list_empty(&req->list));

	/* Duplicate RX before flush_work must not re-enter match/copy. */
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->match_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 1U);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->done, HZ), 0UL);
	flush_work(&req->work);
	KUNIT_EXPECT_EQ(test, ctx->callback_calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);

	/* Duplicate RX after completion/stack pop must be ignored safely. */
	req->request = NULL;
	req->response = NULL;
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->match_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 1U);

	tb_cfg_request_put(req);
}

static void tb_ctl_test_rx_callback_multipacket(struct kunit *test)
{
	struct tb_ctl_test_req_ctx *ctx;
	struct tb_cfg_request *req;
	struct tb_ring *rx;
	struct ctl_pkg *pkg;
	struct tb_ctl *ctl;
	u8 *buf;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->done);
	ctx->copy_complete_on = 2;
	test->priv = ctx;
	kunit_activate_static_stub(test, tb_ctl_tx, tb_ctl_test_tx_stub);

	ctl = tb_ctl_test_alloc_ctl(test, "tb_ctl_multi_rx", &rx, &pkg, &buf);
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = ctx;

	KUNIT_ASSERT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx), 0);

	/* Packet 1 keeps request active on queue. */
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 1U);
	KUNIT_EXPECT_TRUE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_FALSE(test, list_empty(&req->list));

	/* Packet 2 completes and dequeues request; packet 3 is ignored. */
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 2U);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, list_empty(&req->list));

	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 2U);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->done, HZ), 0UL);
	flush_work(&req->work);
	KUNIT_EXPECT_EQ(test, ctx->callback_calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);

	tb_cfg_request_put(req);
}

static void tb_ctl_test_tx_failure_and_no_response(struct kunit *test)
{
	struct tb_ctl_test_req_ctx *ctx;
	struct tb_cfg_request *req;
	struct tb_ring *rx;
	struct ctl_pkg *pkg;
	struct tb_ctl *ctl;
	u8 *buf;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->done);
	ctx->copy_complete_on = 1;
	test->priv = ctx;
	kunit_activate_static_stub(test, tb_ctl_tx, tb_ctl_test_tx_stub);

	ctl = tb_ctl_test_alloc_ctl(test, "tb_ctl_tx_noresp", &rx, &pkg, &buf);

	/* TX failure never exposes req on request_queue or schedules work. */
	ctx->tx_ret = -ENOMEM;
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = ctx;

	KUNIT_EXPECT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx),
			-ENOMEM);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, list_empty(&ctl->request_queue));
	KUNIT_EXPECT_NULL(test, req->ctl);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);
	tb_cfg_request_put(req);

	/*
	 * No-response request (like __tb_xdomain_response) is not queued on
	 * request_queue, cannot be matched by RX frames, and survives callback
	 * dropping the caller reference while work drops its own reference.
	 */
	ctx->tx_ret = 0;
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = NULL;
	ctx->put_in_cb = req;
	/* Extra test reference so we can flush_work() and inspect kref. */
	tb_cfg_request_get(req);

	KUNIT_ASSERT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx), 0);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, list_empty(&ctl->request_queue));
	KUNIT_EXPECT_NULL(test, req->ctl);

	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	KUNIT_EXPECT_EQ(test, ctx->match_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx->copy_calls, 0U);

	KUNIT_EXPECT_NE(test, wait_for_completion_timeout(&ctx->done, HZ), 0UL);
	flush_work(&req->work);
	KUNIT_EXPECT_EQ(test, ctx->callback_calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);

	tb_cfg_request_put(req);
}

static void tb_ctl_test_cancel_balances_kref(struct kunit *test)
{
	struct tb_ctl_test_req_ctx *ctx;
	struct tb_cfg_request *req;
	struct tb_ring *rx;
	struct ctl_pkg *pkg;
	struct tb_ctl *ctl;
	u8 *buf;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	init_completion(&ctx->done);
	ctx->copy_complete_on = 1;
	test->priv = ctx;
	kunit_activate_static_stub(test, tb_ctl_tx, tb_ctl_test_tx_stub);

	ctl = tb_ctl_test_alloc_ctl(test, "tb_ctl_cancel", &rx, &pkg, &buf);

	/* Cancel while active on request_queue drops the queue ref cleanly. */
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = ctx;

	KUNIT_ASSERT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 2U);
	tb_cfg_request_cancel(req, -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, tb_cfg_request_is_canceled(req));
	KUNIT_EXPECT_EQ(test, req->result.err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);
	tb_cfg_request_put(req);

	/* Cancel racing with RX completion balances the transferred work ref. */
	req = tb_cfg_request_alloc();
	KUNIT_ASSERT_NOT_NULL(test, req);
	req->match = tb_ctl_test_req_match;
	req->copy = tb_ctl_test_req_copy;
	req->response = ctx;

	KUNIT_ASSERT_EQ(test, tb_cfg_request(ctl, req, tb_ctl_test_req_cb, ctx), 0);
	tb_ctl_test_deliver_rx_read(rx, pkg, buf);
	tb_cfg_request_cancel(req, -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, tb_cfg_request_is_active(req));
	KUNIT_EXPECT_TRUE(test, tb_cfg_request_is_canceled(req));
	KUNIT_EXPECT_EQ(test, req->result.err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, kref_read(&req->kref), 1U);
	tb_cfg_request_put(req);
}

static struct kunit_case tb_ctl_test_cases[] = {
	KUNIT_CASE(tb_ctl_test_cfg_rw_length_bounds),
	KUNIT_CASE(tb_ctl_test_short_rx_frames),
	KUNIT_CASE(tb_ctl_test_rx_callback_drops_invalid_sizes),
	KUNIT_CASE(tb_ctl_test_drain_requests_clears_active_and_krefs),
	KUNIT_CASE(tb_ctl_test_rx_callback_single_completion),
	KUNIT_CASE(tb_ctl_test_rx_callback_multipacket),
	KUNIT_CASE(tb_ctl_test_tx_failure_and_no_response),
	KUNIT_CASE(tb_ctl_test_cancel_balances_kref),
	{}
};

static struct kunit_suite tb_ctl_test_suite = {
	.name = "thunderbolt_ctl",
	.test_cases = tb_ctl_test_cases,
};

kunit_test_suite(tb_ctl_test_suite);
#endif
