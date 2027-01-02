/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/* Copyright 2021 Alyssa Rosenzweig */

#ifndef __APPLE_DCP_FABRIC_INTERNAL_H__
#define __APPLE_DCP_FABRIC_INTERNAL_H__

#include <linux/build_bug.h>
#include <linux/mutex.h>
#include <linux/stddef.h>
#include <linux/workqueue.h>

#include "dcp-fabric.h"

/* How long HPD of a powered-off Type-C DP display may stay low before unplugging. */
#define DCP_TYPEC_OFF_UNPLUG_MS	3000
/*
 * How long a powered-off Thunderbolt DP display's tunnel may stay down across
 * a standby HPD bounce before reporting the unplug to DRM.
 */
#define DCP_TB_OFF_UNPLUG_MS	5000

struct dcp_display_mode;
struct typec_altmode;
struct typec_mux_state;

struct dcp_tb_off_unplug {
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;
	struct apple_connector *connector;
	struct dcp_display_mode *modes;
	unsigned int nr_modes;
	unsigned long deadline;
	struct delayed_work wq;
};

struct apple_dcp_typec_port {
	struct dcp_fabric_port core;
	struct dcp_fabric_plan plan;
	struct list_head link;
	struct list_head routes;
	struct device_node *connector_np;
	/* The owner slots, as core.owner[] (see dcp_fabric_tunnel_owner()). */
	union {
		struct {
			struct apple_dcp_typec_route *owner;
			struct apple_dcp_typec_route *secondary_owner;
			/*
			 * T6050 (fixed CRTCs): each pipeline drives one DP IN,
			 * so DP IN 2 and 3 get slots of their own instead of
			 * sharing DP IN 0/1's (see dcp_tb_slot()). Always NULL
			 * elsewhere.
			 */
			struct apple_dcp_typec_route *dpin_owner[2];
		};
		struct apple_dcp_typec_route *slots[DCP_FABRIC_DPIN_MAX];
	};
	/* Keep a port on its last DCP while that pipeline remains free. */
	struct apple_dcp_typec_route *preferred_route;
	/* DRM connector for this physical port, driven by whichever DCP owns it */
	struct apple_connector *connector;
	/* A second logical stream through this port's USB4 dock. */
	struct apple_connector *secondary_connector;
	/* tiled_split: the pipeline whose DPTX port 1 carries dpin1 */
	struct apple_dcp *split_dcp;
	/* how long dpin1 waits for dpin0's tile hint before routing normally */
	unsigned long tile_hint_deadline;
	/* last mux state acted on, to collapse the per-candidate notifications */
	struct typec_altmode *applied_alt;
	unsigned long applied_mode;
	u32 applied_status;
	u32 applied_conf;
	bool applied_valid;
	/* SAFE preparation retains this owner until the set phase completes. */
	bool safe_pending;
	bool safe_finish_ready;
	bool hpd;
	/* Direct DP-alt: the port is in DP mode, routed or not, and its HPD. */
	bool dp_wanted;
	bool dp_hpd;
	/*
	 * A direct DP-alt sink dropped HPD while its CRTC was powered off
	 * (DPMS standby): hold off unplug and route teardown for
	 * DCP_TYPEC_OFF_UNPLUG_MS so a standby HPD bounce does not disconnect
	 * and reconnect the DPTX link while the CRTC stays off.
	 */
	bool dpms_off_unplug_held;
	bool dpms_off_unplug_paused;
	unsigned long dpms_off_unplug_deadline;
	unsigned long dpms_off_unplug_rem;
	struct delayed_work dpms_off_unplug_wq;
	/* the wait for a pipeline was logged since the port entered DP mode */
	bool busy_noted;
	/* the wait for the DRM device's registration was logged */
	bool drm_wait_noted;
	/* dcp_typec_rebalance_locked()'s plan for the port's two streams */
	struct apple_dcp_typec_route *target;
	struct apple_dcp_typec_route *secondary_target;
	/* left out of the plan: its planned pipeline is held by a tunnel */
	bool plan_dark;
	/*
	 * HDMI display first (typec_hybrid_first): the display on this port
	 * has given both pipes to an HDMI display wider than one pipe and
	 * waits, routed nowhere, until that one fits one pipe or leaves.
	 */
	bool typec_yielded;
	/*
	 * Its display was released for a firmware sleep (dcp_fabric_sleep_release()): no
	 * port state is applied until the wake, and the first one after it routes anew.
	 */
	bool sleep_held;
	/*
	 * Held because the display did not return after a wake (dcp_fabric_sleep_withdraw()):
	 * the next wake, or the cable leaving the port, ends the hold.
	 */
	bool sleep_withdrawn;
	/*
	 * J714s: each DP IN stream's last pipeline, while its tunnel came down (a router's sleep,
	 * an unplug): its tunnel goes back there for a while, so that the display keeps its
	 * connector (connectors are port/pipeline pairs here).
	 */
	struct apple_dcp_typec_route *tb_last[2];
	unsigned long tb_last_until[2];
	/*
	 * A Thunderbolt DP sink's tunnel tore down while its CRTC was powered
	 * off (DPMS standby): hold off the DRM unplug notification for
	 * DCP_TB_OFF_UNPLUG_MS so a standby HPD bounce does not remove and
	 * re-add the output (which makes compositors light it again).
	 */
	struct dcp_tb_off_unplug tb_off[DCP_FABRIC_DPIN_MAX];
};

static_assert(offsetof(struct apple_dcp_typec_port, dpin_owner[1]) ==
	      offsetof(struct apple_dcp_typec_port, slots[DCP_FABRIC_DPIN_MAX - 1]));

/* Catalog snapshots are allocated before either route is disturbed. */
struct dcp_typec_follow_slot {
	struct apple_dcp_typec_route *from;
	struct apple_dcp_typec_route *to;
	struct apple_dcp_typec_port *port;
	struct apple_connector *connector;
	struct dcp_display_mode *modes;
	unsigned int nr_modes;
	u64 generation;
	u64 attachment_generation;
	bool was_active;
	bool restored;
	/* a tunnel's DP IN and Thunderbolt binding, carried along */
	bool tunnel;
	unsigned int dpin;
	u64 tunnel_generation;
	int (*set_active)(void *binding, bool active);
	void *binding;
	/* tiled_split: the second tile, on DPTX port 1 of the same pipeline */
	bool split;
	u64 split_generation;
	int (*split_set_active)(void *binding, bool active);
	void *split_binding;
};

/* Shared fabric state (dcp-fabric.c) */
extern struct mutex dcp_typec_fabric_lock;
extern struct list_head dcp_typec_ports;
bool dcp_typec_awaits_drm(struct apple_dcp_typec_port *port);
void dcp_typec_note_awaited(void);

/* Shared PM / hybrid state (dcp-fabric-pm.c, dcp-fabric-hdmi.c) */
extern bool dcp_fabric_sleeping;
extern unsigned int dcp_hybrid_fails;

/* dcp-fabric.c */
bool dcp_typec_route_no_dp_alt(const struct apple_dcp_typec_route *route);
bool dcp_fabric_t6030_xbar(void);
bool dcp_fabric_t6050_xbar(void);
u8 dcp_route_tunnel_clock_blocked(const struct apple_dcp_typec_route *route);
bool dcp_typec_route_fixed_output_busy(struct apple_dcp_typec_route *route);
bool dcp_typec_safe_held(struct apple_dcp *dcp);
bool dcp_typec_route_busy(struct apple_dcp_typec_route *route);
bool dcp_typec_route_available(struct apple_dcp_typec_route *route);
bool dcp_typec_port_follows(struct apple_dcp_typec_port *port);
u32 dcp_typec_owner_mask(struct apple_dcp_typec_route *route,
			 struct apple_connector *connector, bool tunnel);
struct apple_dcp_typec_route **dcp_tb_slot(struct apple_dcp_typec_port *port,
					   unsigned int dpin);
bool dcp_typec_port_owned(const struct apple_dcp_typec_port *port);
bool dcp_typec_port_tunneled(const struct apple_dcp_typec_port *port);
void dcp_bind_connector(struct apple_dcp *dcp, struct apple_connector *connector);
bool dcp_t6041_ext_v27(const struct apple_dcp *dcp);
int dcp_typec_route_activate(struct apple_dcp_typec_route *route,
			     struct mux_control *xbar);
int dcp_typec_route_deactivate(struct apple_dcp_typec_route *route);
struct apple_dcp_typec_route *dcp_typec_port_route(struct apple_dcp_typec_port *port,
						   struct apple_dcp *dcp);

/* dcp-fabric-route.c */
bool dcp_typec_keep_order(void);
void dcp_peer_recall_work(struct work_struct *work);
void dcp_typec_off_unplug_work(struct work_struct *work);
void dcp_typec_off_unplug_pause_locked(struct apple_dcp *dcp);
void dcp_typec_off_unplug_resume_locked(struct apple_dcp *dcp);
struct apple_dcp_typec_route *dcp_fabric_real_route(struct dcp_fabric_route *route);
void dcp_fabric_snapshot_port(struct apple_dcp_typec_port *port, bool tunnel);
void dcp_typec_port_attach(struct apple_dcp_typec_port *port);
void dcp_typec_route_waiting(void);
struct apple_dcp_typec_route *dcp_typec_rebalance_locked(struct apple_dcp_typec_port *arriving,
							 unsigned int dpin);
void dcp_typec_pipeline_freed(void);
bool dcp_t8142_ext(struct apple_dcp *dcp);
int dcp_typec_route_prepare(struct typec_mux_dev *mux,
			    struct typec_mux_state *state);
int dcp_typec_route_finish(struct typec_mux_dev *mux,
			   struct typec_mux_state *state);
void dcp_typec_route_commit(struct typec_mux_dev *mux,
			    struct typec_mux_state *state);
int dcp_typec_route_set(struct typec_mux_dev *mux,
			struct typec_mux_state *state);
void dcp_follow_save_split(struct apple_dcp_typec_route *route,
			   struct dcp_typec_follow_slot *slot);
bool dcp_follow_split_fits(struct apple_dcp_typec_route *route);
int dcp_follow_release(struct apple_dcp_typec_route *route);
bool dcp_follow_owned(struct apple_dcp_typec_route *route);
int dcp_follow_activate(struct apple_dcp_typec_route *route,
			struct dcp_typec_follow_slot *slot);

/* dcp-fabric-tunnel.c */
int dcp_route_clock_rate(struct apple_dcp_typec_route *route,
			 struct phy *phy, unsigned int dpin, u8 rate);
void dcp_tb_events_retire(struct apple_dcp *dcp);
int dcp_dpxbar_tunnel_select_source(struct mux_control *mux, int state);
int dcp_dpxbar_preselect(struct mux_control *mux, int state);
bool dcp_dpxbar_idle_unselected(struct mux_control *mux);
int dcp_tunnel_prepare(struct apple_dcp_typec_route *route,
		       struct mux_control *xbar);
bool dcp_tb_services_ready(struct apple_dcp *dcp);
struct mux_control *dcp_typec_tunnel_ctl(struct apple_dcp_typec_route *route,
					 unsigned int dpin);
void dcp_tb_binding_retire(struct apple_dcp *dcp,
			   struct apple_dcp_typec_route *route);
int dcp_tb_split_teardown_locked(struct apple_dcp_typec_port *port, bool force);
int dcp_tb_split_join_locked(struct apple_dcp_typec_port *port,
			     struct apple_dcp_typec_route *route,
			     struct mux_control *xbar, u64 generation,
			     int (*set_active)(void *binding, bool active),
			     void *binding);
bool dcp_typec_port_untileable(struct apple_dcp_typec_port *port);
void dcp_tb_clear_owner_locked(struct apple_dcp_typec_port *port,
			       struct apple_dcp_typec_route **slot);
void dcp_tb_off_unplug_work(struct work_struct *work);
void dcp_tb_off_unplug_evict_locked(struct apple_dcp *dcp,
				    struct apple_dcp_typec_route *incoming_tunnel,
				    struct apple_connector *incoming_connector);
void dcp_tb_off_unplug_drop_route_locked(struct apple_dcp_typec_port *port,
					 struct apple_dcp_typec_route *route);
void dcp_tb_off_unplug_disable_sync(struct apple_dcp_typec_port *port);

/* dcp-fabric-hdmi.c */
bool dcp_typec_hybrid_first(void);
bool dcp_hdmi_settle_enabled(struct apple_dcp *dcp);
enum dcp_fabric_presence_state dcp_hdmi_presence(struct apple_dcp *dcp);
int dcp_hdmi_hpd_value(struct apple_dcp *dcp);
void dcp_hdmi_settle_work(struct work_struct *work);
void dcp_hdmi_recheck_work(struct work_struct *work);
void dcp_hdmi_converter_off_work(struct work_struct *work);
void dcp_hybrid_work(struct work_struct *work);
void dcp_typec_hdmi_reclaim_work(struct work_struct *work);
bool dcp_hdmi_connect_fixed(void *ctx);
void dcp_hdmi_update_locked(struct apple_dcp *dcp, bool from_irq);

/* dcp-fabric-pm.c */
void dcp_pmp_work(struct work_struct *work);

#endif /* __APPLE_DCP_FABRIC_INTERNAL_H__ */
