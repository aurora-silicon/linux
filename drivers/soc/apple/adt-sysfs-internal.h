/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _APPLE_ADT_SYSFS_INTERNAL_H
#define _APPLE_ADT_SYSFS_INTERNAL_H

#include <linux/sizes.h>
#include <linux/types.h>

#define APPLE_ADT_MAX_SIZE	SZ_16M
#define APPLE_ADT_HEADER_SIZE	8U
#define APPLE_ADT_PROP_HDR_SIZE	36U
#define APPLE_ADT_MAX_PROPS	4096U
#define APPLE_ADT_MAX_CHILDREN	4096U

bool apple_adt_size_valid(u64 size);
bool apple_adt_header_valid(const void *buf, size_t size);

#endif
