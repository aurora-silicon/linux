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

static struct kunit_case aop_capture_indicator_test_cases[] = {
	KUNIT_CASE(aop_capture_test_revoke_during_acquire),
	KUNIT_CASE(aop_capture_test_revoke_between_acquire_and_cover),
	KUNIT_CASE(aop_capture_test_cover_race_preserves_latest),
	KUNIT_CASE(aop_capture_test_cover_while_inactive_does_not_activate),
	{}
};

static struct kunit_suite aop_capture_indicator_test_suite = {
	.name = "apple-aop-capture-indicator",
	.test_cases = aop_capture_indicator_test_cases,
};

kunit_test_suite(aop_capture_indicator_test_suite);
#endif
