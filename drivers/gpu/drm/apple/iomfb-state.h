/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef __APPLE_IOMFB_STATE_H__
#define __APPLE_IOMFB_STATE_H__

#include <linux/spinlock.h>

/* Shared by the atomic commit worker and the firmware callback thread. */
struct dcp_mode_state {
	spinlock_t lock; /* Protects all state and hotplug connector updates. */
	bool valid;
	bool changing;
	bool invalidated;
	bool hotplug_pending;
	bool connected_pending;
	/*
	 * The firmware unplugged an HDMI display that is still attached: its
	 * connector stays connected until the firmware has the display plugged in
	 * again, or the unplug is reported after all. dcp-hdmi.c decides that, with
	 * its unplug_lock held. A display that is disconnected ends it, too.
	 */
	bool unplug_held;
	/* The CRTC is on without a mode because of that, and gets it with the plug. */
	bool awaits_plug;
	/* The CRTC of an HDMI display is on. */
	bool crtc_on;
};

enum dcp_hotplug_action {
	DCP_HOTPLUG_NONE = 0,
	DCP_HOTPLUG_VBLANK = BIT(0),
	DCP_HOTPLUG_NOTIFY = BIT(1),
};

static inline void dcp_mode_begin(struct dcp_mode_state *state)
{
	unsigned long flags;

	spin_lock_irqsave(&state->lock, flags);
	state->valid = false;
	state->changing = true;
	state->hotplug_pending = false;
	/*
	 * An unplug held since the caller looked (dcp_mode_await_plug()) counts
	 * as one during the mode set: the mode does not become valid, and the
	 * plug asks for it again.
	 */
	state->invalidated = state->unplug_held;
	state->awaits_plug = state->unplug_held;
	spin_unlock_irqrestore(&state->lock, flags);
}

/* For a pipe whose firmware keeps its own mode state (T6030 14.7). */
static inline void dcp_mode_set_valid(struct dcp_mode_state *state, bool valid)
{
	unsigned long flags;

	spin_lock_irqsave(&state->lock, flags);
	state->valid = valid;
	spin_unlock_irqrestore(&state->lock, flags);
}

/*
 * The mode is gone, also for a mode set in flight, which then does not
 * complete it.  Returns whether a set mode was valid until now.
 */
static inline bool dcp_mode_invalidate(struct dcp_mode_state *state)
{
	unsigned long flags;
	bool valid;

	spin_lock_irqsave(&state->lock, flags);
	valid = state->valid;
	state->valid = false;
	state->invalidated = true;
	spin_unlock_irqrestore(&state->lock, flags);
	return valid;
}

/*
 * The display's mode went away while its connector stays connected. A
 * modeset in flight finishes invalid and notifies once (dcp_mode_finish());
 * otherwise the vblanks waiting on the mode are flushed.
 */
static inline unsigned int dcp_mode_withdraw(struct dcp_mode_state *state)
{
	unsigned long flags;
	unsigned int action = DCP_HOTPLUG_NONE;

	spin_lock_irqsave(&state->lock, flags);
	state->valid = false;
	if (state->changing)
		state->invalidated = true;
	else
		action = DCP_HOTPLUG_VBLANK;
	spin_unlock_irqrestore(&state->lock, flags);
	return action;
}

/*
 * The driver itself finds the display gone: the connector shows it at once. A plug
 * that waits for a mode set's end is older, and does not bring the display back.
 */
static inline void dcp_mode_disconnect(struct dcp_mode_state *state,
				       bool *connector_connected)
{
	unsigned long flags;

	spin_lock_irqsave(&state->lock, flags);
	state->valid = false;
	state->invalidated = true;
	state->connected_pending = false;
	state->unplug_held = false;
	state->awaits_plug = false;
	WRITE_ONCE(*connector_connected, false);
	spin_unlock_irqrestore(&state->lock, flags);
}

/*
 * The firmware unplugged a display that is still attached. True: this is held.
 * The mode is gone, but the connector stays connected.
 * False: the connector does not show the display, so there is nothing to hold.
 */
static inline bool dcp_mode_hold_unplug(struct dcp_mode_state *state,
					const bool *connector_connected)
{
	unsigned long flags;
	bool held;

	spin_lock_irqsave(&state->lock, flags);
	held = *connector_connected &&
	       (!state->hotplug_pending || state->connected_pending);
	if (held) {
		state->unplug_held = true;
		state->valid = false;
		state->invalidated = true;
		/* A plug waiting for a mode set's end is older, and does not end this. */
		state->hotplug_pending = false;
		if (state->crtc_on)
			state->awaits_plug = true;
	}
	spin_unlock_irqrestore(&state->lock, flags);
	return held;
}

/*
 * The firmware has the display plugged in again. Returns whether that ends a held
 * unplug. The mode comes back with dcp_mode_hotplug().
 */
static inline bool dcp_mode_end_hold(struct dcp_mode_state *state)
{
	unsigned long flags;
	bool held;

	spin_lock_irqsave(&state->lock, flags);
	held = state->unplug_held;
	state->unplug_held = false;
	spin_unlock_irqrestore(&state->lock, flags);
	return held;
}

/*
 * For the mode of a CRTC that is on: whether the firmware has no display plugged in,
 * and would show nothing. The connector alone does not tell, as it stays connected over
 * an unplug that is held. The plug then asks for the mode (dcp_mode_apply_hotplug()).
 */
static inline bool dcp_mode_await_plug(struct dcp_mode_state *state,
				       const bool *connector_connected)
{
	unsigned long flags;
	bool await;

	spin_lock_irqsave(&state->lock, flags);
	await = state->unplug_held || !*connector_connected;
	if (state->unplug_held)
		state->awaits_plug = true;
	spin_unlock_irqrestore(&state->lock, flags);
	return await;
}

/* A held unplug is over without a plug or a report. Returns whether there was one. */
static inline bool dcp_mode_drop_hold(struct dcp_mode_state *state)
{
	unsigned long flags;
	bool held;

	spin_lock_irqsave(&state->lock, flags);
	held = state->unplug_held;
	state->unplug_held = false;
	state->awaits_plug = false;
	spin_unlock_irqrestore(&state->lock, flags);
	return held;
}

/* The CRTC of an HDMI display is on or off from now on. Returns whether that is new. */
static inline bool dcp_mode_set_crtc(struct dcp_mode_state *state, bool on)
{
	unsigned long flags;
	bool changed;

	spin_lock_irqsave(&state->lock, flags);
	changed = state->crtc_on != on;
	if (changed) {
		state->crtc_on = on;
		state->awaits_plug = false;
	}
	spin_unlock_irqrestore(&state->lock, flags);
	return changed;
}

/* The caller holds state->lock. */
static inline unsigned int
dcp_mode_apply_hotplug(struct dcp_mode_state *state, bool connected,
		       bool *connector_connected)
{
	unsigned int action = DCP_HOTPLUG_NONE;

	if (!connected) {
		state->valid = false;
		action |= DCP_HOTPLUG_VBLANK;
	}
	if (connector_connected && *connector_connected != connected) {
		*connector_connected = connected;
		state->valid = false;
		action |= DCP_HOTPLUG_NOTIFY;
	}
	if (connected && state->awaits_plug)
		action |= DCP_HOTPLUG_NOTIFY;
	state->awaits_plug = false;
	return action;
}

static inline unsigned int
dcp_mode_hotplug(struct dcp_mode_state *state, bool connected,
		 bool *connector_connected)
{
	unsigned long flags;
	unsigned int action = DCP_HOTPLUG_NONE;

	spin_lock_irqsave(&state->lock, flags);
	/* The firmware has the display again, or its unplug is reported now. */
	state->unplug_held = false;
	if (state->changing) {
		state->hotplug_pending = true;
		state->connected_pending = connected;
		/* A later connect must not erase a link loss during this call. */
		if (!connected)
			state->invalidated = true;
	} else {
		action = dcp_mode_apply_hotplug(state, connected,
						connector_connected);
	}
	spin_unlock_irqrestore(&state->lock, flags);
	return action;
}

static inline unsigned int
dcp_mode_finish(struct dcp_mode_state *state, bool completed,
		bool *connector_connected)
{
	unsigned long flags;
	unsigned int action = DCP_HOTPLUG_NONE;

	spin_lock_irqsave(&state->lock, flags);
	state->valid = completed && !state->invalidated;
	state->changing = false;
	if (state->hotplug_pending) {
		state->hotplug_pending = false;
		action = dcp_mode_apply_hotplug(state, state->connected_pending,
						connector_connected);
	}
	if (connector_connected && !*connector_connected)
		state->valid = false;
	/* A transient unplug also needs recovery if the final state is up. */
	if (state->invalidated && connector_connected && *connector_connected)
		action |= DCP_HOTPLUG_NOTIFY;
	spin_unlock_irqrestore(&state->lock, flags);
	return action;
}

/*
 * Whether a mode is beyond what a display pipe scans at its provider clock.
 * Firmware 27 compares the video clock, half the pixel clock, with the
 * provider clock it reads with getClockFrequency(0), and leaves raising the
 * display clock to the PMP. @mode_khz: pixel clock in kHz. @provider_hz: the
 * provider clock, 0 if the processor has none. @pmp_acked: a running PMP
 * acknowledged the processor's display request and scales the clock.
 */
static inline bool dcp_provider_clock_limits(u32 mode_khz, unsigned long provider_hz,
					     bool pmp_acked)
{
	if (!provider_hz || pmp_acked)
		return false;
	return (u64)mode_khz * 1000 > 2 * (u64)provider_hz;
}

#endif
