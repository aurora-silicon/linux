// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#include <linux/bitfield.h>
#include <linux/cleanup.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include <kunit/visibility.h>

#include "afk-internal.h"
#include "dcp-hdcp-drv.h"

/*
 * Compact EPIC, as the desktop 26.x firmware (T6041, M4 Pro/Max) speaks it
 * on its system and auxiliary endpoints.  A message is a transport header
 * (sequence, flags, interface, total length) followed by the timestamp, a
 * sub-header and the payload; messages longer than a fragment arrive in
 * fragments that repeat the header.  Services announce themselves with
 * type 0x11 and are opened with type 0x12; commands, replies and calls
 * carry a status/length descriptor whose status the reply echoes.
 *
 * Only DCP_FIRMWARE_V_26_6_DESKTOP endpoints switch to it, on the first
 * compact message they receive.
 */
bool afk_compact_capable(struct apple_dcp_afkep *ep)
{
	/*
	 * An adopted J713 external DCP runs compact EPIC on its auxiliary
	 * endpoints too, and the J700 (H17P) and firmware 27 external
	 * processors on their audio endpoint, as the desktop 26.x one does.
	 */
	return ep->dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP ||
	       (ep->dcp->fw_compat == DCP_FIRMWARE_M4 && ep->dcp->afk_alloc) ||
	       ((ep->dcp->hw.iomfb_method_profile == DCP_IOMFB_METHODS_H17P_EXTERNAL ||
		 dcp_is_v27_external(ep->dcp)) &&
		ep->endpoint == AV_AUDIO_ENDPOINT_DESKTOP);
}

bool afk_compact_av_capable(struct apple_dcp *dcp)
{
	return (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
		dcp->desktop_external) ||
	       dcp->hw.iomfb_method_profile == DCP_IOMFB_METHODS_H17P_EXTERNAL ||
	       dcp_is_v27_external(dcp);
}

u32 afk_compact_next_status(struct apple_epic_service *service)
{
	unsigned long flags;
	u32 status;

	spin_lock_irqsave(&service->lock, flags);
	status = (u32)service->cmd_tag++ << 8;
	spin_unlock_irqrestore(&service->lock, flags);

	return status;
}

/* The caller holds ep->lock. */
static void afk_fail_commands_locked(struct apple_dcp_afkep *ep, int error)
{
	struct afk_compact_cmd *cmd, *tmp;

	list_for_each_entry_safe(cmd, tmp, &ep->compact_cmds, node) {
		list_del_init(&cmd->node);
		/* Nobody waits for an orphan: it goes. */
		if (cmd->orphan) {
			WRITE_ONCE(ep->compact_orphans, ep->compact_orphans - 1);
			kfree(cmd);
			continue;
		}
		cmd->status = error;
		complete(&cmd->done);
	}
	wake_up_all(&ep->compact_orphan_wq);
}

/* Give up on the late replies of @ep's timed-out compact commands. */
unsigned int afk_compact_orphans_drop(struct apple_dcp_afkep *ep)
{
	struct afk_compact_cmd *cmd, *tmp;
	unsigned int dropped = 0;
	unsigned long flags;

	spin_lock_irqsave(&ep->lock, flags);
	list_for_each_entry_safe(cmd, tmp, &ep->compact_cmds, node) {
		if (!cmd->orphan)
			continue;
		list_del_init(&cmd->node);
		WRITE_ONCE(ep->compact_orphans, ep->compact_orphans - 1);
		kfree(cmd);
		dropped++;
	}
	spin_unlock_irqrestore(&ep->lock, flags);
	wake_up_all(&ep->compact_orphan_wq);
	if (dropped)
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: %u timed-out command(s) still unanswered, dropped\n",
			 ep->endpoint, dropped);
	return dropped;
}

/* Whether a timed-out compact command of @ep still waits for its reply. */
bool afk_compact_orphans_pending(struct apple_dcp_afkep *ep)
{
	return READ_ONCE(ep->compact_orphans);
}

/* Wake the waiters for @ep's late replies, to check what else they wait for. */
void afk_late_replies_wake(struct apple_dcp_afkep *ep)
{
	wake_up_all(&ep->compact_orphan_wq);
}

void afk_cancel_commands(struct apple_dcp_afkep *ep)
{
	unsigned long flags;

	spin_lock_irqsave(&ep->lock, flags);
	ep->compact_shutting_down = true;
	afk_fail_commands_locked(ep, -ESHUTDOWN);
	spin_unlock_irqrestore(&ep->lock, flags);
}

/*
 * Reset compact command state after the coprocessor crashed and was stopped
 * cold, so the endpoint can be reopened on the next wake without staying
 * latched in compact_shutting_down or compact_tx_desync.
 */
void afk_compact_reset_crashed_locked(struct apple_dcp_afkep *ep)
{
	lockdep_assert_held(&ep->lock);
	ep->compact_tx_desync = false;
	ep->compact_reply_bytes = 0;
	afk_fail_commands_locked(ep, -ESHUTDOWN);
}

/*
 * A message was sent only in part: the firmware waits for the rest, and a
 * new message header would be taken as its continuation.  Fail what is in
 * flight and refuse further sends; the endpoint stays unusable until it is
 * started again.
 */
static void afk_compact_tx_desync(struct apple_dcp_afkep *ep, int error)
{
	unsigned long flags;

	spin_lock_irqsave(&ep->lock, flags);
	if (!ep->compact_tx_desync)
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: compact message sent in part (%d); endpoint unusable until restarted\n",
			ep->endpoint, error);
	ep->compact_tx_desync = true;
	afk_fail_commands_locked(ep, -EIO);
	spin_unlock_irqrestore(&ep->lock, flags);
}

static int afk_send_compact_fragment(struct apple_dcp_afkep *ep, u16 intf_id,
				     const void *body, size_t size, u32 total,
				     bool allow_closed)
{
	struct epic_compact_hdr *chdr;
	struct afk_qe *qhdr;
	unsigned long flags;
	void *message;
	size_t message_size, advance;
	u32 rptr, wptr, old_wptr;
	u64 doorbell;
	bool desynced = false;
	int ret = 0;

	lockdep_assert_held(&ep->tx_lock);

	if (!ep->txbfr.ready || !ep->txbfr.stride)
		return -EIO;

	message_size = offsetof(struct epic_compact_hdr, timestamp) + size;
	message = kzalloc(message_size, GFP_KERNEL);
	if (!message)
		return -ENOMEM;

	chdr = message;
	chdr->intf_id = cpu_to_le16(intf_id);
	chdr->length = cpu_to_le32(total);
	memcpy(message + offsetof(struct epic_compact_hdr, timestamp), body, size);

	spin_lock_irqsave(&ep->lock, flags);
	if (ep->compact_shutting_down || ep->stopping ||
	    (!allow_closed &&
	     READ_ONCE(ep->dcp->sleep_v27_closed) != DCP_V27_TX_LIVE)) {
		ret = -ESHUTDOWN;
		goto out_unlock;
	}
	ret = afk_tx_failed_locked(ep);
	if (ret)
		goto out_unlock;
	if (ep->compact_tx_desync) {
		ret = -EIO;
		goto out_unlock;
	}

	dma_rmb();
	rptr = le32_to_cpu(READ_ONCE(*ep->txbfr.rptr));
	wptr = le32_to_cpu(READ_ONCE(*ep->txbfr.wptr));
	old_wptr = wptr;
	advance = ALIGN(sizeof(*qhdr) + message_size, ep->txbfr.stride);

	/* Both pointers live in shared memory: never trust them unchecked. */
	if (!afk_ring_ptrs_valid(rptr, wptr, ep->txbfr.bufsz, ep->txbfr.stride) ||
	    ep->txbfr.bufsz - wptr < sizeof(*qhdr)) {
		dev_warn_ratelimited(ep->dcp->dev,
				     "AFK[ep:%02x]: invalid transmit ring pointers: rptr 0x%x wptr 0x%x\n",
				     ep->endpoint, rptr, wptr);
		ret = -EPROTO;
		goto out_unlock;
	}
	if (advance > ep->txbfr.bufsz) {
		ret = -EMSGSIZE;
		goto out_unlock;
	}
	if (wptr < rptr && advance >= rptr - wptr) {
		ret = -EAGAIN;
		goto out_unlock;
	}
	if (wptr >= rptr) {
		bool fits_above = advance < ep->txbfr.bufsz - wptr ||
			(advance == ep->txbfr.bufsz - wptr && rptr != 0);

		if (!fits_above && advance >= rptr) {
			ret = -EAGAIN;
			goto out_unlock;
		}
	}

	chdr->seq = ep->qe_seq++;
	qhdr = ep->txbfr.buf + wptr;
	qhdr->magic = cpu_to_le32(QE_MAGIC);
	qhdr->size = cpu_to_le32(message_size);
	qhdr->channel = cpu_to_le32(0);
	qhdr->type = cpu_to_le32(0);
	wptr += sizeof(*qhdr);

	/* No room for the payload: wrap, repeating the queue entry at 0. */
	if (message_size > ep->txbfr.bufsz - wptr) {
		struct afk_qe *qhdr2 = ep->txbfr.buf;

		memcpy(qhdr2, qhdr, sizeof(*qhdr));
		qhdr = qhdr2;
		wptr = sizeof(*qhdr);
	}

	memcpy(qhdr->data, message, message_size);
	wptr = ALIGN(wptr + message_size, ep->txbfr.stride);
	if (wptr == ep->txbfr.bufsz)
		wptr = 0;

	doorbell = FIELD_PREP(RBEP_TYPE, RBEP_RECV) |
		   ((u64)(rptr & 0xffff) << 32) |
		   ((u64)(wptr & 0xffff) << 16) | (old_wptr & 0xffff);
	spin_lock(&ep->dcp->afk_tx_lock);
	ret = afk_tx_failed_under_tx_lock(ep);
	if (!ret) {
		dma_wmb();
		WRITE_ONCE(*ep->txbfr.wptr, cpu_to_le32(wptr));
		dma_wmb();
		if (!afk_send_may_sleep(ep)) {
			ret = afk_send_raw_locked(ep, doorbell);
			if (ret) {
				ep->compact_tx_desync = true;
				desynced = true;
			}
		}
	}
	spin_unlock(&ep->dcp->afk_tx_lock);
	spin_unlock_irqrestore(&ep->lock, flags);

	if (!ret && afk_send_may_sleep(ep)) {
		/* The firmware's own client rings with RECV and both pointers. */
		ret = afk_send_ret(ep, doorbell);
		if (ret) {
			spin_lock_irqsave(&ep->lock, flags);
			ep->compact_tx_desync = true;
			spin_unlock_irqrestore(&ep->lock, flags);
			desynced = true;
		}
	}
	if (desynced)
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: compact TX doorbell failed: %d\n",
			ep->endpoint, ret);
	kfree(message);
	return ret;

out_unlock:
	spin_unlock_irqrestore(&ep->lock, flags);
	kfree(message);
	return ret;
}

/* One fragment of a compact message (afk_compact_fragment_enqueue()). */
struct afk_compact_fragment {
	struct apple_dcp_afkep *ep;
	u16 intf_id;
	const void *body;
	size_t size;
	u32 total;
	bool allow_closed;
};

static int afk_compact_fragment_enqueue(void *data)
{
	struct afk_compact_fragment *f = data;

	return afk_send_compact_fragment(f->ep, f->intf_id, f->body, f->size,
					 f->total, f->allow_closed);
}

/*
 * Send one complete message.  Fragments carry no offset or tag beyond the
 * repeated interface/length and the per-fragment sequence number, so the
 * fragments of one message must not interleave with another's.
 */
int afk_send_compact(struct apple_dcp_afkep *ep, u16 intf_id, u8 type,
			    u8 category, const void *payload, size_t payload_size,
			    size_t wire_size)
{
	struct epic_compact_sub_hdr *sub;
	size_t total, offset = 0, chunk;
	unsigned long deadline;
	bool waiting_for_space = false;
	void *body;
	int ret = 0;

	if (payload_size > wire_size || wire_size > AFK_COMPACT_MESSAGE_MAX - 16)
		return -EMSGSIZE;
	total = 8 + sizeof(*sub) + wire_size;
	body = kvzalloc(total, GFP_KERNEL);
	if (!body)
		return -ENOMEM;
	sub = body + 8; /* the timestamp precedes the sub-header */
	sub->type = type;
	sub->category = category;
	sub->unk = type == 0x12;
	if (payload_size)
		memcpy(sub + 1, payload, payload_size);

	mutex_lock(&ep->tx_lock);
	deadline = jiffies + msecs_to_jiffies(5000);
	while (offset < total) {
		chunk = min_t(size_t, total - offset, AFK_COMPACT_FRAGMENT_SIZE);
		/*
		 * The first fragment commits the message: a tunnel connect's
		 * call goes out only as the provider admits it, as a V2
		 * command does (dcp_dptx_send_gated()). Each try is one write
		 * to the ring; a wait for its space below is outside the
		 * admission, and the next try checks it again.
		 */
		if (!offset) {
			struct afk_compact_fragment first = {
				.ep = ep, .intf_id = intf_id, .body = body,
				.size = chunk, .total = total,
				.allow_closed = category == 2,
			};

			ret = dcp_dptx_send_gated(ep, afk_compact_fragment_enqueue, &first);
		} else {
			ret = afk_send_compact_fragment(ep, intf_id, body + offset,
							chunk, total,
							category == 2 || offset > 0);
		}
		if (ret == -EAGAIN) {
			if (!waiting_for_space) {
				ret = afk_send_ret(ep, FIELD_PREP(RBEP_TYPE,
								  RBEP_WAIT_FOR_SPACE) |
						       (chunk + offsetof(struct epic_compact_hdr,
									 timestamp)));
				if (ret)
					break;
				waiting_for_space = true;
			}
			if (time_after_eq(jiffies, deadline)) {
				ret = -ETIMEDOUT;
				break;
			}
			/* The firmware advances the shared consumer pointer itself. */
			usleep_range(500, 1000);
			continue;
		}
		if (ret)
			break;
		waiting_for_space = false;
		offset += chunk;
	}
	/* Never start a new header into an unfinished remote assembly. */
	if (ret && offset)
		afk_compact_tx_desync(ep, ret);
	mutex_unlock(&ep->tx_lock);
	kvfree(body);
	return ret;
}

static int afk_start_compact_service(struct apple_epic_service *service)
{
	struct apple_dcp_afkep *ep = service->ep;
	int ret;

	if (!READ_ONCE(ep->compact) || service->started)
		return 0;

	ret = afk_send_compact(ep, service->channel, 0x12, 0, NULL, 0, 0);
	if (!ret)
		WRITE_ONCE(service->started, true);
	return ret;
}

int afk_start_service(struct apple_epic_service *service)
{
	struct apple_dcp_afkep *ep;
	unsigned long flags;
	int ret;

	if (!service || !service->enabled)
		return -EINVAL;
	ep = service->ep;
	if (!READ_ONCE(ep->compact) || service->started)
		return 0;

	spin_lock_irqsave(&ep->lock, flags);
	ret = afk_tx_admit_locked(ep);
	if (ret) {
		spin_unlock_irqrestore(&ep->lock, flags);
		return ret;
	}
	ep->tx_active++;
	spin_unlock_irqrestore(&ep->lock, flags);

	ret = afk_start_compact_service(service);
	spin_lock_irqsave(&ep->lock, flags);
	ep->tx_active--;
	spin_unlock_irqrestore(&ep->lock, flags);
	return ret;
}

/* "prefix:name[:suffix]": match on name, cut or not; "*" takes every other service. */
VISIBLE_IF_KUNIT const struct apple_epic_service_ops *
afk_compact_match_service(struct apple_dcp_afkep *ep, const char *name)
{
	const struct apple_epic_service_ops *ops, *any = NULL;
	const char *service_name;
	size_t len;
	bool cut;

	if (!name[0] || !ep->ops)
		return NULL;

	service_name = strchr(name, ':');
	if (service_name)
		service_name++;
	else
		service_name = name;

	for (ops = ep->ops; ops->name[0]; ops++) {
		if (!strcmp(ops->name, "*")) {
			any = any ?: ops;
			continue;
		}

		len = strlen(ops->name);
		if (strncmp(ops->name, service_name, len))
			continue;
		if (service_name[len] && service_name[len] != ':')
			continue;

		return ops;
	}

	/* An announcement that filled its field may have lost its end. */
	cut = strlen(name) >= AFK_COMPACT_NAME_LEN - 1;
	if (cut)
		for (ops = ep->ops; ops->name[0]; ops++)
			if (afk_compact_cut_of(ops, service_name))
				return ops;

	/* The HDCP services, by name, wherever they are announced. */
	return dcp_hdcp_match_service(ep, service_name, cut) ?: any;
}

/*
 * Whether @service_name, the part after the role of an announcement that
 * filled its field, is the firmware's cut of @ops's long name.
 */
bool afk_compact_cut_of(const struct apple_epic_service_ops *ops, const char *service_name)
{
	size_t len = strlen(service_name);

	return ops->compact_full && len >= AFK_COMPACT_CUT_MIN &&
	       len < strlen(ops->compact_full) &&
	       !strncmp(ops->compact_full, service_name, len);
}

/* A free slot for a newly announced service, or the one it replaces. */
VISIBLE_IF_KUNIT struct apple_epic_service *
afk_compact_slot(struct apple_dcp_afkep *ep,
		 const struct apple_epic_service_ops *ops,
		 const char *name, s64 unit)
{
	u32 gen = READ_ONCE(ep->dcp->afk_power_gen);
	struct apple_epic_service *service;
	unsigned long flags;
	bool hotplug, free;
	u32 i;

	/*
	 * The firmware announces every compact service again under a fresh
	 * interface after a DCP poweron, on every endpoint, without closing
	 * the previous one. The DPDEV, DPAVSERV and AV endpoints (0x27-0x29)
	 * also do so after an external hotplug without a poweron. Replace an
	 * enabled service with the same binding, name and unit in place when
	 * it comes from an earlier poweron, from any announcement on the
	 * hotplug endpoints, or when the service is a singleton (one that is
	 * re-announced on every DP relink and of which only one is ever live,
	 * such as the external DCP's AV interfaces on AV_AUDIO_ENDPOINT_DESKTOP
	 * (0x2b), which a relink across suspend would otherwise pile up until
	 * the endpoint has no slot left). Services announced since the latest
	 * poweron stay: DPAVCTRL announces several services with the same name
	 * and no unit in one generation, and those are siblings, not
	 * replacements.
	 */
	hotplug = ep->endpoint >= 0x27 && ep->endpoint <= 0x29;
	for (i = 0; i < ep->num_channels; i++) {
		service = &ep->services[i];
		if (!service->enabled || service->ops != ops ||
		    service->unit != unit || strcmp(service->name, name))
			continue;
		if (!hotplug && !ops->singleton && service->power_gen == gen)
			continue;
		dev_info(ep->dcp->dev,
			 "AFK[ep:%02x]: replacing compact service %s interface %u\n",
			 ep->endpoint, name, service->channel);
		afk_remove_service_debugfs(service);
		afk_service_retire(service);
		if (service->ops->teardown)
			service->ops->teardown(service);
		/*
		 * Only reuse the retired slot in place once no caller still
		 * pins it or waits on a pending command; otherwise keep its
		 * ops intact until those callers release it and take a free
		 * slot below.
		 */
		spin_lock_irqsave(&service->lock, flags);
		free = !service->users &&
		       bitmap_empty(service->cmd_map, MAX_PENDING_CMDS);
		spin_unlock_irqrestore(&service->lock, flags);
		if (free) {
			WRITE_ONCE(service->power_gen, gen);
			return service;
		}
		break;
	}

	for (i = 0; i < ep->num_channels; i++) {
		service = &ep->services[i];
		spin_lock_irqsave(&service->lock, flags);
		free = !service->enabled && !service->users &&
		       bitmap_empty(service->cmd_map, MAX_PENDING_CMDS);
		spin_unlock_irqrestore(&service->lock, flags);
		if (free) {
			WRITE_ONCE(service->power_gen, gen);
			return service;
		}
	}

	if (ep->num_channels >= AFK_MAX_CHANNEL)
		return NULL;
	service = &ep->services[ep->num_channels++];
	WRITE_ONCE(service->power_gen, gen);
	return service;
}

VISIBLE_IF_KUNIT void afk_recv_handle_compact_init(struct apple_dcp_afkep *ep,
					 u16 channel, const void *payload,
					 size_t payload_size)
{
	char wire_name[33], service_name[33];
	const struct apple_epic_service_ops *ops;
	struct apple_epic_service *service;
	unsigned long flags;
	const char *name;
	char *unit_suffix;
	s64 unit = -1;
	int ret;

	if (payload_size < 32) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: short compact service announcement\n",
			ep->endpoint);
		return;
	}
	if (afk_epic_find_service(ep, channel)) {
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: duplicate compact service on interface %u\n",
			 ep->endpoint, channel);
		return;
	}
	memcpy(wire_name, payload, AFK_COMPACT_NAME_LEN);
	wire_name[AFK_COMPACT_NAME_LEN] = '\0';
	name = strchr(wire_name, ':');
	name = name ? name + 1 : wire_name;
	strscpy(service_name, name, sizeof(service_name));

	unit_suffix = strrchr(service_name, ':');
	if (unit_suffix && !kstrtos64(unit_suffix + 1, 10, &unit))
		*unit_suffix = '\0';
	else
		unit = -1;

	ops = afk_compact_match_service(ep, wire_name);
	if (!ops) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: unable to match compact service %s on interface %u\n",
			ep->endpoint, wire_name, channel);
		return;
	}

	service = afk_compact_slot(ep, ops, service_name, unit);
	if (!service) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: too many enabled compact services\n",
			ep->endpoint);
		return;
	}

	spin_lock_irqsave(&service->lock, flags);
	service->ops = ops;
	service->ep = ep;
	service->channel = channel;
	service->cookie = NULL;
	service->cmd_tag = 0;
	strscpy(service->name, service_name, sizeof(service->name));
	service->unit = unit;
	service->defer_start = ops->defer_start;
	WRITE_ONCE(service->started, false);
	service->torndown = false;
	/* Publish only once admission and compact start succeed. */
	service->enabled = false;
	spin_unlock_irqrestore(&service->lock, flags);

	if (ops->prepare) {
		ret = ops->prepare(service, service_name, service_name, unit);
		if (ret) {
			dev_info(ep->dcp->dev,
				 "AFK[ep:%02x]: compact service %s on interface %u not admitted: %d\n",
				 ep->endpoint, wire_name, channel, ret);
			afk_service_discard(service);
			return;
		}
	}

	if (!service->defer_start) {
		ret = afk_start_compact_service(service);
		if (ret) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: failed to start compact service %u: %d\n",
				ep->endpoint, channel, ret);
			afk_service_discard(service);
			return;
		}
	}

	afk_service_publish(service);
	if (ops->init)
		ops->init(service, service_name, service_name, unit);
	wake_up_all(&ep->service_wq);

	dev_info(ep->dcp->dev,
		 "AFK[ep:%02x]: new compact service %s on interface %u%s\n",
		 ep->endpoint, wire_name, channel,
		 service->defer_start ? " (deferred)" : "");
	afk_populate_service_debugfs(service);
}

/* IOReturn values of a refused call (IOKit's sys_iokit error space) */
#define AFK_IORETURN_NO_DEVICE	0xe00002c0
#define AFK_IORETURN_OFFLINE	0xe00002d7
#define AFK_IORETURN_NOT_READY	0xe00002d8

/*
 * An interface that is offline or not there (yet) is -ENODEV, as a call to
 * an interface already gone is; anything else the firmware refused, -EREMOTEIO.
 */
static int afk_compact_refusal_errno(u32 ioreturn)
{
	switch (ioreturn) {
	case AFK_IORETURN_NO_DEVICE:
	case AFK_IORETURN_OFFLINE:
	case AFK_IORETURN_NOT_READY:
		return -ENODEV;
	default:
		return -EREMOTEIO;
	}
}

static void afk_recv_handle_compact_reply(struct apple_dcp_afkep *ep,
					  u16 channel, u8 type,
					  const void *payload,
					  size_t payload_size)
{
	const struct epic_compact_desc *desc = payload;
	const struct epic_service_call *call = NULL;
	struct afk_compact_cmd *pending, *match = NULL;
	unsigned long flags;
	size_t copy_size;
	bool refused;

	if (payload_size < sizeof(*desc)) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: compact reply is missing its descriptor\n",
			ep->endpoint);
		return;
	}

	if (payload_size >= sizeof(*desc) + sizeof(*call)) {
		call = (const void *)(desc + 1);
		if (le32_to_cpu(call->magic) != EPIC_SERVICE_CALL_MAGIC)
			call = NULL;
	}

	/*
	 * A call the firmware refuses is answered with its descriptor alone:
	 * the request's status, and an IOReturn where the length goes (an
	 * audio interface the firmware is replacing answers an Open with
	 * kIOReturnOffline). It carries no call header, so it matches by its
	 * status only.
	 */
	refused = payload_size == sizeof(*desc);

	spin_lock_irqsave(&ep->lock, flags);
	list_for_each_entry(pending, &ep->compact_cmds, node) {
		if (pending->channel != channel || pending->type != type)
			continue;
		if (pending->request_status != le32_to_cpu(desc->status))
			continue;
		if (pending->service_call && !refused &&
		    (!call || pending->group != le16_to_cpu(call->group) ||
		     pending->command != le32_to_cpu(call->command)))
			continue;
		match = pending;
		break;
	}
	if (!match) {
		spin_unlock_irqrestore(&ep->lock, flags);
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: unexpected compact reply %02x on interface %u\n",
			 ep->endpoint, type, channel);
		return;
	}

	list_del_init(&match->node);
	/* The late reply of a timed-out command is its orphan's. */
	if (match->orphan) {
		WRITE_ONCE(ep->compact_orphans, ep->compact_orphans - 1);
		spin_unlock_irqrestore(&ep->lock, flags);
		dev_dbg(ep->dcp->dev,
			"AFK[ep:%02x]: late reply to timed-out call group %u cmd %u on interface %u: status %#x\n",
			ep->endpoint, match->group, match->command, channel,
			le32_to_cpu(desc->status));
		wake_up_all(&ep->compact_orphan_wq);
		kfree(match);
		return;
	}
	if (refused && match->service_call) {
		u32 ioreturn = le32_to_cpu(desc->length);

		match->retcode = ioreturn;
		match->status = afk_compact_refusal_errno(ioreturn);
		complete(&match->done);
		spin_unlock_irqrestore(&ep->lock, flags);
		dev_dbg(ep->dcp->dev,
			"AFK[ep:%02x]: call group %u cmd %u on interface %u refused: %#x\n",
			ep->endpoint, match->group, match->command, channel, ioreturn);
		return;
	}
	match->retcode = le32_to_cpu(desc->status);
	match->status = 0;
	if (call && le32_to_cpu(call->data_len) >
	    payload_size - sizeof(*desc) - sizeof(*call)) {
		match->status = -EMSGSIZE;
	} else {
		copy_size = min(match->output_len, payload_size - sizeof(*desc));
		if (copy_size && match->output)
			memcpy(match->output, desc + 1, copy_size);
		match->copied = copy_size;
	}
	complete(&match->done);
	spin_unlock_irqrestore(&ep->lock, flags);
}

/*
 * A reply to a firmware call, sent from the endpoint's transmit queue: a
 * send may wait for ring space, which the receive worker frees by draining
 * the other direction.
 */
struct afk_compact_reply {
	struct work_struct work;
	struct apple_dcp_afkep *ep;
	u16 channel;
	size_t size;
	u8 data[];
};

/*
 * Replies wait on the transmit queue for ring space that only the firmware
 * frees, while the receive worker keeps taking calls, so what is queued
 * needs a limit of its own. One message is at most AFK_COMPACT_MESSAGE_MAX
 * bytes and the receive side assembles one at a time; the queued replies
 * together get the same room. A reply is never larger than its call, so
 * any single call fits when nothing else is queued, and the calls the
 * firmware makes are a small fraction of that even in a burst.
 */
static bool afk_compact_reply_reserve(struct apple_dcp_afkep *ep, size_t size)
{
	guard(spinlock_irqsave)(&ep->lock);
	if (size > AFK_COMPACT_MESSAGE_MAX ||
	    ep->compact_reply_bytes > AFK_COMPACT_MESSAGE_MAX - size)
		return false;
	ep->compact_reply_bytes += size;
	return true;
}

static void afk_compact_reply_release(struct apple_dcp_afkep *ep, size_t size)
{
	guard(spinlock_irqsave)(&ep->lock);
	ep->compact_reply_bytes -= size;
}

/*
 * A call that gets no reply leaves the firmware waiting on it, so a
 * coordinated sleep must not run against it afterwards.
 */
static void afk_compact_call_unanswered(struct apple_dcp_afkep *ep)
{
	if (!ep->dcp->v27_sleep_transport)
		return;
	guard(spinlock_irqsave)(&ep->lock);
	ep->sleep_poisoned = true;
}

static void afk_compact_reply_worker(struct work_struct *work)
{
	struct afk_compact_reply *r = container_of(work, struct afk_compact_reply, work);
	int ret;

	ret = afk_send_compact(r->ep, r->channel, EPIC_SUBTYPE_STD_SERVICE, 2,
			       r->data, r->size, r->size);
	if (ret) {
		dev_err(r->ep->dcp->dev,
			"AFK[ep:%02x]: failed to reply to compact service call: %d\n",
			r->ep->endpoint, ret);
		afk_compact_call_unanswered(r->ep);
	}
	afk_compact_reply_release(r->ep, r->size);
	atomic_dec_return_release(&r->ep->sleep_jobs);
	kvfree(r);
}

static void afk_recv_handle_compact_call(struct apple_dcp_afkep *ep,
					 u16 channel, const void *payload,
					 size_t payload_size)
{
	const struct epic_compact_desc *request_desc = payload;
	const struct epic_service_call *call;
	struct epic_compact_desc *reply_desc;
	struct epic_service_call *reply_call;
	struct apple_epic_service *service;
	size_t inner_size, call_size;
	struct afk_compact_reply *r;
	u16 group;
	u32 command;
	void *reply;
	int ret;

	if (payload_size < sizeof(*request_desc) + sizeof(*call) || !ep->tx_wq)
		return;

	call = payload + sizeof(*request_desc);
	inner_size = payload_size - sizeof(*request_desc);
	call_size = le32_to_cpu(call->data_len);
	if (le32_to_cpu(call->magic) != EPIC_SERVICE_CALL_MAGIC ||
	    inner_size < sizeof(*call) + call_size) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: malformed compact service call on interface %u\n",
			ep->endpoint, channel);
		return;
	}
	group = le16_to_cpu(call->group);
	command = le32_to_cpu(call->command);

	if (!afk_compact_reply_reserve(ep, payload_size)) {
		dev_warn_ratelimited(ep->dcp->dev,
				     "AFK[ep:%02x]: too many replies queued, dropping compact service %u call %u:%u\n",
				     ep->endpoint, channel, group, command);
		afk_compact_call_unanswered(ep);
		return;
	}
	r = kvzalloc(struct_size(r, data, payload_size), GFP_KERNEL);
	if (!r) {
		afk_compact_reply_release(ep, payload_size);
		afk_compact_call_unanswered(ep);
		return;
	}
	INIT_WORK(&r->work, afk_compact_reply_worker);
	r->ep = ep;
	r->channel = channel;
	r->size = payload_size;
	reply = r->data;
	reply_desc = reply;
	reply_desc->status = request_desc->status;
	reply_call = reply + sizeof(*reply_desc);
	memcpy(reply_call, call, sizeof(*call));

	service = afk_service_get(afk_epic_find_service(ep, channel));
	if (service && service->ops->call_v2)
		ret = service->ops->call_v2(service, group, command, call + 1,
					    call_size, reply_call + 1, call_size);
	else if (service && service->ops->call && !group)
		ret = service->ops->call(service, command, call + 1, call_size,
					 reply_call + 1, call_size);
	else
		ret = -EOPNOTSUPP;
	if (service)
		afk_service_put(service);
	if (ret == -EOPNOTSUPP)
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: no handler for compact service %u call %u:%u\n",
			 ep->endpoint, channel, group, command);
	if (ret)
		reply_desc->status = cpu_to_le32(ret);

	atomic_inc(&ep->sleep_jobs);
	queue_work(ep->tx_wq, &r->work);
}

/* A serialized report starts at its serialization header, without a command descriptor. */
VISIBLE_IF_KUNIT bool afk_compact_report_dictionary(const void *payload, size_t size)
{
	return size >= 2 * sizeof(u32) && get_unaligned_le32(payload) == 0xd3 &&
	       ((get_unaligned_le32(payload + sizeof(u32)) >> 24) & 0x1f) == 1;
}

/*
 * A bare compact report starts with the service-call header. Its magic
 * is at the usual offset from the start of the payload.
 */
static bool afk_compact_report_service_call(const void *payload, size_t size)
{
	const struct epic_service_call *call = payload;

	return size >= sizeof(*call) &&
	       get_unaligned_le32(&call->magic) == EPIC_SERVICE_CALL_MAGIC;
}

VISIBLE_IF_KUNIT void afk_recv_compact_message(struct apple_dcp_afkep *ep, u16 intf_id,
				     const void *body, size_t size)
{
	const struct epic_compact_sub_hdr *sub = body + 8;
	struct apple_epic_service *service;
	const void *payload = sub + 1;
	size_t payload_size = size - 8 - sizeof(*sub);

	if (sub->category == 0 && sub->type == 0x11) {
		afk_recv_handle_compact_init(ep, intf_id, payload, payload_size);
		return;
	}
	if (sub->category == 1 && sub->type == EPIC_SUBTYPE_STD_SERVICE) {
		afk_recv_handle_compact_call(ep, intf_id, payload, payload_size);
		return;
	}
	if (sub->category == 2) {
		afk_recv_handle_compact_reply(ep, intf_id, sub->type, payload,
					      payload_size);
		return;
	}
	if (sub->category == 0) {
		/* Preserve bare dictionaries and EPIC call headers; others carry a descriptor. */
		if (sub->type == EPIC_SUBTYPE_STD_SERVICE &&
		    payload_size >= sizeof(struct epic_compact_desc) &&
		    !afk_compact_report_dictionary(payload, payload_size) &&
		    !afk_compact_report_service_call(payload, payload_size)) {
			payload += sizeof(struct epic_compact_desc);
			payload_size -= sizeof(struct epic_compact_desc);
		}
		service = afk_service_get(afk_epic_find_service(ep, intf_id));
		if (service && service->ops->report)
			service->ops->report(service, sub->type, payload,
					     payload_size);
		if (service)
			afk_service_put(service);
		return;
	}

	dev_dbg(ep->dcp->dev,
		"AFK[ep:%02x]: unhandled compact message %02x:%02x on interface %u\n",
		ep->endpoint, sub->category, sub->type, intf_id);
}

/* True if @data was a compact message (or fragment) and has been handled. */
bool afk_recv_handle_compact(struct apple_dcp_afkep *ep, u32 channel,
				    u32 type, const void *data, size_t data_size)
{
	const struct epic_compact_hdr *hdr = data;
	const size_t header_size = offsetof(struct epic_compact_hdr, timestamp);
	struct afk_fragment_state *s = &ep->compact_rx;
	const struct epic_compact_sub_hdr *sub;
	u32 offset, total;
	u16 intf_id;
	int ret;

	if (!afk_compact_capable(ep) || channel || type ||
	    data_size < header_size)
		return false;
	total = le32_to_cpu(hdr->length);
	intf_id = le16_to_cpu(hdr->intf_id);
retry:
	offset = s->received;
	/* Eight-byte empty control messages occur in the firmware's traffic. */
	if (!offset && total == 8 && data_size == header_size + 8)
		return true;
	/* A message starts with its timestamp and a plausible sub-header. */
	if (!offset) {
		sub = data + header_size + 8;
		if (data_size < header_size + 8 + sizeof(*sub) || sub->category > 2) {
			if (!READ_ONCE(ep->compact))
				return false;
			ret = -EPROTO;
			goto discard;
		}
	}
	ret = afk_fragment_accept(s, intf_id, hdr->seq, total,
				  data_size - header_size);
	if (ret < 0) {
		if (!READ_ONCE(ep->compact) && !offset)
			return false;
		/*
		 * A fragment that does not continue the message in assembly
		 * may start the next one, e.g. after a firmware restart: drop
		 * the partial message and take this one as a fresh start.
		 */
		if (offset) {
			dev_err_ratelimited(ep->dcp->dev,
				"AFK[ep:%02x]: compact message on interface %u abandoned at %u of %u bytes: %d\n",
				ep->endpoint, s->intf_id, offset, s->total, ret);
			kvfree(ep->compact_rx_data);
			ep->compact_rx_data = NULL;
			memset(s, 0, sizeof(*s));
			goto retry;
		}
		goto discard;
	}
	WRITE_ONCE(ep->compact, true);
	if (!offset && ret == 1) {
		memset(s, 0, sizeof(*s));
		afk_recv_compact_message(ep, intf_id, data + header_size, total);
		return true;
	}
	if (!offset) {
		ep->compact_rx_data = kvzalloc(total, GFP_KERNEL);
		if (!ep->compact_rx_data) {
			ret = -ENOMEM;
			goto discard;
		}
	}
	memcpy(ep->compact_rx_data + offset, data + header_size,
	       data_size - header_size);
	if (ret == 1) {
		void *message = ep->compact_rx_data;

		ep->compact_rx_data = NULL;
		memset(s, 0, sizeof(*s));
		afk_recv_compact_message(ep, intf_id, message, total);
		kvfree(message);
	}
	return true;

discard:
	dev_err_ratelimited(ep->dcp->dev,
		"AFK[ep:%02x]: invalid compact fragment intf=%u seq=%u total=%u offset=%u: %d\n",
		ep->endpoint, intf_id, hdr->seq, total, offset, ret);
	kvfree(ep->compact_rx_data);
	ep->compact_rx_data = NULL;
	memset(s, 0, sizeof(*s));
	return true;
}

/*
 * A command on a compact endpoint: the payload behind a descriptor whose
 * status the reply echoes.  @retcode is the reply's status.
 */
int afk_send_compact_command(struct apple_epic_service *service, u8 type,
				    const void *payload, size_t payload_len,
				    void *output, size_t output_len,
				    u32 request_status, u32 *retcode,
				    size_t *copied, unsigned long timeout)
{
	struct apple_dcp_afkep *ep = service->ep;
	const struct epic_service_call *call = payload;
	struct afk_compact_cmd pending, *orphan = NULL;
	struct epic_compact_desc *desc;
	size_t wire_size = max(payload_len, output_len);
	unsigned long waited, flags;
	void *wrapped;
	int ret;

	wrapped = kvzalloc(sizeof(*desc) + wire_size, GFP_KERNEL);
	if (!wrapped)
		return -ENOMEM;
	/* Ready to stand in for this command if it times out. */
	if (READ_ONCE(ep->compact_keep_orphans)) {
		orphan = kzalloc_obj(*orphan);
		/* Without its orphan a timeout could not be kept apart: not sent. */
		if (!orphan) {
			kvfree(wrapped);
			return -ENOMEM;
		}
	}
	desc = wrapped;
	desc->status = cpu_to_le32(request_status);
	desc->length = cpu_to_le32(wire_size);
	if (payload_len)
		memcpy(desc + 1, payload, payload_len);

	memset(&pending, 0, sizeof(pending));
	INIT_LIST_HEAD(&pending.node);
	init_completion(&pending.done);
	pending.channel = service->channel;
	pending.type = type;
	pending.request_status = request_status;
	pending.output = output;
	pending.output_len = output_len;
	pending.status = -EINPROGRESS;
	if (payload_len >= sizeof(*call) &&
	    le32_to_cpu(call->magic) == EPIC_SERVICE_CALL_MAGIC) {
		pending.service_call = true;
		pending.group = le16_to_cpu(call->group);
		pending.command = le32_to_cpu(call->command);
	}

	spin_lock_irqsave(&ep->lock, flags);
	ret = 0;
	if (ep->compact_shutting_down || ep->stopping ||
	    READ_ONCE(ep->dcp->sleep_v27_closed) != DCP_V27_TX_LIVE)
		ret = -ESHUTDOWN;
	else if (ep->tx_paused || ep->rx_paused)
		ret = -EBUSY;
	if (ret) {
		spin_unlock_irqrestore(&ep->lock, flags);
		goto out;
	}
	list_add_tail(&pending.node, &ep->compact_cmds);
	spin_unlock_irqrestore(&ep->lock, flags);

	ret = afk_send_compact(ep, service->channel, type, 1, wrapped,
			       sizeof(*desc) + payload_len,
			       sizeof(*desc) + wire_size);
	if (ret)
		goto remove_pending;

	waited = wait_for_completion_timeout(&pending.done, timeout);
	spin_lock_irqsave(&ep->lock, flags);
	if (!waited && !list_empty(&pending.node)) {
		/*
		 * An orphan takes the command's place, so that its late
		 * reply never completes a later identical command.
		 */
		if (orphan) {
			INIT_LIST_HEAD(&orphan->node);
			init_completion(&orphan->done);
			orphan->channel = pending.channel;
			orphan->type = pending.type;
			orphan->service_call = pending.service_call;
			orphan->group = pending.group;
			orphan->command = pending.command;
			orphan->request_status = pending.request_status;
			orphan->orphan = true;
			list_replace_init(&pending.node, &orphan->node);
			WRITE_ONCE(ep->compact_orphans, ep->compact_orphans + 1);
			orphan = NULL;
		} else {
			list_del_init(&pending.node);
		}
		pending.status = -ETIMEDOUT;
	}
	ret = pending.status;
	if (retcode)
		*retcode = pending.retcode;
	if (copied)
		*copied = pending.copied;
	spin_unlock_irqrestore(&ep->lock, flags);
	goto out;

remove_pending:
	spin_lock_irqsave(&ep->lock, flags);
	if (!list_empty(&pending.node))
		list_del_init(&pending.node);
	spin_unlock_irqrestore(&ep->lock, flags);
out:
	kfree(orphan);
	kvfree(wrapped);
	return ret;
}
