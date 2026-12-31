/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_PMP_TEMPS_H
#define _LINUX_SOC_APPLE_PMP_TEMPS_H

#include <asm/barrier.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/unaligned.h>

/* Read-only PMP firmware records; shared by hwmon and thermal clients. */
#define PMP_TEMP_SRAM_BASE	0x380500000ULL
#define PMP_TEMP_SRAM_SIZE	0xc0000
#define PMP_TEMP_RECORD_SIZE	0x44
#define PMP_TEMP_RECORD_MAX_SIZE	0x8c
/* Distance between consecutive records in the legacy firmware's array. */
#define PMP_TEMP_RECORD_STRIDE	0xa4
#define PMP_TEMP_SAMPLE_OFFSET	0x34
#define PMP_TEMP_VALID_OFFSET	0x40
#define PMP_TEMP_READ_ATTEMPTS	20
#define PMP_TEMP_CHANNELS	6
/* The most records any firmware's table below names. */
#define PMP_TEMP_RECORDS_MAX	18

struct apple_pmp_temp_format {
	u32 record_size;
	u32 stride;
	u32 name_offset;
	u32 sample_offset;
	u32 valid_offset;
	bool check_index;
};

static const struct apple_pmp_temp_format apple_pmp_temp_fmt_legacy = {
	.record_size = PMP_TEMP_RECORD_SIZE,
	.stride = PMP_TEMP_RECORD_STRIDE,
	.name_offset = 0,
	.sample_offset = PMP_TEMP_SAMPLE_OFFSET,
	.valid_offset = PMP_TEMP_VALID_OFFSET,
};

/*
 * T8112 PMP temperature records are 0x8c bytes each: 1-based record index at
 * +0x00, Q6 current temperature at +0x24, current-valid flag at +0x30, and
 * NUL-terminated lowercase sensor name at +0x7c.
 */
static const struct apple_pmp_temp_format apple_pmp_temp_fmt_t8112 = {
	.record_size = 0x8c,
	.stride = 0x8c,
	.name_offset = 0x7c,
	.sample_offset = 0x24,
	.valid_offset = 0x30,
	.check_index = true,
};

/* The T8132 family. Identifiers do not establish the placement of sensors. */
static const struct apple_pmp_temp_record {
	const char *name;
	const char *label;
	u32 offset;
} apple_pmp_temp_records[] = {
	{ "ta000m", "Ta000m", 0x68624 },
	{ "te000m", "Te000m", 0x686c8 },
	{ "te001m", "Te001m", 0x6876c },
	{ "tp000m", "Tp000m", 0x68810 },
	{ "tp001m", "Tp001m", 0x688b4 },
	/* No individual channel: include only valid samples in the hotspot. */
	{ "tp002m", "Tp002m", 0x68958 },
};

/*
 * T8142, in the order of the firmware's array: one die record, the P-cluster
 * and the E-cluster. The array has more records, which the firmware leaves
 * invalid. They are only found by name, so there are no default offsets.
 */
static const struct apple_pmp_temp_record apple_pmp_t8142_temp_records[] = {
	{ .name = "ta007i", .label = "Ta007i" },
	{ .name = "tp000i", .label = "Tp000i" },
	{ .name = "tp001i", .label = "Tp001i" },
	{ .name = "tp003i", .label = "Tp003i" },
	{ .name = "tp004i", .label = "Tp004i" },
	{ .name = "tp00li", .label = "Tp00li" },
	{ .name = "tp00mi", .label = "Tp00mi" },
	{ .name = "tp00ni", .label = "Tp00ni" },
	{ .name = "tp00oi", .label = "Tp00oi" },
	{ .name = "tp00pi", .label = "Tp00pi" },
	{ .name = "tp00ri", .label = "Tp00ri" },
	{ .name = "tp009i", .label = "Tp009i" },
	{ .name = "tp00ai", .label = "Tp00ai" },
	{ .name = "tp006i", .label = "Tp006i" },
	{ .name = "tp007i", .label = "Tp007i" },
	{ .name = "te007i", .label = "Te007i" },
	{ .name = "te001i", .label = "Te001i" },
	{ .name = "te002i", .label = "Te002i" },
};

/*
 * T8112, in the order of the firmware's 0x8c-byte record array: AGX, E-cluster,
 * P-cluster, and SoC die sensors. Unpowered blocks stay invalid until active.
 * Offsets vary by firmware build and are located by scanning SRAM.
 */
static const struct apple_pmp_temp_record apple_pmp_t8112_temp_records[] = {
	{ .name = "ta000m", .label = "Ta000m" },
	{ .name = "te001i", .label = "Te001i" },
	{ .name = "tp000i", .label = "Tp000i" },
	{ .name = "tp002i", .label = "Tp002i" },
	{ .name = "tp000m", .label = "Tp000m" },
	{ .name = "tp001m", .label = "Tp001m" },
	{ .name = "tp020i", .label = "Tp020i" },
	{ .name = "tp022i", .label = "Tp022i" },
	{ .name = "tp002m", .label = "Tp002m" },
	{ .name = "ts008i", .label = "Ts008i" },
	{ .name = "ta002i", .label = "Ta002i" },
	{ .name = "ta003i", .label = "Ta003i" },
};

static inline int apple_pmp_temp_decode_fmt(const u8 *record,
					    const struct apple_pmp_temp_format *fmt,
					    unsigned int index,
					    const char *name, long *value)
{
	size_t nlen = strlen(name) + 1;
	s32 sample;

	if (!fmt || fmt->record_size < sizeof(u32) ||
	    fmt->record_size > PMP_TEMP_RECORD_MAX_SIZE ||
	    fmt->name_offset > fmt->record_size ||
	    nlen > fmt->record_size - fmt->name_offset ||
	    fmt->sample_offset > fmt->record_size - sizeof(u32) ||
	    fmt->valid_offset > fmt->record_size - sizeof(u32))
		return -EINVAL;
	if (memcmp(record + fmt->name_offset, name, nlen))
		return -EIO;
	if (fmt->check_index && get_unaligned_le32(record) != index + 1)
		return -EIO;
	if (get_unaligned_le32(record + fmt->valid_offset) != 1)
		return -ENODATA;

	sample = (s32)get_unaligned_le32(record + fmt->sample_offset);
	if (sample < -2560 || sample > 9600)
		return -ERANGE;

	*value = DIV_ROUND_CLOSEST((s64)sample * 1000, 64);
	return 0;
}

static inline int apple_pmp_temp_decode(const u8 *record, const char *name, long *value)
{
	return apple_pmp_temp_decode_fmt(record, &apple_pmp_temp_fmt_legacy, 0,
					 name, value);
}

/*
 * The temperature record offsets in SRAM vary across firmware builds: the
 * defaults above are those observed on the 26.6.2 (25G83) firmware. A map
 * names the records of a SoC and holds the offset of each for the running
 * firmware.
 */
struct apple_pmp_temp_map {
	const struct apple_pmp_temp_record *records;
	const struct apple_pmp_temp_format *fmt;
	unsigned int count;
	u32 offset[PMP_TEMP_RECORDS_MAX];
};

#define PMP_TEMP_OFFSET_NONE	(~(u32)0)

/* A map of @count records with format @fmt whose offsets are not known yet. */
static inline void apple_pmp_temp_map_init_fmt(struct apple_pmp_temp_map *map,
					       const struct apple_pmp_temp_record *records,
					       unsigned int count,
					       const struct apple_pmp_temp_format *fmt)
{
	unsigned int i;

	memset(map, 0, sizeof(*map));
	map->records = records;
	map->fmt = fmt ? fmt : &apple_pmp_temp_fmt_legacy;
	map->count = count;
	for (i = 0; i < PMP_TEMP_RECORDS_MAX; i++)
		map->offset[i] = PMP_TEMP_OFFSET_NONE;
}

/* A map of @count records whose offsets are not known yet. */
static inline void apple_pmp_temp_map_init(struct apple_pmp_temp_map *map,
					   const struct apple_pmp_temp_record *records,
					   unsigned int count)
{
	apple_pmp_temp_map_init_fmt(map, records, count, &apple_pmp_temp_fmt_legacy);
}

static inline void apple_pmp_temp_map_default(struct apple_pmp_temp_map *map)
{
	unsigned int i;

	apple_pmp_temp_map_init(map, apple_pmp_temp_records, PMP_TEMP_CHANNELS);
	for (i = 0; i < PMP_TEMP_CHANNELS; i++)
		map->offset[i] = apple_pmp_temp_records[i].offset;
}

static inline bool apple_pmp_temp_record_plausible_fmt(const u8 *record,
						       const struct apple_pmp_temp_format *fmt,
						       unsigned int index,
						       const char *name)
{
	size_t nlen = strlen(name) + 1;

	if (!fmt || fmt->record_size < sizeof(u32) ||
	    fmt->record_size > PMP_TEMP_RECORD_MAX_SIZE ||
	    fmt->name_offset > fmt->record_size ||
	    nlen > fmt->record_size - fmt->name_offset ||
	    fmt->valid_offset > fmt->record_size - sizeof(u32))
		return false;
	if (memcmp(record + fmt->name_offset, name, nlen))
		return false;
	if (fmt->check_index && get_unaligned_le32(record) != index + 1)
		return false;
	return get_unaligned_le32(record + fmt->valid_offset) <= 1;
}

/* A record with this name and a validity word of 0 or 1. */
static inline bool apple_pmp_temp_record_plausible(const u8 *record, const char *name)
{
	return apple_pmp_temp_record_plausible_fmt(record, &apple_pmp_temp_fmt_legacy,
						   0, name);
}

/**
 * apple_pmp_temp_locate_records_fmt() - find a SoC's firmware temperature records
 * @sram: the PMP SRAM
 * @start: first byte to search, 4-byte aligned
 * @end: end of the search, at most the size of the SRAM mapping
 * @records: the records to locate, consecutive in the firmware's array
 * @count: number of entries of @records
 * @fmt: record layout description (NULL for the legacy 0x44-byte layout)
 * @map: filled with the offsets found; trailing slots are PMP_TEMP_OFFSET_NONE
 *
 * Each requested name must appear at exactly one plausible record; where it
 * appears at several, the one in step with a unique first record (@fmt->stride
 * apart) is taken.
 *
 * Context: process context; reads up to @end - @start bytes of SRAM.
 * Return: 0 with @map filled, -ENOENT if a record is missing, -EEXIST if one
 * is ambiguous, -EINVAL for a bad range, format or record count. @map is
 * written only on success.
 */
static inline int apple_pmp_temp_locate_records_fmt(void __iomem *sram, size_t start,
						    size_t end,
						    const struct apple_pmp_temp_record *records,
						    unsigned int count,
						    const struct apple_pmp_temp_format *fmt,
						    struct apple_pmp_temp_map *map)
{
	u32 found[PMP_TEMP_RECORDS_MAX][4];
	unsigned int hits[PMP_TEMP_RECORDS_MAX] = {};
	struct apple_pmp_temp_map result;
	u8 record[PMP_TEMP_RECORD_MAX_SIZE];
	unsigned int i, j;
	size_t off;

	if (!fmt)
		fmt = &apple_pmp_temp_fmt_legacy;
	if (!count || count > PMP_TEMP_RECORDS_MAX || (start & 3) ||
	    fmt->record_size < sizeof(u32) ||
	    fmt->record_size > PMP_TEMP_RECORD_MAX_SIZE ||
	    !fmt->stride || (fmt->name_offset & 3) ||
	    fmt->name_offset > fmt->record_size - sizeof(u32) ||
	    fmt->sample_offset > fmt->record_size - sizeof(u32) ||
	    fmt->valid_offset > fmt->record_size - sizeof(u32) ||
	    end < fmt->record_size || start > end - fmt->record_size)
		return -EINVAL;
	apple_pmp_temp_map_init_fmt(&result, records, count, fmt);
	for (off = start; off <= end - fmt->record_size; off += 4) {
		u32 word = readl_relaxed(sram + off + fmt->name_offset);

		for (i = 0; i < count; i++) {
			const char *name = records[i].name;

			if (word != get_unaligned_le32(name))
				continue;
			memcpy_fromio(record, sram + off, fmt->record_size);
			if (apple_pmp_temp_record_plausible_fmt(record, fmt, i, name) &&
			    hits[i] < ARRAY_SIZE(found[i]))
				found[i][hits[i]++] = off;
		}
	}
	for (i = 0; i < count; i++) {
		if (!hits[i])
			return -ENOENT;
		if (hits[i] == 1) {
			result.offset[i] = found[i][0];
			continue;
		}
		if (!i || hits[0] != 1)
			return -EEXIST;
		for (j = 0; j < hits[i]; j++)
			if (found[i][j] == result.offset[0] + i * fmt->stride)
				break;
		if (j == hits[i])
			return -EEXIST;
		result.offset[i] = found[i][j];
	}
	*map = result;
	return 0;
}

static inline int apple_pmp_temp_locate_records(void __iomem *sram, size_t start,
						size_t end,
						const struct apple_pmp_temp_record *records,
						unsigned int count,
						struct apple_pmp_temp_map *map)
{
	return apple_pmp_temp_locate_records_fmt(sram, start, end, records, count,
						 &apple_pmp_temp_fmt_legacy, map);
}

/* The same for the first @records entries of apple_pmp_temp_records[]. */
static inline int apple_pmp_temp_locate_count(void __iomem *sram, size_t start,
					      size_t end, unsigned int records,
					      struct apple_pmp_temp_map *map)
{
	if (records > PMP_TEMP_CHANNELS)
		return -EINVAL;
	return apple_pmp_temp_locate_records(sram, start, end, apple_pmp_temp_records,
					     records, map);
}

/**
 * apple_pmp_temp_locate() - find the temperature records of the running firmware
 * @sram: the PMP SRAM
 * @start: first byte to search, 4-byte aligned
 * @end: end of the search, at most the size of the SRAM mapping
 * @map: filled with the offsets found
 *
 * Context: process context; reads up to @end - @start bytes of SRAM.
 * Return: 0 with @map filled, -ENOENT if a record is missing, -EEXIST if one
 * is ambiguous, -EINVAL for a bad range. @map is written only on success.
 */
static inline int apple_pmp_temp_locate(void __iomem *sram, size_t start, size_t end,
					struct apple_pmp_temp_map *map)
{
	return apple_pmp_temp_locate_count(sram, start, end, PMP_TEMP_CHANNELS, map);
}

static inline int apple_pmp_temp_sample_map(void __iomem *sram,
					    const struct apple_pmp_temp_map *map,
					    unsigned int index, long *value)
{
	const struct apple_pmp_temp_format *fmt;
	u8 first[PMP_TEMP_RECORD_MAX_SIZE], second[PMP_TEMP_RECORD_MAX_SIZE];
	unsigned int attempt;
	u32 offset;

	if (index >= map->count || index >= ARRAY_SIZE(map->offset))
		return -ENODATA;
	/* Pairs with smp_store_release() in apple_pmp_temps_locate(). */
	offset = smp_load_acquire(&map->offset[index]);
	if (offset == PMP_TEMP_OFFSET_NONE)
		return -ENODATA;
	fmt = READ_ONCE(map->fmt);
	if (!fmt)
		fmt = &apple_pmp_temp_fmt_legacy;
	if (!fmt->record_size || fmt->record_size > PMP_TEMP_RECORD_MAX_SIZE)
		return -EINVAL;
	for (attempt = 0; attempt < PMP_TEMP_READ_ATTEMPTS; attempt++) {
		memcpy_fromio(first, sram + offset, fmt->record_size);
		memcpy_fromio(second, sram + offset, fmt->record_size);
		if (!memcmp(first, second, fmt->record_size))
			return apple_pmp_temp_decode_fmt(first, fmt, index,
							 map->records[index].name,
							 value);
	}

	return -EAGAIN;
}

static inline int apple_pmp_temp_hotspot_channel_map(void __iomem *sram,
						     const struct apple_pmp_temp_map *map,
						     long *value, int *channel)
{
	bool found = false;
	long hottest = 0, sample;
	unsigned int i;
	int ret;

	*channel = -1;
	for (i = 0; i < map->count; i++) {
		ret = apple_pmp_temp_sample_map(sram, map, i, &sample);
		if (ret == -ENODATA)
			continue;
		if (ret)
			return ret;
		if (!found || sample > hottest) {
			hottest = sample;
			*channel = i;
		}
		found = true;
	}

	if (!found)
		return -ENODATA;
	*value = hottest;
	return 0;
}

static inline int apple_pmp_temp_hotspot_channel(void __iomem *sram, long *value,
						 int *channel)
{
	struct apple_pmp_temp_map map;

	apple_pmp_temp_map_default(&map);
	return apple_pmp_temp_hotspot_channel_map(sram, &map, value, channel);
}

static inline int apple_pmp_temp_hotspot_map(void __iomem *sram,
					     const struct apple_pmp_temp_map *map,
					     long *value)
{
	int channel;

	return apple_pmp_temp_hotspot_channel_map(sram, map, value, &channel);
}

static inline int apple_pmp_temp_hotspot(void __iomem *sram, long *value)
{
	int channel;

	return apple_pmp_temp_hotspot_channel(sram, value, &channel);
}

#endif
