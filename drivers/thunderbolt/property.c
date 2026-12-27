// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt XDomain property support
 *
 * Copyright (C) 2017, Intel Corporation
 * Authors: Michael Jamet <michael.jamet@intel.com>
 *          Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/err.h>
#include <linux/limits.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/uuid.h>
#include <linux/thunderbolt.h>

struct tb_property_entry {
	u32 key_hi;
	u32 key_lo;
	u16 length;
	u8 reserved;
	u8 type;
	u32 value;
};

struct tb_property_rootdir_entry {
	u32 magic;
	u32 length;
	struct tb_property_entry entries[];
};

struct tb_property_dir_entry {
	u32 uuid[4];
	struct tb_property_entry entries[];
};

#define TB_PROPERTY_ROOTDIR_MAGIC	0x55584401
#define TB_PROPERTY_MAX_DEPTH		8
#define TB_PROPERTY_MAX_DATA_SIZE	((size_t)U16_MAX * sizeof(u32))

struct tb_property_parse_ctx {
	size_t remaining_entries;
	size_t remaining_dwords;
};

static struct tb_property_dir *__tb_property_parse_dir(const u32 *block,
	size_t block_len, unsigned int dir_offset, size_t dir_len,
	bool is_root, unsigned int depth, struct tb_property_parse_ctx *ctx);
static struct tb_property *tb_property_copy(const struct tb_property *property);

static inline void parse_dwdata(void *dst, const void *src, size_t dwords)
{
	be32_to_cpu_array(dst, src, dwords);
}

static inline void format_dwdata(void *dst, const void *src, size_t dwords)
{
	cpu_to_be32_array(dst, src, dwords);
}

static bool tb_property_entry_valid(const struct tb_property_entry *entry,
				  size_t block_len)
{
	u32 end;

	switch (entry->type) {
	case TB_PROPERTY_TYPE_DIRECTORY:
	case TB_PROPERTY_TYPE_DATA:
	case TB_PROPERTY_TYPE_TEXT:
		if (!entry->length)
			return false;
		if (entry->length > block_len)
			return false;
		if (check_add_overflow(entry->value, entry->length, &end) ||
		    end > block_len)
			return false;
		break;

	case TB_PROPERTY_TYPE_VALUE:
		if (entry->length != 1)
			return false;
		break;
	}

	return true;
}

static bool tb_property_key_valid(const char *key)
{
	return key && strlen(key) <= TB_PROPERTY_KEY_SIZE;
}

static struct tb_property *
tb_property_alloc(const char *key, enum tb_property_type type)
{
	struct tb_property *property;

	property = kzalloc_obj(*property);
	if (!property)
		return NULL;

	strcpy(property->key, key);
	property->type = type;
	INIT_LIST_HEAD(&property->list);

	return property;
}

static struct tb_property *tb_property_parse(const u32 *block, size_t block_len,
					const struct tb_property_entry *entry,
					unsigned int depth,
					struct tb_property_parse_ctx *ctx)
{
	char key[TB_PROPERTY_KEY_SIZE + 1];
	struct tb_property *property;
	struct tb_property_dir *dir;

	if (!ctx->remaining_entries)
		return NULL;
	ctx->remaining_entries--;

	if (!tb_property_entry_valid(entry, block_len))
		return NULL;

	parse_dwdata(key, entry, 2);
	key[TB_PROPERTY_KEY_SIZE] = '\0';

	property = tb_property_alloc(key, entry->type);
	if (!property)
		return NULL;

	property->length = entry->length;

	switch (property->type) {
	case TB_PROPERTY_TYPE_DIRECTORY:
		dir = __tb_property_parse_dir(block, block_len, entry->value,
					      entry->length, false, depth + 1,
					      ctx);
		if (!dir) {
			kfree(property);
			return NULL;
		}
		property->value.dir = dir;
		break;

	case TB_PROPERTY_TYPE_DATA:
		if (entry->length > ctx->remaining_dwords) {
			kfree(property);
			return NULL;
		}
		ctx->remaining_dwords -= entry->length;
		property->value.data = kcalloc(property->length, sizeof(u32),
					       GFP_KERNEL);
		if (!property->value.data) {
			kfree(property);
			return NULL;
		}
		parse_dwdata(property->value.data, block + entry->value,
			     entry->length);
		break;

	case TB_PROPERTY_TYPE_TEXT:
		if (entry->length > ctx->remaining_dwords) {
			kfree(property);
			return NULL;
		}
		ctx->remaining_dwords -= entry->length;
		property->value.text = kcalloc(property->length, sizeof(u32),
					       GFP_KERNEL);
		if (!property->value.text) {
			kfree(property);
			return NULL;
		}
		parse_dwdata(property->value.text, block + entry->value,
			     entry->length);
		/* Force null termination */
		property->value.text[property->length * 4 - 1] = '\0';
		break;

	case TB_PROPERTY_TYPE_VALUE:
		property->value.immediate = entry->value;
		break;

	default:
		property->type = TB_PROPERTY_TYPE_UNKNOWN;
		break;
	}

	return property;
}

static struct tb_property_dir *__tb_property_parse_dir(const u32 *block,
	size_t block_len, unsigned int dir_offset, size_t dir_len, bool is_root,
	unsigned int depth, struct tb_property_parse_ctx *ctx)
{
	const struct tb_property_entry *entries;
	size_t i, content_len, nentries;
	unsigned int content_offset;
	struct tb_property_dir *dir;

	if (depth > TB_PROPERTY_MAX_DEPTH)
		return NULL;

	dir = kzalloc_obj(*dir);
	if (!dir)
		return NULL;

	INIT_LIST_HEAD(&dir->properties);

	if (is_root) {
		size_t end;

		content_offset = dir_offset + 2;
		content_len = dir_len;
		if (check_add_overflow((size_t)content_offset, content_len, &end) ||
		    end > block_len) {
			tb_property_free_dir(dir);
			return NULL;
		}
	} else {
		size_t end;

		if (dir_len < 4) {
			tb_property_free_dir(dir);
			return NULL;
		}
		if (check_add_overflow((size_t)dir_offset, dir_len, &end) ||
		    end > block_len) {
			tb_property_free_dir(dir);
			return NULL;
		}
		if (ctx->remaining_dwords < 4) {
			tb_property_free_dir(dir);
			return NULL;
		}
		ctx->remaining_dwords -= 4;
		dir->uuid = kmemdup(&block[dir_offset], sizeof(*dir->uuid),
				    GFP_KERNEL);
		if (!dir->uuid) {
			tb_property_free_dir(dir);
			return NULL;
		}
		content_offset = dir_offset + 4;
		content_len = dir_len - 4; /* Length includes UUID */
	}

	entries = (const struct tb_property_entry *)&block[content_offset];
	nentries = content_len / (sizeof(*entries) / 4);
	if (nentries > ctx->remaining_entries) {
		tb_property_free_dir(dir);
		return NULL;
	}

	for (i = 0; i < nentries; i++) {
		struct tb_property *property;

		property = tb_property_parse(block, block_len, &entries[i],
					     depth, ctx);
		if (!property) {
			tb_property_free_dir(dir);
			return NULL;
		}

		list_add_tail(&property->list, &dir->properties);
	}

	return dir;
}

/**
 * tb_property_parse_dir() - Parses properties from given property block
 * @block: Property block to parse
 * @block_len: Number of dword elements in the property block
 *
 * This function parses the XDomain properties data block into format that
 * can be traversed using the helper functions provided by this module.
 *
 * The resulting &struct tb_property_dir needs to be released by
 * calling tb_property_free_dir() when not needed anymore.
 *
 * The @block is expected to be root directory.
 *
 * Return: Pointer to &struct tb_property_dir, %NULL in case of failure.
 */
struct tb_property_dir *tb_property_parse_dir(const u32 *block,
					      size_t block_len)
{
	const struct tb_property_rootdir_entry *rootdir =
		(const struct tb_property_rootdir_entry *)block;
	struct tb_property_parse_ctx ctx;

	if (!block)
		return NULL;
	if (block_len < sizeof(*rootdir) / 4)
		return NULL;
	if (rootdir->magic != TB_PROPERTY_ROOTDIR_MAGIC)
		return NULL;
	if (rootdir->length > block_len)
		return NULL;

	ctx.remaining_entries = block_len / (sizeof(struct tb_property_entry) / 4);
	ctx.remaining_dwords = min_t(size_t, block_len, SIZE_MAX / 2) * 2;

	return __tb_property_parse_dir(block, block_len, 0, rootdir->length,
				       true, 0, &ctx);
}

/**
 * tb_property_create_dir() - Creates new property directory
 * @uuid: UUID used to identify the particular directory
 *
 * Creates new, empty property directory. If @uuid is %NULL then the
 * directory is assumed to be root directory.
 *
 * Return: Pointer to &struct tb_property_dir, %NULL in case of failure.
 */
struct tb_property_dir *tb_property_create_dir(const uuid_t *uuid)
{
	struct tb_property_dir *dir;

	dir = kzalloc_obj(*dir);
	if (!dir)
		return NULL;

	INIT_LIST_HEAD(&dir->properties);
	if (uuid) {
		dir->uuid = kmemdup(uuid, sizeof(*dir->uuid), GFP_KERNEL);
		if (!dir->uuid) {
			kfree(dir);
			return NULL;
		}
	}

	return dir;
}
EXPORT_SYMBOL_GPL(tb_property_create_dir);

static void tb_property_free(struct tb_property *property)
{
	switch (property->type) {
	case TB_PROPERTY_TYPE_DIRECTORY:
		tb_property_free_dir(property->value.dir);
		break;

	case TB_PROPERTY_TYPE_DATA:
		kfree(property->value.data);
		break;

	case TB_PROPERTY_TYPE_TEXT:
		kfree(property->value.text);
		break;

	default:
		break;
	}

	kfree(property);
}

/**
 * tb_property_free_dir() - Release memory allocated for property directory
 * @dir: Directory to release
 *
 * This will release all the memory the directory occupies including all
 * descendants. It is OK to pass %NULL @dir, then the function does
 * nothing.
 */
void tb_property_free_dir(struct tb_property_dir *dir)
{
	struct tb_property *property, *tmp;

	if (!dir)
		return;

	list_for_each_entry_safe(property, tmp, &dir->properties, list) {
		list_del(&property->list);
		tb_property_free(property);
	}
	kfree(dir->uuid);
	kfree(dir);
}
EXPORT_SYMBOL_GPL(tb_property_free_dir);

static size_t tb_property_dir_length(const struct tb_property_dir *dir,
				     bool recurse, size_t *data_len)
{
	const struct tb_property *property;
	size_t len = 0;

	if (dir->uuid)
		len += sizeof(*dir->uuid) / 4;
	else
		len += sizeof(struct tb_property_rootdir_entry) / 4;

	list_for_each_entry(property, &dir->properties, list) {
		len += sizeof(struct tb_property_entry) / 4;

		switch (property->type) {
		case TB_PROPERTY_TYPE_DIRECTORY:
			if (recurse) {
				len += tb_property_dir_length(
					property->value.dir, recurse, data_len);
			}
			/* Reserve dword padding after each directory */
			if (data_len)
				*data_len += 1;
			break;

		case TB_PROPERTY_TYPE_DATA:
		case TB_PROPERTY_TYPE_TEXT:
			if (data_len)
				*data_len += property->length;
			break;

		default:
			break;
		}
	}

	return len;
}

static ssize_t __tb_property_format_dir(const struct tb_property_dir *dir,
	u32 *block, unsigned int start_offset, size_t block_len)
{
	unsigned int data_offset, dir_end;
	const struct tb_property *property;
	struct tb_property_entry *entry;
	size_t dir_len, data_len = 0;
	int ret;

	/*
	 * The structure of property block looks like following. Leaf
	 * data/text is included right after the directory and each
	 * directory follows each other (even nested ones).
	 *
	 * +----------+ <-- start_offset
	 * |  header  | <-- root directory header
	 * +----------+ ---
	 * |  entry 0 | -^--------------------.
	 * +----------+  |                    |
	 * |  entry 1 | -|--------------------|--.
	 * +----------+  |                    |  |
	 * |  entry 2 | -|-----------------.  |  |
	 * +----------+  |                 |  |  |
	 * :          :  |  dir_len        |  |  |
	 * .          .  |                 |  |  |
	 * :          :  |                 |  |  |
	 * +----------+  |                 |  |  |
	 * |  entry n |  v                 |  |  |
	 * +----------+ <-- data_offset    |  |  |
	 * |  data 0  | <------------------|--'  |
	 * +----------+                    |     |
	 * |  data 1  | <------------------|-----'
	 * +----------+                    |
	 * | 00000000 | padding            |
	 * +----------+ <-- dir_end <------'
	 * |   UUID   | <-- directory UUID (child directory)
	 * +----------+
	 * |  entry 0 |
	 * +----------+
	 * |  entry 1 |
	 * +----------+
	 * :          :
	 * .          .
	 * :          :
	 * +----------+
	 * |  entry n |
	 * +----------+
	 * |  data 0  |
	 * +----------+
	 *
	 * We use dir_end to hold pointer to the end of the directory. It
	 * will increase as we add directories and each directory should be
	 * added starting from previous dir_end.
	 */
	dir_len = tb_property_dir_length(dir, false, &data_len);
	data_offset = start_offset + dir_len;
	dir_end = start_offset + data_len + dir_len;

	if (data_offset > dir_end)
		return -EINVAL;
	if (dir_end > block_len)
		return -EINVAL;

	/* Write headers first */
	if (dir->uuid) {
		struct tb_property_dir_entry *pe;

		pe = (struct tb_property_dir_entry *)&block[start_offset];
		memcpy(pe->uuid, dir->uuid, sizeof(pe->uuid));
		entry = pe->entries;
	} else {
		struct tb_property_rootdir_entry *re;

		re = (struct tb_property_rootdir_entry *)&block[start_offset];
		re->magic = TB_PROPERTY_ROOTDIR_MAGIC;
		re->length = dir_len - sizeof(*re) / 4;
		entry = re->entries;
	}

	list_for_each_entry(property, &dir->properties, list) {
		const struct tb_property_dir *child;

		format_dwdata(entry, property->key, 2);
		entry->type = property->type;

		switch (property->type) {
		case TB_PROPERTY_TYPE_DIRECTORY:
			child = property->value.dir;
			ret = __tb_property_format_dir(child, block, dir_end,
						       block_len);
			if (ret < 0)
				return ret;
			entry->length = tb_property_dir_length(child, false,
							       NULL);
			entry->value = dir_end;
			dir_end = ret;
			break;

		case TB_PROPERTY_TYPE_DATA:
			format_dwdata(&block[data_offset], property->value.data,
				      property->length);
			entry->length = property->length;
			entry->value = data_offset;
			data_offset += entry->length;
			break;

		case TB_PROPERTY_TYPE_TEXT:
			format_dwdata(&block[data_offset], property->value.text,
				      property->length);
			entry->length = property->length;
			entry->value = data_offset;
			data_offset += entry->length;
			break;

		case TB_PROPERTY_TYPE_VALUE:
			entry->length = property->length;
			entry->value = property->value.immediate;
			break;

		default:
			break;
		}

		entry++;
	}

	return dir_end;
}

/**
 * tb_property_format_dir() - Formats directory to the packed XDomain format
 * @dir: Directory to format
 * @block: Property block where the packed data is placed
 * @block_len: Length of the property block
 *
 * This function formats the directory to the packed format that can be
 * then sent over the thunderbolt fabric to receiving host.
 *
 * Passing %NULL in @block returns number of entries the block takes.
 *
 * Return: %0 on success, negative errno otherwise.
 */
ssize_t tb_property_format_dir(const struct tb_property_dir *dir, u32 *block,
			       size_t block_len)
{
	ssize_t ret;

	if (!block) {
		size_t dir_len, data_len = 0;

		dir_len = tb_property_dir_length(dir, true, &data_len);
		return dir_len + data_len;
	}

	ret = __tb_property_format_dir(dir, block, 0, block_len);
	return ret < 0 ? ret : 0;
}

static struct tb_property_dir *copy_dir(const struct tb_property_dir *dir)
{
	struct tb_property *property, *p;
	struct tb_property_dir *d;

	if (!dir)
		return NULL;

	d = tb_property_create_dir(dir->uuid);
	if (!d)
		return NULL;

	list_for_each_entry(property, &dir->properties, list) {
		p = tb_property_copy(property);
		if (!p)
			goto err_free;
		list_add_tail(&p->list, &d->properties);
	}

	return d;

err_free:
	tb_property_free_dir(d);
	return NULL;
}

static struct tb_property *tb_property_copy(const struct tb_property *property)
{
	struct tb_property *p;

	p = tb_property_alloc(property->key, property->type);
	if (!p)
		return NULL;

	p->length = property->length;
	switch (property->type) {
	case TB_PROPERTY_TYPE_DIRECTORY:
		p->value.dir = copy_dir(property->value.dir);
		if (!p->value.dir)
			goto err_free;
		break;

	case TB_PROPERTY_TYPE_DATA:
		p->value.data = kmemdup(property->value.data,
					property->length * 4,
					GFP_KERNEL);
		if (!p->value.data)
			goto err_free;
		break;

	case TB_PROPERTY_TYPE_TEXT:
		p->value.text = kzalloc(p->length * 4, GFP_KERNEL);
		if (!p->value.text)
			goto err_free;
		strcpy(p->value.text, property->value.text);
		break;

	case TB_PROPERTY_TYPE_VALUE:
		p->value.immediate = property->value.immediate;
		break;

	default:
		break;
	}

	return p;

err_free:
	kfree(p);
	return NULL;
}

/**
 * tb_property_copy_dir() - Take a deep copy of directory
 * @dir: Directory to copy
 *
 * The resulting directory needs to be released by calling tb_property_free_dir().
 *
 * Return: Pointer to &struct tb_property_dir, %NULL in case of failure.
 */
struct tb_property_dir *tb_property_copy_dir(const struct tb_property_dir *dir)
{
	return copy_dir(dir);
}
EXPORT_SYMBOL_GPL(tb_property_copy_dir);

/**
 * tb_property_merge_dir() - Merges directory into parent
 * @parent: Directory to merge @dir
 * @dir: Directory that is merged
 * @replace: Replace existing entries
 *
 * This will merge @dir into @parent. Both must have same UUID. The
 * properties in @dir will overwrite overlapping properties in @parent
 * if @replace is %true. Contents of @dir is copied (so if it is not
 * needed afterwards it needs to relesed by calling tb_property_free_dir()).
 */
int tb_property_merge_dir(struct tb_property_dir *parent,
			  const struct tb_property_dir *dir,
			  bool replace)
{
	const struct tb_property *property;

	if (!parent || !dir)
		return -EINVAL;

	if (WARN_ON(parent == dir))
		return -EINVAL;

	if (!parent->uuid != !dir->uuid)
		return -EINVAL;

	if (parent->uuid && !uuid_equal(parent->uuid, dir->uuid))
		return -EINVAL;

	list_for_each_entry(property, &dir->properties, list) {
		struct tb_property *p, *tmp;

		tmp = tb_property_copy(property);
		if (!tmp)
			return -ENOMEM;

		p = tb_property_find(parent, property->key, property->type);
		if (p) {
			if (replace) {
				/*
				 * Found existing property in parent so
				 * replace with the new one.
				 */
				list_replace(&p->list, &tmp->list);
				tb_property_free(p);
			} else {
				tb_property_free(tmp);
				continue;
			}
		} else {
			list_add_tail(&tmp->list, &parent->properties);
		}
	}

	return 0;
}
EXPORT_SYMBOL_GPL(tb_property_merge_dir);

/**
 * tb_property_add_immediate() - Add immediate property to directory
 * @parent: Directory to add the property
 * @key: Key for the property
 * @value: Immediate value to store with the property
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_property_add_immediate(struct tb_property_dir *parent, const char *key,
			      u32 value)
{
	struct tb_property *property;

	if (!parent || !tb_property_key_valid(key))
		return -EINVAL;

	property = tb_property_alloc(key, TB_PROPERTY_TYPE_VALUE);
	if (!property)
		return -ENOMEM;

	property->length = 1;
	property->value.immediate = value;

	list_add_tail(&property->list, &parent->properties);
	return 0;
}
EXPORT_SYMBOL_GPL(tb_property_add_immediate);

/**
 * tb_property_add_data() - Adds arbitrary data property to directory
 * @parent: Directory to add the property
 * @key: Key for the property
 * @buf: Data buffer to add
 * @buflen: Number of bytes in the data buffer
 *
 * Function takes a copy of @buf and adds it to the directory.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_property_add_data(struct tb_property_dir *parent, const char *key,
			 const void *buf, size_t buflen)
{
	struct tb_property *property;
	size_t size;

	if (!parent || !buf || !buflen || buflen > TB_PROPERTY_MAX_DATA_SIZE)
		return -EINVAL;
	if (!tb_property_key_valid(key))
		return -EINVAL;

	/* Need to pad to dword boundary */
	size = round_up(buflen, 4);

	property = tb_property_alloc(key, TB_PROPERTY_TYPE_DATA);
	if (!property)
		return -ENOMEM;

	property->length = size / 4;
	property->value.data = kzalloc(size, GFP_KERNEL);
	if (!property->value.data) {
		kfree(property);
		return -ENOMEM;
	}

	memcpy(property->value.data, buf, buflen);

	list_add_tail(&property->list, &parent->properties);
	return 0;
}
EXPORT_SYMBOL_GPL(tb_property_add_data);

/**
 * tb_property_add_text() - Adds string property to directory
 * @parent: Directory to add the property
 * @key: Key for the property
 * @text: String to add
 *
 * Function takes a copy of @text and adds it to the directory.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_property_add_text(struct tb_property_dir *parent, const char *key,
			 const char *text)
{
	struct tb_property *property;
	size_t len, size;

	if (!parent || !text || !tb_property_key_valid(key))
		return -EINVAL;

	len = strnlen(text, TB_PROPERTY_MAX_DATA_SIZE);
	if (len >= TB_PROPERTY_MAX_DATA_SIZE)
		return -EINVAL;

	/* Need to pad to dword boundary */
	size = round_up(len + 1, 4);

	property = tb_property_alloc(key, TB_PROPERTY_TYPE_TEXT);
	if (!property)
		return -ENOMEM;

	property->length = size / 4;
	property->value.text = kzalloc(size, GFP_KERNEL);
	if (!property->value.text) {
		kfree(property);
		return -ENOMEM;
	}

	memcpy(property->value.text, text, len);

	list_add_tail(&property->list, &parent->properties);
	return 0;
}
EXPORT_SYMBOL_GPL(tb_property_add_text);

/**
 * tb_property_add_dir() - Adds a directory to the parent directory
 * @parent: Directory to add the property
 * @key: Key for the property
 * @dir: Directory to add
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_property_add_dir(struct tb_property_dir *parent, const char *key,
			struct tb_property_dir *dir)
{
	struct tb_property *property;

	if (!parent || !dir || !tb_property_key_valid(key))
		return -EINVAL;

	property = tb_property_alloc(key, TB_PROPERTY_TYPE_DIRECTORY);
	if (!property)
		return -ENOMEM;

	property->value.dir = dir;

	list_add_tail(&property->list, &parent->properties);
	return 0;
}
EXPORT_SYMBOL_GPL(tb_property_add_dir);

/**
 * tb_property_remove() - Removes property from a parent directory
 * @property: Property to remove
 *
 * Unlinks @property from its parent directory and releases the property
 * object along with any private payload allocated for %TB_PROPERTY_TYPE_DATA
 * or %TB_PROPERTY_TYPE_TEXT properties.
 *
 * For %TB_PROPERTY_TYPE_DIRECTORY properties, the referenced child directory
 * is left intact because callers retain ownership of directories passed to
 * tb_property_add_dir() and release them via tb_property_free_dir().
 *
 * Note memory for @property is released as well so it is not allowed to
 * touch the object after call to this function. Passing %NULL is a no-op.
 */
void tb_property_remove(struct tb_property *property)
{
	if (!property)
		return;

	list_del(&property->list);
	switch (property->type) {
	case TB_PROPERTY_TYPE_DATA:
		kfree(property->value.data);
		break;

	case TB_PROPERTY_TYPE_TEXT:
		kfree(property->value.text);
		break;

	default:
		break;
	}
	kfree(property);
}
EXPORT_SYMBOL_GPL(tb_property_remove);

/**
 * tb_property_find() - Find a property from a directory
 * @dir: Directory where the property is searched
 * @key: Key to look for
 * @type: Type of the property
 *
 * Finds and returns property from the given directory. Does not
 * recurse into sub-directories.
 *
 * Return: Pointer to &struct tb_property, %NULL if the property was not found.
 */
struct tb_property *tb_property_find(struct tb_property_dir *dir,
	const char *key, enum tb_property_type type)
{
	struct tb_property *property;

	list_for_each_entry(property, &dir->properties, list) {
		if (property->type == type && !strcmp(property->key, key))
			return property;
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(tb_property_find);

/**
 * tb_property_get_next() - Get next property from directory
 * @dir: Directory holding properties
 * @prev: Previous property in the directory (%NULL returns the first)
 *
 * Return: Pointer to &struct tb_property, %NULL if property was not found.
 */
struct tb_property *tb_property_get_next(struct tb_property_dir *dir,
					 struct tb_property *prev)
{
	if (prev) {
		if (list_is_last(&prev->list, &dir->properties))
			return NULL;
		return list_next_entry(prev, list);
	}
	return list_first_entry_or_null(&dir->properties, struct tb_property,
					list);
}
EXPORT_SYMBOL_GPL(tb_property_get_next);

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/test.h>
#include <linux/mm.h>

static void tb_property_test_remove_payload_and_dir_ownership(struct kunit *test)
{
	static const u8 payload[5] = { 0xde, 0xad, 0xbe, 0xef, 0x42 };
	struct tb_property_dir *root, *child;
	struct tb_property *p;
	uuid_t uuid;

	/* NULL removal must be a safe no-op. */
	tb_property_remove(NULL);

	root = tb_property_create_dir(NULL);
	KUNIT_ASSERT_NOT_NULL(test, root);

	uuid_gen(&uuid);
	child = tb_property_create_dir(&uuid);
	KUNIT_ASSERT_NOT_NULL(test, child);
	KUNIT_ASSERT_EQ(test, tb_property_add_immediate(child, "id", 7), 0);

	KUNIT_ASSERT_EQ(test, tb_property_add_data(root, "blob", payload,
						   sizeof(payload)), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_text(root, "name", "aurora"), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_dir(root, "sub", child), 0);

	p = tb_property_find(root, "blob", TB_PROPERTY_TYPE_DATA);
	KUNIT_ASSERT_NOT_NULL(test, p);
	tb_property_remove(p);
	KUNIT_EXPECT_NULL(test, tb_property_find(root, "blob",
						 TB_PROPERTY_TYPE_DATA));

	p = tb_property_find(root, "name", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NOT_NULL(test, p);
	tb_property_remove(p);
	KUNIT_EXPECT_NULL(test, tb_property_find(root, "name",
						 TB_PROPERTY_TYPE_TEXT));

	/* Removing a directory property must leave caller-owned child intact. */
	p = tb_property_find(root, "sub", TB_PROPERTY_TYPE_DIRECTORY);
	KUNIT_ASSERT_NOT_NULL(test, p);
	tb_property_remove(p);
	KUNIT_EXPECT_NULL(test, tb_property_find(root, "sub",
						 TB_PROPERTY_TYPE_DIRECTORY));

	p = tb_property_find(child, "id", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 7U);

	tb_property_free_dir(child);
	tb_property_free_dir(root);
}

static void tb_property_test_merge_null_uuids(struct kunit *test)
{
	struct tb_property_dir *root1, *root2, *sub;
	struct tb_property *p;
	uuid_t uuid;

	root1 = tb_property_create_dir(NULL);
	root2 = tb_property_create_dir(NULL);
	uuid_gen(&uuid);
	sub = tb_property_create_dir(&uuid);
	KUNIT_ASSERT_NOT_NULL(test, root1);
	KUNIT_ASSERT_NOT_NULL(test, root2);
	KUNIT_ASSERT_NOT_NULL(test, sub);

	KUNIT_ASSERT_EQ(test, tb_property_add_immediate(root1, "k1", 1), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_immediate(root2, "k1", 2), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_immediate(root2, "k2", 3), 0);

	/* NULL pointers and mismatched NULL vs non-NULL UUIDs must fail. */
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(NULL, root1, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(root1, NULL, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(NULL, NULL, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(root1, sub, true), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(sub, root1, true), -EINVAL);

	/* Two root directories (both uuid == NULL) merge cleanly. */
	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(root1, root2, false), 0);
	p = tb_property_find(root1, "k1", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 1U);
	p = tb_property_find(root1, "k2", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 3U);

	KUNIT_EXPECT_EQ(test, tb_property_merge_dir(root1, root2, true), 0);
	p = tb_property_find(root1, "k1", TB_PROPERTY_TYPE_VALUE);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->value.immediate, 2U);

	tb_property_free_dir(sub);
	tb_property_free_dir(root2);
	tb_property_free_dir(root1);
}

static void tb_property_test_add_validation_and_bounds(struct kunit *test)
{
	static const u8 sample[5] = { 1, 2, 3, 4, 5 };
	struct tb_property_dir *root, *parsed;
	struct tb_property *p;
	char *oversized;
	ssize_t len;
	u32 *block;

	root = tb_property_create_dir(NULL);
	KUNIT_ASSERT_NOT_NULL(test, root);

	/* Reject NULL parent, NULL buffers, zero length, and overflowing sizes. */
	KUNIT_EXPECT_EQ(test, tb_property_add_immediate(NULL, "v", 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_dir(NULL, "d", root), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_dir(root, "d", NULL), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(NULL, "b", sample,
						   sizeof(sample)), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(root, "b", NULL, 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(root, "b", sample, 0), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(root, "b", sample, SIZE_MAX),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(root, "b", sample,
						   SIZE_MAX - 2), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_data(root, "b", sample,
						   TB_PROPERTY_MAX_DATA_SIZE + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_text(NULL, "t", "ok"), -EINVAL);
	KUNIT_EXPECT_EQ(test, tb_property_add_text(root, "t", NULL), -EINVAL);

	/* Oversized text (len == TB_PROPERTY_MAX_DATA_SIZE, no room for NUL). */
	oversized = kvmalloc(TB_PROPERTY_MAX_DATA_SIZE + 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, oversized);
	memset(oversized, 'a', TB_PROPERTY_MAX_DATA_SIZE);
	oversized[TB_PROPERTY_MAX_DATA_SIZE] = '\0';
	KUNIT_EXPECT_EQ(test, tb_property_add_text(root, "t", oversized), -EINVAL);
	kvfree(oversized);

	/* Valid data and empty/non-empty text round-trip through format/parse. */
	KUNIT_ASSERT_EQ(test, tb_property_add_data(root, "b", sample,
						   sizeof(sample)), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_text(root, "empty", ""), 0);
	KUNIT_ASSERT_EQ(test, tb_property_add_text(root, "msg", "usb4"), 0);

	len = tb_property_format_dir(root, NULL, 0);
	KUNIT_ASSERT_GT(test, len, 0);
	block = kunit_kcalloc(test, len, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, block);
	KUNIT_ASSERT_EQ(test, tb_property_format_dir(root, block, len), 0);

	parsed = tb_property_parse_dir(block, len);
	KUNIT_ASSERT_NOT_NULL(test, parsed);
	p = tb_property_find(parsed, "b", TB_PROPERTY_TYPE_DATA);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_EQ(test, p->length, (size_t)2);
	KUNIT_EXPECT_EQ(test, memcmp(p->value.data, sample, sizeof(sample)), 0);
	p = tb_property_find(parsed, "empty", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_STREQ(test, p->value.text, "");
	p = tb_property_find(parsed, "msg", TB_PROPERTY_TYPE_TEXT);
	KUNIT_ASSERT_NOT_NULL(test, p);
	KUNIT_EXPECT_STREQ(test, p->value.text, "usb4");

	tb_property_free_dir(parsed);
	tb_property_free_dir(root);
}

static void tb_property_test_parse_null_and_overflow(struct kunit *test)
{
	struct tb_property_parse_ctx ctx = {
		.remaining_entries = 16,
		.remaining_dwords = 64,
	};
	u32 dummy[4] = {};

	KUNIT_EXPECT_NULL(test, tb_property_parse_dir(NULL, 16));
	KUNIT_EXPECT_NULL(test, tb_property_parse_dir(NULL, 0));

	/* Root content_offset(2) + content_len(SIZE_MAX - 1) wraps size_t. */
	KUNIT_EXPECT_NULL(test, __tb_property_parse_dir(dummy, SIZE_MAX, 0,
							SIZE_MAX - 1, true, 0,
							&ctx));

	/* Non-root dir_offset + dir_len wraps size_t. */
	KUNIT_EXPECT_NULL(test, __tb_property_parse_dir(dummy, SIZE_MAX,
							U32_MAX,
							SIZE_MAX - U32_MAX + 1,
							false, 1, &ctx));
}

static void tb_property_test_parse_dag_bomb(struct kunit *test)
{
	struct tb_property_entry *entries;
	struct tb_property_dir *dir;
	unsigned int lvl, i;
	u32 *block;

	/*
	 * 9-level 13-way aliased directory DAG (498 dwords): without a global
	 * entry/dword budget this expands to 13^8 directories and ~10^10
	 * allocations.
	 */
	block = kunit_kcalloc(test, 498, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, block);
	block[0] = TB_PROPERTY_ROOTDIR_MAGIC;
	block[1] = 13 * 4;
	entries = (struct tb_property_entry *)&block[2];
	for (i = 0; i < 13; i++) {
		entries[i].key_hi = cpu_to_be32(0x64303030 + i);
		entries[i].length = 56;
		entries[i].type = TB_PROPERTY_TYPE_DIRECTORY;
		entries[i].value = 54;
	}
	for (lvl = 1; lvl <= 7; lvl++) {
		unsigned int off = 54 + (lvl - 1) * 56;
		unsigned int next_off = off + 56;
		unsigned int next_len = (lvl == 7) ? 52 : 56;

		entries = (struct tb_property_entry *)&block[off + 4];
		for (i = 0; i < 13; i++) {
			entries[i].key_hi = cpu_to_be32(0x64313030 + i);
			entries[i].length = next_len;
			entries[i].type = TB_PROPERTY_TYPE_DIRECTORY;
			entries[i].value = next_off;
		}
	}
	entries = (struct tb_property_entry *)&block[446 + 4];
	for (i = 0; i < 12; i++) {
		entries[i].key_hi = cpu_to_be32(0x62303030 + i);
		entries[i].length = 498;
		entries[i].type = TB_PROPERTY_TYPE_DATA;
		entries[i].value = 0;
	}

	dir = tb_property_parse_dir(block, 498);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);

	/* Single-level aliased DATA amplification exceeding 2x block_len dwords. */
	memset(block, 0, 498 * sizeof(u32));
	block[0] = TB_PROPERTY_ROOTDIR_MAGIC;
	block[1] = 10 * 4;
	entries = (struct tb_property_entry *)&block[2];
	for (i = 0; i < 10; i++) {
		entries[i].key_hi = cpu_to_be32(0x61303030 + i);
		entries[i].length = 42;
		entries[i].type = TB_PROPERTY_TYPE_DATA;
		entries[i].value = 0;
	}
	dir = tb_property_parse_dir(block, 42);
	KUNIT_EXPECT_NULL(test, dir);
	tb_property_free_dir(dir);

	/* Valid tightly-packed nested directory tree must still parse cleanly. */
	memset(block, 0, 32 * sizeof(u32));
	block[0] = TB_PROPERTY_ROOTDIR_MAGIC;
	block[1] = 4; /* 1 root entry */
	entries = (struct tb_property_entry *)&block[2];
	entries[0].key_hi = cpu_to_be32(0x73756230); /* "sub0" */
	entries[0].length = 12; /* 4-dword UUID + 2 entries */
	entries[0].type = TB_PROPERTY_TYPE_DIRECTORY;
	entries[0].value = 6;
	entries = (struct tb_property_entry *)&block[6 + 4];
	entries[0].key_hi = cpu_to_be32(0x76616c30); /* "val0" */
	entries[0].length = 1;
	entries[0].type = TB_PROPERTY_TYPE_VALUE;
	entries[0].value = 42;
	entries[1].key_hi = cpu_to_be32(0x74787430); /* "txt0" */
	entries[1].length = 2;
	entries[1].type = TB_PROPERTY_TYPE_TEXT;
	entries[1].value = 18;
	block[18] = cpu_to_be32(0x74657374); /* "test" */
	dir = tb_property_parse_dir(block, 20);
	KUNIT_ASSERT_NOT_NULL(test, dir);
	tb_property_free_dir(dir);
}

static struct kunit_case tb_property_test_cases[] = {
	KUNIT_CASE(tb_property_test_remove_payload_and_dir_ownership),
	KUNIT_CASE(tb_property_test_merge_null_uuids),
	KUNIT_CASE(tb_property_test_add_validation_and_bounds),
	KUNIT_CASE(tb_property_test_parse_null_and_overflow),
	KUNIT_CASE(tb_property_test_parse_dag_bomb),
	{}
};

static struct kunit_suite tb_property_test_suite = {
	.name = "thunderbolt_property",
	.test_cases = tb_property_test_cases,
};

kunit_test_suite(tb_property_test_suite);
#endif /* IS_ENABLED(CONFIG_USB4_KUNIT_TEST) */
