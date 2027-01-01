// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/err.h>
#include <linux/jiffies.h>
#include <linux/kconfig.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/rtkit.h>

#include <kunit/visibility.h>

#include "afk-internal.h"
#include "trace.h"

struct afk_receive_message_work {
	struct apple_dcp_afkep *ep;
	u64 message;
	struct work_struct work;
};

/* How long the host waits for the firmware: the processor's own, or one second. */
unsigned int afk_timeout_ms(struct apple_dcp_afkep *ep)
{
	return ep->dcp->hw.afk_timeout_ms ?: MSEC_PER_SEC;
}

/* The same for a service the caller may not have; the call fails without one. */
unsigned int afk_service_timeout_ms(struct apple_epic_service *service)
{
	return service ? afk_timeout_ms(service->ep) : MSEC_PER_SEC;
}

int afk_tx_failed_under_tx_lock(struct apple_dcp_afkep *ep)
{
	lockdep_assert_held(&ep->lock);
	lockdep_assert_held(&ep->dcp->afk_tx_lock);
	if (ep->rx_failed || ep->dcp->afk_rx_failed)
		return -ENOSPC;
	if (READ_ONCE(ep->dcp->crashed))
		return -EIO;
	return 0;
}

int afk_tx_failed_locked(struct apple_dcp_afkep *ep)
{
	int ret;

	lockdep_assert_held(&ep->lock);
	spin_lock(&ep->dcp->afk_tx_lock);
	ret = afk_tx_failed_under_tx_lock(ep);
	spin_unlock(&ep->dcp->afk_tx_lock);
	return ret;
}

int afk_tx_admit_locked(struct apple_dcp_afkep *ep)
{
	int ret;

	lockdep_assert_held(&ep->lock);
	if (ep->stopping)
		return -ESHUTDOWN;
	spin_lock(&ep->dcp->afk_tx_lock);
	ret = afk_tx_failed_under_tx_lock(ep);
	if (!ret && (ep->tx_paused || ep->rx_paused || ep->dcp->afk_tx_closed))
		ret = -EBUSY;
	spin_unlock(&ep->dcp->afk_tx_lock);
	return ret;
}

bool afk_send_may_sleep(struct apple_dcp_afkep *ep)
{
	return ep->dcp->fw_compat == DCP_FIRMWARE_V_14_7 || dcp_is_ext26(ep->dcp);
}

int afk_send_raw_locked(struct apple_dcp_afkep *ep, u64 message)
{
	lockdep_assert_held(&ep->dcp->afk_tx_lock);
	return dcp_send_message_ret(ep->dcp, ep->endpoint, message);
}

int afk_send_ret(struct apple_dcp_afkep *ep, u64 message)
{
	unsigned long flags;
	int ret;

	/*
	 * Preserve sleeping sends for 14.7 and native-26 external sessions,
	 * which never use the early-RX ring. Serialize all other raw doorbells
	 * against early-RX overflow and crash latches under afk_tx_lock.
	 */
	if (afk_send_may_sleep(ep)) {
		if (READ_ONCE(ep->dcp->afk_rx_failed))
			return -ENOSPC;
		return dcp_send_message_ret(ep->dcp, ep->endpoint, message);
	}

	spin_lock_irqsave(&ep->dcp->afk_tx_lock, flags);
	if (ep->dcp->afk_rx_failed)
		ret = -ENOSPC;
	else if (READ_ONCE(ep->dcp->crashed))
		ret = -EIO;
	else
		ret = afk_send_raw_locked(ep, message);
	spin_unlock_irqrestore(&ep->dcp->afk_tx_lock, flags);
	return ret;
}

void afk_send(struct apple_dcp_afkep *ep, u64 message)
{
	afk_send_ret(ep, message);
}

static void afk_free_bfr(struct apple_dcp_afkep *ep)
{
	if (!ep->bfr || !ep->bfr_owned)
		return;
	ep->rxbfr.ready = false;
	ep->txbfr.ready = false;
	dma_free_coherent(ep->dcp->dev, ep->bfr_size, ep->bfr, ep->bfr_dma);
	ep->bfr = NULL;
	ep->bfr_dma = 0;
	ep->bfr_size = 0;
	ep->bfr_owned = false;
}

static void afk_reclaim_orphaned_cmds(struct apple_dcp_afkep *ep)
{
	u32 chan;

	for (chan = 0; chan < AFK_MAX_CHANNEL; chan++) {
		struct apple_epic_service *service = &ep->services[chan];
		unsigned int idx;

		for (idx = 0; idx < MAX_PENDING_CMDS; idx++) {
			void *rxbuf = NULL, *txbuf = NULL;
			dma_addr_t rxbuf_dma = 0, txbuf_dma = 0;
			size_t rxlen = 0, txlen = 0;
			unsigned long flags;

			spin_lock_irqsave(&service->lock, flags);
			if (test_bit(idx, service->cmd_map) &&
			    service->cmds[idx].free_on_ack &&
			    !service->cmds[idx].completion) {
				rxbuf = service->cmds[idx].rxbuf;
				txbuf = service->cmds[idx].txbuf;
				rxlen = service->cmds[idx].rxlen;
				txlen = service->cmds[idx].txlen;
				rxbuf_dma = service->cmds[idx].rxbuf_dma;
				txbuf_dma = service->cmds[idx].txbuf_dma;
				service->cmds[idx].rxbuf = NULL;
				service->cmds[idx].txbuf = NULL;
				service->cmds[idx].rxlen = 0;
				service->cmds[idx].txlen = 0;
				service->cmds[idx].free_on_ack = false;
				service->cmds[idx].ticket = NULL;
				bitmap_release_region(service->cmd_map, idx, 0);
			}
			spin_unlock_irqrestore(&service->lock, flags);

			if (rxbuf && rxlen)
				dma_free_coherent(ep->dcp->dev, rxlen, rxbuf, rxbuf_dma);
			if (txbuf && txlen)
				dma_free_coherent(ep->dcp->dev, txlen, txbuf, txbuf_dma);
		}
	}
}

static void afk_release_context(void *data)
{
	struct apple_dcp_afkep *afkep = data;

	afk_quiesce(afkep);
	/* A superseded endpoint's devres must not erase its replacement route. */
	if (afkep->dcp->v27_sleep_transport &&
	    afkep->endpoint >= 0x20 && afkep->endpoint < 0x40)
		cmpxchg(&afkep->dcp->sleep_v27_ep[afkep->endpoint - 0x20], afkep, NULL);
	if (!READ_ONCE(afkep->dcp->retain_dma)) {
		if (!afkep->dcp->rtk) {
			afk_reclaim_orphaned_cmds(afkep);
			afk_free_bfr(afkep);
		}
		kvfree(afkep->command_tags);
		kfree(afkep);
	}
}

static void afk_rx_ring_worker(struct work_struct *work_);

struct apple_dcp_afkep *afk_init(struct apple_dcp *dcp, u32 endpoint,
				 const struct apple_epic_service_ops *ops)
{
	struct apple_dcp_afkep *afkep;
	int ret;

	afkep = kzalloc_obj(*afkep);
	if (!afkep)
		return ERR_PTR(-ENOMEM);

	afkep->ops = ops;
	afkep->dcp = dcp;
	afkep->wire_v2 = dcp->fw_compat == DCP_FIRMWARE_V_27_0 || dcp_is_ext26(dcp) ||
			  dcp->hw.afk_v2;
	afkep->endpoint = endpoint;
	afkep->wq = alloc_ordered_workqueue("apple-dcp-afkep%02x",
					    WQ_MEM_RECLAIM, endpoint);
	if (!afkep->wq) {
		ret = -ENOMEM;
		goto out_free_afkep;
	}

	/* Compact EPIC replies to firmware calls go out from their own queue. */
	if (afk_compact_capable(afkep)) {
		afkep->tx_wq = alloc_ordered_workqueue("apple-dcp-afkep%02x-tx",
						       WQ_MEM_RECLAIM, endpoint);
		if (!afkep->tx_wq) {
			destroy_workqueue(afkep->wq);
			ret = -ENOMEM;
			goto out_free_afkep;
		}
	}
	INIT_WORK(&afkep->service_work, afk_service_worker);
	INIT_WORK(&afkep->rx_work, afk_rx_ring_worker);
	afk_ep_init_state(afkep);
	ret = devm_add_action_or_reset(dcp->dev, afk_release_context, afkep);
	if (ret)
		return ERR_PTR(ret);

	if (dcp->v27_sleep_transport && endpoint >= 0x20 && endpoint < 0x40)
		WRITE_ONCE(dcp->sleep_v27_ep[endpoint - 0x20], afkep);
	return afkep;

out_free_afkep:
	kfree(afkep);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_IF_KUNIT(afk_init);

void afk_quiesce(struct apple_dcp_afkep *afkep)
{
	unsigned long flags;
	u32 i;

	if (IS_ERR_OR_NULL(afkep))
		return;
	spin_lock_irqsave(&afkep->lock, flags);
	afkep->stopping = true;
	afkep->rx_head = 0;
	afkep->rx_count = 0;
	afkep->rx_admitted = 0;
	spin_unlock_irqrestore(&afkep->lock, flags);
	afk_cancel_commands(afkep);
	if (afkep->wq) {
		destroy_workqueue(afkep->wq);
		afkep->wq = NULL;
	}
	if (afkep->tx_wq) {
		destroy_workqueue(afkep->tx_wq);
		afkep->tx_wq = NULL;
	}
	/* Drain any external TX sender that passed stopping before it was set. */
	mutex_lock(&afkep->tx_lock);
	mutex_unlock(&afkep->tx_lock);
	for (i = 0; i < AFK_MAX_CHANNEL; i++) {
		afk_service_abort_waiters(&afkep->services[i]);
		if (i < afkep->num_channels && afkep->services[i].pending_open)
			afk_discard_pending_open(&afkep->services[i]);
		afk_remove_service_debugfs(&afkep->services[i]);
	}
	if (afkep->quiesce)
		afkep->quiesce(afkep);
	kvfree(afkep->compact_rx_data);
	afkep->compact_rx_data = NULL;
	kfree(afkep->rx_scratch);
	afkep->rx_scratch = NULL;
	/* debugfs_entry is borrowed from dcp->ep_debugfs[]; only drop children. */
	afkep->debugfs_entry = NULL;
}
EXPORT_SYMBOL_IF_KUNIT(afk_quiesce);

void afk_shutdown(struct apple_dcp_afkep *afkep)
{
	unsigned long flags;
	bool fw_stopped = false;
	int ret;

	/*
	 * A request that never reached the firmware (it is down: crashed, or
	 * lost in a deep sleep) is never acknowledged; don't wait it out.
	 */
	if (READ_ONCE(afkep->dcp->crashed) ||
	    READ_ONCE(afkep->dcp->s2r_fw_down)) {
		fw_stopped = true;
		ret = 1;
	} else if (afk_send_ret(afkep, FIELD_PREP(RBEP_TYPE, RBEP_SHUTDOWN))) {
		ret = 1;
	} else {
		ret = wait_for_completion_timeout(&afkep->stopped,
						  msecs_to_jiffies(afk_timeout_ms(afkep)));
		if (ret > 0)
			fw_stopped = true;
	}
	if (ret <= 0) {
		dev_err(afkep->dcp->dev, "Timed out shutting down AFK endpoint %02x\n",
			afkep->endpoint);
	}

	spin_lock_irqsave(&afkep->lock, flags);
	afkep->stopping = true;
	spin_unlock_irqrestore(&afkep->lock, flags);
	afk_quiesce(afkep);
	if (fw_stopped && !READ_ONCE(afkep->dcp->retain_dma)) {
		afk_reclaim_orphaned_cmds(afkep);
		afk_free_bfr(afkep);
	}
}
EXPORT_SYMBOL_IF_KUNIT(afk_shutdown);

/*
 * A processor that Linux starts itself with 14.7 firmware (the T8122
 * dcpext): as in AsahiLinux/linux#607, give the firmware time to set up
 * the endpoint after START_ENDPOINT, and poll the mailbox while waiting,
 * because the mailbox can leave messages queued without another interrupt
 * after RTKit bootstrap.
 */
static int afk_start_polled(struct apple_dcp_afkep *ep)
{
	unsigned long timeout;
	int ret;

	usleep_range(10000, 11000);
	afk_send(ep, FIELD_PREP(RBEP_TYPE, RBEP_INIT));

	timeout = jiffies + msecs_to_jiffies(1000);
	do {
		ret = apple_rtkit_poll(ep->dcp->rtk);
		if (ret < 0)
			return ret;

		ret = wait_for_completion_timeout(&ep->started,
						  msecs_to_jiffies(10));
		if (ret > 0)
			return 0;
	} while (time_before(jiffies, timeout));

	/* Completed after the last wait, before the deadline check. */
	if (try_wait_for_completion(&ep->started))
		return 0;
	dev_err(ep->dcp->dev,
		"RTKit AFK endpoint %02x did not acknowledge init\n",
		ep->endpoint);
	return -ETIMEDOUT;
}

/*
 * An endpoint the bootloader left running (afk_live_endpoints): an INIT
 * on a live endpoint asserts in the firmware. Stop it and wait for the
 * acknowledgment first. Its old ring stays with the bootloader, which
 * keeps it reserved.
 */
static int afk_stop_live(struct apple_dcp_afkep *ep)
{
	u32 bit;

	if (ep->endpoint < 0x20 || ep->endpoint >= 0x40)
		return 0;
	bit = BIT(ep->endpoint - 0x20);
	if (!(ep->dcp->afk_live_endpoints & bit))
		return 0;
	reinit_completion(&ep->stopped);
	afk_send(ep, FIELD_PREP(RBEP_TYPE, RBEP_SHUTDOWN));
	if (!wait_for_completion_timeout(&ep->stopped,
					 msecs_to_jiffies(afk_timeout_ms(ep)))) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: inherited endpoint did not stop\n",
			ep->endpoint);
		return -ETIMEDOUT;
	}
	reinit_completion(&ep->stopped);
	ep->dcp->afk_live_endpoints &= ~bit;
	dev_info(ep->dcp->dev, "AFK[ep:%02x]: inherited endpoint stopped\n",
		 ep->endpoint);
	return 0;
}

int afk_start(struct apple_dcp_afkep *ep)
{
	int ret;

	/* Allocate before firmware can announce services or issue commands. */
	if (ep->wire_v2 && !ep->command_tags) {
		ep->command_tags = kvcalloc(AFKV2_INTERFACES, sizeof(*ep->command_tags),
					    GFP_KERNEL);
		if (!ep->command_tags)
			return -ENOMEM;
	}

	reinit_completion(&ep->started);
	/*
	 * An adopted session's endpoint map went to the bootloader, and RTKit
	 * starts only endpoints it knows. Registered before anything is sent,
	 * the endpoint's replies are not reported as an unknown endpoint's.
	 */
	if (ep->dcp->hw.afk_adopt_endpoints)
		apple_rtkit_adopt_ep(ep->dcp->rtk, ep->endpoint);
	ret = afk_stop_live(ep);
	if (ret)
		return ret;
	ret = apple_rtkit_start_ep(ep->dcp->rtk, ep->endpoint);
	if (ret)
		return ret;
	if (ep->dcp->fw_compat == DCP_FIRMWARE_V_14_7_TEMPLATE &&
	    ep->dcp->hw.fw_14_7_endpoints)
		return afk_start_polled(ep);
	afk_send(ep, FIELD_PREP(RBEP_TYPE, RBEP_INIT));

	ret = wait_for_completion_timeout(&ep->started,
					  msecs_to_jiffies(afk_timeout_ms(ep)));
	if (ret <= 0 && ep->dcp->hw.iomfb_method_profile ==
	    DCP_IOMFB_METHODS_H17P_EXTERNAL)
		dev_warn(ep->dcp->dev,
			 "external AFK startup ep=%#x tx_ready=%u rx_ready=%u bytes=%zu\n",
			 ep->endpoint, ep->txbfr.ready, ep->rxbfr.ready, ep->bfr_size);
	if (ret <= 0)
		return -ETIMEDOUT;
	else
		return 0;
}

static void afk_getbuf(struct apple_dcp_afkep *ep, u64 message)
{
	u32 size = FIELD_GET(GETBUF_SIZE, message) << BLOCK_SHIFT;
	u16 tag = FIELD_GET(GETBUF_TAG, message);
	u64 reply;

	trace_afk_getbuf(ep, size, tag);

	if (ep->bfr) {
		dev_err(ep->dcp->dev,
			"Got GETBUF message but buffer already exists\n");
		return;
	}

	/* An unstopped adopted session owns this ring until the machine resets. */
	if (ep->dcp->afk_alloc) {
		ep->bfr = ep->dcp->afk_alloc(ep->dcp, size, &ep->bfr_dma);
		if (IS_ERR(ep->bfr))
			ep->bfr = NULL;
		ep->bfr_owned = false;
	} else {
		ep->bfr = dma_alloc_coherent(ep->dcp->dev, size, &ep->bfr_dma, GFP_KERNEL);
		ep->bfr_owned = !!ep->bfr;
	}
	if (!ep->bfr) {
		dev_err(ep->dcp->dev, "Failed to allocate %d bytes buffer\n",
			size);
		return;
	}

	ep->bfr_size = size;
	ep->bfr_tag = tag;

	reply = FIELD_PREP(RBEP_TYPE, RBEP_GETBUF_ACK);
	reply |= FIELD_PREP(GETBUF_ACK_DVA, ep->bfr_dma);
	afk_send(ep, reply);
}

static void afk_init_rxtx(struct apple_dcp_afkep *ep, u64 message,
			  struct afk_ringbuffer *bfr)
{
	u32 base = FIELD_GET(INITRB_OFFSET, message) << BLOCK_SHIFT;
	u32 size = FIELD_GET(INITRB_SIZE, message) << BLOCK_SHIFT;
	u16 tag = FIELD_GET(INITRB_TAG, message);
	u32 bufsz, end, stride;
	u8 *hdr;

	if (tag != ep->bfr_tag) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: expected tag 0x%x but got 0x%x\n",
			ep->endpoint, ep->bfr_tag, tag);
		return;
	}

	if (bfr->ready) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: buffer is already initialized\n",
			ep->endpoint);
		return;
	}

	if (!ep->bfr || base >= ep->bfr_size || size < sizeof(u32)) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: invalid ring base 0x%x or size 0x%x\n",
			ep->endpoint, base, size);
		return;
	}

	end = base + size;
	if (end > ep->bfr_size) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: requested end 0x%x > max size 0x%lx\n",
			ep->endpoint, end, ep->bfr_size);
		return;
	}

	hdr = (u8 *)ep->bfr + base;
	dma_rmb();
	bufsz = le32_to_cpu(READ_ONCE(*(__le32 *)hdr));
	if (afk_ring_stride(size, bufsz, &stride)) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: invalid ring payload size 0x%x of 0x%x\n",
			ep->endpoint, bufsz, size);
		return;
	}
	if (bufsz < BIT(BLOCK_SHIFT)) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: ring cannot hold an entry\n",
			ep->endpoint);
		return;
	}
	if (bfr == &ep->rxbfr) {
		/* Receive dispatch cannot recurse on the ordered endpoint queue. */
		ep->rx_scratch = kmalloc(bufsz, GFP_KERNEL);
		if (!ep->rx_scratch)
			return;
	}

	bfr->rptr = (__le32 *)(hdr + stride);
	bfr->wptr = (__le32 *)(hdr + 2 * stride);
	bfr->buf = hdr + 3 * stride;
	bfr->bufsz = bufsz;
	bfr->stride = stride;
	bfr->ready = true;

	if (ep->rxbfr.ready && ep->txbfr.ready)
		afk_send(ep, FIELD_PREP(RBEP_TYPE, RBEP_START));
}

/* The TX write pointer has moved from @old to @new, which is another place in the ring. */
void afk_tx_published_locked(struct apple_dcp_afkep *ep, u32 old, u32 new)
{
	lockdep_assert_held(&ep->lock);
	ep->tx_published += new > old ? new - old : ep->txbfr.bufsz - old + new;
}

/* Caller has closed host publication and settled ordinary commands first. */
int afk_v27_sleep_check(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	unsigned int i;
	int ret = 0;

	if (!ep || !ep->wire_v2 || !ep->txbfr.ready || !ep->rxbfr.ready ||
	    !ep->txbfr.buf || !ep->txbfr.rptr || !ep->txbfr.wptr ||
	    !ep->rxbfr.buf || !ep->rxbfr.rptr || !ep->rxbfr.wptr)
		return -ENODEV;
	spin_lock_irqsave(&ep->lock, flags);
	if (ep->stopping || ep->sleep_waiting || ep->sleep_poisoned ||
	    ep->compact_tx_desync || ep->compact_rx.received ||
	    atomic_read_acquire(&ep->sleep_jobs) || work_busy(&ep->service_work) ||
	    !list_empty(&ep->compact_cmds) || ep->compact_orphans)
		ret = -EBUSY;
	if (!ret && ep->sleep_closed) {
		dma_rmb();
		if (READ_ONCE(*ep->rxbfr.rptr) != READ_ONCE(*ep->rxbfr.wptr) ||
		    READ_ONCE(*ep->txbfr.rptr) != READ_ONCE(*ep->txbfr.wptr))
			ret = -EBUSY;
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	/*
	 * An external processor's AV and DP interfaces are the firmware's to end: one that has
	 * not answered does not hold the sleep (afk_v27_sleep_unanswered() counts them).
	 */
	for (i = 0; !ret && !ep->v27_closed_teardown && i < ep->num_channels; i++) {
		struct apple_epic_service *srv = &ep->services[i];

		spin_lock_irqsave(&srv->lock, flags);
		if (!bitmap_empty(srv->cmd_map, MAX_PENDING_CMDS) ||
		    srv->pending_open)
			ret = -EBUSY;
		spin_unlock_irqrestore(&srv->lock, flags);
	}
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(afk_v27_sleep_check);

/* The interfaces of @ep with a call not answered or an opening not finished. */
unsigned int afk_v27_sleep_unanswered(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	unsigned int i, n = 0;

	if (!ep)
		return 0;
	for (i = 0; i < ep->num_channels; i++) {
		struct apple_epic_service *srv = &ep->services[i];

		spin_lock_irqsave(&srv->lock, flags);
		if (!bitmap_empty(srv->cmd_map, MAX_PENDING_CMDS) || srv->pending_open)
			n++;
		spin_unlock_irqrestore(&srv->lock, flags);
	}
	return n;
}

int afk_v27_sleep_control(struct apple_dcp_afkep *ep, bool open)
{
	struct afk_qe *hdr;
	unsigned long flags;
	u32 rptr, wptr, next, old;
	u8 payload[12] = {};
	int ret;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) ||
	    !ep || !ep->dcp->v27_sleep_transport ||
	    ep->dcp->fw_compat != DCP_FIRMWARE_V_27_0)
		return -EOPNOTSUPP;
	ret = afk_v27_sleep_check(ep);
	if (ret)
		return ret;
	mutex_lock(&ep->tx_lock);
	spin_lock_irqsave(&ep->lock, flags);
	/* A callback reply may have failed since the inventory check. */
	if (ep->stopping || ep->sleep_poisoned || ep->sleep_waiting) {
		ret = -EBUSY;
		goto out_tx_unlock;
	}
	if (ep->sleep_closed == !open) {
		ret = -EALREADY;
		goto out_tx_unlock;
	}
	dma_rmb();
	rptr = le32_to_cpu(READ_ONCE(*ep->txbfr.rptr));
	old = wptr = le32_to_cpu(READ_ONCE(*ep->txbfr.wptr));
	if (!afk_ring_ptrs_valid(rptr, wptr, ep->txbfr.bufsz, ep->txbfr.stride) ||
	    ep->txbfr.bufsz > 0x10000 || ep->txbfr.stride < 32 ||
	    (ep->txbfr.stride & (ep->txbfr.stride - 1)) ||
	    ep->txbfr.bufsz % ep->txbfr.stride ||
	    ep->txbfr.bufsz - wptr < sizeof(*hdr)) {
		ret = -EPROTO;
		goto out_tx_unlock;
	}
	/* Use the existing dummy-header wrap format and keep one slot empty. */
	next = ALIGN(wptr + sizeof(*hdr) + sizeof(payload), ep->txbfr.stride);
	if (next > ep->txbfr.bufsz)
		next = ep->txbfr.stride;
	else if (next == ep->txbfr.bufsz)
		next = 0;
	if ((wptr < rptr && next >= rptr) ||
	    (wptr >= rptr && next <= wptr && next >= rptr)) {
		ret = -EAGAIN;
		goto out_tx_unlock;
	}
	hdr = ep->txbfr.buf + wptr;
	hdr->magic = cpu_to_le32(QE_MAGIC);
	hdr->size = cpu_to_le32(sizeof(payload));
	hdr->channel = 0;
	hdr->type = 0;
	if (sizeof(*hdr) + sizeof(payload) > ep->txbfr.bufsz - wptr) {
		memcpy(ep->txbfr.buf, hdr, sizeof(*hdr));
		hdr = ep->txbfr.buf;
	}
	payload[0] = ep->qe_seq++;
	put_unaligned_le32(4, payload + 4);
	put_unaligned_le32(open ? 4 : 2, payload + 8);
	memcpy(hdr->data, payload, sizeof(payload));
	reinit_completion(&ep->sleep_done);
	ep->sleep_expected = open ? 5 : 3;
	ep->sleep_waiting = true;
	dma_wmb();
	WRITE_ONCE(*ep->txbfr.wptr, cpu_to_le32(next));
	afk_tx_published_locked(ep, old, next);
	dma_wmb();
	/* Return the transport's send error; a published entry still poisons it. */
	ret = apple_rtkit_send_message(ep->dcp->rtk, ep->endpoint,
		FIELD_PREP(RBEP_TYPE, RBEP_RECV) | (u64)rptr << 32 |
		(u64)next << 16 | old, NULL, true);
	spin_unlock_irqrestore(&ep->lock, flags);
	mutex_unlock(&ep->tx_lock);
	if (!ret && !wait_for_completion_timeout(&ep->sleep_done,
						 msecs_to_jiffies(250)))
		ret = -ETIMEDOUT;
	spin_lock_irqsave(&ep->lock, flags);
	if (ret) {
		ep->sleep_poisoned = true;
		ep->sleep_waiting = false;
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	return ret;

out_tx_unlock:
	spin_unlock_irqrestore(&ep->lock, flags);
	mutex_unlock(&ep->tx_lock);
	return ret;
}

/* Channel/type zero, three words, length four, code 2/3 or 4/5.
 * The sender's sequence is NOT echoed; there is no transaction ID. Never
 * retry a timed-out exchange in the same endpoint lifetime.
 */
bool afk_v27_sleep_reply(struct apple_dcp_afkep *ep, u32 channel,
			       u32 type, const u8 *data, size_t size)
{
	unsigned long flags;
	u8 code;

	if (!IS_ENABLED(CONFIG_APPLE_SOC_SLEEP) ||
	    !ep->dcp->v27_sleep_transport || channel || type ||
	    size != 12 || get_unaligned_le32(data + 4) != 4 ||
	    get_unaligned_le16(data + 2))
		return false;
	code = data[8];
	if (code != 3 && code != 5)
		return false;
	spin_lock_irqsave(&ep->lock, flags);
	if (!ep->stopping && !ep->sleep_poisoned &&
	    ep->sleep_waiting && code == ep->sleep_expected) {
		ep->sleep_waiting = false;
		ep->sleep_closed = code == 3;
		complete(&ep->sleep_done);
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	return true;
}

static bool afk_recv(struct apple_dcp_afkep *ep)
{
	struct afk_qe *hdr;
	u32 rptr, wptr;
	u32 magic, size, channel, type;

	if (!ep->rxbfr.ready) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: got RECV but not ready\n",
			ep->endpoint);
		return false;
	}

	rptr = le32_to_cpu(*ep->rxbfr.rptr);
	wptr = le32_to_cpu(*ep->rxbfr.wptr);
	trace_afk_recv_rwptr_pre(ep, rptr, wptr);

	if (!afk_ring_ptrs_valid(rptr, wptr, ep->rxbfr.bufsz, ep->rxbfr.stride)) {
		dev_warn_ratelimited(ep->dcp->dev,
				     "AFK[ep:%02x]: invalid receive ring pointers: rptr 0x%x wptr 0x%x\n",
				     ep->endpoint, rptr, wptr);
		return false;
	}

	if (rptr == wptr)
		return false;

	dma_rmb();

	hdr = ep->rxbfr.buf + rptr;
	magic = le32_to_cpu(hdr->magic);
	size = le32_to_cpu(hdr->size);
	trace_afk_recv_qe(ep, rptr, magic, size);

	if (magic != QE_MAGIC) {
		dev_warn(ep->dcp->dev, "AFK[ep:%02x]: invalid queue entry magic: 0x%x\n",
			 ep->endpoint, magic);
		return false;
	}

	/*
	 * If there's not enough space for the payload the co-processor inserted
	 * the current dummy queue entry and we have to advance to the next one
	 * which will contain the real data.
	*/
	if (!afk_ring_payload_fits(rptr, size, ep->rxbfr.bufsz)) {
		rptr = 0;
		hdr = ep->rxbfr.buf + rptr;
		magic = le32_to_cpu(hdr->magic);
		size = le32_to_cpu(hdr->size);
		trace_afk_recv_qe(ep, rptr, magic, size);

		if (magic != QE_MAGIC) {
			dev_warn(ep->dcp->dev,
				 "AFK[ep:%02x]: invalid next queue entry magic: 0x%x\n",
				 ep->endpoint, magic);
			return false;
		}
	}

	if (!afk_ring_payload_fits(rptr, size, ep->rxbfr.bufsz)) {
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: queue entry of 0x%x bytes at 0x%x out of bounds\n",
			 ep->endpoint, size, rptr);
		return false;
	}

	channel = le32_to_cpu(hdr->channel);
	type = le32_to_cpu(hdr->type);
	/*
	 * Publishing rptr releases this entry to the firmware. Handlers can
	 * sleep and send replies, so retain a private copy before allowing
	 * the producer to reuse the ring storage.
	 */
	memcpy(ep->rx_scratch, hdr->data, size);

	rptr = afk_ring_advance(rptr, sizeof(*hdr) + size,
				ep->rxbfr.bufsz, ep->rxbfr.stride);

	dma_mb();

	*ep->rxbfr.rptr = cpu_to_le32(rptr);
	trace_afk_recv_rwptr_post(ep, rptr, wptr);

	afk_recv_handle(ep, channel, type, ep->rx_scratch, size);

	return true;
}

static bool afk_recv_entry(void *ep)
{
	return afk_recv(ep);
}

static void afk_recv_drain(struct apple_dcp_afkep *ep)
{
	unsigned int budget = afk_ring_drain_budget(ep->rxbfr.bufsz,
						    ep->rxbfr.stride);

	if (afk_ring_drain(afk_recv_entry, ep, budget) == budget &&
	    ep->rxbfr.ready && le32_to_cpu(*ep->rxbfr.rptr) != le32_to_cpu(*ep->rxbfr.wptr))
		dev_warn_ratelimited(ep->dcp->dev,
				     "AFK[ep:%02x]: receive ring did not drain in one pass\n",
				     ep->endpoint);
}

static void afk_handle_rx_word(struct apple_dcp_afkep *ep, u64 message)
{
	u16 type = FIELD_GET(RBEP_TYPE, message);

	switch (type) {
	case RBEP_INIT_ACK:
		break;

	case RBEP_START_ACK:
		/* 14.7 may queue messages before it acks the start. */
		if (dcp_fw_is_14_7(ep->dcp) && ep->rxbfr.ready)
			afk_recv_drain(ep);
		complete_all(&ep->started);
		break;

	case RBEP_SHUTDOWN_ACK:
		complete_all(&ep->stopped);
		break;

	case RBEP_GETBUF:
		afk_getbuf(ep, message);
		break;

	case RBEP_INIT_TX:
		afk_init_rxtx(ep, message, &ep->txbfr);
		break;

	case RBEP_INIT_RX:
		afk_init_rxtx(ep, message, &ep->rxbfr);
		break;

	case RBEP_RECV:
		afk_recv_drain(ep);
		break;

	case RBEP_SPACE_AVAILABLE:
		/* The compact sender polls the shared consumer pointer. */
		if (!afk_compact_capable(ep))
			goto unknown;
		break;

	case RBEP_WAIT_FOR_SPACE:
		/*
		 * Compact endpoints ask for a wakeup when their ring fills:
		 * drain and publish rptr before acknowledging.
		 */
		if (!afk_compact_capable(ep))
			goto unknown;
		afk_recv_drain(ep);
		dma_wmb();
		afk_send(ep, FIELD_PREP(RBEP_TYPE, RBEP_SPACE_AVAILABLE));
		break;

	default:
unknown:
		dev_err(ep->dcp->dev,
			"Received unknown AFK message type: 0x%x\n", type);
	}
}

static void afk_rx_ring_worker(struct work_struct *work_)
{
	struct apple_dcp_afkep *ep =
		container_of(work_, struct apple_dcp_afkep, rx_work);
	unsigned int budget = ARRAY_SIZE(ep->rx_ring);
	unsigned long flags;
	u64 message;

	for (;;) {
		spin_lock_irqsave(&ep->lock, flags);
		if (ep->stopping || !ep->rx_admitted) {
			ep->rx_work_queued = false;
			atomic_dec_return_release(&ep->sleep_jobs);
			spin_unlock_irqrestore(&ep->lock, flags);
			return;
		}
		if (!budget--) {
			/* Yield to flush_workqueue() and finish remaining words next turn. */
			queue_work(ep->wq, &ep->rx_work);
			spin_unlock_irqrestore(&ep->lock, flags);
			return;
		}
		message = ep->rx_ring[ep->rx_head];
		ep->rx_head = (ep->rx_head + 1) % ARRAY_SIZE(ep->rx_ring);
		ep->rx_count--;
		ep->rx_admitted--;
		spin_unlock_irqrestore(&ep->lock, flags);

		afk_handle_rx_word(ep, message);
	}
}

static void afk_receive_message_worker(struct work_struct *work_)
{
	struct afk_receive_message_work *work =
		container_of(work_, struct afk_receive_message_work, work);

	afk_handle_rx_word(work->ep, work->message);
	atomic_dec_return_release(&work->ep->sleep_jobs);
	kfree(work);
}

int afk_receive_message_early(struct apple_dcp_afkep *ep, u64 message)
{
	unsigned long flags;

	if (!ep)
		return -ENODEV;

	spin_lock_irqsave(&ep->lock, flags);
	if (ep->stopping || !ep->wq) {
		spin_unlock_irqrestore(&ep->lock, flags);
		return -ESHUTDOWN;
	}
	if (ep->rx_paused)
		ep->late_rx = true;
	if (ep->rx_count == ARRAY_SIZE(ep->rx_ring)) {
		spin_lock(&ep->dcp->afk_tx_lock);
		ep->rx_failed = true;
		ep->tx_paused = true;
		ep->dcp->afk_rx_failed = true;
		ep->dcp->afk_tx_closed = true;
		spin_unlock(&ep->dcp->afk_tx_lock);
		spin_unlock_irqrestore(&ep->lock, flags);
		return -ENOSPC;
	}
	ep->rx_ring[(ep->rx_head + ep->rx_count) % ARRAY_SIZE(ep->rx_ring)] = message;
	ep->rx_count++;
	if (!ep->rx_paused) {
		ep->rx_admitted = ep->rx_count;
		if (!ep->rx_work_queued) {
			ep->rx_work_queued = true;
			atomic_inc(&ep->sleep_jobs);
			queue_work(ep->wq, &ep->rx_work);
		}
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	return 0;
}

int afk_receive_message(struct apple_dcp_afkep *ep, u64 message)
{
	struct afk_receive_message_work *work;
	unsigned long flags;

	if (!ep)
		return -ENODEV;

	// TODO: comment why decoupling from rtkit thread is required here
	work = kzalloc(sizeof(*work), GFP_KERNEL);
	if (!work)
		return -ENOMEM;

	work->ep = ep;
	work->message = message;
	INIT_WORK(&work->work, afk_receive_message_worker);
	spin_lock_irqsave(&ep->lock, flags);
	if (ep->stopping) {
		spin_unlock_irqrestore(&ep->lock, flags);
		kfree(work);
		return -ESHUTDOWN;
	}
	atomic_inc(&ep->sleep_jobs);
	queue_work(ep->wq, &work->work);
	spin_unlock_irqrestore(&ep->lock, flags);

	return 0;
}
EXPORT_SYMBOL_IF_KUNIT(afk_receive_message);

/* Called after RX and the ordered endpoint worker have been joined. */
bool afk_host_idle(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	unsigned int i;
	bool idle = true;

	spin_lock_irqsave(&ep->lock, flags);
	if (ep->rxbfr.ready)
		idle = READ_ONCE(*ep->rxbfr.rptr) == READ_ONCE(*ep->rxbfr.wptr);
	if (ep->txbfr.ready)
		idle &= READ_ONCE(*ep->txbfr.rptr) == READ_ONCE(*ep->txbfr.wptr);
	spin_unlock_irqrestore(&ep->lock, flags);
	for (i = 0; i < AFK_MAX_CHANNEL && idle; i++) {
		struct apple_epic_service *service = &ep->services[i];

		spin_lock_irqsave(&service->lock, flags);
		idle = bitmap_empty(service->cmd_map, MAX_PENDING_CMDS);
		spin_unlock_irqrestore(&service->lock, flags);
	}
	return idle;
}

int afk_pause_tx(struct apple_dcp_afkep *ep)
{
	struct afk_compact_cmd *cmd;
	unsigned long flags;
	bool busy = false;
	int fail = 0;
	u32 i;

	if (IS_ERR_OR_NULL(ep))
		return 0;

	spin_lock_irqsave(&ep->lock, flags);
	if (ep->stopping) {
		spin_unlock_irqrestore(&ep->lock, flags);
		return -ESHUTDOWN;
	}
	fail = afk_tx_failed_locked(ep);
	if (fail) {
		ep->tx_paused = true;
		spin_unlock_irqrestore(&ep->lock, flags);
		return fail;
	}
	if (ep->tx_active) {
		spin_unlock_irqrestore(&ep->lock, flags);
		return -EBUSY;
	}
	ep->tx_paused = true;
	spin_unlock_irqrestore(&ep->lock, flags);

	if (ep->wq)
		flush_workqueue(ep->wq);
	if (ep->tx_wq)
		flush_workqueue(ep->tx_wq);

	spin_lock_irqsave(&ep->lock, flags);
	fail = afk_tx_failed_locked(ep);
	/* Pairs with release decrements in RX and compact reply workers. */
	if (fail || ep->tx_active || atomic_read_acquire(&ep->sleep_jobs) ||
	    work_busy(&ep->service_work)) {
		busy = true;
	} else {
		list_for_each_entry(cmd, &ep->compact_cmds, node) {
			if (!cmd->orphan) {
				busy = true;
				break;
			}
		}
	}
	if (busy && !fail)
		ep->tx_paused = false;
	spin_unlock_irqrestore(&ep->lock, flags);
	if (busy)
		return fail ?: -EBUSY;

	for (i = 0; i < AFK_MAX_CHANNEL; i++) {
		struct apple_epic_service *service = &ep->services[i];

		spin_lock_irqsave(&service->lock, flags);
		busy = !bitmap_empty(service->cmd_map, MAX_PENDING_CMDS);
		spin_unlock_irqrestore(&service->lock, flags);
		if (busy) {
			spin_lock_irqsave(&ep->lock, flags);
			fail = afk_tx_failed_locked(ep);
			if (!fail)
				ep->tx_paused = false;
			spin_unlock_irqrestore(&ep->lock, flags);
			return fail ?: -EBUSY;
		}
	}
	return 0;
}

int afk_pause_recheck(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	bool busy;

	if (IS_ERR_OR_NULL(ep))
		return 0;

	if (ep->wq)
		flush_workqueue(ep->wq);
	if (ep->tx_wq)
		flush_workqueue(ep->tx_wq);

	spin_lock_irqsave(&ep->lock, flags);
	/* Pairs with release decrements in RX and compact reply workers. */
	busy = ep->tx_active || atomic_read_acquire(&ep->sleep_jobs) ||
	       work_busy(&ep->service_work);
	spin_unlock_irqrestore(&ep->lock, flags);
	return busy ? -EBUSY : 0;
}

void afk_pause_rx(struct apple_dcp_afkep *ep)
{
	unsigned long flags;

	if (IS_ERR_OR_NULL(ep))
		return;

	spin_lock_irqsave(&ep->lock, flags);
	ep->rx_paused = true;
	ep->late_rx = false;
	/* Keep already-admitted ring words; discard only unadmitted deferred words. */
	ep->rx_count = ep->rx_admitted;
	if (!ep->rx_admitted)
		ep->rx_head = 0;
	spin_unlock_irqrestore(&ep->lock, flags);

	if (ep->wq)
		flush_workqueue(ep->wq);
	if (ep->tx_wq)
		flush_workqueue(ep->tx_wq);
}

static bool afk_pause_rx_workers_busy_locked(struct apple_dcp_afkep *ep)
{
	/* Pairs with release decrements in RX and compact reply workers. */
	return ep->rx_admitted || ep->tx_active ||
	       atomic_read_acquire(&ep->sleep_jobs) ||
	       ep->compact_rx.received ||
	       work_busy(&ep->service_work);
}

int afk_pause_rx_check(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	bool busy;

	if (IS_ERR_OR_NULL(ep))
		return 0;

	spin_lock_irqsave(&ep->lock, flags);
	busy = ep->late_rx || ep->rx_count ||
	       afk_pause_rx_workers_busy_locked(ep);
	spin_unlock_irqrestore(&ep->lock, flags);
	return busy ? -EBUSY : 0;
}

int afk_pause_rx_quiescent(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	bool busy;

	if (IS_ERR_OR_NULL(ep))
		return 0;

	spin_lock_irqsave(&ep->lock, flags);
	busy = ep->rx_failed || afk_pause_rx_workers_busy_locked(ep);
	for (u32 i = ep->rx_admitted; !busy && i < ep->rx_count; i++) {
		u64 msg = ep->rx_ring[(ep->rx_head + i) % ARRAY_SIZE(ep->rx_ring)];

		if (FIELD_GET(RBEP_TYPE, msg) != RBEP_RECV)
			busy = true;
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	return busy ? -EBUSY : 0;
}

void afk_discard_rx_ring(struct apple_dcp_afkep *ep)
{
	u32 rptr, wptr;

	if (IS_ERR_OR_NULL(ep))
		return;

	if (!ep->rxbfr.ready || !ep->rxbfr.rptr || !ep->rxbfr.wptr)
		return;

	rptr = le32_to_cpu(READ_ONCE(*ep->rxbfr.rptr));
	wptr = le32_to_cpu(READ_ONCE(*ep->rxbfr.wptr));
	if (!afk_ring_ptrs_valid(rptr, wptr, ep->rxbfr.bufsz, ep->rxbfr.stride))
		return;

	if (rptr == wptr)
		return;

	dma_rmb();
	WRITE_ONCE(*ep->rxbfr.rptr, cpu_to_le32(wptr));
	dma_wmb();
}

static void afk_reset_ring_locked(struct afk_ringbuffer *bfr)
{
	u32 rptr, wptr;

	if (!bfr->ready || !bfr->rptr || !bfr->wptr)
		return;

	dma_rmb();
	rptr = le32_to_cpu(READ_ONCE(*bfr->rptr));
	wptr = le32_to_cpu(READ_ONCE(*bfr->wptr));
	if (afk_ring_ptrs_valid(rptr, wptr, bfr->bufsz, bfr->stride)) {
		if (rptr != wptr) {
			WRITE_ONCE(*bfr->rptr, cpu_to_le32(wptr));
			dma_wmb();
		}
	} else {
		WRITE_ONCE(*bfr->rptr, 0);
		WRITE_ONCE(*bfr->wptr, 0);
		dma_wmb();
	}
}

/*
 * Reset an AFK endpoint's host transport, waiters, and shared rings after its
 * firmware crashed and was stopped cold (mailbox off, CPU stopped). Leaves the
 * endpoint marked sleep_closed with empty rings so the next V27 wake can reopen
 * its session without replacing the retained ring allocation.
 */
void afk_v27_reset_crashed(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	u32 i;

	if (IS_ERR_OR_NULL(ep))
		return;

	for (i = 0; i < AFK_MAX_CHANNEL; i++)
		afk_service_abort_waiters(&ep->services[i]);
	spin_lock_irqsave(&ep->lock, flags);
	afk_compact_reset_crashed_locked(ep);
	spin_unlock_irqrestore(&ep->lock, flags);

	if (ep->wq)
		flush_workqueue(ep->wq);
	flush_work(&ep->service_work);
	if (ep->tx_wq)
		flush_workqueue(ep->tx_wq);

	for (i = 0; i < ep->num_channels; i++) {
		if (ep->services[i].pending_open)
			afk_discard_pending_open(&ep->services[i]);
	}
	afk_compact_rx_reset(ep);
	afk_reclaim_orphaned_cmds(ep);

	mutex_lock(&ep->tx_lock);
	spin_lock_irqsave(&ep->lock, flags);
	ep->rx_head = 0;
	ep->rx_count = 0;
	ep->rx_admitted = 0;
	ep->rx_work_queued = false;
	ep->rx_failed = false;
	ep->tx_paused = false;
	ep->rx_paused = false;
	ep->late_rx = false;
	ep->sleep_waiting = false;
	ep->sleep_poisoned = false;
	ep->sleep_expected = 0;
	afk_compact_reset_crashed_locked(ep);
	afk_reset_ring_locked(&ep->rxbfr);
	afk_reset_ring_locked(&ep->txbfr);
	ep->sleep_closed = true;
	spin_unlock_irqrestore(&ep->lock, flags);
	mutex_unlock(&ep->tx_lock);
}
EXPORT_SYMBOL_IF_KUNIT(afk_v27_reset_crashed);

void afk_compact_rx_reset(struct apple_dcp_afkep *ep)
{
	void *data;
	unsigned long flags;

	if (IS_ERR_OR_NULL(ep))
		return;

	if (ep->wq)
		flush_workqueue(ep->wq);

	spin_lock_irqsave(&ep->lock, flags);
	data = ep->compact_rx_data;
	ep->compact_rx_data = NULL;
	memset(&ep->compact_rx, 0, sizeof(ep->compact_rx));
	spin_unlock_irqrestore(&ep->lock, flags);
	kvfree(data);
}

void afk_resume_rx(struct apple_dcp_afkep *ep, bool replay)
{
	unsigned long flags;

	if (IS_ERR_OR_NULL(ep))
		return;

	spin_lock_irqsave(&ep->lock, flags);
	ep->rx_paused = false;
	ep->late_rx = false;
	if (replay && !ep->stopping && ep->wq) {
		ep->rx_admitted = ep->rx_count;
		if (ep->rx_admitted && !ep->rx_work_queued) {
			ep->rx_work_queued = true;
			atomic_inc(&ep->sleep_jobs);
			queue_work(ep->wq, &ep->rx_work);
		}
	} else {
		ep->rx_head = 0;
		ep->rx_count = 0;
		ep->rx_admitted = 0;
	}
	spin_unlock_irqrestore(&ep->lock, flags);
}

int afk_resume_tx(struct apple_dcp_afkep *ep)
{
	unsigned long flags;
	int ret;

	if (IS_ERR_OR_NULL(ep))
		return 0;

	spin_lock_irqsave(&ep->lock, flags);
	ret = afk_tx_failed_locked(ep);
	if (!ret)
		ep->tx_paused = false;
	spin_unlock_irqrestore(&ep->lock, flags);
	return ret;
}

void afk_block_tx(struct apple_dcp_afkep *ep)
{
	unsigned long flags;

	if (IS_ERR_OR_NULL(ep))
		return;

	spin_lock_irqsave(&ep->lock, flags);
	ep->tx_paused = true;
	spin_unlock_irqrestore(&ep->lock, flags);
}

void afk_flush_rx(struct apple_dcp_afkep *ep)
{
	if (IS_ERR_OR_NULL(ep))
		return;
	if (ep->wq)
		flush_workqueue(ep->wq);
	if (ep->tx_wq)
		flush_workqueue(ep->tx_wq);
}
