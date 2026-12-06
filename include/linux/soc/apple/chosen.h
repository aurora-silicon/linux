/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
#ifndef _LINUX_SOC_APPLE_CHOSEN_H
#define _LINUX_SOC_APPLE_CHOSEN_H

#include <linux/kernel.h>
#include <linux/of.h>

/*
 * The boot loader (aura) passes its settings and facts in /chosen as
 * properties and nodes named aurora,<key>. Readers look up <key> here and
 * get the aurora, name first.
 *
 * LEGACY-ASAHI(2027-02-28): aura builds before the rename write only
 * asahi,<key>; the lookups fall back to that name. Drop the fallback once
 * every supported aura writes the aurora, names.
 */
#define AURORA_CHOSEN_NAME_MAX	64

static inline struct property *
aurora_chosen_find_property(const struct device_node *np, const char *key,
			    int *lenp)
{
	static const char *const prefixes[] = { "aurora,", "asahi," };
	char name[AURORA_CHOSEN_NAME_MAX];
	struct property *prop;
	unsigned int i;

	if (!np)
		return NULL;
	for (i = 0; i < ARRAY_SIZE(prefixes); i++) {
		if (snprintf(name, sizeof(name), "%s%s", prefixes[i], key) >=
		    sizeof(name))
			return NULL;
		prop = of_find_property(np, name, lenp);
		if (prop)
			return prop;
	}
	return NULL;
}

static inline const void *aurora_chosen_get_property(const struct device_node *np,
						     const char *key, int *lenp)
{
	struct property *prop = aurora_chosen_find_property(np, key, lenp);

	return prop ? prop->value : NULL;
}

static inline int aurora_chosen_read_string(const struct device_node *np,
					    const char *key, const char **out)
{
	struct property *prop = aurora_chosen_find_property(np, key, NULL);

	return prop ? of_property_read_string(np, prop->name, out) : -EINVAL;
}

/* The /chosen/aurora,<key> node, else /chosen/asahi,<key>; of_node_put() it. */
static inline struct device_node *aurora_chosen_find_node(const char *key)
{
	static const char *const prefixes[] = { "aurora,", "asahi," };
	char path[sizeof("/chosen/") + AURORA_CHOSEN_NAME_MAX];
	struct device_node *np;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(prefixes); i++) {
		if (snprintf(path, sizeof(path), "/chosen/%s%s", prefixes[i], key) >=
		    sizeof(path))
			return NULL;
		np = of_find_node_by_path(path);
		if (np)
			return np;
	}
	return NULL;
}

#endif /* _LINUX_SOC_APPLE_CHOSEN_H */
