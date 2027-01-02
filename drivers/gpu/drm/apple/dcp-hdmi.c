// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Native HDMI ports: an external display coprocessor driving a DisplayPort
 * PHY into an on-board DP-to-HDMI converter, as on the M1 and later Pro/Max
 * MacBook Pros, the Mac minis and the Mac Studios. Power, hotplug and the
 * fixed route use the hdmi-hpd, hdmi-pwren and dp2hdmi-pwren GPIOs (see
 * dcp.c and dcp-fabric.c).
 *
 * Like any DisplayPort sink, the converter asks the source for service by
 * pulsing HPD low for 0.5 to 1 ms (IRQ_HPD). It does that on link status
 * changes, on HDMI-CEC TX completion and RX frame arrival, and while it trains
 * an HDMI FRL link to the display, which the modes beyond HDMI 2.0 rates need.
 * The DPTX firmware services a request only once it is told that the sink
 * raised one. This file tells it:
 *
 *  - for every short low pulse on the HPD GPIO while the HDMI link is up,
 *    handling the falling edge in hard IRQ context with a 2 ms hrtimer so an
 *    IRQF_ONESHOT threaded handler does not mask the rising edge for 500 ms,
 *    and waking the threaded HPD handler via irq_wake_thread() if HPD stays
 *    low past 2 ms;
 *  - every 100 ms for a while after the firmware configured an HBR3 link,
 *    the rate those modes use, because not every request of the converter
 *    shows up as a pulse on the GPIO.
 *
 * It also holds the unplugs the firmware reports for a display that is still
 * attached (see dcp_hdmi_hold_unplug()).
 *
 * Every coprocessor with a fixed HDMI-A connector and an HDMI HPD GPIO in
 * its DT node uses this: IRQ_HPD is DisplayPort protocol, and the converter
 * sits behind the same DPTX port on every such board. A firmware that does
 * not take the request answers it with an error; that stops the polling.
 */

#include <linux/atomic.h>
#include <linux/cleanup.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/lockdep.h>
#include <linux/minmax.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>

#include <drm/drm_mode.h>

#include "afk.h"
#include "av.h"
#include "connector.h"
#include "dcp-fabric.h"
#include "dcp-fabric-effects.h"
#include "dcp-hdmi.h"
#include "dcp-internal.h"
#include "dptxep.h"

/* Requests are polled this long after an HBR3 link configuration ... */
#define DCP_HDMI_SERVICE_WINDOW_MS	10000
/* ... at this period. */
#define DCP_HDMI_SERVICE_PERIOD_MS	100

/* How long HPD of a powered-off HDMI display has to stay low before that is an unplug. */
#define DCP_HDMI_OFF_UNPLUG_MS		3000

/* DPTX remote port call: the sink raised an IRQ_HPD service request. */
#define DPTX_GROUP_HOTPLUG		8
#define DPTX_CMD_SINK_IRQ		9
#define DPTX_SINK_IRQ_PAD		16

/*
 * How long an unplug is held (dcp_hdmi_hold_unplug()) if no plug ends that. The
 * display is gone
 *
 * - with its CRTC off, once HPD stayed low for DCP_HDMI_OFF_UNPLUG_MS. High HPD is a
 *   display in standby, for as long as that lasts;
 * - with its CRTC on, once HPD stayed low for DCP_HDMI_HPD_DEBOUNCE_MS, or if the
 *   plug does not come for DCP_HDMI_HOLD_MS.
 *
 * As the converter gets its power, it blinks HPD and the firmware's plug is to
 * follow. Both have DCP_HDMI_HOLD_MS from then on, and HPD tells nothing before.
 *
 * A look at HPD tells its level at that moment only. It stayed low if every look since
 * found it low and no edge came in between: an edge starts that time again.
 *
 * The caller serializes these with the HDMI port's unplug_lock; times are jiffies.
 */
struct dcp_hdmi_wait {
	bool low;			/* HPD is low, since low_since */
	unsigned long low_since;
	unsigned long hpd_tells;	/* HPD tells nothing before this */
	unsigned long end;		/* with the CRTC on, the plug is overdue */
};

/* dcp_hdmi_wait_left(): only an event changes anything. */
#define DCP_HDMI_WAIT_EVENT	ULONG_MAX

/* An unplug gets held, @now. */
static void dcp_hdmi_wait_begin(struct dcp_hdmi_wait *w, unsigned long now)
{
	w->low = false;
	w->end = now + msecs_to_jiffies(DCP_HDMI_HOLD_MS);
}

/* The converter gets its power, @now. An unplug may be held already, or only later. */
static void dcp_hdmi_wait_powered(struct dcp_hdmi_wait *w, unsigned long now)
{
	dcp_hdmi_wait_begin(w, now);
	w->hpd_tells = w->end;
}

static void dcp_hdmi_wait_edge(struct dcp_hdmi_wait *w)
{
	w->low = false;
}

/*
 * For how long the unplug is still held @now, with HPD just read as @hpd: 0 if the
 * display is gone. A failed read (negative) does not find HPD low, and is repeated soon.
 */
static unsigned long dcp_hdmi_wait_left(struct dcp_hdmi_wait *w, bool crtc_on, int hpd,
					unsigned long now)
{
	unsigned long debounce = msecs_to_jiffies(DCP_HDMI_HPD_DEBOUNCE_MS);
	unsigned long gone = w->end;

	if (!w->low)
		w->low_since = now;
	w->low = !hpd;
	if (w->low) {
		gone = w->low_since + (crtc_on ? debounce :
				       msecs_to_jiffies(DCP_HDMI_OFF_UNPLUG_MS));
		if (time_before(gone, w->hpd_tells))
			gone = w->hpd_tells;
		if (crtc_on && time_after(gone, w->end))
			gone = w->end;
	} else if (!crtc_on) {
		return hpd < 0 ? debounce : DCP_HDMI_WAIT_EVENT;
	}
	if (!time_before(now, gone))
		return 0;
	return hpd < 0 ? min(gone - now, debounce) : gone - now;
}

struct dcp_hdmi {
	struct apple_dcp *dcp;
	struct delayed_work work;
	struct hrtimer pulse_timer;
	/*
	 * Protects falling_ns, late_rising, claimed_ns, thread_woken, enabled
	 * and blink. Raw: the HPD GPIO's primary handler takes it, and
	 * IRQF_ONESHOT keeps that in hard IRQ context on PREEMPT_RT too.
	 */
	raw_spinlock_t lock;
	/* Time of the last falling HPD edge while link is up, or 0. */
	u64 falling_ns;
	/* Time when 2 ms timer counted a high pulse, bounding double-count skip. */
	u64 claimed_ns;
	/* True after 2 ms timer expired low, so the next rising edge wakes HPD. */
	bool late_rising;
	/* True if pulse_timer woke the threaded HPD IRQ handler since enable. */
	bool thread_woken;
	/* True between dcp_hdmi_enable() and dcp_hdmi_disable(). */
	bool enabled;
	/* Set if DPTX firmware refuses DPTX_CMD_SINK_IRQ. */
	bool unsupported;
	/* Short pulses seen and not yet passed on. */
	atomic_t pulses;
	/* Poll requests until this time (jiffies); 0 when not polling. */
	unsigned long poll_until;
	/* The HPD GPIO can be read from hard IRQ context. */
	bool timed_edges;
	/* Work context only. */
	bool announced;
	/* Under lock. */
	struct dcp_hdmi_blink blink;
	/*
	 * Held as an unplug gets held, goes on or ends (struct dcp_mode_state), with
	 * what belongs to it: what the CRTC and the pipeline do as it is taken, and all
	 * of its report before the firmware's next plug. Only a disconnect ends the
	 * hold without it. Taken in the firmware's callback, so nobody may wait for
	 * the firmware with it.
	 */
	struct mutex unplug_lock;
	struct delayed_work unplug_work;
	/* Under unplug_lock, as are bound and known. */
	struct dcp_hdmi_wait wait;
	/* The DRM device is there, and an unplug can be reported. */
	bool bound;
	/*
	 * The firmware has plugged a display in since the driver's start, or one was lit.
	 * Until then the connector shows what the loader left: its modes, and no EDID. The
	 * start releases that display, and the unplug that follows is no standby.
	 */
	bool known;
};

/*
 * Desktop 26.x keeps dptxport[0] connected while idle and marks the DRM
 * connector connected only after mode export, seconds into the HBR3 polling
 * window. In process context, check the HPD GPIO directly once DCP has booted
 * so the converter's FRL service requests are forwarded before mode export.
 */
static bool dcp_hdmi_early(struct apple_dcp *dcp, bool poll)
{
	struct apple_connector *con = READ_ONCE(dcp->connector);

	return poll && dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
	       READ_ONCE(dcp->active) &&
	       (!con || !READ_ONCE(con->connected)) &&
	       dcp_hdmi_port_attached(dcp);
}

static bool dcp_hdmi_link_up(struct apple_dcp *dcp, bool early)
{
	struct apple_connector *con = READ_ONCE(dcp->connector);

	/*
	 * Desktop 26.x keeps dptxport[0] connected while idle so its firmware
	 * is ready for hotplug; only an attached sink raises IRQ_HPD pulses.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP && !early &&
	    (!con || !READ_ONCE(con->connected)))
		return false;

	/* A Type-C display that borrowed this pipeline has its own HPD. */
	return !READ_ONCE(dcp->crashed) && !READ_ONCE(dcp->active_typec_route) &&
	       READ_ONCE(dcp->dptxport[0].enabled) &&
	       READ_ONCE(dcp->dptxport[0].connected);
}

/*
 * No hpd_mutex: the firmware may be waiting for this request while another
 * DPTX call made under that lock is still outstanding. AFK runs concurrent
 * service calls on one endpoint.
 */
static int dcp_hdmi_sink_irq(struct apple_dcp *dcp)
{
	struct apple_epic_service *service = READ_ONCE(dcp->dptxport[0].service);

	if (!service)
		return -ENODEV;
	return afk_service_call(service, DPTX_GROUP_HOTPLUG, DPTX_CMD_SINK_IRQ,
				NULL, 0, DPTX_SINK_IRQ_PAD, NULL, 0,
				DPTX_SINK_IRQ_PAD);
}

static void dcp_hdmi_work(struct work_struct *work)
{
	struct dcp_hdmi *hdmi = container_of(to_delayed_work(work),
					     struct dcp_hdmi, work);
	struct apple_dcp *dcp = hdmi->dcp;
	unsigned long until = READ_ONCE(hdmi->poll_until);
	bool pulse = atomic_xchg(&hdmi->pulses, 0) > 0;
	bool poll = until && time_before(jiffies, until);
	bool early;
	int ret;

	if ((!pulse && !poll) || READ_ONCE(hdmi->unsupported))
		return;
	early = dcp_hdmi_early(dcp, poll);
	/* The link rate can be set before the connection is marked up. */
	if (!dcp_hdmi_link_up(dcp, early))
		goto next;

	ret = dcp_hdmi_sink_irq(dcp);
	if (ret && early) {
		/* Never let a refusal before mode export stop forwarding. */
		dev_dbg(dcp->dev, "HDMI: early converter service request: %d\n", ret);
		goto next;
	}
	if (ret) {
		dev_warn_ratelimited(dcp->dev,
				     "HDMI: converter service request not delivered: %d\n",
				     ret);
		/*
		 * Stop this poll window. A failed allocation or full command
		 * queue does not mean the firmware refused sink IRQs. Allow
		 * a fresh pulse or link configuration to request service.
		 */
		cmpxchg(&hdmi->poll_until, until, 0);
		if (ret != -ENODEV && ret != -ETIMEDOUT &&
		    ret != -ENOMEM && ret != -ENOSPC)
			WRITE_ONCE(hdmi->unsupported, true);
		return;
	}
	if (!hdmi->announced) {
		hdmi->announced = true;
		dev_info(dcp->dev, "HDMI: forwarding converter service requests (%s)\n",
			 pulse ? "HPD pulse" :
			 early ? "HBR3 link, before mode export" : "HBR3 link");
	} else {
		dev_dbg(dcp->dev, "HDMI: converter service request (%s)\n",
			pulse ? "HPD pulse" : early ? "early poll" : "poll");
	}

next:
	if (poll)
		mod_delayed_work(system_freezable_wq, &hdmi->work,
				 msecs_to_jiffies(DCP_HDMI_SERVICE_PERIOD_MS));
}

static enum hrtimer_restart dcp_hdmi_pulse_timer(struct hrtimer *timer)
{
	struct dcp_hdmi *hdmi = container_of(timer, struct dcp_hdmi, pulse_timer);
	struct apple_dcp *dcp = hdmi->dcp;
	bool real_unplug = false;
	bool short_pulse = false;
	unsigned long flags;
	u64 now;
	int level;

	now = ktime_get_ns();
	level = gpiod_get_value(dcp->hdmi_hpd);

	raw_spin_lock_irqsave(&hdmi->lock, flags);
	if (hdmi->enabled && hdmi->falling_ns) {
		hdmi->falling_ns = 0;
		if (level <= 0) {
			hdmi->late_rising = true;
			hdmi->claimed_ns = 0;
			hdmi->thread_woken = dcp->hdmi_hpd_irq > 0;
			real_unplug = true;
		} else {
			hdmi->late_rising = false;
			hdmi->claimed_ns = now ?: 1;
			short_pulse = true;
		}
	}
	raw_spin_unlock_irqrestore(&hdmi->lock, flags);

	if (real_unplug) {
		dcp_dp2hdmi_record_edge(dcp);
		if (dcp->hdmi_hpd_irq > 0)
			irq_wake_thread(dcp->hdmi_hpd_irq, dcp);
	} else if (short_pulse && !READ_ONCE(hdmi->unsupported)) {
		atomic_inc(&hdmi->pulses);
		mod_delayed_work(system_freezable_wq, &hdmi->work, 0);
	}

	return HRTIMER_NORESTART;
}

/*
 * Hard IRQ context, from the HPD GPIO's edge handler, on every edge.
 * Returns true when handled as short-pulse tracking (keeping the IRQF_ONESHOT
 * GPIO edge detector armed), or false when the threaded HPD handler should run.
 */
bool dcp_hdmi_hpd_edge(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;
	enum dcp_hdmi_pulse_action action;
	bool cancel_timer = false;
	unsigned long flags;
	u64 now;
	int level;

	if (!hdmi || !hdmi->timed_edges || READ_ONCE(hdmi->unsupported))
		return false;

	if (!dcp_hdmi_link_up(dcp, false)) {
		raw_spin_lock_irqsave(&hdmi->lock, flags);
		if (hdmi->falling_ns || hdmi->late_rising || hdmi->claimed_ns) {
			hdmi->falling_ns = 0;
			hdmi->late_rising = false;
			hdmi->claimed_ns = 0;
			cancel_timer = true;
		}
		raw_spin_unlock_irqrestore(&hdmi->lock, flags);
		if (cancel_timer)
			hrtimer_try_to_cancel(&hdmi->pulse_timer);
		return false;
	}

	now = ktime_get_ns();
	level = gpiod_get_value(dcp->hdmi_hpd);

	raw_spin_lock_irqsave(&hdmi->lock, flags);
	if (!hdmi->enabled) {
		raw_spin_unlock_irqrestore(&hdmi->lock, flags);
		return false;
	}
	action = dcp_hdmi_classify_edge(&hdmi->falling_ns, &hdmi->late_rising,
					&hdmi->claimed_ns, now, level);
	if (action == DCP_HDMI_PULSE_ARM_TIMER)
		hrtimer_start(&hdmi->pulse_timer,
			      ns_to_ktime(DCP_HDMI_IRQ_HPD_MAX_NS),
			      HRTIMER_MODE_REL);
	raw_spin_unlock_irqrestore(&hdmi->lock, flags);

	switch (action) {
	case DCP_HDMI_PULSE_ARM_TIMER:
		return true;
	case DCP_HDMI_PULSE_CLAIMED:
		return true;
	case DCP_HDMI_PULSE_SHORT:
		hrtimer_try_to_cancel(&hdmi->pulse_timer);
		atomic_inc(&hdmi->pulses);
		mod_delayed_work(system_freezable_wq, &hdmi->work, 0);
		return true;
	case DCP_HDMI_PULSE_PASS:
	default:
		hrtimer_try_to_cancel(&hdmi->pulse_timer);
		return false;
	}
}

/* What decides about a held unplug has changed: dcp_hdmi_unplug_work() looks at it. */
static void dcp_hdmi_look(struct dcp_hdmi *hdmi)
{
	lockdep_assert_held(&hdmi->unplug_lock);
	if (READ_ONCE(hdmi->dcp->mode_state.unplug_held))
		mod_delayed_work(system_freezable_wq, &hdmi->unplug_work, 0);
}

void dcp_hdmi_powered_on(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock)
		dcp_hdmi_blink_poweron(&hdmi->blink, jiffies);
}

/* From the threaded HPD handler: HPD fell or rose, or it rose and held (@debounced). */
void dcp_hdmi_hpd_observed(struct apple_dcp *dcp, bool high, bool debounced)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;
	if (!high || debounced) {
		scoped_guard(raw_spinlock_irqsave, &hdmi->lock)
			dcp_hdmi_blink_hpd(&hdmi->blink, high, jiffies);
	}

	guard(mutex)(&hdmi->unplug_lock);
	dcp_hdmi_wait_edge(&hdmi->wait);
	dcp_hdmi_look(hdmi);
}

/*
 * The connector of the HDMI display that the DCP drives, or NULL if the display
 * yields its pipeline or a Type-C display has it.
 */
static struct apple_connector *dcp_hdmi_connector(struct apple_dcp *dcp)
{
	struct apple_connector *connector = READ_ONCE(dcp->connector);

	if (READ_ONCE(dcp->active_typec_route) || READ_ONCE(dcp->hdmi_yielded) ||
	    connector != dcp->fixed_connector)
		return NULL;
	return connector;
}

/*
 * The display of a held unplug is gone. It still has its pipeline (dcp_hdmi_leave_pipeline()).
 * Who waits for its plug after a sleep hears of it first, as DRM then turns the CRTC off.
 */
static void dcp_hdmi_report_unplug(struct apple_dcp *dcp, int hpd)
{
	struct apple_connector *connector = dcp->fixed_connector;
	unsigned int action;

	dcp_ext_plug_done(dcp, false);
	if (!READ_ONCE(dcp->mode_state.crtc_on)) {
		dev_info(dcp->dev, "HDMI display unplugged while its CRTC was off\n");
		disconnected_hpd_event(connector);
		return;
	}

	/* As dcpep_cb_hotplug() reports the firmware's unplug. */
	dev_info(dcp->dev, "HDMI: reporting the held unplug (HPD %s)\n",
		 hpd > 0 ? "high, no replug" : "low");
	WRITE_ONCE(dcp->ext_backlight, false);
	av_service_unplug(dcp);
	dcp_firmware_metadata_hotplug(dcp, false);
	apple_connector_edid_set_live(connector, false);
	action = dcp_mode_hotplug(&dcp->mode_state, false, &connector->connected);
	dcp_handle_hotplug_actions(dcp, action & ~DCP_HOTPLUG_NOTIFY);
	if (action & DCP_HOTPLUG_NOTIFY)
		dcp_queue_hotplug(connector);
}

static void dcp_hdmi_unplug_work(struct work_struct *work)
{
	struct dcp_hdmi *hdmi = container_of(to_delayed_work(work),
					     struct dcp_hdmi, unplug_work);
	struct apple_dcp *dcp = hdmi->dcp;
	unsigned long left;
	int hpd;

	guard(mutex)(&hdmi->unplug_lock);
	/* A disconnect ends a hold without unplug_lock. */
	if (!READ_ONCE(dcp->mode_state.unplug_held) ||
	    !READ_ONCE(dcp->fixed_connector->connected))
		return;
	hpd = gpiod_get_value_cansleep(dcp->hdmi_hpd);
	left = dcp_hdmi_wait_left(&hdmi->wait, READ_ONCE(dcp->mode_state.crtc_on), hpd,
				  jiffies);
	if (!left)
		dcp_hdmi_report_unplug(dcp, hpd);
	else if (left != DCP_HDMI_WAIT_EVENT)
		mod_delayed_work(system_freezable_wq, &hdmi->unplug_work, left);
}

/*
 * Hold an unplug of @connector's display. One that is held already goes on with its
 * times: a display that repeats it puts nothing off. Who waits for the loader's picture
 * to go hears of every unplug (dcp_boot_scanout_fw_hotplug()).
 */
static bool dcp_hdmi_hold(struct dcp_hdmi *hdmi, struct apple_connector *connector)
{
	struct dcp_mode_state *state = &hdmi->dcp->mode_state;
	bool again = READ_ONCE(state->unplug_held);

	lockdep_assert_held(&hdmi->unplug_lock);
	if (!hdmi->bound || !dcp_mode_hold_unplug(state, &connector->connected))
		return false;
	if (!again)
		dcp_hdmi_wait_begin(&hdmi->wait, jiffies);
	dcp_hdmi_look(hdmi);
	dcp_boot_scanout_fw_hotplug(hdmi->dcp, false);
	return true;
}

/* The converter gets its power, and the firmware's plug is to follow. */
static void dcp_hdmi_await_plug(struct dcp_hdmi *hdmi)
{
	lockdep_assert_held(&hdmi->unplug_lock);
	dcp_hdmi_wait_powered(&hdmi->wait, jiffies);
	dcp_hdmi_look(hdmi);
}

/*
 * From dcpep_cb_hotplug(), for an unplug. True: it is held, and the caller leaves
 * it at that. The firmware reports an HDMI display unplugged that is still
 * attached, and plugs it in again later:
 *
 * - while its CRTC is off, once the display is known. Left without a signal it goes
 *   to standby, and some drop HPD for about a second as they do. Reported, that
 *   unplug and the plug after it make the desktop light the returning display, which
 *   then turns it off again, over and over;
 * - after the converter's power-up blink (struct dcp_hdmi_blink).
 *
 * The connector stays connected then, and only the mode goes. The firmware's plug
 * ends that. struct dcp_hdmi_wait tells when the display is gone after all.
 */
bool dcp_hdmi_hold_unplug(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;
	struct apple_connector *connector;
	bool blinked;

	if (!hdmi)
		return false;

	guard(mutex)(&hdmi->unplug_lock);
	connector = dcp_hdmi_connector(dcp);
	if (!connector || !READ_ONCE(connector->connected))
		return false;
	if (READ_ONCE(dcp->mode_state.unplug_held) ||
	    (!READ_ONCE(dcp->mode_state.crtc_on) && hdmi->known))
		return dcp_hdmi_hold(hdmi, connector);

	scoped_guard(raw_spinlock_irqsave, &hdmi->lock)
		blinked = dcp_hdmi_blink_unplug(&hdmi->blink, jiffies);
	if (!blinked || !dcp_hdmi_hold(hdmi, connector))
		return false;
	dev_info(dcp->dev, "HDMI: DCP dropped the display after its converter's power-up HPD blink, holding the unplug\n");
	return true;
}

/*
 * After a sleep, before the display is connected again. Its link is gone, and the
 * firmware has no display plugged in until its next plug, also if it never came to
 * report the unplug.
 */
void dcp_hdmi_link_lost(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;
	struct apple_connector *connector;

	if (!hdmi)
		return;

	guard(mutex)(&hdmi->unplug_lock);
	connector = dcp_hdmi_connector(dcp);
	if (connector && dcp_hdmi_hold(hdmi, connector))
		dcp_hdmi_await_plug(hdmi);
}

/*
 * From the firmware's hotplug callbacks, for a plug: it ends a held unplug. Once this
 * returns, that can no longer be reported on top of the plug.
 */
void dcp_hdmi_replugged(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;

	guard(mutex)(&hdmi->unplug_lock);
	hdmi->known = true;
	if (!dcp_mode_end_hold(&dcp->mode_state))
		return;
	cancel_delayed_work(&hdmi->unplug_work);
	if (READ_ONCE(dcp->mode_state.crtc_on))
		dev_info(dcp->dev, "HDMI: DCP plugged the display again, its unplug is dropped\n");
}

/*
 * From dcp_poweron() and dcp_crtc_poweroff(), also if they do nothing else because the
 * link is still set up after a sleep. What tells that the display of a held unplug is
 * gone changes with its CRTC: as that comes on, the link does as well, and as it goes
 * off, the display goes to standby.
 *
 * Only a change counts. A pipe that is powered on again while its CRTC is on, and a link
 * that is requested again, put nothing off: the wait for the plug has to end.
 */
void dcp_hdmi_set_crtc(struct apple_dcp *dcp, bool on)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;

	guard(mutex)(&hdmi->unplug_lock);
	if (on)
		hdmi->known = true;
	if (!dcp_mode_set_crtc(&dcp->mode_state, on))
		return;
	if (on)
		dcp_hdmi_await_plug(hdmi);
	else
		dcp_hdmi_look(hdmi);
}

/*
 * A Type-C display takes the pipeline. The HDMI display's link is released, so no plug
 * can connect it again: this is the last that is reported of it, before the pipeline
 * belongs to the other display. Without a connected connector, no unplug is held either.
 */
void dcp_hdmi_leave_pipeline(struct apple_dcp *dcp)
{
	struct apple_connector *connector = dcp->fixed_connector;
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;

	guard(mutex)(&hdmi->unplug_lock);
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock)
		dcp_hdmi_blink_reset(&hdmi->blink);
	cancel_delayed_work(&hdmi->unplug_work);
	if (connector && READ_ONCE(connector->connected)) {
		dev_info(dcp->dev, "HDMI display disconnected: a Type-C display takes its pipeline\n");
		disconnected_hpd_event(connector);
	}
}

/* A held unplug is about to be looked at, and may still need the DCP. */
bool dcp_hdmi_unplug_pending(struct apple_dcp *dcp)
{
	return dcp->hdmi && work_busy(&dcp->hdmi->unplug_work.work);
}

/* The DRM device is there: unplugs may be held for it, to be reported later. */
void dcp_hdmi_bind(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;
	guard(mutex)(&hdmi->unplug_lock);
	hdmi->bound = true;
	hdmi->known = false;
}

/*
 * The DRM device goes, and its connectors with it. The firmware's callbacks still
 * arrive until RTKit is released, but no unplug is held from here on. So nothing queues
 * unplug_work any more, and once this returns, it does not run either.
 */
void dcp_hdmi_unbind(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;
	scoped_guard(mutex, &hdmi->unplug_lock) {
		hdmi->bound = false;
		dcp_mode_drop_hold(&dcp->mode_state);
	}
	cancel_delayed_work_sync(&hdmi->unplug_work);
}

/* From DPTX DidChangeLinkConfiguration, with the rate that is now set. */
void dcp_hdmi_link_configured(struct apple_dcp *dcp, u32 link_rate)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;
	unsigned long until;

	if (!hdmi || READ_ONCE(hdmi->unsupported))
		return;
	if (link_rate != LINK_RATE_HBR3) {
		WRITE_ONCE(hdmi->poll_until, 0);
		return;
	}
	/*
	 * Desktop 26.x configures a pre-boot HBR3 link before DCP finishes
	 * booting and tears it down ~500 ms later before re-enumerating the
	 * converter and configuring the real HBR3 link. Ignore the pre-boot
	 * configuration so early polling starts only on the post-boot link.
	 */
	if (dcp->fw_compat == DCP_FIRMWARE_V_26_6_DESKTOP &&
	    !READ_ONCE(dcp->active))
		return;

	until = jiffies + msecs_to_jiffies(DCP_HDMI_SERVICE_WINDOW_MS);
	WRITE_ONCE(hdmi->poll_until, until ?: 1);
	mod_delayed_work(system_freezable_wq, &hdmi->work, 0);
}

void dcp_hdmi_enable(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;

	if (!hdmi)
		return;

	enable_delayed_work(&hdmi->work);
	enable_delayed_work(&hdmi->unplug_work);
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock) {
		hdmi->falling_ns = 0;
		hdmi->claimed_ns = 0;
		hdmi->late_rising = false;
		hdmi->thread_woken = false;
		hdmi->enabled = true;
	}

	/*
	 * The CRTC stayed off through a sleep. The converter and the display come back
	 * only now, so HPD does not tell yet whether the display is still there.
	 */
	guard(mutex)(&hdmi->unplug_lock);
	dcp_hdmi_await_plug(hdmi);
}

/* Returns with no request in flight; later edges queue nothing. */
void dcp_hdmi_disable(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi = dcp->hdmi;
	bool wait_irq = false;

	if (!hdmi)
		return;

	scoped_guard(raw_spinlock_irqsave, &hdmi->lock) {
		hdmi->enabled = false;
		hdmi->falling_ns = 0;
		hdmi->claimed_ns = 0;
		hdmi->late_rising = false;
	}
	hrtimer_cancel(&hdmi->pulse_timer);
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock) {
		wait_irq = hdmi->thread_woken;
		hdmi->thread_woken = false;
	}
	if (wait_irq && dcp->hdmi_hpd_irq > 0)
		synchronize_irq(dcp->hdmi_hpd_irq);
	disable_delayed_work_sync(&hdmi->work);
	/* HPD tells nothing in a sleep. A held unplug stays held: dcp_hdmi_enable() goes on. */
	disable_delayed_work_sync(&hdmi->unplug_work);
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock)
		dcp_hdmi_blink_reset(&hdmi->blink);
}

static void dcp_hdmi_release(void *data)
{
	struct dcp_hdmi *hdmi = data;

	/* The HPD IRQ was requested later, so it is already freed. */
	hdmi->dcp->hdmi = NULL;
	scoped_guard(raw_spinlock_irqsave, &hdmi->lock) {
		hdmi->enabled = false;
		hdmi->falling_ns = 0;
		hdmi->claimed_ns = 0;
		hdmi->late_rising = false;
	}
	hrtimer_cancel(&hdmi->pulse_timer);
	disable_delayed_work_sync(&hdmi->work);
	disable_delayed_work_sync(&hdmi->unplug_work);
}

/*
 * Called from probe once the HPD GPIO is known and before its IRQ is
 * requested, so that the IRQ is released before this state on unbind.
 */
int dcp_hdmi_init(struct apple_dcp *dcp)
{
	struct dcp_hdmi *hdmi;
	int ret;

	if (!dcp->hdmi_hpd ||
	    dcp->fixed_connector_type != DRM_MODE_CONNECTOR_HDMIA)
		return 0;

	hdmi = devm_kzalloc(dcp->dev, sizeof(*hdmi), GFP_KERNEL);
	if (!hdmi)
		return -ENOMEM;

	hdmi->dcp = dcp;
	raw_spin_lock_init(&hdmi->lock);
	atomic_set(&hdmi->pulses, 0);
	hdmi->timed_edges = !gpiod_cansleep(dcp->hdmi_hpd);
	hrtimer_setup(&hdmi->pulse_timer, dcp_hdmi_pulse_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	INIT_DELAYED_WORK(&hdmi->work, dcp_hdmi_work);
	mutex_init(&hdmi->unplug_lock);
	INIT_DELAYED_WORK(&hdmi->unplug_work, dcp_hdmi_unplug_work);
	/* Balanced by dcp_hdmi_enable() once the DPTX endpoint may be used. */
	disable_delayed_work(&hdmi->work);
	disable_delayed_work(&hdmi->unplug_work);

	ret = devm_add_action_or_reset(dcp->dev, dcp_hdmi_release, hdmi);
	if (ret)
		return ret;

	dcp->hdmi = hdmi;
	if (!hdmi->timed_edges)
		dev_info(dcp->dev, "HDMI: HPD GPIO can sleep, converter requests are polled only\n");
	return 0;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_DISPLAY_KUNIT_TEST) && IS_ENABLED(CONFIG_GPIOLIB)
#include "dcp-hdmi-test.c"
#endif
