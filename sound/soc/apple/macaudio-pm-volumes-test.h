/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * The speaker volumes the system-sleep lock clips are set again at the
 * daemon's first ping after it, through the lock control and the PM notifier.
 */
#include <kunit/test.h>

struct macaudio_pmt_vol {
	struct soc_mixer_control mc;
	long value;
	/* The next read fails once, as the keeping before the sleep can meet */
	int get_err;
};

static struct macaudio_pmt_vol *macaudio_pmt_vol(struct snd_kcontrol *kctl)
{
	return container_of((struct soc_mixer_control *)kctl->private_value,
			    struct macaudio_pmt_vol, mc);
}

static int macaudio_pmt_vol_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.max = SN012776_0DB;
	return 0;
}

static int macaudio_pmt_vol_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct macaudio_pmt_vol *vol = macaudio_pmt_vol(kctl);
	int err = vol->get_err;

	/* Once only: the clip after the keeping reads the control too */
	vol->get_err = 0;
	if (err)
		return err;
	uval->value.integer.value[0] = vol->value;
	return 0;
}

static int macaudio_pmt_vol_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	struct macaudio_pmt_vol *vol = macaudio_pmt_vol(kctl);
	bool changed = vol->value != uval->value.integer.value[0];

	vol->value = uval->value.integer.value[0];
	return changed;
}

static void macaudio_pmt_free_kctl(void *kctl)
{
	snd_ctl_free_one(kctl);
}

/* Last in, so first out: before the controls go */
static void macaudio_pmt_pm_cleanup(void *data)
{
	struct macaudio_snd_data *ma = data;

	cancel_delayed_work_sync(&ma->lock_timeout_work);
	macaudio_pm_volumes_drop(ma);
	macaudio_spk_fini(ma);
}

static const char *const macaudio_pmt_vol_names[] = {
	"Left Woofer Speaker Volume",
	"Right Woofer Speaker Volume",
	"Left Tweeter Speaker Volume",
	"Right Tweeter Speaker Volume",
	/* Not a speaker volume: never locked, kept or set */
	"Headphone Playback Volume",
};

/* As the daemon set them before the sleep */
static const long macaudio_pmt_vols[] = { 201, 190, 201, 170, 120 };

#define MACAUDIO_PMT_NR_VOLS ARRAY_SIZE(macaudio_pmt_vol_names)

struct macaudio_pmt_pm {
	struct macaudio_snd_data *ma;
	struct snd_kcontrol *slk;
	struct snd_kcontrol *vols[MACAUDIO_PMT_NR_VOLS];
};

static struct snd_kcontrol *macaudio_pmt_add_kctl(struct kunit *test, struct snd_card *card,
						   const struct snd_kcontrol_new *tmpl,
						   void *private_data)
{
	struct snd_kcontrol *kctl = snd_ctl_new1(tmpl, private_data);
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, kctl);
	ret = kunit_add_action_or_reset(test, macaudio_pmt_free_kctl, kctl);
	KUNIT_ASSERT_EQ(test, ret, 0);
	list_add_tail(&kctl->list, &card->controls);
	return kctl;
}

/* A card with speaker safety, its lock control and the volumes, none owned yet */
static void macaudio_pmt_pm_card(struct kunit *test, struct macaudio_pmt_pm *t)
{
	struct snd_kcontrol_new slk = {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Speaker Volume Unlock",
		.info = snd_ctl_boolean_mono_info,
		.get = macaudio_slk_get,
		.put = macaudio_slk_put,
	};
	struct macaudio_snd_data *ma;
	struct snd_card *card;
	static unsigned int seq;
	struct device *dev;
	char name[32];
	unsigned int i;
	int ret;

	ma = kunit_kzalloc(test, sizeof(*ma), GFP_KERNEL);
	card = kunit_kzalloc(test, sizeof(*card), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ma);
	KUNIT_ASSERT_NOT_NULL(test, card);
	/* Cases may build more than one card: each needs its own driver name */
	snprintf(name, sizeof(name), "macaudio-pmt-test-%u", seq++);
	dev = kunit_device_register(test, name);
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));

	INIT_LIST_HEAD(&card->controls);
	INIT_LIST_HEAD(&card->ctl_files);
	init_rwsem(&card->controls_rwsem);
	rwlock_init(&card->controls_rwlock);
	ma->card.snd_card = card;
	ma->card.dev = dev;
	snd_soc_card_set_drvdata(&ma->card, ma);
	ma->cfg = &macaudio_j493_cfg;
	ma->has_speakers = true;
	ma->has_safety = true;
	INIT_LIST_HEAD(&ma->card.rtd_list);
	mutex_init(&ma->volume_lock_mutex);
	INIT_DELAYED_WORK(&ma->lock_timeout_work, macaudio_vlimit_timeout_work);
	/* The volume lock is the interface, as at every bind */
	mutex_init(&ma->spk_mutex);
	/* As after an administrator's write of "Speaker Volume Unlock" */
	ma->spk_legacy_selected = true;
	KUNIT_ASSERT_EQ(test, macaudio_spk_init(ma), 0);

	t->ma = ma;
	t->slk = macaudio_pmt_add_kctl(test, card, &slk, &ma->card);
	ma->speaker_lock_kctl = t->slk;

	for (i = 0; i < MACAUDIO_PMT_NR_VOLS; i++) {
		struct macaudio_pmt_vol *vol = kunit_kzalloc(test, sizeof(*vol), GFP_KERNEL);
		struct snd_kcontrol_new tmpl = {
			.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
			.name = macaudio_pmt_vol_names[i],
			.info = macaudio_pmt_vol_info,
			.get = macaudio_pmt_vol_get,
			.put = macaudio_pmt_vol_put,
		};

		KUNIT_ASSERT_NOT_NULL(test, vol);
		vol->mc.max = SN012776_0DB;
		vol->value = macaudio_pmt_vols[i];
		tmpl.private_value = (unsigned long)&vol->mc;
		t->vols[i] = macaudio_pmt_add_kctl(test, card, &tmpl, NULL);
	}

	ret = kunit_add_action_or_reset(test, macaudio_pmt_pm_cleanup, ma);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* As macaudio_late_probe() does, before userspace sees the card */
	KUNIT_ASSERT_EQ(test, macaudio_spk_take_volumes(ma), 0);
	KUNIT_ASSERT_EQ(test, ma->spk_nr_vols, MACAUDIO_PMT_NR_VOLS - 1);
}

/* A daemon takes the lock and every speaker volume, as speakersafetyd does */
static void macaudio_pmt_take(struct kunit *test, struct macaudio_pmt_pm *t)
{
	struct snd_ctl_file *owner = kunit_kzalloc(test, sizeof(*owner), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, owner);
	for (i = 0; i < MACAUDIO_PMT_NR_VOLS - 1; i++)
		t->vols[i]->vd[0].owner = owner;
	KUNIT_ASSERT_EQ(test, macaudio_slk_lock(t->slk, owner), 0);
}

static int macaudio_pmt_ping(struct kunit *test, struct macaudio_pmt_pm *t)
{
	struct snd_ctl_elem_value *uval = kunit_kzalloc(test, sizeof(*uval), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, uval);
	uval->value.integer.value[0] = SPEAKER_MAGIC_VALUE;
	return macaudio_slk_put(t->slk, uval);
}

static void macaudio_pmt_notify(struct macaudio_pmt_pm *t, unsigned long action)
{
	macaudio_pm_notify(&t->ma->pm_nb, action, NULL);
}

/* The speaker volumes as the daemon set them, or clipped to the lock's ceiling */
static void macaudio_pmt_expect_vols(struct kunit *test, struct macaudio_pmt_pm *t,
				      bool clipped)
{
	unsigned int i;

	for (i = 0; i < MACAUDIO_PMT_NR_VOLS; i++) {
		bool speaker = i < MACAUDIO_PMT_NR_VOLS - 1;

		KUNIT_EXPECT_EQ(test, macaudio_pmt_vol(t->vols[i])->value,
				speaker && clipped ? 1L : macaudio_pmt_vols[i]);
	}
}

static void macaudio_pm_volumes_restored_after_sleep(struct kunit *test)
{
	struct macaudio_pmt_pm t;

	macaudio_pmt_pm_card(test, &t);
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, false);

	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	KUNIT_EXPECT_FALSE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, true);
	/* A ping before the freeze leaves them locked */
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_FALSE(test, t.ma->speaker_volume_unlocked);

	/* Locked after the resume until the daemon pings */
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	KUNIT_EXPECT_FALSE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, true);

	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, false);
	KUNIT_EXPECT_NULL(test, t.ma->pm_volumes);
}

/* The daemon pings only once a stream runs: a second sleep can come first. */
static void macaudio_pm_volumes_second_sleep_before_ping(struct kunit *test)
{
	struct macaudio_pmt_pm t;

	macaudio_pmt_pm_card(test, &t);
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);

	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	macaudio_pmt_expect_vols(test, &t, true);

	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	macaudio_pmt_expect_vols(test, &t, false);
}

/* A new owner, such as a restarted daemon, sets the volumes itself. */
static void macaudio_pm_volumes_new_owner(struct kunit *test)
{
	struct macaudio_pmt_pm t;

	macaudio_pmt_pm_card(test, &t);
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);

	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_NULL(test, t.ma->pm_volumes);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, true);
}

static int macaudio_pmt_user_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	uval->value.integer.value[0] = *(long *)kctl->private_data;
	return 0;
}

static int macaudio_pmt_user_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *uval)
{
	*(long *)kctl->private_data = uval->value.integer.value[0];
	return 1;
}

/*
 * A user-defined element (SNDRV_CTL_IOCTL_ELEM_ADD) named like a speaker
 * volume, added after the card registered: no private_value, not the
 * driver's, never locked, kept or set.
 */
static struct snd_kcontrol *macaudio_pmt_add_user_kctl(struct kunit *test,
							struct macaudio_pmt_pm *t,
							long *value)
{
	struct snd_kcontrol_new tmpl = {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "User Speaker Volume",
		.info = macaudio_pmt_vol_info,
		.get = macaudio_pmt_user_get,
		.put = macaudio_pmt_user_put,
	};
	struct snd_kcontrol *kctl;

	kctl = macaudio_pmt_add_kctl(test, t->ma->card.snd_card, &tmpl, value);
	/* As snd_ctl_elem_add() marks it; snd_ctl_new1() filters the flag out */
	kctl->vd[0].access |= SNDRV_CTL_ELEM_ACCESS_USER;
	return kctl;
}

static void macaudio_pm_volumes_ignore_user_elements(struct kunit *test)
{
	struct macaudio_pmt_pm t;
	struct snd_kcontrol *user;
	long value = 33;

	macaudio_pmt_pm_card(test, &t);
	user = macaudio_pmt_add_user_kctl(test, &t, &value);
	KUNIT_EXPECT_FALSE(test, snd_soc_control_matches(user, "* Speaker Volume"));

	/* Not the lock owner's, and still not in the way of the unlock */
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, false);

	/* The lock clips the driver's volumes and keeps only those */
	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	KUNIT_EXPECT_FALSE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, true);
	KUNIT_EXPECT_EQ(test, t.ma->pm_nr_volumes, MACAUDIO_PMT_NR_VOLS - 1);
	KUNIT_EXPECT_EQ(test, value, 33);

	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, false);
	KUNIT_EXPECT_EQ(test, value, 33);
}

/*
 * A card bound again (a codec unbound and bound) takes its volumes afresh:
 * the kept set is the new binding's, never the old one's plus the new.
 */
static void macaudio_pm_volumes_taken_again(struct kunit *test)
{
	struct macaudio_pmt_pm t;
	unsigned int i;

	macaudio_pmt_pm_card(test, &t);
	KUNIT_ASSERT_EQ(test, macaudio_spk_take_volumes(t.ma), 0);
	KUNIT_ASSERT_EQ(test, t.ma->spk_nr_vols, MACAUDIO_PMT_NR_VOLS - 1);
	for (i = 0; i < MACAUDIO_PMT_NR_VOLS - 1; i++)
		KUNIT_EXPECT_PTR_EQ(test, t.ma->spk_vols[i], t.vols[i]);

	/* As macaudio_card_remove() leaves them for the next late_probe */
	macaudio_spk_drop_controls(t.ma);
	KUNIT_EXPECT_EQ(test, t.ma->spk_nr_vols, 0);
	KUNIT_EXPECT_NULL(test, t.ma->spk_vols);
	KUNIT_ASSERT_EQ(test, macaudio_spk_take_volumes(t.ma), 0);
	KUNIT_ASSERT_EQ(test, t.ma->spk_nr_vols, MACAUDIO_PMT_NR_VOLS - 1);

	/* The lock still covers exactly the speaker volumes */
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	macaudio_pmt_expect_vols(test, &t, true);
	KUNIT_EXPECT_EQ(test, t.ma->pm_nr_volumes, MACAUDIO_PMT_NR_VOLS - 1);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	macaudio_pmt_expect_vols(test, &t, false);
}

/* The stream's stop, through lock_update_work, as the back-ends trigger it */
static void macaudio_pmt_bes(struct macaudio_pmt_pm *t, bool active)
{
	t->ma->bes_active = active;
	macaudio_vlimit_update_work(&t->ma->lock_update_work);
}

/*
 * A speaker stream runs at suspend-prepare: the stop that the gate queues
 * takes the lock with pm_quiesced already set, before macaudio_vlimit_pm().
 * The volumes are kept there, and come back at the first ping after resume.
 */
static void macaudio_pm_volumes_lock_taken_before_pm(struct kunit *test)
{
	struct macaudio_pmt_pm t;

	macaudio_pmt_pm_card(test, &t);
	macaudio_pmt_take(test, &t);
	macaudio_pmt_bes(&t, true);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);

	WRITE_ONCE(t.ma->pm_quiesced, true);
	macaudio_pmt_bes(&t, false);
	KUNIT_EXPECT_FALSE(test, t.ma->speaker_volume_unlocked);
	KUNIT_EXPECT_NOT_NULL(test, t.ma->pm_volumes);
	macaudio_pmt_expect_vols(test, &t, true);

	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);
	macaudio_pmt_expect_vols(test, &t, true);

	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	macaudio_pmt_expect_vols(test, &t, false);
	KUNIT_EXPECT_NULL(test, t.ma->pm_volumes);
	KUNIT_EXPECT_FALSE(test, t.ma->pm_lock_taken);
	/* Set back, not lost: no lost-lock report follows */
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
}

/*
 * Keeping the volumes fails: the unlock after resume has nothing to set
 * back, so the daemon learns that the lock was lost (its next ping fails
 * with -ETIMEDOUT) and sets the volumes again itself. Once only.
 */
static void macaudio_pm_volumes_save_fails(struct kunit *test)
{
	struct macaudio_pmt_pm t;

	macaudio_pmt_pm_card(test, &t);
	macaudio_pmt_take(test, &t);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);

	macaudio_pmt_vol(t.vols[1])->get_err = -EIO;
	macaudio_pmt_notify(&t, PM_SUSPEND_PREPARE);
	KUNIT_EXPECT_NULL(test, t.ma->pm_volumes);
	KUNIT_EXPECT_TRUE(test, t.ma->pm_lock_taken);
	macaudio_pmt_expect_vols(test, &t, true);
	macaudio_pmt_notify(&t, PM_POST_SUSPEND);

	/* The unlock itself: the volumes stay at the ceiling for the daemon */
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
	KUNIT_EXPECT_TRUE(test, t.ma->speaker_volume_unlocked);
	KUNIT_EXPECT_FALSE(test, t.ma->pm_lock_taken);
	macaudio_pmt_expect_vols(test, &t, true);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, macaudio_pmt_ping(test, &t), 0);
}

static struct kunit_case macaudio_pm_volumes_cases[] = {
	KUNIT_CASE(macaudio_pm_volumes_ignore_user_elements),
	KUNIT_CASE(macaudio_pm_volumes_restored_after_sleep),
	KUNIT_CASE(macaudio_pm_volumes_second_sleep_before_ping),
	KUNIT_CASE(macaudio_pm_volumes_new_owner),
	KUNIT_CASE(macaudio_pm_volumes_taken_again),
	KUNIT_CASE(macaudio_pm_volumes_lock_taken_before_pm),
	KUNIT_CASE(macaudio_pm_volumes_save_fails),
	{}
};

static struct kunit_suite macaudio_pm_volumes_suite = {
	.name = "apple-speaker-pm-volumes",
	.test_cases = macaudio_pm_volumes_cases,
};
kunit_test_suite(macaudio_pm_volumes_suite);
