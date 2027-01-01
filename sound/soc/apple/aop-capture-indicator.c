// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Capture privacy gate shared by the Apple AOP microphone drivers.
 *
 * A microphone node that names the display next to it in its
 * "apple,lpai-indicator" (low-power microphone) or "apple,hpai-indicator"
 * (microphone array) property captures only once the capture privacy core
 * admitted it (include/linux/capture_privacy.h). The drivers call these
 * helpers from sleepable PCM callbacks, before the firmware starts the
 * microphone and after it confirmed the microphone stopped.
 */
#include <linux/device.h>
#include <linux/capture_privacy.h>
#include <linux/of.h>

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <kunit/static_stub.h>

static bool aop_ind_of_property_present(const struct device_node *np, const char *prop)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_of_property_present, np, prop);
	return of_property_present(np, prop);
}

static struct device_node *aop_ind_of_parse_phandle(const struct device_node *np,
						    const char *prop, int index)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_of_parse_phandle, np, prop, index);
	return of_parse_phandle(np, prop, index);
}

static void aop_ind_of_node_put(struct device_node *np)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_of_node_put, np);
	of_node_put(np);
}

static struct capture_privacy_handle *
aop_ind_cp_acquire(struct device *dev, struct fwnode_handle *fwnode,
		   enum capture_privacy_kind kind,
		   const struct capture_privacy_consumer_ops *ops, void *data)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_cp_acquire, dev, fwnode, kind, ops, data);
	return capture_privacy_acquire(dev, fwnode, kind, ops, data);
}

static void aop_ind_cp_release(struct capture_privacy_handle *h)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_cp_release, h);
	capture_privacy_release(h);
}

static enum capture_privacy_cover aop_ind_cp_cover(struct capture_privacy_handle *h)
{
	KUNIT_STATIC_STUB_REDIRECT(aop_ind_cp_cover, h);
	return capture_privacy_cover(h);
}

#define of_property_present(np, prop) aop_ind_of_property_present(np, prop)
#define of_parse_phandle(np, prop, idx) aop_ind_of_parse_phandle(np, prop, idx)
#define of_node_put(np) aop_ind_of_node_put(np)
#define capture_privacy_acquire(dev, fw, kind, ops, data) \
	aop_ind_cp_acquire(dev, fw, kind, ops, data)
#define capture_privacy_release(h) aop_ind_cp_release(h)
#define capture_privacy_cover(h) aop_ind_cp_cover(h)
#endif

#include "aop-capture-owner.h"

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#undef of_property_present
#undef of_parse_phandle
#undef of_node_put
#undef capture_privacy_acquire
#undef capture_privacy_release
#undef capture_privacy_cover
#endif

int apple_aop_lpai_indicator_set(struct device *dev, bool on);
int apple_aop_hpai_indicator_set(struct device *dev, bool on);
int apple_aop_lpai_pcm_owner(struct device *dev, struct snd_pcm *pcm);
int apple_aop_hpai_pcm_owner(struct device *dev, struct snd_pcm *pcm);

/*
 * Return 0 when capture activity is held or released. A wired gate can
 * refuse admission with a negative error if the panel cannot show it.
 */
int apple_aop_lpai_indicator_set(struct device *dev, bool on)
{
	return aop_capture_gate(dev, "apple,lpai-indicator", CAPTURE_PRIVACY_MIC_RAW, on);
}

int apple_aop_hpai_indicator_set(struct device *dev, bool on)
{
	return aop_capture_gate(dev, "apple,hpai-indicator", CAPTURE_PRIVACY_MIC, on);
}

/*
 * Before snd_card_register(): advertise ownership on the capture PCM.
 */
int apple_aop_lpai_pcm_owner(struct device *dev, struct snd_pcm *pcm)
{
	return aop_capture_pcm_mark_owner(dev, pcm, "apple,lpai-indicator");
}

int apple_aop_hpai_pcm_owner(struct device *dev, struct snd_pcm *pcm)
{
	return aop_capture_pcm_mark_owner(dev, pcm, "apple,hpai-indicator");
}

#if IS_BUILTIN(CONFIG_KUNIT) && !defined(MODULE)
#include <linux/completion.h>
#include <linux/delay.h>
#include <kunit/device.h>
#include <kunit/test.h>

struct aop_capture_test_state {
	struct device *dev;
	struct device_node *fake_np;
	const char *prop;
	struct aop_capture_gate_slot *gate;
	struct aop_capture_activity *activity;
	struct capture_privacy_handle *next_handle;
	enum capture_privacy_cover initial_cover;
	bool cover_during_acquire;
	bool revoke_during_acquire;
	bool revoke_during_cover;
	bool cover_race_to_desktop;
	unsigned int acquire_calls;
	unsigned int release_calls;
	unsigned int cover_calls;
};

static bool aop_capture_test_stub_has_prop(const struct device_node *np, const char *prop)
{
	return true;
}

static struct device_node *
aop_capture_test_stub_parse_phandle(const struct device_node *np, const char *prop, int index)
{
	struct aop_capture_test_state *st = kunit_get_current_test()->priv;

	return st->fake_np;
}

static void aop_capture_test_stub_node_put(struct device_node *np)
{
}

static struct capture_privacy_handle *
aop_capture_test_stub_acquire(struct device *dev, struct fwnode_handle *fwnode,
			      enum capture_privacy_kind kind,
			      const struct capture_privacy_consumer_ops *ops, void *data)
{
	struct aop_capture_test_state *st = kunit_get_current_test()->priv;
	struct aop_capture_gate_slot *slot = data;

	st->gate = slot;
	st->acquire_calls++;
	if (st->cover_during_acquire)
		ops->cover_changed(data, CAPTURE_PRIVACY_COVER_DESKTOP);
	if (st->revoke_during_acquire)
		ops->revoke(data);
	return st->next_handle;
}

static void aop_capture_test_stub_release(struct capture_privacy_handle *h)
{
	struct aop_capture_test_state *st = kunit_get_current_test()->priv;

	st->release_calls++;
}

static enum capture_privacy_cover
aop_capture_test_stub_cover(struct capture_privacy_handle *h)
{
	struct aop_capture_test_state *st = kunit_get_current_test()->priv;
	enum capture_privacy_cover cover = st->initial_cover;

	st->cover_calls++;
	if (st->cover_race_to_desktop)
		aop_capture_privacy_cover(st->gate, CAPTURE_PRIVACY_COVER_DESKTOP);
	if (st->revoke_during_cover)
		aop_capture_privacy_revoke(st->gate);
	return cover;
}

static void aop_capture_test_setup(struct kunit *test, struct aop_capture_test_state *st,
				   const char *prop)
{
	struct device *dev;

	dev = kunit_device_register(test, "aop-capture-indicator-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	st->fake_np = kunit_kzalloc(test, sizeof(*st->fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st->fake_np);

	st->dev = dev;
	st->prop = prop;
	test->priv = st;

	scoped_guard(mutex, &aop_capture_owner_lock) {
		st->activity = &aop_capture_activity[0];
		*st->activity = (struct aop_capture_activity){
			.mic = dev,
			.prop = prop,
			.pcm = get_device(dev),
			.no_indicator_route = false,
		};
	}

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);
	kunit_activate_static_stub(test, aop_ind_cp_acquire,
				   aop_capture_test_stub_acquire);
	kunit_activate_static_stub(test, aop_ind_cp_release,
				   aop_capture_test_stub_release);
	kunit_activate_static_stub(test, aop_ind_cp_cover,
				   aop_capture_test_stub_cover);
}

static void aop_capture_test_cleanup(struct aop_capture_test_state *st)
{
	if (st->gate)
		aop_capture_gate_drop(st->gate);
	if (st->activity)
		aop_capture_activity_drop(st->activity);
}

static void aop_capture_test_revoke_during_acquire(struct kunit *test)
{
	struct aop_capture_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x1234,
		.initial_cover = CAPTURE_PRIVACY_COVER_KERNEL,
		.cover_during_acquire = true,
		.revoke_during_acquire = true,
	};

	aop_capture_test_setup(test, &st, "apple,hpai-indicator");

	KUNIT_EXPECT_EQ(test, apple_aop_hpai_indicator_set(st.dev, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, st.acquire_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.cover_calls, 0U);
	KUNIT_ASSERT_NOT_NULL(test, st.gate);
	KUNIT_EXPECT_NULL(test, st.gate->h);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(st.gate->revoked));
	KUNIT_EXPECT_FALSE(test, st.activity->active);

	aop_capture_test_cleanup(&st);
}

static void aop_capture_test_revoke_between_acquire_and_cover(struct kunit *test)
{
	struct aop_capture_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x2345,
		.initial_cover = CAPTURE_PRIVACY_COVER_NONE,
		.revoke_during_cover = true,
	};

	aop_capture_test_setup(test, &st, "apple,lpai-indicator");

	KUNIT_EXPECT_EQ(test, apple_aop_lpai_indicator_set(st.dev, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, st.acquire_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.cover_calls, 1U);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
	KUNIT_ASSERT_NOT_NULL(test, st.gate);
	KUNIT_EXPECT_NULL(test, st.gate->h);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(st.gate->revoked));
	KUNIT_EXPECT_FALSE(test, st.activity->active);

	aop_capture_test_cleanup(&st);
}

static void aop_capture_test_cover_race_preserves_latest(struct kunit *test)
{
	struct aop_capture_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x3456,
		.initial_cover = CAPTURE_PRIVACY_COVER_KERNEL,
		.cover_race_to_desktop = true,
	};

	aop_capture_test_setup(test, &st, "apple,hpai-indicator");

	KUNIT_ASSERT_EQ(test, apple_aop_hpai_indicator_set(st.dev, true), 0);
	KUNIT_ASSERT_NOT_NULL(test, st.gate);
	KUNIT_EXPECT_PTR_EQ(test, st.gate->h, st.next_handle);
	KUNIT_EXPECT_TRUE(test, st.activity->active);
	KUNIT_EXPECT_TRUE(test, st.activity->desktop);
	KUNIT_EXPECT_TRUE(test, st.activity->cover_updated);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(st.gate->revoked));

	/* Runtime cover update transitions cleanly while active. */
	aop_capture_privacy_cover(st.gate, CAPTURE_PRIVACY_COVER_KERNEL);
	KUNIT_EXPECT_TRUE(test, st.activity->active);
	KUNIT_EXPECT_FALSE(test, st.activity->desktop);

	/* Release resets activity and cover_updated for the next admission. */
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_indicator_set(st.dev, false), 0);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
	KUNIT_EXPECT_NULL(test, st.gate->h);
	KUNIT_EXPECT_FALSE(test, st.activity->active);
	KUNIT_EXPECT_FALSE(test, st.activity->desktop);
	KUNIT_EXPECT_FALSE(test, st.activity->cover_updated);

	/* Re-acquire without a cover race adopts the fresh snapshot. */
	st.next_handle = (struct capture_privacy_handle *)0x4567;
	st.cover_race_to_desktop = false;
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_indicator_set(st.dev, true), 0);
	KUNIT_EXPECT_PTR_EQ(test, st.gate->h, st.next_handle);
	KUNIT_EXPECT_TRUE(test, st.activity->active);
	KUNIT_EXPECT_FALSE(test, st.activity->desktop);

	aop_capture_test_cleanup(&st);
	KUNIT_EXPECT_EQ(test, st.release_calls, 2U);
}

static void aop_capture_test_cover_while_inactive_does_not_activate(struct kunit *test)
{
	struct aop_capture_test_state st = {
		.next_handle = (struct capture_privacy_handle *)0x5678,
		.initial_cover = CAPTURE_PRIVACY_COVER_KERNEL,
	};
	struct aop_capture_gate_slot dummy = {
		.mic = NULL,
		.prop = "apple,lpai-indicator",
	};

	aop_capture_test_setup(test, &st, "apple,lpai-indicator");
	dummy.mic = st.dev;

	/* Cover callback while inactive must not flip capture_active to 1. */
	aop_capture_privacy_cover(&dummy, CAPTURE_PRIVACY_COVER_DESKTOP);
	KUNIT_EXPECT_FALSE(test, st.activity->active);
	KUNIT_EXPECT_TRUE(test, st.activity->desktop);
	KUNIT_EXPECT_TRUE(test, st.activity->cover_updated);

	/* Next acquire clears stale cover_updated before calling acquire. */
	KUNIT_ASSERT_EQ(test, apple_aop_lpai_indicator_set(st.dev, true), 0);
	KUNIT_EXPECT_TRUE(test, st.activity->active);
	KUNIT_EXPECT_FALSE(test, st.activity->desktop);

	aop_capture_test_cleanup(&st);
	KUNIT_EXPECT_EQ(test, st.release_calls, 1U);
}

static void aop_capture_test_nop_release(struct device *dev)
{
}

static void aop_capture_test_card_free_action(void *data)
{
	snd_card_free(data);
}

static void aop_capture_test_flush_work_action(void *data)
{
	flush_work(data);
}

static void aop_capture_test_restore_owner_groups(void *data)
{
	const struct attribute_group **saved = data;

	guard(mutex)(&aop_capture_owner_lock);
	memcpy(aop_capture_owner_groups, saved, sizeof(aop_capture_owner_groups));
}

static void aop_capture_test_isolate_globals(struct kunit *test)
{
	const struct attribute_group **saved;
	bool busy = false;
	unsigned int i;

	scoped_guard(mutex, &aop_capture_gate_lock) {
		for (i = 0; i < AOP_CAPTURE_GATE_SLOTS; i++) {
			if (aop_capture_gates[i].mic) {
				busy = true;
				break;
			}
		}
	}
	if (!busy) {
		scoped_guard(mutex, &aop_capture_owner_lock) {
			for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++) {
				if (aop_capture_activity[i].mic) {
					busy = true;
					break;
				}
			}
		}
	}
	if (busy)
		kunit_skip(test, "live AOP capture gate/activity slot already active");

	saved = kunit_kzalloc(test, sizeof(aop_capture_owner_groups), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);

	scoped_guard(mutex, &aop_capture_owner_lock) {
		memcpy(saved, aop_capture_owner_groups, sizeof(aop_capture_owner_groups));
		memset(aop_capture_owner_groups, 0, sizeof(aop_capture_owner_groups));
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  aop_capture_test_restore_owner_groups,
						  saved),
			0);
}

struct aop_capture_order_ctx {
	struct aop_capture_gate_slot *slot;
	struct snd_pcm *pcm;
	bool pcm_disconnected;
	bool pcm_freed;
	bool detached_before_pcm_disconnect;
	bool detached_before_pcm_free;
};

static int aop_capture_test_pcm_disconnect(struct snd_device *device)
{
	struct aop_capture_order_ctx *ctx = device->device_data;

	ctx->pcm_disconnected = true;
	if (ctx->slot)
		ctx->detached_before_pcm_disconnect = !READ_ONCE(ctx->slot->pcm);
	return 0;
}

static int aop_capture_test_pcm_free(struct snd_device *device)
{
	struct aop_capture_order_ctx *ctx = device->device_data;

	ctx->pcm_freed = true;
	if (ctx->slot)
		ctx->detached_before_pcm_free = !READ_ONCE(ctx->slot->pcm);
	return 0;
}

static const struct snd_device_ops aop_capture_test_pcm_ops = {
	.dev_disconnect = aop_capture_test_pcm_disconnect,
	.dev_free = aop_capture_test_pcm_free,
};

static void aop_capture_test_card_teardown_order_before_pcm(struct kunit *test)
{
	struct aop_capture_test_state st = {};
	struct aop_capture_order_ctx *ctx;
	struct snd_card *card = NULL;
	struct snd_pcm *pcm;
	struct device *dev, *kdev;
	struct aop_capture_gate_slot *slot;

	aop_capture_test_isolate_globals(test);

	/* Allocate ctx/kdev/pcm before dev and card so LIFO teardown runs safely. */
	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	kdev = kunit_kzalloc(test, sizeof(*kdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kdev);
	device_initialize(kdev);
	kdev->release = aop_capture_test_nop_release;
	pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	st.fake_np = kunit_kzalloc(test, sizeof(*st.fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st.fake_np);
	test->priv = &st;

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);

	dev = kunit_device_register(test, "aop-order-mic");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	KUNIT_ASSERT_EQ(test, snd_card_new(dev, -1, NULL, THIS_MODULE, 0, &card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card),
			0);
	pcm->card = card;
	pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev;

	KUNIT_ASSERT_EQ(test, snd_device_new(card, SNDRV_DEV_PCM, ctx,
					     &aop_capture_test_pcm_ops), 0);
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm), 0);

	scoped_guard(mutex, &aop_capture_gate_lock)
		slot = aop_capture_gate_slot(dev, "apple,hpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, slot);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(slot->pcm), pcm);
	ctx->slot = slot;
	ctx->pcm = pcm;

	KUNIT_ASSERT_EQ(test, snd_card_register(card), 0);
	snd_device_disconnect_all(card);
	KUNIT_EXPECT_TRUE(test, ctx->pcm_disconnected);
	KUNIT_EXPECT_TRUE(test, ctx->detached_before_pcm_disconnect);
	KUNIT_EXPECT_NULL(test, READ_ONCE(slot->pcm));

	/* Re-attach to verify Pass 1 of snd_device_free_all() also runs before SNDRV_DEV_PCM. */
	WRITE_ONCE(slot->pcm, pcm);
	kunit_release_action(test, aop_capture_test_card_free_action, card);
	KUNIT_EXPECT_TRUE(test, ctx->pcm_freed);
	KUNIT_EXPECT_TRUE(test, ctx->detached_before_pcm_free);
}

struct aop_capture_drain_ctx {
	struct work_struct work;
	struct completion entered;
	atomic_t revoke_done;
	atomic_t pcm_freed;
	bool saw_freed_in_revoke;
};

static void aop_capture_test_hold_revoke_work(struct work_struct *work)
{
	struct aop_capture_drain_ctx *ctx =
		container_of(work, struct aop_capture_drain_ctx, work);

	guard(mutex)(&aop_capture_revoke_lock);
	complete(&ctx->entered);
	msleep(25);
	if (atomic_read_acquire(&ctx->pcm_freed))
		ctx->saw_freed_in_revoke = true;
	atomic_set_release(&ctx->revoke_done, 1);
}

static void aop_capture_test_concurrent_drop_and_detach_drains_revoke(struct kunit *test)
{
	struct aop_capture_test_state st = {};
	struct aop_capture_drain_ctx *dctx;
	struct snd_card *card = NULL;
	struct snd_pcm *pcm;
	struct device *dev, *kdev;
	struct aop_capture_gate_slot *slot;

	aop_capture_test_isolate_globals(test);

	dctx = kunit_kzalloc(test, sizeof(*dctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dctx);
	kdev = kunit_kzalloc(test, sizeof(*kdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kdev);
	device_initialize(kdev);
	kdev->release = aop_capture_test_nop_release;
	pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	st.fake_np = kunit_kzalloc(test, sizeof(*st.fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st.fake_np);
	test->priv = &st;

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);

	dev = kunit_device_register(test, "aop-drain-mic");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	KUNIT_ASSERT_EQ(test, snd_card_new(dev, -1, NULL, THIS_MODULE, 0, &card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card),
			0);
	pcm->card = card;
	pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev;
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm), 0);
	KUNIT_ASSERT_EQ(test, snd_card_register(card), 0);

	scoped_guard(mutex, &aop_capture_gate_lock)
		slot = aop_capture_gate_slot(dev, "apple,hpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, slot);

	init_completion(&dctx->entered);
	INIT_WORK(&dctx->work, aop_capture_test_hold_revoke_work);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_flush_work_action,
						  &dctx->work),
			0);
	schedule_work(&dctx->work);
	KUNIT_ASSERT_GT(test,
			wait_for_completion_timeout(&dctx->entered, msecs_to_jiffies(1000)), 0UL);

	/*
	 * Simulate aop_capture_gate_drop() clearing slot->pcm before card teardown
	 * runs: card disconnect/free must still wait for the in-flight revoke worker
	 * holding aop_capture_revoke_lock before freeing the PCM.
	 */
	scoped_guard(mutex, &aop_capture_gate_lock)
		WRITE_ONCE(slot->pcm, NULL);

	snd_device_disconnect_all(card);
	atomic_set_release(&dctx->pcm_freed, 1);
	KUNIT_EXPECT_EQ(test, atomic_read_acquire(&dctx->revoke_done), 1);
	KUNIT_EXPECT_FALSE(test, dctx->saw_freed_in_revoke);

	kunit_release_action(test, aop_capture_test_flush_work_action, &dctx->work);
	kunit_release_action(test, aop_capture_test_card_free_action, card);
}

static void aop_capture_test_slot_reuse_does_not_detach_new_pcm(struct kunit *test)
{
	struct aop_capture_test_state st = {};
	struct snd_card *card1 = NULL, *card2 = NULL;
	struct snd_pcm *pcm1, *pcm2;
	struct device *card_parent, *dev1, *dev2, *kdev1, *kdev2;
	struct aop_capture_gate_slot *slot1, *slot2;

	aop_capture_test_isolate_globals(test);

	kdev1 = kunit_kzalloc(test, sizeof(*kdev1), GFP_KERNEL);
	kdev2 = kunit_kzalloc(test, sizeof(*kdev2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kdev1);
	KUNIT_ASSERT_NOT_NULL(test, kdev2);
	device_initialize(kdev1);
	device_initialize(kdev2);
	kdev1->release = aop_capture_test_nop_release;
	kdev2->release = aop_capture_test_nop_release;
	pcm1 = kunit_kzalloc(test, sizeof(*pcm1), GFP_KERNEL);
	pcm2 = kunit_kzalloc(test, sizeof(*pcm2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm1);
	KUNIT_ASSERT_NOT_NULL(test, pcm2);
	st.fake_np = kunit_kzalloc(test, sizeof(*st.fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st.fake_np);
	test->priv = &st;

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);

	card_parent = kunit_device_register(test, "aop-reuse-card-parent");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, card_parent);
	dev1 = kunit_device_register(test, "aop-reuse-mic1");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev1);
	dev2 = kunit_device_register(test, "aop-reuse-mic2");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev2);

	KUNIT_ASSERT_EQ(test, snd_card_new(card_parent, -1, NULL, THIS_MODULE, 0, &card1), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card1),
			0);
	pcm1->card = card1;
	pcm1->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev1;
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev1, pcm1), 0);
	scoped_guard(mutex, &aop_capture_gate_lock)
		slot1 = aop_capture_gate_slot(dev1, "apple,hpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, slot1);

	/* Unbind dev1 before card1 frees, freeing static slot1 for dev2 to reuse. */
	kunit_device_unregister(test, dev1);

	KUNIT_ASSERT_EQ(test, snd_card_new(card_parent, -1, NULL, THIS_MODULE, 0, &card2), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card2),
			0);
	pcm2->card = card2;
	pcm2->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev2;
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev2, pcm2), 0);
	scoped_guard(mutex, &aop_capture_gate_lock)
		slot2 = aop_capture_gate_slot(dev2, "apple,hpai-indicator");
	KUNIT_ASSERT_PTR_EQ(test, slot2, slot1);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(slot2->pcm), pcm2);

	/* Freeing stale card1 must not detach dev2's reused slot2->pcm. */
	kunit_release_action(test, aop_capture_test_card_free_action, card1);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(slot2->pcm), pcm2);

	kunit_release_action(test, aop_capture_test_card_free_action, card2);
}

static void aop_capture_test_mark_owner_prevalidation_and_idempotency(struct kunit *test)
{
	struct aop_capture_test_state st = {};
	struct snd_card *card = NULL;
	struct snd_pcm *pcm, *pcm_other;
	struct device *dev, *kdev, *kdev_other, *reg_dev;
	struct aop_capture_gate_slot *slot;
	struct snd_device *sdev;
	unsigned int jack_devs = 0;

	aop_capture_test_isolate_globals(test);

	kdev = kunit_kzalloc(test, sizeof(*kdev), GFP_KERNEL);
	kdev_other = kunit_kzalloc(test, sizeof(*kdev_other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kdev);
	KUNIT_ASSERT_NOT_NULL(test, kdev_other);
	device_initialize(kdev);
	device_initialize(kdev_other);
	kdev->release = aop_capture_test_nop_release;
	kdev_other->release = aop_capture_test_nop_release;
	pcm = kunit_kzalloc(test, sizeof(*pcm), GFP_KERNEL);
	pcm_other = kunit_kzalloc(test, sizeof(*pcm_other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm);
	KUNIT_ASSERT_NOT_NULL(test, pcm_other);
	st.fake_np = kunit_kzalloc(test, sizeof(*st.fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st.fake_np);
	test->priv = &st;

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);

	dev = kunit_device_register(test, "aop-preval-mic");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	reg_dev = kunit_device_register(test, "aop-already-registered");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, reg_dev);

	KUNIT_ASSERT_EQ(test, snd_card_new(dev, -1, NULL, THIS_MODULE, 0, &card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card),
			0);
	pcm->card = card;
	pcm_other->card = card;

	/* Registered capture kdev must fail with -EBUSY without mutating global state. */
	pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev = reg_dev;
	KUNIT_EXPECT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm), -EBUSY);
	scoped_guard(mutex, &aop_capture_gate_lock) {
		KUNIT_EXPECT_NULL(test, aop_capture_gates[0].mic);
		KUNIT_EXPECT_NULL(test, aop_capture_gates[1].mic);
	}
	scoped_guard(mutex, &aop_capture_owner_lock)
		KUNIT_EXPECT_NULL(test, aop_capture_owner_groups[0]);
	list_for_each_entry(sdev, &card->devices, list) {
		if (sdev->type == SNDRV_DEV_JACK)
			jack_devs++;
	}
	KUNIT_EXPECT_EQ(test, jack_devs, 0U);

	/* Valid registration followed by duplicate call must be idempotent (single snd_device). */
	pcm->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev;
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm), 0);
	KUNIT_ASSERT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm), 0);
	list_for_each_entry(sdev, &card->devices, list) {
		if (sdev->type == SNDRV_DEV_JACK)
			jack_devs++;
	}
	KUNIT_EXPECT_EQ(test, jack_devs, 1U);

	/* Binding a second distinct PCM to the same occupied slot must fail with -EBUSY. */
	pcm_other->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev_other;
	KUNIT_EXPECT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm_other), -EBUSY);

	/* A closing slot must reject new PCM bindings with -ENODEV. */
	scoped_guard(mutex, &aop_capture_gate_lock)
		slot = aop_capture_gate_slot(dev, "apple,hpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, slot);
	scoped_guard(mutex, &aop_capture_gate_lock)
		slot->closing = true;
	KUNIT_EXPECT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm_other), -ENODEV);
	scoped_guard(mutex, &aop_capture_gate_lock)
		slot->closing = false;

	kunit_release_action(test, aop_capture_test_card_free_action, card);
}

static void aop_capture_test_clear_activity_action(void *data)
{
	unsigned int i;

	guard(mutex)(&aop_capture_owner_lock);
	for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++) {
		if (aop_capture_activity[i].mic == data)
			aop_capture_activity[i] = (struct aop_capture_activity){};
	}
}

static void aop_capture_test_late_owner_error_preserves_gate_pcm(struct kunit *test)
{
	static const struct attribute_group dummy_group_a = {};
	static const struct attribute_group dummy_group_b = {};
	const struct attribute_group **dummy_groups_b;
	struct aop_capture_test_state st = {};
	struct snd_card *card = NULL;
	struct snd_pcm *pcm_einval, *pcm_enospc;
	struct device *dev, *kdev_einval, *kdev_enospc;
	struct aop_capture_gate_slot *hpai_slot, *lpai_slot;
	struct snd_device *sdev;
	unsigned int i, jack_devs = 0;

	aop_capture_test_isolate_globals(test);

	dummy_groups_b = kunit_kcalloc(test, 2, sizeof(*dummy_groups_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dummy_groups_b);
	dummy_groups_b[0] = &dummy_group_b;
	kdev_einval = kunit_kzalloc(test, sizeof(*kdev_einval), GFP_KERNEL);
	kdev_enospc = kunit_kzalloc(test, sizeof(*kdev_enospc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, kdev_einval);
	KUNIT_ASSERT_NOT_NULL(test, kdev_enospc);
	device_initialize(kdev_einval);
	device_initialize(kdev_enospc);
	kdev_einval->release = aop_capture_test_nop_release;
	kdev_enospc->release = aop_capture_test_nop_release;
	pcm_einval = kunit_kzalloc(test, sizeof(*pcm_einval), GFP_KERNEL);
	pcm_enospc = kunit_kzalloc(test, sizeof(*pcm_enospc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pcm_einval);
	KUNIT_ASSERT_NOT_NULL(test, pcm_enospc);
	st.fake_np = kunit_kzalloc(test, sizeof(*st.fake_np), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st.fake_np);
	test->priv = &st;

	kunit_activate_static_stub(test, aop_ind_of_property_present,
				   aop_capture_test_stub_has_prop);
	kunit_activate_static_stub(test, aop_ind_of_parse_phandle,
				   aop_capture_test_stub_parse_phandle);
	kunit_activate_static_stub(test, aop_ind_of_node_put,
				   aop_capture_test_stub_node_put);

	dev = kunit_device_register(test, "aop-late-err-mic");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	KUNIT_ASSERT_EQ(test, snd_card_new(dev, -1, NULL, THIS_MODULE, 0, &card), 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, aop_capture_test_card_free_action,
						  card),
			0);
	pcm_einval->card = card;
	pcm_einval->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev_einval;
	pcm_enospc->card = card;
	pcm_enospc->streams[SNDRV_PCM_STREAM_CAPTURE].dev = kdev_enospc;

	/*
	 * Attribute group mismatch (-EINVAL) must still keep gate->pcm bound
	 * so privacy revoke stops capture even though sysfs advertisement failed.
	 */
	scoped_guard(mutex, &aop_capture_owner_lock) {
		aop_capture_owner_groups[0] = &dummy_group_a;
		aop_capture_owner_groups[1] = &aop_capture_owner_group;
	}
	kdev_einval->groups = dummy_groups_b;
	KUNIT_EXPECT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm_einval), -EINVAL);
	scoped_guard(mutex, &aop_capture_gate_lock)
		hpai_slot = aop_capture_gate_slot(dev, "apple,hpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, hpai_slot);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(hpai_slot->pcm), pcm_einval);
	KUNIT_EXPECT_PTR_EQ(test, kdev_einval->groups, dummy_groups_b);
	scoped_guard(mutex, &aop_capture_owner_lock)
		KUNIT_EXPECT_PTR_EQ(test, aop_capture_owner_groups[0], &dummy_group_a);

	/* Retry on the same PCM must still fail with -EINVAL without adding a second hook. */
	KUNIT_EXPECT_EQ(test, apple_aop_hpai_pcm_owner(dev, pcm_einval), -EINVAL);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(hpai_slot->pcm), pcm_einval);
	list_for_each_entry(sdev, &card->devices, list) {
		if (sdev->type == SNDRV_DEV_JACK)
			jack_devs++;
	}
	KUNIT_EXPECT_EQ(test, jack_devs, 1U);

	/*
	 * Exhausted activity slots (-ENOSPC) must likewise preserve gate->pcm
	 * and its ALSA teardown binding.
	 */
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  aop_capture_test_clear_activity_action,
						  kdev_enospc),
			0);
	scoped_guard(mutex, &aop_capture_owner_lock) {
		memset(aop_capture_owner_groups, 0, sizeof(aop_capture_owner_groups));
		for (i = 0; i < AOP_CAPTURE_ACTIVITY_SLOTS; i++)
			aop_capture_activity[i].mic = kdev_enospc;
	}
	KUNIT_EXPECT_EQ(test, apple_aop_lpai_pcm_owner(dev, pcm_enospc), -ENOSPC);
	kunit_release_action(test, aop_capture_test_clear_activity_action, kdev_enospc);
	scoped_guard(mutex, &aop_capture_gate_lock)
		lpai_slot = aop_capture_gate_slot(dev, "apple,lpai-indicator");
	KUNIT_ASSERT_NOT_NULL(test, lpai_slot);
	KUNIT_EXPECT_PTR_EQ(test, READ_ONCE(lpai_slot->pcm), pcm_enospc);

	jack_devs = 0;
	list_for_each_entry(sdev, &card->devices, list) {
		if (sdev->type == SNDRV_DEV_JACK)
			jack_devs++;
	}
	KUNIT_EXPECT_EQ(test, jack_devs, 2U);

	/* Card teardown must still detach both preserved gate->pcm bindings. */
	KUNIT_ASSERT_EQ(test, snd_card_register(card), 0);
	kunit_release_action(test, aop_capture_test_card_free_action, card);
	KUNIT_EXPECT_NULL(test, READ_ONCE(hpai_slot->pcm));
	KUNIT_EXPECT_NULL(test, READ_ONCE(lpai_slot->pcm));
}

static struct kunit_case aop_capture_indicator_test_cases[] = {
	KUNIT_CASE(aop_capture_test_revoke_during_acquire),
	KUNIT_CASE(aop_capture_test_revoke_between_acquire_and_cover),
	KUNIT_CASE(aop_capture_test_cover_race_preserves_latest),
	KUNIT_CASE(aop_capture_test_cover_while_inactive_does_not_activate),
	KUNIT_CASE(aop_capture_test_card_teardown_order_before_pcm),
	KUNIT_CASE(aop_capture_test_concurrent_drop_and_detach_drains_revoke),
	KUNIT_CASE(aop_capture_test_slot_reuse_does_not_detach_new_pcm),
	KUNIT_CASE(aop_capture_test_mark_owner_prevalidation_and_idempotency),
	KUNIT_CASE(aop_capture_test_late_owner_error_preserves_gate_pcm),
	{}
};

static struct kunit_suite aop_capture_indicator_test_suite = {
	.name = "apple-aop-capture-indicator",
	.test_cases = aop_capture_indicator_test_cases,
};

kunit_test_suite(aop_capture_indicator_test_suite);
#endif
