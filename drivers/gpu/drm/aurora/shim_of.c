// SPDX-License-Identifier: GPL-2.0-only
/* Device tree and ADT properties. */

#include <linux/device.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/soc/apple/pmp.h>

#include "shim_internal.h"

int aurora_shim_of_mem_region(struct device *dev, const char *name,
			      u64 *phys_out, u64 *size_out, void **cpu_out,
			      bool *is_wb_out)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	struct resource res;
	int idx;
	u64 phys, size;
	bool no_map;
	void *cpu;

	if (!dev || !dev->of_node)
		return -ENODEV;

	idx = of_property_match_string(dev->of_node, "memory-region-names", name);
	if (idx < 0)
		return -ENOENT;

	np = of_parse_phandle(dev->of_node, "memory-region", idx);
	if (!np)
		return -ENOENT;

	no_map = of_property_read_bool(np, "no-map");
	rmem = of_reserved_mem_lookup(np);
	if (rmem) {
		phys = rmem->base;
		size = rmem->size;
	} else if (!of_address_to_resource(np, 0, &res)) {
		phys = res.start;
		size = resource_size(&res);
	} else {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);

	if (!size)
		return -EINVAL;

	if (no_map)
		cpu = memremap(phys, size, MEMREMAP_WC);
	else
		cpu = memremap(phys, size, MEMREMAP_WB);
	if (!cpu)
		return -ENOMEM;

	*phys_out = phys;
	*size_out = size;
	*cpu_out = cpu;
	*is_wb_out = !no_map;
	return 0;
}

int aurora_shim_of_mem_region_count(struct device *dev)
{
	int count;

	if (!dev || !dev->of_node)
		return 0;

	count = of_count_phandle_with_args(dev->of_node, "memory-region", NULL);
	return count > 0 ? count : 0;
}

int aurora_shim_of_mem_region_at(struct device *dev, int idx,
				 u64 *phys_out, u64 *size_out)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	struct resource res;
	u64 phys, size;

	if (!dev || !dev->of_node || idx < 0)
		return -EINVAL;

	np = of_parse_phandle(dev->of_node, "memory-region", idx);
	if (!np)
		return -ENOENT;
	if (!of_device_is_available(np)) {
		of_node_put(np);
		return -ENODEV;
	}

	rmem = of_reserved_mem_lookup(np);
	if (rmem) {
		phys = rmem->base;
		size = rmem->size;
	} else if (!of_address_to_resource(np, 0, &res)) {
		phys = res.start;
		size = resource_size(&res);
	} else {
		of_node_put(np);
		return -EINVAL;
	}
	of_node_put(np);

	if (!size)
		return -ENODEV;

	*phys_out = phys;
	*size_out = size;
	return 0;
}

int aurora_shim_of_read_u32_array(struct device *dev, const char *prop,
				  u32 *out, size_t count)
{
	if (!dev || !dev->of_node)
		return -ENODEV;
	return of_property_read_u32_array(dev->of_node, prop, out, count);
}

int aurora_shim_of_read_u32_array_exact(struct device *dev, const char *prop,
					u32 *out, size_t count)
{
	int n;

	if (!dev || !dev->of_node)
		return -ENODEV;
	n = of_property_count_u32_elems(dev->of_node, prop);
	if (n < 0)
		return n;
	if ((size_t)n != count)
		return -EINVAL;
	return of_property_read_u32_array(dev->of_node, prop, out, count);
}

int aurora_shim_of_read_u64_array_exact(struct device *dev, const char *prop,
					u64 *out, size_t count)
{
	int n;

	if (!dev || !dev->of_node)
		return -ENODEV;
	n = of_property_count_elems_of_size(dev->of_node, prop, sizeof(u64));
	if (n < 0)
		return n;
	if ((size_t)n != count)
		return -EINVAL;
	return of_property_read_u64_array(dev->of_node, prop, out, count);
}

int aurora_shim_of_read_chosen_string(const char *prop, char *out,
				      size_t max_len)
{
	const char *val = NULL;
	int ret;

	if (!prop || !out || !max_len)
		return -EINVAL;
	if (!of_chosen)
		return -ENOENT;
	ret = of_property_read_string(of_chosen, prop, &val);
	if (ret)
		return ret;
	if (!val || !*val)
		return -ENOENT;
	if (strscpy(out, val, max_len) < 0)
		return -E2BIG;
	return 0;
}

int aurora_shim_of_read_opps(struct device *dev, u32 *freq_mhz, u32 *volt_mv,
			     u32 *sram_mv, u32 *volt1_mv, u32 *sram1_mv,
			     u32 *lanes_out, size_t max_count)
{
	struct device_node *opp_np, *child;
	u32 lanes = 1;
	int n = 0;

	if (lanes_out)
		*lanes_out = 1;
	if (!dev || !dev->of_node || max_count < 2)
		return 0;

	opp_np = of_parse_phandle(dev->of_node, "operating-points-v2", 0);
	if (!opp_np)
		return 0;

	for_each_available_child_of_node(opp_np, child) {
		u64 hz = 0;
		u32 uv0 = 0, uv1 = 0, suv0 = 0, suv1 = 0;
		bool has_sram_prop = false;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &hz))
			continue;
		if (of_property_read_u32_index(child, "opp-microvolt", 0, &uv0))
			continue;
		freq_mhz[n] = (u32)div_u64(hz, 1000000ULL);
		volt_mv[n] = uv0 / 1000U;

		if (!of_property_read_u32_index(child, "opp-microvolt-sram", 0, &suv0) &&
		    suv0 >= 100000U) {
			has_sram_prop = true;
			sram_mv[n] = max(volt_mv[n], suv0 / 1000U);
			if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
			    uv1 >= 100000U) {
				lanes = 2;
				if (volt1_mv)
					volt1_mv[n] = uv1 / 1000U;
			} else if (volt1_mv) {
				volt1_mv[n] = volt_mv[n];
			}
			if (!of_property_read_u32_index(child, "opp-microvolt-sram", 1, &suv1) &&
			    suv1 >= 100000U) {
				if (sram1_mv)
					sram1_mv[n] = max(volt1_mv ? volt1_mv[n] : volt_mv[n],
							  suv1 / 1000U);
			} else if (sram1_mv) {
				sram1_mv[n] = sram_mv[n];
			}
		} else {
			if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
			    uv1 >= 100000U)
				sram_mv[n] = max(volt_mv[n], uv1 / 1000U);
			else
				sram_mv[n] = max(volt_mv[n], 720U);
			if (volt1_mv)
				volt1_mv[n] = volt_mv[n];
			if (sram1_mv)
				sram1_mv[n] = sram_mv[n];
		}
		(void)has_sram_prop;
		n++;
	}
	of_node_put(opp_np);
	if (lanes_out)
		*lanes_out = lanes;
	return n;
}

int aurora_shim_of_read_opp_cells(struct device *dev, const char *table, u64 *hz,
				  u32 *core_uv, u32 *sram_uv, u32 *cells,
				  u32 *sram_cells, size_t max_cells,
				  size_t max_count)
{
	struct device_node *opp_np, *child;
	int n = 0, ret = 0;

	if (!dev || !dev->of_node)
		return -ENODEV;
	opp_np = of_parse_phandle(dev->of_node, table, 0);
	if (!opp_np)
		return -ENODEV;

	for_each_child_of_node(opp_np, child) {
		int nc, ns;

		if ((size_t)n >= max_count) {
			ret = -EINVAL;
			of_node_put(child);
			break;
		}
		nc = of_property_count_u32_elems(child, "opp-microvolt");
		ns = of_property_count_u32_elems(child, "opp-microvolt-sram");
		if (ns == -EINVAL)
			ns = 0;
		if (nc <= 0 || (size_t)nc > max_cells || ns < 0 ||
		    (size_t)ns > max_cells ||
		    of_property_read_u64(child, "opp-hz", &hz[n]) ||
		    of_property_read_u32_array(child, "opp-microvolt",
					       &core_uv[n * max_cells], nc) ||
		    (ns && of_property_read_u32_array(child, "opp-microvolt-sram",
						      &sram_uv[n * max_cells],
						      ns))) {
			ret = -EINVAL;
			of_node_put(child);
			break;
		}
		cells[n] = nc;
		sram_cells[n] = ns;
		n++;
	}
	of_node_put(opp_np);
	return ret ? ret : n;
}

int aurora_shim_of_read_aux_opps(struct device *dev, u32 *freq_mhz,
				 u32 *volt0_mv, u32 *volt1_mv,
				 u32 *sram_floor_mv_out, u32 *lanes_out,
				 size_t max_count)
{
	struct device_node *opp_np, *child;
	u32 floor_uv = 0, lanes = 1;
	int n = 0;

	if (sram_floor_mv_out)
		*sram_floor_mv_out = 0;
	if (lanes_out)
		*lanes_out = 1;
	if (!dev || !dev->of_node || max_count < 2)
		return 0;

	opp_np = of_parse_phandle(dev->of_node, "apple,afr-opp", 0);
	if (!opp_np)
		return 0;

	if (!of_property_read_u32(dev->of_node, "apple,csafr-min-sram-microvolt",
				  &floor_uv) && sram_floor_mv_out)
		*sram_floor_mv_out = floor_uv / 1000U;

	for_each_available_child_of_node(opp_np, child) {
		u64 hz = 0;
		u32 uv0 = 0, uv1 = 0;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &hz))
			continue;
		if (of_property_read_u32_index(child, "opp-microvolt", 0, &uv0))
			continue;
		freq_mhz[n] = (u32)div_u64(hz, 1000000ULL);
		volt0_mv[n] = uv0 / 1000U;
		if (!of_property_read_u32_index(child, "opp-microvolt", 1, &uv1) &&
		    uv1 >= 100000U) {
			lanes = 2;
			if (volt1_mv)
				volt1_mv[n] = uv1 / 1000U;
		} else if (volt1_mv) {
			volt1_mv[n] = 0;
		}
		n++;
	}
	of_node_put(opp_np);
	if (lanes_out)
		*lanes_out = lanes;
	return n;
}

int aurora_shim_of_read_v27_2_opps(struct device *dev, const char *table,
				   u64 *hz, u32 *pwr_mw, u32 *volt_mv,
				   u32 *cells, size_t max_cells,
				   size_t max_count)
{
	struct device_node *opp_np, *child;
	int n = 0;

	if (!dev || !dev->of_node || !table || max_cells == 0 || max_count == 0)
		return -EINVAL;
	opp_np = of_parse_phandle(dev->of_node, table, 0);
	if (!opp_np)
		return -ENODEV;

	for_each_available_child_of_node(opp_np, child) {
		u64 f = 0;
		u32 pw = 0;
		int vc, j;

		if ((size_t)n >= max_count) {
			of_node_put(child);
			break;
		}
		if (of_property_read_u64(child, "opp-hz", &f))
			continue;
		vc = of_property_count_u32_elems(child, "opp-microvolt");
		if (vc <= 0 || (size_t)vc > max_cells) {
			of_node_put(child);
			of_node_put(opp_np);
			return -EINVAL;
		}
		for (j = 0; j < vc; j++) {
			u32 uv = 0;

			if (of_property_read_u32_index(child, "opp-microvolt", j, &uv)) {
				of_node_put(child);
				of_node_put(opp_np);
				return -EINVAL;
			}
			volt_mv[(size_t)n * max_cells + (size_t)j] = uv / 1000U;
		}
		if (!of_property_read_u32(child, "opp-microwatt", &pw))
			pwr_mw[n] = pw / 1000U;
		else
			pwr_mw[n] = 0;
		hz[n] = f;
		cells[n] = (u32)vc;
		n++;
	}
	of_node_put(opp_np);
	return n;
}

int aurora_shim_of_read_adt_sram(u8 *out, size_t max_bytes)
{
	struct device_node *np;
	const void *prop;
	int len = 0;

	if (!out || max_bytes == 0)
		return 0;
	np = of_find_node_by_path("/chosen/aurora-gpu-resources/sgx");
	if (!np)
		return 0;
	prop = of_get_property(np, "adt-perf-states-sram", &len);
	if (!prop || len <= 0 || (size_t)len > max_bytes) {
		of_node_put(np);
		return 0;
	}
	memcpy(out, prop, (size_t)len);
	of_node_put(np);
	return len;
}

int aurora_shim_of_read_u32_var(struct device *dev, const char *prop,
				u32 *out, size_t max_count)
{
	int count;

	if (!dev || !dev->of_node || !prop || !out || max_count == 0)
		return 0;
	count = of_property_count_u32_elems(dev->of_node, prop);
	if (count <= 0)
		return 0;
	if ((size_t)count > max_count)
		return -EINVAL;
	if (of_property_read_u32_array(dev->of_node, prop, out, (size_t)count))
		return -EINVAL;
	return count;
}

int aurora_shim_pmp_t602x_agx_vote(bool enable)
{
	return apple_pmp_t602x_agx_vote(enable);
}

static inline u32 aurora_adt_le32(const u8 *p)
{
	return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static int aurora_adt_prop_end(const u8 *buf, size_t len, size_t at, size_t *end_out)
{
	u32 plen, padded;

	if (at > len || len - at < 36)
		return -EINVAL;
	plen = aurora_adt_le32(buf + at + 32) & 0x7fffffffU;
	if (plen > len || plen > 0x200000U)
		return -EINVAL;
	padded = (plen + 3U) & ~3U;
	if (padded > len - (at + 36))
		return -EINVAL;
	*end_out = at + 36 + padded;
	return 0;
}

static int aurora_adt_node_end(const u8 *buf, size_t len, size_t node,
			       unsigned int depth, unsigned int *nodes,
			       size_t *end_out)
{
	u32 n_props, n_children, i;
	size_t at;
	int ret;

	if (depth > 32 || *nodes >= 16384 || node > len || len - node < 8)
		return -EINVAL;
	(*nodes)++;
	n_props = aurora_adt_le32(buf + node);
	n_children = aurora_adt_le32(buf + node + 4);
	if (n_props > 4096 || n_children > 1024)
		return -EINVAL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		ret = aurora_adt_prop_end(buf, len, at, &at);
		if (ret)
			return ret;
	}
	for (i = 0; i < n_children; i++) {
		ret = aurora_adt_node_end(buf, len, at, depth + 1, nodes, &at);
		if (ret)
			return ret;
	}
	*end_out = at;
	return 0;
}

static const u8 *aurora_adt_get_prop(const u8 *buf, size_t len, size_t node,
				     const char *name, size_t *plen_out)
{
	u32 n_props, i;
	size_t at, end, nlen = strlen(name);

	if (node > len || len - node < 8)
		return NULL;
	n_props = aurora_adt_le32(buf + node);
	if (n_props > 4096)
		return NULL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		size_t klen;

		if (aurora_adt_prop_end(buf, len, at, &end))
			return NULL;
		klen = strnlen((const char *)(buf + at), 32);
		if (klen == nlen && memcmp(buf + at, name, nlen) == 0) {
			u32 plen = aurora_adt_le32(buf + at + 32) & 0x7fffffffU;

			if (plen_out)
				*plen_out = plen;
			return buf + at + 36;
		}
		at = end;
	}
	return NULL;
}

static int aurora_adt_find_child(const u8 *buf, size_t len, size_t node,
				 const char *child_name, size_t *child_out)
{
	u32 n_props, n_children, i;
	size_t at, target_len = strlen(child_name);

	if (node > len || len - node < 8)
		return -EINVAL;
	n_props = aurora_adt_le32(buf + node);
	n_children = aurora_adt_le32(buf + node + 4);
	if (n_props > 4096 || n_children > 1024)
		return -EINVAL;
	at = node + 8;
	for (i = 0; i < n_props; i++) {
		if (aurora_adt_prop_end(buf, len, at, &at))
			return -EINVAL;
	}
	for (i = 0; i < n_children; i++) {
		size_t nlen = 0, next_at = 0;
		unsigned int nodes = 0;
		const u8 *nm = aurora_adt_get_prop(buf, len, at, "name", &nlen);

		if (nm && nlen == target_len + 1 &&
		    memcmp(nm, child_name, target_len) == 0 &&
		    nm[target_len] == '\0') {
			*child_out = at;
			return 0;
		}
		if (aurora_adt_node_end(buf, len, at, 0, &nodes, &next_at))
			return -EINVAL;
		at = next_at;
	}
	return -ENOENT;
}

static u64 aurora_adt_le64(const u8 *p)
{
	return (u64)aurora_adt_le32(p) | ((u64)aurora_adt_le32(p + 4) << 32);
}

#define AURORA_ADT_CLASSIC_MAX_TABLES 8
#define AURORA_ADT_DIE_STRIDE 0x2000000000ULL

static bool aurora_adt_decode_aux(const u8 *data, size_t len,
				  u32 *dies_out, u32 *count_out,
				  u32 floor_mv_out[2], u32 freq_out[16],
				  u32 volt_out[2][16])
{
	u64 dies, count;
	size_t d, i;

	if (!data || len < 24)
		return false;
	dies = aurora_adt_le64(data);
	count = aurora_adt_le64(data + 8);
	if ((dies != 1 && dies != 2) || count < 2 || count > 16 ||
	    len != (size_t)(16 + dies * count * 16 + dies * 8))
		return false;
	for (d = 0; d < (size_t)dies; d++) {
		u64 floor_uv = aurora_adt_le64(data + 16 +
					       (size_t)(dies * count) * 16 +
					       d * 8);

		if (floor_uv < 100000ULL || floor_uv > 1300000ULL)
			return false;
		floor_mv_out[d] = (u32)(floor_uv / 1000ULL);
		for (i = 0; i < (size_t)count; i++) {
			size_t off = 16 + (d * (size_t)count + i) * 16;
			u64 uv = aurora_adt_le64(data + off);
			u64 hz = aurora_adt_le64(data + off + 8);
			u32 mhz;

			if (uv < 100000ULL || uv > 1300000ULL ||
			    hz < 1000000ULL || hz > 3000000000ULL)
				return false;
			mhz = (u32)(hz / 1000000ULL);
			if (d == 0)
				freq_out[i] = mhz;
			else if (mhz != freq_out[i])
				return false;
			volt_out[d][i] = (u32)((uv + 999ULL) / 1000ULL);
		}
	}
	*dies_out = (u32)dies;
	*count_out = (u32)count;
	return true;
}

static u32 aurora_adt_count_mccs(const u8 *buf, size_t sz, size_t arm_io,
				 u32 cs_dies, u32 afr_dies)
{
	size_t mcc = 0, plen = 0, at;
	const u8 *reg;
	u32 count = 0, die0_count = 0, die1_count = 0, dies;
	bool in_die1 = false;
	u64 die0_base = 0, next = 0;

	if (aurora_adt_find_child(buf, sz, arm_io, "mcc", &mcc))
		return 0;
	reg = aurora_adt_get_prop(buf, sz, mcc, "reg", &plen);
	if (!reg || (plen % 16) != 0)
		return 0;
	for (at = 0; at < plen; at += 16) {
		u64 base = aurora_adt_le64(reg + at);
		u64 size = aurora_adt_le64(reg + at + 8);

		if (size != 0x2000000ULL) {
			if (count != 0)
				return 0;
			continue;
		}
		if (base > U64_MAX - size)
			return 0;
		if (count == 0) {
			die0_base = base;
			die0_count = 1;
		} else if (base == next) {
			if (in_die1)
				die1_count++;
			else
				die0_count++;
		} else if (!in_die1 && die0_base <= U64_MAX - AURORA_ADT_DIE_STRIDE &&
			   base == die0_base + AURORA_ADT_DIE_STRIDE) {
			in_die1 = true;
			die1_count = 1;
		} else {
			return 0;
		}
		next = base + size;
		count++;
	}
	/* Each available clock table must cover the same dies as the MCC windows. */
	dies = in_die1 ? 2 : 1;
	if ((cs_dies && cs_dies != dies) || (afr_dies && afr_dies != dies))
		return 0;
	if (in_die1 && die1_count != die0_count)
		return 0;
	if (count < 1 || count > 64)
		return 0;
	return count;
}

static bool aurora_adt_match_layout_clusters(const u32 *freq,
					     const u32 core_mv[AURORA_ADT_CLASSIC_MAX_TABLES][32],
					     const u32 *sram_freq,
					     const u32 sram_mv[AURORA_ADT_CLASSIC_MAX_TABLES][32],
					     u32 tables, size_t rows,
					     const u8 *main_idx, const u8 *aux_idx,
					     u32 *freq_out, u32 *aux_out,
					     u32 *volt_out, u32 *sram_out,
					     size_t stride)
{
	size_t i;
	u32 t;

	for (i = 0; i < rows; i++) {
		u8 m = main_idx[i];
		u8 a = aux_idx[i];

		if (freq[m] != sram_freq[m] || freq[a] != sram_freq[a])
			return false;
		for (t = 0; t < tables; t++) {
			if (core_mv[t][m] != core_mv[t][a] ||
			    sram_mv[t][m] != sram_mv[t][a])
				return false;
		}
		freq_out[i] = freq[m];
		aux_out[i] = freq[a];
		for (t = 0; t < tables; t++) {
			volt_out[t * stride + i] = core_mv[t][m];
			sram_out[t * stride + i] = sram_mv[t][m];
		}
	}
	return true;
}

struct aurora_adt_raw_perf {
	u32 freq[32];
	u32 sram_freq[32];
	u32 volt[AURORA_ADT_CLASSIC_MAX_TABLES][32];
	u32 sram_volt[AURORA_ADT_CLASSIC_MAX_TABLES][32];
};

struct aurora_adt_gpu_classic {
	u32 rows;
	u32 tables;
	u32 freq_mhz[16];
	u32 aux_freq_mhz[16];
	u32 volt_mv[AURORA_ADT_CLASSIC_MAX_TABLES][16];
	u32 sram_mv[AURORA_ADT_CLASSIC_MAX_TABLES][16];
	u32 cs_dies;
	u32 cs_count;
	u32 cs_sram_floor_mv[2];
	u32 cs_freq_mhz[16];
	u32 cs_volt_mv[2][16];
	u32 afr_dies;
	u32 afr_count;
	u32 afr_sram_floor_mv[2];
	u32 afr_freq_mhz[16];
	u32 afr_volt_mv[2][16];
	u32 memory_controllers;
	u32 power_sample_clks;
	u32 avg_power_filter_tc_ms;
};

int aurora_shim_adt_read_gpu_classic(struct aurora_adt_gpu_classic *out)
{
	static const u8 lay9_m[9]   = { 0, 1, 2, 3, 5, 7, 9, 11, 13 };
	static const u8 lay9_a[9]   = { 0, 1, 2, 3, 4, 6, 8, 10, 12 };
	static const u8 lay10_m[10] = { 0, 1, 2, 3, 5, 7, 9, 11, 13, 15 };
	static const u8 lay10_a[10] = { 0, 1, 2, 3, 4, 6, 8, 10, 12, 14 };
	static const u8 lay11_m[11] = { 0, 1, 2, 3, 4, 6, 8, 10, 12, 14, 15 };
	static const u8 lay11_a[11] = { 0, 1, 2, 3, 4, 5, 7, 9, 11, 13, 15 };
	struct device_node *rmem, *child;
	struct resource res;
	bool found = false;
	void *map;
	u8 *buf;
	struct aurora_adt_raw_perf *raw = NULL;
	size_t sz, arm_io = 0, sgx = 0, pmgr = 0, clpc = 0, plen = 0;
	const u8 *p_cnt, *p_tbl, *p_states, *p_sram, *p_cs, *p_afr, *p_clks, *p_tc;
	u32 count, tables = 1, i, t;
	int rows = 0;

	if (!out)
		return 0;
	memset(out, 0, sizeof(*out));

	rmem = of_find_node_by_path("/reserved-memory");
	if (!rmem)
		return 0;

	for_each_available_child_of_node(rmem, child) {
		const char *label = NULL;

		if (!of_device_is_compatible(child, "phram"))
			continue;
		if (of_property_read_string(child, "label", &label) ||
		    strcmp(label, "adt") != 0)
			continue;
		if (of_property_present(child, "reusable"))
			continue;
		if (of_address_to_resource(child, 0, &res) == 0) {
			found = true;
			of_node_put(child);
			break;
		}
	}
	of_node_put(rmem);
	if (!found)
		return 0;

	sz = (size_t)resource_size(&res);
	if (!res.start || sz < 64 || sz > 0x200000U)
		return 0;

	map = memremap(res.start, sz, MEMREMAP_WB);
	if (!map)
		return 0;
	buf = kvmalloc(sz, GFP_KERNEL);
	if (buf)
		memcpy(buf, map, sz);
	memunmap(map);
	if (!buf)
		return 0;

	raw = kzalloc_obj(*raw, GFP_KERNEL);
	if (!raw)
		goto out;

	if (aurora_adt_find_child(buf, sz, 0, "arm-io", &arm_io) ||
	    aurora_adt_find_child(buf, sz, arm_io, "sgx", &sgx))
		goto out;

	p_cnt = aurora_adt_get_prop(buf, sz, sgx, "perf-state-count", &plen);
	if (!p_cnt || plen != 4)
		goto out;
	count = aurora_adt_le32(p_cnt);
	if (count < 2 || count > 32)
		goto out;

	p_tbl = aurora_adt_get_prop(buf, sz, sgx, "perf-state-table-count", &plen);
	if (p_tbl) {
		if (plen != 4)
			goto out;
		tables = aurora_adt_le32(p_tbl);
		if (tables < 1 || tables > AURORA_ADT_CLASSIC_MAX_TABLES)
			goto out;
	}

	p_states = aurora_adt_get_prop(buf, sz, sgx, "perf-states", &plen);
	if (!p_states || plen < (size_t)tables * count * 8)
		goto out;
	p_sram = aurora_adt_get_prop(buf, sz, sgx, "perf-states-sram", &plen);
	if (!p_sram || plen < (size_t)tables * count * 8)
		goto out;

	for (t = 0; t < tables; t++) {
		const u8 *tc = p_states + (size_t)t * count * 8;
		const u8 *ts = p_sram + (size_t)t * count * 8;

		for (i = 0; i < count; i++) {
			u32 hz = aurora_adt_le32(tc + i * 8);
			u32 mv = aurora_adt_le32(tc + i * 8 + 4);
			u32 shz = aurora_adt_le32(ts + i * 8);
			u32 smv = aurora_adt_le32(ts + i * 8 + 4);

			if (hz > 3000000000U || shz > 3000000000U ||
			    ((i == 0) != (hz == 0)) || ((i == 0) != (shz == 0)) ||
			    mv < 100 || mv > 1100 || smv < 100 || smv > 1100)
				goto out;
			if (t == 0) {
				raw->freq[i] = hz / 1000000U;
				raw->sram_freq[i] = shz / 1000000U;
			} else if (hz / 1000000U != raw->freq[i] ||
				   shz / 1000000U != raw->sram_freq[i]) {
				goto out;
			}
			raw->volt[t][i] = mv;
			raw->sram_volt[t][i] = smv;
		}
	}

	if (count == 14 &&
	    aurora_adt_match_layout_clusters(raw->freq, raw->volt,
					     raw->sram_freq, raw->sram_volt,
					     tables, 9, lay9_m, lay9_a,
					     out->freq_mhz, out->aux_freq_mhz,
					     &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 9;
	} else if (count == 16 &&
		   aurora_adt_match_layout_clusters(raw->freq, raw->volt,
						    raw->sram_freq, raw->sram_volt,
						    tables, 10, lay10_m, lay10_a,
						    out->freq_mhz, out->aux_freq_mhz,
						    &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 10;
	} else if (count == 16 &&
		   aurora_adt_match_layout_clusters(raw->freq, raw->volt,
						    raw->sram_freq, raw->sram_volt,
						    tables, 11, lay11_m, lay11_a,
						    out->freq_mhz, out->aux_freq_mhz,
						    &out->volt_mv[0][0], &out->sram_mv[0][0], 16)) {
		rows = 11;
	} else if (count <= (tables > 1 ? 11U : 16U)) {
		bool ok = true;

		for (i = 0; i < count; i++) {
			if (raw->freq[i] != raw->sram_freq[i]) {
				ok = false;
				break;
			}
			out->freq_mhz[i] = raw->freq[i];
			out->aux_freq_mhz[i] = raw->freq[i];
			for (t = 0; t < tables; t++) {
				out->volt_mv[t][i] = raw->volt[t][i];
				out->sram_mv[t][i] = raw->sram_volt[t][i];
			}
		}
		if (ok)
			rows = (int)count;
	}

	if (rows >= 2) {
		out->rows = (u32)rows;
		out->tables = tables;
		p_cs = aurora_adt_get_prop(buf, sz, sgx, "cs-perf-states", &plen);
		if (p_cs)
			aurora_adt_decode_aux(p_cs, plen, &out->cs_dies,
					      &out->cs_count,
					      out->cs_sram_floor_mv,
					      out->cs_freq_mhz, out->cs_volt_mv);
		p_afr = aurora_adt_get_prop(buf, sz, sgx, "afr-perf-states", &plen);
		if (p_afr)
			aurora_adt_decode_aux(p_afr, plen, &out->afr_dies,
					      &out->afr_count,
					      out->afr_sram_floor_mv,
					      out->afr_freq_mhz, out->afr_volt_mv);
		out->memory_controllers = aurora_adt_count_mccs(buf, sz, arm_io,
								out->cs_dies, out->afr_dies);
		p_clks = aurora_adt_get_prop(buf, sz, sgx,
					     "gpu-pwr-sample-period-aic-clks", &plen);
		if (p_clks && plen == 4)
			out->power_sample_clks = aurora_adt_le32(p_clks);
		if (!aurora_adt_find_child(buf, sz, arm_io, "pmgr", &pmgr) &&
		    !aurora_adt_find_child(buf, sz, pmgr, "clpc", &clpc)) {
			p_tc = aurora_adt_get_prop(buf, sz, clpc,
						   "cpu-avg-limiter-input-tc", &plen);
			if (p_tc && plen == 4)
				out->avg_power_filter_tc_ms = aurora_adt_le32(p_tc);
		}
	}

out:
	kfree(raw);
	kvfree(buf);
	return rows;
}

int aurora_shim_adt_read_gpu_opps(u32 *freq_mhz, u32 *aux_freq_mhz,
				  u32 *volt_mv, u32 *sram_mv, size_t max_count)
{
	struct aurora_adt_gpu_classic *classic;
	int rows;
	size_t n, i;

	if (!freq_mhz || !aux_freq_mhz || !volt_mv || !sram_mv || max_count < 2)
		return 0;
	classic = kzalloc_obj(*classic, GFP_KERNEL);
	if (!classic)
		return 0;
	rows = aurora_shim_adt_read_gpu_classic(classic);
	if (rows < 2 || classic->tables != 1) {
		kfree(classic);
		return 0;
	}
	n = min_t(size_t, (size_t)rows, max_count);
	for (i = 0; i < n; i++) {
		freq_mhz[i] = classic->freq_mhz[i];
		aux_freq_mhz[i] = classic->aux_freq_mhz[i];
		volt_mv[i] = classic->volt_mv[0][i];
		sram_mv[i] = classic->sram_mv[0][i];
	}
	kfree(classic);
	return (int)n;
}
