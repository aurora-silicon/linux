// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2012 Broadcom Corporation
 */
#include <linux/netdevice.h>

#include "brcmu_wifi.h"
#include "brcmu_utils.h"

#include "cfg80211.h"
#include "core.h"
#include "debug.h"
#include "tracepoint.h"
#include "feature.h"
#include "fweh.h"
#include "fwil.h"
#include "fwil_types.h"
#include "proto.h"
#include "bus.h"
#include "fwvid.h"
/**
 * struct brcmf_fweh_queue_item - event item on event queue.
 *
 * @q: list element for queuing.
 * @code: event code.
 * @ifidx: interface index related to this event.
 * @ifaddr: ethernet address for interface.
 * @emsg: common parameters of the firmware event message.
 * @datalen: length of the data array
 * @data: event specific data part of the firmware event.
 */
struct brcmf_fweh_queue_item {
	struct list_head q;
	u32 code;
	u8 ifidx;
	u8 ifaddr[ETH_ALEN];
	struct brcmf_event_msg_be emsg;
	u32 datalen;
	u8 data[] __counted_by(datalen);
};

/*
 * struct brcmf_fweh_event_name - code, name mapping entry.
 */
struct brcmf_fweh_event_name {
	enum brcmf_fweh_event_code code;
	const char *name;
};

#ifdef DEBUG
#define BRCMF_ENUM_DEF(id, val) \
	{ val, #id },

/* array for mapping code to event name */
static struct brcmf_fweh_event_name fweh_event_names[] = {
	BRCMF_FWEH_EVENT_ENUM_DEFLIST
};
#undef BRCMF_ENUM_DEF

/**
 * brcmf_fweh_event_name() - returns name for given event code.
 *
 * @code: code to lookup.
 */
const char *brcmf_fweh_event_name(enum brcmf_fweh_event_code code)
{
	int i;
	for (i = 0; i < ARRAY_SIZE(fweh_event_names); i++) {
		if (fweh_event_names[i].code == code)
			return fweh_event_names[i].name;
	}
	return "unknown";
}
#else
const char *brcmf_fweh_event_name(enum brcmf_fweh_event_code code)
{
	return "nodebug";
}
#endif
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fweh_event_name);

/**
 * brcmf_fweh_queue_event() - create and queue event.
 *
 * @fweh: firmware event handling info.
 * @event: event queue entry.
 */
static void brcmf_fweh_queue_event(struct brcmf_fweh_info *fweh,
				   struct brcmf_fweh_queue_item *event)
{
	ulong flags;

	spin_lock_irqsave(&fweh->evt_q_lock, flags);
	list_add_tail(&event->q, &fweh->event_q);
	spin_unlock_irqrestore(&fweh->evt_q_lock, flags);
	schedule_work(&fweh->event_work);
}

static int brcmf_fweh_call_event_handler(struct brcmf_pub *drvr,
					 struct brcmf_if *ifp,
					 u32 fwcode,
					 struct brcmf_event_msg *emsg,
					 void *data)
{
	struct brcmf_fweh_info *fweh;
	int err = -EINVAL;

	if (ifp) {
		fweh = ifp->drvr->fweh;

		/* handle the event if valid interface and handler */
		if (fwcode < fweh->num_event_codes &&
		    fweh->evt_handler[fwcode])
			err = fweh->evt_handler[fwcode](ifp, emsg, data);
		else
			bphy_err(drvr, "unhandled fwevt %d ignored\n", fwcode);
	} else {
		bphy_err(drvr, "no interface object\n");
	}
	return err;
}

/**
 * brcmf_fweh_handle_if_event() - handle IF event.
 *
 * @drvr: driver information object.
 * @emsg: event message object.
 * @data: event object.
 */
static void brcmf_fweh_handle_if_event(struct brcmf_pub *drvr,
				       struct brcmf_event_msg *emsg,
				       void *data)
{
	struct brcmf_if_event *ifevent = data;
	struct brcmf_if *ifp;
	bool is_p2pdev;

	if (emsg->datalen < sizeof(*ifevent)) {
		bphy_err(drvr, "short IF event: %u\n", emsg->datalen);
		return;
	}

	brcmf_dbg(EVENT, "action: %u ifidx: %u bsscfgidx: %u flags: %u role: %u\n",
		  ifevent->action, ifevent->ifidx, ifevent->bsscfgidx,
		  ifevent->flags, ifevent->role);

	/* The P2P Device interface event must not be ignored contrary to what
	 * firmware tells us. Older firmware uses p2p noif, with sta role.
	 * This should be accepted when p2pdev_setup is ongoing. TDLS setup will
	 * use the same ifevent and should be ignored.
	 */
	is_p2pdev = ((ifevent->flags & BRCMF_E_IF_FLAG_NOIF) &&
		     (ifevent->role == BRCMF_E_IF_ROLE_P2P_CLIENT ||
		      ((ifevent->role == BRCMF_E_IF_ROLE_STA) &&
		       (drvr->fweh->p2pdev_setup_ongoing))));
	if (!is_p2pdev && (ifevent->flags & BRCMF_E_IF_FLAG_NOIF)) {
		brcmf_dbg(EVENT, "event can be ignored\n");
		return;
	}
	if (ifevent->ifidx >= BRCMF_MAX_IFS) {
		bphy_err(drvr, "invalid interface index: %u\n", ifevent->ifidx);
		return;
	}
	if (ifevent->bsscfgidx >= BRCMF_MAX_IFS) {
		bphy_err(drvr, "invalid bsscfg index: %u\n",
			 ifevent->bsscfgidx);
		return;
	}

	ifp = drvr->iflist[ifevent->bsscfgidx];

	if (ifevent->action == BRCMF_E_IF_ADD) {
		brcmf_dbg(EVENT, "adding %s (%pM)\n", emsg->ifname,
			  emsg->addr);
		ifp = brcmf_add_if(drvr, ifevent->bsscfgidx, ifevent->ifidx,
				   is_p2pdev, emsg->ifname, emsg->addr);
		if (IS_ERR(ifp))
			return;
		if (!is_p2pdev)
			brcmf_proto_add_if(drvr, ifp);
		if (drvr->fweh->num_event_codes <= BRCMF_E_IF ||
		    !drvr->fweh->evt_handler[BRCMF_E_IF])
			if (brcmf_net_attach(ifp, false) < 0)
				return;
	}

	if (ifp && ifevent->action == BRCMF_E_IF_CHANGE)
		brcmf_proto_reset_if(drvr, ifp);

	brcmf_fweh_call_event_handler(drvr, ifp, emsg->event_code, emsg,
				      data);

	/* The handler above establishes the vif <-> ifp linkage. Only then can
	 * the AWDL netdev be registered, and only from here: this worker holds
	 * no locks, unlike the vendor command that requested the interface.
	 */
	if (ifp && ifevent->action == BRCMF_E_IF_ADD)
		brcmf_cfg80211_awdl_attach_pending(ifp);

	if (ifp && ifevent->action == BRCMF_E_IF_DEL) {
		bool armed = brcmf_cfg80211_vif_event_armed(drvr->config);

		/* Default handling in case no-one waits for this event */
		if (!armed)
			brcmf_remove_interface(ifp, false);
	}
}

static void brcmf_fweh_map_event_code(struct brcmf_fweh_info *fweh,
				      enum brcmf_fweh_event_code code,
				      u32 *fw_code)
{
	int i;

	if (WARN_ON(!fw_code))
		return;

	*fw_code = code;
	if (fweh->event_map) {
		for (i = 0; i < fweh->event_map->n_items; i++) {
			if (fweh->event_map->items[i].code == code) {
				*fw_code = fweh->event_map->items[i].fwevt_code;
				break;
			}
		}
	}
}

static void brcmf_fweh_map_fwevt_code(struct brcmf_fweh_info *fweh, u32 fw_code,
				      enum brcmf_fweh_event_code *code)
{
	int i;

	if (WARN_ON(!code))
		return;

	*code = fw_code;
	if (fweh->event_map) {
		for (i = 0; i < fweh->event_map->n_items; i++) {
			if (fweh->event_map->items[i].fwevt_code == fw_code) {
				*code = fweh->event_map->items[i].code;
				break;
			}
		}
	}
}

/**
 * brcmf_fweh_dequeue_event() - get event from the queue.
 *
 * @fweh: firmware event handling info.
 */
static struct brcmf_fweh_queue_item *
brcmf_fweh_dequeue_event(struct brcmf_fweh_info *fweh)
{
	struct brcmf_fweh_queue_item *event = NULL;
	ulong flags;

	spin_lock_irqsave(&fweh->evt_q_lock, flags);
	if (!list_empty(&fweh->event_q)) {
		event = list_first_entry(&fweh->event_q,
					 struct brcmf_fweh_queue_item, q);
		list_del(&event->q);
	}
	spin_unlock_irqrestore(&fweh->evt_q_lock, flags);

	return event;
}

/**
 * brcmf_fweh_idle() - no firmware event is queued or being handled.
 *
 * @drvr: driver information object.
 */
bool brcmf_fweh_idle(struct brcmf_pub *drvr)
{
	struct brcmf_fweh_info *fweh = drvr->fweh;
	unsigned long flags;
	bool empty;

	spin_lock_irqsave(&fweh->evt_q_lock, flags);
	empty = list_empty(&fweh->event_q);
	spin_unlock_irqrestore(&fweh->evt_q_lock, flags);
	return empty && !work_busy(&fweh->event_work);
}

/**
 * brcmf_fweh_event_worker() - firmware event worker.
 *
 * @work: worker object.
 */
static void brcmf_fweh_event_worker(struct work_struct *work)
{
	struct brcmf_pub *drvr;
	struct brcmf_if *ifp;
	struct brcmf_fweh_info *fweh;
	struct brcmf_fweh_queue_item *event;
	int err = 0;
	struct brcmf_event_msg_be *emsg_be;
	struct brcmf_event_msg emsg;

	fweh = container_of(work, struct brcmf_fweh_info, event_work);
	drvr = fweh->drvr;

	while ((event = brcmf_fweh_dequeue_event(fweh))) {
		enum brcmf_fweh_event_code code;

		brcmf_fweh_map_fwevt_code(fweh, event->code, &code);
		brcmf_dbg(EVENT, "event %s (%u:%u) ifidx %u bsscfg %u addr %pM\n",
			  brcmf_fweh_event_name(code), code, event->code,
			  event->emsg.ifidx, event->emsg.bsscfgidx,
			  event->emsg.addr);
		if (event->emsg.bsscfgidx >= BRCMF_MAX_IFS) {
			bphy_err(drvr, "invalid bsscfg index: %u\n",
				 event->emsg.bsscfgidx);
			goto event_free;
		}

		/* convert event message */
		emsg_be = &event->emsg;
		emsg.version = be16_to_cpu(emsg_be->version);
		emsg.flags = be16_to_cpu(emsg_be->flags);
		emsg.event_code = code;
		emsg.status = be32_to_cpu(emsg_be->status);
		emsg.reason = be32_to_cpu(emsg_be->reason);
		emsg.auth_type = be32_to_cpu(emsg_be->auth_type);
		emsg.datalen = be32_to_cpu(emsg_be->datalen);
		memcpy(emsg.addr, emsg_be->addr, ETH_ALEN);
		memcpy(emsg.ifname, emsg_be->ifname, sizeof(emsg.ifname));
		emsg.ifidx = emsg_be->ifidx;
		emsg.bsscfgidx = emsg_be->bsscfgidx;

		brcmf_dbg(EVENT, "  version %u flags %u status %u reason %u\n",
			  emsg.version, emsg.flags, emsg.status, emsg.reason);
		brcmf_dbg_hex_dump(BRCMF_EVENT_ON(), event->data,
				   min_t(u32, emsg.datalen, 64),
				   "event payload, len=%d\n", emsg.datalen);

		/* special handling of interface event */
		if (event->code == BRCMF_E_IF) {
			brcmf_fweh_handle_if_event(drvr, &emsg, event->data);
			goto event_free;
		}

		if (event->code == BRCMF_E_TDLS_PEER_EVENT)
			ifp = drvr->iflist[0];
		else
			ifp = drvr->iflist[emsg.bsscfgidx];
		err = brcmf_fweh_call_event_handler(drvr, ifp, event->code,
						    &emsg, event->data);
		if (err) {
			bphy_err(drvr, "event handler failed (%d)\n",
				 event->code);
			err = 0;
		}
event_free:
		kfree(event);
	}
}

/**
 * brcmf_fweh_p2pdev_setup() - P2P device setup ongoing (or not).
 *
 * @ifp: ifp on which setup is taking place or finished.
 * @ongoing: p2p device setup in progress (or not).
 */
void brcmf_fweh_p2pdev_setup(struct brcmf_if *ifp, bool ongoing)
{
	ifp->drvr->fweh->p2pdev_setup_ongoing = ongoing;
}

/**
 * brcmf_fweh_attach() - initialize firmware event handling.
 *
 * @drvr: driver information object.
 */
int brcmf_fweh_attach(struct brcmf_pub *drvr)
{
	struct brcmf_fweh_info *fweh;
	int err;

	err = brcmf_fwvid_alloc_fweh_info(drvr);
	if (err < 0)
		return err;

	fweh = drvr->fweh;
	fweh->drvr = drvr;

	fweh->event_mask_len = DIV_ROUND_UP(fweh->num_event_codes, 8);
	fweh->event_mask = kzalloc(fweh->event_mask_len, GFP_KERNEL);
	if (!fweh->event_mask)
		return -ENOMEM;

	INIT_WORK(&fweh->event_work, brcmf_fweh_event_worker);
	spin_lock_init(&fweh->evt_q_lock);
	INIT_LIST_HEAD(&fweh->event_q);
	return 0;
}

/**
 * brcmf_fweh_detach() - cleanup firmware event handling.
 *
 * @drvr: driver information object.
 */
void brcmf_fweh_detach(struct brcmf_pub *drvr)
{
	struct brcmf_fweh_info *fweh = drvr->fweh;

	if (!fweh)
		return;

	/* Stop the worker if initialized. brcmf_detach() calls this with the
	 * event producers stopped, before its interfaces go away, so first run
	 * the events still queued: a worker that was queued but had not started
	 * would otherwise be cancelled with its events left on the queue.
	 */
	if (fweh->event_work.func) {
		flush_work(&fweh->event_work);
		cancel_work_sync(&fweh->event_work);
		WARN_ON(!list_empty(&fweh->event_q));
	}
	drvr->fweh = NULL;
	kfree(fweh->event_mask);
	kfree(fweh);
}

/**
 * brcmf_fweh_register() - register handler for given event code.
 *
 * @drvr: driver information object.
 * @code: event code.
 * @handler: handler for the given event code.
 */
int brcmf_fweh_register(struct brcmf_pub *drvr, enum brcmf_fweh_event_code code,
			brcmf_fweh_handler_t handler)
{
	struct brcmf_fweh_info *fweh = drvr->fweh;
	u32 evt_handler_idx;

	brcmf_fweh_map_event_code(fweh, code, &evt_handler_idx);
	if (evt_handler_idx >= fweh->num_event_codes) {
		bphy_err(drvr, "event code %d (%u) out of range\n",
			 code, evt_handler_idx);
		return -EINVAL;
	}

	if (fweh->evt_handler[evt_handler_idx]) {
		bphy_err(drvr, "event code %d already registered\n", code);
		return -ENOSPC;
	}

	fweh->evt_handler[evt_handler_idx] = handler;
	brcmf_dbg(TRACE, "event handler registered for %s\n",
		  brcmf_fweh_event_name(code));
	return 0;
}
BRCMF_EXPORT_SYMBOL_GPL(brcmf_fweh_register);

/**
 * brcmf_fweh_unregister() - remove handler for given code.
 *
 * @drvr: driver information object.
 * @code: event code.
 */
void brcmf_fweh_unregister(struct brcmf_pub *drvr,
			   enum brcmf_fweh_event_code code)
{
	struct brcmf_fweh_info *fweh = drvr->fweh;
	u32 evt_handler_idx;

	brcmf_dbg(TRACE, "event handler cleared for %s\n",
		  brcmf_fweh_event_name(code));
	brcmf_fweh_map_event_code(fweh, code, &evt_handler_idx);
	if (evt_handler_idx >= fweh->num_event_codes)
		return;
	fweh->evt_handler[evt_handler_idx] = NULL;
}

/**
 * brcmf_fweh_init_events() - initialize event handling.
 *
 * @ifp: primary interface object.
 */
int brcmf_fweh_init_events(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_fweh_info *fweh = drvr->fweh;
	struct brcmf_eventmsgs_ext_le *eventmsgs = NULL;
	size_t size = sizeof(*eventmsgs) + fweh->event_mask_len;
	bool ext = brcmf_feat_is_enabled(ifp, BRCMF_FEAT_EVENT_MSGS_EXT);
	u8 *mask;
	int err;

	if (ext) {
		eventmsgs = kzalloc(size, GFP_KERNEL);
		if (!eventmsgs)
			return -ENOMEM;

		eventmsgs->version = EVENTMSGS_VER;
		eventmsgs->command = EVENTMSGS_NONE;
		eventmsgs->len = fweh->event_mask_len;
		eventmsgs->maxgetsize = fweh->event_mask_len;
		mask = eventmsgs->mask;
		err = brcmf_fil_iovar_data_get(ifp, "event_msgs_ext",
					       eventmsgs, size);
	} else {
		mask = fweh->event_mask;
		err = brcmf_fil_iovar_data_get(ifp, "event_msgs",
					       fweh->event_mask,
					       fweh->event_mask_len);
	}

	if (err) {
		bphy_err(drvr, "Get event_msgs error (%d)\n", err);
		kfree(eventmsgs);
		return err;
	}

	brcmf_dbg(EVENT, "Event mask len: driver=%d fw=%d\n",
		  fweh->event_mask_len,
		  ext ? eventmsgs->len : fweh->event_mask_len);

	/* want to handle IF event as well */
	if (fweh->num_event_codes > BRCMF_E_IF) {
		brcmf_dbg(EVENT, "enable event IF\n");
		setbit(mask, BRCMF_E_IF);
	}

	if (ext) {
		eventmsgs->version = EVENTMSGS_VER;
		eventmsgs->command = EVENTMSGS_SET_MASK;
		eventmsgs->len = fweh->event_mask_len;
		err = brcmf_fil_iovar_data_set(ifp, "event_msgs_ext",
					       eventmsgs, size);
	} else {
		err = brcmf_fil_iovar_data_set(ifp, "event_msgs",
					       fweh->event_mask,
					       fweh->event_mask_len);
	}

	if (err)
		bphy_err(drvr, "Set event_msgs error (%d)\n", err);

	kfree(eventmsgs);
	return err;
}

/**
 * brcmf_fweh_activate_events() - enables firmware events registered.
 *
 * @ifp: primary interface object.
 */
int brcmf_fweh_activate_events(struct brcmf_if *ifp)
{
	struct brcmf_pub *drvr = ifp->drvr;
	struct brcmf_fweh_info *fweh = drvr->fweh;
	struct brcmf_eventmsgs_ext_le *eventmsgs;
	size_t size = sizeof(*eventmsgs) + fweh->event_mask_len;
	int i, err;

	memset(fweh->event_mask, 0, fweh->event_mask_len);
	for (i = 0; i < fweh->num_event_codes; i++) {
		if (fweh->evt_handler[i]) {
			enum brcmf_fweh_event_code code;

			brcmf_fweh_map_fwevt_code(fweh, i, &code);
			brcmf_dbg(EVENT, "enable event %s\n",
				  brcmf_fweh_event_name(code));
			setbit(fweh->event_mask, i);
		}
	}

	/* want to handle IF event as well */
	if (fweh->num_event_codes > BRCMF_E_IF) {
		brcmf_dbg(EVENT, "enable event IF\n");
		setbit(fweh->event_mask, BRCMF_E_IF);
	}

	/* allow per-vendor method to activate firmware events */
	if (!brcmf_fwvid_activate_events(ifp))
		return 0;

	if (brcmf_feat_is_enabled(ifp, BRCMF_FEAT_EVENT_MSGS_EXT)) {
		eventmsgs = kzalloc(size, GFP_KERNEL);
		if (!eventmsgs)
			return -ENOMEM;

		eventmsgs->version = EVENTMSGS_VER;
		eventmsgs->command = EVENTMSGS_SET_MASK;
		eventmsgs->len = fweh->event_mask_len;
		memcpy(eventmsgs->mask, fweh->event_mask, fweh->event_mask_len);

		err = brcmf_fil_iovar_data_set(ifp, "event_msgs_ext",
					       eventmsgs, size);
		kfree(eventmsgs);
	} else {
		err = brcmf_fil_iovar_data_set(ifp, "event_msgs",
					       fweh->event_mask,
					       fweh->event_mask_len);
	}

	if (err)
		bphy_err(drvr, "Set event_msgs error (%d)\n", err);

	return err;
}

/**
 * brcmf_fweh_process_event() - process skb as firmware event.
 *
 * @drvr: driver information object.
 * @event_packet: event packet to process.
 * @packet_len: length of the packet
 * @gfp: memory allocation flags.
 *
 * If the packet buffer contains a firmware event message it will
 * dispatch the event to a registered handler (using worker).
 */
void brcmf_fweh_process_event(struct brcmf_pub *drvr,
			      struct brcmf_event *event_packet,
			      u32 packet_len, gfp_t gfp)
{
	u32 fwevt_idx;
	struct brcmf_fweh_info *fweh = drvr->fweh;
	struct brcmf_fweh_queue_item *event;
	void *data;
	u32 datalen;

	if (!fweh || !event_packet || packet_len < sizeof(*event_packet))
		return;

	/* get event info */
	fwevt_idx = get_unaligned_be32(&event_packet->msg.event_type);
	datalen = get_unaligned_be32(&event_packet->msg.datalen);
	data = &event_packet[1];

	if (fwevt_idx >= fweh->num_event_codes)
		return;

	if (fwevt_idx != BRCMF_E_IF && !fweh->evt_handler[fwevt_idx])
		return;

	if (datalen > BRCMF_DCMD_MAXLEN ||
	    datalen > packet_len - sizeof(*event_packet))
		return;

	if (fwevt_idx == BRCMF_E_IF && datalen < sizeof(struct brcmf_if_event))
		return;

	event = kzalloc_flex(*event, data, datalen, gfp);
	if (!event)
		return;

	event->code = fwevt_idx;
	event->datalen = datalen;
	event->ifidx = event_packet->msg.ifidx;

	/* use memcpy to get aligned event message */
	memcpy(&event->emsg, &event_packet->msg, sizeof(event->emsg));
	memcpy(event->data, data, datalen);
	memcpy(event->ifaddr, event_packet->eth.h_dest, ETH_ALEN);

	brcmf_fweh_queue_event(fweh, event);
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>
#include <net/cfg80211.h>

#define BRCMF_FWEH_TEST_NUM_CODES	128

struct brcmf_fweh_test_ctx {
	struct brcmf_pub drvr;
	struct wiphy wiphy;
	struct brcmf_if ifp;
	struct brcmf_fweh_info *fweh;
	unsigned int handler_calls;
	unsigned int sentinel_calls;
	unsigned int activate_calls;
	bool saw_link_bit;
	bool saw_if_bit;
	bool saw_auth_bit;
};

static struct brcmf_fweh_test_ctx *brcmf_fweh_test_cur;

static void brcmf_fweh_test_noop_work(struct work_struct *work)
{
}

static int brcmf_fweh_test_handler(struct brcmf_if *ifp,
				   const struct brcmf_event_msg *evtmsg,
				   void *data)
{
	if (brcmf_fweh_test_cur)
		brcmf_fweh_test_cur->handler_calls++;
	return 0;
}

static int brcmf_fweh_test_sentinel_handler(struct brcmf_if *ifp,
					    const struct brcmf_event_msg *evtmsg,
					    void *data)
{
	if (brcmf_fweh_test_cur)
		brcmf_fweh_test_cur->sentinel_calls++;
	return 0;
}

static int brcmf_fweh_test_activate_events(struct brcmf_if *ifp)
{
	struct brcmf_fweh_info *fweh = ifp->drvr->fweh;

	if (brcmf_fweh_test_cur) {
		brcmf_fweh_test_cur->activate_calls++;
		brcmf_fweh_test_cur->saw_link_bit =
			isset(fweh->event_mask, BRCMF_E_LINK);
		brcmf_fweh_test_cur->saw_if_bit =
			isset(fweh->event_mask, BRCMF_E_IF);
		brcmf_fweh_test_cur->saw_auth_bit =
			isset(fweh->event_mask, BRCMF_E_AUTH);
	}
	return 0;
}

static const struct brcmf_fwvid_ops brcmf_fweh_test_vops = {
	.activate_events = brcmf_fweh_test_activate_events,
};

static void brcmf_fweh_test_drain_queue(struct brcmf_fweh_info *fweh)
{
	struct brcmf_fweh_queue_item *ev;

	cancel_work_sync(&fweh->event_work);
	while ((ev = brcmf_fweh_dequeue_event(fweh)))
		kfree(ev);
}

static void brcmf_fweh_test_teardown(void *data)
{
	struct brcmf_fweh_test_ctx *ctx = data;

	if (ctx->fweh)
		brcmf_fweh_test_drain_queue(ctx->fweh);
	if (brcmf_fweh_test_cur == ctx)
		brcmf_fweh_test_cur = NULL;
}

static struct brcmf_fweh_test_ctx *
brcmf_fweh_test_setup(struct kunit *test, uint num_codes, uint extra_slots)
{
	struct brcmf_fweh_test_ctx *ctx;
	size_t fweh_size;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	fweh_size = struct_size(ctx->fweh, evt_handler,
				num_codes + extra_slots);
	ctx->fweh = kunit_kzalloc(test, fweh_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->fweh);

	ctx->fweh->drvr = &ctx->drvr;
	ctx->fweh->num_event_codes = num_codes;
	ctx->fweh->event_mask_len = DIV_ROUND_UP(num_codes, 8);
	ctx->fweh->event_mask = kunit_kzalloc(test, ctx->fweh->event_mask_len,
					      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx->fweh->event_mask);
	INIT_WORK(&ctx->fweh->event_work, brcmf_fweh_test_noop_work);
	spin_lock_init(&ctx->fweh->evt_q_lock);
	INIT_LIST_HEAD(&ctx->fweh->event_q);
	/* Last: it runs first, while the memory it drains is still there. */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  brcmf_fweh_test_teardown,
						  ctx),
			0);

	ctx->drvr.wiphy = &ctx->wiphy;
	ctx->drvr.fweh = ctx->fweh;
	ctx->drvr.iflist[0] = &ctx->ifp;
	ctx->ifp.drvr = &ctx->drvr;

	brcmf_fweh_test_cur = ctx;
	return ctx;
}

static void brcmf_fweh_short_if_event_rejected_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct {
		struct brcmf_event ev;
		struct brcmf_if_event ifev;
	} __packed pkt = {};
	struct brcmf_event_msg emsg = {};
	u32 bad_lens[] = { 0, sizeof(struct brcmf_if_event) - 1 };
	int i;

	pkt.ev.msg.event_type = cpu_to_be32(BRCMF_E_IF);

	for (i = 0; i < ARRAY_SIZE(bad_lens); i++) {
		pkt.ev.msg.datalen = cpu_to_be32(bad_lens[i]);
		brcmf_fweh_process_event(&ctx->drvr, &pkt.ev,
					 sizeof(pkt.ev) + bad_lens[i],
					 GFP_KERNEL);
		KUNIT_EXPECT_TRUE_MSG(test, list_empty(&ctx->fweh->event_q),
				      "truncated IF event datalen=%u queued",
				      bad_lens[i]);
		brcmf_fweh_test_drain_queue(ctx->fweh);
	}

	/* Full-size IF event is accepted and queued. */
	pkt.ev.msg.datalen = cpu_to_be32(sizeof(pkt.ifev));
	brcmf_fweh_process_event(&ctx->drvr, &pkt.ev, sizeof(pkt), GFP_KERNEL);
	KUNIT_EXPECT_FALSE(test, list_empty(&ctx->fweh->event_q));
	brcmf_fweh_test_drain_queue(ctx->fweh);

	/* Defensive length check inside brcmf_fweh_handle_if_event(). */
	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_IF,
					    brcmf_fweh_test_handler),
			0);
	emsg.event_code = BRCMF_E_IF;
	emsg.datalen = sizeof(struct brcmf_if_event) - 1;
	brcmf_fweh_handle_if_event(&ctx->drvr, &emsg, &pkt.ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 0U);
}

static void brcmf_fweh_register_oob_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx = brcmf_fweh_test_setup(test, 8, 1);
	struct brcmf_fweh_event_map *map;
	brcmf_fweh_handler_t *canary =
		(brcmf_fweh_handler_t *)((u8 *)ctx->fweh +
					 struct_size(ctx->fweh, evt_handler, 8));

	/* Direct out-of-range event code must fail without writing slot 8. */
	*canary = NULL;
	KUNIT_EXPECT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, 8,
					    brcmf_fweh_test_handler),
			-EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, *canary, (brcmf_fweh_handler_t)NULL);

	/* Unregister out-of-range code must not clobber adjacent slot 8. */
	*canary = brcmf_fweh_test_sentinel_handler;
	brcmf_fweh_unregister(&ctx->drvr, 8);
	KUNIT_EXPECT_PTR_EQ(test, *canary,
			    (brcmf_fweh_handler_t)brcmf_fweh_test_sentinel_handler);

	/* Mapped firmware event code >= num_event_codes must also be rejected. */
	map = kunit_kzalloc(test, struct_size(map, items, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, map);
	map->n_items = 1;
	*((struct brcmf_fweh_event_map_item *)&map->items[0]) =
		(struct brcmf_fweh_event_map_item){
			.code = BRCMF_E_SET_SSID,
			.fwevt_code = 8,
		};
	ctx->fweh->event_map = map;

	*canary = NULL;
	KUNIT_EXPECT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_SET_SSID,
					    brcmf_fweh_test_handler),
			-EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, *canary, (brcmf_fweh_handler_t)NULL);
}

static void brcmf_fweh_call_handler_oob_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx = brcmf_fweh_test_setup(test, 8, 1);
	brcmf_fweh_handler_t *canary =
		(brcmf_fweh_handler_t *)((u8 *)ctx->fweh +
					 struct_size(ctx->fweh, evt_handler, 8));
	struct brcmf_event_msg emsg = {};

	*canary = brcmf_fweh_test_sentinel_handler;

	KUNIT_EXPECT_EQ(test,
			brcmf_fweh_call_event_handler(&ctx->drvr, &ctx->ifp,
						      8, &emsg, NULL),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ctx->sentinel_calls, 0U);
}

static void brcmf_fweh_activate_events_mask_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);

	ctx->drvr.vops = &brcmf_fweh_test_vops;
	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_LINK,
					    brcmf_fweh_test_handler),
			0);

	/* Seed a stale bit to verify activate_events rebuilds event_mask. */
	setbit(ctx->fweh->event_mask, BRCMF_E_AUTH);

	KUNIT_EXPECT_EQ(test, brcmf_fweh_activate_events(&ctx->ifp), 0);
	KUNIT_EXPECT_EQ(test, ctx->activate_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->saw_link_bit);
	KUNIT_EXPECT_TRUE(test, ctx->saw_if_bit);
	KUNIT_EXPECT_FALSE(test, ctx->saw_auth_bit);
}

static void brcmf_fweh_short_packet_guard_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	u8 tiny[4] = {};

	/* NULL packet or packet shorter than header must return before read. */
	brcmf_fweh_process_event(&ctx->drvr, NULL, 0, GFP_KERNEL);
	brcmf_fweh_process_event(&ctx->drvr, (struct brcmf_event *)tiny,
				 sizeof(tiny), GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->fweh->event_q));
}

static struct kunit_case brcmf_fweh_test_cases[] = {
	KUNIT_CASE(brcmf_fweh_short_if_event_rejected_test),
	KUNIT_CASE(brcmf_fweh_register_oob_test),
	KUNIT_CASE(brcmf_fweh_call_handler_oob_test),
	KUNIT_CASE(brcmf_fweh_activate_events_mask_test),
	KUNIT_CASE(brcmf_fweh_short_packet_guard_test),
	{}
};

static struct kunit_suite brcmf_fweh_test_suite = {
	.name = "brcmfmac-fweh",
	.test_cases = brcmf_fweh_test_cases,
};

kunit_test_suite(brcmf_fweh_test_suite);
#endif
