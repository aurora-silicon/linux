// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2022 Sven Peter <sven@svenpeter.dev> */

#include <kunit/static_stub.h>

#include <linux/bitfield.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/overflow.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>

#include "afk-internal.h"
#include "afkv2-codec.h"
#include "afk_reply.h"
#include "trace.h"

/*
 * Write one message to the TX ring and publish its write pointer: *@published
 * is set once the firmware can see it. The caller holds tx_lock, so that ring
 * writes and doorbells stay in order, and calls afk_epic_ring() with *@wptr_out
 * after. A doorbell that does not sleep is rung here already, in the critical
 * section that publishes; its error is returned, with *@published set. Takes
 * only the endpoint's spinlock and afk_tx_lock and never sleeps, so a caller
 * may hold a service lock across it (the endpoint lock nests below it).
 */
static int afk_epic_publish_locked(struct apple_dcp_afkep *ep, u32 channel, u16 tag,
				   enum epic_type etype, enum epic_category ecat, u8 stype,
				   const void *payload, size_t payload_len, u64 token,
				   u32 *wptr_out, u64 *published)
{
	u32 rptr, wptr, old;
	struct afk_qe *hdr, *hdr2;
	struct epic_hdr *ehdr;
	struct epic_sub_hdr *eshdr;
	unsigned long flags;
	size_t total_epic_size, total_size;
	u8 v2_command[AFKV2_COMMAND_SIZE + AFKV2_OOB_SIZE];
	u8 v2_category = 0;
	u16 v2_flags = 0;
	int gate, ret;
	bool panel_resume;

	*published = 0;

	/* External H17P services use AFKV2; the internal profile has no EPIC sender. */
	if (ep->dcp->fw_compat == DCP_FIRMWARE_H17P && !ep->wire_v2) {
		dev_dbg_once(ep->dcp->dev,
			     "AFK[ep:%02x]: not sending EPIC message on H17P\n",
			     ep->endpoint);
		return -EOPNOTSUPP;
	}

	if (ep->wire_v2) {
		if (!channel || channel > U16_MAX || tag > U8_MAX || payload_len > SZ_1M)
			return -EINVAL;
		if (ecat == EPIC_CAT_REPORT && stype == EPIC_SUBTYPE_STD_SERVICE) {
			/* A service report with its data (an HDCP session's progress). */
			if (!payload_len)
				return -EINVAL;
			v2_category = AFKV2_REPORT;
		} else if (ecat == EPIC_CAT_REPORT) {
			if ((stype != AFKV2_OPEN && stype != AFKV2_CLOSE) || payload_len)
				return -EOPNOTSUPP;
			v2_flags = 1;
		} else if (ecat == EPIC_CAT_COMMAND) {
			if (ep->inline_v2) {
				struct afkv2_command command;

				if (stype != EPIC_SUBTYPE_STD_SERVICE ||
				    afkv2_decode_command(payload, payload_len, &command) ||
				    command.oob || command.id != tag)
					return -EINVAL;
			} else {
				const struct epic_cmd *cmd = payload;

				if (stype != EPIC_SUBTYPE_STD_SERVICE || !cmd ||
				    payload_len != sizeof(*cmd))
					return -EINVAL;
				ret = afkv2_encode_oob_command(v2_command, sizeof(v2_command), tag,
							       le64_to_cpu(cmd->rxbuf),
							       le32_to_cpu(cmd->rxlen),
							       le64_to_cpu(cmd->txbuf),
							       le32_to_cpu(cmd->txlen));
				if (ret)
					return ret;
				payload = v2_command;
				payload_len = sizeof(v2_command);
			}
			v2_category = AFKV2_COMMAND;
		} else if (ecat == EPIC_CAT_REPLY) {
			v2_category = AFKV2_RESPONSE;
		} else {
			return -EOPNOTSUPP;
		}
	}

	lockdep_assert_held(&ep->tx_lock);
	spin_lock_irqsave(&ep->lock, flags);
	spin_lock(&ep->dcp->afk_tx_lock);
	ret = afk_tx_failed_under_tx_lock(ep);
	gate = READ_ONCE(ep->dcp->sleep_v27_closed);
	panel_resume = gate == DCP_V27_TX_PANEL_OPEN &&
		       ep->j516s_panel_service && ep->wire_v2 &&
		       ((etype == EPIC_TYPE_NOTIFY && ecat == EPIC_CAT_REPORT &&
			 stype == AFKV2_OPEN && !payload_len) ||
			(ep->inline_v2 && etype == EPIC_TYPE_COMMAND &&
			 ecat == EPIC_CAT_COMMAND));
	if (!ret && ecat != EPIC_CAT_REPLY &&
	    (ep->dcp->afk_tx_closed || ep->tx_paused ||
	     (gate != DCP_V27_TX_LIVE && !panel_resume)))
		ret = -EBUSY;
	spin_unlock(&ep->dcp->afk_tx_lock);
	if (ret)
		goto out;
	if (ep->stopping || !ep->txbfr.ready) {
		ret = -ESHUTDOWN;
		goto out;
	}

	if (ep->wire_v2 &&
	    (!ep->txbfr.ready || !ep->txbfr.rptr || !ep->txbfr.wptr || !ep->txbfr.buf)) {
		ret = -ESHUTDOWN;
		goto out;
	}

	dma_rmb();
	rptr = le32_to_cpu(*ep->txbfr.rptr);
	wptr = le32_to_cpu(*ep->txbfr.wptr);
	old = wptr;
	if (!afk_ring_ptrs_valid(rptr, wptr, ep->txbfr.bufsz, ep->txbfr.stride)) {
		ret = -EPROTO;
		goto out;
	}
	trace_afk_send_rwptr_pre(ep, rptr, wptr);
	total_epic_size = sizeof(*ehdr) +
		(ep->wire_v2 ? sizeof(struct epic_sub_hdr_h17p) : sizeof(*eshdr)) +
		payload_len;
	total_size = sizeof(*hdr) + total_epic_size;

	if (ep->wire_v2) {
		if (!ep->txbfr.ready || !ep->txbfr.stride ||
		    (ep->txbfr.stride & (ep->txbfr.stride - 1)) ||
		    rptr >= ep->txbfr.bufsz || wptr >= ep->txbfr.bufsz ||
		    !IS_ALIGNED(rptr, ep->txbfr.stride) ||
		    !IS_ALIGNED(wptr, ep->txbfr.stride) ||
		    total_size >= ep->txbfr.bufsz) {
			ret = -EPROTO;
			goto out;
		}
		/* Retain an empty slot; equal read/write pointers mean empty. */
		if (!afk_ring_tx_has_space(rptr, wptr, total_size,
					   ep->txbfr.bufsz, ep->txbfr.stride)) {
			ret = -ENOSPC;
			goto out;
		}
	} else if (!afk_ring_tx_has_space(rptr, wptr, total_size,
					  ep->txbfr.bufsz, ep->txbfr.stride)) {
		ret = -ENOMEM;
		goto out;
	}

	hdr = hdr2 = NULL;

	/*
	 * We need to figure out how to place the entire headers and payload
	 * into the ring buffer:
	 * - If the write pointer is in front of the read pointer we just need
	 *   enough space inbetween to store everything.
	 * - If the read pointer has already wrapper around the end of the
	 *   buffer we can
	 *    a) either store the entire payload at the writer pointer if
	 *       there's enough space until the end,
	 *    b) or just store the queue entry at the write pointer to indicate
	 *       that we need to wrap to the start and then store the headers
	 *       and the payload at the beginning of the buffer. The queue
	 *       header has to be store twice in this case.
	 * In either case we have to ensure that there's always enough space
	 * so that we don't accidentally overwrite other buffers.
	 */
	if (wptr < rptr) {
		/*
		 * If wptr < rptr we can't wrap around and only have to make
		 * sure that there's enough space for the entire payload.
		 */
		if (wptr + total_size > rptr) {
			ret = -ENOMEM;
			goto out;
		}

		hdr = ep->txbfr.buf + wptr;
		wptr += sizeof(*hdr);
	} else {
		/* We need enough space to place at least a queue entry */
		if (wptr + sizeof(*hdr) > ep->txbfr.bufsz) {
			ret = -ENOMEM;
			goto out;
		}

		/*
		 * If we can place a single queue entry but not the full payload
		 * we need to place one queue entry at the end of the ring
		 * buffer and then another one together with the entire
		 * payload at the beginning.
		 */
		if (wptr + total_size > ep->txbfr.bufsz) {
			/*
			 * Ensure there's space for the  queue entry at the
			 * beginning
			 */
			if (sizeof(*hdr) > rptr) {
				ret = -ENOMEM;
				goto out;
			}

			/*
			 * Place two queue entries to indicate we want to wrap
			 * around to the firmware.
			 */
			hdr = ep->txbfr.buf + wptr;
			hdr2 = ep->txbfr.buf;
			wptr = sizeof(*hdr);

			/* Ensure there's enough space for the entire payload */
			if (wptr + total_epic_size > rptr) {
				ret = -ENOMEM;
				goto out;
			}
		} else {
			/* We have enough space to place the entire payload */
			hdr = ep->txbfr.buf + wptr;
			wptr += sizeof(*hdr);
		}
	}
	/*
	 * At this point we're guaranteed that hdr (and possibly hdr2) point
	 * to a buffer large enough to fit the queue entry and that we have
	 * enough space at wptr to store the payload.
	 */

	hdr->magic = cpu_to_le32(QE_MAGIC);
	hdr->size = cpu_to_le32(total_epic_size);
	hdr->channel = cpu_to_le32(ep->wire_v2 ? 0 : channel);
	hdr->type = cpu_to_le32(ep->wire_v2 ? 0 : etype);
	if (hdr2)
		memcpy(hdr2, hdr, sizeof(*hdr));

	if (ep->wire_v2) {
		size_t written;

		ret = afkv2_encode_frame(ep->txbfr.buf + wptr, total_epic_size,
					 ep->qe_seq++, channel, token, stype, v2_category,
					 v2_flags, payload, payload_len, &written);
		if (ret)
			goto out;
		wptr += written;
	} else {
		ehdr = ep->txbfr.buf + wptr;
		memset(ehdr, 0, sizeof(*ehdr));
		ehdr->version = 2;
		ehdr->seq = cpu_to_le16(ep->qe_seq++);
		ehdr->timestamp = cpu_to_le64(0);
		wptr += sizeof(*ehdr);

		eshdr = ep->txbfr.buf + wptr;
		memset(eshdr, 0, sizeof(*eshdr));
		eshdr->length = cpu_to_le32(payload_len);
		eshdr->version = 4;
		eshdr->category = ecat;
		eshdr->type = cpu_to_le16(stype);
		eshdr->timestamp = cpu_to_le64(0);
		eshdr->tag = cpu_to_le16(tag);
		/* The 14.7 external role's callback replies carry 8 in byte 35. */
		if (ecat == EPIC_CAT_REPLY && dcp_is_v14_7_external(ep->dcp))
			eshdr->unk = cpu_to_le16(8 << 8);
		if (ecat == EPIC_CAT_REPLY)
			eshdr->inline_len = cpu_to_le32(payload_len - 4);
		else
			eshdr->inline_len = cpu_to_le32(0);
		wptr += sizeof(*eshdr);
	}

	if (!ep->wire_v2) {
		memcpy(ep->txbfr.buf + wptr, payload, payload_len);
		wptr += payload_len;
	}
	wptr = afk_ring_advance(wptr, 0, ep->txbfr.bufsz,
				ep->txbfr.stride);
	trace_afk_send_rwptr_post(ep, rptr, wptr);

	/* Publish the completed entry before allowing the consumer to read it. */
	spin_lock(&ep->dcp->afk_tx_lock);
	ret = afk_tx_failed_under_tx_lock(ep);
	if (!ret) {
		dma_wmb();
		*ep->txbfr.wptr = cpu_to_le32(wptr);
		afk_tx_published_locked(ep, old, wptr);
		*published = ep->tx_published;
		if (!afk_send_may_sleep(ep))
			ret = afk_send_raw_locked(ep, FIELD_PREP(RBEP_TYPE, RBEP_SEND) |
						      FIELD_PREP(SEND_WPTR, wptr));
	}
	spin_unlock(&ep->dcp->afk_tx_lock);
	spin_unlock_irqrestore(&ep->lock, flags);
	*wptr_out = wptr;
	return ret;

out:
	spin_unlock_irqrestore(&ep->lock, flags);
	return ret;
}

/*
 * The doorbell for what afk_epic_publish_locked() published, still under
 * tx_lock, if it sleeps: any other was rung as it was published.
 */
static int afk_epic_ring(struct apple_dcp_afkep *ep, u32 wptr)
{
	lockdep_assert_held(&ep->tx_lock);
	if (!afk_send_may_sleep(ep))
		return 0;
	return afk_send_ret(ep, FIELD_PREP(RBEP_TYPE, RBEP_SEND) |
				FIELD_PREP(SEND_WPTR, wptr));
}

int afk_send_epic_token(struct apple_dcp_afkep *ep, u32 channel, u16 tag,
			       enum epic_type etype, enum epic_category ecat, u8 stype,
			       const void *payload, size_t payload_len, u64 token)
{
	u64 published;
	u32 wptr;
	int ret;

	mutex_lock(&ep->tx_lock);
	ret = afk_epic_publish_locked(ep, channel, tag, etype, ecat, stype,
				      payload, payload_len, token, &wptr, &published);
	/* Keep tx_lock held across sleeping doorbells so ring writes stay ordered. */
	if (!ret)
		ret = afk_epic_ring(ep, wptr);
	mutex_unlock(&ep->tx_lock);
	return ret;
}

int afk_send_epic(struct apple_dcp_afkep *ep, u32 channel, u16 tag,
		  enum epic_type etype, enum epic_category ecat, u8 stype,
		  const void *payload, size_t payload_len)
{
	return afk_send_epic_token(ep, channel, tag, etype, ecat, stype,
				   payload, payload_len, 0);
}

/**
 * afk_service_report - send a report to the firmware on @service
 * @service: the service the report is for
 * @stype: the EPIC subtype
 * @payload: the report, starting with its service-call header
 * @payload_len: its length
 *
 * A compact endpoint takes it in compact framing (category 0, the bare
 * service-call header DCP uses for its own reports); a classic EPIC
 * notify there is not a frame the firmware can parse.
 */
int afk_service_report(struct apple_epic_service *service, u8 stype,
		       const void *payload, size_t payload_len)
{
	struct apple_dcp_afkep *ep = service->ep;

	if (READ_ONCE(ep->compact))
		return afk_send_compact(ep, service->channel, stype, 0, payload,
					payload_len, payload_len);
	return afk_send_epic(ep, service->channel, 0, EPIC_TYPE_NOTIFY,
			     EPIC_CAT_REPORT, stype, payload, payload_len);
}

/* AFKV2: the OPEN of a service whose provider sends it itself (open_later). */
int afk_service_open(struct apple_epic_service *service)
{
	if (!service->ep->wire_v2)
		return -EOPNOTSUPP;
	return afk_send_epic(service->ep, service->channel, 0, EPIC_TYPE_NOTIFY,
			     EPIC_CAT_REPORT, AFKV2_OPEN, NULL, 0);
}

int afk_send_command(struct apple_epic_service *service, u8 type,
		     const void *payload, size_t payload_len, void *output,
		     size_t output_len, u32 *retcode)
{
	return afk_send_command_timeout(service, type, payload, payload_len,
					output, output_len, retcode,
					afk_service_timeout_ms(service));
}

static u16 afk_command_tag(struct apple_epic_service *service, u8 slot)
{
	struct apple_dcp_afkep *ep = service->ep;
	unsigned long flags;
	u16 tag;

	lockdep_assert_held(&service->lock);
	if (!ep->wire_v2)
		return ((service->cmd_tag++ & 0xff) << 8) | slot;

	/* Endpoint lock nests below the service lock. */
	spin_lock_irqsave(&ep->lock, flags);
	tag = afkv2_command_id(ep->command_tags[service->channel]++, slot);
	spin_unlock_irqrestore(&ep->lock, flags);
	return tag;
}

/* How many of @service's MAX_PENDING_CMDS slots unanswered commands take. */
unsigned int afk_service_pending_cmds(struct apple_epic_service *service)
{
	guard(spinlock_irqsave)(&service->lock);
	return bitmap_weight(service->cmd_map, MAX_PENDING_CMDS);
}

struct afk_unread_doorbell {
	struct apple_dcp_afkep *ep;
	u32 wptr;
};

static int afk_ring_unread(void *data)
{
	struct afk_unread_doorbell *doorbell = data;

	afk_send(doorbell->ep, FIELD_PREP(RBEP_TYPE, RBEP_SEND) |
		 FIELD_PREP(SEND_WPTR, doorbell->wptr));
	return 0;
}

/**
 * afk_service_call_ring_unread - ring again for a call the firmware has not read
 * @service: the service the call is for
 * @group: the call's group
 * @command: the call's command
 * @data: the call's input
 * @data_len: the length of @data
 *
 * When the command queued last on @service is this call, with the same input,
 * it has gone unanswered and the firmware has not read its entry in the TX ring,
 * only ring the doorbell again and return true: the call itself waits. A copy would
 * queue behind it to the same effect, and keep a command slot of its own until
 * answered, so a caller that repeats a call to firmware that has stopped reading
 * takes every slot, and the service then refuses all of its calls with -ENOSPC.
 *
 * A call the sender would refuse gets its error from there. Compact EPIC keeps
 * its timed-out commands apart, and is not covered.
 */
bool afk_service_call_ring_unread(struct apple_epic_service *service, u16 group,
				  u32 command, const void *data, size_t data_len)
{
	const struct epic_service_call *call;
	const struct epic_cmd_info *cmd;
	struct apple_dcp_afkep *ep;
	u32 rptr, wptr = 0, unread;
	unsigned long flags;
	bool waits;
	u64 end;

	if (!service || !service->ep || READ_ONCE(service->ep->compact))
		return false;
	ep = service->ep;

	spin_lock_irqsave(&service->lock, flags);
	cmd = &service->cmds[service->last_slot];
	call = cmd->txbuf;
	/* A set slot bit keeps the buffers: the reply clears it before freeing them. */
	waits = service->enabled && !service->torndown &&
		test_bit(service->last_slot, service->cmd_map) &&
		!cmd->done && !cmd->completion &&
		cmd->type == EPIC_SUBTYPE_STD_SERVICE &&
		cmd->txlen >= sizeof(*call) + data_len &&
		le32_to_cpu(call->magic) == EPIC_SERVICE_CALL_MAGIC &&
		le16_to_cpu(call->group) == group &&
		le32_to_cpu(call->command) == command &&
		!memcmp(call + 1, data, data_len);
	/* Written under service->lock while the sender still owns the slot. */
	end = waits ? cmd->tx_end : 0;
	spin_unlock_irqrestore(&service->lock, flags);
	if (!waits)
		return false;

	mutex_lock(&ep->tx_lock);
	spin_lock_irqsave(&ep->lock, flags);
	waits = !READ_ONCE(ep->dcp->quiescing) && !afk_tx_admit_locked(ep) &&
		READ_ONCE(ep->dcp->sleep_v27_closed) == DCP_V27_TX_LIVE &&
		ep->txbfr.ready;
	if (waits) {
		dma_rmb();
		rptr = le32_to_cpu(READ_ONCE(*ep->txbfr.rptr));
		wptr = le32_to_cpu(READ_ONCE(*ep->txbfr.wptr));
		unread = wptr >= rptr ? wptr - rptr : ep->txbfr.bufsz - rptr + wptr;
		/* Fewer bytes follow its entry than the firmware has not read: it's unread. */
		waits = ep->tx_published - end < unread;
	}
	if (waits)
		ep->tx_active++;
	spin_unlock_irqrestore(&ep->lock, flags);
	if (waits) {
		struct afk_unread_doorbell doorbell = { .ep = ep, .wptr = wptr };

		/* A retry can make the pending HPD visible after tunnel withdrawal. */
		waits = !dcp_dptx_send_gated(ep, afk_ring_unread, &doorbell);
		spin_lock_irqsave(&ep->lock, flags);
		ep->tx_active--;
		spin_unlock_irqrestore(&ep->lock, flags);
	}
	mutex_unlock(&ep->tx_lock);
	return waits;
}

static int afk_send_command_common(struct apple_epic_service *service, u8 type,
				   const void *payload, size_t payload_len,
				   void *output, size_t output_len, u32 *retcode,
				   unsigned int timeout_ms, size_t *received,
				   size_t *reply_len, struct afk_ticket *ticket,
				   bool service_call, bool nowait);

int afk_send_command_timeout_len(struct apple_epic_service *service, u8 type,
				 const void *payload, size_t payload_len,
				 void *output, size_t output_len, u32 *retcode,
				 unsigned int timeout_ms, size_t *received)
{
	KUNIT_STATIC_STUB_REDIRECT(afk_send_command_timeout_len, service, type,
				   payload, payload_len, output, output_len,
				   retcode, timeout_ms, received);
	return afk_send_command_common(service, type, payload, payload_len,
				       output, output_len, retcode, timeout_ms,
				       received, NULL, NULL, false, false);
}

/* As afk_send_command_timeout_len(), followed by @ticket (struct afk_ticket). */
static int afk_send_command_ticket(struct apple_epic_service *service, u8 type,
				   const void *payload, size_t payload_len,
				   void *output, size_t output_len, u32 *retcode,
				   unsigned int timeout_ms, size_t *received,
				   struct afk_ticket *ticket, bool service_call)
{
	return afk_send_command_common(service, type, payload, payload_len,
				       output, output_len, retcode, timeout_ms,
				       received, NULL, ticket, service_call, false);
}

int afk_send_command_timeout(struct apple_epic_service *service, u8 type,
			     const void *payload, size_t payload_len,
			     void *output, size_t output_len, u32 *retcode,
			     unsigned int timeout_ms)
{
	return afk_send_command_timeout_len(service, type, payload, payload_len,
					    output, output_len, retcode, timeout_ms, NULL);
}

int afk_send_command_len(struct apple_epic_service *service, u8 type,
			 const void *payload, size_t payload_len, void *output,
			 size_t output_len, u32 *retcode, size_t *received)
{
	return afk_send_command_timeout_len(service, type, payload, payload_len,
					    output, output_len, retcode,
					    afk_service_timeout_ms(service), received);
}

/*
 * @reply_len (legacy EPIC only): return just the bytes the firmware reported
 * in its reply instead of the whole allocated output.
 * @nowait (not compact EPIC): return once the command is published; it then
 * keeps its slot and DMA buffers until its reply, as one that timed out does.
 */
/* A command of a V2 endpoint, ready to take a slot and go out. */
struct afk_command_send {
	struct apple_epic_service *service;
	u8 type;
	const void *payload;
	size_t payload_len, output_len;
	void *inline_command;
	struct epic_cmd *cmd;
	void *rxbuf, *txbuf;
	dma_addr_t rxbuf_dma, txbuf_dma;
	struct completion *completion;
	bool *aborted;
	/* follows the command if set (struct afk_ticket) */
	struct afk_ticket *ticket;
	bool service_call;
	bool require_full_reply;
	u16 service_group;
	u32 service_command;
	/* the slot taken, its tag, and whether the firmware can see the command */
	int idx;
	u16 tag;
	u64 published;
};

/*
 * Take a command slot of @data's service and publish the command, without
 * waiting for the firmware or for ring space, so that a gate
 * (dcp_dptx_send_gated()) may hold its own lock across it. The caller holds
 * the endpoint's tx_lock, taken before the gate as the compact path does.
 * The service's lock is held from the live-service check through the ring
 * publication, so a CLOSE retiring the service comes before the command
 * (which is then refused) or after it is pending; it is dropped before a
 * doorbell that sleeps, which can wait for the mailbox FIFO that the
 * coprocessor drains without any host lock. On failure no slot stays taken,
 * unless the command was published: @data's published is then set, and the
 * slot is the caller's to keep for a late reply.
 */
static int afk_command_enqueue(void *data)
{
	struct afk_command_send *c = data;
	struct apple_epic_service *service = c->service;
	struct apple_dcp_afkep *ep = service->ep;
	unsigned long flags;
	int ret, idx;
	u32 wptr;
	u16 tag;

	lockdep_assert_held(&ep->tx_lock);
	spin_lock_irqsave(&service->lock, flags);
	if (service->torndown || !service->enabled) {
		ret = -ENODEV;
		goto out_unlock;
	}
	idx = bitmap_find_free_region(service->cmd_map, MAX_PENDING_CMDS, 0);
	if (idx < 0) {
		ret = -ENOSPC;
		goto out_unlock;
	}

	tag = afk_command_tag(service, idx);

	service->cmds[idx].tag = tag;
	service->cmds[idx].type = c->type;
	service->cmds[idx].reply_length = 0;
	service->cmds[idx].reply_len = 0;
	service->cmds[idx].reply_len_valid = false;
	service->cmds[idx].rxbuf = c->rxbuf;
	service->cmds[idx].txbuf = c->txbuf;
	service->cmds[idx].rxbuf_dma = c->rxbuf_dma;
	service->cmds[idx].txbuf_dma = c->txbuf_dma;
	service->cmds[idx].rxlen = c->output_len;
	service->cmds[idx].txlen = c->payload_len;
	service->cmds[idx].free_on_ack = false;
	service->cmds[idx].done = false;
	service->cmds[idx].tx_end = 0;
	service->cmds[idx].completion = c->completion;
	service->cmds[idx].aborted = c->aborted;
	service->cmds[idx].keep_on_abort = dcp_is_ext26(ep->dcp);
	service->cmds[idx].ticket = c->ticket;
	service->cmds[idx].service_call = c->service_call;
	service->cmds[idx].require_full_reply = c->require_full_reply;
	service->cmds[idx].service_group = c->service_group;
	service->cmds[idx].service_command = c->service_command;
	if (c->ticket) {
		service->cmds[idx].ticket_seq = ++c->ticket->seq;
		WRITE_ONCE(c->ticket->state, AFK_TICKET_SENT);
	}
	init_completion(c->completion);

	if (ep->inline_v2) {
		ret = afkv2_encode_inline_command(c->inline_command,
						  AFKV2_COMMAND_SIZE + c->payload_len,
						  tag, c->payload, c->payload_len, c->output_len);
		if (!ret)
			ret = afk_epic_publish_locked(ep, service->channel, tag,
						      EPIC_TYPE_COMMAND, EPIC_CAT_COMMAND,
						      c->type, c->inline_command,
						      AFKV2_COMMAND_SIZE + c->payload_len,
						      0, &wptr, &c->published);
	} else {
		ret = afk_epic_publish_locked(ep, service->channel, tag,
					      EPIC_TYPE_COMMAND, EPIC_CAT_COMMAND, c->type,
					      c->cmd, sizeof(*c->cmd), 0, &wptr,
					      &c->published);
	}
	if (ret && !c->published) {
		service->cmds[idx].completion = NULL;
		service->cmds[idx].aborted = NULL;
		service->cmds[idx].ticket = NULL;
		bitmap_release_region(service->cmd_map, idx, 0);
		goto out_unlock;
	}
	service->cmds[idx].tx_end = c->published;
	service->last_slot = idx;
	c->idx = idx;
	c->tag = tag;
	spin_unlock_irqrestore(&service->lock, flags);

	return ret ?: afk_epic_ring(ep, wptr);

out_unlock:
	spin_unlock_irqrestore(&service->lock, flags);
	return ret;
}

static int afk_send_command_common(struct apple_epic_service *service, u8 type,
				   const void *payload, size_t payload_len,
				   void *output, size_t output_len, u32 *retcode,
				   unsigned int timeout_ms, size_t *received,
				   size_t *reply_len, struct afk_ticket *ticket,
				   bool service_call, bool nowait)
{
	struct epic_cmd cmd;
	struct afk_command_send send;
	void *inline_command = NULL;
	size_t copy_len = output_len;
	void *rxbuf, *txbuf;
	dma_addr_t rxbuf_dma, txbuf_dma;
	unsigned long flags;
	bool aborted = false;
	int ret, idx;
	struct apple_dcp_afkep *ep;
	u16 service_group = 0;
	u32 service_command = 0;
	DECLARE_COMPLETION_ONSTACK(completion);

	if (received)
		*received = 0;
	if (reply_len) {
		*reply_len = 0;
		if (payload_len > U32_MAX || output_len > U32_MAX)
			return -EOVERFLOW;
	}
	service = afk_service_get(service);
	if (!service)
		return -ENODEV;
	ep = service->ep;
	spin_lock_irqsave(&ep->lock, flags);
	ret = afk_tx_admit_locked(ep);
	if (ret) {
		spin_unlock_irqrestore(&ep->lock, flags);
		afk_service_put(service);
		return ret;
	}
	ep->tx_active++;
	spin_unlock_irqrestore(&ep->lock, flags);
	/* A compact command is tracked on its waiting caller's stack. */
	if (nowait && READ_ONCE(ep->compact)) {
		ret = -EOPNOTSUPP;
		goto err_put_service;
	}
	if (READ_ONCE(ep->compact)) {
		u32 request_status = afk_compact_next_status(service);
		size_t copied = 0;
		u32 status = 0;

		ret = afk_send_compact_command(service, type, payload, payload_len,
					       output, output_len, request_status,
					       &status, &copied,
					       msecs_to_jiffies(timeout_ms));
		/* Success is the reply echoing the request's status. */
		if (!ret && retcode)
			*retcode = status == request_status ? 0 : (status ?: ~0U);
		if (!ret && received)
			*received = copied;
		if (!ret && reply_len)
			*reply_len = copied;
		goto err_put_service;
	}
	/* AFKv2 replies report their length through reply_length instead. */
	if (reply_len && ep->wire_v2) {
		ret = -EOPNOTSUPP;
		goto err_put_service;
	}
	if (ep->wire_v2 && (!service->channel || service->channel >= AFKV2_INTERFACES ||
			    !ep->command_tags)) {
		ret = -ENODEV;
		goto err_put_service;
	}
	if (READ_ONCE(ep->dcp->quiescing)) {
		ret = -ENODEV;
		goto err_put_service;
	}

	if (ep->wire_v2 && (payload_len > SZ_1M || output_len > SZ_1M ||
			    (payload_len && !payload))) {
		ret = -EINVAL;
		goto err_put_service;
	}
	if (service_call) {
		const struct epic_service_call *call = payload;

		if (!payload || payload_len < sizeof(*call) ||
		    output_len < sizeof(*call)) {
			ret = -EINVAL;
			goto err_put_service;
		}
		service_group = le16_to_cpu(call->group);
		service_command = le32_to_cpu(call->command);
	}

	if (dcp_is_ext26(ep->dcp)) {
		size_t charge = ALIGN(payload_len, SZ_16K) + ALIGN(output_len, SZ_16K);

		spin_lock_irqsave(&ep->lock, flags);
		ret = READ_ONCE(ep->dcp->crashed) ? -EIO :
			(ep->ext26_command_count >= 255 ||
			 charge > SZ_16M - ep->ext26_command_bytes) ? -ENOSPC : 0;
		if (!ret) {
			ep->ext26_command_bytes += charge;
			ep->ext26_command_count++;
		}
		spin_unlock_irqrestore(&ep->lock, flags);
		if (ret)
			goto err_put_service;
	}

	/*
	 * A command without output carries no reply buffer: firmware that
	 * answers some commands with a status alone asserts when it is given
	 * one, since it then copies an empty reply.
	 */
	rxbuf = NULL;
	rxbuf_dma = 0;
	if (output_len) {
		rxbuf = dma_alloc_coherent(ep->dcp->dev, output_len, &rxbuf_dma,
					   GFP_KERNEL);
		if (!rxbuf) {
			ret = -ENOMEM;
			goto err_put_service;
		}
	}
	txbuf = dma_alloc_coherent(ep->dcp->dev, payload_len, &txbuf_dma,
				   GFP_KERNEL);
	if (!txbuf) {
		ret = -ENOMEM;
		goto err_free_rxbuf;
	}

	memcpy(txbuf, payload, payload_len);
	if (ep->inline_v2) {
		if (payload_len > AFKV2_MAX_PAYLOAD - AFKV2_COMMAND_SIZE) {
			ret = -E2BIG;
			goto err_free_txbuf;
		}
		inline_command = kmalloc(AFKV2_COMMAND_SIZE + payload_len, GFP_KERNEL);
		if (!inline_command) {
			ret = -ENOMEM;
			goto err_free_txbuf;
		}
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.retcode = cpu_to_le32(0);
	cmd.rxbuf = cpu_to_le64(rxbuf_dma);
	cmd.rxlen = cpu_to_le32(output_len);
	cmd.txbuf = cpu_to_le64(txbuf_dma);
	cmd.txlen = cpu_to_le32(payload_len);

	send = (struct afk_command_send) {
		.service = service, .type = type, .payload = payload,
		.payload_len = payload_len, .output_len = output_len,
		.inline_command = inline_command, .cmd = &cmd,
		.rxbuf = rxbuf, .txbuf = txbuf,
		.rxbuf_dma = rxbuf_dma, .txbuf_dma = txbuf_dma,
		.completion = &completion, .aborted = &aborted,
		.ticket = ticket,
		.service_call = service_call,
		.require_full_reply = !received,
		.service_group = service_group,
		.service_command = service_command,
	};
	/* As the compact path: tx_lock before the gate's locks. */
	mutex_lock(&ep->tx_lock);
	ret = dcp_dptx_send_gated(ep, afk_command_enqueue, &send);
	mutex_unlock(&ep->tx_lock);
	kfree(inline_command);
	inline_command = NULL;
	if (ret && !send.published)
		goto err_free_txbuf;
	idx = send.idx;
	spin_lock_irqsave(&service->lock, flags);
	/* A published ticketed command still owns its normal reply timeout. */
	if (ret && !ticket) {
		if (aborted) {
			spin_unlock_irqrestore(&service->lock, flags);
			goto err_put_service;
		}
		if (service->cmds[idx].done)
			goto err_free_cmd_locked;
		/*
		 * The TX entry is already published and a later doorbell or poll
		 * can expose it, so keep the slot and DMA buffers owned until
		 * a late reply frees them or the session is quarantined.
		 */
		service->cmds[idx].completion = NULL;
		service->cmds[idx].aborted = NULL;
		service->cmds[idx].free_on_ack = !dcp_is_ext26(ep->dcp);
		if (dcp_is_ext26(ep->dcp))
			WRITE_ONCE(ep->dcp->crashed, true);
		spin_unlock_irqrestore(&service->lock, flags);
		goto err_put_service;
	}
	if (aborted) {
		spin_unlock_irqrestore(&service->lock, flags);
		ret = -ENODEV;
		goto err_put_service;
	}
	if (nowait) {
		/* Answered already: freed here; otherwise its reply frees it. */
		if (service->cmds[idx].done)
			goto err_free_cmd_locked;
		service->cmds[idx].completion = NULL;
		service->cmds[idx].aborted = NULL;
		service->cmds[idx].free_on_ack = !dcp_is_ext26(ep->dcp);
		spin_unlock_irqrestore(&service->lock, flags);
		goto err_put_service;
	}
	spin_unlock_irqrestore(&service->lock, flags);

	ret = wait_for_completion_timeout(&completion,
					  msecs_to_jiffies(timeout_ms));

	spin_lock_irqsave(&service->lock, flags);
	if (aborted) {
		/*
		 * Woken early because the channel was superseded, torn down, or
		 * unplugged: the slot and DMA buffers stay owned until a late
		 * reply (free_on_ack) or endpoint teardown.
		 */
		spin_unlock_irqrestore(&service->lock, flags);
		ret = -ENODEV;
		goto err_put_service;
	}
	/*
	 * Check again while we're inside the lock to make sure
	 * the command wasn't completed just after
	 * wait_for_completion_timeout returned.
	 */
	if (ret <= 0 && !service->cmds[idx].done) {
		service->cmds[idx].completion = NULL;
		service->cmds[idx].aborted = NULL;
		service->cmds[idx].free_on_ack = !dcp_is_ext26(ep->dcp);
		if (service->cmds[idx].free_on_ack)
			afk_ticket_set(&service->cmds[idx], AFK_TICKET_LATE);
		if (dcp_is_ext26(ep->dcp))
			WRITE_ONCE(ep->dcp->crashed, true);
		spin_unlock_irqrestore(&service->lock, flags);
		dev_warn(ep->dcp->dev,
			 "AFK[ep:%02x]: %s (chan:%u) command type 0x%x tag 0x%04x timed out after %u ms\n",
			 ep->endpoint, service->ops->name, service->channel,
			 type, send.tag, timeout_ms);
		if (ep->dcp->external && ep->txbfr.ready && ep->rxbfr.ready) {
			/* Diagnostic snapshot of shared RAM, not coprocessor MMIO.
			 * Unequal TX pointers mean firmware has not drained the queue.
			 */
			dma_rmb();
			dev_warn(ep->dcp->dev,
				 "AFK timeout channel=%u tag=%#x TX r/w=%#x/%#x RX r/w=%#x/%#x running=%d crashed=%d\n",
				 service->channel, send.tag,
				 le32_to_cpu(READ_ONCE(*ep->txbfr.rptr)),
				 le32_to_cpu(READ_ONCE(*ep->txbfr.wptr)),
				 le32_to_cpu(READ_ONCE(*ep->rxbfr.rptr)),
				 le32_to_cpu(READ_ONCE(*ep->rxbfr.wptr)),
				 apple_rtkit_is_running(ep->dcp->rtk),
				 apple_rtkit_is_crashed(ep->dcp->rtk));
		}
		ret = -ETIMEDOUT;
		goto err_put_service;
	}
	spin_unlock_irqrestore(&service->lock, flags);

	ret = 0;
	if (retcode)
		*retcode = service->cmds[idx].retcode;
	if (reply_len) {
		ret = afk_reply_size_valid(service->cmds[idx].reply_len_valid,
					   service->cmds[idx].reply_len, output_len, 0);
		if (!ret) {
			*reply_len = service->cmds[idx].reply_len;
			dma_rmb();
			if (output && output_len) {
				memset(output, 0, output_len);
				memcpy(output, rxbuf, *reply_len);
			}
		}
		goto err_free_cmd;
	}
	if (ep->wire_v2 && received)
		copy_len = service->cmds[idx].reply_length;
	if (ep->wire_v2 && !service->cmds[idx].retcode &&
	    service->cmds[idx].reply_length < copy_len)
		ret = -EMSGSIZE;
	else if (output && output_len && (!ep->wire_v2 || !service->cmds[idx].retcode)) {
		if (ep->wire_v2)
			dma_rmb();
		memcpy(output, rxbuf, copy_len);
		if (received)
			*received = copy_len;
	}

err_free_cmd:
	spin_lock_irqsave(&service->lock, flags);
err_free_cmd_locked:
	service->cmds[idx].completion = NULL;
	service->cmds[idx].ticket = NULL;
	service->cmds[idx].aborted = NULL;
	service->cmds[idx].free_on_ack = false;
	bitmap_release_region(service->cmd_map, idx, 0);
	spin_unlock_irqrestore(&service->lock, flags);
err_free_txbuf:
	kfree(inline_command);
	if (!dcp_is_ext26(ep->dcp))
		dma_free_coherent(ep->dcp->dev, payload_len, txbuf, txbuf_dma);
err_free_rxbuf:
	if (rxbuf && !dcp_is_ext26(ep->dcp))
		dma_free_coherent(ep->dcp->dev, output_len, rxbuf, rxbuf_dma);
err_put_service:
	spin_lock_irqsave(&ep->lock, flags);
	ep->tx_active--;
	spin_unlock_irqrestore(&ep->lock, flags);
	afk_service_put(service);
	return ret;
}

int afk_service_call(struct apple_epic_service *service, u16 group, u32 command,
		     const void *data, size_t data_len, size_t data_pad,
		     void *output, size_t output_len, size_t output_pad)
{
	return afk_service_call_timeout(service, group, command, data, data_len,
					data_pad, output, output_len,
					output_pad, afk_service_timeout_ms(service));
}

int afk_service_call_len(struct apple_epic_service *service, u16 group,
			 u32 command, const void *data, size_t data_len,
			 size_t data_pad, void *output, size_t output_len,
			 size_t output_pad, size_t *received)
{
	return afk_service_call_timeout_len(service, group, command, data, data_len,
					    data_pad, output, output_len, output_pad,
					    afk_service_timeout_ms(service), received);
}

int afk_service_call_timeout(struct apple_epic_service *service, u16 group,
			     u32 command, const void *data, size_t data_len,
			     size_t data_pad, void *output, size_t output_len,
			     size_t output_pad, unsigned int timeout_ms)
{
	return afk_service_call_timeout_len(service, group, command, data, data_len,
					    data_pad, output, output_len, output_pad,
					    timeout_ms, NULL);
}

int afk_service_call_timeout_len(struct apple_epic_service *service, u16 group,
				 u32 command, const void *data, size_t data_len,
				 size_t data_pad, void *output, size_t output_len,
				 size_t output_pad, unsigned int timeout_ms,
				 size_t *received)
{
	return afk_service_call_ticket(service, group, command, data, data_len,
				       data_pad, output, output_len, output_pad,
				       timeout_ms, received, NULL);
}

int afk_service_call_ticket(struct apple_epic_service *service, u16 group,
			    u32 command, const void *data, size_t data_len,
			    size_t data_pad, void *output, size_t output_len,
			    size_t output_pad, unsigned int timeout_ms,
			    size_t *received, struct afk_ticket *ticket)
{
	struct epic_service_call *call;
	size_t wire_received = 0, result_size;
	void *bfr;
	size_t bfr_len = max(data_len + data_pad, output_len + output_pad) +
			 sizeof(*call);
	int ret;
	u32 retcode;
	u32 retlen;

	if (received)
		*received = 0;
	if (!service)
		return -ENODEV;

	bfr = kvzalloc(bfr_len, GFP_KERNEL);
	if (!bfr)
		return -ENOMEM;

	call = bfr;

	memset(call, 0, sizeof(*call));
	call->group = cpu_to_le16(group);
	call->command = cpu_to_le32(command);
	call->data_len = cpu_to_le32(service->ep->inline_v2 ? data_len :
				   data_len + data_pad);
	call->magic = cpu_to_le32(EPIC_SERVICE_CALL_MAGIC);

	memcpy(bfr + sizeof(*call), data, data_len);

	/* Inline carries only the request; its response capacity is independent. */
	ret = afk_send_command_ticket(service, EPIC_SUBTYPE_STD_SERVICE, bfr,
				      service->ep->inline_v2 ? sizeof(*call) + data_len :
				      bfr_len, bfr, bfr_len, &retcode, timeout_ms,
				      received ? &wire_received : NULL, ticket, true);
	if (ret) {
		if (ret == -ENODEV)
			dev_dbg(service->ep->dcp->dev,
				"AFK[ep:%02x]: %s (chan:%u) service call group %u cmd %u aborted: %d\n",
				service->ep->endpoint, service->ops->name,
				service->channel, group, command, ret);
		else
			dev_warn(service->ep->dcp->dev,
				 "AFK[ep:%02x]: %s (chan:%u) service call group %u cmd %u failed to complete: %d\n",
				 service->ep->endpoint, service->ops->name,
				 service->channel, group, command, ret);
		goto out;
	}
	if (retcode) {
		dev_warn(service->ep->dcp->dev,
			 "AFK[ep:%02x]: %s (chan:%u) service call group %u cmd %u returned retcode 0x%08x (reply data_len %u)\n",
			 service->ep->endpoint, service->ops->name,
			 service->channel, group, command, retcode,
			 le32_to_cpu(call->data_len));
		ret = -EINVAL;
		goto out;
	}
	if (received) {
		/* The reply may use the padding reserved after the output. */
		ret = afkv2_service_reply_size(bfr, wire_received, group, command,
					       output_len + output_pad, &result_size);
		if (ret)
			goto out;
		*received = min(result_size, output_len);
	}
	if (!afkv2_service_header_ok(call, sizeof(*call), group, command)) {
		dev_warn(service->ep->dcp->dev,
			 "AFK[ep:%02x]: %s (chan:%u) service call reply mismatch: sent magic 0x%08x group %u cmd %u, got magic 0x%08x group %u cmd %u\n",
			 service->ep->endpoint, service->ops->name,
			 service->channel, EPIC_SERVICE_CALL_MAGIC, group,
			 command, le32_to_cpu(call->magic),
			 le16_to_cpu(call->group), le32_to_cpu(call->command));
		ret = -EINVAL;
		goto out;
	}
	dev_dbg(service->ep->dcp->dev,
		"AFK[ep:%02x]: %s (chan:%u) service call group %u cmd %u ok (reply data_len %u)\n",
		service->ep->endpoint, service->ops->name, service->channel,
		group, command, le32_to_cpu(call->data_len));

	retlen = le32_to_cpu(call->data_len);
	if (output_len < retlen)
		retlen = output_len;
	if (output && output_len) {
		memset(output, 0, output_len);
		memcpy(output, bfr + sizeof(*call), retlen);
	}

out:
	kvfree(bfr);
	return ret;
}

/**
 * afk_service_call_nowait - send a service call without waiting for its reply
 * @service: the service to call
 * @group: the call's group
 * @command: the call's command
 * @data: the call's input
 * @data_len: the length of @data
 * @data_pad: padding sent after @data
 * @output_pad: room for the reply, as afk_service_call() gives a call
 *              without output
 *
 * For a call whose answer the caller does not need, such as the Close of an
 * instance it retires right after: the message afk_service_call() sends,
 * not waited for. The command keeps its slot and DMA buffers until its
 * reply frees them, as one that timed out does (free_on_ack); a service
 * retired meanwhile still takes that reply (afk_service_matches()).
 * Not for compact EPIC.
 *
 * Return: 0 once the call is published, or a negative error.
 */
int afk_service_call_nowait(struct apple_epic_service *service, u16 group,
			    u32 command, const void *data, size_t data_len,
			    size_t data_pad, size_t output_pad)
{
	struct epic_service_call *call;
	size_t bfr_len;
	void *bfr;
	int ret;

	if (!service)
		return -ENODEV;
	bfr_len = max(data_len + data_pad, output_pad) + sizeof(*call);
	bfr = kvzalloc(bfr_len, GFP_KERNEL);
	if (!bfr)
		return -ENOMEM;

	call = bfr;
	call->group = cpu_to_le16(group);
	call->command = cpu_to_le32(command);
	call->data_len = cpu_to_le32(service->ep->inline_v2 ? data_len :
				   data_len + data_pad);
	call->magic = cpu_to_le32(EPIC_SERVICE_CALL_MAGIC);
	if (data_len)
		memcpy(bfr + sizeof(*call), data, data_len);

	ret = afk_send_command_common(service, EPIC_SUBTYPE_STD_SERVICE, bfr,
				      service->ep->inline_v2 ? sizeof(*call) + data_len :
				      bfr_len, NULL, bfr_len, NULL, 0, NULL, NULL,
				      NULL, false, true);
	kvfree(bfr);
	return ret;
}

int afk_send_command_with_reply_len_timeout(struct apple_epic_service *service,
					    u8 type, const void *payload,
					    size_t payload_len, void *output,
					    size_t output_len, u32 *retcode,
					    unsigned int timeout_ms,
					    size_t *reply_len)
{
	KUNIT_STATIC_STUB_REDIRECT(afk_send_command_with_reply_len_timeout,
				   service, type, payload, payload_len, output,
				   output_len, retcode, timeout_ms, reply_len);
	if (!reply_len)
		return -EINVAL;
	return afk_send_command_common(service, type, payload, payload_len,
				       output, output_len, retcode, timeout_ms,
				       NULL, reply_len, NULL, false, false);
}

int afk_send_command_with_reply_len(struct apple_epic_service *service, u8 type,
				    const void *payload, size_t payload_len,
				    void *output, size_t output_len,
				    u32 *retcode, size_t *reply_len)
{
	return afk_send_command_with_reply_len_timeout(service, type, payload,
						       payload_len, output,
						       output_len, retcode,
						       MSEC_PER_SEC, reply_len);
}

int afk_service_call_with_reply_len(struct apple_epic_service *service,
		u16 group, u32 command, const void *data, size_t data_len,
		size_t data_pad, void *output, size_t output_len,
		size_t output_pad, size_t *reply_len)
{
	struct epic_service_call *call;
	void *bfr;
	size_t bfr_len, input_size, output_size, received = 0;
	int ret;
	u32 retcode;
	u32 retlen;

	if (!reply_len)
		return -EINVAL;
	*reply_len = 0;
	if (!service)
		return -ENODEV;
	if (check_add_overflow(data_len, data_pad, &input_size) ||
	    check_add_overflow(output_len, output_pad, &output_size) ||
	    check_add_overflow(max(input_size, output_size), sizeof(*call),
			       &bfr_len) || bfr_len > U32_MAX)
		return -EOVERFLOW;

	bfr = kvzalloc(bfr_len, GFP_KERNEL);
	if (!bfr)
		return -ENOMEM;

	call = bfr;

	memset(call, 0, sizeof(*call));
	call->group = cpu_to_le16(group);
	call->command = cpu_to_le32(command);
	call->data_len = cpu_to_le32(data_len + data_pad);
	call->magic = cpu_to_le32(EPIC_SERVICE_CALL_MAGIC);

	memcpy(bfr + sizeof(*call), data, data_len);

	ret = afk_send_command_common(service, EPIC_SUBTYPE_STD_SERVICE, bfr,
				      bfr_len, bfr, bfr_len, &retcode,
				      MSEC_PER_SEC, NULL, &received, NULL, false,
				      false);
	if (ret)
		goto out;
	if (retcode) {
		ret = -EINVAL;
		goto out;
	}
	ret = afk_reply_size_valid(true, received, bfr_len, sizeof(*call));
	if (ret)
		goto out;
	if (!afkv2_service_header_ok(call, sizeof(*call), group, command)) {
		ret = -EINVAL;
		goto out;
	}

	retlen = le32_to_cpu(call->data_len);
	ret = afk_service_body_size_valid(received, sizeof(*call), retlen,
					  output_len);
	if (ret)
		goto out;
	*reply_len = retlen;
	if (output && output_len) {
		memset(output, 0, output_len);
		memcpy(output, bfr + sizeof(*call), retlen);
	}

out:
	kvfree(bfr);
	return ret;
}
