// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */

#include <linux/gpio/consumer.h>
#include <linux/jiffies.h>
#include <linux/mux/driver.h>
#include <linux/of_device.h>
#include <linux/phy/phy.h>
#include <linux/suspend.h>
#include <linux/soc/apple/pmp-report.h>
#include <linux/soc/apple/dcp-v27-sleep.h>
#include <linux/soc/apple/dp-tunnel.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>
#include <kunit/visibility.h>

#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-fabric-internal.h"
#include "dcp-internal.h"

/*
 * Set from the PREPARE event of a system sleep to its POST event. A Thunderbolt
 * port that is powered off for the sleep takes its tunnels down at PREPARE,
 * before pm_suspend_target_state is set.
 */
bool dcp_fabric_sleeping;

static int dcp_fabric_pm_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	switch (action) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		WRITE_ONCE(dcp_fabric_sleeping, true);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		WRITE_ONCE(dcp_fabric_sleeping, false);
		break;
	}
	return NOTIFY_DONE;
}

/* Ahead of the port drivers' notifiers; refuses nothing, so each PREPARE gets its POST. */
static struct notifier_block dcp_fabric_pm_nb = {
	.notifier_call = dcp_fabric_pm_notify,
	.priority = INT_MAX,
};

int dcp_fabric_pm_register(void)
{
	return register_pm_notifier(&dcp_fabric_pm_nb);
}

void dcp_fabric_pm_unregister(void)
{
	unregister_pm_notifier(&dcp_fabric_pm_nb);
}

/*
 * Idle PMP power-request withdrawal for display processors whose only
 * power-domains entry is an acknowledged PMP report entry (e.g. T600x/T602x/
 * T8112 dcp and dcpext; M3/M4/M5 manage idle via dcp_ext_idle_* instead).
 *
 * The PMP holds the display processor's power domain active while its report
 * request bit is set. Withdrawing that request when an external pipeline has
 * no attached display — or when an internal panel's hardware pipe has powered
 * off (hard DPMS; soft-DPMS panels keep the pipe active and retain their
 * request) — lets the PMP drop the idle domain without unbinding the driver.
 * System sleep, hibernation freeze, and driver unbind restore the request
 * before handing control back to the platform or firmware.
 */

VISIBLE_IF_KUNIT int dcp_pmp_entry_request(const struct device_node *entry, bool on)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_pmp_entry_request, entry, on);
	return apple_pmp_report_entry_request(entry, on);
}

static bool dcp_pmp_busy_external(struct apple_dcp *dcp)
{
	struct apple_connector *con;

	/*
	 * A retained session whose stop is outstanding or failed stays owned
	 * (dcp_external_stop_locked()); keep the vote as route deactivation
	 * keeps the route (dcp_typec_route_deactivate()).
	 */
	if (dcp_is_retained_external(dcp) &&
	    (READ_ONCE(dcp->external_error) ||
	     (READ_ONCE(dcp->external_power_attempted) &&
	      !READ_ONCE(dcp->external_stopped))))
		return true;
	if (READ_ONCE(dcp->active_typec_route))
		return true;
	if (READ_ONCE(dcp->typec_cable_connected))
		return true;
	if (READ_ONCE(dcp->peer_reserved) || READ_ONCE(dcp->peer_owner))
		return true;
	if (dcp->hdmi_hpd) {
		if (dcp_hdmi_settle_enabled(dcp)) {
			unsigned long flags;
			enum dcp_fabric_presence_state state;

			raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
			state = dcp->hdmi_presence.state;
			raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
			if (state != DCP_FABRIC_ABSENT)
				return true;
		} else if (dcp_hdmi_hpd_value(dcp) != 0) {
			return true;
		}
	}
	con = READ_ONCE(dcp->connector);
	if (con && READ_ONCE(con->connected))
		return true;
	con = READ_ONCE(dcp->fixed_connector);
	if (con && READ_ONCE(con->connected))
		return true;
	return false;
}

static int dcp_pmp_write_locked(struct apple_dcp *dcp, bool on, const char *why)
{
	int ret;

	lockdep_assert_held(&dcp->pmp_req_lock);
	ret = dcp_pmp_entry_request(dcp->pmp_req_entry, on);
	if (!ret) {
		dcp->pmp_req_state = on ? DCP_PMP_ASSERTED : DCP_PMP_WITHDRAWN;
		return 0;
	}
	if (!on && ret == -EBUSY) {
		dev_dbg(dcp->dev, "PMP request withdraw skipped (%s): %d\n",
			why, ret);
		return ret;
	}
	/*
	 * A withdraw timeout means the request bit was cleared but the PMP did
	 * not acknowledge dropping it in time. Re-assert so the hardware state
	 * stays defined rather than leaving a dangling withdrawal.
	 */
	if (!on && ret == -ETIMEDOUT)
		dcp_pmp_entry_request(dcp->pmp_req_entry, true);
	dcp->pmp_req_state = DCP_PMP_UNKNOWN;
	dev_warn(dcp->dev, "PMP request %s failed (%s): %d\n",
		 on ? "assert" : "withdraw", why, ret);
	return ret;
}

void dcp_pmp_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, pmp_req_wq);
	unsigned long until;

	guard(mutex)(&dcp->pmp_req_lock);
	if (!dcp->pmp_req_entry || dcp->pmp_req_state == DCP_PMP_WITHDRAWN)
		return;
	if (dcp->pmp_req_crtc_on)
		return;
	if (!dcp->pmp_req_internal && dcp_pmp_busy_external(dcp))
		return;

	until = dcp->pmp_req_asserted + msecs_to_jiffies(DCP_PMP_IDLE_MS);
	if (time_before(jiffies, until)) {
		mod_delayed_work(system_freezable_wq, &dcp->pmp_req_wq,
				 until - jiffies);
		return;
	}

	if (!dcp_pmp_write_locked(dcp, false,
				  dcp->pmp_req_internal ? "display pipe off" :
							  "no display"))
		dev_dbg(dcp->dev, "PMP request withdrawn: %s\n",
			dcp->pmp_req_internal ? "display pipe off" :
						"no display");
}

static void dcp_pmp_release(void *data)
{
	struct apple_dcp *dcp = data;
	struct device_node *entry;

	disable_delayed_work_sync(&dcp->pmp_req_wq);
	scoped_guard(mutex, &dcp->pmp_req_lock) {
		entry = dcp->pmp_req_entry;
		if (entry && dcp->pmp_req_state != DCP_PMP_ASSERTED)
			dcp_pmp_write_locked(dcp, true, "driver remove");
		WRITE_ONCE(dcp->pmp_req_entry, NULL);
	}
	of_node_put(entry);
}

int dcp_fabric_pmp_probe(struct apple_dcp *dcp)
{
	bool internal = dcp->panel_identity && !dcp->dcpext;
	struct device_node *entry;
	int count, ret;

	/*
	 * Restrict to display processors whose sole power-domains entry is an
	 * acknowledged PMP report entry. Internal panels that also carry PMGR
	 * or multi-domain entries stay untouched.
	 */
	count = of_count_phandle_with_args(dcp->dev->of_node, "power-domains",
					   "#power-domain-cells");
	if (count != 1)
		return 0;

	entry = of_parse_phandle(dcp->dev->of_node, "power-domains", 0);
	if (!entry)
		return 0;
	if (!of_device_is_compatible(entry, "apple,t6000-pmp-v2-report-entry") ||
	    of_property_read_bool(entry, "apple,no-ack")) {
		of_node_put(entry);
		return 0;
	}

	scoped_guard(mutex, &dcp->pmp_req_lock) {
		WRITE_ONCE(dcp->pmp_req_entry, entry);
		dcp->pmp_req_state = DCP_PMP_ASSERTED;
		dcp->pmp_req_asserted = jiffies;
		dcp->pmp_req_internal = internal;
		dcp->pmp_req_crtc_on = internal;
	}

	ret = devm_add_action_or_reset(dcp->dev, dcp_pmp_release, dcp);
	if (ret)
		return ret;

	return 0;
}

int dcp_fabric_pmp_assert(struct apple_dcp *dcp, const char *why)
{
	int ret = 0;

	if (!READ_ONCE(dcp->pmp_req_entry))
		return 0;

	scoped_guard(mutex, &dcp->pmp_req_lock) {
		dcp->pmp_req_asserted = jiffies;
		if (dcp->pmp_req_state != DCP_PMP_ASSERTED)
			ret = dcp_pmp_write_locked(dcp, true, why);
	}
	cancel_delayed_work(&dcp->pmp_req_wq);
	return ret;
}

int dcp_fabric_pmp_withdraw(struct apple_dcp *dcp, const char *why)
{
	int ret = 0;

	if (!READ_ONCE(dcp->pmp_req_entry))
		return 0;

	cancel_delayed_work_sync(&dcp->pmp_req_wq);
	scoped_guard(mutex, &dcp->pmp_req_lock) {
		if (dcp->pmp_req_state != DCP_PMP_WITHDRAWN)
			ret = dcp_pmp_write_locked(dcp, false, why);
	}
	return ret;
}

int dcp_fabric_pmp_crtc_on(struct apple_dcp *dcp)
{
	int ret = 0;

	if (!READ_ONCE(dcp->pmp_req_entry))
		return 0;

	scoped_guard(mutex, &dcp->pmp_req_lock) {
		dcp->pmp_req_asserted = jiffies;
		if (dcp->pmp_req_state != DCP_PMP_ASSERTED)
			ret = dcp_pmp_write_locked(dcp, true, "CRTC enable");
		if (!ret)
			dcp->pmp_req_crtc_on = true;
	}
	cancel_delayed_work(&dcp->pmp_req_wq);
	return ret;
}

void dcp_fabric_pmp_crtc_off(struct apple_dcp *dcp, bool stop_confirmed)
{
	if (!READ_ONCE(dcp->pmp_req_entry))
		return;

	scoped_guard(mutex, &dcp->pmp_req_lock) {
		if (dcp->pmp_req_internal && !stop_confirmed)
			return;
		dcp->pmp_req_crtc_on = false;
	}
	dcp_fabric_pmp_idle(dcp);
}

void dcp_fabric_pmp_idle(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->pmp_req_entry))
		return;

	mod_delayed_work(system_freezable_wq, &dcp->pmp_req_wq,
			 msecs_to_jiffies(DCP_PMP_IDLE_MS));
}

void dcp_fabric_pmp_stop(struct apple_dcp *dcp, const char *why)
{
	if (!READ_ONCE(dcp->pmp_req_entry))
		return;

	disable_delayed_work_sync(&dcp->pmp_req_wq);
	guard(mutex)(&dcp->pmp_req_lock);
	dcp->pmp_req_asserted = jiffies;
	if (dcp->pmp_req_state != DCP_PMP_ASSERTED)
		dcp_pmp_write_locked(dcp, true, why);
}

void dcp_fabric_pmp_resume(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->pmp_req_entry))
		return;

	scoped_guard(mutex, &dcp->pmp_req_lock) {
		dcp->pmp_req_state = DCP_PMP_UNKNOWN;
		dcp->pmp_req_asserted = jiffies;
	}
	dcp_fabric_pmp_idle(dcp);
}

void dcp_fabric_pmp_start(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->pmp_req_entry))
		return;

	enable_delayed_work(&dcp->pmp_req_wq);
	dcp_fabric_pmp_idle(dcp);
}

/*
 * A DCP whose firmware runs through a sleep keeps driving the DP PHY of its
 * output, so the PHY's power domain has to stay up with the DCP's own: cut at
 * noirq under the running firmware, it resets the SoC (J473, firmware 27.2).
 * Put the PHY devices in use on the wakeup path, as the DCP itself is.
 */
static void dcp_phy_set_wakeup_path(struct phy *phy)
{
	if (!IS_ERR_OR_NULL(phy) && phy->dev.parent)
		device_set_wakeup_path(phy->dev.parent);
}

void dcp_sleep_hold_phys(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;

	guard(mutex)(&dcp_typec_fabric_lock);
	route = dcp->active_typec_route;
	dcp_phy_set_wakeup_path(dcp->phy);
	if (route)
		dcp_phy_set_wakeup_path(route->phy);
}

/*
 * A sleep that reaches its commit powers the crossbar off. Take the output of a direct
 * route down while it still has power, as a released display's is, and select it again
 * after the wake. The route stays, and with it the display on the port.
 */
void dcp_typec_route_park(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;
	int ret;

	guard(mutex)(&dcp_typec_fabric_lock);
	route = dcp->active_typec_route;
	if (!route || route->tunnel || !route->selected)
		return;
	guard(mutex)(&dcp->tb_lock);
	if (route->deactivate_xbar_done || route->sleep_parked)
		return;
	/* Deselect always unlocks. */
	ret = mux_control_deselect(route->active_xbar ?: route->xbar);
	route->sleep_parked = true;
	dev_dbg(dcp->dev, "display route parked for the sleep: crossbar output down: %d\n", ret);
}

void dcp_typec_route_unpark(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *route;
	int ret;

	guard(mutex)(&dcp_typec_fabric_lock);
	route = dcp->active_typec_route;
	if (!route)
		return;
	guard(mutex)(&dcp->tb_lock);
	if (!route->sleep_parked)
		return;
	route->sleep_parked = false;
	ret = mux_control_try_select(route->active_xbar ?: route->xbar, route->mux_index);
	if (ret) {
		/* Nothing is held, so the route's release has nothing to give back. */
		route->deactivate_xbar_done = true;
		dev_err(dcp->dev, "display route not back after the sleep: crossbar output: %d\n",
			ret);
		return;
	}
	dev_dbg(dcp->dev, "display route back after the sleep: crossbar output up\n");
}

/*
 * @route's display has been released for a sleep. If an HDMI display is plugged in, it was
 * waiting for the pipeline, which drove @route: it was never driven and has nothing to
 * release. Remember whose the pipeline was, so that the wake can tell which of the two
 * displays gets it.
 */
static void dcp_sleep_hdmi_note(struct apple_dcp_typec_route *route)
{
	struct apple_dcp *dcp = route->dcp;
	bool waits;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	waits = dcp->fixed_phy && dcp->hdmi_hpd && dcp_hdmi_hpd_value(dcp) > 0;
	WRITE_ONCE(dcp->sleep_hdmi_route, waits ? route : NULL);
}

/*
 * A firmware sleep that takes a pipeline's power: its directly attached display is released
 * as an unplugged one is (the display and its link, HPD toward the firmware, the DP PHY and
 * the crossbar output) and the port is held unrouted. The port controller applies the port's
 * state again after the wake, and the display comes back as a newly plugged one, on the
 * pipeline it had if that is free. A tunnelled display is not released here.
 *
 * Returns 1 if a display was released, 0 if the pipeline drove none, or an error with the
 * port not held. @ms: how long the display's release and the port's took.
 */
int dcp_fabric_sleep_release(struct apple_dcp *dcp, s64 ms[2])
{
	struct apple_dcp_typec_route *route;
	struct apple_dcp_typec_port *port;
	ktime_t start;
	int ret;

	ms[0] = ms[1] = 0;
	guard(mutex)(&dcp_typec_fabric_lock);
	route = dcp->active_typec_route;
	if (!route)
		return 0;
	port = route->port;
	/*
	 * A USB4 router that sleeps in place has its DP IN's display torn down
	 * at its entry (the DPTX port disconnected, the tunnel clock stopped),
	 * but the tunnel route stays owned. Release it as a DP IN detach does;
	 * the router hands the display back once the sleep is over.
	 */
	if (route->tunnel) {
		unsigned int dpin = route->tunnel_dpin;
		struct apple_dcp_typec_route **slot;

		if (READ_ONCE(dcp->dptxport[0].connected) || port->split_dcp ||
		    dpin >= DCP_FABRIC_DPIN_MAX)
			return -EBUSY;
		slot = dcp_tb_slot(port, dpin);
		if (*slot != route)
			return -EBUSY;
		if (apple_sleep_v27_managed(dcp->dev)) {
			/* Like set_active, this callback is valid under tb_lock
			 * until the router drains the binding on detach.
			 */
			struct apple_dp_tunnel_binding *binding;

			guard(mutex)(&dcp->tb_lock);
			binding = dcp->tb_dpin_ctx;

			if (!binding || !binding->sleep_release)
				return -ENODEV;
			ret = binding->sleep_release(binding);
			if (ret)
				return ret;
		}
		/*
		 * The suspend's CRTC power-off releases the link but keeps the
		 * display attached (dcp_poweroff()): the cable stays connected
		 * and would refuse the sleep. Drop the attachment as a DP IN
		 * detach does during a system sleep (dcp_tb_release_locked()),
		 * while the route still makes this a Type-C output.
		 */
		if (READ_ONCE(dcp->typec_cable_connected)) {
			start = ktime_get();
			ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
			ms[0] = ktime_ms_delta(ktime_get(), start);
			if (ret)
				return ret;
		}
		dcp_tb_binding_retire(dcp, route);
		start = ktime_get();
		ret = dcp_typec_route_deactivate(route);
		ms[1] = ktime_ms_delta(ktime_get(), start);
		if (!ret) {
			dcp_tb_clear_owner_locked(port, slot);
			dcp_sleep_hdmi_note(route);
		}
		return ret ?: 1;
	}
	if (port->owner != route || port->secondary_owner || port->split_dcp)
		return -EBUSY;
	if (port->safe_pending)
		return -EAGAIN;
	/* From here no port state routes it again before the wake. */
	port->sleep_held = true;
	start = ktime_get();
	if (port->hpd || READ_ONCE(dcp->typec_cable_connected) ||
	    (dcp->typec_connector && READ_ONCE(dcp->typec_connector->connected))) {
		ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
		ms[0] = ktime_ms_delta(ktime_get(), start);
		if (ret)
			goto unhold;
	}
	start = ktime_get();
	ret = dcp_typec_route_deactivate(route);
	ms[1] = ktime_ms_delta(ktime_get(), start);
	if (ret)
		goto unhold;
	port->preferred_route = route;
	port->owner = NULL;
	port->hpd = false;
	port->dp_wanted = false;
	port->dp_hpd = false;
	port->busy_noted = false;
	port->applied_valid = false;
	dcp_sleep_hdmi_note(route);
	return 1;
unhold:
	port->sleep_held = false;
	port->applied_valid = false;
	return ret;
}

/*
 * A firmware sleep that takes the pipeline's power, with a display on the fixed HDMI output:
 * released as a USB-C port's display is (the display and its audio, the link, HPD toward the
 * firmware); the output's PHY and crossbar go down in their own suspend. The HDMI HPD stays
 * high while the display is attached, so no edge connects it again: the sleep's end does
 * (dcp_v27_hdmi_replug()).
 *
 * Returns 1 if a display was released, 0 if the output drove none, or an error (the
 * firmware refused the HPD low; the port is released and marked all the same).
 */
int dcp_fabric_hdmi_sleep_release(struct apple_dcp *dcp, s64 ms[2])
{
	ktime_t start;
	int ret;

	ms[0] = 0;
	ms[1] = 0;
	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp->fixed_phy || !dcp->hdmi_hpd || dcp->active_typec_route ||
	    !READ_ONCE(dcp->dptxport[0].connected))
		return 0;
	start = ktime_get();
	ret = dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0);
	/*
	 * The desktop was told of the unplug before the firmware's HPD low, which
	 * it can refuse, leaving the port connected. Its connect, which alone
	 * announces the display again, skips a connected port: the port is
	 * released all the same, as after a HPD low, and the output marked, so
	 * that the sleep's refusal connects the still attached display again
	 * from the HPD level.
	 */
	if (ret && READ_ONCE(dcp->dptxport[0].connected)) {
		int err = dcp_dptx_disconnect(dcp, 0);

		if (err)
			dev_warn(dcp->dev, "HDMI port not released after a refused HPD low: %d\n",
				 err);
	}
	ms[0] = ktime_ms_delta(ktime_get(), start);
	WRITE_ONCE(dcp->sleep_v27_hdmi, true);
	return ret ?: 1;
}

/*
 * A display released for a sleep did not return after the wake although its port was routed
 * again: the route is given up as at the sleep, so that the pipeline is an idle one at the
 * next sleep, and the port is held. The next wake applies the port's state anew, as does a
 * cable plugged in after this one has left.
 *
 * Returns 1 if a route was given up, 0 if there was none, or an error.
 */
int dcp_fabric_sleep_withdraw(struct apple_dcp *dcp, s64 ms[2])
{
	unsigned int i;
	int ret;

	ret = dcp_fabric_sleep_release(dcp, ms);
	if (ret <= 0)
		return ret;
	guard(mutex)(&dcp_typec_fabric_lock);
	for (i = 0; i < dcp->nr_typec_routes; i++) {
		struct apple_dcp_typec_port *port = dcp->typec_routes[i].port;

		if (port && port->sleep_held && port->preferred_route &&
		    port->preferred_route->dcp == dcp)
			port->sleep_withdrawn = true;
	}
	return ret;
}

/* The wake, or a refused sleep: the ports @dcp can drive take their state again. */
void dcp_fabric_sleep_done(struct apple_dcp *dcp)
{
	unsigned int i;

	guard(mutex)(&dcp_typec_fabric_lock);
	for (i = 0; i < dcp->nr_typec_routes; i++) {
		struct apple_dcp_typec_port *port = dcp->typec_routes[i].port;

		if (!port || !port->sleep_held)
			continue;
		/* Another pipeline of the port may still be on its way down or up. */
		if (port->preferred_route && port->preferred_route->dcp != dcp)
			continue;
		port->sleep_held = false;
		port->sleep_withdrawn = false;
		port->applied_valid = false;
	}
	/* Only a state applied from here on tells whether the USB-C display is still there. */
	if (dcp->sleep_hdmi_route)
		dcp->sleep_hdmi_route->port->applied_valid = false;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST)
#include "dcp-fabric-pmp-test.c"
#endif
