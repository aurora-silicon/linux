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
 * @fwcode: raw firmware event code.
 * @emsg: event message object.
 * @data: event object.
 */
static void brcmf_fweh_handle_if_event(struct brcmf_pub *drvr,
				       u32 fwcode,
				       struct brcmf_event_msg *emsg,
				       void *data)
{
	struct brcmf_if_event *ifevent = data;
	struct brcmf_if *ifp;
	bool is_p2pdev;
	bool armed = false;
	bool has_handler = false;
	int err;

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
		has_handler = fwcode < drvr->fweh->num_event_codes &&
			      drvr->fweh->evt_handler[fwcode];
		ifp = brcmf_add_if(drvr, ifevent->bsscfgidx, ifevent->ifidx,
				   is_p2pdev, emsg->ifname, emsg->addr);
		if (IS_ERR(ifp))
			return;
		if (!is_p2pdev)
			brcmf_proto_add_if(drvr, ifp);
		if (ifp->ndev && !has_handler) {
			if (brcmf_net_attach(ifp, false) < 0) {
				if (!is_p2pdev)
					brcmf_proto_del_if(drvr, ifp);
				free_netdev(ifp->ndev);
				return;
			}
		}
	}

	if (ifp && ifevent->action == BRCMF_E_IF_CHANGE)
		brcmf_proto_reset_if(drvr, ifp);

	/* Snapshot whether a waiter owns IF_DEL teardown before the handler
	 * wakes it and lets it disarm the event and free @ifp.
	 */
	if (ifp && ifevent->action == BRCMF_E_IF_DEL && drvr->config)
		armed = brcmf_cfg80211_vif_event_armed(drvr->config);

	err = brcmf_fweh_call_event_handler(drvr, ifp, fwcode, emsg, data);

	if (ifp && ifevent->action == BRCMF_E_IF_ADD && has_handler &&
	    err < 0) {
		brcmf_dbg(EVENT, "rolling back failed IF_ADD for %s (err=%d)\n",
			  emsg->ifname, err);
		if (drvr->iflist[ifevent->bsscfgidx] == ifp) {
			drvr->iflist[ifevent->bsscfgidx] = NULL;
			if (drvr->if2bss[ifevent->ifidx] == ifevent->bsscfgidx)
				drvr->if2bss[ifevent->ifidx] =
					BRCMF_BSSIDX_INVALID;
		}
		synchronize_net();
		if (!is_p2pdev)
			brcmf_proto_del_if(drvr, ifp);
		if (ifp->ndev)
			brcmf_net_detach(ifp->ndev, false);
		else
			kfree(ifp);
		return;
	}

	/* The handler above establishes the vif <-> ifp linkage. Only then can
	 * the AWDL netdev be registered, and only from here: this worker holds
	 * no locks, unlike the vendor command that requested the interface.
	 */
	if (ifp && ifevent->action == BRCMF_E_IF_ADD)
		brcmf_cfg80211_awdl_attach_pending(ifp);

	if (ifp && ifevent->action == BRCMF_E_IF_DEL && !armed &&
	    drvr->iflist[ifevent->bsscfgidx] == ifp) {
		/* Default handling in case no-one waits for this event */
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
		emsg.ifname[sizeof(emsg.ifname) - 1] = '\0';
		emsg.ifidx = emsg_be->ifidx;
		emsg.bsscfgidx = emsg_be->bsscfgidx;

		brcmf_dbg(EVENT, "  version %u flags %u status %u reason %u\n",
			  emsg.version, emsg.flags, emsg.status, emsg.reason);
		brcmf_dbg_hex_dump(BRCMF_EVENT_ON(), event->data,
				   min_t(u32, emsg.datalen, 64),
				   "event payload, len=%d\n", emsg.datalen);

		/* special handling of interface event */
		if (code == BRCMF_E_IF) {
			brcmf_fweh_handle_if_event(drvr, event->code, &emsg,
						   event->data);
			goto event_free;
		}

		if (code == BRCMF_E_TDLS_PEER_EVENT)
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
	if (!fweh->event_mask) {
		drvr->fweh = NULL;
		kfree(fweh);
		return -ENOMEM;
	}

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
	u32 if_fwcode;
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
	brcmf_fweh_map_event_code(fweh, BRCMF_E_IF, &if_fwcode);
	if (fweh->num_event_codes > if_fwcode) {
		brcmf_dbg(EVENT, "enable event IF\n");
		setbit(mask, if_fwcode);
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
	u32 if_fwcode;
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
	brcmf_fweh_map_event_code(fweh, BRCMF_E_IF, &if_fwcode);
	if (fweh->num_event_codes > if_fwcode) {
		brcmf_dbg(EVENT, "enable event IF\n");
		setbit(fweh->event_mask, if_fwcode);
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
	enum brcmf_fweh_event_code code;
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

	brcmf_fweh_map_fwevt_code(fweh, fwevt_idx, &code);
	if (code != BRCMF_E_IF && !fweh->evt_handler[fwevt_idx])
		return;

	if (datalen > BRCMF_DCMD_MAXLEN ||
	    datalen > packet_len - sizeof(*event_packet))
		return;

	if (code == BRCMF_E_IF && datalen < sizeof(struct brcmf_if_event))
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
#include "common.h"

#define BRCMF_FWEH_TEST_NUM_CODES	128

struct brcmf_fweh_test_ctx {
	struct brcmf_pub drvr;
	struct wiphy wiphy;
	struct brcmf_if ifp;
	struct brcmf_fweh_info *fweh;
	unsigned int handler_calls;
	unsigned int sentinel_calls;
	unsigned int activate_calls;
	unsigned int add_if_calls;
	unsigned int del_if_calls;
	unsigned int reset_if_calls;
	u32 last_event_code;
	struct brcmf_if *last_ifp;
	char last_ifname[IFNAMSIZ];
	bool saw_link_bit;
	bool saw_if_bit;
	bool saw_auth_bit;
	bool saw_mapped_if_bit;
	u32 mapped_if_bit_idx;
	bool disarm_and_free_on_event;
	bool disarm_only_on_event;
	bool del_if_saw_unpublished;
	bool fail_attach_ndev;
	int fail_attach_err;
	struct brcmf_if *fail_replace_ifp;
};

static struct brcmf_fweh_test_ctx *brcmf_fweh_test_cur;

static void brcmf_fweh_test_noop_work(struct work_struct *work)
{
}

static void brcmf_fweh_test_proto_add_if(struct brcmf_if *ifp)
{
	if (brcmf_fweh_test_cur)
		brcmf_fweh_test_cur->add_if_calls++;
}

static void brcmf_fweh_test_proto_del_if(struct brcmf_if *ifp)
{
	if (brcmf_fweh_test_cur) {
		brcmf_fweh_test_cur->del_if_calls++;
		brcmf_fweh_test_cur->del_if_saw_unpublished =
			ifp->drvr->iflist[ifp->bsscfgidx] != ifp;
	}
}

static void brcmf_fweh_test_proto_reset_if(struct brcmf_if *ifp)
{
	if (brcmf_fweh_test_cur)
		brcmf_fweh_test_cur->reset_if_calls++;
}

static int brcmf_fweh_test_handler(struct brcmf_if *ifp,
				   const struct brcmf_event_msg *evtmsg,
				   void *data)
{
	if (brcmf_fweh_test_cur) {
		brcmf_fweh_test_cur->handler_calls++;
		brcmf_fweh_test_cur->last_event_code = evtmsg->event_code;
		brcmf_fweh_test_cur->last_ifp = ifp;
		memcpy(brcmf_fweh_test_cur->last_ifname, evtmsg->ifname,
		       sizeof(brcmf_fweh_test_cur->last_ifname));
	}
	return 0;
}

static int brcmf_fweh_test_if_del_race_handler(struct brcmf_if *ifp,
					       const struct brcmf_event_msg *evtmsg,
					       void *data)
{
	struct brcmf_fweh_test_ctx *ctx = brcmf_fweh_test_cur;

	if (!ctx)
		return 0;

	ctx->handler_calls++;
	if (ctx->disarm_and_free_on_event) {
		brcmf_cfg80211_arm_vif_event(ctx->drvr.config, NULL);
		ctx->drvr.iflist[ifp->bsscfgidx] = NULL;
		kfree(ifp);
	} else if (ctx->disarm_only_on_event) {
		brcmf_cfg80211_arm_vif_event(ctx->drvr.config, NULL);
	}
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
		if (brcmf_fweh_test_cur->mapped_if_bit_idx <
		    fweh->num_event_codes)
			brcmf_fweh_test_cur->saw_mapped_if_bit =
				isset(fweh->event_mask,
				      brcmf_fweh_test_cur->mapped_if_bit_idx);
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
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &pkt.ifev);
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

static void brcmf_fweh_if_del_armed_race_and_null_cfg_test(struct kunit *test)
{
	static const struct brcmf_bus_ops empty_bus_ops = {};
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_cfg80211_vif *vif;
	struct brcmf_proto *proto;
	struct brcmf_bus *bus;
	struct brcmf_if *ifp;
	struct net_device *ndev;
	struct brcmf_event_msg emsg = {
		.event_code = BRCMF_E_IF,
		.datalen = sizeof(struct brcmf_if_event),
	};
	struct brcmf_if_event ifev = {
		.ifidx = 1,
		.bsscfgidx = 1,
		.action = BRCMF_E_IF_DEL,
	};

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	vif = kunit_kzalloc(test, sizeof(*vif), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, vif);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, bus);

	spin_lock_init(&cfg->vif_event.vif_event_lock);
	proto->del_if = brcmf_fweh_test_proto_del_if;
	bus->ops = &empty_bus_ops;
	ctx->drvr.config = cfg;
	ctx->drvr.proto = proto;
	ctx->drvr.bus_if = bus;

	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_IF,
					    brcmf_fweh_test_if_del_race_handler),
			0);

	/*
	 * Simulate a waiting del_vif caller that wakes inside the IF handler,
	 * disarms vif_event, clears iflist[], and frees ifp before
	 * brcmf_fweh_handle_if_event() resumes: must not UAF or call del_if.
	 */
	ifp = kzalloc_obj(*ifp);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	ifp->drvr = &ctx->drvr;
	ifp->bsscfgidx = 1;
	ifp->ifidx = 1;
	ctx->drvr.iflist[1] = ifp;
	brcmf_cfg80211_arm_vif_event(cfg, vif);
	ctx->disarm_and_free_on_event = true;

	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 0U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[1]);

	/*
	 * Even if iflist[] still points at ifp when the waiter disarms,
	 * snapshotting armed before the handler must prevent duplicate remove.
	 */
	ifp = kzalloc_obj(*ifp);
	KUNIT_ASSERT_NOT_NULL(test, ifp);
	ifp->drvr = &ctx->drvr;
	ifp->bsscfgidx = 1;
	ifp->ifidx = 1;
	ctx->drvr.iflist[1] = ifp;
	brcmf_cfg80211_arm_vif_event(cfg, vif);
	ctx->disarm_and_free_on_event = false;
	ctx->disarm_only_on_event = true;

	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->drvr.iflist[1], ifp);
	ctx->drvr.iflist[1] = NULL;
	kfree(ifp);

	/*
	 * NULL drvr->config on unsolicited IF_DEL must not dereference config
	 * and must cleanly remove the netdev-backed interface.
	 */
	brcmf_fweh_unregister(&ctx->drvr, BRCMF_E_IF);
	ctx->drvr.config = NULL;
	ndev = alloc_netdev(sizeof(*ifp), "wlan%d", NET_NAME_UNKNOWN,
			    ether_setup);
	KUNIT_ASSERT_NOT_NULL(test, ndev);
	ifp = netdev_priv(ndev);
	ifp->ndev = ndev;
	ifp->drvr = &ctx->drvr;
	ifp->bsscfgidx = 1;
	ifp->ifidx = 1;
	ctx->drvr.iflist[1] = ifp;
	ctx->drvr.if2bss[1] = 1;

	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 1U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[1]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], -1);
}

static void brcmf_fweh_ifname_nul_terminated_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct brcmf_fweh_queue_item *ev;

	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_LINK,
					    brcmf_fweh_test_handler),
			0);

	ev = kzalloc_flex(*ev, data, 0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ev);
	ev->code = BRCMF_E_LINK;
	memset(ev->emsg.ifname, 'A', sizeof(ev->emsg.ifname));
	list_add_tail(&ev->q, &ctx->fweh->event_q);

	brcmf_fweh_event_worker(&ctx->fweh->event_work);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_ifname[IFNAMSIZ - 1], '\0');
	KUNIT_EXPECT_EQ(test, strnlen(ctx->last_ifname, IFNAMSIZ),
			(size_t)(IFNAMSIZ - 1));
}

static void brcmf_fweh_if_add_net_attach_fail_cleanup_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_mp_device *settings;
	struct brcmf_proto *proto;
	struct brcmf_event_msg emsg = {
		.event_code = BRCMF_E_IF,
		.datalen = sizeof(struct brcmf_if_event),
		.ifname = "bad/name",
	};
	struct brcmf_if_event ifev = {
		.ifidx = 1,
		.bsscfgidx = 2,
		.action = BRCMF_E_IF_ADD,
	};

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	settings = kunit_kzalloc(test, sizeof(*settings), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, settings);
	KUNIT_ASSERT_NOT_NULL(test, proto);

	wiphy_net_set(&ctx->wiphy, &init_net);
	cfg->wiphy = &ctx->wiphy;
	proto->add_if = brcmf_fweh_test_proto_add_if;
	proto->del_if = brcmf_fweh_test_proto_del_if;
	ctx->drvr.config = cfg;
	ctx->drvr.settings = settings;
	ctx->drvr.proto = proto;
	ctx->drvr.if2bss[1] = -1;
	eth_random_addr(emsg.addr);

	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 1U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[2]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], -1);
}

static void brcmf_fweh_mapped_if_and_tdls_dispatch_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct brcmf_fweh_event_map *map;
	struct brcmf_proto *proto;
	struct {
		struct brcmf_event ev;
		struct brcmf_if_event ifev;
	} __packed pkt = {};
	const u32 mapped_if = 77;
	const u32 mapped_tdls = 78;

	map = kunit_kzalloc(test, struct_size(map, items, 2), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, map);
	KUNIT_ASSERT_NOT_NULL(test, proto);

	map->n_items = 2;
	*((struct brcmf_fweh_event_map_item *)&map->items[0]) =
		(struct brcmf_fweh_event_map_item){
			.code = BRCMF_E_IF,
			.fwevt_code = mapped_if,
		};
	*((struct brcmf_fweh_event_map_item *)&map->items[1]) =
		(struct brcmf_fweh_event_map_item){
			.code = BRCMF_E_TDLS_PEER_EVENT,
			.fwevt_code = mapped_tdls,
		};
	ctx->fweh->event_map = map;
	proto->reset_if = brcmf_fweh_test_proto_reset_if;
	ctx->drvr.proto = proto;
	ctx->drvr.vops = &brcmf_fweh_test_vops;
	ctx->mapped_if_bit_idx = mapped_if;

	/* Truncated mapped IF event must be rejected; full-size queued. */
	pkt.ev.msg.event_type = cpu_to_be32(mapped_if);
	pkt.ev.msg.datalen = cpu_to_be32(sizeof(pkt.ifev) - 1);
	brcmf_fweh_process_event(&ctx->drvr, &pkt.ev,
				 sizeof(pkt.ev) + sizeof(pkt.ifev) - 1,
				 GFP_KERNEL);
	KUNIT_EXPECT_TRUE(test, list_empty(&ctx->fweh->event_q));

	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_IF,
					    brcmf_fweh_test_handler),
			0);
	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_TDLS_PEER_EVENT,
					    brcmf_fweh_test_handler),
			0);

	/* Mapped IF event must dispatch via handle_if_event with raw fwcode. */
	pkt.ev.msg.datalen = cpu_to_be32(sizeof(pkt.ifev));
	pkt.ifev.action = BRCMF_E_IF_CHANGE;
	pkt.ifev.bsscfgidx = 0;
	pkt.ifev.ifidx = 0;
	brcmf_fweh_process_event(&ctx->drvr, &pkt.ev, sizeof(pkt), GFP_KERNEL);
	cancel_work_sync(&ctx->fweh->event_work);
	brcmf_fweh_event_worker(&ctx->fweh->event_work);
	KUNIT_EXPECT_EQ(test, ctx->reset_if_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->last_event_code, (u32)BRCMF_E_IF);

	/* Mapped TDLS event must route to primary iflist[0] regardless of bss. */
	memset(&pkt, 0, sizeof(pkt));
	pkt.ev.msg.event_type = cpu_to_be32(mapped_tdls);
	pkt.ev.msg.bsscfgidx = 3;
	brcmf_fweh_process_event(&ctx->drvr, &pkt.ev, sizeof(pkt.ev),
				 GFP_KERNEL);
	cancel_work_sync(&ctx->fweh->event_work);
	brcmf_fweh_event_worker(&ctx->fweh->event_work);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->last_event_code,
			(u32)BRCMF_E_TDLS_PEER_EVENT);
	KUNIT_EXPECT_PTR_EQ(test, ctx->last_ifp, &ctx->ifp);

	/* activate_events must enable mapped IF bit, not unmapped BRCMF_E_IF. */
	KUNIT_EXPECT_EQ(test, brcmf_fweh_activate_events(&ctx->ifp), 0);
	KUNIT_EXPECT_TRUE(test, ctx->saw_mapped_if_bit);
	KUNIT_EXPECT_FALSE(test, ctx->saw_if_bit);
}

static int brcmf_fweh_test_fail_handler(struct brcmf_if *ifp,
					const struct brcmf_event_msg *evtmsg,
					void *data)
{
	struct brcmf_fweh_test_ctx *ctx = brcmf_fweh_test_cur;

	if (ctx) {
		ctx->handler_calls++;
		ctx->last_event_code = evtmsg->event_code;
		ctx->last_ifp = ifp;
		if (ctx->fail_attach_ndev && ifp && ifp->ndev)
			ctx->fail_attach_err = brcmf_net_attach(ifp, false);
		if (ctx->fail_replace_ifp && ifp)
			ifp->drvr->iflist[ifp->bsscfgidx] =
				ctx->fail_replace_ifp;
	}
	return -EBADF;
}

static void brcmf_fweh_if_add_handler_fail_rollback_test(struct kunit *test)
{
	struct brcmf_fweh_test_ctx *ctx =
		brcmf_fweh_test_setup(test, BRCMF_FWEH_TEST_NUM_CODES, 0);
	struct brcmf_cfg80211_info *cfg;
	struct brcmf_mp_device *settings;
	struct brcmf_proto *proto;
	struct brcmf_if *existing_ifp;
	struct brcmf_if *other_ifp;
	struct brcmf_event_msg emsg = {
		.event_code = BRCMF_E_IF,
		.datalen = sizeof(struct brcmf_if_event),
		.ifname = "p2p0",
	};
	struct brcmf_if_event ifev = {
		.ifidx = 1,
		.bsscfgidx = 2,
		.action = BRCMF_E_IF_ADD,
	};

	cfg = kunit_kzalloc(test, sizeof(*cfg), GFP_KERNEL);
	settings = kunit_kzalloc(test, sizeof(*settings), GFP_KERNEL);
	proto = kunit_kzalloc(test, sizeof(*proto), GFP_KERNEL);
	other_ifp = kunit_kzalloc(test, sizeof(*other_ifp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cfg);
	KUNIT_ASSERT_NOT_NULL(test, settings);
	KUNIT_ASSERT_NOT_NULL(test, proto);
	KUNIT_ASSERT_NOT_NULL(test, other_ifp);

	wiphy_net_set(&ctx->wiphy, &init_net);
	cfg->wiphy = &ctx->wiphy;
	proto->add_if = brcmf_fweh_test_proto_add_if;
	proto->del_if = brcmf_fweh_test_proto_del_if;
	ctx->drvr.config = cfg;
	ctx->drvr.settings = settings;
	ctx->drvr.proto = proto;
	eth_random_addr(emsg.addr);

	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_IF,
					    brcmf_fweh_test_fail_handler),
			0);

	/* 1. Netdev IF_ADD with failing handler unpublishes before del_if and frees ndev. */
	ctx->drvr.if2bss[1] = BRCMF_BSSIDX_INVALID;
	ctx->del_if_saw_unpublished = false;
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 1U);
	KUNIT_EXPECT_TRUE(test, ctx->del_if_saw_unpublished);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[2]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], BRCMF_BSSIDX_INVALID);

	/* 2. Existing if2bss mapping on shared ifidx must not be clobbered on rollback. */
	ctx->drvr.if2bss[1] = 0;
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 2U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[2]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], 0);

	/* 3. Replacing an existing interface on the same (ifidx, bsscfgidx) clears if2bss. */
	ctx->drvr.if2bss[1] = BRCMF_BSSIDX_INVALID;
	existing_ifp = brcmf_add_if(&ctx->drvr, 2, 1, false, emsg.ifname,
				    emsg.addr);
	KUNIT_ASSERT_FALSE(test, IS_ERR(existing_ifp));
	KUNIT_ASSERT_EQ(test, ctx->drvr.if2bss[1], 2);
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 3U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[2]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], BRCMF_BSSIDX_INVALID);

	/* 4. If iflist[bsscfgidx] no longer points to ifp, leave iflist and if2bss intact. */
	ctx->drvr.if2bss[1] = BRCMF_BSSIDX_INVALID;
	ctx->fail_replace_ifp = other_ifp;
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	ctx->fail_replace_ifp = NULL;
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 4U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 4U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 4U);
	KUNIT_EXPECT_PTR_EQ(test, ctx->drvr.iflist[2], other_ifp);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], 2);
	ctx->drvr.iflist[2] = NULL;
	ctx->drvr.if2bss[1] = BRCMF_BSSIDX_INVALID;

	/* 5. Registered netdev created by a failing handler is detached via brcmf_net_detach. */
	ctx->fail_attach_ndev = true;
	ctx->fail_attach_err = -EINVAL;
	ctx->del_if_saw_unpublished = false;
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	ctx->fail_attach_ndev = false;
	KUNIT_EXPECT_EQ(test, ctx->fail_attach_err, 0);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 5U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 5U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 5U);
	KUNIT_EXPECT_TRUE(test, ctx->del_if_saw_unpublished);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[2]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[1], BRCMF_BSSIDX_INVALID);

	/* 6. Non-netdev P2P_DEVICE IF_ADD rollback skips proto del_if and frees ifp. */
	ifev.ifidx = 2;
	ifev.bsscfgidx = 3;
	ifev.flags = BRCMF_E_IF_FLAG_NOIF;
	ifev.role = BRCMF_E_IF_ROLE_P2P_CLIENT;
	ctx->drvr.if2bss[2] = BRCMF_BSSIDX_INVALID;
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 6U);
	KUNIT_EXPECT_EQ(test, ctx->add_if_calls, 5U);
	KUNIT_EXPECT_EQ(test, ctx->del_if_calls, 5U);
	KUNIT_EXPECT_NULL(test, ctx->drvr.iflist[3]);
	KUNIT_EXPECT_EQ(test, ctx->drvr.if2bss[2], BRCMF_BSSIDX_INVALID);

	/* 7. Succeeding handler keeps the newly added interface installed. */
	brcmf_fweh_unregister(&ctx->drvr, BRCMF_E_IF);
	KUNIT_ASSERT_EQ(test,
			brcmf_fweh_register(&ctx->drvr, BRCMF_E_IF,
					    brcmf_fweh_test_handler),
			0);
	brcmf_fweh_handle_if_event(&ctx->drvr, BRCMF_E_IF, &emsg, &ifev);
	KUNIT_EXPECT_EQ(test, ctx->handler_calls, 7U);
	KUNIT_ASSERT_NOT_NULL(test, ctx->drvr.iflist[3]);
	kfree(ctx->drvr.iflist[3]);
	ctx->drvr.iflist[3] = NULL;
}

static struct kunit_case brcmf_fweh_test_cases[] = {
	KUNIT_CASE(brcmf_fweh_short_if_event_rejected_test),
	KUNIT_CASE(brcmf_fweh_register_oob_test),
	KUNIT_CASE(brcmf_fweh_call_handler_oob_test),
	KUNIT_CASE(brcmf_fweh_activate_events_mask_test),
	KUNIT_CASE(brcmf_fweh_short_packet_guard_test),
	KUNIT_CASE(brcmf_fweh_if_del_armed_race_and_null_cfg_test),
	KUNIT_CASE(brcmf_fweh_ifname_nul_terminated_test),
	KUNIT_CASE(brcmf_fweh_if_add_net_attach_fail_cleanup_test),
	KUNIT_CASE(brcmf_fweh_if_add_handler_fail_rollback_test),
	KUNIT_CASE(brcmf_fweh_mapped_if_and_tdls_dispatch_test),
	{}
};

static struct kunit_suite brcmf_fweh_test_suite = {
	.name = "brcmfmac-fweh",
	.test_cases = brcmf_fweh_test_cases,
};

kunit_test_suite(brcmf_fweh_test_suite);
#endif
