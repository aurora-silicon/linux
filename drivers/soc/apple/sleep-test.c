// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Included by sleep.c: each matched SoC's data. A word a list names but the SoC's full list
 * lacks is skipped silently at the wake, and a duplicate splits its books.
 */
#include <kunit/device.h>
#include <kunit/platform_device.h>
#include <kunit/test.h>

/* Qualified, commit-gated and explicitly unavailable inventory-only profiles. */
static const char *const apple_sleep_test_profiles[] = {
	"apple,t8140-sleep",
	"apple,t8132-sleep",
	"apple,t8142-sleep",
	"apple,t8152-sleep",
	"apple,t6040-sleep",
	"apple,t6050-sleep",
	"apple,t6050-ultra-sleep",
	"apple,t6050-max-sleep",
	"apple,t6050-j716c-sleep",
	"apple,t6000-sleep",
	"apple,t6001-sleep",
	"apple,t8103-sleep",
	"apple,t8112-sleep",
	"apple,t8122-sleep",
	"apple,t6030-sleep",
	"apple,t6031-sleep",
	"apple,t6020-sleep",
};

/*
 * Region-based profiles, and those whose operations drive every word themselves (T8103),
 * keep their words in their own tables, not in the shared lists checked here.
 */
static bool apple_sleep_test_own_tables(const struct apple_sleep_soc *soc)
{
	return soc->regions || (!soc->ps_all.count && !soc->ps_adt);
}

/* A SoC's full list, or NULL where it is the board's ADT's: nothing to check it against. */
static const struct apple_sleep_words *
apple_sleep_test_full_list(const struct apple_sleep_soc *soc, const struct apple_sleep_words *w)
{
	return soc->ps_adt && !w->count ? NULL : w;
}

static bool apple_sleep_test_has(const struct apple_sleep_words *all, u32 offset)
{
	return all && sleep_ps_find(all->offset, all->count, offset) >= 0;
}

static void apple_sleep_test_in(struct kunit *test, const char *compat, const char *list,
				const struct apple_sleep_words *all, u32 offset)
{
	if (!all)
		return;
	KUNIT_EXPECT_TRUE_MSG(test, apple_sleep_test_has(all, offset),
			      "%s: %s word %#x isn't in its full list", compat, list, offset);
}

static void apple_sleep_test_list_in(struct kunit *test, const char *compat, const char *list,
				     const struct apple_sleep_words *all,
				     const struct apple_sleep_words *words)
{
	int i;

	for (i = 0; i < words->count; i++)
		apple_sleep_test_in(test, compat, list, all, words->offset[i]);
}

static void apple_sleep_test_full(struct kunit *test, const char *compat, const char *list,
				  const struct apple_sleep_words *all)
{
	int i;

	if (!all)
		return;
	KUNIT_EXPECT_GT_MSG(test, all->count, 0, "%s: %s is empty", compat, list);
	for (i = 0; i < all->count; i++) {
		KUNIT_EXPECT_EQ_MSG(test, all->offset[i] % 4, 0, "%s: %s word %#x", compat, list,
				    all->offset[i]);
		KUNIT_EXPECT_EQ_MSG(test, sleep_ps_find(all->offset, all->count, all->offset[i]), i,
				    "%s: %s has %#x twice", compat, list, all->offset[i]);
	}
}

static void apple_sleep_test_known_profiles(struct kunit *test)
{
	const struct of_device_id *id;
	int n = 0;

	for (id = apple_sleep_of_match; id->compatible[0]; id++, n++) {
		KUNIT_EXPECT_NOT_NULL_MSG(test, id->data, "%s has no data", id->compatible);
		KUNIT_ASSERT_LT(test, n, ARRAY_SIZE(apple_sleep_test_profiles));
		KUNIT_EXPECT_STREQ(test, id->compatible, apple_sleep_test_profiles[n]);
		if (!strcmp(id->compatible, "apple,t8142-sleep") ||
		    !strcmp(id->compatible, "apple,t8152-sleep") ||
		    !strcmp(id->compatible, "apple,t8122-sleep") ||
		    !strcmp(id->compatible, "apple,t6031-sleep")) {
			const struct apple_sleep_soc *soc = id->data;

			KUNIT_ASSERT_NOT_NULL(test, soc);
			KUNIT_EXPECT_TRUE(test, soc->derived);
			/* Board qualification can override the default at probe. */
			KUNIT_EXPECT_EQ(test, (int)soc->untested,
					strcmp(id->compatible, "apple,t8142-sleep") != 0);
		} else if (!strcmp(id->compatible, "apple,t8112-sleep") ||
			   !strcmp(id->compatible, "apple,t6020-sleep")) {
			const struct apple_sleep_soc *soc = id->data;

			KUNIT_ASSERT_NOT_NULL(test, soc);
			KUNIT_EXPECT_TRUE(test, soc->untested);
		}
	}
	KUNIT_EXPECT_EQ(test, n, ARRAY_SIZE(apple_sleep_test_profiles));
}

static void apple_sleep_test_words(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;
		const struct apple_sleep_domains *d = &soc->ps;
		const struct apple_sleep_words *all, *aon;
		const char *c = id->compatible;
		u32 named[] = {
			d->disp[0][0], d->disp[0][1], d->disp[0][2], d->disp[1][0], d->disp[1][1],
			d->disp[1][2], d->sio_cpu, d->sep, d->usb_aon, d->usb_common, d->usb,
			d->ap_tmm, d->gpio, d->ans, d->apcie_gp, d->apcie_sys_gp, d->apcie_st,
			d->apcie_sys_st, d->apcie_phy_sw,
		};
		int i;

		if (apple_sleep_test_own_tables(soc))
			continue;
		all = apple_sleep_test_full_list(soc, &soc->ps_all);
		aon = apple_sleep_test_full_list(soc, &soc->ps_aon_all);
		apple_sleep_test_full(test, c, "ps_all", all);
		apple_sleep_test_full(test, c, "ps_aon_all", aon);
		/* 0: a word the SoC doesn't name (a second display, T8142's USB words). */
		for (i = 0; i < ARRAY_SIZE(named); i++)
			if (named[i])
				apple_sleep_test_in(test, c, "named", all, named[i]);
		/* A SoC with derived data only reads its debug switch, outside the lists. */
		if (!soc->derived)
			apple_sleep_test_in(test, c, "debug switch", aon, soc->ps_aon_debug_switch);
		apple_sleep_test_list_in(test, c, "ps_macos_on", all, &soc->ps_macos_on);
		apple_sleep_test_list_in(test, c, "ps_macos_off", all, &soc->ps_macos_off);
		apple_sleep_test_list_in(test, c, "ps_wake_order", all, &soc->ps_wake_order);
		apple_sleep_test_list_in(test, c, "ps_still_on", all, &soc->ps_still_on);
		apple_sleep_test_list_in(test, c, "ps_aon_macos_off", aon, &soc->ps_aon_macos_off);
		apple_sleep_test_list_in(test, c, "ps_aon_macos_no_auto", aon,
					 &soc->ps_aon_macos_no_auto);
		apple_sleep_test_list_in(test, c, "ps_aon_wake_order", aon,
					 &soc->ps_aon_wake_order);
		apple_sleep_test_list_in(test, c, "s2idle_ps_off", all,
					 &soc->s2idle_ps_off);
		apple_sleep_test_list_in(test, c, "s2idle_ps_extra", all,
					 &soc->s2idle_ps_extra);
		apple_sleep_test_list_in(test, c, "s2idle_aon_off", aon,
					 &soc->s2idle_aon_off);
		apple_sleep_test_list_in(test, c, "s2idle_aon_auto", aon,
					 &soc->s2idle_aon_auto);
		for (i = 0; i < soc->nstray; i++)
			apple_sleep_test_in(test, c, soc->stray[i].name, all, soc->stray[i].offset);
		for (i = 0; i < soc->ngate_off; i++)
			apple_sleep_test_in(test, c, soc->gate_off[i].name, all,
					    soc->gate_off[i].offset);
		for (i = 0; i < soc->ngate_coprocs; i++) {
			const struct apple_sleep_gate_coproc *g = &soc->gate_coprocs[i];
			const char *name = g->path ?: g->compatible;

			KUNIT_ASSERT_NOT_NULL_MSG(test, name, "%s: gate %d lacks a selector",
						  c, i);
			if (g->path)
				KUNIT_EXPECT_EQ(test, name[0], '/');
			else
				KUNIT_EXPECT_NE(test, name[0], '\0');
			if (g->ps_ro) {
				KUNIT_EXPECT_NE(test, g->ps, 0U);
				KUNIT_EXPECT_EQ(test, g->ps % 4, 0U);
				KUNIT_EXPECT_FALSE_MSG(test, apple_sleep_test_has(all, g->ps),
						       "%s: %s read-only word %#x is in ps_all",
						       c, name, g->ps);
			} else if (g->ps) {
				apple_sleep_test_in(test, c, name, all, g->ps);
			}
		}
	}
}

/* Every matched SoC brings its own operations for each SoC-specific step. */
static void apple_sleep_test_ops(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;
		const struct apple_sleep_ops *ops = soc->ops;

		if (soc->unavailable_reason) {
			KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(soc), -EOPNOTSUPP);
			continue;
		}
		KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(soc), 0);
		if (soc->regions)
			KUNIT_EXPECT_EQ_MSG(test, sleep_region_validate(soc->regions), 0,
					    "%s", id->compatible);
		KUNIT_ASSERT_NOT_NULL_MSG(test, ops, "%s has no operations", id->compatible);
		KUNIT_EXPECT_NOT_NULL(test, ops->deep_wfi_arm);
		/* Its own irreversible steps and preparation, or the shared ones around these two */
		if (ops->commit_regs) {
			KUNIT_EXPECT_NOT_NULL(test, ops->prepare_regs);
			KUNIT_EXPECT_NOT_NULL(test, ops->undo_regs);
			KUNIT_EXPECT_NOT_NULL(test, ops->display_off);
		} else {
			KUNIT_EXPECT_NOT_NULL(test, ops->lower_io);
			KUNIT_EXPECT_NOT_NULL(test, ops->last_mile);
		}
		KUNIT_EXPECT_NOT_NULL(test, ops->resume);
		KUNIT_EXPECT_NOT_NULL(test, ops->wake);
		KUNIT_EXPECT_NOT_NULL(test, ops->aic_mask_all);
		KUNIT_EXPECT_NOT_NULL(test, ops->aic_ack);
		KUNIT_EXPECT_NOT_NULL(test, ops->aic_restore);
	}
}

/* The books keep one bit for each stray word and one gate for each coprocessor. */
static void apple_sleep_test_books(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;

		KUNIT_EXPECT_LE(test, soc->nstray, BITS_PER_LONG);
		KUNIT_EXPECT_LE(test, soc->ngate_coprocs,
				ARRAY_SIZE(((struct apple_sleep *)0)->gate));
	}
}

static void apple_sleep_test_wake_names(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;
		int i, j;

		/* A profile without a "wake" block (T6040 arms its own) has no last word */
		if (!soc->wake_words)
			continue;
		KUNIT_EXPECT_NE(test, soc->wake_last_word, 0);
		for (i = 0; i < soc->nwake_names; i++) {
			u32 n = soc->wake_names[i].id;

			KUNIT_EXPECT_LT_MSG(test, n, soc->wake_words * 32, "%s",
					    soc->wake_names[i].name);
			if (n / 32 == soc->wake_words - 1)
				KUNIT_EXPECT_TRUE_MSG(test, soc->wake_last_word & BIT(n % 32), "%s",
						      soc->wake_names[i].name);
			for (j = 0; j < i; j++)
				KUNIT_EXPECT_NE(test, soc->wake_names[j].id, n);
		}
	}
}

/* The SoC's counts fit the driver's arrays, and each list is set. */
static void apple_sleep_test_layout(struct kunit *test)
{
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;

		/* Its memory controller and NI words are its operations' own, too. */
		if (apple_sleep_test_own_tables(soc))
			continue;
		KUNIT_EXPECT_GE(test, soc->ncluster_cpu, 1);
		KUNIT_EXPECT_LE(test, soc->ncluster_cpu, SLEEP_CPU_CLUSTERS_MAX);
		KUNIT_EXPECT_GT(test, soc->cpu_start_stride, 0);
		KUNIT_EXPECT_LE(test, soc->nclk_mux_parked, SLEEP_CLK_MUX_MAX);
		KUNIT_EXPECT_LE(test, soc->ncllt, SLEEP_CLLT_MAX);
		/* T6030 steps its memory controller via DT sequences rather than the shared MCC list. */
		if (soc->ops != &t6030_sleep_ops)
			KUNIT_EXPECT_GE(test, soc->nmcc, 1);
		KUNIT_EXPECT_LE(test, soc->nmcc, MCC_CHANNELS);
		KUNIT_EXPECT_LE(test, soc->namcc, SLEEP_AMCC_MAX);
		/* Each SoC NI table is mapped 0x80 bytes long (the T8142 sleep node). */
		KUNIT_EXPECT_LE(test, soc->nsocni, SLEEP_SOCNI_MAX);
		KUNIT_EXPECT_EQ(test, !!soc->socni_words, !!soc->nsocni);
		for (int j = 0; j < soc->nsocni; j++)
			KUNIT_EXPECT_LE(test, soc->socni_words[j] * 4, 0x80);
		KUNIT_EXPECT_GE(test, soc->wake_words, 1);
		KUNIT_EXPECT_LE(test, soc->wake_words, WAKE_WORDS);
		KUNIT_EXPECT_GE(test, soc->wake_status, soc->wake_mask + soc->wake_words * 4);
		KUNIT_EXPECT_LT(test, soc->pmu_usid, 16);
		/* PS write-disable words: in "ps" (0x18000 on T8142), aligned, one bit each */
		KUNIT_EXPECT_LE(test, soc->nps_wr_dis, SLEEP_PS_WR_DIS_MAX);
		for (int i = 0; i < soc->nps_wr_dis; i++) {
			KUNIT_EXPECT_EQ(test, soc->ps_wr_dis[i].offset % 4, 0);
			KUNIT_EXPECT_LT(test, soc->ps_wr_dis[i].offset, 0x18000);
			KUNIT_EXPECT_LT(test, soc->ps_wr_dis[i].bit, 32);
		}
	}
}

static void apple_sleep_test_t6050(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, t6050_sleep_plan_complex_request(0xf, NULL), -EINVAL);
	KUNIT_EXPECT_NOT_NULL(test, t6050_sleep_soc.ops->commit_regs);
	KUNIT_EXPECT_NOT_NULL(test, t6050_sleep_soc.ops->display_off);
	KUNIT_EXPECT_EQ(test, sleep_region_validate(t6050_sleep_soc.regions), 0);
	KUNIT_EXPECT_EQ(test, t6050_sleep_soc.cpu_cluster_affinity, 1U);
	KUNIT_EXPECT_EQ(test, t6050_sleep_soc.cpu_start_stride, 6U);
}

/* The Max extends, rather than replaces or reorders, the common inventory. */
static void apple_sleep_test_j716c_inventory(struct kunit *test)
{
	const struct apple_sleep_words *common = &t6050_region_profile.power;
	const struct apple_sleep_words *max = &t6050_j716c_region_profile.power;
	unsigned int i, group, lane;
	static const u32 amcc_base[] = { 0x418, 0x498, 0x518, 0x598 };

	KUNIT_ASSERT_EQ(test, sleep_region_validate(&t6050_j716c_region_profile), 0);
	KUNIT_ASSERT_EQ(test, max->count, common->count + 22);
	for (i = 0; i < common->count; i++)
		KUNIT_EXPECT_EQ(test, max->offset[i], common->offset[i]);
	for (group = 0; group < ARRAY_SIZE(amcc_base); group++)
		for (lane = 0; lane < 4; lane++) {
			u32 word = SLEEP_REGION_WORD(T6050_PS_MEDIA, amcc_base[group] + 8 * lane);

			KUNIT_EXPECT_TRUE(test, apple_sleep_test_has(max, word));
			KUNIT_EXPECT_FALSE(test, apple_sleep_test_has(common, word));
		}
	KUNIT_EXPECT_TRUE(test, apple_sleep_test_has(max,
			  SLEEP_REGION_WORD(T6050_PS_MEDIA, 0x1f0)));
	KUNIT_EXPECT_FALSE(test, apple_sleep_test_has(common,
			   SLEEP_REGION_WORD(T6050_PS_MEDIA, 0x1f0)));
	for (i = 0; i < 5; i++) {
		u32 word = SLEEP_REGION_WORD(T6050_PS_MEDIA, 0x8028 + 8 * i);

		KUNIT_EXPECT_TRUE(test, apple_sleep_test_has(max, word));
		KUNIT_EXPECT_FALSE(test, apple_sleep_test_has(common, word));
	}
}

/* T6001 runs T6000's profile, untested, with its own CPU count; both require SEP. */
static void apple_sleep_test_t6001_inventory(struct kunit *test)
{
	const struct apple_sleep_soc *max = &t6001_sleep_soc;
	struct apple_sleep_soc *copy = kunit_kzalloc(test, sizeof(*copy), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, copy);
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(max), 0);
	KUNIT_EXPECT_PTR_EQ(test, max->unavailable_reason, NULL);
	KUNIT_EXPECT_TRUE(test, max->ops == &t6000_sleep_ops);
	KUNIT_EXPECT_TRUE(test, max->untested);
	KUNIT_EXPECT_FALSE(test, t6000_sleep_soc.untested);
	KUNIT_EXPECT_EQ(test, max->cpu_count, 10U);
	KUNIT_EXPECT_FALSE(test, max->display_no_restart);
	KUNIT_EXPECT_TRUE(test, max->require_enclave);
	KUNIT_EXPECT_TRUE(test, t6000_sleep_soc.require_enclave);
	memcpy(copy, max, sizeof(*copy));
	copy->untested = t6000_sleep_soc.untested;
	copy->cpu_count = t6000_sleep_soc.cpu_count;
	KUNIT_EXPECT_MEMEQ(test, copy, &t6000_sleep_soc, sizeof(*copy));
}

/* An inventory must never authorize unqualified hardware entry callbacks. */
static void apple_sleep_test_unavailable(struct kunit *test)
{
	struct apple_sleep_soc incomplete = t6050_j716c_sleep_soc;

	incomplete.unavailable_reason = "not qualified";
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(&incomplete), -EOPNOTSUPP);
	/* Deleting the explanation alone still cannot enable a profile without operations. */
	incomplete.unavailable_reason = NULL;
	incomplete.ops = NULL;
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(&incomplete), -EINVAL);
}

/* The J716c runs the J714s's steps: only its map, inventory, board and PMP differ. */
static void apple_sleep_test_j716c_full(struct kunit *test)
{
	const struct apple_sleep_soc *max = &t6050_j716c_sleep_soc, *pro = &t6050_sleep_soc;
	struct apple_sleep_ops ops = *max->ops;
	struct apple_sleep *state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, state);
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(max), 0);
	KUNIT_EXPECT_PTR_EQ(test, max->unavailable_reason, NULL);
	KUNIT_EXPECT_TRUE(test, max->check_cpu_inventory);
	KUNIT_EXPECT_PTR_EQ(test, max->regions, &t6050_j716c_region_profile);
	KUNIT_EXPECT_EQ(test, sleep_region_validate(max->regions), 0);
	KUNIT_EXPECT_EQ(test, max->regions->ntables, pro->regions->ntables);
	for (i = 0; i < max->regions->ntables; i++)
		KUNIT_EXPECT_MEMEQ(test, &max->regions->table[i], &pro->regions->table[i],
				   sizeof(pro->regions->table[i]));
	KUNIT_EXPECT_TRUE(test, max->pmp_unstarted);
	KUNIT_EXPECT_TRUE(test, max->ops->map_regs == t6050_j716c_sleep_map);
	ops.map_regs = pro->ops->map_regs;
	KUNIT_EXPECT_MEMEQ(test, &ops, pro->ops, sizeof(ops));
	KUNIT_EXPECT_PTR_EQ(test, max->smc_policy, pro->smc_policy);
	KUNIT_EXPECT_PTR_EQ(test, max->gate_coprocs, pro->gate_coprocs);
	KUNIT_EXPECT_EQ(test, max->ngate_coprocs, pro->ngate_coprocs);
	KUNIT_EXPECT_PTR_EQ(test, max->gate_off, pro->gate_off);
	KUNIT_EXPECT_EQ(test, max->ngate_off, pro->ngate_off);
	KUNIT_EXPECT_EQ(test, max->strict_gate_inventory, pro->strict_gate_inventory);
	KUNIT_EXPECT_EQ(test, max->early_context, pro->early_context);
	KUNIT_EXPECT_EQ(test, max->own_wake, pro->own_wake);
	KUNIT_EXPECT_EQ(test, max->spmi_notify_sleep, pro->spmi_notify_sleep);
	KUNIT_EXPECT_EQ(test, max->boot_mpidr, pro->boot_mpidr);
	KUNIT_EXPECT_EQ(test, max->cpu_count, pro->cpu_count);
	KUNIT_EXPECT_EQ(test, max->cpu_cluster_affinity, pro->cpu_cluster_affinity);
	KUNIT_EXPECT_EQ(test, max->cpu_clusters, pro->cpu_clusters);
	KUNIT_EXPECT_EQ(test, max->cpu_cores_per_cluster, pro->cpu_cores_per_cluster);
	KUNIT_EXPECT_EQ(test, max->cpu_start_stride, pro->cpu_start_stride);
	KUNIT_EXPECT_PTR_EQ(test, max->cpu_valid, pro->cpu_valid);
	KUNIT_EXPECT_EQ(test, max->ndisp, pro->ndisp);
	KUNIT_EXPECT_MEMEQ(test, &max->ps, &pro->ps, sizeof(max->ps));
	/* Every word the J714s's steps name by index is the J716c's too, at the same index. */
	for (i = 0; i < pro->regions->power.count; i++)
		KUNIT_EXPECT_EQ(test, max->regions->power.offset[i], pro->regions->power.offset[i]);
	state->soc = max;
	KUNIT_EXPECT_TRUE(test, apple_sleep_t6050_full(state));
	state->soc = pro;
	KUNIT_EXPECT_TRUE(test, apple_sleep_t6050_full(state));
}

/* The J714s's profile is as it was: its own map, its inventory, a PMP that runs. */
static void apple_sleep_test_j714s_unchanged(struct kunit *test)
{
	const struct apple_sleep_soc *pro = &t6050_sleep_soc;

	KUNIT_EXPECT_PTR_EQ(test, pro->unavailable_reason, NULL);
	KUNIT_EXPECT_TRUE(test, pro->check_cpu_inventory);
	KUNIT_EXPECT_PTR_EQ(test, pro->ops, &t6050_sleep_ops);
	KUNIT_EXPECT_TRUE(test, pro->ops->map_regs == t6050_sleep_map_regs);
	KUNIT_EXPECT_PTR_EQ(test, pro->regions, &t6050_region_profile);
	KUNIT_EXPECT_PTR_EQ(test, pro->regions->power.offset, &t6050_ps_all[0]);
	KUNIT_EXPECT_EQ(test, pro->regions->power.count, ARRAY_SIZE(t6050_ps_all));
	KUNIT_EXPECT_FALSE(test, pro->pmp_unstarted);
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(pro), 0);
}

static void apple_sleep_test_region_rejects_bad_inventory(struct kunit *test)
{
	struct apple_sleep_region_profile p = t6050_j716c_region_profile;
	u32 words[] = { SLEEP_REGION_WORD(T6050_PS_MEDIA, 0x418),
			SLEEP_REGION_WORD(T6050_PS_MEDIA, 0x418) };

	p.power = (struct apple_sleep_words)SLEEP_WORDS(words);
	KUNIT_EXPECT_EQ(test, sleep_region_validate(&p), -EINVAL);
	words[1] = SLEEP_REGION_WORD(T6050_PS_MEDIA, 0xc000);
	KUNIT_EXPECT_EQ(test, sleep_region_validate(&p), -EINVAL);
	words[1] = SLEEP_REGION_WORD(T6050_CLK, 0x418);
	KUNIT_EXPECT_EQ(test, sleep_region_validate(&p), -EINVAL);
}

struct apple_sleep_test_wdt_saved {
	struct device *dev;
	void (*restore)(void *data);
	void *data;
	bool owned;
};

struct apple_sleep_test_wdt_ctx {
	u32 *wdt_regs;
	int calls;
	u32 ctl_at_restore;
	bool owned_at_restore;
};

struct apple_sleep_test_wdt_state {
	struct device dev1;
	struct device dev2;
	u32 fake_wdt[16];
	struct apple_sleep_test_wdt_saved saved;
};

static void apple_sleep_test_wdt_restore_global(void *data)
{
	struct apple_sleep_test_wdt_saved *saved = data;
	unsigned long flags;

	spin_lock_irqsave(&apple_sleep_wdt_lock, flags);
	apple_sleep_wdt_dev = saved->dev;
	apple_sleep_wdt_restore = saved->restore;
	apple_sleep_wdt_data = saved->data;
	apple_sleep_wd2_owned = saved->owned;
	spin_unlock_irqrestore(&apple_sleep_wdt_lock, flags);
}

static void apple_sleep_test_wdt_restore_cb(void *data)
{
	struct apple_sleep_test_wdt_ctx *ctx = data;

	ctx->calls++;
	ctx->ctl_at_restore = ctx->wdt_regs[WDT_WD2_CTL / 4];
	ctx->owned_at_restore = apple_sleep_wd2_owned;
}

static void apple_sleep_test_wdt_handoff(struct kunit *test)
{
	struct resource t6050_sleep_wdt = DEFINE_RES_MEM(0x28836c000ULL, 0x4000);
	struct resource t6050_dev_wdt = DEFINE_RES_MEM(0x28836c000ULL, 0x4000);
	struct resource t8142_sleep_wdt = DEFINE_RES_MEM(0x23d2b0000ULL, 0x30);
	struct resource t8142_dev_wdt = DEFINE_RES_MEM(0x23d2b0000ULL, 0x4000);
	struct resource die1_wdt = DEFINE_RES_MEM(0x228836c000ULL, 0x4000);
	struct apple_sleep_test_wdt_state *st;
	struct apple_sleep_test_wdt_ctx ctx;
	unsigned long flags;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	/* Isolate global handoff state so a probed apple_wdt on J714S/J716C is untouched. */
	spin_lock_irqsave(&apple_sleep_wdt_lock, flags);
	st->saved.dev = apple_sleep_wdt_dev;
	st->saved.restore = apple_sleep_wdt_restore;
	st->saved.data = apple_sleep_wdt_data;
	st->saved.owned = apple_sleep_wd2_owned;
	apple_sleep_wdt_dev = NULL;
	apple_sleep_wdt_restore = NULL;
	apple_sleep_wdt_data = NULL;
	apple_sleep_wd2_owned = false;
	spin_unlock_irqrestore(&apple_sleep_wdt_lock, flags);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_wdt_restore_global,
						  &st->saved), 0);

	ctx = (struct apple_sleep_test_wdt_ctx){ .wdt_regs = st->fake_wdt };

	/* Block matching compares resource start across differing map sizes. */
	KUNIT_EXPECT_TRUE(test, apple_sleep_wdt_same_block(&t6050_sleep_wdt, &t6050_dev_wdt));
	KUNIT_EXPECT_TRUE(test, apple_sleep_wdt_same_block(&t8142_sleep_wdt, &t8142_dev_wdt));
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_same_block(&t6050_sleep_wdt, &die1_wdt));
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_same_block(NULL, &t6050_dev_wdt));
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_same_block(&t6050_sleep_wdt, NULL));

	/* Invalid arguments and unmatched watchdogs. */
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(NULL, true,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev1, true, NULL, &ctx),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev2, false,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_active(&st->dev2));

	/* Matching watchdog claims the single slot; a second claiming it gets -EBUSY. */
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev1, true,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev2, true,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev2, false,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_active(&st->dev1));

	/* Ownership applies only to the registered watchdog; .end orders CTL=0, restore, clear. */
	spin_lock_irqsave(&apple_sleep_wdt_lock, flags);
	apple_sleep_wd2_owned = true;
	spin_unlock_irqrestore(&apple_sleep_wdt_lock, flags);
	KUNIT_EXPECT_TRUE(test, apple_sleep_wdt_active(&st->dev1));
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_active(&st->dev2));

	st->fake_wdt[WDT_WD2_CTL / 4] = 1;
	apple_sleep_wdt_end((void __iomem __force *)st->fake_wdt);
	KUNIT_EXPECT_EQ(test, ctx.calls, 1);
	KUNIT_EXPECT_EQ(test, ctx.ctl_at_restore, 0u);
	KUNIT_EXPECT_TRUE(test, ctx.owned_at_restore);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wdt_active(&st->dev1));

	/* Unregistering a non-holder leaves the slot intact; unregistering the holder frees it. */
	apple_sleep_wdt_unregister(&st->dev2);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev2, true,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), -EBUSY);
	apple_sleep_wdt_unregister(&st->dev1);
	KUNIT_EXPECT_EQ(test, apple_sleep_wdt_register_matched(&st->dev2, true,
							       apple_sleep_test_wdt_restore_cb,
							       &ctx), 0);
	apple_sleep_wdt_unregister(&st->dev2);
}

static void apple_sleep_test_t6030_spmi_parity(struct kunit *test)
{
	u32 regs[SPMI_NOTIFY_ACK / sizeof(u32) + 1] = {};
	void __iomem *spmi = (void __iomem __force *)regs;
	const u8 untouched[8] = { [0 ... 7] = 0xa5 };
	const u8 op = T6030_SPMI_EXT_READL, sid = 0xb;
	unsigned int len, i;
	u8 bytes[8];
	u32 reply;
	int ret;

	/* The RAM-backed reply register repeats the header as each data word. */
	writel(T6030_SPMI_DONE, spmi + SPMI_NOTIFY_ACK);
	for (len = 1; len <= sizeof(bytes); len++) {
		/* A short read needs only the requested frames to pass parity. */
		reply = GENMASK(15 + len, 16) | (sid << 8) | op | (len - 1);
		writel(reply, spmi + SPMI_REPLY);
		memcpy(bytes, untouched, sizeof(bytes));
		ret = t6030_spmi_xfer(spmi, sid, 0, op, T6030_RTC_COUNTER, NULL, bytes, len);
		KUNIT_EXPECT_EQ_MSG(test, ret, 0, "len=%u", len);
		for (i = 0; i < len; i++)
			KUNIT_EXPECT_EQ(test, bytes[i], (u8)(reply >> (8 * (i % 4))));

		/* Even a bad frame in the second word must leave the first untouched. */
		for (i = 0; i < len; i++) {
			writel(reply & ~BIT(16 + i), spmi + SPMI_REPLY);
			memcpy(bytes, untouched, sizeof(bytes));
			ret = t6030_spmi_xfer(spmi, sid, 0, op, T6030_RTC_COUNTER,
					      NULL, bytes, len);
			KUNIT_EXPECT_EQ_MSG(test, ret, -EIO, "len=%u frame=%u", len, i);
			KUNIT_EXPECT_MEMEQ(test, bytes, untouched, sizeof(bytes));
		}
	}
}

static bool apple_sleep_test_spmi_wake_armed(struct device *dev, unsigned int hwirq)
{
	const unsigned long *armed = dev_get_drvdata(dev);

	return test_bit(hwirq, armed);
}

static void apple_sleep_test_t6050_spmi_ack(struct kunit *test)
{
	DECLARE_BITMAP(armed, 32 * T6050_SPMI_SRC_WORDS) = {};
	struct device bus = { .driver_data = armed };
	u32 first = BIT(2) | BIT(11) | BIT(15);
	u32 later = BIT(4) | BIT(31);

	set_bit(2, armed);
	set_bit(15, armed);
	set_bit(127, armed);
	KUNIT_EXPECT_EQ(test, t6050_spmi_ack_mask(first, 0, &bus,
						apple_sleep_test_spmi_wake_armed), (u32)BIT(11));
	KUNIT_EXPECT_EQ(test, t6050_spmi_ack_mask(later, 3, &bus,
						apple_sleep_test_spmi_wake_armed), (u32)BIT(4));
	KUNIT_EXPECT_EQ(test, t6050_spmi_ack_mask(later, 2, &bus,
						apple_sleep_test_spmi_wake_armed), later);
	KUNIT_EXPECT_EQ(test, t6050_spmi_ack_mask(first, 0, NULL,
						apple_sleep_test_spmi_wake_armed), first);
	bitmap_zero(armed, 32 * T6050_SPMI_SRC_WORDS);
	KUNIT_EXPECT_EQ(test, t6050_spmi_ack_mask(first, 0, &bus,
						apple_sleep_test_spmi_wake_armed), first);
}

struct apple_sleep_test_apcie_child {
	int devfn;
	int slot;
};

static void apple_sleep_test_apcie_children(struct kunit *test, struct apple_sleep *s,
					    const struct apple_sleep_test_apcie_child *c,
					    unsigned int n)
{
	static u32 fake_port[APCIE_SLEEP_PORTS_MAX], fake_phy[APCIE_SLEEP_PORTS_MAX];
	unsigned int i;
	int slot;

	/* What apple_sleep_map_apcie() does per available child, with the blocks mapped. */
	for (i = 0; i < n; i++) {
		slot = apple_sleep_apcie_slot(s, c[i].devfn);
		KUNIT_EXPECT_EQ_MSG(test, slot, c[i].slot, "child %u (devfn %d)", i, c[i].devfn);
		if (slot >= 0)
			apple_sleep_apcie_add_port(s, slot,
					(void __iomem __force *)&fake_port[s->napcie_ports],
					(void __iomem __force *)&fake_phy[s->napcie_ports], true);
	}
}

/* The iMacs' lane setup is 2: it outlives a later try with the block off, and 0 stays 0. */
static void apple_sleep_test_apcie_lane_cfg(struct kunit *test)
{
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	void __iomem *rc = (__force void __iomem *)regs;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_EXPECT_EQ(test, sleep_apcie_lane_cfg(rc, true, 0), 0U);
	writel(2, rc + APCIE_RC_ZERO);
	KUNIT_EXPECT_EQ(test, sleep_apcie_lane_cfg(rc, true, 0), 2U);
	writel(0, rc + APCIE_RC_ZERO);
	KUNIT_EXPECT_EQ(test, sleep_apcie_lane_cfg(rc, false, 2), 2U);
	KUNIT_EXPECT_EQ(test, sleep_apcie_lane_cfg(NULL, true, 2), 2U);
	KUNIT_EXPECT_EQ(test, sleep_apcie_lane_cfg(rc, true, 2), 0U);
}

/*
 * Ports are keyed by the PCI slot, decoded as the PERST# lookup decodes it: two functions
 * of one slot are one port, mapped and stopped once, and a second function never takes
 * another port's entry.
 */
static void apple_sleep_test_apcie_slots(struct kunit *test)
{
	/* Radio in slot 0 with two functions, Ethernet in slot 2 (J773g-like). */
	static const struct apple_sleep_test_apcie_child two_fn[] = {
		{ PCI_DEVFN(0, 0), 0 },
		{ PCI_DEVFN(0, 1), -EEXIST },
		{ PCI_DEVFN(2, 0), 2 },
	};
	/* Extra functions come before the fourth port: the array still holds all four. */
	static const struct apple_sleep_test_apcie_child full[] = {
		{ PCI_DEVFN(0, 0), 0 },
		{ PCI_DEVFN(0, 1), -EEXIST },
		{ PCI_DEVFN(2, 0), 2 },
		{ PCI_DEVFN(2, 3), -EEXIST },
		{ -EINVAL, -EINVAL },
		{ PCI_DEVFN(1, 0), 1 },
		{ PCI_DEVFN(0, 2), -EEXIST },
		{ PCI_DEVFN(3, 0), 3 },
		{ PCI_DEVFN(3, 1), -EEXIST },
		{ PCI_DEVFN(4, 0), -ENOSPC },
	};
	static const int full_order[] = { 0, 2, 1, 3 };
	struct apple_sleep *s;
	unsigned int i;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	apple_sleep_test_apcie_children(test, s, two_fn, ARRAY_SIZE(two_fn));
	KUNIT_ASSERT_EQ(test, s->napcie_ports, 2u);
	KUNIT_EXPECT_EQ(test, s->apcie_ports[0].idx, 0);
	KUNIT_EXPECT_EQ(test, s->apcie_ports[1].idx, 2);
	KUNIT_EXPECT_PTR_NE(test, s->apcie_ports[0].port, s->apcie_ports[1].port);
	/* PERST# from the slot 2 node lands on that port only. */
	apple_sleep_set_apcie_perst(s, PCI_SLOT(PCI_DEVFN(2, 0)), 17, true);
	KUNIT_EXPECT_EQ(test, s->apcie_ports[0].perst, -1);
	KUNIT_EXPECT_EQ(test, s->apcie_ports[1].perst, 17);
	KUNIT_EXPECT_TRUE(test, s->apcie_ports[1].perst_low);

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	apple_sleep_test_apcie_children(test, s, full, ARRAY_SIZE(full));
	KUNIT_ASSERT_EQ(test, s->napcie_ports, (unsigned int)APCIE_SLEEP_PORTS_MAX);
	for (i = 0; i < ARRAY_SIZE(full_order); i++) {
		KUNIT_EXPECT_EQ(test, s->apcie_ports[i].idx, full_order[i]);
		KUNIT_EXPECT_TRUE(test, s->apcie_ports[i].enabled);
	}
}

static void apple_sleep_test_t6040_wdt_span(struct kunit *test)
{
	struct resource full = DEFINE_RES_MEM(T6040_WDT_PA, 0x4000);
	struct resource exact = DEFINE_RES_MEM(T6040_WDT_PA, T6040_WDT_SIZE);
	struct resource short_wd2 = DEFINE_RES_MEM(T6040_WDT_PA, WDT_WD2_CTL);
	struct resource wd0_only = DEFINE_RES_MEM(T6040_WDT_PA, 0x10);
	struct resource elsewhere = DEFINE_RES_MEM(0x23d2b0000ULL, 0x4000);

	KUNIT_EXPECT_EQ(test, T6040_WDT_SIZE, (size_t)0x30);
	KUNIT_EXPECT_TRUE(test, t6040_wdt_resource_ok(&full));
	KUNIT_EXPECT_TRUE(test, t6040_wdt_resource_ok(&exact));
	/* At the right address but short of WD2_CTL: rejected. */
	KUNIT_EXPECT_FALSE(test, t6040_wdt_resource_ok(&short_wd2));
	KUNIT_EXPECT_FALSE(test, t6040_wdt_resource_ok(&wd0_only));
	KUNIT_EXPECT_FALSE(test, t6040_wdt_resource_ok(&elsewhere));
}

static void apple_sleep_test_t6040_wake_masks(struct kunit *test)
{
	struct apple_sleep *s;
	u32 mask[WAKE_WORDS] = {};
	bool found_smc_outbox = false;
	unsigned int i;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = &t6040_sleep_soc;

	KUNIT_ASSERT_EQ(test, s->soc->wake_words, (unsigned int)AOP_WAKE_WORDS);
	KUNIT_ASSERT_LE(test, s->soc->nwake_names, (unsigned int)WAKE_SOURCES_MAX);
	for (i = 0; i < s->soc->nwake_names; i++) {
		s->wake_enable[i] = s->soc->wake_names[i].id;
		if (!strcmp(s->soc->wake_names[i].name, "SMC.OutboxNotEmpty")) {
			found_smc_outbox = true;
			KUNIT_EXPECT_EQ(test, s->soc->wake_names[i].id, 106U);
		}
	}
	s->wake_enable_count = s->soc->nwake_names;
	KUNIT_EXPECT_TRUE(test, found_smc_outbox);

	sleep_wake_masks(s, mask);
	for (i = 0; i < AOP_WAKE_WORDS; i++)
		KUNIT_EXPECT_EQ_MSG(test, mask[i], t6040_wake_mask[i], "word %u", i);
}

static void apple_sleep_test_t6040_gp_port_stop(struct kunit *test)
{
	struct apple_sleep *core;
	struct t6040_sleep *ts;
	u32 *port, *phy, *gp_pins, *pins_saved;
	unsigned long *pins_skip;
	u32 orig_pin = FIELD_PREP(PIN_MODE, PIN_MODE_OUT) | GP_PIN_DATA;

	core = kunit_kzalloc(test, sizeof(*core), GFP_KERNEL);
	ts = kunit_kzalloc(test, sizeof(*ts), GFP_KERNEL);
	port = kunit_kcalloc(test, 0x900 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	phy = kunit_kcalloc(test, 1, sizeof(u32), GFP_KERNEL);
	gp_pins = kunit_kcalloc(test, 8, sizeof(u32), GFP_KERNEL);
	pins_saved = kunit_kcalloc(test, 8, sizeof(u32), GFP_KERNEL);
	pins_skip = kunit_kcalloc(test, BITS_TO_LONGS(8), sizeof(unsigned long), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core);
	KUNIT_ASSERT_NOT_NULL(test, ts);
	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, phy);
	KUNIT_ASSERT_NOT_NULL(test, gp_pins);
	KUNIT_ASSERT_NOT_NULL(test, pins_saved);
	KUNIT_ASSERT_NOT_NULL(test, pins_skip);

	core->pins_saved = pins_saved;
	core->pins_skip = pins_skip;
	core->npins = 8;
	core->pins_saved_valid = true;

	ts->core = core;
	ts->gp_port[0] = (void __iomem *)port;
	ts->gp_phy[0] = (void __iomem *)phy;
	ts->gp_pins = (void __iomem *)gp_pins;
	ts->gp_perst[0] = 4;
	ts->gp_perst_low[0] = true;
	ts->gp_perst_on_ap = true;

	/* 1. Active link reaching L2: holds PERST# in pins_saved and clears REFCLKCGEN. */
	port[APCIE_PORT_LINKSTS / sizeof(u32)] = APCIE_PORT_LINKSTS_UP |
						 SLEEP_PCIE_PORT_LINKSTS_L2;
	port[APCIE_PORT_APPCLK / sizeof(u32)] = APCIE_PORT_APPCLK_EN;
	port[APCIE_PORT_PERST / sizeof(u32)] = 1;
	*phy = APCIE_PHY_CTRL_CLK0REQ | APCIE_PORT_PHY_REFCLKCGEN |
	       APCIE_PORT_PHY_EN0 | APCIE_PORT_PHY_EN1;
	gp_pins[4] = orig_pin;
	pins_saved[4] = orig_pin;

	t6040_gp_port_stop(ts, 0);
	KUNIT_EXPECT_EQ(test, port[APCIE_PORT_L2 / sizeof(u32)], (u32)APCIE_PORT_L2_ENTER);
	KUNIT_EXPECT_EQ(test, ts->poll_timeouts, 1U);
	KUNIT_EXPECT_EQ(test, gp_pins[4], orig_pin & ~GP_PIN_DATA);
	KUNIT_EXPECT_EQ(test, pins_saved[4], orig_pin & ~GP_PIN_DATA);
	KUNIT_EXPECT_EQ(test, *phy & APCIE_PORT_PHY_REFCLKCGEN, 0U);

	/* 2. Active link without L2 status triggers the L2 poll timeout. */
	ts->poll_timeouts = 0;
	port[APCIE_PORT_LINKSTS / sizeof(u32)] = APCIE_PORT_LINKSTS_UP;
	port[APCIE_PORT_APPCLK / sizeof(u32)] = APCIE_PORT_APPCLK_EN;
	gp_pins[4] = orig_pin;
	pins_saved[4] = orig_pin;
	*phy = APCIE_PHY_CTRL_CLK0REQ | APCIE_PORT_PHY_REFCLKCGEN;
	t6040_gp_port_stop(ts, 0);
	KUNIT_EXPECT_EQ(test, ts->poll_timeouts, 2U);

	/* 3. Non-AP pinctrl or skipped pin must not overwrite core->pins_saved. */
	ts->gp_perst_on_ap = false;
	port[APCIE_PORT_LINKSTS / sizeof(u32)] = 0;
	port[APCIE_PORT_APPCLK / sizeof(u32)] = APCIE_PORT_APPCLK_EN;
	*phy = APCIE_PHY_CTRL_CLK0REQ;
	gp_pins[4] = orig_pin;
	pins_saved[4] = orig_pin;
	t6040_gp_port_stop(ts, 0);
	KUNIT_EXPECT_EQ(test, gp_pins[4], orig_pin & ~GP_PIN_DATA);
	KUNIT_EXPECT_EQ(test, pins_saved[4], orig_pin);

	ts->gp_perst_on_ap = true;
	set_bit(4, pins_skip);
	port[APCIE_PORT_APPCLK / sizeof(u32)] = APCIE_PORT_APPCLK_EN;
	*phy = APCIE_PHY_CTRL_CLK0REQ;
	gp_pins[4] = orig_pin;
	pins_saved[4] = orig_pin;
	t6040_gp_port_stop(ts, 0);
	KUNIT_EXPECT_EQ(test, gp_pins[4], orig_pin & ~GP_PIN_DATA);
	KUNIT_EXPECT_EQ(test, pins_saved[4], orig_pin);
}

/* The pins come back as saved, but the keyboard and trackpad controller stays off. */
static void apple_sleep_test_restore_pins_hid_enable(struct kunit *test)
{
	u32 on = FIELD_PREP(PIN_MODE, PIN_MODE_OUT) | PIN_DATA;
	u32 other = BIT(9);	/* a bit that is not the mode or the level */
	struct apple_sleep *s, *saved = apple_sleep;
	u32 *regs;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	s->npins = 8;
	s->pins = (void __force __iomem *)regs;
	s->pins_saved = kunit_kcalloc(test, s->npins, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->pins_saved);
	s->pins_skip = kunit_kcalloc(test, BITS_TO_LONGS(s->npins), sizeof(long), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->pins_skip);
	s->dev = kunit_device_register(test, "apple-sleep-pins");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, s->dev);

	/* Both were on when the pins were saved. Only pin 5 is the controller's. */
	s->pins_saved[4] = on | other;
	s->pins_saved[5] = on | other;
	s->hid_en_pin = 5;
	s->pins_lost = true;
	apple_sleep = s;
	apple_sleep_restore_pins();
	KUNIT_EXPECT_EQ(test, regs[4], on | other);
	KUNIT_EXPECT_EQ(test, regs[5], (on & ~PIN_DATA) | other);

	/* An active-low line is off when high. */
	s->hid_en_active_low = true;
	s->pins_saved[5] = (on & ~PIN_DATA) | other;
	s->pins_lost = true;
	apple_sleep_restore_pins();
	KUNIT_EXPECT_EQ(test, regs[5], on | other);

	/* Without such a controller every pin comes back as saved. */
	s->hid_en_pin = -1;
	s->pins_saved[5] = on;
	s->pins_lost = true;
	apple_sleep_restore_pins();
	KUNIT_EXPECT_EQ(test, regs[5], on);
	apple_sleep = saved;
}

struct apple_sleep_test_slp_ddr_saved {
	bool usb;
	unsigned int coproc;
	bool coproc_en;
	void __iomem *word;
	bool crashed;
	bool deep_once;
};

struct apple_sleep_test_slp_ddr_state {
	u32 fake_wake;
	struct apple_sleep_soc soc;
	struct apple_sleep sleep;
	struct apple_sleep_test_slp_ddr_saved saved;
};

static void apple_sleep_test_slp_ddr_restore(void *data)
{
	struct apple_sleep_test_slp_ddr_saved *saved = data;

	guard(spinlock_irqsave)(&sleep_slp_ddr_lock);
	sleep_slp_ddr_usb = saved->usb;
	sleep_slp_ddr_coproc = saved->coproc;
	sleep_slp_ddr_coproc_en = saved->coproc_en;
	sleep_slp_ddr_word = saved->word;
	sleep_slp_ddr_crashed = saved->crashed;
	sleep_slp_ddr_deep_once = saved->deep_once;
}

static void apple_sleep_test_slp_ddr_voters(struct kunit *test)
{
	struct apple_sleep_test_slp_ddr_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	scoped_guard(spinlock_irqsave, &sleep_slp_ddr_lock) {
		st->saved.usb = sleep_slp_ddr_usb;
		st->saved.coproc = sleep_slp_ddr_coproc;
		st->saved.coproc_en = sleep_slp_ddr_coproc_en;
		st->saved.word = sleep_slp_ddr_word;
		st->saved.crashed = sleep_slp_ddr_crashed;
		st->saved.deep_once = sleep_slp_ddr_deep_once;
		sleep_slp_ddr_usb = false;
		sleep_slp_ddr_coproc = 0;
		sleep_slp_ddr_coproc_en = false;
		sleep_slp_ddr_word = NULL;
		sleep_slp_ddr_crashed = false;
		sleep_slp_ddr_deep_once = false;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_slp_ddr_restore,
						  &st->saved), 0);

	st->fake_wake = 0xdead0000U;
	st->sleep.soc = &st->soc;
	st->sleep.wake = (void __iomem __force *)&st->fake_wake;

	/* A coprocessor vote taken before sleep probes stays deferred until bind. */
	apple_sleep_coproc_slp_ddr(true);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);

	/* A SoC without coproc_slp_ddr ignores coprocessor votes (USB still works). */
	st->soc.coproc_slp_ddr = false;
	sleep_slp_ddr_bind(&st->sleep);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);

	apple_sleep_usb_slp_ddr(true);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U | WAKE_SLP_DDR_USB);
	apple_sleep_usb_slp_ddr(false);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);

	/* A SoC with coproc_slp_ddr applies the deferred vote and preserves other bits. */
	st->soc.coproc_slp_ddr = true;
	sleep_slp_ddr_bind(&st->sleep);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U | WAKE_SLP_DDR_USB);

	/* Coprocessor votes are refcounted and guard against underflow. */
	apple_sleep_coproc_slp_ddr(true);
	apple_sleep_coproc_slp_ddr(false);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U | WAKE_SLP_DDR_USB);
	apple_sleep_coproc_slp_ddr(false);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);
	apple_sleep_coproc_slp_ddr(false);
	apple_sleep_coproc_slp_ddr(true);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U | WAKE_SLP_DDR_USB);

	/* deep_once overrides active votes for one sleep and restores on clear. */
	sleep_slp_ddr_set_deep_once(true);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);
	sleep_slp_ddr_set_deep_once(false);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U | WAKE_SLP_DDR_USB);

	/* A crashed unmanaged coprocessor permanently clears bit 0. */
	scoped_guard(spinlock_irqsave, &sleep_slp_ddr_lock) {
		sleep_slp_ddr_crashed = true;
		sleep_slp_ddr_write();
	}
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);
	apple_sleep_usb_slp_ddr(true);
	KUNIT_EXPECT_EQ(test, st->fake_wake, 0xdead0000U);

	/* Only T8112 enables coprocessor SLP_DDR votes among matched profiles. */
	for (const struct of_device_id *id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;
		bool want = !strcmp(id->compatible, "apple,t8112-sleep");

		KUNIT_EXPECT_EQ_MSG(test, soc->coproc_slp_ddr, want, "%s", id->compatible);
	}
}

/*
 * T8103 refuses S2R entry when SEP is unbound or has no stop callback, or when
 * AOP is unbound while running (RUN=1) or has no mapped RUN control. An
 * unstarted desktop AOP (RUN=0) is allowed.
 */
static void apple_sleep_test_t8103_gates(struct kunit *test)
{
	const struct apple_sleep_soc *soc = &t8103_sleep_soc;
	u32 *fake_asc;
	struct apple_sleep *s;
	bool saw_sep = false, saw_aop = false;
	unsigned int i;

	KUNIT_EXPECT_TRUE(test, sleep_enclave_missing_for(soc, false));
	KUNIT_EXPECT_FALSE(test, sleep_enclave_missing_for(soc, true));
	KUNIT_EXPECT_TRUE(test, soc->strict_gate_inventory);
	KUNIT_ASSERT_EQ(test, soc->ngate_coprocs, 2u);
	for (i = 0; i < soc->ngate_coprocs; i++) {
		const struct apple_sleep_gate_coproc *g = &soc->gate_coprocs[i];

		KUNIT_ASSERT_NOT_NULL(test, g->compatible);
		KUNIT_EXPECT_TRUE(test, g->strict_unbound);
		if (!strcmp(g->compatible, "apple,sep")) {
			saw_sep = true;
		} else if (!strcmp(g->compatible, "apple,t8103-aop")) {
			KUNIT_EXPECT_TRUE(test, g->allow_unstarted);
			KUNIT_EXPECT_TRUE(test, g->explicit_run_index);
			KUNIT_EXPECT_EQ(test, g->run_index, 1);
			saw_aop = true;
		}
	}
	KUNIT_EXPECT_TRUE(test, saw_sep);
	KUNIT_EXPECT_TRUE(test, saw_aop);

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	fake_asc = kunit_kzalloc(test, ASC_CPU_CONTROL + sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_asc);

	s->soc = soc;
	s->gate_count = 2;
	s->gate[0] = (struct apple_sleep_gate){
		.name = "sep",
		.bound = true,
		.sep = true,
		.strict_unbound = true,
	};
	s->gate[1] = (struct apple_sleep_gate){
		.name = "aop",
		.bound = true,
		.allow_unstarted = true,
		.strict_unbound = true,
	};

	/* SEP bound without registered stop callback must refuse. */
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, false));

	/* Both SEP (with stop callback) and AOP bound must pass. */
	KUNIT_EXPECT_FALSE(test, apple_sleep_gate_failed(s, true));

	/* Unbound SEP must refuse even if a stop callback exists. */
	s->gate[0].bound = false;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));
	s->gate[0].bound = true;

	/* Unbound AOP with no RUN control mapped must refuse. */
	s->gate[1].bound = false;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));

	/* Unbound AOP that iBoot started (RUN=1) must refuse. */
	s->gate[1].asc = (void __iomem __force *)fake_asc;
	fake_asc[ASC_CPU_CONTROL / sizeof(u32)] = ASC_CPU_CONTROL_RUN;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));

	/* Unbound AOP left unstarted by iBoot (RUN=0, e.g. J274) must pass. */
	fake_asc[ASC_CPU_CONTROL / sizeof(u32)] = 0;
	KUNIT_EXPECT_FALSE(test, apple_sleep_gate_failed(s, true));
}

/*
 * T8103 and T8112 both support 13.5.0 DCP S2R (gated on apple,display-power)
 * and legacy GPU commit-stop S2R, while older (< 13.5) stubs remain demoted
 * to s2idle.
 */
static void apple_sleep_test_t8103_legacy_fw_policy(struct kunit *test)
{
	static const u32 fw_13_5_0[3] = { 13, 5, 0 };
	static const u32 fw_13_5_1[3] = { 13, 5, 1 };
	static const u32 fw_13_3_0[3] = { 13, 3, 0 };
	static const u32 fw_12_3_0[3] = { 12, 3, 0 };

	KUNIT_EXPECT_TRUE(test, t8103_sleep_soc.display_power_dt);
	KUNIT_EXPECT_TRUE(test, t8103_sleep_soc.display_legacy_no_wake);
	KUNIT_EXPECT_TRUE(test, t8103_sleep_soc.display_13_5_wake);
	KUNIT_EXPECT_FALSE(test, t8103_sleep_soc.display_13_5_ext_untested);

	KUNIT_EXPECT_TRUE(test, t8112_sleep_soc.display_power_dt);
	KUNIT_EXPECT_TRUE(test, t8112_sleep_soc.display_legacy_no_wake);
	KUNIT_EXPECT_TRUE(test, t8112_sleep_soc.display_13_5_wake);
	KUNIT_EXPECT_TRUE(test, t8112_sleep_soc.display_13_5_ext_untested);

	KUNIT_EXPECT_FALSE(test, t6000_sleep_soc.display_legacy_no_wake);
	KUNIT_EXPECT_FALSE(test, t6000_sleep_soc.display_13_5_wake);

	KUNIT_EXPECT_TRUE(test, sleep_dcp_is_13_5(NULL, fw_13_5_0));
	KUNIT_EXPECT_FALSE(test, sleep_dcp_is_13_5(NULL, fw_13_5_1));
	KUNIT_EXPECT_FALSE(test, sleep_dcp_is_13_5(NULL, fw_13_3_0));
	KUNIT_EXPECT_FALSE(test, sleep_dcp_is_13_5(NULL, fw_12_3_0));
}

struct apple_sleep_test_coproc_state {
	struct apple_sleep *saved_sleep;
	struct apple_sleep_coproc saved_coprocs[SLEEP_COPROCS];
	struct apple_sleep_soc soc;
	struct apple_sleep sleep;
	struct device dummy_dev;
};

static void apple_sleep_test_coproc_restore(void *data)
{
	struct apple_sleep_test_coproc_state *st = data;

	guard(mutex)(&apple_sleep_coprocs_lock);
	apple_sleep = st->saved_sleep;
	memcpy(apple_sleep_coprocs, st->saved_coprocs, sizeof(apple_sleep_coprocs));
}

static void apple_sleep_test_coproc_lowers(struct kunit *test)
{
	struct apple_sleep_test_coproc_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	scoped_guard(mutex, &apple_sleep_coprocs_lock) {
		st->saved_sleep = apple_sleep;
		memcpy(st->saved_coprocs, apple_sleep_coprocs, sizeof(apple_sleep_coprocs));
		memset(apple_sleep_coprocs, 0, sizeof(apple_sleep_coprocs));
		st->sleep.soc = &st->soc;
		apple_sleep = &st->sleep;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_coproc_restore, st), 0);

	/* Ready second-pass coprocessor (e.g. SIO) must keep its power domain up. */
	apple_sleep_coprocs[0].dev = &st->dummy_dev;
	apple_sleep_coprocs[0].ready = true;
	apple_sleep_coprocs[0].first = false;
	apple_sleep_coprocs[0].ps = T8122_PS_SIO_CPU;
	KUNIT_EXPECT_TRUE(test, apple_sleep_coproc_lowers(T8122_PS_SIO_CPU));
	KUNIT_EXPECT_FALSE(test, apple_sleep_coproc_lowers(0x218));

	/* An unready coprocessor does not block stray lowering. */
	apple_sleep_coprocs[0].ready = false;
	KUNIT_EXPECT_FALSE(test, apple_sleep_coproc_lowers(T8122_PS_SIO_CPU));

	/* A ready coprocessor without a power domain (ps == 0) never matches offset 0. */
	apple_sleep_coprocs[0].ready = true;
	apple_sleep_coprocs[0].ps = 0;
	KUNIT_EXPECT_FALSE(test, apple_sleep_coproc_lowers(0));
}

struct apple_sleep_test_quiesced_cb {
	unsigned int checks;
	unsigned int stops;
};

static int apple_sleep_test_quiesced_check(void *data)
{
	struct apple_sleep_test_quiesced_cb *cb = data;

	cb->checks++;
	return -EBUSY;
}

static int apple_sleep_test_quiesced_stop(void *data)
{
	struct apple_sleep_test_quiesced_cb *cb = data;

	cb->stops++;
	return -EIO;
}

/*
 * A coprocessor already stopped and powered down (for example runtime-suspended
 * SIO) passes readiness while skipping stray hold, last_check, last_stop, and
 * commit-time ASC MMIO.
 */
static void apple_sleep_test_coproc_quiesced(struct kunit *test)
{
	static const struct apple_sleep_ops empty_ops = {};
	struct apple_sleep_test_coproc_state *st;
	struct apple_sleep_test_quiesced_cb cb = {};
	struct apple_sleep_coproc *c;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	scoped_guard(mutex, &apple_sleep_coprocs_lock) {
		st->saved_sleep = apple_sleep;
		memcpy(st->saved_coprocs, apple_sleep_coprocs, sizeof(apple_sleep_coprocs));
		memset(apple_sleep_coprocs, 0, sizeof(apple_sleep_coprocs));
		st->soc.ops = &empty_ops;
		st->sleep.soc = &st->soc;
		apple_sleep = &st->sleep;

		/*
		 * Populate slot 0 directly (apple_sleep_coproc_register() checks EL2),
		 * using an unmapped non-NULL ASC sentinel so any MMIO touch would fault.
		 */
		c = &apple_sleep_coprocs[0];
		c->dev = &st->dummy_dev;
		c->asc = (void __iomem *)0x1000;
		c->last_check = apple_sleep_test_quiesced_check;
		c->last_stop = apple_sleep_test_quiesced_stop;
		c->data = &cb;
		c->ps = T8122_PS_SIO_CPU;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_coproc_restore, st), 0);

	apple_sleep_coproc_set_quiesced(&st->dummy_dev);
	KUNIT_EXPECT_TRUE(test, c->ready);
	KUNIT_EXPECT_TRUE(test, c->stopped);
	KUNIT_EXPECT_TRUE(test, apple_sleep_coproc_stopped(&st->dummy_dev));
	KUNIT_EXPECT_FALSE(test, apple_sleep_coproc_lowers(T8122_PS_SIO_CPU));

	KUNIT_EXPECT_EQ(test, apple_sleep_coprocs_check(&st->sleep), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_coprocs_check_all(), 0);
	apple_sleep_coprocs_stop(&st->sleep, false);
	KUNIT_EXPECT_EQ(test, apple_sleep_coprocs_stop_all(), 0);
	KUNIT_EXPECT_NULL(test, apple_sleep_coprocs_stop_failed());
	KUNIT_EXPECT_EQ(test, cb.checks, 0U);
	KUNIT_EXPECT_EQ(test, cb.stops, 0U);

	/* Resuming clears both ready and stopped so the next sleep must re-arm. */
	apple_sleep_coproc_set_ready(&st->dummy_dev, false);
	KUNIT_EXPECT_FALSE(test, c->ready);
	KUNIT_EXPECT_FALSE(test, c->stopped);
	KUNIT_EXPECT_FALSE(test, apple_sleep_coproc_stopped(&st->dummy_dev));
}

/* s2idle lists fit the driver's books, have no duplicates, and exclude wake/core domains. */
static void apple_sleep_test_s2idle_safety(struct kunit *test)
{
	static const u32 core_ps[] = {
		0x110, 0x120, 0x138, 0x538, 0x540, 0x548, 0xc00,
	};
	static const u32 t8132_active_ps[] = {
		0x288, 0x290, 0x298, 0x2a0, 0x2a8, 0x2e0, 0x2e8, 0x380, 0x390,
	};
	static const u32 wake_aon[] = {
		0x90, 0xb0, 0xc0,
	};
	const struct of_device_id *id;

	for (id = apple_sleep_of_match; id->compatible[0]; id++) {
		const struct apple_sleep_soc *soc = id->data;
		int i, j;

		KUNIT_EXPECT_LE(test, soc->s2idle_ps_off.count, SLEEP_S2IDLE_PS_MAX);
		KUNIT_EXPECT_LE(test, soc->s2idle_ps_extra.count, SLEEP_S2IDLE_PS_EXTRA_MAX);
		KUNIT_EXPECT_LE(test, soc->s2idle_aon_off.count, SLEEP_S2IDLE_AON_MAX);
		KUNIT_EXPECT_LE(test, soc->s2idle_aon_auto.count, SLEEP_S2IDLE_AON_MAX);

		for (i = 0; i < soc->s2idle_ps_off.count; i++) {
			u32 off = soc->s2idle_ps_off.offset[i];

			for (j = 0; j < i; j++)
				KUNIT_EXPECT_NE(test, soc->s2idle_ps_off.offset[j], off);
			for (j = 0; j < ARRAY_SIZE(core_ps); j++)
				KUNIT_EXPECT_NE_MSG(test, off, core_ps[j],
						    "%s: core word %#x in s2idle_ps_off",
						    id->compatible, off);
		}
		for (i = 0; i < soc->s2idle_ps_extra.count; i++) {
			u32 off = soc->s2idle_ps_extra.offset[i];

			for (j = 0; j < i; j++)
				KUNIT_EXPECT_NE(test, soc->s2idle_ps_extra.offset[j], off);
			for (j = 0; j < ARRAY_SIZE(core_ps); j++)
				KUNIT_EXPECT_NE_MSG(test, off, core_ps[j],
						    "%s: core word %#x in s2idle_ps_extra",
						    id->compatible, off);
			KUNIT_EXPECT_LT(test, sleep_ps_find(soc->s2idle_ps_off.offset,
							    soc->s2idle_ps_off.count, off), 0);
			KUNIT_EXPECT_GE(test, sleep_ps_find(soc->ps_macos_off.offset,
							    soc->ps_macos_off.count, off), 0);
		}
		if (soc == &t8132_sleep_soc) {
			for (i = 0; i < ARRAY_SIZE(t8132_active_ps); i++) {
				KUNIT_EXPECT_LT_MSG(test,
						    sleep_ps_find(soc->s2idle_ps_off.offset,
								  soc->s2idle_ps_off.count,
								  t8132_active_ps[i]),
						    0,
						    "%s: active DT word %#x in s2idle_ps_off",
						    id->compatible, t8132_active_ps[i]);
				KUNIT_EXPECT_LT_MSG(test,
						    sleep_ps_find(soc->s2idle_ps_extra.offset,
								  soc->s2idle_ps_extra.count,
								  t8132_active_ps[i]),
						    0,
						    "%s: active DT word %#x in s2idle_ps_extra",
						    id->compatible, t8132_active_ps[i]);
			}
		}
		for (i = 0; i < soc->s2idle_aon_off.count; i++) {
			u32 off = soc->s2idle_aon_off.offset[i];

			for (j = 0; j < i; j++)
				KUNIT_EXPECT_NE(test, soc->s2idle_aon_off.offset[j], off);
			for (j = 0; j < ARRAY_SIZE(wake_aon); j++)
				KUNIT_EXPECT_NE_MSG(test, off, wake_aon[j],
						    "%s: wake word %#x in s2idle_aon_off",
						    id->compatible, off);
			KUNIT_EXPECT_LT(test, sleep_ps_find(soc->s2idle_aon_auto.offset,
							    soc->s2idle_aon_auto.count, off), 0);
		}
		for (i = 0; i < soc->s2idle_aon_auto.count; i++) {
			u32 off = soc->s2idle_aon_auto.offset[i];

			for (j = 0; j < i; j++)
				KUNIT_EXPECT_NE(test, soc->s2idle_aon_auto.offset[j], off);
		}
	}
}

static void apple_sleep_test_t8132_amcc1_stop(struct kunit *test)
{
	struct apple_sleep *s;
	u8 (*amcc_mem)[0x1000];
	u32 (*mcc_mem)[4];
	unsigned int i;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	amcc_mem = kunit_kcalloc(test, 4, sizeof(*amcc_mem), GFP_KERNEL);
	mcc_mem = kunit_kcalloc(test, 4, sizeof(*mcc_mem), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, amcc_mem);
	KUNIT_ASSERT_NOT_NULL(test, mcc_mem);

	s->soc = &t8132_sleep_soc;
	for (i = 0; i < 4; i++) {
		s->amcc[i] = (__force void __iomem *)amcc_mem[i];
		s->mcc[i] = (__force void __iomem *)mcc_mem[i];
		*(u64 *)(amcc_mem[i] + T8132_AMCC_ENABLES) = GENMASK_ULL(9, 0);
		*(u64 *)(amcc_mem[i] + T8132_AMCC_STAGES) = 0x7;
		mcc_mem[i][MCC_ENABLES / 4] = 0x3f;
		mcc_mem[i][MCC_LANES / 4] = 0xf;
	}

	/* Older 2-plane/2-channel DTB leaves AMCC1 (planes 2..3, channels 2..3) untouched. */
	s->namcc_mapped = 2;
	s->nmcc_mapped = 2;
	t8132_sleep_mcc_stop(s);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_ENABLES), 0ULL);
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_STAGES), 0ULL);
		KUNIT_EXPECT_EQ(test, mcc_mem[i][MCC_ENABLES / 4], 0U);
	}
	KUNIT_EXPECT_EQ(test, mcc_mem[0][MCC_LANES / 4], 0U);
	KUNIT_EXPECT_EQ(test, mcc_mem[1][MCC_LANES / 4], 0xfU);
	for (i = 2; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_ENABLES),
				GENMASK_ULL(9, 0));
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_STAGES), 0x7ULL);
		KUNIT_EXPECT_EQ(test, mcc_mem[i][MCC_ENABLES / 4], 0x3fU);
		KUNIT_EXPECT_EQ(test, mcc_mem[i][MCC_LANES / 4], 0xfU);
	}

	/* Updated 4-plane/4-channel DTB steps down both AMCC0 and AMCC1 planes/channels. */
	for (i = 0; i < 4; i++) {
		*(u64 *)(amcc_mem[i] + T8132_AMCC_ENABLES) = GENMASK_ULL(9, 0);
		*(u64 *)(amcc_mem[i] + T8132_AMCC_STAGES) = 0x7;
		mcc_mem[i][MCC_ENABLES / 4] = 0x3f;
		mcc_mem[i][MCC_LANES / 4] = 0xf;
	}
	s->namcc_mapped = 4;
	s->nmcc_mapped = 4;
	t8132_sleep_mcc_stop(s);
	for (i = 0; i < 4; i++) {
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_ENABLES), 0ULL);
		KUNIT_EXPECT_EQ(test, *(u64 *)(amcc_mem[i] + T8132_AMCC_STAGES), 0ULL);
		KUNIT_EXPECT_EQ(test, mcc_mem[i][MCC_ENABLES / 4], 0U);
	}
	KUNIT_EXPECT_EQ(test, mcc_mem[0][MCC_LANES / 4], 0U);
	for (i = 1; i < 4; i++)
		KUNIT_EXPECT_EQ(test, mcc_mem[i][MCC_LANES / 4], 0xfU);
}

struct apple_sleep_test_ext_wake_saved {
	struct apple_sleep *sleep;
	bool smc_woke_alone;
	int lid_closed;
	int radio_woke;
};

static void apple_sleep_test_ext_wake_restore(void *data)
{
	struct apple_sleep_test_ext_wake_saved *saved = data;

	apple_sleep = saved->sleep;
	WRITE_ONCE(sleep_smc_woke_alone, saved->smc_woke_alone);
	WRITE_ONCE(sleep_lid_closed, saved->lid_closed);
	WRITE_ONCE(sleep_radio_woke, saved->radio_woke);
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
}

static void apple_sleep_test_external_dark_wake(struct kunit *test)
{
	struct apple_sleep_test_ext_wake_saved *saved;

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);

	saved->sleep = apple_sleep;
	saved->smc_woke_alone = READ_ONCE(sleep_smc_woke_alone);
	saved->lid_closed = READ_ONCE(sleep_lid_closed);
	saved->radio_woke = READ_ONCE(sleep_radio_woke);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_ext_wake_restore,
						  saved), 0);

	apple_sleep = NULL;
	apple_sleep_reset_wake_state();
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);

	/* Without smc_woke_alone, standalone-driver dark wake hooks stay no-ops. */
	apple_sleep_lid_closed_wake(42);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	apple_sleep_port_wake(true, 42);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());

	/* With smc_woke_alone set, closed-lid port and lid-closed wakes mark dark wake. */
	apple_sleep_set_smc_woke_alone(true);
	apple_sleep_port_wake(false, 42);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	apple_sleep_port_wake(true, 42);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 42U);

	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_lid_closed_wake(55);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 55U);

	/* Reset clears external smc_woke_alone alongside lid and radio wake state. */
	apple_sleep_lid_at_wake(true);
	apple_sleep_radio_at_wake(true);
	apple_sleep_reset_wake_state();
	KUNIT_EXPECT_EQ(test, apple_sleep_lid_closed_at_wake(), -ENODATA);
	KUNIT_EXPECT_EQ(test, apple_sleep_radio_woke(), -ENODATA);
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_port_wake(true, 66);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
}

/* A plug wake is dark until a port reports a cable. With the lid closed it stays dark. */
static void apple_sleep_test_plug_wake(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "plug-wake");
	struct apple_sleep_test_ext_wake_saved *saved;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->sleep = apple_sleep;
	saved->smc_woke_alone = READ_ONCE(sleep_smc_woke_alone);
	saved->lid_closed = READ_ONCE(sleep_lid_closed);
	saved->radio_woke = READ_ONCE(sleep_radio_woke);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_ext_wake_restore,
						  saved), 0);
	apple_sleep = NULL;
	apple_sleep_reset_wake_state();
	pm_suspend_clear_flags();
	pm_wakeup_clear(0);

	apple_sleep_plug_wake(42);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 42U);
	pm_end_dark_wake();
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	apple_sleep_plug_changed(dev);
	pm_end_dark_wake();
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());

	pm_wakeup_clear(0);
	apple_sleep_reset_wake_state();
	apple_sleep_set_smc_woke_alone(true);
	apple_sleep_port_wake(true, 42);
	apple_sleep_plug_changed(dev);
	KUNIT_EXPECT_FALSE(test, pm_wakeup_pending());
	pm_end_dark_wake();
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	pm_suspend_clear_flags();
}

static void apple_sleep_test_lid_closed_mtp_dock_dark_wake(struct kunit *test)
{
	struct apple_sleep_test_ext_wake_saved *saved;
	struct apple_sleep *s;
	const u32 smc_bit = 161;	/* T8132 SMC.CPUWakeupAP */
	const u32 mtp_dock_bit = 85;	/* T8132 MTP.DOCK.CHANNELS.AP0.IRQ */
	const u32 mtp_outbox_bit = 104;	/* T8132 MTP.OutboxNotEmpty */
	const u32 spmi_bit = 145;	/* T8132 NUB.SPMI0.SW3 */

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->sleep = apple_sleep;
	saved->smc_woke_alone = READ_ONCE(sleep_smc_woke_alone);
	saved->lid_closed = READ_ONCE(sleep_lid_closed);
	saved->radio_woke = READ_ONCE(sleep_radio_woke);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_ext_wake_restore,
						  saved), 0);

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = &t8132_sleep_soc;
	apple_sleep = s;
	memset(s->wake_armed, 0xff, sizeof(s->wake_armed));

	/* 1. SMC alone: strict SMC-only and lid-closed dark wake both hold. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->wake_status[smc_bit / 32] = BIT(smc_bit % 32);
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_TRUE(test, s->smc_woke_alone);
	KUNIT_EXPECT_TRUE(test, s->smc_lid_wake_alone);
	KUNIT_EXPECT_TRUE(test, apple_sleep_wake_smc_only());
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_port_wake(true, 71);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 71U);

	/* 2. MTP.DOCK.CHANNELS.AP0.IRQ alone: lid-closed dark wake only. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->wake_status[mtp_dock_bit / 32] = BIT(mtp_dock_bit % 32);
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_FALSE(test, s->smc_woke_alone);
	KUNIT_EXPECT_TRUE(test, s->smc_lid_wake_alone);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wake_smc_only());
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_port_wake(true, 72);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	apple_sleep_lid_closed_wake(77);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 77U);

	/* 3. SMC + MTP.DOCK.CHANNELS.AP0.IRQ: lid-closed dark wake only. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->wake_status[smc_bit / 32] |= BIT(smc_bit % 32);
	s->wake_status[mtp_dock_bit / 32] |= BIT(mtp_dock_bit % 32);
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_FALSE(test, s->smc_woke_alone);
	KUNIT_EXPECT_TRUE(test, s->smc_lid_wake_alone);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wake_smc_only());
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_port_wake(true, 73);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
	apple_sleep_lid_closed_wake(88);
	KUNIT_EXPECT_TRUE(test, pm_dark_wake());
	KUNIT_EXPECT_EQ(test, READ_ONCE(pm_dark_wake_irq), 88U);

	/* 4. MTP.DOCK + MTP.OutboxNotEmpty (input activity): full wake. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->wake_status[mtp_dock_bit / 32] |= BIT(mtp_dock_bit % 32);
	s->wake_status[mtp_outbox_bit / 32] |= BIT(mtp_outbox_bit % 32);
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_FALSE(test, s->smc_woke_alone);
	KUNIT_EXPECT_FALSE(test, s->smc_lid_wake_alone);
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_lid_closed_wake(89);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());

	/* 5. MTP.DOCK + NUB.SPMI0.SW3 (power button): full wake. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->wake_status[mtp_dock_bit / 32] |= BIT(mtp_dock_bit % 32);
	s->wake_status[spmi_bit / 32] |= BIT(spmi_bit % 32);
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_FALSE(test, s->smc_woke_alone);
	KUNIT_EXPECT_FALSE(test, s->smc_lid_wake_alone);
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_lid_closed_wake(90);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());

	/* 6. Zero wake sources latched: neither dark-wake flag is set. */
	memset(s->wake_status, 0, sizeof(s->wake_status));
	s->smc_woke_alone = apple_sleep_smc_woke_alone(s);
	s->smc_lid_wake_alone = apple_sleep_smc_lid_wake_alone(s);
	KUNIT_EXPECT_FALSE(test, s->smc_woke_alone);
	KUNIT_EXPECT_FALSE(test, s->smc_lid_wake_alone);
	pm_suspend_clear_flags();
	WRITE_ONCE(pm_dark_wake_irq, 0);
	apple_sleep_lid_closed_wake(91);
	KUNIT_EXPECT_FALSE(test, pm_dark_wake());
}

/*
 * A coprocessor explicitly disabled in a board DT (such as internal panel dcp
 * or laptop trackpad mtp on a desktop Mac) does not fail or warn as unbound,
 * while strict_unbound and fail-closed must_stop gates still refuse.
 */
static void apple_sleep_test_disabled_gate(struct kunit *test)
{
	struct apple_sleep_soc soc = {
		.strict_gate_inventory = true,
	};
	struct apple_sleep *s;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = &soc;
	s->gate_count = 1;

	/* Disabled non-strict gate that is not running passes cleanly. */
	s->gate[0] = (struct apple_sleep_gate){
		.name = "mtp",
		.bound = false,
		.disabled = true,
	};
	KUNIT_EXPECT_FALSE(test, apple_sleep_gate_failed(s, true));

	/* Enabled unbound gate still fails under strict_gate_inventory. */
	s->gate[0].disabled = false;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));

	/* Disabled strict_unbound gate still refuses. */
	s->gate[0].disabled = true;
	s->gate[0].strict_unbound = true;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));

	/* Disabled must_stop gate under gate_fail_closed with unread state still refuses. */
	soc.gate_fail_closed = true;
	s->gate[0].strict_unbound = false;
	s->gate[0].must_stop = true;
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(s, true));
}

static void apple_sleep_test_ultra_retry(struct kunit *test)
{
	struct ultra_sleep prior = { .ans_halted = true, .ans_verified = true };

	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(0, true, true, prior.ans_halted));
	ultra_reset_storage(&prior);
	KUNIT_EXPECT_FALSE(test, prior.ans_verified);
	KUNIT_EXPECT_TRUE(test, ultra_retry_allowed(-EAGAIN, false, false, prior.ans_halted));
	KUNIT_EXPECT_TRUE(test, ultra_retry_allowed(-EBUSY, false, false, false));
	KUNIT_EXPECT_TRUE(test, ultra_retry_allowed(-EAGAIN, false, false, false));
	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(-ENOLINK, false, false, false));
	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(-EREMOTEIO, false, false, false));
	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(0, true, false, false));
	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(-EBUSY, false, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_retry_allowed(-EBUSY, false, false, true));
}

static void apple_sleep_test_ultra_siblings(struct kunit *test)
{
	unsigned int cpu;

	for (cpu = 0; cpu < ARRAY_SIZE(ultra_cpus); cpu++)
		KUNIT_EXPECT_EQ(test, ultra_decline_irqs(cpu), !!(ULTRA_BOOT_SIBLINGS & BIT(cpu)));
	KUNIT_EXPECT_FALSE(test, ultra_saved_mask(0x3c));
	KUNIT_EXPECT_TRUE(test, ultra_saved_mask(0x3e));
}

static struct {
	unsigned long held_mask;
	unsigned long off_mask;
	unsigned long flip_to_off_on_held;
	unsigned int wait_calls;
	unsigned int settle_at;
	bool settle_to_off;
} ultra_test_spin;

static bool ultra_test_spin_held(unsigned int cpu)
{
	bool is_held = !!(ultra_test_spin.held_mask & BIT(cpu));

	if (ultra_test_spin.flip_to_off_on_held & BIT(cpu)) {
		ultra_test_spin.flip_to_off_on_held &= ~BIT(cpu);
		ultra_test_spin.off_mask |= BIT(cpu);
		ultra_test_spin.held_mask &= ~BIT(cpu);
		return false;
	}
	return is_held;
}

static bool ultra_test_spin_off(unsigned int cpu)
{
	return !!(ultra_test_spin.off_mask & BIT(cpu));
}

static void ultra_test_spin_wait(void)
{
	ultra_test_spin.wait_calls++;
	if (ultra_test_spin.settle_at && ultra_test_spin.wait_calls >= ultra_test_spin.settle_at) {
		if (ultra_test_spin.settle_to_off)
			ultra_test_spin.off_mask |= BIT(0);
		ultra_test_spin.held_mask &= ~BIT(0);
	}
}

static void apple_sleep_test_ultra_siblings_timeout(struct kunit *test)
{
	struct cpumask targets;

	/* Late-stopping CPU still in held (not yet tracked_off) is retained. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.held_mask = BIT(0);
	cpumask_clear(&targets);
	cpumask_set_cpu(0, &targets);
	KUNIT_EXPECT_TRUE(test, ultra_prune_targets_with(&targets, ultra_test_spin_held,
							 ultra_test_spin_off));
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &targets));

	/*
	 * Transition held=1,off=0 -> held=0,off=1 right as held() runs must
	 * still observe off=1 and never drop the CPU from targets.
	 */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.held_mask = BIT(0);
	ultra_test_spin.flip_to_off_on_held = BIT(0);
	cpumask_clear(&targets);
	cpumask_set_cpu(0, &targets);
	KUNIT_EXPECT_TRUE(test, ultra_prune_targets_with(&targets, ultra_test_spin_held,
							 ultra_test_spin_off));
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &targets));

	/* Cleanly unheld CPU (!held && !off) is dropped so restart won't kick it. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	cpumask_clear(&targets);
	cpumask_set_cpu(0, &targets);
	KUNIT_EXPECT_FALSE(test, ultra_prune_targets_with(&targets, ultra_test_spin_held,
							  ultra_test_spin_off));
	KUNIT_EXPECT_TRUE(test, cpumask_empty(&targets));

	if (nr_cpu_ids >= 6) {
		unsigned int cpu;

		/* Mixed boot siblings: CPU 1 off, CPU 2 late-stopping held, CPUs 3..5 parked. */
		memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
		ultra_test_spin.off_mask = BIT(1);
		ultra_test_spin.held_mask = BIT(2);
		cpumask_clear(&targets);
		for (cpu = 1; cpu < 6; cpu++)
			cpumask_set_cpu(cpu, &targets);
		KUNIT_EXPECT_TRUE(test, ultra_prune_targets_with(&targets, ultra_test_spin_held,
								 ultra_test_spin_off));
		KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(1, &targets));
		KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(2, &targets));
		KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(3, &targets));
		KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(4, &targets));
		KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(5, &targets));

		/* Only a single late-stopping held sibling still flags recovery. */
		memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
		ultra_test_spin.held_mask = BIT(5);
		cpumask_clear(&targets);
		for (cpu = 1; cpu < 6; cpu++)
			cpumask_set_cpu(cpu, &targets);
		KUNIT_EXPECT_TRUE(test, ultra_prune_targets_with(&targets, ultra_test_spin_held,
								 ultra_test_spin_off));
		KUNIT_EXPECT_EQ(test, cpumask_weight(&targets), 1U);
		KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(5, &targets));
	}

	/* ultra_wait_cpu_off(): immediate off -> 1 without waiting. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.off_mask = BIT(0);
	KUNIT_EXPECT_EQ(test, ultra_wait_cpu_off(0, ultra_test_spin_held, ultra_test_spin_off,
						 8, ultra_test_spin_wait), 1);
	KUNIT_EXPECT_EQ(test, ultra_test_spin.wait_calls, 0U);

	/* Late-stopping CPU transitions held -> off during wait -> returns 1. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.held_mask = BIT(0);
	ultra_test_spin.settle_at = 3;
	ultra_test_spin.settle_to_off = true;
	KUNIT_EXPECT_EQ(test, ultra_wait_cpu_off(0, ultra_test_spin_held, ultra_test_spin_off,
						 8, ultra_test_spin_wait), 1);
	KUNIT_EXPECT_EQ(test, ultra_test_spin.wait_calls, 3U);

	/* CPU finishes exiting hold back to park -> returns 0 (no kick). */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.held_mask = BIT(0);
	ultra_test_spin.settle_at = 2;
	ultra_test_spin.settle_to_off = false;
	KUNIT_EXPECT_EQ(test, ultra_wait_cpu_off(0, ultra_test_spin_held, ultra_test_spin_off,
						 8, ultra_test_spin_wait), 0);
	KUNIT_EXPECT_EQ(test, ultra_test_spin.wait_calls, 2U);

	/* Already cleanly parked -> returns 0 immediately. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	KUNIT_EXPECT_EQ(test, ultra_wait_cpu_off(0, ultra_test_spin_held, ultra_test_spin_off,
						 8, ultra_test_spin_wait), 0);
	KUNIT_EXPECT_EQ(test, ultra_test_spin.wait_calls, 0U);

	/* Permanently held CPU times out -> returns -EIO without claiming off. */
	memset(&ultra_test_spin, 0, sizeof(ultra_test_spin));
	ultra_test_spin.held_mask = BIT(0);
	KUNIT_EXPECT_EQ(test, ultra_wait_cpu_off(0, ultra_test_spin_held, ultra_test_spin_off,
						 4, ultra_test_spin_wait), -EIO);
	KUNIT_EXPECT_EQ(test, ultra_test_spin.wait_calls, 4U);
}

static void apple_sleep_test_ultra_tables(struct kunit *test)
{
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ARRAY_SIZE(t6050_tables), 3U);
	KUNIT_EXPECT_EQ(test, ultra_table_page(0), 0x2807ec000ULL);
	KUNIT_EXPECT_EQ(test, ultra_table_page(1), 0x280950000ULL);
	KUNIT_EXPECT_EQ(test, ultra_table_page(2), 0x23807dc000ULL);
	for (i = 0; i < 3; i++) {
		const struct apple_sleep_region_table *t = &t6050_tables[i];

		KUNIT_EXPECT_EQ(test, ultra_table_page(i + 3), ultra_table_page(i) + BIT_ULL(38));
		KUNIT_EXPECT_LT(test, t->count, 32U);
		KUNIT_EXPECT_LT(test, t->count * t->stride, SZ_4K);
	}
	KUNIT_EXPECT_EQ(test, ultra_table_page(6), 0ULL);
	KUNIT_EXPECT_EQ(test, ultra_table_page(UINT_MAX), 0ULL);
}





static void apple_sleep_test_ultra_stack(struct kunit *test)
{
	unsigned long base = THREAD_SIZE;
	unsigned long last = 2 * THREAD_SIZE - sizeof(struct sleep_stack_data);

	KUNIT_EXPECT_TRUE(test, ultra_stack_valid(base, base));
	KUNIT_EXPECT_TRUE(test, ultra_stack_valid(base, last));
	KUNIT_EXPECT_FALSE(test, ultra_stack_valid(base, last + 16));
	KUNIT_EXPECT_FALSE(test, ultra_stack_valid(base, base - 16));
	KUNIT_EXPECT_FALSE(test, ultra_stack_valid(base, base + 1));
	KUNIT_EXPECT_FALSE(test, ultra_stack_valid(base, ULONG_MAX - 15));
}

static void apple_sleep_test_ultra_wake(struct kunit *test)
{
	u32 allowed[ULTRA_WAKE_WORDS] = {}, mask = 0;

	KUNIT_EXPECT_EQ(test, ultra_wake_source(allowed, false, 76), 0);
	KUNIT_EXPECT_EQ(test, allowed[2], (u32)BIT(12));
	KUNIT_EXPECT_EQ(test, ultra_wake_source(allowed, false, 319), 0);
	KUNIT_EXPECT_EQ(test, allowed[9], (u32)BIT(31));
	KUNIT_EXPECT_LT(test, ultra_wake_source(allowed, false, 320), 0);
	KUNIT_EXPECT_EQ(test, ultra_wake_source(allowed, true, 1), 0);
	KUNIT_EXPECT_LT(test, ultra_wake_source(allowed, true, 32), 0);
	KUNIT_EXPECT_EQ(test, allowed[10], (u32)BIT(1));
	KUNIT_EXPECT_EQ(test, ultra_wake_plan(0x1f, allowed[10], 0, &mask), 0);
	KUNIT_EXPECT_EQ(test, mask, 0x1dU);
	KUNIT_EXPECT_LT(test, ultra_wake_plan(1, allowed[10], 0, &mask), 0);
	KUNIT_EXPECT_LT(test, ultra_wake_plan(3, 0, 4, &mask), 0);
	KUNIT_EXPECT_LT(test, ultra_wake_plan(3, 0, 3, &mask), 0);
}

static void apple_sleep_test_ultra_late(struct kunit *test)
{
	struct ultra_snapshot p[2] = {};
	unsigned int d;

	p[1].aop[0] = p[1].aop[1] = 0xff;
	for (d = 0; d < 2; d++) {
		p[d].mcps = p[d].mcps_after = d ? 12 : 8;
		p[d].extended = true;
		p[d].cpu30 = p[d].cpu34 = BIT(8);
		p[d].sio = p[d].sio_cpu = 0xf0000ff;
	}
	p[0].sio |= PS_AUTO_ENABLE;
	KUNIT_EXPECT_TRUE(test, ultra_sio_restore_ok(p, 0, 0x1f0000ff, 0x1400034f, 0xf000344));
	KUNIT_EXPECT_TRUE(test, ultra_sio_restore_ok(p + 1, 1, 0xf0003ff, 0xf0003ff, 0xf000344));
	KUNIT_EXPECT_FALSE(test, ultra_sio_restore_ok(p, 0, 0xf000300, 0x1400034f, 0xf000344));
	KUNIT_EXPECT_FALSE(test, ultra_sio_restore_ok(p, 0, 0x1f0000ff, 0x14000b4f, 0xf000344));
	KUNIT_EXPECT_FALSE(test, ultra_sio_restore_ok(p, 0, 0x1f0000ff, 0x1400034f, 0xf000300));
	KUNIT_EXPECT_FALSE(test, ultra_sio_restore_ok(p + 1, 1, 0xff, 0x1400034f, 0xf000344));
	for (d = 0; d < 2; d++) {
		KUNIT_EXPECT_TRUE(test, ultra_late_ready(p));
		p[d].extended = false;
		KUNIT_EXPECT_FALSE(test, ultra_late_ready(p));
		p[d].extended = true;
		p[d].sio ^= PS_ACTUAL;
		KUNIT_EXPECT_FALSE(test, ultra_late_ready(p));
		p[d].sio ^= PS_ACTUAL;
		p[d].sio_cpu |= PS_BUSY;
		KUNIT_EXPECT_FALSE(test, ultra_late_ready(p));
		p[d].sio_cpu &= ~PS_BUSY;
		p[d].cpu34 = 0;
		KUNIT_EXPECT_FALSE(test, ultra_late_ready(p));
		p[d].cpu34 = BIT(8);
		p[d].mcps_after ^= BIT(3);
		KUNIT_EXPECT_FALSE(test, ultra_late_ready(p));
		p[d].mcps_after = p[d].mcps;
	}
	KUNIT_EXPECT_TRUE(test, ultra_late_ready(p));
}

static void apple_sleep_test_ultra_gpio(struct kunit *test)
{
	struct ultra_snapshot p = { .mcps = 12, .mcps_after = 12, .aop = { 0xf0002ff, 0x2ff } };
	unsigned int i;

	KUNIT_EXPECT_TRUE(test, ultra_gpio_powered(&p));
	for (i = 0; i < 2; i++) {
		u32 saved = p.aop[i];

		p.aop[i] = 0x244;
		KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
		p.aop[i] = 0;
		KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
		p.aop[i] = saved | PS_BUSY;
		KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
		p.aop[i] = saved | PS_DEV_DISABLE;
		KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
		p.aop[i] = saved & ~PS_TARGET;
		KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
		p.aop[i] = saved;
	}
	p.mcps_after = 8;
	KUNIT_EXPECT_FALSE(test, ultra_gpio_powered(&p));
}

static void apple_sleep_test_ultra_aura(struct kunit *test)
{
	struct aura_s2r_mailbox m = { .magic = AURA_S2R_MAGIC, .boot_mpidr = 42 };

	KUNIT_EXPECT_TRUE(test, ultra_device_participant(true, false, false));
	KUNIT_EXPECT_TRUE(test, ultra_device_participant(false, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_device_participant(false, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_device_participant(false, false, true));
	KUNIT_EXPECT_FALSE(test, ultra_device_participant(false, false, false));
	KUNIT_EXPECT_TRUE(test, ultra_epoch_valid(1, 1, false));
	KUNIT_EXPECT_TRUE(test, ultra_epoch_valid(2, 1, true));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(1, 1, true));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(2, 0, true));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(3, 1, true));
	KUNIT_EXPECT_TRUE(test, ultra_epoch_valid(3, 2, true));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(2, 2, true));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(4, 2, true));
	KUNIT_EXPECT_TRUE(test, ultra_epoch_valid(3, 3, false));
	KUNIT_EXPECT_FALSE(test, ultra_epoch_valid(U32_MAX, U32_MAX, false));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_fits_entry(0, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_fits_entry(165, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_fits_entry(189, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_fits_entry(190, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(true, false, 162, 162, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(true, false, 400, 400, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(true, false, 161, 161, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(true, false, 720, 720, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(true, false, 760, 760, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(true, false, 86400, 86400, 100));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_queued(false, false, 0, 0, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(true, false, 300, 0, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(false, true, 0, 0, 100));
	KUNIT_EXPECT_TRUE(test, ultra_disk_safe(true, false));
	KUNIT_EXPECT_TRUE(test, ultra_disk_safe(true, true));
	KUNIT_EXPECT_TRUE(test, ultra_disk_safe(false, true));
	KUNIT_EXPECT_FALSE(test, ultra_disk_safe(false, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(true, false, 205, 206, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(true, true, 205, 205, 100));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_queued(false, false, 205, 205, 100));
	KUNIT_EXPECT_TRUE(test, ultra_return_mailbox(&m, 42, false));
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 42, true));
	m.resumes = 1;
	KUNIT_EXPECT_TRUE(test, ultra_return_mailbox(&m, 42, true));
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 42, false));
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 43, true));
	m.resume_pa = PAGE_SIZE;
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 42, true));
	m.resume_pa = 0;
	m.resumes = 2;
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 42, true));
	m.resumes = 1;
	m.magic = 0;
	KUNIT_EXPECT_FALSE(test, ultra_return_mailbox(&m, 42, true));
}

static void apple_sleep_test_ultra_storage(struct kunit *test)
{
	struct ultra_storage_state p = {
		.ans = 0x1f0003ff, .leaf = { 0x1f0003ff, 0x1f0003ff },
		.parent = { 0x2ff, 0x2ff }, .gate = { 0x80070300, 0x80070300 },
		.gp = 0xf000300, .gp_gate = 0xc0070300,
	};

	for (unsigned int n = 0; n <= 2; n++) {
		for (unsigned int i = 0; i <= 3; i++)
			KUNIT_EXPECT_EQ(test, ultra_storage_expected(&p, i), n == i);
		for (unsigned int i = 0; i < sizeof(p); i++) {
			struct ultra_storage_state bad = p;

			((u8 *)&bad)[i] ^= 1;
			KUNIT_EXPECT_FALSE(test, ultra_storage_expected(&bad, n));
		}
		if (n == 2)
			break;
		p.leaf[n] = 0xf000300;
		KUNIT_EXPECT_FALSE(test, ultra_storage_expected(&p, n + 1));
		p.gate[n] = 0xc0070300;
	}
}

static void apple_sleep_test_ultra_loader(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ultra_loader_enabled(1));
	KUNIT_EXPECT_TRUE(test, ultra_loader_enabled(0x101));
	KUNIT_EXPECT_FALSE(test, ultra_loader_enabled(0));
	KUNIT_EXPECT_FALSE(test, ultra_loader_enabled(0x100));
	KUNIT_EXPECT_FALSE(test, ultra_loader_enabled(U32_MAX));
}

static void apple_sleep_test_ultra_hold(struct kunit *test)
{
	u32 m = 0x8e010001, hz = WDT_TICKS_PER_S;

	KUNIT_EXPECT_TRUE(test, ultra_hold_valid(m, 0x22, 5, 1, hz));
	KUNIT_EXPECT_TRUE(test, ultra_hold_valid(0x8a010001, 0x22, 5, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(0x8f010001, 0x22, 5, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(0x0e010001, 0x22, 5, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(U32_MAX, 0x22, 5, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(m, 0x23, 5, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(m, 0x22, 1, 0, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(m, 0x22, 5, 100, 1));
	KUNIT_EXPECT_FALSE(test, ultra_hold_valid(m, 0x22, 5, 0, 2 * hz));
}


static void apple_sleep_test_ultra_engine(struct kunit *test)
{
	KUNIT_EXPECT_FALSE(test, apple_sleep_managed_owner());
	KUNIT_EXPECT_TRUE(test, ultra_atc_off(0x300, 0, 0x200));
	KUNIT_EXPECT_FALSE(test, ultra_atc_off(0x2ff, 0x2ff, 0));
	KUNIT_EXPECT_FALSE(test, ultra_atc_off(0, PS_TARGET, 0));
	KUNIT_EXPECT_FALSE(test, ultra_atc_off(PS_ACTUAL, 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_atc_off(0, 0, PS_BUSY));
	KUNIT_EXPECT_FALSE(test, ultra_atc_off(~0U, 0, 0));
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x1000030f), 0x1004030fU);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x0f0403ff), 0x40304U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x0f0400ff), 0x40304U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x0f040bff), 0U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x1000070f), 0U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x100000ff), 0U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0), 0U);
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(~0U), 0U);
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 132, 132, 100, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 164, 164, 100, false));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_verified(true, false, 164, 164, 100, true));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_verified(true, false, 164, 164, 102, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 164, 164, 103, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 164, 164, 99, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 163, 164, 100, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, true, 164, 164, 100, true));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(false, false, 164, 164, 100, true));
	KUNIT_EXPECT_TRUE(test, ultra_boot_sequence(0x100, true));
	KUNIT_EXPECT_FALSE(test, ultra_boot_sequence(0x104, true));
	KUNIT_EXPECT_FALSE(test, ultra_boot_sequence(0x2100, true));
	KUNIT_EXPECT_TRUE(test, ultra_worker_idle(0x89, 0x89, true));
	KUNIT_EXPECT_FALSE(test, ultra_worker_idle(0x89, 0, true));
	KUNIT_EXPECT_FALSE(test, ultra_worker_idle(0x89, 0x89, false));
	KUNIT_EXPECT_FALSE(test, ultra_worker_idle(0x22, 0x22, true));
	KUNIT_EXPECT_EQ(test, ultra_afr_gate(0x0f0003ff), 0x40304U);
	KUNIT_EXPECT_TRUE(test, ultra_engine_state(false, 8, 12, 15, 0x104, 62));
	KUNIT_EXPECT_TRUE(test, ultra_engine_state(true, 3, 12, 15, 0x104, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(false, 3, 12, 15, 0x104, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(true, 8, 12, 15, 0x104, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(true, 3, 8, 15, 0x104, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(true, 3, 12, 0, 0x104, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(true, 3, 12, 15, 0x100, 62));
	KUNIT_EXPECT_FALSE(test, ultra_engine_state(true, 3, 12, 15, 0x104, 60));
}

static void apple_sleep_test_ultra_isolated(struct kunit *test)
{
	unsigned int d, i;

	KUNIT_EXPECT_TRUE(test, ultra_alarm_verified(true, false, 132, 132, 100, false));
	KUNIT_EXPECT_TRUE(test, ultra_alarm_verified(true, false, 132, 132, 102, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 132, 132, 103, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 132, 132, 99, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, true, 132, 132, 100, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(false, false, 132, 132, 100, false));
	KUNIT_EXPECT_FALSE(test, ultra_alarm_verified(true, false, 131, 132, 100, false));

	for (d = 0; d < 2; d++) {
		for (i = 0; i < ULTRA_WAKE_WORDS; i++) {
			u32 implemented = 0xaffff, normal = 0x80000;
			u32 mask = ultra_managed_wake_mask(true, d, i, implemented, normal);
			u32 open = d ? 0 : i == 2 ? BIT(12) : i == 3 ? 0x84000000U : 0;

			KUNIT_EXPECT_EQ(test, ultra_session_wake_mask(d, i, U32_MAX, 0, true), ~open);
			KUNIT_EXPECT_EQ(test, ultra_session_wake_mask(d, i, U32_MAX, 0, false),
					!d && i == ULTRA_SMC_WORD ? ~ULTRA_SMC_BITS : U32_MAX);
			KUNIT_EXPECT_EQ(test, ultra_session_wake_mask(d, i, U32_MAX, U32_MAX, true),
					U32_MAX);
			KUNIT_EXPECT_EQ(test, ultra_session_wake_mask(d, i, 0, 0, true), 0U);

			KUNIT_EXPECT_EQ(test, ultra_managed_wake_mask(false, d, i,
								      implemented, normal),
					normal);
			KUNIT_EXPECT_EQ(test, mask, !d && i == 2 ? 0xaefffU : implemented);
			KUNIT_EXPECT_EQ(test, ultra_managed_wake_mask(true, d, i, implemented,
					implemented), implemented);
		}
	}
}

static void apple_sleep_test_ultra_restart(struct kunit *test)
{
	unsigned int i;

	KUNIT_EXPECT_FALSE(test, apple_sleep_managed_notice_allowed());
	KUNIT_EXPECT_TRUE(test, ultra_ans_stop_ready(3, 12, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_ans_stop_ready(8, 12, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_ans_stop_ready(3, 4, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_ans_stop_ready(3, 12, false, false));
	KUNIT_EXPECT_FALSE(test, ultra_ans_stop_ready(3, 12, true, true));
	KUNIT_EXPECT_TRUE(test, ultra_sep_ready(0x1000030f));
	KUNIT_EXPECT_TRUE(test, ultra_sep_ready(0x1f0003ff));
	KUNIT_EXPECT_FALSE(test, ultra_sep_ready(0x1000070f));
	KUNIT_EXPECT_FALSE(test, ultra_sep_ready(0x1000034f));
	KUNIT_EXPECT_FALSE(test, ultra_sep_ready(0x10000bff));
	KUNIT_EXPECT_FALSE(test, ultra_sep_ready(0x10000300));
	KUNIT_EXPECT_TRUE(test, ultra_cut_ready(1, 62, 255, 3, 8, 12));
	for (i = 1; i < 6; i++)
		KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62 ^ BIT(i), 255, 3, 8, 12));
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62, 255 ^ BIT(i), 3, 8, 12));
	KUNIT_EXPECT_FALSE(test, ultra_cut_ready(2, 62, 255, 3, 8, 12));
	KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62, 255, 1, 8, 12));
	KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62, 255, 2, 8, 12));
	KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62, 255, 3, 8, 8));
	KUNIT_EXPECT_FALSE(test, ultra_cut_ready(1, 62, 255, 3, 3, 12));
	KUNIT_EXPECT_FALSE(test, apple_sleep_gpu_terminal());
	KUNIT_EXPECT_FALSE(test, apple_sleep_sep_stop_allowed(false));
	KUNIT_EXPECT_FALSE(test, apple_sleep_sep_stop_allowed(true));
}

static void apple_sleep_test_ultra_vector(struct kunit *test)
{
	u64 v = 0x10000004001ULL;

	KUNIT_EXPECT_TRUE(test, ultra_vector_valid(v, 0, 0));
	KUNIT_EXPECT_TRUE(test, ultra_vector_valid(v, v, 0));
	KUNIT_EXPECT_TRUE(test, ultra_vector_valid(v | BIT_ULL(52), 0, 0));
	KUNIT_EXPECT_TRUE(test, ultra_vector_valid(v, v | BIT_ULL(52), v));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(v, v, v | BIT_ULL(52)));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(v + SZ_4K, v, 0));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(v - 1, 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(v | BIT(1), 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(1, 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_vector_valid(U64_MAX, 0, 0));
	KUNIT_EXPECT_TRUE(test, ultra_in_window(0x1000, 0x2000, 0x2000, 0x1000));
	KUNIT_EXPECT_FALSE(test, ultra_in_window(0x1000, 0x2000, 0xfff, 4));
	KUNIT_EXPECT_FALSE(test, ultra_in_window(0x1000, 0x2000, 0x2001, 0x1000));
	KUNIT_EXPECT_FALSE(test, ultra_in_window(0x1000, 0x2000, 0x1000, 0));
	KUNIT_EXPECT_FALSE(test, ultra_in_window(U64_MAX - 3, 4, U64_MAX - 3, 4));
}

static void apple_sleep_test_ultra_floor_status(struct kunit *test)
{
	u32 saved = 0xc0000001;
	unsigned int i;

	KUNIT_EXPECT_EQ(test, ultra_floor_status(saved), 0);
	KUNIT_EXPECT_EQ(test, ultra_floor_status(0x80000001), -EAGAIN);
	for (i = 0; i < 32; i++)
		KUNIT_EXPECT_EQ(test, ultra_floor_status(saved ^ BIT(i)),
				i == 30 ? -EAGAIN : -EIO);
	KUNIT_EXPECT_EQ(test, ultra_floor_status(1), -EIO);
	KUNIT_EXPECT_EQ(test, ultra_floor_status(U32_MAX), -EIO);
}

static void apple_sleep_test_ultra_masked_floor(struct kunit *test)
{
	const u32 ok = ULTRA_PMC_SETTLED, busy = ok & ~BIT(30);
	struct ultra_snapshot p = { .idle = 0xf, .stop_status = 0xc0000001 };
	unsigned int d, i;

	p.rails[5] = 0xb;
	for (d = 0; d < 2; d++) {
		p.rails[0] = p.rails[1] = d ? 0 : 0xa;
		p.floor[0] = 0x15;
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0x15, ok, ok), 0);
		KUNIT_EXPECT_LT(test, ultra_floor_state(&p, d, 0, ok, ok), 0);
		p.floor[0] = 0;
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, ok, ok), 0);
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, busy, ok), -EAGAIN);
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, ok, busy), -EAGAIN);
		p.stop_status = busy;
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, ok, ok), -EAGAIN);
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, 1, ok), -EIO);
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, ok, 1), -EIO);
		p.status[0] = 1;
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0, busy, busy), -EBUSY);
		p.status[0] = 0;
		p.stop_status = 0xc0000001;
		for (i = 0; i < 4; i++) {
			p.rails[i] |= BIT(0);
			KUNIT_EXPECT_LT(test, ultra_floor_state(&p, d, 0, ok, ok), 0);
			p.rails[i] &= ~BIT(0);
		}
		for (i = 0; i < ARRAY_SIZE(p.status); i++) {
			p.status[i] = 1;
			KUNIT_EXPECT_LT(test, ultra_floor_state(&p, d, 0, ok, ok), 0);
			p.status[i] = 0;
		}
		p.floor[0] = 0xffffffff;
		KUNIT_EXPECT_LT(test, ultra_floor_state(&p, d, p.floor[0], ok, ok), 0);
	}
}

/* A running PMP's vote changes at any time. Only the rails' masks keep it out. */
static void apple_sleep_test_ultra_live_floor(struct kunit *test)
{
	const u32 ok = ULTRA_PMC_SETTLED;
	struct ultra_snapshot p = { .idle = 0xf, .stop_status = ok, .pmp = true };
	unsigned int d, i;

	p.rails[5] = 0xb;
	for (d = 0; d < 2; d++) {
		p.rails[0] = p.rails[1] = d ? 0 : 0xa;
		p.floor[0] = 0x33;
		KUNIT_EXPECT_TRUE(test, ultra_pmc_idle(&p, d));
		KUNIT_EXPECT_EQ(test, ultra_floor_state(&p, d, 0x15, ok, ok), 0);
		p.pmp = false;
		KUNIT_EXPECT_FALSE(test, ultra_pmc_idle(&p, d));
		p.pmp = true;
		p.rails[0] |= BIT(0);
		KUNIT_EXPECT_FALSE(test, ultra_pmc_idle(&p, d));
		p.rails[0] &= ~BIT(0);
		for (i = 1; i < ARRAY_SIZE(p.floor); i++) {
			p.floor[i] = 1;
			KUNIT_EXPECT_FALSE_MSG(test, ultra_pmc_idle(&p, d), "voter %u", i);
			p.floor[i] = 0;
		}
		p.honoured[0] = 1;
		KUNIT_EXPECT_FALSE(test, ultra_pmc_idle(&p, d));
		p.honoured[0] = 0;
	}
}

static void apple_sleep_test_ultra_pmp_entry(struct kunit *test)
{
	/* Never started: no run bit, no status, no request. */
	KUNIT_EXPECT_TRUE(test, ultra_pmp_entry_ok(false, false, true, false, 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(false, false, true, true, 0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(false, false, true, false, 1, 0));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(false, false, false, false, 0, 0));
	/* Taken by the sleep: running until the last step, and stopped after it. */
	KUNIT_EXPECT_TRUE(test, ultra_pmp_entry_ok(true, false, true, true, 1, 0));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(true, false, true, false, 1, 0));
	KUNIT_EXPECT_TRUE(test, ultra_pmp_entry_ok(true, true, true, false, 1, 0));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(true, true, true, true, 1, 0));
	/* A request left set would keep its device up on the PMP's side. */
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(true, false, true, true, 1, BIT(12)));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_entry_ok(true, false, false, true, 1, 0));
}

static void apple_sleep_test_ultra_pmp_words(struct kunit *test)
{
	/* Running, seen awake and gated by the hardware as it idles. */
	KUNIT_EXPECT_TRUE(test, ultra_pmp_word_on(0x1f0f03ff, true));
	KUNIT_EXPECT_TRUE(test, ultra_pmp_word_on(0x1000030f, true));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_word_on(0x10000300, true));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_word_on(0x1000030f | PS_DEV_DISABLE, true));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_word_on(0x1000030f | PS_RESET, true));
	/* Gated without AUTO_ENABLE nothing raises it, and one never started has to be on. */
	KUNIT_EXPECT_FALSE(test, ultra_pmp_word_on(0x0000030f, true));
	KUNIT_EXPECT_FALSE(test, ultra_pmp_word_on(0x1000030f, false));
	KUNIT_EXPECT_TRUE(test, ultra_pmp_word_on(0x0f0003ff, false));

	/* The wake raises them manual and with no minimum, from off, on or automatic. */
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x0f000300), 0x0f00000f);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x0f0003ff), 0x0f00000f);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x1f0f03ff), 0x0f00000f);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x1000030f), 0x0000000f);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x0f000300 | PS_DEV_DISABLE), 0);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x0f000300 | PS_BUSY), 0);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(0x0f000300 | PS_RESET), 0);
	KUNIT_EXPECT_EQ(test, ultra_pmp_raise(U32_MAX), 0);
}

/* What a PMP node's driver answers decides between deep sleep and suspend-to-idle. */
static bool ultra_pmp_objects;

static bool apple_sleep_test_pmp_vetoes(struct device *dev)
{
	return ultra_pmp_objects;
}

static void apple_sleep_test_node_takes_deep(struct kunit *test)
{
	struct device_node pmp = {}, other = {};
	struct device *dev = kunit_device_register(test, "sleep-pmp");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = &pmp;
	ultra_pmp_objects = false;
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(&pmp), -ENODEV);
	KUNIT_ASSERT_EQ(test, devm_apple_sleep_deep_veto(dev, apple_sleep_test_pmp_vetoes), 0);
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(&pmp), 0);
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(&other), -ENODEV);
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(NULL), -ENODEV);
	ultra_pmp_objects = true;
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(&pmp), -EBUSY);
	dev->of_node = NULL;
	kunit_device_unregister(test, dev);
	KUNIT_EXPECT_EQ(test, sleep_node_takes_deep(&pmp), -ENODEV);
}

static void apple_sleep_test_ultra_idle_pair(struct kunit *test)
{
	struct ultra_snapshot p[2] = {};
	unsigned int d, i;

	for (d = 0; d < 2; d++) {
		p[d].mcps = d ? 0xc : 8;
		p[d].idle = 0xf;
		p[d].stop_status = 0xc0000001;
		p[d].rails[5] = 0xb;
		p[d].floor[0] = 0x15;
		p[d].seq[0] = d ? 0x1a : 0x104;
		p[d].seq[1] = 0x1a;
		p[d].seq[2] = 0x1c01a;
		p[d].seq[3] = 0x1c01e;
		p[d].seq[4] = 0x1c00a;
		p[d].valid = GENMASK(21, 0);
		for (i = 0; i < ARRAY_SIZE(ultra_words); i++)
			p[d].gates[i] = BIT(30);
	}
	p[0].req[0] = 0xf;
	p[0].rails[0] = p[0].rails[1] = 0xa;
	p[0].gates[7] = p[0].gates[12] = 0;
	KUNIT_EXPECT_TRUE(test, ultra_idle_pair(p));
	p[0].req[1] = 0x2f;
	p[0].seq[1] = 0x100;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
	p[0].seq[1] = 0x1a;
	p[0].req[1] = 0;
	/* Neither die can supply the other die's exceptions. */
	for (i = 0; i < ARRAY_SIZE(ultra_words); i++) {
		p[1].gates[i] = 0;
		KUNIT_EXPECT_FALSE_MSG(test, ultra_idle_pair(p), "die 1 gate %u", i + 1);
		p[1].gates[i] = BIT(30);
	}
	for (d = 0; d < ARRAY_SIZE(p); d++) {
		p[d].floor[0] = 0;
		KUNIT_EXPECT_TRUE(test, ultra_idle_pair(p));
		p[d].floor[0] = U32_MAX;
		KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
		p[d].floor[0] = 0x15;
		for (i = 0; i < 3; i++) {
			p[d].req[i] ^= 0xf;
			KUNIT_EXPECT_FALSE_MSG(test, ultra_idle_pair(p), "d%u cl%u", d, i);
			p[d].req[i] ^= 0xf;
			p[d].seq[i] ^= 1;
			KUNIT_EXPECT_FALSE_MSG(test, ultra_idle_pair(p), "d%u seq%u", d, i);
			p[d].seq[i] ^= 1;
		}
	}
	KUNIT_EXPECT_TRUE(test, ultra_idle_pair(p));
	p[1].status[3] = 1;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
	p[1].status[3] = 0;
	p[1].rails[0] = 0xa;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
	p[1].rails[0] = 0;
	p[0].gates[0] = 0;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
	p[0].gates[0] = BIT(30);
	p[1].mcps = 8;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
	p[1].mcps = 0xc;
	p[1].honoured[1] = 1;
	KUNIT_EXPECT_FALSE(test, ultra_idle_pair(p));
}

static void apple_sleep_test_ultra_auss(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ultra_auss_safe(0x3ff, 0x300));
	KUNIT_EXPECT_TRUE(test, ultra_auss_safe(0x300, 0));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0x3ff, 0x30f));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0x3ff, 0x3f0));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0x3ff, PS_BUSY));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0x3ff | PS_AUTO_ENABLE, 0));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0x30f, 0));
	KUNIT_EXPECT_FALSE(test, ultra_auss_safe(0xbff, 0));
}

static void apple_sleep_test_ultra_status(struct kunit *test)
{
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ARRAY_SIZE(ultra_disp_status), 28U);
	for (i = 0; i < ARRAY_SIZE(ultra_disp_status); i++) {
		KUNIT_EXPECT_EQ(test, ultra_disp_status[i] % 128, 0x38);
		KUNIT_EXPECT_LT(test, ultra_disp_status[i], 0x4000);
		if (i)
			KUNIT_EXPECT_GT(test, ultra_disp_status[i], ultra_disp_status[i - 1]);
	}
}

static void apple_sleep_test_peripheral_layout(struct kunit *test)
{
	struct resource power = DEFINE_RES_MEM(0x280900000ULL, SZ_16K);
	struct resource gates = DEFINE_RES_MEM(0x280920000ULL, SZ_16K);
	u64 base = 0x280600000ULL;

	KUNIT_ASSERT_TRUE(test, ultra_peripheral_layout(base, &power, &gates));
	base += BIT_ULL(38);
	KUNIT_EXPECT_FALSE(test, ultra_peripheral_layout(base, &power, &gates));
	power.start += BIT_ULL(38);
	power.end += BIT_ULL(38);
	KUNIT_EXPECT_FALSE(test, ultra_peripheral_layout(base, &power, &gates));
	gates.start += BIT_ULL(38);
	gates.end += BIT_ULL(38);
	KUNIT_EXPECT_TRUE(test, ultra_peripheral_layout(base, &power, &gates));
	KUNIT_EXPECT_FALSE(test, ultra_peripheral_layout(base, &gates, &power));
	gates.end--;
	KUNIT_EXPECT_FALSE(test, ultra_peripheral_layout(base, &power, &gates));
}

static void apple_sleep_test_gp_quiet(struct kunit *test)
{
	struct ultra_gp_state g = {
		.shared = { 0xfbc030dc, 0x10, 0x10 }, .root = { 1, 0x140, 1 },
		.common = 0x80300001, .park = 8, .aon = 0x80024, .select = 0xb44, .slice = 2,
	};
	u32 p[] = { 0xff, 0xf0003ff, 0xf0002ff, 0x2ff, 0xf0003ff, 0x1000030f, 0x2ff,
		    0x2ff, 0x1000030f, 0x1000030f, 0x2ff, 0x2ff, 0x1000030f, 0x1000030f };
	u32 gate[] = { 0xc0070300, 0xc0070300, 0x80070300 };

	struct ultra_gp_state after = g;

	/* Repeated system suspend: only the ANS word is still active. */
	KUNIT_ASSERT_EQ(test, ultra_gp_words[5], 0x140);
	p[0] = 0x2ff;
	p[5] = 0x1f0003ff;
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
	KUNIT_EXPECT_TRUE(test, ultra_gp_ans_draining(p, gate, &g));
	KUNIT_EXPECT_EQ(test, p[5], 0x1f0003ffU);
	/* A direct SSD read also woke four other words and both gates. */
	p[8] = p[9] = p[12] = p[13] = 0x1f0003ff;
	gate[0] = gate[1] = 0x80070300;
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
	KUNIT_EXPECT_TRUE(test, ultra_gp_ans_draining(p, gate, &g));
	p[6] = 0x3ff;
	KUNIT_EXPECT_FALSE(test, ultra_gp_ans_draining(p, gate, &g));
	p[6] = 0x2ff;
	p[8] = p[9] = p[12] = p[13] = 0x1000030f;
	gate[0] = gate[1] = 0xc0070300;
	gate[2] ^= BIT(30);
	KUNIT_EXPECT_FALSE(test, ultra_gp_ans_draining(p, gate, &g));
	gate[2] ^= BIT(30);
	g.park = 4;
	KUNIT_EXPECT_FALSE(test, ultra_gp_ans_draining(p, gate, &g));
	g.park = 8;
	p[5] = U32_MAX;
	KUNIT_EXPECT_FALSE(test, ultra_gp_ans_draining(p, gate, &g));
	p[5] = 0x1000030f;
	KUNIT_EXPECT_FALSE(test, ultra_gp_ans_draining(p, gate, &g));
	KUNIT_EXPECT_TRUE(test, ultra_gp_quiet(p, gate, &g));
	p[0] = 0xff;
	KUNIT_EXPECT_TRUE(test, ultra_gp_quiet(p, gate, &g));
	KUNIT_EXPECT_TRUE(test, ultra_gp_recoverable(&g, &after));
	after.shared[2] |= 1;
	KUNIT_EXPECT_TRUE(test, ultra_gp_recoverable(&g, &after));
	after.shared[2] &= ~BIT(4);
	KUNIT_EXPECT_FALSE(test, ultra_gp_recoverable(&g, &after));
	after = g;
	after.shared[0] ^= BIT(27);
	KUNIT_EXPECT_FALSE(test, ultra_gp_recoverable(&g, &after));
	after = g;
	after.root[2] = 0;
	KUNIT_EXPECT_FALSE(test, ultra_gp_recoverable(&g, &after));
	after = g;
	after.common &= ~BIT(31);
	KUNIT_EXPECT_FALSE(test, ultra_gp_recoverable(&g, &after));
	for (int i = 0; i < ARRAY_SIZE(p); i++) {
		p[i] ^= PS_AUTO_ENABLE;
		KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
		p[i] ^= PS_AUTO_ENABLE;
	}
	gate[0] ^= BIT(30);
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
	gate[0] ^= BIT(30);
	g.shared[2] |= 1;
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
	g.shared[2] &= ~1;
	g.park = 4;
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
	g.park = 8;
	g.slice = 0x12;
	KUNIT_EXPECT_FALSE(test, ultra_gp_quiet(p, gate, &g));
}

static void apple_sleep_test_ultra_latches(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ultra_qspi_mux(0x4742c0));
	KUNIT_EXPECT_TRUE(test, ultra_qspi_mux(0x476241));
	KUNIT_EXPECT_FALSE(test, ultra_qspi_mux(0x474000));
	KUNIT_EXPECT_FALSE(test, ultra_qspi_mux(0x474040));
	KUNIT_EXPECT_FALSE(test, ultra_qspi_mux(0x476240 | PIN_LOCK));
	KUNIT_EXPECT_FALSE(test, ultra_qspi_mux(0x476242));
	KUNIT_EXPECT_FALSE(test, ultra_qspi_mux(0x476220));
	KUNIT_EXPECT_TRUE(test, ultra_mailbox_wake(BIT(31), 1, 0, 0, BIT(13)));
	KUNIT_EXPECT_TRUE(test, ultra_mailbox_wake(BIT(31), 1, 0, 0, BIT(0)));
	KUNIT_EXPECT_FALSE(test, ultra_mailbox_wake(BIT(31), 1, BIT(12), 0, BIT(13)));
	KUNIT_EXPECT_FALSE(test, ultra_mailbox_wake(BIT(31), 1, 0, 1, BIT(13)));
	KUNIT_EXPECT_FALSE(test, ultra_mailbox_wake(BIT(31), 1, 0, 0, BIT(13) | BIT(0)));
	KUNIT_EXPECT_FALSE(test, ultra_mailbox_wake(0, 0, BIT(12), 1, BIT(13)));
	KUNIT_EXPECT_FALSE(test, ultra_mailbox_wake(BIT(31), 0, 0, 0, BIT(13)));
	KUNIT_EXPECT_TRUE(test, ultra_old_mailbox(true, BIT(31), 1, BIT(31), BIT(31), 0));
	KUNIT_EXPECT_FALSE(test, ultra_old_mailbox(false, BIT(31), 1, BIT(31), BIT(31), 0));
	KUNIT_EXPECT_FALSE(test, ultra_old_mailbox(true, BIT(31), 0, BIT(31), BIT(31), 0));
	KUNIT_EXPECT_FALSE(test, ultra_old_mailbox(true, BIT(31), 1, BIT(31), BIT(31), 1));
	KUNIT_EXPECT_FALSE(test, ultra_old_mailbox(true, BIT(31), 1, 0, BIT(31), 0));
	KUNIT_EXPECT_FALSE(test, ultra_old_mailbox(true, BIT(31), 1, BIT(31), BIT(31) | BIT(26), 0));
	KUNIT_EXPECT_TRUE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1000, 0, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(false, 0x1000, 0x1000, 0x1000, 0, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0, 0x1000, 0x1000, 0, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0, 0x1000, 0, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1200, 0, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1000, 1, true, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1000, 0, false, true));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1000, 0, true, false));
	KUNIT_EXPECT_FALSE(test, ultra_prior_alarm(true, 0x1000, 0x1000, 0x1000, -EINVAL, true, true));
	KUNIT_EXPECT_EQ(test, ultra_status_offset(0), 0x34);
	KUNIT_EXPECT_EQ(test, ultra_status_offset(76 / 32), 0x3c);
	KUNIT_EXPECT_EQ(test, ultra_status_offset(9), 0x58);
	KUNIT_EXPECT_EQ(test, ultra_status_offset(10), 0x10);
	KUNIT_EXPECT_EQ(test, ultra_status_offset(11), 0);
}

static void apple_sleep_test_bridge_baseline(struct kunit *test)
{
	u32 word = PS_AUTO_ENABLE | PS_TARGET | PS_ACTUAL;

	KUNIT_EXPECT_TRUE(test, ultra_bridge_awake(0, word));
	KUNIT_EXPECT_TRUE(test, ultra_bridge_awake(3, 0x1f0003ff));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(3, 0xf0000ff));
	KUNIT_EXPECT_TRUE(test, ultra_bridge_awake(4, 0xf0000ff));
	KUNIT_EXPECT_TRUE(test, ultra_bridge_awake(11, 0xf0002ff));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(4, word));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(12, 0xf0000ff));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, word & ~PS_ACTUAL));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, word & ~PS_TARGET));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, word | PS_BUSY));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, word | PS_DEV_DISABLE));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, word | BIT(19)));
	KUNIT_EXPECT_FALSE(test, ultra_bridge_awake(0, U32_MAX));
	KUNIT_EXPECT_EQ(test, ARRAY_SIZE(ultra_bridge_offsets), 12);
	for (int i = 0; i < ARRAY_SIZE(ultra_bridge_offsets); i++) {
		KUNIT_EXPECT_LT(test, ultra_bridge_offsets[i], 0x4000);
		KUNIT_EXPECT_EQ(test, ultra_bridge_offsets[i] % 8, 0);
		if (i)
			KUNIT_EXPECT_GT(test, ultra_bridge_offsets[i], ultra_bridge_offsets[i - 1]);
	}
}

static void apple_sleep_test_sync_idle(struct kunit *test)
{
	for (int i = 0; i < 6; i += 2) {
		KUNIT_EXPECT_TRUE(test, ultra_sync_idle(i, 0x01050104));
		KUNIT_EXPECT_FALSE(test, ultra_sync_idle(i, 0));
		KUNIT_EXPECT_FALSE(test, ultra_sync_idle(i, 0x01050100));
		KUNIT_EXPECT_TRUE(test, ultra_sync_idle(i + 1, 0));
		KUNIT_EXPECT_FALSE(test, ultra_sync_idle(i + 1, U32_MAX));
	}
	KUNIT_EXPECT_FALSE(test, ultra_sync_idle(1, 1));
	KUNIT_EXPECT_FALSE(test, ultra_sync_idle(5, 2));
	KUNIT_EXPECT_TRUE(test, ultra_sync_idle(3, 0x10000));
	KUNIT_EXPECT_FALSE(test, ultra_sync_idle(3, BIT(31)));
	for (int i = 24; i < 28; i++)
		KUNIT_EXPECT_FALSE(test, ultra_sync_idle(3, BIT(i)));
	KUNIT_EXPECT_FALSE(test, ultra_sync_idle(6, 0x01050104));
}

static void apple_sleep_test_gp_hold(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ultra_gp_is_off(0xf000300, 0xc0070300));
	KUNIT_EXPECT_FALSE(test, ultra_gp_is_off(0xf000300, 0x80070300));
	KUNIT_EXPECT_FALSE(test, ultra_gp_is_off(0xf0003ff, 0xc0070300));
	KUNIT_EXPECT_FALSE(test, ultra_gp_is_off(0xf000300 | PS_BUSY, 0xc0070300));
	KUNIT_EXPECT_FALSE(test, ultra_gp_is_off(0, 0xc0070300));
	KUNIT_EXPECT_FALSE(test, ultra_gp_is_off(U32_MAX, U32_MAX));
}

static void apple_sleep_test_gp_leaf_power(struct kunit *test)
{
	u32 p[] = { 0xff, 0xf0003ff, 0xf0002ff, 0x2ff, 0xf0003ff, 0x1000030f, 0x2ff,
		    0x2ff, 0x1000030f, 0x1000030f, 0x2ff, 0x2ff, 0x1000030f, 0x1000030f };
	u32 gates[] = { 0xc0070300, 0xc0070300, 0x80070300 };

	KUNIT_ASSERT_EQ(test, ARRAY_SIZE(p), ARRAY_SIZE(ultra_gp_words));
	KUNIT_ASSERT_EQ(test, ultra_gp_words[4], 0x280);
	{
		struct ultra_domains d = {
			.ane = 0x300, .child = { 0x300, 0xf000300, 0x300 },
			.gate = { 0xc0090300, 0xc0090300, 0xc00b0300, 0xc0090300 },
		};
		struct ultra_domains now = d;

		KUNIT_EXPECT_FALSE(test, ultra_ane_can_drop(&d, &now));
		now.ane = 0x3ff;
		KUNIT_EXPECT_FALSE(test, ultra_ane_can_drop(&d, &now));
		now.gate[0] = 0x80090300;
		KUNIT_EXPECT_TRUE(test, ultra_ane_can_drop(&d, &now));
		now.child[0] ^= BIT(8);
		KUNIT_EXPECT_FALSE(test, ultra_ane_can_drop(&d, &now));
		now.child[0] = 0x300;
		now.gate[1] &= ~BIT(30);
		KUNIT_EXPECT_FALSE(test, ultra_ane_can_drop(&d, &now));

		KUNIT_EXPECT_TRUE(test, ultra_domain_manual(0xf000300, false));
		KUNIT_EXPECT_TRUE(test, ultra_domain_manual(0xf0000ff, true));
		KUNIT_EXPECT_FALSE(test, ultra_domain_manual(0x100003ff, true));
		KUNIT_EXPECT_FALSE(test, ultra_domain_manual(PS_BUSY | 0x300, false));
		KUNIT_EXPECT_FALSE(test, ultra_domain_manual(PS_DEV_DISABLE | 0xff, true));
		KUNIT_EXPECT_FALSE(test, ultra_domain_manual(0x30f, false));
		KUNIT_EXPECT_TRUE(test, ultra_ane_children_idle(&d));
		d.child[1] = 0x3ff;
		KUNIT_EXPECT_FALSE(test, ultra_ane_children_idle(&d));
		d.child[1] = 0x300;
		d.gate[3] = U32_MAX;
		KUNIT_EXPECT_FALSE(test, ultra_ane_children_idle(&d));
		d.gate[3] = 0;
		KUNIT_EXPECT_FALSE(test, ultra_ane_children_idle(&d));
	}
	KUNIT_EXPECT_TRUE(test, ultra_remote_ok(0x1f0003ff, 0xf0000ff, 0x1000030f));
	KUNIT_EXPECT_TRUE(test, ultra_remote_ok(0x1f0003ff, 0xf0003ff, 0x1f0003ff));
	KUNIT_EXPECT_TRUE(test, ultra_remote_ok(0x1f0003ff, 0xf0003ff, 0xf0003ff));
	KUNIT_EXPECT_FALSE(test, ultra_remote_ok(0x1000030f, 0xf0000ff, 0x1000030f));
	KUNIT_EXPECT_FALSE(test, ultra_remote_ok(0x1f0003ff, 0x1f0000ff, 0x1000030f));
	KUNIT_EXPECT_FALSE(test, ultra_remote_ok(0x1f0003ff, 0xf0000ff, 0x10000b0f));
	KUNIT_EXPECT_FALSE(test, ultra_remote_ok(0x1f0003ff, 0xf0000ff, 0x1000034f));
	KUNIT_EXPECT_TRUE(test, ultra_fabric_request(0xf0000ff));
	KUNIT_EXPECT_TRUE(test, ultra_fabric_request(0xf0003ff));
	KUNIT_EXPECT_FALSE(test, ultra_fabric_request(0xf0003ff | PS_BUSY));
	KUNIT_EXPECT_FALSE(test, ultra_fabric_request(0xf0003ff | PS_DEV_DISABLE));
	p[0] = 0x2ff;
	KUNIT_EXPECT_TRUE(test, ultra_gp_power_ok(p, gates, false));
	p[0] |= PS_BUSY;
	KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, false));
	p[0] = 0xff;
	KUNIT_EXPECT_TRUE(test, ultra_gp_power_ok(p, gates, false));
	KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, true));
	p[4] = 0x300;
	KUNIT_EXPECT_TRUE(test, ultra_gp_power_ok(p, gates, true));
	KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, false));
	gates[2] = 0xc0070300;
	gates[0] = 0x80070300;
	p[12] = 0x1f0003ff;
	KUNIT_EXPECT_TRUE(test, ultra_gp_power_ok(p, gates, true));
	for (int i = 0; i < ARRAY_SIZE(p); i++) {
		p[i] ^= PS_BUSY;
		KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, true));
		p[i] ^= PS_BUSY | PS_AUTO_ENABLE;
		KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, true));
		p[i] ^= PS_AUTO_ENABLE;
	}
	p[4] = 0xf0003ff;
	KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, false));
	gates[2] = 0x80070300;
	KUNIT_EXPECT_TRUE(test, ultra_gp_power_ok(p, gates, false));
	gates[1] = U32_MAX;
	KUNIT_EXPECT_FALSE(test, ultra_gp_power_ok(p, gates, false));
}

static void apple_sleep_test_gp_retained(struct kunit *test)
{
	struct ultra_gp_readback start = {
		.gp = { .shared = { 0xfbc030dc, 0x10, 0x10 }, .common = 0x80300001,
			.park = 8, .aon = 0x80024, .select = 0xb44, .slice = 2 },
		.lane = { [0 ... 3] = 0x23000070 },
	};
	struct ultra_gp_readback now = start;

	KUNIT_EXPECT_FALSE(test, ultra_gp_retained(&start, &now));
	now.gp.shared[0] &= ~BIT(27);
	now.gp.shared[1] = BIT(5);
	now.gp.shared[2] = 0;
	now.gp.common &= ~(BIT(31) | BIT(0));
	now.gp.select |= BIT(5);
	now.gp.aon &= ~BIT(2);
	now.gp.park = 0xb;
	KUNIT_EXPECT_TRUE(test, ultra_gp_retained(&start, &now));
	now.gp.shared[0] |= BIT(26);
	now.lane[1] |= BIT(28);
	KUNIT_EXPECT_TRUE(test, ultra_gp_retained(&start, &now));
	now.lane[1] ^= BIT(29);
	KUNIT_EXPECT_FALSE(test, ultra_gp_retained(&start, &now));
	now = start;
	now.gp.shared[0] &= ~BIT(27);
	now.gp.shared[1] = BIT(5);
	now.gp.shared[2] = 1;
	KUNIT_EXPECT_TRUE(test, ultra_gp_retained(&start, &now));
	now.gp.shared[1] = 0;
	KUNIT_EXPECT_FALSE(test, ultra_gp_retained(&start, &now));
	now.gp.shared[1] = BIT(5);
	now.gp.slice = 0;
	KUNIT_EXPECT_FALSE(test, ultra_gp_retained(&start, &now));
}

static void apple_sleep_test_gp_reset_ready(struct kunit *test)
{
	struct ultra_gp_readback good = {
		.gp = { .shared = { 0xfbc030dc, 0x10, 0x10 }, .common = 0x80300001,
			.park = 8, .aon = 0x80024, .select = 0xb44 },
		.lane = { [0 ... 3] = 0x23000070 },
	};
	struct ultra_gp_readback bad;

	KUNIT_EXPECT_TRUE(test, ultra_gp_reset_ready(&good));
	for (int i = 0; i < ARRAY_SIZE(good.lane); i++) {
		bad = good;
		bad.lane[i] ^= BIT(28);
		KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	}
	for (int i = 0; i < ARRAY_SIZE(good.gp.shared); i++) {
		bad = good;
		bad.gp.shared[i] ^= BIT(0);
		KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	}
	bad = good;
	bad.gp.select = 0xb64;
	KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	bad = good;
	bad.rc3c = 1;
	KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	bad = good;
	bad.gp.common &= ~BIT(31);
	KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	bad = good;
	bad.gp.park = 4;
	KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
	bad = good;
	bad.gp.aon &= ~BIT(2);
	KUNIT_EXPECT_FALSE(test, ultra_gp_reset_ready(&bad));
}

static void apple_sleep_test_gp_match(struct kunit *test)
{
	struct ultra_gp_readback a = { .gp = { .shared = { 0, 0, 0x10 }, .park = 8 } };
	struct ultra_gp_readback b = a;

	KUNIT_EXPECT_TRUE(test, ultra_gp_match(&a, &b));
	b.gp.park = 4;
	KUNIT_EXPECT_FALSE(test, ultra_gp_match(&a, &b));
	b.gp.shared[2] = 0x11;
	KUNIT_EXPECT_TRUE(test, ultra_gp_match(&a, &b));
	for (int i = 0; i < ARRAY_SIZE(b.lane); i++) {
		b.lane[i] ^= BIT(28);
		KUNIT_EXPECT_FALSE(test, ultra_gp_match(&a, &b));
		b.lane[i] ^= BIT(28);
	}
	b.rc3c = 1;
	KUNIT_EXPECT_FALSE(test, ultra_gp_match(&a, &b));
}

static void apple_sleep_test_gp_pair(struct kunit *test)
{
	struct ultra_gp_state g = { .shared = { 0, 0, 0x10 }, .park = 8 };

	KUNIT_EXPECT_TRUE(test, ultra_gp_idle_pair(&g));
	g.park = 4;
	KUNIT_EXPECT_FALSE(test, ultra_gp_idle_pair(&g));
	g.shared[2] = 0x11;
	KUNIT_EXPECT_TRUE(test, ultra_gp_idle_pair(&g));
	g.park = 8;
	KUNIT_EXPECT_FALSE(test, ultra_gp_idle_pair(&g));
	g.shared[2] = 0;
	KUNIT_EXPECT_FALSE(test, ultra_gp_idle_pair(&g));
	g.shared[2] = 0x10;
	g.park = 0xb;
	KUNIT_EXPECT_FALSE(test, ultra_gp_idle_pair(&g));
}

static void apple_sleep_test_gp_power(struct kunit *test)
{
	u32 v[] = { 0xff, 0x2ff, 0xf0002ff, 0x2ff, 0xf0003ff };

	KUNIT_EXPECT_TRUE(test, ultra_gp_live(v));
	for (int i = 0; i < ARRAY_SIZE(v); i++) {
		u32 saved = v[i];

		v[i] = saved | PS_BUSY;
		KUNIT_EXPECT_FALSE(test, ultra_gp_live(v));
		v[i] = saved & ~PS_ACTUAL;
		KUNIT_EXPECT_FALSE(test, ultra_gp_live(v));
		v[i] = U32_MAX;
		KUNIT_EXPECT_FALSE(test, ultra_gp_live(v));
		v[i] = saved;
	}
}

static void apple_sleep_test_ultra_audit(struct kunit *test)
{
	struct ultra_snapshot snap = {};
	unsigned int i, j;

	KUNIT_ASSERT_EQ(test, ARRAY_SIZE(ultra_words), 22U);
	KUNIT_EXPECT_EQ(test, ultra_open(&snap), GENMASK(21, 0));
	for (i = 0; i < ARRAY_SIZE(ultra_words); i++) {
		KUNIT_EXPECT_LT(test, ultra_words[i].page, ULTRA_PAGES);
		KUNIT_EXPECT_LT(test, ultra_words[i].gate, 0x4000);
		KUNIT_EXPECT_EQ(test, ultra_words[i].gate & 3, 0);
		for (j = 0; j < i; j++)
			if (ultra_words[i].page == ultra_words[j].page)
				KUNIT_EXPECT_NE(test, ultra_words[i].gate, ultra_words[j].gate);
		snap.gates[i] = BIT(30);
		snap.valid |= BIT(i);
	}
	KUNIT_EXPECT_EQ(test, ultra_open(&snap), 0U);
	snap.gates[14] = ~BIT(30) & U32_MAX;
	snap.valid &= ~BIT(21);
	KUNIT_EXPECT_EQ(test, ultra_open(&snap), BIT(14) | BIT(21));
}

static void apple_sleep_test_ultra_plan(struct kunit *test)
{
	struct ultra_plan plan;
	unsigned int mask = 0, i;

	plan = ultra_cluster_plan();
	KUNIT_ASSERT_EQ(test, plan.count, 5U);
	mask = 0;
	for (i = 0; i < plan.count; i++)
		mask |= BIT(plan.order[i]);
	KUNIT_EXPECT_EQ(test, mask, GENMASK(5, 1));
	for (i = 0; i < plan.count; i++)
		KUNIT_EXPECT_EQ(test, ultra_wake_id(&plan, 5, i), plan.order[4 - i]);
	plan.confirmed = mask;
	for (i = 0; i < plan.count; i++) {
		unsigned int id = ultra_wake_id(&plan, 5, i);

		KUNIT_EXPECT_EQ(test, id / 3, i < 2 ? 0U : 1U);
		KUNIT_EXPECT_EQ(test, id % 3, (i + 1) % 3);
	}
	KUNIT_EXPECT_EQ(test, ultra_wake_id(&plan, 2, 0), plan.order[1]);
}

struct ultra_test_recover_ctx {
	int raise_err[6];
	int restart_err[6];
	unsigned long raised_mask;
	unsigned long restarted_mask;
	u64 deep_val;
	u32 mcps_val;
};

static int ultra_test_raise(struct ultra_cluster *cl, void *arg)
{
	struct ultra_test_recover_ctx *ctx = arg;

	ctx->raised_mask |= BIT(cl->id);
	return ctx->raise_err[cl->id];
}

static int ultra_test_restart(struct ultra_cluster *cl, void *arg)
{
	struct ultra_test_recover_ctx *ctx = arg;

	ctx->restarted_mask |= BIT(cl->id);
	if (ctx->restart_err[cl->id])
		return ctx->restart_err[cl->id];
	cl->retained = cpumask_weight(&cl->targets);
	cl->reset = 0;
	return 0;
}

static u64 ultra_test_read_deep(void *arg)
{
	struct ultra_test_recover_ctx *ctx = arg;

	return ctx->deep_val;
}

static u32 ultra_test_read_mcps(void *arg)
{
	struct ultra_test_recover_ctx *ctx = arg;

	return ctx->mcps_val;
}

static const struct ultra_recover_ops ultra_test_recover_ops = {
	.raise = ultra_test_raise,
	.restart = ultra_test_restart,
	.read_deep = ultra_test_read_deep,
	.read_mcps = ultra_test_read_mcps,
};

static void ultra_test_init_clusters(struct ultra_cluster *clusters)
{
	unsigned int i;

	memset(clusters, 0, sizeof(*clusters) * 6);
	for (i = 0; i < 6; i++) {
		clusters[i].id = i;
		clusters[i].failed = true;
	}
}

static void apple_sleep_test_ultra_recover(struct kunit *test)
{
	struct ultra_cluster *clusters;
	struct ultra_test_recover_ctx ctx;
	struct ultra_plan plan;
	int ret;

	clusters = kunit_kcalloc(test, 6, sizeof(*clusters), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, clusters);

	/*
	 * Stop timeout on 3rd cluster (order={4,5,3,1,2}): all 3 raised
	 * clusters are restarted, earlier clusters clear failed, failing
	 * cluster keeps failed, and -ETIMEDOUT is preserved.
	 */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	ret = ultra_recover_plan_with(&plan, clusters, 3, -ETIMEDOUT, 0,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx.raised_mask, BIT(4) | BIT(5) | BIT(3));
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, BIT(4) | BIT(5) | BIT(3));
	KUNIT_EXPECT_FALSE(test, clusters[4].failed);
	KUNIT_EXPECT_FALSE(test, clusters[5].failed);
	KUNIT_EXPECT_TRUE(test, clusters[3].failed);

	/*
	 * Raise failure on cluster 4 must NOT kick unpowered cluster 4,
	 * must still restart siblings and clusters 1, 2, 3, 5, and preserve
	 * -ETIMEDOUT.
	 */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.raise_err[4] = -ETIMEDOUT;
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	plan.confirmed = GENMASK(5, 1);
	plan.siblings = true;
	cpumask_set_cpu(0, &clusters[0].targets);
	ret = ultra_recover_plan_with(&plan, clusters, 5, 0, 0,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx.raised_mask, GENMASK(5, 1));
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(5));
	KUNIT_EXPECT_FALSE(test, plan.siblings);
	KUNIT_EXPECT_TRUE(test, clusters[4].failed);
	KUNIT_EXPECT_FALSE(test, clusters[1].failed);
	KUNIT_EXPECT_FALSE(test, clusters[2].failed);
	KUNIT_EXPECT_FALSE(test, clusters[3].failed);
	KUNIT_EXPECT_FALSE(test, clusters[5].failed);

	/*
	 * A restart failure on cluster 3 must NOT abort restarting remaining
	 * healthy clusters (5 and 4), and must preserve the first error (-EIO)
	 * over a later error (-ENXIO).
	 */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.restart_err[3] = -EIO;
	ctx.restart_err[5] = -ENXIO;
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	ret = ultra_recover_plan_with(&plan, clusters, 5, 0, 0,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, GENMASK(5, 1));
	KUNIT_EXPECT_FALSE(test, clusters[2].failed);
	KUNIT_EXPECT_FALSE(test, clusters[1].failed);
	KUNIT_EXPECT_TRUE(test, clusters[3].failed);
	KUNIT_EXPECT_TRUE(test, clusters[5].failed);
	KUNIT_EXPECT_FALSE(test, clusters[4].failed);

	/*
	 * Soft -EBUSY refusal upgraded by hard recovery error (-ETIMEDOUT),
	 * while skipping restart on the cluster that failed raise.
	 */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.raise_err[5] = -ETIMEDOUT;
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	ret = ultra_recover_plan_with(&plan, clusters, 3, -EBUSY, 0,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, BIT(4) | BIT(3));
	KUNIT_EXPECT_TRUE(test, clusters[5].failed);
	KUNIT_EXPECT_FALSE(test, clusters[4].failed);
	KUNIT_EXPECT_FALSE(test, clusters[3].failed);

	/* Clean -EBUSY unwind preserves -EBUSY and clears failed flags. */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	ret = ultra_recover_plan_with(&plan, clusters, 2, -EBUSY, 0,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, BIT(4) | BIT(5));
	KUNIT_EXPECT_FALSE(test, clusters[4].failed);
	KUNIT_EXPECT_FALSE(test, clusters[5].failed);

	/* Boot siblings partial timeout keeps failed=true and preserves -ETIMEDOUT. */
	ultra_test_init_clusters(clusters);
	memset(&ctx, 0, sizeof(ctx));
	ctx.mcps_val = BIT(3);
	plan = ultra_cluster_plan();
	plan.siblings = true;
	cpumask_set_cpu(0, &clusters[0].targets);
	ret = ultra_recover_plan_with(&plan, clusters, 5, 0, -ETIMEDOUT,
				      &ultra_test_recover_ops, &ctx);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, clusters[0].failed);
	KUNIT_EXPECT_FALSE(test, plan.siblings);
	KUNIT_EXPECT_EQ(test, ctx.restarted_mask, BIT(0) | GENMASK(5, 1));

	if (nr_cpu_ids >= 6) {
		unsigned int cpu;

		/* Full 5-sibling clean -EBUSY unwind clears boot cluster failed. */
		ultra_test_init_clusters(clusters);
		memset(&ctx, 0, sizeof(ctx));
		ctx.mcps_val = BIT(3);
		plan = ultra_cluster_plan();
		plan.siblings = true;
		for (cpu = 1; cpu < 6; cpu++)
			cpumask_set_cpu(cpu, &clusters[0].targets);
		ret = ultra_recover_plan_with(&plan, clusters, 5, 0, -EBUSY,
					      &ultra_test_recover_ops, &ctx);
		KUNIT_EXPECT_EQ(test, ret, -EBUSY);
		KUNIT_EXPECT_FALSE(test, clusters[0].failed);
		KUNIT_EXPECT_FALSE(test, plan.siblings);
	}
}

static void apple_sleep_test_ultra_sequence(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, ultra_down_pair(0, 0, 0x1a));
	KUNIT_EXPECT_TRUE(test, ultra_down_pair(1, 0x20, 0x1a));
	KUNIT_EXPECT_TRUE(test, ultra_down_pair(2, 0, 0x1c01a));
	KUNIT_EXPECT_FALSE(test, ultra_down_pair(1, 0x10, 0x1a));
	KUNIT_EXPECT_FALSE(test, ultra_down_pair(1, 0xf, 0x1a));
	KUNIT_EXPECT_FALSE(test, ultra_down_pair(1, 0, 0x1c01a));
	KUNIT_EXPECT_FALSE(test, ultra_down_pair(2, 0, 0x1a));
	KUNIT_EXPECT_FALSE(test, ultra_down_pair(3, 0, 0x1a));
	KUNIT_EXPECT_TRUE(test, ultra_request_on(0xf));
	KUNIT_EXPECT_TRUE(test, ultra_request_on(0x2f));
	KUNIT_EXPECT_FALSE(test, ultra_request_on(0x20));
	KUNIT_EXPECT_FALSE(test, ultra_request_on(0x1f));
	KUNIT_EXPECT_FALSE(test, ultra_request_on(0x3f));
	KUNIT_EXPECT_FALSE(test, ultra_request_on(0x4f));
	KUNIT_EXPECT_TRUE(test, ultra_seq_done(0x104, 0x100));
	KUNIT_EXPECT_TRUE(test, ultra_seq_done(0x140, 0x100));
	KUNIT_EXPECT_FALSE(test, ultra_seq_done(0x40, 0x100));
	KUNIT_EXPECT_FALSE(test, ultra_seq_done(0x105, 0x100));
	KUNIT_EXPECT_FALSE(test, ultra_seq_done(0x11b, 0x100));
	KUNIT_EXPECT_TRUE(test, ultra_seq_done(0x5a, 0x1a));
	KUNIT_EXPECT_TRUE(test, ultra_seq_done(0x1c01a, 0x1c01a));
	KUNIT_EXPECT_FALSE(test, ultra_seq_done(0x1a, 0x1c01a));
	KUNIT_EXPECT_FALSE(test, ultra_seq_done(0x1c01a, 0x1a));
}

static void apple_sleep_test_ultra_votes(struct kunit *test)
{
	u32 aon[2][4] = {};
	struct ultra_ext_vote v;
	unsigned int i;

	for (i = 0; i < 8; i++) {
		KUNIT_ASSERT_EQ(test, ultra_vote_for(i, &v), 0);
		KUNIT_EXPECT_EQ(test, v.die, i / 4);
		KUNIT_EXPECT_EQ(test, v.boost, BIT(2 + 2 * (i % 4)));
		KUNIT_EXPECT_EQ(test, v.bwr, BIT(i + 3 + i / 4));
	}
	KUNIT_EXPECT_EQ(test, ultra_vote_for(8, &v), -EINVAL);

	for (i = 0; i < 4; i++) {
		aon[0][i] = 0x2f0;
		KUNIT_EXPECT_EQ(test, ultra_cio_vote(aon), 0x300U);
		aon[1][i] = 0x2ff;
		KUNIT_EXPECT_EQ(test, ultra_cio_vote(aon), 0x302U);
		aon[0][i] = 0xf;
		KUNIT_EXPECT_EQ(test, ultra_cio_vote(aon), 0x303U);
		aon[1][i] = 0;
		KUNIT_EXPECT_EQ(test, ultra_cio_vote(aon), 0x301U);
		aon[0][i] = 0;
	}
}


static void apple_sleep_test_ultra_spmi(struct kunit *test)
{
	unsigned int i;

	KUNIT_ASSERT_EQ(test, ARRAY_SIZE(ultra_spmi_base), 13U);
	for (i = 0; i < 5; i++) {
		u64 base = 0x28a014000ULL + i * 0x40000;

		KUNIT_EXPECT_TRUE(test, ultra_spmi_matches(i, base, 0x4000));
		KUNIT_EXPECT_FALSE(test, ultra_spmi_matches(i + 8, base, 0x4000));
		KUNIT_EXPECT_TRUE(test, ultra_spmi_matches(i + 8, base + BIT_ULL(38), 0x4000));
	}
	KUNIT_EXPECT_TRUE(test, ultra_spmi_matches(5, 0x28a188000, 0x4000));
	KUNIT_EXPECT_FALSE(test, ultra_spmi_matches(6, 0x28a1a8000, 0x4000));
	KUNIT_EXPECT_TRUE(test, ultra_spmi_matches(6, 0x28a1c8000, 0x4000));
	KUNIT_EXPECT_TRUE(test, ultra_spmi_matches(7, 0x290914000, 0x4000));
	KUNIT_EXPECT_FALSE(test, ultra_spmi_matches(0, 0x28a014000, 0x2000));
	KUNIT_EXPECT_FALSE(test, ultra_spmi_matches(13, 0, 0x4000));
}


static void apple_sleep_test_ultra_group(struct kunit *test)
{
	unsigned int idx;

	for (idx = 0; idx < 8; idx++) {
		unsigned int bank = idx < 4 ? 0xf : 0xf0;

		KUNIT_EXPECT_TRUE(test, ultra_last_engine(bank ^ BIT(idx), idx));
		KUNIT_EXPECT_FALSE(test, ultra_last_engine(bank, idx));
		KUNIT_EXPECT_FALSE(test, ultra_last_engine(bank ^ 0xff, idx));
		KUNIT_EXPECT_FALSE(test, ultra_last_engine(bank ^ BIT(idx) ^ BIT(idx ^ 1), idx));
	}
	KUNIT_EXPECT_FALSE(test, ultra_last_engine(0xff, 8));
	KUNIT_EXPECT_TRUE(test, ultra_disp_stopped(0, 0x1c00a));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0x10, 0x1c00a));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0, 0x101));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0, 0x1c01a));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0, 0x100));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0x10, 0x1a));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0xf, 0x1a));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0, 0));
	KUNIT_EXPECT_FALSE(test, ultra_disp_stopped(0, U32_MAX));
}

static int ultra_test_fail_off(void __iomem *word, u32 mask, u32 want)
{
	return want ? 0 : -ETIMEDOUT;
}

static int ultra_test_fail_settle(void __iomem *word, u32 mask, u32 want)
{
	return -ETIMEDOUT;
}

static void apple_sleep_test_ultra_ans_deadline(struct kunit *test)
{
	const u32 sec = WDT_TICKS_PER_S, limit = 45 * sec, bite = 60 * sec;

	/* A valid restart can span the old 10 s cutoff. */
	KUNIT_EXPECT_TRUE(test, ultra_ans_restart_ready(3, 13 * sec, 5, limit, bite, limit));
	KUNIT_EXPECT_TRUE(test, ultra_ans_restart_ready(3, limit - 1, 5, limit, bite, limit));
	KUNIT_EXPECT_FALSE(test, ultra_ans_restart_ready(3, limit, 5, limit, bite, limit));
	KUNIT_EXPECT_FALSE(test, ultra_ans_restart_ready(2, sec, 5, limit, bite, limit));
	KUNIT_EXPECT_FALSE(test, ultra_ans_restart_ready(3, sec, 0, limit, bite, limit));
	KUNIT_EXPECT_FALSE(test, ultra_ans_restart_ready(3, sec, 5, 10 * sec, bite, limit));
	KUNIT_EXPECT_FALSE(test, ultra_ans_restart_ready(3, sec, 5, limit, 0, limit));
}

static void apple_sleep_test_ultra_display_rollback(struct kunit *test)
{
	struct ultra_sleep *u = kunit_kzalloc(test, sizeof(*u), GFP_KERNEL);
	void __iomem *pmc, *ps;

	KUNIT_ASSERT_NOT_NULL(test, u);
	u->s = kunit_kzalloc(test, sizeof(*u->s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, u->s);
	u->s->dev = kunit_device_register(test, "ultra-display-rollback");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, u->s->dev);
	u->s->soc = &t6050_ultra_sleep_soc;
	pmc = (void __iomem __force *)kunit_kzalloc(test, T6050_DISP_PMC_SIZE, GFP_KERNEL);
	ps = (void __iomem __force *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pmc);
	KUNIT_ASSERT_NOT_NULL(test, ps);
	u->pmc[0] = pmc;
	u->cluster[0] = u->display[0] = ps;
	writel(0xf, ps + 16);
	writel(0xff, ps + SLEEP_REGION_OFFSET(u->s->soc->ps.disp[1][2]));
	writel(BIT(2), pmc + T6050_DISP_PMC_BOOST);
	writel(BIT(3), pmc + T6050_DISP_PMC_BWR);
	writel(8, pmc + T6050_DISP_PMC_REQ);
	writel(0xf, pmc + T6050_DISP_PMC_ACK);
	kunit_activate_static_stub(test, t6050_disp_ps_settle, ultra_test_fail_off);
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 0, false), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, u->single_down, 0U);
	KUNIT_EXPECT_EQ(test, readl(pmc + T6050_DISP_PMC_BOOST), BIT(2));
	KUNIT_EXPECT_EQ(test, readl(pmc + T6050_DISP_PMC_BWR), BIT(3));
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 0, true), 0);
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 0, true), -ENODEV);

	/* A failed rollback must still allow an explicit repair on this
	 * engine and keep grouped power changes fenced until then.
	 */
	kunit_activate_static_stub(test, t6050_disp_ps_settle, ultra_test_fail_settle);
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 0, false), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, u->single_down, BIT(0));
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 1, true), -ENODEV);
	kunit_activate_static_stub(test, t6050_disp_ps_settle, ultra_test_fail_off);
	KUNIT_EXPECT_EQ(test, ultra_single_display_power(u, 0, true), 0);
	KUNIT_EXPECT_EQ(test, u->single_down, 0U);
}

static void apple_sleep_test_t6050_external_banks(struct kunit *test)
{
	const struct apple_sleep_soc *max = &t6050_j716c_sleep_soc;
	const struct apple_sleep_soc *ultra = &t6050_ultra_sleep_soc;
	static const u8 stop[] = { 0, 1, 2, 4, 3 };
	struct apple_sleep_soc *plan;
	unsigned int i, j;

	KUNIT_ASSERT_EQ(test, ultra->ndisp, 8U);
	KUNIT_EXPECT_TRUE(test, sleep_v27_order_valid(max));
	KUNIT_EXPECT_MEMEQ(test, max->display_order, stop, sizeof(stop));
	KUNIT_EXPECT_FALSE(test, sleep_v27_order_valid(ultra));
	KUNIT_EXPECT_FALSE(test, t6050_display_word_ready(t6050_display_slot(max, 0),
							 0x1404024f));
	for (i = 0; i < 8; i++) {
		unsigned int slot = 1 + i % 4;
		u32 bank = i < 4 ? T6050_PS0 : T6050_PS0_DIE1;

		KUNIT_ASSERT_EQ(test, t6050_display_slot(ultra, i), slot);
		KUNIT_EXPECT_TRUE(test, t6050_display_word_ready(slot, 0x1404024f));
		KUNIT_EXPECT_EQ(test, t6050_disp_nchildren[slot], 7);
		for (j = 0; j < 3; j++) {
			u32 word = ultra->ps.disp[i][j];

			KUNIT_EXPECT_EQ(test, SLEEP_REGION(word), bank);
			KUNIT_EXPECT_EQ(test, SLEEP_REGION_OFFSET(word),
					SLEEP_REGION_OFFSET(max->ps.disp[slot][j]));
		}
		for (j = 0; j < 7; j++) {
			u32 word = t6050_display_child(ultra, i, j);
			u32 ref = t6050_no_ps[t6050_disp_children[slot][j]].word;

			KUNIT_EXPECT_EQ(test, SLEEP_REGION(word), bank);
			KUNIT_EXPECT_EQ(test, SLEEP_REGION_OFFSET(word), SLEEP_REGION_OFFSET(ref));
		}
	}
	/* Synthetic permutations only. The real profile has no qualified stop order. */
	plan = kunit_kzalloc(test, sizeof(*plan), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, plan);
	*plan = *ultra;
	for (i = 0; i < 8; i++)
		plan->display_order[i] = 7 - i;
	KUNIT_EXPECT_TRUE(test, sleep_v27_order_valid(plan));
	plan->display_order[7] = 4;
	KUNIT_EXPECT_FALSE(test, sleep_v27_order_valid(plan));
	plan->display_order[7] = 8;
	KUNIT_EXPECT_FALSE(test, sleep_v27_order_valid(plan));
}

static void apple_sleep_test_t6050_ultra_topology(struct kunit *test)
{
	/* First CPU of each cluster in t6050-ultra.dtsi, in DT order. */
	static const u64 first[] = { 0x40000, 0x40100, 0x10200, 0x41000, 0x41100, 0x11200 };
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	unsigned int i, core;
	u32 used[2] = {}, bank[2][5] = {};

	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = &t6050_ultra_sleep_soc;
	s->fewer_cpus = true;
	KUNIT_EXPECT_FALSE(test, ultra_full_inventory(s));
	s->fewer_cpus = false;
	KUNIT_EXPECT_TRUE(test, ultra_full_inventory(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_profile_validate(s->soc), -EOPNOTSUPP);
	s->cpu_start = (void __iomem *)bank[0];
	s->cpu_start_die1 = (void __iomem *)bank[1];

	for (i = 0; i < ARRAY_SIZE(first); i++) {
		for (core = 0; core < 6; core++) {
			u32 want[2][5] = {};
			u64 id = first[i] + core;

			KUNIT_ASSERT_EQ(test, sleep_cpu_claim(s, id, used), 0);
			KUNIT_EXPECT_EQ(test, sleep_cpu_die(s, id), i / 3);
			KUNIT_EXPECT_EQ(test, sleep_cpu_cluster(s, id), i % 3);
			KUNIT_ASSERT_LT(test, t6050_cluster_id(s, id),
					ARRAY_SIZE(s->region->cpus_down));
			KUNIT_EXPECT_EQ(test, t6050_cluster_id(s, id), i);
			KUNIT_EXPECT_EQ(test, sleep_cpu_start_bit(s, id), BIT(6 * (i % 3) + core));
			memset(bank, 0, sizeof(bank));
			sleep_cpu_stop_request(s, id);
			want[i / 3][0] = BIT(6 * (i % 3) + core);
			KUNIT_EXPECT_MEMEQ(test, bank, want, sizeof(bank));
			sleep_cpu_start_request(s, id);
			want[i / 3][1] = want[i / 3][0];
			want[i / 3][2 + i % 3] = BIT(core);
			KUNIT_EXPECT_MEMEQ(test, bank, want, sizeof(bank));
			KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, id, used), -EEXIST);
		}
		KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, first[i] + 6, used), -EINVAL);
		KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, first[i] ^ BIT(16), used), -EINVAL);
	}
	KUNIT_EXPECT_EQ(test, used[0], GENMASK(17, 0));
	KUNIT_EXPECT_EQ(test, used[1], GENMASK(17, 0));
	KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, 0x42000, used), -EINVAL);
	KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, 0x41300, used), -EINVAL);
	KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, BIT_ULL(32) | 0x41000, used), -EINVAL);

	s->soc = &t6050_j716c_sleep_soc;
	KUNIT_EXPECT_EQ(test, sleep_cpu_claim(s, 0x41000, used), -EINVAL);
}

/*
 * t6031-base.dtsi lists four E cores followed by two sets of six P cores.
 * Both P clusters use Aff2 = 1. Their CPU-start bits must remain distinct.
 */
static void apple_sleep_test_t6031_topology(struct kunit *test)
{
	static const struct {
		u64 first;
		unsigned int count;
	} clusters[] = {
		{ 0x00000, 4 },
		{ 0x10100, 6 },
		{ 0x10200, 6 },
	};
	const struct apple_sleep_soc *soc = &t6031_sleep_soc;
	struct apple_sleep *s;
	unsigned int c, core, next = 0;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = soc;
	KUNIT_ASSERT_NOT_NULL(test, soc->cpu_valid);
	KUNIT_ASSERT_NOT_NULL(test, soc->cpu_start_first_bit);
	KUNIT_ASSERT_EQ(test, soc->cpu_clusters, ARRAY_SIZE(clusters));
	for (c = 0; c < ARRAY_SIZE(clusters); c++) {
		u64 first = clusters[c].first;

		KUNIT_ASSERT_EQ(test, soc->cpu_start_first_bit[c], next);
		KUNIT_EXPECT_LE(test, clusters[c].count, soc->cpu_cores_per_cluster);
		for (core = 0; core < clusters[c].count; core++) {
			u64 mpidr = first + core;

			KUNIT_EXPECT_TRUE(test, soc->cpu_valid(mpidr));
			KUNIT_ASSERT_EQ(test, sleep_cpu_cluster(s, mpidr), c);
			KUNIT_EXPECT_EQ(test, sleep_cpu_start_bit(s, mpidr), BIT(next));
			next++;
		}
		KUNIT_EXPECT_FALSE(test, soc->cpu_valid(first + core));
		/* An E core cannot use the P affinity, or vice versa. */
		KUNIT_EXPECT_FALSE(test, soc->cpu_valid(first ^ BIT_ULL(16)));
	}
	KUNIT_EXPECT_FALSE(test, soc->cpu_valid(0x10300));
	KUNIT_EXPECT_FALSE(test, soc->cpu_valid(BIT_ULL(32) | 0x10200));
}

/*
 * T8152 has 12 cores across two hardware complexes (EACC 0..5, PACC0 6..11)
 * whose P (Aff2=1) and M (Aff2=4) cores share Aff1=1 and Aff0=0..5.
 */
static void apple_sleep_test_t8152_topology(struct kunit *test)
{
	static const u64 mpidrs[] = {
		0x00000, 0x00001, 0x00002, 0x00003, 0x00004, 0x00005,
		0x10100, 0x10101, 0x40102, 0x40103, 0x40104, 0x40105,
	};
	struct apple_sleep s = { .soc = &t8152_sleep_soc };
	u32 seen = 0;

	for (unsigned int i = 0; i < ARRAY_SIZE(mpidrs); i++) {
		unsigned int cluster = sleep_cpu_cluster(&s, mpidrs[i]);
		unsigned int core = sleep_cpu_core(mpidrs[i]);
		u32 bit = sleep_cpu_start_bit(&s, mpidrs[i]);

		KUNIT_EXPECT_EQ(test, cluster, i < 6 ? 0U : 1U);
		KUNIT_EXPECT_EQ(test, core, i % 6);
		KUNIT_EXPECT_EQ(test, bit, BIT(i));
		KUNIT_EXPECT_EQ(test, seen & bit, 0U);
		seen |= bit;
	}
	KUNIT_EXPECT_EQ(test, seen, (u32)GENMASK(11, 0));
}

struct apple_sleep_test_t8152_pcie_saved {
	u8 stopped;
	bool left_stopped;
};

static void apple_sleep_test_t8152_pcie_restore(void *data)
{
	struct apple_sleep_test_t8152_pcie_saved *saved = data;

	t8152_apcie_stopped = saved->stopped;
	WRITE_ONCE(t8152_apcie_left_stopped, saved->left_stopped);
}

/*
 * T8152's shared PCIe block at a wake, with plain memory for its windows. Nothing is written
 * while the PHY's power gate still reads closed. A PHY that does not go into reset gets no
 * table, and the note of what the commit did stays as it was.
 */
static void apple_sleep_test_t8152_pcie_start(struct kunit *test)
{
	const size_t phy_size = T8152_PHY_RESET_STAT + sizeof(u32);
	struct apple_sleep_test_t8152_pcie_saved *saved;
	struct apple_tunable *table;
	struct apple_sleep *s;
	u32 *aus5, *phy, *rc;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	table = kunit_kzalloc(test, struct_size(table, values, 1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);
	aus5 = kunit_kzalloc(test, T8152_AUS5_AON_PHY + sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, aus5);
	phy = kunit_kzalloc(test, phy_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, phy);
	rc = kunit_kzalloc(test, T8152_RC_TIMEBASE_STAT + sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rc);

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->stopped = t8152_apcie_stopped;
	saved->left_stopped = READ_ONCE(t8152_apcie_left_stopped);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_t8152_pcie_restore,
							saved), 0);

	table->sz = 1;
	table->values[0].value = 1;
	s->apcie_cio3pll = (__force void __iomem *)aus5;
	s->apcie_phy = (__force void __iomem *)phy;
	s->apcie_rc = (__force void __iomem *)rc;
	s->apcie_phy_tunable = table;
	t8152_apcie_stopped = T8152_APCIE_STOP_RAN;

	/* The block kept its power */
	aus5[T8152_AUS5_AON_PG / sizeof(u32)] = T8152_AUS5_AON_PG_CLOSED;
	KUNIT_EXPECT_EQ(test, t8152_apcie_start(s), -ESHUTDOWN);
	KUNIT_EXPECT_TRUE(test, apple_sleep_pcie_left_stopped());
	KUNIT_EXPECT_EQ(test, aus5[T8152_AUS5_AON_PHY / sizeof(u32)], 0U);
	KUNIT_EXPECT_NULL(test, memchr_inv(phy, 0, phy_size));

	/* It lost it, and the PHY, which the commit had left running, is stuck */
	aus5[T8152_AUS5_AON_PG / sizeof(u32)] = 0;
	phy[T8152_PHY_RESET_STAT / sizeof(u32)] = T8152_PHY_RESET_STAT_RELEASED;
	KUNIT_EXPECT_EQ(test, t8152_apcie_start(s), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, apple_sleep_pcie_left_stopped());
	KUNIT_EXPECT_EQ(test, phy[0], 0U);
	KUNIT_EXPECT_EQ(test, t8152_apcie_stopped, (u8)T8152_APCIE_STOP_RAN);
}

/* A small ADT, written node by node: each node's properties, then its children. */
struct apple_sleep_test_adt {
	u8 buf[1024];
	size_t len;
};

static void apple_sleep_test_adt_node(struct apple_sleep_test_adt *a, u32 nprops, u32 nchildren)
{
	put_unaligned_le32(nprops, a->buf + a->len);
	put_unaligned_le32(nchildren, a->buf + a->len + 4);
	a->len += APPLE_ADT_HEADER_SIZE;
}

static void apple_sleep_test_adt_prop(struct apple_sleep_test_adt *a, const char *name,
				      const void *val, u32 len)
{
	strscpy((char *)a->buf + a->len, name, APPLE_ADT_PROP_NAME_SIZE);
	put_unaligned_le32(len, a->buf + a->len + APPLE_ADT_PROP_NAME_SIZE);
	a->len += APPLE_ADT_PROP_HDR_SIZE;
	memcpy(a->buf + a->len, val, len);
	a->len += ALIGN(len, APPLE_ADT_ALIGN);
}

static void apple_sleep_test_adt_u32(struct apple_sleep_test_adt *a, const char *name, u32 v)
{
	__le32 le = cpu_to_le32(v);

	apple_sleep_test_adt_prop(a, name, &le, sizeof(le));
}

static void apple_sleep_test_adt_name(struct apple_sleep_test_adt *a, const char *name)
{
	apple_sleep_test_adt_prop(a, "name", name, strlen(name) + 1);
}

/*
 * J773g's layout: /arm-io maps 0 to 0x200000000, and pmgr reg[0] and reg[1] are "ps" and
 * "ps-aon". A sibling with a child of its own comes first, and pmgr's name is the second.
 */
static void apple_sleep_test_adt_build(struct apple_sleep_test_adt *a, const __le32 *ps_regs,
				       u32 ps_len)
{
	static const __le64 ranges[] = {
		cpu_to_le64(0x0), cpu_to_le64(0x200000000), cpu_to_le64(0x3a0000000),
	};
	static const __le64 reg[] = {
		cpu_to_le64(0x180700000), cpu_to_le64(0xcc000),
		cpu_to_le64(0x188280000), cpu_to_le64(0x80000),
	};

	a->len = 0;
	apple_sleep_test_adt_node(a, 3, 2);
	apple_sleep_test_adt_name(a, "device-tree");
	apple_sleep_test_adt_u32(a, "#address-cells", 2);
	apple_sleep_test_adt_u32(a, "#size-cells", 2);
	apple_sleep_test_adt_node(a, 1, 1);
	apple_sleep_test_adt_name(a, "cpus");
	apple_sleep_test_adt_node(a, 2, 0);
	apple_sleep_test_adt_name(a, "pmgr");
	apple_sleep_test_adt_prop(a, "ps-regs", ps_regs, ps_len);
	apple_sleep_test_adt_node(a, 4, 2);
	apple_sleep_test_adt_name(a, "arm-io");
	apple_sleep_test_adt_u32(a, "#address-cells", 2);
	apple_sleep_test_adt_u32(a, "#size-cells", 2);
	apple_sleep_test_adt_prop(a, "ranges", ranges, sizeof(ranges));
	apple_sleep_test_adt_node(a, 1, 0);
	apple_sleep_test_adt_name(a, "pmgr-child");
	apple_sleep_test_adt_node(a, 4, 0);
	apple_sleep_test_adt_prop(a, "compatible", "pmgr1,t8132", sizeof("pmgr1,t8132"));
	apple_sleep_test_adt_name(a, "pmgr");
	apple_sleep_test_adt_prop(a, "reg", reg, sizeof(reg));
	apple_sleep_test_adt_prop(a, "ps-regs", ps_regs, ps_len);
}

/* Every marked word, as an offset into the "ps" or "ps-aon" mapping that holds it */
static void apple_sleep_test_adt_ps(struct kunit *test)
{
	static const __le32 ps_regs[] = {
		/* reg 0 at 0x0: bits 0, 2, 31; at 0x10000: bit 0 */
		cpu_to_le32(0), cpu_to_le32(0x0), cpu_to_le32(0x80000005),
		cpu_to_le32(0), cpu_to_le32(0x10000), cpu_to_le32(0x1),
		/* reg 1 at 0x58: bits 0, 1; at 0x4000 the ADT leaves to firmware */
		cpu_to_le32(1), cpu_to_le32(0x58), cpu_to_le32(0x3),
		cpu_to_le32(1), cpu_to_le32(0x4000), cpu_to_le32(0x0),
	};
	static const __le32 dup[] = {
		cpu_to_le32(0), cpu_to_le32(0x0), cpu_to_le32(0x2),
		cpu_to_le32(0), cpu_to_le32(0x8), cpu_to_le32(0x1),
	};
	static const __le32 bad_reg[] = { cpu_to_le32(2), cpu_to_le32(0x0), cpu_to_le32(0x1) };
	struct resource res[] = {
		DEFINE_RES_MEM(0x380700000, 0x18000),
		DEFINE_RES_MEM(0x388280000, 0x10000),
	};
	struct apple_sleep_test_adt *a;
	unsigned int count[2];
	u32 ps[8], aon[8];
	u32 *words[] = { ps, aon };
	u32 *none[2] = {};

	a = kunit_kzalloc(test, sizeof(*a), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, a);

	apple_sleep_test_adt_build(a, ps_regs, sizeof(ps_regs));
	KUNIT_ASSERT_EQ(test, sleep_adt_ps_words(a->buf, a->len, res, 2, none, count), 0);
	KUNIT_EXPECT_EQ(test, count[0], 4U);
	KUNIT_EXPECT_EQ(test, count[1], 2U);
	KUNIT_ASSERT_EQ(test, sleep_adt_ps_words(a->buf, a->len, res, 2, words, count), 0);
	KUNIT_EXPECT_EQ(test, ps[0], 0x0U);
	KUNIT_EXPECT_EQ(test, ps[1], 0x10U);
	KUNIT_EXPECT_EQ(test, ps[2], 0xf8U);
	KUNIT_EXPECT_EQ(test, ps[3], 0x10000U);
	KUNIT_EXPECT_EQ(test, aon[0], 0x58U);
	KUNIT_EXPECT_EQ(test, aon[1], 0x60U);

	/* Each cut short of the last property's value */
	KUNIT_EXPECT_EQ(test, sleep_adt_ps_words(a->buf, a->len - 4, res, 2, none, count),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, sleep_adt_ps_words(a->buf, 4, res, 2, none, count), -EINVAL);

	/* A marked word outside both mappings */
	res[1].end = res[1].start + 0x5f;
	KUNIT_EXPECT_EQ(test, sleep_adt_ps_words(a->buf, a->len, res, 2, none, count), -ERANGE);
	res[1].end = res[1].start + 0xffff;

	/* 0x8 marked twice */
	apple_sleep_test_adt_build(a, dup, sizeof(dup));
	KUNIT_EXPECT_EQ(test, sleep_adt_ps_words(a->buf, a->len, res, 2, words, count), -EEXIST);

	/* A reg index past pmgr's reg */
	apple_sleep_test_adt_build(a, bad_reg, sizeof(bad_reg));
	KUNIT_EXPECT_EQ(test, sleep_adt_ps_words(a->buf, a->len, res, 2, none, count), -EINVAL);
}

/* The SoCs whose full lists are the ADT's leave those tables empty. */
static void apple_sleep_test_adt_profiles(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, t8132_sleep_soc.ps_adt);
	KUNIT_EXPECT_EQ(test, t8132_sleep_soc.ps_all.count, 0U);
	KUNIT_EXPECT_EQ(test, t8132_sleep_soc.ps_aon_all.count, 0U);
	KUNIT_EXPECT_TRUE(test, t8122_sleep_soc.ps_adt);
	KUNIT_EXPECT_GT(test, t8122_sleep_soc.ps_all.count, 0U);
	KUNIT_EXPECT_EQ(test, t8122_sleep_soc.ps_aon_all.count, 0U);
}

/*
 * The AVE complex boot cycle runs only on SoCs with an AVE complex whose
 * cluster register is still on from boot while every encoder domain is off and
 * idle; it skips when the complex is already off or any encoder domain is
 * active or busy.
 */
static void apple_sleep_test_ave_boot_cycle(struct kunit *test)
{
	struct apple_sleep *s;
	u32 *fake_cluster, *fake_ps;
	u32 ps_len = 0;
	unsigned int i;

	for (i = 0; i < t8140_sleep_soc.nave_domains; i++)
		ps_len = max_t(u32, ps_len, t8140_sleep_soc.ave_domains[i] + sizeof(u32));

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	fake_cluster = kunit_kzalloc(test, CLUSTER_AVE + sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_cluster);
	fake_ps = kunit_kzalloc(test, ps_len, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ps);

	s->soc = &t8140_sleep_soc;
	s->cluster = (void __iomem __force *)fake_cluster;
	s->ps = (void __iomem __force *)fake_ps;

	/* Boot state: CLUSTER_AVE on (0x2f), both encoder domains off -> cycle needed. */
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = CLUSTER_ON | CLUSTER_UP_DONE;
	fake_ps[t8140_sleep_soc.ave_domains[0] / sizeof(u32)] = 0x0f002300;
	fake_ps[t8140_sleep_soc.ave_domains[1] / sizeof(u32)] = 0x0f002300;
	KUNIT_EXPECT_TRUE(test, apple_sleep_ave_boot_cycle_needed(s));
	/* Static fake register never clears to 0 -> lower times out and propagates error. */
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), -ETIMEDOUT);

	/* Cluster transition already pending -> do not issue a conflicting lower. */
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = CLUSTER_ON | CLUSTER_PENDING;
	KUNIT_EXPECT_FALSE(test, apple_sleep_ave_boot_cycle_needed(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), 0);
	KUNIT_EXPECT_EQ(test, fake_cluster[CLUSTER_AVE / sizeof(u32)],
			(u32)(CLUSTER_ON | CLUSTER_PENDING));

	/* Already off -> no cycle, and boot_cycle leaves the register untouched. */
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = 0;
	KUNIT_EXPECT_FALSE(test, apple_sleep_ave_boot_cycle_needed(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), 0);
	KUNIT_EXPECT_EQ(test, fake_cluster[CLUSTER_AVE / sizeof(u32)], 0U);

	/* Encoder domain already powered on (PS_ACTUAL != 0) -> do not drop complex. */
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = CLUSTER_ON | CLUSTER_UP_DONE;
	fake_ps[t8140_sleep_soc.ave_domains[0] / sizeof(u32)] = 0x0f0023ff;
	KUNIT_EXPECT_FALSE(test, apple_sleep_ave_boot_cycle_needed(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), 0);
	KUNIT_EXPECT_EQ(test, fake_cluster[CLUSTER_AVE / sizeof(u32)],
			(u32)(CLUSTER_ON | CLUSTER_UP_DONE));

	/* Second encoder domain busy (PS_BUSY) -> do not drop complex. */
	fake_ps[t8140_sleep_soc.ave_domains[0] / sizeof(u32)] = 0x0f002300;
	fake_ps[t8140_sleep_soc.ave_domains[1] / sizeof(u32)] = PS_BUSY;
	KUNIT_EXPECT_FALSE(test, apple_sleep_ave_boot_cycle_needed(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), 0);

	/* SoC without has_ave -> never cycles. */
	fake_ps[t8140_sleep_soc.ave_domains[1] / sizeof(u32)] = 0;
	s->soc = &t8132_sleep_soc;
	KUNIT_EXPECT_FALSE(test, apple_sleep_ave_boot_cycle_needed(s));
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_boot_cycle(s), 0);
}

static void apple_sleep_test_ave_pd_quiesced_callbacks(struct kunit *test)
{
	struct apple_sleep_ave_pd ave = {};

	RCU_INIT_POINTER(ave.sleep, NULL);
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_pd_on(&ave.genpd), -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_pd_off(&ave.genpd), -ENODEV);
}

#if IS_ENABLED(CONFIG_OF_DYNAMIC)
struct apple_sleep_test_cs {
	struct of_changeset cs;
	bool applied;
};

static void apple_sleep_test_cs_release(void *data)
{
	struct apple_sleep_test_cs *t = data;

	if (t->applied)
		of_changeset_revert(&t->cs);
	of_changeset_destroy(&t->cs);
}

KUNIT_DEFINE_ACTION_WRAPPER(apple_sleep_test_node_put, of_node_put, struct device_node *);

static struct device_node *apple_sleep_test_node(struct kunit *test, struct of_changeset *cs,
						 struct device_node *parent, const char *name)
{
	struct device_node *np = of_changeset_create_node(cs, parent, name);

	KUNIT_ASSERT_NOT_NULL(test, np);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_node_put, np), 0);
	return np;
}

#if IS_ENABLED(CONFIG_PM_GENERIC_DOMAINS_OF)
struct apple_sleep_test_genpd {
	struct generic_pm_domain pd;
	struct device_node *np;
	struct generic_pm_domain *parent;
	bool provider;
	bool active;
};

static void apple_sleep_test_genpd_release(void *data)
{
	struct apple_sleep_test_genpd *g = data;

	if (g->parent) {
		WARN_ON(pm_genpd_remove_subdomain(g->parent, &g->pd));
		g->parent = NULL;
	}
	if (g->provider) {
		of_genpd_del_provider(g->np);
		g->provider = false;
	}
	if (g->active) {
		WARN_ON(pm_genpd_remove(&g->pd));
		g->active = false;
	}
}

static struct apple_sleep_test_genpd *
apple_sleep_test_add_genpd(struct kunit *test, struct device_node *np, const char *name,
			   bool is_off)
{
	struct apple_sleep_test_genpd *g;

	g = kunit_kzalloc(test, sizeof(*g), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g);
	g->pd.name = kunit_kstrdup(test, name, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, g->pd.name);
	g->pd.flags = GENPD_FLAG_IRQ_SAFE | GENPD_FLAG_NO_STAY_ON | GENPD_FLAG_NO_SYNC_STATE;
	g->np = np;
	KUNIT_ASSERT_EQ(test, pm_genpd_init(&g->pd, NULL, is_off), 0);
	g->active = true;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_genpd_release, g),
			0);
	KUNIT_ASSERT_EQ(test, of_genpd_add_provider_simple(np, &g->pd), 0);
	g->provider = true;
	return g;
}

static void apple_sleep_test_pdev_unregister(void *data)
{
	platform_device_unregister(data);
}

static void apple_sleep_test_restore_ave_cycled(void *data)
{
	bool *saved = data;

	apple_sleep_ave_boot_cycled = *saved;
}

/*
 * Reproduces the T8140 probe order where PMGR domains (with ps_venc0_dma
 * already linked under ps_venc0_sys) are registered before apple-sleep probes,
 * while apple-pmc has not registered pmc_venc_cluster yet.
 *
 * apple_sleep_ave_pd_init() must defer cleanly without attaching ps_venc0_sys
 * or leaving a freed ave_pd on gpd_list / child_links, and then link both
 * subdomains cleanly once pmc_venc_cluster arrives.
 */
static void apple_sleep_test_ave_pd_defer_no_uaf(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	const phys_addr_t pmgr_base = 0x7f100000;
	struct device_node *box, *pmgr, *venc_sys_np, *venc_dma_np, *pmc, *pmc_venc_np;
	struct apple_sleep_test_genpd *venc_sys, *venc_dma, *pmc_venc;
	struct apple_sleep_test_cs *tree;
	struct platform_device *pdev;
	struct apple_sleep *s;
	u32 *fake_cluster;
	bool *saved_cycled;
	u32 pmgr_reg[2] = { pmgr_base, 0x10000 };
	u32 venc_sys_reg[2] = { t8140_ave_domains[0], 4 };
	u32 venc_dma_reg[2] = { 0x8000, 4 };
	char name[48];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	saved_cycled = kunit_kzalloc(test, sizeof(*saved_cycled), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved_cycled);
	*saved_cycled = apple_sleep_ave_boot_cycled;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_restore_ave_cycled,
							saved_cycled), 0);
	apple_sleep_ave_boot_cycled = true;

	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_cs_release, tree),
			0);

	id = atomic_inc_return(&instance);
	snprintf(name, sizeof(name), "kunit-apple-sleep-ave-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	pmgr = apple_sleep_test_node(test, &tree->cs, box, "pmgr@7f100000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, pmgr, "compatible",
							   "apple,t8103-pmgr"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, pmgr, "reg", pmgr_reg,
							      ARRAY_SIZE(pmgr_reg)), 0);
	venc_sys_np = apple_sleep_test_node(test, &tree->cs, pmgr, "power-controller@240");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, venc_sys_np, "reg",
							      venc_sys_reg,
							      ARRAY_SIZE(venc_sys_reg)), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, venc_sys_np,
							"#power-domain-cells", 0), 0);
	venc_dma_np = apple_sleep_test_node(test, &tree->cs, pmgr, "power-controller@8000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, venc_dma_np, "reg",
							      venc_dma_reg,
							      ARRAY_SIZE(venc_dma_reg)), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, venc_dma_np,
							"#power-domain-cells", 0), 0);

	pmc = apple_sleep_test_node(test, &tree->cs, box, "pmc@7f200000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, pmc, "compatible",
							   t8140_sleep_soc.ave_pmc), 0);
	pmc_venc_np = apple_sleep_test_node(test, &tree->cs, pmc, "cluster-venc");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pmc_venc_np,
							"apple,cluster-bit",
							t8140_sleep_soc.ave_pmc_cluster), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pmc_venc_np,
							"#power-domain-cells", 0), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;

	venc_sys = apple_sleep_test_add_genpd(test, venc_sys_np, "kunit-ps-venc0-sys", true);
	venc_dma = apple_sleep_test_add_genpd(test, venc_dma_np, "kunit-ps-venc0-dma", true);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(&venc_sys->pd, &venc_dma->pd), 0);
	venc_dma->parent = &venc_sys->pd;

	pdev = platform_device_alloc("kunit-apple-sleep-ave", PLATFORM_DEVID_AUTO);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, device_set_driver_override(&pdev->dev, "kunit-none"), 0);
	KUNIT_ASSERT_EQ(test, platform_device_add(pdev), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_pdev_unregister,
							pdev), 0);

	fake_cluster = kunit_kzalloc(test, CLUSTER_AVE + sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_cluster);
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = CLUSTER_ON | CLUSTER_UP_DONE;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dev = &pdev->dev;
	s->soc = &t8140_sleep_soc;
	s->cluster = (void __iomem __force *)fake_cluster;
	s->ps_res.start = pmgr_base;
	s->ps_res.end = pmgr_base + 0xffff;

	/* First attempt: pmc_venc_cluster is absent -> clean defer, no link on venc_sys. */
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_pd_init(s), -EPROBE_DEFER);
	KUNIT_EXPECT_NULL(test, s->ave_pd);
	KUNIT_EXPECT_FALSE(test, s->ave_pd_owned);
	KUNIT_EXPECT_EQ(test, s->ave_nchildren, 0U);
	KUNIT_EXPECT_EQ(test, s->ave_linked, 0UL);
	KUNIT_EXPECT_TRUE(test, list_empty(&venc_sys->pd.child_links));

	/*
	 * Mid-link failure (complex OFF while second subdomain is ON): even with
	 * venc_dma still under venc_sys, attach must roll back venc_sys cleanly.
	 */
	pmc_venc = apple_sleep_test_add_genpd(test, pmc_venc_np, "kunit-pmc-venc-cluster", false);
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = 0;
	KUNIT_EXPECT_EQ(test, apple_sleep_ave_pd_init(s), -EINVAL);
	KUNIT_EXPECT_NULL(test, s->ave_pd);
	KUNIT_EXPECT_FALSE(test, s->ave_pd_owned);
	KUNIT_EXPECT_EQ(test, s->ave_nchildren, 0U);
	KUNIT_EXPECT_EQ(test, s->ave_linked, 0UL);
	KUNIT_EXPECT_TRUE(test, list_empty(&venc_sys->pd.child_links));
	KUNIT_EXPECT_TRUE(test, list_empty(&pmc_venc->pd.child_links));

	/* Complex ON: both subdomains now link cleanly. */
	fake_cluster[CLUSTER_AVE / sizeof(u32)] = CLUSTER_ON | CLUSTER_UP_DONE;
	KUNIT_ASSERT_EQ(test, apple_sleep_ave_pd_init(s), 0);
	KUNIT_EXPECT_NOT_NULL(test, s->ave_pd);
	KUNIT_EXPECT_TRUE(test, s->ave_pd_owned);
	KUNIT_EXPECT_EQ(test, s->ave_nchildren, 2U);
	KUNIT_EXPECT_EQ(test, s->ave_linked, BIT(0));
	KUNIT_EXPECT_FALSE(test, list_empty(&venc_sys->pd.child_links));
	KUNIT_EXPECT_FALSE(test, list_empty(&pmc_venc->pd.child_links));

	/* Detach venc_dma first so devm teardown can cleanly unlink and free ave_pd. */
	KUNIT_EXPECT_EQ(test, pm_genpd_remove_subdomain(&venc_sys->pd, &venc_dma->pd), 0);
	venc_dma->parent = NULL;
	devm_release_action(&pdev->dev, apple_sleep_ave_pd_remove, s);
	KUNIT_EXPECT_NULL(test, s->ave_pd);
	KUNIT_EXPECT_FALSE(test, s->ave_pd_owned);
	KUNIT_EXPECT_TRUE(test, list_empty(&venc_sys->pd.child_links));
	KUNIT_EXPECT_TRUE(test, list_empty(&pmc_venc->pd.child_links));
}
#endif

struct apple_sleep_test_iomap {
	unsigned long mapped_mask;
	unsigned long unmapped_mask;
	unsigned int maps;
	unsigned int unmaps;
	unsigned int double_unmaps;
	unsigned int unknown_unmaps;
	unsigned int calls;
	unsigned int fail_at;
};

static struct apple_sleep_test_iomap *apple_sleep_test_iomap_ctx;

static void apple_sleep_test_iomap_clear(void *data)
{
	apple_sleep_test_iomap_ctx = NULL;
}

static void __iomem *apple_sleep_test_of_iomap_stub(struct device_node *np,
						    int index)
{
	struct apple_sleep_test_iomap *ctx = apple_sleep_test_iomap_ctx;
	unsigned int bit;

	ctx->calls++;
	if (ctx->fail_at && ctx->calls == ctx->fail_at)
		return NULL;
	bit = ctx->maps++;
	if (bit < BITS_PER_LONG)
		ctx->mapped_mask |= BIT(bit);
	return (void __iomem *)(uintptr_t)(0x100000UL + (bit + 1UL) * 0x1000UL);
}

static void apple_sleep_test_iounmap_stub(void *base)
{
	struct apple_sleep_test_iomap *ctx = apple_sleep_test_iomap_ctx;
	uintptr_t addr = (uintptr_t)base;
	unsigned int bit;

	if (addr < 0x101000UL || ((addr - 0x100000UL) % 0x1000UL) != 0) {
		ctx->unknown_unmaps++;
		return;
	}
	bit = (addr - 0x100000UL) / 0x1000UL - 1;
	if (bit >= BITS_PER_LONG || !(ctx->mapped_mask & BIT(bit))) {
		ctx->unknown_unmaps++;
		return;
	}
	if (ctx->unmapped_mask & BIT(bit)) {
		ctx->double_unmaps++;
		return;
	}
	ctx->unmapped_mask |= BIT(bit);
	ctx->unmaps++;
}

static struct apple_sleep_test_iomap *
apple_sleep_test_iomap_init(struct kunit *test)
{
	struct apple_sleep_test_iomap *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	apple_sleep_test_iomap_ctx = ctx;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_sleep_test_iomap_clear,
						  NULL),
			0);
	kunit_activate_static_stub(test, apple_sleep_of_iomap,
				   apple_sleep_test_of_iomap_stub);
	kunit_activate_static_stub(test, apple_sleep_iounmap,
				   apple_sleep_test_iounmap_stub);
	return ctx;
}

static struct device *apple_sleep_test_dev_setup(struct kunit *test,
						 struct device_node *of_node)
{
	struct device *dev = kunit_device_register(test, "apple-sleep-res");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = of_node;
	return dev;
}

static void apple_sleep_test_map_displays_unwind(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	static const u32 disp_reg[2] = { 0x7f200000, 0x1000 };
	struct apple_sleep_test_iomap *iomap;
	struct apple_sleep_test_cs *tree;
	struct device_node *box, *sleep_np, *disp0, *disp1;
	struct apple_sleep_soc soc = {};
	struct apple_sleep *s;
	struct device *dev;
	u32 phandles[2];
	unsigned int kref0, kref1;
	void *group;
	char name[48];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	iomap = apple_sleep_test_iomap_init(test);
	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_sleep_test_cs_release,
						  tree),
			0);

	id = atomic_inc_return(&instance);
	phandles[0] = 0x7f100000U + id * 4;
	phandles[1] = 0x7f100001U + id * 4;
	snprintf(name, sizeof(name), "kunit-sleep-disp-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	disp0 = apple_sleep_test_node(test, &tree->cs, box, "dcp0@7f200000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, disp0, "reg-names",
							   "coproc"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, disp0, "reg",
							      disp_reg, ARRAY_SIZE(disp_reg)), 0);

	disp1 = apple_sleep_test_node(test, &tree->cs, box, "dcp1@7f201000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, disp1, "reg-names",
							   "other"), 0);

	sleep_np = apple_sleep_test_node(test, &tree->cs, box, "sleep-controller");
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, sleep_np,
							"apple,display-coprocessors",
							phandles, ARRAY_SIZE(phandles)),
			0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;
	disp0->phandle = phandles[0];
	disp1->phandle = phandles[1];

	dev = apple_sleep_test_dev_setup(test, sleep_np);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	soc.ndisp = 2;
	s->dev = dev;
	s->soc = &soc;

	kref0 = kref_read(&disp0->kobj.kref);
	kref1 = kref_read(&disp1->kobj.kref);

	/* Second display misses reg-names="coproc": devres unwind frees disp0+disp1. */
	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	KUNIT_EXPECT_LT(test, apple_sleep_map_displays(s), 0);
	KUNIT_EXPECT_EQ(test, iomap->maps, 1U);
	KUNIT_EXPECT_EQ(test, kref_read(&disp0->kobj.kref), kref0 + 1);
	KUNIT_EXPECT_EQ(test, kref_read(&disp1->kobj.kref), kref1 + 1);
	devres_release_group(dev, group);

	KUNIT_EXPECT_EQ(test, iomap->unmaps, iomap->maps);
	KUNIT_EXPECT_EQ(test, iomap->double_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, iomap->unknown_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&disp0->kobj.kref), kref0);
	KUNIT_EXPECT_EQ(test, kref_read(&disp1->kobj.kref), kref1);
}

static void apple_sleep_test_map_apcie_fallback_and_unwind(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	static const char *const apcie_names[] = {
		"axi2af", "cio3pll", "clkgen", "phy-block",
		"rc", "phy-ip", "port0", "phy0", "port1",
	};
	static const u32 apcie_regs[] = {
		0x7f210000, 0x1000, 0x7f211000, 0x1000, 0x7f212000, 0x1000,
		0x7f213000, 0x1000, 0x7f214000, 0x1000, 0x7f215000, 0x1000,
		0x7f216000, 0x1000, 0x7f217000, 0x1000, 0x7f218000, 0x1000,
	};
	static const u32 axi_tunable[] = { 0x0, 0x0, 0x1, 0x1 };
	static const u32 phy_tunable[] = { 0x0, 0x0, 0x1, 0x1 };
	static const u32 pci0_reg[] = { 0x00000000, 0, 0, 0, 0 };
	static const u32 pci1_reg[] = { 0x00000800, 0, 0, 0, 0 };
	static const char *const eng_names[] = { "engine", "fabric" };
	static const u32 eng_regs[] = { 0x7f220000, 0x1000, 0x7f221000, 0x1000 };
	struct apple_sleep_test_iomap *iomap;
	struct apple_sleep_test_cs *tree;
	struct device_node *box, *sleep_np, *apcie_np, *eng_np, *p0, *p1;
	struct apple_sleep_soc soc = {};
	struct apple_sleep *s;
	struct device *dev;
	u32 ph_apcie, ph_eng;
	unsigned int kref_apcie, kref_eng;
	void *group;
	char name[48];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	iomap = apple_sleep_test_iomap_init(test);
	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_sleep_test_cs_release,
						  tree),
			0);

	id = atomic_inc_return(&instance);
	ph_apcie = 0x7f110000U + id * 4;
	ph_eng = 0x7f110001U + id * 4;
	snprintf(name, sizeof(name), "kunit-sleep-apcie-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	eng_np = apple_sleep_test_node(test, &tree->cs, box, "piodma@7f220000");
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_string_array(&tree->cs, eng_np, "reg-names",
							   eng_names, ARRAY_SIZE(eng_names)),
			0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, eng_np, "reg",
							eng_regs, ARRAY_SIZE(eng_regs)),
			0);

	apcie_np = apple_sleep_test_node(test, &tree->cs, box, "pcie@7f210000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, apcie_np, "#address-cells", 3),
			0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, apcie_np, "#size-cells", 2), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_string_array(&tree->cs, apcie_np, "reg-names",
							   apcie_names, ARRAY_SIZE(apcie_names)),
			0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, apcie_np, "reg",
							apcie_regs, ARRAY_SIZE(apcie_regs)),
			0);
	/* Provide axi2af + phy tunables, omit cio3pll/clkgen/phy-ip tunables -> fallback. */
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, apcie_np, "apple,tunable-axi2af",
							axi_tunable, ARRAY_SIZE(axi_tunable)),
			0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, apcie_np, "apple,tunable-phy",
							phy_tunable, ARRAY_SIZE(phy_tunable)),
			0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, apcie_np, "apple,piodma",
							ph_eng), 0);

	/* Slot 0 has port0 + phy0; slot 1 has port1 only (partial pair must unmap). */
	p0 = apple_sleep_test_node(test, &tree->cs, apcie_np, "pci@0,0");
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, p0, "reg",
							pci0_reg, ARRAY_SIZE(pci0_reg)),
			0);
	p1 = apple_sleep_test_node(test, &tree->cs, apcie_np, "pci@1,0");
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, p1, "reg",
							pci1_reg, ARRAY_SIZE(pci1_reg)),
			0);

	sleep_np = apple_sleep_test_node(test, &tree->cs, box, "sleep-controller");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, sleep_np, "apple,apcie",
							ph_apcie), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;
	apcie_np->phandle = ph_apcie;
	eng_np->phandle = ph_eng;

	dev = apple_sleep_test_dev_setup(test, sleep_np);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dev = dev;
	s->soc = &soc;

	kref_apcie = kref_read(&apcie_np->kobj.kref);
	kref_eng = kref_read(&eng_np->kobj.kref);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	apple_sleep_map_apcie(s);

	/* All 6 core blocks cleared & immediately unmapped on incomplete tunables. */
	KUNIT_EXPECT_NULL(test, s->apcie_axi);
	KUNIT_EXPECT_NULL(test, s->apcie_cio3pll);
	KUNIT_EXPECT_NULL(test, s->apcie_clkgen);
	KUNIT_EXPECT_NULL(test, s->apcie_phy);
	KUNIT_EXPECT_NULL(test, s->apcie_rc);
	KUNIT_EXPECT_NULL(test, s->apcie_phy_ip);
	/* Only port0+phy0 and engine+fabric remain mapped (4 live mappings). */
	KUNIT_EXPECT_EQ(test, s->napcie_ports, 1U);
	KUNIT_EXPECT_NOT_NULL(test, s->apcie_engine);
	KUNIT_EXPECT_NOT_NULL(test, s->apcie_fabric);
	KUNIT_EXPECT_EQ(test, iomap->maps - iomap->unmaps, 4U);
	KUNIT_EXPECT_EQ(test, iomap->double_unmaps, 0U);

	devres_release_group(dev, group);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, iomap->maps);
	KUNIT_EXPECT_EQ(test, iomap->double_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, iomap->unknown_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&apcie_np->kobj.kref), kref_apcie);
	KUNIT_EXPECT_EQ(test, kref_read(&eng_np->kobj.kref), kref_eng);
}

static void apple_sleep_test_map_pins_and_debug_port_unwind(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	static const u32 pins_reg[] = { 0x7f230000, 0x1000 };
	static const u32 spmi_reg[] = { 0x7f240000, 0x1000 };
	struct apple_sleep_test_iomap *iomap;
	struct apple_sleep_test_cs *tree;
	struct device_node *box, *sleep_np, *pins_np, *spmi_np, *hpm_np, *hid_np;
	struct apple_sleep_soc soc = {};
	struct apple_sleep *s;
	struct device *dev;
	u32 ph_pins, ph_hpm, hid_enable[] = { 0, 7, GPIO_ACTIVE_HIGH };
	unsigned int kref_pins, kref_spmi, kref_hpm;
	void *group;
	char name[48];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	iomap = apple_sleep_test_iomap_init(test);
	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_sleep_test_cs_release,
						  tree),
			0);

	id = atomic_inc_return(&instance);
	ph_pins = 0x7f120000U + id * 4;
	ph_hpm = 0x7f120001U + id * 4;
	snprintf(name, sizeof(name), "kunit-sleep-pins-dbg-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	pins_np = apple_sleep_test_node(test, &tree->cs, box, "pinctrl@7f230000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pins_np, "apple,npins", 32), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, pins_np, "reg",
							pins_reg, ARRAY_SIZE(pins_reg)),
			0);

	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pins_np, "#gpio-cells", 2), 0);

	hid_enable[0] = ph_pins;
	hid_np = apple_sleep_test_node(test, &tree->cs, box, "hid-transport");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, hid_np, "compatible",
							   "apple,spi-hid-transport"), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, hid_np, "spien-gpios",
							hid_enable, ARRAY_SIZE(hid_enable)),
			0);

	spmi_np = apple_sleep_test_node(test, &tree->cs, box, "spmi@7f240000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, spmi_np, "#address-cells", 1),
			0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, spmi_np, "#size-cells", 0), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, spmi_np, "reg",
							spmi_reg, ARRAY_SIZE(spmi_reg)),
			0);

	hpm_np = apple_sleep_test_node(test, &tree->cs, spmi_np, "hpm@5");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, hpm_np, "reg", 5), 0);

	sleep_np = apple_sleep_test_node(test, &tree->cs, box, "sleep-controller");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, sleep_np, "apple,pinctrl",
							ph_pins), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, sleep_np, "apple,debug-port",
							ph_hpm), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;
	pins_np->phandle = ph_pins;
	hpm_np->phandle = ph_hpm;

	dev = apple_sleep_test_dev_setup(test, sleep_np);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dev = dev;
	s->soc = &soc;

	kref_pins = kref_read(&pins_np->kobj.kref);
	kref_spmi = kref_read(&spmi_np->kobj.kref);
	kref_hpm = kref_read(&hpm_np->kobj.kref);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	apple_sleep_map_pins(s);
	apple_sleep_map_debug_port(s);

	KUNIT_EXPECT_NOT_NULL(test, s->pins);
	KUNIT_EXPECT_PTR_EQ(test, s->pins_np, pins_np);
	KUNIT_EXPECT_EQ(test, s->hid_en_pin, 7);
	KUNIT_EXPECT_FALSE(test, s->hid_en_active_low);
	KUNIT_EXPECT_NOT_NULL(test, s->hpm_spmi);
	KUNIT_EXPECT_PTR_EQ(test, s->hpm_np, hpm_np);
	KUNIT_EXPECT_EQ(test, s->hpm_sid, 5U);
	KUNIT_EXPECT_EQ(test, iomap->maps, 2U);
	KUNIT_EXPECT_EQ(test, kref_read(&pins_np->kobj.kref), kref_pins + 1);
	KUNIT_EXPECT_EQ(test, kref_read(&hpm_np->kobj.kref), kref_hpm + 1);
	KUNIT_EXPECT_EQ(test, kref_read(&spmi_np->kobj.kref), kref_spmi);

	devres_release_group(dev, group);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 2U);
	KUNIT_EXPECT_EQ(test, iomap->double_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, iomap->unknown_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, kref_read(&pins_np->kobj.kref), kref_pins);
	KUNIT_EXPECT_EQ(test, kref_read(&hpm_np->kobj.kref), kref_hpm);
	KUNIT_EXPECT_EQ(test, kref_read(&spmi_np->kobj.kref), kref_spmi);
}

static void apple_sleep_test_gate_prepare_refcount_and_release(struct kunit *test)
{
	static atomic_t instance = ATOMIC_INIT(0);
	static const u32 asc_reg[] = { 0x7f250000, 0x1000 };
	struct apple_sleep_test_iomap *iomap;
	struct apple_sleep_test_cs *tree;
	struct device_node *box, *coproc_a, *coproc_b;
	struct apple_sleep_gate_coproc gates[1] = {};
	struct apple_sleep_soc soc = {};
	struct apple_sleep *s;
	struct device *dev;
	void __iomem *first_asc;
	unsigned int kref_a, kref_b;
	void *group;
	char box_name[48], path_a[96], path_b[96];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	iomap = apple_sleep_test_iomap_init(test);
	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  apple_sleep_test_cs_release,
						  tree),
			0);

	id = atomic_inc_return(&instance);
	snprintf(box_name, sizeof(box_name), "kunit-sleep-gate-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, box_name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	coproc_a = apple_sleep_test_node(test, &tree->cs, box, "dcp-a@7f250000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, coproc_a, "reg-names",
							   "coproc"), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, coproc_a, "reg",
							asc_reg, ARRAY_SIZE(asc_reg)),
			0);

	coproc_b = apple_sleep_test_node(test, &tree->cs, box, "dcp-b@7f251000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, coproc_b, "reg-names",
							   "coproc"), 0);
	KUNIT_ASSERT_EQ(test,
			of_changeset_add_prop_u32_array(&tree->cs, coproc_b, "reg",
							asc_reg, ARRAY_SIZE(asc_reg)),
			0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;

	snprintf(path_a, sizeof(path_a), "/%s/dcp-a@7f250000", box_name);
	snprintf(path_b, sizeof(path_b), "/%s/dcp-b@7f251000", box_name);
	gates[0].path = path_a;
	gates[0].must_stop = true;
	soc.gate_coprocs = gates;
	soc.ngate_coprocs = 1;

	dev = apple_sleep_test_dev_setup(test, box);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dev = dev;
	s->soc = &soc;

	kref_a = kref_read(&coproc_a->kobj.kref);
	kref_b = kref_read(&coproc_b->kobj.kref);

	group = devres_open_group(dev, NULL, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	KUNIT_ASSERT_EQ(test, devm_add_action_or_reset(dev, apple_sleep_gates_release, s), 0);

	/* First prepare takes a reference on coproc_a and maps its ASC once. */
	apple_sleep_gate_prepare(s);
	KUNIT_ASSERT_EQ(test, s->gate_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, s->gate[0].np, coproc_a);
	KUNIT_EXPECT_NOT_NULL(test, s->gate[0].asc);
	first_asc = s->gate[0].asc;
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_a->kobj.kref), kref_a + 1);
	KUNIT_EXPECT_EQ(test, iomap->maps, 1U);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 0U);

	/* Repeated prepare (subsequent suspend) reuses node ref and mapping without growth. */
	apple_sleep_gate_prepare(s);
	KUNIT_EXPECT_EQ(test, s->gate_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, s->gate[0].np, coproc_a);
	KUNIT_EXPECT_PTR_EQ(test, s->gate[0].asc, first_asc);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_a->kobj.kref), kref_a + 1);
	KUNIT_EXPECT_EQ(test, iomap->maps, 1U);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 0U);

	/* Switching slot target releases coproc_a's ref/mapping before taking coproc_b. */
	gates[0].path = path_b;
	apple_sleep_gate_prepare(s);
	KUNIT_EXPECT_EQ(test, s->gate_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, s->gate[0].np, coproc_b);
	KUNIT_EXPECT_NOT_NULL(test, s->gate[0].asc);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_a->kobj.kref), kref_a);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_b->kobj.kref), kref_b + 1);
	KUNIT_EXPECT_EQ(test, iomap->maps, 2U);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 1U);

	/* Vanished node under strict inventory clears the slot without leaking ref/MMIO. */
	soc.strict_gate_inventory = true;
	gates[0].path = "/kunit-sleep-nonexistent-coproc";
	apple_sleep_gate_prepare(s);
	KUNIT_EXPECT_EQ(test, s->gate_count, 1U);
	KUNIT_EXPECT_NULL(test, s->gate[0].np);
	KUNIT_EXPECT_NULL(test, s->gate[0].asc);
	KUNIT_EXPECT_TRUE(test, s->gate[0].strict_unbound);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_b->kobj.kref), kref_b);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 2U);

	/* Re-populate coproc_b, then verify single devm release frees ref and MMIO cleanly. */
	soc.strict_gate_inventory = false;
	gates[0].path = path_b;
	apple_sleep_gate_prepare(s);
	KUNIT_EXPECT_EQ(test, s->gate_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, s->gate[0].np, coproc_b);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_b->kobj.kref), kref_b + 1);
	KUNIT_EXPECT_EQ(test, iomap->maps, 3U);

	devres_release_group(dev, group);
	KUNIT_EXPECT_EQ(test, s->gate_count, 0U);
	KUNIT_EXPECT_NULL(test, s->gate[0].np);
	KUNIT_EXPECT_NULL(test, s->gate[0].asc);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_a->kobj.kref), kref_a);
	KUNIT_EXPECT_EQ(test, kref_read(&coproc_b->kobj.kref), kref_b);
	KUNIT_EXPECT_EQ(test, iomap->unmaps, 3U);
	KUNIT_EXPECT_EQ(test, iomap->double_unmaps, 0U);
	KUNIT_EXPECT_EQ(test, iomap->unknown_unmaps, 0U);
}
#endif

static void apple_sleep_test_t8103_commit_restore(struct kunit *test)
{
	struct apple_sleep *s;
	struct t8103_sleep *t;
	u32 *fake_ps, *fake_aon;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	fake_ps = kunit_kcalloc(test, 0x400 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ps);
	fake_aon = kunit_kcalloc(test, 0x100 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_aon);

	s->ps = (void __iomem *)fake_ps;
	s->ps_aon = (void __iomem *)fake_aon;

	/*
	 * 1. Always-on commit lower/restore: already-off (atc0/1_usb) and
	 *    auto-gated (debug_usb/debug_auth) domains stay untouched, active
	 *    domains return to target 0xf, and clock-gated msg returns to 4.
	 */
	fake_aon[0x98 / sizeof(u32)] = 0x00000300;
	fake_aon[0xa0 / sizeof(u32)] = 0x00000300;
	fake_aon[0x88 / sizeof(u32)] = 0x000002ff;
	fake_aon[0x90 / sizeof(u32)] = 0x000002ff;
	fake_aon[0xb8 / sizeof(u32)] = 0x1000030f;
	fake_aon[0xc0 / sizeof(u32)] = 0x1000030f;
	fake_aon[0x58 / sizeof(u32)] = 0x00000300;
	fake_aon[0x78 / sizeof(u32)] = 0x00000244;

	t8103_lower_aon(s, t);
	KUNIT_EXPECT_EQ(test, t->aon_lowered, (u8)(BIT(2) | BIT(3) | BIT(7)));
	KUNIT_EXPECT_EQ(test, fake_aon[0x98 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0xa0 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0xb8 / sizeof(u32)], 0x1000030fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0xc0 / sizeof(u32)], 0x1000030fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0x58 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0x88 / sizeof(u32)] & PS_TARGET, 0U);
	KUNIT_EXPECT_EQ(test, fake_aon[0x90 / sizeof(u32)] & PS_TARGET, 0U);
	KUNIT_EXPECT_EQ(test, fake_aon[0x78 / sizeof(u32)] & PS_TARGET, 0U);

	/* Simulate hardware settling PS_ACTUAL to 0 before wake restore. */
	fake_aon[0x88 / sizeof(u32)] = 0x00000300;
	fake_aon[0x90 / sizeof(u32)] = 0x00000300;
	fake_aon[0x78 / sizeof(u32)] = 0x00000300;

	t8103_restore_aon(s, t);
	KUNIT_EXPECT_EQ(test, t->aon_lowered, (u8)0);
	KUNIT_EXPECT_EQ(test, fake_aon[0x98 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0xa0 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0xb8 / sizeof(u32)], 0x1000030fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0xc0 / sizeof(u32)], 0x1000030fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0x58 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, fake_aon[0x88 / sizeof(u32)], 0x0000000fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0x90 / sizeof(u32)], 0x0000000fU);
	KUNIT_EXPECT_EQ(test, fake_aon[0x78 / sizeof(u32)], 0x00000004U);

	/*
	 * 2. apcie/gpio restore: preserve BIT(13) and PS_AUTO_ENABLE on
	 *    auto-gated apcie_gp and pcie_ref, restore active domains even
	 *    when only commit_lowered is set, and skip already-off domains.
	 */
	t->commit_saved[11] = 0x1000230f;	/* apcie_gp: auto-gated off, BIT(13) */
	t->commit_saved[12] = 0x000002ff;	/* apcie: active */
	t->commit_saved[13] = 0x1400024f;	/* pcie_ref: auto-gated at state 4 */
	t->commit_saved[14] = 0x000002ff;	/* gpio: active, lowered only */
	t->commit_off = BIT(11) | BIT(12) | BIT(13);
	t->commit_lowered = BIT(12) | BIT(13) | BIT(14);

	t8103_restore_apcie_gpio(s, t);
	KUNIT_EXPECT_EQ(test, fake_ps[0x3e8 / sizeof(u32)],
			(u32)(PS_AUTO_ENABLE | BIT(13) | 0xf));
	KUNIT_EXPECT_EQ(test, fake_ps[0x348 / sizeof(u32)], 0x0000000fU);
	KUNIT_EXPECT_EQ(test, fake_ps[0x1a0 / sizeof(u32)],
			(u32)(PS_AUTO_ENABLE | 0xf));
	KUNIT_EXPECT_EQ(test, fake_ps[0x130 / sizeof(u32)], 0x0000000fU);

	/* Off domain (PS_TARGET == 0) must not be forced on. */
	fake_ps[0x3e8 / sizeof(u32)] = 0x00000300;
	t->commit_saved[11] = 0x00000300;
	t->commit_off = BIT(11);
	t->commit_lowered = 0;

	t8103_restore_apcie_gpio(s, t);
	KUNIT_EXPECT_EQ(test, fake_ps[0x3e8 / sizeof(u32)], 0x00000300U);
	KUNIT_EXPECT_EQ(test, t8103_sleep_soc.ps.apcie_gp,
			t8103_commit_off[11]);
	KUNIT_EXPECT_EQ(test, t8103_sleep_soc.ps.gpio,
			t8103_commit_off[ARRAY_SIZE(t8103_commit_off) - 1]);
}

struct t8103_ps_restore_log {
	void __iomem *regs[16];
	u32 saved[16];
	unsigned int count;
};

static int t8103_test_record_ps_restore(void __iomem *reg, u32 saved)
{
	struct t8103_ps_restore_log *log = kunit_get_current_test()->priv;

	if (log->count < ARRAY_SIZE(log->regs)) {
		log->regs[log->count] = reg;
		log->saved[log->count] = saved;
	}
	log->count++;
	return 0;
}

static void apple_sleep_test_t8103_atc_restore(struct kunit *test)
{
	struct t8103_ps_restore_log log = {};
	struct apple_sleep *s;
	struct t8103_sleep *t;
	u32 *fake_ps, *fake_aon;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	fake_ps = kunit_kcalloc(test, 0x500 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ps);
	fake_aon = kunit_kcalloc(test, 0x100 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_aon);

	s->ps = (void __iomem *)fake_ps;
	s->ps_aon = (void __iomem *)fake_aon;
	test->priv = &log;
	kunit_activate_static_stub(test, t8103_ps_restore,
				   t8103_test_record_ps_restore);

	/*
	 * Verify that lowered ATC common/PCIe domains are restored parents-first
	 * (atc0_common -> atc0_pcie -> atc1_common -> atc1_pcie) before
	 * t8103_restore_aon() brings up their child ps_atc0_usb / ps_atc1_usb
	 * domains, while unlowered or PS_TARGET == 0 entries are skipped.
	 */
	KUNIT_EXPECT_EQ(test, t8103_commit_off[T8103_COMMIT_OFF_ATC1_PCIE], 0x450U);
	KUNIT_EXPECT_EQ(test, t8103_commit_off[T8103_COMMIT_OFF_ATC1_COMMON], 0x448U);
	KUNIT_EXPECT_EQ(test, t8103_commit_off[T8103_COMMIT_OFF_ATC0_PCIE], 0x428U);
	KUNIT_EXPECT_EQ(test, t8103_commit_off[T8103_COMMIT_OFF_ATC0_COMMON], 0x420U);

	t->commit_saved[T8103_COMMIT_OFF_ATC0_COMMON] = 0x100002ff;
	t->commit_saved[T8103_COMMIT_OFF_ATC0_PCIE] = 0x000002ff;
	t->commit_saved[T8103_COMMIT_OFF_ATC1_COMMON] = 0x000002ff;
	t->commit_saved[T8103_COMMIT_OFF_ATC1_PCIE] = 0x00000300;
	t->commit_lowered = BIT(T8103_COMMIT_OFF_ATC0_COMMON) |
			    BIT(T8103_COMMIT_OFF_ATC0_PCIE) |
			    BIT(T8103_COMMIT_OFF_ATC1_COMMON) |
			    BIT(T8103_COMMIT_OFF_ATC1_PCIE) |
			    BIT(T8103_COMMIT_OFF_GFX);

	t->aon_saved[0] = 0x000002ff;	/* atc0_usb */
	t->aon_saved[1] = 0x000002ff;	/* atc1_usb */
	t->aon_saved[2] = 0x000002ff;	/* atc0_usb_aon */
	t->aon_saved[3] = 0x000002ff;	/* atc1_usb_aon */
	t->aon_lowered = BIT(0) | BIT(1) | BIT(2) | BIT(3);

	t8103_restore_atc_aon(s, t);

	KUNIT_ASSERT_EQ(test, log.count, 7U);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[0], s->ps + 0x420);
	KUNIT_EXPECT_EQ(test, log.saved[0], 0x100002ffU);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[1], s->ps + 0x428);
	KUNIT_EXPECT_EQ(test, log.saved[1], 0x000002ffU);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[2], s->ps + 0x448);
	KUNIT_EXPECT_EQ(test, log.saved[2], 0x000002ffU);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[3], s->ps_aon + 0x90);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[4], s->ps_aon + 0x88);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[5], s->ps_aon + 0xa0);
	KUNIT_EXPECT_PTR_EQ(test, log.regs[6], s->ps_aon + 0x98);

	/* Only ATC bits in commit_lowered and all aon_lowered bits are cleared. */
	KUNIT_EXPECT_EQ(test, t->commit_lowered, (u16)BIT(T8103_COMMIT_OFF_GFX));
	KUNIT_EXPECT_EQ(test, t->aon_lowered, (u8)0);

	/* A second call is a no-op. */
	t8103_restore_atc_aon(s, t);
	KUNIT_EXPECT_EQ(test, log.count, 7U);
}

struct t8103_ans_ps_test_ctx {
	unsigned int calls;
	u32 saved[2];
	int ret;
};

static int t8103_test_ans_ps_restore(void __iomem *reg, u32 saved)
{
	struct t8103_ans_ps_test_ctx *ctx = kunit_get_current_test()->priv;

	if (ctx->calls < ARRAY_SIZE(ctx->saved))
		ctx->saved[ctx->calls] = saved;
	ctx->calls++;
	if (ctx->ret)
		return ctx->ret;
	writel(saved, reg);
	return 0;
}

static void apple_sleep_test_t8103_ans_fabric(struct kunit *test)
{
	static const u32 pre_sleep[ARRAY_SIZE(t8103_ans_regs)] = {
		0x00000010, 0x00050020, 0x000a0040, 0x40010001, 0x01ffffff,
		0x00200010, 0x00200040, 0x0080000a, 0x00000101,
	};
	static const u32 reset_defaults[ARRAY_SIZE(t8103_ans_regs)] = {
		0x00000010, 0x0000ffff, 0x0000ffff, 0x00000004, 0x00000000,
		0x01ff01ff, 0x01ff01ff, 0x01ff01ff, 0x00000001,
	};
	struct t8103_ans_ps_test_ctx ctx = {};
	struct apple_sleep *s;
	struct t8103_sleep *t;
	u32 *fake_ps, *fake_ans;
	unsigned int i;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	fake_ps = kunit_kcalloc(test, 0x400 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ps);
	fake_ans = kunit_kcalloc(test, 0x2000 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ans);
	s->ps = (void __iomem *)fake_ps;

	test->priv = &ctx;
	kunit_activate_static_stub(test, t8103_ans_ps_restore,
				   t8103_test_ans_ps_restore);

	/* 1. Unmapped ans_fabric is a safe no-op. */
	t8103_save_ans_fabric(s, t);
	KUNIT_EXPECT_FALSE(test, t->ans_saved_valid);
	t8103_restore_ans_fabric(s, t);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);

	/* 2. Powered-off ps_ans2 (no AUTO_ENABLE, PS_ACTUAL == 0) skips save. */
	t->ans_fabric = (void __iomem *)fake_ans;
	fake_ps[T8103_PS_ANS2 / sizeof(u32)] = 0x00000300;
	t8103_save_ans_fabric(s, t);
	KUNIT_EXPECT_FALSE(test, t->ans_saved_valid);

	/* 3. Auto-gated ps_ans2 saves tunables, raises active on wake, restores, re-arms auto. */
	fake_ps[T8103_PS_ANS2 / sizeof(u32)] = 0x1000230f;
	for (i = 0; i < ARRAY_SIZE(t8103_ans_regs); i++)
		fake_ans[t8103_ans_regs[i] / sizeof(u32)] = pre_sleep[i];

	t8103_save_ans_fabric(s, t);
	KUNIT_EXPECT_TRUE(test, t->ans_saved_valid);
	KUNIT_EXPECT_EQ(test, t->ans_ps_saved, 0x1000230fU);

	fake_ps[T8103_PS_ANS2 / sizeof(u32)] = 0x00000300;
	for (i = 0; i < ARRAY_SIZE(t8103_ans_regs); i++)
		fake_ans[t8103_ans_regs[i] / sizeof(u32)] = reset_defaults[i];

	t8103_restore_ans_fabric(s, t);
	KUNIT_EXPECT_FALSE(test, t->ans_saved_valid);
	KUNIT_EXPECT_EQ(test, t->ans_wake_err, 0);
	KUNIT_EXPECT_EQ(test, ctx.calls, 2U);
	KUNIT_EXPECT_EQ(test, ctx.saved[0], 0x1000230fU & ~PS_AUTO_ENABLE);
	KUNIT_EXPECT_EQ(test, ctx.saved[1], 0x1000230fU);
	KUNIT_EXPECT_EQ(test, fake_ps[T8103_PS_ANS2 / sizeof(u32)], 0x1000230fU);
	for (i = 0; i < ARRAY_SIZE(t8103_ans_regs); i++)
		KUNIT_EXPECT_EQ(test, fake_ans[t8103_ans_regs[i] / sizeof(u32)], pre_sleep[i]);

	/* 4. Failed ps_ans2 raise fails closed without writing ans_fabric. */
	ctx.calls = 0;
	ctx.ret = -ETIMEDOUT;
	t8103_save_ans_fabric(s, t);
	for (i = 0; i < ARRAY_SIZE(t8103_ans_regs); i++)
		fake_ans[t8103_ans_regs[i] / sizeof(u32)] = reset_defaults[i];

	t8103_restore_ans_fabric(s, t);
	KUNIT_EXPECT_EQ(test, t->ans_wake_err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, ctx.calls, 1U);
	KUNIT_EXPECT_EQ(test, fake_ans[0x38 / sizeof(u32)], 0x0000ffffU);

	/* 5. Restore without a fresh save does not touch ps_ans2 or ans_fabric. */
	ctx.calls = 0;
	ctx.ret = 0;
	t8103_restore_ans_fabric(s, t);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);
	KUNIT_EXPECT_EQ(test, fake_ans[0x38 / sizeof(u32)], 0x0000ffffU);
}

struct t6020_ans_ps_test_ctx {
	u32 saved[4];
	unsigned int calls;
	int ret;
};

static int t6020_test_ans_ps_restore(void __iomem *reg, u32 saved)
{
	struct t6020_ans_ps_test_ctx *ctx = kunit_get_current_test()->priv;

	if (ctx->calls < ARRAY_SIZE(ctx->saved))
		ctx->saved[ctx->calls] = saved;
	ctx->calls++;
	return ctx->ret;
}

static void t6020_test_ans_reset(void *unused)
{
	memset(&t6020_ans, 0, sizeof(t6020_ans));
}

/* ANS's bridge settings survive a sleep that resets them, and nothing is touched otherwise. */
static void apple_sleep_test_t6020_ans(struct kunit *test)
{
	struct t6020_ans_ps_test_ctx ctx = {};
	u32 *regs, word = 0x1000030f;
	void __iomem *ps = (void __iomem *)&word;
	unsigned int i;

	regs = kunit_kzalloc(test, 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, t6020_test_ans_reset, NULL), 0);
	t6020_test_ans_reset(NULL);
	test->priv = &ctx;
	kunit_activate_static_stub(test, t6020_ans_ps_restore, t6020_test_ans_ps_restore);

	/* Not mapped, then a domain that is off: nothing saved, nothing raised. */
	t6020_ans_save(ps);
	KUNIT_EXPECT_FALSE(test, t6020_ans.valid);
	t6020_ans.axi2af = (void __iomem *)regs;
	word = 0x300;
	t6020_ans_save(ps);
	KUNIT_EXPECT_FALSE(test, t6020_ans.valid);
	t6020_ans_restore(ps);
	KUNIT_EXPECT_EQ(test, ctx.calls, 0U);

	/* Gated by itself: held on for the reads and the writes, AUTO_ENABLE back after each. */
	word = 0x1000030f;
	for (i = 0; i < ARRAY_SIZE(t6020_ans_regs); i++)
		regs[t6020_ans_regs[i] / 4] = 0x100 + i;
	t6020_ans_save(ps);
	KUNIT_EXPECT_TRUE(test, t6020_ans.valid);
	memset(regs, 0xff, 0x1000);
	t6020_ans_restore(ps);
	for (i = 0; i < ARRAY_SIZE(t6020_ans_regs); i++)
		KUNIT_EXPECT_EQ(test, regs[t6020_ans_regs[i] / 4], 0x100 + i);
	KUNIT_EXPECT_EQ(test, regs[0x4 / 4], U32_MAX);
	KUNIT_ASSERT_EQ(test, ctx.calls, 4U);
	KUNIT_EXPECT_EQ(test, ctx.saved[0], 0x30fU);
	KUNIT_EXPECT_EQ(test, ctx.saved[1], 0x1000030fU);
	KUNIT_EXPECT_EQ(test, ctx.saved[2], 0x30fU);
	KUNIT_EXPECT_EQ(test, ctx.saved[3], 0x1000030fU);

	/* A second restore without a save does nothing. */
	t6020_ans_restore(ps);
	KUNIT_EXPECT_EQ(test, ctx.calls, 4U);

	/* A domain that doesn't come on at the wake: reported, and its bridge left alone. */
	t6020_ans_save(ps);
	KUNIT_EXPECT_TRUE(test, t6020_ans.valid);
	memset(regs, 0xff, 0x1000);
	ctx.ret = -ETIMEDOUT;
	t6020_ans_restore(ps);
	KUNIT_EXPECT_EQ(test, t6020_ans.err, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, regs[0], U32_MAX);

	/* Nor at the save: nothing to put back. */
	t6020_ans_save(ps);
	KUNIT_EXPECT_FALSE(test, t6020_ans.valid);
}

static int apple_sleep_test_smc_checked(void *data)
{
	unsigned int *calls = data;

	(*calls)++;
	return 0;
}

static void apple_sleep_test_t6031_ane(struct kunit *test)
{
	static const struct apple_sleep_smc_saved_ops smc = {
		.check = apple_sleep_test_smc_checked,
	};
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	unsigned int flags, calls = 0;
	void __iomem *sys;
	bool owned;
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	s->soc = &t6031_sleep_soc;
	s->region = kunit_kzalloc(test, sizeof(*s->region), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->region);
	s->region->base[T6031_PS0] = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->region->base[T6031_PS0]);
	s->region->base[T6031_PS1] = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->region->base[T6031_PS1]);
	sys = s->region->base[T6031_PS0] + 0x520;

	for (i = 0; i < 256; i++) {
		u32 v = 0x0f000300 | i;

		KUNIT_EXPECT_EQ(test, t6031_ane_settled(v), !i || i == 0xff);
		KUNIT_EXPECT_FALSE(test, t6031_ane_settled(v | PS_BUSY));
		KUNIT_EXPECT_FALSE(test, t6031_ane_settled(v | PS_AUTO_ENABLE));
		KUNIT_EXPECT_FALSE(test, t6031_ane_settled(v | PS_UNLATCH));
		KUNIT_EXPECT_FALSE(test, t6031_ane_settled(v | PS_DEV_DISABLE));
		KUNIT_EXPECT_FALSE(test, t6031_ane_settled(v | PS_RESET));
	}

	/* Refuse before starting the attempt, without writing the shared word. */
	s->gp_pcie_undescribed = true;
	writel(0x0f000b00, sys);
	KUNIT_EXPECT_EQ(test, s->soc->ops->begin(s), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, s->region->attempt_active);
	KUNIT_EXPECT_EQ(test, readl(sys), 0x0f000b00U);
	/* The same offset in PS1 belongs to the display. */
	writel(0x0f000b00, s->region->base[T6031_PS1] + 0x520);
	writel(0x0f0003ff, sys);
	KUNIT_EXPECT_EQ(test, t6031_ane_check(s, false), 0);

	/* Exercise the registered callback with its other prerequisites met. */
	KUNIT_ASSERT_NOT_NULL(test, s->soc->ops->final_check);
	s->smc.held = true;
	s->smc.saved_ops = &smc;
	s->smc.data = &calls;
	flags = lock_system_sleep();
	owned = t6031.pcie_host_owned;
	t6031.pcie_host_owned = true;

	/* A good initial sample cannot authorize a later failed transition. */
	writel(0x0f000b4f, sys);
	KUNIT_EXPECT_EQ(test, s->soc->ops->final_check(s), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, calls, 0U);
	KUNIT_EXPECT_EQ(test, readl(sys), 0x0f000b4fU);
	writel(0x0f000300, sys);
	KUNIT_EXPECT_EQ(test, s->soc->ops->final_check(s), 0);
	KUNIT_EXPECT_EQ(test, calls, 1U);

	s->untested = true;
	s->dry_run = true;
	writel(0x0f000b00, sys);
	KUNIT_EXPECT_EQ(test, t6031_ane_check(s, false), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, s->soc->ops->final_check(s), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, calls, 1U);
	KUNIT_EXPECT_EQ(test, readl(sys), 0x0f000b00U);
	t6031.pcie_host_owned = owned;
	unlock_system_sleep(flags);
}

static void apple_sleep_test_t8103_pmp_stopped(struct kunit *test)
{
	struct apple_sleep_coproc pmp = { .stopped = true };
	u32 *asc;

	KUNIT_EXPECT_FALSE(test, t8103_pmp_stopped(&pmp));
	asc = kunit_kzalloc(test, T8103_ASC_CPU_CONTROL + sizeof(*asc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, asc);
	pmp.asc = (void __iomem __force *)asc;
	KUNIT_EXPECT_TRUE(test, t8103_pmp_stopped(&pmp));
	asc[T8103_ASC_CPU_CONTROL / sizeof(*asc)] = T8103_ASC_CPU_RUN;
	KUNIT_EXPECT_FALSE(test, t8103_pmp_stopped(&pmp));
	asc[T8103_ASC_CPU_CONTROL / sizeof(*asc)] = 0;
	pmp.stop_ret = -ETIMEDOUT;
	KUNIT_EXPECT_FALSE(test, t8103_pmp_stopped(&pmp));
	pmp.stop_ret = 0;
	pmp.stopped = false;
	KUNIT_EXPECT_FALSE(test, t8103_pmp_stopped(&pmp));
}

static void apple_sleep_test_t8103_slp_ddr_policy(struct kunit *test)
{
	/* Boards without a bound AOP (e.g. J274 Mac mini) keep DRAM powered. */
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(false, false, 0, false, false));
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(false, true, 7, false, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(false, true, 7, true, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(false, true, 7, false, true));

	/* Unbound PMP keeps DRAM powered unless crashed or deep_once. */
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(true, false, 0, false, false));
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(true, false, 7, false, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(true, false, 0, true, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(true, false, 0, false, true));

	/* Bound AOP + PMP drops SLP_DDR only when PMP commit stop succeeded. */
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(true, true, 0, false, false));
	KUNIT_EXPECT_TRUE(test, t8103_should_keep_ddr(true, true, 3, false, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(true, true, 7, false, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(true, true, 0, true, false));
	KUNIT_EXPECT_FALSE(test, t8103_should_keep_ddr(true, true, 0, false, true));
}

static void apple_sleep_test_t6050_cluster_eligibility(struct kunit *test)
{
	struct t6050_cluster_rt pacc = {
		.hw = &t6050_dyn_clusters[1],
		.state = T6050_CLUSTER_ON,
		.ready = true,
	};
	struct t6050_cluster_rt macc1 = {
		.hw = &t6050_dyn_clusters[0],
		.state = T6050_CLUSTER_ON,
		.ready = true,
	};
	struct cpumask online, parked, off, penned, to_stop;

	cpumask_clear(&pacc.cpus);
	cpumask_clear(&macc1.cpus);
	cpumask_clear(&online);
	cpumask_clear(&parked);
	cpumask_clear(&off);
	cpumask_clear(&penned);

	/* Empty cpumask or !ready is rejected. */
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_NOT_READY);

	cpumask_set_cpu(0, &pacc.cpus);
	cpumask_set_cpu(0, &macc1.cpus);
	cpumask_set_cpu(0, &parked);

	pacc.ready = false;
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_NOT_READY);
	pacc.ready = true;

	/* Global disable and faulted gates. */
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, false, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_DISABLED);
	pacc.state = T6050_CLUSTER_FAULTED;
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_FAULTED);
	pacc.state = T6050_CLUSTER_ON;

	/* Already-off and suspend gates. */
	pacc.state = T6050_CLUSTER_OFF;
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_ALREADY_OFF);
	pacc.state = T6050_CLUSTER_ON;

	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, true, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_SUSPENDING);

	/* ANE blocks PACC (ane_guarded) but does not block MACC1. */
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, true, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_ANE_ACTIVE);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&macc1, true, false, true, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_OK);
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &to_stop));

	/* PMP readiness gate. */
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, false,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_PMP_NOT_READY);

	/* Online, penned, and untracked CPU gates. */
	cpumask_set_cpu(0, &online);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_CPUS_ONLINE);
	cpumask_clear(&online);

	cpumask_set_cpu(0, &penned);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_CPUS_PENNED);
	cpumask_clear(&penned);

	cpumask_clear(&parked);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_CPUS_UNTRACKED);

	/* All cluster CPUs parked -> OK, to_stop includes CPU 0. */
	cpumask_set_cpu(0, &parked);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_OK);
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &to_stop));

	/*
	 * All cluster CPUs already in spin_table_cpus_off with none parked ->
	 * rejected: T6050 requires at least one core to enter deep-WFI since
	 * cluster power-on before dropping cluster PS.
	 */
	cpumask_clear(&parked);
	cpumask_set_cpu(0, &off);
	KUNIT_EXPECT_EQ(test,
			t6050_cluster_can_power_off(&pacc, true, false, false, true,
						    &online, &parked, &off, &penned, &to_stop),
			T6050_CLPD_NO_CORES_TO_STOP);
	KUNIT_EXPECT_TRUE(test, cpumask_empty(&to_stop));

	/* Partial cluster re-offline: one parked, one already off -> stop only parked. */
	if (nr_cpu_ids >= 2) {
		cpumask_set_cpu(1, &pacc.cpus);
		cpumask_clear(&parked);
		cpumask_clear(&off);
		cpumask_set_cpu(0, &parked);
		cpumask_set_cpu(1, &off);
		KUNIT_EXPECT_EQ(test,
				t6050_cluster_can_power_off(&pacc, true, false, false, true,
							    &online, &parked, &off, &penned,
							    &to_stop),
				T6050_CLPD_OK);
		KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &to_stop));
		KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(1, &to_stop));
	}
}

static void apple_sleep_test_t6050_cluster_dvfs(struct kunit *test)
{
	struct t6050_cluster_rt cl = { .hw = &t6050_dyn_clusters[1] };
	void __iomem *dvfs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	u64 val;

	KUNIT_ASSERT_NOT_NULL(test, dvfs);
	cl.acc_dvfs = dvfs;

	/* Quiesce lowers PS1 from 10 to 2 with SET and sets APSC_OFF. */
	writeq(FIELD_PREP(T6050_ACC_DVFS_PS1, 10), dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, t6050_cluster_dvfs_quiesce(&cl), 0);
	val = readq(dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1, val),
			(u64)T6050_ACC_DVFS_QUIESCE_PS);
	KUNIT_EXPECT_TRUE(test, !!(val & T6050_ACC_DVFS_SET));
	KUNIT_EXPECT_TRUE(test, !!(val & T6050_ACC_DVFS_APSC_OFF));

	/* Resume clears APSC_OFF and restores saved P-state (10). */
	KUNIT_EXPECT_EQ(test, t6050_cluster_dvfs_resume(&cl), 0);
	val = readq(dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_FALSE(test, !!(val & T6050_ACC_DVFS_APSC_OFF));
	KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1, val), 10ULL);

	/* After a power-off reset (PS1 == 0), resume restores the saved P-state (10). */
	writeq(0, dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, t6050_cluster_dvfs_resume(&cl), 0);
	val = readq(dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1, val), 10ULL);
	KUNIT_EXPECT_TRUE(test, !!(val & T6050_ACC_DVFS_SET));

	/* Without a saved P-state, resume falls back to T6050_ACC_DVFS_QUIESCE_PS. */
	cl.saved_dvfs_ps = 0;
	writeq(0, dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, t6050_cluster_dvfs_resume(&cl), 0);
	val = readq(dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1, val),
			(u64)T6050_ACC_DVFS_QUIESCE_PS);
	KUNIT_EXPECT_TRUE(test, !!(val & T6050_ACC_DVFS_SET));
}

static void apple_sleep_test_t6050_cluster_cpm_boot(struct kunit *test)
{
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep_region_state *r;
	static u64 boot_ops[] = {
		0, 0x40f8, 1,
		1, 0x40f8, 1,
		1, 0x4100, 0x55aa,
		2, 0x40f8, 1,
		2, 0x4108, 0x1234,
	};
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	s->region = r;
	for (i = 0; i < 3; i++) {
		r->cpm[i] = (void __iomem *)kunit_kzalloc(test, 0x5000, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, r->cpm[i]);
	}
	r->cpm_boot = boot_ops;
	r->ncpm_boot = ARRAY_SIZE(boot_ops) / 3;

	/* Replaying cluster 2 writes only cluster 2 registers. */
	t6050_replay_cpm_boot(s, 2);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[0] + 0x40f8), 0ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[1] + 0x40f8), 0ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[1] + 0x4100), 0ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[2] + 0x40f8), 1ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[2] + 0x4108), 0x1234ULL);

	/* Replaying cluster 1 writes only cluster 1 registers. */
	t6050_replay_cpm_boot(s, 1);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[0] + 0x40f8), 0ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[1] + 0x40f8), 1ULL);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[1] + 0x4100), 0x55aaULL);
}

static void apple_sleep_test_t6050_cluster_hw_cycle(struct kunit *test)
{
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep_region_state *r;
	void __iomem *ptd_buf;
	static u64 boot_ops[] = {
		1, 0x40f8, 1,
		2, 0x40f8, 1,
	};
	unsigned int idx;

	KUNIT_ASSERT_NOT_NULL(test, s);
	r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	s->soc = &t6050_j716c_sleep_soc;
	s->region = r;
	s->cluster = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	s->pwrgate = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	ptd_buf = (void __iomem *)kunit_kzalloc(test, 0x10100, GFP_KERNEL);
	r->base[T6050_PS1] = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->cluster);
	KUNIT_ASSERT_NOT_NULL(test, s->pwrgate);
	KUNIT_ASSERT_NOT_NULL(test, ptd_buf);
	KUNIT_ASSERT_NOT_NULL(test, r->base[T6050_PS1]);
	s->ptd = ptd_buf;

	r->ptd_valid = true;
	r->ptd_req = 1;
	r->ptd_bit[0] = 12;
	r->ptd_bit[1] = 13;
	r->ptd_bit[2] = 14;
	r->ptd_bit[3] = 36;
	r->ane_present = true;
	r->ane_sys_word = SLEEP_REGION_WORD(T6050_PS1, 0x3a8);
	r->cpm_boot = boot_ops;
	r->ncpm_boot = ARRAY_SIZE(boot_ops) / 3;

	for (idx = 0; idx < T6050_DYN_CLUSTERS_MAX; idx++) {
		struct t6050_cluster_rt *cl = &r->dyn_cluster[idx];
		const struct t6050_cluster_hw *hw = &t6050_dyn_clusters[idx];

		cl->hw = hw;
		cl->state = T6050_CLUSTER_ON;
		cl->ready = true;
		cl->acc_dvfs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
		r->cpm[hw->cluster] = (void __iomem *)kunit_kzalloc(test, 0x5000, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, cl->acc_dvfs);
		KUNIT_ASSERT_NOT_NULL(test, r->cpm[hw->cluster]);
	}

	/* ANE active (MMIO or genpd notifier) skips PACC power-off with -EAGAIN. */
	writel(FIELD_PREP(PS_TARGET, 0xf) | FIELD_PREP(PS_ACTUAL, 0xf),
	       r->base[T6050_PS1] + 0x3a8);
	writeq(BIT_ULL(12) | BIT_ULL(13) | BIT_ULL(14), s->ptd + M5_PTD_READ(r->ptd_req));
	writel(CLUSTER_ON, s->cluster + t6050_dyn_clusters[1].ps_offset);
	writeq(FIELD_PREP(T6050_ACC_DVFS_PS1, 6),
	       r->dyn_cluster[1].acc_dvfs + T6050_ACC_DVFS_CMD);
	KUNIT_EXPECT_EQ(test, t6050_cluster_power_off_hw(s, &r->dyn_cluster[1]), -EAGAIN);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].state, T6050_CLUSTER_ON);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].skipped_ane, 1ULL);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].power_off_errors, 0ULL);
	KUNIT_EXPECT_FALSE(test,
			   !!(readq(r->dyn_cluster[1].acc_dvfs + T6050_ACC_DVFS_CMD) &
			      T6050_ACC_DVFS_APSC_OFF));
	KUNIT_EXPECT_EQ(test, readl(s->cluster + t6050_dyn_clusters[1].ps_offset),
			(u32)CLUSTER_ON);

	/* ane_genpd_on also blocks PACC power-off even before MMIO rises. */
	writel(0, r->base[T6050_PS1] + 0x3a8);
	r->ane_genpd_on = true;
	KUNIT_EXPECT_EQ(test, t6050_cluster_power_off_hw(s, &r->dyn_cluster[1]), -EAGAIN);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].skipped_ane, 2ULL);
	r->ane_genpd_on = false;

	/* Clear ANE active and test full off + on cycle on both MACC1 and PACC. */
	for (idx = 0; idx < T6050_DYN_CLUSTERS_MAX; idx++) {
		struct t6050_cluster_rt *cl = &r->dyn_cluster[idx];
		const struct t6050_cluster_hw *hw = cl->hw;
		u64 ptd_init = BIT_ULL(12) | BIT_ULL(13) | BIT_ULL(14);
		u64 ptd_bit = BIT_ULL(r->ptd_bit[hw->cluster]);

		/* Initial ON state */
		writeq(FIELD_PREP(T6050_ACC_DVFS_PS1, 8), cl->acc_dvfs + T6050_ACC_DVFS_CMD);
		writeq(ptd_init, s->ptd + M5_PTD_READ(r->ptd_req));
		writeq(ptd_init, s->ptd + M5_PTD_WRITE(r->ptd_req));
		writel(0x42, s->pwrgate + hw->pwrgate_offset);
		writel(CLUSTER_ON, s->cluster + hw->ps_offset);
		writel(hw->seq_off_done, s->cluster + hw->seq_offset);

		KUNIT_EXPECT_EQ(test, t6050_cluster_power_off_hw(s, cl), 0);
		KUNIT_EXPECT_EQ(test, cl->state, T6050_CLUSTER_OFF);
		KUNIT_EXPECT_EQ(test, cl->power_off_count, 1ULL);
		KUNIT_EXPECT_EQ(test, readq(s->ptd + M5_PTD_WRITE(r->ptd_req)),
				ptd_init & ~ptd_bit);
		KUNIT_EXPECT_EQ(test, readl(s->pwrgate + hw->pwrgate_offset),
				0x42U | PWRGATE_ON);
		KUNIT_EXPECT_EQ(test, readl(s->cluster + hw->ps_offset) & CLUSTER_ON, 0U);
		KUNIT_EXPECT_TRUE(test, !!(readq(cl->acc_dvfs + T6050_ACC_DVFS_CMD) &
					   T6050_ACC_DVFS_APSC_OFF));

		/* Simulate hardware reset on power-on: CPM cleared, DVFS PS1=0, seq=0x100. */
		writeq(0, r->cpm[hw->cluster] + 0x40f8);
		writeq(0, cl->acc_dvfs + T6050_ACC_DVFS_CMD);
		writeq(ptd_init & ~ptd_bit, s->ptd + M5_PTD_READ(r->ptd_req));
		writel(hw->seq_on_done, s->cluster + hw->seq_offset);

		KUNIT_EXPECT_EQ(test, t6050_cluster_power_on_hw(s, cl), 0);
		KUNIT_EXPECT_EQ(test, cl->state, T6050_CLUSTER_ON);
		KUNIT_EXPECT_EQ(test, cl->power_on_count, 1ULL);
		KUNIT_EXPECT_EQ(test, readl(s->cluster + hw->ps_offset) & CLUSTER_ON,
				(u32)CLUSTER_ON);
		KUNIT_EXPECT_EQ(test, readq(r->cpm[hw->cluster] + 0x40f8), 1ULL);
		KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1,
						readq(cl->acc_dvfs + T6050_ACC_DVFS_CMD)),
				8ULL);
		KUNIT_EXPECT_EQ(test, readq(s->ptd + M5_PTD_WRITE(r->ptd_req)), ptd_init);
		KUNIT_EXPECT_FALSE(test, cl->cores_stopped_since_on);
	}

	/*
	 * Power-on failure after writing CLUSTER_ON must mark the cluster
	 * FAULTED rather than leaving it OFF.
	 */
	{
		struct t6050_cluster_rt *cl = &r->dyn_cluster[1];
		const struct t6050_cluster_hw *hw = cl->hw;

		cl->state = T6050_CLUSTER_OFF;
		cl->cores_stopped_since_on = true;
		writel(0, s->cluster + hw->ps_offset);
		writel(hw->seq_on_done, s->cluster + hw->seq_offset);
		r->ptd_valid = false;
		KUNIT_EXPECT_EQ(test, t6050_cluster_power_on_hw(s, cl), -ENODEV);
		KUNIT_EXPECT_EQ(test, cl->state, T6050_CLUSTER_FAULTED);
		KUNIT_EXPECT_FALSE(test, cl->cores_stopped_since_on);
		KUNIT_EXPECT_EQ(test, readl(s->cluster + hw->ps_offset) & CLUSTER_ON,
				(u32)CLUSTER_ON);
		r->ptd_valid = true;
	}
}

static void apple_sleep_test_t6050_cluster_s2r_hibernation(struct kunit *test)
{
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep_region_state *r;
	struct cpumask cl_cpus, dyn_off, release, tracked_off;
	static u64 boot_ops[] = {
		2, 0x40f8, 1,
	};
	void __iomem *ptd_buf;

	KUNIT_ASSERT_NOT_NULL(test, s);
	r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	s->soc = &t6050_j716c_sleep_soc;
	s->region = r;
	s->cluster = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	ptd_buf = (void __iomem *)kunit_kzalloc(test, 0x10100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->cluster);
	KUNIT_ASSERT_NOT_NULL(test, ptd_buf);
	s->ptd = ptd_buf;

	r->ptd_valid = true;
	r->ptd_req = 1;
	r->ptd_bit[1] = 13;
	r->ptd_bit[2] = 14;
	r->cpm_boot = boot_ops;
	r->ncpm_boot = ARRAY_SIZE(boot_ops) / 3;
	r->cpm[2] = (void __iomem *)kunit_kzalloc(test, 0x5000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->cpm[2]);
	r->dyn_cluster[0].hw = &t6050_dyn_clusters[0];
	r->dyn_cluster[1].hw = &t6050_dyn_clusters[1];
	r->dyn_cluster[1].acc_dvfs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->dyn_cluster[1].acc_dvfs);
	r->dyn_cluster[1].saved_dvfs_ps = 7;

	/* S2R admission: tracked-off CPU allowed iff dynamically offlined. */
	KUNIT_EXPECT_TRUE(test, t6050_early_cpu_allowed(false, false));
	KUNIT_EXPECT_FALSE(test, t6050_early_cpu_allowed(true, false));
	KUNIT_EXPECT_TRUE(test, t6050_early_cpu_allowed(true, true));

	/*
	 * S2R early CPU check: ON cluster with all CPUs in dyn_cpus_off is
	 * refused only when no cores entered deep-WFI since last power-on.
	 */
	{
		struct t6050_cluster_rt *pacc = &r->dyn_cluster[1];
		struct apple_sleep_soc fake_soc = t6050_j716c_sleep_soc;

		fake_soc.clusters_down_first = false;
		s->soc = &fake_soc;
		cpumask_clear(&pacc->cpus);
		cpumask_set_cpu(0, &pacc->cpus);
		cpumask_clear(&r->dyn_cpus_off);
		cpumask_set_cpu(0, &r->dyn_cpus_off);
		pacc->state = T6050_CLUSTER_ON;
		pacc->cores_stopped_since_on = false;
		KUNIT_EXPECT_EQ(test, t6050_check_early_cpus(s), -EBUSY);

		pacc->cores_stopped_since_on = true;
		KUNIT_EXPECT_EQ(test, t6050_check_early_cpus(s), 0);

		pacc->state = T6050_CLUSTER_FAULTED;
		KUNIT_EXPECT_EQ(test, t6050_check_early_cpus(s), -EIO);

		pacc->state = T6050_CLUSTER_ON;
		pacc->cores_stopped_since_on = false;
		cpumask_clear(&pacc->cpus);
		s->soc = &t6050_j716c_sleep_soc;
	}

	/* S2R early cluster plan: off cluster releases 0; on cluster skips dyn_off CPUs. */
	cpumask_clear(&cl_cpus);
	cpumask_clear(&dyn_off);
	cpumask_clear(&release);
	cpumask_set_cpu(0, &cl_cpus);
	KUNIT_EXPECT_EQ(test, t6050_early_plan_cluster(true, &cl_cpus, &dyn_off, &release), 0U);
	KUNIT_EXPECT_TRUE(test, cpumask_empty(&release));

	KUNIT_EXPECT_EQ(test, t6050_early_plan_cluster(false, &cl_cpus, &dyn_off, &release), 1U);
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &release));

	if (nr_cpu_ids >= 2) {
		cpumask_set_cpu(1, &cl_cpus);
		cpumask_set_cpu(1, &dyn_off);
		cpumask_clear(&release);
		KUNIT_EXPECT_EQ(test,
				t6050_early_plan_cluster(false, &cl_cpus, &dyn_off, &release), 1U);
		KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &release));
		KUNIT_EXPECT_FALSE(test, cpumask_test_cpu(1, &release));
	}

	/* s2idle resume: OFF cluster stays OFF; ON cluster preserves cores_stopped_since_on. */
	r->dyn_cluster[0].state = T6050_CLUSTER_ON;
	r->dyn_cluster[0].cores_stopped_since_on = true;
	writel(CLUSTER_ON, s->cluster + t6050_dyn_clusters[0].ps_offset);
	r->dyn_cluster[1].state = T6050_CLUSTER_OFF;
	cpumask_clear(&r->dyn_cpus_off);
	cpumask_set_cpu(0, &r->dyn_cpus_off);
	cpumask_clear(&tracked_off);
	cpumask_set_cpu(0, &tracked_off);
	writel(0, s->cluster + t6050_dyn_clusters[1].ps_offset);
	writeq(BIT_ULL(12) | BIT_ULL(13), s->ptd + M5_PTD_READ(r->ptd_req));

	t6050_cluster_sync_after_restore(s, &tracked_off, false);
	KUNIT_EXPECT_TRUE(test, r->dyn_cluster[0].cores_stopped_since_on);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].state, T6050_CLUSTER_OFF);
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &r->dyn_cpus_off));

	/*
	 * Deep S2R early finish sync (before dpm_resume_early / dark-wake
	 * re-entry): cluster PS == 0xf resynchronizes OFF -> ON, replays CPM
	 * boot and DVFS, updates PTD, clears cores_stopped_since_on on all
	 * woken clusters, and keeps dyn_cpus_off intact while tracked_off holds.
	 */
	writel(CLUSTER_ON, s->cluster + t6050_dyn_clusters[1].ps_offset);
	writeq(0, r->cpm[2] + 0x40f8);
	writeq(0, r->dyn_cluster[1].acc_dvfs + T6050_ACC_DVFS_CMD);
	t6050_cluster_sync_hw_on(s, true, true);
	KUNIT_EXPECT_FALSE(test, r->dyn_cluster[0].cores_stopped_since_on);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].state, T6050_CLUSTER_ON);
	KUNIT_EXPECT_FALSE(test, r->dyn_cluster[1].cores_stopped_since_on);
	KUNIT_EXPECT_TRUE(test, cpumask_test_cpu(0, &r->dyn_cpus_off));
	KUNIT_EXPECT_EQ(test, readq(r->cpm[2] + 0x40f8), 1ULL);
	KUNIT_EXPECT_EQ(test, FIELD_GET(T6050_ACC_DVFS_PS1,
					readq(r->dyn_cluster[1].acc_dvfs + T6050_ACC_DVFS_CMD)),
			7ULL);
	KUNIT_EXPECT_EQ(test, readq(s->ptd + M5_PTD_WRITE(r->ptd_req)),
			BIT_ULL(12) | BIT_ULL(13) | BIT_ULL(14));

	/*
	 * Cold hibernation restore (PM_POST_HIBERNATION with
	 * pm_hibernate_restored_cold() != 0): cluster PS == 0xf resynchronizes
	 * OFF -> ON, clears cores_stopped_since_on and dyn_cpus_off, and
	 * re-asserts PTD.
	 */
	r->dyn_cluster[0].cores_stopped_since_on = true;
	r->dyn_cluster[1].state = T6050_CLUSTER_OFF;
	writeq(BIT_ULL(12) | BIT_ULL(13), s->ptd + M5_PTD_READ(r->ptd_req));
	writeq(BIT_ULL(12) | BIT_ULL(13), s->ptd + M5_PTD_WRITE(r->ptd_req));
	cpumask_clear(&tracked_off);
	t6050_cluster_sync_after_restore(s, &tracked_off, true);
	KUNIT_EXPECT_FALSE(test, r->dyn_cluster[0].cores_stopped_since_on);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].state, T6050_CLUSTER_ON);
	KUNIT_EXPECT_TRUE(test, cpumask_empty(&r->dyn_cpus_off));
	KUNIT_EXPECT_EQ(test, readq(s->ptd + M5_PTD_WRITE(r->ptd_req)),
			BIT_ULL(12) | BIT_ULL(13) | BIT_ULL(14));
}

static void apple_sleep_test_t6050_cluster_ane_notify(struct kunit *test)
{
	struct apple_sleep *saved = apple_sleep;
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep_region_state *r;
	void __iomem *ptd_buf;
	static u64 boot_ops[] = {
		2, 0x40f8, 1,
	};
	int ret;

	KUNIT_ASSERT_NOT_NULL(test, s);
	r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r);
	s->soc = &t6050_j716c_sleep_soc;
	s->region = r;
	s->cluster = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	s->pwrgate = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	ptd_buf = (void __iomem *)kunit_kzalloc(test, 0x10100, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->cluster);
	KUNIT_ASSERT_NOT_NULL(test, s->pwrgate);
	KUNIT_ASSERT_NOT_NULL(test, ptd_buf);
	s->ptd = ptd_buf;

	spin_lock_init(&r->cluster_lock);
	r->ptd_valid = true;
	r->ptd_req = 1;
	r->ptd_bit[0] = 12;
	r->ptd_bit[1] = 13;
	r->ptd_bit[2] = 14;
	r->cpm_boot = boot_ops;
	r->ncpm_boot = ARRAY_SIZE(boot_ops) / 3;
	r->cpm[2] = (void __iomem *)kunit_kzalloc(test, 0x5000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->cpm[2]);
	r->dyn_cluster[0].hw = &t6050_dyn_clusters[0];
	r->dyn_cluster[1].hw = &t6050_dyn_clusters[1];
	r->dyn_cluster[1].state = T6050_CLUSTER_OFF;
	r->dyn_cluster[1].ready = true;
	r->dyn_cluster[1].acc_dvfs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->dyn_cluster[1].acc_dvfs);
	r->ane_present = true;

	/* GENPD_NOTIFY_PRE_ON wakes OFF PACC before ANE powers on. */
	writel(t6050_dyn_clusters[1].seq_on_done,
	       s->cluster + t6050_dyn_clusters[1].seq_offset);
	writeq(BIT_ULL(12) | BIT_ULL(13), s->ptd + M5_PTD_READ(r->ptd_req));
	apple_sleep = s;
	ret = t6050_ane_genpd_notify(&r->ane_nb, GENPD_NOTIFY_PRE_ON, NULL);
	KUNIT_EXPECT_EQ(test, ret, NOTIFY_OK);
	KUNIT_EXPECT_TRUE(test, r->ane_genpd_on);
	KUNIT_EXPECT_EQ(test, r->dyn_cluster[1].state, T6050_CLUSTER_ON);
	KUNIT_EXPECT_EQ(test, readq(r->cpm[2] + 0x40f8), 1ULL);
	KUNIT_EXPECT_EQ(test, readq(s->ptd + M5_PTD_WRITE(r->ptd_req)),
			BIT_ULL(12) | BIT_ULL(13) | BIT_ULL(14));

	/* GENPD_NOTIFY_OFF clears ane_genpd_on cleanly. */
	ret = t6050_ane_genpd_notify(&r->ane_nb, GENPD_NOTIFY_OFF, NULL);
	KUNIT_EXPECT_EQ(test, ret, NOTIFY_OK);
	KUNIT_EXPECT_FALSE(test, r->ane_genpd_on);

	/* Faulted PACC refuses ANE GENPD_NOTIFY_PRE_ON with -EIO. */
	r->dyn_cluster[1].state = T6050_CLUSTER_FAULTED;
	ret = t6050_ane_genpd_notify(&r->ane_nb, GENPD_NOTIFY_PRE_ON, NULL);
	KUNIT_EXPECT_EQ(test, notifier_to_errno(ret), -EIO);
	KUNIT_EXPECT_FALSE(test, r->ane_genpd_on);

	apple_sleep = saved;
}

struct apple_sleep_engine_reset_test_ctx {
	u32 *regs;
	unsigned int nregs;
	unsigned int polls;
	unsigned int fail_poll;
	struct {
		unsigned int idx;
		u32 written;
		u32 actual;
	} log[16];
};

static int apple_sleep_test_engine_reset_wait(void __iomem *reg, u32 actual)
{
	struct apple_sleep_engine_reset_test_ctx *ctx = kunit_get_current_test()->priv;
	unsigned int idx = (u32 __force *)reg - ctx->regs;
	u32 val = ctx->regs[idx];

	if (ctx->polls < ARRAY_SIZE(ctx->log)) {
		ctx->log[ctx->polls].idx = idx;
		ctx->log[ctx->polls].written = val;
		ctx->log[ctx->polls].actual = actual;
	}
	ctx->polls++;
	if (ctx->polls == ctx->fail_poll)
		return -ETIMEDOUT;

	/* Simulate hardware settling PS_ACTUAL to the requested state. */
	ctx->regs[idx] = (val & ~(PS_ACTUAL | PS_BUSY)) | FIELD_PREP(PS_ACTUAL, actual);
	return 0;
}

static void apple_sleep_test_engine_reset_power(struct kunit *test)
{
	struct apple_sleep_engine_reset_test_ctx ctx = {};
	struct device *dev;
	void __iomem *ps_regs[3];
	u32 fake_ps[3], saved[3];

	dev = kunit_device_register(test, "apple-sleep-engine-reset-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	ps_regs[0] = (void __iomem __force *)&fake_ps[0];
	ps_regs[1] = (void __iomem __force *)&fake_ps[1];
	ps_regs[2] = (void __iomem __force *)&fake_ps[2];
	ctx.regs = fake_ps;
	ctx.nregs = ARRAY_SIZE(fake_ps);
	test->priv = &ctx;

	kunit_activate_static_stub(test, sleep_engine_reset_wait,
				   apple_sleep_test_engine_reset_wait);

	/*
	 * 1. Single auto-clock-gated domain (J313 ps_sio_cpu = 0x1400024f):
	 *    must clear PS_AUTO_ENABLE and reach PS_ACTUAL == 0xf before
	 *    PS_ENGINE_RESET_4, and keep PS_AUTO_ENABLE clear until
	 *    sleep_engine_reset_finish() runs.
	 */
	fake_ps[0] = 0x1400024f;
	KUNIT_ASSERT_EQ(test, sleep_engine_reset_power(dev, ps_regs, saved, 1), 0);
	KUNIT_ASSERT_EQ(test, ctx.polls, 4U);
	KUNIT_EXPECT_EQ(test, ctx.log[0].idx, 0U);
	KUNIT_EXPECT_EQ(test, ctx.log[0].written, 0x0400000fU);
	KUNIT_EXPECT_EQ(test, ctx.log[0].actual, 0xfU);
	KUNIT_EXPECT_EQ(test, ctx.log[1].written, (u32)PS_ENGINE_RESET_4);
	KUNIT_EXPECT_EQ(test, ctx.log[1].actual, 4U);
	KUNIT_EXPECT_EQ(test, ctx.log[2].written, (u32)PS_ENGINE_RESET_0);
	KUNIT_EXPECT_EQ(test, ctx.log[2].actual, 0U);
	KUNIT_EXPECT_EQ(test, ctx.log[3].written, (u32)PS_TARGET);
	KUNIT_EXPECT_EQ(test, ctx.log[3].actual, 0xfU);
	KUNIT_EXPECT_FALSE(test, fake_ps[0] & PS_AUTO_ENABLE);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PS_ACTUAL, fake_ps[0]), 0xfU);

	sleep_engine_reset_finish(ps_regs, saved, 1);
	KUNIT_EXPECT_EQ(test, fake_ps[0], 0x1400000fU);

	/*
	 * 2. Multi-domain leaf-to-root order: pre-ungate walks parents first
	 *    and skips manual active domains, reset walks children first,
	 *    raise and finish walk parents first.
	 */
	ctx.polls = 0;
	ctx.fail_poll = 0;
	fake_ps[0] = 0x000002ff;	/* manual active: skip pre-ungate */
	fake_ps[1] = 0x1f0002ff;	/* auto active: must clear auto-PM */
	fake_ps[2] = 0x1400024f;	/* auto clock-gated: must ungate */
	KUNIT_ASSERT_EQ(test, sleep_engine_reset_power(dev, ps_regs, saved, 3), 0);
	KUNIT_ASSERT_EQ(test, ctx.polls, 11U);
	/* Pre-ungate: idx 2 then idx 1 (idx 0 skipped). */
	KUNIT_EXPECT_EQ(test, ctx.log[0].idx, 2U);
	KUNIT_EXPECT_EQ(test, ctx.log[0].actual, 0xfU);
	KUNIT_EXPECT_EQ(test, ctx.log[1].idx, 1U);
	KUNIT_EXPECT_EQ(test, ctx.log[1].actual, 0xfU);
	/* Reset: idx 0, 1, 2. */
	KUNIT_EXPECT_EQ(test, ctx.log[2].idx, 0U);
	KUNIT_EXPECT_EQ(test, ctx.log[2].written, (u32)PS_ENGINE_RESET_4);
	KUNIT_EXPECT_EQ(test, ctx.log[4].idx, 1U);
	KUNIT_EXPECT_EQ(test, ctx.log[4].written, (u32)PS_ENGINE_RESET_4);
	KUNIT_EXPECT_EQ(test, ctx.log[6].idx, 2U);
	KUNIT_EXPECT_EQ(test, ctx.log[6].written, (u32)PS_ENGINE_RESET_4);
	/* Raise: idx 2, 1, 0 with PS_AUTO_ENABLE still clear. */
	KUNIT_EXPECT_EQ(test, ctx.log[8].idx, 2U);
	KUNIT_EXPECT_EQ(test, ctx.log[9].idx, 1U);
	KUNIT_EXPECT_EQ(test, ctx.log[10].idx, 0U);
	KUNIT_EXPECT_FALSE(test, fake_ps[1] & PS_AUTO_ENABLE);
	KUNIT_EXPECT_FALSE(test, fake_ps[2] & PS_AUTO_ENABLE);

	sleep_engine_reset_finish(ps_regs, saved, 3);
	KUNIT_EXPECT_EQ(test, fake_ps[0], 0x0000000fU);
	KUNIT_EXPECT_EQ(test, fake_ps[1], 0x1f00000fU);
	KUNIT_EXPECT_EQ(test, fake_ps[2], 0x1400000fU);

	/*
	 * 3. Pre-ungate timeout on root (poll 1) rolls back only root and
	 *    leaves untouched children (and their PS_FLAGS) intact.
	 */
	ctx.polls = 0;
	ctx.fail_poll = 1;
	fake_ps[0] = 0x000002ff;
	fake_ps[1] = 0x1f0002ff;
	fake_ps[2] = 0x1400024f;
	KUNIT_EXPECT_EQ(test, sleep_engine_reset_power(dev, ps_regs, saved, 3), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, fake_ps[2], 0x1400000fU);
	KUNIT_EXPECT_EQ(test, fake_ps[1], 0x1f0002ffU);
	KUNIT_EXPECT_EQ(test, fake_ps[0], 0x000002ffU);

	/*
	 * 4. Sparse touched_mask rollback: pre-ungate touches idx 2 and idx 0
	 *    (skipping manual idx 1); reset-4 timeout on idx 0 (poll 3) rolls
	 *    back idx 2 and idx 0 without touching idx 1.
	 */
	ctx.polls = 0;
	ctx.fail_poll = 3;
	fake_ps[0] = 0x1400024f;
	fake_ps[1] = 0x000002ff;
	fake_ps[2] = 0x1400024f;
	KUNIT_EXPECT_EQ(test, sleep_engine_reset_power(dev, ps_regs, saved, 3), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, fake_ps[2], 0x1400000fU);
	KUNIT_EXPECT_EQ(test, fake_ps[1], 0x000002ffU);
	KUNIT_EXPECT_EQ(test, fake_ps[0], 0x1400000fU);

	/*
	 * 5. Domain with PS_BUSY set at PS_ACTUAL == 0xf must not skip
	 *    pre-ungate settling before PS_ENGINE_RESET_4.
	 */
	ctx.polls = 0;
	ctx.fail_poll = 0;
	fake_ps[0] = 0x00000aff;
	KUNIT_ASSERT_EQ(test, sleep_engine_reset_power(dev, ps_regs, saved, 1), 0);
	KUNIT_ASSERT_EQ(test, ctx.polls, 4U);
	KUNIT_EXPECT_EQ(test, ctx.log[0].idx, 0U);
	KUNIT_EXPECT_EQ(test, ctx.log[0].written, 0x0000000fU);
	KUNIT_EXPECT_EQ(test, ctx.log[0].actual, 0xfU);
	KUNIT_EXPECT_EQ(test, ctx.log[1].written, (u32)PS_ENGINE_RESET_4);
	sleep_engine_reset_finish(ps_regs, saved, 1);
	KUNIT_EXPECT_EQ(test, fake_ps[0], 0x0000000fU);
}

static void apple_sleep_test_mbox_lost_veto(struct kunit *test)
{
	struct apple_sleep_test_coproc_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	scoped_guard(mutex, &apple_sleep_coprocs_lock) {
		st->saved_sleep = apple_sleep;
		memcpy(st->saved_coprocs, apple_sleep_coprocs, sizeof(apple_sleep_coprocs));
		memset(apple_sleep_coprocs, 0, sizeof(apple_sleep_coprocs));
		st->sleep.dev = &st->dummy_dev;
		st->sleep.soc = &st->soc;
		apple_sleep = &st->sleep;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_coproc_restore, st), 0);

	WRITE_ONCE(st->sleep.mbox_lost, false);
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());

	WRITE_ONCE(st->sleep.mbox_lost, true);
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_MEM), -ENODEV);
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_TO_IDLE), 0);
}

/* An unbound running must_stop coprocessor vetoes deep sleep before tasks freeze. */
static void apple_sleep_test_unbound_coproc_veto(struct kunit *test)
{
	struct apple_sleep_test_coproc_state *st;
	u32 *ps_regs, *asc_regs;
	u8 *psd_regs;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	ps_regs = kunit_kcalloc(test, 4, sizeof(*ps_regs), GFP_KERNEL);
	asc_regs = kunit_kcalloc(test, (ASC_CPU_CONTROL / sizeof(u32)) + 2,
				 sizeof(*asc_regs), GFP_KERNEL);
	psd_regs = kunit_kzalloc(test, 3 * SLEEP_PSD_STRIDE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	KUNIT_ASSERT_NOT_NULL(test, ps_regs);
	KUNIT_ASSERT_NOT_NULL(test, asc_regs);
	KUNIT_ASSERT_NOT_NULL(test, psd_regs);

	scoped_guard(mutex, &apple_sleep_coprocs_lock) {
		st->saved_sleep = apple_sleep;
		memcpy(st->saved_coprocs, apple_sleep_coprocs, sizeof(apple_sleep_coprocs));
		memset(apple_sleep_coprocs, 0, sizeof(apple_sleep_coprocs));
		st->sleep.dev = &st->dummy_dev;
		st->sleep.soc = &st->soc;
		st->sleep.ps = (void __iomem *)ps_regs;
		st->sleep.psd = (void __iomem *)psd_regs;
		st->sleep.psd_len = 3 * SLEEP_PSD_STRIDE;
		st->sleep.gate_count = 1;
		st->sleep.gate[0] = (struct apple_sleep_gate){
			.name = "dcp",
			.bound = false,
			.disabled = true,
			.must_stop = true,
			.ps = sizeof(u32),
			.psd_start = 1,
			.psd_end = 2,
			.asc = (void __iomem *)asc_regs,
		};
		apple_sleep = &st->sleep;
	}
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_coproc_restore, st), 0);

	/* Start with PSD slots powered off (SLEEP_PSD_OFF). */
	*(u32 *)(psd_regs + 1 * SLEEP_PSD_STRIDE + SLEEP_PSD_STATE) = SLEEP_PSD_OFF;
	*(u32 *)(psd_regs + 2 * SLEEP_PSD_STRIDE + SLEEP_PSD_STATE) = SLEEP_PSD_OFF;

	/* Full power + RUN=1 on an unbound disabled must_stop node vetoes deep sleep. */
	ps_regs[1] = FIELD_PREP(PS_ACTUAL, FIELD_MAX(PS_ACTUAL));
	asc_regs[ASC_CPU_CONTROL / sizeof(u32)] = ASC_CPU_CONTROL_RUN;
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());

	/* Stopped CPU (RUN=0) with PSD slots off does not veto. */
	asc_regs[ASC_CPU_CONTROL / sizeof(u32)] = 0;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());

	/* Below full power with PSD slots off does not veto. */
	asc_regs[ASC_CPU_CONTROL / sizeof(u32)] = ASC_CPU_CONTROL_RUN;
	ps_regs[1] = 0;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());

	/* Active coprocessor-owned PSD slot vetoes even when CPU PS is below full power. */
	*(u32 *)(psd_regs + 1 * SLEEP_PSD_STRIDE + SLEEP_PSD_STATE) = 0;
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());
	KUNIT_EXPECT_TRUE(test, apple_sleep_gate_failed(&st->sleep, true));

	/* Bound driver or non-must_stop coprocessor does not veto. */
	ps_regs[1] = FIELD_PREP(PS_ACTUAL, FIELD_MAX(PS_ACTUAL));
	st->sleep.gate[0].bound = true;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());

	st->sleep.gate[0].bound = false;
	st->sleep.gate[0].must_stop = false;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
}

static bool sleep_test_vetoes;

static bool apple_sleep_test_vetoes(struct device *dev)
{
	return sleep_test_vetoes;
}

/* What both sleep drivers ask: a driver's veto counts while it is bound and says so. */
static void apple_sleep_test_driver_veto(struct kunit *test)
{
	struct device *ctl = kunit_device_register(test, "sleep-test-ctl");
	struct device *dev = kunit_device_register(test, "sleep-test-gpu");

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, ctl);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_FALSE(test, apple_sleep_driver_vetoes_deep(ctl));
	KUNIT_ASSERT_EQ(test, devm_apple_sleep_deep_veto(dev, apple_sleep_test_vetoes), 0);

	sleep_test_vetoes = false;
	KUNIT_EXPECT_FALSE(test, apple_sleep_driver_vetoes_deep(ctl));
	sleep_test_vetoes = true;
	KUNIT_EXPECT_TRUE(test, apple_sleep_driver_vetoes_deep(ctl));

	kunit_device_unregister(test, dev);
	KUNIT_EXPECT_FALSE(test, apple_sleep_driver_vetoes_deep(ctl));
}

static void apple_sleep_test_restore_flag(void *flag)
{
	WRITE_ONCE(*(bool *)flag, false);
}

/* An s2idle starts without the last sleep's cut and takes its own deep request with it. */
static void apple_sleep_test_s2idle_state(struct kunit *test)
{
	static const struct platform_s2idle_ops *const tables[] = {
		&apple_sleep_s2idle_ops, &apple_sleep_s2idle_state_ops,
	};
	int i;

	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_restore_flag,
							&sleep_debug_link_cut), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_restore_flag,
							&sleep_deep_requested), 0);

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		KUNIT_ASSERT_NOT_NULL(test, tables[i]->begin);
		KUNIT_ASSERT_NOT_NULL(test, tables[i]->end);

		WRITE_ONCE(sleep_debug_link_cut, true);
		apple_sleep_lid_at_wake(true);
		KUNIT_EXPECT_EQ(test, tables[i]->begin(), 0);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(sleep_debug_link_cut));
		KUNIT_EXPECT_EQ(test, apple_sleep_lid_closed_at_wake(), -ENODATA);

		WRITE_ONCE(sleep_deep_requested, true);
		tables[i]->end();
		KUNIT_EXPECT_FALSE(test, READ_ONCE(sleep_deep_requested));
	}
}

static void apple_sleep_test_t6040_require_enclave(struct kunit *test)
{
	struct apple_sleep_soc optional_enclave = {};

	KUNIT_EXPECT_TRUE(test, t6040_sleep_soc.require_enclave);
	KUNIT_EXPECT_TRUE(test, sleep_enclave_missing_for(&t6040_sleep_soc, false));
	KUNIT_EXPECT_FALSE(test, sleep_enclave_missing_for(&t6040_sleep_soc, true));
	KUNIT_EXPECT_FALSE(test, sleep_enclave_missing_for(&optional_enclave, false));
	KUNIT_EXPECT_FALSE(test, sleep_enclave_missing_for(&optional_enclave, true));
}

/* The PMU's RTC as the entry reads it. */
struct apple_sleep_test_rtc {
	u8 control, mask;
	u32 compare, counter;
	unsigned int writes;
};

static int apple_sleep_test_rtc_xfer(struct apple_sleep *s, u32 mask, u8 opcode, u16 address,
				     const u8 *wr, u8 *rd, unsigned int len)
{
	struct apple_sleep_test_rtc *rtc = kunit_get_current_test()->priv;
	u8 ticks[8];

	if (wr) {
		rtc->writes++;
		return 0;
	}
	switch (address) {
	case T6050_RTC_CTL:
		*rd = rtc->control;
		return 0;
	case T6050_RTC_MASK:
		*rd = rtc->mask;
		return 0;
	case T6050_RTC_COMPARE:
		put_unaligned_le32(rtc->compare, rd);
		return 0;
	case T6050_RTC_COUNTER:
		put_unaligned_le64((u64)rtc->counter << 16, ticks);
		memcpy(rd, ticks, len);
		return 0;
	}
	return -EINVAL;
}

/* T8142/T8152: only an alarm that is armed and still ahead is armed again after the timer. */
static void apple_sleep_test_t8142_alarm(struct kunit *test)
{
	static const struct {
		const char *name;
		u8 control, mask;
		u32 compare;
		bool ok;
	} cases[] = {
		{ "armed", 0x41, 0, 2000, true },
		{ "cancelled", 0x01, 1, 2000, false },
		{ "disabled, not masked", 0x01, 0, 2000, false },
		{ "enabled, masked", 0x41, 1, 2000, false },
		{ "already passed", 0x41, 0, 1000, false },
	};
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep_soc *soc = kunit_kzalloc(test, sizeof(*soc), GFP_KERNEL);
	struct apple_sleep_test_rtc rtc = { .counter = 1000 };
	void *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	bool saved_ok = t8142_alarm_ok, saved_param = sleep_pmu_alarm;
	u64 saved_counter = t8142_alarm_counter;
	int saved_ret = t8142_post_ret;
	u8 saved_alarm[4];
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, soc);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	memcpy(saved_alarm, t8142_alarm, sizeof(saved_alarm));
	s->soc = soc;
	s->spmi = (void __iomem *)regs;
	writel(M5_SPMI_RX_EMPTY, s->spmi + M5_SPMI_STATUS);
	test->priv = &rtc;
	sleep_pmu_alarm = true;
	kunit_activate_static_stub(test, t8142_pmu, apple_sleep_test_rtc_xfer);

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		rtc.control = cases[i].control;
		rtc.mask = cases[i].mask;
		rtc.compare = cases[i].compare;
		t8142_alarm_prepare(s);
		KUNIT_EXPECT_EQ_MSG(test, t8142_alarm_ok, cases[i].ok, "%s", cases[i].name);
		if (!cases[i].ok) {
			rtc.writes = 0;
			t8142_post_timer(s);
			KUNIT_EXPECT_EQ_MSG(test, rtc.writes, 0U, "%s", cases[i].name);
		}
	}

	kunit_deactivate_static_stub(test, t8142_pmu);
	test->priv = NULL;
	sleep_pmu_alarm = saved_param;
	t8142_alarm_ok = saved_ok;
	t8142_alarm_counter = saved_counter;
	t8142_post_ret = saved_ret;
	memcpy(t8142_alarm, saved_alarm, sizeof(saved_alarm));
}

#if IS_ENABLED(CONFIG_OF_DYNAMIC)
/* A Mac's display in the device tree, and a sleep driver that has probed on it. */
struct apple_sleep_test_mac {
	struct apple_sleep_test_coproc_state st;
	struct apple_sleep_test_cs tree;
	struct apple_sleep_test_cs handoff;
	struct device_node *dcp;
	struct device_node *fb;
	suspend_state_t saved_current;
	suspend_state_t saved_default;
};

static struct apple_sleep_test_mac *sleep_test_mac;

static void apple_sleep_test_display_nodes(struct device_node **dcp, struct device_node **fb)
{
	*dcp = of_node_get(sleep_test_mac->dcp);
	*fb = of_node_get(sleep_test_mac->fb);
}

static void apple_sleep_test_mac_restore(void *data)
{
	struct apple_sleep_test_mac *mac = data;

	mem_sleep_current = mac->saved_current;
	mem_sleep_default = mac->saved_default;
	sleep_test_mac = NULL;
}

enum apple_sleep_test_panel {
	SLEEP_TEST_NO_PANEL,
	SLEEP_TEST_DCP_PANEL,
	SLEEP_TEST_FB_PANEL,
};

/* The coprocessor is disabled, as in the trees whose display is handed over at boot. */
static struct apple_sleep_test_mac *apple_sleep_test_mac_init(struct kunit *test,
							      enum apple_sleep_test_panel panel,
							      bool late_handoff)
{
	static atomic_t instance = ATOMIC_INIT(0);
	struct device_node *box, *panel_np = NULL;
	struct apple_sleep_test_mac *mac;
	struct of_changeset *cs;
	char name[48];
	u32 phandle;
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	mac = kunit_kzalloc(test, sizeof(*mac), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mac);

	cs = &mac->tree.cs;
	of_changeset_init(cs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_cs_release,
							&mac->tree), 0);
	of_changeset_init(&mac->handoff.cs);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_cs_release,
							&mac->handoff), 0);

	id = atomic_inc_return(&instance);
	phandle = 0x7f300000U + id;
	snprintf(name, sizeof(name), "kunit-sleep-mac-%d", id);
	box = apple_sleep_test_node(test, cs, of_root, name);
	mac->fb = apple_sleep_test_node(test, cs, box, "framebuffer@0");
	mac->dcp = apple_sleep_test_node(test, cs, box, "dcp@7f300000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, mac->dcp, "status", "disabled"), 0);
	if (late_handoff)
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, mac->dcp,
								"apple,j613-25g83-profile", 1), 0);
	/* Both kinds of panel node may be disabled themselves. */
	if (panel != SLEEP_TEST_NO_PANEL) {
		panel_np = apple_sleep_test_node(test, cs, panel == SLEEP_TEST_DCP_PANEL ?
						 mac->dcp : box, "panel");
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(cs, panel_np, "status",
								   "disabled"), 0);
	}
	if (panel == SLEEP_TEST_FB_PANEL)
		KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(cs, mac->fb, "panel", phandle), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_apply(cs), 0);
	mac->tree.applied = true;
	if (panel_np)
		panel_np->phandle = phandle;

	mac->saved_current = mem_sleep_current;
	mac->saved_default = mem_sleep_default;
	sleep_test_mac = mac;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_mac_restore,
							mac), 0);
	kunit_activate_static_stub(test, sleep_display_nodes, apple_sleep_test_display_nodes);
	/* What suspend_set_ops() leaves without mem_sleep_default= on the command line */
	mem_sleep_current = PM_SUSPEND_MEM;
	mem_sleep_default = PM_SUSPEND_MAX;

	/* Has .begin stop with -EOPNOTSUPP once it is past the panel, before any hardware */
	mac->st.soc.unavailable_reason = "test profile";
	scoped_guard(mutex, &apple_sleep_coprocs_lock) {
		mac->st.saved_sleep = apple_sleep;
		memcpy(mac->st.saved_coprocs, apple_sleep_coprocs, sizeof(apple_sleep_coprocs));
		memset(apple_sleep_coprocs, 0, sizeof(apple_sleep_coprocs));
		mac->st.sleep.dev = &mac->st.dummy_dev;
		mac->st.sleep.soc = &mac->st.soc;
		apple_sleep = &mac->st.sleep;
	}
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_coproc_restore,
							&mac->st), 0);
	return mac;
}

/* What the display gate does once it has checked the boot loader's handoff. */
static void apple_sleep_test_mac_hand_over(struct kunit *test, struct apple_sleep_test_mac *mac)
{
	KUNIT_ASSERT_EQ(test, of_changeset_update_prop_string(&mac->handoff.cs, mac->dcp, "status",
							      "okay"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_apply(&mac->handoff.cs), 0);
	mac->handoff.applied = true;
}

/* A laptop whose display handoff was refused: s2idle by default, and never a deep sleep. */
static void apple_sleep_test_panel_refused_handoff(struct kunit *test)
{
	struct apple_sleep_test_mac *mac = apple_sleep_test_mac_init(test, SLEEP_TEST_DCP_PANEL,
								     false);
	unsigned int dcp_refs = kref_read(&mac->dcp->kobj.kref);
	unsigned int fb_refs = kref_read(&mac->fb->kobj.kref);

	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_TO_IDLE);
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_MEM), -EBUSY);
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_TO_IDLE), 0);

	/* Asked for on the command line it stays selected, and is still refused. */
	mem_sleep_current = PM_SUSPEND_MEM;
	mem_sleep_default = PM_SUSPEND_MEM;
	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_MEM);
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());

	/* An opt-in on an untested node is the tester's to make. */
	mac->st.sleep.untested = true;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());

	KUNIT_EXPECT_EQ(test, kref_read(&mac->dcp->kobj.kref), dcp_refs);
	KUNIT_EXPECT_EQ(test, kref_read(&mac->fb->kobj.kref), fb_refs);
}

/* The same laptop with its display handed over: a deep sleep by default, and not refused. */
static void apple_sleep_test_panel_handed_over(struct kunit *test)
{
	struct apple_sleep_test_mac *mac = apple_sleep_test_mac_init(test, SLEEP_TEST_DCP_PANEL,
								     false);
	unsigned int refs;

	apple_sleep_test_mac_hand_over(test, mac);
	refs = kref_read(&mac->dcp->kobj.kref);

	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_MEM);
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_MEM), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, kref_read(&mac->dcp->kobj.kref), refs);
}

/* A desktop keeps its internal display coprocessor disabled and has no panel to lose. */
static void apple_sleep_test_panel_desktop(struct kunit *test)
{
	struct apple_sleep_test_mac *mac = apple_sleep_test_mac_init(test, SLEEP_TEST_NO_PANEL,
								     false);

	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_MEM);
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
	KUNIT_EXPECT_EQ(test, apple_sleep_begin(PM_SUSPEND_MEM), -EOPNOTSUPP);

	/* Nor does a tree without the coprocessor say anything about a panel. */
	mac->dcp = NULL;
	mac->fb = NULL;
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
}

/* An iMac's tree has its panel on the boot framebuffer only. */
static void apple_sleep_test_panel_framebuffer(struct kunit *test)
{
	struct apple_sleep_test_mac *mac = apple_sleep_test_mac_init(test, SLEEP_TEST_FB_PANEL,
								     false);

	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());
	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_TO_IDLE);

	apple_sleep_test_mac_hand_over(test, mac);
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
}

/* A handoff that comes after the sleep driver's probe leaves the default to it. */
static void apple_sleep_test_panel_late_handoff(struct kunit *test)
{
	struct apple_sleep_test_mac *mac = apple_sleep_test_mac_init(test, SLEEP_TEST_DCP_PANEL,
								     true);

	apple_sleep_panel_default(mac->st.sleep.dev);
	KUNIT_EXPECT_TRUE(test, mem_sleep_current == PM_SUSPEND_MEM);
	KUNIT_EXPECT_TRUE(test, apple_sleep_deep_vetoed());

	apple_sleep_test_mac_hand_over(test, mac);
	KUNIT_EXPECT_FALSE(test, apple_sleep_deep_vetoed());
}
#endif

static void apple_sleep_test_t6040_gp_port_active(struct kunit *test)
{
	KUNIT_EXPECT_TRUE(test, t6040_gp_port_active(APCIE_PHY_CTRL_CLK0REQ,
						     APCIE_PORT_APPCLK_EN));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_active(0, 0));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_active(APCIE_PHY_CTRL_RESET, 0));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_active(0, APCIE_PORT_APPCLK_EN));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_active(APCIE_PHY_CTRL_CLK0REQ, 0));
	KUNIT_EXPECT_TRUE(test, t6040_gp_port_expect_ready(APCIE_PORT_PERST_OFF));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_expect_ready(0));
	KUNIT_EXPECT_FALSE(test, t6040_gp_port_expect_ready(BIT(16)));
}

struct apple_sleep_test_t8112_acc_state {
	void __iomem *acc[2];
	u64 acc_saved[2][ARRAY_SIZE(t8112_acc_regs)];
	bool acc_saved_valid;
};

static void apple_sleep_test_t8112_acc_cleanup(void *data)
{
	struct apple_sleep_test_t8112_acc_state *st = data;

	memcpy(t8112.acc, st->acc, sizeof(t8112.acc));
	memcpy(t8112.acc_saved, st->acc_saved, sizeof(t8112.acc_saved));
	t8112.acc_saved_valid = st->acc_saved_valid;
}

/*
 * T8112 deep sleep loses bootloader-programmed E/P CPU complex ACC registers
 * (notably P-cluster APSC snooze at +0x000f8 BIT(40), whose loss stalls
 * ps_ane_base at 0x30f while P-CPM power-gates). Verify save/restore skips
 * P-only offsets on E, restores all saved registers on wake, skips any cluster
 * whose wake poll failed, and clears acc_saved_valid after one restore.
 */
static void apple_sleep_test_t8112_acc_restore(struct kunit *test)
{
	struct apple_sleep_test_t8112_acc_state *st;
	struct apple_sleep *s;
	u8 *fake_acc[2];
	unsigned int c, i;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);

	memcpy(st->acc, t8112.acc, sizeof(t8112.acc));
	memcpy(st->acc_saved, t8112.acc_saved, sizeof(t8112.acc_saved));
	st->acc_saved_valid = t8112.acc_saved_valid;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_t8112_acc_cleanup, st), 0);

	for (c = 0; c < 2; c++) {
		fake_acc[c] = kunit_kzalloc(test, T8112_ACC_LEN, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fake_acc[c]);
		t8112.acc[c] = (void __iomem *)fake_acc[c];
	}

	/* Seed distinct boot values (including sentinel in E's p_only slots). */
	for (c = 0; c < 2; c++) {
		for (i = 0; i < ARRAY_SIZE(t8112_acc_regs); i++) {
			u64 val = (t8112_acc_regs[i].p_only && !c) ?
				  0xdeadbeefcafebabeULL :
				  (BIT_ULL(40) | ((u64)(c + 1) << 32) | t8112_acc_regs[i].off);

			*(u64 *)(fake_acc[c] + t8112_acc_regs[i].off) = val;
		}
	}

	t8112_acc_save();
	KUNIT_EXPECT_TRUE(test, t8112.acc_saved_valid);

	/* Simulate hardware reset wiping cluster registers across deep sleep. */
	for (c = 0; c < 2; c++) {
		for (i = 0; i < ARRAY_SIZE(t8112_acc_regs); i++) {
			if (t8112_acc_regs[i].p_only && !c)
				continue;
			*(u64 *)(fake_acc[c] + t8112_acc_regs[i].off) = 0;
		}
	}

	t8112_acc_restore(s);
	KUNIT_EXPECT_FALSE(test, t8112.acc_saved_valid);

	for (c = 0; c < 2; c++) {
		for (i = 0; i < ARRAY_SIZE(t8112_acc_regs); i++) {
			u64 expected = (t8112_acc_regs[i].p_only && !c) ?
				       0xdeadbeefcafebabeULL :
				       (BIT_ULL(40) | ((u64)(c + 1) << 32) |
					t8112_acc_regs[i].off);

			KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[c] + t8112_acc_regs[i].off),
					expected);
		}
	}

	/* Second restore without a new save must be a no-op. */
	*(u64 *)(fake_acc[1] + 0x000f8) = 0x1234ULL;
	t8112_acc_restore(s);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + 0x000f8), 0x1234ULL);

	/* If P-cluster failed to come back on, skip P-cluster writes completely. */
	t8112_acc_save();
	*(u64 *)(fake_acc[0] + 0x000f8) = 0;
	*(u64 *)(fake_acc[1] + 0x000f8) = 0x5678ULL;
	s->cluster_p_ret = -ETIMEDOUT;
	t8112_acc_restore(s);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[0] + 0x000f8),
			BIT_ULL(40) | BIT_ULL(32) | 0x000f8ULL);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + 0x000f8), 0x5678ULL);
}

struct apple_sleep_test_t8103_acc_state {
	void __iomem *acc[2];
	u64 acc_boot[2][ARRAY_SIZE(t8103_acc_boot_regs)];
	bool acc_boot_saved;
	int cluster_wake_ret[ARRAY_SIZE(t8103_cluster)];
};

static void apple_sleep_test_t8103_acc_cleanup(void *data)
{
	struct apple_sleep_test_t8103_acc_state *st = data;

	memcpy(t8103_sleep.acc, st->acc, sizeof(t8103_sleep.acc));
	memcpy(t8103_sleep.acc_boot, st->acc_boot, sizeof(t8103_sleep.acc_boot));
	t8103_sleep.acc_boot_saved = st->acc_boot_saved;
	memcpy(t8103_sleep.cluster_wake_ret, st->cluster_wake_ret,
	       sizeof(t8103_sleep.cluster_wake_ret));
}

/*
 * T8103 deep sleep powers off E/P clusters and resets bootloader-programmed ACC
 * registers (APSC snooze +0x000f8 BIT(40), cluster CPM/ACC enable +0x240f8, and
 * APSC sleep p-state +0x50210/+0x50218). Verify save/restore covers the full
 * T8103_ACC_LEN span, restores both clusters once, skips any cluster whose wake
 * poll failed, and tolerates unmapped ACC pointers.
 */
static void apple_sleep_test_t8103_acc_boot_restore(struct kunit *test)
{
	static const u64 boot_vals[2][ARRAY_SIZE(t8103_acc_boot_regs)] = {
		{ 0x3177000000000000ULL, 0x000000000d000000ULL, 1ULL, 0x0000010001900000ULL },
		{ 0x3e7a000000000000ULL, 0x0000000018020202ULL, 1ULL, 0x0000010001900000ULL },
	};
	struct apple_sleep_test_t8103_acc_state *st;
	u8 *fake_acc[2];
	unsigned int c, i;

	for (i = 0; i < ARRAY_SIZE(t8103_acc_boot_regs); i++)
		KUNIT_ASSERT_LE(test, (size_t)t8103_acc_boot_regs[i] + sizeof(u64),
				(size_t)T8103_ACC_LEN);

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	memcpy(st->acc, t8103_sleep.acc, sizeof(t8103_sleep.acc));
	memcpy(st->acc_boot, t8103_sleep.acc_boot, sizeof(t8103_sleep.acc_boot));
	st->acc_boot_saved = t8103_sleep.acc_boot_saved;
	memcpy(st->cluster_wake_ret, t8103_sleep.cluster_wake_ret,
	       sizeof(t8103_sleep.cluster_wake_ret));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_t8103_acc_cleanup, st), 0);

	for (c = 0; c < 2; c++) {
		fake_acc[c] = kunit_kzalloc(test, T8103_ACC_LEN, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, fake_acc[c]);
		t8103_sleep.acc[c] = (void __iomem __force *)fake_acc[c];
		t8103_sleep.cluster_wake_ret[c] = 0;
		for (i = 0; i < ARRAY_SIZE(t8103_acc_boot_regs); i++)
			*(u64 *)(fake_acc[c] + t8103_acc_boot_regs[i]) = boot_vals[c][i];
	}

	t8103_acc_boot_save(&t8103_sleep);
	KUNIT_EXPECT_TRUE(test, t8103_sleep.acc_boot_saved);

	/* Simulate hardware reset wiping APSC sleep entry, cluster enable, and snooze BIT(40). */
	for (c = 0; c < 2; c++) {
		*(u64 *)(fake_acc[c] + T8103_ACC_APSC_SLEEP_LO) = 0;
		*(u64 *)(fake_acc[c] + T8103_ACC_APSC_SLEEP_HI) = 0;
		*(u64 *)(fake_acc[c] + T8103_ACC_CLUSTER_EN) = 0;
		*(u64 *)(fake_acc[c] + T8103_ACC_APSC_SNOOZE) = 0x0000000001900000ULL;
	}

	t8103_acc_boot_restore(&t8103_sleep);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.acc_boot_saved);
	for (c = 0; c < 2; c++)
		for (i = 0; i < ARRAY_SIZE(t8103_acc_boot_regs); i++)
			KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[c] + t8103_acc_boot_regs[i]),
					boot_vals[c][i]);

	/* Second restore without a fresh save must be a no-op. */
	*(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE) = 0x1234ULL;
	t8103_acc_boot_restore(&t8103_sleep);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE), 0x1234ULL);

	/* If P-cluster wake poll failed, restore E only and skip P writes. */
	*(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE) = boot_vals[1][3];
	t8103_acc_boot_save(&t8103_sleep);
	*(u64 *)(fake_acc[0] + T8103_ACC_APSC_SNOOZE) = 0x0000000001900000ULL;
	*(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE) = 0x5678ULL;
	t8103_sleep.cluster_wake_ret[0] = 0;
	t8103_sleep.cluster_wake_ret[1] = -ETIMEDOUT;
	t8103_acc_boot_restore(&t8103_sleep);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[0] + T8103_ACC_APSC_SNOOZE), boot_vals[0][3]);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE), 0x5678ULL);

	/* If E-cluster wake poll failed, restore P only and skip E writes. */
	*(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE) = boot_vals[1][3];
	t8103_acc_boot_save(&t8103_sleep);
	*(u64 *)(fake_acc[0] + T8103_ACC_APSC_SNOOZE) = 0x9abcULL;
	*(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE) = 0x0000000001900000ULL;
	t8103_sleep.cluster_wake_ret[0] = -ETIMEDOUT;
	t8103_sleep.cluster_wake_ret[1] = 0;
	t8103_acc_boot_restore(&t8103_sleep);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[0] + T8103_ACC_APSC_SNOOZE), 0x9abcULL);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + T8103_ACC_APSC_SNOOZE), boot_vals[1][3]);

	/* NULL acc[0] is tolerated while acc[1] is still saved and restored. */
	t8103_sleep.cluster_wake_ret[0] = 0;
	t8103_sleep.acc[0] = NULL;
	t8103_acc_boot_save(&t8103_sleep);
	*(u64 *)(fake_acc[1] + T8103_ACC_CLUSTER_EN) = 0;
	t8103_acc_boot_restore(&t8103_sleep);
	KUNIT_EXPECT_EQ(test, *(u64 *)(fake_acc[1] + T8103_ACC_CLUSTER_EN), 1ULL);
}

static int apple_sleep_test_entry_ok(struct apple_sleep *s)
{
	return 0;
}

/* The entry past the checks that need a real machine: other CPUs, coprocessors and SEP. */
static void apple_sleep_test_entry_stub(struct kunit *test)
{
	kunit_activate_static_stub(test, apple_sleep_refuse, apple_sleep_test_entry_ok);
	kunit_activate_static_stub(test, apple_sleep_cpus_hold, apple_sleep_test_entry_ok);
}

struct apple_sleep_test_entry {
	struct apple_sleep s;
	struct apple_sleep_soc soc;
	int check_ret, stage_ret;
	unsigned int n;
	char log[8];
};

static void apple_sleep_test_entry_log(struct apple_sleep *s, char c)
{
	struct apple_sleep_test_entry *e = container_of(s, struct apple_sleep_test_entry, s);

	if (e->n < sizeof(e->log) - 1)
		e->log[e->n++] = c;
}

static int apple_sleep_test_entry_display(struct apple_sleep *s)
{
	apple_sleep_test_entry_log(s, 'd');
	return 0;
}

static int apple_sleep_test_entry_check(struct apple_sleep *s)
{
	apple_sleep_test_entry_log(s, 'c');
	return container_of(s, struct apple_sleep_test_entry, s)->check_ret;
}

static int apple_sleep_test_entry_stage(struct apple_sleep *s)
{
	apple_sleep_test_entry_log(s, 's');
	return container_of(s, struct apple_sleep_test_entry, s)->stage_ret;
}

static void apple_sleep_test_entry_undo(struct apple_sleep *s)
{
	apple_sleep_test_entry_log(s, 'u');
}

/* A sleep refused at the last check never staged; a stage that fails is undone. */
static void apple_sleep_test_check_before_stage(struct kunit *test)
{
	static const struct apple_sleep_ops ops = {
		.display_off = apple_sleep_test_entry_display,
		.final_check = apple_sleep_test_entry_check,
		.stage = apple_sleep_test_entry_stage,
		.undo_regs = apple_sleep_test_entry_undo,
	};
	struct apple_sleep_test_entry *e = kunit_kzalloc(test, sizeof(*e), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, e);
	apple_sleep_test_entry_stub(test);
	e->soc.ops = &ops;
	e->s.soc = &e->soc;

	e->check_ret = -ETIME;
	KUNIT_EXPECT_EQ(test, apple_sleep_enter_prepare(&e->s), -ETIME);
	KUNIT_EXPECT_STREQ(test, e->log, "dc");

	memset(e->log, 0, sizeof(e->log));
	e->n = 0;
	e->check_ret = 0;
	e->stage_ret = -EIO;
	KUNIT_EXPECT_EQ(test, apple_sleep_enter_prepare(&e->s), -EIO);
	KUNIT_EXPECT_STREQ(test, e->log, "dcsu");
	KUNIT_EXPECT_FALSE(test, e->s.regs_staged);
}

#define APPLE_SLEEP_TEST_PS_ON		0x0f0000ffU
#define APPLE_SLEEP_TEST_PMC_FLOOR	2U

/* The words the PMP depends on, as the boot left them */
static void apple_sleep_test_t6050_untouched(struct kunit *test, struct apple_sleep *s)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(t6050_state4); i++)
		KUNIT_EXPECT_EQ_MSG(test, readl(sleep_region_reg(s, t6050_state4[i].word)),
				    APPLE_SLEEP_TEST_PS_ON, "%s", t6050_state4[i].name);
	KUNIT_EXPECT_EQ(test, readl(s->pmc_voters + M5_PMC_STRIDE), APPLE_SLEEP_TEST_PMC_FLOOR);
	KUNIT_EXPECT_EQ(test, readl(s->pmc_rails + T6050_PMC_CHANNELS),
			(u32)T6050_PMC_CHANNELS_IDLE);
	KUNIT_EXPECT_EQ(test, readl(s->region->base[T6050_PERF] + 0x18000), 1U);
	KUNIT_EXPECT_FALSE(test, s->region->staged);
	KUNIT_EXPECT_FALSE(test, s->region->pmc_saved);
}

static int apple_sleep_test_t6050_too_late(struct apple_sleep *s)
{
	apple_sleep_test_t6050_untouched(kunit_get_current_test(), s);
	return -ETIME;
}

static void apple_sleep_test_global_restore(void *data)
{
	apple_sleep = data;
}

/* T6050's own entry, refused by the RTC alarm: the PMC and the power words are untouched. */
static void apple_sleep_test_t6050_refused(struct kunit *test)
{
	const struct apple_sleep_region_profile *p = &t6050_region_profile;
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct apple_sleep *full = kunit_kzalloc(test, sizeof(*full), GFP_KERNEL);
	struct apple_sleep_soc *soc = kunit_kzalloc(test, sizeof(*soc), GFP_KERNEL);
	struct apple_sleep_ops *ops = kunit_kzalloc(test, sizeof(*ops), GFP_KERNEL);
	struct apple_sleep_region_state *r = kunit_kzalloc(test, sizeof(*r), GFP_KERNEL);
	unsigned int i;

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, full);
	KUNIT_ASSERT_NOT_NULL(test, soc);
	KUNIT_ASSERT_NOT_NULL(test, ops);
	KUNIT_ASSERT_NOT_NULL(test, r);
	for (i = 0; i < p->count; i++) {
		r->base[i] = (void __iomem *)kunit_kzalloc(test, p->region[i].size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, r->base[i]);
	}
	r->saved = kunit_kcalloc(test, p->power.count, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->saved);
	r->manager_down = kunit_kcalloc(test, BITS_TO_LONGS(p->power.count), sizeof(long),
					GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, r->manager_down);
	s->pmc_voters = (void __iomem *)kunit_kzalloc(test, 5 * M5_PMC_STRIDE, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->pmc_voters);
	s->pmc_rails = (void __iomem *)kunit_kzalloc(test, 0x3000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->pmc_rails);
	s->disp_gate = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->disp_gate);

	/* Its operations, less the PMU's alarm, and no display to stop */
	*ops = t6050_sleep_ops;
	ops->check = NULL;
	ops->final_check = apple_sleep_test_t6050_too_late;
	*soc = t6050_sleep_soc;
	soc->ops = ops;
	soc->ndisp = 0;
	s->soc = soc;
	s->region = r;
	full->soc = &t6050_sleep_soc;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_global_restore,
							apple_sleep), 0);
	apple_sleep = full;
	apple_sleep_test_entry_stub(test);

	for (i = 0; i < ARRAY_SIZE(t6050_state4); i++)
		writel(APPLE_SLEEP_TEST_PS_ON, sleep_region_reg(s, t6050_state4[i].word));
	writel(APPLE_SLEEP_TEST_PMC_FLOOR, s->pmc_voters + M5_PMC_STRIDE);
	writel(T6050_PMC_CHANNELS_IDLE, s->pmc_rails + T6050_PMC_CHANNELS);
	writel(T6050_PMC_CHANNELS_IDLE, s->pmc_rails + T6050_PMC_CHANNEL_IDLE);
	writel(1, r->base[T6050_PERF] + 0x18000);
	r->pmc_channels[0] = 2;
	r->npmc_channels = 1;

	KUNIT_EXPECT_EQ(test, apple_sleep_enter_prepare(s), -ETIME);
	apple_sleep_test_t6050_untouched(test, s);
	KUNIT_EXPECT_FALSE(test, s->regs_staged);

	/* A sleep that goes on lowers all of them at the stage. */
	KUNIT_EXPECT_EQ(test, t6050_sleep_stage(s), 0);
	for (i = 0; i < ARRAY_SIZE(t6050_state4); i++) {
		u32 word = readl(sleep_region_reg(s, t6050_state4[i].word));

		KUNIT_EXPECT_EQ_MSG(test, FIELD_GET(PS_TARGET, word), T6050_STATE4, "%s",
				    t6050_state4[i].name);
	}
	KUNIT_EXPECT_EQ(test, readl(s->pmc_voters + M5_PMC_STRIDE), 0U);
	KUNIT_EXPECT_EQ(test, r->pmc154_lowered, (u32)BIT(2));
	KUNIT_EXPECT_EQ(test, readl(r->base[T6050_PERF] + 0x18000), 0U);
	KUNIT_EXPECT_TRUE(test, r->staged);
}

static int apple_sleep_test_busy(struct apple_sleep *s)
{
	return -EBUSY;
}

static void apple_sleep_test_t6040_restore(void *data)
{
	t6040_sleep = data;
}

/* T6040 lowers its display before the last checks: a refusal there puts it back. */
static void apple_sleep_test_t6040_refused(struct kunit *test)
{
	struct apple_sleep *s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	struct t6040_sleep *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	struct apple_sleep_soc *soc = kunit_kzalloc(test, sizeof(*soc), GFP_KERNEL);
	struct apple_sleep_ops *ops = kunit_kzalloc(test, sizeof(*ops), GFP_KERNEL);
	u32 *voters = kunit_kcalloc(test, 2, sizeof(*voters), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_NOT_NULL(test, soc);
	KUNIT_ASSERT_NOT_NULL(test, ops);
	KUNIT_ASSERT_NOT_NULL(test, voters);
	*ops = t6040_sleep_ops;
	ops->check = NULL;
	ops->final_check = apple_sleep_test_busy;
	*soc = t6040_sleep_soc;
	soc->ops = ops;
	s->soc = soc;
	/* As t6040_disp_off() leaves them */
	t->disp_down = true;
	t->disp_by_driver = true;
	t->pmc_dcp = (void __iomem *)voters;
	t->pmc_dcp_saved[0] = 3;
	t->pmc_dcp_saved[1] = 4;
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_t6040_restore,
							t6040_sleep), 0);
	t6040_sleep = t;
	apple_sleep_test_entry_stub(test);

	KUNIT_EXPECT_EQ(test, apple_sleep_enter_prepare(s), -EBUSY);
	KUNIT_EXPECT_FALSE(test, t->disp_down);
	KUNIT_EXPECT_EQ(test, voters[0], 3U);
	KUNIT_EXPECT_EQ(test, voters[1], 4U);
}

static void apple_sleep_test_look(void *data)
{
	unsigned int *events = data;

	if (*events) {
		(*events)--;
		pm_system_wakeup();
	}
}

/* .enter's last check hears of an event the SMC posted with interrupts off. */
static void apple_sleep_test_smc_look(struct kunit *test)
{
	unsigned int events = 0;

	KUNIT_ASSERT_FALSE(test, pm_wakeup_pending());
	apple_sleep_set_smc_look(apple_sleep_test_look, &events);
	KUNIT_EXPECT_FALSE(test, apple_sleep_wakeup_pending());

	events = 1;
	KUNIT_EXPECT_TRUE(test, apple_sleep_wakeup_pending());
	KUNIT_EXPECT_EQ(test, events, 0U);
	pm_system_cancel_wakeup();

	/* The SMC knows of the wake: its outbox is nobody's business here. */
	apple_sleep_set_smc_look(NULL, NULL);
	events = 1;
	KUNIT_EXPECT_FALSE(test, apple_sleep_wakeup_pending());
	KUNIT_EXPECT_EQ(test, events, 1U);
}

/*
 * An SMC event read past the last refusal, on each SoC whose SMC is told there: from the SMC
 * driver's word for it to the PMU's registers, which are a model here.
 */
#define SLEEP_TEST_RTC_SECS	1000000

struct apple_sleep_test_pmu_rtc {
	struct apple_sleep s;
	struct apple_sleep_soc soc;
	struct apple_sleep_region_state region;
	struct apple_sleep_smc_policy policy;
	u8 regs[16];
	unsigned int writes;
	unsigned int fail_write;
	bool unread;
	int notice;
	u32 *mmio;
};

static int apple_sleep_test_pmu_rtc_xfer(struct apple_sleep *s, u8 opcode, u16 address,
					 const u8 *wr, u8 *rd, unsigned int len)
{
	struct apple_sleep_test_pmu_rtc *t = container_of(s, struct apple_sleep_test_pmu_rtc, s);
	unsigned int off = address - T6050_RTC_CTL;
	u8 fired = t->regs[0] & T6050_RTC_CTL_FIRED;

	if (off + len > sizeof(t->regs) || !wr == !rd ||
	    opcode != (wr ? T6050_SPMI_EXT_WRITEL : T6050_SPMI_EXT_READL))
		return -EINVAL;
	if (rd) {
		if (t->unread)
			return -EIO;
		memcpy(rd, t->regs + off, len);
		return 0;
	}
	if (++t->writes == t->fail_write)
		return -EIO;
	memcpy(t->regs + off, wr, len);
	/* The event is cleared by writing it, and by nothing else. */
	if (!off)
		t->regs[0] = (*wr & ~T6050_RTC_CTL_FIRED) | (fired & ~*wr);
	return 0;
}

static int apple_sleep_test_rtc_xfer_m3(struct apple_sleep *s, u32 mask, u8 opcode, u16 address,
					const u8 *wr, u8 *rd, unsigned int len)
{
	return apple_sleep_test_pmu_rtc_xfer(s, opcode, address, wr, rd, len);
}

static int apple_sleep_test_rtc_notice(void *data, u64 *sent, u64 *ack)
{
	struct apple_sleep_test_pmu_rtc *t = data;

	*sent = __arch_counter_get_cntpct();
	if (t->notice >= 0)
		*ack = __arch_counter_get_cntpct();
	return t->notice;
}

static int apple_sleep_test_rtc_ultra(struct apple_sleep_test_pmu_rtc *t)
{
	return ultra_alarm_snapshot(&t->s) ?: ultra_event_alarm(&t->s, t->notice);
}

static int apple_sleep_test_rtc_t6050(struct apple_sleep_test_pmu_rtc *t)
{
	int ret = t6050_sleep_check_alarm(&t->s) ?: t6050_sleep_commit_notice(&t->s);

	if (!ret)
		t6050_sleep_post_timer(&t->s);
	return ret;
}

/* The M3s' commit notices around the SMC's part touch blocks a test has no model of. */
static int apple_sleep_test_rtc_t6030(struct apple_sleep_test_pmu_rtc *t)
{
	struct apple_sleep *s = &t->s;
	int ret;

	t6030_alarm_snapshot(s, 0);
	if (t6030.alarm_valid)
		t6030_last_alarm_disarm(s);
	ret = apple_sleep_smc_commit_notice(s);
	if (ret)
		return ret;
	s->timer_at = t6030_sleep_timer_at(s);
	sleep_rtc_wake_soon(s, s->timer_at, t6030.alarm_compare, &t6030.alarm_valid);
	t6030_sleep_post_timer(s);
	return 0;
}

static int apple_sleep_test_rtc_t6031(struct apple_sleep_test_pmu_rtc *t)
{
	struct apple_sleep *s = &t->s;
	int ret;

	t6031_alarm_snapshot(s, 0);
	if (t6031.alarm_valid)
		t6031_last_alarm_disarm(s);
	ret = apple_sleep_smc_commit_notice(s);
	if (ret)
		return ret;
	s->timer_at = t6030_sleep_timer_at(s);
	sleep_rtc_wake_soon(s, s->timer_at, t6031.alarm_compare, &t6031.alarm_valid);
	t6031_sleep_post_timer(s);
	return 0;
}

/* T8142 and T8152: the notice in .enter, the alarm in the commit's last steps. */
static int apple_sleep_test_rtc_t8142(struct apple_sleep_test_pmu_rtc *t)
{
	int ret = apple_sleep_smc_late_notice(&t->s);

	if (ret)
		return ret;
	t8142_alarm_prepare(&t->s);
	t8142_post_timer(&t->s);
	return 0;
}

static const struct apple_sleep_test_rtc_soc {
	const char *name;
	int (*enter)(struct apple_sleep_test_pmu_rtc *t);
	int (*write)(struct apple_sleep *s, u16 address, const u8 *val, unsigned int len);
	/* What comes of an RTC that can't be read */
	int unread;
} apple_sleep_test_rtc_socs[] = {
	{ "T6030", apple_sleep_test_rtc_t6030, t6030_pmu_wake_write },
	{ "T6031", apple_sleep_test_rtc_t6031, t6030_pmu_wake_write },
	{ "T6050", apple_sleep_test_rtc_t6050, t6050_sleep_pmu_write, -EIO },
	{ "T6050Ultra", apple_sleep_test_rtc_ultra, t6050_sleep_pmu_write, -EIO },
	{ "T8142", apple_sleep_test_rtc_t8142, t8142_pmu_wake_write },
};

static void apple_sleep_test_rtc_desc(const struct apple_sleep_test_rtc_soc *soc, char *desc)
{
	strscpy(desc, soc->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(apple_sleep_test_rtc, apple_sleep_test_rtc_socs, apple_sleep_test_rtc_desc);

static u32 apple_sleep_test_rtc_compare(struct apple_sleep_test_pmu_rtc *t)
{
	return get_unaligned_le32(t->regs + T6050_RTC_COMPARE - T6050_RTC_CTL);
}

/* Late in second SLEEP_TEST_RTC_SECS, with an alarm at second @alarm (0: none) */
static void apple_sleep_test_rtc_set(struct apple_sleep_test_pmu_rtc *t, u32 alarm, int notice)
{
	u64 ticks = ((u64)SLEEP_TEST_RTC_SECS << 16) + 0xfff0;

	put_unaligned_le64(ticks, t->regs + T6050_RTC_COUNTER - T6050_RTC_CTL);
	put_unaligned_le32(alarm ?: 5, t->regs + T6050_RTC_COMPARE - T6050_RTC_CTL);
	t->regs[0] = alarm ? 0x41 : 0x01;
	t->regs[T6050_RTC_MASK - T6050_RTC_CTL] = !alarm;
	t->notice = notice;
	t->writes = 0;
}

static struct apple_sleep_test_pmu_rtc *apple_sleep_test_rtc_setup(struct kunit *test)
{
	static const struct apple_sleep_smc_saved_ops ops = {
		.commit_notice = apple_sleep_test_rtc_notice,
		.late_notice = apple_sleep_test_rtc_notice,
	};
	struct apple_sleep_test_pmu_rtc *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	struct device *dev = kunit_device_register(test, "sleep-test-rtc");
	void __iomem *mmio;

	KUNIT_ASSERT_NOT_NULL(test, t);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	t->mmio = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->mmio);
	mmio = (void __iomem __force *)t->mmio;
	t->s.dev = dev;
	t->s.soc = &t->soc;
	t->s.region = &t->region;
	t->s.spmi = mmio;
	t->s.spmi_a0 = mmio;
	t->s.cllt = mmio;
	t->s.commit = mmio;
	t->s.smc.dev = dev;
	t->s.smc.held = true;
	t->s.smc.saved_ops = &ops;
	t->s.smc.late_notice = ops.late_notice;
	t->s.smc.data = t;
	t->soc.smc_policy = &t->policy;
	t->policy.idle_to_timer_us = 9510;
	t->region.runway_us = 48000;
	t->region.alarm_rearm[0] = 0x43;
	t->region.alarm_rearm[1] = 0x41;
	t->region.alarm_rearm_valid = true;
	kunit_activate_static_stub(test, t6050_sleep_pmu_xfer, apple_sleep_test_pmu_rtc_xfer);
	kunit_activate_static_stub(test, t6030_pmu_xfer, apple_sleep_test_rtc_xfer_m3);
	kunit_activate_static_stub(test, t6031_pmu_xfer, apple_sleep_test_rtc_xfer_m3);
	kunit_activate_static_stub(test, t8142_pmu, apple_sleep_test_rtc_xfer_m3);
	writel(M5_SPMI_RX_EMPTY, mmio + M5_SPMI_STATUS);
	return t;
}

/* The alarm fires, and the wake puts back what the RTC's driver had: @alarm, or none. */
static void apple_sleep_test_rtc_wake(struct kunit *test, struct apple_sleep_test_pmu_rtc *t,
				      u32 alarm)
{
	const struct apple_sleep_test_rtc_soc *soc = test->param_value;

	t->regs[0] |= T6050_RTC_CTL_FIRED;
	sleep_rtc_restore(&t->s, soc->write);
	KUNIT_EXPECT_EQ(test, t->regs[0], alarm ? 0x41 : 0x01);
	KUNIT_EXPECT_EQ(test, t->regs[T6050_RTC_MASK - T6050_RTC_CTL], !alarm);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), alarm ?: 5);

	/* Once. */
	t->writes = 0;
	sleep_rtc_restore(&t->s, soc->write);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
}

/* Armed, more than 2 s after the timer and at most 3 s. */
static void apple_sleep_test_rtc_expect_soon(struct kunit *test, struct apple_sleep_test_pmu_rtc *t)
{
	u64 timer = t->s.rtc.ticks + div_u64((t->s.timer_at - t->s.rtc.at) << 16,
					     arch_timer_get_cntfrq());
	u64 alarm = (u64)apple_sleep_test_rtc_compare(t) << 16;

	KUNIT_EXPECT_EQ(test, t->regs[0], 0x41);
	KUNIT_EXPECT_EQ(test, t->regs[T6050_RTC_MASK - T6050_RTC_CTL], 0);
	KUNIT_EXPECT_GE(test, t->s.timer_at, t->s.rtc.at);
	KUNIT_EXPECT_GT(test, alarm, timer + (2 << 16));
	KUNIT_EXPECT_LE(test, alarm, timer + (3 << 16));
}

static void apple_sleep_test_ultra_alarm_failure(struct kunit *test)
{
	struct apple_sleep_test_pmu_rtc *t = apple_sleep_test_rtc_setup(test);
	const u32 later = SLEEP_TEST_RTC_SECS + 3600;
	unsigned int i;

	/* The SMC already accepted idle. A failed temporary alarm must
	 * not turn a consumed event into a reset.
	 */
	for (i = 1; i <= 4; i++) {
		apple_sleep_test_rtc_set(t, later, 1);
		t->fail_write = i;
		KUNIT_ASSERT_EQ(test, apple_sleep_test_rtc_ultra(t), 0);
		KUNIT_EXPECT_FALSE(test, t->s.smc_event_taken);
		KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
		KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), later);
		KUNIT_EXPECT_EQ(test, t->regs[0], 0x41);
		KUNIT_EXPECT_EQ(test, t->regs[T6050_RTC_MASK - T6050_RTC_CTL], 0);
	}
}

static void apple_sleep_test_event_alarm(struct kunit *test)
{
	const struct apple_sleep_test_rtc_soc *soc = test->param_value;
	struct apple_sleep_test_pmu_rtc *t = apple_sleep_test_rtc_setup(test);
	const u32 later = SLEEP_TEST_RTC_SECS + 3600;

	/* No alarm of the user's: one of the sleep's own, and none after it. */
	apple_sleep_test_rtc_set(t, 0, 1);
	KUNIT_ASSERT_EQ(test, soc->enter(t), 0);
	apple_sleep_test_rtc_expect_soon(test, t);
	apple_sleep_test_rtc_wake(test, t, 0);

	/* One in an hour: brought forward, and back in its place after the wake. */
	apple_sleep_test_rtc_set(t, later, 1);
	KUNIT_ASSERT_EQ(test, soc->enter(t), 0);
	apple_sleep_test_rtc_expect_soon(test, t);
	apple_sleep_test_rtc_wake(test, t, later);

	/* One that is about to come is left to it, the wake included. */
	apple_sleep_test_rtc_set(t, SLEEP_TEST_RTC_SECS + 5, 1);
	KUNIT_ASSERT_EQ(test, soc->enter(t), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), SLEEP_TEST_RTC_SECS + 5U);
	KUNIT_EXPECT_EQ(test, t->regs[0], 0x41);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);

	/* Without an event, and right after a sleep with one, nothing is different. */
	apple_sleep_test_rtc_set(t, later, 0);
	KUNIT_ASSERT_EQ(test, soc->enter(t), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), later);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	apple_sleep_test_rtc_set(t, 0, 0);
	KUNIT_ASSERT_EQ(test, soc->enter(t), 0);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	KUNIT_EXPECT_EQ(test, t->regs[0], 0x01);

	/* An RTC that can't be read isn't set by guess: no sleep, or one without the alarm. */
	apple_sleep_test_rtc_set(t, 0, 1);
	t->unread = true;
	KUNIT_EXPECT_EQ(test, soc->enter(t), soc->unread);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	t->unread = false;

	/* An SMC that didn't answer is fatal to the caller, not an event. */
	apple_sleep_test_rtc_set(t, 0, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, soc->enter(t), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, t->s.smc_event_taken);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
}

/* The M5's and the M6's own part: their wake puts the alarm back, and one long over still wakes. */
static void apple_sleep_test_t8142_event_wake(struct kunit *test)
{
	static const struct apple_sleep_ops *const ops[] = { &t8142_sleep_ops, &t8152_sleep_ops };
	struct apple_sleep_test_pmu_rtc *t = apple_sleep_test_rtc_setup(test);
	const u32 later = SLEEP_TEST_RTC_SECS + 3600, over = SLEEP_TEST_RTC_SECS - 60;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(ops); i++) {
		KUNIT_ASSERT_PTR_EQ(test, ops[i]->post_timer, &t8142_post_timer);
		KUNIT_ASSERT_NOT_NULL(test, ops[i]->pmu_wake);

		apple_sleep_test_rtc_set(t, later, 1);
		KUNIT_ASSERT_EQ(test, apple_sleep_test_rtc_t8142(t), 0);
		apple_sleep_test_rtc_expect_soon(test, t);
		t->regs[0] |= T6050_RTC_CTL_FIRED;
		writel(0x123, t->s.spmi + M5_SPMI_IRQ_EN);
		ops[i]->pmu_wake(&t->s);
		KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), later);
		KUNIT_EXPECT_EQ(test, t->regs[0], 0x41);
		KUNIT_EXPECT_EQ(test, readl(t->s.spmi + M5_SPMI_IRQ_EN), 0x123U);

		/* A sleep without an event leaves its wake nothing to do. */
		apple_sleep_test_rtc_set(t, later, 0);
		KUNIT_ASSERT_EQ(test, apple_sleep_test_rtc_t8142(t), 0);
		t->writes = 0;
		ops[i]->pmu_wake(&t->s);
		KUNIT_EXPECT_EQ(test, t->writes, 0U);
	}

	/* An alarm that is over fires at once when armed: only an event wants that. */
	apple_sleep_test_rtc_set(t, over, 0);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_rtc_t8142(t), 0);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	apple_sleep_test_rtc_set(t, over, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_rtc_t8142(t), 0);
	KUNIT_EXPECT_GT(test, t->writes, 0U);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_rtc_compare(t), over);
	KUNIT_EXPECT_EQ(test, t->regs[0], 0x41);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
}

/* The commit's step with the notes or the alarm off. Neither keeps an older sleep's alarm. */
static void apple_sleep_test_t8142_alarm_params(struct kunit *test)
{
	struct apple_sleep_test_pmu_rtc *t = apple_sleep_test_rtc_setup(test);
	const u32 later = SLEEP_TEST_RTC_SECS + 3600;
	bool saved_notes = sleep_pmu_notes, saved_alarm = sleep_pmu_alarm;

	/* pmu_notes=0: the alarm doesn't depend on them, the user's or the event's. */
	t->soc.derived = true;
	sleep_pmu_notes = false;
	apple_sleep_test_rtc_set(t, later, 0);
	t8142_alarm_ok = false;
	t8142_commit_note(&t->s);
	KUNIT_EXPECT_TRUE(test, t8142_alarm_ok);
	t->s.smc_event_taken = true;
	t8142_commit_note(&t->s);
	t8142_post_timer(&t->s);
	apple_sleep_test_rtc_expect_soon(test, t);
	t8142_pmu_wake(&t->s);

	/* The next sleep has no alarm: the last one's isn't armed again. */
	apple_sleep_test_rtc_set(t, 0, 0);
	t->s.smc_event_taken = false;
	t8142_commit_note(&t->s);
	t8142_post_timer(&t->s);
	KUNIT_EXPECT_FALSE(test, t8142_alarm_ok);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	/* pmu_alarm=0: nothing is armed, with an event neither. */
	sleep_pmu_alarm = false;
	apple_sleep_test_rtc_set(t, later, 0);
	t->s.smc_event_taken = true;
	t8142_commit_note(&t->s);
	t8142_post_timer(&t->s);
	KUNIT_EXPECT_FALSE(test, t8142_alarm_ok);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	sleep_pmu_alarm = saved_alarm;
	sleep_pmu_notes = saved_notes;
}

struct apple_sleep_test_t8103_spmi_fifo {
	u32 notify_enable;
	u32 notify_acks;
	u32 vec_acks;
	u32 tx_words[8];
	unsigned int tx_count;
	u32 rx_words[16];
	unsigned int rx_head;
	unsigned int rx_tail;
	/* Words pushed into RX FIFO only once the command header is written. */
	u32 post_rx[16];
	unsigned int post_rx_count;
	bool post_loaded;
};

static u32 apple_sleep_test_t8103_spmi_readl(void __iomem *base, u32 offset)
{
	struct apple_sleep_test_t8103_spmi_fifo *f = current->kunit_test->priv;

	if (offset == T8103_SPMI_NOTIFY_ENABLE)
		return f->notify_enable;
	if (offset == SPMI_STATUS)
		return f->rx_head == f->rx_tail ? SPMI_STATUS_RX_EMPTY : 0;
	if (offset == SPMI_REPLY) {
		if (f->rx_head < f->rx_tail)
			return f->rx_words[f->rx_head++];
		return 0;
	}
	return 0;
}

static void apple_sleep_test_t8103_spmi_writel(void __iomem *base, u32 offset, u32 val)
{
	struct apple_sleep_test_t8103_spmi_fifo *f = current->kunit_test->priv;

	if (offset == T8103_SPMI_NOTIFY_ENABLE) {
		f->notify_enable = val;
	} else if (offset == T8103_SPMI_NOTIFY_ACK) {
		f->notify_acks += val;
	} else if (offset == T8103_SPMI_VEC_ACK) {
		f->vec_acks |= val;
	} else if (offset == SPMI_CMD) {
		if (f->tx_count < ARRAY_SIZE(f->tx_words))
			f->tx_words[f->tx_count++] = val;
		if (!f->post_loaded) {
			unsigned int i;

			f->post_loaded = true;
			for (i = 0; i < f->post_rx_count && f->rx_tail < ARRAY_SIZE(f->rx_words);
			     i++)
				f->rx_words[f->rx_tail++] = f->post_rx[i];
		}
	}
}

static void apple_sleep_test_t8103_fifo_reset(struct apple_sleep_test_t8103_spmi_fifo *f,
					      u32 notify_enable)
{
	memset(f, 0, sizeof(*f));
	f->notify_enable = notify_enable;
}

/* Wire-level Gen-1 SPMI multi-byte EXT_WRITEL / EXT_READL verification for T8103. */
static void apple_sleep_test_t8103_pmu_xfer(struct kunit *test)
{
	struct apple_sleep_test_t8103_spmi_fifo *f;
	struct apple_sleep *s;
	const u8 untouched[8] = { [0 ... 7] = 0xa5 };
	const u8 cmp_wr[4] = { 0x78, 0x56, 0x34, 0x12 };
	u8 rd[8], wr = 0x50;
	u32 dummy;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->spmi = (void __iomem __force *)&dummy;
	test->priv = f;

	kunit_activate_static_stub(test, t8103_spmi_readl, apple_sleep_test_t8103_spmi_readl);
	kunit_activate_static_stub(test, t8103_spmi_writel, apple_sleep_test_t8103_spmi_writel);

	/* Invalid arguments fail before touching SPMI. */
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(NULL, T8103_SPMI_EXT_WRITEL, 0xd000, &wr, NULL, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, 0xd000, &wr, NULL, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, 0xd000, &wr, NULL, 9),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, 0xd000, NULL, NULL, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, 0xd000, &wr, rd, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_READL, 0xd000, &wr, NULL, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, 0xd000, NULL, rd, 1),
			-EINVAL);

	/* 1-byte EXT_WRITEL drains stale FIFO entries, checks ACK, and restores notify mask. */
	apple_sleep_test_t8103_fifo_reset(f, 0x55);
	f->rx_words[f->rx_tail++] = 0xdeadbeefU;
	f->post_rx[0] = T8103_SPMI_EXT_WRITEL | (T8103_PMU_USID << 8) | SPMI_CMD_ACTIVE;
	f->post_rx_count = 1;
	KUNIT_EXPECT_EQ(test, t8103_pmu_write(s, T8103_PMU_BOOT_STAGE, 0x50), 0);
	KUNIT_EXPECT_EQ(test, f->tx_count, 2U);
	KUNIT_EXPECT_EQ(test, f->tx_words[0],
			(u32)(T8103_SPMI_EXT_WRITEL | (T8103_PMU_USID << 8) |
			      ((u32)T8103_PMU_BOOT_STAGE << 16) | SPMI_CMD_ACTIVE));
	KUNIT_EXPECT_EQ(test, f->tx_words[1], 0x50U);
	KUNIT_EXPECT_EQ(test, f->rx_head, f->rx_tail);
	KUNIT_EXPECT_EQ(test, f->notify_acks, 1U);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x55U);

	/* 4-byte EXT_WRITEL (T8103_RTC_COMPARE) packs opcode|3 and little-endian word. */
	apple_sleep_test_t8103_fifo_reset(f, 0x33);
	f->post_rx[0] = (T8103_SPMI_EXT_WRITEL | 3) | (T8103_PMU_USID << 8) | SPMI_CMD_ACTIVE;
	f->post_rx_count = 1;
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_WRITEL, T8103_RTC_COMPARE,
					     cmp_wr, NULL, sizeof(cmp_wr)), 0);
	KUNIT_EXPECT_EQ(test, f->tx_count, 2U);
	KUNIT_EXPECT_EQ(test, f->tx_words[0],
			(u32)((T8103_SPMI_EXT_WRITEL | 3) | (T8103_PMU_USID << 8) |
			      ((u32)T8103_RTC_COMPARE << 16) | SPMI_CMD_ACTIVE));
	KUNIT_EXPECT_EQ(test, f->tx_words[1], 0x12345678U);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x33U);

	/* 6-byte EXT_READL (T8103_RTC_COUNTER) checks 6 parity bits and unpacks 2 words. */
	apple_sleep_test_t8103_fifo_reset(f, 0x77);
	f->post_rx[0] = GENMASK(21, 16) | (T8103_PMU_USID << 8) | (T8103_SPMI_EXT_READL | 5);
	f->post_rx[1] = 0x44332211U;
	f->post_rx[2] = 0x00006655U;
	f->post_rx_count = 3;
	memcpy(rd, untouched, sizeof(rd));
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_READL, T8103_RTC_COUNTER,
					     NULL, rd, 6), 0);
	KUNIT_EXPECT_EQ(test, rd[0], 0x11);
	KUNIT_EXPECT_EQ(test, rd[1], 0x22);
	KUNIT_EXPECT_EQ(test, rd[2], 0x33);
	KUNIT_EXPECT_EQ(test, rd[3], 0x44);
	KUNIT_EXPECT_EQ(test, rd[4], 0x55);
	KUNIT_EXPECT_EQ(test, rd[5], 0x66);
	KUNIT_EXPECT_EQ(test, rd[6], 0xa5);
	KUNIT_EXPECT_EQ(test, f->rx_head, f->rx_tail);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x77U);

	/* Bad parity on frame 5 rejects before modifying rd and drains the FIFO. */
	apple_sleep_test_t8103_fifo_reset(f, 0x99);
	f->post_rx[0] = (GENMASK(21, 16) & ~BIT(21)) | (T8103_PMU_USID << 8) |
			(T8103_SPMI_EXT_READL | 5);
	f->post_rx[1] = 0x44332211U;
	f->post_rx[2] = 0x00006655U;
	f->post_rx_count = 3;
	memcpy(rd, untouched, sizeof(rd));
	KUNIT_EXPECT_EQ(test, t8103_pmu_xfer(s, T8103_SPMI_EXT_READL, T8103_RTC_COUNTER,
					     NULL, rd, 6), -EIO);
	KUNIT_EXPECT_MEMEQ(test, rd, untouched, sizeof(rd));
	KUNIT_EXPECT_EQ(test, f->rx_head, f->rx_tail);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x99U);

	/* Missing ACK on write, wrong USID, and trailing FIFO word all fail and drain. */
	apple_sleep_test_t8103_fifo_reset(f, 0x11);
	f->post_rx[0] = T8103_SPMI_EXT_WRITEL | (T8103_PMU_USID << 8);
	f->post_rx_count = 1;
	KUNIT_EXPECT_EQ(test, t8103_pmu_write(s, T8103_RTC_CTL, 0x41), -EIO);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x11U);

	apple_sleep_test_t8103_fifo_reset(f, 0x22);
	f->post_rx[0] = T8103_SPMI_EXT_WRITEL | (0x0e << 8) | SPMI_CMD_ACTIVE;
	f->post_rx_count = 1;
	KUNIT_EXPECT_EQ(test, t8103_pmu_write(s, T8103_RTC_CTL, 0x41), -EIO);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x22U);

	apple_sleep_test_t8103_fifo_reset(f, 0x44);
	f->post_rx[0] = T8103_SPMI_EXT_WRITEL | (T8103_PMU_USID << 8) | SPMI_CMD_ACTIVE;
	f->post_rx[1] = 0x12345678U;
	f->post_rx_count = 2;
	KUNIT_EXPECT_EQ(test, t8103_pmu_write(s, T8103_RTC_CTL, 0x41), -EIO);
	KUNIT_EXPECT_EQ(test, f->rx_head, f->rx_tail);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x44U);

	/* Empty RX FIFO times out cleanly and restores notify mask. */
	apple_sleep_test_t8103_fifo_reset(f, 0x66);
	KUNIT_EXPECT_EQ(test, t8103_pmu_write(s, T8103_RTC_CTL, 0x41), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, f->notify_enable, 0x66U);
}

struct apple_sleep_test_t8103_rtc_saved {
	bool rtc_event_lost;
	bool rtc_wake_used;
	int rtc_arm_ret;
	int rtc_restore_ret;
};

static void apple_sleep_test_t8103_rtc_cleanup(void *data)
{
	struct apple_sleep_test_t8103_rtc_saved *st = data;

	t8103_sleep.rtc_event_lost = st->rtc_event_lost;
	t8103_sleep.rtc_wake_used = st->rtc_wake_used;
	t8103_sleep.rtc_arm_ret = st->rtc_arm_ret;
	t8103_sleep.rtc_restore_ret = st->rtc_restore_ret;
}

struct apple_sleep_test_t8103_rtc {
	struct apple_sleep s;
	struct apple_sleep_soc soc;
	struct apple_sleep_smc_policy policy;
	u8 regs[16];
	u8 mask_expect_hi;
	unsigned int reads;
	unsigned int writes;
	unsigned int fail_write_mask;
	bool unread;
	bool ctl_bit1_written;
	bool mask_hi_clobbered;
	u32 vec_acks;
	int notice;
};

static int apple_sleep_test_t8103_rtc_xfer(struct apple_sleep *s, u8 opcode, u16 address,
					   const u8 *wr, u8 *rd, unsigned int len)
{
	struct apple_sleep_test_t8103_rtc *t =
		container_of(s, struct apple_sleep_test_t8103_rtc, s);
	unsigned int off = address - T8103_RTC_CTL;

	if (address < T8103_RTC_CTL || off + len > sizeof(t->regs) || (!wr == !rd) ||
	    opcode != (wr ? T8103_SPMI_EXT_WRITEL : T8103_SPMI_EXT_READL))
		return -EINVAL;
	if (rd) {
		t->reads++;
		if (t->unread)
			return -EIO;
		memcpy(rd, t->regs + off, len);
		return 0;
	}
	t->writes++;
	if (t->writes < BITS_PER_TYPE(t->fail_write_mask) &&
	    (t->fail_write_mask & BIT(t->writes)))
		return -EIO;
	if (address == T8103_RTC_CTL && (*wr & BIT(1)))
		t->ctl_bit1_written = true;
	if (address == T8103_RTC_MASK &&
	    (*wr & ~T8103_RTC_MASK_ALARM) != t->mask_expect_hi)
		t->mask_hi_clobbered = true;
	/* Dedicated Sera W1C EVENT register at 0xd00c (BIT(0)). */
	if (address == T8103_RTC_EVENT)
		t->regs[off] &= ~(*wr);
	else
		memcpy(t->regs + off, wr, len);
	return 0;
}

static void apple_sleep_test_t8103_rtc_spmi_writel(void __iomem *base, u32 offset, u32 val)
{
	struct apple_sleep_test_t8103_rtc *t = current->kunit_test->priv;

	if (offset == T8103_SPMI_VEC_ACK)
		t->vec_acks |= val;
}

static int apple_sleep_test_t8103_rtc_notice(void *data, u64 *sent, u64 *ack)
{
	struct apple_sleep_test_t8103_rtc *t = data;

	*sent = __arch_counter_get_cntpct();
	if (t->notice >= 0)
		*ack = __arch_counter_get_cntpct();
	return t->notice;
}

static u32 apple_sleep_test_t8103_rtc_compare(struct apple_sleep_test_t8103_rtc *t)
{
	return get_unaligned_le32(t->regs + T8103_RTC_COMPARE - T8103_RTC_CTL);
}

static void apple_sleep_test_t8103_rtc_set(struct apple_sleep_test_t8103_rtc *t, u32 alarm,
					   u8 event, int notice)
{
	u64 ticks = ((u64)SLEEP_TEST_RTC_SECS << 16) + 0xfff0;

	put_unaligned_le64(ticks, t->regs + T8103_RTC_COUNTER - T8103_RTC_CTL);
	put_unaligned_le32(alarm ?: 5, t->regs + T8103_RTC_COMPARE - T8103_RTC_CTL);
	t->regs[T8103_RTC_CTL - T8103_RTC_CTL] = alarm ? 0x41 : 0x01;
	t->regs[T8103_RTC_EVENT - T8103_RTC_CTL] = event;
	t->regs[T8103_RTC_MASK - T8103_RTC_CTL] = !alarm;
	t->mask_expect_hi = 0;
	t->notice = notice;
	t->reads = 0;
	t->writes = 0;
	t->fail_write_mask = 0;
	t->unread = false;
	t->ctl_bit1_written = false;
	t->mask_hi_clobbered = false;
	t->vec_acks = 0;
}

static int apple_sleep_test_t8103_rtc_enter(struct apple_sleep_test_t8103_rtc *t)
{
	int ret = apple_sleep_smc_late_notice(&t->s);

	if (ret)
		return ret;
	t8103_rtc_event_alarm(&t->s);
	return 0;
}

static void apple_sleep_test_t8103_rtc_expect_soon(struct kunit *test,
						   struct apple_sleep_test_t8103_rtc *t)
{
	u64 timer = t->s.rtc.ticks + div_u64((t->s.timer_at - t->s.rtc.at) << 16,
					     arch_timer_get_cntfrq());
	u64 alarm = (u64)apple_sleep_test_t8103_rtc_compare(t) << 16;

	KUNIT_EXPECT_TRUE(test, t->s.rtc.ours);
	KUNIT_EXPECT_TRUE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x41);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], t->mask_expect_hi);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_EVENT - T8103_RTC_CTL], 0);
	KUNIT_EXPECT_FALSE(test, t->ctl_bit1_written);
	KUNIT_EXPECT_FALSE(test, t->mask_hi_clobbered);
	KUNIT_EXPECT_EQ(test, t->vec_acks & T8103_SPMI_VEC_RTC, (u32)T8103_SPMI_VEC_RTC);
	KUNIT_EXPECT_GE(test, t->s.timer_at, t->s.rtc.at);
	KUNIT_EXPECT_GT(test, alarm, timer + (2 << 16));
	KUNIT_EXPECT_LE(test, alarm, timer + (3 << 16));
}

/* T8103 Sera PMU RTC wake for a late-consumed SMC event, plus syscore & pmu_wake restore. */
static void apple_sleep_test_t8103_event_alarm(struct kunit *test)
{
	static const struct apple_sleep_smc_saved_ops smc_ops = {
		.late_notice = apple_sleep_test_t8103_rtc_notice,
	};
	struct apple_sleep_test_t8103_rtc_saved *st;
	struct apple_sleep_test_t8103_rtc *t;
	struct device *dev = kunit_device_register(test, "sleep-test-t8103-rtc");
	const u32 later = SLEEP_TEST_RTC_SECS + 3600, over = SLEEP_TEST_RTC_SECS - 60;
	u32 dummy;
	unsigned int i;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	KUNIT_ASSERT_PTR_EQ(test, t8103_sleep_ops.pmu_wake, &t8103_pmu_wake);

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);
	st->rtc_event_lost = t8103_sleep.rtc_event_lost;
	st->rtc_wake_used = t8103_sleep.rtc_wake_used;
	st->rtc_arm_ret = t8103_sleep.rtc_arm_ret;
	st->rtc_restore_ret = t8103_sleep.rtc_restore_ret;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_t8103_rtc_cleanup, st),
			0);

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	t->s.dev = dev;
	t->s.soc = &t->soc;
	t->s.spmi = (void __iomem __force *)&dummy;
	t->s.smc.dev = dev;
	t->s.smc.held = true;
	t->s.smc.saved_ops = &smc_ops;
	t->s.smc.late_notice = smc_ops.late_notice;
	t->s.smc.data = t;
	t->soc.smc_policy = &t->policy;
	test->priv = t;

	kunit_activate_static_stub(test, t8103_pmu_xfer, apple_sleep_test_t8103_rtc_xfer);
	kunit_activate_static_stub(test, t8103_spmi_writel,
				   apple_sleep_test_t8103_rtc_spmi_writel);

	/* 1. Quiet sleeps (with or without a user alarm) do zero Sera RTC I/O. */
	apple_sleep_test_t8103_rtc_set(t, later, 0, 0);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_FALSE(test, t->s.smc_event_taken);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_EQ(test, t->reads, 0U);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	t8103_rtc_wake_restore(&t->s);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	apple_sleep_test_t8103_rtc_set(t, 0, 0, 0);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_EQ(test, t->reads, 0U);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	/* 2. Event consumed with no user alarm: syscore restore + pmu_wake log, idempotent. */
	apple_sleep_test_t8103_rtc_set(t, 0, 0, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t->regs[T8103_RTC_EVENT - T8103_RTC_CTL] = T8103_RTC_EVENT_ALARM;
	t->vec_acks = 0;
	t8103_rtc_wake_restore(&t->s);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_TRUE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x01);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], 1);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_EVENT - T8103_RTC_CTL], 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), 5U);
	KUNIT_EXPECT_FALSE(test, t->ctl_bit1_written);
	KUNIT_EXPECT_EQ(test, t->vec_acks & T8103_SPMI_VEC_RTC, (u32)T8103_SPMI_VEC_RTC);
	t->writes = 0;
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	/* 3. Event consumed with a far-future user alarm: brought forward, restored in pmu_wake. */
	apple_sleep_test_t8103_rtc_set(t, later, 0, 1);
	t->mask_expect_hi = 0xa0;
	t->regs[T8103_RTC_MASK - T8103_RTC_CTL] = 0xa0;
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t->regs[T8103_RTC_EVENT - T8103_RTC_CTL] = T8103_RTC_EVENT_ALARM;
	t->vec_acks = 0;
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x41);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], 0xa0);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_EVENT - T8103_RTC_CTL], 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), later);
	KUNIT_EXPECT_FALSE(test, t->ctl_bit1_written);
	KUNIT_EXPECT_FALSE(test, t->mask_hi_clobbered);
	KUNIT_EXPECT_EQ(test, t->vec_acks & T8103_SPMI_VEC_RTC, (u32)T8103_SPMI_VEC_RTC);

	/* 4. Imminent future unfired user alarms with >1 s headroom are left untouched. */
	apple_sleep_test_t8103_rtc_set(t, SLEEP_TEST_RTC_SECS + 5, 0, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), SLEEP_TEST_RTC_SECS + 5U);

	apple_sleep_test_t8103_rtc_set(t, SLEEP_TEST_RTC_SECS + 2, 0, 1);
	put_unaligned_le16(0, t->regs + T8103_RTC_COUNTER - T8103_RTC_CTL);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), SLEEP_TEST_RTC_SECS + 2U);

	/*
	 * 5. Sub-second boundary alarm (counter + 1 at 0xfff0, ~0.24 ms left) can
	 * fire before WFI and have its wake latch cleared: arm soon instead.
	 */
	apple_sleep_test_t8103_rtc_set(t, SLEEP_TEST_RTC_SECS + 1, 0, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), SLEEP_TEST_RTC_SECS + 1U);

	/* 6. Expired or already-fired user alarms lost their edge at E12: arm soon anyway. */
	apple_sleep_test_t8103_rtc_set(t, over, 0, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), over);

	apple_sleep_test_t8103_rtc_set(t, SLEEP_TEST_RTC_SECS + 4, T8103_RTC_EVENT_ALARM, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), SLEEP_TEST_RTC_SECS + 4U);

	/* 7. Unreadable RTC refuses to guess and records failure for pmu_wake. */
	apple_sleep_test_t8103_rtc_set(t, later, 0, 1);
	t->unread = true;
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_TRUE(test, t8103_sleep.rtc_event_lost);
	KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_arm_ret, -EIO);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_event_lost);

	/* 8. Any write failure while arming rolls back to the user's saved alarm. */
	for (i = 1; i <= 6; i++) {
		apple_sleep_test_t8103_rtc_set(t, later, 0, 1);
		t->fail_write_mask = BIT(i);
		KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
		KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
		KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
		KUNIT_EXPECT_TRUE(test, t8103_sleep.rtc_event_lost);
		KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_arm_ret, -EIO);
		KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), later);
		KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x41);
		KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], 0);
		t8103_sleep_ops.pmu_wake(&t->s);
		KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_event_lost);
	}

	/* 9. Transient rollback failure keeps s->rtc.ours so wake retries restore. */
	apple_sleep_test_t8103_rtc_set(t, later, 0, 1);
	t->fail_write_mask = BIT(5) | BIT(6);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	KUNIT_EXPECT_TRUE(test, t->s.rtc.ours);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_TRUE(test, t8103_sleep.rtc_event_lost);
	KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_arm_ret, -EIO);
	KUNIT_EXPECT_NE(test, apple_sleep_test_t8103_rtc_compare(t), later);
	t8103_rtc_wake_restore(&t->s);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_restore_ret, 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), later);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x41);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], 0);
	t->writes = 0;
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_event_lost);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);

	/* 10. Transient syscore wake restore failure is retried by pmu_wake. */
	apple_sleep_test_t8103_rtc_set(t, later, 0, 1);
	KUNIT_ASSERT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), 0);
	apple_sleep_test_t8103_rtc_expect_soon(test, t);
	t->writes = 0;
	t->fail_write_mask = BIT(1);
	t8103_rtc_wake_restore(&t->s);
	KUNIT_EXPECT_TRUE(test, t->s.rtc.ours);
	KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_restore_ret, -EIO);
	t8103_sleep_ops.pmu_wake(&t->s);
	KUNIT_EXPECT_FALSE(test, t->s.rtc.ours);
	KUNIT_EXPECT_FALSE(test, t8103_sleep.rtc_wake_used);
	KUNIT_EXPECT_EQ(test, t8103_sleep.rtc_restore_ret, 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_compare(t), later);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_CTL - T8103_RTC_CTL], 0x41);
	KUNIT_EXPECT_EQ(test, t->regs[T8103_RTC_MASK - T8103_RTC_CTL], 0);

	/* 11. SMC notice transport error propagates without arming RTC. */
	apple_sleep_test_t8103_rtc_set(t, 0, 0, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, apple_sleep_test_t8103_rtc_enter(t), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, t->s.smc_event_taken);
	KUNIT_EXPECT_EQ(test, t->reads, 0U);
	KUNIT_EXPECT_EQ(test, t->writes, 0U);
}

/* ANE0's complex word: the done flag is set at the end of a raise and cleared by writing 1. */
struct apple_sleep_test_ane0 {
	struct t6000_ane0 ane0;
	struct apple_sleep sleep;
	struct generic_pm_domain ane_sys;
	u32 *ps;
	u32 *cluster;
	u32 word;
	unsigned int raises, lowers, unpowered;
	/* Reads for which the next raise or lower stays pending; UINT_MAX never finishes */
	unsigned int raise_reads, lower_reads, pending;
	/* Invoke genpd.power_on() on this read to simulate a concurrent wake during try_lower */
	unsigned int raise_on_read;
	/* Residual bits left after a lower clears BUSY so power-off times out */
	u32 lower_stuck;
};

static u32 apple_sleep_test_ane0_readl(struct apple_sleep *s)
{
	struct apple_sleep_test_ane0 *t = container_of(s, struct apple_sleep_test_ane0, sleep);

	if (t->pending && t->pending != UINT_MAX && !--t->pending) {
		t->word &= ~T6000_CLUSTER_PS_BUSY;
		if (t->word & CLUSTER_ON)
			t->word |= CLUSTER_UP_DONE;
		else
			t->word |= t->lower_stuck;
	}
	if (t->raise_on_read && !--t->raise_on_read)
		WARN_ON(t->ane0.genpd.power_on(&t->ane0.genpd));
	return t->word;
}

static void apple_sleep_test_ane0_writel(struct apple_sleep *s, u32 val)
{
	struct apple_sleep_test_ane0 *t = container_of(s, struct apple_sleep_test_ane0, sleep);
	bool was_on = t->word & CLUSTER_ON, on = val & CLUSTER_ON;

	t->word = (val & CLUSTER_ON) | (t->word & ~val & CLUSTER_UP_DONE);
	if (on == was_on)
		return;
	t->raises += on;
	t->lowers += !on;
	t->pending = on ? t->raise_reads : t->lower_reads;
	t->word |= T6000_CLUSTER_PS_BUSY;
}

static u32 *apple_sleep_test_ane_sys(struct apple_sleep_test_ane0 *t)
{
	return &t->ps[t6000_gate_ane0[0].offset / sizeof(u32)];
}

static int apple_sleep_test_ane_sys_on(struct generic_pm_domain *genpd)
{
	struct apple_sleep_test_ane0 *t = container_of(genpd, struct apple_sleep_test_ane0,
						       ane_sys);

	if (t->word != (CLUSTER_ON | CLUSTER_UP_DONE))
		t->unpowered++;
	*apple_sleep_test_ane_sys(t) = PS_ACTUAL | PS_TARGET;
	return 0;
}

static int apple_sleep_test_ane_sys_off(struct generic_pm_domain *genpd)
{
	struct apple_sleep_test_ane0 *t = container_of(genpd, struct apple_sleep_test_ane0,
						       ane_sys);

	if (t->word != (CLUSTER_ON | CLUSTER_UP_DONE))
		t->unpowered++;
	*apple_sleep_test_ane_sys(t) = PS_FLAGS;
	return 0;
}

KUNIT_DEFINE_ACTION_WRAPPER(apple_sleep_test_genpd_remove, pm_genpd_remove,
			    struct generic_pm_domain *);

static void apple_sleep_test_ane_sys_unlink(void *data)
{
	struct apple_sleep_test_ane0 *t = data;

	WARN_ON(pm_genpd_remove_subdomain(&t->ane0.genpd, &t->ane_sys));
}

/* As firmware leaves them: the complex hardware on, genpd initialized off above ANE_SYS. */
static struct apple_sleep_test_ane0 *apple_sleep_test_ane0_init(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, t);
	t->ps = kunit_kzalloc(test, 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->ps);
	t->cluster = kunit_kzalloc(test, 4 * T6000_CLUSTERS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t->cluster);
	t->sleep.dev = kunit_device_register(test, "apple-sleep-ane0");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->sleep.dev);
	t->sleep.ps = (void __iomem __force *)t->ps;
	t->sleep.cluster = (void __iomem __force *)t->cluster;
	t->word = CLUSTER_ON | CLUSTER_UP_DONE;
	t->raise_reads = 3;
	t->lower_reads = 3;
	kunit_activate_static_stub(test, t6000_ane0_readl, apple_sleep_test_ane0_readl);
	kunit_activate_static_stub(test, t6000_ane0_writel, apple_sleep_test_ane0_writel);

	KUNIT_ASSERT_EQ(test, t6000_ane0_init(&t->ane0, &t->sleep, true), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_genpd_remove,
							&t->ane0.genpd), 0);
	KUNIT_ASSERT_EQ(test, t->raises, 0U);

	t->ane_sys.name = "kunit-ane-sys";
	t->ane_sys.power_on = apple_sleep_test_ane_sys_on;
	t->ane_sys.power_off = apple_sleep_test_ane_sys_off;
	t->ane_sys.flags = GENPD_FLAG_IRQ_SAFE | GENPD_FLAG_NO_STAY_ON | GENPD_FLAG_NO_SYNC_STATE;
	KUNIT_ASSERT_EQ(test, pm_genpd_init(&t->ane_sys, NULL, true), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_genpd_remove,
							&t->ane_sys), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(&t->ane0.genpd, &t->ane_sys), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_ane_sys_unlink, t),
			0);
	return t;
}

static void apple_sleep_test_ane0_detach(void *data)
{
	struct device *dev = data;

	if (!pm_runtime_status_suspended(dev))
		pm_runtime_put_sync_suspend(dev);
	pm_runtime_disable(dev);
	WARN_ON(pm_genpd_remove_device(dev));
}

static struct device *apple_sleep_test_ane0_consumer(struct kunit *test,
						     struct generic_pm_domain *genpd)
{
	struct platform_device *pdev;
	struct device *dev;

	pdev = kunit_platform_device_alloc(test, "apple-sleep-test-ane", PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);
	dev = &pdev->dev;
	KUNIT_ASSERT_EQ(test, pm_genpd_add_device(genpd, dev), 0);
	pm_runtime_enable(dev);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_ane0_detach, dev),
			0);
	return dev;
}

/* Off with the ANE idle, up before ANE_SYS at every use, and on for good at a kexec. */
static void apple_sleep_test_ane0_runtime(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	struct device *ane = apple_sleep_test_ane0_consumer(test, &t->ane_sys);
	unsigned int i;

	for (i = 0; i < 3; i++) {
		KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(ane), 0);
		KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
		KUNIT_ASSERT_EQ(test, pm_runtime_put_sync_suspend(ane), 0);
		KUNIT_EXPECT_EQ(test, t->word, 0U);
	}
	KUNIT_EXPECT_EQ(test, t->raises, 2U);
	KUNIT_EXPECT_EQ(test, t->unpowered, 0U);

	t->ane0.syscore.ops->shutdown(t->ane0.syscore.data);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(ane), 0);
	KUNIT_ASSERT_EQ(test, pm_runtime_put_sync_suspend(ane), 0);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_EXPECT_EQ(test, t->unpowered, 0U);
}

/* A domain of it still on or still switching, whatever genpd has, keeps it on. */
static void apple_sleep_test_ane0_member_on(struct kunit *test)
{
	static const u32 words[] = {
		PS_ACTUAL | PS_TARGET,
		FIELD_PREP_CONST(PS_ACTUAL, 4),
		PS_BUSY,
	};
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	const struct t6000_ps_word *member;
	unsigned int i;

	for (member = t6000_gate_ane0; member->offset; member++) {
		for (i = 0; i < ARRAY_SIZE(words); i++) {
			t->ps[member->offset / sizeof(u32)] = words[i];
			KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_off(&t->ane0.genpd), -EBUSY);
			KUNIT_EXPECT_EQ(test, t->lowers, 0U);
		}
		t->ps[member->offset / sizeof(u32)] = PS_FLAGS;
	}
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_off(&t->ane0.genpd), 0);
	KUNIT_EXPECT_EQ(test, t->word, 0U);
}

/* A transition that doesn't finish is an error, and genpd's view of the complex holds. */
static void apple_sleep_test_ane0_stuck(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	struct device *ane = apple_sleep_test_ane0_consumer(test, &t->ane_sys);

	/* The last raise's done flag doesn't pass for this one's. */
	t->word = CLUSTER_UP_DONE;
	t->raise_reads = UINT_MAX;
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_on(&t->ane0.genpd), -ETIMEDOUT);

	/* Nor is a complex still on its way taken for one that is on. */
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_on(&t->ane0.genpd), -ETIMEDOUT);

	/* A failed raise reaches the ANE's driver, and ANE_SYS isn't touched. */
	KUNIT_EXPECT_LT(test, pm_runtime_resume_and_get(ane), 0);
	KUNIT_EXPECT_EQ(test, *apple_sleep_test_ane_sys(t), 0U);
}

/*
 * What a sleep and an image restore leave: genpd's view is the one from before, the word
 * can be either. Each ends with the complex up before ANE_SYS, and off once it is idle.
 */
static void apple_sleep_test_ane0_sleep(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	struct device *ane = apple_sleep_test_ane0_consumer(test, &t->ane_sys);
	unsigned int raises;

	/* The commit saved a complex that was off: wake enables it and waits for UP_DONE. */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(ane), 0);
	KUNIT_ASSERT_EQ(test, pm_runtime_put_sync_suspend(ane), 0);
	KUNIT_ASSERT_EQ(test, t->word, 0U);
	KUNIT_ASSERT_EQ(test, t6000_ane0_enable(&t->sleep), 0);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	raises = t->raises;
	t->ane0.syscore.ops->resume(t->ane0.syscore.data);
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(ane), 0);
	KUNIT_EXPECT_EQ(test, t->raises, raises);

	/* The image has it on, the kernel that loaded the image lowered it. */
	t->word = 0;
	t->ane0.syscore.ops->resume(t->ane0.syscore.data);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_ASSERT_EQ(test, pm_runtime_put_sync_suspend(ane), 0);
	KUNIT_EXPECT_EQ(test, t->word, 0U);

	/* The image has it off: left alone until the ANE is used. */
	t->ane0.syscore.ops->resume(t->ane0.syscore.data);
	KUNIT_EXPECT_EQ(test, t->word, 0U);
	KUNIT_EXPECT_EQ(test, t->unpowered, 0U);
}

/* A deep sleep as the wake leaves it: the complex on with UP_DONE, whatever it was before. */
static void apple_sleep_test_ane0_wake(struct kunit *test, struct apple_sleep_test_ane0 *t)
{
	KUNIT_ASSERT_EQ(test, t6000_ane0_enable(&t->sleep), 0);
	t->ane0.syscore.ops->resume(t->ane0.syscore.data);
}

/* No device in the ANE's domains: initial attach and post-sleep lower the complex cleanly. */
static void apple_sleep_test_ane0_wake_unused(struct kunit *test)
{
	static const unsigned long ends[] = {
		PM_POST_SUSPEND, PM_POST_HIBERNATION, PM_POST_RESTORE,
	};
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	struct notifier_block *nb = &t->ane0.pm_nb;
	unsigned int i;

	/* Post-attach try_lower gates an idle complex even after late_initcall_sync. */
	t6000_ane0_try_lower(&t->ane0);
	KUNIT_ASSERT_EQ(test, t->word, 0U);

	/* On for genpd: not this notifier's to lower. */
	KUNIT_ASSERT_EQ(test, t->ane0.genpd.power_on(&t->ane0.genpd), 0);
	i = t->lowers;
	nb->notifier_call(nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, t->lowers, i);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_ASSERT_EQ(test, t->ane0.genpd.power_off(&t->ane0.genpd), 0);
	KUNIT_ASSERT_EQ(test, t->word, 0U);

	for (i = 0; i < ARRAY_SIZE(ends); i++) {
		apple_sleep_test_ane0_wake(test, t);
		KUNIT_ASSERT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
		nb->notifier_call(nb, PM_SUSPEND_PREPARE, NULL);
		KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
		nb->notifier_call(nb, ends[i], NULL);
		KUNIT_EXPECT_EQ(test, t->word, 0U);
	}

	/* A refused sleep never raised it. */
	i = t->lowers;
	nb->notifier_call(nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, t->lowers, i);

	/* A domain someone else has on keeps it on. */
	apple_sleep_test_ane0_wake(test, t);
	*apple_sleep_test_ane_sys(t) = PS_ACTUAL | PS_TARGET;
	nb->notifier_call(nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	*apple_sleep_test_ane_sys(t) = PS_FLAGS;

	/* After syscore shutdown sets held, pm_notify must not lower it. */
	t->ane0.syscore.ops->shutdown(t->ane0.syscore.data);
	i = t->lowers;
	nb->notifier_call(nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, t->lowers, i);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
}

/* A lower that times out recovers to on; if recovery fails too, return 0 so genpd retries on. */
static void apple_sleep_test_ane0_lower_timeout(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);

	/* Lower clears BUSY immediately but leaves a non-zero word so power-off times out. */
	t->lower_reads = 1;
	t->raise_reads = 1;
	t->lower_stuck = CLUSTER_UP_DONE;
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_off(&t->ane0.genpd), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_EXPECT_EQ(test, t->raises, 1U);

	/* If the complex stays busy and re-enable also fails, let genpd record it off. */
	t->lower_stuck = 0;
	t->lower_reads = UINT_MAX;
	t->raise_reads = UINT_MAX;
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_off(&t->ane0.genpd), 0);
}

/* try_lower recovers to on after a timeout and aborts cleanly if power_on races the poll. */
static void apple_sleep_test_ane0_try_lower(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);

	/* Timeout on lower triggers recovery enable while seq is unchanged. */
	t->lower_reads = 1;
	t->raise_reads = 1;
	t->lower_stuck = CLUSTER_UP_DONE;
	t6000_ane0_try_lower(&t->ane0);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_EXPECT_EQ(test, t->raises, 1U);
	KUNIT_EXPECT_FALSE(test, t->ane0.genpd_on);

	/* Concurrent power_on during the sleeping poll waits out BUSY and wins via seq. */
	t->lower_stuck = 0;
	t->lower_reads = 3;
	t->raise_reads = 1;
	t->raise_on_read = 2;
	t6000_ane0_try_lower(&t->ane0);
	KUNIT_EXPECT_EQ(test, t->raise_on_read, 0U);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	KUNIT_EXPECT_TRUE(test, t->ane0.genpd_on);
	KUNIT_EXPECT_EQ(test, t->raises, 2U);
}

struct apple_sleep_test_ane0_child {
	struct generic_pm_domain *parent;
	struct generic_pm_domain child;
};

static void apple_sleep_test_ane_child_unlink(void *data)
{
	struct apple_sleep_test_ane0_child *c = data;

	WARN_ON(pm_genpd_remove_subdomain(c->parent, &c->child));
}

static void apple_sleep_test_ane0_restore_retained(void *data)
{
	t6000_ane0_retained = data;
}

/*
 * Unwind while ane_sys has a child subdomain retains ane0_complex with hardware on:
 * subsequent ane_sys power-on must succeed without -ENODEV or touching freed sleep state.
 */
static void apple_sleep_test_ane0_release_retained(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);
	struct t6000_ane0 *saved_retained = t6000_ane0_retained;
	struct apple_sleep_test_ane0_child *child;
	struct device *ane;

	child = kunit_kzalloc(test, sizeof(*child), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, child);
	child->parent = &t->ane_sys;
	child->child.name = "kunit-ane-sys-cpu";
	child->child.flags = GENPD_FLAG_IRQ_SAFE | GENPD_FLAG_NO_STAY_ON |
			     GENPD_FLAG_NO_SYNC_STATE;
	KUNIT_ASSERT_EQ(test, pm_genpd_init(&child->child, NULL, true), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_genpd_remove,
							&child->child), 0);
	KUNIT_ASSERT_EQ(test, pm_genpd_add_subdomain(&t->ane_sys, &child->child), 0);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test, apple_sleep_test_ane_child_unlink,
							child), 0);
	ane = apple_sleep_test_ane0_consumer(test, &child->child);
	KUNIT_ASSERT_EQ(test, kunit_add_action_or_reset(test,
							apple_sleep_test_ane0_restore_retained,
							saved_retained), 0);

	/* Start with ANE0 lowered and genpd OFF; child subdomain blocks detach with -EBUSY. */
	t6000_ane0_try_lower(&t->ane0);
	KUNIT_ASSERT_EQ(test, t->word, 0U);
	KUNIT_EXPECT_EQ(test, pm_genpd_remove_subdomain(&t->ane0.genpd, &t->ane_sys), -EBUSY);
	KUNIT_EXPECT_FALSE(test, t6000_ane0_release(&t->sleep, &t->ane0));
	KUNIT_EXPECT_PTR_EQ(test, t6000_ane0_retained, &t->ane0);
	KUNIT_EXPECT_TRUE(test, t->ane0.held);
	KUNIT_EXPECT_NULL(test, t->ane0.sleep);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));

	/* Clear the sleep mappings; consumer power-on must succeed without touching sleep. */
	t->sleep.cluster = NULL;
	t->sleep.ps = NULL;
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(ane), 0);
	KUNIT_EXPECT_EQ(test, *apple_sleep_test_ane_sys(t), (u32)(PS_ACTUAL | PS_TARGET));
	KUNIT_EXPECT_EQ(test, t->unpowered, 0U);
	KUNIT_ASSERT_EQ(test, pm_runtime_put_sync_suspend(ane), 0);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
	t->ane0.pm_nb.notifier_call(&t->ane0.pm_nb, PM_POST_SUSPEND, NULL);
	KUNIT_EXPECT_EQ(test, t->word, (u32)(CLUSTER_ON | CLUSTER_UP_DONE));
}

/* If the final hold enable fails, later power-on refuses rather than exposing a dark complex. */
static void apple_sleep_test_ane0_hold_failed(struct kunit *test)
{
	struct apple_sleep_test_ane0 *t = apple_sleep_test_ane0_init(test);

	t->word = 0;
	t->raise_reads = UINT_MAX;
	t->ane0.syscore.ops->shutdown(t->ane0.syscore.data);
	KUNIT_EXPECT_FALSE(test, t->ane0.held);
	KUNIT_EXPECT_NULL(test, t->ane0.sleep);
	KUNIT_EXPECT_EQ(test, t->ane0.genpd.power_on(&t->ane0.genpd), -ENODEV);
}

static void apple_sleep_test_t8142_radio_cg(struct kunit *test)
{
	struct apple_sleep *s;
	u32 *port, *lane;

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	port = kunit_kcalloc(test, 0x900 / sizeof(u32), sizeof(u32), GFP_KERNEL);
	lane = kunit_kcalloc(test, 1, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	KUNIT_ASSERT_NOT_NULL(test, port);
	KUNIT_ASSERT_NOT_NULL(test, lane);

	s->radio_port = (void __iomem *)port;
	s->radio_lane = (void __iomem *)lane;

	/* 1. Both APPCLK and REFCLK gating active before sleep: both restored. */
	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001;
	*lane = 0x23000663 | RADIO_LANE_CGEN;
	sleep_radio_save_cg(s);
	KUNIT_EXPECT_TRUE(test, s->radio_appclk_cg);
	KUNIT_EXPECT_TRUE(test, s->radio_lane_cgen);

	/* Simulate apple_sleep_radio_train() leaving CGDIS set and CGEN clear. */
	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001 | RADIO_PORT_APPCLK_CGDIS;
	*lane = 0x2300066f;
	sleep_radio_restore_cg(s);
	KUNIT_EXPECT_EQ(test, port[RADIO_PORT_APPCLK / sizeof(u32)], 0x00100001U);
	KUNIT_EXPECT_EQ(test, *lane, 0x2300066fU | RADIO_LANE_CGEN);

	/* 2. Neither active before sleep: restore leaves both disabled. */
	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001 | RADIO_PORT_APPCLK_CGDIS;
	*lane = 0x2300066f;
	sleep_radio_save_cg(s);
	KUNIT_EXPECT_FALSE(test, s->radio_appclk_cg);
	KUNIT_EXPECT_FALSE(test, s->radio_lane_cgen);

	sleep_radio_restore_cg(s);
	KUNIT_EXPECT_EQ(test, port[RADIO_PORT_APPCLK / sizeof(u32)],
			0x00100001U | RADIO_PORT_APPCLK_CGDIS);
	KUNIT_EXPECT_EQ(test, *lane, 0x2300066fU);

	/* 3. Only APPCLK gating active: REFCLK gating stays disabled. */
	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001;
	*lane = 0x2300066f;
	sleep_radio_save_cg(s);
	KUNIT_EXPECT_TRUE(test, s->radio_appclk_cg);
	KUNIT_EXPECT_FALSE(test, s->radio_lane_cgen);

	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001 | RADIO_PORT_APPCLK_CGDIS;
	*lane = 0x2300066f;
	sleep_radio_restore_cg(s);
	KUNIT_EXPECT_EQ(test, port[RADIO_PORT_APPCLK / sizeof(u32)], 0x00100001U);
	KUNIT_EXPECT_EQ(test, *lane, 0x2300066fU);

	/* 4. Only REFCLK gating active: APPCLK_CGDIS stays set. */
	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001 | RADIO_PORT_APPCLK_CGDIS;
	*lane = 0x23000663 | RADIO_LANE_CGEN;
	sleep_radio_save_cg(s);
	KUNIT_EXPECT_FALSE(test, s->radio_appclk_cg);
	KUNIT_EXPECT_TRUE(test, s->radio_lane_cgen);

	port[RADIO_PORT_APPCLK / sizeof(u32)] = 0x00100001 | RADIO_PORT_APPCLK_CGDIS;
	*lane = 0x2300066f;
	sleep_radio_restore_cg(s);
	KUNIT_EXPECT_EQ(test, port[RADIO_PORT_APPCLK / sizeof(u32)],
			0x00100001U | RADIO_PORT_APPCLK_CGDIS);
	KUNIT_EXPECT_EQ(test, *lane, 0x2300066fU | RADIO_LANE_CGEN);
}

enum { T6000_SAVE_TEST_DOMAINS = 6 };

struct apple_sleep_test_t6000_saved {
	struct t6000_sleep sleep;
	struct t6000_domain domains[T6000_SAVE_TEST_DOMAINS];
};

static void apple_sleep_test_t6000_domains_restore(void *data)
{
	struct apple_sleep_test_t6000_saved *saved = data;

	t6000_sleep = saved->sleep;
	memcpy(t6000_domains, saved->domains, sizeof(saved->domains));
}

static void apple_sleep_test_t6000_auto_gated_save(struct kunit *test)
{
	struct apple_sleep_test_t6000_saved *saved;
	u32 regs[T6000_SAVE_TEST_DOMAINS] = {
		PS_AUTO_ENABLE | 0xf,				/* auto-gated display FE */
		PS_AUTO_ENABLE | 0xf,				/* auto-gated SIO/fabric */
		PS_AUTO_ENABLE | FIELD_PREP(PS_ACTUAL, 4) | 0xf, /* clock-gated */
		PS_AUTO_ENABLE,					/* TARGET=0, off */
		0xf,						/* TARGET=0xf, no AUTO_ENABLE */
		PS_AUTO_ENABLE | 4,				/* intermediate TARGET=4 */
	};

	if (t6000_sleep.ptd || t6000_sleep.ndomains)
		kunit_skip(test, "live t6000 sleep state present");

	saved = kunit_kzalloc(test, sizeof(*saved), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, saved);
	saved->sleep = t6000_sleep;
	memcpy(saved->domains, t6000_domains, sizeof(saved->domains));
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_t6000_domains_restore,
						  saved), 0);

	memset(&t6000_sleep, 0, sizeof(t6000_sleep));
	memset(t6000_domains, 0, sizeof(saved->domains));
	t6000_sleep.ndomains = T6000_SAVE_TEST_DOMAINS;
	for (unsigned int i = 0; i < T6000_SAVE_TEST_DOMAINS; i++)
		t6000_domains[i].reg = (void __iomem __force *)&regs[i];
	t6000_domains[0].save_at_begin = true;

	/* T6000 promotes auto-gated TARGET=0xf domains at both .begin and commit. */
	t6000_domains_save(true);
	KUNIT_EXPECT_EQ(test, t6000_domains[0].saved, PS_AUTO_ENABLE | PS_ACTUAL | 0xf);
	KUNIT_EXPECT_EQ(test, t6000_domains[1].saved, 0U);
	t6000_domains_save(false);
	KUNIT_EXPECT_EQ(test, t6000_domains[1].saved, PS_AUTO_ENABLE | PS_ACTUAL | 0xf);
	KUNIT_EXPECT_EQ(test, t6000_domains[2].saved, regs[2]);
	KUNIT_EXPECT_EQ(test, t6000_domains[3].saved, regs[3]);
	KUNIT_EXPECT_EQ(test, t6000_domains[4].saved, regs[4]);
	KUNIT_EXPECT_EQ(test, t6000_domains[5].saved, regs[5]);

	/* T6001 leaves the raw snapshot words unchanged. */
	t6000_sleep.is_t6001 = true;
	t6000_domains_save(true);
	t6000_domains_save(false);
	for (unsigned int i = 0; i < T6000_SAVE_TEST_DOMAINS; i++)
		KUNIT_EXPECT_EQ(test, t6000_domains[i].saved, regs[i]);
}

#if IS_ENABLED(CONFIG_OF_DYNAMIC)
/*
 * Verify single-PMGR driver_down tracking (used by T8103 and other single-"ps"
 * SoCs), apple_sleep_domain_on(), tracking-only apple_sleep_domain_track(),
 * and apple_sleep_domain_hold() including offset-0 power-controller words.
 */
struct apple_sleep_test_raise_start_ctx {
	u32 *fake_ps;
	unsigned int calls;
	u32 last_offset;
	int ret;
};

static int apple_sleep_test_ps_raise_start_stub(struct apple_sleep *s, u32 offset)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_sleep_test_raise_start_ctx *ctx = test->priv;
	u32 val = ctx->fake_ps[offset / sizeof(u32)];

	ctx->calls++;
	ctx->last_offset = offset;
	val = (val & ~(PS_AUTO_ENABLE | GENMASK(11, 0))) | PS_TARGET;
	if (!ctx->ret)
		val |= PS_ACTUAL;
	ctx->fake_ps[offset / sizeof(u32)] = val;
	return ctx->ret;
}

static void apple_sleep_test_domain_track_hold_on(struct kunit *test)
{
	struct apple_sleep_test_raise_start_ctx raise_ctx = {};
	static atomic_t instance = ATOMIC_INIT(0);
	static const u32 ps_reg[2] = { 0x7f300000, 0x1000 };
	static const u32 zero_reg[2] = { 0, 4 };
	static const u32 fe_reg[2] = { 0x368, 4 };
	static const u32 cpu_reg[2] = { 0x378, 4 };
	struct apple_sleep_test_cs *tree;
	struct device_node *box, *pmgr, *sleep_np, *zero_pd, *fe_pd, *cpu_pd;
	struct apple_sleep_soc *soc;
	struct apple_sleep *s, *saved;
	struct device *dev;
	u32 *fake_ps;
	char name[48];
	int id;

	if (!of_root)
		kunit_skip(test, "no device tree");

	tree = kunit_kzalloc(test, sizeof(*tree), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tree);
	of_changeset_init(&tree->cs);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_cs_release, tree), 0);

	id = atomic_inc_return(&instance);
	snprintf(name, sizeof(name), "kunit-sleep-drvdown-%d", id);
	box = apple_sleep_test_node(test, &tree->cs, of_root, name);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, box, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_bool(&tree->cs, box, "ranges"), 0);

	pmgr = apple_sleep_test_node(test, &tree->cs, box, "power-management@7f300000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pmgr, "#address-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32(&tree->cs, pmgr, "#size-cells", 1), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, pmgr, "reg",
							      ps_reg, ARRAY_SIZE(ps_reg)), 0);

	zero_pd = apple_sleep_test_node(test, &tree->cs, pmgr, "power-controller@0");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, zero_pd, "reg",
							      zero_reg, ARRAY_SIZE(zero_reg)), 0);
	fe_pd = apple_sleep_test_node(test, &tree->cs, pmgr, "power-controller@368");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, fe_pd, "reg",
							      fe_reg, ARRAY_SIZE(fe_reg)), 0);
	cpu_pd = apple_sleep_test_node(test, &tree->cs, pmgr, "power-controller@378");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, cpu_pd, "reg",
							      cpu_reg, ARRAY_SIZE(cpu_reg)), 0);

	sleep_np = apple_sleep_test_node(test, &tree->cs, box, "sleep-controller@7f300000");
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_string(&tree->cs, sleep_np, "reg-names",
							   "ps"), 0);
	KUNIT_ASSERT_EQ(test, of_changeset_add_prop_u32_array(&tree->cs, sleep_np, "reg",
							      ps_reg, ARRAY_SIZE(ps_reg)), 0);

	KUNIT_ASSERT_EQ(test, of_changeset_apply(&tree->cs), 0);
	tree->applied = true;

	dev = kunit_device_register(test, "kunit-apple-sleep-drvdown");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	dev->of_node = sleep_np;

	fake_ps = kunit_kzalloc(test, 0x1000, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake_ps);
	fake_ps[0x368 / sizeof(u32)] = 0x00002300;
	fake_ps[0x378 / sizeof(u32)] = 0x0f040300;

	soc = kunit_kzalloc(test, sizeof(*soc), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, soc);

	s = kunit_kzalloc(test, sizeof(*s), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s);
	s->dev = dev;
	s->soc = soc;
	s->ps = (void __iomem __force *)fake_ps;
	KUNIT_ASSERT_EQ(test, of_address_to_resource(sleep_np, 0, &s->ps_res), 0);
	s->driver_down = devm_bitmap_zalloc(dev, resource_size(&s->ps_res) / 4, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->driver_down);

	saved = apple_sleep;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, apple_sleep_test_global_restore, saved),
			0);
	apple_sleep = s;

	KUNIT_EXPECT_EQ(test, apple_sleep_domain_check(zero_pd), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_check(cpu_pd), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_check(fe_pd), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(cpu_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(fe_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_on(cpu_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_full(cpu_pd));

	/* Hardware PS_AUTO_ENABLE retention (PS_ACTUAL == 4): on, not full. */
	fake_ps[0x378 / sizeof(u32)] = 0x1404024f;
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_on(cpu_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_full(cpu_pd));

	/* Tracking-only helper records/clears driver_down without touching PMGR MMIO. */
	fake_ps[0x368 / sizeof(u32)] = 0x00002300;
	fake_ps[0x378 / sizeof(u32)] = 0x0f040300;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(NULL, false), -EINVAL);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, true), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(fe_pd, true), 0);
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_is_down(cpu_pd));
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_is_down(fe_pd));
	KUNIT_EXPECT_EQ(test, fake_ps[0x368 / sizeof(u32)], 0x00002300U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x0f040300U);

	/* Clearing tracking on powered-off domains leaves PMGR words untouched. */
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(fe_pd, false), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, false), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(fe_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(cpu_pd));
	KUNIT_EXPECT_EQ(test, fake_ps[0x368 / sizeof(u32)], 0x00002300U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x0f040300U);

	/* Clearing tracking on already-on domains leaves PS_AUTO_ENABLE untouched. */
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, true), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(fe_pd, true), 0);
	fake_ps[0x368 / sizeof(u32)] = 0x000020ff;
	fake_ps[0x378 / sizeof(u32)] = 0x140400ff;
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_on(cpu_pd));
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_full(cpu_pd));
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(fe_pd, false), 0);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, false), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(fe_pd));
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(cpu_pd));
	KUNIT_EXPECT_EQ(test, fake_ps[0x368 / sizeof(u32)], 0x000020ffU);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x140400ffU);

	/* apple_sleep_domain_set() drives PMGR + driver_down on single-ps SoCs. */
	fake_ps[0x378 / sizeof(u32)] = 0x0f040300;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_set(cpu_pd, false), 0);
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_is_down(cpu_pd));
	fake_ps[0x378 / sizeof(u32)] = 0x140400ff;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_set(cpu_pd, true), 0);
	KUNIT_EXPECT_FALSE(test, apple_sleep_domain_is_down(cpu_pd));

	/*
	 * apple_sleep_domain_hold() raises an auto-retained domain to full power
	 * with PS_AUTO_ENABLE clear, restores PS_AUTO_ENABLE on explicit release,
	 * handles offset-0 power-controller words consistently with sleep_ps_offset(),
	 * and restores PS_AUTO_ENABLE if the raise times out.
	 */
	raise_ctx.fake_ps = fake_ps;
	test->priv = &raise_ctx;
	kunit_activate_static_stub(test, sleep_ps_raise_start_at,
				   apple_sleep_test_ps_raise_start_stub);

	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(NULL, true), -EINVAL);

	/* Retained domain (PS_AUTO_ENABLE=1, PS_ACTUAL=4): raises and holds AUTO clear. */
	fake_ps[0x378 / sizeof(u32)] = 0x1404024f;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, true), 1);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 1U);
	KUNIT_EXPECT_EQ(test, raise_ctx.last_offset, 0x378U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)] & PS_AUTO_ENABLE, 0U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PS_ACTUAL, fake_ps[0x378 / sizeof(u32)]), 0xfU);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)] & GENMASK(27, 24), 0x04000000U);

	/* Explicit release re-enables PS_AUTO_ENABLE while keeping PS_MIN intact. */
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, false), 0);
	KUNIT_EXPECT_NE(test, fake_ps[0x378 / sizeof(u32)] & PS_AUTO_ENABLE, 0U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)] & GENMASK(27, 24), 0x04000000U);

	/* Offset-0 domain is also raised and released (not treated as an absent sentinel). */
	fake_ps[0] = 0x1404024f;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(zero_pd, true), 1);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 2U);
	KUNIT_EXPECT_EQ(test, raise_ctx.last_offset, 0U);
	KUNIT_EXPECT_EQ(test, fake_ps[0] & PS_AUTO_ENABLE, 0U);
	KUNIT_EXPECT_EQ(test, FIELD_GET(PS_ACTUAL, fake_ps[0]), 0xfU);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(zero_pd, false), 0);
	KUNIT_EXPECT_NE(test, fake_ps[0] & PS_AUTO_ENABLE, 0U);

	/* Full domain with PS_AUTO_ENABLE=1 still clears AUTO_ENABLE and returns 1. */
	fake_ps[0x378 / sizeof(u32)] = 0x140400ff;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, true), 1);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 3U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)] & PS_AUTO_ENABLE, 0U);

	/* Full domain without PS_AUTO_ENABLE (e.g. dispext_fe) is a no-op returning 0. */
	fake_ps[0x368 / sizeof(u32)] = 0x000020ff;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(fe_pd, true), 0);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 3U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x368 / sizeof(u32)], 0x000020ffU);

	/* Raise timeout on an auto-retained domain restores PS_AUTO_ENABLE. */
	fake_ps[0x378 / sizeof(u32)] = 0x1404024f;
	raise_ctx.ret = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, true), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 4U);
	KUNIT_EXPECT_NE(test, fake_ps[0x378 / sizeof(u32)] & PS_AUTO_ENABLE, 0U);
	raise_ctx.ret = 0;

	/* Powered-off domain (PS_ACTUAL == 0) is rejected without powering it on. */
	fake_ps[0x378 / sizeof(u32)] = 0x04040300;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 4U);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x04040300U);

	/* Release on a powered-off domain never raises it or sets PS_AUTO_ENABLE. */
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, false), 0);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x04040300U);

	/* Driver-down domain is rejected on hold and untouched on release. */
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, true), 0);
	fake_ps[0x378 / sizeof(u32)] = 0x1404024f;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, raise_ctx.calls, 4U);
	KUNIT_EXPECT_TRUE(test, apple_sleep_domain_is_down(cpu_pd));
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x1404024fU);
	fake_ps[0x378 / sizeof(u32)] = 0x040400ff;
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_hold(cpu_pd, false), 0);
	KUNIT_EXPECT_EQ(test, fake_ps[0x378 / sizeof(u32)], 0x040400ffU);
	KUNIT_EXPECT_EQ(test, apple_sleep_domain_track(cpu_pd, false), 0);
}
#endif

static struct kunit_case apple_sleep_test_cases[] = {
	KUNIT_CASE(apple_sleep_test_s2idle_state),
	KUNIT_CASE(apple_sleep_test_t6031_ane),
	KUNIT_CASE(apple_sleep_test_adt_ps),
	KUNIT_CASE(apple_sleep_test_adt_profiles),
	KUNIT_CASE(apple_sleep_test_ane0_runtime),
	KUNIT_CASE(apple_sleep_test_ane0_member_on),
	KUNIT_CASE(apple_sleep_test_ane0_stuck),
	KUNIT_CASE(apple_sleep_test_ane0_sleep),
	KUNIT_CASE(apple_sleep_test_ane0_wake_unused),
	KUNIT_CASE(apple_sleep_test_ane0_lower_timeout),
	KUNIT_CASE(apple_sleep_test_ane0_try_lower),
	KUNIT_CASE(apple_sleep_test_ane0_release_retained),
	KUNIT_CASE(apple_sleep_test_ane0_hold_failed),
	KUNIT_CASE(apple_sleep_test_ave_boot_cycle),
	KUNIT_CASE(apple_sleep_test_ave_pd_quiesced_callbacks),
	KUNIT_CASE(apple_sleep_test_restore_pins_hid_enable),
#if IS_ENABLED(CONFIG_OF_DYNAMIC) && IS_ENABLED(CONFIG_PM_GENERIC_DOMAINS_OF)
	KUNIT_CASE(apple_sleep_test_ave_pd_defer_no_uaf),
#endif
#if IS_ENABLED(CONFIG_OF_DYNAMIC)
	KUNIT_CASE(apple_sleep_test_domain_track_hold_on),
	KUNIT_CASE(apple_sleep_test_map_displays_unwind),
	KUNIT_CASE(apple_sleep_test_map_apcie_fallback_and_unwind),
	KUNIT_CASE(apple_sleep_test_map_pins_and_debug_port_unwind),
	KUNIT_CASE(apple_sleep_test_gate_prepare_refcount_and_release),
	KUNIT_CASE(apple_sleep_test_panel_refused_handoff),
	KUNIT_CASE(apple_sleep_test_panel_handed_over),
	KUNIT_CASE(apple_sleep_test_panel_desktop),
	KUNIT_CASE(apple_sleep_test_panel_framebuffer),
	KUNIT_CASE(apple_sleep_test_panel_late_handoff),
#endif
	KUNIT_CASE(apple_sleep_test_t8103_commit_restore),
	KUNIT_CASE(apple_sleep_test_t8103_atc_restore),
	KUNIT_CASE(apple_sleep_test_t8112_acc_restore),
	KUNIT_CASE(apple_sleep_test_t8103_acc_boot_restore),
	KUNIT_CASE(apple_sleep_test_t8103_ans_fabric),
	KUNIT_CASE(apple_sleep_test_t6020_ans),
	KUNIT_CASE(apple_sleep_test_t8103_pmp_stopped),
	KUNIT_CASE(apple_sleep_test_t8103_slp_ddr_policy),
	KUNIT_CASE(apple_sleep_test_engine_reset_power),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_eligibility),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_dvfs),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_cpm_boot),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_hw_cycle),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_s2r_hibernation),
	KUNIT_CASE(apple_sleep_test_t6050_cluster_ane_notify),
	KUNIT_CASE(apple_sleep_test_layout),
	KUNIT_CASE(apple_sleep_test_t6050),
	KUNIT_CASE(apple_sleep_test_j716c_inventory),
	KUNIT_CASE(apple_sleep_test_unavailable),
	KUNIT_CASE(apple_sleep_test_j716c_full),
	KUNIT_CASE(apple_sleep_test_j714s_unchanged),
	KUNIT_CASE(apple_sleep_test_region_rejects_bad_inventory),
	KUNIT_CASE(apple_sleep_test_t6001_inventory),
	KUNIT_CASE(apple_sleep_test_known_profiles),
	KUNIT_CASE(apple_sleep_test_ops),
	KUNIT_CASE(apple_sleep_test_words),
	KUNIT_CASE(apple_sleep_test_books),
	KUNIT_CASE(apple_sleep_test_wake_names),
	KUNIT_CASE(apple_sleep_test_wdt_handoff),
	KUNIT_CASE(apple_sleep_test_t6030_spmi_parity),
	KUNIT_CASE(apple_sleep_test_t6050_spmi_ack),
	KUNIT_CASE(apple_sleep_test_apcie_slots),
	KUNIT_CASE(apple_sleep_test_apcie_lane_cfg),
	KUNIT_CASE(apple_sleep_test_t6040_wdt_span),
	KUNIT_CASE(apple_sleep_test_t6040_wake_masks),
	KUNIT_CASE(apple_sleep_test_t6040_gp_port_stop),
	KUNIT_CASE(apple_sleep_test_slp_ddr_voters),
	KUNIT_CASE(apple_sleep_test_t8103_gates),
	KUNIT_CASE(apple_sleep_test_t8103_legacy_fw_policy),
	KUNIT_CASE(apple_sleep_test_coproc_lowers),
	KUNIT_CASE(apple_sleep_test_coproc_quiesced),
	KUNIT_CASE(apple_sleep_test_s2idle_safety),
	KUNIT_CASE(apple_sleep_test_t8132_amcc1_stop),
	KUNIT_CASE(apple_sleep_test_external_dark_wake),
	KUNIT_CASE(apple_sleep_test_plug_wake),
	KUNIT_CASE(apple_sleep_test_lid_closed_mtp_dock_dark_wake),
	KUNIT_CASE(apple_sleep_test_disabled_gate),
	KUNIT_CASE(apple_sleep_test_ultra_votes),
	KUNIT_CASE(apple_sleep_test_ultra_spmi),
	KUNIT_CASE(apple_sleep_test_ultra_group),
	KUNIT_CASE(apple_sleep_test_ultra_retry),
	KUNIT_CASE(apple_sleep_test_ultra_siblings),
	KUNIT_CASE(apple_sleep_test_ultra_siblings_timeout),
	KUNIT_CASE(apple_sleep_test_ultra_tables),
	KUNIT_CASE(apple_sleep_test_ultra_stack),
	KUNIT_CASE(apple_sleep_test_ultra_wake),
	KUNIT_CASE(apple_sleep_test_ultra_late),
	KUNIT_CASE(apple_sleep_test_ultra_gpio),
	KUNIT_CASE(apple_sleep_test_ultra_aura),
	KUNIT_CASE(apple_sleep_test_ultra_storage),
	KUNIT_CASE(apple_sleep_test_ultra_loader),
	KUNIT_CASE(apple_sleep_test_ultra_hold),
	KUNIT_CASE(apple_sleep_test_ultra_engine),
	KUNIT_CASE(apple_sleep_test_ultra_isolated),
	KUNIT_CASE(apple_sleep_test_ultra_restart),
	KUNIT_CASE(apple_sleep_test_ultra_vector),
	KUNIT_CASE(apple_sleep_test_ultra_floor_status),
	KUNIT_CASE(apple_sleep_test_ultra_masked_floor),
	KUNIT_CASE(apple_sleep_test_ultra_live_floor),
	KUNIT_CASE(apple_sleep_test_ultra_pmp_entry),
	KUNIT_CASE(apple_sleep_test_ultra_pmp_words),
	KUNIT_CASE(apple_sleep_test_node_takes_deep),
	KUNIT_CASE(apple_sleep_test_ultra_idle_pair),
	KUNIT_CASE(apple_sleep_test_ultra_auss),
	KUNIT_CASE(apple_sleep_test_ultra_status),
	KUNIT_CASE(apple_sleep_test_peripheral_layout),
	KUNIT_CASE(apple_sleep_test_gp_quiet),
	KUNIT_CASE(apple_sleep_test_gp_leaf_power),
	KUNIT_CASE(apple_sleep_test_gp_hold),
	KUNIT_CASE(apple_sleep_test_gp_pair),
	KUNIT_CASE(apple_sleep_test_gp_reset_ready),
	KUNIT_CASE(apple_sleep_test_gp_power),
	KUNIT_CASE(apple_sleep_test_gp_retained),
	KUNIT_CASE(apple_sleep_test_gp_match),
	KUNIT_CASE(apple_sleep_test_ultra_latches),
	KUNIT_CASE(apple_sleep_test_bridge_baseline),
	KUNIT_CASE(apple_sleep_test_sync_idle),
	KUNIT_CASE(apple_sleep_test_ultra_audit),
	KUNIT_CASE(apple_sleep_test_ultra_plan),
	KUNIT_CASE(apple_sleep_test_ultra_recover),
	KUNIT_CASE(apple_sleep_test_ultra_sequence),
	KUNIT_CASE(apple_sleep_test_t6050_ultra_topology),
	KUNIT_CASE(apple_sleep_test_ultra_ans_deadline),
	KUNIT_CASE(apple_sleep_test_ultra_display_rollback),
	KUNIT_CASE(apple_sleep_test_t6050_external_banks),
	KUNIT_CASE(apple_sleep_test_t6031_topology),
	KUNIT_CASE(apple_sleep_test_t8152_topology),
	KUNIT_CASE(apple_sleep_test_t8152_pcie_start),
	KUNIT_CASE(apple_sleep_test_mbox_lost_veto),
	KUNIT_CASE(apple_sleep_test_unbound_coproc_veto),
	KUNIT_CASE(apple_sleep_test_driver_veto),
	KUNIT_CASE(apple_sleep_test_t6040_require_enclave),
	KUNIT_CASE(apple_sleep_test_t8142_alarm),
	KUNIT_CASE(apple_sleep_test_t6040_gp_port_active),
	KUNIT_CASE(apple_sleep_test_check_before_stage),
	KUNIT_CASE(apple_sleep_test_t6050_refused),
	KUNIT_CASE(apple_sleep_test_t6040_refused),
	KUNIT_CASE(apple_sleep_test_smc_look),
	KUNIT_CASE(apple_sleep_test_ultra_alarm_failure),
	KUNIT_CASE_PARAM(apple_sleep_test_event_alarm, apple_sleep_test_rtc_gen_params),
	KUNIT_CASE(apple_sleep_test_t8142_event_wake),
	KUNIT_CASE(apple_sleep_test_t8142_alarm_params),
	KUNIT_CASE(apple_sleep_test_t8103_pmu_xfer),
	KUNIT_CASE(apple_sleep_test_t8103_event_alarm),
	KUNIT_CASE(apple_sleep_test_t8142_radio_cg),
	KUNIT_CASE(apple_sleep_test_t6000_auto_gated_save),
	{}
};

static struct kunit_suite apple_sleep_test_suite = {
	.name = "apple-sleep-soc-data",
	.test_cases = apple_sleep_test_cases,
};
kunit_test_suite(apple_sleep_test_suite);
