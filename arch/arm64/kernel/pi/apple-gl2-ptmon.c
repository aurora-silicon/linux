// SPDX-License-Identifier: GPL-2.0-only
/*
 * Early PI page-table override probe for Apple GL2 page-table monitor full mode.
 */

#include <linux/ctype.h>
#include <linux/init.h>
#include <linux/libfdt.h>
#include <linux/linkage.h>
#include <linux/string.h>

#include <asm/pgtable-types.h>

#include "pi.h"

#ifdef CONFIG_ARM64_APPLE_GL2_PTMON_DEBUG
static __init bool cmdline_has_token(const char *cmdline, const char *tok)
{
	size_t tlen = strlen(tok);
	const char *p = cmdline;

	if (!p || !tlen)
		return false;

	while (*p) {
		p = skip_spaces(p);
		if (!*p)
			break;
		if (!strncmp(p, tok, tlen) &&
		    (!p[tlen] || isspace(p[tlen])))
			return true;
		while (*p && !isspace(*p))
			p++;
	}
	return false;
}

static __init bool apple_gl2_ptmon_disabled_in_cmdline(const void *fdt,
						       int chosen)
{
	static const char bootargs[] __initconst = "bootargs";
	static const char cmdline_builtin[] __initconst = CONFIG_CMDLINE;
	static const char opt_off[] __initconst = "apple_gl2_ptmon=off";
	static const char opt_zero[] __initconst = "apple_gl2_ptmon=0";
	static const char opt_no[] __initconst = "apple_gl2_ptmon=no";
	static const char opt_false[] __initconst = "apple_gl2_ptmon=false";
	const char *prop = NULL;
	const char *str;

	if (chosen >= 0) {
		prop = fdt_getprop(fdt, chosen, bootargs, NULL);
		if (prop && !strlen(prop))
			prop = NULL;
	}

	str = (IS_ENABLED(CONFIG_CMDLINE_FORCE) || !prop) ? cmdline_builtin : prop;
	return cmdline_has_token(str, opt_off) ||
	       cmdline_has_token(str, opt_zero) ||
	       cmdline_has_token(str, opt_no) ||
	       cmdline_has_token(str, opt_false);
}
#else
static __init bool apple_gl2_ptmon_disabled_in_cmdline(const void *fdt,
						       int chosen)
{
	return false;
}
#endif

/*
 * When Aura Stage 2 enables the resident GL2 monitor in full page-table
 * mediation mode, request page-granular tables (no table attributes, no
 * contiguous hints, no PMD/PUD blocks), page-sized PGDs, and a dedicated
 * PMD-aligned VA window for the monitor carveout before map_kernel() and
 * paging_init() run.
 */
const char * __init pi_platform_pgtable_overrides(const void *fdt, int chosen)
{
	static const char path[] __initconst = "/firmware/gl2-ptmon";
	static const char compat[] __initconst = "aurora,gl2-ptmon-v2";
	static const char status_prop[] __initconst = "status";
	static const char status_okay[] __initconst = "okay";
	static const char status_ok[] __initconst = "ok";
	static const char mode_prop[] __initconst = "aurora,mode";
	static const char mode_full[] __initconst = "full";
	static const char ptmon_full[] __initconst =
		"arm64_sw.notblattr=1 arm64_sw.nocontpte=1 "
		"arm64_sw.nopmdblk=1 arm64_sw.nopudblk=1 "
		"arm64_sw.pgszpgd=1 arm64_sw.rsvva=1";
	const char *val;
	int node, len;

	if (apple_gl2_ptmon_disabled_in_cmdline(fdt, chosen))
		return NULL;

	node = fdt_path_offset(fdt, path);
	if (node < 0 || fdt_node_check_compatible(fdt, node, compat))
		return NULL;

	val = fdt_getprop(fdt, node, status_prop, &len);
	if (val && len > 0 &&
	    strcmp(val, status_okay) && strcmp(val, status_ok))
		return NULL;

	val = fdt_getprop(fdt, node, mode_prop, &len);
	if (val && len > 0 && !strcmp(val, mode_full))
		return ptmon_full;

	return NULL;
}
