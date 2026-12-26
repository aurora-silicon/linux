// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the EFI read-only runtime variable snapshot parser and
 * lookup/enumeration callbacks.
 */

#include <kunit/test.h>
#include <linux/efi.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "ro-vars.h"

struct ro_vars_builder {
	u8 *buf;
	size_t cap;
	size_t pos;
	u32 nr_vars;
};

static void builder_init(struct kunit *test, struct ro_vars_builder *b, size_t cap)
{
	b->buf = kunit_kzalloc(test, cap, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, b->buf);
	b->cap = cap;
	b->pos = sizeof(struct linux_efi_ro_vars_header);
	b->nr_vars = 0;
}

static struct linux_efi_ro_var_entry *
builder_add_var(struct kunit *test, struct ro_vars_builder *b,
		const efi_guid_t *guid, u32 attr,
		const char *ascii_name, const void *data, size_t data_len)
{
	struct linux_efi_ro_var_entry *ent;
	size_t name_chars = strlen(ascii_name) + 1;
	size_t name_bytes = name_chars * sizeof(efi_char16_t);
	efi_char16_t *dst_name;
	size_t i, end;

	KUNIT_ASSERT_LE(test, b->pos + sizeof(*ent) + name_bytes + data_len, b->cap);
	ent = (struct linux_efi_ro_var_entry *)(b->buf + b->pos);
	ent->guid = *guid;
	ent->attributes = attr;
	ent->name_size = name_bytes;
	ent->data_size = data_len;
	ent->reserved = 0;

	dst_name = (efi_char16_t *)(ent + 1);
	for (i = 0; i < name_chars; i++)
		dst_name[i] = (u8)ascii_name[i];

	if (data_len)
		memcpy((u8 *)dst_name + name_bytes, data, data_len);

	end = b->pos + sizeof(*ent) + name_bytes + data_len;
	if (ALIGN(end, 8) <= b->cap)
		b->pos = ALIGN(end, 8);
	else
		b->pos = end;
	b->nr_vars++;
	return ent;
}

static struct linux_efi_ro_vars_header *
builder_finish(struct ro_vars_builder *b, u32 flags)
{
	struct linux_efi_ro_vars_header *hdr = (struct linux_efi_ro_vars_header *)b->buf;

	hdr->magic = LINUX_EFI_RO_VARS_MAGIC;
	hdr->version = LINUX_EFI_RO_VARS_VERSION;
	hdr->flags = flags;
	hdr->nr_vars = b->nr_vars;
	hdr->total_size = b->cap;
	hdr->used_size = b->pos;
	return hdr;
}

static void ro_vars_test_good_snapshot(struct kunit *test)
{
	static const efi_guid_t guid_a = EFI_GLOBAL_VARIABLE_GUID;
	static const efi_guid_t guid_b = EFI_IMAGE_SECURITY_DATABASE_GUID;
	static const u8 sb_val = 1;
	static const u8 db_val[5] = { 0xde, 0xad, 0xbe, 0xef, 0x42 };
	struct ro_vars_builder b;
	struct efi_ro_var_view *index = NULL;
	u32 count = 0, attr = 0;
	efi_char16_t name[32];
	efi_guid_t vendor;
	unsigned long size;
	u8 out[16];
	int ret;

	builder_init(test, &b, 4096);
	builder_add_var(test, &b, &guid_a,
			EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS,
			"SecureBoot", &sb_val, sizeof(sb_val));
	builder_add_var(test, &b, &guid_b,
			EFI_VARIABLE_NON_VOLATILE | EFI_VARIABLE_RUNTIME_ACCESS,
			"db", db_val, sizeof(db_val));
	builder_add_var(test, &b, &guid_a, EFI_VARIABLE_RUNTIME_ACCESS,
			"Empty", NULL, 0);
	builder_finish(&b, 0);

	ret = efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, index);
	KUNIT_EXPECT_EQ(test, count, 3U);

	/* Enumerate all 3 entries via get_next_variable_from */
	name[0] = 0;
	vendor = NULL_GUID;
	size = sizeof(name);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_next_variable_from(index, count, &size, name, &vendor),
			EFI_SUCCESS);
	KUNIT_EXPECT_EQ(test, size, (unsigned long)((strlen("SecureBoot") + 1) * sizeof(efi_char16_t)));
	KUNIT_EXPECT_EQ(test, efi_guidcmp(vendor, guid_a), 0);

	/* Query SecureBoot value: too-small buffer first, then exact */
	size = 0;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_variable_from(index, count, name, &vendor, &attr, &size, NULL),
			EFI_BUFFER_TOO_SMALL);
	KUNIT_EXPECT_EQ(test, size, 1UL);

	size = sizeof(out);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_variable_from(index, count, name, &vendor, &attr, &size, out),
			EFI_SUCCESS);
	KUNIT_EXPECT_EQ(test, size, 1UL);
	KUNIT_EXPECT_EQ(test, out[0], 1);
	KUNIT_EXPECT_EQ(test, attr,
			(u32)(EFI_VARIABLE_BOOTSERVICE_ACCESS | EFI_VARIABLE_RUNTIME_ACCESS));

	/* Second variable: db */
	size = sizeof(name);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_next_variable_from(index, count, &size, name, &vendor),
			EFI_SUCCESS);
	KUNIT_EXPECT_EQ(test, efi_guidcmp(vendor, guid_b), 0);
	size = sizeof(out);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_variable_from(index, count, name, &vendor, NULL, &size, out),
			EFI_SUCCESS);
	KUNIT_EXPECT_EQ(test, size, (unsigned long)sizeof(db_val));
	KUNIT_EXPECT_MEMEQ(test, out, db_val, sizeof(db_val));

	/* Third variable: zero-length data */
	size = sizeof(name);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_next_variable_from(index, count, &size, name, &vendor),
			EFI_SUCCESS);
	size = 0;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_variable_from(index, count, name, &vendor, NULL, &size, NULL),
			EFI_SUCCESS);
	KUNIT_EXPECT_EQ(test, size, 0UL);

	/* End of enumeration */
	size = sizeof(name);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_next_variable_from(index, count, &size, name, &vendor),
			EFI_NOT_FOUND);

	/* Missing variable lookup */
	name[0] = 'X';
	name[1] = 0;
	size = sizeof(out);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_get_variable_from(index, count, name, &vendor, NULL, &size, out),
			EFI_NOT_FOUND);

	kfree(index);
}

static void ro_vars_test_truncated_refused(struct kunit *test)
{
	static const efi_guid_t guid = EFI_GLOBAL_VARIABLE_GUID;
	static const u8 val = 1;
	struct ro_vars_builder b;
	struct efi_ro_var_view *index = NULL;
	u32 count = 0;

	builder_init(test, &b, 4096);
	builder_add_var(test, &b, &guid, EFI_VARIABLE_RUNTIME_ACCESS,
			"SecureBoot", &val, sizeof(val));
	builder_finish(&b, LINUX_EFI_RO_VARS_FLAG_TRUNCATED);

	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-E2BIG);
	KUNIT_EXPECT_NULL(test, index);

	/* Firmware GetVariable()/GetNextVariableName() read error is refused */
	builder_finish(&b, LINUX_EFI_RO_VARS_FLAG_READ_ERROR);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EIO);
	KUNIT_EXPECT_NULL(test, index);

	/* Unknown non-zero flags are also refused */
	builder_finish(&b, BIT(7));
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	KUNIT_EXPECT_NULL(test, index);

	/* Error flags still report -EIO/-E2BIG even when the first variable fails */
	builder_init(test, &b, 4096);
	builder_finish(&b, LINUX_EFI_RO_VARS_FLAG_READ_ERROR);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EIO);
	KUNIT_EXPECT_NULL(test, index);

	builder_finish(&b, LINUX_EFI_RO_VARS_FLAG_TRUNCATED);
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-E2BIG);
	KUNIT_EXPECT_NULL(test, index);
}

static void ro_vars_test_no_variables_refused(struct kunit *test)
{
	struct ro_vars_builder b;
	struct efi_ro_var_view *index = NULL;
	u32 count = 0;

	builder_init(test, &b, 4096);
	builder_finish(&b, 0);

	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	KUNIT_EXPECT_NULL(test, index);
}

static void ro_vars_test_header_and_length_errors(struct kunit *test)
{
	static const efi_guid_t guid = EFI_GLOBAL_VARIABLE_GUID;
	static const u8 val[4] = { 1, 2, 3, 4 };
	struct ro_vars_builder b;
	struct linux_efi_ro_vars_header *hdr;
	struct linux_efi_ro_var_entry *ent;
	struct efi_ro_var_view *index = NULL;
	u32 count = 0;

	builder_init(test, &b, 4096);
	ent = builder_add_var(test, &b, &guid, EFI_VARIABLE_RUNTIME_ACCESS,
			      "TestVar", val, sizeof(val));
	hdr = builder_finish(&b, 0);

	/* Buffer shorter than header */
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, sizeof(*hdr) - 1, &index, &count),
			-EINVAL);

	/* Bad magic */
	hdr->magic ^= 1;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	hdr->magic = LINUX_EFI_RO_VARS_MAGIC;

	/* Bad version */
	hdr->version = 2;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	hdr->version = LINUX_EFI_RO_VARS_VERSION;

	/* used_size != len */
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos - 4, &index, &count),
			-EINVAL);

	/* used_size > total_size */
	hdr->total_size = hdr->used_size - 1;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	hdr->total_size = b.cap;

	/* nr_vars > LINUX_EFI_RO_VARS_MAX_COUNT */
	hdr->nr_vars = LINUX_EFI_RO_VARS_MAX_COUNT + 1;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	hdr->nr_vars = 1;

	/* Odd name_size */
	ent->name_size += 1;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	ent->name_size -= 1;

	/* Missing NUL terminator in name */
	((efi_char16_t *)(ent + 1))[ent->name_size / sizeof(efi_char16_t) - 1] = 'Z';
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	((efi_char16_t *)(ent + 1))[ent->name_size / sizeof(efi_char16_t) - 1] = 0;

	/* Embedded NUL in name */
	((efi_char16_t *)(ent + 1))[1] = 0;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	((efi_char16_t *)(ent + 1))[1] = 'e';

	/* data_size overflows remaining buffer */
	ent->data_size = b.cap;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	ent->data_size = sizeof(val);

	/* Trailing unparsed bytes after last entry */
	hdr->used_size += 8;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos + 8, &index, &count),
			-EINVAL);
	hdr->used_size = b.pos;

	/* Claiming more entries than fit in buffer */
	hdr->nr_vars = 2;
	KUNIT_EXPECT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			-EINVAL);
	hdr->nr_vars = 1;

	/* Sanity check: restored snapshot still parses cleanly */
	KUNIT_ASSERT_EQ(test,
			efi_ro_vars_parse_snapshot(b.buf, b.pos, &index, &count),
			0);
	kfree(index);
}

static struct kunit_case ro_vars_test_cases[] = {
	KUNIT_CASE(ro_vars_test_good_snapshot),
	KUNIT_CASE(ro_vars_test_truncated_refused),
	KUNIT_CASE(ro_vars_test_no_variables_refused),
	KUNIT_CASE(ro_vars_test_header_and_length_errors),
	{}
};

static struct kunit_suite ro_vars_test_suite = {
	.name = "efi-ro-vars",
	.test_cases = ro_vars_test_cases,
};

kunit_test_suite(ro_vars_test_suite);

MODULE_IMPORT_NS("EXPORTED_FOR_KUNIT_TESTING");
MODULE_DESCRIPTION("KUnit tests for EFI read-only runtime variable snapshot");
MODULE_LICENSE("GPL");
