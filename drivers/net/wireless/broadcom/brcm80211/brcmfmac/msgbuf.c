// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */

/*******************************************************************************
 * Communicates with the dongle by using dcmd codes.
 * For certain dcmd codes, the dongle interprets string data from the host.
 ******************************************************************************/

#include <linux/lockdep.h>
#include <linux/types.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/etherdevice.h>
#include <linux/ratelimit.h>

#include <brcm_hw_ids.h>
#include <brcmu_utils.h>
#include <brcmu_wifi.h>

#include "core.h"
#include "debug.h"
#include "proto.h"
#include "msgbuf.h"
#include "commonring.h"
#include "flowring.h"
#include "bus.h"
#include "tracepoint.h"


#define MSGBUF_IOCTL_RESP_TIMEOUT		msecs_to_jiffies(2000)

#define MSGBUF_TYPE_GEN_STATUS			0x1
#define MSGBUF_TYPE_RING_STATUS			0x2
#define MSGBUF_TYPE_FLOW_RING_CREATE		0x3
#define MSGBUF_TYPE_FLOW_RING_CREATE_CMPLT	0x4
#define MSGBUF_TYPE_FLOW_RING_DELETE		0x5
#define MSGBUF_TYPE_FLOW_RING_DELETE_CMPLT	0x6
#define MSGBUF_TYPE_FLOW_RING_FLUSH		0x7
#define MSGBUF_TYPE_FLOW_RING_FLUSH_CMPLT	0x8
#define MSGBUF_TYPE_IOCTLPTR_REQ		0x9
#define MSGBUF_TYPE_IOCTLPTR_REQ_ACK		0xA
#define MSGBUF_TYPE_IOCTLRESP_BUF_POST		0xB
#define MSGBUF_TYPE_IOCTL_CMPLT			0xC
#define MSGBUF_TYPE_EVENT_BUF_POST		0xD
#define MSGBUF_TYPE_WL_EVENT			0xE
#define MSGBUF_TYPE_TX_POST			0xF
#define MSGBUF_TYPE_TX_STATUS			0x10
#define MSGBUF_TYPE_RXBUF_POST			0x11
#define MSGBUF_TYPE_RX_CMPLT			0x12
#define MSGBUF_TYPE_LPBK_DMAXFER		0x13
#define MSGBUF_TYPE_LPBK_DMAXFER_CMPLT		0x14
#define MSGBUF_TYPE_FLOW_RING_RESUME		0x15
#define MSGBUF_TYPE_FLOW_RING_RESUME_CMPLT	0x16
#define MSGBUF_TYPE_FLOW_RING_SUSPEND		0x17
#define MSGBUF_TYPE_FLOW_RING_SUSPEND_CMPLT	0x18
#define MSGBUF_TYPE_INFO_BUF_POST		0x19
#define MSGBUF_TYPE_INFO_BUF_CMPLT		0x1A
#define MSGBUF_TYPE_H2D_RING_CREATE		0x1B
#define MSGBUF_TYPE_D2H_RING_CREATE		0x1C
#define MSGBUF_TYPE_H2D_RING_CREATE_CMPLT	0x1D
#define MSGBUF_TYPE_D2H_RING_CREATE_CMPLT	0x1E
#define MSGBUF_TYPE_H2D_RING_CONFIG		0x1F
#define MSGBUF_TYPE_D2H_RING_CONFIG		0x20
#define MSGBUF_TYPE_H2D_RING_CONFIG_CMPLT	0x21
#define MSGBUF_TYPE_D2H_RING_CONFIG_CMPLT	0x22
#define MSGBUF_TYPE_H2D_MAILBOX_DATA		0x23
#define MSGBUF_TYPE_D2H_MAILBOX_DATA		0x24
#define MSGBUF_TYPE_TIMSTAMP_BUFPOST		0x25
#define MSGBUF_TYPE_HOSTTIMSTAMP		0x26
#define MSGBUF_TYPE_HOSTTIMSTAMP_CMPLT		0x27
#define MSGBUF_TYPE_FIRMWARE_TIMESTAMP		0x28
#define MSGBUF_TYPE_SNAPSHOT_UPLOAD		0x29
#define MSGBUF_TYPE_SNAPSHOT_CMPLT		0x2A
#define MSGBUF_TYPE_H2D_RING_DELETE		0x2B
#define MSGBUF_TYPE_D2H_RING_DELETE		0x2C
#define MSGBUF_TYPE_H2D_RING_DELETE_CMPLT	0x2D
#define MSGBUF_TYPE_D2H_RING_DELETE_CMPLT	0x2E

#define NR_TX_PKTIDS				2048
#define NR_RX_PKTIDS				2048

#define BRCMF_IOCTL_REQ_PKTID			0xFFFE

#define BRCMF_MSGBUF_MAX_PKT_SIZE		2048
#define BRCMF_MSGBUF_MAX_CTL_PKT_SIZE           8192
#define BRCMF_MSGBUF_RXBUFPOST_THRESHOLD	32
#define BRCMF_MSGBUF_MAX_IOCTLRESPBUF_POST	8
#define BRCMF_MSGBUF_MAX_EVENTBUF_POST		8

#define BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3	0x01
#define BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_11	0x02
#define BRCMF_MSGBUF_PKT_FLAGS_FRAME_MASK	0x07
#define BRCMF_MSGBUF_PKT_FLAGS_PRIO_SHIFT	5

#define BRCMF_MSGBUF_TX_FLUSH_CNT1		32
#define BRCMF_MSGBUF_TX_FLUSH_CNT2		96

#define BRCMF_MSGBUF_DELAY_TXWORKER_THRS	96
#define BRCMF_MSGBUF_TRICKLE_TXWORKER_THRS	32
#define BRCMF_MSGBUF_UPDATE_RX_PTR_THRS		48

#define BRCMF_MAX_TXSTATUS_WAIT_RETRIES		10

struct msgbuf_common_hdr {
	u8				msgtype;
	u8				ifidx;
	u8				flags;
	u8				rsvd0;
	__le32				request_id;
};

struct msgbuf_ioctl_req_hdr {
	struct msgbuf_common_hdr	msg;
	__le32				cmd;
	__le16				trans_id;
	__le16				input_buf_len;
	__le16				output_buf_len;
	__le16				rsvd0[3];
	struct msgbuf_buf_addr		req_buf_addr;
	__le32				rsvd1[2];
};

struct msgbuf_tx_msghdr {
	struct msgbuf_common_hdr	msg;
	u8				txhdr[ETH_HLEN];
	u8				flags;
	u8				seg_cnt;
	struct msgbuf_buf_addr		metadata_buf_addr;
	struct msgbuf_buf_addr		data_buf_addr;
	__le16				metadata_buf_len;
	__le16				data_len;
	__le32				rsvd0;
};

struct msgbuf_rx_bufpost {
	struct msgbuf_common_hdr	msg;
	__le16				metadata_buf_len;
	__le16				data_buf_len;
	__le32				rsvd0;
	struct msgbuf_buf_addr		metadata_buf_addr;
	struct msgbuf_buf_addr		data_buf_addr;
};

struct msgbuf_rx_ioctl_resp_or_event {
	struct msgbuf_common_hdr	msg;
	__le16				host_buf_len;
	__le16				rsvd0[3];
	struct msgbuf_buf_addr		host_buf_addr;
	__le32				rsvd1[4];
};

struct msgbuf_completion_hdr {
	__le16				status;
	__le16				flow_ring_id;
};

/* Data struct for the MSGBUF_TYPE_GEN_STATUS */
struct msgbuf_gen_status {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				write_idx;
	__le32				rsvd0[3];
};

/* Data struct for the MSGBUF_TYPE_RING_STATUS */
struct msgbuf_ring_status {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				write_idx;
	__le16				rsvd0[5];
};

struct msgbuf_rx_event {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				event_data_len;
	__le16				seqnum;
	__le16				rsvd0[4];
};

struct msgbuf_ioctl_resp_hdr {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				resp_len;
	__le16				trans_id;
	__le32				cmd;
	__le32				rsvd0;
};

struct msgbuf_tx_status {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				metadata_len;
	__le16				tx_status;
};

struct msgbuf_rx_complete {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le16				metadata_len;
	__le16				data_len;
	__le16				data_offset;
	__le16				flags;
	__le32				rx_status_0;
	__le32				rx_status_1;
	__le32				rsvd0;
};

struct msgbuf_tx_flowring_create_req {
	struct msgbuf_common_hdr	msg;
	u8				da[ETH_ALEN];
	u8				sa[ETH_ALEN];
	u8				tid;
	u8				if_flags;
	__le16				flow_ring_id;
	u8				tc;
	u8				priority;
	__le16				int_vector;
	__le16				max_items;
	__le16				len_item;
	struct msgbuf_buf_addr		flow_ring_addr;
};

struct msgbuf_tx_flowring_delete_req {
	struct msgbuf_common_hdr	msg;
	__le16				flow_ring_id;
	__le16				reason;
	__le32				rsvd0[7];
};

struct msgbuf_flowring_create_resp {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le32				rsvd0[3];
};

struct msgbuf_flowring_delete_resp {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le32				rsvd0[3];
};

struct msgbuf_flowring_flush_resp {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le32				rsvd0[3];
};

struct msgbuf_h2d_mailbox_data {
	struct msgbuf_common_hdr	msg;
	__le32				data;
	__le32				rsvd0[7];
};

struct msgbuf_d2h_mailbox_data {
	struct msgbuf_common_hdr	msg;
	struct msgbuf_completion_hdr	compl_hdr;
	__le32				data;
	__le32				rsvd0[2];
};

struct brcmf_msgbuf_work_item {
	struct list_head queue;
	u32 flowid;
	int ifidx;
	u8 sa[ETH_ALEN];
	u8 da[ETH_ALEN];
};

/*
 * DMA buffers of one size, in pages that hold nothing else and stay mapped
 * while the rings exist. An IOMMU maps whole pages, so a device that reads or
 * writes past the length it was given still reaches only other buffers of the
 * pool, never an skb or other host memory. A frame is copied into a buffer to
 * be sent, and out of one when it was received; the buffer then goes back to
 * the pool.
 */
struct brcmf_msgbuf_pool {
	struct device *dev;
	enum dma_data_direction direction;
	u32 buf_size;
	u32 chunk_size;
	u32 bufs_per_chunk;
	u32 nr_chunks;
	void **chunk_cpu;
	dma_addr_t *chunk_dma;
	spinlock_t lock;	/* protects free, nr_free and busy */
	u32 *free;
	u32 nr_free;
	unsigned long *busy;	/* posted, until its completion */
};

struct brcmf_msgbuf {
	struct brcmf_pub *drvr;

	struct brcmf_commonring **commonrings;
	struct brcmf_commonring **flowrings;
	dma_addr_t *flowring_dma_handle;

	u16 max_flowrings;
	u16 max_submissionrings;
	u16 max_completionrings;

	u16 rx_dataoffset;
	u32 max_rxbufpost;
	u16 rx_metadata_offset;
	u32 rxbufpost;

	u32 max_ioctlrespbuf;
	u32 cur_ioctlrespbuf;
	u32 max_eventbuf;
	u32 cur_eventbuf;

	void *ioctbuf;
	dma_addr_t ioctbuf_handle;
	u32 ioctbuf_phys_hi;
	u32 ioctbuf_phys_lo;
	int ioctl_resp_status;
	u32 ioctl_resp_ret_len;
	struct sk_buff *ioctl_resp;

	u16 data_seq_no;
	u16 ioctl_seq_no;
	u32 reqid;
	wait_queue_head_t ioctl_resp_wait;
	bool ctl_completed;
	u32 ctl_stalls;

	struct brcmf_msgbuf_pktids *tx_pktids;
	struct brcmf_msgbuf_pktids *rx_pktids;
	struct brcmf_msgbuf_pool tx_pool;
	struct brcmf_msgbuf_pool rx_data_pool;
	struct brcmf_msgbuf_pool rx_ctl_pool;
	struct brcmf_flowring *flow;

	struct workqueue_struct *txflow_wq;
	struct work_struct txflow_work;
	bool tx_suspended;
	unsigned long *flow_map;
	unsigned long *txstatus_done_map;

	struct work_struct flowring_work;
	spinlock_t flowring_work_lock;
	struct list_head work_queue;
};

/*
 * pktid->allocated: a slot is claimed (FREE -> RESERVED) before its fields
 * are filled and only published (RESERVED -> READY, release) once they are.
 * A completion reads the fields only after it sees READY (acquire), and a
 * completion for a RESERVED slot is stray: it names a packet id the device
 * was not given yet, so the slot is left to its owner. A TX slot stays
 * RESERVED until its message has a place in the ring, so the TX worker can
 * still take it back when the ring is full.
 *
 * A completion takes a READY slot over with READY -> CLAIMED (cmpxchg,
 * acquire) before it reads the fields, so only one consumer ever gets the
 * slot's skb and buffer; a second completion for the same id finds CLAIMED
 * or FREE and does nothing.
 */
#define BRCMF_MSGBUF_PKTID_FREE		0
#define BRCMF_MSGBUF_PKTID_RESERVED	1
#define BRCMF_MSGBUF_PKTID_READY	2
#define BRCMF_MSGBUF_PKTID_CLAIMED	3

#define BRCMF_MSGBUF_RX_KIND_DATA	1
#define BRCMF_MSGBUF_RX_KIND_EVENT	2
#define BRCMF_MSGBUF_RX_KIND_IOCTL	3

struct brcmf_msgbuf_pktid {
	atomic_t  allocated;
	u16 data_offset;
	u8 rx_kind;
	struct sk_buff *skb;
	dma_addr_t physaddr;
	/* the posted buffer, physaddr being its DMA address */
	struct brcmf_msgbuf_pool *pool;
	u32 buf;
};

struct brcmf_msgbuf_pktids {
	u32 array_size;
	u32 last_allocated_idx;
	enum dma_data_direction direction;
	struct brcmf_msgbuf_pktid *array;
};

static void brcmf_msgbuf_rxbuf_ioctlresp_post(struct brcmf_msgbuf *msgbuf);

static struct brcmf_msgbuf_pktids *
brcmf_msgbuf_init_pktids(u32 nr_array_entries,
			 enum dma_data_direction direction)
{
	struct brcmf_msgbuf_pktid *array;
	struct brcmf_msgbuf_pktids *pktids;

	array = kzalloc_objs(*array, nr_array_entries);
	if (!array)
		return NULL;

	pktids = kzalloc_obj(*pktids);
	if (!pktids) {
		kfree(array);
		return NULL;
	}
	pktids->array = array;
	pktids->array_size = nr_array_entries;
	pktids->direction = direction;

	return pktids;
}


static int
brcmf_msgbuf_claim_pktid(struct brcmf_msgbuf_pktids *pktids, u32 *idx)
{
	struct brcmf_msgbuf_pktid *array;
	u32 count;

	array = pktids->array;
	*idx = pktids->last_allocated_idx;

	count = 0;
	do {
		(*idx)++;
		if (*idx == pktids->array_size)
			*idx = 0;
		if (atomic_read(&array[*idx].allocated) ==
		    BRCMF_MSGBUF_PKTID_FREE &&
		    atomic_cmpxchg(&array[*idx].allocated,
				   BRCMF_MSGBUF_PKTID_FREE,
				   BRCMF_MSGBUF_PKTID_RESERVED) ==
		    BRCMF_MSGBUF_PKTID_FREE)
			break;
		count++;
	} while (count < pktids->array_size);

	if (count == pktids->array_size)
		return -ENOMEM;

	pktids->last_allocated_idx = *idx;

	return 0;
}


static void brcmf_msgbuf_pool_free(struct brcmf_msgbuf_pool *pool)
{
	u32 i;

	for (i = 0; pool->chunk_cpu && i < pool->nr_chunks; i++)
		if (pool->chunk_cpu[i])
			dma_free_noncoherent(pool->dev, pool->chunk_size,
					     pool->chunk_cpu[i],
					     pool->chunk_dma[i],
					     pool->direction);
	kfree(pool->chunk_cpu);
	kfree(pool->chunk_dma);
	kfree(pool->free);
	bitmap_free(pool->busy);
	pool->chunk_cpu = NULL;
	pool->chunk_dma = NULL;
	pool->free = NULL;
	pool->busy = NULL;
	pool->nr_free = 0;
}


static int brcmf_msgbuf_pool_init(struct device *dev,
				  struct brcmf_msgbuf_pool *pool,
				  u32 nr_bufs, u32 buf_size,
				  enum dma_data_direction direction)
{
	u32 i;

	pool->dev = dev;
	pool->direction = direction;
	pool->buf_size = buf_size;
	pool->chunk_size = PAGE_ALIGN(buf_size);
	pool->bufs_per_chunk = pool->chunk_size / buf_size;
	pool->nr_chunks = DIV_ROUND_UP(nr_bufs, pool->bufs_per_chunk);
	spin_lock_init(&pool->lock);

	pool->chunk_cpu = kcalloc(pool->nr_chunks, sizeof(*pool->chunk_cpu),
				  GFP_KERNEL);
	pool->chunk_dma = kcalloc(pool->nr_chunks, sizeof(*pool->chunk_dma),
				  GFP_KERNEL);
	pool->free = kcalloc(nr_bufs, sizeof(*pool->free), GFP_KERNEL);
	pool->busy = bitmap_zalloc(nr_bufs, GFP_KERNEL);
	if (!pool->chunk_cpu || !pool->chunk_dma || !pool->free || !pool->busy)
		goto fail;

	for (i = 0; i < pool->nr_chunks; i++) {
		pool->chunk_cpu[i] = dma_alloc_noncoherent(dev,
							   pool->chunk_size,
							   &pool->chunk_dma[i],
							   direction,
							   GFP_KERNEL);
		if (!pool->chunk_cpu[i])
			goto fail;
		/* The device sees the zeroed pages, not what was there. */
		dma_sync_single_for_device(dev, pool->chunk_dma[i],
					   pool->chunk_size, direction);
	}

	for (i = 0; i < nr_bufs; i++)
		pool->free[i] = nr_bufs - 1 - i;
	pool->nr_free = nr_bufs;

	return 0;

fail:
	brcmf_msgbuf_pool_free(pool);
	return -ENOMEM;
}


static dma_addr_t brcmf_msgbuf_buf_dma(struct brcmf_msgbuf_pool *pool,
				       u32 buf)
{
	return pool->chunk_dma[buf / pool->bufs_per_chunk] +
	       (buf % pool->bufs_per_chunk) * pool->buf_size;
}


static void *brcmf_msgbuf_buf_cpu(struct brcmf_msgbuf_pool *pool, u32 buf)
{
	return pool->chunk_cpu[buf / pool->bufs_per_chunk] +
	       (buf % pool->bufs_per_chunk) * pool->buf_size;
}


static int brcmf_msgbuf_buf_get(struct brcmf_msgbuf_pool *pool, u32 *buf)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	if (!pool->nr_free) {
		spin_unlock_irqrestore(&pool->lock, flags);
		return -ENOMEM;
	}
	*buf = pool->free[--pool->nr_free];
	__set_bit(*buf, pool->busy);
	spin_unlock_irqrestore(&pool->lock, flags);

	return 0;
}


/*
 * A completion the firmware sends for a packet id being posted can name a
 * buffer already back in the pool: it is not returned twice.
 */
static void brcmf_msgbuf_buf_put(struct brcmf_msgbuf_pool *pool, u32 buf)
{
	unsigned long flags;

	spin_lock_irqsave(&pool->lock, flags);
	if (__test_and_clear_bit(buf, pool->busy))
		pool->free[pool->nr_free++] = buf;
	spin_unlock_irqrestore(&pool->lock, flags);
}


/* Post a receive buffer whose data starts data_offset bytes into it. */
static int
brcmf_msgbuf_alloc_rx_pktid(struct brcmf_msgbuf_pktids *pktids,
			    struct brcmf_msgbuf_pool *pool, u16 data_offset,
			    u8 rx_kind, dma_addr_t *physaddr, u32 *idx)
{
	struct brcmf_msgbuf_pktid *pktid;
	u32 buf;

	if (brcmf_msgbuf_buf_get(pool, &buf))
		return -ENOMEM;
	if (brcmf_msgbuf_claim_pktid(pktids, idx)) {
		brcmf_msgbuf_buf_put(pool, buf);
		return -ENOMEM;
	}

	*physaddr = brcmf_msgbuf_buf_dma(pool, buf);
	dma_sync_single_for_device(pool->dev, *physaddr, pool->buf_size,
				   pool->direction);

	pktid = &pktids->array[*idx];
	pktid->data_offset = data_offset;
	pktid->rx_kind = rx_kind;
	pktid->physaddr = *physaddr;
	pktid->skb = NULL;
	pktid->pool = pool;
	pktid->buf = buf;
	atomic_set_release(&pktid->allocated, BRCMF_MSGBUF_PKTID_READY);

	return 0;
}


/*
 * Fill a slot for a frame to be sent: copy it, from data_offset on, into a
 * buffer of the pool. -EMSGSIZE if it does not fit one. The slot is left
 * RESERVED: the caller publishes it with brcmf_msgbuf_post_tx_pktid() once
 * the message is in the ring, or gives it back with
 * brcmf_msgbuf_unclaim_tx_pktid().
 */
static int
brcmf_msgbuf_alloc_tx_pktid(struct brcmf_msgbuf_pktids *pktids,
			    struct brcmf_msgbuf_pool *pool,
			    struct sk_buff *skb, u16 data_offset,
			    dma_addr_t *physaddr, u32 *idx)
{
	struct brcmf_msgbuf_pktid *pktid;
	u32 len;
	u32 buf;

	if (skb->len < data_offset)
		return -EINVAL;
	len = skb->len - data_offset;
	if (len > pool->buf_size)
		return -EMSGSIZE;
	if (brcmf_msgbuf_buf_get(pool, &buf))
		return -ENOSPC;
	if (brcmf_msgbuf_claim_pktid(pktids, idx)) {
		brcmf_msgbuf_buf_put(pool, buf);
		return -ENOMEM;
	}

	*physaddr = brcmf_msgbuf_buf_dma(pool, buf);
	memcpy(brcmf_msgbuf_buf_cpu(pool, buf), skb->data + data_offset, len);
	dma_sync_single_for_device(pool->dev, *physaddr, len, pool->direction);

	pktid = &pktids->array[*idx];
	pktid->data_offset = data_offset;
	pktid->physaddr = *physaddr;
	pktid->skb = skb;
	pktid->pool = pool;
	pktid->buf = buf;

	return 0;
}


/*
 * Publish a filled TX slot: from here on its skb belongs to the completion,
 * which reads the slot after an acquire.
 */
static void
brcmf_msgbuf_post_tx_pktid(struct brcmf_msgbuf_pktids *pktids, u32 idx)
{
	atomic_set_release(&pktids->array[idx].allocated,
			   BRCMF_MSGBUF_PKTID_READY);
}


/*
 * Give back a TX slot that was never posted. It is still RESERVED, so no
 * completion has touched it, and the caller keeps the skb.
 */
static void
brcmf_msgbuf_unclaim_tx_pktid(struct brcmf_msgbuf_pktids *pktids, u32 idx)
{
	struct brcmf_msgbuf_pktid *pktid = &pktids->array[idx];

	pktid->skb = NULL;
	brcmf_msgbuf_buf_put(pktid->pool, pktid->buf);
	atomic_set_release(&pktid->allocated, BRCMF_MSGBUF_PKTID_FREE);
}


/*
 * Take a completed receive buffer back from the device. Copy len bytes from
 * offset into the data as posted to a new skb, and return the buffer to its
 * pool. A range outside the buffer is cut at its end; one that starts past it
 * drops the buffer. *taken, if given, tells whether idx named a posted buffer:
 * that one is back in its pool even when there is no skb for its data.
 */
static struct sk_buff *
brcmf_msgbuf_get_rx_pktid(struct brcmf_msgbuf_pktids *pktids, u32 idx,
			  u32 offset, u32 len, u8 expected_kind, bool *taken)
{
	struct brcmf_msgbuf_pktid *pktid;
	struct brcmf_msgbuf_pool *pool;
	struct sk_buff *skb = NULL;
	u32 size;
	int state;

	if (taken)
		*taken = false;
	if (idx >= pktids->array_size) {
		brcmf_err("Invalid packet id %d (max %d)\n", idx,
			  pktids->array_size);
		return NULL;
	}
	pktid = &pktids->array[idx];
	state = atomic_read_acquire(&pktid->allocated);
	if (state == BRCMF_MSGBUF_PKTID_READY &&
	    pktid->rx_kind != expected_kind) {
		brcmf_err("packet id %d: wrong ring kind %u (expected %u)\n",
			  idx, pktid->rx_kind, expected_kind);
		return NULL;
	}
	if (state == BRCMF_MSGBUF_PKTID_READY)
		state = atomic_cmpxchg_acquire(&pktid->allocated,
					       BRCMF_MSGBUF_PKTID_READY,
					       BRCMF_MSGBUF_PKTID_CLAIMED);
	switch (state) {
	case BRCMF_MSGBUF_PKTID_READY:
		if (pktid->rx_kind != expected_kind) {
			atomic_set_release(&pktid->allocated,
					   BRCMF_MSGBUF_PKTID_READY);
			brcmf_err("packet id %d: wrong ring kind %u (expected %u)\n",
				  idx, pktid->rx_kind, expected_kind);
			return NULL;
		}
		break;
	case BRCMF_MSGBUF_PKTID_RESERVED:
		brcmf_err("packet id %d: completion before the slot was posted\n",
			  idx);
		return NULL;
	case BRCMF_MSGBUF_PKTID_CLAIMED:
		brcmf_err("packet id %d: already being completed\n", idx);
		return NULL;
	default:
		brcmf_err("Invalid packet id %d (not in use)\n", idx);
		return NULL;
	}

	if (taken)
		*taken = true;
	pool = pktid->pool;
	size = pool->buf_size - pktid->data_offset;
	if (offset > size) {
		brcmf_err("packet id %d: data offset %u past its %u bytes\n",
			  idx, offset, size);
		goto release;
	}
	offset += pktid->data_offset;
	len = min(len, pool->buf_size - offset);

	dma_sync_single_for_cpu(pool->dev, pktid->physaddr + offset, len,
				pool->direction);
	skb = brcmu_pkt_buf_get_skb(len);
	if (skb)
		memcpy(skb->data,
		       brcmf_msgbuf_buf_cpu(pool, pktid->buf) + offset, len);
	else
		brcmf_err("Failed to alloc SKB\n");

release:
	brcmf_msgbuf_buf_put(pool, pktid->buf);
	atomic_set_release(&pktid->allocated, BRCMF_MSGBUF_PKTID_FREE);
	return skb;
}


static struct sk_buff *
brcmf_msgbuf_get_pktid(struct brcmf_msgbuf_pktids *pktids, u32 idx)
{
	struct brcmf_msgbuf_pktid *pktid;
	struct brcmf_msgbuf_pool *pool;
	struct sk_buff *skb;
	u32 buf;

	if (idx >= pktids->array_size) {
		brcmf_err("Invalid packet id %d (max %d)\n", idx,
			  pktids->array_size);
		return NULL;
	}
	pktid = &pktids->array[idx];
	switch (atomic_cmpxchg_acquire(&pktid->allocated,
				       BRCMF_MSGBUF_PKTID_READY,
				       BRCMF_MSGBUF_PKTID_CLAIMED)) {
	case BRCMF_MSGBUF_PKTID_READY:
		break;
	case BRCMF_MSGBUF_PKTID_RESERVED:
		/*
		 * Still being filled by brcmf_msgbuf_alloc_tx_pktid(): the
		 * completion is stray. Leave the slot alone rather than free
		 * the previous skb again.
		 */
		WARN_ON_ONCE(1);
		brcmf_err("packet id %d: completion before the slot was posted\n",
			  idx);
		return NULL;
	case BRCMF_MSGBUF_PKTID_CLAIMED:
		brcmf_err("packet id %d: already being completed\n", idx);
		return NULL;
	default:
		brcmf_err("Invalid packet id %d (not in use)\n", idx);
		return NULL;
	}

	/*
	 * The slot is ours now (CLAIMED). Read everything out of it before it
	 * is released: once allocated drops to FREE the TX worker may claim the slot again and
	 * overwrite it.
	 */
	skb = pktid->skb;
	pool = pktid->pool;
	buf = pktid->buf;
	pktid->skb = NULL;
	/* A free TX buffer must have a packet id available to go with it. */
	atomic_set_release(&pktid->allocated, BRCMF_MSGBUF_PKTID_FREE);
	brcmf_msgbuf_buf_put(pool, buf);
	return skb;
}


static void
brcmf_msgbuf_release_array(struct brcmf_msgbuf_pktids *pktids)
{
	struct brcmf_msgbuf_pktid *array;
	u32 count;

	array = pktids->array;
	count = 0;
	do {
		/* The buffers go with their pools; a frame not sent is freed. */
		if (atomic_read(&array[count].allocated) ==
		    BRCMF_MSGBUF_PKTID_READY)
			brcmu_pkt_buf_free_skb(array[count].skb);
		count++;
	} while (count < pktids->array_size);

	kfree(array);
	kfree(pktids);
}


static void brcmf_msgbuf_release_pktids(struct brcmf_msgbuf *msgbuf)
{
	if (msgbuf->rx_pktids)
		brcmf_msgbuf_release_array(msgbuf->rx_pktids);
	brcmf_msgbuf_pool_free(&msgbuf->rx_data_pool);
	brcmf_msgbuf_pool_free(&msgbuf->rx_ctl_pool);
	brcmu_pkt_buf_free_skb(msgbuf->ioctl_resp);
	msgbuf->ioctl_resp = NULL;
	if (msgbuf->tx_pktids)
		brcmf_msgbuf_release_array(msgbuf->tx_pktids);
	brcmf_msgbuf_pool_free(&msgbuf->tx_pool);
}


static int brcmf_msgbuf_tx_ioctl(struct brcmf_pub *drvr, int ifidx,
				 uint cmd, void *buf, uint len)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct brcmf_commonring *commonring;
	struct msgbuf_ioctl_req_hdr *request;
	u16 buf_len;
	void *ret_ptr;
	int err;

	u16 reqid;

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	brcmf_commonring_lock(commonring);
	ret_ptr = brcmf_commonring_reserve_for_write(commonring);
	if (!ret_ptr) {
		bphy_err(drvr, "Failed to reserve space in commonring\n");
		brcmf_commonring_unlock(commonring);
		return -ENOMEM;
	}

	reqid = msgbuf->reqid + 1;
	WRITE_ONCE(msgbuf->reqid, reqid);
	/* Discard any late response from an earlier request before sending. */
	brcmu_pkt_buf_free_skb(xchg(&msgbuf->ioctl_resp, NULL));
	/* Pairs with smp_load_acquire() in brcmf_msgbuf_ioctl_resp_wait(). */
	smp_store_release(&msgbuf->ctl_completed, false);

	request = (struct msgbuf_ioctl_req_hdr *)ret_ptr;
	request->msg.msgtype = MSGBUF_TYPE_IOCTLPTR_REQ;
	request->msg.ifidx = (u8)ifidx;
	request->msg.flags = 0;
	request->msg.request_id = cpu_to_le32(BRCMF_IOCTL_REQ_PKTID);
	request->cmd = cpu_to_le32(cmd);
	request->output_buf_len = cpu_to_le16(len);
	request->trans_id = cpu_to_le16(reqid);

	buf_len = min_t(u16, len, BRCMF_TX_IOCTL_MAX_MSG_SIZE);
	request->input_buf_len = cpu_to_le16(buf_len);
	request->req_buf_addr.high_addr = cpu_to_le32(msgbuf->ioctbuf_phys_hi);
	request->req_buf_addr.low_addr = cpu_to_le32(msgbuf->ioctbuf_phys_lo);
	if (buf)
		memcpy(msgbuf->ioctbuf, buf, buf_len);
	else
		memset(msgbuf->ioctbuf, 0, buf_len);

	err = brcmf_commonring_write_complete(commonring);
	brcmf_commonring_unlock(commonring);

	return err;
}


static bool brcmf_msgbuf_ctl_completed(struct brcmf_msgbuf *msgbuf)
{
	/* Pairs with smp_store_release() in tx_ioctl() and ioctl_resp_wake(). */
	return smp_load_acquire(&msgbuf->ctl_completed);
}

static int brcmf_msgbuf_ioctl_resp_wait(struct brcmf_msgbuf *msgbuf)
{
	return wait_event_timeout(msgbuf->ioctl_resp_wait,
				  brcmf_msgbuf_ctl_completed(msgbuf),
				  MSGBUF_IOCTL_RESP_TIMEOUT);
}


static void brcmf_msgbuf_ioctl_resp_wake(struct brcmf_msgbuf *msgbuf)
{
	/* Publish ioctl_resp/status/ret_len before waking the waiter. */
	smp_store_release(&msgbuf->ctl_completed, true);
	wake_up(&msgbuf->ioctl_resp_wait);
}


static int brcmf_msgbuf_query_dcmd_len(struct brcmf_pub *drvr, int ifidx,
				   uint cmd, void *buf, uint len, int *fwerr,
				    u32 *ret_len)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct sk_buff *skb = NULL;
	int timeout;
	int err;

	brcmf_dbg(MSGBUF, "ifidx=%d, cmd=%d, len=%d\n", ifidx, cmd, len);
	*fwerr = 0;
	if (ret_len)
		*ret_len = 0;
	/* A response that came after its request timed out is not this one. */
	brcmu_pkt_buf_free_skb(xchg(&msgbuf->ioctl_resp, NULL));
	msgbuf->ctl_completed = false;
	err = brcmf_msgbuf_tx_ioctl(drvr, ifidx, cmd, buf, len);
	if (err) {
		/* A full control ring means the dongle stopped consuming it. */
		if (err == -ENOMEM)
			brcmf_bus_ctl_stall(drvr->bus_if, ++msgbuf->ctl_stalls);
		return err;
	}

	timeout = brcmf_msgbuf_ioctl_resp_wait(msgbuf);
	if (!timeout) {
		bphy_err(drvr, "Timeout on response for query command\n");
		brcmf_bus_ctl_stall(drvr->bus_if, ++msgbuf->ctl_stalls);
		return -EIO;
	}
	msgbuf->ctl_stalls = 0;

	skb = xchg(&msgbuf->ioctl_resp, NULL);
	if (msgbuf->ioctl_resp_ret_len != 0) {
		if (!skb)
			return -EBADF;

		if (ret_len && msgbuf->ioctl_resp_ret_len > skb->len) {
			brcmu_pkt_buf_free_skb(skb);
			return -EBADMSG;
		}
		if (buf && len)
			memcpy(buf, skb->data, min_t(u32, len, skb->len));
	}
	brcmu_pkt_buf_free_skb(skb);

	if (ret_len)
		*ret_len = min_t(u32, len, msgbuf->ioctl_resp_ret_len);
	*fwerr = msgbuf->ioctl_resp_status;
	return 0;
}


static int brcmf_msgbuf_query_dcmd(struct brcmf_pub *drvr, int ifidx,
				 uint cmd, void *buf, uint len, int *fwerr)
{
	return brcmf_msgbuf_query_dcmd_len(drvr, ifidx, cmd, buf, len,
					 fwerr, NULL);
}


static int brcmf_msgbuf_set_dcmd(struct brcmf_pub *drvr, int ifidx,
				 uint cmd, void *buf, uint len, int *fwerr)
{
	return brcmf_msgbuf_query_dcmd(drvr, ifidx, cmd, buf, len, fwerr);
}


static int brcmf_msgbuf_hdrpull(struct brcmf_pub *drvr, bool do_fws,
				struct sk_buff *skb, struct brcmf_if **ifp)
{
	return -ENODEV;
}

static void brcmf_msgbuf_rxreorder(struct brcmf_if *ifp, struct sk_buff *skb)
{
}

/*
 * Flowring locks are taken inside CONTROL_SUBMIT's commonring->lock during
 * flowring creation; give them a distinct lockdep class from the common
 * control ring.
 */
static struct lock_class_key brcmf_flowring_lock_key;

static void brcmf_msgbuf_init_flowring(struct brcmf_commonring *ring)
{
	brcmf_commonring_config(ring, 0, 0, NULL);
	lockdep_set_class(&ring->lock, &brcmf_flowring_lock_key);
}

/* Free the host state of a flowring. The ring's commonring lock, which the tx
 * flow worker holds while it uses the ring, also orders this with the tx
 * status lookup in brcmf_msgbuf_flowring_ifidx(). A commonring that was never
 * configured has no initialized lock; no frame was ever posted on it, so no tx
 * status can refer to it.
 */
static void
brcmf_msgbuf_flowring_delete(struct brcmf_msgbuf *msgbuf, u16 flowid)
{
	struct brcmf_commonring *commonring;

	if (flowid >= msgbuf->max_flowrings)
		return;

	commonring = msgbuf->flowrings[flowid];
	if (!commonring->inited) {
		brcmf_flowring_delete(msgbuf->flow, flowid);
		return;
	}

	brcmf_commonring_lock(commonring);
	if (!commonring->buf_addr)
		brcmf_flowring_delete(msgbuf->flow, flowid);
	brcmf_commonring_unlock(commonring);
}

static void
brcmf_msgbuf_quarantine_flowring(struct brcmf_msgbuf *msgbuf, u16 flowid)
{
	struct brcmf_commonring *commonring;

	if (flowid >= msgbuf->max_flowrings)
		return;

	commonring = msgbuf->flowrings[flowid];
	if (!commonring->inited) {
		brcmf_flowring_delete(msgbuf->flow, flowid);
		return;
	}

	brcmf_commonring_lock(commonring);
	if (commonring->buf_addr)
		brcmf_flowring_quarantine(msgbuf->flow, flowid);
	else
		brcmf_flowring_delete(msgbuf->flow, flowid);
	brcmf_commonring_unlock(commonring);
}

static bool
brcmf_msgbuf_flowring_is_closing(struct brcmf_flowring *flow, u16 flowid,
				 struct brcmf_flowring_ring *expected,
				 u8 *ifidx_out)
{
	struct brcmf_flowring_ring *ring;
	unsigned long flags;
	bool match = false;

	if (!flow || flowid >= flow->nrofrings)
		return false;

	spin_lock_irqsave(&flow->block_lock, flags);
	ring = flow->rings[flowid];
	if (ring && ring == expected && ring->status == RING_CLOSING) {
		match = true;
		if (ifidx_out)
			*ifidx_out = flow->hash[ring->hash_id].ifidx;
	}
	spin_unlock_irqrestore(&flow->block_lock, flags);
	return match;
}

static void
brcmf_msgbuf_quarantine_flowring_if_match(struct brcmf_msgbuf *msgbuf,
					  u16 flowid,
					  struct brcmf_flowring_ring *expected)
{
	struct brcmf_commonring *commonring;

	if (flowid >= msgbuf->max_flowrings)
		return;

	commonring = msgbuf->flowrings[flowid];
	if (!commonring->inited)
		return;

	brcmf_commonring_lock(commonring);
	if (brcmf_msgbuf_flowring_is_closing(msgbuf->flow, flowid, expected,
					     NULL)) {
		if (commonring->buf_addr)
			brcmf_flowring_quarantine(msgbuf->flow, flowid);
		else
			brcmf_flowring_delete(msgbuf->flow, flowid);
	}
	brcmf_commonring_unlock(commonring);
}

/* The interface index the host gave a flowring, or 0 once the ring is gone. */
static u8
brcmf_msgbuf_flowring_ifidx(struct brcmf_msgbuf *msgbuf, u16 flowid)
{
	struct brcmf_commonring *commonring;
	u8 ifidx = 0;

	if (flowid >= msgbuf->max_flowrings)
		return 0;

	commonring = msgbuf->flowrings[flowid];
	if (!commonring->inited)
		return 0;

	brcmf_commonring_lock(commonring);
	ifidx = brcmf_flowring_ifidx_get(msgbuf->flow, flowid);
	if (ifidx == BRCMF_FLOWRING_INVALID_IFIDX)
		ifidx = 0;
	brcmf_commonring_unlock(commonring);

	return ifidx;
}

static void
brcmf_msgbuf_remove_flowring(struct brcmf_msgbuf *msgbuf, u16 flowid)
{
	struct brcmf_commonring *commonring;
	dma_addr_t dma_handle = 0;
	void *dma_buf = NULL;
	u32 dma_sz;

	if (flowid >= msgbuf->max_flowrings)
		return;

	brcmf_dbg(MSGBUF, "Removing flowring %d\n", flowid);

	commonring = msgbuf->flowrings[flowid];
	if (commonring->inited) {
		brcmf_commonring_lock(commonring);
		dma_buf = commonring->buf_addr;
		commonring->buf_addr = NULL;
		dma_handle = msgbuf->flowring_dma_handle[flowid];
		msgbuf->flowring_dma_handle[flowid] = 0;
		if (msgbuf->flow) {
			brcmf_flowring_delete(msgbuf->flow, flowid);
			brcmf_flowring_unquarantine(msgbuf->flow, flowid);
		}
		brcmf_commonring_unlock(commonring);
	} else {
		dma_buf = commonring->buf_addr;
		commonring->buf_addr = NULL;
		dma_handle = msgbuf->flowring_dma_handle[flowid];
		msgbuf->flowring_dma_handle[flowid] = 0;
		if (msgbuf->flow) {
			brcmf_flowring_delete(msgbuf->flow, flowid);
			brcmf_flowring_unquarantine(msgbuf->flow, flowid);
		}
	}

	if (dma_buf) {
		dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM *
			 BRCMF_H2D_TXFLOWRING_ITEMSIZE;
		dma_free_coherent(msgbuf->drvr->bus_if->dev, dma_sz, dma_buf,
				  dma_handle);
	}
}

static bool brcmf_msgbuf_get_flowid(struct brcmf_msgbuf *msgbuf,
				    u16 flow_ring_id, u16 *flowid)
{
	u32 id = flow_ring_id;

	if (id < BRCMF_H2D_MSGRING_FLOWRING_IDSTART) {
		bphy_err(msgbuf->drvr, "invalid flowring id %u\n",
			 flow_ring_id);
		return false;
	}

	id -= BRCMF_H2D_MSGRING_FLOWRING_IDSTART;
	if (id >= msgbuf->max_flowrings) {
		bphy_err(msgbuf->drvr, "invalid flowring id %u\n",
			 flow_ring_id);
		return false;
	}

	*flowid = id;
	return true;
}


static struct brcmf_msgbuf_work_item *
brcmf_msgbuf_dequeue_work(struct brcmf_msgbuf *msgbuf)
{
	struct brcmf_msgbuf_work_item *work = NULL;
	ulong flags;

	spin_lock_irqsave(&msgbuf->flowring_work_lock, flags);
	if (!list_empty(&msgbuf->work_queue)) {
		work = list_first_entry(&msgbuf->work_queue,
					struct brcmf_msgbuf_work_item, queue);
		list_del(&work->queue);
	}
	spin_unlock_irqrestore(&msgbuf->flowring_work_lock, flags);

	return work;
}


static u32
brcmf_msgbuf_flowring_create_worker(struct brcmf_msgbuf *msgbuf,
				    struct brcmf_msgbuf_work_item *work)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_tx_flowring_create_req *create;
	struct brcmf_commonring *commonring;
	struct brcmf_commonring *flowring;
	struct brcmf_if *ifp;
	void *ret_ptr;
	u32 flowid;
	void *dma_buf;
	dma_addr_t dma_handle = 0;
	u32 dma_sz;
	u64 address;
	u8 tid;
	int err;

	flowid = work->flowid;
	if (flowid >= msgbuf->max_flowrings)
		return BRCMF_FLOWRING_INVALID_ID;
	ifp = brcmf_get_ifp(drvr, work->ifidx);
	if (!ifp || !ifp->ndev || !netif_carrier_ok(ifp->ndev)) {
		brcmf_dbg(MSGBUF, "Drop flowring %d create on down interface %d\n",
			  flowid, work->ifidx);
		brcmf_msgbuf_flowring_delete(msgbuf, flowid);
		return BRCMF_FLOWRING_INVALID_ID;
	}
	flowring = msgbuf->flowrings[flowid];
	brcmf_commonring_lock(flowring);
	tid = brcmf_flowring_tid(msgbuf->flow, flowid);
	if (tid == BRCMF_FLOWRING_INVALID_TID || flowring->buf_addr) {
		brcmf_commonring_unlock(flowring);
		return BRCMF_FLOWRING_INVALID_ID;
	}
	brcmf_commonring_unlock(flowring);

	dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_buf = dma_alloc_coherent(msgbuf->drvr->bus_if->dev, dma_sz,
				     &dma_handle, GFP_KERNEL);
	if (!dma_buf) {
		bphy_err(drvr, "dma_alloc_coherent failed\n");
		brcmf_msgbuf_flowring_delete(msgbuf, flowid);
		return BRCMF_FLOWRING_INVALID_ID;
	}

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	brcmf_commonring_lock(commonring);

	brcmf_commonring_lock(flowring);
	tid = brcmf_flowring_tid(msgbuf->flow, flowid);
	if (tid == BRCMF_FLOWRING_INVALID_TID || flowring->buf_addr) {
		brcmf_commonring_unlock(flowring);
		brcmf_commonring_unlock(commonring);
		dma_free_coherent(msgbuf->drvr->bus_if->dev, dma_sz, dma_buf,
				  dma_handle);
		return BRCMF_FLOWRING_INVALID_ID;
	}

	ret_ptr = brcmf_commonring_reserve_for_write(commonring);
	if (!ret_ptr) {
		brcmf_commonring_unlock(flowring);
		brcmf_commonring_unlock(commonring);
		bphy_err(drvr, "Failed to reserve space in commonring\n");
		dma_free_coherent(msgbuf->drvr->bus_if->dev, dma_sz, dma_buf,
				  dma_handle);
		brcmf_msgbuf_flowring_delete(msgbuf, flowid);
		return BRCMF_FLOWRING_INVALID_ID;
	}

	msgbuf->flowring_dma_handle[flowid] = dma_handle;
	/* A new ring has nothing in flight, whatever the previous ring on
	 * this flowid left behind.
	 */
	atomic_set(&flowring->outstanding_tx, 0);
	brcmf_commonring_config(flowring,
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, dma_buf);
	brcmf_commonring_unlock(flowring);

	create = (struct msgbuf_tx_flowring_create_req *)ret_ptr;
	create->msg.msgtype = MSGBUF_TYPE_FLOW_RING_CREATE;
	create->msg.ifidx = work->ifidx;
	create->msg.request_id = 0;
	create->tid = tid;
	create->flow_ring_id = cpu_to_le16(flowid +
					   BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
	memcpy(create->sa, work->sa, ETH_ALEN);
	memcpy(create->da, work->da, ETH_ALEN);
	address = (u64)dma_handle;
	create->flow_ring_addr.high_addr = cpu_to_le32(address >> 32);
	create->flow_ring_addr.low_addr = cpu_to_le32(address & 0xffffffff);
	create->max_items = cpu_to_le16(BRCMF_H2D_TXFLOWRING_MAX_ITEM);
	create->len_item = cpu_to_le16(BRCMF_H2D_TXFLOWRING_ITEMSIZE);

	brcmf_dbg(MSGBUF, "Send Flow Create Req flow ID %d for peer %pM prio %d ifindex %d\n",
		  flowid, work->da, create->tid, work->ifidx);

	err = brcmf_commonring_write_complete(commonring);
	if (err) {
		brcmf_commonring_lock(flowring);
		dma_buf = flowring->buf_addr;
		flowring->buf_addr = NULL;
		dma_handle = msgbuf->flowring_dma_handle[flowid];
		msgbuf->flowring_dma_handle[flowid] = 0;
		brcmf_commonring_unlock(flowring);
		brcmf_msgbuf_flowring_delete(msgbuf, flowid);
		brcmf_commonring_unlock(commonring);
		bphy_err(drvr, "Failed to write commonring\n");
		if (dma_buf)
			dma_free_coherent(msgbuf->drvr->bus_if->dev, dma_sz,
					  dma_buf, dma_handle);
		return BRCMF_FLOWRING_INVALID_ID;
	}
	brcmf_commonring_unlock(commonring);

	return flowid;
}


static void brcmf_msgbuf_flowring_worker(struct work_struct *work)
{
	struct brcmf_msgbuf *msgbuf;
	struct brcmf_msgbuf_work_item *create;

	msgbuf = container_of(work, struct brcmf_msgbuf, flowring_work);

	if (READ_ONCE(msgbuf->tx_suspended))
		return;

	while ((create = brcmf_msgbuf_dequeue_work(msgbuf))) {
		brcmf_msgbuf_flowring_create_worker(msgbuf, create);
		kfree(create);
	}
}


static u32 brcmf_msgbuf_flowring_create(struct brcmf_msgbuf *msgbuf, int ifidx,
					struct sk_buff *skb)
{
	struct brcmf_msgbuf_work_item *create;
	struct ethhdr *eh = (struct ethhdr *)(skb->data);
	u32 flowid;
	ulong flags;

	create = kzalloc_obj(*create, GFP_ATOMIC);
	if (create == NULL)
		return BRCMF_FLOWRING_INVALID_ID;

	flowid = brcmf_flowring_create(msgbuf->flow, eh->h_dest,
				       skb->priority, ifidx);
	if (flowid == BRCMF_FLOWRING_INVALID_ID ||
	    flowid >= msgbuf->max_flowrings) {
		kfree(create);
		return BRCMF_FLOWRING_INVALID_ID;
	}

	create->flowid = flowid;
	create->ifidx = ifidx;
	memcpy(create->sa, eh->h_source, ETH_ALEN);
	memcpy(create->da, eh->h_dest, ETH_ALEN);

	/* Enqueue before scheduling flowring_work so an immediate create-worker
	 * error path cannot free the ring out from under the initial enqueue.
	 */
	if (!brcmf_flowring_enqueue(msgbuf->flow, flowid, skb)) {
		kfree(create);
		return BRCMF_FLOWRING_INVALID_ID;
	}

	spin_lock_irqsave(&msgbuf->flowring_work_lock, flags);
	list_add_tail(&create->queue, &msgbuf->work_queue);
	spin_unlock_irqrestore(&msgbuf->flowring_work_lock, flags);
	schedule_work(&msgbuf->flowring_work);

	return flowid;
}


/*
 * TX buffers are shared across flowrings. A ring with no outstanding
 * packets cannot rely on its own completion to restart the worker.
 * Register it for the next completion pass under the lock used by
 * brcmf_msgbuf_buf_put(), or retry now if a buffer already came back.
 */
static bool brcmf_msgbuf_tx_wait_for_buffer(struct brcmf_msgbuf *msgbuf,
					    u16 flowid)
{
	struct brcmf_msgbuf_pool *pool = &msgbuf->tx_pool;
	unsigned long flags;
	bool wait;

	spin_lock_irqsave(&pool->lock, flags);
	wait = !pool->nr_free;
	if (wait)
		set_bit(flowid, msgbuf->txstatus_done_map);
	spin_unlock_irqrestore(&pool->lock, flags);

	return wait;
}

static void brcmf_msgbuf_txflow(struct brcmf_msgbuf *msgbuf, u16 flowid)
{
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct brcmf_commonring *commonring;
	void *ret_ptr;
	u32 count;
	struct sk_buff *skb;
	dma_addr_t physaddr;
	u32 pktid;
	struct msgbuf_tx_msghdr *tx_msghdr;
	u64 address;
	u8 ifidx;
	int ret;

	commonring = msgbuf->flowrings[flowid];
	if (!commonring->inited)
		return;

	brcmf_commonring_lock(commonring);
	if (!brcmf_commonring_write_available(commonring)) {
		brcmf_commonring_unlock(commonring);
		return;
	}

	count = BRCMF_MSGBUF_TX_FLUSH_CNT2 - BRCMF_MSGBUF_TX_FLUSH_CNT1;
	while (brcmf_flowring_qlen(flow, flowid)) {
		skb = brcmf_flowring_dequeue(flow, flowid);
		if (skb == NULL) {
			bphy_err(drvr, "No SKB, but qlen %d\n",
				 brcmf_flowring_qlen(flow, flowid));
			break;
		}
		skb_orphan(skb);
		if (skb->len < ETH_HLEN || skb_linearize(skb)) {
			bphy_err(drvr, "Failed to prepare TX frame of %u bytes\n",
				 skb->len);
			ifidx = brcmf_flowring_ifidx_get(flow, flowid);
			brcmf_txfinalize(brcmf_get_ifp(drvr, ifidx), skb, false);
			continue;
		}
		ret = brcmf_msgbuf_alloc_tx_pktid(msgbuf->tx_pktids,
						  &msgbuf->tx_pool, skb,
						  ETH_HLEN, &physaddr, &pktid);
		if (ret == -EMSGSIZE || ret == -EINVAL) {
			bphy_err(drvr, "Invalid TX frame length %u bytes (%d)\n",
				 skb->len, ret);
			ifidx = brcmf_flowring_ifidx_get(flow, flowid);
			brcmf_txfinalize(brcmf_get_ifp(drvr, ifidx), skb, false);
			continue;
		}
		if (ret) {
			brcmf_flowring_reinsert(flow, flowid, skb);
			if (ret != -ENOSPC) {
				bphy_err(drvr, "No PKTID available !!\n");
				break;
			}
			if (brcmf_msgbuf_tx_wait_for_buffer(msgbuf, flowid))
				break;
			continue;
		}
		ret_ptr = brcmf_commonring_reserve_for_write(commonring);
		if (!ret_ptr) {
			/* Not posted: the slot is still RESERVED, skb is ours. */
			brcmf_msgbuf_unclaim_tx_pktid(msgbuf->tx_pktids, pktid);
			brcmf_flowring_reinsert(flow, flowid, skb);
			break;
		}
		count++;

		tx_msghdr = (struct msgbuf_tx_msghdr *)ret_ptr;

		tx_msghdr->msg.msgtype = MSGBUF_TYPE_TX_POST;
		tx_msghdr->msg.request_id = cpu_to_le32(pktid + 1);
		tx_msghdr->msg.ifidx = brcmf_flowring_ifidx_get(flow, flowid);
		tx_msghdr->flags = BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3;
		tx_msghdr->flags |= (skb->priority & 0x07) <<
				    BRCMF_MSGBUF_PKT_FLAGS_PRIO_SHIFT;
		tx_msghdr->seg_cnt = 1;
		memcpy(tx_msghdr->txhdr, skb->data, ETH_HLEN);
		tx_msghdr->data_len = cpu_to_le16(skb->len - ETH_HLEN);
		address = (u64)physaddr;
		tx_msghdr->data_buf_addr.high_addr = cpu_to_le32(address >> 32);
		tx_msghdr->data_buf_addr.low_addr =
			cpu_to_le32(address & 0xffffffff);
		tx_msghdr->metadata_buf_len = 0;
		tx_msghdr->metadata_buf_addr.high_addr = 0;
		tx_msghdr->metadata_buf_addr.low_addr = 0;
		atomic_inc(&commonring->outstanding_tx);
		/* skb is not touched after this: a completion may free it. */
		brcmf_msgbuf_post_tx_pktid(msgbuf->tx_pktids, pktid);
		if (count >= BRCMF_MSGBUF_TX_FLUSH_CNT2) {
			brcmf_commonring_write_complete(commonring);
			count = 0;
		}
	}
	if (count)
		brcmf_commonring_write_complete(commonring);
	brcmf_commonring_unlock(commonring);
}


static void brcmf_msgbuf_txflow_worker(struct work_struct *worker)
{
	struct brcmf_msgbuf *msgbuf;
	u32 flowid;

	msgbuf = container_of(worker, struct brcmf_msgbuf, txflow_work);
	if (READ_ONCE(msgbuf->tx_suspended))
		return;

	for_each_set_bit(flowid, msgbuf->flow_map, msgbuf->max_flowrings) {
		clear_bit(flowid, msgbuf->flow_map);
		brcmf_msgbuf_txflow(msgbuf, flowid);
	}
}


static int brcmf_msgbuf_schedule_txdata(struct brcmf_msgbuf *msgbuf, u32 flowid,
					bool force)
{
	struct brcmf_commonring *commonring;

	set_bit(flowid, msgbuf->flow_map);
	commonring = msgbuf->flowrings[flowid];
	if ((force) || (atomic_read(&commonring->outstanding_tx) <
			BRCMF_MSGBUF_DELAY_TXWORKER_THRS))
		queue_work(msgbuf->txflow_wq, &msgbuf->txflow_work);

	return 0;
}


static int brcmf_msgbuf_tx_queue_data(struct brcmf_pub *drvr, int ifidx,
				      struct sk_buff *skb)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct ethhdr *eh;
	u32 flowid;
	u32 queue_count;
	bool force;

	if (!pskb_may_pull(skb, ETH_HLEN))
		return -EINVAL;
	eh = (struct ethhdr *)(skb->data);

	flowid = brcmf_flowring_lookup(flow, eh->h_dest, skb->priority, ifidx);
	if (flowid == BRCMF_FLOWRING_INVALID_ID) {
		flowid = brcmf_msgbuf_flowring_create(msgbuf, ifidx, skb);
		if (flowid != BRCMF_FLOWRING_INVALID_ID &&
		    flowid < msgbuf->max_flowrings)
			return 0;

		flowid = brcmf_flowring_lookup(flow, eh->h_dest,
					       skb->priority, ifidx);
		if (flowid == BRCMF_FLOWRING_INVALID_ID ||
		    flowid >= msgbuf->max_flowrings)
			return -ENOMEM;
	}
	if (flowid >= msgbuf->max_flowrings)
		return -ENOMEM;
	queue_count = brcmf_flowring_enqueue(flow, flowid, skb);
	if (!queue_count)
		return -ENODEV;
	force = (queue_count % BRCMF_MSGBUF_TRICKLE_TXWORKER_THRS) == 0;
	brcmf_msgbuf_schedule_txdata(msgbuf, flowid, force);

	return 0;
}


static void
brcmf_msgbuf_configure_addr_mode(struct brcmf_pub *drvr, int ifidx,
				 enum proto_addr_mode addr_mode)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;

	brcmf_flowring_configure_addr_mode(msgbuf->flow, ifidx, addr_mode);
}


static void
brcmf_msgbuf_delete_peer(struct brcmf_pub *drvr, int ifidx, u8 peer[ETH_ALEN])
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;

	brcmf_flowring_delete_peer(msgbuf->flow, ifidx, peer);
}


static void
brcmf_msgbuf_add_tdls_peer(struct brcmf_pub *drvr, int ifidx, u8 peer[ETH_ALEN])
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;

	brcmf_flowring_add_tdls_peer(msgbuf->flow, ifidx, peer);
}


static void
brcmf_msgbuf_process_ioctl_complete(struct brcmf_msgbuf *msgbuf, void *buf)
{
	struct msgbuf_ioctl_resp_hdr *ioctl_resp;
	struct sk_buff *skb;
	u16 resp_len;
	u16 trans_id;
	bool taken;

	ioctl_resp = (struct msgbuf_ioctl_resp_hdr *)buf;
	resp_len = le16_to_cpu(ioctl_resp->resp_len);
	trans_id = le16_to_cpu(ioctl_resp->trans_id);

	/* Take the buffer back now: a waiter that timed out never will. */
	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids,
					le32_to_cpu(ioctl_resp->msg.request_id),
					0, resp_len, BRCMF_MSGBUF_RX_KIND_IOCTL,
					&taken);
	if (!taken)
		return;

	if (trans_id != READ_ONCE(msgbuf->reqid) ||
	    brcmf_msgbuf_ctl_completed(msgbuf)) {
		brcmf_dbg(MSGBUF,
			  "Ignoring stale ioctl response trans_id=%u expected=%u\n",
			  trans_id, READ_ONCE(msgbuf->reqid));
		brcmu_pkt_buf_free_skb(skb);
		goto refill;
	}

	msgbuf->ioctl_resp_status =
			(s16)le16_to_cpu(ioctl_resp->compl_hdr.status);
	msgbuf->ioctl_resp_ret_len = resp_len;
	brcmu_pkt_buf_free_skb(xchg(&msgbuf->ioctl_resp, skb));

	brcmf_msgbuf_ioctl_resp_wake(msgbuf);

refill:
	if (msgbuf->cur_ioctlrespbuf)
		msgbuf->cur_ioctlrespbuf--;
	brcmf_msgbuf_rxbuf_ioctlresp_post(msgbuf);
}


/* Firmware-reported completion status of AWDL data frames. brcmfmac never
 * looks at tx_status; it is the WLFC_CTL_PKTFLAG_* fate of the frame
 * (0 acked, 4 sent-no-ack i.e. multicast on air, 7 dropped by the firmware).
 * Observed: awdl0 multicast completes ~1:3 sent:dropped, template or not.
 * Logged for every frame queued on a non-primary flowring. 2000/s so a
 * 200-frame burst at 1000/s is logged in full and in order -- the sequence
 * of fates is the measurement.
 */
static DEFINE_RATELIMIT_STATE(brcmf_awdl_txs_rs, HZ, 2000);

static void
brcmf_msgbuf_process_txstatus(struct brcmf_msgbuf *msgbuf, void *buf)
{
	struct brcmf_commonring *commonring;
	struct msgbuf_tx_status *tx_status;
	struct brcmf_if *ifp;
	u32 idx;
	struct sk_buff *skb;
	u16 flow_ring_id;
	u16 flowid;
	u8 ring_ifidx;

	tx_status = (struct msgbuf_tx_status *)buf;
	idx = le32_to_cpu(tx_status->msg.request_id) - 1;
	flow_ring_id = le16_to_cpu(tx_status->compl_hdr.flow_ring_id);
	skb = brcmf_msgbuf_get_pktid(msgbuf->tx_pktids, idx);
	if (!skb)
		return;

	if (!brcmf_msgbuf_get_flowid(msgbuf, flow_ring_id, &flowid)) {
		brcmf_txfinalize(brcmf_get_ifp(msgbuf->drvr, tx_status->msg.ifidx),
				 skb, false);
		return;
	}

	set_bit(flowid, msgbuf->txstatus_done_map);
	commonring = msgbuf->flowrings[flowid];
	/* brcmf_msgbuf_delete_flowring() zeroes the count when it stops
	 * waiting, and the firmware completes those frames later, when it
	 * flushes the ring. Don't let them take the count below zero: a
	 * negative count outlives the ring, and the next delete on this
	 * flowid then waits out its full timeout.
	 */
	atomic_dec_if_positive(&commonring->outstanding_tx);

	ifp = brcmf_get_ifp(msgbuf->drvr, tx_status->msg.ifidx);
	/* Key on the flowring's ifidx, which the host assigned when it queued
	 * the frame, not on what the firmware echoes: repeated runs
	 * logged nothing for 1227 awdl0 frames each, and a completion
	 * echoed under ifidx 0 would have been invisible to both filters.
	 *
	 * The ring may already be gone: brcmf_msgbuf_delete_flowring() gives up
	 * on outstanding frames after ~75 ms and the firmware completes them
	 * (0x0006 EXPIRED) after the ring was freed -- awdl0's VO multicast
	 * never completes while the ring is open (observed as a NULL deref
	 * here on `awdl-if destroy`). The skb and its pktid are unaffected.
	 * Only the trace looks the ring up, under the ring's lock, so that a
	 * ring removed from another context is not read while it is freed.
	 */
	if (READ_ONCE(brcmf_awdl_trace)) {
		ring_ifidx = brcmf_msgbuf_flowring_ifidx(msgbuf, flowid);
		if (ring_ifidx && __ratelimit(&brcmf_awdl_txs_rs))
			pr_info("brcmfmac: awdl txstatus ring_ifidx=%u msg_ifidx=%u awdl=%d flow=%u status=%d tx_status=0x%04x meta=%u dst=%pM\n",
				ring_ifidx, tx_status->msg.ifidx,
				ifp ? ifp->is_awdl : -1, flowid,
				(int)(s16)le16_to_cpu(tx_status->compl_hdr.status),
				le16_to_cpu(tx_status->tx_status),
				le16_to_cpu(tx_status->metadata_len),
				skb->len >= ETH_ALEN ? skb->data : (u8 *)"\0\0\0\0\0\0");
	}

	brcmf_txfinalize(ifp, skb, true);
}


static u32 brcmf_msgbuf_rxbuf_data_post(struct brcmf_msgbuf *msgbuf, u32 count)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct brcmf_commonring *commonring;
	void *ret_ptr;
	u16 alloced;
	u32 pktlen;
	dma_addr_t physaddr;
	struct msgbuf_rx_bufpost *rx_bufpost;
	u64 address;
	u32 pktid;
	u32 i;

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_RXPOST_SUBMIT];
	ret_ptr = brcmf_commonring_reserve_for_write_multiple(commonring,
							      count,
							      &alloced);
	if (!ret_ptr) {
		brcmf_dbg(MSGBUF, "Failed to reserve space in commonring\n");
		return 0;
	}

	for (i = 0; i < alloced; i++) {
		rx_bufpost = (struct msgbuf_rx_bufpost *)ret_ptr;
		memset(rx_bufpost, 0, sizeof(*rx_bufpost));

		if (brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						&msgbuf->rx_data_pool,
						msgbuf->rx_metadata_offset,
						BRCMF_MSGBUF_RX_KIND_DATA,
						&physaddr, &pktid)) {
			bphy_err(drvr, "No PKTID available !!\n");
			brcmf_commonring_write_cancel(commonring, alloced - i);
			break;
		}

		pktlen = BRCMF_MSGBUF_MAX_PKT_SIZE;
		if (msgbuf->rx_metadata_offset) {
			address = (u64)physaddr;
			rx_bufpost->metadata_buf_len =
				cpu_to_le16(msgbuf->rx_metadata_offset);
			rx_bufpost->metadata_buf_addr.high_addr =
				cpu_to_le32(address >> 32);
			rx_bufpost->metadata_buf_addr.low_addr =
				cpu_to_le32(address & 0xffffffff);

			pktlen -= msgbuf->rx_metadata_offset;
			physaddr += msgbuf->rx_metadata_offset;
		}
		rx_bufpost->msg.msgtype = MSGBUF_TYPE_RXBUF_POST;
		rx_bufpost->msg.request_id = cpu_to_le32(pktid);

		address = (u64)physaddr;
		rx_bufpost->data_buf_len = cpu_to_le16((u16)pktlen);
		rx_bufpost->data_buf_addr.high_addr =
			cpu_to_le32(address >> 32);
		rx_bufpost->data_buf_addr.low_addr =
			cpu_to_le32(address & 0xffffffff);

		ret_ptr += brcmf_commonring_len_item(commonring);
	}

	if (i)
		brcmf_commonring_write_complete(commonring);

	return i;
}


static void
brcmf_msgbuf_rxbuf_data_fill(struct brcmf_msgbuf *msgbuf)
{
	u32 fillbufs;
	u32 retcount;

	fillbufs = msgbuf->max_rxbufpost - msgbuf->rxbufpost;

	while (fillbufs) {
		retcount = brcmf_msgbuf_rxbuf_data_post(msgbuf, fillbufs);
		if (!retcount)
			break;
		msgbuf->rxbufpost += retcount;
		fillbufs -= retcount;
	}
}


static void
brcmf_msgbuf_update_rxbufpost_count(struct brcmf_msgbuf *msgbuf, u16 rxcnt)
{
	if (msgbuf->rxbufpost < rxcnt) {
		bphy_err(msgbuf->drvr,
			 "rxbufpost underflow (rxbufpost=%u rxcnt=%u)\n",
			 msgbuf->rxbufpost, rxcnt);
		msgbuf->rxbufpost = 0;
	} else {
		msgbuf->rxbufpost -= rxcnt;
	}
	if (msgbuf->rxbufpost + BRCMF_MSGBUF_RXBUFPOST_THRESHOLD <=
	    msgbuf->max_rxbufpost)
		brcmf_msgbuf_rxbuf_data_fill(msgbuf);
}


static u32
brcmf_msgbuf_rxbuf_ctrl_post(struct brcmf_msgbuf *msgbuf, bool event_buf,
			     u32 count)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct brcmf_commonring *commonring;
	void *ret_ptr;
	u16 alloced;
	u32 pktlen;
	dma_addr_t physaddr;
	struct msgbuf_rx_ioctl_resp_or_event *rx_bufpost;
	u64 address;
	u32 pktid;
	u32 i;

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	brcmf_commonring_lock(commonring);
	ret_ptr = brcmf_commonring_reserve_for_write_multiple(commonring,
							      count,
							      &alloced);
	if (!ret_ptr) {
		bphy_err(drvr, "Failed to reserve space in commonring\n");
		brcmf_commonring_unlock(commonring);
		return 0;
	}

	for (i = 0; i < alloced; i++) {
		rx_bufpost = (struct msgbuf_rx_ioctl_resp_or_event *)ret_ptr;
		memset(rx_bufpost, 0, sizeof(*rx_bufpost));

		if (brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						&msgbuf->rx_ctl_pool, 0,
						event_buf ?
						BRCMF_MSGBUF_RX_KIND_EVENT :
						BRCMF_MSGBUF_RX_KIND_IOCTL,
						&physaddr, &pktid)) {
			bphy_err(drvr, "No PKTID available !!\n");
			brcmf_commonring_write_cancel(commonring, alloced - i);
			break;
		}
		pktlen = BRCMF_MSGBUF_MAX_CTL_PKT_SIZE;
		if (event_buf)
			rx_bufpost->msg.msgtype = MSGBUF_TYPE_EVENT_BUF_POST;
		else
			rx_bufpost->msg.msgtype =
				MSGBUF_TYPE_IOCTLRESP_BUF_POST;
		rx_bufpost->msg.request_id = cpu_to_le32(pktid);

		address = (u64)physaddr;
		rx_bufpost->host_buf_len = cpu_to_le16((u16)pktlen);
		rx_bufpost->host_buf_addr.high_addr =
			cpu_to_le32(address >> 32);
		rx_bufpost->host_buf_addr.low_addr =
			cpu_to_le32(address & 0xffffffff);

		ret_ptr += brcmf_commonring_len_item(commonring);
	}

	if (i)
		brcmf_commonring_write_complete(commonring);

	brcmf_commonring_unlock(commonring);

	return i;
}


static void brcmf_msgbuf_rxbuf_ioctlresp_post(struct brcmf_msgbuf *msgbuf)
{
	u32 count;

	count = msgbuf->max_ioctlrespbuf - msgbuf->cur_ioctlrespbuf;
	count = brcmf_msgbuf_rxbuf_ctrl_post(msgbuf, false, count);
	msgbuf->cur_ioctlrespbuf += count;
}


static void brcmf_msgbuf_rxbuf_event_post(struct brcmf_msgbuf *msgbuf)
{
	u32 count;

	count = msgbuf->max_eventbuf - msgbuf->cur_eventbuf;
	count = brcmf_msgbuf_rxbuf_ctrl_post(msgbuf, true, count);
	msgbuf->cur_eventbuf += count;
}


/*
 * A received frame is at least ETH_HLEN long: eth_type_trans() pulls that
 * header, and a monitor frame holds a 10-byte 802.11 header and the 4 bytes
 * brcmf_netif_mon_rx() trims. Drop and count a shorter one, and one the
 * firmware says is longer than the buffer it came in, which the copy cut.
 */
static bool brcmf_msgbuf_rx_len_ok(struct brcmf_if *ifp, struct sk_buff *skb,
				   u16 len)
{
	if (skb->len >= ETH_HLEN && skb->len == len)
		return true;

	ifp->ndev->stats.rx_errors++;
	ifp->ndev->stats.rx_length_errors++;
	if (net_ratelimit())
		netdev_warn(ifp->ndev, "dropped a received frame of %u bytes\n",
			    len);
	brcmu_pkt_buf_free_skb(skb);
	return false;
}


static void brcmf_msgbuf_process_event(struct brcmf_msgbuf *msgbuf, void *buf)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_rx_event *event;
	u32 idx;
	u16 buflen;
	bool taken;
	struct sk_buff *skb;
	struct brcmf_if *ifp;

	event = (struct msgbuf_rx_event *)buf;
	idx = le32_to_cpu(event->msg.request_id);
	buflen = le16_to_cpu(event->event_data_len);

	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids, idx,
					msgbuf->rx_dataoffset, buflen,
					BRCMF_MSGBUF_RX_KIND_EVENT, &taken);
	if (taken) {
		if (msgbuf->cur_eventbuf)
			msgbuf->cur_eventbuf--;
		brcmf_msgbuf_rxbuf_event_post(msgbuf);
	}

	if (!skb)
		return;

	ifp = brcmf_get_ifp(msgbuf->drvr, event->msg.ifidx);
	if (!ifp || !ifp->ndev) {
		bphy_err(drvr, "Received pkt for invalid ifidx %d\n",
			 event->msg.ifidx);
		goto exit;
	}
	if (!brcmf_msgbuf_rx_len_ok(ifp, skb, buflen))
		return;

	skb->protocol = eth_type_trans(skb, ifp->ndev);

	brcmf_fweh_process_skb(ifp->drvr, skb, 0, GFP_KERNEL);

exit:
	brcmu_pkt_buf_free_skb(skb);
}


static void
brcmf_msgbuf_process_rx_complete(struct brcmf_msgbuf *msgbuf, void *buf)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_rx_complete *rx_complete;
	struct sk_buff *skb;
	u16 data_offset;
	u16 buflen;
	u16 flags;
	u32 idx;
	bool taken;
	struct brcmf_if *ifp;

	rx_complete = (struct msgbuf_rx_complete *)buf;
	data_offset = le16_to_cpu(rx_complete->data_offset);
	buflen = le16_to_cpu(rx_complete->data_len);
	idx = le32_to_cpu(rx_complete->msg.request_id);
	flags = le16_to_cpu(rx_complete->flags);

	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids, idx,
					data_offset ?: msgbuf->rx_dataoffset,
					buflen, BRCMF_MSGBUF_RX_KIND_DATA,
					&taken);
	/*
	 * After the copy, so that the refill can post this buffer again. Also
	 * when the copy failed: the firmware no longer has the buffer.
	 */
	if (taken)
		brcmf_msgbuf_update_rxbufpost_count(msgbuf, 1);
	if (!skb)
		return;

	if ((flags & BRCMF_MSGBUF_PKT_FLAGS_FRAME_MASK) ==
	    BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_11) {
		ifp = msgbuf->drvr->mon_if;

		if (!ifp) {
			bphy_err(drvr, "Received unexpected monitor pkt\n");
			brcmu_pkt_buf_free_skb(skb);
			return;
		}
		if (!brcmf_msgbuf_rx_len_ok(ifp, skb, buflen))
			return;

		brcmf_netif_mon_rx(ifp, skb);
		return;
	}

	ifp = brcmf_get_ifp(msgbuf->drvr, rx_complete->msg.ifidx);
	if (!ifp || !ifp->ndev) {
		bphy_err(drvr, "Received pkt for invalid ifidx %d\n",
			 rx_complete->msg.ifidx);
		brcmu_pkt_buf_free_skb(skb);
		return;
	}
	if (!brcmf_msgbuf_rx_len_ok(ifp, skb, buflen))
		return;

	skb->protocol = brcmf_rx_eth_type_trans(ifp, skb);
	brcmf_netif_rx(ifp, skb);
}

static void brcmf_msgbuf_process_gen_status(struct brcmf_msgbuf *msgbuf,
					    void *buf)
{
	struct msgbuf_gen_status *gen_status = buf;
	struct brcmf_pub *drvr = msgbuf->drvr;
	int err;

	err = le16_to_cpu(gen_status->compl_hdr.status);
	if (err)
		bphy_err(drvr, "Firmware reported general error: %d\n", err);
}

static void brcmf_msgbuf_process_ring_status(struct brcmf_msgbuf *msgbuf,
					     void *buf)
{
	struct msgbuf_ring_status *ring_status = buf;
	struct brcmf_pub *drvr = msgbuf->drvr;
	int err;

	err = le16_to_cpu(ring_status->compl_hdr.status);
	if (err) {
		int ring = le16_to_cpu(ring_status->compl_hdr.flow_ring_id);

		bphy_err(drvr, "Firmware reported ring %d error: %d\n", ring,
			 err);
	}
}

static void
brcmf_msgbuf_process_flow_ring_create_response(struct brcmf_msgbuf *msgbuf,
					       void *buf)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_flowring_create_resp *flowring_create_resp;
	u16 status;
	u16 flowid;
	u16 flow_ring_id;

	flowring_create_resp = (struct msgbuf_flowring_create_resp *)buf;

	flow_ring_id = le16_to_cpu(flowring_create_resp->compl_hdr.flow_ring_id);
	status =  le16_to_cpu(flowring_create_resp->compl_hdr.status);

	if (!brcmf_msgbuf_get_flowid(msgbuf, flow_ring_id, &flowid))
		return;

	if (status) {
		bphy_err(drvr, "Flowring creation failed, code %d\n", status);
		brcmf_msgbuf_remove_flowring(msgbuf, flowid);
		return;
	}
	brcmf_dbg(MSGBUF, "Flowring %d Create response status %d\n", flowid,
		  status);

	brcmf_flowring_open(msgbuf->flow, flowid);

	brcmf_msgbuf_schedule_txdata(msgbuf, flowid, true);
}


static void
brcmf_msgbuf_process_flow_ring_delete_response(struct brcmf_msgbuf *msgbuf,
					       void *buf)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_flowring_delete_resp *flowring_delete_resp;
	u16 status;
	u16 flowid;
	u16 flow_ring_id;

	flowring_delete_resp = (struct msgbuf_flowring_delete_resp *)buf;

	flow_ring_id = le16_to_cpu(flowring_delete_resp->compl_hdr.flow_ring_id);
	status =  le16_to_cpu(flowring_delete_resp->compl_hdr.status);

	if (!brcmf_msgbuf_get_flowid(msgbuf, flow_ring_id, &flowid))
		return;

	if (status) {
		/*
		 * The firmware kept the ring, so it may still read it: drop
		 * only the host side, leave its DMA buffer allocated, and
		 * quarantine the flowid until a successful delete or detach.
		 */
		bphy_err(drvr, "Flowring deletion failed, code %d\n", status);
		brcmf_msgbuf_quarantine_flowring(msgbuf, flowid);
		return;
	}
	brcmf_dbg(MSGBUF, "Flowring %d Delete response status %d\n", flowid,
		  status);

	brcmf_msgbuf_remove_flowring(msgbuf, flowid);
}


static void brcmf_msgbuf_process_d2h_mailbox_data(struct brcmf_msgbuf *msgbuf,
						  void *buf)
{
	struct msgbuf_d2h_mailbox_data *d2h_mb_data = buf;
	struct brcmf_pub *drvr = msgbuf->drvr;

	brcmf_bus_d2h_mb_rx(drvr->bus_if, le32_to_cpu(d2h_mb_data->data));
}


static void brcmf_msgbuf_process_msgtype(struct brcmf_msgbuf *msgbuf, void *buf)
{
	struct brcmf_pub *drvr = msgbuf->drvr;
	struct msgbuf_common_hdr *msg;

	msg = (struct msgbuf_common_hdr *)buf;
	switch (msg->msgtype) {
	case MSGBUF_TYPE_GEN_STATUS:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_GEN_STATUS\n");
		brcmf_msgbuf_process_gen_status(msgbuf, buf);
		break;
	case MSGBUF_TYPE_RING_STATUS:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_RING_STATUS\n");
		brcmf_msgbuf_process_ring_status(msgbuf, buf);
		break;
	case MSGBUF_TYPE_FLOW_RING_CREATE_CMPLT:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_FLOW_RING_CREATE_CMPLT\n");
		brcmf_msgbuf_process_flow_ring_create_response(msgbuf, buf);
		break;
	case MSGBUF_TYPE_FLOW_RING_DELETE_CMPLT:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_FLOW_RING_DELETE_CMPLT\n");
		brcmf_msgbuf_process_flow_ring_delete_response(msgbuf, buf);
		break;
	case MSGBUF_TYPE_IOCTLPTR_REQ_ACK:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_IOCTLPTR_REQ_ACK\n");
		break;
	case MSGBUF_TYPE_IOCTL_CMPLT:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_IOCTL_CMPLT\n");
		brcmf_msgbuf_process_ioctl_complete(msgbuf, buf);
		break;
	case MSGBUF_TYPE_WL_EVENT:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_WL_EVENT\n");
		brcmf_msgbuf_process_event(msgbuf, buf);
		break;
	case MSGBUF_TYPE_TX_STATUS:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_TX_STATUS\n");
		brcmf_msgbuf_process_txstatus(msgbuf, buf);
		break;
	case MSGBUF_TYPE_RX_CMPLT:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_RX_CMPLT\n");
		brcmf_msgbuf_process_rx_complete(msgbuf, buf);
		break;
	case MSGBUF_TYPE_D2H_MAILBOX_DATA:
		brcmf_dbg(MSGBUF, "MSGBUF_TYPE_D2H_MAILBOX_DATA\n");
		brcmf_msgbuf_process_d2h_mailbox_data(msgbuf, buf);
		break;
	default:
		bphy_err(drvr, "Unsupported msgtype %d\n", msg->msgtype);
		break;
	}
}


static void brcmf_msgbuf_process_rx(struct brcmf_msgbuf *msgbuf,
				    struct brcmf_commonring *commonring)
{
	void *buf;
	u16 count;
	u16 processed;

again:
	buf = brcmf_commonring_get_read_ptr(commonring, &count);
	if (buf == NULL)
		return;

	processed = 0;
	while (count) {
		brcmf_msgbuf_process_msgtype(msgbuf,
					     buf + msgbuf->rx_dataoffset);
		buf += brcmf_commonring_len_item(commonring);
		processed++;
		if (processed == BRCMF_MSGBUF_UPDATE_RX_PTR_THRS) {
			brcmf_commonring_read_complete(commonring, processed);
			processed = 0;
		}
		count--;
	}
	if (processed)
		brcmf_commonring_read_complete(commonring, processed);

	if (commonring->r_ptr == 0)
		goto again;
}


int brcmf_proto_msgbuf_rx_trigger(struct device *dev)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(dev);
	struct brcmf_pub *drvr = bus_if->drvr;
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct brcmf_commonring *commonring;
	void *buf;
	u32 flowid;
	int qlen;

	buf = msgbuf->commonrings[BRCMF_D2H_MSGRING_RX_COMPLETE];
	brcmf_msgbuf_process_rx(msgbuf, buf);
	buf = msgbuf->commonrings[BRCMF_D2H_MSGRING_TX_COMPLETE];
	brcmf_msgbuf_process_rx(msgbuf, buf);
	buf = msgbuf->commonrings[BRCMF_D2H_MSGRING_CONTROL_COMPLETE];
	brcmf_msgbuf_process_rx(msgbuf, buf);

	for_each_set_bit(flowid, msgbuf->txstatus_done_map,
			 msgbuf->max_flowrings) {
		clear_bit(flowid, msgbuf->txstatus_done_map);
		commonring = msgbuf->flowrings[flowid];
		qlen = brcmf_flowring_qlen(msgbuf->flow, flowid);
		if ((qlen > BRCMF_MSGBUF_TRICKLE_TXWORKER_THRS) ||
		    ((qlen) && (atomic_read(&commonring->outstanding_tx) <
				BRCMF_MSGBUF_TRICKLE_TXWORKER_THRS)))
			brcmf_msgbuf_schedule_txdata(msgbuf, flowid, true);
	}

	return 0;
}


void brcmf_msgbuf_delete_flowring(struct brcmf_pub *drvr, u16 flowid)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct msgbuf_tx_flowring_delete_req *delete;
	struct brcmf_commonring *commonring;
	struct brcmf_commonring *commonring_del;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_flowring_ring *closing_ring;
	unsigned long flags;
	void *ret_ptr;
	u8 ifidx = BRCMF_FLOWRING_INVALID_IFIDX;
	int err;
	int retry = BRCMF_MAX_TXSTATUS_WAIT_RETRIES;

	if (flowid >= msgbuf->max_flowrings)
		return;

	commonring_del = msgbuf->flowrings[flowid];

	/*
	 * A flowring that was never configured has an uninitialized commonring
	 * lock, no coherent DMA buffer, and no ring in firmware. Delete the
	 * host state directly without touching the lock or firmware.
	 */
	if (!commonring_del->inited) {
		brcmf_flowring_delete(flow, flowid);
		return;
	}

	/* make sure it is not in txflow */
	brcmf_commonring_lock(commonring_del);
	if (!brcmf_flowring_set_closing(flow, flowid)) {
		brcmf_commonring_unlock(commonring_del);
		return;
	}
	if (!commonring_del->buf_addr) {
		brcmf_flowring_delete(flow, flowid);
		brcmf_commonring_unlock(commonring_del);
		return;
	}
	spin_lock_irqsave(&flow->block_lock, flags);
	closing_ring = flow->rings[flowid];
	spin_unlock_irqrestore(&flow->block_lock, flags);
	brcmf_commonring_unlock(commonring_del);
	if (!closing_ring)
		return;

	/* wait for commonring txflow finished */
	while (retry && atomic_read(&commonring_del->outstanding_tx)) {
		usleep_range(5000, 10000);
		retry--;
	}
	if (!retry) {
		/* Expected when the peer is gone (disconnect, suspend): the
		 * firmware completes these frames only when it flushes the
		 * ring for the delete request below.
		 */
		brcmf_dbg(MSGBUF, "flowring %u: %d tx outstanding, deleting it anyway\n",
			  flowid, atomic_read(&commonring_del->outstanding_tx));
		atomic_set(&commonring_del->outstanding_tx, 0);
	}

	/* no need to submit if firmware can not be reached */
	if (drvr->bus_if->state != BRCMF_BUS_UP) {
		dma_addr_t dma_handle = 0;
		void *dma_buf = NULL;
		u32 dma_sz;

		brcmf_dbg(MSGBUF, "bus down, flowring will be removed\n");
		brcmf_commonring_lock(commonring_del);
		if (brcmf_msgbuf_flowring_is_closing(flow, flowid,
						     closing_ring, NULL)) {
			dma_buf = commonring_del->buf_addr;
			commonring_del->buf_addr = NULL;
			dma_handle = msgbuf->flowring_dma_handle[flowid];
			msgbuf->flowring_dma_handle[flowid] = 0;
			brcmf_flowring_delete(flow, flowid);
			brcmf_flowring_unquarantine(flow, flowid);
		}
		brcmf_commonring_unlock(commonring_del);
		if (dma_buf) {
			dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM *
				 BRCMF_H2D_TXFLOWRING_ITEMSIZE;
			dma_free_coherent(msgbuf->drvr->bus_if->dev, dma_sz,
					  dma_buf, dma_handle);
		}
		return;
	}

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	brcmf_commonring_lock(commonring);
	brcmf_commonring_lock(commonring_del);
	if (!commonring_del->buf_addr ||
	    !brcmf_msgbuf_flowring_is_closing(flow, flowid, closing_ring,
					      &ifidx) ||
	    ifidx == BRCMF_FLOWRING_INVALID_IFIDX) {
		brcmf_commonring_unlock(commonring_del);
		brcmf_commonring_unlock(commonring);
		return;
	}
	ret_ptr = brcmf_commonring_reserve_for_write(commonring);
	if (!ret_ptr) {
		brcmf_commonring_unlock(commonring_del);
		brcmf_commonring_unlock(commonring);
		bphy_err(drvr, "FW unaware, flowring will be quarantined !!\n");
		brcmf_msgbuf_quarantine_flowring_if_match(msgbuf, flowid,
							  closing_ring);
		return;
	}
	brcmf_commonring_unlock(commonring_del);

	delete = (struct msgbuf_tx_flowring_delete_req *)ret_ptr;

	delete->msg.msgtype = MSGBUF_TYPE_FLOW_RING_DELETE;
	delete->msg.ifidx = ifidx;
	delete->msg.request_id = 0;

	delete->flow_ring_id = cpu_to_le16(flowid +
					   BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
	delete->reason = 0;

	brcmf_dbg(MSGBUF, "Send Flow Delete Req flow ID %d, ifindex %d\n",
		  flowid, ifidx);

	err = brcmf_commonring_write_complete(commonring);
	brcmf_commonring_unlock(commonring);
	if (err) {
		bphy_err(drvr, "Failed to submit RING_DELETE, flowring will be quarantined\n");
		brcmf_msgbuf_quarantine_flowring_if_match(msgbuf, flowid,
							  closing_ring);
	}
}


int brcmf_msgbuf_h2d_mb_write(struct brcmf_pub *drvr, u32 data)
{
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct brcmf_commonring *commonring;
	struct msgbuf_h2d_mailbox_data *request;
	void *ret_ptr;
	int err;

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	brcmf_commonring_lock(commonring);
	ret_ptr = brcmf_commonring_reserve_for_write(commonring);
	if (!ret_ptr) {
		bphy_err(drvr, "Failed to reserve space in commonring\n");
		brcmf_commonring_unlock(commonring);
		return -ENOMEM;
	}

	request = (struct msgbuf_h2d_mailbox_data *)ret_ptr;
	request->msg.msgtype = MSGBUF_TYPE_H2D_MAILBOX_DATA;
	request->msg.ifidx = -1;
	request->msg.flags = 0;
	request->msg.request_id = 0;
	request->data = cpu_to_le32(data);

	err = brcmf_commonring_write_complete(commonring);
	brcmf_commonring_unlock(commonring);

	return err;
}


#ifdef DEBUG
static int brcmf_msgbuf_stats_read(struct seq_file *seq, void *data)
{
	struct brcmf_bus *bus_if = dev_get_drvdata(seq->private);
	struct brcmf_pub *drvr = bus_if->drvr;
	struct brcmf_msgbuf *msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
	struct brcmf_commonring *commonring;
	u16 i;
	struct brcmf_flowring_ring *ring;
	struct brcmf_flowring_hash *hash;

	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_CONTROL_SUBMIT];
	seq_printf(seq, "h2d_ctl_submit: rp %4u, wp %4u, depth %4u\n",
		   commonring->r_ptr, commonring->w_ptr, commonring->depth);
	commonring = msgbuf->commonrings[BRCMF_H2D_MSGRING_RXPOST_SUBMIT];
	seq_printf(seq, "h2d_rx_submit:  rp %4u, wp %4u, depth %4u\n",
		   commonring->r_ptr, commonring->w_ptr, commonring->depth);
	commonring = msgbuf->commonrings[BRCMF_D2H_MSGRING_CONTROL_COMPLETE];
	seq_printf(seq, "d2h_ctl_cmplt:  rp %4u, wp %4u, depth %4u\n",
		   commonring->r_ptr, commonring->w_ptr, commonring->depth);
	commonring = msgbuf->commonrings[BRCMF_D2H_MSGRING_TX_COMPLETE];
	seq_printf(seq, "d2h_tx_cmplt:   rp %4u, wp %4u, depth %4u\n",
		   commonring->r_ptr, commonring->w_ptr, commonring->depth);
	commonring = msgbuf->commonrings[BRCMF_D2H_MSGRING_RX_COMPLETE];
	seq_printf(seq, "d2h_rx_cmplt:   rp %4u, wp %4u, depth %4u\n",
		   commonring->r_ptr, commonring->w_ptr, commonring->depth);

	seq_printf(seq, "\nh2d_flowrings: depth %u\n",
		   BRCMF_H2D_TXFLOWRING_MAX_ITEM);
	seq_puts(seq, "Active flowrings:\n");
	for (i = 0; i < msgbuf->flow->nrofrings; i++) {
		unsigned long flags;
		enum ring_status status;
		u32 qlen;
		bool blocked;
		u8 ifidx, fifo;
		u8 mac[ETH_ALEN];

		spin_lock_irqsave(&msgbuf->flow->block_lock, flags);
		ring = msgbuf->flow->rings[i];
		if (!ring) {
			spin_unlock_irqrestore(&msgbuf->flow->block_lock, flags);
			continue;
		}
		hash = &msgbuf->flow->hash[ring->hash_id];
		status = ring->status;
		qlen = skb_queue_len(&ring->skblist);
		blocked = ring->blocked;
		ifidx = hash->ifidx;
		fifo = hash->fifo;
		memcpy(mac, hash->mac, ETH_ALEN);
		spin_unlock_irqrestore(&msgbuf->flow->block_lock, flags);

		if (status != RING_OPEN) {
			/* A ring the firmware has not acknowledged holds every
			 * frame queued to it, invisibly, while tx_packets
			 * advances. Show it rather than skip it.
			 */
			seq_printf(seq, "id %3u: status %d (not open), qlen %4u\n"
					"        ifidx %u, fifo %u, da %pM\n",
					i, status, qlen, ifidx, fifo, mac);
			continue;
		}
		commonring = msgbuf->flowrings[i];
		seq_printf(seq, "id %3u: rp %4u, wp %4u, qlen %4u, blocked %u, outstanding_tx %d\n"
				"        ifidx %u, fifo %u, da %pM\n",
				i, commonring->r_ptr, commonring->w_ptr,
				qlen, blocked,
				atomic_read(&commonring->outstanding_tx),
				ifidx, fifo, mac);
	}

	return 0;
}
#else
static int brcmf_msgbuf_stats_read(struct seq_file *seq, void *data)
{
	return 0;
}
#endif

static void brcmf_msgbuf_debugfs_create(struct brcmf_pub *drvr)
{
	brcmf_debugfs_add_entry(drvr, "msgbuf_stats", brcmf_msgbuf_stats_read);
}

int brcmf_proto_msgbuf_attach(struct brcmf_pub *drvr)
{
	struct brcmf_bus_msgbuf *if_msgbuf;
	struct brcmf_msgbuf *msgbuf;
	u64 address;
	u32 count;

	if_msgbuf = drvr->bus_if->msgbuf;

	if (if_msgbuf->max_flowrings >= BRCMF_FLOWRING_HASHSIZE) {
		bphy_err(drvr, "driver not configured for this many flowrings %d\n",
			 if_msgbuf->max_flowrings);
		if_msgbuf->max_flowrings = BRCMF_FLOWRING_HASHSIZE - 1;
	}

	msgbuf = kzalloc_obj(*msgbuf);
	if (!msgbuf)
		goto fail;

	msgbuf->txflow_wq = create_singlethread_workqueue("msgbuf_txflow");
	if (msgbuf->txflow_wq == NULL) {
		bphy_err(drvr, "workqueue creation failed\n");
		goto fail;
	}
	INIT_WORK(&msgbuf->txflow_work, brcmf_msgbuf_txflow_worker);
	count = BITS_TO_LONGS(if_msgbuf->max_flowrings);
	count = count * sizeof(unsigned long);
	msgbuf->flow_map = kzalloc(count, GFP_KERNEL);
	if (!msgbuf->flow_map)
		goto fail;

	msgbuf->txstatus_done_map = kzalloc(count, GFP_KERNEL);
	if (!msgbuf->txstatus_done_map)
		goto fail;

	msgbuf->drvr = drvr;
	msgbuf->ioctbuf = dma_alloc_coherent(drvr->bus_if->dev,
					     BRCMF_TX_IOCTL_MAX_MSG_SIZE,
					     &msgbuf->ioctbuf_handle,
					     GFP_KERNEL);
	if (!msgbuf->ioctbuf)
		goto fail;
	address = (u64)msgbuf->ioctbuf_handle;
	msgbuf->ioctbuf_phys_hi = address >> 32;
	msgbuf->ioctbuf_phys_lo = address & 0xffffffff;

	drvr->proto->hdrpull = brcmf_msgbuf_hdrpull;
	drvr->proto->query_dcmd = brcmf_msgbuf_query_dcmd;
	drvr->proto->query_dcmd_len = brcmf_msgbuf_query_dcmd_len;
	drvr->proto->set_dcmd = brcmf_msgbuf_set_dcmd;
	drvr->proto->tx_queue_data = brcmf_msgbuf_tx_queue_data;
	drvr->proto->configure_addr_mode = brcmf_msgbuf_configure_addr_mode;
	drvr->proto->delete_peer = brcmf_msgbuf_delete_peer;
	drvr->proto->add_tdls_peer = brcmf_msgbuf_add_tdls_peer;
	drvr->proto->rxreorder = brcmf_msgbuf_rxreorder;
	drvr->proto->debugfs_create = brcmf_msgbuf_debugfs_create;
	drvr->proto->pd = msgbuf;

	init_waitqueue_head(&msgbuf->ioctl_resp_wait);

	msgbuf->commonrings =
		(struct brcmf_commonring **)if_msgbuf->commonrings;
	msgbuf->flowrings = (struct brcmf_commonring **)if_msgbuf->flowrings;
	msgbuf->max_flowrings = if_msgbuf->max_flowrings;
	for (count = 0; count < msgbuf->max_flowrings; count++)
		brcmf_msgbuf_init_flowring(msgbuf->flowrings[count]);
	msgbuf->flowring_dma_handle =
		kzalloc_objs(*msgbuf->flowring_dma_handle,
			     msgbuf->max_flowrings);
	if (!msgbuf->flowring_dma_handle)
		goto fail;

	msgbuf->rx_dataoffset = if_msgbuf->rx_dataoffset;
	msgbuf->max_rxbufpost = if_msgbuf->max_rxbufpost;

	msgbuf->max_ioctlrespbuf = BRCMF_MSGBUF_MAX_IOCTLRESPBUF_POST;
	msgbuf->max_eventbuf = BRCMF_MSGBUF_MAX_EVENTBUF_POST;

	msgbuf->tx_pktids = brcmf_msgbuf_init_pktids(NR_TX_PKTIDS,
						     DMA_TO_DEVICE);
	if (!msgbuf->tx_pktids)
		goto fail;
	/*
	 * Firmware can read buffers posted for receive (BCM4364, and the Apple
	 * BCM4378/4387/4388), so DMA_FROM_DEVICE would make them write-only on
	 * permission-enforcing IOMMUs. RX data, event and ioctl-response pools
	 * take this direction for both mapping and unmapping.
	 */
	msgbuf->rx_pktids = brcmf_msgbuf_init_pktids(NR_RX_PKTIDS,
						     DMA_BIDIRECTIONAL);
	if (!msgbuf->rx_pktids)
		goto fail;
	/* Every packet id can hold a frame being sent, as before. */
	if (brcmf_msgbuf_pool_init(drvr->bus_if->dev, &msgbuf->tx_pool,
				   NR_TX_PKTIDS, BRCMF_MSGBUF_MAX_PKT_SIZE,
				   msgbuf->tx_pktids->direction) ||
	    brcmf_msgbuf_pool_init(drvr->bus_if->dev, &msgbuf->rx_data_pool,
				   min_t(u32, msgbuf->max_rxbufpost,
					 NR_RX_PKTIDS),
				   BRCMF_MSGBUF_MAX_PKT_SIZE,
				   msgbuf->rx_pktids->direction) ||
	    brcmf_msgbuf_pool_init(drvr->bus_if->dev, &msgbuf->rx_ctl_pool,
				   msgbuf->max_ioctlrespbuf +
				   msgbuf->max_eventbuf,
				   BRCMF_MSGBUF_MAX_CTL_PKT_SIZE,
				   msgbuf->rx_pktids->direction))
		goto fail;

	msgbuf->flow = brcmf_flowring_attach(drvr->bus_if->dev,
					     if_msgbuf->max_flowrings);
	if (!msgbuf->flow)
		goto fail;


	brcmf_dbg(MSGBUF, "Feeding buffers, rx data %d, rx event %d, rx ioctl resp %d\n",
		  msgbuf->max_rxbufpost, msgbuf->max_eventbuf,
		  msgbuf->max_ioctlrespbuf);
	count = 0;
	do {
		brcmf_msgbuf_rxbuf_data_fill(msgbuf);
		if (msgbuf->max_rxbufpost != msgbuf->rxbufpost)
			msleep(10);
		else
			break;
		count++;
	} while (count < 10);
	brcmf_msgbuf_rxbuf_event_post(msgbuf);
	brcmf_msgbuf_rxbuf_ioctlresp_post(msgbuf);

	INIT_WORK(&msgbuf->flowring_work, brcmf_msgbuf_flowring_worker);
	spin_lock_init(&msgbuf->flowring_work_lock);
	INIT_LIST_HEAD(&msgbuf->work_queue);

	return 0;

fail:
	if (msgbuf) {
		if (msgbuf->txflow_wq)
			destroy_workqueue(msgbuf->txflow_wq);
		kfree(msgbuf->flow_map);
		kfree(msgbuf->txstatus_done_map);
		brcmf_msgbuf_release_pktids(msgbuf);
		kfree(msgbuf->flowring_dma_handle);
		if (msgbuf->ioctbuf)
			dma_free_coherent(drvr->bus_if->dev,
					  BRCMF_TX_IOCTL_MAX_MSG_SIZE,
					  msgbuf->ioctbuf,
					  msgbuf->ioctbuf_handle);
		kfree(msgbuf);
	}
	return -ENOMEM;
}


/* Called after stopping and draining ndo_start_xmit, while PCIe is still up.
 * IRQ completions may queue more work; workers leave it pending until resume.
 */
void brcmf_msgbuf_suspend(struct brcmf_pub *drvr)
{
	struct brcmf_msgbuf *msgbuf;

	if (!drvr || !drvr->proto || !drvr->proto->pd)
		return;
	msgbuf = drvr->proto->pd;

	WRITE_ONCE(msgbuf->tx_suspended, true);
	cancel_work_sync(&msgbuf->flowring_work);
	cancel_work_sync(&msgbuf->txflow_work);
}

void brcmf_msgbuf_resume(struct brcmf_pub *drvr)
{
	struct brcmf_msgbuf *msgbuf;

	if (!drvr || !drvr->proto || !drvr->proto->pd)
		return;
	msgbuf = drvr->proto->pd;

	WRITE_ONCE(msgbuf->tx_suspended, false);
	schedule_work(&msgbuf->flowring_work);
	queue_work(msgbuf->txflow_wq, &msgbuf->txflow_work);
}

void brcmf_proto_msgbuf_detach(struct brcmf_pub *drvr)
{
	struct brcmf_msgbuf *msgbuf;
	struct brcmf_msgbuf_work_item *work;

	brcmf_dbg(TRACE, "Enter\n");
	if (drvr->proto->pd) {
		msgbuf = (struct brcmf_msgbuf *)drvr->proto->pd;
		WRITE_ONCE(msgbuf->tx_suspended, true);
		cancel_work_sync(&msgbuf->flowring_work);
		cancel_work_sync(&msgbuf->txflow_work);
		if (msgbuf->txflow_wq)
			destroy_workqueue(msgbuf->txflow_wq);
		while (!list_empty(&msgbuf->work_queue)) {
			work = list_first_entry(&msgbuf->work_queue,
						struct brcmf_msgbuf_work_item,
						queue);
			list_del(&work->queue);
			kfree(work);
		}
		kfree(msgbuf->flow_map);
		kfree(msgbuf->txstatus_done_map);

		if (msgbuf->flow) {
			brcmf_flowring_detach(msgbuf->flow);
			msgbuf->flow = NULL;
		}
		/*
		 * After brcmf_bus_stop(), firmware can no longer DMA from any
		 * flowring buffer retained by a failed FLOW_RING_DELETE_CMPLT.
		 */
		if (msgbuf->flowrings && msgbuf->flowring_dma_handle) {
			u32 flowid;

			for (flowid = 0; flowid < msgbuf->max_flowrings;
			     flowid++) {
				if (msgbuf->flowrings[flowid] &&
				    msgbuf->flowrings[flowid]->buf_addr)
					brcmf_msgbuf_remove_flowring(msgbuf,
								     flowid);
			}
		}
		if (msgbuf->ioctbuf)
			dma_free_coherent(drvr->bus_if->dev,
					  BRCMF_TX_IOCTL_MAX_MSG_SIZE,
					  msgbuf->ioctbuf, msgbuf->ioctbuf_handle);
		brcmf_msgbuf_release_pktids(msgbuf);
		kfree(msgbuf->flowring_dma_handle);
		kfree(msgbuf);
		drvr->proto->pd = NULL;
	}
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/platform_device.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <net/cfg80211.h>

struct brcmf_msgbuf_kunit_blocker {
	struct work_struct work;
	struct completion started;
	struct completion release;
};

static void brcmf_msgbuf_kunit_blocker_fn(struct work_struct *work)
{
	struct brcmf_msgbuf_kunit_blocker *b =
		container_of(work, struct brcmf_msgbuf_kunit_blocker, work);

	complete(&b->started);
	wait_for_completion_timeout(&b->release, msecs_to_jiffies(20));
}

static void brcmf_msgbuf_detach_stops_queued_txflow_before_free_test(struct kunit *test)
{
	struct brcmf_msgbuf_kunit_blocker blocker;
	struct brcmf_msgbuf_work_item *item;
	struct brcmf_proto proto = {};
	struct brcmf_pub *drvr;
	struct brcmf_msgbuf *msgbuf;

	drvr = kunit_kzalloc(test, sizeof(*drvr), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, drvr);
	drvr->proto = &proto;

	msgbuf = kzalloc_obj(*msgbuf, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf);
	msgbuf->drvr = drvr;
	msgbuf->max_flowrings = 8;
	msgbuf->flow_map = kzalloc_objs(unsigned long,
					BITS_TO_LONGS(msgbuf->max_flowrings),
					GFP_KERNEL);
	msgbuf->txstatus_done_map = kzalloc_objs(unsigned long,
						 BITS_TO_LONGS(msgbuf->max_flowrings),
						 GFP_KERNEL);
	msgbuf->txflow_wq = alloc_ordered_workqueue("brcmf_msgbuf_kunit", 0);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flow_map);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->txstatus_done_map);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->txflow_wq);

	INIT_WORK(&msgbuf->txflow_work, brcmf_msgbuf_txflow_worker);
	INIT_WORK(&msgbuf->flowring_work, brcmf_msgbuf_flowring_worker);
	INIT_LIST_HEAD(&msgbuf->work_queue);
	spin_lock_init(&msgbuf->flowring_work_lock);

	item = kzalloc_obj(*item, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, item);
	/*
	 * flowring_work runs via schedule_work() without a blocker, so it may start
	 * before detach() sets tx_suspended. An out-of-range flowid keeps
	 * brcmf_msgbuf_flowring_create_worker() from dereferencing the test's
	 * NULL flowrings/flow pointers if it wins the race.
	 */
	item->flowid = msgbuf->max_flowrings;
	list_add_tail(&item->queue, &msgbuf->work_queue);
	set_bit(0, msgbuf->flow_map);
	proto.pd = msgbuf;

	/*
	 * Hold txflow_wq busy so txflow_work is queued behind the blocker when
	 * brcmf_proto_msgbuf_detach() runs. Freeing flow_map before stopping
	 * txflow_wq would let drain_workqueue() run brcmf_msgbuf_txflow_worker()
	 * against the freed flow_map and NULL flowrings.
	 */
	init_completion(&blocker.started);
	init_completion(&blocker.release);
	INIT_WORK_ONSTACK(&blocker.work, brcmf_msgbuf_kunit_blocker_fn);
	queue_work(msgbuf->txflow_wq, &blocker.work);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&blocker.started,
						    msecs_to_jiffies(1000)),
			0UL);

	/*
	 * There are no flowrings here, so neither worker may touch them if it
	 * runs before brcmf_proto_msgbuf_detach() sets this itself.
	 */
	WRITE_ONCE(msgbuf->tx_suspended, true);
	queue_work(msgbuf->txflow_wq, &msgbuf->txflow_work);
	schedule_work(&msgbuf->flowring_work);

	brcmf_proto_msgbuf_detach(drvr);
	destroy_work_on_stack(&blocker.work);

	KUNIT_EXPECT_NULL(test, proto.pd);
}

static void brcmf_msgbuf_txflow_worker_skips_when_suspended_test(struct kunit *test)
{
	struct brcmf_msgbuf *msgbuf;
	unsigned long flow_map = BIT(0);

	msgbuf = kunit_kzalloc(test, sizeof(*msgbuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf);
	msgbuf->max_flowrings = 8;
	msgbuf->flow_map = &flow_map;
	WRITE_ONCE(msgbuf->tx_suspended, true);
	INIT_WORK(&msgbuf->txflow_work, brcmf_msgbuf_txflow_worker);

	/* Must return immediately without touching flow_map or NULL flowrings. */
	brcmf_msgbuf_txflow_worker(&msgbuf->txflow_work);
	KUNIT_EXPECT_EQ(test, flow_map, BIT(0));
}

struct brcmf_msgbuf_flowring_kunit_env {
	struct platform_device *pdev;
	struct wiphy wiphy;
	struct brcmf_bus bus_if;
	struct brcmf_proto proto;
	struct brcmf_pub drvr;
	struct brcmf_msgbuf *msgbuf;
	struct brcmf_commonring ctrl_ring;
	struct brcmf_commonring flow_rings[4];
	struct brcmf_commonring *commonring_ptrs[1];
	struct brcmf_commonring *flowring_ptrs[4];
	u8 ctrl_buf[512];
	unsigned int ring_bell_calls;
};

static int brcmf_msgbuf_kunit_ring_bell(void *ctx)
{
	struct brcmf_msgbuf_flowring_kunit_env *env = ctx;

	env->ring_bell_calls++;
	return 0;
}

static struct brcmf_msgbuf_flowring_kunit_env *
brcmf_msgbuf_flowring_kunit_setup(struct kunit *test, u16 nrofrings)
{
	struct brcmf_msgbuf_flowring_kunit_env *env;
	struct brcmf_msgbuf *msgbuf;
	u16 i;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);

	env->pdev = kunit_platform_device_alloc(test, "brcmf-msgbuf-kunit",
						PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, env->pdev), 0);
	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(&env->pdev->dev,
						     DMA_BIT_MASK(64)),
			0);

	env->bus_if.dev = &env->pdev->dev;
	env->bus_if.drvr = &env->drvr;
	env->bus_if.state = BRCMF_BUS_DOWN;
	env->drvr.bus_if = &env->bus_if;
	env->drvr.proto = &env->proto;
	env->drvr.wiphy = &env->wiphy;
	dev_set_drvdata(&env->pdev->dev, &env->bus_if);

	msgbuf = kunit_kzalloc(test, sizeof(*msgbuf), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf);
	msgbuf->drvr = &env->drvr;
	msgbuf->max_flowrings = nrofrings;
	msgbuf->flowring_dma_handle = kunit_kcalloc(test, nrofrings,
						    sizeof(*msgbuf->flowring_dma_handle),
						    GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flowring_dma_handle);

	env->commonring_ptrs[0] = &env->ctrl_ring;
	brcmf_commonring_config(&env->ctrl_ring, 8, 64, env->ctrl_buf);
	msgbuf->commonrings = env->commonring_ptrs;

	for (i = 0; i < nrofrings; i++) {
		env->flowring_ptrs[i] = &env->flow_rings[i];
		brcmf_commonring_register_cb(&env->flow_rings[i],
					     brcmf_msgbuf_kunit_ring_bell,
					     NULL, NULL, NULL, NULL, env);
		brcmf_msgbuf_init_flowring(&env->flow_rings[i]);
	}
	msgbuf->flowrings = env->flowring_ptrs;

	msgbuf->flow = brcmf_flowring_attach(&env->pdev->dev, nrofrings);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flow);
	INIT_WORK(&msgbuf->flowring_work, brcmf_msgbuf_flowring_worker);
	INIT_LIST_HEAD(&msgbuf->work_queue);
	spin_lock_init(&msgbuf->flowring_work_lock);

	env->proto.pd = msgbuf;
	env->msgbuf = msgbuf;
	return env;
}

static void brcmf_flowring_create_full_returns_invalid_id_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_flowring *flow = env->msgbuf->flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x02 };
	u8 mac2[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x03 };
	struct sk_buff *skb;
	struct ethhdr *eh;
	u32 id0, id1, id2;

	flow->addr_mode[0] = ADDR_DIRECT;
	id0 = brcmf_flowring_create(flow, mac0, 0, 0);
	id1 = brcmf_flowring_create(flow, mac1, 0, 0);
	id2 = brcmf_flowring_create(flow, mac2, 0, 0);

	KUNIT_EXPECT_EQ(test, id0, 0U);
	KUNIT_EXPECT_EQ(test, id1, 1U);
	KUNIT_EXPECT_EQ(test, id2, BRCMF_FLOWRING_INVALID_ID);

	skb = alloc_skb(sizeof(*eh) + 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	eh = skb_put_zero(skb, sizeof(*eh));
	ether_addr_copy(eh->h_dest, mac2);
	KUNIT_EXPECT_EQ(test,
			brcmf_msgbuf_flowring_create(env->msgbuf, 0, skb),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_TRUE(test, list_empty(&env->msgbuf->work_queue));
	kfree_skb(skb);

	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_remove_flowring_idempotent_and_null_safe_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x10 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x11 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle = 0;
	void *buf;

	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 1U);

	buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	msgbuf->flowring_dma_handle[0] = handle;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf);

	/* First remove frees coherent DMA and clears pointers. */
	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], (dma_addr_t)0);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);

	/* Repeated remove must not double-free or pass NULL to dma_free_coherent. */
	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[0]->buf_addr);

	/* Uninitialized ring (inited == false, buf_addr == NULL) must not lock or free. */
	msgbuf->flowrings[1]->inited = false;
	brcmf_msgbuf_remove_flowring(msgbuf, 1);
	KUNIT_EXPECT_NULL(test, flow->rings[1]);
	KUNIT_EXPECT_FALSE(test, msgbuf->flowrings[1]->inited);

	/* Out-of-bounds flowid is safely ignored. */
	brcmf_msgbuf_remove_flowring(msgbuf, 99);

	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_delete_flowring_skips_uninit_and_unalloc_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 3);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x20 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x21 };
	u8 mac2[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x22 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle = 0;
	void *buf;

	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 1U);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac2, 0, 0), 2U);

	/*
	 * Ring 0: never configured (inited == false, buf_addr == NULL).
	 * Must delete without touching uninitialized commonring->lock or DMA.
	 */
	msgbuf->flowrings[0]->inited = false;
	env->bus_if.state = BRCMF_BUS_UP;
	brcmf_msgbuf_delete_flowring(&env->drvr, 0);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	/*
	 * Ring 1: previously initialized (reused flowid) but currently has
	 * buf_addr == NULL (create worker has not run yet). Must delete host
	 * state without sending FLOW_RING_DELETE or calling dma_free_coherent.
	 */
	brcmf_commonring_config(msgbuf->flowrings[1],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, NULL);
	brcmf_msgbuf_delete_flowring(&env->drvr, 1);
	KUNIT_EXPECT_NULL(test, flow->rings[1]);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	/*
	 * Ring 2: allocated with real DMA buffer, bus DOWN -> frees DMA once
	 * and removes host ring cleanly.
	 */
	buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	msgbuf->flowring_dma_handle[2] = handle;
	brcmf_commonring_config(msgbuf->flowrings[2],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf);
	env->bus_if.state = BRCMF_BUS_DOWN;
	brcmf_msgbuf_delete_flowring(&env->drvr, 2);
	KUNIT_EXPECT_NULL(test, flow->rings[2]);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[2]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[2], (dma_addr_t)0);

	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_delete_resp_error_keeps_dma_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct msgbuf_flowring_delete_resp resp = {};
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x30 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x31 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle = 0;
	void *buf;

	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	msgbuf->flowring_dma_handle[0] = handle;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf);

	resp.compl_hdr.flow_ring_id =
		cpu_to_le16(BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
	resp.compl_hdr.status = cpu_to_le16(1);

	brcmf_msgbuf_process_flow_ring_delete_response(msgbuf, &resp);

	/*
	 * The firmware refused the delete: the host ring goes, the DMA stays,
	 * and flowid 0 is quarantined so subsequent creates cannot reuse it.
	 */
	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_TRUE(test, test_bit(0, flow->quarantined));
	KUNIT_EXPECT_PTR_EQ(test, msgbuf->flowrings[0]->buf_addr, buf);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], handle);

	/* Next create skips quarantined flowid 0 and allocates flowid 1. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 1U);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0),
			BRCMF_FLOWRING_INVALID_ID);
	brcmf_flowring_delete(flow, 1);

	/* A late successful delete reclaims DMA and releases the quarantine. */
	resp.compl_hdr.status = 0;
	brcmf_msgbuf_process_flow_ring_delete_response(msgbuf, &resp);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_FALSE(test, test_bit(0, flow->quarantined));
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], (dma_addr_t)0);

	/* Once reclaimed, flowid 0 is available for allocation again. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	brcmf_flowring_delete(flow, 0);

	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_txflow_skips_uninit_and_null_buf_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;

	/* Ring 0: uninitialized. */
	msgbuf->flowrings[0]->inited = false;
	brcmf_msgbuf_txflow(msgbuf, 0);
	KUNIT_EXPECT_EQ(test, env->ring_bell_calls, 0U);

	/* Ring 1: initialized with depth > 0 but buf_addr == NULL. */
	brcmf_commonring_config(msgbuf->flowrings[1],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, NULL);
	brcmf_msgbuf_txflow(msgbuf, 1);
	KUNIT_EXPECT_EQ(test, env->ring_bell_calls, 0U);

	brcmf_flowring_detach(msgbuf->flow);
}

static void brcmf_flowring_create_enqueues_before_worker_delete_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_msgbuf_work_item *work;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x40 };
	struct sk_buff *skb, *skb2;
	struct ethhdr *eh;

	/* Hold flowring_work idle so we can inspect state before it runs. */
	WRITE_ONCE(msgbuf->tx_suspended, true);
	flow->addr_mode[0] = ADDR_DIRECT;

	skb = alloc_skb(sizeof(*eh) + 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	eh = skb_put_zero(skb, sizeof(*eh));
	ether_addr_copy(eh->h_dest, mac0);

	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_tx_queue_data(&env->drvr, 0, skb), 0);
	cancel_work_sync(&msgbuf->flowring_work);

	KUNIT_ASSERT_NOT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_EQ(test, skb_queue_len(&flow->rings[0]->skblist), 1U);

	/*
	 * Running the create worker against a down/missing interface deletes
	 * the ring and finalizes the queued skb cleanly.
	 */
	work = brcmf_msgbuf_dequeue_work(msgbuf);
	KUNIT_ASSERT_NOT_NULL(test, work);
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, work),
			BRCMF_FLOWRING_INVALID_ID);
	kfree(work);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);

	/* Late enqueue onto the deleted ring must fail safely without deref. */
	skb2 = alloc_skb(sizeof(*eh) + 16, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb2);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_enqueue(flow, 0, skb2), 0U);
	kfree_skb(skb2);

	brcmf_flowring_detach(flow);
}

static void brcmf_flowring_closing_dedup_and_deleted_worker_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_msgbuf_work_item work = {};
	struct net_device *ndev;
	struct brcmf_if ifp = {};
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x41 };
	struct sk_buff *skb;

	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	/* Duplicate create for the same key must not allocate a second slot. */
	KUNIT_EXPECT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NULL(test, flow->rings[1]);

	/* Closing rings refuse late opens and late enqueues. */
	KUNIT_EXPECT_TRUE(test, brcmf_flowring_set_closing(flow, 0));
	brcmf_flowring_open(flow, 0);
	KUNIT_EXPECT_EQ(test, flow->rings[0]->status, RING_CLOSING);

	skb = alloc_skb(64, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_enqueue(flow, 0, skb), 0U);
	kfree_skb(skb);

	/* Delete ring and verify lookup/tid/ifidx/create_worker are NULL-safe. */
	brcmf_flowring_delete(flow, 0);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_tid(flow, 0),
			(u8)BRCMF_FLOWRING_INVALID_TID);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_ifidx_get(flow, 0),
			(u8)BRCMF_FLOWRING_INVALID_IFIDX);

	ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	netif_carrier_on(ndev);
	ifp.ndev = ndev;
	env->drvr.iflist[0] = &ifp;

	work.flowid = 0;
	work.ifidx = 0;
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	env->drvr.iflist[0] = NULL;
	free_netdev(ndev);
	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_delete_flowring_after_ring_gone_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x42 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle = 0;
	void *buf;

	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	msgbuf->flowring_dma_handle[0] = handle;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf);

	/* Delete host ring first; subsequent delete_flowring/delete_peer must not deref NULL. */
	brcmf_flowring_delete(flow, 0);
	env->bus_if.state = BRCMF_BUS_UP;
	brcmf_msgbuf_delete_flowring(&env->drvr, 0);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);
	brcmf_flowring_delete_peer(flow, 0, mac0);
	brcmf_flowring_configure_addr_mode(flow, 0, ADDR_INDIRECT);

	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	brcmf_flowring_detach(flow);
}

static unsigned int
brcmf_msgbuf_kunit_count_deletes(struct brcmf_msgbuf_flowring_kunit_env *env,
				 u16 flowid)
{
	unsigned int i, count = 0;

	for (i = 0; i < env->ctrl_ring.w_ptr; i++) {
		struct msgbuf_tx_flowring_delete_req *req =
			(void *)&env->ctrl_buf[i * env->ctrl_ring.item_len];

		if (req->msg.msgtype == MSGBUF_TYPE_FLOW_RING_DELETE &&
		    le16_to_cpu(req->flow_ring_id) ==
		    flowid + BRCMF_H2D_MSGRING_FLOWRING_IDSTART)
			count++;
	}
	return count;
}

/*
 * Open two rings of interface 0 and delete them as a link down does. @bell runs
 * when the delete of ring 0 is submitted. It stands for what another thread did
 * while that delete waited for outstanding frames.
 */
static struct brcmf_msgbuf_flowring_kunit_env *
brcmf_msgbuf_kunit_delete_two(struct kunit *test, int (*bell)(void *ctx))
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	u8 peer[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x50 };
	static const u8 prio[2] = { 0, 6 };
	void *buf;
	u32 i;

	env->bus_if.state = BRCMF_BUS_UP;
	brcmf_commonring_register_cb(&env->ctrl_ring, bell, NULL, NULL, NULL,
				     NULL, env);
	flow->addr_mode[0] = ADDR_INDIRECT;
	flow->addr_mode[1] = ADDR_DIRECT;
	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, peer, prio[i], 0), i);
		buf = dma_alloc_coherent(&env->pdev->dev, dma_sz,
					 &msgbuf->flowring_dma_handle[i],
					 GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, buf);
		brcmf_commonring_config(msgbuf->flowrings[i],
					BRCMF_H2D_TXFLOWRING_MAX_ITEM,
					BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf);
		brcmf_flowring_open(flow, i);
	}

	brcmf_flowring_delete_peer(flow, 0, peer);
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_kunit_count_deletes(env, 0), 1U);
	return env;
}

static int brcmf_msgbuf_kunit_bell_close_ring1(void *ctx)
{
	struct brcmf_msgbuf_flowring_kunit_env *env = ctx;

	if (!env->ring_bell_calls++)
		brcmf_flowring_set_closing(env->msgbuf->flow, 1);
	return 0;
}

/* A ring that another thread is deleting must not be deleted twice. */
static void brcmf_flowring_concurrent_delete_once_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_kunit_delete_two(test,
					      brcmf_msgbuf_kunit_bell_close_ring1);

	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_kunit_count_deletes(env, 1), 0U);

	env->bus_if.state = BRCMF_BUS_DOWN;
	brcmf_flowring_detach(env->msgbuf->flow);
}

static int brcmf_msgbuf_kunit_bell_reuse_ring1(void *ctx)
{
	struct brcmf_msgbuf_flowring_kunit_env *env = ctx;
	struct brcmf_flowring *flow = env->msgbuf->flow;
	u8 other[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x51 };

	if (!env->ring_bell_calls++) {
		brcmf_flowring_delete(flow, 1);
		brcmf_flowring_open(flow, brcmf_flowring_create(flow, other, 0, 1));
	}
	return 0;
}

/* A ring id that another interface has reused must keep its ring. */
static void brcmf_flowring_delete_spares_reused_id_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_kunit_delete_two(test,
					      brcmf_msgbuf_kunit_bell_reuse_ring1);
	struct brcmf_flowring *flow = env->msgbuf->flow;

	KUNIT_EXPECT_EQ(test, brcmf_flowring_ifidx_get(flow, 1), 1);
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_kunit_count_deletes(env, 1), 0U);
	KUNIT_ASSERT_NOT_NULL(test, flow->rings[1]);
	KUNIT_EXPECT_EQ(test, flow->rings[1]->status, RING_OPEN);

	env->bus_if.state = BRCMF_BUS_DOWN;
	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_create_worker_closing_and_retained_dma_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_msgbuf_work_item work = {};
	struct msgbuf_flowring_delete_resp resp = {};
	struct net_device *ndev;
	struct brcmf_if ifp = {};
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x60 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x61 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t retained_handle = 0;
	void *retained_buf;

	ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	netif_carrier_on(ndev);
	ifp.ndev = ndev;
	env->drvr.iflist[0] = &ifp;
	flow->addr_mode[0] = ADDR_DIRECT;

	/* Closing ring must be rejected by tid lookup and create worker. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	KUNIT_ASSERT_TRUE(test, brcmf_flowring_set_closing(flow, 0));
	KUNIT_EXPECT_EQ(test, brcmf_flowring_tid(flow, 0),
			(u8)BRCMF_FLOWRING_INVALID_TID);
	work.flowid = 0;
	work.ifidx = 0;
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	/* Spurious failed-delete without DMA must not quarantine the flowid. */
	resp.compl_hdr.flow_ring_id =
		cpu_to_le16(BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
	resp.compl_hdr.status = cpu_to_le16(1);
	brcmf_msgbuf_process_flow_ring_delete_response(msgbuf, &resp);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_FALSE(test, test_bit(0, flow->quarantined));

	/* Pre-existing retained DMA buffer must not be overwritten or leaked. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 0U);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 1U);
	retained_buf = dma_alloc_coherent(&env->pdev->dev, dma_sz,
					  &retained_handle, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, retained_buf);
	msgbuf->flowring_dma_handle[1] = retained_handle;
	brcmf_commonring_config(msgbuf->flowrings[1],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, retained_buf);

	work.flowid = 1;
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_PTR_EQ(test, msgbuf->flowrings[1]->buf_addr, retained_buf);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[1], retained_handle);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	/*
	 * Normal create configures the pre-initialized flowring under lock,
	 * submits FLOW_RING_CREATE, and allows locked write_available in txflow.
	 */
	work.flowid = 0;
	brcmf_commonring_register_cb(&env->ctrl_ring, brcmf_msgbuf_kunit_ring_bell,
				     NULL, NULL, NULL, NULL, env);
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			0U);
	KUNIT_EXPECT_NOT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)1);
	brcmf_flowring_open(flow, 0);
	brcmf_msgbuf_txflow(msgbuf, 0);

	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	brcmf_msgbuf_remove_flowring(msgbuf, 1);
	env->drvr.iflist[0] = NULL;
	free_netdev(ndev);
	brcmf_flowring_detach(flow);
}

static int brcmf_msgbuf_kunit_ring_bell_fail(void *ctx)
{
	return -EIO;
}

static int brcmf_msgbuf_kunit_close_on_wptr(void *ctx)
{
	struct brcmf_msgbuf_flowring_kunit_env *env = ctx;

	brcmf_flowring_set_closing(env->msgbuf->flow, 0);
	return 0;
}

static void brcmf_msgbuf_create_worker_serializes_with_delete_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_msgbuf_work_item work = {};
	struct msgbuf_common_hdr *hdr0, *hdr1;
	struct net_device *ndev;
	struct brcmf_if ifp = {};
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x62 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x63 };

	ndev = alloc_netdev(0, "wlan%d", NET_NAME_ENUM, ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	netif_carrier_on(ndev);
	ifp.ndev = ndev;
	env->drvr.iflist[0] = &ifp;
	env->bus_if.state = BRCMF_BUS_UP;
	flow->addr_mode[0] = ADDR_DIRECT;

	/*
	 * Full CONTROL_SUBMIT ring: create must fail without ever publishing
	 * flowring->buf_addr, freeing DMA and deleting the host ring cleanly.
	 */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	env->ctrl_ring.r_ptr = 0;
	env->ctrl_ring.w_ptr = env->ctrl_ring.depth - 1;
	work.flowid = 0;
	work.ifidx = 0;
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], (dma_addr_t)0);

	/*
	 * Once create acquires CONTROL_SUBMIT and publishes buf_addr under
	 * flowring->lock, FLOW_RING_CREATE is enqueued before CONTROL_SUBMIT
	 * is released, so any concurrent delete enqueues FLOW_RING_DELETE
	 * strictly afterwards (never an unmatched delete on a freed flowid).
	 */
	brcmf_commonring_config(&env->ctrl_ring, 8, 64, env->ctrl_buf);
	brcmf_commonring_register_cb(&env->ctrl_ring,
				     brcmf_msgbuf_kunit_ring_bell,
				     NULL, NULL, NULL, NULL, env);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	brcmf_commonring_register_cb(msgbuf->flowrings[0],
				     brcmf_msgbuf_kunit_ring_bell,
				     NULL, NULL, NULL,
				     brcmf_msgbuf_kunit_close_on_wptr, env);
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			0U);
	KUNIT_EXPECT_NOT_NULL(test, msgbuf->flowrings[0]->buf_addr);
	KUNIT_ASSERT_EQ(test, env->ctrl_ring.w_ptr, (u16)1);

	brcmf_msgbuf_delete_flowring(&env->drvr, 0);
	KUNIT_ASSERT_EQ(test, env->ctrl_ring.w_ptr, (u16)2);
	hdr0 = (void *)&env->ctrl_buf[0 * env->ctrl_ring.item_len];
	hdr1 = (void *)&env->ctrl_buf[1 * env->ctrl_ring.item_len];
	KUNIT_EXPECT_EQ(test, hdr0->msgtype, (u8)MSGBUF_TYPE_FLOW_RING_CREATE);
	KUNIT_EXPECT_EQ(test, hdr1->msgtype, (u8)MSGBUF_TYPE_FLOW_RING_DELETE);

	/*
	 * Control ring write_complete failure must roll back buf_addr and the
	 * host ring before releasing CONTROL_SUBMIT so a waiter cannot send
	 * an unmatched FLOW_RING_DELETE.
	 */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 1U);
	brcmf_commonring_register_cb(&env->ctrl_ring,
				     brcmf_msgbuf_kunit_ring_bell_fail,
				     NULL, NULL, NULL, NULL, env);
	work.flowid = 1;
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_flowring_create_worker(msgbuf, &work),
			BRCMF_FLOWRING_INVALID_ID);
	KUNIT_EXPECT_NULL(test, flow->rings[1]);
	KUNIT_EXPECT_NULL(test, msgbuf->flowrings[1]->buf_addr);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[1], (dma_addr_t)0);

	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	env->drvr.iflist[0] = NULL;
	free_netdev(ndev);
	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_detach_frees_quarantined_dma_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env;
	struct msgbuf_flowring_delete_resp resp = {};
	struct brcmf_msgbuf *msgbuf;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x70 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x71 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle0 = 0, handle1 = 0;
	void *buf0, *buf1;
	u16 i;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	env->pdev = kunit_platform_device_alloc(test, "brcmf-msgbuf-detach-dma",
						PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, env->pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, env->pdev), 0);
	KUNIT_ASSERT_EQ(test,
			dma_coerce_mask_and_coherent(&env->pdev->dev,
						     DMA_BIT_MASK(64)),
			0);

	env->bus_if.dev = &env->pdev->dev;
	env->bus_if.drvr = &env->drvr;
	env->bus_if.state = BRCMF_BUS_DOWN;
	env->drvr.bus_if = &env->bus_if;
	env->drvr.proto = &env->proto;
	env->drvr.wiphy = &env->wiphy;
	dev_set_drvdata(&env->pdev->dev, &env->bus_if);

	msgbuf = kzalloc_obj(*msgbuf, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf);
	msgbuf->drvr = &env->drvr;
	msgbuf->max_flowrings = 2;
	msgbuf->flow_map = kzalloc_objs(unsigned long,
					BITS_TO_LONGS(msgbuf->max_flowrings),
					GFP_KERNEL);
	msgbuf->txstatus_done_map = kzalloc_objs(unsigned long,
						 BITS_TO_LONGS(msgbuf->max_flowrings),
						 GFP_KERNEL);
	msgbuf->flowring_dma_handle = kzalloc_objs(*msgbuf->flowring_dma_handle,
						   msgbuf->max_flowrings,
						   GFP_KERNEL);
	msgbuf->txflow_wq = alloc_ordered_workqueue("brcmf_msgbuf_kunit_dma", 0);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flow_map);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->txstatus_done_map);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flowring_dma_handle);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->txflow_wq);

	for (i = 0; i < msgbuf->max_flowrings; i++) {
		env->flowring_ptrs[i] = &env->flow_rings[i];
		brcmf_msgbuf_init_flowring(&env->flow_rings[i]);
	}
	msgbuf->flowrings = env->flowring_ptrs;
	msgbuf->flow = brcmf_flowring_attach(&env->pdev->dev,
					     msgbuf->max_flowrings);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->flow);
	INIT_WORK(&msgbuf->txflow_work, brcmf_msgbuf_txflow_worker);
	INIT_WORK(&msgbuf->flowring_work, brcmf_msgbuf_flowring_worker);
	INIT_LIST_HEAD(&msgbuf->work_queue);
	spin_lock_init(&msgbuf->flowring_work_lock);
	env->proto.pd = msgbuf;

	msgbuf->flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(msgbuf->flow, mac0, 0, 0), 0U);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(msgbuf->flow, mac1, 0, 0), 1U);

	buf0 = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle0, GFP_KERNEL);
	buf1 = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf0);
	KUNIT_ASSERT_NOT_NULL(test, buf1);

	msgbuf->flowring_dma_handle[0] = handle0;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf0);
	msgbuf->flowring_dma_handle[1] = handle1;
	brcmf_commonring_config(msgbuf->flowrings[1],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf1);

	/* Quarantine ring 0 via failed delete while keeping ring 1 active. */
	resp.compl_hdr.flow_ring_id =
		cpu_to_le16(BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
	resp.compl_hdr.status = cpu_to_le16(1);
	brcmf_msgbuf_process_flow_ring_delete_response(msgbuf, &resp);
	KUNIT_EXPECT_NULL(test, msgbuf->flow->rings[0]);
	KUNIT_EXPECT_TRUE(test, test_bit(0, msgbuf->flow->quarantined));
	KUNIT_EXPECT_PTR_EQ(test, env->flow_rings[0].buf_addr, buf0);

	/* Detach must reclaim both the active ring and the quarantined DMA. */
	brcmf_proto_msgbuf_detach(&env->drvr);
	KUNIT_EXPECT_NULL(test, env->proto.pd);
	KUNIT_EXPECT_NULL(test, env->flow_rings[0].buf_addr);
	KUNIT_EXPECT_NULL(test, env->flow_rings[1].buf_addr);
}

static void brcmf_msgbuf_tx_shared_pool_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_commonring *rings[BRCMF_NROF_COMMON_MSGRINGS] = {
		[BRCMF_D2H_MSGRING_RX_COMPLETE] = &env->ctrl_ring,
		[BRCMF_D2H_MSGRING_TX_COMPLETE] = &env->ctrl_ring,
		[BRCMF_D2H_MSGRING_CONTROL_COMPLETE] = &env->ctrl_ring,
	};
	unsigned long pending = BIT(0), done = 0;
	struct msgbuf_tx_msghdr posts[2] = {};
	u8 mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 1 };
	struct sk_buff *skb;
	u32 buf;

	msgbuf->commonrings = rings;
	msgbuf->flow_map = &pending;
	msgbuf->txstatus_done_map = &done;
	msgbuf->txflow_wq = system_dfl_wq;
	INIT_WORK(&msgbuf->txflow_work, brcmf_msgbuf_txflow_worker);
	KUNIT_ASSERT_EQ(test, brcmf_msgbuf_pool_init(&env->pdev->dev,
						     &msgbuf->tx_pool, 1, 256,
						     DMA_TO_DEVICE), 0);
	msgbuf->tx_pktids = brcmf_msgbuf_init_pktids(1, DMA_TO_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->tx_pktids);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(msgbuf->flow, mac, 0, 0), 0U);
	brcmf_flowring_open(msgbuf->flow, 0);
	brcmf_commonring_config(msgbuf->flowrings[0], ARRAY_SIZE(posts),
				sizeof(posts[0]), posts);

	/* Another ring owns the only buffer. Ring 0 has no completion due. */
	KUNIT_ASSERT_EQ(test, brcmf_msgbuf_buf_get(&msgbuf->tx_pool, &buf), 0);
	skb = alloc_skb(ETH_HLEN + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, skb);
	skb_put_zero(skb, ETH_HLEN + 1);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_enqueue(msgbuf->flow, 0, skb), 1U);
	brcmf_msgbuf_txflow_worker(&msgbuf->txflow_work);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_qlen(msgbuf->flow, 0), 1U);
	KUNIT_EXPECT_EQ(test, pending, 0UL);

	/* Only ring 1 completes. No more packets arrive on ring 0. */
	brcmf_msgbuf_buf_put(&msgbuf->tx_pool, buf);
	set_bit(1, &done);
	brcmf_proto_msgbuf_rx_trigger(&env->pdev->dev);
	flush_work(&msgbuf->txflow_work);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_qlen(msgbuf->flow, 0), 0U);
	KUNIT_EXPECT_EQ(test, le32_to_cpu(posts[0].msg.request_id), 1U);

	brcmf_flowring_delete(msgbuf->flow, 0);
	brcmf_flowring_detach(msgbuf->flow);
	brcmf_msgbuf_release_pktids(msgbuf);
}

static void brcmf_msgbuf_tx_nonlinear_and_short_skb_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct sk_buff *short_skb, *nl_skb, *done_skb;
	struct msgbuf_tx_msghdr *tx_msghdr;
	struct page *frag_page;
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t flow_dma = 0;
	void *flow_buf;
	u8 mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	u8 hdr_bytes[ETH_HLEN] = {
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee,
		0x08, 0x00,
	};
	u8 frag_payload[64];
	dma_addr_t phys = 0;
	u32 pktid = 0, posted_pktid;
	unsigned int i;

	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_pool_init(&env->pdev->dev,
					       &msgbuf->tx_pool,
					       4, 256, DMA_TO_DEVICE),
			0);
	msgbuf->tx_pktids = brcmf_msgbuf_init_pktids(4, DMA_TO_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->tx_pktids);

	/* alloc_tx_pktid rejects skb shorter than data_offset without underflow. */
	short_skb = alloc_skb(4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, short_skb);
	skb_put_zero(short_skb, 4);
	KUNIT_EXPECT_EQ(test,
			brcmf_msgbuf_alloc_tx_pktid(msgbuf->tx_pktids,
						    &msgbuf->tx_pool,
						    short_skb, ETH_HLEN,
						    &phys, &pktid),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, msgbuf->tx_pool.nr_free, 4U);

	/* tx_queue_data rejects skb shorter than ETH_HLEN before casting ethhdr. */
	KUNIT_EXPECT_EQ(test, brcmf_msgbuf_tx_queue_data(&env->drvr, 0, short_skb),
			-EINVAL);

	/* Set up open flowring 0 and queue both a short skb and a non-linear paged skb. */
	flow->addr_mode[0] = ADDR_DIRECT;
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac, 0, 0), 0U);
	brcmf_flowring_open(flow, 0);
	flow_buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &flow_dma,
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, flow_buf);
	msgbuf->flowring_dma_handle[0] = flow_dma;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, flow_buf);

	/* Short skb queued directly must be dropped instead of looping forever. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_enqueue(flow, 0, short_skb), 1U);

	/* Build non-linear skb: ETH_HLEN in linear head, 64B payload in a page frag. */
	nl_skb = alloc_skb(ETH_HLEN, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nl_skb);
	memcpy(skb_put(nl_skb, ETH_HLEN), hdr_bytes, ETH_HLEN);
	frag_page = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, frag_page);
	for (i = 0; i < sizeof(frag_payload); i++)
		frag_payload[i] = (u8)(0xa0 + i);
	memcpy(page_address(frag_page), frag_payload, sizeof(frag_payload));
	skb_add_rx_frag(nl_skb, 0, frag_page, 0, sizeof(frag_payload), PAGE_SIZE);
	KUNIT_ASSERT_TRUE(test, skb_is_nonlinear(nl_skb));
	KUNIT_ASSERT_EQ(test, brcmf_flowring_enqueue(flow, 0, nl_skb), 2U);

	brcmf_msgbuf_txflow(msgbuf, 0);
	KUNIT_EXPECT_EQ(test, brcmf_flowring_qlen(flow, 0), 0U);
	KUNIT_ASSERT_EQ(test, msgbuf->flowrings[0]->w_ptr, (u16)1);

	tx_msghdr = (struct msgbuf_tx_msghdr *)flow_buf;
	KUNIT_EXPECT_MEMEQ(test, tx_msghdr->txhdr, hdr_bytes, ETH_HLEN);
	KUNIT_EXPECT_EQ(test, le16_to_cpu(tx_msghdr->data_len),
			(u16)sizeof(frag_payload));

	posted_pktid = le32_to_cpu(tx_msghdr->msg.request_id) - 1;
	KUNIT_ASSERT_LT(test, posted_pktid, msgbuf->tx_pktids->array_size);
	KUNIT_EXPECT_MEMEQ(test,
			   brcmf_msgbuf_buf_cpu(&msgbuf->tx_pool,
						msgbuf->tx_pktids->array[posted_pktid].buf),
			   frag_payload, sizeof(frag_payload));

	done_skb = brcmf_msgbuf_get_pktid(msgbuf->tx_pktids, posted_pktid);
	KUNIT_ASSERT_PTR_EQ(test, done_skb, nl_skb);
	brcmu_pkt_buf_free_skb(done_skb);

	brcmf_msgbuf_release_pktids(msgbuf);
	brcmf_flowring_detach(flow);
}

struct brcmf_msgbuf_ioctl_kunit_ctx {
	struct work_struct work;
	struct brcmf_msgbuf *msgbuf;
	u32 resp_pktid;
	bool fired;
};

static void brcmf_msgbuf_kunit_ioctl_complete_work(struct work_struct *work)
{
	struct brcmf_msgbuf_ioctl_kunit_ctx *ctx =
		container_of(work, struct brcmf_msgbuf_ioctl_kunit_ctx, work);
	struct msgbuf_ioctl_resp_hdr resp = {};

	resp.msg.request_id = cpu_to_le32(ctx->resp_pktid);
	resp.resp_len = cpu_to_le16(5);
	resp.trans_id = cpu_to_le16(READ_ONCE(ctx->msgbuf->reqid));
	resp.compl_hdr.status = 0;
	brcmf_msgbuf_process_ioctl_complete(ctx->msgbuf, &resp);
}

static int brcmf_msgbuf_kunit_ioctl_bell(void *data)
{
	struct brcmf_msgbuf_ioctl_kunit_ctx *ctx = data;

	if (!ctx->fired) {
		ctx->fired = true;
		schedule_work(&ctx->work);
	}
	return 0;
}

static void brcmf_msgbuf_ioctl_trans_id_and_null_buf_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_msgbuf_ioctl_kunit_ctx *bell_ctx;
	struct msgbuf_ioctl_resp_hdr resp = {};
	u8 ioctbuf[64] = {};
	dma_addr_t phys = 0;
	u32 pktid1 = 0, pktid2 = 0, pktid3 = 0, pktid4 = 0;
	int fwerr = -1;

	bell_ctx = kunit_kzalloc(test, sizeof(*bell_ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bell_ctx);
	bell_ctx->msgbuf = msgbuf;

	init_waitqueue_head(&msgbuf->ioctl_resp_wait);
	msgbuf->ioctbuf = ioctbuf;
	msgbuf->max_ioctlrespbuf = 4;
	msgbuf->cur_ioctlrespbuf = 4;
	brcmf_commonring_register_cb(&env->ctrl_ring,
				     brcmf_msgbuf_kunit_ring_bell,
				     NULL, NULL, NULL, NULL, env);

	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_pool_init(&env->pdev->dev,
					       &msgbuf->rx_ctl_pool,
					       8, 64, DMA_FROM_DEVICE),
			0);
	msgbuf->rx_pktids = brcmf_msgbuf_init_pktids(8, DMA_FROM_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->rx_pktids);

	/* Stale trans_id must be ignored without waking waiter or leaking refill. */
	WRITE_ONCE(msgbuf->reqid, 42);
	WRITE_ONCE(msgbuf->ctl_completed, false);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_IOCTL,
						    &phys, &pktid1),
			0);
	memcpy(brcmf_msgbuf_buf_cpu(&msgbuf->rx_ctl_pool,
				    msgbuf->rx_pktids->array[pktid1].buf),
	       "STALE", 5);
	resp.msg.request_id = cpu_to_le32(pktid1);
	resp.resp_len = cpu_to_le16(5);
	resp.trans_id = cpu_to_le16(41);
	resp.compl_hdr.status = cpu_to_le16((u16)(s16)-7);
	brcmf_msgbuf_process_ioctl_complete(msgbuf, &resp);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(msgbuf->ctl_completed));
	KUNIT_EXPECT_NULL(test, msgbuf->ioctl_resp);
	KUNIT_EXPECT_EQ(test, msgbuf->ioctl_resp_status, 0);
	KUNIT_EXPECT_EQ(test, msgbuf->ioctl_resp_ret_len, 0U);
	KUNIT_EXPECT_EQ(test, msgbuf->cur_ioctlrespbuf, 4U);

	/* Matching trans_id delivers payload and sets ctl_completed with release. */
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_IOCTL,
						    &phys, &pktid2),
			0);
	memcpy(brcmf_msgbuf_buf_cpu(&msgbuf->rx_ctl_pool,
				    msgbuf->rx_pktids->array[pktid2].buf),
	       "GOOD!", 5);
	resp.msg.request_id = cpu_to_le32(pktid2);
	resp.trans_id = cpu_to_le16(42);
	resp.compl_hdr.status = 0;
	brcmf_msgbuf_process_ioctl_complete(msgbuf, &resp);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(msgbuf->ctl_completed));
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->ioctl_resp);
	KUNIT_EXPECT_EQ(test, msgbuf->ioctl_resp_ret_len, 5U);
	KUNIT_EXPECT_MEMEQ(test, msgbuf->ioctl_resp->data, "GOOD!", 5);
	KUNIT_EXPECT_EQ(test, msgbuf->cur_ioctlrespbuf, 4U);

	/* Duplicate completion while ctl_completed==true must not clobber reply. */
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_IOCTL,
						    &phys, &pktid3),
			0);
	memcpy(brcmf_msgbuf_buf_cpu(&msgbuf->rx_ctl_pool,
				    msgbuf->rx_pktids->array[pktid3].buf),
	       "DUP!!", 5);
	resp.msg.request_id = cpu_to_le32(pktid3);
	resp.trans_id = cpu_to_le16(42);
	resp.compl_hdr.status = cpu_to_le16((u16)(s16)-9);
	brcmf_msgbuf_process_ioctl_complete(msgbuf, &resp);
	KUNIT_EXPECT_EQ(test, msgbuf->ioctl_resp_status, 0);
	KUNIT_EXPECT_MEMEQ(test, msgbuf->ioctl_resp->data, "GOOD!", 5);

	/* query_dcmd_len with buf=NULL, len=0 and non-zero resp_len must not crash. */
	env->ctrl_ring.r_ptr = 0;
	env->ctrl_ring.w_ptr = 0;
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_IOCTL,
						    &phys, &pktid4),
			0);
	memcpy(brcmf_msgbuf_buf_cpu(&msgbuf->rx_ctl_pool,
				    msgbuf->rx_pktids->array[pktid4].buf),
	       "HELLO", 5);
	INIT_WORK(&bell_ctx->work, brcmf_msgbuf_kunit_ioctl_complete_work);
	bell_ctx->resp_pktid = pktid4;
	brcmf_commonring_register_cb(&env->ctrl_ring,
				     brcmf_msgbuf_kunit_ioctl_bell,
				     NULL, NULL, NULL, NULL, bell_ctx);
	KUNIT_EXPECT_EQ(test,
			brcmf_msgbuf_query_dcmd_len(&env->drvr, 0, 1, NULL, 0,
						    &fwerr, NULL),
			0);
	flush_work(&bell_ctx->work);
	KUNIT_EXPECT_EQ(test, fwerr, 0);

	brcmf_msgbuf_release_pktids(msgbuf);
	brcmf_flowring_detach(msgbuf->flow);
}

static void brcmf_msgbuf_rx_complete_bad_pktid_and_underflow_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_commonring rxpost_ring = {};
	struct brcmf_commonring *commonrings[2] = { &env->ctrl_ring, &rxpost_ring };
	struct msgbuf_rx_complete rx_comp = {};

	brcmf_commonring_config(&rxpost_ring, 0, 64, NULL);
	msgbuf->commonrings = commonrings;
	msgbuf->rx_pktids = brcmf_msgbuf_init_pktids(4, DMA_FROM_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->rx_pktids);
	msgbuf->max_rxbufpost = 64;
	msgbuf->rxbufpost = 64;

	/* Invalid request_id returns NULL skb and must not decrement rxbufpost. */
	rx_comp.msg.request_id = cpu_to_le32(9999);
	rx_comp.data_len = cpu_to_le16(64);
	brcmf_msgbuf_process_rx_complete(msgbuf, &rx_comp);
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, 64U);

	/* Excess rxcnt must clamp rxbufpost to 0 rather than underflowing u32. */
	msgbuf->rxbufpost = 2;
	brcmf_msgbuf_update_rxbufpost_count(msgbuf, 100);
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, 0U);

	brcmf_msgbuf_release_pktids(msgbuf);
	brcmf_flowring_detach(msgbuf->flow);
}

/* A buffer whose frame is dropped for want of an skb must be posted again. */
static void brcmf_msgbuf_rx_complete_no_skb_reposts_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	const u32 nr = BRCMF_MSGBUF_RXBUFPOST_THRESHOLD;
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_commonring rxpost_ring = {};
	struct brcmf_commonring *commonrings[2] = { &env->ctrl_ring, &rxpost_ring };
	struct msgbuf_rx_complete rx_comp = {};
	void *ring_buf;
	u32 i;

	/* Nothing reads the ring: room for two fills and the empty slot. */
	ring_buf = kunit_kcalloc(test, 3 * nr, sizeof(struct msgbuf_rx_bufpost),
				 GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ring_buf);
	brcmf_commonring_register_cb(&rxpost_ring, brcmf_msgbuf_kunit_ring_bell,
				     NULL, NULL, NULL, NULL, env);
	brcmf_commonring_config(&rxpost_ring, 3 * nr,
				sizeof(struct msgbuf_rx_bufpost), ring_buf);
	msgbuf->commonrings = commonrings;
	msgbuf->rx_pktids = brcmf_msgbuf_init_pktids(nr, DMA_FROM_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->rx_pktids);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_pool_init(&env->pdev->dev,
					       &msgbuf->rx_data_pool, nr,
					       BRCMF_MSGBUF_MAX_PKT_SIZE,
					       DMA_FROM_DEVICE),
			0);
	msgbuf->max_rxbufpost = nr;
	brcmf_msgbuf_rxbuf_data_fill(msgbuf);
	KUNIT_ASSERT_EQ(test, msgbuf->rxbufpost, nr);
	KUNIT_ASSERT_EQ(test, msgbuf->rx_data_pool.nr_free, 0U);

	/* An offset past the buffer gives no skb, like a failed allocation. */
	rx_comp.data_offset = cpu_to_le16(BRCMF_MSGBUF_MAX_PKT_SIZE + 1);
	rx_comp.data_len = cpu_to_le16(64);
	for (i = 0; i < nr - 1; i++) {
		rx_comp.msg.request_id = cpu_to_le32(i);
		brcmf_msgbuf_process_rx_complete(msgbuf, &rx_comp);
	}
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, 1U);
	KUNIT_EXPECT_EQ(test, msgbuf->rx_data_pool.nr_free, nr - 1);

	/* The same completion again names no posted buffer. */
	brcmf_msgbuf_process_rx_complete(msgbuf, &rx_comp);
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, 1U);

	/* The last one reaches the threshold and refills the ring. */
	rx_comp.msg.request_id = cpu_to_le32(nr - 1);
	brcmf_msgbuf_process_rx_complete(msgbuf, &rx_comp);
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, nr);
	KUNIT_EXPECT_EQ(test, msgbuf->rx_data_pool.nr_free, 0U);

	brcmf_msgbuf_release_pktids(msgbuf);
	brcmf_flowring_detach(msgbuf->flow);
}

static void
brcmf_msgbuf_delete_flowring_ctrl_fail_quarantines_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env;
	struct brcmf_msgbuf *msgbuf;
	struct brcmf_flowring *flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x80 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x81 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t handle0 = 0, handle1 = 0;
	void *buf0, *buf1;

	env = brcmf_msgbuf_flowring_kunit_setup(test, 2);
	msgbuf = env->msgbuf;
	flow = msgbuf->flow;
	env->bus_if.state = BRCMF_BUS_UP;
	flow->addr_mode[0] = ADDR_DIRECT;

	/* Flowring 0: full CONTROL_SUBMIT (!ret_ptr) must quarantine, keeping DMA live. */
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
	buf0 = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf0);
	msgbuf->flowring_dma_handle[0] = handle0;
	brcmf_commonring_config(msgbuf->flowrings[0],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf0);
	brcmf_flowring_open(flow, 0);

	env->ctrl_ring.r_ptr = 0;
	env->ctrl_ring.w_ptr = env->ctrl_ring.depth - 1;
	brcmf_msgbuf_delete_flowring(&env->drvr, 0);

	KUNIT_EXPECT_NULL(test, flow->rings[0]);
	KUNIT_EXPECT_TRUE(test, test_bit(0, flow->quarantined));
	KUNIT_EXPECT_PTR_EQ(test, msgbuf->flowrings[0]->buf_addr, buf0);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[0], handle0);

	/* Flowring 1: write_complete error must also quarantine instead of freeing DMA. */
	brcmf_commonring_config(&env->ctrl_ring, 8, 64, env->ctrl_buf);
	brcmf_commonring_register_cb(&env->ctrl_ring,
				     brcmf_msgbuf_kunit_ring_bell_fail,
				     NULL, NULL, NULL, NULL, env);
	KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac1, 0, 0), 1U);
	buf1 = dma_alloc_coherent(&env->pdev->dev, dma_sz, &handle1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf1);
	msgbuf->flowring_dma_handle[1] = handle1;
	brcmf_commonring_config(msgbuf->flowrings[1],
				BRCMF_H2D_TXFLOWRING_MAX_ITEM,
				BRCMF_H2D_TXFLOWRING_ITEMSIZE, buf1);
	brcmf_flowring_open(flow, 1);

	brcmf_msgbuf_delete_flowring(&env->drvr, 1);

	KUNIT_EXPECT_NULL(test, flow->rings[1]);
	KUNIT_EXPECT_TRUE(test, test_bit(1, flow->quarantined));
	KUNIT_EXPECT_PTR_EQ(test, msgbuf->flowrings[1]->buf_addr, buf1);
	KUNIT_EXPECT_EQ(test, msgbuf->flowring_dma_handle[1], handle1);

	/* Clean up quarantined DMA buffers as detach does. */
	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	brcmf_msgbuf_remove_flowring(msgbuf, 1);
	brcmf_flowring_detach(flow);
}

struct brcmf_msgbuf_replace_ctx {
	struct work_struct work;
	struct brcmf_msgbuf *msgbuf;
	void *new_buf;
	dma_addr_t new_handle;
	u32 dma_sz;
	u8 mac[ETH_ALEN];
	bool set_bus_down;
	bool replaced;
};

static void brcmf_msgbuf_kunit_replace_ring_work(struct work_struct *work)
{
	struct brcmf_msgbuf_replace_ctx *ctx =
		container_of(work, struct brcmf_msgbuf_replace_ctx, work);
	struct brcmf_msgbuf *msgbuf = ctx->msgbuf;
	struct brcmf_flowring *flow = msgbuf->flow;
	struct brcmf_commonring *ring0 = msgbuf->flowrings[0];
	unsigned long flags;
	unsigned int tries;
	bool closing = false;
	u32 flowid;

	/*
	 * Wait explicitly until brcmf_msgbuf_delete_flowring() marks ring 0 as
	 * RING_CLOSING. Subsequent brcmf_msgbuf_remove_flowring() acquires
	 * ring0->lock, serializing strictly after delete_flowring() snapshots
	 * closing_ring and enters its outstanding_tx drain loop.
	 */
	for (tries = 0; tries < 2000; tries++) {
		spin_lock_irqsave(&flow->block_lock, flags);
		closing = flow->rings[0] &&
			  flow->rings[0]->status == RING_CLOSING;
		spin_unlock_irqrestore(&flow->block_lock, flags);
		if (closing)
			break;
		usleep_range(500, 1000);
	}
	if (!closing) {
		dma_free_coherent(msgbuf->drvr->bus_if->dev, ctx->dma_sz,
				  ctx->new_buf, ctx->new_handle);
		ctx->new_buf = NULL;
		atomic_set(&ring0->outstanding_tx, 0);
		return;
	}

	brcmf_msgbuf_remove_flowring(msgbuf, 0);
	flowid = brcmf_flowring_create(flow, ctx->mac, 0, 0);
	if (flowid == 0) {
		brcmf_commonring_lock(ring0);
		msgbuf->flowring_dma_handle[0] = ctx->new_handle;
		brcmf_commonring_config(ring0,
					BRCMF_H2D_TXFLOWRING_MAX_ITEM,
					BRCMF_H2D_TXFLOWRING_ITEMSIZE,
					ctx->new_buf);
		brcmf_commonring_unlock(ring0);
		ctx->new_buf = NULL;
		brcmf_flowring_open(flow, 0);
		ctx->replaced = true;
	} else {
		if (flowid < flow->nrofrings)
			brcmf_flowring_delete(flow, flowid);
		dma_free_coherent(msgbuf->drvr->bus_if->dev, ctx->dma_sz,
				  ctx->new_buf, ctx->new_handle);
		ctx->new_buf = NULL;
	}
	if (ctx->set_bus_down)
		WRITE_ONCE(msgbuf->drvr->bus_if->state, BRCMF_BUS_DOWN);
	atomic_set_release(&ring0->outstanding_tx, 0);
}

static void
brcmf_msgbuf_delete_flowring_spares_replaced_ring_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env;
	struct brcmf_msgbuf_replace_ctx *rctx;
	struct brcmf_msgbuf *msgbuf;
	struct brcmf_flowring *flow;
	u8 mac0[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x90 };
	u8 mac1[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x91 };
	u8 mac2[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x92 };
	u32 dma_sz = BRCMF_H2D_TXFLOWRING_MAX_ITEM * BRCMF_H2D_TXFLOWRING_ITEMSIZE;
	dma_addr_t old_handle = 0, new_handle = 0, new_handle2 = 0;
	void *old_buf, *new_buf;
	int pass;

	env = brcmf_msgbuf_flowring_kunit_setup(test, 1);
	rctx = kunit_kzalloc(test, sizeof(*rctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rctx);
	msgbuf = env->msgbuf;
	flow = msgbuf->flow;
	flow->addr_mode[0] = ADDR_DIRECT;

	for (pass = 0; pass < 2; pass++) {
		env->bus_if.state = BRCMF_BUS_UP;
		brcmf_commonring_config(&env->ctrl_ring, 8, 64, env->ctrl_buf);
		brcmf_commonring_register_cb(&env->ctrl_ring,
					     brcmf_msgbuf_kunit_ring_bell,
					     NULL, NULL, NULL, NULL, env);

		KUNIT_ASSERT_EQ(test, brcmf_flowring_create(flow, mac0, 0, 0), 0U);
		old_buf = dma_alloc_coherent(&env->pdev->dev, dma_sz, &old_handle, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, old_buf);
		msgbuf->flowring_dma_handle[0] = old_handle;
		brcmf_commonring_config(msgbuf->flowrings[0],
					BRCMF_H2D_TXFLOWRING_MAX_ITEM,
					BRCMF_H2D_TXFLOWRING_ITEMSIZE, old_buf);
		brcmf_flowring_open(flow, 0);
		atomic_set(&msgbuf->flowrings[0]->outstanding_tx, 1);

		new_buf = dma_alloc_coherent(&env->pdev->dev, dma_sz,
					     pass == 0 ? &new_handle : &new_handle2,
					     GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, new_buf);

		rctx->msgbuf = msgbuf;
		rctx->new_buf = new_buf;
		rctx->new_handle = pass == 0 ? new_handle : new_handle2;
		rctx->dma_sz = dma_sz;
		memcpy(rctx->mac, pass == 0 ? mac1 : mac2, ETH_ALEN);
		rctx->set_bus_down = (pass == 1);
		rctx->replaced = false;
		INIT_WORK(&rctx->work, brcmf_msgbuf_kunit_replace_ring_work);
		schedule_work(&rctx->work);

		brcmf_msgbuf_delete_flowring(&env->drvr, 0);
		flush_work(&rctx->work);

		/* Replacement ring must remain untouched with zero FLOW_RING_DELETE sent. */
		KUNIT_ASSERT_TRUE(test, rctx->replaced);
		KUNIT_ASSERT_NOT_NULL(test, flow->rings[0]);
		KUNIT_EXPECT_EQ(test, flow->rings[0]->status, RING_OPEN);
		KUNIT_EXPECT_PTR_EQ(test, msgbuf->flowrings[0]->buf_addr, new_buf);
		KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

		brcmf_msgbuf_remove_flowring(msgbuf, 0);
	}

	brcmf_flowring_detach(flow);
}

static void brcmf_msgbuf_rx_kind_and_untaken_ctrl_test(struct kunit *test)
{
	struct brcmf_msgbuf_flowring_kunit_env *env =
		brcmf_msgbuf_flowring_kunit_setup(test, 2);
	struct brcmf_msgbuf *msgbuf = env->msgbuf;
	struct brcmf_commonring rxpost_ring = {};
	struct brcmf_commonring *commonrings[2] = { &env->ctrl_ring, &rxpost_ring };
	struct msgbuf_ioctl_resp_hdr resp = {};
	struct msgbuf_rx_event ev = {};
	struct msgbuf_rx_complete rxc = {};
	dma_addr_t phys = 0;
	u32 data_id = 0, event_id = 0, ioctl_id = 0;
	bool taken = false;
	struct sk_buff *skb;

	brcmf_commonring_config(&rxpost_ring, 0, 64, NULL);
	msgbuf->commonrings = commonrings;
	msgbuf->rx_pktids = brcmf_msgbuf_init_pktids(8, DMA_FROM_DEVICE);
	KUNIT_ASSERT_NOT_NULL(test, msgbuf->rx_pktids);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_pool_init(&env->pdev->dev,
					       &msgbuf->rx_data_pool, 4,
					       256, DMA_FROM_DEVICE),
			0);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_pool_init(&env->pdev->dev,
					       &msgbuf->rx_ctl_pool, 4,
					       256, DMA_FROM_DEVICE),
			0);

	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_data_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_DATA,
						    &phys, &data_id),
			0);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_EVENT,
						    &phys, &event_id),
			0);
	KUNIT_ASSERT_EQ(test,
			brcmf_msgbuf_alloc_rx_pktid(msgbuf->rx_pktids,
						    &msgbuf->rx_ctl_pool, 0,
						    BRCMF_MSGBUF_RX_KIND_IOCTL,
						    &phys, &ioctl_id),
			0);

	msgbuf->max_rxbufpost = 4;
	msgbuf->rxbufpost = 4;
	msgbuf->max_eventbuf = 4;
	msgbuf->cur_eventbuf = 4;
	msgbuf->max_ioctlrespbuf = 4;
	msgbuf->cur_ioctlrespbuf = 4;
	WRITE_ONCE(msgbuf->reqid, 77);
	WRITE_ONCE(msgbuf->ctl_completed, false);

	/* Cross-ring completions must leave posted buffers intact and counters untouched. */
	rxc.msg.request_id = cpu_to_le32(event_id);
	rxc.data_len = cpu_to_le16(64);
	brcmf_msgbuf_process_rx_complete(msgbuf, &rxc);
	KUNIT_EXPECT_EQ(test, msgbuf->rxbufpost, 4U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&msgbuf->rx_pktids->array[event_id].allocated),
			BRCMF_MSGBUF_PKTID_READY);

	ev.msg.request_id = cpu_to_le32(data_id);
	ev.event_data_len = cpu_to_le16(64);
	brcmf_msgbuf_process_event(msgbuf, &ev);
	KUNIT_EXPECT_EQ(test, msgbuf->cur_eventbuf, 4U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&msgbuf->rx_pktids->array[data_id].allocated),
			BRCMF_MSGBUF_PKTID_READY);

	/* Invalid event request_id must not decrement cur_eventbuf or post refills. */
	ev.msg.request_id = cpu_to_le32(999);
	brcmf_msgbuf_process_event(msgbuf, &ev);
	KUNIT_EXPECT_EQ(test, msgbuf->cur_eventbuf, 4U);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	/* Invalid or wrong-ring ioctl request_id must not wake waiter or refill. */
	resp.trans_id = cpu_to_le16(77);
	resp.resp_len = cpu_to_le16(16);
	resp.msg.request_id = cpu_to_le32(999);
	brcmf_msgbuf_process_ioctl_complete(msgbuf, &resp);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(msgbuf->ctl_completed));
	KUNIT_EXPECT_EQ(test, msgbuf->cur_ioctlrespbuf, 4U);
	KUNIT_EXPECT_EQ(test, env->ctrl_ring.w_ptr, (u16)0);

	resp.msg.request_id = cpu_to_le32(event_id);
	brcmf_msgbuf_process_ioctl_complete(msgbuf, &resp);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(msgbuf->ctl_completed));
	KUNIT_EXPECT_EQ(test, msgbuf->cur_ioctlrespbuf, 4U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&msgbuf->rx_pktids->array[event_id].allocated),
			BRCMF_MSGBUF_PKTID_READY);

	/* Matching ring kinds still complete and release their buffers cleanly. */
	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids, data_id, 0, 16,
					BRCMF_MSGBUF_RX_KIND_DATA, &taken);
	KUNIT_EXPECT_TRUE(test, taken);
	KUNIT_EXPECT_NOT_NULL(test, skb);
	brcmu_pkt_buf_free_skb(skb);

	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids, event_id, 0, 16,
					BRCMF_MSGBUF_RX_KIND_EVENT, &taken);
	KUNIT_EXPECT_TRUE(test, taken);
	KUNIT_EXPECT_NOT_NULL(test, skb);
	brcmu_pkt_buf_free_skb(skb);

	skb = brcmf_msgbuf_get_rx_pktid(msgbuf->rx_pktids, ioctl_id, 0, 16,
					BRCMF_MSGBUF_RX_KIND_IOCTL, &taken);
	KUNIT_EXPECT_TRUE(test, taken);
	KUNIT_EXPECT_NOT_NULL(test, skb);
	brcmu_pkt_buf_free_skb(skb);

	KUNIT_EXPECT_EQ(test, msgbuf->rx_data_pool.nr_free, 4U);
	KUNIT_EXPECT_EQ(test, msgbuf->rx_ctl_pool.nr_free, 4U);

	brcmf_msgbuf_release_pktids(msgbuf);
	brcmf_flowring_detach(msgbuf->flow);
}

static struct kunit_case brcmf_msgbuf_detach_cases[] = {
	KUNIT_CASE(brcmf_msgbuf_rx_kind_and_untaken_ctrl_test),
	KUNIT_CASE(brcmf_msgbuf_detach_stops_queued_txflow_before_free_test),
	KUNIT_CASE(brcmf_msgbuf_txflow_worker_skips_when_suspended_test),
	KUNIT_CASE(brcmf_flowring_create_full_returns_invalid_id_test),
	KUNIT_CASE(brcmf_msgbuf_remove_flowring_idempotent_and_null_safe_test),
	KUNIT_CASE(brcmf_msgbuf_delete_flowring_skips_uninit_and_unalloc_test),
	KUNIT_CASE(brcmf_msgbuf_delete_resp_error_keeps_dma_test),
	KUNIT_CASE(brcmf_msgbuf_txflow_skips_uninit_and_null_buf_test),
	KUNIT_CASE(brcmf_flowring_create_enqueues_before_worker_delete_test),
	KUNIT_CASE(brcmf_flowring_closing_dedup_and_deleted_worker_test),
	KUNIT_CASE(brcmf_msgbuf_delete_flowring_after_ring_gone_test),
	KUNIT_CASE(brcmf_flowring_concurrent_delete_once_test),
	KUNIT_CASE(brcmf_flowring_delete_spares_reused_id_test),
	KUNIT_CASE(brcmf_msgbuf_create_worker_closing_and_retained_dma_test),
	KUNIT_CASE(brcmf_msgbuf_create_worker_serializes_with_delete_test),
	KUNIT_CASE(brcmf_msgbuf_detach_frees_quarantined_dma_test),
	KUNIT_CASE(brcmf_msgbuf_tx_shared_pool_test),
	KUNIT_CASE(brcmf_msgbuf_tx_nonlinear_and_short_skb_test),
	KUNIT_CASE(brcmf_msgbuf_ioctl_trans_id_and_null_buf_test),
	KUNIT_CASE(brcmf_msgbuf_rx_complete_bad_pktid_and_underflow_test),
	KUNIT_CASE(brcmf_msgbuf_rx_complete_no_skb_reposts_test),
	KUNIT_CASE(brcmf_msgbuf_delete_flowring_ctrl_fail_quarantines_test),
	KUNIT_CASE(brcmf_msgbuf_delete_flowring_spares_replaced_ring_test),
	{}
};

static struct kunit_suite brcmf_msgbuf_detach_suite = {
	.name = "brcmfmac-msgbuf-detach",
	.test_cases = brcmf_msgbuf_detach_cases,
};

kunit_test_suite(brcmf_msgbuf_detach_suite);
#endif
