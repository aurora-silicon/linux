// SPDX-License-Identifier: GPL-2.0-only OR MIT
/* Copyright 2021 Alyssa Rosenzweig */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mux/driver.h>
#include <linux/usb/typec_altmode.h>
#include <linux/usb/typec_dp.h>
#include <linux/workqueue.h>

#include <kunit/static_stub.h>

#include "dcp.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-fabric-internal.h"
#include "dcp-hdmi.h"
#include "dcp-internal.h"
#include "dptx-service.h"

static void dcp_fabric_hybrid_policy_changed(void);
static int dcp_fixed_output_select(struct apple_dcp *dcp);
static int dcp_hdmi_read_hpd(void *ctx);
static bool dcp_typec_hdmi_reclaim(struct apple_dcp *dcp);

/*
 * The hybrid pipeline (dcpext0: fixed HDMI PHY + Type-C routes) normally
 * comes last for a Type-C port, kept for an HDMI display.  On the J616s it
 * is also the only pipe that can be the primary of a two-pipe display
 * (firmware endpoint 1; the pipes merge upwards only): with this set a
 * Type-C port takes it first, so a 7680 px sink on USB-C can pair with
 * dcpext1 as its peer.  -1 follows the device tree; a write applies at
 * once, handing the hybrid between an HDMI display and a Type-C display
 * wider than one pipe (one monitor on two inputs: the desktop's choice of
 * input, the monitor cannot tell which one it shows).
 */
static int typec_hybrid_first = -1;


static int dcp_typec_hybrid_first_set(const char *val, const struct kernel_param *kp)
{
	int ret = param_set_int(val, kp);

	if (!ret)
		dcp_fabric_hybrid_policy_changed();
	return ret;
}

static const struct kernel_param_ops dcp_typec_hybrid_first_ops = {
	.set = dcp_typec_hybrid_first_set,
	.get = param_get_int,
};
module_param_cb(typec_hybrid_first, &dcp_typec_hybrid_first_ops, &typec_hybrid_first, 0644);
MODULE_PARM_DESC(typec_hybrid_first,
		 "Hybrid (HDMI) pipeline: -1 from the device tree (default), 0 HDMI display first, 1 Type-C display first (dual-pipe primary)");

/* Set by a pipeline whose device tree asks for it (apple,typec-hybrid-first). */
static bool typec_hybrid_first_dt;

void dcp_typec_hybrid_first_dt(void)
{
	WRITE_ONCE(typec_hybrid_first_dt, true);
}

bool dcp_typec_hybrid_first(void)
{
	int policy = READ_ONCE(typec_hybrid_first);

	return policy < 0 ? READ_ONCE(typec_hybrid_first_dt) : policy > 0;
}

/* hybrid-first hand-over (dcp_hybrid_work()), under dcp_typec_fabric_lock: */
/* when the hybrid last changed hands, 0 if never */
static unsigned long dcp_hybrid_moved;
/* failed takes of the hybrid since the last success or Type-C DP exit */
unsigned int dcp_hybrid_fails;
#define DCP_HYBRID_MAX_FAILS	2

bool dcp_hdmi_port_attached(struct apple_dcp *dcp)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_hdmi_port_attached, dcp);

	return dcp->hdmi_hpd && !READ_ONCE(dcp->active_typec_route) &&
	       gpiod_get_value_cansleep(dcp->hdmi_hpd) > 0;
}

bool dcp_hdmi_settle_enabled(struct apple_dcp *dcp)
{
	return dcp->hdmi_hpd &&
	       dcp_fabric_hdmi_settle_enabled(!!dcp->fixed_phy, dcp->nr_typec_routes,
					      dcp_typec_ordered_dual_stream());
}

enum dcp_fabric_presence_state dcp_hdmi_presence(struct apple_dcp *dcp)
{
	enum dcp_fabric_presence_state state;
	unsigned long flags;

	/* A yielded hybrid is free for Type-C, whatever HDMI shows. */
	if (!dcp_hdmi_settle_enabled(dcp) || READ_ONCE(dcp->hdmi_yielded))
		return DCP_FABRIC_ABSENT;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	state = dcp->hdmi_presence.state;
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	return state;
}

/* The hardirq records an edge before any borrower can observe HPD low. */
static u64 dcp_hdmi_edge(struct apple_dcp *dcp)
{
	unsigned long flags;
	u64 generation;

	if (!dcp_hdmi_settle_enabled(dcp))
		return 0;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	if (dcp->hdmi_presence.state != DCP_FABRIC_SETTLING)
		dcp->hdmi_presence_prev = dcp->hdmi_presence.state;
	generation = dcp_fabric_presence_edge(&dcp->hdmi_presence, jiffies,
					      msecs_to_jiffies(DCP_HDMI_HOLD_MS));
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	return generation;
}

static void dcp_hdmi_schedule(struct apple_dcp *dcp)
{
	unsigned long flags, delay = 0;
	bool settling;

	if (!dcp_hdmi_settle_enabled(dcp))
		return;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	settling = dcp->hdmi_presence.state == DCP_FABRIC_SETTLING;
	if (settling && time_after(dcp->hdmi_presence.deadline, jiffies))
		delay = dcp->hdmi_presence.deadline - jiffies;
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	if (settling)
		mod_delayed_work(system_freezable_wq, &dcp->hdmi_settle_wq, delay);
	else
		cancel_delayed_work(&dcp->hdmi_settle_wq);
}

static bool dcp_hdmi_sample(struct apple_dcp *dcp, u64 generation, int level)
{
	unsigned long flags;
	bool accepted;

	if (!dcp_hdmi_settle_enabled(dcp))
		return false;
	/* A failed GPIO read cannot establish absence. Keep a full guard. */
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	accepted = dcp_fabric_presence_sample(&dcp->hdmi_presence, generation,
					      level > 0, jiffies,
					      msecs_to_jiffies(DCP_HDMI_HOLD_MS));
	/*
	 * The debounce guards against a glitch after an unplug.  A sample that
	 * finds no sink where there was none before (start-up, and the sample
	 * after system sleep) has nothing to debounce: the pipeline is free
	 * now, not ten seconds later, when a Type-C port has already been
	 * planned or moved onto another pipeline.
	 */
	if (accepted && level == 0 && dcp->hdmi_presence_prev == DCP_FABRIC_ABSENT) {
		dcp->hdmi_presence.state = DCP_FABRIC_ABSENT;
		dcp->hdmi_presence.deadline = 0;
	}
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	dcp_hdmi_schedule(dcp);
	if (!level)
		dcp_fabric_pmp_idle(dcp);
	return accepted;
}

/*
 * A Type-C display wider than one pipe sits on a Type-C-only pipeline,
 * which has no peer above it, because the hybrid was taken when it came
 * (by an HDMI display, gone since).  Move it onto the free hybrid, as a
 * replug does, so that it gets both pipes.
 */
static bool dcp_typec_move_starved_locked(void)
{
	struct apple_dcp_typec_port *port;
	bool moved = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	list_for_each_entry(port, &dcp_typec_ports, link) {
		struct apple_dcp_typec_route *owner = port->owner, *to = NULL;
		struct apple_dcp_typec_route *route;
		struct apple_dcp *dcp;

		if (!owner || owner->tunnel || !READ_ONCE(owner->dcp->peer_starved))
			continue;
		list_for_each_entry(route, &port->routes, port_link) {
			if (route != owner && route->dcp->fixed_phy &&
			    !route->core.tunnel_only &&
			    dcp_typec_route_available(route)) {
				to = route;
				break;
			}
		}
		if (!to)
			continue;

		dcp = owner->dcp;
		dev_info(dcp->dev, "display wider than one pipe moves to the free %s\n",
			 dev_name(to->dcp->dev));
		if (dcp_dptx_disconnect_oob(to_platform_device(dcp->dev), 0))
			continue;
		port->preferred_route = to;
		port->hpd = false;
		if (dcp_typec_route_deactivate(owner))
			continue;
		port->owner = NULL;
		if (dcp_typec_route_activate(to, to->xbar)) {
			dev_warn(dcp->dev, "hybrid not taken, the display stays on its pipeline\n");
			if (dcp_typec_route_activate(owner, owner->xbar))
				continue;
			to = owner;
		}
		port->owner = to;
		dcp_typec_port_attach(port);
		moved |= to != owner;
	}
	return moved;
}

/*
 * The Type-C display on the hybrid fits one pipe again and an HDMI display
 * waits: move the Type-C display onto a free Type-C-only pipeline, as a
 * replug does, and connect the HDMI display.  The reclaim of the CRTC
 * following machines does not apply on desktop 26.x.
 */
static bool dcp_typec_move_off_hybrid_locked(struct apple_dcp_typec_port *port,
					     struct apple_dcp *hyb)
{
	struct apple_dcp_typec_route *owner = port->owner, *route, *to = NULL;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!owner || owner->dcp != hyb || owner->tunnel || port->safe_pending)
		return false;
	list_for_each_entry(route, &port->routes, port_link) {
		if (route != owner && !route->dcp->fixed_phy && route->dcp->crtc &&
		    !route->core.tunnel_only &&
		    dcp_typec_route_available(route)) {
			to = route;
			break;
		}
	}
	if (!to)
		return false;

	dev_info(hyb->dev, "Type-C display moves to %s, HDMI display connects\n",
		 dev_name(to->dcp->dev));
	if (dcp_dptx_disconnect_oob(to_platform_device(hyb->dev), 0))
		return false;
	port->preferred_route = to;
	port->hpd = false;
	if (dcp_typec_route_deactivate(owner))
		return false;
	port->owner = NULL;
	if (dcp_typec_route_activate(to, to->xbar)) {
		dev_warn(hyb->dev, "Type-C display not moved, it stays on the hybrid\n");
		if (dcp_typec_route_activate(owner, owner->xbar))
			return false;
		to = owner;
	}
	port->owner = to;
	dcp_typec_port_attach(port);
	if (to != owner && hyb->active && gpiod_get_value_cansleep(hyb->hdmi_hpd) > 0)
		dcp_dptx_connect(hyb, 0);
	return to != owner;
}

static void dcp_hdmi_capacity_available(void *ctx)
{
	dcp_typec_pipeline_freed();
	dcp_typec_move_starved_locked();
	dcp_fabric_hybrid_kick(ctx, 0);
}

/*
 * Desktop 26.x: the HDMI display is gone (its converter's HPD fell and
 * stayed low); its firmware reports no unplug.  Start the presence hold from
 * here, as the edge handler of other machines does, also where presence was
 * never tracked: when the hold expires, the desktop has let the HDMI CRTC go
 * and the hybrid is free for a Type-C display again.
 */
static void dcp_fabric_hdmi_unplugged_locked(struct apple_dcp *dcp)
{
	unsigned long flags;
	u64 generation;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	generation = dcp_hdmi_edge(dcp);
	if (!generation)
		return;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	dcp->hdmi_presence_prev = DCP_FABRIC_PRESENT;
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	dcp_hdmi_sample(dcp, generation, gpiod_get_value_cansleep(dcp->hdmi_hpd));
	/* A Type-C display that gave its pipes to this one takes them back. */
	dcp_fabric_hybrid_kick(dcp, 0);
}

void dcp_fabric_release_fixed_xbar_idle(struct apple_dcp *dcp)
{
	if (!dcp)
		return;
	guard(mutex)(&dcp_typec_fabric_lock);
	guard(mutex)(&dcp->ext_idle_lock);
	if (dcp->ext_idle_state != DCP_EXT_IDLE_OFF ||
	    !dcp->fixed_route_selected || !dcp->fixed_xbar ||
	    dcp->active_typec_route)
		return;
	/* Selecting this same mux again must enable the link clocks anew. */
	scoped_guard(mutex, &dcp->tb_lock)
		dcp->direct_xbar_up = NULL;
	mux_control_deselect(dcp->fixed_xbar);
	dcp->fixed_route_selected = false;
}

void dcp_fabric_hdmi_unplugged(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_fabric_hdmi_unplugged_locked(dcp);
}

static void dcp_hdmi_release_unplugged_locked(struct apple_dcp *dcp,
					      const char *log_msg)
{
	bool connected;

	lockdep_assert_held(&dcp_typec_fabric_lock);

	if (dcp->active_typec_route)
		return;

	connected = dcp->connector && READ_ONCE(dcp->connector->connected);
	if (!connected && !READ_ONCE(dcp->dptxport[0].connected))
		return;

	if (!dcp->hdmi_hpd || gpiod_get_value_cansleep(dcp->hdmi_hpd) != 0)
		return;

	if (!connected) {
		dcp_dptx_disconnect(dcp, 0);
		return;
	}

	if (log_msg)
		dev_info(dcp->dev, "%s\n", log_msg);
	dcp_hdmi_disconnect(dcp);
	dcp_fabric_hdmi_unplugged_locked(dcp);
}

/*
 * Release a fixed HDMI link on system suspend when the display is gone or
 * when a T6030 native output needs the link down for resume-side PHY and
 * crossbar reinit. Hold the fabric lock across the ownership check, port
 * release and presence update so a Type-C route cannot take the same DPTX
 * port during the release.
 */
void dcp_hdmi_suspend(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_typec_fabric_lock);

	if (dcp->active_typec_route)
		return;

	if (dcp->external_native) {
		bool unplugged = dcp->connector &&
				 READ_ONCE(dcp->connector->connected) &&
				 dcp->hdmi_hpd &&
				 gpiod_get_value_cansleep(dcp->hdmi_hpd) == 0;

		dcp_hdmi_disconnect(dcp);
		if (unplugged)
			dcp_fabric_hdmi_unplugged_locked(dcp);
		return;
	}

	dcp_hdmi_release_unplugged_locked(dcp, NULL);
}

/*
 * Release a fixed HDMI link unplugged while its HPD IRQ was masked. Hold
 * the fabric lock from the ownership check through the presence update so
 * a Type-C route cannot take the same DPTX port during the release.
 */
void dcp_hdmi_unplugged_in_sleep(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_typec_fabric_lock);

	dcp_hdmi_release_unplugged_locked(dcp, "HDMI display unplugged during sleep");
}

void dcp_hdmi_settle_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, hdmi_settle_wq);
	unsigned long flags;
	u64 generation;
	bool available;
	int level;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp_hdmi_settle_enabled(dcp))
		return;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	generation = dcp->hdmi_presence.generation;
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	level = gpiod_get_value_cansleep(dcp->hdmi_hpd);
	if (level < 0) {
		dcp_hdmi_sample(dcp, generation, level);
		return;
	}
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	available = dcp_fabric_presence_expire(&dcp->hdmi_presence, generation,
					       level > 0, jiffies);
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	dcp_hdmi_schedule(dcp);
	/* Notify direct ports once when HDMI capacity becomes available. */
	dcp_fabric_run_capacity(available, dcp_hdmi_capacity_available, dcp);
}

void dcp_hdmi_recheck_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work),
					     struct apple_dcp, hdmi_recheck_wq);
	unsigned long flags;
	u64 generation;
	bool changed;
	int level;

	/* Oneshot unmask precedes thread completion. Never wait under fabric. */
	synchronize_irq(dcp->hdmi_hpd_irq);
	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp_hdmi_settle_enabled(dcp))
		return;
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	generation = dcp->hdmi_presence.generation;
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	level = gpiod_get_value_cansleep(dcp->hdmi_hpd);
	if (level < 0) {
		dcp_hdmi_sample(dcp, generation, level);
		return;
	}
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	changed = dcp_fabric_presence_recheck(&dcp->hdmi_presence, generation,
					      level > 0, jiffies,
					      msecs_to_jiffies(DCP_HDMI_HOLD_MS));
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	if (!changed)
		return;
	dcp_hdmi_schedule(dcp);
	dcp_hdmi_update_locked(dcp, false);
	/* Catch a level change during this update's firmware/debounce waits. */
	mod_delayed_work(system_freezable_wq, &dcp->hdmi_recheck_wq, 0);
}

int dcp_hdmi_hpd_value(struct apple_dcp *dcp)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_hdmi_hpd_value, dcp);
	return gpiod_get_value_cansleep(dcp->hdmi_hpd);
}

/*
 * The DP-to-HDMI converter draws about 0.6 W whenever it is powered, with or
 * without a display, so it is powered only while an HDMI display is attached,
 * as macOS does. This relies on the connector's HPD reaching the SoC with the
 * converter off and only the connector's own supply (hdmi-pwren) on, which was
 * measured on the J314s.
 */
#define DCP_HDMI_CONVERTER_OFF_MS	10000

/*
 * A converter whose power this driver holds, on a connector with its own HPD
 * line, and whose connect copes with a converter still booting: the 13.5
 * firmware line (where the converter holds HPD itself and the connect needs no
 * link configuration) and the firmware 27 line (where the converter boots
 * within DPTX_CONNECT_TIMEOUT and a cold connect treats a missing link
 * configuration as non-fatal). T6041 opt-in ext-idle manages the rail itself,
 * and the desktop 26.x output connects through dcp_desktop_dptx_connect(),
 * which does not power it up.
 */
static bool dcp_hdmi_converter_managed(struct apple_dcp *dcp)
{
	if (!dcp->dp2hdmi_pwren || !dcp->hdmi_hpd || !dcp->hdmi_hpd_irq ||
	    dcp->external_native || dcp->t6041_ext_idle ||
	    dcp_is_typec_output(dcp))
		return false;
	if (dcp->fw_compat == DCP_FIRMWARE_V_27_0)
		return true;
	return dcp->fw_compat == DCP_FIRMWARE_V_13_5 &&
	       dcp_dp2hdmi_link_optional(dcp);
}

/*
 * Power the converter. If it had lost its power without this driver (in a sleep
 * or hibernation) it boots from here, and the next connect is a cold one. The
 * GPIO tells: it is read from the SMC. @lost: the caller knows that the power was
 * gone, whatever the GPIO says.
 */
static void dcp_hdmi_converter_power_locked(struct apple_dcp *dcp, bool lost)
{
	lockdep_assert_held(&dcp->hdmi_converter_lock);
	/* Only a 13.5 connect asks when the converter was powered up. */
	if (dcp->fw_compat == DCP_FIRMWARE_V_13_5 &&
	    ((lost && dcp->hdmi_converter_on) ||
	     !gpiod_get_value_cansleep(dcp->dp2hdmi_pwren))) {
		dcp->hdmi_converter_on = false;
		dcp->hdmi_converter_up = ktime_get();
	}
	gpiod_set_value_cansleep(dcp->dp2hdmi_pwren, 1);
}

/*
 * True if the converter's power changed from what this driver last set. The
 * sleep paths switch the GPIO themselves (dcp_s2r_restart_done() for one),
 * so it is written every time rather than only on a change.
 */
static bool dcp_hdmi_converter_set(struct apple_dcp *dcp, bool on)
{
	bool changed;

	guard(mutex)(&dcp->hdmi_converter_lock);
	if (on)
		dcp_hdmi_converter_power_locked(dcp, false);
	else
		gpiod_set_value_cansleep(dcp->dp2hdmi_pwren, 0);
	changed = dcp->hdmi_converter_on != on;
	dcp->hdmi_converter_on = on;
	if (!on)
		dcp->hdmi_converter_up = 0;
	else if (changed && !dcp->hdmi_converter_up)
		dcp->hdmi_converter_up = ktime_get();
	return changed;
}

/*
 * Power the converter on again after a sleep or hibernation, before HPD is
 * sampled. One that did not happen leaves the power on, and the converter as it
 * was.
 */
void dcp_fabric_hdmi_converter_restore(struct apple_dcp *dcp, bool lost)
{
	if (!dcp->dp2hdmi_pwren)
		return;
	guard(mutex)(&dcp->hdmi_converter_lock);
	dcp_hdmi_converter_power_locked(dcp, lost);
}

/* The converter needs some 2.6 s from its power-up until it raises HPD. */
#define DCP_HDMI_CONVERTER_BOOT_MS	3000

/* For how many ms the converter still boots, whichever connect powered it up. */
static unsigned int dcp_hdmi_converter_booting(struct apple_dcp *dcp)
{
	s64 up;

	guard(mutex)(&dcp->hdmi_converter_lock);
	if (!dcp->hdmi_converter_up)
		return 0;
	up = ktime_ms_delta(ktime_get(), dcp->hdmi_converter_up);
	return up < DCP_HDMI_CONVERTER_BOOT_MS ? DCP_HDMI_CONVERTER_BOOT_MS - up : 0;
}

int dcp_hdmi_send_hpd(struct apple_epic_service *service, bool hpd)
{
	KUNIT_STATIC_STUB_REDIRECT(dcp_hdmi_send_hpd, service, hpd);
	return dptxport_set_hpd_nowait(service, hpd);
}

/*
 * The driver lowered the HPD that the firmware sees on port 0, and owes it a high
 * from here on. Noted whatever the call returned, as one that fails may have got
 * through, and after it: a connect that runs meanwhile must not take a high that
 * the firmware sees before the low for the one owed. Only for the outputs whose
 * connect does not raise HPD by itself, the fixed HDMI ones on 13.5: behind a
 * converter this driver powers, or in a running session taken over from a boot
 * stage.
 */
void dcp_fabric_hdmi_note_low_locked(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->hpd_mutex);
	if (dcp_is_dp2hdmi_13_5(dcp) && (dcp->dp2hdmi_pwren || dcp->rtkit_adopted)) {
		dcp->hdmi_fw_hpd_low = true;
		dcp->hdmi_fw_hpd_low_at = ktime_get();
	}
}

/* New firmware, or no converter to hold HPD: nothing is owed any more. */
void dcp_fabric_hdmi_forget_hpd_locked(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->hpd_mutex);
	dcp->hdmi_fw_hpd_low = false;
}

/*
 * Tell the 13.5 firmware that the HDMI display is there, after the driver
 * lowered the HPD it sees. Not while the converter boots: the firmware would
 * train a link that is not there yet and read a display without EDID. The high
 * stays owed until the boot is over, see dcp_hdmi_hpd_high_work(). Nor with the
 * display gone again: the connect for its next HPD does it.
 */
void dcp_fabric_hdmi_raise_hpd_locked(struct apple_dcp *dcp)
{
	unsigned int boot_ms;
	int ret;

	lockdep_assert_held(&dcp->hpd_mutex);
	boot_ms = dcp_hdmi_converter_booting(dcp);
	if (boot_ms) {
		queue_delayed_work(system_freezable_wq, &dcp->hdmi_hpd_high_wq,
				   msecs_to_jiffies(boot_ms));
		return;
	}
	if (dcp_hdmi_hpd_value(dcp) <= 0 ||
	    !dptx_service_available(&dcp->dptxport[0]))
		return;
	ret = dcp_hdmi_send_hpd(dcp->dptxport[0].service, true);
	if (ret)
		dev_warn(dcp->dev, "HDMI: HPD high not passed to the firmware: %d\n", ret);
	else
		dcp_fabric_hdmi_forget_hpd_locked(dcp);
}

/*
 * A connect owes the firmware a high after its link wait. A retry of a failed
 * connect (dcp_hdmi_connect_retry_work()) waits while the converter ends its boot:
 * the converter raised HPD after the low then, and with the link up a high would
 * disturb it. A low from after the boot is still the driver's to raise.
 */
void dcp_fabric_hdmi_waited_locked(struct apple_dcp *dcp)
{
	bool booted;

	lockdep_assert_held(&dcp->hpd_mutex);
	scoped_guard(mutex, &dcp->hdmi_converter_lock)
		booted = dcp->hdmi_converter_up &&
			 ktime_ms_delta(dcp->hdmi_fw_hpd_low_at, dcp->hdmi_converter_up) <
			 DCP_HDMI_CONVERTER_BOOT_MS;
	if (booted && READ_ONCE(dcp->dptxport[0].link_rate))
		dcp_fabric_hdmi_forget_hpd_locked(dcp);
	else
		dcp_fabric_hdmi_raise_hpd_locked(dcp);
}

/*
 * A connect found the converter booting and left the firmware at the driver's HPD
 * low. A converter that did boot has raised HPD by itself since, and the firmware
 * has the link up: nothing is owed then, and a high would disturb that link. With
 * no link the converter may have kept its power over the sleep, which nothing
 * tells for sure. It does not raise HPD again then, and without the high the
 * display would stay dark.
 */
void dcp_hdmi_hpd_high_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     hdmi_hpd_high_wq);

	if (!dcp_fabric_pmp_assert(dcp, "HDMI HPD high")) {
		guard(mutex)(&dcp->hpd_mutex);
		if (dcp_is_dp2hdmi_13_5(dcp) && dcp->hdmi_fw_hpd_low &&
		    dcp->dptxport[0].connected) {
			if (READ_ONCE(dcp->dptxport[0].link_rate))
				dcp_fabric_hdmi_forget_hpd_locked(dcp);
			else
				dcp_fabric_hdmi_raise_hpd_locked(dcp);
		}
	}
	dcp_fabric_pmp_idle(dcp);
}

/*
 * Fixed HDMI outputs behind a converter whose firmware is told when the
 * display drops HPD: those whose connect leaves HPD to the converter, the
 * 13.5 firmware line.
 */
bool dcp_hdmi_hpd_notified(struct apple_dcp *dcp)
{
	return dcp_is_dp2hdmi_13_5(dcp) && dcp->dp2hdmi_pwren &&
	       !dcp->external_native && !READ_ONCE(dcp->active_typec_route);
}

/*
 * The firmware finds out by itself that an HDMI display dropped HPD, but acts
 * on it five seconds later, and for a pulse as for an unplug. A display that
 * pulses HPD when it wakes from standby, a second or two after its first
 * signal, so loses its link just as it shows the first picture, and stays dark
 * for five more seconds. Told at once, the firmware drops the link at the
 * pulse and has a new one up while the display is still waking.
 *
 * The firmware takes the low only once the display's pipe is off, which is up
 * to whoever shows a picture: a compositor does that within some ten
 * milliseconds of the hotplug event. Where none does, the firmware goes on
 * five seconds later, as it does when it is not told at all. So nothing waits
 * for its answer here.
 *
 * If HPD is back by the time this runs there is nothing to tell.
 */
static void dcp_hdmi_lower_hpd_locked(struct apple_dcp *dcp)
{
	int ret;

	lockdep_assert_held(&dcp->hpd_mutex);
	if (!dcp_hdmi_hpd_notified(dcp) || dcp->hdmi_fw_hpd_low ||
	    !dcp->dptxport[0].connected ||
	    !dptx_service_available(&dcp->dptxport[0]) ||
	    dcp_hdmi_converter_booting(dcp) || dcp_hdmi_hpd_value(dcp) != 0)
		return;
	ret = dcp_hdmi_send_hpd(dcp->dptxport[0].service, false);
	dcp_fabric_hdmi_note_low_locked(dcp);
	if (ret)
		dev_warn(dcp->dev, "HDMI: HPD low not passed to the firmware: %d\n", ret);
}

/*
 * Runs right after the HPD interrupt, or after a connect that holds hpd_mutex:
 * a display dropped during its connect is told then. dcp_pmp_work() may have
 * withdrawn the PMP request by that time, and this is a call to the firmware.
 */
void dcp_hdmi_hpd_low_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, hdmi_hpd_low_wq);

	if (!dcp_fabric_pmp_assert(dcp, "HDMI HPD low")) {
		scoped_guard(mutex, &dcp->hpd_mutex)
			dcp_hdmi_lower_hpd_locked(dcp);
	}
	dcp_fabric_pmp_idle(dcp);
}

/*
 * Power the converter down for a firmware-driven sleep and record it as off,
 * so the connect on resume knows the converter is cold-booting. On the 13.5
 * line that connect skips the 2 s wait for link configuration, on firmware 27
 * it keeps the port when the wait ends without one.
 */
void dcp_fabric_hdmi_converter_sleep_off(struct apple_dcp *dcp)
{
	if (!dcp->dp2hdmi_pwren)
		return;
	dcp_hdmi_converter_set(dcp, false);
}

/*
 * An HDMI display is about to be connected: power its converter if it was
 * down, and return true if it was and still boots. It needs a little over two
 * seconds to boot, longer than the connect's wait for the link configuration, so
 * that connect does not wait. On this connector that is not an error: the port
 * stays connected, and the firmware raises HPD once the converter answers.
 */
bool dcp_fabric_hdmi_converter_wake(struct apple_dcp *dcp)
{
	bool cold;

	if (!dcp_hdmi_converter_managed(dcp))
		return false;
	/* A resume may have powered it up long ago, with no display there. */
	cold = dcp_hdmi_converter_set(dcp, true) && dcp_hdmi_converter_booting(dcp);
	if (cold)
		dev_info(dcp->dev, "HDMI: display attached, converter powered up\n");
	/* A connect with no display there does not keep it powered. */
	dcp_fabric_hdmi_converter_idle(dcp);
	return cold;
}

/*
 * HPD was sampled: no display starts the power-down delay, a display ends it.
 * The delay starts even if the converter is down already, as a sleep path may
 * have powered it up behind this driver's back.
 */
void dcp_fabric_hdmi_converter_idle(struct apple_dcp *dcp)
{
	if (!dcp_hdmi_converter_managed(dcp))
		return;
	/* A failed GPIO read cannot establish absence. */
	if (gpiod_get_value_cansleep(dcp->hdmi_hpd) != 0)
		cancel_delayed_work(&dcp->hdmi_converter_off_wq);
	else
		queue_delayed_work(system_freezable_wq, &dcp->hdmi_converter_off_wq,
				   msecs_to_jiffies(DCP_HDMI_CONVERTER_OFF_MS));
}

/*
 * Power the converter down unless a display has come since HPD was last
 * sampled: a connect for one may have powered it up meanwhile, during the
 * release in dcp_hdmi_converter_off_work() (dcp_fabric_hdmi_converter_wake()).
 * The lock orders the two writes: that connect's comes after this one, or
 * its display's HPD is seen here.
 */
static bool dcp_hdmi_converter_down(struct apple_dcp *dcp)
{
	bool changed;

	guard(mutex)(&dcp->hdmi_converter_lock);
	if (gpiod_get_value_cansleep(dcp->hdmi_hpd) != 0)
		return false;
	gpiod_set_value_cansleep(dcp->dp2hdmi_pwren, 0);
	changed = dcp->hdmi_converter_on;
	dcp->hdmi_converter_on = false;
	dcp->hdmi_converter_up = 0;
	return changed;
}

void dcp_hdmi_converter_off_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(to_delayed_work(work), struct apple_dcp,
					     hdmi_converter_off_wq);
	int ret;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp_hdmi_converter_managed(dcp) ||
	    gpiod_get_value_cansleep(dcp->hdmi_hpd) != 0)
		return;
	/*
	 * The display has been gone for a while and the firmware has dropped
	 * its link, which it learns of through the converter. With the CRTC
	 * off nothing released the port then: do it now, and try again later
	 * if the firmware does not let go of it. The release is a call to the
	 * firmware, whose PMP request dcp_pmp_work() may have withdrawn with
	 * the display gone: assert it first. dcp_dptx_disconnect() lets it go.
	 */
	if (!dcp->active_typec_route && READ_ONCE(dcp->dptxport[0].connected)) {
		ret = dcp_fabric_pmp_assert(dcp, "HDMI converter off");
		if (ret)
			dcp_fabric_pmp_idle(dcp);
		else
			ret = dcp_dptx_disconnect(dcp, 0);
		if (ret) {
			queue_delayed_work(system_freezable_wq, &dcp->hdmi_converter_off_wq,
					   msecs_to_jiffies(DCP_HDMI_CONVERTER_OFF_MS));
			return;
		}
	}
	if (dcp_hdmi_converter_down(dcp)) {
		scoped_guard(mutex, &dcp->hpd_mutex)
			dcp_fabric_hdmi_forget_hpd_locked(dcp);
		dev_info(dcp->dev, "HDMI: no display, converter powered down\n");
	}
	dcp_ext_idle_kick(dcp);
}

/*
 * Masking the GPIO during sleep can lose a rising edge. Once the IRQ is
 * enabled again, let its thread recheck the level and take the usual
 * fabric lock before connecting a newly attached sink.
 */
void dcp_hdmi_replay_plug(struct apple_dcp *dcp)
{
	if (!READ_ONCE(dcp->dptxport[0].connected) && dcp_hdmi_port_attached(dcp))
		irq_wake_thread(dcp->hdmi_hpd_irq, dcp);
}

/* Caller enables the HPD IRQ first; a later edge invalidates this sample. */
static u64 dcp_resume_presence_edge(void *ctx)
{
	return dcp_hdmi_edge(ctx);
}

static bool dcp_resume_presence_sample(void *ctx, u64 generation, int level)
{
	return dcp_hdmi_sample(ctx, generation, level);
}

static const struct dcp_fabric_resume_sample_ops dcp_resume_sample_ops = {
	.edge = dcp_resume_presence_edge,
	.read_hpd = dcp_hdmi_read_hpd,
	.sample = dcp_resume_presence_sample,
};

void dcp_fabric_hdmi_resume(struct apple_dcp *dcp)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	if (dcp_hdmi_settle_enabled(dcp))
		dcp_fabric_run_resume_sample(true, &dcp_resume_sample_ops, dcp);
	if (dcp->active_typec_route && dcp_typec_follows_crtc(dcp) &&
	    dcp->hdmi_hpd && gpiod_get_value_cansleep(dcp->hdmi_hpd) > 0)
		queue_work(system_freezable_wq, &dcp->hdmi_reclaim_wq);
}

/*
 * T6030 HDMI output: the ATC PHY that runs it as four-lane DP, and the
 * crossbar it goes through, are in power domains that system sleep may
 * switch off, losing their setup, and the converter is powered through
 * GPIOs. Set them up again as probe did: converter power on, the PHY taken
 * out of DP and back into it, and the crossbar output selected again if the
 * HDMI route holds it. No HDMI link is up when this runs.
 */
static void dcp_fixed_hdmi_reinit_locked(struct apple_dcp *dcp, const char *why)
{
	int ret = 0;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (!dcp->fixed_phy || !dcp->hdmi_hpd)
		return;
	dev_info(dcp->dev, "HDMI: setting up the output again (%s)\n", why);
	if (dcp->hdmi_pwren)
		gpiod_set_value_cansleep(dcp->hdmi_pwren, 1);
	dcp_fabric_hdmi_converter_restore(dcp, false);
	if (dcp->typec_mux && dcp->fixed_phy_managed_by_typec) {
		struct typec_altmode alt = { .svid = USB_TYPEC_DP_SID };
		struct typec_mux_state state = { .mode = TYPEC_STATE_SAFE };

		ret = typec_mux_set(dcp->typec_mux, &state);
		if (!ret) {
			state.alt = &alt;
			state.mode = TYPEC_DP_STATE_C;
			ret = typec_mux_set(dcp->typec_mux, &state);
		}
		if (ret)
			dev_warn(dcp->dev, "HDMI: PHY not set up again: %d\n", ret);
	}
	if (dcp->fixed_xbar && dcp->fixed_route_selected && !dcp->active_typec_route) {
		scoped_guard(mutex, &dcp->tb_lock)
			dcp->direct_xbar_up = NULL;
		ret = mux_control_deselect(dcp->fixed_xbar);
		dcp->fixed_route_selected = false;
		if (!ret)
			ret = dcp_fixed_output_select(dcp);
		if (ret)
			dev_warn(dcp->dev, "HDMI: crossbar output not selected again: %d\n", ret);
	}
}

void dcp_fabric_hdmi_reinit(struct apple_dcp *dcp, const char *why)
{
	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_fixed_hdmi_reinit_locked(dcp, why);
}

/*
 * A display is plugged into the HDMI port while its pipeline, the hybrid,
 * drives a Type-C port.  Without dual-stream docks nothing moves for it: a
 * compositor keeps its connector-to-CRTC pairing and could miss a moved
 * display's brief unplug.  The HDMI display waits and is handed the hybrid
 * when the Type-C display lets it go (see dcp_typec_route_deactivate()),
 * unless the Type-C display can be moved out of its way (see
 * dcp_typec_hdmi_reclaim()).
 */
static void dcp_typec_hdmi_waits(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *owner = READ_ONCE(dcp->active_typec_route);

	lockdep_assert_held(&dcp_typec_fabric_lock);

	if (owner && dcp_typec_hdmi_reclaim(dcp))
		return;
	/* The reclaim lets go of the fabric lock while it waits. */
	owner = READ_ONCE(dcp->active_typec_route);
	if (owner)
		dev_info(dcp->dev, "HDMI display waits: its pipeline drives the %s on %pOF\n",
			 owner->tunnel ? "Thunderbolt display" : "display",
			 owner->port->connector_np);
}

/*
 * A hybrid let go while its HDMI port was empty was parked on a Type-C PHY
 * (see dcp_typec_route_deactivate()).  Point it at the HDMI output again
 * before connecting a display that has arrived there.
 */
static void dcp_fixed_restore_phy(void *ctx)
{
	struct apple_dcp *dcp = ctx;

	dcp->phy = dcp->fixed_phy;
	dcp->dptx_phy = dcp->fixed_dptx_phy;
}

static int dcp_fixed_select_mux(void *ctx)
{
	struct apple_dcp *dcp = ctx;
	int ret = mux_control_select(dcp->fixed_xbar, dcp->fixed_mux_index);

	if (!ret) {
		dcp->fixed_route_selected = true;
		if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
			WRITE_ONCE(dcp->xbar, dcp->fixed_xbar);
	}
	return ret;
}

static const struct dcp_fabric_fixed_ops dcp_fixed_ops = {
	.restore_phy = dcp_fixed_restore_phy,
	.select_mux = dcp_fixed_select_mux,
};

static int dcp_fixed_output_select(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp_typec_fabric_lock);
	return dcp_fabric_run_fixed(!!dcp->fixed_phy, !!dcp->active_typec_route,
				    dcp->fixed_xbar && !dcp->fixed_route_selected,
				    &dcp_fixed_ops, dcp);
}

void dcp_dp2hdmi_record_edge(struct apple_dcp *dcp)
{
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		return;

	WRITE_ONCE(dcp->hdmi_edge_jiffies, jiffies);
	WRITE_ONCE(dcp->hdmi_edge_seen, true);
	dcp_hdmi_edge(dcp);
}

/*
 * Any HDMI HPD edge: a display is there or just was.  Start the hold at the
 * edge itself, before a borrower can take the fabric lock ahead of the
 * thread.  Short IRQ_HPD pulses while the link is up stay in hardirq context
 * so the IRQF_ONESHOT threaded handler does not mask the rising edge.
 */
irqreturn_t dcp_dp2hdmi_hpd_edge(int irq, void *data)
{
	struct apple_dcp *dcp = data;

	if (dcp_hdmi_hpd_edge(dcp))
		return IRQ_HANDLED;

	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		return IRQ_WAKE_THREAD;

	dcp_dp2hdmi_record_edge(dcp);

	return IRQ_WAKE_THREAD;
}

static bool dcp_hdmi_borrowed(void *ctx)
{
	struct apple_dcp *dcp = ctx;

	return !!READ_ONCE(dcp->active_typec_route);
}

static bool dcp_hdmi_keep_order(void *ctx)
{
	return dcp_typec_keep_order();
}

static int dcp_hdmi_read_hpd(void *ctx)
{
	struct apple_dcp *dcp = ctx;

	return dcp_hdmi_hpd_value(dcp);
}

static void dcp_hdmi_wait(void *ctx, unsigned int ms)
{
	msleep(ms);
}

static void dcp_hdmi_rebalance(void *ctx)
{
	dcp_typec_rebalance_locked(NULL, 0);
}

static void dcp_hdmi_waiting(void *ctx)
{
	dcp_typec_hdmi_waits(ctx);
}

static void dcp_hdmi_observed(void *ctx, bool high, bool debounced)
{
	struct apple_dcp *dcp = ctx;

	dcp_hdmi_connect_retry_cancel(dcp);
	/* The converter starts its HDMI link again after HPD comes back. */
	if (!high) {
		WRITE_ONCE(dcp->hdmi_link_settled, false);
		if (READ_ONCE(dcp->dptxport[0].connected))
			WRITE_ONCE(dcp->hdmi_hpd_dropped, true);
		if (dcp_hdmi_hpd_notified(dcp))
			queue_work(system_freezable_wq, &dcp->hdmi_hpd_low_wq);
	}
	if (debounced)
		dev_info(dcp->dev, "DP2HDMI HPD irq, 500ms debounce: connected:%d\n", high);
	else
		dev_info(dcp->dev, "DP2HDMI HPD irq, connected:%d\n", high);
	dcp_hdmi_hpd_observed(dcp, high, debounced);
	if (!high)
		dcp_ext_idle_kick(dcp);
}

/* A failed HDMI connect that a retry may fix; see dcp_fabric_hdmi_retry(). */
static void dcp_hdmi_connect_failed(struct apple_dcp *dcp, int ret)
{
	if (dcp->external_native && ret && ret != -EAGAIN && ret != -ESTALE &&
	    ret != -ESHUTDOWN)
		dcp_external_retry(dcp, "HDMI display link not set up", ret, 1000);
}

bool dcp_hdmi_connect_fixed(void *ctx)
{
	struct apple_dcp *dcp = ctx;
	struct apple_connector *con;
	bool released_low = false;
	bool was_connected, hpd_dropped;
	int ret;

	ret = dcp_fabric_pmp_assert(dcp, "HDMI connect");
	if (ret) {
		dcp_hdmi_connect_failed(dcp, ret);
		return false;
	}
	ret = dcp_ext_idle_wake(dcp);
	if (ret) {
		dcp_fabric_pmp_idle(dcp);
		return false;
	}
	ret = dcp_fixed_output_select(dcp);

	/*
	 * A new HDMI attach gets its own retries. The converter's HPD pulses
	 * also land here: while a display is kept connected through a
	 * withdrawal, keep the retry that bounds that.
	 */
	if (dcp->external_native && !atomic_read(&dcp->external_held)) {
		atomic_set(&dcp->external_retries, 0);
		cancel_delayed_work(&dcp->external_retry_wq);
	}
	was_connected = READ_ONCE(dcp->dptxport[0].connected);
	if (ret) {
		dev_err(dcp->dev, "could not select the HDMI output: %d\n", ret);
		dcp_ext_idle_kick(dcp);
	} else {
		ret = dcp_dptx_connect_report(dcp, 0, &released_low);
	}
	dcp_hdmi_connect_failed(dcp, ret);
	if (!ret) {
		hpd_dropped = xchg(&dcp->hdmi_hpd_dropped, false);
		con = READ_ONCE(dcp->connector);
		if (!READ_ONCE(dcp->crashed) && !dcp->external &&
		    dcp_hdmi_hpd_retrain_needed(was_connected, hpd_dropped,
						READ_ONCE(dcp->mode_state.valid),
						READ_ONCE(dcp->mode_state.changing),
						con && con == dcp->fixed_connector &&
						READ_ONCE(con->connected),
						!!READ_ONCE(dcp->active_typec_route))) {
			dev_info(dcp->dev,
				 "HDMI: HPD returned after drop while link active, retraining\n");
			WRITE_ONCE(dcp->hdmi_hpd_retrain, true);
			dcp_mode_invalidate(&dcp->mode_state);
			dcp_queue_hotplug(con);
		}
	}
	return released_low && dcp->ext272 && !dcp->external;
}

/*
 * An HDMI display has arrived, and stayed, while its hybrid drives a
 * Type-C display that another free pipeline can drive too.  Where routes
 * follow their CRTC, hand the hybrid back: the Type-C display goes, the
 * HDMI display connects, and the Type-C display returns on the other
 * pipeline.  The compositor sees an unplug and a replug, drops the CRTC it
 * gave the Type-C display, and finds the HDMI display there before the
 * Type-C display is back to be paired with the other CRTC.  In the other
 * order it would pair the returning display with the hybrid's CRTC again.
 * Without such a pipeline, or while the pairing pass still keeps order, the
 * HDMI display waits as before.
 */
#define DCP_RECLAIM_HDMI_MS		3000
#define DCP_RECLAIM_HDMI_COLD_MS	6000

struct dcp_hdmi_reclaim_context {
	struct apple_dcp *from;
	struct apple_dcp_typec_route *owner;
	struct apple_dcp_typec_route *target;
	struct dcp_typec_follow_slot slot;
};

static int dcp_reclaim_release(void *data)
{
	struct dcp_hdmi_reclaim_context *ctx = data;

	return dcp_follow_release(ctx->owner);
}

static bool dcp_reclaim_retained(void *data)
{
	struct dcp_hdmi_reclaim_context *ctx = data;

	return dcp_follow_owned(ctx->owner);
}

static void dcp_reclaim_unplug(void *data)
{
	struct dcp_hdmi_reclaim_context *ctx = data;
	struct apple_connector *connector = ctx->slot.connector;

	if (connector) {
		WRITE_ONCE(connector->connected, false);
		apple_connector_set_pipeline(connector, NULL);
		dcp_queue_hotplug(connector);
	}
}

static void dcp_reclaim_connect_hdmi(void *data)
{
	struct dcp_hdmi_reclaim_context *ctx = data;
	struct apple_dcp *dcp = ctx->from;
	struct apple_connector *hdmi = dcp->fixed_connector;
	unsigned int wait_ms = DCP_RECLAIM_HDMI_MS;
	unsigned long timeout;

	if (dcp_hdmi_converter_managed(dcp)) {
		guard(mutex)(&dcp->hdmi_converter_lock);
		if (!dcp->hdmi_converter_on)
			wait_ms = DCP_RECLAIM_HDMI_COLD_MS;
	}
	/* Park revoked the old attachment before this fixed output starts. */
	WRITE_ONCE(dcp->typec_follow_retiring, false);
	dcp_hdmi_connect_fixed(dcp);
	timeout = jiffies + msecs_to_jiffies(wait_ms);
	while (hdmi && !READ_ONCE(hdmi->connected) && time_before(jiffies, timeout))
		msleep(20);
}

static int dcp_reclaim_activate(void *data, bool restore)
{
	struct dcp_hdmi_reclaim_context *ctx = data;
	struct apple_dcp_typec_route *route = restore ? ctx->owner : ctx->target;
	int ret = dcp_follow_activate(route, &ctx->slot);

	if (ret)
		dev_err(route->dcp->dev, "could not %s display route on %pOF: %d\n",
			 restore ? "restore" : "move", ctx->slot.port->connector_np, ret);
	return ret;
}

static void dcp_reclaim_publish(void *data, bool restore)
{
	struct dcp_hdmi_reclaim_context *ctx = data;
	struct apple_dcp *to = (restore ? ctx->owner : ctx->target)->dcp;

	/* Connected on a fresh attachment; no CRTC is on yet. */
	scoped_guard(mutex, &to->hpd_mutex) {
		WRITE_ONCE(to->typec_cable_connected, true);
		to->typec_generation++;
		to->typec_follow_start = false;
		WRITE_ONCE(to->typec_crtc_off, false);
	}
	WRITE_ONCE(ctx->owner->dcp->typec_follow_retiring, false);
	WRITE_ONCE(ctx->target->dcp->typec_follow_retiring, false);
	dcp_dptx_connect_oob(to_platform_device(to->dev), 0);
}

static void dcp_reclaim_lost(void *data)
{
	struct dcp_hdmi_reclaim_context *ctx = data;

	if (ctx->slot.connector)
		dcp_route_failure_notify(ctx->slot.connector);
}

static const struct dcp_fabric_reclaim_ops dcp_reclaim_ops = {
	.release = dcp_reclaim_release,
	.retained = dcp_reclaim_retained,
	.unplug = dcp_reclaim_unplug,
	.connect_hdmi = dcp_reclaim_connect_hdmi,
	.activate = dcp_reclaim_activate,
	.publish = dcp_reclaim_publish,
	.lost = dcp_reclaim_lost,
};

static bool dcp_typec_hdmi_reclaim(struct apple_dcp *dcp)
{
	struct apple_dcp_typec_route *owner;
	struct dcp_typec_follow_slot slot = {};
	struct apple_dcp_typec_route *route, *target;
	struct apple_connector *connector;
	struct apple_dcp_typec_port *port;
	struct apple_dcp *to;
	struct dcp_hdmi_reclaim_context ctx;
	bool debounced = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);
again:
	owner = dcp->active_typec_route;
	target = NULL;
	if (!owner || dcp_typec_keep_order())
		return false;
	port = owner->port;
	/* A port in SAFE keeps its owner until the mux set phase completes. */
	if (port->owner != owner || port->safe_pending ||
	    !dcp_typec_port_follows(port))
		return false;
	list_for_each_entry(route, &port->routes, port_link) {
		if (route == owner || !route->dcp->crtc ||
		    (!owner->tunnel && route->core.tunnel_only) ||
		    !dcp_typec_route_available(route) ||
		    (owner->tunnel && !dcp_typec_tunnel_ctl(route, owner->tunnel_dpin)) ||
		    (port->split_dcp == dcp && !dcp_follow_split_fits(route)))
			continue;
		target = route;
		break;
	}
	if (!target)
		return false;

	/*
	 * Not a blink. Wait without the fabric lock, which Type-C events and
	 * the other pipelines need meanwhile. The callers hold no other lock
	 * and keep nothing they read across this call. Anything above may
	 * have changed by the time the lock is back, so look it up again.
	 */
	if (!debounced) {
		debounced = true;
		mutex_unlock(&dcp_typec_fabric_lock);
		msleep(500);
		mutex_lock(&dcp_typec_fabric_lock);
		goto again;
	}
	if (gpiod_get_value_cansleep(dcp->hdmi_hpd) <= 0)
		return false;

	connector = dcp->typec_connector;
	slot.port = port;
	slot.connector = connector;
	slot.tunnel = owner->tunnel;
	slot.dpin = owner->tunnel_dpin;
	if (slot.tunnel) {
		scoped_guard(mutex, &dcp->tb_lock) {
			slot.tunnel_generation = owner->tunnel_generation;
			slot.set_active = dcp->tb_dpin_set_active;
			slot.binding = dcp->tb_dpin_ctx;
		}
		if (!slot.tunnel_generation || !slot.set_active)
			return false;
	}
	dcp_follow_save_split(owner, &slot);
	to = target->dcp;
	dev_info(dcp->dev, "HDMI display takes its pipeline back, %s on %pOF moves to %s\n",
		 connector ? connector->base.name : "the display",
		 port->connector_np, dev_name(to->dev));
	ctx = (struct dcp_hdmi_reclaim_context) {
		.from = dcp, .owner = owner, .target = target, .slot = slot,
	};
	WRITE_ONCE(dcp->typec_follow_retiring, true);
	WRITE_ONCE(to->typec_follow_retiring, true);
	dcp_fabric_reclaim_execute(&dcp_reclaim_ops, &ctx);
	WRITE_ONCE(dcp->typec_follow_retiring, false);
	WRITE_ONCE(to->typec_follow_retiring, false);
	return true;
}

void dcp_typec_hdmi_reclaim_work(struct work_struct *work)
{
	struct apple_dcp *dcp = container_of(work, struct apple_dcp, hdmi_reclaim_wq);

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp->active_typec_route || !dcp->hdmi_hpd ||
	    gpiod_get_value_cansleep(dcp->hdmi_hpd) <= 0)
		return;
	dcp_typec_hdmi_reclaim(dcp);
}

/*
 * The bounded retry of an HDMI output whose display is attached but whose
 * link did not come up. Set the output up again, in case the PHY or crossbar
 * lost their setup, and connect again.
 */
int dcp_fabric_hdmi_retry(struct apple_dcp *dcp)
{
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(dcp_fabric_hdmi_retry, dcp);

	guard(mutex)(&dcp_typec_fabric_lock);
	if (!dcp->external_native && dcp->hdmi_connect_retry_ready &&
	    atomic_read(&dcp->hdmi_connect_retry_gen) !=
	    READ_ONCE(dcp->hdmi_connect_retry_epoch))
		return -ECANCELED;
	if (dcp->active_typec_route || gpiod_get_value_cansleep(dcp->hdmi_hpd) <= 0) {
		dev_info(dcp->dev, "display retry: the HDMI port has no display any more\n");
		return -ENODEV;
	}
	dev_info(dcp->dev, "display retry: connecting the HDMI display again\n");
	ret = dcp_fabric_pmp_assert(dcp, "HDMI connect");
	if (ret) {
		dcp_hdmi_connect_failed(dcp, ret);
		return ret;
	}
	/* Releases a half-made connection; a no-op otherwise. */
	ret = dcp_dptx_disconnect(dcp, 0);
	if (ret) {
		dcp_hdmi_connect_failed(dcp, ret);
		return ret;
	}
	dcp_fixed_hdmi_reinit_locked(dcp, "its display link did not come up");
	ret = dcp_fixed_output_select(dcp);
	if (!ret)
		ret = dcp_dptx_connect(dcp, 0);
	dcp_hdmi_connect_failed(dcp, ret);
	return ret;
}

static const struct dcp_fabric_hdmi_ops dcp_hdmi_ops = {
	.borrowed = dcp_hdmi_borrowed,
	.keep_order = dcp_hdmi_keep_order,
	.read_hpd = dcp_hdmi_read_hpd,
	.wait = dcp_hdmi_wait,
	.rebalance = dcp_hdmi_rebalance,
	.waiting = dcp_hdmi_waiting,
	.observed = dcp_hdmi_observed,
	.connect_fixed = dcp_hdmi_connect_fixed,
};

#define DCP_HYBRID_SETTLE_MS	3000
#define DCP_HYBRID_COOLDOWN_MS	10000


void dcp_fabric_hybrid_kick(struct apple_dcp *dcp, unsigned int delay_ms)
{
	if (dcp->fw_compat != DCP_FIRMWARE_V_26_6_DESKTOP)
		return;
	mod_delayed_work(system_freezable_wq, &dcp->hybrid_wq, msecs_to_jiffies(delay_ms));
}

/* typec_hybrid_first was written: apply it now, past any cooldown. */
static void dcp_fabric_hybrid_policy_changed(void)
{
	struct apple_dcp_typec_port *port;
	struct apple_dcp_typec_route *route;

	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_hybrid_moved = 0;
	dcp_hybrid_fails = 0;
	list_for_each_entry(port, &dcp_typec_ports, link)
		list_for_each_entry(route, &port->routes, port_link)
			if (route->dcp->fixed_phy && route->dcp->hdmi_hpd)
				dcp_fabric_hybrid_kick(route->dcp, 0);
}

static struct apple_dcp *dcp_typec_port_hybrid(struct apple_dcp_typec_port *port)
{
	struct apple_dcp_typec_route *route;

	list_for_each_entry(route, &port->routes, port_link)
		if (route->dcp->fixed_phy && route->dcp->hdmi_hpd)
			return route->dcp;
	return NULL;
}

/*
 * Who drives the hybrid of a desktop 26.x machine when an HDMI display and
 * a Type-C display wider than one pipe both want it (typically one monitor
 * on two inputs; it cannot tell which input it shows, so typec_hybrid_first
 * says, and the desktop may switch it):
 *  - Type-C first: the Type-C display takes the hybrid and pairs, the HDMI
 *    display waits; it gets the hybrid back while the Type-C display fits
 *    one pipe (picture by picture) or is gone.
 *  - HDMI first: an HDMI display keeps the hybrid; a Type-C display moves
 *    off it, and takes it only while no HDMI display is there.
 * A hand-over is an unplug and replug, so at most one per cooldown.
 */
void dcp_hybrid_work(struct work_struct *work)
{
	struct apple_dcp *self = container_of(to_delayed_work(work), struct apple_dcp,
					      hybrid_wq);
	unsigned long cooldown = msecs_to_jiffies(DCP_HYBRID_COOLDOWN_MS);
	bool typec_first = dcp_typec_hybrid_first();
	struct apple_dcp_typec_port *port;
	bool unyielded = false;

	guard(mutex)(&dcp_typec_fabric_lock);
	if (dcp_hybrid_moved && time_before(jiffies, dcp_hybrid_moved + cooldown)) {
		mod_delayed_work(system_freezable_wq, &self->hybrid_wq,
				 dcp_hybrid_moved + cooldown - jiffies);
		return;
	}

	/* A display that gave its pipes to HDMI takes one again when it may. */
	list_for_each_entry(port, &dcp_typec_ports, link) {
		struct apple_dcp *hyb = dcp_typec_port_hybrid(port);

		if (!port->typec_yielded)
			continue;
		if (!typec_first && hyb && gpiod_get_value_cansleep(hyb->hdmi_hpd) > 0 &&
		    hyb->connector && READ_ONCE(hyb->connector->connected) &&
		    !READ_ONCE(hyb->typec_narrow))
			continue;
		dev_info(self->dev, "the display on %pOF takes a pipe again\n",
			 port->connector_np);
		port->typec_yielded = false;
		unyielded = true;
	}
	if (unyielded) {
		dcp_typec_route_waiting();
		dcp_hybrid_moved = jiffies ?: 1;
		return;
	}

	list_for_each_entry(port, &dcp_typec_ports, link) {
		struct apple_dcp_typec_route *owner = port->owner, *route, *hybrid = NULL;
		struct apple_dcp *hyb;
		bool hdmi;

		if (!owner || owner->tunnel)
			continue;
		list_for_each_entry(route, &port->routes, port_link) {
			if (route->dcp->fixed_phy && route->dcp->hdmi_hpd) {
				hybrid = route;
				break;
			}
		}
		if (!hybrid)
			continue;
		hyb = hybrid->dcp;
		hdmi = gpiod_get_value_cansleep(hyb->hdmi_hpd) > 0;
		if (!typec_first)
			WRITE_ONCE(hyb->hdmi_yielded, false);

		if (owner == hybrid) {
			if (!hdmi || (typec_first && !READ_ONCE(hyb->typec_narrow)))
				continue;
			dev_info(hyb->dev, "%s: the hybrid goes back to the HDMI display\n",
				 typec_first ? "Type-C display fits one pipe" : "HDMI display first");
			WRITE_ONCE(hyb->hdmi_yielded, false);
			if (dcp_typec_move_off_hybrid_locked(port, hyb))
				dcp_hybrid_moved = jiffies ?: 1;
			return;
		}

		/*
		 * HDMI first, and the HDMI display is wider than one pipe: the
		 * Type-C display on the other pipe gives it up and waits, and
		 * the HDMI display asks for both pipes again.
		 */
		if (!typec_first && hdmi && READ_ONCE(hyb->peer_starved) &&
		    hyb->connector && READ_ONCE(hyb->connector->connected)) {
			struct apple_dcp *dcp = owner->dcp;

			dev_info(hyb->dev, "the display on %pOF waits: the HDMI display takes both pipes\n",
				 port->connector_np);
			if (dcp_dptx_unplug_oob(to_platform_device(dcp->dev), 0))
				continue;
			port->hpd = false;
			if (dcp_typec_route_deactivate(owner))
				continue;
			port->owner = NULL;
			port->typec_yielded = true;
			WRITE_ONCE(hyb->peer_starved, false);
			if (!dcp_dptx_disconnect(hyb, 0))
				dcp_dptx_connect(hyb, 0);
			dcp_hybrid_moved = jiffies ?: 1;
			return;
		}

		if (!READ_ONCE(owner->dcp->peer_starved) || hyb->active_typec_route ||
		    dcp_typec_safe_held(hyb) || dcp_hybrid_fails >= DCP_HYBRID_MAX_FAILS ||
		    (!typec_first && hdmi))
			continue;
		if (typec_first && !READ_ONCE(hyb->hdmi_yielded)) {
			WRITE_ONCE(hyb->hdmi_yielded, true);
			dev_info(hyb->dev, "hybrid yielded to the Type-C display on %pOF\n",
				 port->connector_np);
			/* Also a link the firmware keeps without a described display. */
			if ((hyb->connector && READ_ONCE(hyb->connector->connected)) ||
			    hyb->dptxport[0].connected) {
				dev_info(hyb->dev, "HDMI display waits: the hybrid goes to a Type-C display wider than one pipe\n");
				dcp_hdmi_yield_link(hyb);
				/* The desktop turns the HDMI CRTC off first. */
				mod_delayed_work(system_freezable_wq, &self->hybrid_wq,
						 msecs_to_jiffies(DCP_HYBRID_SETTLE_MS));
				return;
			}
		}
		if (dcp_typec_move_starved_locked())
			dcp_hybrid_fails = 0;
		else if (++dcp_hybrid_fails >= DCP_HYBRID_MAX_FAILS)
			dev_warn(hyb->dev, "hybrid not taken %u times, waiting for the next plug\n",
				 dcp_hybrid_fails);
		dcp_hybrid_moved = jiffies ?: 1;
		return;
	}
}

void dcp_hdmi_update_locked(struct apple_dcp *dcp, bool from_irq)
{
	unsigned long flags;
	u64 generation = 0;
	int level = 0, last, ret;
	bool changed, track = false;

	lockdep_assert_held(&dcp_typec_fabric_lock);
	if (dcp_hdmi_settle_enabled(dcp)) {
		raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
		generation = dcp->hdmi_presence.generation;
		raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
		level = dcp_hdmi_hpd_value(dcp);
		track = dcp_hdmi_sample(dcp, generation, level);
		if (level != 0) {
			ret = dcp_fabric_pmp_assert(dcp, "HDMI HPD");
			if (ret) {
				if (level > 0)
					dcp_hdmi_connect_failed(dcp, ret);
				return;
			}
		}
	} else if (dcp->hdmi_hpd) {
		level = dcp_hdmi_hpd_value(dcp);
		if (level == 0) {
			dcp_fabric_pmp_idle(dcp);
		} else {
			ret = dcp_fabric_pmp_assert(dcp, "HDMI HPD");
			if (ret) {
				if (level > 0)
					dcp_hdmi_connect_failed(dcp, ret);
				return;
			}
			if (level < 0)
				return;
		}
	}
	last = dcp_fabric_run_hdmi(&dcp_hdmi_ops, dcp, from_irq);
	dcp_fabric_hdmi_converter_idle(dcp);
	if (!track || last < 0 || (last > 0) == (level > 0))
		return;
	/* A confirmed high already attempted the connect. Do not repeat it. */
	if (last > 0) {
		dcp_hdmi_sample(dcp, generation, last);
		return;
	}
	if (!from_irq)
		return;

	/*
	 * HPD fell after the presence sample. If it rises again while the
	 * oneshot IRQ is masked, the post-unmask recheck must compare it
	 * with the low that stopped this connect. A newer edge wins. Do
	 * this only on the IRQ pass so a bouncing sink cannot feed back
	 * through the recheck itself.
	 */
	raw_spin_lock_irqsave(&dcp->hdmi_presence_lock, flags);
	changed = dcp_fabric_presence_recheck(&dcp->hdmi_presence, generation,
					      false, jiffies,
					      msecs_to_jiffies(DCP_HDMI_HOLD_MS));
	raw_spin_unlock_irqrestore(&dcp->hdmi_presence_lock, flags);
	if (changed)
		dcp_hdmi_schedule(dcp);
}

irqreturn_t dcp_dp2hdmi_hpd(int irq, void *data)
{
	struct apple_dcp *dcp = data;

	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP)
		return dcp_desktop_dp2hdmi_hpd(dcp);

	guard(mutex)(&dcp_typec_fabric_lock);
	dcp_hdmi_update_locked(dcp, true);
	/* The GPIO edge detector is off throughout an oneshot handler. */
	if (dcp_hdmi_settle_enabled(dcp))
		mod_delayed_work(system_freezable_wq, &dcp->hdmi_recheck_wq, 0);
	return IRQ_HANDLED;
}
