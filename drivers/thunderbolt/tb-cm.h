/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Thunderbolt connection manager internal state shared with CIO sleep
 */

#ifndef _TB_CM_H
#define _TB_CM_H

#include "tb.h"

#define MAX_GROUPS		7	/* max Group_ID is 7 */

/**
 * struct tb_cm - Simple Thunderbolt connection manager
 * @tunnel_list: List of active tunnels
 * @dp_resources: List of available DP resources for DP tunneling
 * @hotplug_active: tb_handle_hotplug will stop progressing plug
 *		    events and exit if this is not set (it needs to
 *		    acquire the lock one more time). Used to drain wq
 *		    after cfg has been paused.
 * @stopping: Domain teardown is in progress
 * @resume_cleanup_pending: Retire routes a native CIO wake found unplugged at complete
 * @cio_prepared: Native CIO sleep transaction is open
 * @cio_ctl_stopped: Control channel was stopped for native CIO sleep
 * @cio_changed: Tunnels or routers were transitioned for native CIO sleep
 * @cio_host_slept: Host router entered vendor sleep and requires restart/enumeration
 * @cio_router_saved: Host-router opaque sleep state was saved by the NHI
 * @cio_wake_aborted: Native CIO wake aborted to lost-link teardown
 * @cio_bw_pending: Bandwidth group release works deferred across native CIO sleep
 * @cio_host_uid: Host router UID snapshotted before native CIO sleep
 * @cio_dp_released: Display tunnels were released during native CIO sleep prepare
 * @remove_work: Work used to remove any unplugged routers after
 *		 runtime resume
 * @dp_tunnel_work: Re-pair DP resources after retired DPRX work releases its paths
 * @dp_tunnel_pending: A pairing request not yet serviced, retained across sleep
 * @dp_relink_work: Waits on the freezable queue until no system sleep
 *		    transition is in progress, then queues @dp_relink_run
 * @dp_relink_run: The host DP tunnel re-link work proper, on the domain
 *		   queue: after any DPRX or teardown work queued before it
 * @dp_relink_deferred: The pairing that needs a host DP tunnel's re-link
 *			waits for system sleep to end (@dp_tunnel_pending is
 *			set with it, for the resume and thaw replays)
 * @dp_relink_tries: Runtime resume failures of @dp_relink_run in a row
 * @dp_relink_due: When the host DP tunnel left alone may be re-linked at a
 *		   higher rate
 * @dp_relink_delay: The debounce before that (ms), longer while it flaps
 * @dp_relinked_at: When the last such re-link was made
 * @dp_host_hold_shared: The next host DP tunnels are set up at HBR2 at
 *			 most: one re-linked at a higher rate did not come up.
 *			 Kept until a pairing pass may set them up
 * @dp_relink_held: Pairing that needs a host DP tunnel's re-link waits for the
 *		    display of that tunnel to read its DPRX (TB_DP_RELINK_HOLD);
 *		    woken by tb_dp_relink_unhold(). Whether the re-link is
 *		    still wanted is decided from the tunnels and adapters
 *		    (tb_dp_relink_wanted()), not from this.
 * @dp_relink_up_held: As @dp_relink_held, for the re-link of the one left
 *		       alone at a higher rate
 * @dp_relink_pairing: Pairing sets up what a re-link made room for, or
 *		       what it tore down and did not set up again: it is
 *		       part of that re-link and runs admitted
 *		       (tb_dp_relink_enter())
 * @dp_relink_admitted: Nesting of tb_dp_relink_enter() holding the system
 *			sleep admission for a re-link (domain lock held)
 * @groups: Bandwidth groups used in this domain.
 */
struct tb_cm {
	struct list_head tunnel_list;
	struct list_head dp_resources;
	bool hotplug_active;
	bool stopping;
	bool resume_cleanup_pending;
	bool cio_prepared, cio_ctl_stopped, cio_changed, cio_host_slept,
	     cio_router_saved, cio_wake_aborted;
	unsigned long cio_bw_pending;
	u64 cio_host_uid;
	bool cio_dp_released;
	struct delayed_work remove_work;
	struct work_struct dp_tunnel_work;
	bool dp_tunnel_pending;
	struct delayed_work dp_relink_work;
	struct work_struct dp_relink_run;
	bool dp_relink_deferred;
	unsigned int dp_relink_tries;
	unsigned long dp_relink_due;
	unsigned int dp_relink_delay;
	unsigned long dp_relinked_at;
	bool dp_host_hold_shared;
	bool dp_relink_held;
	bool dp_relink_up_held;
	bool dp_relink_pairing;
	unsigned int dp_relink_admitted;
	struct tb_bandwidth_group groups[MAX_GROUPS];
};

extern const struct tb_cm_ops tb_cm_ops;

void tb_port_unconfigure_xdomain(struct tb_port *port);
void tb_scan_switch(struct tb_switch *sw);
void tb_switch_enter_redrive(struct tb_switch *sw);
void tb_switch_exit_redrive(struct tb_switch *sw);
void tb_queue_dp_tunnels(struct tb *tb);
void tb_disconnect_and_release_dp(struct tb *tb);
void __tb_disconnect_xdomain_paths(struct tb *tb, struct tb_xdomain *xd,
				   int transmit_path, int transmit_ring,
				   int receive_path, int receive_ring);
void tb_restore_children(struct tb_switch *sw);
void tb_resume_cleanup(struct tb *tb);
void tb_restore_dp_resources(struct tb_switch *sw);

#endif
