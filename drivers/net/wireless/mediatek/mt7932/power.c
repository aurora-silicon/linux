// SPDX-License-Identifier: GPL-2.0-only
#include "mt7932.h"

/* Stock CID05 is a four-byte SET with no requested response. Successful
 * submission is accepted configuration, not proof that the radio is asleep.
 * cfg80211 implements GET_POWER_SAVE from the accepted requested setting.
 */
int mt_power_submit(struct mt7932 *m, u8 mode)
{
	u8 body[4] = { 0, mode, 0, 0 }; /* owned BSS0, not a station/WTBL ID */
	int ret;

#if IS_ENABLED(CONFIG_MT7932_RF_KUNIT_TEST)
	if (m->power_test_send)
		ret = m->power_test_send(m, body, sizeof(body));
	else
#endif
		ret = mt_request(m, 5, true, true, false, body, sizeof(body));
	m->power_applied_valid = !ret;
	if (!ret)
		m->power_applied = mode;
	dev_dbg(&m->pdev->dev, "POWER_SAVE_SUBMITTED: mode=%u status=%d\n", mode, ret);
	return ret;
}

/*
 * A power save change, new association, or suspend invalidates pending
 * activity, frame counts, and any active hold. Drain both data paths under
 * their locks before clearing the activity flags. Caller holds command_mutex.
 */
static void mt_power_invalidate(struct mt7932 *m)
{
	unsigned long flags;

	lockdep_assert_held(&m->command_mutex);
	WRITE_ONCE(m->ps_gen, m->ps_gen + 1);
	spin_lock_irqsave(&m->response_lock, flags);
	m->ps_rx.frames = 0;
	WRITE_ONCE(m->ps_rx.last_unicast, 0);
	spin_unlock_irqrestore(&m->response_lock, flags);
	spin_lock_irqsave(&m->data_lock, flags);
	m->ps_tx.frames = 0;
	WRITE_ONCE(m->ps_tx.last_unicast, 0);
	spin_unlock_irqrestore(&m->data_lock, flags);
	WRITE_ONCE(m->ps_last_exchange, 0);
	atomic_set(&m->ps_pending, 0);
}

/* command_mutex held; each new BSS session starts explicitly awake. */
int mt_power_init(struct mt7932 *m)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&m->response_lock, flags);
	WRITE_ONCE(m->power_tim, false);
	spin_unlock_irqrestore(&m->response_lock, flags);
	WRITE_ONCE(m->ps_suppressed, false);
	mt_power_invalidate(m);
	ret = mt_power_submit(m, 0);
	/* This SET precedes EA/40. It cannot attest to the power policy of the
	 * associated BSS, whose authentication and scheduling firmware owns.
	 * Invalidate even on success so power_work submits the desired mode
	 * after association, including mode 0 when userspace disabled PS.
	 */
	m->power_applied_valid = false;
	return ret;
}

static bool mt_power_can_hold(struct mt7932 *m)
{
	unsigned long flags;
	bool ok;

	spin_lock_irqsave(&m->response_lock, flags);
	ok = !m->stopping && mt_rf_allowed(m) && m->connected &&
	     !m->disconnecting && m->peer_valid && m->power_tim;
	spin_unlock_irqrestore(&m->response_lock, flags);
	return ok;
}

/* command_mutex fences BSS reuse/retirement while the SET is submitted. */
static int mt_power_apply(struct mt7932 *m, u8 mode)
{
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&m->response_lock, flags);
	if (m->stopping || !mt_rf_allowed(m))
		ret = -ESHUTDOWN;
	else if (!m->connected || m->disconnecting || !m->peer_valid)
		ret = -ENOTCONN;
	else if (mode && !m->power_tim)
		ret = -EAGAIN;
	spin_unlock_irqrestore(&m->response_lock, flags);
	if (ret)
		return ret;
	if (m->power_applied_valid && m->power_applied == mode)
		return 0;
	return mt_power_submit(m, mode);
}

static void mt_power_end_hold(struct mt7932 *m)
{
	WRITE_ONCE(m->ps_last_exchange, 0);
	WRITE_ONCE(m->ps_suppressed, false);
	/*
	 * Pair with atomic_fetch_or() in mt_power_note(). Either it sees the
	 * hold end or we see activity that arrived during the restore.
	 */
	smp_mb();
	if (atomic_read(&m->ps_pending) && !READ_ONCE(m->stopping) &&
	    !READ_ONCE(m->idle.requested) && !READ_ONCE(m->hif_suspended))
		mod_delayed_work(system_percpu_wq, &m->power_hold_work, 0);
}

/* Caller holds that direction's lock (data_lock for TX, response_lock for RX). */
static void mt_power_note(struct mt7932 *m, struct mt7932_ps_window *window,
			  unsigned int frames, bool unicast)
{
	struct mt7932_ps_window *other =
		window == &m->ps_tx ? &m->ps_rx : &m->ps_tx;
	bool tx_dir = window == &m->ps_tx;
	int activity;

	if (!READ_ONCE(m->power_mode) || !READ_ONCE(m->power_tim) ||
	    READ_ONCE(m->stopping) || READ_ONCE(m->idle.requested) ||
	    READ_ONCE(m->hif_suspended))
		return;
	activity = mt7932_ps_activity(window, other, &m->ps_last_exchange,
				      READ_ONCE(m->ps_gen), jiffies, frames,
				      unicast, tx_dir,
				      READ_ONCE(m->ps_suppressed));
	if (!activity || (atomic_read(&m->ps_pending) & activity))
		return;
	/* Publish before checking the hold, paired with mt_power_end_hold(). */
	if (atomic_fetch_or(activity, &m->ps_pending))
		return;
	if (!READ_ONCE(m->ps_suppressed))
		mod_delayed_work(system_percpu_wq, &m->power_hold_work, 0);
}

void mt_power_note_tx(struct mt7932 *m, bool unicast)
{
	lockdep_assert_held(&m->data_lock);
	mt_power_note(m, &m->ps_tx, 1, unicast);
}

void mt_power_note_rx(struct mt7932 *m, bool unicast)
{
	lockdep_assert_held(&m->response_lock);
	mt_power_note(m, &m->ps_rx, 1, unicast);
}

int mt_set_power_mgmt(struct wiphy *wiphy, struct net_device *netdev,
		      bool enabled, int timeout)
{
	struct mt7932 *m = mt_from_wiphy(wiphy);
	u8 mode = enabled ? (timeout == -1 ? 2 : 1) : 0;
	int ret = 0;

	if (netdev != m->netdev)
		return -ENODEV;
	/* Stock maps positive timeouts to mode1; it does not send a timer value. */
	if (timeout < -1)
		return -EINVAL;
	mutex_lock(&m->command_mutex);
	if (READ_ONCE(m->stopping)) {
		ret = -ESHUTDOWN;
	} else if (READ_ONCE(m->disconnecting) || READ_ONCE(m->idle.requested)) {
		ret = -EBUSY;
	} else if (READ_ONCE(m->connected) && !(mode && m->ps_suppressed)) {
		/* While a traffic hold is active, power_hold_work restores mode on idle. */
		ret = mt_power_apply(m, mode);
	}
	/* Disconnected desired policy is applied after association/TIM discovery. */
	if (!ret) {
		bool toggled = !!m->power_mode != !!mode;

		WRITE_ONCE(m->power_mode, mode);
		if (!mode)
			WRITE_ONCE(m->ps_suppressed, false);
		if (toggled)
			mt_power_invalidate(m);
	}
	mutex_unlock(&m->command_mutex);
	return ret;
}

void mt_power_work(struct work_struct *work)
{
	struct mt7932 *m = container_of(work, struct mt7932, power_work);
	int ret;

	mutex_lock(&m->command_mutex);
	if (READ_ONCE(m->idle.requested) || READ_ONCE(m->hif_suspended)) {
		mutex_unlock(&m->command_mutex);
		return;
	}
	if (m->ps_suppressed && m->power_mode) {
		mutex_unlock(&m->command_mutex);
		return;
	}
	ret = mt_power_apply(m, m->power_mode);
	if (ret && ret != -EAGAIN && ret != -ENOTCONN && ret != -ESHUTDOWN)
		dev_warn(&m->pdev->dev, "station power-save submission failed: %d\n", ret);
	mutex_unlock(&m->command_mutex);
}

void mt_power_hold_work(struct work_struct *work)
{
	struct mt7932 *m = container_of(to_delayed_work(work), struct mt7932,
					power_hold_work);
	unsigned long flags, frames, now, delay = 0;
	int activity, ret;
	bool active;

	mutex_lock(&m->command_mutex);
	spin_lock_irqsave(&m->data_lock, flags);
	frames = (unsigned long)m->station_rx_packets + m->station_tx_packets;
	spin_unlock_irqrestore(&m->data_lock, flags);
	activity = atomic_xchg(&m->ps_pending, 0);
	now = jiffies;
	if (READ_ONCE(m->stopping) || READ_ONCE(m->idle.requested) ||
	    READ_ONCE(m->hif_suspended))
		goto out;
	active = mt_power_can_hold(m);
	if (m->power_mode && active &&
	    (!m->ps_suppressed || m->ps_hold_gen == m->ps_gen))
		delay = mt7932_ps_delay(&m->ps_hold, m->ps_suppressed,
					&m->ps_rx, &m->ps_tx, now, frames,
					activity);
	if (!m->ps_suppressed) {
		if (!delay || mt_power_apply(m, 0))
			goto out;
		WRITE_ONCE(m->ps_suppressed, true);
		m->ps_hold_gen = m->ps_gen;
	} else if (!delay) {
		ret = (m->power_mode && active) ?
		      mt_power_apply(m, m->power_mode) : 0;
		if (!ret || ret == -ENOTCONN || ret == -ESHUTDOWN ||
		    ret == -EAGAIN || !active || READ_ONCE(m->stopping))
			mt_power_end_hold(m);
		else
			delay = MT7932_PS_SAMPLE;
	}
	m->ps_hold.frames = frames;
	m->ps_hold.sampled_at = now;
	if (delay) {
		unsigned long spent = jiffies - now;

		schedule_delayed_work(&m->power_hold_work,
				      delay - min(delay, spent));
	}
out:
	mutex_unlock(&m->command_mutex);
}

/*
 * Cancel any active traffic hold before s2idle or WoW sleep and return
 * firmware to the configured PS mode so a pre-suspend ping cannot pin CAM
 * across sleep.
 */
void mt_power_suspend_hold(struct mt7932 *m)
{
	cancel_delayed_work_sync(&m->power_hold_work);
	mutex_lock(&m->command_mutex);
	mt_power_invalidate(m);
	if (m->ps_suppressed) {
		WRITE_ONCE(m->ps_suppressed, false);
		if (m->power_mode)
			mt_power_apply(m, m->power_mode);
	}
	mutex_unlock(&m->command_mutex);
}
