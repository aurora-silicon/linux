// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kconfig.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <linux/soc/apple/dart.h>

#include <kunit/visibility.h>

#include "afk-internal.h"
#include "afkv2-codec.h"
#include "dcp-hdcp-drv.h"
#include "trace.h"

void afk_service_retry(struct apple_dcp_afkep *ep)
{
	unsigned long flags;

	if (!ep || !ep->wire_v2 ||
	    (!dcp_is_ext26(ep->dcp) && ep != ep->dcp->dcpavservep))
		return;
	spin_lock_irqsave(&ep->lock, flags);
	if (!ep->stopping)
		queue_work(ep->wq, &ep->service_work);
	spin_unlock_irqrestore(&ep->lock, flags);
}
EXPORT_SYMBOL_IF_KUNIT(afk_service_retry);

void afk_remove_service_debugfs(struct apple_epic_service *srv)
{
	debugfs_remove_recursive(srv->debugfs.entry);
	srv->debugfs.entry = NULL;
}

static const struct apple_epic_service_ops *
afk_match_service(struct apple_dcp_afkep *ep, const char *name)
{
	const struct apple_epic_service_ops *ops;

	if (!name || !name[0])
		return NULL;
	if (!ep->ops)
		return NULL;

	for (ops = ep->ops; ops->name[0]; ops++) {
		if (strcmp(ops->name, name))
			continue;

		return ops;
	}

	return dcp_hdcp_match_service(ep, name, false);
}

struct apple_epic_service *afk_epic_find_service(struct apple_dcp_afkep *ep,
						     u32 channel)
{
	struct apple_epic_service *service;
	u32 i;

	for (i = 0; i < ep->num_channels; i++) {
		service = &ep->services[i];
		if (afk_service_matches(service, channel))
			return service;
	}

	return NULL;
}

VISIBLE_IF_KUNIT bool afk_epic_channel_retired(struct apple_dcp_afkep *ep, u32 channel)
{
	u32 i;

	for (i = 0; i < ep->num_channels; i++)
		if (afk_service_retired(&ep->services[i], channel))
			return true;

	return false;
}

/*
 * Record @state for the command in @cmd in the ticket following it, if it
 * still follows that command (struct afk_ticket). Under the service's lock.
 */
void afk_ticket_set(struct epic_cmd_info *cmd, enum afk_ticket_state state)
{
	if (cmd->ticket && cmd->ticket->seq == cmd->ticket_seq)
		WRITE_ONCE(cmd->ticket->state, state);
}

/*
 * Decide the ticket outcome for a late reply under the service's lock.
 * A ticketed standard service call must pass the same transport status,
 * reply length, and service-header (magic/group/command) validation as
 * the synchronous path before reporting AFK_TICKET_DONE.
 */
static enum afk_ticket_state
afk_late_ticket_state(const struct apple_dcp_afkep *ep,
		      const struct epic_cmd_info *cmd)
{
	size_t result_size;

	if (cmd->retcode)
		return AFK_TICKET_REFUSED;
	if (!cmd->ticket || !cmd->service_call)
		return AFK_TICKET_DONE;
	if (!cmd->rxbuf || cmd->rxlen < 64)
		return AFK_TICKET_REFUSED;
	if (ep->wire_v2) {
		size_t min_len = cmd->require_full_reply ? cmd->rxlen : 64;

		if (cmd->reply_length < min_len || cmd->reply_length > cmd->rxlen)
			return AFK_TICKET_REFUSED;
	}
	dma_rmb();
	if (ep->wire_v2 && !cmd->require_full_reply) {
		if (afkv2_service_reply_size(cmd->rxbuf, cmd->reply_length,
					     cmd->service_group,
					     cmd->service_command,
					     cmd->rxlen - 64, &result_size))
			return AFK_TICKET_REFUSED;
		return AFK_TICKET_DONE;
	}
	if (!afkv2_service_header_ok(cmd->rxbuf,
				     ep->wire_v2 ? cmd->reply_length : cmd->rxlen,
				     cmd->service_group, cmd->service_command))
		return AFK_TICKET_REFUSED;
	return AFK_TICKET_DONE;
}

/* Pending identities are owned only by the ordered endpoint workqueue. */
void afk_discard_pending_open(struct apple_epic_service *service)
{
	service->pending_open = false;
	kfree(service->pending_name);
	kfree(service->pending_class);
	service->pending_name = NULL;
	service->pending_class = NULL;
	afk_service_discard(service);
}

static void afk_retry_service_init(struct apple_dcp_afkep *ep)
{
	u32 i;

	for (i = 0; i < ep->num_channels; i++) {
		struct apple_epic_service *service = &ep->services[i];
		const struct apple_epic_service_ops *ops = service->ops;
		int ret;

		if (!service->pending_open)
			continue;
		if (dcp_is_ext26(ep->dcp) &&
		    (!READ_ONCE(ep->dcp->ext26_services_open) ||
		     (ep == ep->dcp->dptxep && !dptx_native_controllers_ready(ep->dcp))))
			continue;
		ret = ops->revalidate ? ops->revalidate(service, service->pending_name,
				      service->pending_class, service->pending_unit) : 0;
		if (ret) {
			afk_discard_pending_open(service);
			continue;
		}
		/* Old replies keep their original slot, tag and buffers until drained. */
		if (afk_epic_find_service(ep, service->channel))
			continue;
		ret = afk_send_epic(ep, service->channel, 0, EPIC_TYPE_NOTIFY,
				    EPIC_CAT_REPORT, AFKV2_OPEN, NULL, 0);
		if (ret) {
			dev_err(ep->dcp->dev, "AFKV2 interface %u deferred OPEN failed: %d\n",
				service->channel, ret);
			afk_discard_pending_open(service);
			continue;
		}
		service->pending_open = false;
		afk_service_publish(service);
		if (ops->init)
			ops->init(service, service->pending_name, service->pending_class,
				  service->pending_unit);
		wake_up_all(&ep->service_wq);
		if (service->enabled)
			afk_populate_service_debugfs(service);
		kfree(service->pending_name);
		kfree(service->pending_class);
		service->pending_name = NULL;
		service->pending_class = NULL;
	}
}

void afk_service_worker(struct work_struct *work)
{
	struct apple_dcp_afkep *ep = container_of(work, struct apple_dcp_afkep, service_work);

	if (!READ_ONCE(ep->stopping))
		afk_retry_service_init(ep);
}

static void afk_recv_handle_teardown(struct apple_dcp_afkep *ep, u32 channel);

VISIBLE_IF_KUNIT void afk_recv_handle_init(struct apple_dcp_afkep *ep, u32 channel,
				 u8 *payload, size_t payload_size)
{
	char name[32];
	s64 epic_unit = -1;
	struct apple_epic_service *service = NULL, *previous;
	unsigned long flags;
	bool retired = false;
	u32 ch_idx;
	const char *service_name = name;
	const char *epic_name = NULL, *epic_class = NULL;
	const struct apple_epic_service_ops *ops;
	struct dcp_parse_ctx ctx;
	u8 *props;
	size_t props_size;

	previous = afk_epic_find_service(ep, channel);
	/*
	 * The 14.7 external role announces its AV service again on the same
	 * channel after a replug: that is a new instance, and the old one is
	 * gone with the sink it served.
	 */
	if (previous && dcp_is_v14_7_external(ep->dcp) && ep == ep->dcp->dcpavservep) {
		afk_recv_handle_teardown(ep, channel);
		previous = afk_epic_find_service(ep, channel);
	}
	if (previous) {
		spin_lock_irqsave(&previous->lock, flags);
		retired = previous->torndown;
		spin_unlock_irqrestore(&previous->lock, flags);
		if (!ep->wire_v2 || ep != ep->dcp->dcpavservep ||
		    !retired || !previous->ops->revalidate)
			return;
	}
	for (ch_idx = 0; ch_idx < ep->num_channels; ch_idx++) {
		struct apple_epic_service *pending = &ep->services[ch_idx];

		if (!pending->pending_open || pending->channel != channel)
			continue;
		if (!pending->ops->revalidate ||
		    !pending->ops->revalidate(pending, pending->pending_name,
					      pending->pending_class, pending->pending_unit))
			return;
		afk_discard_pending_open(pending);
	}

	if (payload_size < sizeof(name)) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: payload too small: %lx\n",
			ep->endpoint, payload_size);
		return;
	}

	strscpy(name, payload, sizeof(name));
	props = payload + sizeof(name);
	props_size = payload_size - sizeof(name);

	/*
	 * in DCP firmware 13.2 DCP reports interface-name as name which starts
	 * with "dispext%d" using -1 s ID for "dcp". In the 12.3 firmware
	 * EPICProviderClass was used. If the init call has props parse them and
	 * use EPICProviderClass to match the service.
	 */
	if (props_size > 36 && !ep->dcp->hw.afk_announced_names) {
		int ret = parse(props, props_size, &ctx);
		if (ret) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: Failed to parse service init props for %s\n",
				ep->endpoint, name);
			return;
		}
		ret = parse_epic_service_init(&ctx, &epic_name, &epic_class, &epic_unit,
					      (ep->dcp->fw_compat == DCP_FIRMWARE_H17P &&
					       !dcp_is_ext26(ep->dcp)) ||
					      ep->dcp->fw_compat == DCP_FIRMWARE_V_27_0,
					      ep->dcp->fw_compat == DCP_FIRMWARE_V_27_0);
		/* These native infrastructure reports have no EPIC identity. */
		if (dcp_is_ext26(ep->dcp) && ret == -ENOENT &&
		    (ep->endpoint == SYSTEM_ENDPOINT ||
		     ep->endpoint == DISP0_ENDPOINT)) {
			dev_dbg(ep->dcp->dev,
				 "native26 AFK ep=%#x interface=%u report=%s has no EPIC identity; ignored\n",
				 ep->endpoint, channel, name);
			return;
		}
		if (ret == -ENOENT &&
		    (ep->dcp->hw.iomfb_method_profile == DCP_IOMFB_METHODS_H17G ||
		     (ep->dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
		      ep->dcp->hw.firmware_compat == DCP_FIRMWARE_H17P) ||
		     ep->dcp->v27_j714s ||
		     (ep->dcp->fw_compat == DCP_FIRMWARE_V_27_0 &&
		      (dcp_has_external_output(ep->dcp) ||
		       ep->dcp->hw.afk_name_fallback)) ||
		     (ep->dcp->v27_sleep_transport && !strcmp(name, "md-manager")))) {
			/*
			 * H17G and firmware-27 T8142 can omit EPIC identity
			 * for powerlog-service. J716c's sleep transport
			 * admits only md-manager by name here.
			 * hw.afk_name_fallback covers firmware-27 internal DCPs
			 * (T6030, T6031, T8122, T8132, T6041).
			 */
			epic_name = NULL;
			epic_class = NULL;
		} else if (ret == -ENOENT && ep->endpoint == SYSTEM_ENDPOINT) {
			/* Firmware 27 on T8112 and T600x reports services without one. */
			dev_dbg(ep->dcp->dev,
				"AFK[ep:%02x]: %s has no EPIC identity; ignored\n",
				ep->endpoint, name);
			return;
		} else if (ret) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: failed to extract init props: %d\n",
				ep->endpoint, ret);
			return;
		} else {
			service_name = epic_class;
		}
	} else {
		service_name = name;
		/*
		 * hw.afk_announced_names: the announced name is the service's
		 * identity, and its handler gets it as the EPIC name.
		 */
		if (ep->dcp->hw.afk_announced_names) {
			epic_name = kstrdup(name, GFP_KERNEL);
			if (!epic_name)
				return;
		}
	}

	/*
	 * The HDCP services go by their EPIC name: their provider classes are
	 * shared with other services (the DP device class also names the AV
	 * device, the interface class names the port controllers).
	 */
	ops = dcp_hdcp_match_service(ep, epic_name, false);
	if (!ops && ep->match_epic_name)
		ops = afk_match_service(ep, epic_name);
	else if (!ops)
		ops = afk_match_service(ep, service_name);
	if (dcp_is_ext26(ep->dcp))
		dev_dbg(ep->dcp->dev,
			 "native26 AFK identity ep=%#x interface=%u name=%s class=%s unit=%lld\n",
			 ep->endpoint, channel, epic_name ?: name, epic_class ?: "", epic_unit);

	/* T6030 14.7: the DPAV controller endpoint binds whatever it announces. */
	if (!ops && ep->dcp->fw_compat == DCP_FIRMWARE_V_14_7 && ep->ops &&
	    !strcmp(ep->ops->name, "dcpav-controller-epic")) {
		dev_info(ep->dcp->dev,
			 "AFK[ep:%02x]: binding unmatched DPAV service %s on channel %d\n",
			 ep->endpoint, service_name, channel);
		ops = ep->ops;
	}

	if (!ops && dcp_is_ext26(ep->dcp) && ep->ops &&
	    !strcmp(ep->ops->name, "native26-observer"))
		ops = ep->ops;
	if (!ops)
		ops = ep->unmatched_ops;
	if (ops && ops->announce_only) {
		dev_dbg(ep->dcp->dev, "AFK[ep:%02x]: observed %s on channel %u without OPEN\n",
			ep->endpoint, service_name, channel);
		goto free;
	}
	if (!ops) {
		if (!strcmp(service_name, "test-service") ||
		    !strcmp(service_name, "aop-test") ||
		    !strcmp(service_name, "dcpexpert-service") ||
		    !strcmp(service_name, "md-manager") ||
		    !strcmp(service_name, "AppleDCPDPTXController"))
			dev_dbg(ep->dcp->dev,
				"AFK[ep:%02x]: ignoring unmatched service %s on channel %d\n",
				ep->endpoint, service_name, channel);
		else
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: unable to match service %s on channel %d\n",
				ep->endpoint, service_name, channel);
		goto free;
	}

	for (ch_idx = 0; ch_idx < AFK_MAX_CHANNEL; ch_idx++) {
		struct apple_epic_service *candidate = &ep->services[ch_idx];

		if (afk_service_reinit(candidate, ep, ops, channel)) {
			service = candidate;
			break;
		}
	}
	if (!service) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: no reusable service slots\n",
			ep->endpoint);
		goto free;
	}
	ep->num_channels = max(ep->num_channels, ch_idx + 1);
	if (ops->prepare) {
		int ret = ops->prepare(service, epic_name, epic_class, epic_unit);

		if (ret) {
			if (ops->optional && ret == -EOPNOTSUPP)
				dev_info(ep->dcp->dev,
					 "AFK optional %s (%s) is unsupported on channel %u\n",
					 ops->name, service_name, channel);
			else
				dev_err(ep->dcp->dev,
					"AFK service %s admission failed: %d (ep=%#x interface=%u name=%s unit=%lld)\n",
					service_name, ret, ep->endpoint, channel, epic_name ?: name, epic_unit);
			afk_service_discard(service);
			goto free;
		}
	}
	if ((previous && retired && ops->revalidate) ||
	    (dcp_is_ext26(ep->dcp) &&
	     (!READ_ONCE(ep->dcp->ext26_services_open) ||
	      (ep == ep->dcp->dptxep && !dptx_native_controllers_ready(ep->dcp))))) {
		/* No reader may use a native interface before its deferred OPEN. */
		WRITE_ONCE(service->enabled, false);
		/* Preserve the admitted identity and its original provider ticket. */
		service->pending_open = true;
		service->pending_name = epic_name;
		service->pending_class = epic_class;
		service->pending_unit = epic_unit;
		afk_service_retry(ep);
		return;
	}
	if (ep->wire_v2 && !ops->open_later) {
		int ret = afk_send_epic(ep, channel, 0, EPIC_TYPE_NOTIFY,
					EPIC_CAT_REPORT, AFKV2_OPEN, NULL, 0);

		if (ret) {
			unsigned long flags;

			if (ops->prepare) {
				afk_service_discard(service);
			} else {
				spin_lock_irqsave(&service->lock, flags);
				service->enabled = false;
				service->torndown = true;
				spin_unlock_irqrestore(&service->lock, flags);
			}
			dev_err(ep->dcp->dev, "AFKV2 interface %u OPEN failed: %d\n",
				channel, ret);
			goto free;
		}
	}
	/*
	 * Only an admitted, opened successor retires the instance it
	 * replaces: a replacement rejected above (no slot, admission or OPEN
	 * failure) leaves the previous instance usable by its owner.
	 */
	for (ch_idx = 0; ch_idx < ep->num_channels; ch_idx++) {
		struct apple_epic_service *old = &ep->services[ch_idx];

		if (old == service)
			continue;
		if (afk_service_held(old, ops)) {
			dev_info(ep->dcp->dev,
				 "AFK[ep:%02x]: %s on channel %u: channel %u is still open, left to its owner\n",
				 ep->endpoint, service_name, channel, old->channel);
			/*
			 * A command waiting on it, such as the owner's Close,
			 * may not be answered now: wake its waiter, as a
			 * supersede does. A Close not yet queued is still sent.
			 */
			afk_service_abort_waiters(old);
			/*
			 * The owner keeps its pin until it has closed the old
			 * instance, but the successor's debugfs directory below
			 * has the same name: unlink the old one now.
			 */
			afk_remove_service_debugfs(old);
			continue;
		}
		if (afk_service_supersede(old, ops, channel)) {
			dev_info(ep->dcp->dev,
				 "AFK[ep:%02x]: %s on channel %u supersedes channel %u\n",
				 ep->endpoint, service_name, channel, old->channel);
			afk_remove_service_debugfs(old);
		}
	}
	if (ops->prepare)
		afk_service_publish(service);
	if (ops->init_props)
		ops->init_props(service, epic_unit, props, props_size);
	if (ops->init)
		ops->init(service, epic_name, epic_class, epic_unit);
	wake_up_all(&ep->service_wq);
	dev_dbg(ep->dcp->dev, "AFK[ep:%02x]: new service %s on channel %d\n",
		 ep->endpoint, service_name, channel);

	afk_populate_service_debugfs(service);

free:
	kfree(epic_name);
	kfree(epic_class);
}

static void afk_recv_handle_teardown(struct apple_dcp_afkep *ep, u32 channel)
{
	struct apple_epic_service *service;
	const struct apple_epic_service_ops *ops;
	unsigned long flags;

	/* Accepted CLOSE/CLOSED supersedes unpublished recovery for this interface. */
	for (u32 i = 0; i < ep->num_channels; i++) {
		struct apple_epic_service *pending = &ep->services[i];

		if (pending->pending_open && pending->channel == channel)
			afk_discard_pending_open(pending);
	}

	service = afk_epic_find_service(ep, channel);
	if (!service) {
		if (afk_epic_channel_retired(ep, channel))
			dev_dbg(ep->dcp->dev, "AFK[ep:%02x]: teardown for retired channel %u\n",
				ep->endpoint, channel);
		else
			dev_warn(ep->dcp->dev, "AFK[ep:%02x]: teardown for unknown channel %u\n",
				 ep->endpoint, channel);
		return;
	}

	afk_remove_service_debugfs(service);

	spin_lock_irqsave(&service->lock, flags);
	if (!service->fw_closed) {
		service->fw_closed = true;
		service->fw_closed_at = ktime_get();
	}
	if (service->torndown) {
		spin_unlock_irqrestore(&service->lock, flags);
		return;
	}
	/* Outstanding commands remain discoverable until their replies arrive. */
	service->torndown = true;
	service->enabled = false;
	afk_service_abort_waiters_locked(service);
	ops = service->ops;
	spin_unlock_irqrestore(&service->lock, flags);

	if (ops->teardown)
		ops->teardown(service);
}

VISIBLE_IF_KUNIT void afk_recv_handle_reply(struct apple_dcp_afkep *ep, u32 channel,
				  u16 tag, void *payload, size_t payload_size)
{
	struct epic_cmd *cmd = payload;
	struct apple_epic_service *service;
	unsigned long flags;
	u8 idx = tag & (ep->wire_v2 ? 0xf : 0xff);
	void *rxbuf, *txbuf;
	dma_addr_t rxbuf_dma, txbuf_dma;
	size_t rxlen, txlen;
	bool late;

	service = afk_epic_find_service(ep, channel);
	if (!service) {
		dev_warn(ep->dcp->dev, "AFK[ep:%02x]: command reply on disabled channel %u\n",
			 ep->endpoint, channel);
		return;
	}

	if (payload_size < sizeof(*cmd)) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: command reply on channel %d too small: %ld\n",
			ep->endpoint, channel, payload_size);
		return;
	}

	if (idx >= MAX_PENDING_CMDS) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: command reply on channel %d out of range: %d\n",
			ep->endpoint, channel, idx);
		return;
	}

	spin_lock_irqsave(&service->lock, flags);
	if (!test_bit(idx, service->cmd_map) || service->cmds[idx].done) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: command reply on channel %d already handled\n",
			ep->endpoint, channel);
		spin_unlock_irqrestore(&service->lock, flags);
		return;
	}

	if (tag != service->cmds[idx].tag) {
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: command reply on channel %d has invalid tag: expected 0x%04x != 0x%04x\n",
			ep->endpoint, channel, tag, service->cmds[idx].tag);
		spin_unlock_irqrestore(&service->lock, flags);
		return;
	}

	service->cmds[idx].done = true;
	service->cmds[idx].retcode = le32_to_cpu(cmd->retcode);
	service->cmds[idx].reply_len = le32_to_cpu(cmd->rxlen);
	service->cmds[idx].reply_len_valid = true;
	late = service->cmds[idx].free_on_ack;
	if (late) {
		/* defer freeing until we're no longer in atomic context */
		rxbuf = service->cmds[idx].rxbuf;
		txbuf = service->cmds[idx].txbuf;
		rxlen = service->cmds[idx].rxlen;
		txlen = service->cmds[idx].txlen;
		rxbuf_dma = service->cmds[idx].rxbuf_dma;
		txbuf_dma = service->cmds[idx].txbuf_dma;
		bitmap_release_region(service->cmd_map, idx, 0);
	} else {
		rxbuf = txbuf = NULL;
		rxlen = txlen = 0;
		/*
		 * Abandoned ext26 commands keep their DMA buffers pinned
		 * (free_on_ack == false, completion == NULL), but a matching
		 * reply still frees the command slot so the service does not
		 * leak all MAX_PENDING_CMDS slots and hit -ENOSPC.
		 */
		if (!service->cmds[idx].completion)
			bitmap_release_region(service->cmd_map, idx, 0);
	}
	if (service->cmds[idx].completion)
		complete(service->cmds[idx].completion);
	/* What its sender follows: see struct afk_ticket. */
	if (late) {
		enum afk_ticket_state state =
			afk_late_ticket_state(ep, &service->cmds[idx]);

		if (state == AFK_TICKET_REFUSED && !service->cmds[idx].retcode)
			dev_warn(ep->dcp->dev,
				 "AFK[ep:%02x]: %s (chan:%u) late service call reply invalid (group %u cmd %u)\n",
				 ep->endpoint, service->ops->name,
				 service->channel,
				 service->cmds[idx].service_group,
				 service->cmds[idx].service_command);
		afk_ticket_set(&service->cmds[idx], state);
	}
	service->cmds[idx].ticket = NULL;

	spin_unlock_irqrestore(&service->lock, flags);

	if (rxbuf && rxlen)
		dma_free_coherent(ep->dcp->dev, rxlen, rxbuf, rxbuf_dma);
	if (txbuf && txlen)
		dma_free_coherent(ep->dcp->dev, txlen, txbuf, txbuf_dma);
	/* The late reply of a timed-out command, which its sender may wait for. */
	if (late) {
		wake_up_all(&ep->compact_orphan_wq);
		if (ep->late_reply_work)
			schedule_work(ep->late_reply_work);
	}
}

/* A call from DCP: one word ahead of the call header AP sends. */
struct epic_std_service_ap_call {
	__le32 unk0;
	struct epic_service_call call;
} __attribute__((packed));
static_assert(sizeof(struct epic_std_service_ap_call) == 68);

static void afk_recv_handle_std_service(struct apple_dcp_afkep *ep, u32 channel,
					u32 type, struct epic_hdr *ehdr,
					struct epic_sub_hdr *eshdr,
					void *payload, size_t payload_size)
{
	struct apple_epic_service *service = afk_epic_find_service(ep, channel);

	if (!service) {
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: std service notify on disabled channel %u\n",
			 ep->endpoint, channel);
		return;
	}
	/*
	 * 14.7 can return only an IOReturn, including after a host timeout or
	 * service teardown. Use the normal result path to release late-ack DMA
	 * and command slots with their original allocation lengths.
	 */
	if (dcp_fw_is_14_7(ep->dcp) &&
	    eshdr->category == EPIC_CAT_REPLY && payload_size >= 4 &&
	    payload_size < sizeof(struct epic_cmd)) {
		struct epic_cmd cmd = {};
		u16 tag = le16_to_cpu(eshdr->tag);

		memcpy(&cmd.retcode, payload, sizeof(cmd.retcode));
		dev_err(ep->dcp->dev,
			"AFK[ep:%02x]: channel %d short reply type %#x tag %#x ret %#x\n",
			ep->endpoint, channel, type, tag, le32_to_cpu(cmd.retcode));
		return afk_recv_handle_reply(ep, channel, tag, &cmd, sizeof(cmd));
	}

	if (service->torndown) {
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: std service notify on torn down service "
			 "(chan:%u)\n", ep->endpoint, channel);
		return;
	}

	if (type == EPIC_TYPE_NOTIFY && eshdr->category == EPIC_CAT_NOTIFY) {
		struct epic_std_service_ap_call *call = payload;
		size_t call_size;
		u32 command;
		void *reply;
		u16 group;
		int ret;

		if (payload_size < sizeof(*call))
			return;

		call_size = le32_to_cpu(call->call.data_len);
		if (payload_size < sizeof(*call) + call_size)
			return;

		group = le16_to_cpu(call->call.group);
		command = le32_to_cpu(call->call.command);

		/*
		 * Command numbers are per group: a group-less .call handler
		 * would take another group's call for a group 0 one. Without
		 * call_v2 there is no handler for it, and AFK cannot guess a
		 * reply, so it gets none, as a call without any handler.
		 */
		if (!service->ops->call_v2 && (group || !service->ops->call)) {
			if (group)
				dev_warn_ratelimited(ep->dcp->dev,
						     "AFK[ep:%02x]: %s (chan:%u) apcall %u:%u has no handler, sending NO reply\n",
						     ep->endpoint, service->ops->name,
						     channel, group, command);
			return;
		}
		reply = kzalloc(payload_size, GFP_KERNEL);
		if (!reply)
			return;

		if (service->ops->call_v2)
			ret = service->ops->call_v2(service, group, command,
						    payload + sizeof(*call),
						    call_size,
						    reply + sizeof(*call),
						    call_size);
		else
			ret = service->ops->call(service, command,
						 payload + sizeof(*call),
						 call_size,
						 reply + sizeof(*call),
						 call_size);
		if (ret) {
			dev_warn(ep->dcp->dev,
				 "AFK[ep:%02x]: %s (chan:%u) apcall %u:%u handler returned %d, sending NO reply\n",
				 ep->endpoint, service->ops->name, channel,
				 group, command, ret);
			kfree(reply);
			return;
		}

		memcpy(reply, call, sizeof(*call));
		afk_send_epic(ep, channel, le16_to_cpu(eshdr->tag),
			      EPIC_TYPE_NOTIFY_ACK, EPIC_CAT_REPLY,
			      EPIC_SUBTYPE_STD_SERVICE, reply, payload_size);
		kfree(reply);

		return;
	}

	if (type == EPIC_TYPE_NOTIFY && eshdr->category == EPIC_CAT_REPORT) {
		if (service->ops->report)
			service->ops->report(service, le16_to_cpu(eshdr->type),
					     payload, payload_size);
		return;
	}

	dev_err(ep->dcp->dev,
		"AFK[ep:%02x]: channel %d received unhandled standard service message: %x / %x\n",
		ep->endpoint, channel, type, eshdr->category);
	if (ep->dcp->hw.iomfb_method_profile !=
	    DCP_IOMFB_METHODS_H17P_EXTERNAL)
		print_hex_dump(KERN_INFO, "AFK: ", DUMP_PREFIX_NONE, 16, 1,
			       payload, payload_size, true);
}

VISIBLE_IF_KUNIT bool afk_validate_h17p_header(const u8 *data, size_t size)
{
	/* The measured length counts bytes after the first eight header bytes. */
	return size >= sizeof(struct epic_hdr) +
		       sizeof(struct epic_sub_hdr_h17p) &&
	       get_unaligned_le32(data + 4) == size - 8;
}

static void afk_v2_status(struct apple_dcp_afkep *ep,
			  const struct afkv2_frame *frame,
			  const struct afkv2_command *command, u32 status)
{
	u8 record[AFKV2_HEADER_SIZE + AFKV2_COMMAND_SIZE + AFKV2_OOB_SIZE];
	size_t size;
	int ret;

	ret = afkv2_encode_error_reply(record, sizeof(record), 0, frame, command,
				       status, &size);
	if (!ret)
		ret = afk_send_epic_token(ep, frame->interface, command->id,
					  EPIC_TYPE_REPLY, EPIC_CAT_REPLY, frame->type,
					  record + AFKV2_HEADER_SIZE,
					  size - AFKV2_HEADER_SIZE, frame->token);
	if (ret)
		dev_warn(ep->dcp->dev, "AFKV2 error reply failed: %d\n", ret);
}

/*
 * A buffer the DCP firmware names that is none of the host's pending command
 * buffers. Only the firmware's own retained mappings are followed, with the
 * permission they grant: a reply is written only where the firmware's leaf
 * allows writes, and a DVA that Linux mapped itself, or that names Linux's RAM,
 * a claimed resource or anything below DRAM (a device's registers, claimed or
 * not), is refused. The copy goes through a write-combined mapping, as the
 * RTKit buffers in the same firmware segments are mapped (dcp_rtk_shmem_setup()):
 * the DCP is not described as DMA-coherent, so a cacheable alias could see
 * stale data.
 */
static int afk_v27_access_remote(struct apple_dcp_afkep *ep, u64 dva, void *buffer,
			   size_t size, bool to_remote, bool copy)
{
	size_t off = 0;

	if (!dva || size > SZ_1M || size > U64_MAX - dva)
		return -EINVAL;
	while (off < size) {
		phys_addr_t pa = 0;
		size_t chunk = min_t(size_t, size - off,
				    PAGE_SIZE - ((dva + off) & ~PAGE_MASK));
		int ret = apple_dart_fw_remote(ep->dcp->dev, dva + off, to_remote, &pa);
		void *cpu;

		if (!ret && (!dcp_fw_phys_in_dram(pa) ||
			     region_intersects(pa, chunk, IORESOURCE_MEM,
					       IORES_DESC_NONE) != REGION_DISJOINT))
			ret = -EACCES;
		if (ret) {
			dev_err_ratelimited(ep->dcp->dev,
				"AFK[ep:%02x]: refused remote buffer %#llx + %#zx (%s): %d\n",
				ep->endpoint, dva, off, to_remote ? "reply" : "request", ret);
			return ret;
		}
		if (!copy) {
			off += chunk;
			continue;
		}
		cpu = memremap(pa, chunk, MEMREMAP_WC);
		if (!cpu)
			return -ENOMEM;
		if (to_remote) {
			memcpy(cpu, buffer + off, chunk);
			dma_wmb();
		} else {
			dma_rmb();
			memcpy(buffer + off, cpu, chunk);
		}
		memunmap(cpu);
		off += chunk;
	}
	return 0;
}

static int afk_v2_access_owned(struct apple_epic_service *service, u64 dva,
			       void *buffer, size_t size, bool to_peer, bool copy)
{
	unsigned long flags;
	unsigned int i;
	int ret = -EACCES;

	if (!service || !service->ep->wire_v2 || size > SZ_1M || (copy && size && !buffer))
		return -EINVAL;
	if (!size)
		return 0;
	spin_lock_irqsave(&service->lock, flags);
	for (i = 0; i < MAX_PENDING_CMDS; i++) {
		struct epic_cmd_info *cmd = &service->cmds[i];
		void *owned = NULL;
		u64 offset;

		if (!test_bit(i, service->cmd_map) || cmd->done)
			continue;
		if (cmd->rxbuf && afkv2_owned_span(cmd->rxbuf_dma, cmd->rxlen, dva, size)) {
			offset = dva - cmd->rxbuf_dma;
			owned = cmd->rxbuf + offset;
		} else if (cmd->txbuf && afkv2_owned_span(cmd->txbuf_dma, cmd->txlen, dva, size)) {
			offset = dva - cmd->txbuf_dma;
			owned = cmd->txbuf + offset;
		}
		if (!owned)
			continue;
		if (!copy) {
			ret = 0;
			break;
		}
		if (to_peer) {
			memcpy(owned, buffer, size);
			dma_wmb();
		} else {
			dma_rmb();
			memcpy(buffer, owned, size);
		}
		ret = 0;
		break;
	}
	spin_unlock_irqrestore(&service->lock, flags);
	/* T6050 callbacks may refer to firmware-owned buffers in the retained DART. */
	if (ret && service->ep->dcp->fw_compat == DCP_FIRMWARE_V_27_0)
		ret = afk_v27_access_remote(service->ep, dva, buffer, size, to_peer, copy);
	if (ret)
		dev_warn_ratelimited(service->ep->dcp->dev,
				     "AFKV2 unowned buffer: ep=%u interface=%u size=%zu write=%u\n",
				     service->ep->endpoint, service->channel, size, to_peer);
	return ret;
}

int afk_v2_copy_owned(struct apple_epic_service *service, u64 dva,
		      void *buffer, size_t size, bool to_peer)
{
	return afk_v2_access_owned(service, dva, buffer, size, to_peer, true);
}

static void afk_v2_callback(struct apple_dcp_afkep *ep,
			    const struct afkv2_frame *frame,
			    const struct afkv2_command *command)
{
	struct apple_epic_service *service;
	const struct epic_service_call *call;
	const u8 *request = command->inline_data;
	u8 *owned_request = NULL, *reply = NULL;
	size_t request_size, response_size, response_body;
	size_t body_size, reply_size;
	u32 status = 0xe00002c7;
	int ret;

	dev_dbg(ep->dcp->dev, "AFKV2 callback sizes: tx=%u rx=%u value=%u inline=%zu\n",
		command->tx_size, command->rx_size, command->value, command->inline_size);
	if (frame->type != EPIC_SUBTYPE_STD_SERVICE ||
	    afkv2_callback_lengths(command, sizeof(*call) + sizeof(u32),
				   SZ_1M - AFKV2_COMMAND_SIZE,
				   &request_size, &response_size))
		goto reject;
	service = afk_service_get(afk_epic_find_service(ep, frame->interface));
	if (!service || READ_ONCE(service->torndown) ||
	    (!service->ops->call && !service->ops->call_v2)) {
		if (service)
			afk_service_put(service);
		goto reject;
	}
	if (command->oob) {
		/* Reject an unowned response destination before any callback side effect. */
		ret = afk_v2_access_owned(service, command->rx_address, NULL,
					  response_size, true, false);
		if (ret)
			goto release;
		owned_request = kmalloc(request_size, GFP_KERNEL);
		if (!owned_request) {
			status = 0xe00002bd;
			goto release;
		}
		ret = afk_v2_copy_owned(service, command->tx_address,
					owned_request, request_size, false);
		if (ret)
			goto release;
		request = owned_request;
	}
	call = (const void *)request;
	body_size = request_size - sizeof(*call);
	if ((le16_to_cpu(call->group) && !service->ops->call_v2) ||
	    le32_to_cpu(call->magic) != EPIC_SERVICE_CALL_MAGIC ||
	    le32_to_cpu(call->data_len) != body_size)
		goto release;
	response_body = response_size - sizeof(*call);
	reply = kzalloc(AFKV2_COMMAND_SIZE + response_size, GFP_KERNEL);
	if (!reply) {
		status = 0xe00002bd;
		goto release;
	}
	reply[1] = command->id;
	memcpy(reply + AFKV2_COMMAND_SIZE, call, sizeof(*call));
	((struct epic_service_call *)(reply + AFKV2_COMMAND_SIZE))->data_len =
		cpu_to_le32(response_body);
	dev_dbg(ep->dcp->dev, "AFKV2 callback begin: group=%u command=%u in=%zu out=%zu\n",
		le16_to_cpu(call->group), le32_to_cpu(call->command), body_size, response_body);
	if (service->ops->call_v2)
		ret = service->ops->call_v2(service, le16_to_cpu(call->group),
					  le32_to_cpu(call->command),
					  request + sizeof(*call), body_size,
					  reply + AFKV2_COMMAND_SIZE + sizeof(*call),
					  response_body);
	else
		ret = service->ops->call(service, le32_to_cpu(call->command),
					 request + sizeof(*call), body_size,
					 reply + AFKV2_COMMAND_SIZE + sizeof(*call), response_body);
	dev_dbg(ep->dcp->dev, "AFKV2 callback end: group=%u command=%u result=%d\n",
		le16_to_cpu(call->group), le32_to_cpu(call->command), ret);
	if (ret)
		goto release;
	reply_size = AFKV2_COMMAND_SIZE + response_size;
	if (command->oob) {
		ret = afk_v2_copy_owned(service, command->rx_address,
					reply + AFKV2_COMMAND_SIZE, response_size, true);
		if (ret)
			goto release;
		ret = afkv2_encode_oob_command(reply, reply_size, command->id,
					       command->rx_address, response_size,
					       command->tx_address, command->tx_size);
		if (ret)
			goto release;
		afkv2_put32(reply + 4, 0);
		reply_size = AFKV2_COMMAND_SIZE + AFKV2_OOB_SIZE;
	}
	ret = afk_send_epic_token(ep, frame->interface, command->id, EPIC_TYPE_REPLY,
				  EPIC_CAT_REPLY, frame->type, reply, reply_size, frame->token);
	kfree(reply);
	kfree(owned_request);
	afk_service_put(service);
	if (ret)
		dev_warn(ep->dcp->dev, "AFKV2 callback reply failed: %d\n", ret);
	return;
release:
	kfree(reply);
	kfree(owned_request);
	afk_service_put(service);
reject:
	if (ep->j516s_panel_service)
		dev_info_ratelimited(ep->dcp->dev,
				     "AFKV2[ep:%02x]: panel callback rejected iface=%u type=%#x oob=%u tx=%u rx=%u status=%#x\n",
				     ep->endpoint, frame->interface, frame->type,
				     command->oob, command->tx_size, command->rx_size, status);
	afk_v2_status(ep, frame, command, status);
}

/* A firmware 27 panel's AV and DP service endpoint (epic/panelavep.c). */
static bool afk_is_panelav(struct apple_dcp_afkep *ep)
{
	return ep->dcp->v27_j714s && ep->endpoint >= 0x20 && ep->endpoint < 0x40 &&
	       READ_ONCE(ep->dcp->panelav[ep->endpoint - 0x20]) == ep;
}

/* A service's own report, e.g. a received CEC frame: a service call without a reply. */
static void afk_v2_report(struct apple_dcp_afkep *ep, const struct afkv2_frame *frame)
{
	struct apple_epic_service *service;

	service = afk_service_get(afk_epic_find_service(ep, frame->interface));
	if (!service)
		return;
	if (service->ops->report)
		service->ops->report(service, frame->type, frame->payload,
				     frame->payload_size);
	afk_service_put(service);
}

static void afk_v2_receive(struct apple_dcp_afkep *ep, u32 channel, u32 type,
			   const void *data, size_t size)
{
	struct afkv2_frame frame;
	struct afkv2_command response;
	struct apple_epic_service *service;
	struct epic_cmd legacy = {};
	unsigned long flags;
	unsigned int slot;
	int ret;

	if (channel || type || afkv2_decode_frame(data, size, false, &frame) ||
	    !frame.interface)
		return;
	if (frame.category == AFKV2_REPORT) {
		if (ep->j516s_panel_service &&
		    READ_ONCE(ep->dcp->sleep_v27_closed) != DCP_V27_TX_LIVE)
			dev_info_ratelimited(ep->dcp->dev,
					     "AFKV2[ep:%02x]: sleep/wake report iface=%u type=%#x flags=%#x len=%zu gate=%d\n",
					     ep->endpoint, frame.interface, frame.type,
					     frame.interface_flags, frame.payload_size,
					     READ_ONCE(ep->dcp->sleep_v27_closed));
		if (frame.type == EPIC_SUBTYPE_ANNOUNCE_H17P)
			afk_recv_handle_init(ep, frame.interface, (void *)frame.payload,
					     frame.payload_size);
		else if ((frame.type == AFKV2_CLOSE && frame.interface_flags == 1) ||
			 ((ep == ep->dcp->dcpavservep || afk_is_panelav(ep) ||
			   ep->v27_closed_teardown || ep->j516s_panel_service) &&
			  afkv2_closed_report(&frame)))
			afk_recv_handle_teardown(ep, frame.interface);
		else if (frame.type == EPIC_SUBTYPE_STD_SERVICE)
			afk_v2_report(ep, &frame);
		return;
	}
	if (afkv2_decode_command(frame.payload, frame.payload_size, &response))
		return;
	if (frame.category == AFKV2_COMMAND) {
		afk_v2_callback(ep, &frame, &response);
		return;
	}
	service = afk_epic_find_service(ep, frame.interface);
	if (!service)
		return;
	spin_lock_irqsave(&service->lock, flags);
	if (bitmap_empty(service->cmd_map, MAX_PENDING_CMDS)) {
		spin_unlock_irqrestore(&service->lock, flags);
		return;
	}
	service->users++;
	spin_unlock_irqrestore(&service->lock, flags);
	slot = response.id & 0xf;
	spin_lock_irqsave(&service->lock, flags);
	ret = -EPROTO;
	if (slot < MAX_PENDING_CMDS && test_bit(slot, service->cmd_map) &&
	    !service->cmds[slot].done && response.id == service->cmds[slot].tag) {
		struct epic_cmd_info *cmd = &service->cmds[slot];

		if (ep->inline_v2)
			ret = afkv2_check_inline_response(&frame, &response, service->channel,
							  cmd->type, cmd->tag, cmd->rxlen);
		else
			ret = afkv2_check_response(&frame, &response, service->channel,
						   cmd->type, cmd->tag, cmd->rxbuf_dma,
						   cmd->rxlen, cmd->txbuf_dma, cmd->txlen);
		if (!ret) {
			cmd->reply_length = response.value ? 0 :
				(ep->inline_v2 ? response.inline_size : response.rx_size);
			if (ep->inline_v2 && !response.value && cmd->reply_length)
				memcpy(cmd->rxbuf, response.inline_data, cmd->reply_length);
		}
	}
	spin_unlock_irqrestore(&service->lock, flags);
	if (!ret) {
		legacy.retcode = cpu_to_le32(response.value);
		afk_recv_handle_reply(ep, frame.interface, response.id,
				      &legacy, sizeof(legacy));
	} else {
		dev_warn(ep->dcp->dev, "AFKV2 reply rejected: %d\n", ret);
	}
	afk_service_put(service);
}

void afk_recv_handle(struct apple_dcp_afkep *ep, u32 channel, u32 type,
			    u8 *data, size_t data_size)
{
	struct apple_epic_service *service;
	struct epic_hdr *ehdr = (struct epic_hdr *)data;
	struct epic_sub_hdr *eshdr =
		(struct epic_sub_hdr *)(data + sizeof(*ehdr));
	struct epic_sub_hdr h17p_eshdr;
	size_t hdr_len = sizeof(*ehdr) + sizeof(*eshdr);
	u16 subtype;
	u8 *payload;
	size_t payload_size;

	/*
	 * The sleep exchange's answer first: its three words read as a compact header with
	 * four bytes behind it, which no compact message is, and a compact endpoint that has
	 * carried traffic would drop it as a broken fragment.
	 */
	if (afk_v27_sleep_reply(ep, channel, type, data, data_size))
		return;

	if (afk_recv_handle_compact(ep, channel, type, data, data_size))
		return;
	if (ep->wire_v2) {
		afk_v2_receive(ep, channel, type, data, data_size);
		return;
	}

	if (ep->dcp->fw_compat == DCP_FIRMWARE_H17P) {
		const struct epic_sub_hdr_h17p *c =
			(const struct epic_sub_hdr_h17p *)(data + sizeof(*ehdr));

		hdr_len = sizeof(*ehdr) + sizeof(*c);
		if (data_size < hdr_len)
			goto too_small;
		if (ep->dcp->fw_compat == DCP_FIRMWARE_H17P &&
		    ep->dcp->hw.iomfb_method_profile != DCP_IOMFB_METHODS_H17G &&
		    !afk_validate_h17p_header(data, data_size)) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: invalid compact message length\n",
				ep->endpoint);
			return;
		}

		/*
		 * H17P multiplexes every service of an endpoint onto queue
		 * channel 0 and carries the real channel in the EPIC header
		 * instead: byte 0 is a sequence counter, byte 1 a flags byte
		 * and bytes 2-3 the channel.  ep:20 announces "system" as
		 * channel 1 and "powerlog-service" as channel 3, then sends the
		 * mNits/uAmps/iDAC backlight reports on channel 3.  Taking the
		 * queue channel at face value binds "system" to 0 and makes
		 * every later announce and report look like a duplicate.
		 */
		channel = get_unaligned_le16(data + 2);

		/*
		 * Normalise into the wide sub-header the rest of this file
		 * expects, mapping H17P's announce subtype onto the canonical
		 * one so no downstream check has to know the difference.
		 */
		memset(&h17p_eshdr, 0, sizeof(h17p_eshdr));
		h17p_eshdr.category = c->category;
		h17p_eshdr.type = cpu_to_le16(c->type == EPIC_SUBTYPE_ANNOUNCE_H17P ?
					      EPIC_SUBTYPE_ANNOUNCE : c->type);
		h17p_eshdr.tag = cpu_to_le16(le32_to_cpu(c->tag));
		eshdr = &h17p_eshdr;
	}

	if (data_size < hdr_len)
		goto too_small;

	subtype = le16_to_cpu(eshdr->type);
	payload = data + hdr_len;
	payload_size = data_size - hdr_len;


	trace_afk_recv_handle(ep, channel, type, data_size, ehdr, eshdr);


	service = afk_epic_find_service(ep, channel);

	if (!service) {
		if (type != EPIC_TYPE_NOTIFY && type != EPIC_TYPE_REPLY) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: expected notify but got 0x%x on channel %d\n",
				ep->endpoint, type, channel);
			return;
		}
		if (eshdr->category != EPIC_CAT_REPORT) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: expected report but got 0x%x on channel %d\n",
				ep->endpoint, eshdr->category, channel);
			return;
		}
		if (subtype == EPIC_SUBTYPE_TEARDOWN) {
			dev_dbg(ep->dcp->dev,
				"AFK[ep:%02x]: teardown without service on channel %d\n",
				ep->endpoint, channel);
			return;
		}
		if (subtype != EPIC_SUBTYPE_ANNOUNCE) {
			dev_err(ep->dcp->dev,
				"AFK[ep:%02x]: expected announce but got 0x%x on channel %d\n",
				ep->endpoint, subtype, channel);
			return;
		}

		return afk_recv_handle_init(ep, channel, payload, payload_size);
	}

	if (!service) {
		dev_err(ep->dcp->dev, "AFK[ep:%02x]: channel %d has no service\n",
			ep->endpoint, channel);
		return;
	}

	if (type == EPIC_TYPE_NOTIFY && eshdr->category == EPIC_CAT_REPORT &&
	    subtype == EPIC_SUBTYPE_TEARDOWN)
		return afk_recv_handle_teardown(ep, channel);

	/*
	 * T6030 14.7 returns a command result as a NOTIFY whose category is
	 * REPLY and whose body is a normal epic_cmd. The tag check inside the
	 * reply handler ignores anything that is not one of our commands.
	 */
	if (dcp_fw_is_14_7(ep->dcp) &&
	    (type == EPIC_TYPE_REPLY || type == EPIC_TYPE_NOTIFY) &&
	    eshdr->category == EPIC_CAT_REPLY &&
	    payload_size >= sizeof(struct epic_cmd))
		return afk_recv_handle_reply(ep, channel,
					     le16_to_cpu(eshdr->tag), payload,
					     payload_size);

	if (!dcp_fw_is_14_7(ep->dcp) &&
	    type == EPIC_TYPE_REPLY && eshdr->category == EPIC_CAT_REPLY)
		return afk_recv_handle_reply(ep, channel,
					     le16_to_cpu(eshdr->tag), payload,
					     payload_size);

	if (subtype == EPIC_SUBTYPE_STD_SERVICE)
		return afk_recv_handle_std_service(
			ep, channel, type, ehdr, eshdr, payload, payload_size);

	dev_err(ep->dcp->dev, "AFK[ep:%02x]: channel %d received unhandled message "
		"(type %x subtype %x)\n", ep->endpoint, channel, type, subtype);
	if (ep->dcp->hw.iomfb_method_profile !=
	    DCP_IOMFB_METHODS_H17P_EXTERNAL)
		print_hex_dump(KERN_INFO, "AFK: ", DUMP_PREFIX_NONE, 16, 1,
			       payload, payload_size, true);
	return;

too_small:
	dev_err(ep->dcp->dev, "AFK[ep:%02x]: payload too small: %lx\n",
		ep->endpoint, data_size);
}

#if IS_ENABLED(CONFIG_DRM_APPLE_DEBUG)

#define AFK_DEBUGFS_MAX_REPLY 8192

static ssize_t service_call_write_file(struct file *file, const char __user *user_buf,
				       size_t count, loff_t *ppos)
{
	struct apple_epic_service *srv = file->private_data;
	void *buf;
	int ret;
	struct {
		u32 group;
		u32 command;
	} call_info;

	if (count < sizeof(call_info))
		return -EINVAL;
	if (!srv->debugfs.scratch) {
		srv->debugfs.scratch = \
			devm_kzalloc(srv->ep->dcp->dev, AFK_DEBUGFS_MAX_REPLY, GFP_KERNEL);
		if (!srv->debugfs.scratch)
			return -ENOMEM;
	}

	if (copy_from_user(&call_info, user_buf, sizeof(call_info)))
		return -EFAULT;
	user_buf += sizeof(call_info);
	count -= sizeof(call_info);

	buf = kmalloc(count, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	if (copy_from_user(buf, user_buf, count)) {
		kfree(buf);
		return -EFAULT;
	}

	memset(srv->debugfs.scratch, 0, AFK_DEBUGFS_MAX_REPLY);
	dma_mb();

	ret = afk_service_call(srv, call_info.group, call_info.command, buf, count, 0,
			       srv->debugfs.scratch, AFK_DEBUGFS_MAX_REPLY, 0);
	kfree(buf);

	if (ret < 0)
		return ret;

	return count + sizeof(call_info);
}

static ssize_t service_call_read_file(struct file *file, char __user *user_buf,
				      size_t count, loff_t *ppos)
{
	struct apple_epic_service *srv = file->private_data;

	if (!srv->debugfs.scratch)
		return -EINVAL;

	return simple_read_from_buffer(user_buf, count, ppos,
				       srv->debugfs.scratch, AFK_DEBUGFS_MAX_REPLY);
}

static const struct file_operations service_call_fops = {
	.open = simple_open,
	.write = service_call_write_file,
	.read = service_call_read_file,
};

static ssize_t service_raw_call_write_file(struct file *file, const char __user *user_buf,
					   size_t count, loff_t *ppos)
{
	struct apple_epic_service *srv = file->private_data;
	u32 retcode;
	int ret;

	if (!count)
		return 0;
	if (count > AFK_DEBUGFS_MAX_REPLY)
		return -E2BIG;

	if (!srv->debugfs.scratch) {
		srv->debugfs.scratch = \
			devm_kzalloc(srv->ep->dcp->dev, AFK_DEBUGFS_MAX_REPLY, GFP_KERNEL);
		if (!srv->debugfs.scratch)
			return -ENOMEM;
	}

	memset(srv->debugfs.scratch, 0, AFK_DEBUGFS_MAX_REPLY);
	if (copy_from_user(srv->debugfs.scratch, user_buf, count))
		return -EFAULT;

	ret = afk_send_command(srv, EPIC_SUBTYPE_STD_SERVICE, srv->debugfs.scratch, count,
			       srv->debugfs.scratch, AFK_DEBUGFS_MAX_REPLY, &retcode);
	if (ret < 0)
		return ret;
	if (retcode)
		return -EINVAL;

	return count;
}

static ssize_t service_raw_call_read_file(struct file *file, char __user *user_buf,
					  size_t count, loff_t *ppos)
{
	struct apple_epic_service *srv = file->private_data;

	if (!srv->debugfs.scratch)
		return -EINVAL;

	return simple_read_from_buffer(user_buf, count, ppos,
				       srv->debugfs.scratch, AFK_DEBUGFS_MAX_REPLY);
}

static const struct file_operations service_raw_call_fops = {
	.open = simple_open,
	.write = service_raw_call_write_file,
	.read = service_raw_call_read_file,
};

void afk_populate_service_debugfs(struct apple_epic_service *srv)
{
	if (!srv->ep->debugfs_entry || !srv->ops)
		return;

	if (strcmp(srv->ops->name, "DCPAVAudioInterface") == 0) {
		srv->debugfs.entry = debugfs_create_dir(srv->ops->name,
							srv->ep->debugfs_entry);
		debugfs_create_file("call", 0600, srv->debugfs.entry, srv,
				&service_call_fops);
		debugfs_create_file("raw_call", 0600, srv->debugfs.entry, srv,
				&service_raw_call_fops);
	}
}

#endif
