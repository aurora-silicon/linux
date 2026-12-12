// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Raw IOMFB properties shared by the 14.7 and 26.6 DCPLink clients.
 *
 * Copyright The Asahi Linux Contributors
 * Based on the M3 Pro DCP lab client by Eryk Wieliczko.
 */

#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "dcp-link.h"
#include "iomfb-properties.h"

#define D(n) APPLE_DCP_LINK_TAG('D', n)

const struct iomfb_property_limits iomfb_panel_limits = {
	.max_size = SZ_1M,
	.max_bytes = SZ_8M,
};

struct iomfb_raw_property *iomfb_property_find(struct iomfb_properties *props,
					       u32 service, const char *key)
{
	unsigned int i;

	for (i = 0; i < props->count; i++) {
		struct iomfb_raw_property *p = &props->raw[i];

		if (p->service == service && !strcmp(p->key, key))
			return p;
	}
	return NULL;
}

/* D107 removes a display description from service zero. */
void iomfb_property_remove(struct iomfb_properties *props, const char *key)
{
	struct iomfb_raw_property *p = iomfb_property_find(props, 0, key);

	if (!p)
		return;
	props->bytes -= p->size;
	kvfree(p->data);
	*p = props->raw[--props->count];
	memset(&props->raw[props->count], 0, sizeof(*p));
}

/* D400 has a 76-byte request and a zeroed 0xc04-byte reply. */
int iomfb_property_read(struct iomfb_properties *props, const u8 *in, u8 *out)
{
	struct iomfb_raw_property *p;
	u32 count = get_unaligned_le32(in + 68);

	if (count > 0xc00 || (in[72] & 1) || !memchr(in + 4, 0, 64))
		return -EINVAL;
	p = iomfb_property_find(props, get_unaligned_le32(in), in + 4);
	if (!p)
		return 0;
	if (p->size > count)
		return -ENOSPC;
	memcpy(out, p->data, p->size);
	put_unaligned_le32(p->size, out + 0xc00);
	return 0;
}

static int iomfb_property_store(struct iomfb_properties *props,
				const struct iomfb_property_limits *limits,
				u32 service, const u8 *key, const void *data, u32 size)
{
	struct iomfb_raw_property *p;
	void *copy;
	u32 bytes;

	if (!memchr(key, 0, 64) || size > limits->max_size)
		return -EINVAL;
	p = iomfb_property_find(props, service, key);
	if (!p && props->count == ARRAY_SIZE(props->raw))
		return -ENOSPC;
	bytes = props->bytes - (p ? p->size : 0) + size;
	if (bytes > limits->max_bytes)
		return -ENOSPC;

	/* Keep the previous value and accounting intact on allocation failure. */
	copy = kvmemdup(data, size ?: 1, GFP_KERNEL);
	if (!copy)
		return -ENOMEM;
	if (!p) {
		p = &props->raw[props->count++];
		p->service = service;
		strscpy(p->key, key, sizeof(p->key));
	}
	kvfree(p->data);
	p->data = copy;
	p->size = size;
	props->bytes = bytes;
	return 0;
}

void iomfb_property_discard_chunk(struct iomfb_properties *props)
{
	kvfree(props->chunk);
	props->chunk = NULL;
}

static int iomfb_property_begin(struct iomfb_properties *props, u32 count, u32 limit)
{
	/* The announced count includes one byte that is never sent. */
	if (props->chunk || !count || count > limit + 1)
		return -EINVAL;
	props->chunk_size = count - 1;
	props->chunk_offset = 0;
	props->chunk = kvzalloc(max_t(u32, 1, props->chunk_size), GFP_KERNEL);
	return props->chunk ? 0 : -ENOMEM;
}

static int iomfb_property_append(struct iomfb_properties *props, const u8 *in)
{
	u32 offset = get_unaligned_le32(in + SZ_4K);
	u32 count = get_unaligned_le32(in + SZ_4K + 4);

	if (!props->chunk || offset != props->chunk_offset || count > SZ_4K ||
	    offset > props->chunk_size || count > props->chunk_size - offset)
		return -EINVAL;
	memcpy(props->chunk + offset, in, count);
	props->chunk_offset += count;
	return 0;
}

/*
 * Decode writes with a four-byte boolean reply. Return -ENOENT for other
 * callbacks and unknown shapes so each client keeps its fallback policy.
 * Only a committed service-zero value can publish a display description.
 * The returned key is borrowed from the request for this callback.
 */
int iomfb_property_write(struct iomfb_properties *props, const struct iomfb_property_limits *limits,
			 u32 tag, const u8 *in, u32 size, const char **published)
{
	const void *data;
	u32 service = 0, count;
	int ret;

	*published = NULL;
	if (tag == D(127) && size == 4)
		return iomfb_property_begin(props, get_unaligned_le32(in), limits->max_size);
	if (tag == D(128) && size == 0x1008)
		return iomfb_property_append(props, in);

	if (tag == D(129) && size == 64) {
		if (!props->chunk || props->chunk_offset != props->chunk_size)
			return -EINVAL;
		data = props->chunk;
		count = props->chunk_size;
	} else if (tag == D(567) && size == 128) {
		data = in + 64;
		count = strnlen(data, 64);
	} else if ((tag == D(413) && size == 4168) ||
		   ((tag == D(552) || tag == D(561)) && size == 4164)) {
		if (tag == D(413)) {
			service = get_unaligned_le32(in);
			in += 4;
		}
		if (in[4160] & 1)
			return 0;
		data = in + 64;
		count = SZ_4K;
	} else {
		return -ENOENT;
	}

	ret = iomfb_property_store(props, limits, service, in, data, count);
	if (ret)
		return ret;
	if (tag == D(129))
		iomfb_property_discard_chunk(props);
	if (!service)
		*published = in;
	return 0;
}
