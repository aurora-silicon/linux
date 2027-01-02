// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the Apple SMC hwmon driver: channel numbering of the
 * temperature sensors, which thermal zones depend on, and manual fan control
 * by userspace.
 *
 * Included by macsmc-hwmon.c.
 */

#include <kunit/device.h>
#include <kunit/of.h>
#include <kunit/platform_device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>

/* What macsmc_hwmon_create_sensor() leaves behind for one node. */
static void macsmc_hwmon_test_add(struct macsmc_hwmon_sensors *temp,
				  const char *key, int create_ret)
{
	struct macsmc_hwmon_sensor *sensor = &temp->sensors[temp->count];

	sensor->macsmc_key = _SMC_KEY(key);
	strscpy_pad(sensor->label, key, sizeof(sensor->label));
	macsmc_hwmon_add_temp_channel(temp, create_ret);
}

/* A node that fails to set up keeps its channel; later channels do not move. */
static void macsmc_hwmon_test_failed_temp_keeps_slot(struct kunit *test)
{
	struct macsmc_hwmon_sensor sensors[3] = {};
	struct macsmc_hwmon hwmon = {
		.temp = { .sensors = sensors },
	};
	u32 configs[ARRAY_SIZE(sensors) + 1] = {};

	macsmc_hwmon_test_add(&hwmon.temp, "Te05", 0);
	macsmc_hwmon_test_add(&hwmon.temp, "Te0S", -EINVAL);
	macsmc_hwmon_test_add(&hwmon.temp, "Tp01", 0);

	KUNIT_ASSERT_EQ(test, hwmon.temp.count, 3);
	KUNIT_EXPECT_EQ(test, sensors[0].macsmc_key, _SMC_KEY("Te05"));
	KUNIT_EXPECT_EQ(test, sensors[2].macsmc_key, _SMC_KEY("Tp01"));

	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_input, 0), 0444);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_input, 1), 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_label, 1), 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_input, 2), 0444);

	/* A zero entry would end the channel list at the failed sensor. */
	macsmc_hwmon_populate_configs(configs, &hwmon.temp);
	KUNIT_EXPECT_NE(test, configs[0], 0);
	KUNIT_EXPECT_NE(test, configs[1], 0);
	KUNIT_EXPECT_NE(test, configs[2], 0);
	KUNIT_EXPECT_EQ(test, configs[3], 0);
}

static void macsmc_hwmon_test_temp_label(struct kunit *test)
{
	struct macsmc_hwmon_sensor sensors[2] = {};
	struct macsmc_hwmon hwmon = {
		.temp = { .sensors = sensors },
	};

	macsmc_hwmon_test_add(&hwmon.temp, "Tp05", 0);
	sensors[1].macsmc_key = _SMC_KEY("Tp09");
	macsmc_hwmon_add_temp_channel(&hwmon.temp, 0);

	KUNIT_ASSERT_EQ(test, hwmon.temp.count, 2);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_label, 0), 0444);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_label, 1), 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(&hwmon, hwmon_temp,
						      hwmon_temp_input, 1), 0444);
}

/* The channel a gated die key joins the zone through (see populate_sensors). */
static void macsmc_hwmon_test_find_temp(struct kunit *test)
{
	struct macsmc_hwmon_sensor sensors[3] = {};
	struct macsmc_hwmon hwmon = {
		.temp = { .sensors = sensors },
	};

	macsmc_hwmon_test_add(&hwmon.temp, "Te05", 0);
	macsmc_hwmon_test_add(&hwmon.temp, "Tg0e", -EINVAL);
	macsmc_hwmon_test_add(&hwmon.temp, "Tg0f", 0);

	KUNIT_EXPECT_PTR_EQ(test, macsmc_hwmon_find_temp(&hwmon, SMC_KEY(Tg0f)),
			    &sensors[2]);
	KUNIT_EXPECT_PTR_EQ(test, macsmc_hwmon_find_temp(&hwmon, SMC_KEY(Te05)),
			    &sensors[0]);
	/* A node that failed to set up has no key and takes no die key. */
	KUNIT_EXPECT_NULL(test, macsmc_hwmon_find_temp(&hwmon, SMC_KEY(Tg0e)));
	KUNIT_EXPECT_NULL(test, macsmc_hwmon_find_temp(&hwmon, SMC_KEY(Tp01)));
}

#if IS_ENABLED(CONFIG_THERMAL) && IS_ENABLED(CONFIG_MFD_MACSMC_KUNIT_TEST)
#define DIE_TEST_F4_607	0x40936c8b	/* 4.607f, a GPU key with the GPU off */
#define DIE_TEST_F40	0x42200000	/* 40.0f */
#define DIE_TEST_F45_5	0x42360000	/* 45.5f */
#define DIE_TEST_F50	0x42480000	/* 50.0f */
#define DIE_TEST_FNEG127 0xc2fe0000	/* -127.0f, below lower die bound */
#define DIE_TEST_F151	0x43170000	/* 151.0f, above upper die bound */
#define DIE_TEST_FNAN	0x7fc00000	/* NaN, unavailable reading */

static u32 die_test_gpu;
static u32 die_test_opt_val;
static int die_test_opt_err;
static unsigned int die_test_reads;
static void (*die_test_on_read)(void *data);
static void *die_test_on_read_data;

static int die_test_read(struct apple_smc *smc, smc_key key, void *buf, size_t size)
{
	u32 value;

	die_test_reads++;
	if (die_test_on_read) {
		void (*cb)(void *data) = die_test_on_read;

		die_test_on_read = NULL;
		cb(die_test_on_read_data);
	}
	switch (key) {
	case __SMC_KEY('T', 'g', '0', 'f'):
		value = die_test_gpu;
		break;
	case __SMC_KEY('T', 'e', '0', '5'):
		value = DIE_TEST_F40;
		break;
	case __SMC_KEY('T', 'p', '0', '1'):
		value = DIE_TEST_F45_5;
		break;
	case __SMC_KEY('T', 'p', '0', 'n'):
	case __SMC_KEY('V', 'D', '0', 'R'):
	case __SMC_KEY('I', 'D', '0', 'R'):
	case __SMC_KEY('P', 'S', 'T', 'R'):
	case __SMC_KEY('F', '0', 'A', 'c'):
	case __SMC_KEY('F', '0', 'M', 'n'):
	case __SMC_KEY('F', '0', 'M', 'x'):
	case __SMC_KEY('F', '0', 'T', 'g'):
		if (die_test_opt_err)
			return die_test_opt_err;
		value = die_test_opt_val;
		break;
	default:
		return -EINVAL;
	}
	memcpy(buf, &value, min(size, sizeof(value)));
	return size;
}

static void die_test_sensor(struct macsmc_hwmon_sensor *sensor, smc_key key)
{
	sensor->macsmc_key = key;
	sensor->info.type_code = __SMC_KEY('f', 'l', 't', ' ');
	sensor->info.size = 4;
	sensor->die = true;
}

static void macsmc_hwmon_test_group_members(struct kunit *test)
{
	struct {
		struct macsmc_hwmon_die_group groups[2];
		struct macsmc_hwmon_sensor sensors[2];
		struct macsmc_hwmon hwmon;
	} *ctx;
	struct macsmc_hwmon *hwmon;
	const char *keys[2];

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hwmon = &ctx->hwmon;
	hwmon->temp.sensors = ctx->sensors;
	hwmon->temp.count = ARRAY_SIZE(ctx->sensors);
	hwmon->groups = ctx->groups;

	keys[0] = "Te05";
	keys[1] = "Tp0n";

	die_test_sensor(&ctx->sensors[0], _SMC_KEY("Te05"));
	die_test_sensor(&ctx->sensors[1], _SMC_KEY("Tp0n"));
	ctx->sensors[0].info.flags = APPLE_SMC_READABLE;
	ctx->sensors[1].info.flags = APPLE_SMC_READABLE;
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "", keys, 2));
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "Bad\nlabel", keys, 2));
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 0));
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, " ", keys, 2));
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 33));
	keys[1] = "T";
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	keys[1] = "Te05";
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	keys[1] = "Tf06";
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	keys[1] = "Tp0n";
	ctx->sensors[1].die = false;
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	ctx->sensors[1].die = true;
	ctx->sensors[1].info.flags |= APPLE_SMC_FUNCTION;
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	ctx->sensors[1].info.flags = 0;
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	ctx->sensors[1].info.flags = APPLE_SMC_READABLE;
	ctx->sensors[1].info.size = 2;
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	ctx->sensors[1].info.size = 4;
	ctx->sensors[1].info.type_code = SMC_KEY(ui32);
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	ctx->sensors[1].info.type_code = __SMC_KEY('f', 'l', 't', ' ');
	KUNIT_ASSERT_EQ(test, hwmon->group_count, 0);
	KUNIT_ASSERT_TRUE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	KUNIT_EXPECT_EQ(test, hwmon->group_count, 1);
}

static void macsmc_hwmon_test_group_read(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct macsmc_hwmon_sensor sensors[3];
		struct macsmc_hwmon_die_group group;
		struct macsmc_hwmon hwmon;
	} *ctx;
	static const char * const keys[] = { "Tp01", "Tp0n" };
	struct macsmc_hwmon *hwmon;
	const char *label;
	long val;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hwmon = &ctx->hwmon;
	hwmon->smc = &ctx->smc;
	spin_lock_init(&hwmon->cache_lock);
	hwmon->temp.sensors = ctx->sensors;
	hwmon->temp.count = ARRAY_SIZE(ctx->sensors);
	hwmon->groups = &ctx->group;
	hwmon->dev = kunit_device_register(test, "macsmc-group");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hwmon->dev);
	dev_set_drvdata(hwmon->dev, hwmon);
	die_test_sensor(&ctx->sensors[0], _SMC_KEY("Tp0n"));
	die_test_sensor(&ctx->sensors[1], _SMC_KEY("Tg0f"));
	die_test_sensor(&ctx->sensors[2], _SMC_KEY("Tp01"));
	ctx->sensors[0].info.flags = APPLE_SMC_READABLE;
	ctx->sensors[2].info.flags = APPLE_SMC_READABLE;
	strscpy(ctx->sensors[2].label, "SoC die Tp01");
	KUNIT_ASSERT_TRUE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	for (int i = 0; i < hwmon->temp.count; i++)
		ctx->sensors[i].attrs = HWMON_T_INPUT;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_create_infos(hwmon), 0);
	KUNIT_EXPECT_EQ(test, hwmon->temp.channel_info.config[2], HWMON_T_INPUT);
	KUNIT_EXPECT_EQ(test, hwmon->temp.channel_info.config[3], HWMON_T_INPUT | HWMON_T_LABEL);
	KUNIT_EXPECT_EQ(test, hwmon->temp.channel_info.config[4], 0);
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp,
						      hwmon_temp_input, 3), 0444);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp,
						      hwmon_temp_label, 3), 0444);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp,
						      hwmon_temp_crit, 3), 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp,
						      hwmon_temp_input, 4), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(hwmon->dev, hwmon_temp, hwmon_temp_label,
						      2, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "SoC die Tp01");
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(hwmon->dev, hwmon_temp, hwmon_temp_label,
						      3, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "CPU max");

	/* A broken member invalidates even the first sample. No partial or stale max. */
	die_test_opt_err = -ETIMEDOUT;
	val = -1;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp, hwmon_temp_input,
						3, &val), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, val, -1);
	die_test_opt_err = 2;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), -EIO);
	die_test_opt_err = 0;
	die_test_gpu = DIE_TEST_F151;
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp, hwmon_temp_input,
						3, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[0].die_seen);
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_FNAN;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), -ENODATA);
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_FNEG127;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), -ERANGE);
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_F151;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), -ERANGE);
	ctx->sensors[0].has_no_data_below = true;
	ctx->sensors[0].no_data_below = 10000;
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_F4_607;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), -ENODATA);
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 45500);
}

/* Each change of the fake SMC inputs represents a new sampling period. */
static int die_test_sample(struct macsmc_hwmon *hwmon, int *temp)
{
	hwmon->die_cache_jiffies -= msecs_to_jiffies(MACSMC_DIE_CACHE_MS);
	macsmc_hwmon_invalidate_cache(hwmon);
	return macsmc_hwmon_die_hottest(hwmon, temp);
}

/* A GPU key below its no-data threshold is left out of the SoC die zone. */
static void macsmc_hwmon_test_die_skips_no_data(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct macsmc_hwmon_sensor sensors[3];
		struct macsmc_hwmon hwmon;
	} *ctx;
	struct macsmc_hwmon_sensor *sensors;
	struct macsmc_hwmon *hwmon;
	int temp = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	sensors = ctx->sensors;
	hwmon = &ctx->hwmon;
	hwmon->smc = &ctx->smc;
	hwmon->temp.sensors = sensors;
	hwmon->temp.count = 3;

	mutex_init(&hwmon->die_lock);
	spin_lock_init(&hwmon->cache_lock);
	die_test_sensor(&sensors[0], SMC_KEY(Tg0f));
	sensors[0].has_no_data_below = true;
	sensors[0].no_data_below = 10000;
	die_test_sensor(&sensors[1], SMC_KEY(Te05));
	die_test_sensor(&sensors[2], SMC_KEY(Tp01));
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	/* GPU off: the placeholder neither fails the zone nor counts. */
	die_test_gpu = DIE_TEST_F4_607;
	KUNIT_EXPECT_EQ(test, die_test_sample(hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);

	/* GPU on and hottest: it counts. */
	die_test_gpu = DIE_TEST_F50;
	KUNIT_EXPECT_EQ(test, die_test_sample(hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 50000);

	/* Only powered-down sensors: no data. */
	hwmon->temp.count = 1;
	die_test_gpu = DIE_TEST_F4_607;
	KUNIT_EXPECT_EQ(test, die_test_sample(hwmon, &temp), -ENODATA);
}

/*
 * A die sensor that has never returned a valid reading (e.g. a fused-off core
 * on a binned SKU, or a brief boot-time glitch) is skipped while other sensors
 * are live, joins as soon as it returns a valid reading, and fails the zone
 * strictly if it breaks or goes out of range afterwards.
 */
static void macsmc_hwmon_test_die_never_valid_and_recovery(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct device dev;
		struct macsmc_hwmon_sensor sensors[3];
		struct macsmc_hwmon hwmon;
	} *ctx;
	int temp = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	ctx->hwmon.dev = &ctx->dev;
	ctx->hwmon.smc = &ctx->smc;
	ctx->hwmon.temp.sensors = ctx->sensors;
	ctx->hwmon.temp.count = 3;

	mutex_init(&ctx->hwmon.die_lock);
	spin_lock_init(&ctx->hwmon.cache_lock);
	die_test_sensor(&ctx->sensors[0], SMC_KEY(Te05));
	die_test_sensor(&ctx->sensors[1], SMC_KEY(Tp01));
	die_test_sensor(&ctx->sensors[2], SMC_KEY(Tp0n));
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	/* Never-valid sensor returning -EIO, -ETIMEDOUT, NaN, or -127 C does not break the zone. */
	die_test_opt_err = -EIO;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[2].die_seen);

	die_test_opt_err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);

	die_test_opt_err = 0;
	die_test_opt_val = DIE_TEST_FNAN;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);

	die_test_opt_val = DIE_TEST_FNEG127;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[2].die_seen);

	/* Once it produces a valid reading, it joins the aggregate and latches live. */
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 50000);
	KUNIT_EXPECT_TRUE(test, ctx->sensors[2].die_seen);

	/* After latching live, any error or out-of-range value fails the zone strictly. */
	die_test_opt_val = DIE_TEST_F151;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), -ERANGE);
	die_test_opt_val = DIE_TEST_FNAN;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), -ENODATA);
	die_test_opt_err = -EIO;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), -EIO);

	/* Single-key board: never hides failure when no sensor is valid, and recovers cleanly. */
	memset(&ctx->sensors[0], 0, sizeof(ctx->sensors[0]));
	die_test_sensor(&ctx->sensors[0], SMC_KEY(Tp0n));
	ctx->hwmon.temp.count = 1;
	die_test_opt_err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), -ETIMEDOUT);
	die_test_opt_err = 0;
	die_test_opt_val = DIE_TEST_FNAN;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), -ENODATA);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_EXPECT_EQ(test, die_test_sample(&ctx->hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 50000);
	KUNIT_EXPECT_TRUE(test, ctx->sensors[0].die_seen);
}

static void macsmc_hwmon_test_on_read_resume(void *data)
{
	struct macsmc_hwmon *hwmon = data;

	macsmc_hwmon_resume(hwmon->dev);
}

static void macsmc_hwmon_test_on_read_newer(void *data)
{
	struct macsmc_hwmon *hwmon = data;
	struct macsmc_hwmon_sensor *sensor = &hwmon->temp.sensors[0];

	scoped_guard(spinlock, &hwmon->cache_lock) {
		sensor->cache_val = 60000;
		sensor->cache_jiffies = jiffies + 2;
		sensor->cache_valid = true;
	}
}

static void macsmc_hwmon_test_sensor_cache_ttl(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct macsmc_hwmon_sensor sensors[2];
		struct macsmc_hwmon_sensor volt[1];
		struct macsmc_hwmon_sensor curr[1];
		struct macsmc_hwmon_sensor power[1];
		struct macsmc_hwmon_fan fans[1];
		struct macsmc_hwmon hwmon;
	} *ctx;
	struct macsmc_hwmon *hwmon;
	long val = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hwmon = &ctx->hwmon;
	hwmon->smc = &ctx->smc;
	hwmon->temp.sensors = ctx->sensors;
	hwmon->temp.count = ARRAY_SIZE(ctx->sensors);
	hwmon->volt.sensors = ctx->volt;
	hwmon->volt.count = ARRAY_SIZE(ctx->volt);
	hwmon->curr.sensors = ctx->curr;
	hwmon->curr.count = ARRAY_SIZE(ctx->curr);
	hwmon->power.sensors = ctx->power;
	hwmon->power.count = ARRAY_SIZE(ctx->power);
	hwmon->fan.fans = ctx->fans;
	hwmon->fan.count = ARRAY_SIZE(ctx->fans);
	hwmon->dev = kunit_device_register(test, "macsmc-cache-ttl");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hwmon->dev);
	dev_set_drvdata(hwmon->dev, hwmon);
	mutex_init(&hwmon->die_lock);
	spin_lock_init(&hwmon->cache_lock);
	die_test_sensor(&ctx->sensors[0], _SMC_KEY("Tp0n"));
	die_test_sensor(&ctx->sensors[1], _SMC_KEY("Tp01"));
	die_test_sensor(&ctx->volt[0], _SMC_KEY("VD0R"));
	die_test_sensor(&ctx->curr[0], _SMC_KEY("ID0R"));
	die_test_sensor(&ctx->power[0], _SMC_KEY("PSTR"));
	die_test_sensor(&ctx->fans[0].now, _SMC_KEY("F0Ac"));
	die_test_sensor(&ctx->fans[0].min, _SMC_KEY("F0Mn"));
	die_test_sensor(&ctx->fans[0].max, _SMC_KEY("F0Mx"));
	die_test_sensor(&ctx->fans[0].set, _SMC_KEY("F0Tg"));
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	die_test_reads = 0;
	die_test_opt_err = 0;
	die_test_on_read = NULL;
	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 1U);

	/* Repeat read within TTL serves cached value with zero SMC traffic. */
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 1U);

	/* Once TTL expires, the next read fetches the updated live sample. */
	ctx->sensors[0].cache_jiffies -= MACSMC_HWMON_CACHE_TTL;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	/* Voltage, current, power, and fan channels share the same TTL cache. */
	die_test_reads = 0;
	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_in,
						hwmon_in_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_TRUE(test, ctx->volt[0].cache_valid);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_in,
						hwmon_in_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 1U);
	ctx->volt[0].cache_jiffies -= MACSMC_HWMON_CACHE_TTL;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_in,
						hwmon_in_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_curr,
						hwmon_curr_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_TRUE(test, ctx->curr[0].cache_valid);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_curr,
						hwmon_curr_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 3U);
	ctx->curr[0].cache_jiffies -= MACSMC_HWMON_CACHE_TTL;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_curr,
						hwmon_curr_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 4U);

	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_power,
						hwmon_power_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000000L);
	KUNIT_EXPECT_TRUE(test, ctx->power[0].cache_valid);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_power,
						hwmon_power_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 5U);
	ctx->power[0].cache_jiffies -= MACSMC_HWMON_CACHE_TTL;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_power,
						hwmon_power_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 6U);

	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_fan,
						hwmon_fan_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40L);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_fan,
						hwmon_fan_target, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 8U);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_fan,
						hwmon_fan_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40L);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_fan,
						hwmon_fan_target, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 8U);

	/* Resume invalidates all sensor caches (temp, electrical, and fan). */
	macsmc_hwmon_invalidate_cache(hwmon);
	KUNIT_EXPECT_FALSE(test, ctx->volt[0].cache_valid);
	KUNIT_EXPECT_FALSE(test, ctx->curr[0].cache_valid);
	KUNIT_EXPECT_FALSE(test, ctx->power[0].cache_valid);
	KUNIT_EXPECT_FALSE(test, ctx->fans[0].now.cache_valid);
	KUNIT_EXPECT_FALSE(test, ctx->fans[0].set.cache_valid);
}

static void macsmc_hwmon_test_sensor_cache_shared_die_hwmon(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct macsmc_hwmon_sensor sensors[2];
		struct macsmc_hwmon_die_group group;
		struct macsmc_hwmon hwmon;
	} *ctx;
	static const char * const keys[] = { "Tp01", "Tp0n" };
	struct macsmc_hwmon *hwmon;
	unsigned long aged_jiffies;
	long val = 0;
	int temp = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hwmon = &ctx->hwmon;
	hwmon->smc = &ctx->smc;
	hwmon->temp.sensors = ctx->sensors;
	hwmon->temp.count = ARRAY_SIZE(ctx->sensors);
	hwmon->groups = &ctx->group;
	hwmon->dev = kunit_device_register(test, "macsmc-cache-share");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hwmon->dev);
	dev_set_drvdata(hwmon->dev, hwmon);
	mutex_init(&hwmon->die_lock);
	spin_lock_init(&hwmon->cache_lock);
	die_test_sensor(&ctx->sensors[0], _SMC_KEY("Tp01"));
	die_test_sensor(&ctx->sensors[1], _SMC_KEY("Tp0n"));
	ctx->sensors[0].info.flags = APPLE_SMC_READABLE;
	ctx->sensors[1].info.flags = APPLE_SMC_READABLE;
	KUNIT_ASSERT_TRUE(test, macsmc_hwmon_init_group(hwmon, "CPU", keys, 2));
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	/* die_hottest populates per-sensor caches shared by hwmon and group reads. */
	die_test_reads = 0;
	die_test_opt_err = 0;
	die_test_on_read = NULL;
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_hottest(hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 50000);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 45500L);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 1, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_group(hwmon, &ctx->group, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	/* Reverse direction: hwmon reads populate per-sensor caches for die_hottest. */
	hwmon->die_cache_valid = false;
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_reads = 0;
	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 1, &val), 0);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	/*
	 * die_hottest inherits the oldest contributing sensor timestamp so
	 * staleness never stacks across per-sensor (300 ms) and die (200 ms)
	 * caches.
	 */
	aged_jiffies = jiffies - msecs_to_jiffies(250);
	ctx->sensors[0].cache_jiffies = aged_jiffies;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_hottest(hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 45500);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);
	KUNIT_EXPECT_EQ(test, hwmon->die_cache_jiffies, aged_jiffies);

	/* Because die_cache_jiffies is 250 ms old (> 200 ms), next read re-checks sensors. */
	ctx->sensors[1].cache_jiffies -= MACSMC_HWMON_CACHE_TTL;
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_hottest(hwmon, &temp), 0);
	KUNIT_EXPECT_EQ(test, temp, 50000);
	KUNIT_EXPECT_EQ(test, die_test_reads, 3U);
}

static void macsmc_hwmon_test_sensor_cache_no_error_and_resume(struct kunit *test)
{
	struct {
		struct apple_smc smc;
		struct macsmc_hwmon_sensor sensors[1];
		struct macsmc_hwmon hwmon;
	} *ctx;
	struct macsmc_hwmon *hwmon;
	unsigned int gen_before;
	long val = 0;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);
	hwmon = &ctx->hwmon;
	hwmon->smc = &ctx->smc;
	hwmon->temp.sensors = ctx->sensors;
	hwmon->temp.count = ARRAY_SIZE(ctx->sensors);
	hwmon->dev = kunit_device_register(test, "macsmc-cache-err");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hwmon->dev);
	dev_set_drvdata(hwmon->dev, hwmon);
	mutex_init(&hwmon->die_lock);
	mutex_init(&hwmon->fan.lock);
	spin_lock_init(&hwmon->cache_lock);
	die_test_sensor(&ctx->sensors[0], _SMC_KEY("Tp0n"));
	kunit_activate_static_stub(test, apple_smc_read, die_test_read);

	/* Transient errors are never cached and retry immediately. */
	die_test_reads = 0;
	die_test_on_read = NULL;
	die_test_opt_err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), -ETIMEDOUT);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[0].cache_valid);
	KUNIT_EXPECT_EQ(test, die_test_reads, 1U);

	die_test_opt_err = 0;
	die_test_opt_val = DIE_TEST_FNAN;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), -ENODATA);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[0].cache_valid);
	KUNIT_EXPECT_EQ(test, die_test_reads, 2U);

	die_test_opt_val = DIE_TEST_F40;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_TRUE(test, ctx->sensors[0].cache_valid);
	KUNIT_EXPECT_EQ(test, die_test_reads, 3U);

	/* System resume invalidates per-sensor caches so fresh values are read. */
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(hwmon->dev), 0);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[0].cache_valid);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 4U);

	/*
	 * An in-flight read across macsmc_hwmon_resume() observes a bumped
	 * cache_gen and must not repopulate the invalidated cache.
	 */
	macsmc_hwmon_invalidate_cache(hwmon);
	gen_before = hwmon->cache_gen;
	die_test_opt_val = DIE_TEST_F40;
	die_test_on_read = macsmc_hwmon_test_on_read_resume;
	die_test_on_read_data = hwmon;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_NE(test, hwmon->cache_gen, gen_before);
	KUNIT_EXPECT_FALSE(test, ctx->sensors[0].cache_valid);
	die_test_opt_val = DIE_TEST_F50;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 50000L);
	KUNIT_EXPECT_EQ(test, die_test_reads, 6U);

	/* An older concurrent read must not overwrite a newer cached sample. */
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_val = DIE_TEST_F40;
	die_test_on_read = macsmc_hwmon_test_on_read_newer;
	die_test_on_read_data = hwmon;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 40000L);
	KUNIT_EXPECT_TRUE(test, ctx->sensors[0].cache_valid);
	KUNIT_EXPECT_EQ(test, ctx->sensors[0].cache_val, 60000L);

	/* An older failed read must not invalidate a newer cached sample. */
	macsmc_hwmon_invalidate_cache(hwmon);
	die_test_opt_err = -ETIMEDOUT;
	die_test_on_read = macsmc_hwmon_test_on_read_newer;
	die_test_on_read_data = hwmon;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(hwmon->dev, hwmon_temp,
						hwmon_temp_input, 0, &val), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, ctx->sensors[0].cache_valid);
	KUNIT_EXPECT_EQ(test, ctx->sensors[0].cache_val, 60000L);
	die_test_opt_err = 0;
}
#endif

#if IS_ENABLED(CONFIG_THERMAL)
#define TREND_TRIP	100000

static enum thermal_trend trend_rule(int temp, int ref)
{
	return macsmc_hwmon_die_trend_rule(temp, ref, true, TREND_TRIP);
}

/* Between 3 C under and 1 C over the trip the cooling states hold. */
static void macsmc_hwmon_test_die_trend_band(struct kunit *test)
{
	int temp;

	for (temp = TREND_TRIP - 3000; temp <= TREND_TRIP + 1000; temp += 250) {
		KUNIT_EXPECT_EQ(test, trend_rule(temp, temp - 500), THERMAL_TREND_STABLE);
		KUNIT_EXPECT_EQ(test, trend_rule(temp, temp + 500), THERMAL_TREND_STABLE);
	}
}

/* Outside the band a reading steps the states only while it moves away. */
static void macsmc_hwmon_test_die_trend_steps(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, trend_rule(102000, 101500), THERMAL_TREND_RAISING);
	KUNIT_EXPECT_EQ(test, trend_rule(102000, 102500), THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, trend_rule(96000, 96500), THERMAL_TREND_DROPPING);
	KUNIT_EXPECT_EQ(test, trend_rule(96000, 95500), THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, trend_rule(60000, 61000), THERMAL_TREND_DROPPING);
}

/* A poll without a new reading holds, except 5 C over the trip. */
static void macsmc_hwmon_test_die_trend_stale(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, trend_rule(102000, 102000), THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, trend_rule(96000, 96000), THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, trend_rule(105001, 105001), THERMAL_TREND_RAISING);
	KUNIT_EXPECT_EQ(test, trend_rule(105500, 107000), THERMAL_TREND_RAISING);
	KUNIT_EXPECT_EQ(test, trend_rule(104000, 104000), THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(96000, 0, false, TREND_TRIP),
			THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(106000, 0, false, TREND_TRIP),
			THERMAL_TREND_RAISING);
}

/*
 * The M3 Pro and Max have two passive trips, and the governor asks for the trend of each in
 * every update. The second one, which has the cooling maps, has to see the reading fall too, or
 * its limits never come off. A read from user space in between changes nothing.
 */
static void macsmc_hwmon_test_die_trend_two_trips(struct kunit *test)
{
	static const int temps[] = { 90000, 117000, 100000, 80000 };
	static const enum thermal_trend want[] = {
		THERMAL_TREND_STABLE, THERMAL_TREND_RAISING,
		THERMAL_TREND_DROPPING, THERMAL_TREND_DROPPING,
	};
	struct macsmc_hwmon *hwmon = kunit_kzalloc(test, sizeof(*hwmon), GFP_KERNEL);
	enum thermal_trend trend;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, hwmon);
	mutex_init(&hwmon->die_lock);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend(hwmon, 110000, &trend), -ENODATA);

	for (i = 0; i < ARRAY_SIZE(temps); i++) {
		/* User space reads the zone first, then the update takes its own reading. */
		macsmc_hwmon_die_store(hwmon, 0, temps[i] + 500);
		macsmc_hwmon_die_store(hwmon, 0, temps[i]);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_trend(hwmon, 100000, &trend), 0);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_trend(hwmon, 110000, &trend), 0);
		KUNIT_EXPECT_EQ_MSG(test, trend, want[i], "reading %d", i);
	}

	/* A failed reading keeps the reference. */
	macsmc_hwmon_die_store(hwmon, -EIO, 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend(hwmon, 110000, &trend), -ENODATA);
	macsmc_hwmon_die_store(hwmon, 0, 79000);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_die_trend(hwmon, 110000, &trend), 0);
	KUNIT_EXPECT_EQ(test, trend, THERMAL_TREND_DROPPING);
}

/* Trip values near the int limits must not overflow the band arithmetic. */
static void macsmc_hwmon_test_die_trend_limits(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(INT_MAX, INT_MAX - 1, true, INT_MAX),
			THERMAL_TREND_STABLE);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(100000, 100000, true, INT_MIN),
			THERMAL_TREND_RAISING);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(INT_MIN, INT_MIN + 1, true, INT_MAX),
			THERMAL_TREND_DROPPING);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_die_trend_rule(INT_MIN + 1, INT_MIN, true, INT_MAX),
			THERMAL_TREND_STABLE);
}
#endif

#if IS_BUILTIN(CONFIG_SENSORS_MACSMC_HWMON) && IS_ENABLED(CONFIG_MFD_MACSMC_KUNIT_TEST) && \
	IS_ENABLED(CONFIG_OF_OVERLAY) && IS_ENABLED(CONFIG_OF_EARLY_FLATTREE)
#define MACSMC_TEST_OF

struct hwmon_test_bus {
	struct apple_smc smc;
	struct platform_device *pdev;
	bool fixed;
	bool function;
	u64 sample;
	u32 die;
	u32 gpu;
	int error;
	int reads;
	int writes;
};

static int hwmon_test_info(struct apple_smc *smc, smc_key key, struct apple_smc_key_info *info)
{
	struct hwmon_test_bus *bus = container_of(smc, struct hwmon_test_bus, smc);

	*info = (struct apple_smc_key_info) {
		.flags = APPLE_SMC_READABLE,
		.type_code = __SMC_KEY('f', 'l', 't', ' '),
		.size = sizeof(u32),
	};
	if (key == SMC_KEY(PDTR))
		return -ENOENT;
	if (key == SMC_KEY(PHPC))
		info->flags = 0;
	if (key == SMC_KEY(SBAV))
		info->size = 2;
	/* An integer counts as mV on a voltage channel, and as a bad type on any other. */
	if (key == SMC_KEY(TB0T) || key == SMC_KEY(BC1V)) {
		info->type_code = SMC_KEY(ui16);
		info->size = sizeof(u16);
	}
	if (key == _SMC_KEY("Tp01") && bus->function)
		info->flags |= APPLE_SMC_FUNCTION;
	if (bus->fixed && (key == SMC_KEY(PSTR) || key == SMC_KEY(VD0R) ||
			   key == SMC_KEY(ID0R))) {
		info->type_code = SMC_KEY(ioft);
		info->size = sizeof(u64);
	}
	return 0;
}

static int hwmon_test_read(struct apple_smc *smc, smc_key key, void *buf, size_t size)
{
	struct hwmon_test_bus *bus = container_of(smc, struct hwmon_test_bus, smc);
	u32 value = bus->sample;

	bus->reads++;
	if (key == _SMC_KEY("Te05") || key == _SMC_KEY("Tp01"))
		value = bus->die;
	else if (bus->error)
		return bus->error;
	else if (key == _SMC_KEY("Tg0f"))
		value = bus->gpu;

	if (key == SMC_KEY(BC1V)) {
		u16 mv = 4350;

		if (size != sizeof(mv))
			return -EINVAL;
		memcpy(buf, &mv, size);
		return size;
	}
	if (size == sizeof(value))
		memcpy(buf, &value, size);
	else if (size == sizeof(bus->sample))
		memcpy(buf, &bus->sample, size);
	else
		return -EINVAL;
	return size;
}

static int hwmon_test_write(struct apple_smc *smc, smc_key key, const void *buf, size_t size)
{
	struct hwmon_test_bus *bus = container_of(smc, struct hwmon_test_bus, smc);

	bus->writes++;
	return -EIO;
}

static struct hwmon_test_bus *hwmon_test_bus_init(struct kunit *test)
{
	struct hwmon_test_bus *bus;
	struct platform_device *pdev;
	struct device *parent;
	struct device_node *np;

	KUNIT_ASSERT_EQ(test, of_overlay_apply_kunit(test, macsmc_hwmon_test), 0);
	bus = kunit_kzalloc(test, sizeof(*bus), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bus);
	kunit_activate_static_stub(test, apple_smc_get_key_info, hwmon_test_info);
	kunit_activate_static_stub(test, apple_smc_read, hwmon_test_read);
	kunit_activate_static_stub(test, apple_smc_write, hwmon_test_write);

	parent = kunit_device_register(test, "smc");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, parent);
	dev_set_drvdata(parent, &bus->smc);
	pdev = kunit_platform_device_alloc(test, "macsmc-hwmon-test", PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	pdev->dev.parent = parent;
	np = of_find_node_by_path("/macsmc-hwmon-test");
	KUNIT_ASSERT_NOT_NULL(test, np);
	device_set_node(&pdev->dev, of_fwnode_handle(np));
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);
	bus->pdev = pdev;
	return bus;
}

static struct macsmc_hwmon *hwmon_test_channels(struct kunit *test, struct hwmon_test_bus *bus)
{
	struct device *dev = &bus->pdev->dev;
	struct macsmc_hwmon *hwmon;

	hwmon = devm_kzalloc(dev, sizeof(*hwmon), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hwmon);
	spin_lock_init(&hwmon->cache_lock);
	hwmon->dev = dev;
	hwmon->smc = &bus->smc;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_populate_sensors(hwmon, dev->of_node), 0);
	macsmc_hwmon_parse_groups(hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_create_infos(hwmon), 0);
	hwmon->chip_info.ops = &macsmc_hwmon_ops;
	hwmon->chip_info.info = hwmon->channel_infos;
	hwmon->hwmon_dev = devm_hwmon_device_register_with_info(dev, "smc_test", hwmon,
								&hwmon->chip_info, NULL);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, hwmon->hwmon_dev);
	return hwmon;
}

static void hwmon_test_electrical(struct kunit *test, struct hwmon_test_bus *bus)
{
	static const struct {
		enum hwmon_sensor_types type;
		u32 input;
		u32 label;
		const char *name;
		long scale;
	} channels[] = {
		{ hwmon_power, hwmon_power_input, hwmon_power_label, "System", 1000000 },
		{ hwmon_in, hwmon_in_input, hwmon_in_label, "Voltage", 1000 },
		{ hwmon_curr, hwmon_curr_input, hwmon_curr_label, "Current", 1000 },
	};
	struct macsmc_hwmon *hwmon = hwmon_test_channels(test, bus);
	struct device *dev = hwmon->hwmon_dev;
	const char *label;
	int i;

	KUNIT_ASSERT_EQ(test, hwmon->power.count, 2);
	KUNIT_ASSERT_EQ(test, hwmon->volt.count, 2);
	KUNIT_ASSERT_EQ(test, hwmon->curr.count, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(dev, hwmon_power, hwmon_power_label,
						      1, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "Rail");
	KUNIT_ASSERT_EQ(test, hwmon->temp.count, 5);
	KUNIT_EXPECT_NE(test, hwmon->temp.channel_info.config[1], 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp, hwmon_temp_input, 1), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(dev, hwmon_temp, hwmon_temp_label,
						      2, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "Last");

	for (i = 0; i < ARRAY_SIZE(channels); i++) {
		enum hwmon_sensor_types type = channels[i].type;
		u32 attr = channels[i].input;
		long scale = channels[i].scale;
		long value;

		KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, type, attr, 0), 0444);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(dev, type, channels[i].label,
							      0, &label), 0);
		KUNIT_EXPECT_STREQ(test, label, channels[i].name);
		bus->sample = bus->fixed ? 0x18000 : 0x3fc00000; /* 1.5 */
		macsmc_hwmon_invalidate_cache(hwmon);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), 0);
		KUNIT_EXPECT_EQ(test, value, scale * 3 / 2);
		bus->sample = 0;
		macsmc_hwmon_invalidate_cache(hwmon);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), 0);
		KUNIT_EXPECT_EQ(test, value, 0);
		bus->sample = bus->fixed ? 1 : 0x37800000; /* 1/65536 */
		macsmc_hwmon_invalidate_cache(hwmon);
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), 0);
		KUNIT_EXPECT_EQ(test, value, scale / 65536);
		if (!bus->fixed) {
			bus->sample = 0xbfc00000; /* -1.5 */
			macsmc_hwmon_invalidate_cache(hwmon);
			KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), 0);
			KUNIT_EXPECT_EQ(test, value, -scale * 3 / 2);
			bus->sample = 0x7f800000;
			macsmc_hwmon_invalidate_cache(hwmon);
			KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value),
					-ENODATA);
		}
		bus->error = 2;
		macsmc_hwmon_invalidate_cache(hwmon);
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), -EIO);
		bus->error = -ETIMEDOUT;
		macsmc_hwmon_invalidate_cache(hwmon);
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, type, attr, 0, &value), -ETIMEDOUT);
		bus->error = 0;
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_write(dev, type, attr, 0, 1), -EOPNOTSUPP);
	}
}

static void macsmc_hwmon_test_electrical_scaling(struct kunit *test)
{
	struct hwmon_test_bus *bus = hwmon_test_bus_init(test);

	hwmon_test_electrical(test, bus);
	bus->fixed = true;
	hwmon_test_electrical(test, bus);
	KUNIT_EXPECT_EQ(test, bus->writes, 0);
}

static void macsmc_hwmon_test_cell_voltage(struct kunit *test)
{
	struct hwmon_test_bus *bus = hwmon_test_bus_init(test);
	struct macsmc_hwmon *hwmon = hwmon_test_channels(test, bus);
	struct device *dev = hwmon->hwmon_dev;
	const char *label;
	long value;

	KUNIT_ASSERT_EQ(test, hwmon->volt.count, 2);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(dev, hwmon_in, hwmon_in_label, 1, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "Cell");
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(dev, hwmon_in, hwmon_in_input, 1, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 4350);
	bus->error = -ETIMEDOUT;
	macsmc_hwmon_invalidate_cache(hwmon);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, hwmon_in, hwmon_in_input, 1, &value),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp, hwmon_temp_input, 1), 0);
}

static void macsmc_hwmon_test_temp_no_data_marker(struct kunit *test)
{
	static const struct {
		u32 sample;
		int error;
		long expected;
	} cases[] = {
		/* TTPD on J716s returns both of these finite floats. */
		{ 0xcd924920, -ENODATA },	/* -306783232.0f */
		{ 0xcd92491f, -ENODATA },	/* -306783200.0f */
		{ 0xc3889354, -ENODATA },	/* -273151 mC */
		{ 0xc3889334, 0, -273150 },
		{ 0xc1200000, 0, -10000 },
		/* 1024.0 C is the SMC no-reading marker (for example TNSz on K116s). */
		{ 0x44800000, -ENODATA },	/* 1024.0f */
		{ 0x447fffff, 0, 1023999 },	/* just below 1024.0f */
		{ 0x44802000, 0, 1025000 },	/* 1025.0f */
		{ 0x42360000, 0, 45500 },	/* 45.5f */
		{ 0x00000000, 0, 0 },		/* 0.0f */
	};
	struct hwmon_test_bus *bus = hwmon_test_bus_init(test);
	struct macsmc_hwmon *hwmon = hwmon_test_channels(test, bus);
	struct device *dev = hwmon->hwmon_dev;
	long value;
	int i;

	for (i = 0; i < ARRAY_SIZE(cases); i++) {
		int ret;

		macsmc_hwmon_invalidate_cache(hwmon);
		bus->sample = cases[i].sample;
		ret = macsmc_hwmon_read(dev, hwmon_temp, hwmon_temp_input, 0, &value);
		KUNIT_EXPECT_EQ_MSG(test, ret, cases[i].error, "sample %#x", cases[i].sample);
		if (!ret && !cases[i].error)
			KUNIT_EXPECT_EQ(test, value, cases[i].expected);
	}

	/* Non-temperature channels keep 1024.0 intact. */
	macsmc_hwmon_invalidate_cache(hwmon);
	bus->sample = 0x44800000;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, hwmon_in, hwmon_in_input, 0, &value), 0);
	KUNIT_EXPECT_EQ(test, value, 1024000L);
}

static void macsmc_hwmon_test_groups_of(struct kunit *test)
{
	static const struct {
		u32 die;
		u32 gpu;
		int error;
		int expected;
	} samples[] = {
		{ 0x42200000, 0, -ETIMEDOUT, -ETIMEDOUT },
		{ 0x7fc00000, 0x7fc00000, 0, -ENODATA },
		{ 0x42200000, 0, 2, -EIO },
		{ 0x42200000, 0x7fc00000, 0, -ENODATA },
		{ 0x42200000, 0x43170000, 0, -ERANGE },
		{ 0x42200000, 0x40936c8b, 0, -ENODATA },
		{ 0x42200000, 0x42480000, 0, 0 },
	};
	struct hwmon_test_bus *bus = hwmon_test_bus_init(test);
	struct macsmc_hwmon *hwmon;
	struct device *dev;
	const char *label;
	int i;

	bus->function = true;
	hwmon = hwmon_test_channels(test, bus);
	dev = hwmon->hwmon_dev;
	KUNIT_ASSERT_EQ(test, hwmon->group_count, 1);
	KUNIT_ASSERT_EQ(test, hwmon->temp.count, 5);
	KUNIT_EXPECT_EQ(test, hwmon->temp.channel_info.config[6], 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read_label(dev, hwmon_temp, hwmon_temp_label,
						      5, &label), 0);
	KUNIT_EXPECT_STREQ(test, label, "Pair max");
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_is_visible(hwmon, hwmon_temp, hwmon_temp_input, 5),
			0444);
	KUNIT_EXPECT_EQ(test, bus->reads, 0);
	for (i = 0; i < ARRAY_SIZE(samples); i++) {
		long value = LONG_MIN;

		macsmc_hwmon_invalidate_cache(hwmon);
		bus->die = samples[i].die;
		bus->gpu = samples[i].gpu;
		bus->error = samples[i].error;
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_read(dev, hwmon_temp, hwmon_temp_input,
							5, &value), samples[i].expected);
		KUNIT_EXPECT_EQ(test, value, samples[i].expected ? LONG_MIN : 50000L);
	}
	for (i = 0; i < hwmon->temp.count; i++)
		KUNIT_EXPECT_FALSE(test, hwmon->temp.sensors[i].die_seen);
	KUNIT_EXPECT_EQ(test, bus->writes, 0);
}
#endif

#if IS_ENABLED(CONFIG_THERMAL_OF) && IS_ENABLED(CONFIG_CPU_THERMAL) && \
	IS_REACHABLE(CONFIG_ARM_APPLE_SOC_CPUFREQ)
struct cpu_map_test_ctx {
	struct device_node *bound_trip_np;
};

static int cpu_map_test_get_max_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	*state = 1;
	return 0;
}

static int cpu_map_test_get_cur_state(struct thermal_cooling_device *cdev,
				      unsigned long *state)
{
	*state = 0;
	return 0;
}

static int cpu_map_test_set_cur_state(struct thermal_cooling_device *cdev,
				      unsigned long state)
{
	return 0;
}

static const struct thermal_cooling_device_ops cpu_map_test_cdev_ops = {
	.get_max_state = cpu_map_test_get_max_state,
	.get_cur_state = cpu_map_test_get_cur_state,
	.set_cur_state = cpu_map_test_set_cur_state,
};

static int cpu_map_test_get_temp(struct thermal_zone_device *tz, int *temp)
{
	*temp = 45000;
	return 0;
}

static bool cpu_map_test_should_bind(struct thermal_zone_device *tz,
				     const struct thermal_trip *trip,
				     struct thermal_cooling_device *cdev,
				     struct cooling_spec *spec)
{
	struct cpu_map_test_ctx *ctx = thermal_zone_device_priv(tz);

	if (cdev->ops != &cpu_map_test_cdev_ops || trip->priv != ctx->bound_trip_np)
		return false;

	spec->lower = 0;
	spec->upper = 1;
	return true;
}

static const struct thermal_zone_device_ops cpu_map_test_zone_ops = {
	.get_temp = cpu_map_test_get_temp,
	.should_bind = cpu_map_test_should_bind,
};

struct cpu_map_race_work {
	struct work_struct work;
	struct completion entered;
	struct completion done;
	struct thermal_zone_device *tz;
	struct device_node *trip_np;
	struct cpufreq_policy *policy;
	unsigned int leader_cpu;
	int ret;
};

static void cpu_map_race_fn(struct work_struct *work)
{
	struct cpu_map_race_work *w = container_of(work, struct cpu_map_race_work, work);

	complete(&w->entered);
	w->ret = macsmc_hwmon_check_cpu_map(w->tz, w->trip_np, w->policy, &w->leader_cpu);
	complete(&w->done);
}

struct cpu_map_policy_lock_fixture {
	struct device_node bound_np;
	struct device_node unbound_np;
	struct device_node active_np;
	struct cpu_map_test_ctx ctx;
	struct thermal_trip trips[3];
	struct cpufreq_policy policy;
	struct cpu_map_race_work race;
	struct thermal_cooling_device *cdev;
	struct thermal_zone_device *tz;
	bool rwsem_held;
	bool work_queued;
};

static void cpu_map_policy_lock_cleanup(void *arg)
{
	struct cpu_map_policy_lock_fixture *f = arg;

	if (f->rwsem_held) {
		if (f->cdev) {
			thermal_cooling_device_unregister(f->cdev);
			f->cdev = NULL;
		}
		WRITE_ONCE(f->policy.cdev, NULL);
		up_write(&f->policy.rwsem);
		f->rwsem_held = false;
	}
	if (f->work_queued) {
		flush_work(&f->race.work);
		f->work_queued = false;
	}
	if (f->tz) {
		thermal_zone_device_unregister(f->tz);
		f->tz = NULL;
	}
	if (f->cdev) {
		thermal_cooling_device_unregister(f->cdev);
		f->cdev = NULL;
	}
}

/*
 * macsmc_hwmon_check_cpu_map() must hold policy->rwsem across policy->cdev
 * reads and thermal binding checks so concurrent cpufreq_remove_dev() cooling
 * teardown cannot free policy->cdev while thermal_trip_is_bound_to_cdev() runs.
 */
static void macsmc_hwmon_test_cpu_map_policy_lock(struct kunit *test)
{
	static const struct thermal_zone_params params = {
		.governor_name = "step_wise",
		.no_hwmon = true,
	};
	struct cpu_map_policy_lock_fixture *f;
	struct thermal_cooling_device *cdev;
	struct thermal_zone_device *tz;
	unsigned long entered, done;
	unsigned int leader = 99;

	f = kunit_kzalloc(test, sizeof(*f), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, f);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  cpu_map_policy_lock_cleanup,
						  f),
			0);

	f->ctx.bound_trip_np = &f->bound_np;
	f->trips[0].type = THERMAL_TRIP_PASSIVE;
	f->trips[0].temperature = 90000;
	f->trips[0].hysteresis = 2000;
	f->trips[0].priv = &f->bound_np;
	f->trips[1].type = THERMAL_TRIP_PASSIVE;
	f->trips[1].temperature = 95000;
	f->trips[1].hysteresis = 2000;
	f->trips[1].priv = &f->unbound_np;
	f->trips[2].type = THERMAL_TRIP_ACTIVE;
	f->trips[2].temperature = 80000;
	f->trips[2].hysteresis = 2000;
	f->trips[2].priv = &f->active_np;
	f->policy.cpu = 4;
	init_rwsem(&f->policy.rwsem);

	cdev = thermal_cooling_device_register("macsmc-cpu-map-test", &f->ctx,
					       &cpu_map_test_cdev_ops);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, cdev);
	f->cdev = cdev;

	tz = thermal_zone_device_register_with_trips("macsmc_cpu_map_test",
						     f->trips,
						     ARRAY_SIZE(f->trips),
						     &f->ctx,
						     &cpu_map_test_zone_ops,
						     &params, 0, 0);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);
	f->tz = tz;

	/* NULL or error cdev defers without dereferencing policy->cdev. */
	f->policy.cdev = NULL;
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, &f->bound_np, &f->policy,
						   &leader),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, leader, 4U);

	f->policy.cdev = ERR_PTR(-ENOMEM);
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, &f->bound_np, &f->policy,
						   &leader),
			-EPROBE_DEFER);

	/* Live cdev validates bound passive, unbound passive, active, and missing tz/trip. */
	f->policy.cdev = cdev;
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, &f->bound_np, &f->policy,
						   &leader),
			0);
	KUNIT_EXPECT_EQ(test, leader, 4U);
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, &f->unbound_np,
						   &f->policy, &leader),
			-ENOLINK);
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, &f->active_np,
						   &f->policy, &leader),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(ERR_PTR(-ENODEV),
						   &f->bound_np, &f->policy,
						   &leader),
			-ENOENT);
	KUNIT_EXPECT_EQ(test,
			macsmc_hwmon_check_cpu_map(tz, NULL, &f->policy,
						   &leader),
			-ENOENT);

	/*
	 * Simulate cpufreq_remove_dev() holding policy->rwsem for write across
	 * cooling teardown: macsmc_hwmon_check_cpu_map() must block until cdev
	 * is cleared and then observe -EPROBE_DEFER without touching freed cdev.
	 */
	INIT_WORK(&f->race.work, cpu_map_race_fn);
	init_completion(&f->race.entered);
	init_completion(&f->race.done);
	f->race.tz = tz;
	f->race.trip_np = &f->bound_np;
	f->race.policy = &f->policy;
	f->race.leader_cpu = 99;
	f->race.ret = 0;

	down_write(&f->policy.rwsem);
	f->rwsem_held = true;
	f->work_queued = true;
	queue_work(system_unbound_wq, &f->race.work);
	entered = wait_for_completion_timeout(&f->race.entered, HZ);
	KUNIT_EXPECT_NE(test, entered, 0UL);
	if (entered) {
		msleep(20);
		KUNIT_EXPECT_FALSE(test, try_wait_for_completion(&f->race.done));
	}

	thermal_cooling_device_unregister(f->cdev);
	f->cdev = NULL;
	WRITE_ONCE(f->policy.cdev, NULL);
	up_write(&f->policy.rwsem);
	f->rwsem_held = false;

	done = wait_for_completion_timeout(&f->race.done, HZ);
	KUNIT_EXPECT_NE(test, done, 0UL);
	flush_work(&f->race.work);
	f->work_queued = false;
	if (done) {
		KUNIT_EXPECT_EQ(test, f->race.ret, -EPROBE_DEFER);
		KUNIT_EXPECT_EQ(test, f->race.leader_cpu, 4U);
	}
}
#endif

static struct kunit_case macsmc_hwmon_test_cases[] = {
	KUNIT_CASE(macsmc_hwmon_test_failed_temp_keeps_slot),
	KUNIT_CASE(macsmc_hwmon_test_temp_label),
	KUNIT_CASE(macsmc_hwmon_test_find_temp),
#if IS_ENABLED(CONFIG_THERMAL)
	KUNIT_CASE(macsmc_hwmon_test_die_trend_band),
	KUNIT_CASE(macsmc_hwmon_test_die_trend_steps),
	KUNIT_CASE(macsmc_hwmon_test_die_trend_stale),
	KUNIT_CASE(macsmc_hwmon_test_die_trend_two_trips),
	KUNIT_CASE(macsmc_hwmon_test_die_trend_limits),
#endif
#ifdef MACSMC_TEST_OF
	KUNIT_CASE(macsmc_hwmon_test_electrical_scaling),
	KUNIT_CASE(macsmc_hwmon_test_cell_voltage),
	KUNIT_CASE(macsmc_hwmon_test_temp_no_data_marker),
	KUNIT_CASE(macsmc_hwmon_test_groups_of),
#endif
#if IS_ENABLED(CONFIG_THERMAL) && IS_ENABLED(CONFIG_MFD_MACSMC_KUNIT_TEST)
	KUNIT_CASE(macsmc_hwmon_test_group_members),
	KUNIT_CASE(macsmc_hwmon_test_group_read),
	KUNIT_CASE(macsmc_hwmon_test_die_skips_no_data),
	KUNIT_CASE(macsmc_hwmon_test_die_never_valid_and_recovery),
	KUNIT_CASE(macsmc_hwmon_test_sensor_cache_ttl),
	KUNIT_CASE(macsmc_hwmon_test_sensor_cache_shared_die_hwmon),
	KUNIT_CASE(macsmc_hwmon_test_sensor_cache_no_error_and_resume),
#endif
#if IS_ENABLED(CONFIG_THERMAL_OF) && IS_ENABLED(CONFIG_CPU_THERMAL) && \
	IS_REACHABLE(CONFIG_ARM_APPLE_SOC_CPUFREQ)
	KUNIT_CASE(macsmc_hwmon_test_cpu_map_policy_lock),
#endif
	{}
};

static struct kunit_suite macsmc_hwmon_test_suite = {
	.name = "macsmc-hwmon",
	.test_cases = macsmc_hwmon_test_cases,
};

/*
 * Manual fan control against a model of the SMC fan keys. In "locked" firmware
 * the fans start in system mode (3) and refuse manual mode until Ftst is 1;
 * Ftst back to 0 returns them to system mode. "Legacy" firmware takes the mode
 * write directly. "Direct" firmware has no Ftst: in system mode it accepts a
 * manual request, which shows after manual_settle mode reads (INT_MAX: never),
 * and refuses AUTO; AUTO in manual mode leads back to system mode. The model
 * needs the SMC read/write stubs of CONFIG_MFD_MACSMC_KUNIT_TEST.
 */
#define FAN_TEST_F1350	0x44a8c000	/* 1350.0f */
#define FAN_TEST_F2500	0x451c4000	/* 2500.0f */
#define FAN_TEST_F3000	0x453b8000	/* 3000.0f */
#define FAN_TEST_F5777	0x45b48800	/* 5777.0f */
#define FAN_TEST_T60	0x42700000	/* 60.0f */
#define FAN_TEST_T89	0x42b20000	/* 89.0f */
#define FAN_TEST_T90	0x42b40000	/* 90.0f */
#define FAN_TEST_T95	0x42be0000	/* 95.0f */
#define FAN_TEST_T79	0x429e0000	/* 79.0f */
#define FAN_TEST_T80	0x42a00000	/* 80.0f */

struct macsmc_fan_test {
	struct apple_smc smc;
	struct kunit *test;
	struct macsmc_hwmon hwmon;
	struct macsmc_hwmon_fan fans[2];
	bool legacy;
	u8 mode[2];
	u32 target[2];
	u8 ftst;
	struct apple_smc_key_info fbad_info;
	u8 fbad[4];
	size_t fbad_short_read;
	int fbad_reads;
	int writes;
	smc_key delay_key;
	int delay_ret;
	unsigned int busy_writes;
	int ftst_writes;
	int refused;
	int mode_reads;
	int manual_busy[2];
	int auto_settle[2];
	bool auto_settling[2];
	bool direct;
	int manual_settle[2];
	bool manual_settling[2];
	int target_writes;
	smc_key fail_key;
	smc_key fail_read_key;
	bool fail_unlock;
	bool fail_relock;
	bool auto_needs_unlock;
	bool relock_stuck;
	bool ftst_stuck;
	u8 relock_mode;
	/* Guard temperatures (TCMb, TVD0) as floats, and a read failure. */
	struct macsmc_hwmon_sensor temps[2];
	u32 temp[2];
	bool temp_fails;
};

static int fan_test_index(smc_key key)
{
	return ((key >> 16) & 0xff) - '0';
}

static int fan_test_read(struct apple_smc *smc, smc_key key, void *buf, size_t size)
{
	struct macsmc_fan_test *t = container_of(smc, struct macsmc_fan_test, smc);
	u32 value;
	int i = fan_test_index(key);

	if (key == SMC_KEY(FBAD)) {
		t->fbad_reads++;
		KUNIT_EXPECT_EQ(t->test, size, t->fbad_info.size);
		if (key == t->fail_read_key)
			return -EIO;
		if (size > sizeof(t->fbad))
			return -EINVAL;
		if (t->fbad_short_read)
			size = min(size, t->fbad_short_read);
		memcpy(buf, t->fbad, size);
		return size;
	}
	if (key == t->fail_read_key)
		return -EIO;
	if (key == SMC_KEY(TCMb) || key == SMC_KEY(TVD0)) {
		if (t->temp_fails)
			return -EIO;
		value = t->temp[key == SMC_KEY(TVD0)];
		memcpy(buf, &value, size);
		return size;
	}
	if (key == SMC_KEY(Ftst)) {
		value = t->ftst;
		memcpy(buf, &value, size);
		return size;
	}

	switch (key & 0xff00ffff) {
	case __SMC_KEY('F', 0, 'M', 'd'):
		t->mode_reads++;
		if (t->auto_settling[i]) {
			if (t->auto_settle[i] < INT_MAX && --t->auto_settle[i] <= 0) {
				t->auto_settling[i] = false;
				t->mode[i] = t->direct ? MACSMC_FAN_MODE_SYSTEM :
							 MACSMC_FAN_MODE_AUTO;
			}
		}
		if (t->manual_settling[i] && t->manual_settle[i] < INT_MAX &&
		    --t->manual_settle[i] <= 0) {
			t->manual_settling[i] = false;
			t->mode[i] = MACSMC_FAN_MODE_MANUAL;
		}
		value = t->mode[i];
		break;
	case __SMC_KEY('F', 0, 'M', 'n'):
		value = FAN_TEST_F1350;
		break;
	case __SMC_KEY('F', 0, 'M', 'x'):
		value = FAN_TEST_F5777;
		break;
	case __SMC_KEY('F', 0, 'T', 'g'):
		value = t->target[i];
		break;
	default:
		KUNIT_FAIL(t->test, "unexpected read of %08x", key);
		return -EINVAL;
	}
	memcpy(buf, &value, size);
	return size;
}

static int fan_test_write(struct apple_smc *smc, smc_key key, const void *buf, size_t size)
{
	struct macsmc_fan_test *t = container_of(smc, struct macsmc_fan_test, smc);
	u32 value = 0;
	int i = fan_test_index(key);

	t->writes++;
	memcpy(&value, buf, min(size, sizeof(value)));
	if (key == t->fail_key)
		return -EIO;

	if (key == SMC_KEY(Ftst)) {
		if (value && t->fail_unlock)
			return -EIO;
		if (!value && t->fail_relock)
			return -EIO;
		t->ftst_writes++;
		t->ftst = (!value && t->ftst_stuck) ? 1 : value;
		for (i = 0; i < ARRAY_SIZE(t->mode); i++) {
			if (value && t->mode[i] == MACSMC_FAN_MODE_SYSTEM) {
				t->mode[i] = MACSMC_FAN_MODE_AUTO;
			} else if (!value && !t->relock_stuck) {
				t->auto_settling[i] = false;
				t->mode[i] = MACSMC_FAN_MODE_SYSTEM;
			} else if (!value) {
				t->auto_settling[i] = false;
				t->mode[i] = t->relock_mode;
			}
		}
		return size;
	}

	switch (key & 0xff00ffff) {
	case __SMC_KEY('F', 0, 'M', 'd'):
		if (t->direct && value == MACSMC_FAN_MODE_MANUAL) {
			if (t->manual_settle[i] > 0)
				t->manual_settling[i] = true;
			else
				t->mode[i] = value;
			return size;
		}
		if (t->direct && t->mode[i] == MACSMC_FAN_MODE_MANUAL) {
			if (t->auto_settle[i] > 0)
				t->auto_settling[i] = true;
			else
				t->mode[i] = MACSMC_FAN_MODE_SYSTEM;
			return size;
		}
		if (!t->legacy && t->mode[i] == MACSMC_FAN_MODE_SYSTEM) {
			t->refused++;
			return -EIO;
		}
		if (!t->legacy && value == MACSMC_FAN_MODE_MANUAL &&
		    t->auto_needs_unlock && !t->ftst)
			return -EIO;
		if (value == MACSMC_FAN_MODE_MANUAL && t->manual_busy[i]) {
			t->manual_busy[i]--;
			return -EIO;
		}
		if (value == MACSMC_FAN_MODE_AUTO &&
		    t->mode[i] == MACSMC_FAN_MODE_MANUAL &&
		    t->auto_settle[i] > 0) {
			t->auto_settling[i] = true;
			return size;
		}
		t->auto_settling[i] = false;
		t->mode[i] = value;
		return size;
	case __SMC_KEY('F', 0, 'T', 'g'):
		KUNIT_EXPECT_EQ(t->test, t->mode[i], MACSMC_FAN_MODE_MANUAL);
		t->target_writes++;
		t->target[i] = value;
		return size;
	}
	KUNIT_FAIL(t->test, "unexpected write of %08x", key);
	return -EINVAL;
}

static void fan_test_key(struct macsmc_hwmon_sensor *sensor, const char *key, u32 type)
{
	sensor->macsmc_key = _SMC_KEY(key);
	sensor->info.type_code = type;
	sensor->info.flags = APPLE_SMC_READABLE | APPLE_SMC_WRITABLE;
}

/*
 * The SMC model only answers in the test's own thread, so the watch must not run by itself,
 * however long the test is stalled. Stay armed instead, as before the timer expired; the
 * tests call macsmc_hwmon_fans_watch() directly.
 */
static void fan_test_watch_expired(struct work_struct *work)
{
	schedule_delayed_work(to_delayed_work(work), msecs_to_jiffies(MACSMC_FAN_WATCH_MS));
}

static int macsmc_fan_test_init(struct kunit *test)
{
	static const char *const keys[2][5] = {
		{ "F0Ac", "F0Mn", "F0Mx", "F0Tg", "F0Md" },
		{ "F1Ac", "F1Mn", "F1Mx", "F1Tg", "F1Md" },
	};
	const u32 flt = __SMC_KEY('f', 'l', 't', ' '), ui8 = __SMC_KEY('u', 'i', '8', ' ');
	struct macsmc_fan_test *t;
	int i;

	if (!IS_ENABLED(CONFIG_MFD_MACSMC_KUNIT_TEST))
		kunit_skip(test, "needs CONFIG_MFD_MACSMC_KUNIT_TEST for the SMC stubs");

	t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	t->test = test;
	for (i = 0; i < 2; i++) {
		fan_test_key(&t->fans[i].now, keys[i][0], flt);
		fan_test_key(&t->fans[i].min, keys[i][1], flt);
		fan_test_key(&t->fans[i].max, keys[i][2], flt);
		fan_test_key(&t->fans[i].set, keys[i][3], flt);
		fan_test_key(&t->fans[i].mode, keys[i][4], ui8);
		t->fans[i].manual_control = true;
		t->fans[i].user_control = true;
		t->mode[i] = MACSMC_FAN_MODE_SYSTEM;
	}
	t->hwmon.smc = &t->smc;
	t->hwmon.fan.fans = t->fans;
	t->hwmon.fan.count = 2;
	t->hwmon.fan.unlock_key = SMC_KEY(Ftst);
	t->hwmon.fan.unlock_readable = true;
	mutex_init(&t->hwmon.fan.lock);
	mutex_init(&t->hwmon.die_lock);
	spin_lock_init(&t->hwmon.cache_lock);
	INIT_DELAYED_WORK(&t->hwmon.fan.watch, fan_test_watch_expired);
	fan_test_key(&t->temps[0], "TCMb", flt);
	fan_test_key(&t->temps[1], "TVD0", flt);
	t->hwmon.temp.sensors = t->temps;
	t->hwmon.temp.count = 2;
	t->temp[0] = t->temp[1] = FAN_TEST_T60;
	test->priv = t;
	fan_lease_s = 120;
	fan_guard_c = 0;
	kunit_activate_static_stub(test, apple_smc_read, fan_test_read);
	kunit_activate_static_stub(test, apple_smc_write, fan_test_write);
	return 0;
}

static void macsmc_fan_test_exit(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	if (!t)
		return;

	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	fan_lease_s = 120;
	fan_guard_c = 0;
}

static void fan_test_released(struct kunit *test, struct macsmc_fan_test *t)
{
	KUNIT_EXPECT_EQ(test, t->ftst, 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_SYSTEM);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_SYSTEM);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_FALSE(test, t->fans[0].manual);
}

/* Locked firmware: unlock on the first manual request, release on auto. */
static void macsmc_fan_test_unlock_and_release(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);

	/* A second target needs no new unlock. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 2);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* Targets are clamped to [min, max]; negative ones are refused. */
static void macsmc_fan_test_clamp(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 100), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F1350);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 100000), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, -1), -EINVAL);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/* A failed target write hands the fan straight back. */
static void macsmc_fan_test_target_write_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->fail_key = SMC_KEY(F0Tg);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	fan_test_released(test, t);
}

/* Two manual fans: the unlock is released only with the last one. */
static void macsmc_fan_test_two_fans(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	/* Removal, shutdown and suspend all restore through this. */
	macsmc_hwmon_fans_restore(&t->hwmon);
	fan_test_released(test, t);
}

static void fan_test_run_retry(struct macsmc_fan_test *t);
static void fan_test_post(struct kunit *test, smc_key key);
static void fan_test_guard(struct macsmc_fan_test *t);

/* No unlock key, and the SMC refuses manual mode: asked once, undone, watched. */
static void macsmc_fan_test_no_unlock_key(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	t->hwmon.fan.unlock_key = 0;

	/* A kernel policy does not ask at all. */
	for (int i = 0; i < 2; i++)
		t->fans[i].attrs = HWMON_F_TARGET | HWMON_F_MIN | HWMON_F_MAX;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t->writes, 0);

	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	/* Only the request: a fan still in system mode is released without AUTO. */
	KUNIT_EXPECT_EQ(test, t->refused, 1);
	KUNIT_EXPECT_EQ(test, t->writes, 1);
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
	fan_test_released(test, t);
	t->fans[0].late_until = jiffies - 1;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->writes, 1);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* Firmware without Ftst that takes a manual request in system mode. */
static struct macsmc_fan_test *fan_test_direct(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->hwmon.fan.unlock_key = 0;
	t->direct = true;
	return t;
}

/* The mode follows the request late: no target before it does (the model checks). */
static void macsmc_fan_test_direct(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);
	int reads;

	t->manual_settle[0] = 4;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_SYSTEM);
	KUNIT_EXPECT_FALSE(test, t->fans[0].late);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);

	/* The end of a lease reads the mode back too. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 3000), 0);
	t->fans[0].lease_until = jiffies - 1;
	reads = t->mode_reads;
	fan_test_run_retry(t);
	KUNIT_EXPECT_GT(test, t->mode_reads, reads);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->refused, 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 0);
}

/* The guard takes both fans from system mode, and gives both back. */
static void macsmc_fan_test_direct_guard(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp[0] = FAN_TEST_T95;
	fan_test_run_retry(t);
	for (int i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, t->mode[i], MACSMC_FAN_MODE_MANUAL);
		KUNIT_EXPECT_EQ(test, t->target[i], FAN_TEST_F5777);
	}
	t->temp[0] = FAN_TEST_T60;
	fan_test_run_retry(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	fan_test_released(test, t);
}

/* An accepted request without effect gets no target; a late effect is undone. */
static void macsmc_fan_test_direct_late(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	t->manual_settle[0] = INT_MAX;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
	fan_test_released(test, t);

	/* The watch keeps looking, and leaves the fan alone meanwhile. */
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	fan_test_released(test, t);
	t->mode[0] = MACSMC_FAN_MODE_MANUAL;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->fans[0].late);

	/* The release has armed the watch. It must not run in the polls below. */
	cancel_delayed_work_sync(&t->hwmon.fan.watch);

	/* After the watch has given up, writing 0 and suspend still look. */
	for (int i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
		t->fans[0].late_until = jiffies - 1;
		fan_test_run_retry(t);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
		t->mode[0] = MACSMC_FAN_MODE_MANUAL;
		KUNIT_EXPECT_EQ(test, i ? macsmc_hwmon_suspend(&dev) :
				macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
		fan_test_released(test, t);
	}
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
}

/* The reply to the manual request is lost, although it applied. */
static void macsmc_fan_test_direct_posted(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);

	fan_test_post(test, t->fans[0].mode.macsmc_key);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
}

/* A mismatched reply reads as -EIO, like a refusal, but the request applied. */
static void macsmc_fan_test_direct_mismatch(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);

	fan_test_post(test, t->fans[0].mode.macsmc_key);
	t->delay_ret = -EIO;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	fan_test_run_retry(t);
	fan_test_released(test, t);

	/* The same, but manual mode shows only after the fan was handed back. */
	t->manual_settle[0] = 3;
	t->delay_key = t->fans[0].mode.macsmc_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	fan_test_released(test, t);
	for (int i = 0; i < 2; i++)
		fan_test_run_retry(t);
	KUNIT_EXPECT_FALSE(test, t->manual_settling[0]);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
}

/* Firmware back in system mode refuses AUTO: released, and no suspend veto. */
static void macsmc_fan_test_direct_auto_refused(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
	fan_test_released(test, t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);

	/* A refusal in manual mode is an error, and the fan stays ours. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), -EIO);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	t->fail_key = 0;
	fan_test_run_retry(t);
	fan_test_released(test, t);
}

/* Without Ftst, a fan initially in AUTO still verifies release on every path. */
static void macsmc_fan_test_direct_from_auto(struct kunit *test)
{
	struct macsmc_fan_test *t = fan_test_direct(test);
	struct platform_device pdev = {};
	int reads;

	platform_set_drvdata(&pdev, &t->hwmon);

	/*
	 * Lease expiry on fan 2 acquired from AUTO: if post-AUTO readback fails,
	 * ownership and retry must stay active instead of dropping silently.
	 */
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->fans[1].lease_until = jiffies - 1;
	t->fail_read_key = t->fans[1].mode.macsmc_key;
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->fans[1].manual);
	KUNIT_EXPECT_TRUE(test, t->fans[1].release_pending);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	t->fail_read_key = 0;

	/* Retry polls until mode settles out of MANUAL (pre-read + 2 post-reads). */
	t->mode[1] = MACSMC_FAN_MODE_MANUAL;
	t->auto_settle[1] = 2;
	reads = t->mode_reads;
	fan_test_run_retry(t);
	KUNIT_EXPECT_FALSE(test, t->auto_settling[1]);
	KUNIT_EXPECT_EQ(test, t->auto_settle[1], 0);
	KUNIT_EXPECT_GE(test, t->mode_reads - reads, 3);
	fan_test_released(test, t);

	/*
	 * Suspend where AUTO applied in firmware (mode is now SYSTEM) but the
	 * reply came back as -EIO: readback confirms release with no suspend veto.
	 */
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	fan_test_post(test, t->fans[1].mode.macsmc_key);
	t->delay_ret = -EIO;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&pdev.dev), 0);
	fan_test_released(test, t);
	t->busy_writes = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&pdev.dev), 0);

	/* Suspend refusal while still MANUAL keeps release_pending and retries. */
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->fail_key = t->fans[1].mode.macsmc_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&pdev.dev), -EIO);
	KUNIT_EXPECT_TRUE(test, t->fans[1].release_pending);
	t->fail_key = 0;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&pdev.dev), 0);

	/* Guard release verifies delayed settle on fan 2 acquired from AUTO too. */
	fan_test_guard(t);
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->temp[0] = FAN_TEST_T95;
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	t->temp[0] = FAN_TEST_T60;
	t->auto_settle[1] = 2;
	reads = t->mode_reads;
	fan_test_run_retry(t);
	KUNIT_EXPECT_FALSE(test, t->auto_settling[1]);
	KUNIT_EXPECT_EQ(test, t->auto_settle[1], 0);
	KUNIT_EXPECT_GE(test, t->mode_reads - reads, 3);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	fan_test_released(test, t);

	/* Shutdown verifies delayed settle on a fan acquired from AUTO. */
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->auto_settle[1] = 2;
	reads = t->mode_reads;
	macsmc_hwmon_shutdown(&pdev);
	KUNIT_EXPECT_FALSE(test, t->auto_settling[1]);
	KUNIT_EXPECT_EQ(test, t->auto_settle[1], 0);
	KUNIT_EXPECT_GE(test, t->mode_reads - reads, 3);
	fan_test_released(test, t);
}

/* A fan without apple,fan-manual-control refuses a target, with no SMC write. */
static void macsmc_fan_test_not_manual(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->fans[0].manual_control = false;
	t->fans[0].user_control = false;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t->writes, 0);

	/* Nor does the guard's path ask for it directly without an unlock key. */
	fan_test_direct(test);
	scoped_guard(mutex, &t->hwmon.fan.lock)
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_manual(&t->hwmon, &t->fans[0], true),
				-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_SYSTEM);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
}

/* Firmware that takes the mode directly keeps the mode 0 restore. */
static void macsmc_fan_test_legacy(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->legacy = true;
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 0);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* A legacy write-only mode key keeps working without a new read requirement. */
static void macsmc_fan_test_legacy_write_only(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->legacy = true;
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->fans[0].mode.info.flags &= ~APPLE_SMC_READABLE;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode_reads, 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 0);
}

/* Suspend, resume and shutdown do not write untouched fan keys. */
static void macsmc_fan_test_untouched(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct platform_device pdev = {};

	platform_set_drvdata(&pdev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&pdev.dev), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&pdev.dev), 0);
	macsmc_hwmon_shutdown(&pdev);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	fan_test_released(test, t);
}

/* Suspend releases a manual target; resume never reapplies it. */
static void macsmc_fan_test_suspend_manual(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int writes;

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	fan_test_released(test, t);
	writes = t->writes;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EBUSY);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->writes, writes);
	fan_test_released(test, t);
	/* A fresh userspace request is still accepted after resume. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* A failed unlock leaves the fan with the firmware. */
static void macsmc_fan_test_unlock_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->fail_key = SMC_KEY(Ftst);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

static void fan_test_enable_controllable(struct macsmc_fan_test *t)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(t->fans); i++)
		t->fans[i].attrs = HWMON_F_TARGET | HWMON_F_MIN | HWMON_F_MAX;
}

/* A live AUTO write failure keeps ownership so the next release retries. */
static void macsmc_fan_test_auto_write_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->fail_key = SMC_KEY(F0Md);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_EXPECT_FALSE(test, t->fans[1].kernel);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->fail_key = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);

	/* At suspend, failed AUTO writes still yield to the global relock. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->fail_key = SMC_KEY(F0Md);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	fan_test_released(test, t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
}

/*
 * Two fans on their way down after the last kernel request, on a machine
 * without apple,fan-guard-keys: nothing but the ramp keeps the watch going.
 */
static void fan_test_ramping(struct kunit *test, struct macsmc_fan_test *t, struct device *dev)
{
	dev_set_drvdata(dev, &t->hwmon);
	fan_test_enable_controllable(t);
	t->hwmon.fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(dev, 1000, 0), 5777);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(dev, 0, 0), 0);
	KUNIT_ASSERT_TRUE(test, t->fans[0].kernel);
	KUNIT_ASSERT_TRUE(test, t->fans[1].kernel);
}

/* Lets @ms of the ramp pass. */
static void fan_test_elapse(struct macsmc_fan_test *t, unsigned int ms)
{
	for (int i = 0; i < ARRAY_SIZE(t->fans); i++)
		t->fans[i].ramp_jiffies -= msecs_to_jiffies(ms);
}

/* A fan that firmware reclaims on the way down stays with firmware. */
static void macsmc_fan_test_ramp_reclaimed(struct kunit *test)
{
	static const u8 modes[] = { MACSMC_FAN_MODE_SYSTEM, MACSMC_FAN_MODE_AUTO };
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	for (int i = 0; i < ARRAY_SIZE(modes); i++) {
		int target_writes;

		fan_test_ramping(test, t, &dev);
		target_writes = t->target_writes;
		t->mode[0] = t->mode[1] = modes[i];
		fan_test_elapse(t, MACSMC_FAN_RAMP_DOWN_MS / 2);
		fan_test_run_retry(t);
		KUNIT_EXPECT_EQ(test, t->target_writes, target_writes);
		fan_test_released(test, t);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	}
}

/* A refused AUTO at the end of the ramp is retried, from the watch or a request. */
static void macsmc_fan_test_ramp_auto_refused(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	for (int i = 0; i < 2; i++) {
		fan_test_ramping(test, t, &dev);
		fan_test_elapse(t, MACSMC_FAN_RAMP_DOWN_MS);
		t->fail_key = SMC_KEY(F0Md);
		if (i) {
			cancel_delayed_work_sync(&t->hwmon.fan.watch);
			KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
		} else {
			fan_test_run_retry(t);
		}
		KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
		KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
		KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
		t->fail_key = 0;
		fan_test_run_retry(t);
		fan_test_released(test, t);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	}
}

/* A suspend that is vetoed on the way down does not start the ramp again. */
static void macsmc_fan_test_ramp_suspend_veto(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int target_writes;

	fan_test_ramping(test, t, &dev);
	target_writes = t->target_writes;
	t->fail_key = SMC_KEY(F0Md);
	t->fail_relock = true;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), -EIO);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	t->fail_key = 0;
	t->fail_relock = false;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->target_writes, target_writes);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* The end of a userspace target does not ramp, even where a kernel one came first. */
static void macsmc_fan_test_ramp_user_release(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	fan_test_ramping(test, t, &dev);
	for (int i = 0; i < 2; i++)
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, i, 2500), 0);
	for (int i = 0; i < 2; i++)
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, i, 0), 0);
	fan_test_released(test, t);
}

/*
 * The GPU governor holds its last request for longer than the ramp before it
 * drops it. Nothing runs the watch meanwhile, so the ramp has to start when the
 * request changes and not when the fans were last looked at.
 */
static void macsmc_fan_test_ramp_after_hold(struct kunit *test)
{
	static const unsigned int next[] = { 0, 100 };
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);
	t->hwmon.fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	for (int i = 0; i < ARRAY_SIZE(next); i++) {
		u32 half;

		KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
		fan_test_elapse(t, 2 * MACSMC_FAN_RAMP_DOWN_MS);

		KUNIT_ASSERT_GE(test, macsmc_hwmon_fans_request(&dev, next[i], 0), 0);
		KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
		KUNIT_EXPECT_TRUE(test, t->fans[1].manual);
		KUNIT_EXPECT_GT(test, t->fans[0].ramp_permille, 990);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
		KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

		fan_test_elapse(t, MACSMC_FAN_RAMP_DOWN_MS / 2);
		fan_test_run_retry(t);
		half = t->target[0];
		KUNIT_EXPECT_LT(test, half, FAN_TEST_F5777);
		KUNIT_EXPECT_GT(test, half, FAN_TEST_F3000);

		macsmc_hwmon_fans_request(&dev, 0, 0);
		fan_test_elapse(t, MACSMC_FAN_RAMP_DOWN_MS);
		fan_test_run_retry(t);
		fan_test_released(test, t);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	}
}

/* A userspace target ends the ramp: nothing of it is left when its lease runs out. */
static void macsmc_fan_test_ramp_user_lease(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	for (int held = 0; held < 2; held++) {
		int target_writes;

		if (held) {
			/* The kernel's request ends while userspace has the fans. */
			dev_set_drvdata(&dev, &t->hwmon);
			KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
		} else {
			fan_test_ramping(test, t, &dev);
		}
		for (int i = 0; i < 2; i++)
			KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, i, 2500), 0);
		if (held)
			KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
		target_writes = t->target_writes;
		for (int i = 0; i < 2; i++)
			t->fans[i].lease_until = jiffies - 1;
		fan_test_run_retry(t);
		KUNIT_EXPECT_EQ(test, t->target_writes, target_writes);
		fan_test_released(test, t);
	}
}

/*
 * A governor that asks again every second with a step keeps its fan target while
 * the request moves by less than the step, also when the watch runs in between.
 */
static void macsmc_fan_test_ramp_keeps_step(struct kunit *test)
{
	static const unsigned int next[] = { 490, 495, 490, 495 };
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int target_writes;

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);
	t->hwmon.fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(&dev, 500, 0), 0);
	target_writes = t->target_writes;

	for (int i = 0; i < ARRAY_SIZE(next); i++) {
		fan_test_elapse(t, 1000);
		if ((i & 1) && delayed_work_pending(&t->hwmon.fan.watch))
			fan_test_run_retry(t);
		KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(&dev, next[i], 150), 0);
	}
	KUNIT_EXPECT_EQ(test, t->target_writes, target_writes);
}

/* A failed relock write leaves unlocked set so the next release retries. */
static void macsmc_fan_test_relock_write_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->fail_key = SMC_KEY(Ftst);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->fail_key = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);
}

/* Relock stays pending across readback errors so repeated releases recheck. */
static void macsmc_fan_test_relock_readback_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int ftst_writes;

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->fail_read_key = SMC_KEY(F1Md);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	/* Repeated release still fails and retries relock once while readback fails. */
	ftst_writes = t->ftst_writes;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, ftst_writes + 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->fail_read_key = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);

	/* A fresh manual request after a readback failure re-unlocks Ftst. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->fail_read_key = SMC_KEY(F1Md);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	t->fail_read_key = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);
}

/* A relock readback timeout keeps unlocked set until a later release confirms firmware mode. */
static void macsmc_fan_test_relock_timeout(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);

	/* A fan stuck in MANUAL after Ftst=0 must time out and keep unlocked set. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->relock_stuck = true;
	t->relock_mode = MACSMC_FAN_MODE_MANUAL;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->relock_stuck = false;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	/* Prevent the retry watch queued by the first timeout from firing during the next wait. */
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	fan_test_released(test, t);

	/* Ftst staying 1 must also time out even when fans already read AUTO. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	t->ftst_stuck = true;
	t->relock_stuck = true;
	t->relock_mode = MACSMC_FAN_MODE_AUTO;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->ftst_stuck = false;
	t->relock_stuck = false;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);
}

/* On a warm machine, clearing Ftst leaves active fans in AUTO; relock and suspend succeed. */
static void macsmc_fan_test_relock_warm_auto(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);

	t->relock_stuck = true;
	t->relock_mode = MACSMC_FAN_MODE_AUTO;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), 5777);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.unlocked);

	/* Warm-machine suspend must also succeed without vetoing sleep. */
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.stopped);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
}

/* A stopped fan may leave mode 3 before the manual-mode write is ready. */
static void macsmc_fan_test_stopped_manual_busy(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, t->target[0], 0);
	t->manual_busy[0] = 2;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->manual_busy[0], 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	/* Unlock, three mode attempts, then the target. No locked-mode write. */
	KUNIT_EXPECT_EQ(test, t->writes, 5);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 2);
}

/* Exhausting the post-unlock retries must release Ftst, without a target. */
static void macsmc_fan_test_manual_busy_timeout(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->fail_key = SMC_KEY(F0Md);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	fan_test_released(test, t);
	KUNIT_EXPECT_GT(test, t->writes, 3);
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 2);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* Taking over an already spinning firmware fan needs no unlock or retry. */
static void macsmc_fan_test_spinning(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->target[0] = FAN_TEST_F1350;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->writes, 2);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
}

/* Guard keys as the device tree lists them: TCMb and TVD0 both present. */
static void fan_test_guard(struct macsmc_fan_test *t)
{
	t->hwmon.fan.guard_listed = true;
	t->hwmon.fan.guard_count = 2;
	t->hwmon.fan.guard_limit = 90000;
	t->hwmon.fan.guard_hyst = 10000;
	t->temps[0].guard = true;
	t->temps[1].guard = true;
}

/* Apply a write before losing its reply. Refuse cleanup until RX catches up. */
static int fan_test_post_write(struct apple_smc *smc, smc_key key, const void *buf, size_t size)
{
	struct macsmc_fan_test *t = container_of(smc, struct macsmc_fan_test, smc);
	int ret;

	if (t->busy_writes) {
		t->busy_writes--;
		return -EBUSY;
	}
	ret = fan_test_write(smc, key, buf, size);
	if (ret < 0 || key != t->delay_key)
		return ret;
	t->delay_key = 0;
	t->busy_writes = 1;
	return t->delay_ret;
}

static void fan_test_post(struct kunit *test, smc_key key)
{
	struct macsmc_fan_test *t = test->priv;

	t->delay_key = key;
	t->delay_ret = -ETIMEDOUT;
	kunit_activate_static_stub(test, apple_smc_write, fan_test_post_write);
}

static void macsmc_fan_test_posted_unlock(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_post(test, t->hwmon.fan.unlock_key);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	t->fail_read_key = t->fans[1].mode.macsmc_key;
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	t->fail_read_key = 0;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 0);
}

static void macsmc_fan_test_posted_mode(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	fan_test_post(test, t->fans[0].mode.macsmc_key);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	t->fail_read_key = t->fans[0].mode.macsmc_key;
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	t->fail_read_key = 0;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);
}

static void macsmc_fan_test_posted_target(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);
	t->fans[0].manual_control = false;
	t->fans[1].attrs = 0;
	fan_test_post(test, t->fans[0].set.macsmc_key);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 1000, 0), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_FALSE(test, t->fans[0].kernel);
	t->busy_writes = 2;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

static void macsmc_fan_test_posted_suspend(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	fan_test_post(test, t->fans[0].mode.macsmc_key);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.stopped);
	fan_test_run_retry(t);
	fan_test_released(test, t);
}

static void macsmc_fan_test_posted_shutdown(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct platform_device pdev = {};

	platform_set_drvdata(&pdev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	fan_test_post(test, t->fans[0].mode.macsmc_key);
	macsmc_hwmon_shutdown(&pdev);
	fan_test_released(test, t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

static void macsmc_fan_test_posted_unbind(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_post(test, t->fans[0].set.macsmc_key);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ETIMEDOUT);
	t->busy_writes = 2;
	macsmc_hwmon_fans_teardown(&t->hwmon);
	fan_test_released(test, t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);
}

/* Run the watch now, in the test's task, where the SMC model answers. */
static void fan_test_watch(struct macsmc_fan_test *t)
{
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	/* Model MACSMC_FAN_WATCH_MS (2000 ms >> 300 ms TTL) elapsing. */
	macsmc_hwmon_invalidate_cache(&t->hwmon);
	macsmc_hwmon_fans_watch(&t->hwmon.fan.watch.work);
}

/* A target arms the lease and the watch; a cool run leaves the fan alone and the watch armed. */
static void macsmc_fan_test_guard_cool(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_TRUE(test, time_after(t->fans[0].lease_until, jiffies));
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/* Both fans held at their maximum by the guard. */
static void fan_test_held(struct kunit *test, struct macsmc_fan_test *t)
{
	int i;

	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, t->mode[i], MACSMC_FAN_MODE_MANUAL);
		KUNIT_EXPECT_EQ(test, t->target[i], FAN_TEST_F5777);
		KUNIT_EXPECT_TRUE(test, t->fans[i].guard_held);
		KUNIT_EXPECT_FALSE(test, t->fans[i].kernel);
	}
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* Both releases race the reply: fan 0 reached AUTO, fan 1 stayed manual. */
static void fan_test_post_auto(struct kunit *test, struct macsmc_fan_test *t)
{
	fan_test_post(test, t->fans[0].mode.macsmc_key);
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_FALSE(test, t->fans[1].release_pending);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* Renew before the watch retries either expired lease. */
static void macsmc_fan_test_posted_auto_renew(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int reads;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 1350), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->fans[0].lease_until = jiffies - 1;
	t->fans[1].lease_until = jiffies - 1;
	fan_test_post_auto(test, t);

	reads = t->mode_reads;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_GT(test, t->mode_reads, reads);
	KUNIT_EXPECT_FALSE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);

	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/* Reheating must restore the maximum even if AUTO lost its reply. */
static void macsmc_fan_test_posted_auto_reheat(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int reads;

	fan_test_guard(t);
	t->temp[0] = FAN_TEST_T95;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T79;
	fan_test_post_auto(test, t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, t->fans[0].guard_held);
	KUNIT_EXPECT_TRUE(test, t->fans[1].guard_held);

	reads = t->mode_reads;
	t->temp[0] = FAN_TEST_T95;
	fan_test_run_retry(t);
	fan_test_held(test, t);
	KUNIT_EXPECT_GT(test, t->mode_reads, reads);
	KUNIT_EXPECT_FALSE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_EQ(test, t->target_writes, 3);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);

	t->temp[0] = FAN_TEST_T79;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* Hot at the request: the target is refused with -EAGAIN and every fan runs at its maximum. */
static void macsmc_fan_test_guard_hot_refuses(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	t->temp[1] = FAN_TEST_T95;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	/* Neither a new target nor a hand-back from userspace while held. */
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), -EAGAIN);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), -EAGAIN);
	fan_test_held(test, t);
	t->temp[1] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* The limit is inclusive: 89 C passes, 90 C does not. */
static void macsmc_fan_test_guard_boundary(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	t->temp[0] = FAN_TEST_T89;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp[0] = FAN_TEST_T90;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
}

/*
 * A guard temperature at the limit puts every fan at its maximum, also one the
 * user did not set; the hold lasts until the hysteresis below the limit (80 C
 * still holds, 79 C releases), and the lease does not end it.
 */
static void macsmc_fan_test_guard_trips(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp[0] = FAN_TEST_T95;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T89;
	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T80;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T79;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	/* Cool again: userspace may set a target. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/*
 * A guard temperature that cannot be read is not a cool one: with a fan out of
 * the SMC's loop the fans go to their maximum until it reads cool again.
 */
static void macsmc_fan_test_guard_read_fails(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp_fails = true;
	fan_test_watch(t);
	fan_test_held(test, t);
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp_fails = false;
	fan_test_watch(t);
	fan_test_released(test, t);
	/* Unreadable with every fan at the SMC: refused, nothing written. */
	t->temp_fails = true;
	t->writes = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EIO);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	fan_test_released(test, t);
}

/* The guard takes a fan a kernel policy holds; kernel requests leave held fans alone. */
static void macsmc_fan_test_guard_takes_kernel(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	t->fans[0].attrs = HWMON_F_TARGET | HWMON_F_MIN | HWMON_F_MAX;
	t->fans[1].attrs = HWMON_F_TARGET | HWMON_F_MIN | HWMON_F_MAX;
	fan_test_guard(t);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(&dev, 500, 0), 0);
	KUNIT_EXPECT_TRUE(test, t->fans[1].kernel);
	t->temp[0] = FAN_TEST_T95;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 500, 0), -ENODEV);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(&dev, 500, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);
}

/* A fan that refuses its maximum goes back to the SMC; the hold retries it on each tick. */
static void macsmc_fan_test_guard_max_refused(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp[0] = FAN_TEST_T95;
	t->fail_key = SMC_KEY(F1Tg);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_TRUE(test, t->fans[0].guard_held);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_EXPECT_FALSE(test, t->fans[1].guard_held);
	t->fail_key = 0;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);
}

/* Unbind, suspend and shutdown end a hold with the fans. */
static void macsmc_fan_test_guard_restore(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	t->temp[0] = FAN_TEST_T95;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	macsmc_hwmon_fans_restore_action(&t->hwmon);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, t->fans[1].guard_held);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	fan_test_released(test, t);
}

/* Guard keys and a limit but no hysteresis in the device tree: manual control is refused. */
static void macsmc_fan_test_no_hyst_refuses(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	t->hwmon.fan.guard_hyst = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ENODEV);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
}

/* Keys listed but none on this SMC: manual control is refused. */
static void macsmc_fan_test_guard_none_present(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->hwmon.fan.guard_listed = true;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ENODEV);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	fan_test_released(test, t);
}

/* Without guard keys nothing watches a manual fan: userspace may not set one. */
static void macsmc_fan_test_no_guard_keys(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	t->fans[0].attrs = t->fans[1].attrs = BIT(hwmon_fan_target);
	macsmc_hwmon_fans_init_user_control(&t->hwmon);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_is_visible(&t->fans[0], hwmon_fan_target), 0444);

	fan_test_guard(t);
	t->fans[1].manual_control = false;
	macsmc_hwmon_fans_init_user_control(&t->hwmon);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_is_visible(&t->fans[0], hwmon_fan_target), 0644);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_is_visible(&t->fans[1], hwmon_fan_target), 0444);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), -EOPNOTSUPP);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/* A target the writer does not repeat lapses; one written again keeps going. */
static void macsmc_fan_test_lease(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	unsigned long first;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	first = t->fans[0].lease_until;
	t->fans[0].lease_until = jiffies + 2;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_TRUE(test, time_after_eq(t->fans[0].lease_until, first));
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);

	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* A hand-back the SMC refuses keeps the watch running until it succeeds. */
static void macsmc_fan_test_watch_retries(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fans[0].lease_until = jiffies - 1;
	t->fail_key = SMC_KEY(F0Md);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	t->fail_key = 0;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* A GPU target has no userspace lease, but the same emergency limit applies. */
static void macsmc_fan_test_watch_kernel(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_guard(t);
	fan_test_enable_controllable(t);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(&dev, 500, 0), 0);
	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	t->temp[0] = FAN_TEST_T95;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T79;
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	fan_test_released(test, t);
}

#if IS_ENABLED(CONFIG_THERMAL)
static void fan_test_cooling_init(struct kunit *test, struct macsmc_fan_test *t)
{
	t->hwmon.dev = kunit_device_register(test, "macsmc-fan-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, t->hwmon.dev);
	dev_set_drvdata(t->hwmon.dev, &t->hwmon);
	fan_test_enable_controllable(t);
	fan_test_guard(t);
	t->hwmon.fan.guard_limit = 100000;
	t->hwmon.die_count = 2;
	t->temps[0].die = t->temps[1].die = true;
	/* Run work synchronously in the task with the SMC static stubs. */
	disable_delayed_work_sync(&t->hwmon.fan.watch);
}

static void fan_test_sample(struct kunit *test, struct thermal_zone_device *tz,
			    int sensor, u32 value, unsigned long state)
{
	struct macsmc_fan_test *t = test->priv;

	t->temp[sensor] = value;
	t->hwmon.die_cache_valid = false;
	macsmc_hwmon_invalidate_cache(&t->hwmon);
	if (t->hwmon.fan.temp_valid)
		t->hwmon.fan.temp_jiffies -= msecs_to_jiffies(MACSMC_FAN_POLL_MS);
	thermal_zone_device_update(tz, THERMAL_EVENT_UNSPECIFIED);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.cooling_state, state);
	fan_test_watch(t);
}

/* Exercise real thermal core binding, trip hysteresis and governor decisions. */
static void macsmc_fan_test_cooling_trips(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct thermal_zone_device *tz;
	int writes;

	fan_test_cooling_init(test, t);
	t->hwmon.fan.guard_count = 0;
	KUNIT_EXPECT_PTR_EQ(test, macsmc_fan_register(&t->hwmon), NULL);
	t->hwmon.fan.guard_count = 2;
	t->fans[0].manual_control = t->fans[1].manual_control = false;
	KUNIT_EXPECT_PTR_EQ(test, macsmc_fan_register(&t->hwmon), NULL);
	t->fans[0].manual_control = t->fans[1].manual_control = true;
	tz = macsmc_fan_register(&t->hwmon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	/* Initial cool baseline at 50 C, then a single 80 C spike stays at 0. */
	t->temp[0] = t->temp[1] = 0x42480000; /* 50 C */
	fan_test_sample(test, tz, 0, 0x42480000, 0);
	fan_test_sample(test, tz, 0, FAN_TEST_T80, 0);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
	/* Sustained 65 C from cool baseline settles past the first trip. */
	t->hwmon.fan.temp_valid = false;
	fan_test_sample(test, tz, 0, 0x42820000, 1); /* 65 C */
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F1350);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F2500);
	writes = t->target_writes;
	fan_test_sample(test, tz, 0, FAN_TEST_T60, 1);
	KUNIT_EXPECT_EQ(test, t->target_writes, writes);
	/* Sustained 80 C ramps smoothly and converges to state 6. */
	for (int step = 0; step < 12; step++) {
		t->temp[1] = FAN_TEST_T80;
		t->hwmon.die_cache_valid = false;
		macsmc_hwmon_invalidate_cache(&t->hwmon);
		t->hwmon.fan.temp_jiffies -= msecs_to_jiffies(MACSMC_FAN_POLL_MS);
		thermal_zone_device_update(tz, THERMAL_EVENT_UNSPECIFIED);
		fan_test_watch(t);
	}
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.cooling_state, 6);
	KUNIT_EXPECT_GT(test, t->target[1], FAN_TEST_F3000);
	/* >= 95 C bypasses rise smoothing and jumps straight to full speed. */
	fan_test_sample(test, tz, 1, FAN_TEST_T95, 10);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_EQ(test, t->target[1], FAN_TEST_F5777);
	fan_test_sample(test, tz, 1, FAN_TEST_T89, 10);
	fan_test_sample(test, tz, 1, FAN_TEST_T79, 6);
	fan_test_sample(test, tz, 1, FAN_TEST_T60, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	fan_test_sample(test, tz, 0, 0x42480000, 1);
	fan_test_sample(test, tz, 1, 0x42480000, 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 2);
}

static int fan_test_profile;
static unsigned int fan_test_profile_reads;

static int fan_test_read_profile(struct macsmc_hwmon *hwmon)
{
	fan_test_profile_reads++;
	return fan_test_profile;
}

static void macsmc_fan_test_cooling_profiles(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct thermal_cooling_device cdev = { .devdata = hwmon };
	struct macsmc_hwmon_fans *fans = &hwmon->fan;
	struct thermal_zone_device *tz;
	int perf = PLATFORM_PROFILE_PERFORMANCE;
	int balanced = PLATFORM_PROFILE_BALANCED;
	int low = PLATFORM_PROFILE_LOW_POWER;

	fan_test_cooling_init(test, t);

	/* Neither die limits nor fan guard configured: fail safe to full curve. */
	fans->guard_listed = false;
	fans->guard_limit = 0;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 80000), 1000);
	fans->guard_limit = 100000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 1000);

	/* Guard listed without a guard limit also fails safe. */
	fans->guard_listed = true;
	fans->guard_limit = 0;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 1000);

	/*
	 * Guard-only board (e.g. M1/M2/M4 Pro/Max with apple,fan-guard-millicelsius
	 * and no apple,soc-die-passive-millicelsius): profile curves anchor at the
	 * guard limit and honour fan_guard_c overrides.
	 */
	fans->guard_limit = 100000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, -ENODEV, 80000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, perf, 90000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 95000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 100000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 96000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 98000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 100000), 1000);
	fan_guard_c = 90;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 85000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 86000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 88000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 90000), 1000);
	fan_guard_c = 120;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 95000), 500);
	fan_guard_c = 0;

	/* Guard-only macsmc_fan_get_temp() must read CLPC profile and limit demand. */
	hwmon->die_count = 0;
	fan_test_profile = balanced;
	fan_test_profile_reads = 0;
	kunit_activate_static_stub(test, macsmc_fan_read_profile, fan_test_read_profile);
	tz = macsmc_fan_register(hwmon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);
	/* Enabling the zone runs an initial update; reset count and filter baseline. */
	KUNIT_EXPECT_EQ(test, fan_test_profile_reads, 1U);
	fan_test_profile_reads = 0;
	fans->temp_valid = false;

	/* 80 C in balanced: trip state is active (6), but ceiling is 0 so fans stay off. */
	fan_test_sample(test, tz, 0, FAN_TEST_T80, 6);
	KUNIT_EXPECT_EQ(test, fan_test_profile_reads, 1U);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 0U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 0U);
	fan_test_released(test, t);

	/* 95 C in balanced: ceiling lifts to 500 permille (half RPM range). */
	fan_test_sample(test, tz, 0, FAN_TEST_T95, 10);
	KUNIT_EXPECT_EQ(test, fan_test_profile_reads, 2U);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 500U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 500U);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

	/* Switching to low-power at 95 C drops ceiling back to 0 and releases fans. */
	fan_test_profile = low;
	fan_test_sample(test, tz, 0, FAN_TEST_T95, 10);
	KUNIT_EXPECT_EQ(test, fan_test_profile_reads, 3U);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 0U);
	fan_test_released(test, t);

	/* 98 C in low-power: ceiling lifts to 500 permille. */
	fan_test_sample(test, tz, 0, 0x42c40000, 10); /* 98.0f */
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 500U);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

	/* Performance mode at 79 C (below trip 7's 80 C hysteresis) uses full curve. */
	fan_test_profile = perf;
	fan_test_sample(test, tz, 0, FAN_TEST_T79, 6);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 1000U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 600U);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

	/* Cool both sensors below 59 C and stop zone polling before mutating limits. */
	t->temp[1] = 0x42480000; /* 50.0f */
	fan_test_sample(test, tz, 0, 0x42480000, 0); /* 50.0f */
	fan_test_released(test, t);
	thermal_zone_device_disable(tz);
	fans->zone_disabled = false;
	kunit_deactivate_static_stub(test, macsmc_fan_read_profile);
	t->temp[0] = t->temp[1] = FAN_TEST_T60;
	fans->temp_valid = false;
	fans->profile_limit = 0;
	hwmon->die_count = 2;

	/* Both die_limits_valid and guard_listed: uses min(die_passive_mc, guard_limit). */
	hwmon->die_limits_valid = true;
	hwmon->die_passive_mc = 94000;
	fans->guard_limit = 100000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 84000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 89000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 94000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 90000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 92000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 94000), 1000);

	hwmon->die_passive_mc = 100000;
	fans->guard_limit = 90000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 80000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 85000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 1000);

	/* Die limits without guard use die_passive_mc directly. */
	fans->guard_listed = false;
	fans->guard_limit = 0;
	hwmon->die_passive_mc = 94000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 89000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 92000), 500);

	fans->guard_listed = true;
	fans->guard_limit = 100000;
	hwmon->die_passive_mc = 100000;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, -ENODEV, 80000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, perf, 90000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 95000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 100000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 90000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 98000), 500);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 100000), 1000);
	fan_guard_c = 90;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, low, 90000), 1000);
	fan_guard_c = 0;

	/* Each profile must take effect even at a constant trip state. */
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 10), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 1000);
	fans->temp_valid = true;
	fans->profile_limit = macsmc_fan_profile_limit(hwmon, perf, 95000);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	fans->profile_limit = macsmc_fan_profile_limit(hwmon, balanced, 95000);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 500);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);
	fans->profile_limit = macsmc_fan_profile_limit(hwmon, low, 95000);
	fan_test_watch(t);
	fan_test_released(test, t);

	/* A zero thermal contribution cannot silence the GPU or the guard. */
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(hwmon->dev, 1000, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(hwmon->dev, 0, 0), 0);
	fan_test_released(test, t);
	t->temp[0] = 0x42c80000; /* 100 C */
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);
}

/* A short gap between two hot loads must not restart cold fan spin-up. */
static void macsmc_fan_test_desktop_rebound(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct macsmc_hwmon_fans *fans = &hwmon->fan;
	struct thermal_zone_device *tz;
	int balanced = PLATFORM_PROFILE_BALANCED;

	fan_test_cooling_init(test, t);
	hwmon->die_limits_valid = true;
	hwmon->die_passive_mc = 100000;
	hwmon->die_hot_mc = 110000;
	fans->guard_hyst = 10000;
	fans->ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	fan_test_profile = balanced;
	kunit_activate_static_stub(test, macsmc_fan_read_profile, fan_test_read_profile);

	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 96000), 420U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 100000), 600U);
	fans->desktop = true;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 85000), 0U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 90000), 150U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 96000), 800U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 98000), 800U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced,
								103000, 99000), 800U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 103000), 900U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, balanced, 106000), 1000U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, PLATFORM_PROFILE_LOW_POWER,
						      98000), 200U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit(hwmon, PLATFORM_PROFILE_PERFORMANCE,
						      90000), 1000U);

	t->temp[0] = t->temp[1] = 0x42200000; /* 40 C */
	tz = macsmc_fan_register(hwmon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);
	/* An isolated spike from idle stays quiet. */
	fan_test_sample(test, tz, 0, 0x42bc0000, 0); /* 94 C */
	fan_test_released(test, t);

	/* A warm fan stays kernel-owned while it coasts down through 79 C. */
	fan_test_sample(test, tz, 0, FAN_TEST_T95, 10);
	KUNIT_ASSERT_TRUE(test, t->fans[0].kernel);
	fan_test_sample(test, tz, 0, FAN_TEST_T79, 6);
	KUNIT_ASSERT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 0U);
	fan_test_elapse(t, 12000);
	fan_test_watch(t);
	for (int i = 0; i < ARRAY_SIZE(t->fans); i++)
		KUNIT_EXPECT_LT(test, t->target[i], FAN_TEST_F3000);

	/* One poll later the filtered zone is still below the pre-spin band. */
	fan_test_sample(test, tz, 0, 0x42bc0000, 7);
	KUNIT_EXPECT_LT(test, fans->temp_mc, 85000);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, 583U);
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 583U);
	/* 1350 + (5777 - 1350) * 583 / 1000 = 3930 RPM. */
	for (int i = 0; i < ARRAY_SIZE(t->fans); i++)
		KUNIT_EXPECT_EQ(test, t->target[i], 0x4575a000U);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);
	fans->ramp_ms = 0;
	fan_test_sample(test, tz, 0, 0x42480000, 0);
	fan_test_released(test, t);
}

/*
 * Disabling macsmc_fans while warm releases thermal fan ownership and disarms
 * the guard for idle fans without disturbing userspace or GPU owners, and
 * re-enabling while still warm restores active cooling cleanly.
 */
static void macsmc_fan_test_zone_disable(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct thermal_cooling_device cdev = { .devdata = hwmon };
	struct thermal_zone_device *tz;
	unsigned long state = 99;

	fan_test_cooling_init(test, t);
	KUNIT_EXPECT_FALSE(test, macsmc_hwmon_fans_managed(hwmon->dev));

	tz = macsmc_fan_register(hwmon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);
	KUNIT_EXPECT_TRUE(test, macsmc_hwmon_fans_managed(hwmon->dev));

	/* Drive active cooling to state 6 at 80 C. */
	t->temp[0] = FAN_TEST_T80;
	t->temp[1] = FAN_TEST_T80;
	hwmon->fan.temp_valid = false;
	fan_test_sample(test, tz, 0, FAN_TEST_T80, 6);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

	/* Disabling while warm releases thermal ownership and stops guard trips. */
	KUNIT_ASSERT_EQ(test, thermal_zone_device_disable(tz), 0);
	KUNIT_EXPECT_TRUE(test, hwmon->fan.zone_disabled);
	KUNIT_EXPECT_TRUE(test, macsmc_hwmon_fans_managed(hwmon->dev));
	KUNIT_EXPECT_EQ(test, macsmc_fan_thermal_demand(hwmon), 0U);
	KUNIT_ASSERT_EQ(test, macsmc_fan_get_state(&cdev, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0UL);
	fan_test_watch(t);
	fan_test_released(test, t);

	/* At 100 C with zone disabled and no manual fan, guard must stay disarmed. */
	t->temp[0] = 0x42c80000; /* 100 C */
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, hwmon->fan.guard_hot);
	fan_test_released(test, t);

	/* Userspace and GPU ownership still work and remain guarded while disabled. */
	t->temp[0] = FAN_TEST_T80;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(hwmon, 0, 2500), 0);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(hwmon->dev, 500, 0), 0);
	t->temp[0] = 0x42c80000; /* 100 C */
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, hwmon->fan.guard_hot);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, hwmon->fan.guard_hot);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(hwmon, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(hwmon->dev, 0, 0), 0);
	fan_test_released(test, t);

	/*
	 * Re-enabling while still at 80 C restores state 6 even though
	 * step_wise sees an unchanged target.
	 */
	t->temp[0] = FAN_TEST_T80;
	t->temp[1] = FAN_TEST_T80;
	t->hwmon.die_cache_valid = false;
	macsmc_hwmon_invalidate_cache(hwmon);
	KUNIT_ASSERT_EQ(test, thermal_zone_device_enable(tz), 0);
	KUNIT_EXPECT_FALSE(test, hwmon->fan.zone_disabled);
	KUNIT_ASSERT_EQ(test, macsmc_fan_get_state(&cdev, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 6UL);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);

	/* Disabling then re-enabling after cooling to 50 C clears state to 0 cleanly. */
	KUNIT_ASSERT_EQ(test, thermal_zone_device_disable(tz), 0);
	fan_test_watch(t);
	fan_test_released(test, t);
	t->temp[0] = 0x42480000; /* 50 C */
	t->temp[1] = 0x42480000; /* 50 C */
	t->hwmon.die_cache_valid = false;
	macsmc_hwmon_invalidate_cache(hwmon);
	KUNIT_ASSERT_EQ(test, thermal_zone_device_enable(tz), 0);
	KUNIT_ASSERT_EQ(test, macsmc_fan_get_state(&cdev, &state), 0);
	KUNIT_EXPECT_EQ(test, state, 0UL);
	fan_test_watch(t);
	fan_test_released(test, t);

	/*
	 * With real ramp_ms (30 s) and die at >= guard_limit (100 C),
	 * disabling macsmc_fans releases thermal-only fans immediately instead
	 * of lingering in ramp-down or trapping them in a guard hold.
	 */
	hwmon->fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	t->temp[0] = FAN_TEST_T80;
	t->temp[1] = FAN_TEST_T80;
	hwmon->fan.temp_valid = false;
	fan_test_sample(test, tz, 0, FAN_TEST_T80, 6);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_GT(test, t->fans[0].ramp_permille, 0U);
	t->temp[0] = 0x42c80000; /* 100 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	KUNIT_ASSERT_EQ(test, thermal_zone_device_disable(tz), 0);
	KUNIT_EXPECT_EQ(test, t->fans[0].ramp_permille, 0U);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, hwmon->fan.guard_hot);
	fan_test_released(test, t);
	hwmon->fan.ramp_ms = 0;
}

/*
 * Rapid sysfs temperature reads must not accelerate the rising EMA filter,
 * while 3 s polls advance by 1/3, gaps >= 9 s snap to raw, jiffies wraparound
 * is handled cleanly, and cooling or >= 95 C respond immediately.
 */
static void macsmc_fan_test_ema_time_based(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct macsmc_hwmon_fans *fans = &hwmon->fan;
	unsigned long base = ULONG_MAX - msecs_to_jiffies(2000);
	unsigned long now = base;
	int temp;

	/* First sample snaps to raw. */
	fans->temp_valid = false;
	temp = macsmc_fan_filter_temp(fans, 50000, now);
	fans->temp_valid = true;
	KUNIT_EXPECT_EQ(test, temp, 50000);

	/* 20 rapid reads (< 1 s elapsed) at 80 C must not advance the filter. */
	for (int i = 0; i < 20; i++) {
		now = base + msecs_to_jiffies(i * 40);
		temp = macsmc_fan_filter_temp(fans, 80000, now);
		KUNIT_EXPECT_EQ(test, temp, 50000);
	}

	/* One 3 s poll (crossing jiffies wraparound) advances 50 C -> 60 C. */
	now = base + msecs_to_jiffies(MACSMC_FAN_POLL_MS);
	temp = macsmc_fan_filter_temp(fans, 80000, now);
	KUNIT_EXPECT_EQ(test, temp, 60000);

	/* Three 1 s steps advance smoothly without exceeding a single 3 s step. */
	for (int i = 0; i < 3; i++) {
		now += msecs_to_jiffies(MACSMC_FAN_EMA_STEP_MS);
		temp = macsmc_fan_filter_temp(fans, 80000, now);
	}
	KUNIT_EXPECT_GT(test, temp, 65000);
	KUNIT_EXPECT_LT(test, temp, 67000);

	/* >= 9 s gap snaps to raw without overshooting. */
	now += msecs_to_jiffies(MACSMC_FAN_EMA_TAU_MS + 5000);
	temp = macsmc_fan_filter_temp(fans, 80000, now);
	KUNIT_EXPECT_EQ(test, temp, 80000);

	/* >= 95 C snaps immediately even with 0 ms elapsed. */
	temp = macsmc_fan_filter_temp(fans, 95000, now);
	KUNIT_EXPECT_EQ(test, temp, 95000);

	/* Cooling snaps immediately even with 0 ms elapsed. */
	temp = macsmc_fan_filter_temp(fans, 60000, now);
	KUNIT_EXPECT_EQ(test, temp, 60000);
}

/*
 * On boards with DT die_hot_mc above guard_limit, kernel-only active cooling
 * defers the hard latch to die_hot_mc (with a 2-tick 100% boost at
 * die_hot_mc - 2 C), while userspace ownership, mixed ownership, stale/stuck
 * thermal polling, unreadable sensors, and fan_guard_c keep the strict guard.
 */
static void macsmc_fan_test_kernel_guard(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct macsmc_hwmon_fans *fans = &hwmon->fan;
	struct thermal_zone_device *tz;

	fan_test_cooling_init(test, t);
	hwmon->die_limits_valid = true;
	hwmon->die_passive_mc = 100000;
	hwmon->die_hot_mc = 110000;
	fans->guard_limit = 100000;
	fans->guard_hyst = 10000;

	fan_test_profile = PLATFORM_PROFILE_BALANCED;
	kunit_activate_static_stub(test, macsmc_fan_read_profile, fan_test_read_profile);
	tz = macsmc_fan_register(hwmon);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, tz);

	/* Warm up at 100 C in Balanced: kernel holds fans at 600 permille, no guard latch. */
	t->temp[0] = 0x42c80000; /* 100 C */
	t->temp[1] = 0x42c80000;
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 0, 0x42c80000, 10);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);
	KUNIT_EXPECT_FALSE(test, fans->kernel_boost);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_EQ(test, fans->profile_limit, MACSMC_FAN_BALANCED_CAP_PM);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);

	/* 105 C still avoids the strict 100 C latch under fresh kernel-only control. */
	t->temp[0] = 0x42d20000; /* 105 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);
	KUNIT_EXPECT_FALSE(test, fans->kernel_boost);

	/* Single 108 C tick warns without latching or boosting yet; second tick boosts 100%. */
	t->temp[0] = 0x42d80000; /* 108 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);
	KUNIT_EXPECT_FALSE(test, fans->kernel_boost);
	KUNIT_EXPECT_EQ(test, fans->kernel_warn_count, 1U);
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);
	KUNIT_EXPECT_TRUE(test, fans->kernel_boost);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	/* Dropping back to 100 C clears the boost without needing to cool below 90 C. */
	t->temp[0] = 0x42c80000; /* 100 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->kernel_boost);
	KUNIT_EXPECT_EQ(test, fans->kernel_warn_count, 0U);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);

	/* Reaching die_hot_mc (110 C) immediately triggers the hard guard latch until < 90 C. */
	t->temp[0] = 0x42dc0000; /* 110 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T89;
	t->temp[1] = FAN_TEST_T89;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/* Stale zone (> 10 s without a poll) falls back to strict 100 C guard latch. */
	t->temp[0] = 0x42c80000; /* 100 C */
	fans->temp_poll_jiffies = jiffies - msecs_to_jiffies(MACSMC_FAN_STALE_MS + 1000);
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/*
	 * Stuck governor (cooling_state < max at >= 92 C past poll + watch
	 * margin) latches at 100 C even when sysfs temp reads keep refreshing
	 * temp_poll_jiffies via thermal_zone_get_temp().
	 */
	t->temp[0] = 0x42c80000; /* 100 C */
	t->temp[1] = 0x42c80000;
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 0, 0x42c80000, 10);
	fans->cooling_state = 1;
	{
		int ztemp;

		KUNIT_ASSERT_EQ(test, thermal_zone_get_temp(tz, &ztemp), 0);
		KUNIT_EXPECT_TRUE(test, fans->gov_lag_valid);
		/* Within the 5 s poll + watch grace period, no false latch occurs. */
		fans->gov_lag_since = jiffies - msecs_to_jiffies(MACSMC_FAN_POLL_MS);
		fan_test_watch(t);
		KUNIT_EXPECT_FALSE(test, fans->guard_hot);
		fans->gov_lag_since = jiffies - msecs_to_jiffies(MACSMC_FAN_GOV_LAG_MS + 500);
		/* Another live zone temp read refreshes temp_poll_jiffies, not gov_lag_since. */
		KUNIT_ASSERT_EQ(test, thermal_zone_get_temp(tz, &ztemp), 0);
	}
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	fans->cooling_state = MACSMC_FAN_STATES;
	fans->gov_lag_valid = false;
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/* A user fan stuck in release_pending still requires the strict 100 C guard. */
	t->temp[0] = FAN_TEST_T79;
	t->temp[1] = FAN_TEST_T79;
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 0, FAN_TEST_T79, 6);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(hwmon, 0, 0), -EIO);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_FALSE(test, t->fans[0].kernel);
	t->temp[0] = 0x42c80000; /* 100 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	t->fail_key = 0;
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/* Unreadable guard sensor under fresh kernel-only control immediately latches guard. */
	t->temp[0] = 0x42c80000; /* 100 C */
	t->temp[1] = 0x42c80000;
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 0, 0x42c80000, 10);
	t->temp_fails = true;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp_fails = false;
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/* Mixed ownership (userspace holds fan 0, kernel holds fan 1) keeps strict 100 C latch. */
	t->temp[0] = FAN_TEST_T79;
	t->temp[1] = FAN_TEST_T79;
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 0, FAN_TEST_T79, 6);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(hwmon, 0, 2500), 0);
	t->temp[0] = 0x42c80000; /* 100 C */
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, fans->guard_hot);

	/* Non-die guard sensor (TVD*) at 104 C drives proportional cooling even with cool die. */
	hwmon->die_count = 1;
	t->temps[1].die = false;
	t->temps[1].guard = true;
	t->temp[0] = 0x428c0000; /* 70 C die */
	t->temp[1] = 0x42d00000; /* 104 C TVD* */
	fans->temp_valid = false;
	fans->slow_valid = false;
	fan_test_sample(test, tz, 1, 0x42d00000, 10);
	KUNIT_EXPECT_GE(test, fans->profile_limit, MACSMC_FAN_BALANCED_CAP_PM);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);

	/* fan_guard_c override re-engages the strict latch at the lowered limit. */
	fan_guard_c = 95;
	macsmc_hwmon_invalidate_cache(hwmon);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, fans->guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	fan_guard_c = 0;

	/* Cleanup cleanly below 59 C. */
	t->temp[0] = 0x42480000; /* 50 C */
	t->temp[1] = 0x42480000;
	fan_test_sample(test, tz, 0, 0x42480000, 0);
	fan_test_released(test, t);
	kunit_deactivate_static_stub(test, macsmc_fan_read_profile);
}

static void macsmc_fan_test_balanced_curve_and_offset(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct macsmc_hwmon *hwmon = &t->hwmon;
	struct macsmc_hwmon_fans *fans = &hwmon->fan;
	unsigned long base = ULONG_MAX - msecs_to_jiffies(2000);
	unsigned long now = base;
	int perf = PLATFORM_PROFILE_PERFORMANCE;
	int balanced = PLATFORM_PROFILE_BALANCED;
	int low = PLATFORM_PROFILE_LOW_POWER;
	int slow;

	fan_test_cooling_init(test, t);
	hwmon->die_limits_valid = true;
	hwmon->die_passive_mc = 100000;
	hwmon->die_hot_mc = 110000;
	fans->guard_limit = 100000;
	fans->guard_hyst = 10000;

	/* Balanced pre-spin shoulder (85..90 C -> 0..150) and cap (90..100 C -> 150..600). */
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 85000, 85000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 90000, 90000),
			MACSMC_FAN_BALANCED_PRESPIN_PM);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 95000, 95000),
			375);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 100000, 100000),
			MACSMC_FAN_BALANCED_CAP_PM);

	/* Brief spike to 108 C with cool slow average stays at the 600 permille cap. */
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 108000, 99000),
			MACSMC_FAN_BALANCED_CAP_PM);
	/* Sustained slow average above 100 C ramps smoothly 600 -> 1000 over 100..106 C. */
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 103000, 103000),
			800);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 106000, 106000),
			1000);

	/* Low Power stays <= Balanced; Performance remains 1000. */
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, low, 96000, 96000), 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, low, 100000, 100000),
			MACSMC_FAN_LOW_POWER_CAP_PM);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, low, 106000, 106000), 1000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, perf, 85000, 85000), 1000);

	/* Slow EMA ignores brief 3 s spike from 98 C -> 106 C (stays near 99.6 C, <= 100 C). */
	fans->slow_valid = false;
	slow = macsmc_fan_filter_slow_temp(fans, 98000, now);
	KUNIT_EXPECT_EQ(test, slow, 98000);
	now += msecs_to_jiffies(MACSMC_FAN_POLL_MS);
	slow = macsmc_fan_filter_slow_temp(fans, 106000, now);
	KUNIT_EXPECT_LT(test, slow, 100000);

	/* GPU clamp target offset shifts the curve down (clamped to 6 C), never the guard. */
	macsmc_hwmon_fans_set_target_offset(hwmon->dev, 4000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_target(hwmon), 96000L);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_limit(hwmon), 100000L);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_limit_with_slow(hwmon, balanced, 96000, 96000),
			MACSMC_FAN_BALANCED_CAP_PM);
	macsmc_hwmon_fans_set_target_offset(hwmon->dev, 20000);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_target(hwmon), 94000L);
	/* Target offset must never raise a lower fan_guard_c target. */
	fan_guard_c = 60;
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_target(hwmon), 60000L);
	fan_guard_c = 0;
	macsmc_hwmon_fans_set_target_offset(hwmon->dev, 0);
	KUNIT_EXPECT_EQ(test, macsmc_fan_profile_target(hwmon), 100000L);
}

static void macsmc_fan_test_cooling_owners(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct thermal_cooling_device cdev = { .devdata = &t->hwmon };
	struct device *dev;
	u32 target;

	fan_test_cooling_init(test, t);
	dev = t->hwmon.dev;
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 5), 0);
	fan_test_watch(t);
	target = t->target[0];
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(dev, 200, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], target);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(dev, 1000, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(dev, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], target);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 10), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->target[1], FAN_TEST_F5777);
	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(dev, 500, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 0), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], target);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(dev, 0, 0), 0);
	fan_test_released(test, t);
}

static void macsmc_fan_test_cooling_guard_pm(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct thermal_cooling_device cdev = { .devdata = &t->hwmon };
	int writes;

	fan_test_cooling_init(test, t);
	KUNIT_EXPECT_EQ(test, macsmc_fan_set_state(&cdev, 11), -EINVAL);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 6), 0);
	fan_test_watch(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->temp[0] = 0x42c80000; /* 100 C */
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[1], FAN_TEST_F5777);
	t->temp[0] = FAN_TEST_T90;
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	t->temp[0] = FAN_TEST_T89;
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_TRUE(test, t->fans[1].kernel);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(t->hwmon.dev), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, macsmc_fan_set_state(&cdev, 4), -EBUSY);
	writes = t->writes;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(t->hwmon.dev), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->writes, writes);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.cooling_state, 0);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 4), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	macsmc_hwmon_fans_teardown(&t->hwmon);
	fan_test_released(test, t);
}

/* Lets @ms pass for the ramp of every fan, then runs the watch. */
static void fan_test_ramp(struct macsmc_fan_test *t, unsigned int ms)
{
	t->fans[0].ramp_jiffies -= msecs_to_jiffies(ms);
	t->fans[1].ramp_jiffies -= msecs_to_jiffies(ms);
	fan_test_watch(t);
}

/* A kernel request raises the fans at once, lowers them gradually, then lets go. */
static void macsmc_fan_test_ramp_down(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	u32 half;

	fan_test_cooling_init(test, t);
	t->hwmon.fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(t->hwmon.dev, 1000, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	/* The next request, a second later, is for nothing. */
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(t->hwmon.dev, 0, 0), 0);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_TRUE(test, macsmc_hwmon_fan_ramping(&t->hwmon, &t->fans[0]));
	fan_test_ramp(t, MACSMC_FAN_RAMP_DOWN_MS / 2);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);
	half = t->target[0];

	/* A small request does not pull it down, a large one takes it up at once. */
	macsmc_hwmon_fans_request(t->hwmon.dev, 1, 0);
	KUNIT_EXPECT_GE(test, t->target[0], half - (half >> 10));
	macsmc_hwmon_fans_request(t->hwmon.dev, 1000, 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(t->hwmon.dev, 0, 0), 0);
	fan_test_ramp(t, MACSMC_FAN_RAMP_DOWN_MS);
	fan_test_released(test, t);
}

/* The guard's maximum ends in the same ramp, also when nothing else is asked for. */
static void macsmc_fan_test_guard_ramp_down(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_cooling_init(test, t);
	t->hwmon.fan.ramp_ms = MACSMC_FAN_RAMP_DOWN_MS;
	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(t->hwmon.dev, 100, 0), 0);
	t->temp[0] = 0x42c80000; /* 100 C */
	fan_test_watch(t);
	KUNIT_ASSERT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(t->hwmon.dev, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);
	fan_test_ramp(t, MACSMC_FAN_RAMP_DOWN_MS / 2);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F3000);
	KUNIT_EXPECT_LT(test, t->target[0], FAN_TEST_F5777);

	/* Suspend does not wait for the ramp. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(t->hwmon.dev), 0);
	fan_test_released(test, t);
}

/*
 * Binned SKUs can carry fused-off guard sensors that never return a valid
 * reading: skip them while other guard sensors work, but fail closed once a
 * working guard sensor breaks.
 */
static void macsmc_fan_test_guard_skips_never_valid(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct thermal_cooling_device cdev = { .devdata = &t->hwmon };

	fan_test_cooling_init(test, t);
	t->fail_read_key = SMC_KEY(TCMb);
	t->temp[1] = FAN_TEST_T60;

	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 4), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_TRUE(test, t->fans[0].kernel);
	KUNIT_EXPECT_GT(test, t->target[0], FAN_TEST_F1350);

	KUNIT_ASSERT_GT(test, macsmc_hwmon_fans_request(t->hwmon.dev, 500, 0), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);

	/* Once the working guard sensor fails, the guard must fail closed. */
	t->temp_fails = true;
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	/* Recovery once the working sensor returns cool below release threshold. */
	t->temp_fails = false;
	fan_test_watch(t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_fans_request(t->hwmon.dev, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 0), 0);
	fan_test_watch(t);
	fan_test_released(test, t);
}

/*
 * Kernel takeover must never slow a fan below the SMC target: across initial
 * takeover, across firmware reclaim (and subsequent watch ticks), and when
 * cooling inherits a fan first taken by a userspace lease.
 */
static void macsmc_fan_test_cooling_smc_floor(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct thermal_cooling_device cdev = { .devdata = &t->hwmon };

	fan_test_cooling_init(test, t);
	t->target[0] = FAN_TEST_F3000;
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 1), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F3000);
	KUNIT_EXPECT_LT(test, t->target[1], FAN_TEST_F2500);

	/* Firmware reclaims fan 0 with a higher SMC target; 2 ticks keep it. */
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->target[0] = 0x457a0000; /* 4000 RPM */
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->fans[0].smc_floor, 4000);
	KUNIT_EXPECT_EQ(test, t->target[0], 0x457a0000);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->fans[0].smc_floor, 4000);
	KUNIT_EXPECT_EQ(test, t->target[0], 0x457a0000);

	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 10), 0);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 0), 0);
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->fans[0].smc_floor, 0);

	/* Userspace takes fan 0 first; expiring lease hands floor to cooling. */
	t->target[0] = FAN_TEST_F3000;
	t->target[1] = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->fans[0].smc_floor, 3000);
	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 1), 0);
	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F3000);
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F3000);

	KUNIT_ASSERT_EQ(test, macsmc_fan_set_state(&cdev, 0), 0);
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->fans[0].smc_floor, 0);
}
#endif

/* Unbind, suspend and shutdown end the watch with the fans. */
static void macsmc_fan_test_restore_cancels_watch(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	macsmc_hwmon_fans_restore_action(&t->hwmon);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EBUSY);
}

/* The lease is clamped; the guard limit is the device tree's and fan_guard_c can only lower it. */
static void macsmc_fan_test_params_clamped(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_lease_s = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_lease_jiffies(), 10UL * HZ);
	fan_lease_s = 1000000;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_lease_jiffies(), 3600UL * HZ);
	t->hwmon.fan.guard_limit = 90000;
	fan_guard_c = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_limit(&t->hwmon), 90000L);
	fan_guard_c = 500;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_limit(&t->hwmon), 90000L);
	fan_guard_c = 70;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_limit(&t->hwmon), 70000L);
	t->hwmon.fan.guard_hyst = 10000;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_release(&t->hwmon), 60000L);
	fan_guard_c = 0;
	t->hwmon.fan.guard_limit = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_guard_limit(&t->hwmon), 0L);
}

/* Guard keys without a limit in the device tree: manual control is refused, nothing is written. */
static void macsmc_fan_test_no_limit_refuses(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_guard(t);
	t->hwmon.fan.guard_limit = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -ENODEV);
	KUNIT_EXPECT_EQ(test, t->writes, 0);
}

static int fan_test_fault_info(struct apple_smc *smc, smc_key key,
			       struct apple_smc_key_info *info)
{
	struct macsmc_fan_test *t = container_of(smc, struct macsmc_fan_test, smc);

	KUNIT_EXPECT_EQ(t->test, key, SMC_KEY(FBAD));
	if (!t->fbad_info.type_code)
		return -ENOENT;
	*info = t->fbad_info;
	return 0;
}

static void macsmc_fan_test_fault_mask(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	static const struct {
		const char *type;
		u8 size;
		u8 bytes[4];
		u32 mask;
	} valid[] = {
		{ "hex_", 1, { 0x80 }, 0x80 },
		{ "hex_", 2, { 0x02, 0x81 }, 0x8102 },
		{ "hex_", 4, { 0x04, 0x03, 0x02, 0x81 }, 0x81020304 },
		{ "ui8 ", 1, { 0 }, 0 },
		{ "ui8 ", 1, { 0x80 }, 0x80 },
		{ "ui16", 2, { 0x02, 0x81 }, 0x8102 },
		{ "ui32", 4, { 0x04, 0x03, 0x02, 0x81 }, 0x81020304 },
	};
	int i;

	kunit_activate_static_stub(test, apple_smc_get_key_info, fan_test_fault_info);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	t->fbad_info.flags = APPLE_SMC_READABLE;
	for (i = 0; i < ARRAY_SIZE(valid); i++) {
		t->fbad_info.type_code = _SMC_KEY(valid[i].type);
		t->fbad_info.size = valid[i].size;
		memcpy(t->fbad, valid[i].bytes, valid[i].size);
		KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), valid[i].mask);
	}
	t->fail_read_key = SMC_KEY(FBAD);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	t->fail_read_key = 0;
	t->fbad_info.flags = APPLE_SMC_WRITABLE;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	t->fbad_info.flags = APPLE_SMC_READABLE;
	t->fbad_info.size = 3;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	t->fbad_info.type_code = SMC_KEY(hex_);
	t->fbad_info.size = 8;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	t->fbad_info.size = 4;
	t->fbad_info.type_code = SMC_KEY(si32);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	KUNIT_EXPECT_EQ(test, t->fbad_reads, ARRAY_SIZE(valid) + 1);

	t->fbad_info.type_code = SMC_KEY(hex_);
	t->fbad_info.size = 4;
	t->fbad[0] = 0x02;
	t->fbad[1] = 0x81;
	t->fbad_short_read = 2;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fan_fault_mask(&t->smc), 0);
	KUNIT_EXPECT_EQ(test, t->fbad_reads, ARRAY_SIZE(valid) + 2);
}

/* Suspend must verify fan handback before allowing the SMC to sleep. */
static void fan_test_suspend_retry(struct kunit *test, int error)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int writes;

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), error);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);

	t->fail_key = 0;
	t->fail_read_key = 0;
	t->relock_stuck = false;
	writes = t->ftst_writes;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, writes + 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);

	writes = t->writes;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.stopped);
	fan_test_released(test, t);

	/* A second sleep cycle with no fresh request leaves both fans alone. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->writes, writes);
}

static void macsmc_fan_test_suspend_relock_write(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->hwmon.fan.unlock_key;
	fan_test_suspend_retry(test, -EIO);
}

static void macsmc_fan_test_suspend_readback(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	/* The first fan returning to system mode is insufficient. */
	t->fail_read_key = t->fans[1].mode.macsmc_key;
	fan_test_suspend_retry(test, -EIO);
}

static void macsmc_fan_test_suspend_timeout(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->relock_stuck = true;
	t->relock_mode = MACSMC_FAN_MODE_MANUAL;
	fan_test_suspend_retry(test, -ETIMEDOUT);
}

static void macsmc_fan_test_suspend_auto_fallback(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int reads, writes;

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	reads = t->mode_reads;
	writes = t->writes;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->writes, writes + 2);
	/* 1 pre-write SYSTEM check in set_auto + 2 verification reads in relock. */
	KUNIT_EXPECT_EQ(test, t->mode_reads, reads + 3);
	fan_test_released(test, t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_resume(&dev), 0);
	KUNIT_EXPECT_EQ(test, t->writes, writes + 2);
}

static void macsmc_fan_test_suspend_auto_unverified(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	t->fail_read_key = t->fans[1].mode.macsmc_key;
	fan_test_suspend_retry(test, -EIO);
}

/* With no global relock, a failed AUTO needs another individual attempt. */
static void macsmc_fan_test_suspend_legacy_retry(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	t->legacy = true;
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->hwmon.fan.unlock_key = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), -EIO);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));

	t->fail_key = 0;
	fan_test_watch(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 0);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 0);
}

/* Run the queued retry in the task that owns the SMC stubs. */
static void fan_test_run_retry(struct macsmc_fan_test *t)
{
	struct delayed_work *watch = &t->hwmon.fan.watch;

	KUNIT_ASSERT_TRUE(t->test, cancel_delayed_work_sync(watch));
	/* Model MACSMC_FAN_WATCH_MS (2000 ms >> 300 ms TTL) elapsing. */
	macsmc_hwmon_invalidate_cache(&t->hwmon);
	macsmc_hwmon_fans_watch(&watch->work);
}

static void macsmc_fan_test_suspend_watch(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	int writes;

	dev_set_drvdata(&dev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->hwmon.fan.unlock_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&dev), -EIO);
	writes = t->writes;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->writes, writes + 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);

	t->fail_key = 0;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 1);

	/* The watch still expires a fresh lease after recovering. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	t->fans[1].lease_until = jiffies - 1;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 2);
}

static void macsmc_fan_test_suspend_retry_shutdown(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct platform_device pdev = {};

	platform_set_drvdata(&pdev, &t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->hwmon.fan.unlock_key;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_suspend(&pdev.dev), -EIO);

	/* A new target takes priority over the pending global release. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));

	macsmc_hwmon_shutdown(&pdev);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.stopped);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 2);
}

/* Neither AUTO nor the global release reached the SMC. */
static void fan_test_suspend_dual_failure(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_guard(t);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->fail_key = t->fans[0].mode.macsmc_key;
	t->fail_relock = true;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_suspend(&dev), -EIO);
	KUNIT_ASSERT_EQ(test, t->ftst, 1);
	KUNIT_ASSERT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_ASSERT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_ASSERT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));
	t->fail_key = 0;
}

static void macsmc_fan_test_suspend_dual_hot(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int reads;

	fan_test_suspend_dual_failure(test);
	/* Individual writes work again, but Ftst still refuses release. */
	reads = t->mode_reads;
	t->temp[0] = FAN_TEST_T95;
	fan_test_run_retry(t);
	fan_test_run_retry(t);
	fan_test_held(test, t);
	/* Check both modes before setting the guard targets. */
	KUNIT_EXPECT_GE(test, t->mode_reads, reads + 2);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_EQ(test, t->target_writes, 3);

	/* Keep retrying Ftst even after both individual releases succeed. */
	t->temp[0] = FAN_TEST_T79;
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_AUTO);
	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));

	t->fail_relock = false;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->target_writes, 3);
}

static void macsmc_fan_test_suspend_dual_sibling(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_suspend_dual_failure(test);
	t->fail_relock = false;
	t->fans[0].lease_until = jiffies - 1;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	fan_test_run_retry(t);
	fan_test_run_retry(t);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_FALSE(test, t->fans[0].manual);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_TRUE(test, t->fans[1].manual);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));

	t->fans[1].lease_until = jiffies - 1;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->target_writes, 2);
}

/* Firmware may leave manual mode asynchronously after an AUTO write. */
static void macsmc_fan_test_auto_settle(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int reads;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	/* The SMC stubs are task-local; keep system_wq off the watch while sleeping. */
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	t->auto_settle[0] = 3;
	reads = t->mode_reads;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->auto_settle[0], 0);
	KUNIT_EXPECT_GE(test, t->mode_reads, reads + 3);
	fan_test_released(test, t);

	/* An immediate fresh target succeeds once the prior release settled. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 3000), 0);
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F3000);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);

	/* Releasing one fan while a sibling stays manual still waits for AUTO. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	t->auto_settle[0] = 3;
	reads = t->mode_reads;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->auto_settle[0], 0);
	/* 1 pre-write SYSTEM check + 3 post-write settle reads. */
	KUNIT_EXPECT_EQ(test, t->mode_reads, reads + 4);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_AUTO);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 3000), 0);
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F3000);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 0), 0);
	fan_test_released(test, t);
}

/* A fan that never leaves manual mode retains ownership for watch retry. */
static void macsmc_fan_test_auto_settle_timeout(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int reads;

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	/* Prevent the 2 s watch from firing on system_wq during the 3 s settle wait. */
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	t->auto_settle[0] = INT_MAX;
	reads = t->mode_reads;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), -EBUSY);
	KUNIT_EXPECT_GT(test, t->mode_reads, reads + 1);
	KUNIT_EXPECT_TRUE(test, t->fans[0].manual);
	KUNIT_EXPECT_TRUE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&t->hwmon.fan.watch));

	t->auto_settle[0] = 0;
	fan_test_run_retry(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/* Firmware reclaiming a manual fan to SYSTEM or AUTO must not deadlock release. */
static void macsmc_fan_test_firmware_reclaim_release(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	/* Unlocked fan reclaimed to SYSTEM while Ftst is still 1: release relocks. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);

	/* Unlocked fan reclaimed to AUTO: release still writes AUTO and relocks. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);

	/* Spinning takeover (no Ftst) reclaimed to SYSTEM: release clears manual without -EIO. */
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->target[0] = FAN_TEST_F1350;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.unlocked);
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);

	/* Lease expiry after reclaim to SYSTEM also releases cleanly via watch. */
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->fans[0].lease_until = jiffies - 1;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* Firmware reclaiming a manual fan must let a fresh target or guard trip re-acquire MANUAL. */
static void macsmc_fan_test_firmware_reclaim_reacquire(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int ftst_writes;

	/* Spinning fan reclaimed to AUTO: next target re-enters MANUAL without double counting. */
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->target[0] = FAN_TEST_F1350;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);

	/* Spinning fan reclaimed to SYSTEM: next target unlocks Ftst and re-enters MANUAL. */
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->target[0] = 0;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 1);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.unlocked);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);

	/* Two unlocked fans both reclaimed to SYSTEM with Ftst=0: re-acquiring fan 0 re-unlocks. */
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	t->ftst = 0;
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	ftst_writes = t->ftst_writes;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, ftst_writes + 1);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_EXPECT_EQ(test, t->hwmon.fan.manual, 2);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 0), 0);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);

	/* Guard trip after reclaim to SYSTEM must re-unlock and drive both fans to max. */
	fan_test_guard(t);
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->temp[0] = FAN_TEST_T95;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T79;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_EQ(test, t->refused, 0);
}

/* A fan that firmware reclaims while the guard holds it goes back to its maximum. */
static void macsmc_fan_test_firmware_reclaim_guard(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	int writes;

	fan_test_guard(t);
	t->temp[0] = FAN_TEST_T95;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);

	/* A fan that is still ours is left alone. */
	writes = t->writes;
	fan_test_watch(t);
	fan_test_held(test, t);
	KUNIT_EXPECT_EQ(test, t->writes, writes);

	/* Both fans back to SYSTEM and locked, below the limit but not yet released. */
	t->temp[0] = FAN_TEST_T89;
	t->ftst = 0;
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	t->target[0] = 0;
	t->target[1] = 0;
	fan_test_watch(t);
	fan_test_held(test, t);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);

	/* One fan back to AUTO while the guard temperature cannot be read. */
	t->temp_fails = true;
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	t->target[1] = FAN_TEST_F1350;
	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp_fails = false;

	/* A refused unlock leaves the fan with firmware, and the next tick tries again. */
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	t->target[1] = 0;
	t->fail_unlock = true;
	fan_test_watch(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_EXPECT_FALSE(test, t->fans[1].guard_held);
	t->fail_unlock = false;
	fan_test_watch(t);
	fan_test_held(test, t);

	/* Cool: both go back to firmware as before. */
	t->temp[0] = FAN_TEST_T79;
	fan_test_watch(t);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&t->hwmon.fan.watch));
}

/*
 * Taking a release_pending fan into guard hold must clear release_pending so a
 * sibling fan's unlock failure does not think no fans are active and relock Ftst.
 */
static void macsmc_fan_test_guard_pending_no_relock(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	fan_test_suspend_dual_failure(test);
	t->fail_relock = false;
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	t->fail_unlock = true;
	t->temp[0] = FAN_TEST_T95;

	fan_test_run_retry(t);
	KUNIT_EXPECT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_EXPECT_TRUE(test, t->fans[0].guard_held);
	KUNIT_EXPECT_FALSE(test, t->fans[0].release_pending);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F5777);

	t->fail_unlock = false;
	fan_test_run_retry(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T60;
	fan_test_run_retry(t);
	fan_test_released(test, t);
}

/*
 * While guard_hot is active, a kernel policy must not grab an unheld fan at a
 * lower speed or run relock while the guard is waiting to retry that fan.
 */
static void macsmc_fan_test_guard_blocks_kernel_partial(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_enable_controllable(t);
	fan_test_guard(t);

	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->temp[0] = FAN_TEST_T95;
	t->fail_key = t->fans[1].set.macsmc_key;
	fan_test_watch(t);
	KUNIT_ASSERT_TRUE(test, t->hwmon.fan.guard_hot);
	KUNIT_ASSERT_TRUE(test, t->fans[0].guard_held);
	KUNIT_ASSERT_FALSE(test, t->fans[1].guard_held);
	KUNIT_ASSERT_FALSE(test, t->fans[1].manual);

	t->fail_key = 0;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 300, 0), -ENODEV);
	KUNIT_EXPECT_FALSE(test, t->fans[1].kernel);
	KUNIT_EXPECT_FALSE(test, t->fans[1].manual);
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_fans_request(&dev, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);

	fan_test_watch(t);
	fan_test_held(test, t);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);
}

static void macsmc_fan_test_cache_write_and_guard(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	unsigned int gen_before;
	long hottest = 0;
	long val = 0;

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_guard(t);

	/* Populate fan target cache, then verify write invalidates it immediately. */
	t->target[0] = FAN_TEST_F1350;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_fan,
						hwmon_fan_target, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 1350L);
	KUNIT_EXPECT_TRUE(test, t->fans[0].set.cache_valid);

	gen_before = t->hwmon.cache_gen;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_NE(test, t->hwmon.cache_gen, gen_before);
	KUNIT_EXPECT_FALSE(test, t->fans[0].set.cache_valid);
	KUNIT_EXPECT_FALSE(test, t->fans[0].now.cache_valid);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_fan,
						hwmon_fan_target, 0, &val), 0);
	KUNIT_EXPECT_EQ(test, val, 2500L);

	/* Cached guard reads share per-sensor temp entries populated by hwmon reads. */
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	macsmc_hwmon_invalidate_cache(&t->hwmon);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 1, &val), 0);
	KUNIT_EXPECT_TRUE(test, t->temps[0].cache_valid);
	KUNIT_EXPECT_TRUE(test, t->temps[1].cache_valid);

	t->temp[0] = FAN_TEST_T95;
	scoped_guard(mutex, &t->hwmon.fan.lock) {
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_guard_hottest(&t->hwmon,
								 &hottest, true), 0);
		KUNIT_EXPECT_EQ(test, hottest, 60000L);
		/* Explicit manual fan writes still read live guard temperature. */
		KUNIT_ASSERT_EQ(test, macsmc_hwmon_guard_hottest(&t->hwmon,
								 &hottest, false), 0);
		KUNIT_EXPECT_EQ(test, hottest, 95000L);
	}

	t->temp[0] = FAN_TEST_T60;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);
}

/*
 * A live guard trip triggered while cool readings are still cached within TTL
 * must not be prematurely released if the watch runs immediately afterwards.
 */
static void macsmc_fan_test_guard_hold_no_stale_release(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;
	struct device dev = {};
	long val = 0;

	dev_set_drvdata(&dev, &t->hwmon);
	fan_test_guard(t);

	/* Populate fresh cool temperature caches below the 80 C release point. */
	t->temp[0] = FAN_TEST_T60;
	t->temp[1] = FAN_TEST_T60;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 1, &val), 0);
	KUNIT_EXPECT_TRUE(test, t->temps[0].cache_valid);
	KUNIT_EXPECT_TRUE(test, t->temps[1].cache_valid);

	/* Sudden spike trips the guard on a live read during a fan request. */
	t->temp[0] = FAN_TEST_T95;
	KUNIT_EXPECT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	KUNIT_EXPECT_FALSE(test, t->temps[0].cache_valid);
	KUNIT_EXPECT_FALSE(test, t->temps[1].cache_valid);

	/*
	 * Even if another reader repopulates cool cached values while
	 * guard_hot is active, the watch must read live temperatures before
	 * releasing the guard.
	 */
	t->temp[0] = FAN_TEST_T60;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 0, &val), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_read(&dev, hwmon_temp,
						hwmon_temp_input, 1, &val), 0);
	KUNIT_EXPECT_TRUE(test, t->temps[0].cache_valid);
	KUNIT_EXPECT_TRUE(test, t->temps[1].cache_valid);
	t->temp[0] = FAN_TEST_T95;

	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	macsmc_hwmon_fans_watch(&t->hwmon.fan.watch.work);
	fan_test_held(test, t);

	/* Only once live temperature drops below release hysteresis does it clear. */
	t->temp[0] = FAN_TEST_T79;
	cancel_delayed_work_sync(&t->hwmon.fan.watch);
	macsmc_hwmon_fans_watch(&t->hwmon.fan.watch.work);
	fan_test_released(test, t);
	KUNIT_EXPECT_FALSE(test, t->hwmon.fan.guard_hot);
}

/*
 * An AUTO fan that refuses MANUAL with -EIO (while Ftst is 0 at boot or during
 * post-relock spin-down, or while a sibling fan is still spinning up) must
 * assert Ftst and poll until MANUAL is accepted.
 */
static void macsmc_fan_test_auto_refused_unlocks(struct kunit *test)
{
	struct macsmc_fan_test *t = test->priv;

	/* Userspace target with F0Md=AUTO while Ftst=0. */
	t->auto_needs_unlock = true;
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->ftst = 0;
	t->manual_busy[0] = 2;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	KUNIT_EXPECT_EQ(test, t->ftst_writes, 1);
	KUNIT_EXPECT_EQ(test, t->mode[0], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[0], FAN_TEST_F2500);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	fan_test_released(test, t);

	/* Guard hold when both fans read AUTO while Ftst=0. */
	fan_test_guard(t);
	t->mode[0] = MACSMC_FAN_MODE_AUTO;
	t->mode[1] = MACSMC_FAN_MODE_AUTO;
	t->ftst = 0;
	t->manual_busy[0] = 1;
	t->manual_busy[1] = 1;
	t->temp[0] = FAN_TEST_T95;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), -EAGAIN);
	fan_test_held(test, t);
	KUNIT_EXPECT_EQ(test, t->ftst, 1);
	t->temp[0] = FAN_TEST_T60;
	fan_test_watch(t);
	fan_test_released(test, t);

	/* Sibling fan in AUTO still busy with -EIO after Ftst=1. */
	t->auto_needs_unlock = false;
	t->mode[0] = MACSMC_FAN_MODE_SYSTEM;
	t->mode[1] = MACSMC_FAN_MODE_SYSTEM;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 2500), 0);
	t->manual_busy[1] = 2;
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 2500), 0);
	KUNIT_EXPECT_EQ(test, t->mode[1], MACSMC_FAN_MODE_MANUAL);
	KUNIT_EXPECT_EQ(test, t->target[1], FAN_TEST_F2500);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 0, 0), 0);
	KUNIT_ASSERT_EQ(test, macsmc_hwmon_set_fan(&t->hwmon, 1, 0), 0);
	fan_test_released(test, t);
}

static struct kunit_case macsmc_fan_test_cases[] = {
	KUNIT_CASE(macsmc_fan_test_cache_write_and_guard),
	KUNIT_CASE(macsmc_fan_test_guard_hold_no_stale_release),
	KUNIT_CASE(macsmc_fan_test_fault_mask),
	KUNIT_CASE(macsmc_fan_test_stopped_manual_busy),
	KUNIT_CASE_SLOW(macsmc_fan_test_manual_busy_timeout),
	KUNIT_CASE(macsmc_fan_test_auto_settle),
	KUNIT_CASE_SLOW(macsmc_fan_test_auto_settle_timeout),
	KUNIT_CASE(macsmc_fan_test_spinning),
	KUNIT_CASE(macsmc_fan_test_unlock_and_release),
	KUNIT_CASE(macsmc_fan_test_clamp),
	KUNIT_CASE(macsmc_fan_test_target_write_fails),
	KUNIT_CASE(macsmc_fan_test_two_fans),
	KUNIT_CASE(macsmc_fan_test_no_unlock_key),
	KUNIT_CASE(macsmc_fan_test_direct),
	KUNIT_CASE(macsmc_fan_test_direct_guard),
	KUNIT_CASE_SLOW(macsmc_fan_test_direct_late),
	KUNIT_CASE(macsmc_fan_test_direct_posted),
	KUNIT_CASE(macsmc_fan_test_direct_mismatch),
	KUNIT_CASE(macsmc_fan_test_direct_auto_refused),
	KUNIT_CASE(macsmc_fan_test_direct_from_auto),
	KUNIT_CASE(macsmc_fan_test_not_manual),
	KUNIT_CASE(macsmc_fan_test_legacy),
	KUNIT_CASE(macsmc_fan_test_legacy_write_only),
	KUNIT_CASE(macsmc_fan_test_posted_unlock),
	KUNIT_CASE(macsmc_fan_test_posted_mode),
	KUNIT_CASE(macsmc_fan_test_posted_target),
	KUNIT_CASE(macsmc_fan_test_posted_auto_renew),
	KUNIT_CASE(macsmc_fan_test_posted_auto_reheat),
	KUNIT_CASE(macsmc_fan_test_posted_suspend),
	KUNIT_CASE(macsmc_fan_test_posted_shutdown),
	KUNIT_CASE(macsmc_fan_test_posted_unbind),
	KUNIT_CASE(macsmc_fan_test_untouched),
	KUNIT_CASE(macsmc_fan_test_suspend_manual),
	KUNIT_CASE(macsmc_fan_test_unlock_fails),
	KUNIT_CASE(macsmc_fan_test_auto_write_fails),
	KUNIT_CASE(macsmc_fan_test_ramp_reclaimed),
	KUNIT_CASE(macsmc_fan_test_ramp_auto_refused),
	KUNIT_CASE(macsmc_fan_test_ramp_suspend_veto),
	KUNIT_CASE(macsmc_fan_test_ramp_user_release),
	KUNIT_CASE(macsmc_fan_test_ramp_after_hold),
	KUNIT_CASE(macsmc_fan_test_ramp_user_lease),
	KUNIT_CASE(macsmc_fan_test_ramp_keeps_step),
	KUNIT_CASE(macsmc_fan_test_relock_write_fails),
	KUNIT_CASE(macsmc_fan_test_relock_readback_fails),
	KUNIT_CASE_SLOW(macsmc_fan_test_relock_timeout),
	KUNIT_CASE(macsmc_fan_test_relock_warm_auto),
	KUNIT_CASE(macsmc_fan_test_no_limit_refuses),
	KUNIT_CASE(macsmc_fan_test_guard_cool),
	KUNIT_CASE(macsmc_fan_test_guard_hot_refuses),
	KUNIT_CASE(macsmc_fan_test_guard_boundary),
	KUNIT_CASE(macsmc_fan_test_guard_trips),
	KUNIT_CASE(macsmc_fan_test_guard_read_fails),
	KUNIT_CASE(macsmc_fan_test_guard_takes_kernel),
	KUNIT_CASE(macsmc_fan_test_guard_max_refused),
	KUNIT_CASE(macsmc_fan_test_guard_restore),
	KUNIT_CASE(macsmc_fan_test_no_hyst_refuses),
	KUNIT_CASE(macsmc_fan_test_guard_none_present),
	KUNIT_CASE(macsmc_fan_test_no_guard_keys),
	KUNIT_CASE(macsmc_fan_test_lease),
	KUNIT_CASE(macsmc_fan_test_watch_retries),
	KUNIT_CASE(macsmc_fan_test_watch_kernel),
#if IS_ENABLED(CONFIG_THERMAL)
	KUNIT_CASE(macsmc_fan_test_cooling_trips),
	KUNIT_CASE(macsmc_fan_test_cooling_profiles),
	KUNIT_CASE(macsmc_fan_test_zone_disable),
	KUNIT_CASE(macsmc_fan_test_ema_time_based),
	KUNIT_CASE(macsmc_fan_test_desktop_rebound),
	KUNIT_CASE(macsmc_fan_test_kernel_guard),
	KUNIT_CASE(macsmc_fan_test_balanced_curve_and_offset),
	KUNIT_CASE(macsmc_fan_test_cooling_owners),
	KUNIT_CASE(macsmc_fan_test_cooling_guard_pm),
	KUNIT_CASE(macsmc_fan_test_ramp_down),
	KUNIT_CASE(macsmc_fan_test_guard_ramp_down),
	KUNIT_CASE(macsmc_fan_test_guard_skips_never_valid),
	KUNIT_CASE(macsmc_fan_test_cooling_smc_floor),
#endif
	KUNIT_CASE(macsmc_fan_test_restore_cancels_watch),
	KUNIT_CASE(macsmc_fan_test_params_clamped),
	KUNIT_CASE(macsmc_fan_test_suspend_relock_write),
	KUNIT_CASE(macsmc_fan_test_suspend_readback),
	KUNIT_CASE_SLOW(macsmc_fan_test_suspend_timeout),
	KUNIT_CASE(macsmc_fan_test_suspend_auto_fallback),
	KUNIT_CASE(macsmc_fan_test_suspend_auto_unverified),
	KUNIT_CASE(macsmc_fan_test_suspend_legacy_retry),
	KUNIT_CASE(macsmc_fan_test_suspend_watch),
	KUNIT_CASE(macsmc_fan_test_suspend_retry_shutdown),
	KUNIT_CASE(macsmc_fan_test_suspend_dual_hot),
	KUNIT_CASE(macsmc_fan_test_suspend_dual_sibling),
	KUNIT_CASE(macsmc_fan_test_firmware_reclaim_release),
	KUNIT_CASE(macsmc_fan_test_firmware_reclaim_reacquire),
	KUNIT_CASE(macsmc_fan_test_firmware_reclaim_guard),
	KUNIT_CASE(macsmc_fan_test_guard_pending_no_relock),
	KUNIT_CASE(macsmc_fan_test_guard_blocks_kernel_partial),
	KUNIT_CASE(macsmc_fan_test_auto_refused_unlocks),
	{}
};

static struct kunit_suite macsmc_fan_test_suite = {
	.name = "macsmc-hwmon-fan",
	.init = macsmc_fan_test_init,
	.exit = macsmc_fan_test_exit,
	.test_cases = macsmc_fan_test_cases,
};
kunit_test_suites(&macsmc_hwmon_test_suite, &macsmc_fan_test_suite);
