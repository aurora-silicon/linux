// SPDX-License-Identifier: GPL-2.0
/*
 * Stream data over Thunderbolt/USB4 cable
 *
 * Copyright (C) 2026, Intel Corporation
 * Authors: Alan Borzeszkowski <alan.borzeszkowski@linux.intel.com>
 *	    Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#define pr_fmt(fmt) "tbstream: " fmt

#include <linux/cdev.h>
#include <linux/configfs.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/idr.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/spinlock.h>
#include <linux/thunderbolt.h>
#include <linux/uaccess.h>
#include <linux/uio.h>
#include <linux/uuid.h>
#include <linux/wait.h>
#include <kunit/static_stub.h>

/*
 * USB4STREAM - Stream data directly over Thunderbolt/USB4 cable
 *
 * HopIDs are configured by the user. In Linux this is done through
 * ConfigFS. Once that is done paths are be established the first time
 * the stream is opened. Typically the read side is opened first to make
 * sure all the data will be received.
 *
 * End-to-end flow control is mandatory on both sides.
 *
 * Data is sent to the other side as tunneled DATA packets. All the data
 * is owned by the user and passed as-is from the writer to the reader.
 *
 * Once the stream device is closed, a CLOSE packet is sent to the peer
 * so it can take the necessary action. On Linux this typically results
 * in EOF being returned to the reader.
 *
 * Tunneled packet types:
 *
 * +-------+---------+------------------+
 * |  PDF  |  Type   | Payload size     |
 * +-------+---------+------------------+
 * |   2   | DATA    | up to 4 KiB      |
 * |   3   | CLOSE   | up to 256 bytes  |
 * +-------+---------+------------------+
 *
 * Each stream can optionally publish configuration values under its own
 * XDomain property directory. The name of the directory is the name of
 * the stream in question and the UUID is up to the stream. For example
 * if the stream exposes video output then the directory name could be
 * "video".
 *
 * Below values are reserved and can be used by the stream:
 *
 * +----------+-----------+-------------------------+
 * |   Key    |   Type    | Contents                |
 * +----------+-----------+-------------------------+
 * | inhopid  | IMMEDIATE | Configured input HopID  |
 * | outhopid | IMMEDIATE | Configured output HopID |
 * +----------+-----------+-------------------------+
 *
 * It is allowed to add more stream specific properties as well if the
 * above are not enough.
 */

#define TBSTREAM_DEV_RING_SIZE		256
#define TBSTREAM_DEV_MIN_RING_SIZE	32
#define TBSTREAM_DEV_MAX_RING_SIZE	4096
#define TBSTREAM_DEV_THROTTLING		8192
#define TBSTREAM_DEV_MAX_THROTTLING	16776960
#define TBSTREAM_DEV_MAX_MINORS		4096

/**
 * enum tbstream_frame_pdf - PDF numbers for tunneled frames
 * @TBSTREAM_FRAME_START: PDF of the start of the frame
 * @TBSTREAM_DATA: PDF of the DATA frame
 * @TBSTREAM_CLOSE: PDF of the CLOSE frame
 */
enum tbstream_frame_pdf {
	TBSTREAM_FRAME_START = 1,
	TBSTREAM_DATA,
	TBSTREAM_CLOSE,
};

/**
 * struct tbstream_frame - Frame submitted to/from the rings
 * @sdev: Pointer to the stream device
 * @page: Page holding the packet
 * @offset: Offset inside @page if partial read is done
 * @completed: %true if the RX frame is completed
 * @frame: Underlying frame structure
 */
struct tbstream_frame {
	struct tbstream_dev *sdev;
	struct page *page;
	unsigned int offset;
	bool completed;
	struct ring_frame frame;
};

/**
 * struct tbstream_ring - Stream RX/TX ring structure
 * @ring: Pointer to the API ring
 * @prod: Current value of producer
 * @cons: Current value of consumer
 * @frames: Holds the ring frames
 */
struct tbstream_ring {
	struct tb_ring *ring;
	unsigned long prod;
	unsigned long cons;
	struct tbstream_frame *frames;
};

/**
 * struct tbstream_dev - Stream character device
 * @group: ConfigFS group for this device
 * @stream: Pointer to the stream if it is attached (%NULL otherwise)
 * @dev: Device backing the character device and reference count
 * @cdev: Character device used for tunneling
 * @cdev_registered: %true if @cdev has been registered
 * @index: Unique identifier for the character device
 * @in_hopid: In HopID
 * @out_hopid: Out HopID
 * @ring_size: Size of the rings
 * @throttling: Interrupt throttling rate in ns
 * @busy_poll: Instead of interrupts, busy poll the rings
 * @rx_pending: Receive ring has completions that need to be advanced
 * @rings_active: %true while @tx_ring and @rx_ring are allocated and started
 * @users: Number of times @cdev has been opened
 * @close_received: CLOSE packet appeared in the RX ring
 * @closed: CLOSE packet was handled in the read side
 * @detached: Stream was detached since the first open
 * @removed: Userspace removed the ConfigFS group underneath.
 * @wait: Waitqueue for open, read and write
 * @lock: Lock protecting this structure
 * @stream_lock: Protects lockless readers of @stream and @tx_ring/@rx_ring
 * @tx_ring: Transmit ring
 * @rx_ring: Receive ring
 * @list: Stream devices are linked through this
 *
 * @close_received is used on write side to notify the writer that the
 * other side sent CLOSE. @closed on the other hand is used on the read
 * side to make read(2) return EOF to the caller.
 */
struct tbstream_dev {
	struct config_group group;
	struct tbstream *stream;
	struct device dev;
	struct cdev cdev;
	bool cdev_registered;
	int index;
	int in_hopid;
	int out_hopid;
	unsigned int ring_size;
	unsigned int throttling;
	bool busy_poll;
	bool rx_pending;
	bool rings_active;
	int users;
	bool close_received;
	bool closed;
	bool detached;
	bool removed;
	wait_queue_head_t wait;
	struct mutex lock;
	/* Protects lockless readers of @stream and @tx_ring/@rx_ring */
	spinlock_t stream_lock;
	struct tbstream_ring tx_ring;
	struct tbstream_ring rx_ring;
	struct list_head list;
};

/**
 * struct tbstream_group - Config group for stream
 * @group: ConfigFS group for @stream
 * @stream: Stream the ConfigFS group is attached to. %NULL if there is
 *	    no stream attached.
 * @lock: Lock protecting this structure
 * @dev_list: List of stream devices
 *
 * This is the ConfigFS directory for one connection to another host.
 * There can be several &struct stream_dev linked through @dev_list of
 * this structure. Reference count managed through @group.
 */
struct tbstream_group {
	struct config_group group;
	struct tbstream *stream;
	struct mutex lock;
	struct list_head dev_list;
};

/**
 * struct tbstream - Stream service private data
 * @kref: Reference count
 * @svc: Pointer to the service device
 * @list: Streams are linked through this in @stream_list
 *
 * This represents the actual physical connection between two hosts.
 */
struct tbstream {
	struct kref kref;
	struct tb_service *svc;
	struct list_head list;
};

static DEFINE_IDA(tbstream_indices);

/* Protects tbstream_list */
static DEFINE_MUTEX(tbstream_lock);
static LIST_HEAD(tbstream_list);

/* Serializes tbstream_get()/put() */
static DEFINE_MUTEX(tbstream_kref_lock);

static const struct class tbstream_class = {
	.name = "tbstream",
};
static dev_t tbstream_devt;

/* Stream property directory UUID: 3a1cb984-c4d9-4469-a277-ce2fdfd11f0d */
static const uuid_t tbstream_dir_uuid =
	UUID_INIT(0x3a1cb984, 0xc4d9, 0x4469,
		  0xa2, 0x77, 0xce, 0x2f, 0xdf, 0xd1, 0x1f, 0x0d);

static struct tb_property_dir *tbstream_dir;

static int tbstream_dev_set_name(struct device *dev, int index)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_dev_set_name, dev, index);
	return dev_set_name(dev, "tbstream%d", index);
}

static int tbstream_cdev_add(struct tbstream_dev *sdev)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_cdev_add, sdev);
	return cdev_device_add(&sdev->cdev, &sdev->dev);
}

static void tbstream_cdev_del(struct tbstream_dev *sdev)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_cdev_del, sdev);
	cdev_device_del(&sdev->cdev, &sdev->dev);
}

static int tbstream_xdomain_alloc_in_hopid(struct tb_xdomain *xd, int hopid)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_alloc_in_hopid, xd, hopid);
	return tb_xdomain_alloc_in_hopid(xd, hopid);
}

static void tbstream_xdomain_release_in_hopid(struct tb_xdomain *xd, int hopid)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_release_in_hopid, xd,
				   hopid);
	tb_xdomain_release_in_hopid(xd, hopid);
}

static int tbstream_xdomain_alloc_out_hopid(struct tb_xdomain *xd, int hopid)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_alloc_out_hopid, xd, hopid);
	return tb_xdomain_alloc_out_hopid(xd, hopid);
}

static void tbstream_xdomain_release_out_hopid(struct tb_xdomain *xd, int hopid)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_release_out_hopid, xd,
				   hopid);
	tb_xdomain_release_out_hopid(xd, hopid);
}

static struct tb_ring *tbstream_ring_alloc_tx(struct tb_nhi *nhi, int hop,
					      int size, unsigned int flags)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_alloc_tx, nhi, hop, size,
				   flags);
	return tb_ring_alloc_tx(nhi, hop, size, flags);
}

static struct tb_ring *tbstream_ring_alloc_rx(struct tb_nhi *nhi, int hop,
					      int size, unsigned int flags,
					      int e2e_tx_hop, u16 sof_mask,
					      u16 eof_mask,
					      void (*start_poll)(void *),
					      void *poll_data)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_alloc_rx, nhi, hop, size,
				   flags, e2e_tx_hop, sof_mask, eof_mask,
				   start_poll, poll_data);
	return tb_ring_alloc_rx(nhi, hop, size, flags, e2e_tx_hop, sof_mask,
				eof_mask, start_poll, poll_data);
}

static void tbstream_ring_start_hw(struct tb_ring *ring)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_start_hw, ring);
	tb_ring_start(ring);
}

static void tbstream_ring_stop_hw(struct tb_ring *ring)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_stop_hw, ring);
	tb_ring_stop(ring);
}

static void tbstream_ring_free_hw(struct tb_ring *ring)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_free_hw, ring);
	tb_ring_free(ring);
}

static bool tbstream_ring_flush_hw(struct tb_ring *ring,
				   unsigned int timeout_msec)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_flush_hw, ring, timeout_msec);
	return tb_ring_flush(ring, timeout_msec);
}

static int tbstream_ring_throttling_hw(struct tb_ring *ring,
				       unsigned int interval_nsec)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_throttling_hw, ring,
				   interval_nsec);
	return tb_ring_throttling(ring, interval_nsec);
}

static int tbstream_ring_rx_hw(struct tb_ring *ring, struct ring_frame *frame)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_ring_rx_hw, ring, frame);
	return tb_ring_rx(ring, frame);
}

static int tbstream_xdomain_enable_paths(struct tb_xdomain *xd,
					 int transmit_path, int transmit_ring,
					 int receive_path, int receive_ring)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_enable_paths, xd,
				   transmit_path, transmit_ring, receive_path,
				   receive_ring);
	return tb_xdomain_enable_paths(xd, transmit_path, transmit_ring,
				       receive_path, receive_ring);
}

static int tbstream_xdomain_disable_paths(struct tb_xdomain *xd,
					  int transmit_path, int transmit_ring,
					  int receive_path, int receive_ring)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_xdomain_disable_paths, xd,
				   transmit_path, transmit_ring, receive_path,
				   receive_ring);
	return tb_xdomain_disable_paths(xd, transmit_path, transmit_ring,
					receive_path, receive_ring);
}

static dma_addr_t tbstream_dma_map_page(struct device *dev, struct page *page,
					size_t size,
					enum dma_data_direction dir)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_dma_map_page, dev, page, size, dir);
	return dma_map_page(dev, page, 0, size, dir);
}

static int tbstream_dma_mapping_error(struct device *dev, dma_addr_t addr)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_dma_mapping_error, dev, addr);
	return dma_mapping_error(dev, addr);
}

static void tbstream_dma_unmap_page(struct device *dev, dma_addr_t addr,
				    size_t size, enum dma_data_direction dir)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_dma_unmap_page, dev, addr, size,
				   dir);
	dma_unmap_page(dev, addr, size, dir);
}

static void tbstream_service_properties_changed(struct tb_service *svc)
{
	KUNIT_STATIC_STUB_REDIRECT(tbstream_service_properties_changed, svc);
	tb_service_properties_changed(svc);
}

static void tbstream_release(struct kref *kref)
{
	struct tbstream *stream = container_of(kref, typeof(*stream), kref);

	tb_service_put(stream->svc);
	kfree(stream);
}

static void tbstream_put(struct tbstream *stream)
{
	if (stream) {
		guard(mutex)(&tbstream_kref_lock);
		kref_put(&stream->kref, tbstream_release);
	}
}

static struct tbstream *tbstream_get(struct tbstream *stream)
{
	if (stream) {
		guard(mutex)(&tbstream_kref_lock);
		kref_get(&stream->kref);
	}
	return stream;
}

static inline bool tbstream_valid(const struct tbstream *stream)
{
	if (stream)
		return !tb_service_parent(stream->svc)->is_unplugged;
	return false;
}

static void tbstream_ring_free(struct tbstream_ring *ring)
{
	struct device *dma_dev;
	enum dma_data_direction dir;
	int i;

	if (!ring->ring)
		return;

	if (ring->frames) {
		dma_dev = tb_ring_dma_device(ring->ring);
		if (ring->ring->is_tx)
			dir = DMA_TO_DEVICE;
		else
			dir = DMA_FROM_DEVICE;

		for (i = 0; i < tb_ring_size(ring->ring); i++) {
			struct tbstream_frame *sf = &ring->frames[i];

			if (sf->frame.buffer_phy)
				tbstream_dma_unmap_page(dma_dev,
							sf->frame.buffer_phy,
							TB_MAX_FRAME_SIZE, dir);
			sf->frame.buffer_phy = 0;
			if (sf->page)
				__free_page(sf->page);
			sf->page = NULL;
		}

		kfree(ring->frames);
		ring->frames = NULL;
	}

	ring->prod = 0;
	ring->cons = 0;
}

static inline bool tbstream_ring_available(const struct tbstream_ring *ring)
{
	return ring->prod > ring->cons;
}

static void tbstream_ring_poll(struct tbstream_ring *ring)
{
	struct ring_frame *frame;

	while ((frame = tb_ring_poll(ring->ring)))
		frame->callback(ring->ring, frame, false);
}

static inline struct tb_xdomain *tbstream_dev_xdomain(struct tbstream_dev *sdev)
{
	if (sdev->stream)
		return tb_service_parent(sdev->stream->svc);
	return NULL;
}

static void tbstream_dev_release(struct device *dev)
{
	struct tbstream_dev *sdev = container_of(dev, struct tbstream_dev, dev);

	if (sdev->stream) {
		struct tb_xdomain *xd = tbstream_dev_xdomain(sdev);

		if (sdev->out_hopid > 0)
			tbstream_xdomain_release_out_hopid(xd, sdev->out_hopid);
		if (sdev->in_hopid > 0)
			tbstream_xdomain_release_in_hopid(xd, sdev->in_hopid);

		tbstream_put(sdev->stream);
	}
	mutex_destroy(&sdev->lock);
	ida_free(&tbstream_indices, sdev->index);
	kfree(sdev);
}

static inline void tbstream_dev_put(struct tbstream_dev *sdev)
{
	put_device(&sdev->dev);
}

static inline struct tbstream_dev *tbstream_dev_get(struct tbstream_dev *sdev)
{
	get_device(&sdev->dev);
	return sdev;
}

/* sdev->stream_lock must be held */
static int __tbstream_dev_valid(struct tbstream_dev *sdev)
{
	if (!tbstream_valid(sdev->stream))
		return -ENXIO;
	if (READ_ONCE(sdev->in_hopid) <= 0 || READ_ONCE(sdev->out_hopid) <= 0)
		return -EINVAL;
	return 0;
}

static int tbstream_dev_valid(struct tbstream_dev *sdev)
{
	guard(spinlock_irqsave)(&sdev->stream_lock);
	return __tbstream_dev_valid(sdev);
}

static inline bool tbstream_dev_removed(const struct tbstream_dev *sdev)
{
	return READ_ONCE(sdev->removed);
}

static inline bool tbstream_dev_rings_active(const struct tbstream_dev *sdev)
{
	return READ_ONCE(sdev->rings_active);
}

static inline bool tbstream_dev_close_received(const struct tbstream_dev *sdev)
{
	return READ_ONCE(sdev->close_received);
}

static inline bool tbstream_dev_closed(const struct tbstream_dev *sdev)
{
	return READ_ONCE(sdev->closed);
}

static inline bool tbstream_dev_rx_pending(const struct tbstream_dev *sdev)
{
	return READ_ONCE(sdev->rx_pending);
}

static void
tbstream_dev_rx_callback(struct tb_ring *ring, struct ring_frame *frame,
			 bool canceled)
{
	struct tbstream_frame *sf = container_of(frame, typeof(*sf), frame);
	struct tbstream_dev *sdev = sf->sdev;
	__poll_t mask;

	if (canceled)
		return;

	sf->completed = true;
	sdev->rx_ring.prod++;

	mask = EPOLLIN | EPOLLRDNORM;
	/*
	 * The CLOSE packet does not have a payload so the flags do not
	 * matter. The read_iter() deals with the flags.
	 */
	if (sf->frame.eof == TBSTREAM_CLOSE) {
		WRITE_ONCE(sdev->close_received, true);
		mask |= EPOLLHUP;
	}

	wake_up_interruptible_poll(&sdev->wait, mask);
}

static struct tbstream_frame *
tbstream_dev_completed_rx(struct tbstream_dev *sdev)
{
	struct device *dma_dev = tb_ring_dma_device(sdev->rx_ring.ring);
	struct tbstream_frame *sf;
	int index;

	index = sdev->rx_ring.cons % tb_ring_size(sdev->rx_ring.ring);
	sf = &sdev->rx_ring.frames[index];
	if (!sf->completed)
		return NULL;

	dma_sync_single_for_cpu(dma_dev, sf->frame.buffer_phy,
				tb_ring_frame_size(&sf->frame),
				DMA_FROM_DEVICE);
	return sf;
}

static int tbstream_dev_consume_rx(struct tbstream_dev *sdev)
{
	struct device *dma_dev = tb_ring_dma_device(sdev->rx_ring.ring);
	struct tbstream_frame *sf;
	int index;

	index = sdev->rx_ring.cons % tb_ring_size(sdev->rx_ring.ring);
	sdev->rx_ring.cons++;

	sf = &sdev->rx_ring.frames[index];
	sf->completed = false;
	sf->offset = 0;
	sf->frame.size = 0;

	dma_sync_single_for_device(dma_dev, sf->frame.buffer_phy,
				   tb_ring_frame_size(&sf->frame),
				   DMA_FROM_DEVICE);

	return tb_ring_rx(sdev->rx_ring.ring, &sf->frame);
}

static int tbstream_dev_alloc_rx_buffers(struct tbstream_dev *sdev)
{
	size_t ring_size = tb_ring_size(sdev->rx_ring.ring);
	int i;

	sdev->rx_ring.frames = kzalloc_objs(struct tbstream_frame, ring_size);
	if (!sdev->rx_ring.frames)
		return -ENOMEM;

	for (i = 0; i < ring_size; i++) {
		struct device *dma_dev = tb_ring_dma_device(sdev->rx_ring.ring);
		struct tbstream_frame *sf = &sdev->rx_ring.frames[i];
		dma_addr_t dma_addr;
		int ret;

		sf->page = alloc_page(GFP_KERNEL);
		if (!sf->page)
			return -ENOMEM;

		dma_addr = tbstream_dma_map_page(dma_dev, sf->page,
						 TB_MAX_FRAME_SIZE,
						 DMA_FROM_DEVICE);
		if (tbstream_dma_mapping_error(dma_dev, dma_addr)) {
			__free_page(sf->page);
			sf->page = NULL;
			return -ENOMEM;
		}

		sf->sdev = sdev;
		sf->frame.callback = tbstream_dev_rx_callback;
		sf->frame.buffer_phy = dma_addr;

		ret = tbstream_ring_rx_hw(sdev->rx_ring.ring, &sf->frame);
		if (ret)
			return ret;
	}

	sdev->rx_ring.cons = 0;
	sdev->rx_ring.prod = 0;
	return 0;
}

static void
tbstream_dev_tx_callback(struct tb_ring *ring, struct ring_frame *frame,
			 bool canceled)
{
	struct tbstream_frame *sf = container_of(frame, typeof(*sf), frame);
	struct tbstream_dev *sdev = sf->sdev;

	if (canceled)
		return;

	sdev->tx_ring.prod++;
	if (sf->frame.eof == TBSTREAM_DATA)
		wake_up_interruptible_poll(&sdev->wait, EPOLLOUT | EPOLLWRNORM);
}

static int tbstream_dev_alloc_tx_buffers(struct tbstream_dev *sdev)
{
	struct device *dma_dev = tb_ring_dma_device(sdev->tx_ring.ring);
	size_t ring_size = tb_ring_size(sdev->tx_ring.ring);
	int i;

	sdev->tx_ring.frames = kzalloc_objs(struct tbstream_frame, ring_size);
	if (!sdev->tx_ring.frames)
		return -ENOMEM;

	for (i = 0; i < ring_size; i++) {
		struct tbstream_frame *sf = &sdev->tx_ring.frames[i];
		dma_addr_t dma_addr;

		sf->page = alloc_page(GFP_KERNEL);
		if (!sf->page)
			return -ENOMEM;

		dma_addr = tbstream_dma_map_page(dma_dev, sf->page,
						 TB_MAX_FRAME_SIZE,
						 DMA_TO_DEVICE);
		if (tbstream_dma_mapping_error(dma_dev, dma_addr)) {
			__free_page(sf->page);
			sf->page = NULL;
			return -ENOMEM;
		}

		sf->sdev = sdev;
		sf->frame.callback = tbstream_dev_tx_callback;
		sf->frame.buffer_phy = dma_addr;
		sf->frame.sof = TBSTREAM_FRAME_START;
	}

	sdev->tx_ring.cons = 0;
	sdev->tx_ring.prod = ring_size - 1;
	return 0;
}

static struct tbstream_frame *
tbstream_dev_alloc_tx(struct tbstream_dev *sdev, enum tbstream_frame_pdf pdf,
		      struct iov_iter *from, size_t size)
{
	struct device *dma_dev = tb_ring_dma_device(sdev->tx_ring.ring);
	struct tbstream_frame *sf;
	int index;

	if (!tbstream_ring_available(&sdev->tx_ring))
		return ERR_PTR(-ENOBUFS);

	index = sdev->tx_ring.cons % tb_ring_size(sdev->tx_ring.ring);
	sdev->tx_ring.cons++;

	sf = &sdev->tx_ring.frames[index];
	sf->frame.size = size < TB_MAX_FRAME_SIZE ? size : 0;
	sf->frame.eof = pdf;

	dma_sync_single_for_cpu(dma_dev, sf->frame.buffer_phy, size,
				DMA_TO_DEVICE);
	if (pdf == TBSTREAM_DATA) {
		if (copy_page_from_iter(sf->page, 0, size, from) != size) {
			sdev->tx_ring.cons--;
			return ERR_PTR(-EFAULT);
		}
	} else {
		memset(page_address(sf->page), 0, size);
	}
	dma_sync_single_for_device(dma_dev, sf->frame.buffer_phy, size,
				   DMA_TO_DEVICE);
	return sf;
}

static int
tbstream_dev_send_data(struct tbstream_dev *sdev, struct iov_iter *from,
		       size_t size)
{
	struct tbstream_frame *sf;

	sf = tbstream_dev_alloc_tx(sdev, TBSTREAM_DATA, from, size);
	if (IS_ERR(sf))
		return PTR_ERR(sf);
	return tb_ring_tx(sdev->tx_ring.ring, &sf->frame);
}

static int tbstream_dev_send_close(struct tbstream_dev *sdev)
{
	struct tbstream_frame *sf;
	ktime_t timeout;

	KUNIT_STATIC_STUB_REDIRECT(tbstream_dev_send_close, sdev);

	/*
	 * Wait for the ring to have available slots before we send the
	 * CLOSE packet.
	 */
	timeout = ktime_add_ms(ktime_get(), 500);
	do {
		if (tbstream_ring_available(&sdev->tx_ring))
			break;
		/*
		 * For busy polling we need to advance the ring here as
		 * well to make the slots available.
		 */
		if (sdev->busy_poll)
			tbstream_ring_poll(&sdev->tx_ring);
		fsleep(15);
	} while (ktime_before(ktime_get(), timeout));

	sf = tbstream_dev_alloc_tx(sdev, TBSTREAM_CLOSE, NULL, SZ_256);
	if (IS_ERR(sf))
		return PTR_ERR(sf);
	return tb_ring_tx(sdev->tx_ring.ring, &sf->frame);
}

static void tbstream_dev_start_poll(void *data)
{
	struct tbstream_dev *sdev = data;

	WRITE_ONCE(sdev->rx_pending, true);
	wake_up_interruptible_poll(&sdev->wait, EPOLLIN | EPOLLRDNORM);
}

/* sdev->lock must be held */
static void tbstream_dev_advance_rx(struct tbstream_dev *sdev)
{
	/*
	 * Clear before running the completions so that an interrupt
	 * that arrives while we are doing that is not missed.
	 */
	WRITE_ONCE(sdev->rx_pending, false);
	tbstream_ring_poll(&sdev->rx_ring);
}

/* sdev->lock must be held */
static void tbstream_dev_complete_rx(struct tbstream_dev *sdev)
{
	if (!sdev->busy_poll)
		tb_ring_poll_complete(sdev->rx_ring.ring);
}

static int tbstream_dev_start(struct tbstream_dev *sdev)
{
	struct tb_xdomain *xd = tbstream_dev_xdomain(sdev);
	unsigned int flags = RING_FLAG_FRAME | RING_FLAG_E2E;
	void (*start_poll)(void *) = NULL;
	struct tb_ring *ring, *tx_ring, *rx_ring;
	u16 sof_mask, eof_mask;
	int ret, e2e_tx_hop;

	if (!xd)
		return -ENXIO;

	if (sdev->busy_poll)
		flags |= RING_FLAG_NO_INTERRUPT;
	else
		start_poll = tbstream_dev_start_poll;

	ring = tbstream_ring_alloc_tx(xd->tb->nhi, -1, sdev->ring_size, flags);
	if (!ring)
		return -ENOMEM;
	scoped_guard(spinlock_irqsave, &sdev->stream_lock)
		sdev->tx_ring.ring = ring;

	ret = tbstream_dev_alloc_tx_buffers(sdev);
	if (ret)
		goto err_free_tx_buffers;

	e2e_tx_hop = ring->hop;
	sof_mask = BIT(TBSTREAM_FRAME_START);
	eof_mask = BIT(TBSTREAM_DATA) | BIT(TBSTREAM_CLOSE);

	ring = tbstream_ring_alloc_rx(xd->tb->nhi, -1, sdev->ring_size, flags,
				      e2e_tx_hop, sof_mask, eof_mask,
				      start_poll, sdev);
	if (!ring) {
		ret = -ENOMEM;
		goto err_free_tx_buffers;
	}
	scoped_guard(spinlock_irqsave, &sdev->stream_lock)
		sdev->rx_ring.ring = ring;

	ret = tbstream_xdomain_enable_paths(xd, sdev->out_hopid,
					    sdev->tx_ring.ring->hop,
					    sdev->in_hopid,
					    sdev->rx_ring.ring->hop);
	if (ret)
		goto err_free_rx;

	tbstream_ring_throttling_hw(sdev->tx_ring.ring, sdev->throttling);
	tbstream_ring_throttling_hw(sdev->rx_ring.ring, sdev->throttling);

	sdev->rx_pending = false;

	tbstream_ring_start_hw(sdev->tx_ring.ring);
	tbstream_ring_start_hw(sdev->rx_ring.ring);

	ret = tbstream_dev_alloc_rx_buffers(sdev);
	if (ret)
		goto err_stop;

	WRITE_ONCE(sdev->rings_active, true);
	return 0;

err_stop:
	tbstream_xdomain_disable_paths(xd, sdev->out_hopid,
				       sdev->tx_ring.ring->hop,
				       sdev->in_hopid,
				       sdev->rx_ring.ring->hop);
	tbstream_ring_stop_hw(sdev->rx_ring.ring);
	tbstream_ring_stop_hw(sdev->tx_ring.ring);
	tbstream_ring_free(&sdev->rx_ring);
err_free_rx:
	scoped_guard(spinlock_irqsave, &sdev->stream_lock) {
		rx_ring = sdev->rx_ring.ring;
		sdev->rx_ring.ring = NULL;
	}
	tbstream_ring_free_hw(rx_ring);
err_free_tx_buffers:
	tbstream_ring_free(&sdev->tx_ring);
	scoped_guard(spinlock_irqsave, &sdev->stream_lock) {
		tx_ring = sdev->tx_ring.ring;
		sdev->tx_ring.ring = NULL;
	}
	tbstream_ring_free_hw(tx_ring);

	return ret;
}

static bool tbstream_dev_tx_drained(const struct tbstream_dev *sdev)
{
	const struct tbstream_ring *ring = &sdev->tx_ring;

	/*
	 * Everything is completed when number of free TX slots is back
	 * to the maximum.
	 */
	return ring->prod - ring->cons == tb_ring_size(ring->ring) - 1;
}

static void tbstream_dev_stop(struct tbstream_dev *sdev)
{
	struct tb_ring *tx_ring, *rx_ring;
	struct tb_xdomain *xd;

	WRITE_ONCE(sdev->rings_active, false);
	if (!sdev->tx_ring.ring || !sdev->rx_ring.ring)
		return;

	if (sdev->busy_poll) {
		/*
		 * When busy polling we must advance the ring ourselves
		 * to push all outstanding frames on the wire.
		 */
		ktime_t timeout = ktime_add_ms(ktime_get(), 500);

		do {
			if (tbstream_dev_tx_drained(sdev))
				break;
			tbstream_ring_poll(&sdev->tx_ring);
			fsleep(15);
		} while (ktime_before(ktime_get(), timeout));
	} else {
		tbstream_ring_flush_hw(sdev->tx_ring.ring, 500);
	}

	/*
	 * Tear down the paths before the rings so that the data still in
	 * flight has somewhere to drain to.
	 */
	xd = tbstream_dev_xdomain(sdev);
	if (xd) {
		tbstream_xdomain_disable_paths(xd, sdev->out_hopid,
					       sdev->tx_ring.ring->hop,
					       sdev->in_hopid,
					       sdev->rx_ring.ring->hop);
	}

	tbstream_ring_stop_hw(sdev->tx_ring.ring);
	tbstream_ring_stop_hw(sdev->rx_ring.ring);

	tbstream_ring_free(&sdev->rx_ring);
	tbstream_ring_free(&sdev->tx_ring);

	scoped_guard(spinlock_irqsave, &sdev->stream_lock) {
		rx_ring = sdev->rx_ring.ring;
		tx_ring = sdev->tx_ring.ring;
		sdev->rx_ring.ring = NULL;
		sdev->tx_ring.ring = NULL;
	}

	tbstream_ring_free_hw(rx_ring);
	tbstream_ring_free_hw(tx_ring);
}

/* Use only with read_iter/write_iter() to handle nowait */
static int tbstream_dev_lock(struct tbstream_dev *sdev, bool nowait)
{
	if (nowait) {
		if (!mutex_trylock(&sdev->lock))
			return -EAGAIN;
	} else {
		if (mutex_lock_interruptible(&sdev->lock))
			return -ERESTARTSYS;
	}
	return 0;
}

/* Must not be called with @sdev->lock held */
static int tbstream_dev_busy_poll_wait(struct tbstream_dev *sdev,
				       struct tbstream_ring *ring)
{
	for (;;) {
		if (signal_pending(current))
			return -ERESTARTSYS;
		if (!tbstream_dev_rings_active(sdev) ||
		    tbstream_dev_closed(sdev) || tbstream_dev_removed(sdev))
			return 0;

		scoped_guard(spinlock_irqsave, &sdev->stream_lock) {
			struct tb_ring *r = ring->ring;
			struct tb_ring *rx = sdev->rx_ring.ring;

			if (__tbstream_dev_valid(sdev) != 0 || !r || !rx)
				return 0;
			if (tb_ring_poll_pending(r))
				return 0;
			/*
			 * For TX ring we need to check the RX side too because
			 * it might have received CLOSE packet.
			 */
			if (ring == &sdev->tx_ring && tb_ring_poll_pending(rx))
				return 0;
		}
		cond_resched();
	}
}

static bool
tbstream_dev_has_event(struct tbstream_dev *sdev, struct tbstream_ring *ring)
{
	if (!tbstream_dev_rings_active(sdev))
		return true;
	if (tbstream_dev_closed(sdev))
		return true;
	if (tbstream_dev_removed(sdev))
		return true;
	if (tbstream_dev_rx_pending(sdev))
		return true;
	if (tbstream_ring_available(ring))
		return true;

	guard(spinlock_irqsave)(&sdev->stream_lock);
	if (__tbstream_dev_valid(sdev) != 0)
		return true;
	if (!sdev->rx_ring.ring)
		return true;
	return tb_ring_poll_pending(sdev->rx_ring.ring);
}

static ssize_t
tbstream_dev_fops_read_iter(struct kiocb *kiocb, struct iov_iter *to)
{
	struct file *file = kiocb->ki_filp;
	bool nowait = file->f_flags & O_NONBLOCK || kiocb->ki_flags & IOCB_NOWAIT;
	struct tbstream_dev *sdev = file->private_data;
	size_t nbytes;
	int ret;

	/* Removing the group detaches the stream but is still EOF */
	ret = tbstream_dev_valid(sdev);
	if (ret)
		return tbstream_dev_removed(sdev) ? 0 : ret;

	ret = tbstream_dev_lock(sdev, nowait);
	if (ret)
		return ret;

	for (;;) {
		if (tbstream_dev_removed(sdev)) {
			mutex_unlock(&sdev->lock);
			return 0;
		}

		ret = tbstream_dev_valid(sdev);
		if (ret) {
			mutex_unlock(&sdev->lock);
			return ret;
		}

		if (!tbstream_dev_rings_active(sdev)) {
			mutex_unlock(&sdev->lock);
			return -ENXIO;
		}

		/* Advance RX completions */
		tbstream_dev_advance_rx(sdev);

		if (tbstream_dev_closed(sdev)) {
			mutex_unlock(&sdev->lock);
			return 0;
		}

		if (tbstream_ring_available(&sdev->rx_ring))
			break;

		/* Polled all we could. Re-enable the interrupt now. */
		tbstream_dev_complete_rx(sdev);
		mutex_unlock(&sdev->lock);

		if (nowait)
			return -EAGAIN;

		if (sdev->busy_poll) {
			ret = tbstream_dev_busy_poll_wait(sdev, &sdev->rx_ring);
			if (ret)
				return ret;
		} else {
			ret = wait_event_interruptible(sdev->wait,
				tbstream_dev_has_event(sdev, &sdev->rx_ring));
			if (ret)
				return ret;
		}

		ret = tbstream_dev_lock(sdev, nowait);
		if (ret)
			return ret;
	}

	nbytes = 0;
	while (iov_iter_count(to)) {
		struct tbstream_frame *sf;
		size_t size, sf_size;

		sf = tbstream_dev_completed_rx(sdev);
		if (!sf)
			break;
		/*
		 * CLOSE tunneled packet. If userspace already read
		 * something then we stop processing now and return
		 * those bytes. Next time the first frame will be CLOSE
		 * in which case we return EOF to the user.
		 */
		if (sf->frame.eof == TBSTREAM_CLOSE) {
			if (!nbytes) {
				tbstream_dev_consume_rx(sdev);
				WRITE_ONCE(sdev->closed, true);
			}
			break;
		} else if (sf->frame.flags &
			   (RING_DESC_CRC_ERROR | RING_DESC_BUFFER_OVERRUN)) {
			/*
			 * If something was already read return that now
			 * and next read will report the error.
			 */
			if (!nbytes) {
				pr_warn("corrupted frame received, flags %#x\n",
					sf->frame.flags);
				tbstream_dev_consume_rx(sdev);
				ret = -EIO;
			}
			break;
		}

		sf_size = tb_ring_frame_size(&sf->frame);
		size = min(iov_iter_count(to), sf_size);

		if (copy_page_to_iter(sf->page, sf->offset, size, to) != size) {
			ret = -EFAULT;
			break;
		}

		/*
		 * If not all data from the frame is read so leave it in
		 * place and update the offset accordingly so next read
		 * gets the rest.
		 */
		if (size < sf_size) {
			sf->offset += size;
			sf->frame.size = sf_size - size;
		} else {
			ret = tbstream_dev_consume_rx(sdev);
			if (ret)
				break;
		}

		nbytes += size;
	}

	mutex_unlock(&sdev->lock);
	if (ret)
		return ret;
	return nbytes;
}

static void tbstream_dev_advance_both(struct tbstream_dev *sdev)
{
	/*
	 * When busy polling, advance TX completions manually.
	 *
	 * We also need to advance the RX side in both modes to be able
	 * to receive CLOSE packet from the other peer if there is no
	 * reader.
	 */
	if (sdev->busy_poll) {
		tbstream_ring_poll(&sdev->tx_ring);
		tbstream_dev_advance_rx(sdev);
	} else if (tbstream_dev_rx_pending(sdev) ||
		   tb_ring_poll_pending(sdev->rx_ring.ring)) {
		tbstream_dev_advance_rx(sdev);
		tbstream_dev_complete_rx(sdev);
	}
}

static ssize_t
tbstream_dev_fops_write_iter(struct kiocb *kiocb, struct iov_iter *from)
{
	struct file *file = kiocb->ki_filp;
	bool nowait = file->f_flags & O_NONBLOCK || kiocb->ki_flags & IOCB_NOWAIT;
	struct tbstream_dev *sdev = file->private_data;
	size_t nbytes;
	int ret;

	ret = tbstream_dev_valid(sdev);
	if (ret)
		return ret;

	ret = tbstream_dev_lock(sdev, nowait);
	if (ret)
		return ret;

	for (;;) {
		ret = tbstream_dev_valid(sdev);
		if (ret) {
			mutex_unlock(&sdev->lock);
			return ret;
		}

		if (!tbstream_dev_rings_active(sdev)) {
			mutex_unlock(&sdev->lock);
			return -ENXIO;
		}

		/* Advance TX (and RX) completions */
		tbstream_dev_advance_both(sdev);

		if (tbstream_dev_close_received(sdev)) {
			mutex_unlock(&sdev->lock);
			return -EPIPE;
		}

		if (tbstream_dev_removed(sdev)) {
			mutex_unlock(&sdev->lock);
			return -ENXIO;
		}

		if (tbstream_ring_available(&sdev->tx_ring))
			break;

		mutex_unlock(&sdev->lock);

		if (nowait)
			return -EAGAIN;

		if (sdev->busy_poll) {
			ret = tbstream_dev_busy_poll_wait(sdev, &sdev->tx_ring);
			if (ret)
				return ret;
		} else {
			ret = wait_event_interruptible(sdev->wait,
				tbstream_dev_has_event(sdev, &sdev->tx_ring) ||
				tbstream_dev_close_received(sdev));
			if (ret)
				return ret;
		}

		ret = tbstream_dev_lock(sdev, nowait);
		if (ret)
			return ret;
	}

	nbytes = 0;
	while (iov_iter_count(from)) {
		size_t size;

		size = min(iov_iter_count(from), TB_MAX_FRAME_SIZE);
		ret = tbstream_dev_send_data(sdev, from, size);
		if (ret) {
			/*
			 * If there are no more buffers we are done for
			 * this write.
			 */
			if (ret == -ENOBUFS)
				ret = 0;
			break;
		}

		nbytes += size;
	}

	mutex_unlock(&sdev->lock);
	if (ret)
		return ret;
	return nbytes;
}

static __poll_t
tbstream_dev_fops_poll(struct file *file, struct poll_table_struct *wait)
{
	struct tbstream_dev *sdev = file->private_data;
	__poll_t mask = 0;

	/*
	 * Without interrupts there is nothing that can wake us up so
	 * return failure instead.
	 */
	if (sdev->busy_poll)
		return EPOLLERR;

	poll_wait(file, &sdev->wait, wait);
	guard(mutex)(&sdev->lock);
	if (tbstream_dev_valid(sdev) != 0 || !tbstream_dev_rings_active(sdev))
		return EPOLLHUP | EPOLLERR;

	/*
	 * The RX completions are only advanced from here and from
	 * read(2) so do that now, otherwise we would never report
	 * anything to be available.
	 */
	tbstream_dev_advance_rx(sdev);

	if (tbstream_dev_close_received(sdev))
		mask |= EPOLLHUP;
	if (tbstream_ring_available(&sdev->tx_ring))
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (tbstream_ring_available(&sdev->rx_ring)) {
		mask |= EPOLLIN | EPOLLRDNORM;
	} else {
		tbstream_dev_complete_rx(sdev);
		if (tb_ring_poll_pending(sdev->rx_ring.ring))
			mask |= EPOLLIN | EPOLLRDNORM;
	}

	return mask;
}

static int tbstream_dev_fops_open(struct inode *inode, struct file *file)
{
	struct tbstream_dev *sdev = container_of(inode->i_cdev,
						 struct tbstream_dev, cdev);
	int ret;

	tbstream_dev_get(sdev);

	if (mutex_lock_interruptible(&sdev->lock)) {
		tbstream_dev_put(sdev);
		return -ERESTARTSYS;
	}

	if (tbstream_dev_removed(sdev)) {
		ret = -ENXIO;
		goto err_unlock;
	}

	/*
	 * If there is no stream attached yet, block until it appears
	 * unless this is opened in non-blocking mode.
	 */
	while ((ret = tbstream_dev_valid(sdev))) {
		mutex_unlock(&sdev->lock);

		if (ret != -ENXIO || (file->f_flags & O_NONBLOCK))
			goto err_put;

		ret = wait_event_interruptible(sdev->wait,
				tbstream_dev_valid(sdev) == 0 ||
				tbstream_dev_removed(sdev));
		if (ret)
			goto err_put;

		if (tbstream_dev_removed(sdev)) {
			ret = -ENXIO;
			goto err_put;
		}

		if (mutex_lock_interruptible(&sdev->lock)) {
			ret = -ERESTARTSYS;
			goto err_put;
		}

		if (tbstream_dev_removed(sdev)) {
			ret = -ENXIO;
			goto err_unlock;
		}
	}

	/* Only on first open we allocate rings and enable paths */
	if (!sdev->users) {
		ret = tbstream_dev_start(sdev);
		if (ret)
			goto err_unlock;

		WRITE_ONCE(sdev->close_received, false);
		WRITE_ONCE(sdev->closed, false);
		sdev->detached = false;
	} else if (!tbstream_dev_rings_active(sdev)) {
		ret = -ENXIO;
		goto err_unlock;
	}
	sdev->users++;

	mutex_unlock(&sdev->lock);

	file->private_data = sdev;
	/* Stream handles IOCB_NOWAIT just fine */
	file->f_mode |= FMODE_NOWAIT;
	return 0;

err_unlock:
	mutex_unlock(&sdev->lock);
err_put:
	tbstream_dev_put(sdev);

	return ret;
}

/* sdev->lock must be held */
static void tbstream_dev_close_and_stop(struct tbstream_dev *sdev)
{
	if (!tbstream_dev_rings_active(sdev))
		return;

	/* Advance now in case there is CLOSE waiting in the RX ring */
	tbstream_dev_advance_both(sdev);
	/*
	 * Send CLOSE tunneled packet to notify the other end that we are
	 * closing the stream, if it is not closed already.
	 */
	if (!tbstream_dev_close_received(sdev) && tbstream_dev_valid(sdev) == 0)
		tbstream_dev_send_close(sdev);
	tbstream_dev_stop(sdev);
}

static int tbstream_dev_fops_release(struct inode *inode, struct file *file)
{
	struct tbstream_dev *sdev = file->private_data;

	mutex_lock(&sdev->lock);
	if (--sdev->users == 0)
		tbstream_dev_close_and_stop(sdev);
	mutex_unlock(&sdev->lock);

	tbstream_dev_put(sdev);
	return 0;
}

static const struct file_operations tbstream_dev_fops = {
	.owner = THIS_MODULE,
	.llseek = noop_llseek,
	.read_iter = tbstream_dev_fops_read_iter,
	.write_iter = tbstream_dev_fops_write_iter,
	.poll = tbstream_dev_fops_poll,
	.open = tbstream_dev_fops_open,
	.release = tbstream_dev_fops_release,
};

static inline struct tbstream_dev *
tbstream_dev_from_group(struct config_group *group)
{
	return container_of(group, struct tbstream_dev, group);
}

static ssize_t tbstream_dev_busy_poll_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%u\n", sdev->busy_poll);
}

static ssize_t
tbstream_dev_busy_poll_store(struct config_item *item, const char *buf,
			     size_t count)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);
	bool busy_poll;
	int ret;

	ret = kstrtobool(buf, &busy_poll);
	if (ret)
		return ret;

	guard(mutex)(&sdev->lock);
	if (sdev->users)
		return -EBUSY;
	sdev->busy_poll = busy_poll;
	return count;
}
CONFIGFS_ATTR(tbstream_dev_, busy_poll);

static ssize_t tbstream_dev_index_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%d\n", sdev->index);
}
CONFIGFS_ATTR_RO(tbstream_dev_, index);

static ssize_t tbstream_dev_in_hopid_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%d\n", sdev->in_hopid);
}

/* svc->lock must be held */
static void service_remove_properties(struct tb_service *svc, const char *name)
{
	struct tb_property *p;

	if (!svc->local_properties)
		return;

	p = tb_property_find(svc->local_properties, name,
			     TB_PROPERTY_TYPE_DIRECTORY);
	if (p) {
		tb_property_free_dir(p->value.dir);
		tb_property_remove(p);

		dev_dbg(&svc->dev, "removed local directory %s\n", name);

		/*
		 * Is the service directory empty already? If it is then
		 * we can release it as well.
		 */
		tb_property_for_each(svc->local_properties, p) {
			if (p->type == TB_PROPERTY_TYPE_DIRECTORY)
				return;
		}

		tb_property_free_dir(svc->local_properties);
		svc->local_properties = NULL;
	}
}

static int service_update_properties(struct tb_service *svc, const char *name,
				     int in_hopid, int out_hopid)
{
	struct tb_property_dir *dir;
	struct tb_property *p;

	guard(mutex)(&svc->lock);

	if (in_hopid < 8 || out_hopid < 8) {
		service_remove_properties(svc, name);
		return 0;
	}

	if (!svc->local_properties) {
		/*
		 * Add the service directory first time we
		 * populate the entries.
		 */
		svc->local_properties = tb_property_copy_dir(tbstream_dir);
		if (!svc->local_properties)
			return -ENOMEM;
	}

	p = tb_property_find(svc->local_properties, name,
			     TB_PROPERTY_TYPE_DIRECTORY);
	if (p) {
		dir = p->value.dir;

		p = tb_property_find(dir, "inhopid", TB_PROPERTY_TYPE_VALUE);
		if (p && p->value.immediate != in_hopid)
			p->value.immediate = in_hopid;
		p = tb_property_find(dir, "outhopid", TB_PROPERTY_TYPE_VALUE);
		if (p && p->value.immediate != out_hopid)
			p->value.immediate = out_hopid;

		dev_dbg(&svc->dev,
			"updated local directory %s: in HopID %d, out HopID %d\n",
			name, in_hopid, out_hopid);
	} else {
		uuid_t uuid;
		int ret;

		uuid_gen(&uuid);
		dir = tb_property_create_dir(&uuid);
		if (!dir)
			return -ENOMEM;

		ret = tb_property_add_immediate(dir, "inhopid", in_hopid);
		if (ret) {
			tb_property_free_dir(dir);
			return ret;
		}
		ret = tb_property_add_immediate(dir, "outhopid", out_hopid);
		if (ret) {
			tb_property_free_dir(dir);
			return ret;
		}

		ret = tb_property_add_dir(svc->local_properties, name, dir);
		if (ret) {
			tb_property_free_dir(dir);
			return ret;
		}

		dev_dbg(&svc->dev,
			"added local directory %s: in HopID %d, out HopID %d\n",
			name, in_hopid, out_hopid);
	}

	return 0;
}

static int tbstream_dev_update_properties(struct tbstream_dev *sdev)
{
	struct tbstream *stream;
	int ret;

	stream = tbstream_get(sdev->stream);
	if (!stream)
		return 0;

	ret = service_update_properties(stream->svc,
					config_item_name(&sdev->group.cg_item),
					sdev->in_hopid, sdev->out_hopid);
	if (!ret)
		tbstream_service_properties_changed(stream->svc);

	tbstream_put(stream);
	return ret;
}

static int tbstream_dev_alloc_in_hopid(struct tbstream_dev *sdev, int hopid)
{
	struct tb_xdomain *xd = tbstream_dev_xdomain(sdev);
	int ret;

	if (sdev->in_hopid > 0) {
		if (sdev->in_hopid == hopid)
			return 0;
		tbstream_xdomain_release_in_hopid(xd, sdev->in_hopid);
	}
	WRITE_ONCE(sdev->in_hopid, 0);
	if (!hopid)
		return 0;

	ret = tbstream_xdomain_alloc_in_hopid(xd, hopid);
	if (ret < 0)
		return ret;
	/*
	 * If specific HopID was asked by the user and we did not get
	 * that one then release and return error instead.
	 */
	if (hopid > 0 && hopid != ret) {
		tbstream_xdomain_release_in_hopid(xd, ret);
		return -EBUSY;
	}
	WRITE_ONCE(sdev->in_hopid, ret);
	return 0;
}

static int tbstream_dev_alloc_out_hopid(struct tbstream_dev *sdev, int hopid)
{
	struct tb_xdomain *xd = tbstream_dev_xdomain(sdev);
	int ret;

	if (sdev->out_hopid > 0) {
		if (sdev->out_hopid == hopid)
			return 0;
		tbstream_xdomain_release_out_hopid(xd, sdev->out_hopid);
	}
	WRITE_ONCE(sdev->out_hopid, 0);
	if (!hopid)
		return 0;

	ret = tbstream_xdomain_alloc_out_hopid(xd, hopid);
	if (ret < 0)
		return ret;
	if (hopid > 0 && hopid != ret) {
		tbstream_xdomain_release_out_hopid(xd, ret);
		return -EBUSY;
	}
	WRITE_ONCE(sdev->out_hopid, ret);
	return 0;
}

static ssize_t
tbstream_dev_in_hopid_store(struct config_item *item, const char *buf,
			    size_t count)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);
	int ret, in_hopid;

	ret = kstrtoint(buf, 0, &in_hopid);
	if (ret)
		return ret;

	guard(mutex)(&sdev->lock);
	if (sdev->users)
		return -EBUSY;
	if (sdev->stream) {
		ret = tbstream_dev_alloc_in_hopid(sdev, in_hopid);
		if (ret)
			return ret;
		ret = tbstream_dev_update_properties(sdev);
	} else {
		WRITE_ONCE(sdev->in_hopid, in_hopid);
	}
	return ret ? ret : count;
}
CONFIGFS_ATTR(tbstream_dev_, in_hopid);

static ssize_t tbstream_dev_out_hopid_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%d\n", sdev->out_hopid);
}

static ssize_t
tbstream_dev_out_hopid_store(struct config_item *item, const char *buf,
			     size_t count)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);
	int ret, out_hopid;

	ret = kstrtoint(buf, 0, &out_hopid);
	if (ret)
		return ret;

	guard(mutex)(&sdev->lock);
	if (sdev->users)
		return -EBUSY;
	if (sdev->stream) {
		ret = tbstream_dev_alloc_out_hopid(sdev, out_hopid);
		if (ret)
			return ret;
		ret = tbstream_dev_update_properties(sdev);
	} else {
		WRITE_ONCE(sdev->out_hopid, out_hopid);
	}
	return ret ? ret : count;
}
CONFIGFS_ATTR(tbstream_dev_, out_hopid);

static ssize_t tbstream_dev_ring_size_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%u\n", sdev->ring_size);
}

static ssize_t
tbstream_dev_ring_size_store(struct config_item *item, const char *buf,
			     size_t count)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);
	unsigned int ring_size;
	int ret;

	ret = kstrtouint(buf, 0, &ring_size);
	if (ret)
		return ret;

	if (ring_size < TBSTREAM_DEV_MIN_RING_SIZE ||
	    ring_size > TBSTREAM_DEV_MAX_RING_SIZE)
		return -EINVAL;

	guard(mutex)(&sdev->lock);
	if (sdev->users)
		return -EBUSY;
	sdev->ring_size = ring_size;
	return count;
}
CONFIGFS_ATTR(tbstream_dev_, ring_size);

static ssize_t tbstream_dev_throttling_show(struct config_item *item, char *buf)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	return sysfs_emit(buf, "%u\n", sdev->throttling);
}

static ssize_t
tbstream_dev_throttling_store(struct config_item *item, const char *buf,
			      size_t count)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);
	unsigned int throttling;
	int ret;

	ret = kstrtouint(buf, 0, &throttling);
	if (ret)
		return ret;

	if (throttling > TBSTREAM_DEV_MAX_THROTTLING)
		return -EINVAL;

	guard(mutex)(&sdev->lock);
	if (sdev->users)
		return -EBUSY;
	sdev->throttling = throttling;
	return count;
}
CONFIGFS_ATTR(tbstream_dev_, throttling);

static struct configfs_attribute *tbstream_dev_attrs[] = {
	&tbstream_dev_attr_busy_poll,
	&tbstream_dev_attr_index,
	&tbstream_dev_attr_in_hopid,
	&tbstream_dev_attr_out_hopid,
	&tbstream_dev_attr_ring_size,
	&tbstream_dev_attr_throttling,
	NULL,
};

static void tbstream_dev_item_release(struct config_item *item)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(group);

	if (sdev->cdev_registered) {
		tbstream_cdev_del(sdev);
		sdev->cdev_registered = false;
	}
	tbstream_dev_put(sdev);
}

static struct configfs_item_operations tbstream_dev_item_ops = {
	.release = tbstream_dev_item_release,
};

static const struct config_item_type tbstream_dev_type = {
	.ct_owner = THIS_MODULE,
	.ct_item_ops = &tbstream_dev_item_ops,
	.ct_attrs = tbstream_dev_attrs,
};

static void service_get_hopids(struct tb_service *svc, const char *name,
			       int *in_hopid, int *out_hopid)
{
	struct tb_property_dir *dir;
	struct tb_property *p;

	guard(mutex)(&svc->lock);

	if (!svc->remote_properties)
		return;

	/* See if we have directory entry with the matching name */
	p = tb_property_find(svc->remote_properties, name,
			     TB_PROPERTY_TYPE_DIRECTORY);
	if (!p)
		return;

	dir = p->value.dir;

	/*
	 * We need to reverse the HopIDs on our end so that in becomes
	 * out and vice versa.
	 */
	p = tb_property_find(dir, "inhopid", TB_PROPERTY_TYPE_VALUE);
	if (p && p->value.immediate >= 8)
		*out_hopid = p->value.immediate;
	p = tb_property_find(dir, "outhopid", TB_PROPERTY_TYPE_VALUE);
	if (p && p->value.immediate >= 8)
		*in_hopid = p->value.immediate;
}

static void tbstream_dev_detach_stream(struct tbstream_dev *sdev);

/* sg->lock must be held */
static int
tbstream_dev_attach_stream(struct tbstream_dev *sdev, struct tbstream_group *sg)
{
	const char *name = config_item_name(&sdev->group.cg_item);
	struct tbstream *stream;
	int in_hopid, out_hopid;
	int ret = 0;

	lockdep_assert_held(&sg->lock);

	stream = tbstream_get(sg->stream);
	if (!stream)
		return 0;

	scoped_guard(mutex, &sdev->lock) {
		if (sdev->stream) {
			ret = -EBUSY;
		} else {
			in_hopid = sdev->in_hopid;
			out_hopid = sdev->out_hopid;
			WRITE_ONCE(sdev->in_hopid, 0);
			WRITE_ONCE(sdev->out_hopid, 0);

			scoped_guard(spinlock_irqsave, &sdev->stream_lock)
				sdev->stream = stream;

			/*
			 * If there is no existing configuration (or automatic
			 * configuration is being used) check if the other side
			 * has configuration for this and use it.
			 */
			if (in_hopid <= 0 && out_hopid <= 0)
				service_get_hopids(stream->svc, name,
						   &in_hopid, &out_hopid);
			if (in_hopid)
				ret = tbstream_dev_alloc_in_hopid(sdev,
								  in_hopid);
			if (!ret && out_hopid)
				ret = tbstream_dev_alloc_out_hopid(sdev,
								   out_hopid);

			if (ret) {
				struct tb_xdomain *xd =
					tb_service_parent(stream->svc);

				if (sdev->in_hopid > 0) {
					int old_in = sdev->in_hopid;

					tbstream_xdomain_release_in_hopid(xd,
									  old_in);
					WRITE_ONCE(sdev->in_hopid, 0);
				}
				scoped_guard(spinlock_irqsave,
					     &sdev->stream_lock)
					sdev->stream = NULL;
			} else {
				in_hopid = sdev->in_hopid;
				out_hopid = sdev->out_hopid;
			}
		}
	}

	if (ret) {
		tbstream_put(stream);
		return ret;
	}

	ret = service_update_properties(stream->svc, name, in_hopid, out_hopid);
	if (ret) {
		tbstream_dev_detach_stream(sdev);
		return ret;
	}
	tbstream_service_properties_changed(stream->svc);

	/* Notify any openers that the stream is now attached */
	wake_up_interruptible(&sdev->wait);
	return 0;
}

static void tbstream_dev_detach_stream(struct tbstream_dev *sdev)
{
	const char *name = config_item_name(&sdev->group.cg_item);
	struct tbstream *stream;
	struct tb_xdomain *xd;

	scoped_guard(mutex, &sdev->lock) {
		if (!sdev->stream)
			return;

		if (tbstream_dev_rings_active(sdev))
			tbstream_dev_stop(sdev);

		WRITE_ONCE(sdev->closed, true);
		sdev->detached = true;

		scoped_guard(spinlock_irqsave, &sdev->stream_lock) {
			stream = sdev->stream;
			sdev->stream = NULL;
		}

		xd = tb_service_parent(stream->svc);
		if (sdev->out_hopid > 0)
			tbstream_xdomain_release_out_hopid(xd, sdev->out_hopid);
		if (sdev->in_hopid > 0)
			tbstream_xdomain_release_in_hopid(xd, sdev->in_hopid);
	}

	service_update_properties(stream->svc, name, 0, 0);
	tbstream_service_properties_changed(stream->svc);

	tbstream_put(stream);

	/* Notify any task that the stream is not valid anymore */
	wake_up_interruptible_poll(&sdev->wait, EPOLLHUP | EPOLLERR);
}

static void
tbstream_dev_remove(struct tbstream_dev *sdev, struct tbstream_group *sg)
{
	/*
	 * Keep sg->lock until the rings are gone. Once @sdev is off the
	 * list service removal and suspend do not wait for it anymore.
	 */
	scoped_guard(mutex, &sg->lock) {
		list_del_init(&sdev->list);
		WRITE_ONCE(sdev->removed, true);
		scoped_guard(mutex, &sdev->lock)
			tbstream_dev_close_and_stop(sdev);
		tbstream_dev_detach_stream(sdev);
	}

	/* Notify any task that the underlying group was removed */
	wake_up_interruptible_poll(&sdev->wait, EPOLLHUP | EPOLLERR);
}

static inline struct tbstream_group *
to_tbstream_group(struct config_group *group)
{
	return container_of(group, struct tbstream_group, group);
}

static struct config_group *
tbstream_dev_make_group(struct config_group *group, const char *name)
{
	struct tbstream_group *sg = to_tbstream_group(group);
	struct tbstream_dev *sdev;
	int ret, index;

	/*
	 * We want the names to be suitable for passing as property
	 * directory names.
	 */
	if (strlen(name) > TB_PROPERTY_KEY_SIZE)
		return ERR_PTR(-ENAMETOOLONG);

	sdev = kzalloc_obj(*sdev);
	if (!sdev)
		return ERR_PTR(-ENOMEM);

	index = ida_alloc_max(&tbstream_indices, TBSTREAM_DEV_MAX_MINORS - 1,
			      GFP_KERNEL);
	if (index < 0) {
		kfree(sdev);
		return ERR_PTR(index);
	}

	sdev->index = index;
	sdev->ring_size = TBSTREAM_DEV_RING_SIZE;
	sdev->throttling = TBSTREAM_DEV_THROTTLING;
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	INIT_LIST_HEAD(&sdev->list);

	device_initialize(&sdev->dev);
	sdev->dev.class = &tbstream_class;
	sdev->dev.devt = MKDEV(MAJOR(tbstream_devt), index);
	sdev->dev.release = tbstream_dev_release;

	cdev_init(&sdev->cdev, &tbstream_dev_fops);
	sdev->cdev.owner = THIS_MODULE;
	/* This point forward tbstream_dev_put() must be used to release sdev */

	config_group_init_type_name(&sdev->group, name, &tbstream_dev_type);

	ret = tbstream_dev_set_name(&sdev->dev, index);
	if (ret) {
		config_group_put(&sdev->group);
		return ERR_PTR(ret);
	}

	scoped_guard(mutex, &sg->lock) {
		list_add_tail(&sdev->list, &sg->dev_list);
		ret = tbstream_dev_attach_stream(sdev, sg);
		if (ret)
			list_del_init(&sdev->list);
	}
	if (ret) {
		config_group_put(&sdev->group);
		return ERR_PTR(ret);
	}

	ret = tbstream_cdev_add(sdev);
	if (ret) {
		tbstream_dev_remove(sdev, sg);
		/* Calls tbstream_dev_put() */
		config_group_put(&sdev->group);
		return ERR_PTR(ret);
	}
	sdev->cdev_registered = true;

	return &sdev->group;
}

static void
tbstream_dev_drop_item(struct config_group *group, struct config_item *item)
{
	struct config_group *sdev_group = to_config_group(item);
	struct tbstream_dev *sdev = tbstream_dev_from_group(sdev_group);
	struct tbstream_group *sg = to_tbstream_group(group);

	tbstream_dev_remove(sdev, sg);
	config_item_put(item);
}

static struct configfs_group_operations tbstream_dev_group_ops = {
	.make_group = tbstream_dev_make_group,
	.drop_item = tbstream_dev_drop_item,
};

static void tbstream_item_release(struct config_item *item)
{
	struct config_group *group = to_config_group(item);
	struct tbstream_group *sg = to_tbstream_group(group);

	tbstream_put(sg->stream);
	mutex_destroy(&sg->lock);
	kfree(sg);
}

static struct configfs_item_operations tbstream_item_ops = {
	.release = tbstream_item_release,
};

static const struct config_item_type tbstream_dev_group_type = {
	.ct_owner = THIS_MODULE,
	.ct_group_ops = &tbstream_dev_group_ops,
	.ct_item_ops = &tbstream_item_ops,
};

static struct config_group *
tbstream_make_group(struct config_group *group, const char *name)
{
	struct tbstream_group *sg;
	struct tbstream *stream;
	int domain, index;
	u64 route;

	/* Make sure the format is correct */
	if (sscanf(name, "%u-%llx.%u", &domain, &route, &index) != 3)
		return ERR_PTR(-EINVAL);

	sg = kzalloc_obj(*sg);
	if (!sg)
		return ERR_PTR(-ENOMEM);

	mutex_init(&sg->lock);
	INIT_LIST_HEAD(&sg->dev_list);

	guard(mutex)(&tbstream_lock);
	list_for_each_entry(stream, &tbstream_list, list) {
		tbstream_get(stream);
		if (sysfs_streq(name, dev_name(&stream->svc->dev))) {
			sg->stream = stream;
			break;
		}
		tbstream_put(stream);
	}

	config_group_init_type_name(&sg->group, name, &tbstream_dev_group_type);
	return &sg->group;
}

static struct configfs_group_operations tbstream_group_ops = {
	.make_group = tbstream_make_group,
};

static const struct config_item_type tbstream_group_type = {
	.ct_owner = THIS_MODULE,
	.ct_group_ops = &tbstream_group_ops,
};

static struct config_group tbstream_group = {
	.cg_item = {
		.ci_namebuf = "stream",
		.ci_type = &tbstream_group_type,
	},
};

/* Returns reference count increased */
static struct tbstream_group *tbstream_group_find(struct tbstream *stream)
{
	const char *name = dev_name(&stream->svc->dev);
	struct config_item *item;

	KUNIT_STATIC_STUB_REDIRECT(tbstream_group_find, stream);

	guard(mutex)(&tbstream_group.cg_subsys->su_mutex);
	item = config_group_find_item(&tbstream_group, name);
	if (!item)
		return NULL;
	return to_tbstream_group(to_config_group(item));
}

static void tbstream_group_attach_stream(struct tbstream *stream)
{
	struct tbstream_group *sg;
	struct tbstream_dev *sdev;

	sg = tbstream_group_find(stream);
	if (!sg)
		return;

	scoped_guard(mutex, &sg->lock) {
		if (WARN_ON(sg->stream))
			goto put;
		sg->stream = tbstream_get(stream);
		/*
		 * If there are existing stream devices, attach the stream to
		 * them now.
		 */
		list_for_each_entry(sdev, &sg->dev_list, list) {
			int ret;

			tbstream_dev_get(sdev);
			ret = tbstream_dev_attach_stream(sdev, sg);
			if (ret)
				dev_warn(&stream->svc->dev,
					 "failed to attach stream to %s: %d\n",
					 config_item_name(&sdev->group.cg_item), ret);
			tbstream_dev_put(sdev);
		}
	}
put:
	config_group_put(&sg->group);
}

static void tbstream_group_detach_stream(struct tbstream *stream)
{
	struct tbstream_group *sg;
	struct tbstream_dev *sdev;

	sg = tbstream_group_find(stream);
	if (!sg)
		return;

	scoped_guard(mutex, &sg->lock) {
		if (sg->stream) {
			/* Detach this stream from the stream devices */
			list_for_each_entry_reverse(sdev, &sg->dev_list, list) {
				tbstream_dev_get(sdev);
				tbstream_dev_detach_stream(sdev);
				tbstream_dev_put(sdev);
			}
			tbstream_put(sg->stream);
			sg->stream = NULL;
		}
	}

	config_group_put(&sg->group);
}

static int tbstream_probe(struct tb_service *svc)
{
	struct tbstream *stream;

	stream = kzalloc_obj(*stream);
	if (!stream)
		return -ENOMEM;

	/* After this point, release stream by calling tbstream_put() */
	kref_init(&stream->kref);
	stream->svc = tb_service_get(svc);
	INIT_LIST_HEAD(&stream->list);

	scoped_guard(mutex, &tbstream_lock)
		list_add_tail(&stream->list, &tbstream_list);

	tbstream_group_attach_stream(stream);
	tb_service_set_drvdata(svc, stream);
	return 0;
}

static void tbstream_remove(struct tb_service *svc)
{
	struct tbstream *stream = tb_service_get_drvdata(svc);

	tbstream_group_detach_stream(stream);
	scoped_guard(mutex, &tbstream_lock)
		list_del(&stream->list);
	tbstream_put(stream);
}

static int __maybe_unused tbstream_suspend(struct device *dev)
{
	struct tb_service *svc = tb_to_service(dev);
	struct tbstream *stream = tb_service_get_drvdata(svc);
	struct tbstream_group *sg;
	struct tbstream_dev *sdev;

	if (!stream)
		return 0;

	sg = tbstream_group_find(stream);
	if (!sg)
		return 0;

	scoped_guard(mutex, &sg->lock) {
		list_for_each_entry_reverse(sdev, &sg->dev_list, list) {
			tbstream_dev_get(sdev);
			scoped_guard(mutex, &sdev->lock) {
				/* Stop the stream (if it was open) */
				if (sdev->users &&
				    tbstream_dev_rings_active(sdev))
					tbstream_dev_stop(sdev);
			}
			tbstream_dev_put(sdev);
		}
	}

	config_group_put(&sg->group);
	return 0;
}

static int __maybe_unused tbstream_dev_resume_one(struct tbstream_dev *sdev)
{
	int err;

	guard(mutex)(&sdev->lock);
	if (!sdev->users || tbstream_dev_rings_active(sdev))
		return 0;
	/* Opened before the stream was detached, needs to be reopened */
	if (sdev->detached)
		return 0;

	err = tbstream_dev_valid(sdev);
	if (!err)
		err = tbstream_dev_start(sdev);
	if (err) {
		WRITE_ONCE(sdev->closed, true);
		wake_up_interruptible_poll(&sdev->wait, EPOLLHUP | EPOLLERR);
	}
	return err;
}

static int __maybe_unused tbstream_resume(struct device *dev)
{
	struct tb_service *svc = tb_to_service(dev);
	struct tbstream *stream = tb_service_get_drvdata(svc);
	struct tbstream_group *sg;
	struct tbstream_dev *sdev;
	int ret = 0;

	if (!stream)
		return 0;

	sg = tbstream_group_find(stream);
	if (!sg)
		return 0;

	scoped_guard(mutex, &sg->lock) {
		list_for_each_entry(sdev, &sg->dev_list, list) {
			int err;

			tbstream_dev_get(sdev);
			err = tbstream_dev_resume_one(sdev);
			if (err && !ret)
				ret = err;
			tbstream_dev_put(sdev);
		}
	}

	config_group_put(&sg->group);
	return ret;
}

static const struct dev_pm_ops tbstream_pm_ops = {
	SET_SYSTEM_SLEEP_PM_OPS(tbstream_suspend, tbstream_resume)
};

static const struct tb_service_id tbstream_ids[] = {
	{ TB_SERVICE("stream", 1) },
	{ }
};
MODULE_DEVICE_TABLE(tbsvc, tbstream_ids);

static struct tb_service_driver tbstream_driver = {
	.driver = {
		.owner = THIS_MODULE,
		.name = "thunderbolt_stream",
		.pm = &tbstream_pm_ops,
	},
	.probe = tbstream_probe,
	.remove = tbstream_remove,
	.id_table = tbstream_ids,
};

static int __init tbstream_init(void)
{
	int ret;

	ret = alloc_chrdev_region(&tbstream_devt, 0, TBSTREAM_DEV_MAX_MINORS,
				  "tbstream");
	if (ret)
		return ret;

	ret = class_register(&tbstream_class);
	if (ret)
		goto err_unregister_chrdev;

	tbstream_dir = tb_property_create_dir(&tbstream_dir_uuid);
	if (!tbstream_dir) {
		ret = -ENOMEM;
		goto err_unregister_class;
	}

	tb_property_add_immediate(tbstream_dir, "prtcid", 1);
	tb_property_add_immediate(tbstream_dir, "prtcvers", 1);
	tb_property_add_immediate(tbstream_dir, "prtcrevs", 0);
	tb_property_add_immediate(tbstream_dir, "prtcstns", 0);

	ret = tb_register_property_dir("stream", tbstream_dir);
	if (ret)
		goto err_free_dir;

	config_group_init(&tbstream_group);
	ret = tb_configfs_register_group(&tbstream_group);
	if (ret)
		goto err_unregister_dir;

	ret = tb_register_service_driver(&tbstream_driver);
	if (ret)
		goto err_unregister_group;
	return 0;

err_unregister_group:
	tb_configfs_unregister_group(&tbstream_group);
err_unregister_dir:
	tb_unregister_property_dir("stream", tbstream_dir);
err_free_dir:
	tb_property_free_dir(tbstream_dir);
err_unregister_class:
	class_unregister(&tbstream_class);
err_unregister_chrdev:
	unregister_chrdev_region(tbstream_devt, TBSTREAM_DEV_MAX_MINORS);
	return ret;
}
module_init(tbstream_init);

static void __exit tbstream_exit(void)
{
	tb_unregister_service_driver(&tbstream_driver);
	tb_configfs_unregister_group(&tbstream_group);
	tb_unregister_property_dir("stream", tbstream_dir);
	tb_property_free_dir(tbstream_dir);
	class_unregister(&tbstream_class);
	unregister_chrdev_region(tbstream_devt, TBSTREAM_DEV_MAX_MINORS);
	ida_destroy(&tbstream_indices);
}
module_exit(tbstream_exit);

MODULE_AUTHOR("Alan Borzeszkowski <alan.borzeszkowski@linux.intel.com>");
MODULE_AUTHOR("Mika Westerberg <mika.westerberg@linux.intel.com>");
MODULE_DESCRIPTION("Stream data over Thunderbolt/USB4 cable");
MODULE_LICENSE("GPL");

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/test.h>

struct tbstream_test_state {
	struct tbstream_group *sg;
	struct tb_nhi *nhi;
	bool fail_dev_name;
	int cdev_add_ret;
	unsigned int cdev_add_calls;
	unsigned int cdev_del_calls;
	int alloc_in_ret;
	int alloc_out_ret;
	unsigned int rel_in_calls;
	unsigned int rel_out_calls;
	int last_rel_in;
	int last_rel_out;
	unsigned int props_changed_calls;
	bool fail_tx_alloc;
	unsigned int dma_map_calls;
	unsigned int dma_fail_at_call;
	unsigned int dma_unmap_calls;
	unsigned int ring_free_calls;
	unsigned int ring_stop_calls;
	unsigned int enable_paths_calls;
	unsigned int disable_paths_calls;
	unsigned int send_close_calls;
	bool close_after_stop;
	bool stop_before_disable;
	bool sg_unlocked;
	struct tb_ring tx_ring_obj;
	struct tb_ring rx_ring_obj;
};

static struct tbstream_test_state *tbstream_test_ctx;

static int tbstream_test_dev_set_name_stub(struct device *dev, int index)
{
	if (tbstream_test_ctx->fail_dev_name)
		return -ENOMEM;
	return dev_set_name(dev, "tbstream%d", index);
}

static int tbstream_test_cdev_add_stub(struct tbstream_dev *sdev)
{
	tbstream_test_ctx->cdev_add_calls++;
	return tbstream_test_ctx->cdev_add_ret;
}

static void tbstream_test_cdev_del_stub(struct tbstream_dev *sdev)
{
	tbstream_test_ctx->cdev_del_calls++;
}

static int tbstream_test_alloc_in_hopid_stub(struct tb_xdomain *xd, int hopid)
{
	return tbstream_test_ctx->alloc_in_ret;
}

static void tbstream_test_release_in_hopid_stub(struct tb_xdomain *xd,
						int hopid)
{
	tbstream_test_ctx->rel_in_calls++;
	tbstream_test_ctx->last_rel_in = hopid;
}

static int tbstream_test_alloc_out_hopid_stub(struct tb_xdomain *xd, int hopid)
{
	return tbstream_test_ctx->alloc_out_ret;
}

static void tbstream_test_release_out_hopid_stub(struct tb_xdomain *xd,
						 int hopid)
{
	tbstream_test_ctx->rel_out_calls++;
	tbstream_test_ctx->last_rel_out = hopid;
}

static struct tb_ring *tbstream_test_ring_alloc_tx_stub(struct tb_nhi *nhi,
							int hop, int size,
							unsigned int flags)
{
	struct tb_ring *r = &tbstream_test_ctx->tx_ring_obj;

	if (tbstream_test_ctx->fail_tx_alloc)
		return NULL;
	memset(r, 0, sizeof(*r));
	spin_lock_init(&r->lock);
	r->nhi = nhi;
	r->size = size;
	r->hop = 1;
	r->is_tx = true;
	return r;
}

static struct tb_ring *
tbstream_test_ring_alloc_rx_stub(struct tb_nhi *nhi, int hop, int size,
				 unsigned int flags, int e2e_tx_hop,
				 u16 sof_mask, u16 eof_mask,
				 void (*start_poll)(void *), void *poll_data)
{
	struct tb_ring *r = &tbstream_test_ctx->rx_ring_obj;

	memset(r, 0, sizeof(*r));
	spin_lock_init(&r->lock);
	r->nhi = nhi;
	r->size = size;
	r->hop = 2;
	r->is_tx = false;
	return r;
}

static void tbstream_test_ring_start_stub(struct tb_ring *ring)
{
}

static void tbstream_test_check_sg_locked(void)
{
	struct tbstream_group *sg = tbstream_test_ctx->sg;

	if (sg && !mutex_is_locked(&sg->lock))
		tbstream_test_ctx->sg_unlocked = true;
}

static int tbstream_test_send_close_stub(struct tbstream_dev *sdev)
{
	tbstream_test_check_sg_locked();
	if (!tbstream_dev_rings_active(sdev) || tbstream_test_ctx->ring_stop_calls)
		tbstream_test_ctx->close_after_stop = true;
	tbstream_test_ctx->send_close_calls++;
	return 0;
}

static void tbstream_test_ring_stop_stub(struct tb_ring *ring)
{
	tbstream_test_check_sg_locked();
	/* The paths enabled last must be disabled already. */
	if (tbstream_test_ctx->disable_paths_calls !=
	    tbstream_test_ctx->enable_paths_calls)
		tbstream_test_ctx->stop_before_disable = true;
	tbstream_test_ctx->ring_stop_calls++;
}

static void tbstream_test_ring_free_stub(struct tb_ring *ring)
{
	tbstream_test_ctx->ring_free_calls++;
}

static bool tbstream_test_ring_flush_stub(struct tb_ring *ring,
					  unsigned int timeout_msec)
{
	return true;
}

static int tbstream_test_ring_throttling_stub(struct tb_ring *ring,
					      unsigned int interval_nsec)
{
	return 0;
}

static int tbstream_test_ring_rx_stub(struct tb_ring *ring,
				      struct ring_frame *frame)
{
	return 0;
}

static int tbstream_test_enable_paths_stub(struct tb_xdomain *xd,
					   int transmit_path, int transmit_ring,
					   int receive_path, int receive_ring)
{
	tbstream_test_ctx->enable_paths_calls++;
	return 0;
}

static int tbstream_test_disable_paths_stub(struct tb_xdomain *xd,
					    int transmit_path,
					    int transmit_ring,
					    int receive_path, int receive_ring)
{
	tbstream_test_ctx->disable_paths_calls++;
	return 0;
}

static dma_addr_t tbstream_test_dma_map_stub(struct device *dev,
					     struct page *page, size_t size,
					     enum dma_data_direction dir)
{
	tbstream_test_ctx->dma_map_calls++;
	if (tbstream_test_ctx->dma_fail_at_call &&
	    tbstream_test_ctx->dma_map_calls ==
		tbstream_test_ctx->dma_fail_at_call)
		return DMA_MAPPING_ERROR;
	return (dma_addr_t)0x1000 * tbstream_test_ctx->dma_map_calls;
}

static int tbstream_test_dma_mapping_error_stub(struct device *dev,
						dma_addr_t addr)
{
	return addr == DMA_MAPPING_ERROR;
}

static void tbstream_test_dma_unmap_stub(struct device *dev, dma_addr_t addr,
					 size_t size,
					 enum dma_data_direction dir)
{
	tbstream_test_ctx->dma_unmap_calls++;
}

static void tbstream_test_props_changed_stub(struct tb_service *svc)
{
	tbstream_test_ctx->props_changed_calls++;
}

static struct tbstream_group *
tbstream_test_group_find_stub(struct tbstream *stream)
{
	if (!tbstream_test_ctx->sg)
		return NULL;
	config_group_get(&tbstream_test_ctx->sg->group);
	return tbstream_test_ctx->sg;
}

static void tbstream_test_install_stubs(struct kunit *test,
					struct tbstream_test_state *st)
{
	tbstream_test_ctx = st;
	kunit_activate_static_stub(test, tbstream_dev_set_name,
				   tbstream_test_dev_set_name_stub);
	kunit_activate_static_stub(test, tbstream_cdev_add,
				   tbstream_test_cdev_add_stub);
	kunit_activate_static_stub(test, tbstream_cdev_del,
				   tbstream_test_cdev_del_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_alloc_in_hopid,
				   tbstream_test_alloc_in_hopid_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_release_in_hopid,
				   tbstream_test_release_in_hopid_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_alloc_out_hopid,
				   tbstream_test_alloc_out_hopid_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_release_out_hopid,
				   tbstream_test_release_out_hopid_stub);
	kunit_activate_static_stub(test, tbstream_ring_alloc_tx,
				   tbstream_test_ring_alloc_tx_stub);
	kunit_activate_static_stub(test, tbstream_ring_alloc_rx,
				   tbstream_test_ring_alloc_rx_stub);
	kunit_activate_static_stub(test, tbstream_ring_start_hw,
				   tbstream_test_ring_start_stub);
	kunit_activate_static_stub(test, tbstream_dev_send_close,
				   tbstream_test_send_close_stub);
	kunit_activate_static_stub(test, tbstream_ring_stop_hw,
				   tbstream_test_ring_stop_stub);
	kunit_activate_static_stub(test, tbstream_ring_free_hw,
				   tbstream_test_ring_free_stub);
	kunit_activate_static_stub(test, tbstream_ring_flush_hw,
				   tbstream_test_ring_flush_stub);
	kunit_activate_static_stub(test, tbstream_ring_throttling_hw,
				   tbstream_test_ring_throttling_stub);
	kunit_activate_static_stub(test, tbstream_ring_rx_hw,
				   tbstream_test_ring_rx_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_enable_paths,
				   tbstream_test_enable_paths_stub);
	kunit_activate_static_stub(test, tbstream_xdomain_disable_paths,
				   tbstream_test_disable_paths_stub);
	kunit_activate_static_stub(test, tbstream_dma_map_page,
				   tbstream_test_dma_map_stub);
	kunit_activate_static_stub(test, tbstream_dma_mapping_error,
				   tbstream_test_dma_mapping_error_stub);
	kunit_activate_static_stub(test, tbstream_dma_unmap_page,
				   tbstream_test_dma_unmap_stub);
	kunit_activate_static_stub(test, tbstream_service_properties_changed,
				   tbstream_test_props_changed_stub);
	kunit_activate_static_stub(test, tbstream_group_find,
				   tbstream_test_group_find_stub);
}

struct tbstream_test_env {
	struct tb tb;
	struct tb_nhi nhi;
	struct device dma_dev;
	struct tb_xdomain xd;
	struct tb_service svc;
	struct tbstream stream;
	struct tbstream_group sg;
};

static struct tbstream_test_env *tbstream_test_create_env(struct kunit *test)
{
	struct tbstream_test_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	env->nhi.dev = &env->dma_dev;
	env->tb.nhi = &env->nhi;

	env->xd.tb = &env->tb;
	env->xd.dev.type = &tb_xdomain_type;

	env->svc.dev.type = &tb_service_type;
	env->svc.dev.parent = &env->xd.dev;
	mutex_init(&env->svc.lock);

	kref_init(&env->stream.kref);
	env->stream.svc = &env->svc;
	INIT_LIST_HEAD(&env->stream.list);
	tb_service_set_drvdata(&env->svc, &env->stream);

	mutex_init(&env->sg.lock);
	INIT_LIST_HEAD(&env->sg.dev_list);
	env->sg.stream = &env->stream;
	config_group_init_type_name(&env->sg.group, "0-1.0",
				    &tbstream_dev_group_type);
	return env;
}

static void tbstream_test_cdev_register_and_oom(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct config_group *grp;
	struct tbstream_dev *sdev;
	char expected_name[32];

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	/* dev_set_name OOM must return -ENOMEM and never touch cdev add/del. */
	st.fail_dev_name = true;
	grp = tbstream_dev_make_group(&env->sg.group, "video");
	KUNIT_EXPECT_TRUE(test, IS_ERR(grp));
	KUNIT_EXPECT_EQ(test, PTR_ERR(grp), -ENOMEM);
	KUNIT_EXPECT_EQ(test, st.cdev_add_calls, 0U);
	KUNIT_EXPECT_EQ(test, st.cdev_del_calls, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&env->sg.dev_list));
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	/* cdev_device_add failure must unwind list/stream and skip cdev_del. */
	st.fail_dev_name = false;
	st.cdev_add_ret = -EEXIST;
	grp = tbstream_dev_make_group(&env->sg.group, "video");
	KUNIT_EXPECT_TRUE(test, IS_ERR(grp));
	KUNIT_EXPECT_EQ(test, PTR_ERR(grp), -EEXIST);
	KUNIT_EXPECT_EQ(test, st.cdev_add_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.cdev_del_calls, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&env->sg.dev_list));
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	/* Successful make_group registers cdev with tbstreamN name and release deletes once. */
	st.cdev_add_ret = 0;
	grp = tbstream_dev_make_group(&env->sg.group, "video");
	KUNIT_ASSERT_FALSE(test, IS_ERR(grp));
	sdev = tbstream_dev_from_group(grp);
	snprintf(expected_name, sizeof(expected_name), "tbstream%d",
		 sdev->index);
	KUNIT_EXPECT_STREQ(test, dev_name(&sdev->dev), expected_name);
	KUNIT_EXPECT_PTR_EQ(test, sdev->dev.class, &tbstream_class);
	KUNIT_EXPECT_EQ(test, st.cdev_add_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.cdev_del_calls, 0U);
	KUNIT_EXPECT_FALSE(test, list_empty(&env->sg.dev_list));
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 2U);

	tbstream_dev_drop_item(&env->sg.group, &grp->cg_item);
	KUNIT_EXPECT_EQ(test, st.cdev_del_calls, 1U);
	KUNIT_EXPECT_TRUE(test, list_empty(&env->sg.dev_list));
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_start_partial_tx_unwind(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	sdev->stream = &env->stream;
	sdev->in_hopid = 8;
	sdev->out_hopid = 9;
	sdev->ring_size = 4;

	/* Fail DMA mapping on the 3rd TX frame (index 2). */
	st.dma_fail_at_call = 3;
	KUNIT_EXPECT_EQ(test, tbstream_dev_start(sdev), -ENOMEM);

	/* Frames 0 and 1 must be unmapped, and all pointers cleared. */
	KUNIT_EXPECT_EQ(test, st.dma_map_calls, 3U);
	KUNIT_EXPECT_EQ(test, st.dma_unmap_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.ring_free_calls, 1U);
	KUNIT_EXPECT_NULL(test, sdev->tx_ring.frames);
	KUNIT_EXPECT_NULL(test, sdev->tx_ring.ring);
	KUNIT_EXPECT_NULL(test, sdev->rx_ring.frames);
	KUNIT_EXPECT_NULL(test, sdev->rx_ring.ring);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));

	/* Repeated ring free / stop after failed start must be safe no-ops. */
	tbstream_ring_free(&sdev->tx_ring);
	tbstream_dev_stop(sdev);
	KUNIT_EXPECT_EQ(test, st.dma_unmap_calls, 2U);

	/* Fail the first RX frame, now with the paths and rings enabled. */
	st.dma_fail_at_call = st.dma_map_calls + sdev->ring_size + 1;
	KUNIT_EXPECT_EQ(test, tbstream_dev_start(sdev), -ENOMEM);
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.disable_paths_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);
	KUNIT_EXPECT_FALSE(test, st.stop_before_disable);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_suspend_resume_recovery(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;
	struct inode inode = {};
	struct file file = {};
	struct kiocb kiocb = {};
	struct iov_iter iter;
	struct kvec kv;
	char buf[16] = {};

	env = tbstream_test_create_env(test);
	st.sg = &env->sg;
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	INIT_LIST_HEAD(&sdev->list);
	device_initialize(&sdev->dev);
	sdev->stream = &env->stream;
	sdev->in_hopid = 8;
	sdev->out_hopid = 9;
	sdev->ring_size = 4;
	sdev->users = 1;
	list_add_tail(&sdev->list, &env->sg.dev_list);

	KUNIT_ASSERT_EQ(test, tbstream_dev_start(sdev), 0);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_rings_active(sdev));

	/* Suspend stops active rings cleanly under sg->lock and sdev->lock. */
	KUNIT_EXPECT_EQ(test, tbstream_suspend(&env->svc.dev), 0);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_NULL(test, sdev->tx_ring.ring);
	KUNIT_EXPECT_NULL(test, sdev->rx_ring.ring);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);

	/* Resume failure leaves rings torn down and marks stream closed. */
	st.fail_tx_alloc = true;
	KUNIT_EXPECT_EQ(test, tbstream_resume(&env->svc.dev), -ENOMEM);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_TRUE(test, tbstream_dev_closed(sdev));
	KUNIT_EXPECT_TRUE(test, tbstream_dev_has_event(sdev, &sdev->rx_ring));

	/* Post-failure fops must return errors instead of NULL-derefing rings. */
	inode.i_cdev = &sdev->cdev;
	file.private_data = sdev;
	kiocb.ki_filp = &file;
	kv.iov_base = buf;
	kv.iov_len = sizeof(buf);
	iov_iter_kvec(&iter, ITER_DEST, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_read_iter(&kiocb, &iter),
			(ssize_t)-ENXIO);

	iov_iter_kvec(&iter, ITER_SOURCE, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_write_iter(&kiocb, &iter),
			(ssize_t)-ENXIO);

	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_poll(&file, NULL),
			EPOLLHUP | EPOLLERR);

	/* Second open while broken user still holds fd fails with -ENXIO. */
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_open(&inode, &file), -ENXIO);
	KUNIT_EXPECT_EQ(test, sdev->users, 1);

	/* Release drops users to 0 without dereferencing NULL rings. */
	tbstream_dev_get(sdev);
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(NULL, &file), 0);
	KUNIT_EXPECT_EQ(test, sdev->users, 0);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_hopid_stale_and_attach_errors(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	config_group_init_type_name(&sdev->group, "audio", &tbstream_dev_type);
	sdev->stream = &env->stream;

	/* Allocate in_hopid=10, then fail reallocation to 12 -> no stale 10. */
	st.alloc_in_ret = 10;
	KUNIT_EXPECT_EQ(test, tbstream_dev_alloc_in_hopid(sdev, 10), 0);
	KUNIT_EXPECT_EQ(test, sdev->in_hopid, 10);

	st.alloc_in_ret = -ENOSPC;
	KUNIT_EXPECT_EQ(test, tbstream_dev_alloc_in_hopid(sdev, 12), -ENOSPC);
	KUNIT_EXPECT_EQ(test, st.rel_in_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.last_rel_in, 10);
	KUNIT_EXPECT_EQ(test, sdev->in_hopid, 0);

	/* Mismatched HopID returns -EBUSY, releases returned HopID, leaves 0. */
	st.alloc_out_ret = 15;
	KUNIT_EXPECT_EQ(test, tbstream_dev_alloc_out_hopid(sdev, 14), -EBUSY);
	KUNIT_EXPECT_EQ(test, st.rel_out_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.last_rel_out, 15);
	KUNIT_EXPECT_EQ(test, sdev->out_hopid, 0);

	/* Attach with pre-configured HopIDs failing on out_hopid unwinds in_hopid. */
	sdev->stream = NULL;
	sdev->in_hopid = 8;
	sdev->out_hopid = 9;
	st.alloc_in_ret = 8;
	st.alloc_out_ret = -ENOSPC;
	st.rel_in_calls = 0;

	scoped_guard(mutex, &env->sg.lock)
		KUNIT_EXPECT_EQ(test, tbstream_dev_attach_stream(sdev, &env->sg),
				-ENOSPC);
	KUNIT_EXPECT_NULL(test, sdev->stream);
	KUNIT_EXPECT_EQ(test, sdev->in_hopid, 0);
	KUNIT_EXPECT_EQ(test, sdev->out_hopid, 0);
	KUNIT_EXPECT_EQ(test, st.rel_in_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.last_rel_in, 8);
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_duplicate_attach_and_valid_detach(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	config_group_init_type_name(&sdev->group, "data", &tbstream_dev_type);

	/* First attach succeeds and increments stream kref from 1 to 2. */
	scoped_guard(mutex, &env->sg.lock) {
		KUNIT_EXPECT_EQ(test, tbstream_dev_attach_stream(sdev, &env->sg),
				0);
		KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 2U);

		/* Duplicate attach returns -EBUSY without leaking stream kref. */
		KUNIT_EXPECT_EQ(test, tbstream_dev_attach_stream(sdev, &env->sg),
				-EBUSY);
		KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 2U);
	}

	/* Detach clears sdev->stream under stream_lock and drops kref to 1. */
	tbstream_dev_detach_stream(sdev);
	KUNIT_EXPECT_NULL(test, sdev->stream);
	KUNIT_EXPECT_EQ(test, tbstream_dev_valid(sdev), -ENXIO);
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_detach_stops_active_rings_and_replug(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;
	struct inode inode = {};
	struct file file = {};
	struct kiocb kiocb = {};
	struct iov_iter iter;
	struct kvec kv;
	char buf[16] = {};

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	INIT_LIST_HEAD(&sdev->list);
	device_initialize(&sdev->dev);
	config_group_init_type_name(&sdev->group, "video", &tbstream_dev_type);
	sdev->ring_size = 4;
	sdev->in_hopid = 8;
	sdev->out_hopid = 9;
	st.alloc_in_ret = 8;
	st.alloc_out_ret = 9;

	scoped_guard(mutex, &env->sg.lock)
		KUNIT_ASSERT_EQ(test, tbstream_dev_attach_stream(sdev, &env->sg),
				0);
	KUNIT_EXPECT_NOT_NULL(test, env->svc.local_properties);

	inode.i_cdev = &sdev->cdev;
	KUNIT_ASSERT_EQ(test, tbstream_dev_fops_open(&inode, &file), 0);
	KUNIT_EXPECT_EQ(test, sdev->users, 1);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 1U);

	/* Detach stops active rings, disables paths, and clears local properties. */
	tbstream_dev_detach_stream(sdev);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_TRUE(test, tbstream_dev_closed(sdev));
	KUNIT_EXPECT_NULL(test, sdev->stream);
	KUNIT_EXPECT_NULL(test, sdev->tx_ring.ring);
	KUNIT_EXPECT_NULL(test, sdev->rx_ring.ring);
	KUNIT_EXPECT_NULL(test, env->svc.local_properties);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.ring_free_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.disable_paths_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.rel_in_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.rel_out_calls, 1U);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_has_event(sdev, &sdev->rx_ring));

	/* Post-detach operations fail cleanly instead of touching freed rings. */
	kiocb.ki_filp = &file;
	kv.iov_base = buf;
	kv.iov_len = sizeof(buf);
	iov_iter_kvec(&iter, ITER_DEST, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_read_iter(&kiocb, &iter),
			(ssize_t)-ENXIO);
	iov_iter_kvec(&iter, ITER_SOURCE, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_write_iter(&kiocb, &iter),
			(ssize_t)-ENXIO);
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_poll(&file, NULL),
			EPOLLHUP | EPOLLERR);

	/* Replug while old fd is open attaches stream without stale active rings. */
	scoped_guard(mutex, &env->sg.lock)
		KUNIT_ASSERT_EQ(test, tbstream_dev_attach_stream(sdev, &env->sg),
				0);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_open(&inode, &file), -ENXIO);

	/* Resume must not restart the rings for the stale fd. */
	KUNIT_EXPECT_EQ(test, tbstream_dev_resume_one(sdev), 0);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 1U);

	/* Closing old fd does not double-stop rings. */
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(&inode, &file), 0);
	KUNIT_EXPECT_EQ(test, sdev->users, 0);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);

	/* Fresh open after close starts rings on the reattached stream. */
	KUNIT_ASSERT_EQ(test, tbstream_dev_fops_open(&inode, &file), 0);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 2U);

	/* An fd that only got CLOSE from the peer is still resumed. */
	scoped_guard(mutex, &sdev->lock) {
		WRITE_ONCE(sdev->closed, true);
		tbstream_dev_stop(sdev);
	}
	KUNIT_EXPECT_EQ(test, tbstream_dev_resume_one(sdev), 0);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 3U);

	tbstream_dev_detach_stream(sdev);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 6U);
	KUNIT_EXPECT_EQ(test, st.disable_paths_calls, 3U);
	KUNIT_EXPECT_FALSE(test, st.stop_before_disable);
	/* Plain detach does not try to send anything. */
	KUNIT_EXPECT_EQ(test, st.send_close_calls, 0U);
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(&inode, &file), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

/* Creates a stream device with HopIDs set and opens it */
static struct tbstream_dev *
tbstream_test_create_open_dev(struct kunit *test, struct tbstream_test_env *env,
			      struct tbstream_test_state *st,
			      struct inode *inode, struct file *file)
{
	struct config_group *grp;
	struct tbstream_dev *sdev;

	grp = tbstream_dev_make_group(&env->sg.group, "video");
	KUNIT_ASSERT_FALSE(test, IS_ERR(grp));
	sdev = tbstream_dev_from_group(grp);
	sdev->ring_size = 4;

	st->alloc_in_ret = 8;
	st->alloc_out_ret = 9;
	scoped_guard(mutex, &sdev->lock) {
		KUNIT_ASSERT_EQ(test, tbstream_dev_alloc_in_hopid(sdev, 8), 0);
		KUNIT_ASSERT_EQ(test, tbstream_dev_alloc_out_hopid(sdev, 9), 0);
		KUNIT_ASSERT_EQ(test, tbstream_dev_update_properties(sdev), 0);
	}
	KUNIT_EXPECT_NOT_NULL(test, env->svc.local_properties);

	inode->i_cdev = &sdev->cdev;
	KUNIT_ASSERT_EQ(test, tbstream_dev_fops_open(inode, file), 0);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_rings_active(sdev));
	return sdev;
}

static void
tbstream_test_drop_item_stops_rings_and_cleans_properties(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;
	struct inode inode = {};
	struct file file = {};
	struct kiocb kiocb = {};
	struct iov_iter iter;
	struct kvec kv;
	char buf[16] = {};

	env = tbstream_test_create_env(test);
	st.sg = &env->sg;
	tbstream_test_install_stubs(test, &st);

	sdev = tbstream_test_create_open_dev(test, env, &st, &inode, &file);
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 1U);

	/*
	 * Dropping the ConfigFS group while an fd is open must send CLOSE,
	 * stop rings, disable paths, detach the stream, and clean up
	 * local_properties, all without letting service removal in between.
	 */
	tbstream_dev_drop_item(&env->sg.group, &sdev->group.cg_item);
	KUNIT_EXPECT_EQ(test, st.send_close_calls, 1U);
	KUNIT_EXPECT_FALSE(test, st.close_after_stop);
	KUNIT_EXPECT_FALSE(test, st.sg_unlocked);
	KUNIT_EXPECT_TRUE(test, tbstream_dev_removed(sdev));
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_NULL(test, sdev->stream);
	KUNIT_EXPECT_NULL(test, sdev->tx_ring.ring);
	KUNIT_EXPECT_NULL(test, sdev->rx_ring.ring);
	KUNIT_EXPECT_NULL(test, env->svc.local_properties);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.ring_free_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.disable_paths_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.cdev_del_calls, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	/* The open fd reads EOF and cannot be written. */
	kiocb.ki_filp = &file;
	kv.iov_base = buf;
	kv.iov_len = sizeof(buf);
	iov_iter_kvec(&iter, ITER_DEST, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_read_iter(&kiocb, &iter),
			(ssize_t)0);
	iov_iter_kvec(&iter, ITER_SOURCE, &kv, 1, sizeof(buf));
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_write_iter(&kiocb, &iter),
			(ssize_t)-ENXIO);

	/* Opening after drop fails without starting rings. */
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_open(&inode, &file), -ENXIO);
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 1U);

	/* Releasing the last open fd frees sdev without double-stopping. */
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(&inode, &file), 0);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);
	KUNIT_EXPECT_EQ(test, st.send_close_calls, 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_drop_item_skips_close(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;
	struct inode inode = {};
	struct file file = {};

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	/* Peer closed first. */
	sdev = tbstream_test_create_open_dev(test, env, &st, &inode, &file);
	WRITE_ONCE(sdev->close_received, true);
	tbstream_dev_drop_item(&env->sg.group, &sdev->group.cg_item);
	KUNIT_EXPECT_EQ(test, st.send_close_calls, 0U);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 2U);
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(&inode, &file), 0);

	/* The link is already gone. */
	sdev = tbstream_test_create_open_dev(test, env, &st, &inode, &file);
	env->xd.is_unplugged = true;
	tbstream_dev_drop_item(&env->sg.group, &sdev->group.cg_item);
	KUNIT_EXPECT_EQ(test, st.send_close_calls, 0U);
	KUNIT_EXPECT_EQ(test, st.ring_stop_calls, 4U);
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_release(&inode, &file), 0);
	KUNIT_EXPECT_EQ(test, kref_read(&env->stream.kref), 1U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static void tbstream_test_open_after_removed_fails(struct kunit *test)
{
	struct tbstream_test_state st = {};
	struct tbstream_test_env *env;
	struct tbstream_dev *sdev;
	struct inode inode = {};
	struct file file = {};

	env = tbstream_test_create_env(test);
	tbstream_test_install_stubs(test, &st);

	sdev = kunit_kzalloc(test, sizeof(*sdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sdev);
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->stream_lock);
	init_waitqueue_head(&sdev->wait);
	device_initialize(&sdev->dev);
	sdev->stream = &env->stream;
	sdev->in_hopid = 8;
	sdev->out_hopid = 9;
	sdev->ring_size = 4;
	WRITE_ONCE(sdev->removed, true);

	inode.i_cdev = &sdev->cdev;
	KUNIT_EXPECT_EQ(test, tbstream_dev_fops_open(&inode, &file), -ENXIO);
	KUNIT_EXPECT_EQ(test, sdev->users, 0);
	KUNIT_EXPECT_FALSE(test, tbstream_dev_rings_active(sdev));
	KUNIT_EXPECT_EQ(test, st.enable_paths_calls, 0U);

	tbstream_test_ctx = NULL;
	mutex_destroy(&sdev->lock);
	mutex_destroy(&env->sg.lock);
	mutex_destroy(&env->svc.lock);
}

static struct kunit_case tbstream_test_cases[] = {
	KUNIT_CASE(tbstream_test_cdev_register_and_oom),
	KUNIT_CASE(tbstream_test_start_partial_tx_unwind),
	KUNIT_CASE(tbstream_test_suspend_resume_recovery),
	KUNIT_CASE(tbstream_test_hopid_stale_and_attach_errors),
	KUNIT_CASE(tbstream_test_duplicate_attach_and_valid_detach),
	KUNIT_CASE(tbstream_test_detach_stops_active_rings_and_replug),
	KUNIT_CASE(tbstream_test_drop_item_stops_rings_and_cleans_properties),
	KUNIT_CASE(tbstream_test_drop_item_skips_close),
	KUNIT_CASE(tbstream_test_open_after_removed_fails),
	{}
};

static struct kunit_suite tbstream_test_suite = {
	.name = "thunderbolt_stream",
	.test_cases = tbstream_test_cases,
};

kunit_test_suite(tbstream_test_suite);
#endif /* IS_ENABLED(CONFIG_USB4_KUNIT_TEST) */
