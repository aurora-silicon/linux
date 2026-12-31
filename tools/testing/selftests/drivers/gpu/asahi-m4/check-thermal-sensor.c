// SPDX-License-Identifier: GPL-2.0-only OR MIT
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/soc/apple/pmp-temps.h>

static void store32(u8 *p, u32 word)
{
	for (unsigned int i = 0; i < 4; i++)
		p[i] = word >> (8 * i);
}

static void selftest(void)
{
	u8 *sram = calloc(1, PMP_TEMP_SRAM_SIZE);
	long mc = 0;
	int channel = -1;

	assert(sram);
	for (unsigned int i = 0; i < PMP_TEMP_CHANNELS; i++) {
		u8 *record = sram + apple_pmp_temp_records[i].offset;

		memcpy(record, apple_pmp_temp_records[i].name, 7);
		store32(record + PMP_TEMP_SAMPLE_OFFSET, (90 + i) * 64);
		store32(record + PMP_TEMP_VALID_OFFSET, 1);
	}
	assert(!apple_pmp_temp_hotspot_channel(sram, &mc, &channel));
	assert(mc == 95000 && channel == 5);
	store32(sram + apple_pmp_temp_records[5].offset + PMP_TEMP_VALID_OFFSET, 0);
	assert(!apple_pmp_temp_hotspot(sram, &mc) && mc == 94000);
	for (unsigned int i = 0; i < PMP_TEMP_CHANNELS; i++)
		store32(sram + apple_pmp_temp_records[i].offset + PMP_TEMP_VALID_OFFSET, 0);
	assert(apple_pmp_temp_hotspot(sram, &mc) == -ENODATA);
	sram[apple_pmp_temp_records[0].offset] = '?';
	assert(apple_pmp_temp_hotspot(sram, &mc) == -EIO);
	free(sram);
}

/* Records moved in a later firmware are found by name. */
static void locate_selftest(void)
{
	u8 *sram = calloc(1, PMP_TEMP_SRAM_SIZE);
	struct apple_pmp_temp_map map, old;
	const u32 shift = 0x1140;
	long mc = 0;
	int channel = -1;

	assert(sram);
	apple_pmp_temp_map_default(&map);
	assert(apple_pmp_temp_locate(sram, 0x3d000, PMP_TEMP_SRAM_SIZE, &map) == -ENOENT);
	for (unsigned int i = 0; i < PMP_TEMP_CHANNELS; i++) {
		u8 *record = sram + apple_pmp_temp_records[i].offset + shift;

		memcpy(record, apple_pmp_temp_records[i].name, 7);
		store32(record + PMP_TEMP_SAMPLE_OFFSET, (80 + i) * 64);
		store32(record + PMP_TEMP_VALID_OFFSET, 1);
	}
	/* The 25G83 offsets no longer hold the records. */
	assert(apple_pmp_temp_hotspot(sram, &mc) == -EIO);
	assert(!apple_pmp_temp_locate(sram, 0x3d000, PMP_TEMP_SRAM_SIZE, &map));
	for (unsigned int i = 0; i < PMP_TEMP_CHANNELS; i++)
		assert(map.offset[i] == apple_pmp_temp_records[i].offset + shift);
	assert(!apple_pmp_temp_hotspot_channel_map(sram, &map, &mc, &channel));
	assert(mc == 85000 && channel == 5);
	/* A name outside a plausible record (validity word > 1) is no candidate. */
	memcpy(sram + 0x40000, "te001m", 7);
	store32(sram + 0x40000 + PMP_TEMP_VALID_OFFSET, 7);
	old = map;
	assert(!apple_pmp_temp_locate(sram, 0x3d000, PMP_TEMP_SRAM_SIZE, &map));
	assert(!memcmp(&map, &old, sizeof(map)));
	/* A second plausible copy: the one in step with the first record wins. */
	store32(sram + 0x40000 + PMP_TEMP_VALID_OFFSET, 0);
	assert(!apple_pmp_temp_locate(sram, 0x3d000, PMP_TEMP_SRAM_SIZE, &map));
	assert(map.offset[2] == apple_pmp_temp_records[2].offset + shift);
	/* Two copies of the first record: ambiguous, and the map is kept. */
	memcpy(sram + 0x41000, "ta000m", 7);
	assert(apple_pmp_temp_locate(sram, 0x3d000, PMP_TEMP_SRAM_SIZE, &map) == -EEXIST);
	assert(map.offset[2] == apple_pmp_temp_records[2].offset + shift);
	/* The search stays inside the range it is given. */
	assert(apple_pmp_temp_locate(sram, 0x69800, PMP_TEMP_SRAM_SIZE, &map) == -ENOENT);
	assert(apple_pmp_temp_locate(sram, 0x3d001, PMP_TEMP_SRAM_SIZE, &map) == -EINVAL);
	free(sram);
}

/* Five-record PMP firmwares (e.g. T8140 without tp002m) locate cleanly. */
static void locate_five_record_selftest(void)
{
	const size_t t8140_size = 0xa0000;
	const u32 base = 0x74f94;
	u8 *sram = calloc(1, t8140_size);
	struct apple_pmp_temp_map map;
	long mc = 0;
	int channel = -1;

	assert(sram);
	assert(apple_pmp_temp_locate_count(sram, 0x3c000, t8140_size, 0, &map) == -EINVAL);
	assert(apple_pmp_temp_locate_count(sram, 0x3c000, t8140_size,
					   PMP_TEMP_CHANNELS + 1, &map) == -EINVAL);
	/* String-table names with a plausible valid=0 word on tp001m. */
	for (unsigned int i = 0; i < 5; i++) {
		u8 *entry = sram + 0x732ec + i * 0x14;

		memcpy(entry, apple_pmp_temp_records[i].name, 7);
		store32(entry + PMP_TEMP_VALID_OFFSET, i == 4 ? 0 : 27952 + i);
	}
	for (unsigned int i = 0; i < 5; i++) {
		u8 *record = sram + base + i * PMP_TEMP_RECORD_STRIDE;

		memcpy(record, apple_pmp_temp_records[i].name, 7);
		store32(record + PMP_TEMP_SAMPLE_OFFSET, i == 4 ? 0 : (45 + i * 3) * 64);
		store32(record + PMP_TEMP_VALID_OFFSET, i == 4 ? 0 : 1);
	}
	/* Full 6-record search still fails because tp002m is absent. */
	assert(apple_pmp_temp_locate(sram, 0x3c000, t8140_size, &map) == -ENOENT);
	/* 5-record search locates ta000m..tp001m and marks tp002m absent. */
	assert(!apple_pmp_temp_locate_count(sram, 0x3c000, t8140_size, 5, &map));
	for (unsigned int i = 0; i < 5; i++)
		assert(map.offset[i] == base + i * PMP_TEMP_RECORD_STRIDE);
	assert(map.offset[5] == PMP_TEMP_OFFSET_NONE);
	assert(apple_pmp_temp_sample_map(sram, &map, 4, &mc) == -ENODATA);
	assert(apple_pmp_temp_sample_map(sram, &map, 5, &mc) == -ENODATA);
	assert(!apple_pmp_temp_hotspot_channel_map(sram, &map, &mc, &channel));
	assert(mc == 54000 && channel == 3);
	free(sram);
}

/* T8142 names its records differently and keeps unused ones around them. */
static void locate_t8142_selftest(void)
{
	const struct apple_pmp_temp_record *records = apple_pmp_t8142_temp_records;
	const unsigned int count = ARRAY_SIZE(apple_pmp_t8142_temp_records);
	const size_t size = 0xd0000;
	const u32 base = 0x7bc68;
	u8 *sram = calloc(1, size);
	struct apple_pmp_temp_map map;
	long mc = 0;
	int channel = -1;

	assert(sram);
	assert(count == PMP_TEMP_RECORDS_MAX);
	assert(apple_pmp_temp_locate_records(sram, 0x3d000, size, records,
					     PMP_TEMP_RECORDS_MAX + 1, &map) == -EINVAL);
	/* String table: the last name is followed by a plausible word. */
	for (unsigned int i = 0; i < count; i++) {
		u8 *entry = sram + 0x78e50 + i * 0x14;

		memcpy(entry, records[i].name, 7);
		if (i + 4 < count)
			store32(entry + PMP_TEMP_VALID_OFFSET, 27952 + i);
	}
	memcpy(sram + base - PMP_TEMP_RECORD_STRIDE, "ta006i", 7);
	memcpy(sram + base + count * PMP_TEMP_RECORD_STRIDE, "te003i", 7);
	for (unsigned int i = 0; i < count; i++) {
		u8 *record = sram + base + i * PMP_TEMP_RECORD_STRIDE;

		memcpy(record, records[i].name, 7);
		store32(record + PMP_TEMP_SAMPLE_OFFSET, (50 + i) * 64);
		store32(record + PMP_TEMP_VALID_OFFSET, 1);
	}
	/* The other SoCs' names are not here, and a failure keeps the map. */
	apple_pmp_temp_map_init(&map, records, count);
	assert(apple_pmp_temp_locate_count(sram, 0x3d000, size, 5, &map) == -ENOENT);
	assert(map.records == records && map.count == count);
	assert(apple_pmp_temp_hotspot_map(sram, &map, &mc) == -ENODATA);

	assert(!apple_pmp_temp_locate_records(sram, 0x3d000, size, records, count, &map));
	for (unsigned int i = 0; i < count; i++) {
		assert(map.offset[i] == base + i * PMP_TEMP_RECORD_STRIDE);
		assert(!apple_pmp_temp_sample_map(sram, &map, i, &mc));
		assert(mc == (50 + (long)i) * 1000);
	}
	assert(apple_pmp_temp_sample_map(sram, &map, count, &mc) == -ENODATA);
	assert(!apple_pmp_temp_hotspot_channel_map(sram, &map, &mc, &channel));
	assert(mc == 67000 && channel == 17);
	free(sram);
}

/*
 * T8112 keeps 12 0x8c-byte records whose 1-based index sits at +0x00, Q6
 * sample at +0x24, current-valid flag at +0x30, and lowercase name at +0x7c,
 * immediately followed by the temp-sensor bootargs table.
 */
static void locate_t8112_selftest(void)
{
	const struct apple_pmp_temp_record *records = apple_pmp_t8112_temp_records;
	const struct apple_pmp_temp_format *fmt = &apple_pmp_temp_fmt_t8112;
	const unsigned int count = ARRAY_SIZE(apple_pmp_t8112_temp_records);
	const size_t size = 0x80000;
	const u32 base = 0x52318;
	u8 *sram = calloc(1, size);
	struct apple_pmp_temp_map map;
	long mc = 0;
	int channel = -1;

	assert(sram);
	assert(count == 12);

	/* String table preceding the records (0x14 stride) must be ignored. */
	for (unsigned int i = 0; i < count; i++) {
		u8 *entry = sram + 0x50a80 + i * 0x14;

		memcpy(entry, records[i].name, 7);
		store32(entry - 4, i + 1);
	}

	/* Place the 12 T8112 records, with AGX/E sensors inactive (valid=0). */
	for (unsigned int i = 0; i < count; i++) {
		u8 *record = sram + base + i * fmt->stride;

		store32(record, i + 1);
		memcpy(record + fmt->name_offset, records[i].name, 7);
		if (i >= 2 && i <= 9) {
			store32(record + fmt->sample_offset, (40 + i) * 64);
			store32(record + fmt->valid_offset, 1);
		}
	}
	/* Bootargs table immediately follows the 12th record (no overlap). */
	memcpy(sram + base + count * fmt->stride + 0x30, "Ta000m", 7);

	apple_pmp_temp_map_init_fmt(&map, records, count, fmt);
	assert(apple_pmp_temp_hotspot_map(sram, &map, &mc) == -ENODATA);
	assert(!apple_pmp_temp_locate_records_fmt(sram, 0x2f000, size, records,
						  count, fmt, &map));
	assert(map.fmt == fmt);
	for (unsigned int i = 0; i < count; i++) {
		assert(map.offset[i] == base + i * fmt->stride);
		if (i >= 2 && i <= 9) {
			assert(!apple_pmp_temp_sample_map(sram, &map, i, &mc));
			assert(mc == (40 + (long)i) * 1000);
		} else {
			assert(apple_pmp_temp_sample_map(sram, &map, i, &mc) == -ENODATA);
		}
	}
	assert(apple_pmp_temp_sample_map(sram, &map, count, &mc) == -ENODATA);
	assert(!apple_pmp_temp_hotspot_channel_map(sram, &map, &mc, &channel));
	assert(mc == 49000 && channel == 9);

	/* Corrupting the 1-based record index fails closed with -EIO. */
	store32(sram + base + 2 * fmt->stride, 99);
	assert(apple_pmp_temp_sample_map(sram, &map, 2, &mc) == -EIO);
	assert(apple_pmp_temp_locate_records_fmt(sram, 0x2f000, size, records,
						 count, fmt, &map) == -ENOENT);
	free(sram);
}

/*
 * Newer T8112 PMP firmware (e.g. 27.2) may publish the 12 T8112 records in
 * the 0x44-byte / 0xa4-stride format rather than the 13.5 0x8c-byte layout.
 */
static void locate_t8112_fallback_selftest(void)
{
	const struct apple_pmp_temp_record *records = apple_pmp_t8112_temp_records;
	const unsigned int count = ARRAY_SIZE(apple_pmp_t8112_temp_records);
	const size_t size = 0x80000;
	const u32 base = 0x58000;
	u8 *sram = calloc(1, size);
	struct apple_pmp_temp_map map;
	long mc = 0;

	assert(sram);
	for (unsigned int i = 0; i < count; i++) {
		u8 *rec = sram + base + i * PMP_TEMP_RECORD_STRIDE;

		memcpy(rec, records[i].name, 7);
		store32(rec + PMP_TEMP_SAMPLE_OFFSET, (32 + i) * 64);
		store32(rec + PMP_TEMP_VALID_OFFSET, 1);
	}
	assert(apple_pmp_temp_locate_records_fmt(sram, 0x37000, size, records,
						 count, &apple_pmp_temp_fmt_t8112,
						 &map) == -ENOENT);
	assert(!apple_pmp_temp_locate_records_fmt(sram, 0x37000, size, records,
						  count, &apple_pmp_temp_fmt_legacy,
						  &map));
	assert(map.fmt == &apple_pmp_temp_fmt_legacy);
	assert(!apple_pmp_temp_sample_map(sram, &map, 0, &mc) && mc == 32000);
	assert(!apple_pmp_temp_sample_map(sram, &map, count - 1, &mc) &&
	       mc == (long)(32 + count - 1) * 1000);
	free(sram);
}

int main(int argc, char **argv)
{
	int raw;
	u32 valid;
	unsigned int actual, expected;

	(void)argv;
	if (argc > 1) {
		selftest();
		locate_selftest();
		locate_five_record_selftest();
		locate_t8142_selftest();
		locate_t8112_selftest();
		locate_t8112_fallback_selftest();
		puts("Production PMP hotspot, missing-record and record-location checks passed");
		return 0;
	}
	while (scanf("%d %u %u %u", &raw, &valid, &actual, &expected) == 4) {
		u8 record[PMP_TEMP_RECORD_SIZE] = { 0 };
		long value = 0;
		int ret;

		if (actual >= PMP_TEMP_CHANNELS || expected >= PMP_TEMP_CHANNELS)
			return 1;
		memcpy(record, apple_pmp_temp_records[actual].name, 7);
		store32(record + PMP_TEMP_SAMPLE_OFFSET, raw);
		store32(record + PMP_TEMP_VALID_OFFSET, valid);
		ret = apple_pmp_temp_decode(record, apple_pmp_temp_records[expected].name, &value);
		printf("%d %ld\n", ret, value);
	}
	return ferror(stdin) ? 1 : 0;
}
