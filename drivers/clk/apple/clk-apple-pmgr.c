// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Common Clock Framework provider for Apple Silicon PMGR peripheral clocks
 * (apple,pmgr-clocks, M1-M5).
 *
 * Peripheral clock selectors live in the Apple Device Tree (ADT) namespace
 * handed over by iBoot/m1n1/aura:
 *   - Selector 4 is the 24 MHz reference oscillator (CLK_FIXED).
 *   - Selectors >= 256 (0x100) index /arm-io/clock-frequencies[id - 256],
 *     optionally paired with /arm-io/clock-frequencies-regs and
 *     /arm-io/clock-frequencies-nclk.
 *   - Dual-die platforms scope selectors either with one provider per die
 *     referenced via apple,pmgr (T6002) or with a die index in bits [31:28]
 *     of the clock specifier (T6032).
 *
 * PMGR clock muxes and PLLs are shared with firmware (iBoot, PMP, DCP, SEP)
 * and system sleep sequencing, while per-device clock/power gating is owned
 * by apple,pmgr-pwrstate. This provider therefore keeps all clocks
 * non-destructive and CLK_IGNORE_UNUSED, exposing live hardware CLK_CFG and
 * NCO readback on verified direct-MMIO M1 generations and ADT-driven rates
 * across all M1-M5 generations without unsafe EL1 register writes.
 */

#include <kunit/visibility.h>
#include <linux/align.h>
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/clk-provider.h>
#include <linux/ctype.h>
#include <linux/debugfs.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "clk-apple-pmgr.h"

struct apple_pmgr_clk_soc_data {
	bool has_mmio_readback;
	bool multi_die_specifier;
	u8 min_dies;
};

struct apple_pmgr_adt_node {
	const u8 *props;
	u32 nprops;
	u32 nchildren;
	size_t children;
};

static int adt_parse_node(const u8 *buf, size_t size, size_t pos,
			  struct apple_pmgr_adt_node *node)
{
	u32 i;

	if (pos > size || size - pos < APPLE_PMGR_ADT_HDR_SIZE)
		return -EINVAL;

	node->nprops = get_unaligned_le32(buf + pos);
	node->nchildren = get_unaligned_le32(buf + pos + sizeof(u32));
	if (node->nprops > APPLE_PMGR_ADT_MAX_PROPS ||
	    node->nchildren > APPLE_PMGR_ADT_MAX_CHILDREN)
		return -E2BIG;

	pos += APPLE_PMGR_ADT_HDR_SIZE;
	node->props = buf + pos;

	for (i = 0; i < node->nprops; i++) {
		u32 raw_len;
		size_t padded;

		if (size - pos < APPLE_PMGR_ADT_PROP_HDR_SIZE)
			return -EINVAL;
		raw_len = get_unaligned_le32(buf + pos + APPLE_PMGR_ADT_PROP_NAME_SIZE) &
			  APPLE_PMGR_ADT_PROP_SIZE_MASK;
		pos += APPLE_PMGR_ADT_PROP_HDR_SIZE;
		if (raw_len > size - pos)
			return -EINVAL;
		padded = ALIGN((size_t)raw_len, APPLE_PMGR_ADT_ALIGN);
		if (padded > size - pos)
			return -EINVAL;
		pos += padded;
	}

	node->children = pos;
	return 0;
}

static const u8 *adt_get_prop(const struct apple_pmgr_adt_node *node,
			      const char *name, u32 *out_len)
{
	const u8 *p = node->props;
	u32 i;

	for (i = 0; i < node->nprops; i++) {
		u32 len = get_unaligned_le32(p + APPLE_PMGR_ADT_PROP_NAME_SIZE) &
			  APPLE_PMGR_ADT_PROP_SIZE_MASK;

		if (!strncmp((const char *)p, name, APPLE_PMGR_ADT_PROP_NAME_SIZE)) {
			*out_len = len;
			return p + APPLE_PMGR_ADT_PROP_HDR_SIZE;
		}
		p += APPLE_PMGR_ADT_PROP_HDR_SIZE +
		     ALIGN((size_t)len, APPLE_PMGR_ADT_ALIGN);
	}

	return NULL;
}

static int adt_get_u32(const struct apple_pmgr_adt_node *node,
		       const char *name, u32 *val)
{
	const u8 *p;
	u32 len;

	p = adt_get_prop(node, name, &len);
	if (!p)
		return -ENOENT;
	if (len != sizeof(u32))
		return -EINVAL;
	*val = get_unaligned_le32(p);
	return 0;
}

static int adt_skip_subtree(const u8 *buf, size_t size, size_t *pos)
{
	u32 pending[APPLE_PMGR_ADT_MAX_DEPTH];
	unsigned int depth = 0;

	pending[0] = 1;
	for (;;) {
		struct apple_pmgr_adt_node node;
		int ret;

		if (!pending[depth]) {
			if (!depth)
				return 0;
			depth--;
			continue;
		}
		pending[depth]--;

		ret = adt_parse_node(buf, size, *pos, &node);
		if (ret)
			return ret;
		*pos = node.children;

		if (node.nchildren) {
			if (depth + 1 >= APPLE_PMGR_ADT_MAX_DEPTH)
				return -E2BIG;
			pending[++depth] = node.nchildren;
		}
	}
}

static bool adt_name_is(const struct apple_pmgr_adt_node *node, const char *want)
{
	const u8 *v;
	u32 len;
	size_t wlen = strlen(want);

	v = adt_get_prop(node, "name", &len);
	if (!v || len < wlen + 1)
		return false;

	return !memcmp(v, want, wlen) && v[wlen] == '\0';
}

static int adt_find_child(const u8 *buf, size_t size,
			  const struct apple_pmgr_adt_node *parent,
			  const char *name, struct apple_pmgr_adt_node *child)
{
	size_t pos = parent->children;
	u32 i;

	for (i = 0; i < parent->nchildren; i++) {
		int ret;

		ret = adt_parse_node(buf, size, pos, child);
		if (ret)
			return ret;
		if (adt_name_is(child, name))
			return 0;
		ret = adt_skip_subtree(buf, size, &pos);
		if (ret)
			return ret;
	}

	return -ENOENT;
}

static u64 adt_read_cells(const u8 *p, u32 cells)
{
	return cells == 2 ? get_unaligned_le64(p) : get_unaligned_le32(p);
}

static u64 adt_translate_addr(const u8 *ranges, u32 ranges_len,
			      u32 ac, u32 pac, u32 sc, u64 addr, u64 sz)
{
	size_t stride = sizeof(u32) * (ac + pac + sc);
	size_t off;
	u64 end;

	if (!ranges || !stride || check_add_overflow(addr, sz, &end))
		return addr;

	for (off = 0; off + stride <= ranges_len; off += stride) {
		u64 child = adt_read_cells(ranges + off, ac);
		u64 parent = adt_read_cells(ranges + off + sizeof(u32) * ac, pac);
		u64 csize = adt_read_cells(ranges + off + sizeof(u32) * (ac + pac), sc);
		u64 cend, pbase;

		if (check_add_overflow(child, csize, &cend))
			continue;
		if (addr >= child && end <= cend) {
			if (!check_add_overflow(addr - child, parent, &pbase))
				return pbase;
		}
	}

	return addr;
}

void apple_pmgr_clk_sanitize_hint(char *dst, size_t dst_size,
				  const char *src, size_t src_len)
{
	size_t i, out = 0;

	if (!dst || !dst_size)
		return;

	for (i = 0; i < src_len && src[i] && out + 1 < dst_size; i++) {
		unsigned char c = src[i];

		if (isalnum(c) || c == '_' || c == '-')
			dst[out++] = c;
		else
			dst[out++] = '_';
	}
	dst[out] = '\0';
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_sanitize_hint);

void apple_pmgr_clk_free_adt(struct apple_pmgr_clk_adt *adt)
{
	if (!adt)
		return;

	kfree(adt->freqs);
	kfree(adt->regs);
	kfree(adt->nclk);
	kfree(adt->hints);
	memset(adt, 0, sizeof(*adt));
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_free_adt);

static int adt_parse_pmgr_node(const struct apple_pmgr_adt_node *pmgr,
			       const u8 *ranges, u32 ranges_len,
			       u32 ac, u32 pac, u32 sc,
			       struct apple_pmgr_clk_adt *out)
{
	const u8 *prop;
	u32 len;

	prop = adt_get_prop(pmgr, "die-stride", &len);
	if (prop) {
		u64 stride;

		if (len != sizeof(u64))
			return -EINVAL;
		stride = get_unaligned_le64(prop);
		if (!stride)
			return -EINVAL;
		out->die_stride = stride;
	}

	out->num_apertures = 0;
	prop = adt_get_prop(pmgr, "reg", &len);
	if (prop && len) {
		size_t stride = sizeof(u32) * (ac + sc);
		size_t off;

		if (len % stride)
			return -EINVAL;

		for (off = 0;
		     off < len && out->num_apertures < APPLE_PMGR_CLK_MAX_APERTURES;
		     off += stride) {
			u64 local = adt_read_cells(prop + off, ac);
			u64 sz = adt_read_cells(prop + off + sizeof(u32) * ac, sc);
			u64 phys, end;

			if (!sz)
				continue;
			phys = adt_translate_addr(ranges, ranges_len,
						  ac, pac, sc, local, sz);
			if (check_add_overflow(phys, sz, &end))
				continue;
			out->apertures[out->num_apertures].start = phys;
			out->apertures[out->num_apertures].size = sz;
			out->num_apertures++;
		}
	}

	return 0;
}

static void adt_scan_child_clocks(const struct apple_pmgr_adt_node *child,
				  struct apple_pmgr_clk_adt *out)
{
	const u8 *name, *ids;
	u32 name_len = 0, ids_len, i;

	ids = adt_get_prop(child, "clock-ids", &ids_len);
	if (!ids || !ids_len || (ids_len % sizeof(u32)))
		return;

	name = adt_get_prop(child, "name", &name_len);

	for (i = 0; i < ids_len / sizeof(u32); i++) {
		u32 cid = get_unaligned_le32(ids + i * sizeof(u32));
		u32 die = FIELD_GET(APPLE_PMGR_CLK_DIE_MASK, cid);
		u32 local_id = FIELD_GET(APPLE_PMGR_CLK_ID_MASK, cid);
		bool valid_local;
		u32 idx;

		valid_local = local_id == APPLE_PMGR_CLK_REF_ID ||
			      (local_id >= APPLE_PMGR_CLK_TABLE_BASE &&
			       local_id - APPLE_PMGR_CLK_TABLE_BASE < out->num_clks);
		if (!valid_local)
			continue;

		out->die_count = max_t(u32, out->die_count,
				       min_t(u32, die + 1, APPLE_PMGR_CLK_MAX_DIES));

		if (!out->num_clks || !out->hints || !name || !name_len ||
		    local_id < APPLE_PMGR_CLK_TABLE_BASE)
			continue;

		idx = local_id - APPLE_PMGR_CLK_TABLE_BASE;
		if (idx >= out->num_clks || out->hints[idx][0])
			continue;

		apple_pmgr_clk_sanitize_hint(out->hints[idx],
					     sizeof(out->hints[idx]),
					     (const char *)name, name_len);
	}
}

int apple_pmgr_clk_parse_adt(const void *adt, size_t size,
			     struct apple_pmgr_clk_adt *out)
{
	struct apple_pmgr_adt_node root, armio, child;
	const u8 *buf = adt;
	const u8 *prop, *ranges;
	u32 len, ranges_len = 0;
	u32 pac = 2, ac = 2, sc = 2, die_count = 1;
	bool found_primary_pmgr = false;
	size_t pos;
	u32 i;
	int ret;

	if (!adt || !out ||
	    size < APPLE_PMGR_ADT_HDR_SIZE || size > APPLE_PMGR_ADT_MAX_SIZE)
		return -EINVAL;

	memset(out, 0, sizeof(*out));
	out->die_count = 1;
	out->die_stride = APPLE_PMGR_CLK_DEFAULT_STRIDE;

	ret = adt_parse_node(buf, size, 0, &root);
	if (ret)
		return ret;

	ret = adt_get_u32(&root, "#address-cells", &pac);
	if (ret == -EINVAL || (ret == 0 && (pac < 1 || pac > 2)))
		return -EINVAL;

	ret = adt_find_child(buf, size, &root, "arm-io", &armio);
	if (ret)
		return ret;

	ret = adt_get_u32(&armio, "#address-cells", &ac);
	if (ret == -EINVAL || (ret == 0 && (ac < 1 || ac > 2)))
		return -EINVAL;
	ret = adt_get_u32(&armio, "#size-cells", &sc);
	if (ret == -EINVAL || (ret == 0 && (sc < 1 || sc > 2)))
		return -EINVAL;

	ret = adt_get_u32(&armio, "die-count", &die_count);
	if (ret == -EINVAL)
		return -EINVAL;
	if (ret == 0) {
		if (!die_count || die_count > APPLE_PMGR_CLK_MAX_DIES)
			return -EINVAL;
		out->die_count = die_count;
	}

	ranges = adt_get_prop(&armio, "ranges", &ranges_len);

	prop = adt_get_prop(&armio, "clock-frequencies", &len);
	if (prop && len) {
		unsigned int count;

		if (len % sizeof(u32))
			return -EINVAL;
		count = len / sizeof(u32);
		if (count > APPLE_PMGR_CLK_MAX_TABLE)
			return -E2BIG;

		out->freqs = kcalloc(count, sizeof(*out->freqs), GFP_KERNEL);
		out->hints = kcalloc(count, sizeof(*out->hints), GFP_KERNEL);
		if (!out->freqs || !out->hints) {
			ret = -ENOMEM;
			goto err_free;
		}
		for (i = 0; i < count; i++)
			out->freqs[i] = get_unaligned_le32(prop + i * sizeof(u32));
		out->num_clks = count;
	}

	prop = adt_get_prop(&armio, "clock-frequencies-regs", &len);
	if (prop && len) {
		if (!out->num_clks || len != out->num_clks * sizeof(u64)) {
			ret = -EINVAL;
			goto err_free;
		}
		out->regs = kcalloc(out->num_clks, sizeof(*out->regs), GFP_KERNEL);
		if (!out->regs) {
			ret = -ENOMEM;
			goto err_free;
		}
		for (i = 0; i < out->num_clks; i++)
			out->regs[i] = get_unaligned_le64(prop + i * sizeof(u64));
	}

	prop = adt_get_prop(&armio, "clock-frequencies-nclk", &len);
	if (prop && len) {
		if (!out->num_clks || len != out->num_clks * sizeof(u32)) {
			ret = -EINVAL;
			goto err_free;
		}
		out->nclk = kcalloc(out->num_clks, sizeof(*out->nclk), GFP_KERNEL);
		if (!out->nclk) {
			ret = -ENOMEM;
			goto err_free;
		}
		for (i = 0; i < out->num_clks; i++)
			out->nclk[i] = get_unaligned_le32(prop + i * sizeof(u32));
	}

	pos = armio.children;
	for (i = 0; i < armio.nchildren; i++) {
		bool is_pmgr, is_pmgr_child;

		ret = adt_parse_node(buf, size, pos, &child);
		if (ret)
			goto err_free;

		is_pmgr = adt_name_is(&child, "pmgr");
		is_pmgr_child = adt_name_is(&child, "pmgr-child");
		if (is_pmgr || (is_pmgr_child && !found_primary_pmgr)) {
			ret = adt_parse_pmgr_node(&child, ranges, ranges_len,
						  ac, pac, sc, out);
			if (ret)
				goto err_free;
			if (is_pmgr)
				found_primary_pmgr = true;
		} else {
			adt_scan_child_clocks(&child, out);
		}

		ret = adt_skip_subtree(buf, size, &pos);
		if (ret)
			goto err_free;
	}

	return 0;

err_free:
	apple_pmgr_clk_free_adt(out);
	return ret;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_parse_adt);

int apple_pmgr_clk_resolve_provider_die(const struct apple_pmgr_clk_adt *adt,
					bool has_pmgr_phys, u64 pmgr_phys,
					u32 *out_die)
{
	u32 die;

	if (!out_die)
		return -EINVAL;

	*out_die = 0;
	if (!has_pmgr_phys)
		return 0;

	if (!adt) {
		u64 q = div64_u64(pmgr_phys, APPLE_PMGR_CLK_DEFAULT_STRIDE);

		if (q >= APPLE_PMGR_CLK_MAX_DIES)
			return -ERANGE;
		*out_die = (u32)q;
		return 0;
	}

	if (adt->die_count <= 1)
		return 0;

	if (!adt->die_stride)
		return -EINVAL;

	for (die = 0; die < adt->die_count; die++) {
		u64 offset;
		unsigned int i;

		if (check_mul_overflow((u64)die, adt->die_stride, &offset))
			break;

		for (i = 0; i < adt->num_apertures; i++) {
			u64 start, end;

			if (check_add_overflow(adt->apertures[i].start, offset, &start))
				continue;
			if (check_add_overflow(start, adt->apertures[i].size, &end))
				continue;
			if (pmgr_phys >= start && pmgr_phys < end) {
				*out_die = die;
				return 0;
			}
		}
	}

	if (!adt->num_apertures) {
		u64 q = div64_u64(pmgr_phys, adt->die_stride);

		if (q < adt->die_count) {
			*out_die = (u32)q;
			return 0;
		}
	}

	return -ERANGE;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_resolve_provider_die);

static bool addr_in_aperture(u64 addr, u64 span,
			     const struct apple_pmgr_clk_aperture *ap)
{
	u64 end, ap_end;

	if (check_add_overflow(addr, span, &end))
		return false;
	if (check_add_overflow(ap->start, ap->size, &ap_end))
		return false;

	return addr >= ap->start && end <= ap_end;
}

enum apple_pmgr_clk_kind
apple_pmgr_clk_classify(u32 adt_rate, u64 raw_reg, bool has_reg,
			const struct apple_pmgr_clk_aperture *aps,
			unsigned int num_aps,
			const struct apple_pmgr_clk_aperture *nco_wins,
			unsigned int num_nco, int *out_ap_idx)
{
	u64 addr;
	unsigned int i;

	if (out_ap_idx)
		*out_ap_idx = -1;

	if (!has_reg)
		return APPLE_PMGR_CLK_ADT_ONLY;

	addr = raw_reg & APPLE_PMGR_CLK_REG_ADDR_MASK;

	if (IS_ALIGNED(addr, sizeof(u32))) {
		bool is_nco = false;
		unsigned int j;

		for (j = 0; j < num_nco; j++) {
			if (addr_in_aperture(addr, APPLE_PMGR_NCO_REGSIZE,
					     &nco_wins[j]) &&
			    IS_ALIGNED(addr - nco_wins[j].start,
				       APPLE_PMGR_NCO_STRIDE)) {
				is_nco = true;
				break;
			}
		}

		for (i = 0; i < num_aps; i++) {
			u64 span = is_nco ? APPLE_PMGR_NCO_REGSIZE : sizeof(u32);

			if (!addr_in_aperture(addr, span, &aps[i]))
				continue;

			if (out_ap_idx)
				*out_ap_idx = i;
			return is_nco ? APPLE_PMGR_CLK_NCO : APPLE_PMGR_CLK_CLKCFG;
		}

		if (is_nco)
			return APPLE_PMGR_CLK_ADT_ONLY;
	}

	if (adt_rate && addr == adt_rate && addr < BIT_ULL(32))
		return APPLE_PMGR_CLK_FIXED;

	if (adt_rate && addr < APPLE_PMGR_CLK_PLL_MAX_INDEX)
		return APPLE_PMGR_CLK_PLL;

	return APPLE_PMGR_CLK_ADT_ONLY;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_classify);

void apple_pmgr_clk_nco_init_tbl(struct apple_pmgr_clk_nco_tbl *tbl)
{
	u32 state = APPLE_PMGR_NCO_LFSR_INIT;
	unsigned int i;

	memset(tbl, 0, sizeof(*tbl));
	for (i = APPLE_PMGR_NCO_LFSR_PERIOD; i > 0; i--) {
		if (state & 1)
			state = (state >> 1) ^ (APPLE_PMGR_NCO_LFSR_POLY >> 1);
		else
			state >>= 1;
		tbl->inv[state] = i;
	}
	tbl->inv[0] = 0;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_nco_init_tbl);

unsigned long apple_pmgr_clk_nco_calc_rate(const struct apple_pmgr_clk_nco_tbl *tbl,
					   unsigned long parent_rate,
					   u32 div_reg, u32 inc1, u32 inc2)
{
	unsigned int coarse, fine, div;
	u32 incbase;

	if (!tbl || !parent_rate || inc1 >= BIT(31) || inc2 < BIT(31))
		return 0;

	coarse = tbl->inv[FIELD_GET(APPLE_PMGR_NCO_DIV_COARSE, div_reg)] +
		 APPLE_PMGR_NCO_COARSE_OFF;
	fine = FIELD_GET(APPLE_PMGR_NCO_DIV_FINE, div_reg);
	div = coarse * 4 + fine;
	incbase = inc1 - inc2;

	return mul_u64_u64_div_u64(parent_rate, 2ULL * incbase,
				   (u64)div * incbase + inc1);
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_nco_calc_rate);

int apple_pmgr_clk_clkcfg_is_enabled_raw(void __iomem *reg)
{
	return !!(readl_relaxed(reg) & APPLE_PMGR_CLKCFG_ENABLE);
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_clkcfg_is_enabled_raw);

int apple_pmgr_clk_nco_is_enabled_raw(void __iomem *reg)
{
	return !!(readl_relaxed(reg + APPLE_PMGR_NCO_REG_CTRL) &
		  APPLE_PMGR_NCO_CTRL_ENABLE);
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_nco_is_enabled_raw);

static inline struct apple_pmgr_clk *to_apple_pmgr_clk(struct clk_hw *hw)
{
	return container_of(hw, struct apple_pmgr_clk, hw);
}

static unsigned long apple_pmgr_clk_recalc_rate(struct clk_hw *hw,
						unsigned long parent_rate)
{
	struct apple_pmgr_clk *clk = to_apple_pmgr_clk(hw);

	return clk->adt_rate;
}

static int apple_pmgr_clk_clkcfg_is_enabled(struct clk_hw *hw)
{
	struct apple_pmgr_clk *clk = to_apple_pmgr_clk(hw);

	return apple_pmgr_clk_clkcfg_is_enabled_raw(clk->reg);
}

static int apple_pmgr_clk_nco_is_enabled(struct clk_hw *hw)
{
	struct apple_pmgr_clk *clk = to_apple_pmgr_clk(hw);

	return apple_pmgr_clk_nco_is_enabled_raw(clk->reg);
}

static unsigned long apple_pmgr_clk_nco_recalc_rate(struct clk_hw *hw,
						    unsigned long parent_rate)
{
	struct apple_pmgr_clk *clk = to_apple_pmgr_clk(hw);
	u32 div_reg, inc1, inc2;

	div_reg = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_DIV);
	inc1 = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_INC1);
	inc2 = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_INC2);

	return apple_pmgr_clk_nco_calc_rate(clk->nco_tbl, clk->adt_rate,
					    div_reg, inc1, inc2);
}

#ifdef CONFIG_DEBUG_FS
static const char *apple_pmgr_clk_kind_name(enum apple_pmgr_clk_kind kind)
{
	switch (kind) {
	case APPLE_PMGR_CLK_FIXED:
		return "fixed";
	case APPLE_PMGR_CLK_PLL:
		return "pll";
	case APPLE_PMGR_CLK_CLKCFG:
		return "clkcfg";
	case APPLE_PMGR_CLK_NCO:
		return "nco";
	case APPLE_PMGR_CLK_ADT_ONLY:
		return "adt";
	}
	return "unknown";
}

static int apple_pmgr_clk_debug_show(struct seq_file *s, void *data)
{
	struct clk_hw *hw = s->private;
	struct apple_pmgr_clk *clk = to_apple_pmgr_clk(hw);

	seq_printf(s, "selector: %u (0x%x)\n", clk->selector, clk->selector);
	seq_printf(s, "die: %u\n", clk->die);
	seq_printf(s, "kind: %s\n", apple_pmgr_clk_kind_name(clk->kind));
	seq_printf(s, "nclk: %u\n", clk->nclk);
	seq_printf(s, "adt_rate_hz: %lu\n", clk->adt_rate);
	if (clk->reg_phys)
		seq_printf(s, "reg_phys: 0x%llx\n", clk->reg_phys);

	if (clk->reg && clk->kind == APPLE_PMGR_CLK_CLKCFG) {
		u32 val = readl_relaxed(clk->reg);

		seq_printf(s, "reg_val: 0x%08x (enable=%u busy=%u src_sel=%lu)\n",
			   val,
			   !!(val & APPLE_PMGR_CLKCFG_ENABLE),
			   !!(val & APPLE_PMGR_CLKCFG_BUSY),
			   (unsigned long)FIELD_GET(APPLE_PMGR_CLKCFG_SRC_SEL, val));
	} else if (clk->reg && clk->kind == APPLE_PMGR_CLK_NCO) {
		u32 ctrl = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_CTRL);
		u32 div_reg = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_DIV);
		u32 inc1 = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_INC1);
		u32 inc2 = readl_relaxed(clk->reg + APPLE_PMGR_NCO_REG_INC2);
		unsigned long rate = apple_pmgr_clk_nco_calc_rate(clk->nco_tbl,
								  clk->adt_rate,
								  div_reg, inc1, inc2);

		seq_printf(s, "nco_ctrl: 0x%08x (enable=%u)\n",
			   ctrl, !!(ctrl & APPLE_PMGR_NCO_CTRL_ENABLE));
		seq_printf(s, "nco_div: 0x%08x\n", div_reg);
		seq_printf(s, "nco_inc1: 0x%08x\n", inc1);
		seq_printf(s, "nco_inc2: 0x%08x\n", inc2);
		seq_printf(s, "live_rate_hz: %lu\n", rate);
	}

	return 0;
}
DEFINE_SHOW_ATTRIBUTE(apple_pmgr_clk_debug);

static void apple_pmgr_clk_debug_init(struct clk_hw *hw, struct dentry *dentry)
{
	debugfs_create_file("pmgr_info", 0444, dentry, hw,
			    &apple_pmgr_clk_debug_fops);
}
#endif

static const struct clk_ops apple_pmgr_clk_ro_ops = {
	.recalc_rate = apple_pmgr_clk_recalc_rate,
#ifdef CONFIG_DEBUG_FS
	.debug_init = apple_pmgr_clk_debug_init,
#endif
};

static const struct clk_ops apple_pmgr_clk_clkcfg_ops = {
	.recalc_rate = apple_pmgr_clk_recalc_rate,
	.is_enabled = apple_pmgr_clk_clkcfg_is_enabled,
#ifdef CONFIG_DEBUG_FS
	.debug_init = apple_pmgr_clk_debug_init,
#endif
};

static const struct clk_ops apple_pmgr_clk_nco_ops = {
	.recalc_rate = apple_pmgr_clk_nco_recalc_rate,
	.is_enabled = apple_pmgr_clk_nco_is_enabled,
#ifdef CONFIG_DEBUG_FS
	.debug_init = apple_pmgr_clk_debug_init,
#endif
};

struct clk_hw *apple_pmgr_clk_xlate(struct apple_pmgr_clk_provider *prov,
				    unsigned int args_count, u32 spec)
{
	u32 spec_die, local_id;
	struct apple_pmgr_clk_die *die_data;
	unsigned int idx;

	if (!prov || args_count != 1)
		return ERR_PTR(-EINVAL);

	spec_die = FIELD_GET(APPLE_PMGR_CLK_DIE_MASK, spec);
	local_id = FIELD_GET(APPLE_PMGR_CLK_ID_MASK, spec);

	if (!prov->multi_die_specifier) {
		if (spec_die != 0)
			return ERR_PTR(-EINVAL);
		die_data = &prov->dies[0];
	} else {
		if (spec_die >= prov->num_dies)
			return ERR_PTR(-EINVAL);
		die_data = &prov->dies[spec_die];
	}

	if (local_id == APPLE_PMGR_CLK_REF_ID)
		return &die_data->ref_clk.hw;

	if (local_id < APPLE_PMGR_CLK_TABLE_BASE)
		return ERR_PTR(-ENOENT);

	idx = local_id - APPLE_PMGR_CLK_TABLE_BASE;
	if (idx >= prov->num_table_clks || !die_data->table_clks)
		return ERR_PTR(-ENOENT);

	return &die_data->table_clks[idx].hw;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_xlate);

static struct clk_hw *apple_pmgr_clk_of_get(struct of_phandle_args *clkspec,
					    void *data)
{
	struct apple_pmgr_clk_provider *prov = data;

	return apple_pmgr_clk_xlate(prov, clkspec->args_count,
				    clkspec->args_count ? clkspec->args[0] : 0);
}

static int apple_pmgr_clk_find_adt_reserved(struct resource *res)
{
	struct device_node *rmem, *np;
	const char *label;
	int ret = -ENODEV;

	rmem = of_find_node_by_path("/reserved-memory");
	if (!rmem)
		return -ENODEV;

	for_each_child_of_node(rmem, np) {
		if (!of_device_is_available(np) ||
		    !of_device_is_compatible(np, "phram") ||
		    of_property_read_string(np, "label", &label) ||
		    strcmp(label, "adt"))
			continue;

		if (!of_address_to_resource(np, 0, res)) {
			of_node_put(np);
			ret = 0;
			break;
		}
	}

	of_node_put(rmem);
	return ret;
}

static unsigned int
apple_pmgr_clk_collect_nco_wins(struct apple_pmgr_clk_aperture *wins,
				unsigned int max_wins)
{
	struct device_node *np;
	unsigned int count = 0;

	for_each_compatible_node(np, NULL, "apple,nco") {
		struct resource res;

		if (!of_device_is_available(np))
			continue;
		if (count >= max_wins) {
			of_node_put(np);
			break;
		}
		if (of_address_to_resource(np, 0, &res))
			continue;
		wins[count].start = res.start;
		wins[count].size = resource_size(&res);
		count++;
	}

	return count;
}

static bool apple_pmgr_clk_get_pmgr_phys(struct device_node *np, u64 *out_phys)
{
	struct device_node *pmgr_np;
	struct resource res;
	int ret;

	pmgr_np = of_parse_phandle(np, "apple,pmgr", 0);
	if (!pmgr_np)
		return false;

	ret = of_address_to_resource(pmgr_np, 0, &res);
	of_node_put(pmgr_np);
	if (ret)
		return false;

	*out_phys = res.start;
	return true;
}

struct apple_pmgr_clk_ap_span {
	u64 min_addr;
	u64 max_end;
	void __iomem *base;
	u64 map_start;
	bool used;
};

static void apple_pmgr_clk_iounmap(void *base)
{
	iounmap((void __iomem *)base);
}

static void __iomem *apple_pmgr_clk_ioremap_np(struct device *dev,
					       phys_addr_t addr, size_t size)
{
	void __iomem *base;

	base = ioremap_np(addr, size);
	if (!base)
		return NULL;
	if (devm_add_action_or_reset(dev, apple_pmgr_clk_iounmap,
				     (__force void *)base))
		return NULL;

	return base;
}

bool apple_pmgr_clk_calc_map_span(const struct apple_pmgr_clk_aperture *ap,
				  u64 min_addr, u64 max_end,
				  u64 *out_start, u64 *out_end)
{
	u64 ap_end, aligned_start, aligned_end;
	u64 map_start, map_end;

	if (!ap || !ap->size || !out_start || !out_end)
		return false;
	if (check_add_overflow(ap->start, ap->size, &ap_end))
		return false;
	if (min_addr >= max_end || min_addr < ap->start || max_end > ap_end)
		return false;

	aligned_start = round_down(min_addr, PAGE_SIZE);
	map_start = max_t(u64, ap->start, aligned_start);

	if (max_end > U64_MAX - (PAGE_SIZE - 1))
		aligned_end = ap_end;
	else
		aligned_end = round_up(max_end, PAGE_SIZE);
	map_end = min_t(u64, ap_end, aligned_end);

	if (map_end <= map_start)
		return false;

	*out_start = map_start;
	*out_end = map_end;
	return true;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_calc_map_span);

static int apple_pmgr_clk_map_die0_mmio(struct device *dev,
					const struct apple_pmgr_clk_adt *adt,
					struct apple_pmgr_clk_die *die0,
					const int *ap_indices,
					unsigned int num_clks)
{
	struct apple_pmgr_clk_ap_span *spans;
	unsigned int i, mapped = 0;
	int ret = 0;

	if (!adt->num_apertures || !num_clks)
		return 0;

	spans = kcalloc(adt->num_apertures, sizeof(*spans), GFP_KERNEL);
	if (!spans)
		return -ENOMEM;

	for (i = 0; i < num_clks; i++) {
		struct apple_pmgr_clk *clk = &die0->table_clks[i];
		int ap_idx = ap_indices[i];
		u64 span_len, end;

		if (ap_idx < 0 || ap_idx >= (int)adt->num_apertures)
			continue;
		if (clk->kind != APPLE_PMGR_CLK_CLKCFG &&
		    clk->kind != APPLE_PMGR_CLK_NCO)
			continue;

		span_len = clk->kind == APPLE_PMGR_CLK_NCO ?
			   APPLE_PMGR_NCO_REGSIZE : sizeof(u32);
		if (check_add_overflow(clk->reg_phys, span_len, &end))
			continue;

		if (!spans[ap_idx].used) {
			spans[ap_idx].min_addr = clk->reg_phys;
			spans[ap_idx].max_end = end;
			spans[ap_idx].used = true;
		} else {
			spans[ap_idx].min_addr = min(spans[ap_idx].min_addr,
						     clk->reg_phys);
			spans[ap_idx].max_end = max(spans[ap_idx].max_end, end);
		}
	}

	for (i = 0; i < adt->num_apertures; i++) {
		u64 map_start, map_end;

		if (!spans[i].used)
			continue;

		if (!apple_pmgr_clk_calc_map_span(&adt->apertures[i],
						  spans[i].min_addr,
						  spans[i].max_end,
						  &map_start, &map_end))
			continue;

		/*
		 * Shared PMGR clock apertures overlap apple,nco, apple-pmgr-misc,
		 * and apple-sleep; map read-only consumers non-posted without
		 * claiming the region exclusively.
		 */
		spans[i].base = apple_pmgr_clk_ioremap_np(dev, map_start,
							  map_end - map_start);
		if (!spans[i].base) {
			ret = -ENOMEM;
			goto out_free;
		}
		spans[i].map_start = map_start;
		mapped++;
	}

	if (mapped) {
		for (i = 0; i < num_clks; i++) {
			struct apple_pmgr_clk *clk = &die0->table_clks[i];
			int ap_idx = ap_indices[i];

			if (ap_idx < 0 || ap_idx >= (int)adt->num_apertures)
				continue;
			if (!spans[ap_idx].base)
				continue;
			if (clk->kind != APPLE_PMGR_CLK_CLKCFG &&
			    clk->kind != APPLE_PMGR_CLK_NCO)
				continue;

			clk->reg = spans[ap_idx].base +
				   (clk->reg_phys - spans[ap_idx].map_start);
		}
	}

out_free:
	kfree(spans);
	return ret;
}

const struct clk_ops *apple_pmgr_clk_get_ops(enum apple_pmgr_clk_kind kind,
					     bool has_mmio,
					     unsigned long *out_flags)
{
	if (has_mmio && kind == APPLE_PMGR_CLK_CLKCFG) {
		if (out_flags)
			*out_flags = CLK_IGNORE_UNUSED | CLK_GET_RATE_NOCACHE;
		return &apple_pmgr_clk_clkcfg_ops;
	}

	if (has_mmio && kind == APPLE_PMGR_CLK_NCO) {
		if (out_flags)
			*out_flags = CLK_IGNORE_UNUSED | CLK_GET_RATE_NOCACHE;
		return &apple_pmgr_clk_nco_ops;
	}

	if (out_flags)
		*out_flags = CLK_IGNORE_UNUSED;
	return &apple_pmgr_clk_ro_ops;
}
EXPORT_SYMBOL_IF_KUNIT(apple_pmgr_clk_get_ops);

static int apple_pmgr_clk_register_one(struct device *dev,
				       struct apple_pmgr_clk *clk,
				       const char *name)
{
	struct clk_init_data init = {};

	init.name = name;
	init.num_parents = 0;
	init.ops = apple_pmgr_clk_get_ops(clk->kind, !!clk->reg, &init.flags);

	clk->hw.init = &init;
	return devm_clk_hw_register(dev, &clk->hw);
}

static char *apple_pmgr_clk_format_name(struct device *dev, u8 die,
					u32 selector, const char *hint)
{
	if (die == 0) {
		if (hint && hint[0])
			return devm_kasprintf(dev, GFP_KERNEL, "pmgr_clk_%u_%s",
					      selector, hint);
		return devm_kasprintf(dev, GFP_KERNEL, "pmgr_clk_%u", selector);
	}

	if (hint && hint[0])
		return devm_kasprintf(dev, GFP_KERNEL, "pmgr_d%u_clk_%u_%s",
				      die, selector, hint);
	return devm_kasprintf(dev, GFP_KERNEL, "pmgr_d%u_clk_%u", die, selector);
}

static int apple_pmgr_clk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	const struct apple_pmgr_clk_soc_data *soc;
	struct apple_pmgr_clk_provider *prov;
	struct apple_pmgr_clk_adt *adt;
	struct apple_pmgr_clk_aperture nco_wins[APPLE_PMGR_CLK_MAX_NCO_WINS];
	unsigned int num_nco_wins = 0;
	struct resource adt_res;
	bool has_adt = false, has_pmgr_phys = false;
	u64 pmgr_phys = 0;
	u32 provider_die = 0;
	int *ap_indices = NULL;
	unsigned int d, i, n_clkcfg = 0, n_nco = 0, total_clks = 0;
	int ret;

	soc = device_get_match_data(dev);
	if (!soc)
		return -EINVAL;

	adt = kzalloc_obj(*adt);
	if (!adt)
		return -ENOMEM;

	if (!apple_pmgr_clk_find_adt_reserved(&adt_res)) {
		resource_size_t adt_size = resource_size(&adt_res);
		void *adt_map;

		if (adt_size >= APPLE_PMGR_ADT_HDR_SIZE &&
		    adt_size <= APPLE_PMGR_ADT_MAX_SIZE) {
			adt_map = memremap(adt_res.start, adt_size, MEMREMAP_WB);
			if (adt_map) {
				ret = apple_pmgr_clk_parse_adt(adt_map, adt_size, adt);
				memunmap(adt_map);
				if (ret)
					dev_warn(dev, "ignoring malformed ADT: %d\n", ret);
				else
					has_adt = true;
			} else {
				dev_warn(dev, "failed to map reserved ADT at %pa\n",
					 &adt_res.start);
			}
		}
	} else {
		dev_warn(dev, "no bootloader ADT found; only fixed ref clock available\n");
	}

	if (!has_adt) {
		adt->die_count = 1;
		adt->die_stride = APPLE_PMGR_CLK_DEFAULT_STRIDE;
	}

	has_pmgr_phys = apple_pmgr_clk_get_pmgr_phys(np, &pmgr_phys);
	ret = apple_pmgr_clk_resolve_provider_die(has_adt ? adt : NULL,
						  has_pmgr_phys,
						  pmgr_phys, &provider_die);
	if (ret) {
		dev_err(dev, "unable to resolve provider die for pmgr 0x%llx: %d\n",
			pmgr_phys, ret);
		goto out_free_adt;
	}

	prov = devm_kzalloc(dev, sizeof(*prov), GFP_KERNEL);
	if (!prov) {
		ret = -ENOMEM;
		goto out_free_adt;
	}

	prov->dev = dev;
	prov->multi_die_specifier = soc->multi_die_specifier;
	prov->first_die = soc->multi_die_specifier ? 0 : provider_die;
	prov->num_dies = soc->multi_die_specifier ?
			 max_t(unsigned int, adt->die_count, soc->min_dies) : 1;
	prov->num_table_clks = adt->num_clks;

	prov->dies = devm_kcalloc(dev, prov->num_dies, sizeof(*prov->dies),
				  GFP_KERNEL);
	if (!prov->dies) {
		ret = -ENOMEM;
		goto out_free_adt;
	}

	if (soc->has_mmio_readback && prov->first_die == 0 && adt->num_clks) {
		num_nco_wins = apple_pmgr_clk_collect_nco_wins(nco_wins,
							       ARRAY_SIZE(nco_wins));
		ap_indices = kcalloc(adt->num_clks, sizeof(*ap_indices), GFP_KERNEL);
		if (!ap_indices) {
			ret = -ENOMEM;
			goto out_free_adt;
		}
	}

	for (d = 0; d < prov->num_dies; d++) {
		struct apple_pmgr_clk_die *die_data = &prov->dies[d];
		u8 die_id = prov->first_die + d;
		bool want_mmio = soc->has_mmio_readback && die_id == 0 && ap_indices;
		char *name;

		die_data->die_id = die_id;
		die_data->ref_clk.selector = APPLE_PMGR_CLK_REF_ID;
		die_data->ref_clk.die = die_id;
		die_data->ref_clk.kind = APPLE_PMGR_CLK_FIXED;
		die_data->ref_clk.adt_rate = APPLE_PMGR_CLK_REF_RATE;

		name = apple_pmgr_clk_format_name(dev, die_id,
						  APPLE_PMGR_CLK_REF_ID, "ref");
		if (!name) {
			ret = -ENOMEM;
			goto out_free_ap;
		}
		ret = apple_pmgr_clk_register_one(dev, &die_data->ref_clk, name);
		if (ret)
			goto out_free_ap;
		total_clks++;

		if (!adt->num_clks)
			continue;

		die_data->table_clks = devm_kcalloc(dev, adt->num_clks,
						    sizeof(*die_data->table_clks),
						    GFP_KERNEL);
		if (!die_data->table_clks) {
			ret = -ENOMEM;
			goto out_free_ap;
		}

		for (i = 0; i < adt->num_clks; i++) {
			struct apple_pmgr_clk *clk = &die_data->table_clks[i];
			bool has_reg = !!adt->regs;
			u64 raw_reg = has_reg ? adt->regs[i] : 0;
			int ap_idx = -1;

			clk->selector = APPLE_PMGR_CLK_TABLE_BASE + i;
			clk->die = die_id;
			clk->adt_rate = adt->freqs[i];
			clk->nclk = adt->nclk ? adt->nclk[i] : 0;
			clk->kind = apple_pmgr_clk_classify(adt->freqs[i], raw_reg,
							    has_reg,
							    adt->apertures,
							    adt->num_apertures,
							    nco_wins,
							    num_nco_wins,
							    &ap_idx);
			if (want_mmio &&
			    (clk->kind == APPLE_PMGR_CLK_CLKCFG ||
			     clk->kind == APPLE_PMGR_CLK_NCO))
				clk->reg_phys = raw_reg & APPLE_PMGR_CLK_REG_ADDR_MASK;
			else if (!want_mmio &&
				 (clk->kind == APPLE_PMGR_CLK_CLKCFG ||
				  clk->kind == APPLE_PMGR_CLK_NCO))
				clk->kind = APPLE_PMGR_CLK_ADT_ONLY;
			if (want_mmio)
				ap_indices[i] = ap_idx;
		}

		if (want_mmio) {
			ret = apple_pmgr_clk_map_die0_mmio(dev, adt, die_data,
							   ap_indices, adt->num_clks);
			if (ret)
				goto out_free_ap;
		}

		for (i = 0; i < adt->num_clks; i++) {
			struct apple_pmgr_clk *clk = &die_data->table_clks[i];

			if (clk->reg && clk->kind == APPLE_PMGR_CLK_NCO) {
				if (!prov->nco_tbl) {
					prov->nco_tbl = devm_kzalloc(dev,
								     sizeof(*prov->nco_tbl),
								     GFP_KERNEL);
					if (!prov->nco_tbl) {
						ret = -ENOMEM;
						goto out_free_ap;
					}
					apple_pmgr_clk_nco_init_tbl(prov->nco_tbl);
				}
				clk->nco_tbl = prov->nco_tbl;
				n_nco++;
			} else if (clk->reg && clk->kind == APPLE_PMGR_CLK_CLKCFG) {
				n_clkcfg++;
			}

			name = apple_pmgr_clk_format_name(dev, die_id, clk->selector,
							  adt->hints ? adt->hints[i] : NULL);
			if (!name) {
				ret = -ENOMEM;
				goto out_free_ap;
			}
			ret = apple_pmgr_clk_register_one(dev, clk, name);
			if (ret)
				goto out_free_ap;
			total_clks++;
		}
	}

	platform_set_drvdata(pdev, prov);

	ret = devm_of_clk_add_hw_provider(dev, apple_pmgr_clk_of_get, prov);
	if (ret)
		goto out_free_ap;

	device_enable_async_suspend(dev);

	dev_info(dev, "registered %u clocks (%u clkcfg, %u nco) for %u die(s) (base die %u, mmio=%s)\n",
		 total_clks, n_clkcfg, n_nco, prov->num_dies, prov->first_die,
		 (soc->has_mmio_readback && prov->first_die == 0 && has_adt) ? "ro" : "adt");

out_free_ap:
	kfree(ap_indices);
out_free_adt:
	apple_pmgr_clk_free_adt(adt);
	kfree(adt);
	return ret;
}

static const struct apple_pmgr_clk_soc_data apple_pmgr_clk_m1_data = {
	.has_mmio_readback = true,
	.multi_die_specifier = false,
	.min_dies = 1,
};

static const struct apple_pmgr_clk_soc_data apple_pmgr_clk_t6032_data = {
	.has_mmio_readback = false,
	.multi_die_specifier = true,
	.min_dies = 2,
};

static const struct apple_pmgr_clk_soc_data apple_pmgr_clk_adt_data = {
	.has_mmio_readback = false,
	.multi_die_specifier = false,
	.min_dies = 1,
};

static const struct of_device_id apple_pmgr_clk_of_match[] = {
	{ .compatible = "apple,t8103-pmgr-clocks", .data = &apple_pmgr_clk_m1_data },
	{ .compatible = "apple,t6000-pmgr-clocks", .data = &apple_pmgr_clk_m1_data },
	{ .compatible = "apple,t6032-pmgr-clocks", .data = &apple_pmgr_clk_t6032_data },
	{ .compatible = "apple,t8132-pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ .compatible = "apple,t6041-pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ .compatible = "apple,t8140-pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ .compatible = "apple,t8142-pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ .compatible = "apple,t6050-pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ .compatible = "apple,pmgr-clocks", .data = &apple_pmgr_clk_adt_data },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_pmgr_clk_of_match);

static struct platform_driver apple_pmgr_clk_driver = {
	.probe = apple_pmgr_clk_probe,
	.driver = {
		.name = "apple-pmgr-clocks",
		.of_match_table = apple_pmgr_clk_of_match,
	},
};
module_platform_driver(apple_pmgr_clk_driver);

MODULE_AUTHOR("Dmitrii Semenenko <116227467+Sedmio@users.noreply.github.com>");
MODULE_DESCRIPTION("Apple Silicon PMGR peripheral clock provider");
MODULE_LICENSE("Dual MIT/GPL");
