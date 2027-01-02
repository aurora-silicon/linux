// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/module.h>

#include "afk.h"
#include "dcp-internal.h"
#include "dptx-service.h"

static const struct apple_epic_service_ops reusable_ops = {
	.name = "reusable",
	.reusable = true,
};

static const struct apple_epic_service_ops permanent_ops = {
	.name = "permanent",
};

static int afk_service_test_init(struct kunit *test)
{
	struct apple_epic_service *service;

	service = kunit_kzalloc(test, sizeof(*service), GFP_KERNEL);
	if (!service)
		return -ENOMEM;
	spin_lock_init(&service->lock);
	test->priv = service;
	return 0;
}

static void afk_test_retire(struct apple_epic_service *service)
{
	unsigned long flags;

	spin_lock_irqsave(&service->lock, flags);
	service->enabled = false;
	service->torndown = true;
	spin_unlock_irqrestore(&service->lock, flags);
}

static void afk_service_many_generations_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;
	unsigned int i;

	/* Repeated unplug/replug must not consume an unbounded slot budget. */
	for (i = 0; i < 4 * AFK_MAX_CHANNEL; i++) {
		KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, i));
		KUNIT_EXPECT_EQ(test, service->channel, i);
		KUNIT_EXPECT_TRUE(test, afk_service_matches(service, i));
		afk_test_retire(service);
	}
}

static void afk_service_reader_pin_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	KUNIT_ASSERT_PTR_EQ(test, afk_service_get(service), service); /* owner */
	KUNIT_ASSERT_PTR_EQ(test, afk_service_get(service), service); /* reader */
	afk_test_retire(service);
	afk_service_put(service); /* owner detaches while EDID is being read */
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	KUNIT_EXPECT_EQ(test, service->channel, 1U);
	KUNIT_EXPECT_PTR_EQ(test, afk_service_get(service), NULL);
	afk_service_put(service);
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
}

static void afk_service_pending_reply_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	set_bit(3, service->cmd_map);
	afk_test_retire(service);
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	KUNIT_EXPECT_TRUE(test, afk_service_matches(service, 1));
	KUNIT_EXPECT_FALSE(test, afk_service_matches(service, 2));
	/* A timed-out command retains its DMA and slot until the late reply. */
	service->cmds[3].free_on_ack = true;
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	clear_bit(3, service->cmd_map);
	KUNIT_EXPECT_FALSE(test, afk_service_matches(service, 1));
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
}

static void afk_service_completed_reader_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	KUNIT_ASSERT_PTR_EQ(test, afk_service_get(service), service);
	set_bit(0, service->cmd_map);
	afk_test_retire(service);
	/* Reply arrived, but the waiting thread has not consumed it yet. */
	service->cmds[0].done = true;
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	clear_bit(0, service->cmd_map);
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	afk_service_put(service);
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
}

static void afk_service_close_pin_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_EXPECT_PTR_EQ(test, afk_service_pin(NULL), NULL);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	KUNIT_ASSERT_PTR_EQ(test, afk_service_get(service), service); /* owner */
	afk_test_retire(service);
	/* A close issued after teardown still pins the owner's service. */
	KUNIT_ASSERT_PTR_EQ(test, afk_service_pin(service), service);
	afk_service_put(service); /* owner detaches */
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	KUNIT_EXPECT_EQ(test, service->channel, 1U);
	afk_service_put(service);
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
}

static void afk_service_tag_sequence_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	service->cmd_tag = 0xa9;
	service->cookie = test;
	afk_test_retire(service);
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	KUNIT_EXPECT_EQ(test, service->cmd_tag, (u8)0xa9);
	KUNIT_EXPECT_PTR_EQ(test, service->cookie, NULL);
}

static void afk_service_unconverted_owner_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &permanent_ops, 1));
	afk_test_retire(service);
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
}

static int afk_test_prepare(struct apple_epic_service *service,
			    const char *name, const char *class, s64 unit)
{
	return 0;
}

static const struct apple_epic_service_ops prepared_ops = {
	.name = "prepared",
	.prepare = afk_test_prepare,
	.teardown = dptx_service_unbind,
};

static void afk_service_admission_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &prepared_ops, 1));
	/* Neither callback dispatch nor command callers can observe preparation. */
	KUNIT_EXPECT_FALSE(test, afk_service_matches(service, 1));
	KUNIT_EXPECT_PTR_EQ(test, afk_service_get(service), NULL);
	/* A rejected announcement or failed OPEN consumes no service slot. */
	afk_service_discard(service);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &prepared_ops, 2));
	/* Cookie-less services are valid: admission does not test cookie != NULL. */
	afk_service_publish(service);
	KUNIT_EXPECT_TRUE(test, afk_service_matches(service, 2));
	KUNIT_ASSERT_PTR_EQ(test, afk_service_get(service), service);
	afk_service_put(service);
}

static void dptx_service_identity_test(struct kunit *test)
{
	const char *name = "dcpdptx-port-epic";
	const char *class = "AppleDCPDPTXRemotePort";

	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, 3, true, 3, 1), 0);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, 0, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, -1, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, 3, true, 3, 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(NULL, class, 3, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, NULL, 3, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port("wrong", class, 3, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, "wrong", 3, true, 3, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, 1, false, 3, 2), 1);
	KUNIT_EXPECT_EQ(test, dptx_service_port(name, class, 2, false, 3, 2), -EINVAL);
}

static void dptx_service_duplicate_close_test(struct kunit *test)
{
	struct apple_epic_service *first = test->priv;
	struct apple_epic_service *next;
	struct dptx_port port = {};

	next = kunit_kzalloc(test, sizeof(*next), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, next);
	spin_lock_init(&next->lock);
	init_completion(&port.enable_completion);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(first, NULL, &prepared_ops, 1));
	KUNIT_ASSERT_EQ(test, dptx_service_bind(first, &port, 3), 0);
	/* An observer during preparation/OPEN sees no available port or owner. */
	KUNIT_EXPECT_FALSE(test, dptx_service_available(&port));
	KUNIT_EXPECT_PTR_EQ(test, port.service, NULL);
	KUNIT_EXPECT_PTR_EQ(test, first->cookie, &port);
	/* Failed OPEN does not publish anything and permits a fresh attempt. */
	afk_service_discard(first);
	KUNIT_EXPECT_FALSE(test, port.enabled);
	KUNIT_EXPECT_PTR_EQ(test, port.service, NULL);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(first, NULL, &prepared_ops, 1));
	KUNIT_ASSERT_EQ(test, dptx_service_bind(first, &port, 3), 0);
	afk_service_publish(first);
	KUNIT_EXPECT_FALSE(test, port.enabled);
	dptx_service_publish(first);
	KUNIT_EXPECT_TRUE(test, dptx_service_available(&port));
	KUNIT_EXPECT_PTR_EQ(test, port.service->cookie, &port);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(next, NULL, &prepared_ops, 2));
	KUNIT_EXPECT_EQ(test, dptx_service_bind(next, &port, 3), -EBUSY);
	afk_service_discard(next);
	KUNIT_EXPECT_TRUE(test, port.enabled);
	KUNIT_EXPECT_PTR_EQ(test, port.service, first);
	/* CLOSE invalidates a connected session without publishing a replacement. */
	port.connected = true;
	afk_test_retire(first);
	dptx_service_unbind(first);
	KUNIT_EXPECT_FALSE(test, port.enabled);
	KUNIT_EXPECT_FALSE(test, port.connected);
	KUNIT_EXPECT_PTR_EQ(test, first->cookie, &port);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(next, NULL, &prepared_ops, 3));
	KUNIT_EXPECT_EQ(test, dptx_service_bind(next, &port, 3), -EBUSY);
	afk_service_discard(next);
	/* Old work between validate/connect/request still names the old session. */
	KUNIT_EXPECT_PTR_EQ(test, port.service, first);
	KUNIT_EXPECT_PTR_EQ(test, afk_service_get(port.service), NULL);
	KUNIT_EXPECT_FALSE(test, port.enabled);
}

static void afk_service_retired_channel_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	/* A slot that never served the channel does not know it. */
	KUNIT_EXPECT_FALSE(test, afk_service_retired(service, 1));
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 1));
	/* A live service is found by afk_service_matches(), not here. */
	KUNIT_EXPECT_FALSE(test, afk_service_retired(service, 1));
	/* Retired locally (display unplugged) before the co-processor closes it. */
	afk_test_retire(service);
	KUNIT_EXPECT_FALSE(test, afk_service_matches(service, 1));
	KUNIT_EXPECT_TRUE(test, afk_service_retired(service, 1));
	KUNIT_EXPECT_FALSE(test, afk_service_retired(service, 2));
	/* Reusing the slot forgets the old channel. */
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 2));
	KUNIT_EXPECT_FALSE(test, afk_service_retired(service, 1));
	KUNIT_EXPECT_FALSE(test, afk_service_retired(service, 2));
}

static void afk_service_declined_channel_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;

	/* An announcement whose preparation we declined is closed later too. */
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &prepared_ops, 3));
	afk_service_discard(service);
	KUNIT_EXPECT_FALSE(test, afk_service_matches(service, 3));
	KUNIT_EXPECT_TRUE(test, afk_service_retired(service, 3));
}

static const struct apple_epic_service_ops singleton_video_ops = {
	.name = "singleton-video",
	.reusable = true,
	.singleton = true,
};

static const struct apple_epic_service_ops singleton_audio_ops = {
	.name = "singleton-audio",
	.reusable = true,
	.singleton = true,
};

/*
 * The firmware announces its AV video and audio interfaces again on fresh
 * channels on every display attach and never closes the old ones. Announce
 * them as the endpoint's receive path does: take the first reclaimable
 * slot, then supersede the previous instance. The superseded audio
 * instance stays pinned by its owner until the successor's init drops it.
 */
static struct apple_epic_service *
afk_test_announce(struct apple_epic_service *slots, unsigned int nr,
		  const struct apple_epic_service_ops *ops, u32 channel)
{
	struct apple_epic_service *admitted = NULL;
	unsigned int i;

	/* As afk_recv_handle_init(): admit first, then retire what it replaces. */
	for (i = 0; i < nr && !admitted; i++)
		if (afk_service_reinit(&slots[i], NULL, ops, channel))
			admitted = &slots[i];
	if (!admitted)
		return NULL;
	for (i = 0; i < nr; i++)
		if (&slots[i] != admitted)
			afk_service_supersede(&slots[i], ops, channel);
	return admitted;
}

static void afk_service_singleton_reannounce_test(struct kunit *test)
{
	struct apple_epic_service *slots, *video, *audio, *owned = NULL;
	const unsigned int nr = 4;
	unsigned int i;
	u32 channel = 5;

	slots = kunit_kcalloc(test, nr, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slots);
	for (i = 0; i < nr; i++)
		spin_lock_init(&slots[i].lock);

	/* Many more attaches than slots: the budget stays bounded. */
	for (i = 0; i < 4 * AFK_MAX_CHANNEL; i++, channel += 4) {
		video = afk_test_announce(slots, nr, &singleton_video_ops, channel);
		KUNIT_ASSERT_NOT_NULL(test, video);
		KUNIT_EXPECT_TRUE(test, afk_service_matches(video, channel));
		audio = afk_test_announce(slots, nr, &singleton_audio_ops, channel + 2);
		KUNIT_ASSERT_NOT_NULL(test, audio);
		/* The audio owner pins the new instance and lets go of the old one. */
		KUNIT_ASSERT_PTR_EQ(test, afk_service_get(audio), audio);
		if (owned)
			afk_service_put(owned);
		owned = audio;
	}

	/* A different service is never superseded by a singleton announcement. */
	KUNIT_EXPECT_FALSE(test, afk_service_supersede(owned, &singleton_video_ops, 1));
	/* Nor is the instance announced on the same channel. */
	KUNIT_EXPECT_FALSE(test, afk_service_supersede(owned, &singleton_audio_ops,
						       owned->channel));
	/* Only singleton services are superseded. */
	KUNIT_EXPECT_FALSE(test, afk_service_supersede(owned, &reusable_ops, 1));
	afk_service_put(owned);
}

static void afk_service_supersede_aborts_waiter_test(struct kunit *test)
{
	struct apple_epic_service *slots, *old, *next;
	struct completion comp;
	bool aborted = false;
	const unsigned int nr = 2;
	unsigned int i;

	slots = kunit_kcalloc(test, nr, sizeof(*slots), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, slots);
	for (i = 0; i < nr; i++)
		spin_lock_init(&slots[i].lock);

	old = afk_test_announce(slots, nr, &singleton_audio_ops, 11);
	KUNIT_ASSERT_NOT_NULL(test, old);
	init_completion(&comp);
	set_bit(2, old->cmd_map);
	old->cmds[2].completion = &comp;
	old->cmds[2].aborted = &aborted;
	old->cmds[2].done = false;
	old->cmds[2].free_on_ack = false;
	old->cmds[2].keep_on_abort = false;

	/* Firmware announces channel 15 superseding channel 11 while Close is in flight. */
	next = afk_test_announce(slots, nr, &singleton_audio_ops, 15);
	KUNIT_ASSERT_NOT_NULL(test, next);
	KUNIT_ASSERT_PTR_NE(test, next, old);
	KUNIT_EXPECT_TRUE(test, completion_done(&comp));
	KUNIT_EXPECT_TRUE(test, aborted);
	KUNIT_EXPECT_TRUE(test, old->cmds[2].free_on_ack);
	KUNIT_EXPECT_PTR_EQ(test, old->cmds[2].completion, NULL);
	KUNIT_EXPECT_PTR_EQ(test, old->cmds[2].aborted, NULL);
	/* Slot stays matched and non-reclaimable until the late reply releases cmd_map. */
	KUNIT_EXPECT_TRUE(test, afk_service_matches(old, 11));
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(old, NULL, &singleton_audio_ops, 19));
	clear_bit(2, old->cmd_map);
	KUNIT_EXPECT_FALSE(test, afk_service_matches(old, 11));
	KUNIT_EXPECT_TRUE(test, afk_service_reinit(old, NULL, &singleton_audio_ops, 19));
}

static void afk_service_abort_waiters_rules_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;
	struct completion done_comp, ext26_comp, live_comp;
	bool done_aborted = false, ext26_aborted = false, live_aborted = false;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 7));
	init_completion(&done_comp);
	init_completion(&ext26_comp);
	init_completion(&live_comp);

	/* Slot 0: already done; abort must leave it alone. */
	set_bit(0, service->cmd_map);
	service->cmds[0].done = true;
	service->cmds[0].completion = &done_comp;
	service->cmds[0].aborted = &done_aborted;

	/* Slot 1: keep_on_abort (ext26) wakes waiter without enabling free_on_ack. */
	set_bit(1, service->cmd_map);
	service->cmds[1].keep_on_abort = true;
	service->cmds[1].completion = &ext26_comp;
	service->cmds[1].aborted = &ext26_aborted;

	/* Slot 2: normal in-flight waiter wakes with free_on_ack = true. */
	set_bit(2, service->cmd_map);
	service->cmds[2].completion = &live_comp;
	service->cmds[2].aborted = &live_aborted;

	afk_service_abort_waiters(service);

	KUNIT_EXPECT_FALSE(test, completion_done(&done_comp));
	KUNIT_EXPECT_FALSE(test, done_aborted);
	KUNIT_EXPECT_FALSE(test, service->cmds[0].free_on_ack);

	KUNIT_EXPECT_TRUE(test, completion_done(&ext26_comp));
	KUNIT_EXPECT_TRUE(test, ext26_aborted);
	KUNIT_EXPECT_FALSE(test, service->cmds[1].free_on_ack);

	KUNIT_EXPECT_TRUE(test, completion_done(&live_comp));
	KUNIT_EXPECT_TRUE(test, live_aborted);
	KUNIT_EXPECT_TRUE(test, service->cmds[2].free_on_ack);

	bitmap_zero(service->cmd_map, MAX_PENDING_CMDS);
}

/* Only a command lost with an interface the firmware closed lets the sleep go on. */
static void afk_service_sleep_idle_test(struct kunit *test)
{
	struct apple_epic_service *service = test->priv;
	ktime_t closed = ms_to_ktime(1000);
	ktime_t early = ktime_add_ms(closed, AFK_CLOSED_REPLY_MS - 1);
	ktime_t late = ktime_add_ms(closed, AFK_CLOSED_REPLY_MS);
	struct completion comp;
	unsigned int lost = 0;

	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 7));
	KUNIT_EXPECT_TRUE(test, afk_service_sleep_idle(service, late, &lost));
	KUNIT_EXPECT_EQ(test, lost, 0U);

	/* Timed out on an open interface, or on one only this side retired: held. */
	set_bit(0, service->cmd_map);
	service->cmds[0].free_on_ack = true;
	KUNIT_EXPECT_FALSE(test, afk_service_sleep_idle(service, late, &lost));
	afk_test_retire(service);
	KUNIT_EXPECT_FALSE(test, afk_service_sleep_idle(service, late, &lost));

	/* Closed by the firmware: held only while a late reply may still come. */
	service->fw_closed = true;
	service->fw_closed_at = closed;
	KUNIT_EXPECT_FALSE(test, afk_service_sleep_idle(service, early, &lost));
	KUNIT_EXPECT_EQ(test, lost, 0U);
	KUNIT_EXPECT_TRUE(test, afk_service_sleep_idle(service, late, &lost));
	KUNIT_EXPECT_EQ(test, lost, 1U);
	/* The slot stays reserved for the late reply. */
	KUNIT_EXPECT_TRUE(test, test_bit(0, service->cmd_map));
	KUNIT_EXPECT_FALSE(test, afk_service_reinit(service, NULL, &reusable_ops, 8));

	/* Somebody still waits for it, or its late reply frees nothing: held. */
	init_completion(&comp);
	service->cmds[0].completion = &comp;
	KUNIT_EXPECT_FALSE(test, afk_service_sleep_idle(service, late, &lost));
	service->cmds[0].completion = NULL;
	service->cmds[0].free_on_ack = false;
	KUNIT_EXPECT_FALSE(test, afk_service_sleep_idle(service, late, &lost));

	/* A reused slot starts without the old close. */
	clear_bit(0, service->cmd_map);
	KUNIT_ASSERT_TRUE(test, afk_service_reinit(service, NULL, &reusable_ops, 8));
	KUNIT_EXPECT_FALSE(test, service->fw_closed);
}

#if IS_ENABLED(CONFIG_DRM_APPLE)

#define AFK_TEST_RBEP_GETBUF		0x89ULL
#define AFK_TEST_RBEP_INIT_RX		0x8bULL
#define AFK_TEST_RBEP_SHUTDOWN		0xc0ULL

struct afk_kunit_env {
	struct device *dev;
	struct apple_dcp *dcp;
	void *devres_group;
	struct apple_dcp_afkep *ep;
	bool ack_shutdown;
};

static struct afk_kunit_env *afk_kunit_active_env;

static int afk_kunit_send(struct apple_dcp *dcp, u8 endpoint, u64 message)
{
	struct afk_kunit_env *env = afk_kunit_active_env;
	u16 type = message >> 48;

	if (env && env->dcp == dcp && env->ack_shutdown &&
	    type == AFK_TEST_RBEP_SHUTDOWN)
		complete_all(&env->ep->stopped);
	return 0;
}

static void afk_kunit_release_env(void *data)
{
	struct afk_kunit_env *env = data;

	if (afk_kunit_active_env == env)
		afk_kunit_active_env = NULL;
	if (env->devres_group) {
		devres_release_group(env->dev, env->devres_group);
		env->devres_group = NULL;
	}
}

static struct afk_kunit_env *afk_kunit_setup_env(struct kunit *test)
{
	struct afk_kunit_env *env;

	env = kunit_kzalloc(test, sizeof(*env), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env);
	env->dev = kunit_device_register(test, "afk-kunit");
	KUNIT_ASSERT_FALSE(test, IS_ERR(env->dev));
	KUNIT_ASSERT_EQ(test, dma_coerce_mask_and_coherent(env->dev, DMA_BIT_MASK(64)), 0);

	env->dcp = kunit_kzalloc(test, sizeof(*env->dcp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env->dcp);
	env->dcp->dev = env->dev;
	spin_lock_init(&env->dcp->afk_tx_lock);
	env->dcp->test_send = afk_kunit_send;

	env->devres_group = devres_open_group(env->dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, env->devres_group);
	afk_kunit_active_env = env;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, afk_kunit_release_env, env), 0);

	env->ep = afk_init(env->dcp, 0x20, NULL);
	KUNIT_ASSERT_FALSE(test, IS_ERR(env->ep));
	return env;
}

struct afk_kunit_busy_work {
	struct work_struct work;
	struct apple_dcp_afkep *ep;
	struct completion entered;
	bool valid;
};

static void afk_kunit_busy_worker(struct work_struct *work)
{
	struct afk_kunit_busy_work *bw = container_of(work, struct afk_kunit_busy_work, work);
	struct apple_dcp_afkep *ep = bw->ep;

	complete(&bw->entered);
	msleep(30);
	if (ep->rx_scratch && ep->bfr &&
	    ((u8 *)ep->rx_scratch)[0] == 0x5a &&
	    ((u8 *)ep->bfr)[64] == 0xa5) {
		((u8 *)ep->rx_scratch)[1] = 0x3c;
		((u8 *)ep->bfr)[65] = 0xc3;
		bw->valid = true;
	}
}

/*
 * devres unwind must stop ep->wq before freeing ep->rx_scratch and ep->bfr,
 * even though both buffers are allocated asynchronously on ep->wq after
 * afk_init() registered afk_release_context().
 */
static void afk_devres_teardown_drains_wq_before_free_test(struct kunit *test)
{
	struct afk_kunit_env *env = afk_kunit_setup_env(test);
	struct apple_dcp_afkep *ep = env->ep;
	struct afk_kunit_busy_work *bw;
	u64 getbuf_msg, init_rx_msg;

	/* GETBUF: size = 0x40 << 6 (4096 bytes), tag = 1. */
	getbuf_msg = (AFK_TEST_RBEP_GETBUF << 48) | (0x40ULL << 16) | 1ULL;
	KUNIT_ASSERT_EQ(test, afk_receive_message(ep, getbuf_msg), 0);
	flush_workqueue(ep->wq);
	KUNIT_ASSERT_NOT_NULL(test, ep->bfr);
	KUNIT_EXPECT_TRUE(test, ep->bfr_owned);
	KUNIT_EXPECT_EQ(test, ep->bfr_size, 0x1000UL);

	/* Header bufsz = 0x400 with total size = 0x4c0 (0x13 << 6) -> stride 0x40. */
	*(__le32 *)ep->bfr = cpu_to_le32(0x400);
	init_rx_msg = (AFK_TEST_RBEP_INIT_RX << 48) | (0x13ULL << 16) | 1ULL;
	KUNIT_ASSERT_EQ(test, afk_receive_message(ep, init_rx_msg), 0);
	flush_workqueue(ep->wq);
	KUNIT_ASSERT_NOT_NULL(test, ep->rx_scratch);
	KUNIT_EXPECT_TRUE(test, ep->rxbfr.ready);

	((u8 *)ep->rx_scratch)[0] = 0x5a;
	((u8 *)ep->bfr)[64] = 0xa5;

	bw = kunit_kzalloc(test, sizeof(*bw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bw);
	bw->ep = ep;
	init_completion(&bw->entered);
	INIT_WORK(&bw->work, afk_kunit_busy_worker);
	queue_work(ep->wq, &bw->work);
	KUNIT_ASSERT_NE(test, wait_for_completion_timeout(&bw->entered, HZ), 0UL);

	/*
	 * Releasing the devres group while bw is active on ep->wq must drain
	 * ep->wq inside afk_release_context() before rx_scratch or bfr is freed.
	 */
	devres_release_group(env->dev, env->devres_group);
	env->devres_group = NULL;

	KUNIT_EXPECT_TRUE(test, bw->valid);
}

/*
 * afk_shutdown() with a firmware shutdown ACK (or confirmed down firmware)
 * must reclaim orphaned free_on_ack command DMA buffers and free ep->bfr,
 * while preserving non-free_on_ack slots.
 */
static void afk_shutdown_reclaims_orphaned_cmds_and_bfr_test(struct kunit *test)
{
	struct afk_kunit_env *env = afk_kunit_setup_env(test);
	struct apple_dcp_afkep *ep = env->ep;
	struct apple_epic_service *svc = &ep->services[0];
	dma_addr_t rx_dma, tx_dma;
	void *rxbuf, *txbuf;

	env->ack_shutdown = true;

	ep->bfr = dma_alloc_coherent(env->dev, 0x1000, &ep->bfr_dma, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep->bfr);
	ep->bfr_size = 0x1000;
	ep->bfr_owned = true;
	ep->rxbfr.ready = true;
	ep->rx_scratch = kmalloc(0x400, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep->rx_scratch);

	rxbuf = dma_alloc_coherent(env->dev, 0x100, &rx_dma, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rxbuf);
	txbuf = dma_alloc_coherent(env->dev, 0x100, &tx_dma, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, txbuf);

	/* Slot 0: orphaned free_on_ack command with coherent DMA buffers. */
	__set_bit(0, svc->cmd_map);
	svc->cmds[0].free_on_ack = true;
	svc->cmds[0].completion = NULL;
	svc->cmds[0].rxbuf = rxbuf;
	svc->cmds[0].rxbuf_dma = rx_dma;
	svc->cmds[0].rxlen = 0x100;
	svc->cmds[0].txbuf = txbuf;
	svc->cmds[0].txbuf_dma = tx_dma;
	svc->cmds[0].txlen = 0x100;

	/* Slot 1: ext26-style pinned slot (free_on_ack == false) stays untouched. */
	__set_bit(1, svc->cmd_map);
	svc->cmds[1].free_on_ack = false;
	svc->cmds[1].completion = NULL;

	afk_shutdown(ep);

	KUNIT_EXPECT_NULL(test, ep->wq);
	KUNIT_EXPECT_NULL(test, ep->rx_scratch);
	KUNIT_EXPECT_NULL(test, ep->bfr);
	KUNIT_EXPECT_FALSE(test, ep->bfr_owned);
	KUNIT_EXPECT_FALSE(test, ep->rxbfr.ready);
	KUNIT_EXPECT_FALSE(test, test_bit(0, svc->cmd_map));
	KUNIT_EXPECT_FALSE(test, svc->cmds[0].free_on_ack);
	KUNIT_EXPECT_NULL(test, svc->cmds[0].rxbuf);
	KUNIT_EXPECT_NULL(test, svc->cmds[0].txbuf);
	KUNIT_EXPECT_TRUE(test, test_bit(1, svc->cmd_map));

	__clear_bit(1, svc->cmd_map);
}

/*
 * When shutdown is not acknowledged by live firmware (and neither crashed nor
 * s2r_fw_down), afk_shutdown() must keep DMA buffers mapped until firmware
 * teardown completes (dcp->rtk == NULL at devres release).
 */
static void afk_shutdown_unacked_preserves_dma_until_release_test(struct kunit *test)
{
	struct afk_kunit_env *env = afk_kunit_setup_env(test);
	struct apple_dcp_afkep *ep = env->ep;
	struct apple_epic_service *svc = &ep->services[0];
	dma_addr_t tx_dma;
	void *txbuf;

	/* Non-NULL sentinel simulates live RTKit during an unacked shutdown. */
	env->dcp->rtk = (struct apple_rtkit *)(uintptr_t)0x1;
	ep->tx_paused = true;

	ep->bfr = dma_alloc_coherent(env->dev, 0x1000, &ep->bfr_dma, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep->bfr);
	ep->bfr_size = 0x1000;
	ep->bfr_owned = true;
	ep->rx_scratch = kmalloc(0x400, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ep->rx_scratch);

	txbuf = dma_alloc_coherent(env->dev, 0x100, &tx_dma, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, txbuf);
	__set_bit(0, svc->cmd_map);
	svc->cmds[0].free_on_ack = true;
	svc->cmds[0].completion = NULL;
	svc->cmds[0].txbuf = txbuf;
	svc->cmds[0].txbuf_dma = tx_dma;
	svc->cmds[0].txlen = 0x100;

	afk_shutdown(ep);

	KUNIT_EXPECT_NULL(test, ep->wq);
	KUNIT_EXPECT_NULL(test, ep->rx_scratch);
	KUNIT_EXPECT_NOT_NULL(test, ep->bfr);
	KUNIT_EXPECT_TRUE(test, test_bit(0, svc->cmd_map));
	KUNIT_EXPECT_TRUE(test, svc->cmds[0].free_on_ack);

	/* Once RTKit is gone, devres release reclaims both ep->bfr and slot 0. */
	env->dcp->rtk = NULL;
	devres_release_group(env->dev, env->devres_group);
	env->devres_group = NULL;
}

static void afk_kunit_remove_debugfs(void *data)
{
	debugfs_remove_recursive(data);
}

/*
 * afkep->debugfs_entry is borrowed from dcp->ep_debugfs[]: afk_quiesce() must
 * remove only child service entries and leave the parent directory intact.
 */
static void afk_quiesce_preserves_parent_debugfs_test(struct kunit *test)
{
	struct afk_kunit_env *env = afk_kunit_setup_env(test);
	struct apple_dcp_afkep *ep = env->ep;
	struct dentry *parent, *child, *found, *recreated;

	if (!IS_ENABLED(CONFIG_DEBUG_FS))
		kunit_skip(test, "CONFIG_DEBUG_FS is disabled");

	parent = debugfs_create_dir("afk-kunit-parent", NULL);
	if (IS_ERR_OR_NULL(parent))
		kunit_skip(test, "debugfs_create_dir unavailable");
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, afk_kunit_remove_debugfs, parent), 0);

	child = debugfs_create_dir("DCPAVAudioInterface", parent);
	KUNIT_ASSERT_FALSE(test, IS_ERR_OR_NULL(child));

	ep->debugfs_entry = parent;
	ep->services[0].debugfs.entry = child;

	afk_quiesce(ep);

	KUNIT_EXPECT_NULL(test, ep->debugfs_entry);
	KUNIT_EXPECT_NULL(test, ep->services[0].debugfs.entry);

	found = debugfs_lookup("DCPAVAudioInterface", parent);
	KUNIT_EXPECT_NULL(test, found);
	if (found)
		dput(found);

	found = debugfs_lookup("afk-kunit-parent", NULL);
	KUNIT_EXPECT_PTR_EQ(test, found, parent);
	if (found)
		dput(found);

	recreated = debugfs_create_dir("DCPAVAudioInterface", parent);
	KUNIT_EXPECT_FALSE(test, IS_ERR_OR_NULL(recreated));
}

#endif

static struct kunit_case afk_service_cases[] = {
	KUNIT_CASE(afk_service_admission_test),
	KUNIT_CASE(dptx_service_identity_test),
	KUNIT_CASE(dptx_service_duplicate_close_test),
	KUNIT_CASE(afk_service_many_generations_test),
	KUNIT_CASE(afk_service_singleton_reannounce_test),
	KUNIT_CASE(afk_service_supersede_aborts_waiter_test),
	KUNIT_CASE(afk_service_abort_waiters_rules_test),
	KUNIT_CASE(afk_service_sleep_idle_test),
	KUNIT_CASE(afk_service_reader_pin_test),
	KUNIT_CASE(afk_service_pending_reply_test),
	KUNIT_CASE(afk_service_completed_reader_test),
	KUNIT_CASE(afk_service_close_pin_test),
	KUNIT_CASE(afk_service_tag_sequence_test),
	KUNIT_CASE(afk_service_unconverted_owner_test),
	KUNIT_CASE(afk_service_retired_channel_test),
	KUNIT_CASE(afk_service_declined_channel_test),
#if IS_ENABLED(CONFIG_DRM_APPLE)
	KUNIT_CASE(afk_devres_teardown_drains_wq_before_free_test),
	KUNIT_CASE(afk_shutdown_reclaims_orphaned_cmds_and_bfr_test),
	KUNIT_CASE(afk_shutdown_unacked_preserves_dma_until_release_test),
	KUNIT_CASE(afk_quiesce_preserves_parent_debugfs_test),
#endif
	{ }
};

static struct kunit_suite afk_service_suite = {
	.name = "apple-afk-service-lifetime",
	.init = afk_service_test_init,
	.test_cases = afk_service_cases,
};

kunit_test_suite(afk_service_suite);
MODULE_DESCRIPTION("KUnit tests for the Apple AFK EPIC service lifetime");
MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_LICENSE("Dual MIT/GPL");
