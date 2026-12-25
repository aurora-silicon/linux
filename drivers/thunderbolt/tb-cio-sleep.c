// SPDX-License-Identifier: GPL-2.0-only
/* Native CIO PM keeps tunnel allocations and host ownership. */
#include <linux/delay.h>
#include <linux/export.h>
#include <linux/ktime.h>
#include <linux/workqueue.h>

#include "nhi.h"
#include "tb.h"
#include "tb-cm.h"
#include "tunnel.h"

static int tb_cio_check_topology(struct tb_switch *sw, bool wake)
{
	struct tb_port *port;
	int ret;

	if (sw->is_unplugged || !sw->uid)
		return -ENODEV;
	tb_switch_for_each_port(sw, port) {
		/* Released for the sleep, see tb_cio_release_xdomains(). */
		if (port->xdomain)
			continue;
		if (!tb_port_has_remote(port))
			continue;
		/* After a wake, a router lost in the sleep is retired at complete. */
		if (wake && port->remote->sw->is_unplugged)
			continue;
		ret = tb_cio_check_topology(port->remote->sw, wake);
		if (ret)
			return ret;
	}
	return 0;
}

/*
 * The adapter that holds the peer at @route, found below @sw as tb_xdomain_find_by_route()
 * finds the peer: through the adapters' pointers, which hold no reference.
 */
static struct tb_port *tb_cio_xdomain_port(struct tb_switch *sw, u64 route)
{
	struct tb_port *port, *holder;

	tb_switch_for_each_port(sw, port) {
		if (port->xdomain) {
			if (port->xdomain->route == route)
				return port;
		} else if (tb_port_has_remote(port)) {
			holder = tb_cio_xdomain_port(port->remote->sw, route);
			if (holder)
				return holder;
		}
	}
	return NULL;
}

/*
 * A host at the other end of a link (an XDomain, such as a host-to-host cable to another
 * Mac) owns its half of it, which the router's power cycle cannot keep: release it as an
 * unplug does, its service drivers and paths with it. Nothing finds it again after the
 * wake: the link does not train back without a plug event (both routers stay in lane
 * init), so the peer returns only with a replug or a reboot.
 */
static void tb_cio_release_xdomains(struct tb *tb, struct tb_switch *sw)
{
	struct tb_port *port;

	tb_switch_for_each_port(sw, port) {
		struct tb_port *holder;
		struct tb_xdomain *xd;

		if (!tb_port_is_null(port) || tb_is_upstream_port(port))
			continue;
		if (tb_port_has_remote(port)) {
			tb_cio_release_xdomains(tb, port->remote->sw);
			continue;
		}
		/*
		 * By its route, through the router tree: on the J713 the adapter iterated here
		 * did not hold the peer itself when the release first ran (0:1's xdomain was
		 * unset), while the route lookup finds it. The peer is taken off the adapter
		 * that does hold it, before its last reference can go.
		 */
		holder = tb_cio_xdomain_port(tb->root_switch, tb_downstream_route(port));
		if (!holder)
			continue;
		if (holder != port)
			tb_port_dbg(port, "sleep: xdomain held by %llx:%u\n",
				    tb_route(holder->sw), holder->port);
		xd = tb_xdomain_get(holder->xdomain);
		tb_port_info(holder, "xdomain released for the sleep\n");
		xd->is_unplugged = true;
		tb_xdomain_remove(xd);
		holder->xdomain = NULL;
		__tb_disconnect_xdomain_paths(tb, xd, -1, -1, -1, -1);
		tb_xdomain_put(xd);
		tb_port_unconfigure_xdomain(holder);
	}
}

int tb_cio_sleep_prepare(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	struct tb_port *port;
	int ret;

	if (tb->cm_ops != &tb_cm_ops || !tb->nhi->ops->router_sleep ||
	    !tb_switch_is_usb4(tb->root_switch))
		return -EOPNOTSUPP;
	mutex_lock(&tb->lock);
	if (tcm->cio_prepared || tcm->stopping || !tcm->hotplug_active) {
		ret = -EBUSY;
		goto out;
	}
	ret = tb_cio_check_topology(tb->root_switch, false);
	if (ret)
		goto out;
	/*
	 * TEST (J714s): macOS's sleep entry starts with its links' PM roles and its CL states'
	 * disable, before it tears the displays down (see tb_switch_cio_pm_roles()). A link
	 * that does not take them, or fails its CL-state cycle, refuses the sleep here, before
	 * anything is released.
	 */
	tb_switch_for_each_port(tb->root_switch, port) {
		if (!tb_port_has_remote(port))
			continue;
		ret = tb_switch_cio_pm_roles(port->remote->sw);
		if (ret)
			goto out;
	}
	/*
	 * Past the last refusal here. A tunnel's prepare can still fail below: the peers stay
	 * released then too, as after an unplug.
	 */
	tb_cio_release_xdomains(tb, tb->root_switch);
	tcm->hotplug_active = false;
	tcm->cio_prepared = true;
	WRITE_ONCE(tcm->cio_wake_aborted, false);
	/*
	 * Displays do not survive the host router's power cycle: release them
	 * now, while their owners still run, and pair them again afterwards as
	 * after a plug. Only the PCIe and USB tunnels are kept and replayed.
	 */
	tb_disconnect_and_release_dp(tb);
	tcm->cio_dp_released = true;
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		ret = tb_tunnel_sleep_prepare(tunnel);
		if (ret)
			break;
	}
	mutex_unlock(&tb->lock);
	/* A DPRX callback already outside the lock must finish before device PM. */
	flush_workqueue(tb->wq);
	/*
	 * Outside the lock, as after an unplug: the released peers' services unbind now and
	 * give back their rings, which the host must not hold across its power cycle.
	 */
	tb_domain_unregister_unplugged_xdomains(tb);
	/* Bandwidth release runs on a system queue, outside the CM workqueue. */
	for (unsigned int i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
		if (cancel_delayed_work_sync(&tcm->groups[i].release_work)) {
			guard(mutex)(&tb->lock);
			tcm->cio_bw_pending |= BIT(i);
		}
	}
	if (ret)
		tb_cio_sleep_complete(tb);
	return ret;
out:
	mutex_unlock(&tb->lock);
	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_sleep_prepare, "thunderbolt_apple");

/*
 * The restarted host router trains its links again once it has the cable word.
 * Return -ENOTCONN if a peer did not come back: it left or lost power.
 */
static int tb_cio_wait_links(struct tb *tb)
{
	/*
	 * This runs inside the system's resume. Two rounds, a little over 2 s, outlast a cold
	 * start's training: it takes 0.45 s from the cable word, and a router woken from its
	 * own sleep has its retimer's answer 23 ms after it (macOS). A host that asks for it
	 * waits no longer than that for any peer. On the others a peer whose link still trains
	 * has 30 rounds, and only an adapter that no peer is seen on is given up after two.
	 */
	const unsigned int cold = 2;
	unsigned int max = tb->nhi->quirks & QUIRK_CIO_WAKE_GIVES_UP ? cold : 30;
	struct tb_port *port;
	int ret, lost = 0;

	tb_switch_for_each_port(tb->root_switch, port) {
		unsigned int tries, unplugged = 0;
		ktime_t start = ktime_get();

		if (!tb_port_has_remote(port))
			continue;
		for (tries = 0; tries < max; tries++) {
			ret = tb_wait_for_port(port, true);
			if (ret)
				break;
			if (tb_port_state(port) != TB_PORT_UNPLUGGED)
				unplugged = 0;
			else if (++unplugged == cold)
				break;
			if (tries + 1 < max)
				msleep(100);
		}
		tb_info(tb, "CIO port %u link after wake: %d (%u retries of %u at most, %lld ms)\n",
			port->port, ret, tries, max, ktime_ms_delta(ktime_get(), start));
		if (ret < 0)
			return ret;
		if (!ret)
			lost = -ENOTCONN;
	}
	return lost;
}

/*
 * Like tb_sw_set_unplugged(), but skip routers already marked unplugged earlier
 * during the same wake (including nested routers) so tb_sw_WARN() does not
 * fire.
 */
static void tb_cio_mark_unplugged(struct tb_switch *sw)
{
	struct tb_port *port;

	if (sw->is_unplugged)
		return;
	sw->is_unplugged = true;
	tb_switch_for_each_port(sw, port) {
		if (tb_port_has_remote(port))
			tb_cio_mark_unplugged(port->remote->sw);
		else if (port->xdomain)
			port->xdomain->is_unplugged = true;
	}
}

/*
 * Return the number of routers lost during replay, or a negative error if
 * we could not check the topology. A failed local request says nothing
 * about whether a peer is still connected.
 */
static int tb_cio_retire_gone(struct tb_switch *sw)
{
	struct tb_port *port;
	int gone = 0;
	u32 id;

	tb_switch_for_each_port(sw, port) {
		struct tb_switch *peer;
		int ret;

		if (!tb_port_has_remote(port))
			continue;
		peer = port->remote->sw;
		if (peer->is_unplugged)
			continue;

		ret = tb_sw_read(peer, &id, TB_CFG_SWITCH, 0, 1);
		if (ret == -ENOTCONN || ret == -ETIMEDOUT) {
			tb_port_warn(port, "lost during the CIO wake, disconnecting\n");
			tb_cio_mark_unplugged(peer);
			gone++;
			continue;
		}
		if (ret)
			return ret;

		ret = tb_cio_retire_gone(peer);
		if (ret < 0)
			return ret;
		gone += ret;
	}
	return gone;
}

/*
 * Only the host side has to come back. Routers that left or lost power during
 * the sleep are marked unplugged by the router resume, and their tunnels are
 * skipped here and retired at complete, as after a hot unplug. One that leaves
 * between that resume and the end of the replay is no different.
 */

static int tb_cio_wake_locked(struct tb *tb, bool *host_pci_lost)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	const char *step;
	bool restarted;
	u64 uid = 0;
	u32 id;
	int ret;

	lockdep_assert_held(&tb->lock);
	if (!tcm->cio_changed)
		return 0;
	if (tcm->cio_ctl_stopped) {
		tb_ctl_start(tb->ctl);
		tcm->cio_ctl_stopped = false;
	}
	/* After the vendor sleep, the controller has been restarted by its NHI. */
	restarted = tcm->cio_host_slept;
	if (restarted) {
		/* A restarted router answers for its adapters only once enumerated. */
		step = "router enumerate";
		ret = tb_switch_configure(tb->root_switch);
		if (ret)
			goto fail;
	}
	if (tcm->cio_router_saved) {
		step = "router restore";
		ret = tb->nhi->ops->router_sleep_restore ?
		      tb->nhi->ops->router_sleep_restore(tb->nhi) : -EOPNOTSUPP;
		if (ret && !(tb->nhi->quirks & QUIRK_CIO_WAKE_GIVES_UP))
			goto fail;
		if (ret) {
			/* The wake goes on: the router then starts its link as from cold. */
			tb_warn(tb, "CIO router state not taken back after the sleep (%d): the router starts as from cold\n",
				ret);
			if (tb->nhi->ops->router_sleep_discard)
				tb->nhi->ops->router_sleep_discard(tb->nhi);
			tcm->cio_router_saved = false;
		} else {
			tcm->cio_router_saved = false;
			tb_info(tb, "CIO router state given back after the sleep\n");
		}
	} else if (restarted && !(tb->nhi->quirks & QUIRK_CIO_NO_ROUTER_STATE) &&
		   tb->nhi->ops->router_sleep_save) {
		tb_warn(tb, "CIO router restarted with no saved state to give back: it starts as from cold\n");
	}
	step = "host router UID";
	ret = usb4_switch_read_uid(tb->root_switch, &uid);
	if (ret || uid != tcm->cio_host_uid) {
		ret = ret ?: -ENODEV;
		goto fail;
	}
	if (restarted && tb->nhi->ops->router_wake) {
		step = "router wake";
		ret = tb->nhi->ops->router_wake(tb->nhi);
		if (ret)
			goto fail;
		step = "link";
		ret = tb_cio_wait_links(tb);
		if (ret && ret != -ENOTCONN)
			goto fail;
	}
	step = "router resume";
	ret = tb_switch_resume(tb->root_switch, false);
	if (ret)
		goto fail;
	step = "topology";
	ret = tb_cio_check_topology(tb->root_switch, true);
	if (ret)
		goto fail;
	tb_restore_children(tb->root_switch);
	step = "tunnel replay";
replay:
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		if (tb_tunnel_is_invalid(tunnel)) {
			tb_tunnel_info(tunnel, "lost during CIO sleep\n");
			if (host_pci_lost && tb_tunnel_is_pci(tunnel) &&
			    !tb_route(tunnel->src_port->sw))
				*host_pci_lost = true;
			continue;
		}
		/* After a refused sleep the hops left enabled are found, not written. */
		tunnel->sleep_lost = restarted;
		ret = tb_tunnel_wake(tunnel);
		if (ret) {
			/* Only a wake can lose a router, and only behind a host that answers. */
			if (!host_pci_lost ||
			    tb_sw_read(tb->root_switch, &id, TB_CFG_SWITCH, 0, 1) ||
			    tb_cio_retire_gone(tb->root_switch) <= 0)
				goto fail;
			tb_warn(tb, "CIO wake: a router left during the tunnel replay (%d)\n", ret);
			goto replay;
		}
	}
	tb_switch_enter_redrive(tb->root_switch);
	tcm->cio_host_slept = false;
	tcm->cio_changed = false;
	/* Do not run DP callbacks or reopen hotplug until all drivers resume. */
	return 0;
fail:
	tb_err(tb, "CIO wake failed at %s: %d (UID %#llx)\n", step, ret, uid);
	return ret;
}

int tb_cio_sleep(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;
	int ret, recover;

	guard(mutex)(&tb->lock);
	if (!tcm->cio_prepared || tcm->cio_changed)
		return -EINVAL;
	/* A host router without a UID of its own reads zero here; wake compares like with like. */
	ret = usb4_switch_read_uid(tb->root_switch, &tcm->cio_host_uid);
	if (ret)
		return ret;
	tcm->cio_changed = true;
	list_for_each_entry(tunnel, &tcm->tunnel_list, list) {
		ret = tb_tunnel_sleep(tunnel);
		if (ret)
			goto unwind;
	}
	tb_switch_exit_redrive(tb->root_switch);
	ret = tb_switch_suspend_cio(tb->root_switch);
	if (!ret)
		ret = tb->nhi->ops->router_sleep(tb->nhi);
	if (ret)
		goto unwind;
	/*
	 * The controller took the vendor sleep: from here on only the NHI's
	 * restart wakes it. Without a saved state it comes back as after a
	 * cold start, and the wake enumerates and replays it the same way.
	 */
	tcm->cio_host_slept = true;
	if (!(tb->nhi->quirks & QUIRK_CIO_NO_ROUTER_STATE) &&
	    tb->nhi->ops->router_sleep_save) {
		ret = tb->nhi->ops->router_sleep_save(tb->nhi);
		if (ret) {
			tb_warn(tb, "CIO router state not saved: %d\n", ret);
		} else {
			tcm->cio_router_saved = true;
			tb_info(tb, "CIO router state saved for the sleep\n");
		}
	}
	tb_ctl_stop(tb->ctl);
	tcm->cio_ctl_stopped = true;
	return 0;
unwind:
	recover = tb_cio_wake_locked(tb, NULL);
	if (recover)
		panic("Apple CIO: router suspend %d, recovery %d", ret, recover);
	return ret;
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_sleep, "thunderbolt_apple");

/* Sets @host_pci_lost if the host's PCIe tunnel went with a lost router. */
int tb_cio_wake(struct tb *tb, bool *host_pci_lost)
{
	struct tb_cm *tcm = tb_priv(tb);

	guard(mutex)(&tb->lock);
	if (!tcm->cio_prepared)
		return -EINVAL;
	return tb_cio_wake_locked(tb, host_pci_lost);
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_wake, "thunderbolt_apple");

/*
 * Retire downstream routers and close the CIO sleep transaction after a failed
 * tb_cio_wake() or controller restart so system resume can finish without
 * panicking and the lost-link path can restart the port. When the NHI is
 * already marked going_away (the controller did not come back), leave the
 * control channel stopped so later teardown touches no NHI rings.
 */
void tb_cio_wake_abort_to_lost(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_port *port;

	guard(mutex)(&tb->lock);
	if (!tcm->cio_prepared)
		return;
	if (tcm->cio_ctl_stopped) {
		if (!tb->nhi->going_away)
			tb_ctl_start(tb->ctl);
		tcm->cio_ctl_stopped = false;
	}
	tb_switch_for_each_port(tb->root_switch, port) {
		if (tb_port_is_null(port) && tb_port_has_remote(port))
			tb_cio_mark_unplugged(port->remote->sw);
	}
	if (tcm->cio_router_saved && tb->nhi->ops->router_sleep_discard)
		tb->nhi->ops->router_sleep_discard(tb->nhi);
	tcm->cio_router_saved = false;
	tcm->cio_host_slept = false;
	tcm->cio_changed = false;
	WRITE_ONCE(tcm->cio_wake_aborted, true);
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_wake_abort_to_lost, "thunderbolt_apple");

bool tb_cio_wake_aborted(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);

	return tb->cm_ops == &tb_cm_ops && READ_ONCE(tcm->cio_wake_aborted);
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_wake_aborted, "thunderbolt_apple");

void tb_cio_sleep_complete(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);
	struct tb_tunnel *tunnel;

	guard(mutex)(&tb->lock);
	if (!tcm->cio_prepared)
		return;
	if (tcm->cio_changed || tcm->cio_ctl_stopped || tcm->cio_router_saved ||
	    tcm->cio_host_slept)
		panic("Apple CIO: completing an unrestored router transaction");
	list_for_each_entry(tunnel, &tcm->tunnel_list, list)
		tb_tunnel_sleep_complete(tunnel);
	tcm->cio_prepared = false;
	if (tcm->cio_wake_aborted) {
		tcm->cio_dp_released = false;
		tcm->cio_bw_pending = 0;
		tcm->resume_cleanup_pending = true;
		return;
	}
	tcm->hotplug_active = true;
	if (tcm->cio_dp_released) {
		tcm->cio_dp_released = false;
		tb_restore_dp_resources(tb->root_switch);
		/*
		 * Let tb_complete() or tb_cio_sleep_refused() queue DP pairing on
		 * tb->wq after tb_resume_cleanup() and tb_scan_switch() instead of
		 * stalling dpm_complete() on DP/USB3 bandwidth negotiation.
		 */
		tcm->dp_tunnel_pending = true;
	}
	for (unsigned int i = 0; i < ARRAY_SIZE(tcm->groups); i++) {
		if (tcm->cio_bw_pending & BIT(i))
			mod_delayed_work(system_percpu_wq, &tcm->groups[i].release_work, 0);
	}
	tcm->cio_bw_pending = 0;
	/* The ordinary complete hook rescans events suppressed during sleep. */
	tcm->resume_cleanup_pending = true;
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_sleep_complete, "thunderbolt_apple");

/*
 * A prepare refused at or after tb_cio_sleep_prepare(): nothing slept, but the PM core
 * calls no complete for the refusing device, so do here what tb_complete() would. Peers
 * released for the sleep still have their links up: unregister them and rescan, which
 * finds them again. Without a transaction open it is an ordinary rescan.
 */
void tb_cio_sleep_refused(struct tb *tb)
{
	struct tb_cm *tcm = tb_priv(tb);

	tb_cio_sleep_complete(tb);
	scoped_guard(mutex, &tb->lock) {
		if (tcm->resume_cleanup_pending) {
			tb_resume_cleanup(tb);
			tcm->resume_cleanup_pending = false;
		}
	}
	tb_domain_unregister_unplugged_xdomains(tb);
	guard(mutex)(&tb->lock);
	/* Not while the connection manager stops, or before it scans at all. */
	if (tcm->hotplug_active && !tcm->stopping) {
		tb_scan_switch(tb->root_switch);
		if (tcm->dp_tunnel_pending)
			tb_queue_dp_tunnels(tb);
	}
}
EXPORT_SYMBOL_FOR_MODULES(tb_cio_sleep_refused, "thunderbolt_apple");
