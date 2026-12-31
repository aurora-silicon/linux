// SPDX-License-Identifier: GPL-2.0-only
/* Included by centauri_wifi.c to exercise the statistics reply handler. */
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/if_arp.h>
#include <linux/vmalloc.h>

/* A reply to command 0xb0001 carrying one TLV of @length bytes. */
static void centauri_stats_reply(struct centauri_wifi *wifi, u8 *packet,
				 u16 size, u16 tag, u16 length)
{
	memset(packet, 0, size);
	put_unaligned_le16(tag, packet + 24);
	put_unaligned_le16(length, packet + 26);
	record_stats_reply(wifi, packet, size, 0);
}

static void centauri_station_stats_len_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	u8 *packet = kunit_kzalloc(test, BUFFER_SIZE, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, packet);

	centauri_stats_reply(wifi, packet, 28 + 752, 0xf928, 752);
	KUNIT_ASSERT_TRUE(test, wifi->station_stats_valid);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 752);

	/* A later reply with another record leaves the counters as they were. */
	centauri_stats_reply(wifi, packet, 28, 0xf921, U16_MAX);
	KUNIT_EXPECT_EQ(test, wifi->stats_length, U16_MAX);
	KUNIT_EXPECT_TRUE(test, wifi->station_stats_valid);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 752);
	KUNIT_EXPECT_LE(test, wifi->station_stats_len, sizeof(wifi->station_stats));

	centauri_stats_reply(wifi, packet, 28 + 888, 0xf928, 888);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 888);

	/* An unsupported counter record length is not recorded. */
	centauri_stats_reply(wifi, packet, 28 + 900, 0xf928, 900);
	KUNIT_EXPECT_EQ(test, wifi->station_stats_len, 888);
}

static void centauri_connect_state_guards_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct wiphy *wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	mutex_init(&wifi->lock);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;

	wifi->configured = true;
	wifi->connected = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EALREADY);

	wifi->connected = false;
	wifi->disconnect_pending = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);
	KUNIT_EXPECT_EQ(test, wifi_scan(wiphy, NULL), -EBUSY);

	wifi->disconnect_pending = false;
	wifi->connecting = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	wifi->connecting = false;
	wifi->configured = false;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	wifi->stopping = true;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -ENODEV);
}

struct centauri_pm_fixture {
	struct centauri *c;
	struct centauri_wifi *wifi;
	struct net_device *netdev;
	u32 *bar;
	u8 *context;
};

static void centauri_pm_fixture_free_netdev(void *data)
{
	free_netdev(data);
}

static struct centauri_pm_fixture *centauri_pm_fixture_alloc(struct kunit *test)
{
	struct centauri_pm_fixture *f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, f);
	f->c = kunit_kzalloc(test, sizeof(*f->c), GFP_KERNEL);
	f->wifi = kunit_kzalloc(test, sizeof(*f->wifi), GFP_KERNEL);
	f->bar = kunit_kzalloc(test, SZ_8K, GFP_KERNEL);
	f->context = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f->c);
	KUNIT_ASSERT_NOT_NULL(test, f->wifi);
	KUNIT_ASSERT_NOT_NULL(test, f->bar);
	KUNIT_ASSERT_NOT_NULL(test, f->context);

	f->netdev = alloc_etherdev(sizeof(struct centauri_wifi *));
	KUNIT_ASSERT_NOT_NULL(test, f->netdev);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, centauri_pm_fixture_free_netdev,
						  f->netdev),
			0);

	mutex_init(&f->c->boot_lock);
	spin_lock_init(&f->c->recover_lock);
	f->c->warm_reset = true;
	f->c->pm_sleeping = true;
	f->c->wifi = f->wifi;

	f->wifi->control = f->c;
	f->wifi->netdev = f->netdev;
	f->wifi->a.bar = (void __iomem *)f->bar;
	f->wifi->a.context = f->context;
	mutex_init(&f->wifi->lock);
	mutex_init(&f->wifi->fwlog_lock);
	spin_lock_init(&f->wifi->ps_tx_lock);
	INIT_WORK(&f->wifi->scan_work, scan_worker);
	INIT_WORK(&f->wifi->connect_work, connect_worker);
	INIT_DELAYED_WORK(&f->wifi->link_work, link_worker);
	INIT_DELAYED_WORK(&f->wifi->ps_work, ps_worker);
	return f;
}

static void centauri_suspend_precheck_unwedged_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);

	/* Halted Alpha fails with -EIO without wedging transport_paused. */
	f->wifi->configured = true;
	f->bar[2] = 0;
	f->bar[3] = 2;
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EIO);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_paused);
	KUNIT_EXPECT_FALSE(test, f->wifi->host_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->pm_failed);
	KUNIT_EXPECT_TRUE(test, f->c->recover_deferred);
	KUNIT_EXPECT_TRUE(test, centauri_wifi_stalled(f->c));

	/* Unconfigured station with healthy Alpha fails with -EIO and no recovery. */
	f->c->recover_deferred = false;
	f->wifi->configured = false;
	f->bar[2] = 2;
	f->bar[3] = 2;
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EIO);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_paused);
	KUNIT_EXPECT_FALSE(test, f->c->recover_deferred);
}

/*
 * A sleep with a firmware that stays stopped goes ahead without a handshake, and wakes. If an
 * earlier wake failed, that is still known afterwards and the transport is still paused.
 */
static void centauri_expect_stopped_sleep(struct kunit *test, struct centauri_pm_fixture *f)
{
	bool wake_failed = f->wifi->pm_failed;

	KUNIT_EXPECT_TRUE(test, centauri_wifi_stalled(f->c));
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), 0);
	KUNIT_EXPECT_TRUE(test, f->wifi->transport_paused);
	KUNIT_EXPECT_FALSE(test, f->wifi->host_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->wowlan_sleep);
	KUNIT_EXPECT_FALSE(test, f->c->recover_deferred);

	KUNIT_EXPECT_EQ(test, centauri_wifi_resume(f->c), 0);
	KUNIT_EXPECT_EQ(test, f->wifi->transport_paused, wake_failed);
	KUNIT_EXPECT_EQ(test, f->wifi->pm_failed, wake_failed);
	KUNIT_EXPECT_FALSE(test, f->c->recover_deferred);
}

static void centauri_suspend_after_restart_limit_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);

	f->wifi->configured = true;
	f->bar[2] = 3;
	f->bar[3] = 2;

	/* The restart limit is reached: every later sleep works, not only the first. */
	f->c->recover_gave_up = true;
	centauri_expect_stopped_sleep(test, f);
	centauri_expect_stopped_sleep(test, f);

	/* Alpha still in its running stage, but it no longer takes commands. */
	f->bar[2] = 2;
	put_unaligned_le16(1, f->context + 2);
	centauri_expect_stopped_sleep(test, f);

	/* No warm reset described: the first stop is already final. */
	f->c->recover_gave_up = false;
	f->c->warm_reset = false;
	f->bar[2] = 3;
	put_unaligned_le16(0, f->context + 2);
	centauri_expect_stopped_sleep(test, f);
}

/*
 * A failed wake leaves its requests noted as sent. No later wake repeats them for a firmware that
 * stays stopped, even if Alpha's registers and command ring look as if it was running.
 */
static void centauri_suspend_after_failed_wake_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	unsigned int i;

	f->wifi->configured = true;
	f->wifi->host_sleep_sent = true;
	f->wifi->transport_sleep_sent = true;
	f->wifi->transport_paused = true;
	f->bar[2] = 0;
	f->bar[3] = 2;
	f->c->recover_gave_up = true;
	KUNIT_ASSERT_NE(test, centauri_wifi_resume(f->c), 0);
	KUNIT_ASSERT_TRUE(test, f->wifi->pm_failed);
	KUNIT_ASSERT_TRUE(test, f->wifi->transport_sleep_sent);
	KUNIT_ASSERT_TRUE(test, f->wifi->host_sleep_sent);

	f->bar[2] = 2;
	f->bar[0x1024 / 4] = 0xa5;
	for (i = 0; i < 2; i++) {
		centauri_expect_stopped_sleep(test, f);
		KUNIT_EXPECT_TRUE(test, f->wifi->pm_failed);
		KUNIT_EXPECT_TRUE(test, f->wifi->transport_paused);
		/* Neither an ACIPC request nor a command. */
		KUNIT_EXPECT_EQ(test, f->bar[0x1024 / 4], 0xa5U);
		KUNIT_EXPECT_EQ(test, f->wifi->sequence, 0);
	}
}

struct centauri_test_blocker {
	struct work_struct work;
	struct completion go;
};

static void centauri_test_block(struct work_struct *work)
{
	wait_for_completion(&container_of(work, struct centauri_test_blocker, work)->go);
}

static unsigned int centauri_test_connect_timeouts;

static void centauri_test_connect_timeout(struct centauri_wifi *wifi)
{
	centauri_test_connect_timeouts++;
}

/* A join still queued for the stopped firmware is called off, and cfg80211 is told. */
static void centauri_suspend_stopped_connect_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;
	struct centauri_test_blocker *blocker;
	struct workqueue_struct *wq;

	blocker = kunit_kzalloc(test, sizeof(*blocker), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, blocker);
	INIT_WORK(&blocker->work, centauri_test_block);
	init_completion(&blocker->go);
	wq = alloc_ordered_workqueue("centauri-test", 0);
	KUNIT_ASSERT_NOT_NULL(test, wq);
	kunit_activate_static_stub(test, report_connect_timeout, centauri_test_connect_timeout);
	centauri_test_connect_timeouts = 0;

	wifi->configured = true;
	f->bar[2] = 3;
	f->c->recover_gave_up = true;
	wifi->connecting = true;
	memset(wifi->connect_payload, 0xa5, sizeof(wifi->connect_payload));
	queue_work(wq, &blocker->work);
	queue_work(wq, &wifi->connect_work);

	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), 0);
	KUNIT_EXPECT_FALSE(test, work_pending(&wifi->connect_work));
	KUNIT_EXPECT_TRUE(test, wifi->connect_abort);
	KUNIT_EXPECT_FALSE(test, wifi->connecting);
	KUNIT_EXPECT_EQ(test, centauri_test_connect_timeouts, 1U);
	KUNIT_EXPECT_NULL(test, memchr_inv(wifi->connect_payload, 0,
					   sizeof(wifi->connect_payload)));

	cancel_work_sync(&wifi->connect_work);
	complete(&blocker->go);
	destroy_workqueue(wq);
}

static void centauri_suspend_host_power_fail_unwind_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);

	f->wifi->configured = true;
	f->bar[2] = 2;
	f->bar[3] = 2;
	/* Command ring full: alpha_host_power(true) returns -ENOSPC immediately. */
	put_unaligned_le16(1, f->context + 2);

	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -ENOSPC);
	KUNIT_EXPECT_FALSE(test, f->wifi->host_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_paused);
	KUNIT_EXPECT_FALSE(test, f->wifi->pm_failed);
	KUNIT_EXPECT_TRUE(test, f->c->recover_deferred);
	KUNIT_EXPECT_TRUE(test, centauri_wifi_stalled(f->c));
}

#ifdef CONFIG_PM
static void centauri_wowlan_preflight_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;

	mutex_lock(&wifi->lock);
	wifi->connected = true;
	f->bar[2] = 2;
	f->bar[3] = 2;
	KUNIT_EXPECT_FALSE(test, wowlan_can_arm(wifi));
	wifi->configured = true;
	KUNIT_EXPECT_TRUE(test, wowlan_can_arm(wifi));

	wifi->pm_failed = true;
	KUNIT_EXPECT_FALSE(test, wowlan_can_arm(wifi));
	wifi->pm_failed = false;
	wifi->disconnect_pending = true;
	KUNIT_EXPECT_FALSE(test, wowlan_can_arm(wifi));
	wifi->disconnect_pending = false;
	wifi->disconnect_event = true;
	KUNIT_EXPECT_FALSE(test, wowlan_can_arm(wifi));
	wifi->disconnect_event = false;
	f->bar[3] = 0;
	KUNIT_EXPECT_FALSE(test, wowlan_can_arm(wifi));
	mutex_unlock(&wifi->lock);
}

static void centauri_wowlan_abort_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;

	/* Keep the ring full and suppress link polling on the fake device. */
	put_unaligned_le16(1, f->context + 2);
	disable_delayed_work_sync(&wifi->link_work);
	wifi->configured = true;
	wifi->connected = true;
	f->bar[2] = 2;
	f->bar[3] = 2;

	/* An unarmed station cannot suspend while connected. */
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EBUSY);

	/* Link loss can arrive between cfg80211 and device suspend. */
	wifi->wowlan_armed = true;
	wifi->disconnect_event = true;
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EBUSY);
	KUNIT_EXPECT_FALSE(test, wifi->wowlan_armed);
	KUNIT_EXPECT_FALSE(test, wifi->wowlan_sleep);

	/* A healthy, armed link reaches the full ring and must unwind. */
	wifi->disconnect_event = false;
	wifi->wowlan_armed = true;
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -ENOSPC);
	KUNIT_EXPECT_FALSE(test, wifi->wowlan_armed);
	KUNIT_EXPECT_FALSE(test, wifi->wowlan_sleep);
	KUNIT_EXPECT_FALSE(test, wifi->transport_paused);
	KUNIT_EXPECT_TRUE(test, f->c->recover_deferred);
}

static void centauri_wowlan_wakeup_decode_test(struct kunit *test)
{
	struct cfg80211_wowlan_wakeup wakeup;
	const char *reason = NULL;
	u8 reply[12] = {};

	/* Packet wake (type=1, value=1). */
	put_unaligned_le32(1, reply);
	put_unaligned_le32(1, reply + 4);
	KUNIT_EXPECT_TRUE(test, wow_decode_wakeup_reason(reply, sizeof(reply),
							 &wakeup, &reason));
	KUNIT_EXPECT_FALSE(test, wakeup.disconnect);
	KUNIT_EXPECT_EQ(test, wakeup.pattern_idx, -1);
	KUNIT_EXPECT_STREQ(test, reason, "packet");

	/* Unicast packet wake (type=1, value=0). */
	put_unaligned_le32(0, reply + 4);
	KUNIT_EXPECT_TRUE(test, wow_decode_wakeup_reason(reply, sizeof(reply),
							 &wakeup, &reason));
	KUNIT_EXPECT_STREQ(test, reason, "unicast-packet");

	/* Firmware connection-loss event (type=2, value=3). */
	put_unaligned_le32(2, reply);
	put_unaligned_le32(3, reply + 4);
	KUNIT_EXPECT_TRUE(test, wow_decode_wakeup_reason(reply, sizeof(reply),
							 &wakeup, &reason));
	KUNIT_EXPECT_TRUE(test, wakeup.disconnect);
	KUNIT_EXPECT_STREQ(test, reason, "connection-loss");

	/* Short reply reports no wakeup. */
	KUNIT_EXPECT_FALSE(test, wow_decode_wakeup_reason(reply, 4,
							  &wakeup, &reason));
}

static void centauri_wowlan_s2idle_msi_gate_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);

	/* Without IPC / MSI vectors, s2idle WoWLAN must not claim wake capability. */
	KUNIT_EXPECT_FALSE(test, centauri_alpha_has_msi(f->c));
	KUNIT_EXPECT_EQ(test, centauri_alpha_set_irq_wake(f->c, true), -ENODEV);
	KUNIT_EXPECT_FALSE(test, f->c->wowlan_irq_wake);
	KUNIT_EXPECT_FALSE(test, centauri_wifi_wowlan_sleeping(f->c));
	/* With power/wakeup disabled on the control device, WoWLAN is refused. */
	KUNIT_EXPECT_FALSE(test, wowlan_sleep_supported(f->wifi));
}

static bool event_list_contains(const u8 *events, size_t count, u8 id)
{
	size_t i;

	for (i = 0; i < count; i++)
		if (events[i] == id)
			return true;
	return false;
}

static void centauri_wowlan_trigger_events_test(struct kunit *test)
{
	struct cfg80211_wowlan any = { .any = true };
	struct cfg80211_wowlan disc = { .disconnect = true };
	struct cfg80211_wowlan none = {};
	const u8 *events;
	size_t count = 0;

	KUNIT_EXPECT_EQ(test, wowlan_select_trigger(NULL), CEN_WOWLAN_NONE);
	KUNIT_EXPECT_EQ(test, wowlan_select_trigger(&none), CEN_WOWLAN_NONE);
	KUNIT_EXPECT_EQ(test, wowlan_select_trigger(&disc), CEN_WOWLAN_DISCONNECT);
	KUNIT_EXPECT_EQ(test, wowlan_select_trigger(&any), CEN_WOWLAN_ANY);

	/* Unassociated sleep omits disconnect and keepalive/service wake events. */
	events = alpha_host_sleep_events(CEN_WOWLAN_NONE, &count);
	KUNIT_EXPECT_EQ(test, count, 9U);
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 3));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 4));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 79));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 83));

	/* Disconnect-only includes connection-loss/disconnect, excludes 33/79/83. */
	events = alpha_host_sleep_events(CEN_WOWLAN_DISCONNECT, &count);
	KUNIT_EXPECT_EQ(test, count, 11U);
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 3));
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 4));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 33));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 79));
	KUNIT_EXPECT_FALSE(test, event_list_contains(events, count, 83));

	/* Any includes disconnect plus scan-quota, keepalive, and service wake. */
	events = alpha_host_sleep_events(CEN_WOWLAN_ANY, &count);
	KUNIT_EXPECT_EQ(test, count, 14U);
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 3));
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 4));
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 33));
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 79));
	KUNIT_EXPECT_TRUE(test, event_list_contains(events, count, 83));
}

static void centauri_pm_fixture_vfree(void *data)
{
	vfree(data);
}

static void centauri_wowlan_pending_event_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	u8 *window, *desc;

	window = vzalloc(TR_BASE + 3 * RING_SPAN);
	KUNIT_ASSERT_NOT_NULL(test, window);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  centauri_pm_fixture_vfree,
						  window), 0);
	f->wifi->a.window = window;

	/* Clean rings and no latched disconnect report nothing pending. */
	KUNIT_EXPECT_FALSE(test, centauri_wifi_wowlan_event_pending(f->c));

	/* Disconnect latched during host_power() is caught immediately. */
	f->wifi->disconnect_event = true;
	KUNIT_EXPECT_TRUE(test, centauri_wifi_wowlan_event_pending(f->c));
	f->wifi->disconnect_event = false;

	/* Unread completion on ring 3 (event ring) is caught before s2idle. */
	f->wifi->rx_next[3] = 5;
	desc = window + TR_BASE + 2 * RING_SPAN + 5 * 16;
	desc[15] = 4;
	KUNIT_EXPECT_TRUE(test, centauri_wifi_wowlan_event_pending(f->c));
	desc[15] = 0;
	KUNIT_EXPECT_FALSE(test, centauri_wifi_wowlan_event_pending(f->c));

	/* Unread completion on ring 2 (control ring) is also caught. */
	f->wifi->rx_next[2] = 2;
	desc = window + TR_BASE + RING_SPAN + 2 * 16;
	desc[15] = 4;
	KUNIT_EXPECT_TRUE(test, centauri_wifi_wowlan_event_pending(f->c));
}

/* Consumed slots are posted up to the firmware's tail, never past it. */
static void centauri_refill_tail_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;
	const unsigned int ring = 3;
	u16 last = ring_size[ring] - 1;
	u8 *window;

	window = vzalloc(rx_buffer[ring] + ring_size[ring] * BUFFER_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, window);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  centauri_pm_fixture_vfree,
						  window), 0);
	wifi->a.window = window;
	wifi->a.index[1] = 0;
	wifi->a.index[3] = 32;
	index_write(wifi, 1, ring, 0);

	/* Rings that were never used post nothing. */
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));

	/* Three slots consumed, none released yet: all wait. */
	wifi->rx_head[ring] = last;
	wifi->rx_next[ring] = 3;
	wifi->rx_seen[ring] = 3;
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], last);

	/* Two released: the head wraps and stops one short of the tail. */
	index_write(wifi, 1, ring, 2);
	KUNIT_EXPECT_TRUE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], 1);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, ring), 1);

	/* A tail ahead of the host: every consumed slot is posted. */
	index_write(wifi, 1, ring, 5);
	KUNIT_EXPECT_TRUE(test, refill_receive(wifi, ring));
	KUNIT_EXPECT_EQ(test, wifi->rx_head[ring], 2);
	KUNIT_EXPECT_FALSE(test, refill_receive(wifi, ring));
}
#endif

static void centauri_suspend_transport_posted_timeout_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	bool posted = true;

	f->wifi->configured = true;
	f->bar[2] = 2;
	f->bar[3] = 0;

	/* Pre-post IPC stage failure leaves posted false and does not write BAR. */
	mutex_lock(&f->wifi->lock);
	KUNIT_EXPECT_EQ(test, alpha_transport_state(f->wifi, true, &posted), -EIO);
	KUNIT_EXPECT_FALSE(test, posted);
	KUNIT_EXPECT_EQ(test, f->bar[0x1024 / 4], 0U);

	/*
	 * Healthy Alpha/IPC with no sleep ack posts 3, times out with posted=true,
	 * and alpha_resume_locked() writes the inverse wake (0) before unpausing.
	 */
	f->bar[3] = 2;
	f->wifi->transport_paused = true;
	KUNIT_EXPECT_EQ(test, alpha_transport_state(f->wifi, true, &posted),
			-ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, posted);
	KUNIT_EXPECT_EQ(test, f->bar[0x1024 / 4], 3U);

	f->wifi->transport_sleep_sent = true;
	KUNIT_EXPECT_EQ(test, alpha_resume_locked(f->wifi), 0);
	mutex_unlock(&f->wifi->lock);

	KUNIT_EXPECT_EQ(test, f->bar[0x1024 / 4], 0U);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_sleep_sent);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_paused);
}

static void centauri_resume_failure_recovery_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);

	f->wifi->configured = true;
	f->wifi->transport_paused = true;
	f->wifi->host_sleep_sent = true;
	f->wifi->transport_sleep_sent = true;
	f->bar[2] = 0;
	f->bar[3] = 0;

	/* Cleanly sleeping transport is not treated as stalled yet. */
	KUNIT_EXPECT_FALSE(test, centauri_wifi_stalled(f->c));

	/* Failed wake fences rings, marks pm_failed, and arms recovery. */
	KUNIT_EXPECT_EQ(test, centauri_wifi_resume(f->c), -EIO);
	KUNIT_EXPECT_TRUE(test, f->wifi->transport_paused);
	KUNIT_EXPECT_TRUE(test, f->wifi->pm_failed);
	KUNIT_EXPECT_TRUE(test, f->c->recover_deferred);
	KUNIT_EXPECT_TRUE(test, centauri_wifi_stalled(f->c));
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EBUSY);

	WRITE_ONCE(f->wifi->stopping, true);
	KUNIT_EXPECT_FALSE(test, centauri_wifi_stalled(f->c));
}

struct centauri_test_scan_state {
	struct centauri_wifi *wifi;
	struct completion started;
	bool aborted;
};

static struct centauri_test_scan_state *centauri_test_scan_ctx;

static void centauri_test_scan_worker(struct work_struct *work)
{
	struct centauri_test_scan_state *st = centauri_test_scan_ctx;
	unsigned long deadline = jiffies + msecs_to_jiffies(2000);

	complete(&st->started);
	while (!READ_ONCE(st->wifi->scan_abort) && time_before(jiffies, deadline))
		usleep_range(500, 1000);
	mutex_lock(&st->wifi->lock);
	st->aborted = READ_ONCE(st->wifi->scan_abort);
	st->wifi->scan_request = NULL;
	mutex_unlock(&st->wifi->lock);
}

static void centauri_suspend_cancels_active_scan_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_test_scan_state st = {
		.wifi = f->wifi,
	};
	struct cfg80211_scan_request dummy_req = {};

	init_completion(&st.started);
	centauri_test_scan_ctx = &st;
	INIT_WORK(&f->wifi->scan_work, centauri_test_scan_worker);
	f->wifi->configured = true;
	f->wifi->scan_request = &dummy_req;
	f->bar[2] = 0;
	f->bar[3] = 2;

	schedule_work(&f->wifi->scan_work);
	KUNIT_ASSERT_NE(test,
			wait_for_completion_timeout(&st.started, msecs_to_jiffies(2000)),
			0UL);

	/* Suspend aborts the scan and proceeds to the stage check (-EIO, not -EBUSY). */
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f->c), -EIO);
	WRITE_ONCE(f->wifi->scan_abort, true);
	cancel_work_sync(&f->wifi->scan_work);
	centauri_test_scan_ctx = NULL;

	KUNIT_EXPECT_TRUE(test, st.aborted);
	KUNIT_EXPECT_NULL(test, f->wifi->scan_request);
	KUNIT_EXPECT_FALSE(test, f->wifi->transport_paused);
}

static void centauri_connect_roam_state_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct wiphy *wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	static const u8 prev_bssid[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.prev_bssid = prev_bssid,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};
	bool leave = false;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	mutex_init(&wifi->lock);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;

	/* Ordinary connect while connected still returns -EALREADY. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  false, false, false, &leave),
			-EALREADY);
	KUNIT_EXPECT_FALSE(test, leave);

	/* Roam (prev_bssid) while connected leaves the old AP first. */
	KUNIT_EXPECT_EQ(test, connect_state_check(false, true, false, true,
						  false, false, true, &leave),
			0);
	KUNIT_EXPECT_TRUE(test, leave);

	/* Roam after an async disconnect cleared connected returns -EBUSY. */
	wifi->configured = true;
	wifi->connected = false;
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);

	/* Failed roam must report cfg80211_disconnected so wdev->connected clears. */
	KUNIT_EXPECT_TRUE(test, connect_needs_disconnect(true,
							 WLAN_STATUS_UNSPECIFIED_FAILURE));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(true,
							  WLAN_STATUS_SUCCESS));
	KUNIT_EXPECT_FALSE(test, connect_needs_disconnect(false,
							  WLAN_STATUS_UNSPECIFIED_FAILURE));
}

struct centauri_mac_fake {
	int stop_ret;
	int cfg_rets[2];
	unsigned int stop_calls;
	unsigned int cfg_calls;
	u8 last_addr[ETH_ALEN];
};

static struct centauri_mac_fake centauri_mac_fake_ctx;

static int centauri_mac_fake_stop(struct centauri_wifi *wifi)
{
	centauri_mac_fake_ctx.stop_calls++;
	return centauri_mac_fake_ctx.stop_ret;
}

static int centauri_mac_fake_configure(struct centauri_wifi *wifi,
				       const u8 *address)
{
	unsigned int idx = centauri_mac_fake_ctx.cfg_calls++;

	memcpy(centauri_mac_fake_ctx.last_addr, address, ETH_ALEN);
	return idx < ARRAY_SIZE(centauri_mac_fake_ctx.cfg_rets) ?
		centauri_mac_fake_ctx.cfg_rets[idx] : -EINVAL;
}

static void centauri_set_mac_state_test(struct kunit *test)
{
	static const u8 old_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	static const u8 new_mac[ETH_ALEN] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct net_device *netdev;
	struct sockaddr addr = { .sa_family = ARPHRD_ETHER };
	int restore;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->lock);
	netdev = alloc_etherdev(sizeof(wifi));
	KUNIT_ASSERT_NOT_NULL(test, netdev);
	*(struct centauri_wifi **)netdev_priv(netdev) = wifi;
	dev_addr_set(netdev, old_mac);
	memcpy(addr.sa_data, new_mac, ETH_ALEN);

	/* Paused transport must reject MAC change without clearing configured. */
	wifi->configured = true;
	wifi->transport_paused = true;
	KUNIT_EXPECT_EQ(test, net_set_mac_address(netdev, &addr), -EBUSY);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	wifi->transport_paused = false;

	/* Firmware refusal on stop leaves station configured; no restore issued. */
	centauri_mac_fake_ctx = (struct centauri_mac_fake) {
		.stop_ret = -EREMOTEIO,
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   centauri_mac_fake_stop,
					   centauri_mac_fake_configure),
			-EREMOTEIO);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.cfg_calls, 0U);

	/* Transport fault on stop clears configured and skips doomed restore. */
	centauri_mac_fake_ctx = (struct centauri_mac_fake) {
		.stop_ret = -EIO,
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   centauri_mac_fake_stop,
					   centauri_mac_fake_configure),
			-EIO);
	KUNIT_EXPECT_FALSE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.cfg_calls, 0U);

	/* Refusal on configure restores old MAC directly without second stop. */
	wifi->configured = true;
	centauri_mac_fake_ctx = (struct centauri_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { -EREMOTEIO, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   centauri_mac_fake_stop,
					   centauri_mac_fake_configure),
			-EREMOTEIO);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.cfg_calls, 2U);
	KUNIT_EXPECT_MEMEQ(test, centauri_mac_fake_ctx.last_addr, old_mac, ETH_ALEN);

	/* Transport fault on configure skips restore and leaves configured false. */
	centauri_mac_fake_ctx = (struct centauri_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { -EIO, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   centauri_mac_fake_stop,
					   centauri_mac_fake_configure),
			-EIO);
	KUNIT_EXPECT_FALSE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.cfg_calls, 1U);

	/* Success stops once, configures new MAC, and keeps configured true. */
	wifi->configured = true;
	centauri_mac_fake_ctx = (struct centauri_mac_fake) {
		.stop_ret = 0,
		.cfg_rets = { 0, 0 },
	};
	KUNIT_EXPECT_EQ(test,
			station_change_mac(wifi, new_mac, old_mac, &restore,
					   centauri_mac_fake_stop,
					   centauri_mac_fake_configure),
			0);
	KUNIT_EXPECT_TRUE(test, wifi->configured);
	KUNIT_EXPECT_EQ(test, restore, 0);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.stop_calls, 1U);
	KUNIT_EXPECT_EQ(test, centauri_mac_fake_ctx.cfg_calls, 1U);
	KUNIT_EXPECT_MEMEQ(test, centauri_mac_fake_ctx.last_addr, new_mac, ETH_ALEN);

	free_netdev(netdev);
}

static void centauri_deauth_request_check_test(struct kunit *test)
{
	static const u8 ap_bssid[ETH_ALEN] = { 0x74, 0xf9, 0x2c, 0x74, 0xf3, 0xde };
	static const u8 other_bssid[ETH_ALEN] = { 0x68, 0xd7, 0x9a, 0x42, 0x95, 0xac };
	struct cfg80211_deauth_request req = {
		.bssid = ap_bssid,
		.reason_code = WLAN_REASON_DEAUTH_LEAVING,
	};

	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req), 0);
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, false, true, ap_bssid, &req), 0);
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, false, false, ap_bssid, &req),
			-ENOTCONN);
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, other_bssid, &req),
			-ENOTCONN);
	KUNIT_EXPECT_EQ(test, deauth_request_check(false, true, false, ap_bssid, &req),
			-ENODEV);
	req.ie_len = 4;
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req),
			-EOPNOTSUPP);
	req.ie_len = 0;
	req.local_state_change = true;
	KUNIT_EXPECT_EQ(test, deauth_request_check(true, true, false, ap_bssid, &req),
			-EOPNOTSUPP);
}

#define CQM_LOW NL80211_CQM_RSSI_THRESHOLD_EVENT_LOW
#define CQM_HIGH NL80211_CQM_RSSI_THRESHOLD_EVENT_HIGH

static void centauri_cqm_rssi_test(struct kunit *test)
{
	s32 last = 0;

	/* No threshold, or no reading: no event. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(0, 4, &last, -80), -1);
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, 0), -1);
	KUNIT_EXPECT_EQ(test, last, 0);

	/* The first reading reports its side of the threshold. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -50), CQM_HIGH);
	KUNIT_EXPECT_EQ(test, last, -50);
	/* Still above, within or past the hysteresis: nothing new below it. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -52), -1);
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -69), -1);
	/* On the threshold: no event. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -70), -1);
	/* Below it, far from the last event: LOW. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -72), CQM_LOW);
	KUNIT_EXPECT_EQ(test, last, -72);
	/* Further down by no more than the hysteresis: no repeat. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -76), -1);
	/* Further down by more than it: LOW again, as mac80211 sends. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -77), CQM_LOW);
	KUNIT_EXPECT_EQ(test, last, -77);
	/* Back above, but within the hysteresis of the last event: none. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 10, &last, -69), -1);
	/* Back above by more than it: HIGH. */
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, 4, &last, -60), CQM_HIGH);
	KUNIT_EXPECT_EQ(test, last, -60);

	/* A huge hysteresis does not wrap. */
	last = -80;
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, U32_MAX, &last, -10), -1);
	KUNIT_EXPECT_EQ(test, cqm_rssi_event(-70, U32_MAX, &last, -100), -1);
}

/* WPA2 with TKIP only: group, one pairwise suite, PSK, capabilities. */
static const u8 rsn_tkip[] = {
	0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x02,
	0x01, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x00,
};

/* WPA element bodies as wpa_supplicant sends them: TKIP, and TKIP group with CCMP. */
static const u8 wpa_tkip[] = {
	0x00, 0x50, 0xf2, 0x01, 0x01, 0x00, 0x00, 0x50, 0xf2, 0x02, 0x01, 0x00,
	0x00, 0x50, 0xf2, 0x02, 0x01, 0x00, 0x00, 0x50, 0xf2, 0x02,
};

static const u8 wpa_mixed[] = {
	0x00, 0x50, 0xf2, 0x01, 0x01, 0x00, 0x00, 0x50, 0xf2, 0x02, 0x01, 0x00,
	0x00, 0x50, 0xf2, 0x04, 0x01, 0x00, 0x00, 0x50, 0xf2, 0x02, 0x0c, 0x00,
};

static void centauri_tkip_test(struct kunit *test)
{
	const u32 tkip = WLAN_CIPHER_SUITE_TKIP, ccmp = WLAN_CIPHER_SUITE_CCMP;
	u8 body[sizeof(wpa_mixed)], selected[sizeof(rsn_tkip)];

	KUNIT_EXPECT_EQ(test, firmware_pairwise_cipher(tkip), CONNECT_CIPHER_TKIP);
	KUNIT_EXPECT_TRUE(test, cipher_pair_supported(tkip, tkip, WLAN_AKM_SUITE_PSK));
	KUNIT_EXPECT_TRUE(test, cipher_pair_supported(ccmp, tkip, WLAN_AKM_SUITE_PSK));
	/* No TKIP pairwise key with a stronger group key, SAE or the SHA-256 PSK. */
	KUNIT_EXPECT_FALSE(test, cipher_pair_supported(tkip, ccmp, WLAN_AKM_SUITE_PSK));
	KUNIT_EXPECT_FALSE(test, cipher_pair_supported(tkip, tkip, WLAN_AKM_SUITE_SAE));
	KUNIT_EXPECT_FALSE(test, cipher_pair_supported(tkip, tkip, WLAN_AKM_SUITE_PSK_SHA256));
	KUNIT_EXPECT_FALSE(test, cipher_pair_supported(ccmp, tkip, WLAN_AKM_SUITE_SAE));

	/* WPA2 with a TKIP pairwise key goes to the firmware unchanged. */
	KUNIT_EXPECT_EQ(test, select_rsn(rsn_tkip, sizeof(rsn_tkip), WLAN_AKM_SUITE_PSK,
					 tkip, tkip, selected), (int)sizeof(rsn_tkip));
	KUNIT_EXPECT_MEMEQ(test, selected, rsn_tkip, sizeof(rsn_tkip));
	KUNIT_EXPECT_EQ(test, select_rsn(rsn_tkip, sizeof(rsn_tkip), WLAN_AKM_SUITE_SAE,
					 tkip, tkip, selected), -EOPNOTSUPP);

	/* WPA (version 1) elements. */
	KUNIT_EXPECT_EQ(test, check_wpa(wpa_tkip, sizeof(wpa_tkip), tkip, tkip), 0);
	KUNIT_EXPECT_EQ(test, check_wpa(wpa_mixed, sizeof(wpa_mixed), ccmp, tkip), 0);
	KUNIT_EXPECT_EQ(test, check_wpa(wpa_tkip, sizeof(wpa_tkip), ccmp, tkip), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, check_wpa(wpa_mixed, sizeof(wpa_mixed), ccmp, ccmp), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, check_wpa(wpa_tkip, sizeof(wpa_tkip) - 1, tkip, tkip), -EINVAL);
	memcpy(body, wpa_tkip, sizeof(wpa_tkip));
	body[3] = 0x04;
	KUNIT_EXPECT_EQ(test, check_wpa(body, sizeof(wpa_tkip), tkip, tkip), -EINVAL);
	memcpy(body, wpa_tkip, sizeof(wpa_tkip));
	body[21] = 0x01;
	KUNIT_EXPECT_EQ(test, check_wpa(body, sizeof(wpa_tkip), tkip, tkip), -EOPNOTSUPP);
	memcpy(body, wpa_tkip, sizeof(wpa_tkip));
	body[10] = 0x02;
	KUNIT_EXPECT_EQ(test, check_wpa(body, sizeof(wpa_tkip), tkip, tkip), -EOPNOTSUPP);
}

static void centauri_mic_failure_key_test(struct kunit *test)
{
	const u32 tkip = WLAN_CIPHER_SUITE_TKIP, ccmp = WLAN_CIPHER_SUITE_CCMP;

	KUNIT_EXPECT_EQ(test, mic_failure_key(tkip, tkip), NL80211_KEYTYPE_PAIRWISE);
	KUNIT_EXPECT_EQ(test, mic_failure_key(ccmp, tkip), NL80211_KEYTYPE_GROUP);
	/* No TKIP key: nothing to report. */
	KUNIT_EXPECT_EQ(test, mic_failure_key(ccmp, ccmp), -1);
	KUNIT_EXPECT_EQ(test, mic_failure_key(0, 0), -1);
}

static void centauri_eht_caps_test(struct kunit *test)
{
	struct ieee80211_he_cap_elem he = {};
	struct ieee80211_sta_eht_cap base = {};
	struct ieee80211_sband_iftype_data data = {};
	u8 elem[3 + sizeof(struct ieee80211_eht_cap_elem_fixed) + 9] = {};
	struct ieee80211_eht_cap_elem_fixed *fixed = (void *)(elem + 3);
	u8 *map = elem + 3 + sizeof(*fixed);

	/* 80 + 160 MHz HE with 320 MHz EHT element -> 9-byte MCS map. */
	he.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G |
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G |
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
	elem[0] = WLAN_EID_EXTENSION;
	elem[1] = 1 + sizeof(*fixed) + 9;
	elem[2] = WLAN_EID_EXT_EHT_CAPABILITY;
	fixed->mac_cap_info[0] = IEEE80211_EHT_MAC_CAP0_MAX_MPDU_LEN_MASK;
	fixed->phy_cap_info[0] = IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ;
	fixed->phy_cap_info[6] = IEEE80211_EHT_PHY_CAP6_EHT_DUP_6GHZ_SUPP |
				 IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_160MHZ |
				 IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_320MHZ;
	memset(map, 0x22, 9);

	KUNIT_EXPECT_EQ(test, centauri_eht_caps_from_elem(&he, elem, &base), 9U);
	KUNIT_EXPECT_TRUE(test, base.has_eht);

	/* 6 GHz band keeps 160 MHz and 6 GHz dup, strips 320 MHz and max MPDU. */
	data.he_cap.he_cap_elem = he;
	data.he_cap.he_cap_elem.phy_cap_info[0] &=
		~IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G;
	centauri_eht_band_caps(&data, &base, 9, 2);
	KUNIT_EXPECT_TRUE(test, data.eht_cap.has_eht);
	KUNIT_EXPECT_EQ(test,
			data.eht_cap.eht_cap_elem.phy_cap_info[0] &
				IEEE80211_EHT_PHY_CAP0_320MHZ_IN_6GHZ,
			0);
	KUNIT_EXPECT_NE(test,
			data.eht_cap.eht_cap_elem.phy_cap_info[6] &
				IEEE80211_EHT_PHY_CAP6_EHT_DUP_6GHZ_SUPP,
			0);
	KUNIT_EXPECT_EQ(test,
			data.eht_cap.eht_cap_elem.mac_cap_info[0] &
				IEEE80211_EHT_MAC_CAP0_MAX_MPDU_LEN_MASK,
			0);
	/* 320 MHz MCS bytes (offset 6..8) cleared after stripping 320 MHz. */
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_mcs_nss_supp.bw._320.rx_tx_mcs9_max_nss, 0);

	/* 2.4 GHz keeps max MPDU, strips 6 GHz dup and 160 MHz. */
	memset(&data, 0, sizeof(data));
	data.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_IN_2G;
	centauri_eht_band_caps(&data, &base, 9, 0);
	KUNIT_EXPECT_TRUE(test, data.eht_cap.has_eht);
	KUNIT_EXPECT_NE(test,
			data.eht_cap.eht_cap_elem.mac_cap_info[0] &
				IEEE80211_EHT_MAC_CAP0_MAX_MPDU_LEN_MASK,
			0);
	KUNIT_EXPECT_EQ(test,
			data.eht_cap.eht_cap_elem.phy_cap_info[6] &
				(IEEE80211_EHT_PHY_CAP6_EHT_DUP_6GHZ_SUPP |
				 IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_160MHZ),
			0);

	/* Truncated element is rejected. */
	elem[1]--;
	KUNIT_EXPECT_EQ(test, centauri_eht_caps_from_elem(&he, elem, &base), 0U);
}

static void centauri_eht_band_caps_test(struct kunit *test)
{
	const u8 bits160[4] = {
		[1] = IEEE80211_EHT_PHY_CAP1_BEAMFORMEE_SS_160MHZ_MASK,
		[2] = IEEE80211_EHT_PHY_CAP2_SOUNDING_DIM_160MHZ_MASK,
		[3] = IEEE80211_EHT_PHY_CAP7_NON_OFDMA_UL_MU_MIMO_160MHZ |
		      IEEE80211_EHT_PHY_CAP7_MU_BEAMFORMER_160MHZ,
	};
	struct ieee80211_sband_iftype_data data = {};
	struct ieee80211_sta_eht_cap base = {};
	u8 *phy = data.eht_cap.eht_cap_elem.phy_cap_info;

	/* A 160 MHz-capable base with its 80 and 160 MHz maps (6 bytes). */
	base.has_eht = true;
	base.eht_cap_elem.mac_cap_info[0] = IEEE80211_EHT_MAC_CAP0_MAX_MPDU_LEN_MASK;
	base.eht_cap_elem.phy_cap_info[1] = bits160[1];
	base.eht_cap_elem.phy_cap_info[2] = bits160[2];
	base.eht_cap_elem.phy_cap_info[6] = IEEE80211_EHT_PHY_CAP6_EHT_DUP_6GHZ_SUPP |
					    IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_160MHZ;
	base.eht_cap_elem.phy_cap_info[7] = bits160[3];
	memset(&base.eht_mcs_nss_supp, 0x22, 6);

	/* 5 GHz with 160 MHz: keeps the 160 MHz bits, drops 6 GHz dup and max MPDU. */
	data.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G |
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
	centauri_eht_band_caps(&data, &base, 6, 1);
	KUNIT_EXPECT_TRUE(test, data.eht_cap.has_eht);
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_cap_elem.mac_cap_info[0], 0);
	KUNIT_EXPECT_EQ(test, phy[1], bits160[1]);
	KUNIT_EXPECT_EQ(test, phy[2], bits160[2]);
	KUNIT_EXPECT_EQ(test, phy[6], IEEE80211_EHT_PHY_CAP6_MCS15_SUPP_160MHZ);
	KUNIT_EXPECT_EQ(test, phy[7], bits160[3]);
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_mcs_nss_supp.bw._160.rx_tx_mcs9_max_nss, 0x22);

	/* 5 GHz without 160 MHz: the 160 MHz bits and map go, the 80 MHz map stays. */
	memset(&data, 0, sizeof(data));
	data.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G;
	centauri_eht_band_caps(&data, &base, 6, 1);
	KUNIT_EXPECT_TRUE(test, data.eht_cap.has_eht);
	KUNIT_EXPECT_EQ(test, phy[1], 0);
	KUNIT_EXPECT_EQ(test, phy[2], 0);
	KUNIT_EXPECT_EQ(test, phy[6], 0);
	KUNIT_EXPECT_EQ(test, phy[7], 0);
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_mcs_nss_supp.bw._80.rx_tx_mcs9_max_nss, 0x22);
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_mcs_nss_supp.bw._160.rx_tx_mcs9_max_nss, 0);

	/* A map as wide as the base's is kept whole. */
	memset(&data, 0, sizeof(data));
	data.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G;
	centauri_eht_band_caps(&data, &base, 3, 1);
	KUNIT_EXPECT_TRUE(test, data.eht_cap.has_eht);
	KUNIT_EXPECT_EQ(test, data.eht_cap.eht_mcs_nss_supp.bw._80.rx_tx_mcs13_max_nss, 0x22);

	/* A 20 MHz-only band against a wider map's layout gets no EHT. */
	memset(&data, 0, sizeof(data));
	centauri_eht_band_caps(&data, &base, 6, 0);
	KUNIT_EXPECT_FALSE(test, data.eht_cap.has_eht);

	/* A band wider than the element's map gets no EHT. */
	memset(&data, 0, sizeof(data));
	data.he_cap.he_cap_elem.phy_cap_info[0] =
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_40MHZ_80MHZ_IN_5G |
		IEEE80211_HE_PHY_CAP0_CHANNEL_WIDTH_SET_160MHZ_IN_5G;
	centauri_eht_band_caps(&data, &base, 3, 1);
	KUNIT_EXPECT_FALSE(test, data.eht_cap.has_eht);
}

/* Put a received station frame of 64 bytes in @slot of completion ring 15. */
static void centauri_test_rx_completion(struct centauri_wifi *wifi, u16 slot,
					u16 cookie)
{
	u8 *entry = wifi->a.window + 0x240000 + slot * 32;

	memset(entry, 0, 32);
	put_unaligned_le32(12 << 16, entry);
	put_unaligned_le32(cookie | 64 << 16, entry + 4);
	put_unaligned_le32(BIT(7), entry + 12);
}

static struct centauri_wifi *centauri_test_data_alloc(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;
	unsigned int i;

	wifi->a.window = vzalloc(CEN_ALPHA_WINDOW_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, wifi->a.window);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  centauri_pm_fixture_vfree,
						  wifi->a.window), 0);
	for (i = 0; i < ARRAY_SIZE(wifi->a.index); i++)
		wifi->a.index[i] = i * SZ_1K;
	skb_queue_head_init(&wifi->rx_gro_queue);
	skb_queue_head_init(&wifi->data_tx_queue);
	/* Every buffer but one is posted, as after the ring is opened. */
	index_write(wifi, 3, 12, DATA_RX_SLOTS - 1);
	return wifi;
}

/*
 * These debugfs files are there until the N1's restart has taken Wi-Fi down. Behind a port that
 * its host has given up they don't read the chip: there is no BAR here.
 */
static void centauri_data_status_given_up_port_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	struct pci_dev *pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	struct file *file = kunit_kzalloc(test, sizeof(*file), GFP_KERNEL);
	loff_t pos = 0;

	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, file);
	pdev->error_state = pci_channel_io_perm_failure;
	wifi->control->pdev = pdev;
	wifi->a.bar = NULL;
	file->private_data = wifi;

	KUNIT_EXPECT_EQ(test, data_status_read(file, NULL, 0, &pos), 0);
	mutex_lock(&wifi->lock);
	KUNIT_EXPECT_EQ(test, data_probe_locked(wifi, 76, false), -EIO);
	mutex_unlock(&wifi->lock);
}

/* Frames past the queue limit are dropped, and their buffers still go back. */
static void centauri_rx_queue_limit_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	u16 post = DATA_RX_SLOTS - 1;
	unsigned int processed = 0, i;
	struct sk_buff_head frames;
	bool reposted = false;

	__skb_queue_head_init(&frames);
	wifi->connected = true;
	set_bit(__LINK_STATE_START, &wifi->netdev->state);
	for (i = 0; i < DATA_RX_QUEUE_LIMIT - 1; i++) {
		struct sk_buff *skb = alloc_skb(0, GFP_KERNEL);

		if (!skb)
			break;
		skb_queue_tail(&wifi->rx_gro_queue, skb);
	}
	KUNIT_EXPECT_EQ(test, i, DATA_RX_QUEUE_LIMIT - 1);

	for (i = 0; i < 3; i++)
		centauri_test_rx_completion(wifi, i, i + 1);
	index_write(wifi, 0, 207, 3);
	index_write(wifi, 1, 12, 3);
	KUNIT_EXPECT_TRUE(test, drain_rx_ring(wifi, 207, 0x240000, 12, 0x520000,
					      DATA_RX_BUFFER, &post, &processed,
					      &reposted, &frames));

	KUNIT_EXPECT_EQ(test, skb_queue_len(&frames), 1);
	KUNIT_EXPECT_EQ(test, wifi->netdev->stats.rx_dropped, 2);
	KUNIT_EXPECT_TRUE(test, reposted);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_reposted, 3);
	KUNIT_EXPECT_EQ(test, post, 2);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), 3);

	clear_bit(__LINK_STATE_START, &wifi->netdev->state);
	__skb_queue_purge(&frames);
	skb_queue_purge(&wifi->rx_gro_queue);
}

static void ps_test_noop(struct work_struct *work)
{
}

static void centauri_ps_window_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->lock);
	spin_lock_init(&wifi->ps_tx_lock);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_test_noop);

	/* Power save off: traffic bursts do not request a hold. */
	ps_note(wifi, &wifi->ps_tx, PS_BUSY_FRAMES, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);

	/* Power save on: one lone unicast TX does not trigger a hold. */
	wifi->ps_user = true;
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);

	/* A unicast RX reply within PS_WINDOW starts an interactive exchange hold. */
	ps_note(wifi, &wifi->ps_rx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_EXCHANGE);
	cancel_delayed_work_sync(&wifi->ps_work);

	/* Reaching PS_BUSY_FRAMES upgrades a pending exchange to a burst. */
	ps_note(wifi, &wifi->ps_tx, PS_BUSY_FRAMES - 1, false);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_BURST | PS_EXCHANGE);
	KUNIT_EXPECT_EQ(test, wifi->ps_tx.frames, 0U);
	cancel_delayed_work_sync(&wifi->ps_work);

	/* Invalidation bumps generation, zeros windows, and clears pending activity. */
	wifi->ps_rx.frames = 10;
	wifi->ps_tx.frames = 20;
	mutex_lock(&wifi->lock);
	ps_invalidate(wifi);
	mutex_unlock(&wifi->lock);
	KUNIT_EXPECT_EQ(test, wifi->ps_gen, 1U);
	KUNIT_EXPECT_EQ(test, wifi->ps_rx.frames, 0U);
	KUNIT_EXPECT_EQ(test, wifi->ps_tx.frames, 0U);
	KUNIT_EXPECT_EQ(test, wifi->ps_rx.last_unicast, 0UL);
	KUNIT_EXPECT_EQ(test, wifi->ps_tx.last_unicast, 0UL);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);

	/* Two back-to-back unicast TX within PS_WINDOW wake before the first reply arrives. */
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
	ps_note(wifi, &wifi->ps_tx, 1, true);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), PS_EXCHANGE);
	cancel_delayed_work_sync(&wifi->ps_work);
}

/* The light traffic of a desktop at rest lets a hold end, a transfer keeps it. */
static void centauri_ps_idle_rate_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	unsigned long until;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	wifi->netdev = kunit_kzalloc(test, sizeof(*wifi->netdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wifi->netdev);
	mutex_init(&wifi->lock);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_test_noop);
	wifi->configured = true;
	wifi->connected = true;
	wifi->ps_user = true;
	wifi->ps_suppressed = true;
	wifi->ps_hold.long_hold = true;

	/* 60 frames a second: the long hold deadline is not extended. */
	until = jiffies + PS_IDLE_TIME - PS_SAMPLE;
	wifi->ps_hold.until = until;
	wifi->ps_hold.sampled_at = jiffies - PS_SAMPLE;
	wifi->netdev->stats.rx_packets = 20;
	wifi->netdev->stats.tx_packets = 10;
	ps_worker(&wifi->ps_work.work);
	cancel_delayed_work_sync(&wifi->ps_work);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.until, until);
	KUNIT_EXPECT_EQ(test, wifi->ps_hold.frames, 30UL);
	KUNIT_EXPECT_TRUE(test, wifi->ps_suppressed);

	/* A transfer renews it. */
	wifi->ps_hold.sampled_at = jiffies - PS_SAMPLE;
	wifi->netdev->stats.rx_packets += PS_IDLE_FRAMES;
	ps_worker(&wifi->ps_work.work);
	cancel_delayed_work_sync(&wifi->ps_work);
	KUNIT_EXPECT_NE(test, wifi->ps_hold.until, until);
	KUNIT_EXPECT_TRUE(test, wifi->ps_suppressed);
}

/* Teardown: nothing arms ps_work, and a late run leaves the netdev alone. */
static void centauri_ps_stopping_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	mutex_init(&wifi->lock);
	spin_lock_init(&wifi->ps_tx_lock);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_worker);
	wifi->configured = true;
	wifi->connected = true;
	wifi->ps_user = true;
	WRITE_ONCE(wifi->stopping, true);

	ps_note(wifi, &wifi->ps_tx, PS_BUSY_FRAMES, true);
	KUNIT_EXPECT_EQ(test, wifi->ps_tx.frames, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wifi->ps_work));

	wifi->ps_suppressed = true;
	ps_restart(wifi);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wifi->ps_work));

	/* wifi->netdev is NULL here, as good as freed. */
	atomic_set(&wifi->ps_pending, PS_BURST);
	ps_worker(&wifi->ps_work.work);
	KUNIT_EXPECT_EQ(test, atomic_read(&wifi->ps_pending), 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&wifi->ps_work));
}

static atomic_t centauri_test_kick_runs;

static void centauri_test_link_worker(struct work_struct *work)
{
	atomic_inc(&centauri_test_kick_runs);
}

/* The last buffer of the pool is used, and the ring and its cookies wrap. */
static void centauri_rx_ring_wrap_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	const u16 last = DATA_RX_SLOTS - 1;
	u16 post = last;
	unsigned int processed = 0;
	struct sk_buff_head frames;
	bool reposted = false;
	struct pci_dev *pdev;
	u8 *descriptor;

	/* The driver names its device when it reports a bad cookie. */
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->dev.init_name = "centauri-test";
	wifi->control->pdev = pdev;

	__skb_queue_head_init(&frames);
	/* The last cookie, one past it, and the first. */
	centauri_test_rx_completion(wifi, last, last);
	centauri_test_rx_completion(wifi, 0, DATA_RX_SLOTS);
	centauri_test_rx_completion(wifi, 1, 1);
	index_write(wifi, 2, 207, last);
	index_write(wifi, 0, 207, 2);
	index_write(wifi, 1, 12, 3);
	KUNIT_EXPECT_TRUE(test, drain_rx_ring(wifi, 207, 0x240000, 12, 0x520000,
					      DATA_RX_BUFFER, &post, &processed,
					      &reposted, &frames));

	KUNIT_EXPECT_EQ(test, processed, 3);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_bad, 1);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_reposted, 2);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), 2);
	KUNIT_EXPECT_EQ(test, post, 1);
	descriptor = wifi->a.window + 0x520000 + last * 16;
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(descriptor + 4),
			(u64)DATA_RX_BUFFER + (last - 1) * 4096);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(descriptor + 12), last);
}

/* A pass that stops at the budget has link_work take what is left. */
static void centauri_rx_budget_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	const u16 count = DATA_RX_BUDGET + 10;
	u16 i;

	atomic_set(&centauri_test_kick_runs, 0);
	INIT_DELAYED_WORK(&wifi->link_work, centauri_test_link_worker);
	writel(2, wifi->a.bar + 8);
	wifi->data_probe_done = BIT(4);
	wifi->connected = true;
	for (i = 0; i < count; i++)
		centauri_test_rx_completion(wifi, i, i + 1);
	index_write(wifi, 0, 207, count);
	index_write(wifi, 1, 12, count);

	drain_data_rx(wifi);
	flush_delayed_work(&wifi->link_work);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), DATA_RX_BUDGET);
	KUNIT_EXPECT_EQ(test, atomic_read(&centauri_test_kick_runs), 1);

	drain_data_rx(wifi);
	flush_delayed_work(&wifi->link_work);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 2, 207), count);
	KUNIT_EXPECT_EQ(test, atomic_read(&centauri_test_kick_runs), 1);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_reposted, count);
	KUNIT_EXPECT_EQ(test, wifi->data_rx_bad, 0);
}

/* The firmware gets frames up to the cap, then one for each it completes. */
static void centauri_tx_inflight_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	const unsigned int count = DATA_TX_INFLIGHT_MAX + 80;
	u8 *entry = wifi->a.window + 0x200000;
	unsigned int i;

	writel(2, wifi->a.bar + 8);
	wifi->data_probe_done = BIT(0) | BIT(5);
	wifi->connected = true;
	/* The cap is lifted when nothing has completed for half a second. */
	wifi->data_tx_completed_at = jiffies;
	set_bit(__LINK_STATE_START, &wifi->netdev->state);
	for (i = 0; i < count; i++) {
		struct sk_buff *skb = alloc_skb(ETH_ZLEN, GFP_KERNEL);

		if (!skb)
			break;
		skb_put_zero(skb, ETH_ZLEN);
		skb_queue_tail(&wifi->data_tx_queue, skb);
	}
	KUNIT_EXPECT_EQ(test, i, count);

	drain_data_tx(wifi);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_submitted, DATA_TX_INFLIGHT_MAX);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, 25), DATA_TX_INFLIGHT_MAX);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_capped, 1);
	KUNIT_EXPECT_NOT_NULL(test, wifi->data_tx_skb[0]);

	/* One completion that covers the first 64 frames, with TR25 consumed. */
	put_unaligned_le32(25 << 16 | BIT(8), entry);
	put_unaligned_le16(64, entry + 4);
	put_unaligned_le16(64, entry + 9);
	index_write(wifi, 1, 25, 64);
	index_write(wifi, 0, 192, 1);
	drain_data_tx(wifi);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_completed, 64);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_submitted, DATA_TX_INFLIGHT_MAX + 64);
	KUNIT_EXPECT_EQ(test, index_read(wifi, 3, 25),
			(DATA_TX_INFLIGHT_MAX + 64) % DATA_TX_SLOTS);
	KUNIT_EXPECT_EQ(test, skb_queue_len(&wifi->data_tx_queue), 80 - 64);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_bad, 0);
	KUNIT_EXPECT_NULL(test, wifi->data_tx_skb[0]);
	KUNIT_EXPECT_NOT_NULL(test, wifi->data_tx_skb[64]);

	clear_bit(__LINK_STATE_START, &wifi->netdev->state);
	skb_queue_purge(&wifi->data_tx_queue);
	data_tx_release_skbs(wifi);
	KUNIT_EXPECT_NULL(test, wifi->data_tx_skb[64]);
}

/* Active unicast RX data lowers the TX in-flight cap to DATA_TX_INFLIGHT_SHARED. */
static void centauri_tx_rx_backoff_test(struct kunit *test)
{
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	const unsigned int count = DATA_TX_INFLIGHT_MAX;
	unsigned int i;

	writel(2, wifi->a.bar + 8);
	wifi->data_probe_done = BIT(0) | BIT(5);
	wifi->connected = true;
	wifi->data_tx_completed_at = jiffies;
	set_bit(__LINK_STATE_START, &wifi->netdev->state);
	for (i = 0; i < count; i++) {
		struct sk_buff *skb = alloc_skb(ETH_ZLEN, GFP_KERNEL);

		KUNIT_ASSERT_NOT_NULL(test, skb);
		skb_put_zero(skb, ETH_ZLEN);
		skb_queue_tail(&wifi->data_tx_queue, skb);
	}

	centauri_tx_note_rx(&wifi->tx_fair, CENTAURI_TX_RX_BUSY_BYTES, jiffies);
	drain_data_tx(wifi);
	KUNIT_EXPECT_EQ(test, wifi->data_tx_submitted, DATA_TX_INFLIGHT_SHARED);
	KUNIT_EXPECT_EQ(test, skb_queue_len(&wifi->data_tx_queue),
			count - DATA_TX_INFLIGHT_SHARED);
	KUNIT_EXPECT_NOT_NULL(test, wifi->data_tx_skb[0]);

	clear_bit(__LINK_STATE_START, &wifi->netdev->state);
	skb_queue_purge(&wifi->data_tx_queue);
	data_tx_release_skbs(wifi);
	KUNIT_EXPECT_NULL(test, wifi->data_tx_skb[0]);
	KUNIT_EXPECT_TRUE(test, wifi->data_tx_busy[0]);
}

static void centauri_wifi_unregister_quiesces_kick_test(struct kunit *test)
{
	struct centauri *c = kunit_kzalloc(test, sizeof(*c), GFP_KERNEL);
	struct centauri_wifi *wifi = kzalloc(sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, c);
	KUNIT_ASSERT_NOT_NULL(test, wifi);
	atomic_set(&centauri_test_kick_runs, 0);

	wifi->control = c;
	mutex_init(&wifi->lock);
	mutex_init(&wifi->fwlog_lock);
	spin_lock_init(&wifi->ps_tx_lock);
	skb_queue_head_init(&wifi->data_tx_queue);
	skb_queue_head_init(&wifi->rx_gro_queue);
	INIT_WORK(&wifi->scan_work, scan_worker);
	INIT_WORK(&wifi->connect_work, connect_worker);
	INIT_DELAYED_WORK(&wifi->link_work, centauri_test_link_worker);
	INIT_DELAYED_WORK(&wifi->ps_work, ps_test_noop);
	wifi->connected = true;
	/* Pairs with smp_load_acquire(&c->wifi) in centauri_wifi_kick(). */
	smp_store_release(&c->wifi, wifi);

	/* Connected and active: kick schedules link_work. */
	centauri_wifi_kick(c);
	flush_delayed_work(&wifi->link_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&centauri_test_kick_runs), 1);

	/* Stopping prevents kick from arming link_work. */
	WRITE_ONCE(wifi->stopping, true);
	centauri_wifi_kick(c);
	flush_delayed_work(&wifi->link_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&centauri_test_kick_runs), 1);

	/* Unregister clears c->wifi, drains pending work, and frees wifi. */
	WRITE_ONCE(wifi->stopping, false);
	mod_delayed_work(system_percpu_wq, &wifi->link_work, 10 * HZ);
	centauri_wifi_unregister(c);
	KUNIT_EXPECT_NULL(test, READ_ONCE(c->wifi));

	/* Post-unregister kicks and double-unregister are safe no-ops. */
	centauri_wifi_kick(c);
	centauri_wifi_unregister(c);
	KUNIT_EXPECT_EQ(test, atomic_read(&centauri_test_kick_runs), 1);
}

static void centauri_link_poll_delay_test(struct kunit *test)
{
	/* Polled boards without Alpha MSIs always keep the 20 ms ring poll. */
	KUNIT_EXPECT_EQ(test, link_poll_delay(false, false, false, false),
			LINK_POLL_INTERVAL);
	KUNIT_EXPECT_EQ(test, link_poll_delay(false, false, false, true),
			LINK_POLL_INTERVAL);

	/* Queued TX or active AWDL traffic stays on the 20 ms cadence even with MSI. */
	KUNIT_EXPECT_EQ(test, link_poll_delay(true, true, false, false),
			LINK_POLL_INTERVAL);
	KUNIT_EXPECT_EQ(test, link_poll_delay(true, false, true, false),
			LINK_POLL_INTERVAL);

	/* Idle MSI links back off to CQM interval (when armed) or the slow watchdog. */
	KUNIT_EXPECT_EQ(test, link_poll_delay(true, false, false, true),
			CQM_RSSI_INTERVAL);
	KUNIT_EXPECT_EQ(test, link_poll_delay(true, false, false, false),
			LINK_MSI_WATCHDOG_INTERVAL);
}

/* The bytes each machine's firmware is sent where the protocols differ. */
struct centauri_wire_case {
	const char *compatible;
	u8 link_tlv[2];
	u8 join_mode;
};

static const struct centauri_wire_case centauri_wire_cases[] = {
	{ "apple,j813", { 0x81, 0x01 }, 0 },
	{ "apple,j815", { 0x82, 0x01 }, 5 },
	{ "apple,j873g", { 0x82, 0x01 }, 5 },
	{ "apple,j804", { 0x82, 0x01 }, 5 },
	{ "apple,j833ct", { 0x82, 0x01 }, 5 },
};

KUNIT_ARRAY_PARAM_DESC(centauri_wire, centauri_wire_cases, compatible);

/*
 * Answers every command with success, and a scan with its completion event.
 * Like the N1's, it stops on a join after a host sleep, unless a scan has
 * completed or the interface was started since.
 */
struct centauri_test_fw {
	struct work_struct work;
	struct centauri_wifi *wifi;
	bool stop;
	bool host_slept;
	/* Commands that it refuses or doesn't answer, once, or stops on. */
	u32 refuse, ignore, halt;
	/* The command on which the host calls off its scan or join. */
	u32 abort;
};

static void centauri_test_fw_post(struct centauri_wifi *wifi, unsigned int ring,
				  u16 slot, u16 status, u16 sequence, u32 command)
{
	u8 *descriptor = wifi->a.window + TR_BASE + (ring - 1) * RING_SPAN + slot * 16;
	u8 *packet = wifi->a.window + rx_buffer[ring] + slot * BUFFER_SIZE;

	put_unaligned_le16(status, packet + 0x0e);
	put_unaligned_le16(24, packet + 0x10);
	put_unaligned_le16(sequence, packet + 0x12);
	put_unaligned_le32(command, packet + 0x14);
	dma_wmb();
	WRITE_ONCE(descriptor[15], 4);
}

/* True the first time that @command is the one in @which. */
static bool centauri_test_fw_once(u32 *which, u32 command)
{
	if (!command || *which != command)
		return false;
	*which = 0;
	return true;
}

static void centauri_test_fw_worker(struct work_struct *work)
{
	struct centauri_test_fw *fw = container_of(work, struct centauri_test_fw, work);
	struct centauri_wifi *wifi = fw->wifi;
	u16 commands = 0, replies = 0, scans = 0;

	while (!READ_ONCE(fw->stop)) {
		while (commands != index_read(wifi, 3, 1)) {
			u8 *packet = wifi->a.window + TX_BUFFER + commands++ * BUFFER_SIZE;
			bool refused, ignored, halted;
			u32 command;

			dma_rmb();
			command = get_unaligned_le32(packet + 0x14);
			refused = centauri_test_fw_once(&fw->refuse, command);
			ignored = centauri_test_fw_once(&fw->ignore, command);
			halted = centauri_test_fw_once(&fw->halt, command) ||
				 (command == 131072 && fw->host_slept);
			if (command == fw->abort)
				WRITE_ONCE(wifi->scan_abort, true);
			/*
			 * The tests replace report_connect_timeout() only, so the host calls
			 * off each join, and one that got stuck before it was sent. A join may
			 * still follow a refused power save mode.
			 */
			if (command == fw->abort || command == 131072 || halted ||
			    ((refused || ignored) && command != 7))
				WRITE_ONCE(wifi->connect_abort, true);
			if (halted) {
				writel(3, wifi->a.bar + 8);
				return;
			}
			if (ignored)
				continue;
			switch (refused ? 0 : command) {
			case 2:
				fw->host_slept = false;
				break;
			case 6:
				if (packet[24])
					fw->host_slept = true;
				break;
			case 65551:
				if (command == fw->abort)
					break;
				fw->host_slept = false;
				fallthrough;
			case 65537:
				centauri_test_fw_post(wifi, 3, scans++, 0, 0, 0x80000005);
				break;
			}
			centauri_test_fw_post(wifi, 2, replies++, refused,
					      get_unaligned_le16(packet + 0x12), command);
		}
		usleep_range(100, 200);
	}
}

static struct centauri_test_fw *centauri_test_fw_alloc(struct kunit *test,
						       const struct centauri_proto_caps *proto)
{
	struct centauri_test_fw *fw = kunit_kzalloc(test, sizeof(*fw), GFP_KERNEL);
	struct centauri_wifi *wifi = centauri_test_data_alloc(test);
	struct pci_dev *pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	unsigned int ring;

	KUNIT_ASSERT_NOT_NULL(test, fw);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	/* The driver names its device when a command fails. */
	pdev->dev.init_name = "centauri-test";
	wifi->control->pdev = pdev;
	wifi->proto = *proto;
	writel(2, wifi->a.bar + 8);
	for (ring = 2; ring <= 4; ring++)
		wifi->rx_head[ring] = ring_size[ring] - 1;
	fw->wifi = wifi;
	INIT_WORK(&fw->work, centauri_test_fw_worker);
	return fw;
}

/* The test may not return between these two: the worker uses its memory. */
static void centauri_test_fw_start(struct centauri_test_fw *fw)
{
	WRITE_ONCE(fw->stop, false);
	queue_work(system_dfl_wq, &fw->work);
}

static void centauri_test_fw_stop(struct centauri_test_fw *fw)
{
	WRITE_ONCE(fw->stop, true);
	flush_work(&fw->work);
}

/* Command @slot sent since the start was @id with exactly @payload. */
static void centauri_test_expect_command(struct kunit *test, struct centauri_wifi *wifi,
					 u16 slot, u32 id, const u8 *payload, size_t size)
{
	const u8 *packet = wifi->a.window + TX_BUFFER + slot * BUFFER_SIZE;

	KUNIT_ASSERT_GT(test, wifi->command_head, slot);
	KUNIT_EXPECT_EQ(test, get_unaligned_le32(packet + 0x14), id);
	KUNIT_ASSERT_EQ(test, get_unaligned_le16(packet + 0x10), 24 + size);
	KUNIT_EXPECT_MEMEQ(test, packet + 24, payload, size);
}

static const struct centauri_proto_caps *centauri_test_proto(struct kunit *test)
{
	const struct centauri_wire_case *wire = test->param_value;
	const struct centauri_board *board = centauri_boards;

	while (board->compatible && strcmp(board->compatible, wire->compatible))
		board++;
	KUNIT_ASSERT_NOT_NULL(test, board->compatible);
	return board->proto;
}

/* Every machine in the table has its bytes checked below. */
static void centauri_wire_coverage_test(struct kunit *test)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(centauri_wire_cases); i++)
		KUNIT_EXPECT_STREQ(test, centauri_boards[i].compatible,
				   centauri_wire_cases[i].compatible);
	KUNIT_EXPECT_NULL(test, centauri_boards[i].compatible);
}

static void centauri_wire_start_test(struct kunit *test)
{
	static const u8 address[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	const struct centauri_wire_case *wire = test->param_value;
	struct centauri_test_fw *fw = centauri_test_fw_alloc(test, centauri_test_proto(test));
	const bool saved = station_link_addresses;
	const u8 start[] = {
		0x00, 0x0b, 0x00, 0x00, 0x00,
		wire->link_tlv[0], wire->link_tlv[1], 0x12, 0x00,
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
		0x02, 0x11, 0x22, 0x33, 0x44, 0x55,
	};
	int plain, linked;

	centauri_test_fw_start(fw);
	station_link_addresses = false;
	plain = station_configure(fw->wifi, address);
	station_link_addresses = true;
	linked = station_configure(fw->wifi, address);
	station_link_addresses = saved;
	centauri_test_fw_stop(fw);

	KUNIT_EXPECT_EQ(test, plain, 0);
	KUNIT_EXPECT_EQ(test, linked, 0);
	KUNIT_EXPECT_EQ(test, fw->wifi->command_head, 4);
	centauri_test_expect_command(test, fw->wifi, 0, 1, address, ETH_ALEN);
	centauri_test_expect_command(test, fw->wifi, 1, 2, start, 5);
	centauri_test_expect_command(test, fw->wifi, 2, 1, address, ETH_ALEN);
	centauri_test_expect_command(test, fw->wifi, 3, 2, start, sizeof(start));
}

static void centauri_wire_scan_test(struct kunit *test)
{
	static const u8 scan[] = {
		0x01, 0x00, 0x01, 0x80, 0x00, 0x02, 0x00, 0x10,
		0x28, 0x00, 0x6e, 0x00, 0x6e, 0x00,
		/* 260: channels 1, and 36 as passive and radar */
		0x04, 0x01, 0x09, 0x00, 0x02,
		0x01, 0x00, 0x00, 0x00, 0x24, 0x51, 0x00, 0x00,
		/* 357: options */
		0x65, 0x01, 0x05, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
		/* 258: a named and the wildcard SSID */
		0x02, 0x01, 0x06, 0x00, 0x05, 0x04, 't', 'e', 's', 't',
		0x02, 0x01, 0x02, 0x00, 0x04, 0x00,
	};
	struct ieee80211_channel channels[] = {
		{ .band = NL80211_BAND_2GHZ, .center_freq = 2412 },
		{ .band = NL80211_BAND_5GHZ, .center_freq = 5180,
		  .flags = IEEE80211_CHAN_NO_IR | IEEE80211_CHAN_RADAR },
	};
	struct cfg80211_ssid ssids[] = {
		{ .ssid = "test", .ssid_len = 4 },
		{ .ssid_len = 0 },
	};
	struct centauri_test_fw *fw = centauri_test_fw_alloc(test, centauri_test_proto(test));
	struct cfg80211_scan_request *request;
	int ret;

	request = kunit_kzalloc(test, struct_size(request, channels, ARRAY_SIZE(channels)),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, request);
	request->n_channels = ARRAY_SIZE(channels);
	request->channels[0] = &channels[0];
	request->channels[1] = &channels[1];
	request->ssids = ssids;
	request->n_ssids = ARRAY_SIZE(ssids);

	centauri_test_fw_start(fw);
	mutex_lock(&fw->wifi->lock);
	ret = run_scan(fw->wifi, request);
	mutex_unlock(&fw->wifi->lock);
	centauri_test_fw_stop(fw);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, fw->wifi->command_head, 1);
	centauri_test_expect_command(test, fw->wifi, 0, 65551, scan, sizeof(scan));
}

/* Without scan_tlvs a scan is three fixed 14-byte commands. */
static void centauri_wire_legacy_scan_test(struct kunit *test)
{
	static const struct centauri_proto_caps legacy = { .link_tlv = 385 };
	u8 scan[] = {
		0x01, 0x00, 0x00, 0x80, 0x00, 0x02, 0x00, 0x10,
		0x6e, 0x00, 0x6e, 0x00, 0x6e, 0x00,
	};
	struct centauri_test_fw *fw = centauri_test_fw_alloc(test, &legacy);
	int ret;

	centauri_test_fw_start(fw);
	mutex_lock(&fw->wifi->lock);
	ret = run_scan(fw->wifi, NULL);
	mutex_unlock(&fw->wifi->lock);
	centauri_test_fw_stop(fw);

	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, fw->wifi->command_head, 3);
	for (; scan[0] <= 3; scan[0]++)
		centauri_test_expect_command(test, fw->wifi, scan[0] - 1, 65551,
					     scan, sizeof(scan));
}

static void centauri_test_connect_worker(struct work_struct *work)
{
}

static void centauri_wire_join_test(struct kunit *test)
{
	static const u8 bssid[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	const struct centauri_wire_case *wire = test->param_value;
	const u8 fixed[] = { 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x01, 0x24, 0x01 };
	const u8 tlvs[] = {
		/* 304: join mode */
		0x30, 0x01, 0x01, 0x00, wire->join_mode,
		/* 63763: connection timeouts */
		0x13, 0xf9, 0x14, 0x00,
		0x04, 0x01, 0x00, 0x00, 0x70, 0x17, 0x00, 0x00,
		0xd0, 0x07, 0x00, 0x00, 0x98, 0x3a, 0x00, 0x00,
		0x2c, 0x01, 0x00, 0x00,
		/* 342: SSID */
		0x56, 0x01, 0x07, 0x00, 0x01, 0x04, 0x04, 't', 'e', 's', 't',
		/* 376: multi-link defaults */
		0x78, 0x01, 0x0e, 0x00,
		0x01, 0x00, 0x01, 0xff, 0xff, 0xff, 0xff, 0xff,
		0xff, 0xff, 0xff, 0x03, 0x00, 0x00,
	};
	struct ieee80211_channel channel = {
		.band = NL80211_BAND_5GHZ, .center_freq = 5180,
	};
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.bssid = bssid,
		.channel = &channel,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct wiphy *wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	u8 *expected = kunit_kzalloc(test, sizeof(wifi->connect_payload), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	mutex_init(&wifi->lock);
	INIT_WORK(&wifi->connect_work, centauri_test_connect_worker);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;
	wifi->proto = *centauri_test_proto(test);
	wifi->configured = true;

	memcpy(expected, fixed, sizeof(fixed));
	expected[0x46] = CONNECT_AUTH_OPEN;
	expected[0x47] = CONNECT_AKM_NONE;
	put_unaligned_le16(CONNECT_CIPHER_NONE, expected + 0x48);
	memcpy(expected + 130, tlvs, sizeof(tlvs));

	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), 0);
	flush_work(&wifi->connect_work);
	KUNIT_EXPECT_EQ(test, wifi->connect_size, 130 + sizeof(tlvs));
	KUNIT_EXPECT_MEMEQ(test, wifi->connect_payload, expected,
			   sizeof(wifi->connect_payload));
}

/* What came between a host sleep and a join, what went wrong, and the commands sent. */
struct centauri_rejoin_case {
	const char *name;
	bool awake, wowlan, new_address, ps_off, ps_held;
	/* No join was sent before the sleep, so the commands before the first one are due. */
	bool first;
	bool scan, only_6ghz, closed, legacy;
	u32 refuse, ignore, halt, abort;	/* see struct centauri_test_fw */
	/* For the join, with what came before it, and for the next join. */
	u32 commands[9], next[9];
	/* No other join can follow before the chip is restarted. */
	bool restart;
};

static const struct centauri_rejoin_case centauri_rejoin_cases[] = {
	{ "nothing", .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "scan", .scan = true, .commands = { 65551, 131072 }, .next = { 131072 } },
	{ "scan of 6 GHz only", .scan = true, .only_6ghz = true,
	  .commands = { 65551, 131072 }, .next = { 131072 } },
	{ "scan with all channels closed", .scan = true, .closed = true,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "refused scan", .scan = true, .refuse = 65551,
	  .commands = { 65551, 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "aborted scan", .scan = true, .abort = 65551,
	  .commands = { 65551, 65537, 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "scan without a channel list", .scan = true, .legacy = true,
	  .commands = { 65551, 65551, 65551, 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "new address", .new_address = true, .commands = { 3, 1, 2, 131072 }, .next = { 131072 } },
	{ "association lost in a WoWLAN sleep", .wowlan = true,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "no host sleep", .awake = true, .commands = { 131072 }, .next = { 131072 } },
	{ "power save off", .ps_off = true,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "power save held off by traffic", .ps_held = true,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "first join of all", .first = true,
	  .commands = { 3, 1, 2, 7, 6, 43, 52, 131072 }, .next = { 131072 } },
	/* An error before the join: nothing else is sent. */
	{ "interface stop refused", .first = true, .refuse = 3,
	  .commands = { 3 }, .next = { 3, 1, 2, 7, 6, 43, 52, 131072 } },
	{ "interface stop not answered", .first = true, .ignore = 3,
	  .commands = { 3 }, .restart = true },
	{ "address refused", .first = true, .refuse = 1,
	  .commands = { 3, 1 }, .restart = true },
	{ "interface start refused", .first = true, .refuse = 2,
	  .commands = { 3, 1, 2 }, .restart = true },
	{ "power save mode refused", .refuse = 7,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
	{ "power save mode not answered", .first = true, .ignore = 7,
	  .commands = { 3, 1, 2, 7 }, .next = { 3, 1, 2, 7, 6, 43, 52, 131072 } },
	{ "stopped on the power save mode", .first = true, .halt = 7,
	  .commands = { 3, 1, 2, 7 }, .restart = true },
	{ "join called off during the restart", .first = true, .abort = 2,
	  .commands = { 3, 1, 2, 7 }, .next = { 6, 43, 52, 131072 } },
	{ "join refused", .refuse = 131072,
	  .commands = { 3, 1, 2, 7, 131072 }, .next = { 131072 } },
};

KUNIT_ARRAY_PARAM_DESC(centauri_rejoin, centauri_rejoin_cases, name);

static void centauri_test_join(struct centauri_wifi *wifi)
{
	/* The station's data rings are open already: 76, 15, 24, 12 and 25. */
	wifi->data_probe_done = BIT(0) | BIT(2) | BIT(3) | BIT(4) | BIT(5);
	memset(wifi->connect_payload, 0xa5, sizeof(wifi->connect_payload));
	wifi->connect_size = 4;
	wifi->connect_abort = false;
	wifi->connecting = true;
	connect_worker(&wifi->connect_work);
}

static u8 *centauri_test_slot(struct centauri_wifi *wifi, u16 slot)
{
	return wifi->a.window + TX_BUFFER + slot * BUFFER_SIZE;
}

/* The commands from @slot on are those in @commands. Returns the slot after them. */
static u16 centauri_test_expect_rejoin(struct kunit *test, struct centauri_wifi *wifi, u16 slot,
				       const u32 commands[9], const u8 *address, u8 ps_mode)
{
	for (; *commands; commands++, slot++) {
		if (*commands == 131072)
			/* The join's own buffer is wiped, as it held the credentials. */
			KUNIT_EXPECT_NULL(test, memchr_inv(centauri_test_slot(wifi, slot), 0,
							   BUFFER_SIZE));
		else if (*commands == 1)
			centauri_test_expect_command(test, wifi, slot, 1, address, ETH_ALEN);
		else if (*commands == 7)
			centauri_test_expect_command(test, wifi, slot, 7, &ps_mode, 1);
		else
			KUNIT_EXPECT_EQ(test, *commands,
					get_unaligned_le32(centauri_test_slot(wifi, slot) + 0x14));
	}
	return slot;
}

/*
 * After a host sleep the firmware gets no join before a completed scan or interface start, and
 * none after an error on the way to it.
 */
static void centauri_join_after_host_sleep_test(struct kunit *test)
{
	static const struct centauri_proto_caps tlvs = { .link_tlv = 386, .scan_tlvs = true };
	static const struct centauri_proto_caps legacy = { .link_tlv = 385 };
	static const u8 old_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
	const struct centauri_rejoin_case *c = test->param_value;
	struct centauri_test_fw *fw = centauri_test_fw_alloc(test, c->legacy ? &legacy : &tlvs);
	struct sockaddr new_mac = { .sa_family = ARPHRD_ETHER,
				    .sa_data = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee } };
	struct ieee80211_channel channels[] = {
		{ .band = NL80211_BAND_6GHZ, .center_freq = 5975 },
		{ .band = NL80211_BAND_2GHZ, .center_freq = 2412 },
		{ .band = NL80211_BAND_5GHZ, .center_freq = 5180 },
	};
	const u8 *address = c->new_address ? (const u8 *)new_mac.sa_data : old_mac;
	const u8 ps_mode = c->ps_off || c->ps_held ? 3 : 0;
	int slept = 0, woke = 0, scanned = 0, changed = 0;
	struct centauri_wifi *wifi = fw->wifi;
	struct cfg80211_scan_request *request;
	bool untouched, restart;
	u16 first, second;
	unsigned int i;

	if (c->first && !host_setup)
		kunit_skip(test, "host_setup=0 turns the commands before the first join off");
	request = kunit_kzalloc(test, struct_size(request, channels, ARRAY_SIZE(channels)),
				GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, request);
	request->n_channels = c->only_6ghz ? 1 : ARRAY_SIZE(channels);
	for (i = 0; i < request->n_channels; i++) {
		request->channels[i] = &channels[i];
		if (c->closed)
			channels[i].flags = IEEE80211_CHAN_DISABLED;
	}

	*(struct centauri_wifi **)netdev_priv(wifi->netdev) = wifi;
	dev_addr_set(wifi->netdev, old_mac);
	INIT_DELAYED_WORK(&wifi->link_work, centauri_test_link_worker);
	writel(2, wifi->a.bar + 0xc);
	wifi->configured = true;
	wifi->ps_user = !c->ps_off;
	wifi->host_awake_sent = !c->first;
	wifi->tx_defaults_applied = c->first ? 0 : BIT(0) | BIT(1);
	wifi->connect_channel = &channels[2];
	wifi->connected = c->wowlan;
	wifi->wowlan_armed = c->wowlan;
	kunit_activate_static_stub(test, report_connect_timeout, centauri_test_connect_timeout);
	centauri_test_connect_timeouts = 0;
	fw->refuse = c->refuse;
	fw->ignore = c->ignore;
	fw->halt = c->halt;
	fw->abort = c->abort;
	memset(centauri_test_slot(wifi, 0), 0x5a, ring_size[1] * BUFFER_SIZE);

	centauri_test_fw_start(fw);
	if (!c->awake) {
		slept = centauri_wifi_suspend_alpha(wifi->control);
		woke = centauri_wifi_resume(wifi->control);
	}
	cancel_delayed_work_sync(&wifi->link_work);
	wifi->connected = false;
	wifi->ps_suppressed = c->ps_held;
	first = wifi->command_head;
	if (c->scan) {
		mutex_lock(&wifi->lock);
		scanned = run_scan(wifi, request);
		mutex_unlock(&wifi->lock);
	}
	if (c->new_address)
		changed = net_set_mac_address(wifi->netdev, &new_mac);
	centauri_test_join(wifi);
	second = wifi->command_head;
	untouched = !memchr_inv(centauri_test_slot(wifi, second), 0x5a, BUFFER_SIZE);
	restart = centauri_wifi_stalled(wifi->control);
	if (!restart)
		centauri_test_join(wifi);
	centauri_test_fw_stop(fw);

	KUNIT_EXPECT_EQ(test, slept, 0);
	KUNIT_EXPECT_EQ(test, woke, 0);
	KUNIT_EXPECT_EQ(test, scanned, c->abort == 65551 ? -ECANCELED :
				       c->refuse == 65551 ? -EREMOTEIO : 0);
	KUNIT_EXPECT_EQ(test, changed, 0);
	/* The joins did not stop the firmware, and cfg80211 got their results. */
	KUNIT_EXPECT_EQ(test, readl(wifi->a.bar + 8), c->halt ? 3 : 2);
	KUNIT_EXPECT_EQ(test, restart, c->restart);
	if (c->restart)
		KUNIT_EXPECT_TRUE(test, wifi->control->recover_deferred);
	KUNIT_EXPECT_FALSE(test, wifi->connecting);
	KUNIT_EXPECT_EQ(test, centauri_test_connect_timeouts, restart ? 1U : 2U);
	KUNIT_EXPECT_NULL(test, memchr_inv(wifi->connect_payload, 0,
					   sizeof(wifi->connect_payload)));

	KUNIT_EXPECT_EQ(test, second, centauri_test_expect_rejoin(test, wifi, first, c->commands,
								  address, ps_mode));
	KUNIT_EXPECT_TRUE(test, untouched);
	KUNIT_EXPECT_EQ(test, wifi->command_head,
			centauri_test_expect_rejoin(test, wifi, second, c->next, address, ps_mode));
}

/*
 * The firmware stopped the interface for a join after a host sleep and refused to start it again.
 * Nothing works until the chip is restarted. If that is not possible, the machine can sleep.
 */
static void centauri_station_down_test(struct kunit *test)
{
	static const struct centauri_proto_caps tlvs = { .link_tlv = 386, .scan_tlvs = true };
	static const u8 bssid[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct ieee80211_channel channel = { .band = NL80211_BAND_5GHZ, .center_freq = 5180 };
	struct centauri_test_fw *fw = centauri_test_fw_alloc(test, &tlvs);
	struct cfg80211_connect_params params = {
		.ssid = "test",
		.ssid_len = 4,
		.bssid = bssid,
		.channel = &channel,
		.auth_type = NL80211_AUTHTYPE_OPEN_SYSTEM,
	};
	struct centauri_pm_fixture f = { .c = fw->wifi->control, .wifi = fw->wifi };
	struct centauri_wifi *wifi = fw->wifi;
	struct wiphy *wiphy;
	int slept, woke;
	u16 first;

	wiphy = kunit_kzalloc(test, sizeof(*wiphy) + sizeof(wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, wiphy);
	*(struct centauri_wifi **)wiphy_priv(wiphy) = wifi;
	/* Nothing runs if a scan or a join is accepted. */
	INIT_WORK(&wifi->scan_work, centauri_test_connect_worker);
	INIT_WORK(&wifi->connect_work, centauri_test_connect_worker);
	writel(2, wifi->a.bar + 0xc);
	wifi->configured = true;
	wifi->connect_channel = &channel;
	kunit_activate_static_stub(test, report_connect_timeout, centauri_test_connect_timeout);
	fw->refuse = 2;

	centauri_test_fw_start(fw);
	slept = centauri_wifi_suspend_alpha(f.c);
	woke = centauri_wifi_resume(f.c);
	first = wifi->command_head;
	centauri_test_join(wifi);
	centauri_test_fw_stop(fw);

	KUNIT_EXPECT_EQ(test, slept, 0);
	KUNIT_EXPECT_EQ(test, woke, 0);
	KUNIT_EXPECT_EQ(test, wifi_scan(wiphy, NULL), -ENETDOWN);
	KUNIT_EXPECT_EQ(test, wifi_connect(wiphy, NULL, &params), -EBUSY);
	flush_work(&wifi->scan_work);
	flush_work(&wifi->connect_work);

	/* The restart was asked for, will find a reason, and no sleep comes before it. */
	KUNIT_EXPECT_TRUE(test, f.c->recover_deferred);
	KUNIT_EXPECT_TRUE(test, centauri_wifi_stalled(f.c));
	KUNIT_EXPECT_EQ(test, centauri_wifi_suspend_alpha(f.c), -EBUSY);

	f.c->recover_deferred = false;
	f.c->recover_gave_up = true;
	centauri_expect_stopped_sleep(test, &f);
	centauri_expect_stopped_sleep(test, &f);
	/* The stop, the address and the refused start were the last commands. */
	KUNIT_EXPECT_EQ(test, wifi->command_head, first + 3);
}

static void centauri_proto_null_default_test(struct kunit *test)
{
	static const struct centauri_proto_caps custom = {
		.link_tlv = 407,
		.scan_tlvs = true,
		.join_mode = 2,
	};
	struct centauri_proto_caps got;

	got = centauri_proto_or_default(NULL);
	KUNIT_EXPECT_EQ(test, got.link_tlv, 385);
	KUNIT_EXPECT_FALSE(test, got.scan_tlvs);
	KUNIT_EXPECT_EQ(test, got.join_mode, 0);

	got = centauri_proto_or_default(&custom);
	KUNIT_EXPECT_EQ(test, got.link_tlv, 407);
	KUNIT_EXPECT_TRUE(test, got.scan_tlvs);
	KUNIT_EXPECT_EQ(test, got.join_mode, 2);
}

/* AWDL may use a channel of the list, but not one for listening or with radar. */
static void centauri_channel_closed_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	/* 6 GHz channel 149 is another one, and comes first here */
	wifi->channels[0].band = NL80211_BAND_6GHZ;
	wifi->channels[0].hw_value = 149;
	wifi->channels[0].flags = IEEE80211_CHAN_DISABLED;
	wifi->channels[1].band = NL80211_BAND_5GHZ;
	wifi->channels[1].hw_value = 149;
	wifi->channels[2].band = NL80211_BAND_5GHZ;
	wifi->channels[2].hw_value = 100;
	wifi->channels[2].flags = IEEE80211_CHAN_RADAR;
	wifi->channels[3].band = NL80211_BAND_2GHZ;
	wifi->channels[3].hw_value = 13;
	wifi->channels[3].flags = IEEE80211_CHAN_NO_IR;

	KUNIT_EXPECT_FALSE(test, centauri_wifi_channel_closed(wifi, 149));
	KUNIT_EXPECT_TRUE(test, centauri_wifi_channel_closed(wifi, 100));
	KUNIT_EXPECT_TRUE(test, centauri_wifi_channel_closed(wifi, 13));
	KUNIT_EXPECT_TRUE(test, centauri_wifi_channel_closed(wifi, 44));
	wifi->channels[1].flags = IEEE80211_CHAN_DISABLED;
	KUNIT_EXPECT_TRUE(test, centauri_wifi_channel_closed(wifi, 149));
}

/* An old reply behind the awaited reply must not replace its sequence. */
static void centauri_late_reply_test(struct kunit *test)
{
	struct centauri_pm_fixture *f = centauri_pm_fixture_alloc(test);
	struct centauri_wifi *wifi = f->wifi;
	u8 reply = 0;
	unsigned int i;

	wifi->a.window = vzalloc(CEN_ALPHA_WINDOW_SIZE);
	KUNIT_ASSERT_NOT_NULL(test, wifi->a.window);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  centauri_pm_fixture_vfree,
						  wifi->a.window), 0);
	for (i = 0; i < ARRAY_SIZE(wifi->a.index); i++)
		wifi->a.index[i] = i * SZ_1K;
	wifi->reply_capture = 41;
	wifi->reply_buffer = &reply;
	wifi->reply_capacity = sizeof(reply);
	wifi->rx_head[2] = ring_size[2] - 1;
	for (i = 0; i < 2; i++) {
		u8 *desc = wifi->a.window + TR_BASE + RING_SPAN + i * 16;
		u8 *packet = wifi->a.window + rx_buffer[2] + i * BUFFER_SIZE;

		put_unaligned_le16(i, packet + 0x0e);
		put_unaligned_le16(25, packet + 0x10);
		put_unaligned_le16(41 - i, packet + 0x12);
		put_unaligned_le32((19 - i) | BIT(30), packet + 0x14);
		packet[24] = 41 - i;
		desc[15] = 4;
	}
	index_write(wifi, 1, 2, 2);
	mutex_lock(&wifi->lock);
	drain(wifi);
	mutex_unlock(&wifi->lock);
	wifi->reply_buffer = NULL;

	KUNIT_EXPECT_EQ(test, wifi->rx_seen[2], 2U);
	KUNIT_EXPECT_TRUE(test, wifi->reply_valid);
	KUNIT_EXPECT_EQ(test, reply, 41);
	KUNIT_EXPECT_EQ(test, wifi->reply_sequence, 41);
	KUNIT_EXPECT_EQ(test, wifi->reply_status, 0);
	KUNIT_EXPECT_EQ(test, wifi->reply_command, 19U | BIT(30));
}

struct centauri_join_query {
	struct work_struct work;
	struct completion done;
	struct wiphy *wiphy;
	struct centauri_wifi *wifi;
	int tx_power_ret;
	int get_station_ret;
	int dump_station_ret;
	int get_channel_ret;
	int dump_survey_ret;
};

static void centauri_join_query_work(struct work_struct *work)
{
	struct centauri_join_query *q =
		container_of(work, struct centauri_join_query, work);
	static const u8 mac[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
	struct cfg80211_chan_def chandef = {};
	struct station_info sinfo = {};
	struct survey_info survey = {};
	u8 dump_mac[ETH_ALEN] = {};
	int dbm = 0;

	q->tx_power_ret = wifi_get_tx_power(q->wiphy, &q->wifi->wdev, -1, 0, &dbm);
	q->get_station_ret = wifi_get_station(q->wiphy, &q->wifi->wdev, mac, &sinfo);
	q->dump_station_ret = wifi_dump_station(q->wiphy, &q->wifi->wdev, 0, dump_mac, &sinfo);
	q->get_channel_ret = wifi_get_channel(q->wiphy, &q->wifi->wdev, 0, &chandef);
	q->dump_survey_ret = wifi_dump_survey(q->wiphy, q->wifi->netdev, 0, &survey);
	complete(&q->done);
}

/* While connect_worker() holds wifi->lock, nl80211 queries must answer without it. */
static void centauri_nl80211_queries_during_join_test(struct kunit *test)
{
	struct centauri_wifi *wifi = kunit_kzalloc(test, sizeof(*wifi), GFP_KERNEL);
	struct centauri_join_query q = { .wifi = wifi };
	unsigned long left;

	KUNIT_ASSERT_NOT_NULL(test, wifi);
	q.wiphy = kunit_kzalloc(test, sizeof(*q.wiphy) + sizeof(wifi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, q.wiphy);
	mutex_init(&wifi->lock);
	*(struct centauri_wifi **)wiphy_priv(q.wiphy) = wifi;
	init_completion(&q.done);
	INIT_WORK_ONSTACK(&q.work, centauri_join_query_work);

	wifi->connecting = true;
	mutex_lock(&wifi->lock);
	schedule_work(&q.work);
	left = wait_for_completion_timeout(&q.done, 5 * HZ);
	mutex_unlock(&wifi->lock);
	flush_work(&q.work);
	destroy_work_on_stack(&q.work);

	KUNIT_EXPECT_GT(test, left, 0UL);
	KUNIT_EXPECT_EQ(test, q.tx_power_ret, -ENODATA);
	KUNIT_EXPECT_EQ(test, q.get_station_ret, -ENOENT);
	KUNIT_EXPECT_EQ(test, q.dump_station_ret, -ENOENT);
	KUNIT_EXPECT_EQ(test, q.get_channel_ret, -ENODATA);
	KUNIT_EXPECT_EQ(test, q.dump_survey_ret, -ENOENT);
}

#include "centauri_stats_test.h"
#include "centauri_proto_test.h"
#include "centauri_tx_test.h"

static struct kunit_case centauri_wifi_cases[] = {
	KUNIT_CASE(centauri_stats_noise_test),
	KUNIT_CASE(centauri_stats_counters_test),
	KUNIT_CASE(centauri_proto_band_test),
	KUNIT_CASE(centauri_proto_channel_test),
	KUNIT_CASE(centauri_proto_rsn_test),
	KUNIT_CASE(centauri_proto_tlv_test),
	KUNIT_CASE(centauri_tx_fair_rx_policy_test),
	KUNIT_CASE(centauri_late_reply_test),
	KUNIT_CASE(centauri_station_stats_len_test),
	KUNIT_CASE(centauri_connect_state_guards_test),
	KUNIT_CASE(centauri_connect_roam_state_test),
	KUNIT_CASE(centauri_deauth_request_check_test),
	KUNIT_CASE(centauri_suspend_precheck_unwedged_test),
	KUNIT_CASE(centauri_suspend_after_restart_limit_test),
	KUNIT_CASE(centauri_suspend_after_failed_wake_test),
	KUNIT_CASE(centauri_suspend_stopped_connect_test),
	KUNIT_CASE(centauri_suspend_host_power_fail_unwind_test),
#ifdef CONFIG_PM
	KUNIT_CASE(centauri_wowlan_preflight_test),
	KUNIT_CASE(centauri_wowlan_abort_test),
	KUNIT_CASE(centauri_wowlan_wakeup_decode_test),
	KUNIT_CASE(centauri_wowlan_s2idle_msi_gate_test),
	KUNIT_CASE(centauri_wowlan_trigger_events_test),
	KUNIT_CASE(centauri_wowlan_pending_event_test),
	KUNIT_CASE(centauri_refill_tail_test),
#endif
	KUNIT_CASE(centauri_suspend_transport_posted_timeout_test),
	KUNIT_CASE(centauri_resume_failure_recovery_test),
	KUNIT_CASE(centauri_suspend_cancels_active_scan_test),
	KUNIT_CASE(centauri_set_mac_state_test),
	KUNIT_CASE(centauri_cqm_rssi_test),
	KUNIT_CASE(centauri_tkip_test),
	KUNIT_CASE(centauri_mic_failure_key_test),
	KUNIT_CASE(centauri_eht_caps_test),
	KUNIT_CASE(centauri_ps_window_test),
	KUNIT_CASE(centauri_ps_idle_rate_test),
	KUNIT_CASE(centauri_ps_stopping_test),
	KUNIT_CASE(centauri_eht_band_caps_test),
	KUNIT_CASE(centauri_data_status_given_up_port_test),
	KUNIT_CASE(centauri_rx_queue_limit_test),
	KUNIT_CASE(centauri_rx_ring_wrap_test),
	KUNIT_CASE(centauri_rx_budget_test),
	KUNIT_CASE(centauri_tx_inflight_test),
	KUNIT_CASE(centauri_tx_rx_backoff_test),
	KUNIT_CASE(centauri_wifi_unregister_quiesces_kick_test),
	KUNIT_CASE(centauri_link_poll_delay_test),
	KUNIT_CASE(centauri_channel_closed_test),
	KUNIT_CASE(centauri_wire_coverage_test),
	KUNIT_CASE_PARAM(centauri_wire_start_test, centauri_wire_gen_params),
	KUNIT_CASE_PARAM(centauri_wire_scan_test, centauri_wire_gen_params),
	KUNIT_CASE(centauri_wire_legacy_scan_test),
	KUNIT_CASE_PARAM(centauri_wire_join_test, centauri_wire_gen_params),
	KUNIT_CASE_PARAM(centauri_join_after_host_sleep_test, centauri_rejoin_gen_params),
	KUNIT_CASE(centauri_station_down_test),
	KUNIT_CASE(centauri_proto_null_default_test),
	KUNIT_CASE(centauri_nl80211_queries_during_join_test),
	{}
};

static struct kunit_suite centauri_wifi_suite = {
	.name = "apple-centauri-wifi",
	.test_cases = centauri_wifi_cases,
};

kunit_test_suite(centauri_wifi_suite);
