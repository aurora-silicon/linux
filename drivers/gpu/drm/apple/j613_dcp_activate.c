// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Coldplug of the exact 25G83 display and its same-boot PMP supplier: a J613,
 * or (experimental) a J615 whose boot loader carries the J615 opt-in.
 */
#include <linux/bitfield.h>
#include <linux/sizes.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/soc/apple/chosen.h>
#include <linux/soc/apple/j613-display.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/uuid.h>

#include "dcp.h"
#include "j613-25g83.h"

static unsigned int display_clock_hz;
static struct of_changeset gate;

unsigned int apple_j613_25g83_clock_hz(void)
{
	return display_clock_hz;
}

/*
 * Both panels use the same DT marker. It specifies neither the panel
 * geometry nor permission to start the experimental panel.
 * Keep the root identity and /chosen checks together at this boundary.
 */
static int t8122_25g83_profile(struct device_node *np, enum t8122_25g83_panel *panel)
{
	struct device_node *chosen;
	const char *optin = NULL;
	bool large;
	u32 profile;
	int len = 0;

	if (!np || !of_device_is_compatible(np, "apple,t8122-dcp") ||
	    !of_property_present(np, "apple,j613-25g83-profile"))
		return -ENOENT;

	large = of_machine_is_compatible("apple,j615");
	chosen = of_find_node_by_path("/chosen");
	if (chosen && !aurora_chosen_read_string(chosen, J615_25G83_OPT_IN, &optin))
		len = strlen(optin) + 1;
	of_node_put(chosen);
	if (!t8122_25g83_board(of_machine_is_compatible("apple,j613"), large, optin, len))
		return -EPERM;

	if (of_property_read_u32(np, "apple,j613-25g83-profile", &profile) || profile != 1)
		return -EINVAL;

	*panel = large ? T8122_25G83_PANEL_15 : T8122_25G83_PANEL_13;
	return 0;
}

/*
 * Firmware dispatch reads the first profile cell and the formatted version.
 * Only an absent profile allows another ABI. Coldplug and probe additionally
 * require exact property lengths before taking over the display.
 */
bool apple_t8122_25g83_firmware(struct device_node *np, const char *compat,
				enum dcp_firmware_version *version)
{
	enum t8122_25g83_panel panel;
	const char *uuid;
	int ret;

	ret = t8122_25g83_profile(np, &panel);
	if (ret == -ENOENT)
		return false;

	*version = DCP_FIRMWARE_UNKNOWN;
	if (!ret && !strcmp(compat, "26.6.2") &&
	    !of_property_read_string(np, "apple,firmware-uuid", &uuid) &&
	    !strcmp(uuid, J613_25G83_DCP_UUID))
		*version = DCP_FIRMWARE_V_26_6;
	return true;
}

static const char *t8122_25g83_image_error(struct device_node *np)
{
	u32 version[3];
	const char *uuid;

	if (of_property_count_u32_elems(np, "apple,firmware-compat") != 3 ||
	    of_property_read_u32_array(np, "apple,firmware-compat", version, 3))
		return "missing or malformed apple,firmware-compat";
	if (of_property_read_string(np, "apple,firmware-uuid", &uuid))
		return "missing apple,firmware-uuid";
	if (!j613_25g83_identity(true, 1, version, 3, uuid))
		return "firmware identity";
	return NULL;
}

int apple_t8122_25g83_panel(struct device_node *np, enum t8122_25g83_panel *panel)
{
	int ret;

	ret = t8122_25g83_profile(np, panel);
	if (ret)
		return ret;
	if (of_property_count_u32_elems(np, "apple,j613-25g83-profile") != 1 ||
	    t8122_25g83_image_error(np))
		return -EINVAL;
	return 0;
}

bool apple_t8122_25g83_mapped(struct device_node *display, struct device_node *piodma,
			      struct device_node *dcp)
{
	struct device_node *nodes[] = { display, piodma, dcp };
	u32 markers[ARRAY_SIZE(nodes)];
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		if (!nodes[i] || of_property_count_u32_elems(nodes[i], J613_25G83_HANDOFF) != 1 ||
		    of_property_read_u32(nodes[i], J613_25G83_HANDOFF, &markers[i]))
			return false;
	}
	return j613_25g83_mappings(markers, ARRAY_SIZE(markers));
}

/* Match the PMGR provider: automatic domains can be clock-gated while active. */
static bool j613_power_state_active(u32 state)
{
	return FIELD_GET(GENMASK(7, 4), state) == 15 ||
	       ((state & BIT(28)) && FIELD_GET(GENMASK(3, 0), state) == 15);
}

/* These are DT domain nodes, carrying the PMGR offsets, not copied registers. */
static int j613_power_ready(void)
{
	static const char *const labels[] = {
		"disp_sys", "disp_fe", "disp_cpu", "pmp", "pms_sram",
	};
	static const u32 offsets[] = { 0x1d8, 0x208, 0x10000, 0x450, 0x458 };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(labels); i++) {
		struct device_node *np, *found = NULL;
		const char *label;
		void __iomem *pmgr;
		struct resource res;
		u32 offset, state;

		for_each_compatible_node(np, NULL, "apple,t8122-pmgr-pwrstate") {
			if (of_property_read_string(np, "label", &label) ||
			    strcmp(label, labels[i]))
				continue;
			if (found) {
				of_node_put(found);
				of_node_put(np);
				return -EINVAL;
			}
			found = of_node_get(np);
		}
		if (!found)
			return -ENODEV;
		if (of_property_read_u32(found, "reg", &offset) || offset != offsets[i] ||
		    of_address_to_resource(found->parent, 0, &res) ||
		    resource_size(&res) < 4 || offset > resource_size(&res) - 4) {
			of_node_put(found);
			return -EINVAL;
		}
		/* The register range is described by the parent syscon. */
		pmgr = of_iomap(found->parent, 0);
		of_node_put(found);
		if (!pmgr)
			return -ENOMEM;
		state = readl(pmgr + offset);
		iounmap(pmgr);
		if (!j613_power_state_active(state))
			return -EBUSY;
	}
	return 0;
}

/* The SRAM image and integer bootargs must match this boot's nub. */
static int j613_pmp_image(struct device_node *pmp)
{
	void __iomem *sram, *asc, *ptd;
	struct resource res;
	uuid_t image, expected;
	u32 offset, size;
	u8 *args;
	unsigned int pos;
	int ret = -EINVAL;

	if (uuid_parse(J613_25G83_PMP_UUID, &expected) ||
	    of_address_to_resource(pmp, 0, &res))
		return -EINVAL;
	sram = of_iomap(pmp, 0);
	if (!sram)
		return -ENOMEM;
	if (resource_size(&res) < 0x234)
		goto out;
	for (pos = 0; pos < sizeof(image.b); pos += 4)
		put_unaligned_le32(readl(sram + 0x214 + pos), image.b + pos);
	offset = readl(sram + 0x22c);
	size = readl(sram + 0x230);
	if (!uuid_equal(&image, &expected) || !size || size > SZ_4K ||
	    size > resource_size(&res) || offset > resource_size(&res) - size || offset & 3)
		goto out;
	args = kmalloc(size, GFP_KERNEL);
	if (!args) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy_fromio(args, sram + offset, size);
	ret = apple_pmp_bootargs_valid(args, size) ? 0 : -EINVAL;
	kfree(args);
out:
	iounmap(sram);
	if (ret)
		return ret;
	asc = of_iomap(pmp, 1);
	if (!asc)
		return -ENOMEM;
	/* A new RTKit session starts only the halted, matching PMP image. */
	ret = readl(asc + 0x44) & BIT(4) ? -EBUSY : 0;
	iounmap(asc);
	if (ret)
		return ret;
	ptd = ioremap_np(0x2d03c0000ULL, 0x14000);
	if (!ptd)
		return -ENOMEM;
	ret = readq(ptd + 0x10) || readq(ptd + 0x1000) ? -EBUSY : 0;
	iounmap(ptd);
	return ret;
}

static int j613_pmp_values(struct device_node *pmp)
{
	struct device_node *values = aurora_chosen_find_node("t8122-pmp");
	struct property *prop, *copy;
	const char *uuid;
	const u8 *table;
	u32 value;
	int length, ret = -EINVAL;

	if (!values)
		return -ENODEV;
	if (of_property_read_u32(values, "apple,board-id", &value) ||
	    of_property_read_u32(values, "apple,dram-vendor-id", &value) ||
	    of_property_read_string(values, "apple,tunable-uuid", &uuid) ||
	    strcmp(uuid, J613_25G83_PMP_UUID))
		goto out;
	table = of_get_property(values, "apple,tunable-ptd-range", &length);
	if (!apple_pmp_ranges_valid(table, length, 0x1000, 0x10800, 0x1080))
		goto out;
	table = of_get_property(values, "apple,tunable-soc-device", &length);
	if (!table || length != 20 * 0x7c ||
	    get_unaligned_le32(table + 11 * 0x7c) != 8 ||
	    memcmp(table + 11 * 0x7c + 0x74, "DISP\0\0\0\0", 8))
		goto out;
	ret = j613_pmp_image(pmp);
	if (ret)
		goto out;
	for_each_property_of_node(values, prop) {
		if (strcmp(prop->name, "apple,board-id") &&
		    strcmp(prop->name, "apple,dram-vendor-id") &&
		    strcmp(prop->name, "apple,dram-capacity") &&
		    !strstarts(prop->name, "apple,tunable-"))
			continue;
		if (!prop->length || prop->length > SZ_64K ||
		    of_property_present(pmp, prop->name)) {
			ret = -EINVAL;
			break;
		}
		copy = kzalloc_obj(*copy);
		if (!copy) {
			ret = -ENOMEM;
			break;
		}
		copy->name = kstrdup(prop->name, GFP_KERNEL);
		copy->value = kmemdup(prop->value, prop->length, GFP_KERNEL);
		copy->length = prop->length;
		if (!copy->name || !copy->value) {
			kfree(copy->name);
			kfree(copy->value);
			kfree(copy);
			ret = -ENOMEM;
			break;
		}
		ret = of_changeset_add_property(&gate, pmp, copy);
		if (ret) {
			kfree(copy->name);
			kfree(copy->value);
			kfree(copy);
		}
		if (ret)
			break;
	}
out:
	of_node_put(values);
	return ret;
}

/* The nodes the coldplug enables, in the order its changeset enables them. */
enum {
	J613_PMP_REPORT,
	J613_PMP_DART,
	J613_PMP_MBOX,
	J613_PMP,
	J613_DCP_DART,
	J613_DISP0_DART,
	J613_DCP_MBOX,
	J613_DISPLAY,		/* these three carry the mapping handoff markers */
	J613_PIODMA,
	J613_DCP,
	J613_NR_NODES,
};

static const struct of_device_id t8122_25g83_pmp_report_match[] = {
	{ .compatible = "apple,t8122-pmp-25g83-report" },
	{ .compatible = "apple,j613-25g83-pmp-report" },
	{}
};

static bool t8122_25g83_pmp_report_compatible(const struct device_node *np)
{
	return np && of_match_node(t8122_25g83_pmp_report_match, np);
}

/*
 * The node named by the single entry of @list in @np, if it is compatible
 * with @compat (when non-NULL) and, for a DART (@stream >= 0), is that DART's
 * stream @stream. Returns NULL otherwise.
 */
static struct device_node *j613_target(const struct device_node *np,
				       const char *list, const char *cells,
				       int stream, const char *compat)
{
	struct of_phandle_args args;

	if (of_count_phandle_with_args(np, list, cells) != 1 ||
	    of_parse_phandle_with_args(np, list, cells, 0, &args))
		return NULL;
	if (args.args_count != (stream < 0 ? 0 : 1) ||
	    (stream >= 0 && args.args[0] != (u32)stream) ||
	    (compat && !of_device_is_compatible(args.np, compat))) {
		of_node_put(args.np);
		return NULL;
	}
	return args.np;
}

/*
 * Finds the display and PMP nodes from nodes[J613_DCP] through the phandles
 * that wire them, and the display subsystem through the "disp0" alias, so
 * that the lookup follows the device tree rather than its node names and
 * places: the profile reuses Asahi's PMP report and mailbox nodes, and the
 * display subsystem sits at the root, outside the simple-bus. A node that is
 * not found stays NULL.
 */
static void j613_resolve(struct device_node **nodes)
{
	struct device_node *dcp = nodes[J613_DCP], *display, *pmp;

	nodes[J613_DCP_DART] = j613_target(dcp, "iommus", "#iommu-cells", 5,
					   "apple,t8122-dart");
	nodes[J613_DCP_MBOX] = j613_target(dcp, "mboxes", "#mbox-cells", -1,
					   "apple,t8122-asc-mailbox");
	nodes[J613_PIODMA] = of_get_child_by_name(dcp, "piodma");

	display = of_find_node_by_path("disp0");
	if (display && !of_device_is_compatible(display, "apple,t8122-display-subsystem")) {
		of_node_put(display);
		display = NULL;
	}
	nodes[J613_DISPLAY] = display;
	if (display)
		nodes[J613_DISP0_DART] = j613_target(display, "iommus", "#iommu-cells",
						     0, "apple,t8122-dart");

	pmp = j613_target(dcp, "apple,pmp", NULL, -1, "apple,t8122-pmp-v2");
	nodes[J613_PMP] = pmp;
	if (!pmp)
		return;
	nodes[J613_PMP_REPORT] = j613_target(pmp, "apple,pmp-report", NULL, -1, NULL);
	if (nodes[J613_PMP_REPORT] && !t8122_25g83_pmp_report_compatible(nodes[J613_PMP_REPORT])) {
		of_node_put(nodes[J613_PMP_REPORT]);
		nodes[J613_PMP_REPORT] = NULL;
	}
	nodes[J613_PMP_DART] = j613_target(pmp, "iommus", "#iommu-cells", 0,
					   "apple,t8122-dart");
	nodes[J613_PMP_MBOX] = j613_target(pmp, "mboxes", "#mbox-cells", -1,
					   "apple,t8122-asc-mailbox");
}

static struct of_changeset external_gate;
static bool external_gate_applied;

/*
 * UPDATE_PROPERTY also inserts an absent property and records its old value
 * for changeset rollback. Firmware DTs may already constrain these suppliers.
 */
static int __init j613_external_update(struct device_node *np, const char *name,
				     const void *value, unsigned int length)
{
	struct property *prop = kzalloc_obj(*prop);
	int ret;

	if (!prop)
		return -ENOMEM;
	prop->name = kstrdup(name, GFP_KERNEL);
	prop->length = length;
	if (length)
		prop->value = kmemdup(value, length, GFP_KERNEL);
	if (!prop->name || (length && !prop->value)) {
		ret = -ENOMEM;
		goto free;
	}
	ret = of_changeset_update_property(&external_gate, np, prop);
	if (!ret)
		return 0;
free:
	kfree(prop->value);
	kfree(prop->name);
	kfree(prop);
	return ret;
}

/* Coldplug also needs the rejection reason for the optional route. */
static const char *t8122_25g83_external_error(struct device_node *np)
{
	const char *error = t8122_25g83_image_error(np);
	u32 marker;

	if (error)
		return error;
	if (of_property_read_u32(np, "apple,j613-25g83-dcpext-handoff", &marker) || marker != 1)
		return "missing native handoff marker";
	if (of_property_read_u32(np, "apple,t8122-dcpext-firmware-ready", &marker) || marker != 1)
		return "missing firmware-ready marker";
	return NULL;
}

static int t8122_25g83_external_request(struct device_node *chosen)
{
	const char *opt;

	if (aurora_chosen_read_string(chosen, "j613-25g83-dcpext", &opt) || strcmp(opt, "1"))
		return -ENOENT;
	return of_machine_is_compatible("apple,j613") ? 0 : -ENODEV;
}

bool dcp_ext26_admitted(struct device_node *np)
{
	struct device_node *chosen = of_find_node_by_path("/chosen");
	int ret = t8122_25g83_external_request(chosen);

	of_node_put(chosen);
	return !ret && !t8122_25g83_external_error(np);
}

/* Optional external transaction; its failure must not unwind the panel. */
static int __init j613_external_gate(struct device_node *display)
{
	struct device_node *chosen, *ext = NULL, *pio = NULL, *report = NULL;
	struct device_node *nodes[9] = {}, *cpu = NULL, *routes = NULL, *route;
	struct of_phandle_args args;
	const char *status, *loader_result;
	const char *reason = "external node or compatible";
	struct property *prop = NULL;
	const void *old;
	__be32 *cells;
	u32 state[4], ready;
	int len, ret = -EINVAL, i, count = 0;
	int request;

	chosen = of_find_node_by_path("/chosen");
	request = t8122_25g83_external_request(chosen);
	if (request == -ENOENT) {
		of_node_put(chosen);
		return 0;
	}
	if (!aurora_chosen_read_string(chosen, "j613-25g83-dcpext-result", &loader_result))
		pr_info("J613 native26 external loader result: %s\n", loader_result);
	else
		pr_info("J613 native26 external loader result: absent or malformed\n");
	of_node_put(chosen);
	if (request)
		return request;
	ext = of_find_node_by_path("dcpext");
	if (!ext)
		ext = of_find_node_by_path("dcpext0");
#define J613_EXT_REQUIRE(test, why) do { \
	if (!(test)) { \
		reason = why; \
		goto out; \
	} \
} while (0)
	J613_EXT_REQUIRE(ext && of_device_is_compatible(ext, "apple,t8122-dcpext"),
			"external node or compatible");
	reason = t8122_25g83_external_error(ext);
	if (reason)
		goto out;
	J613_EXT_REQUIRE(of_property_count_u32_elems(ext, "apple,j613-25g83-dcpext-boot-state") == 4 &&
			!of_property_read_u32_array(ext, "apple,j613-25g83-dcpext-boot-state", state, 4),
			"missing or malformed boot-state");
	J613_EXT_REQUIRE(j613_25g83_external_state(state, 4), "boot-state not powered RUN and locked");
	J613_EXT_REQUIRE(of_property_present(ext, "memory-region"), "missing memory-region");
#undef J613_EXT_REQUIRE
	pr_info("J613 native26 external handoff: identity, markers, boot-state and memory-region accepted\n");
	reason = "PMP/DART/mailbox suppliers";
	nodes[count++] = of_node_get(ext);
	nodes[count++] = j613_target(ext, "iommus", "#iommu-cells", 5, "apple,t8122-dart");
	nodes[count++] = j613_target(ext, "mboxes", "#mbox-cells", -1, "apple,t8122-asc-mailbox");
	pio = of_get_child_by_name(ext, "piodma");
	nodes[count++] = pio ? j613_target(pio, "iommus", "#iommu-cells", 4, "apple,t8122-dart") : NULL;
	nodes[count++] = j613_target(ext, "apple,pmp-report", NULL, -1,
					"apple,t6000-pmp-v2-report-entry");
	if (!nodes[4] || of_property_read_u32(nodes[4], "reg", &ready) || ready != 8 ||
	    of_property_read_bool(nodes[4], "apple,no-ack") || !nodes[1] ||
	    !nodes[3] || nodes[1] == nodes[3])
		goto out;
	reason = "PMP report compatible";
	report = of_get_parent(nodes[4]);
	if (!t8122_25g83_pmp_report_compatible(report))
		goto out;
	reason = "DISPEXT CPU power domain";
	cpu = of_parse_phandle(ext, "power-domains", 0);
	if (!cpu || of_property_read_string(cpu, "label", &status) || strcmp(status, "dispext_cpu") ||
	    !of_property_read_bool(cpu, "apple,firmware-owned"))
		goto out;
	reason = "two crossbar routes";
	if (of_count_phandle_with_args(ext, "mux-controls", "#mux-control-cells") != 2)
		goto out;
	for (i = 0; i < 2; i++) {
		if (of_parse_phandle_with_args(ext, "mux-controls", "#mux-control-cells", i, &args))
			goto out;
		nodes[count++] = args.np;
		if (args.args_count != 1 || args.args[0] ||
		    !of_device_is_compatible(args.np, "apple,t6020-display-crossbar"))
			goto out;
	}
	reason = "supplier must be disabled";
	for (i = 0; i < count; i++) {
		if (!nodes[i] || of_property_read_string(nodes[i], "status", &status) ||
		    strcmp(status, "disabled"))
			goto out;
	}
	reason = "two Type-C route children";
	routes = of_get_child_by_name(ext, "typec-routes");
	if (of_get_child_count(routes) != 2)
		goto out;
	reason = "internal display IOMMU shape";
	old = of_get_property(display, "iommus", &len);
	if (!old || len != 8 || !nodes[3]->phandle)
		goto out;
	reason = "changeset allocation";
	prop = kzalloc_obj(*prop);
	cells = kmalloc(16, GFP_KERNEL);
	if (!prop || !cells) {
		kfree(prop);
		kfree(cells);
		prop = NULL;
		ret = -ENOMEM;
		goto out;
	}
	memcpy(cells, old, 8);
	cells[2] = cpu_to_be32(nodes[3]->phandle);
	cells[3] = 0;
	prop->name = kstrdup("iommus", GFP_KERNEL);
	prop->length = 16;
	prop->value = cells;
	if (!prop->name) {
		kfree(cells);
		kfree(prop);
		ret = -ENOMEM;
		goto out;
	}
	reason = "resource changeset";
	of_changeset_init(&external_gate);
	ret = of_changeset_update_property(&external_gate, display, prop);
	if (!ret)
		ret = j613_external_update(nodes[4], "apple,always-on", NULL, 0);
	for (i = 0; i < count && !ret; i++)
		ret = of_changeset_update_prop_string(&external_gate, nodes[i], "status", "okay");
	for_each_child_of_node(routes, route) {
		if (!ret)
			ret = of_changeset_update_prop_string(&external_gate, route, "status", "okay");
	}
	if (!ret)
		ret = of_changeset_apply(&external_gate);
	if (ret)
		of_changeset_destroy(&external_gate);
	else {
		external_gate_applied = true;
		pr_info("J613 native26 external gate accepted: reserved firmware, DISPEXT12 and both Type-C routes\n");
	}
out:
	if (ret)
		pr_info("J613 native26 external gate refused: %d (%s); internal display retained\n", ret, reason);
	for (i = 0; i < count; i++)
		of_node_put(nodes[i]);
	of_node_put(cpu);
	of_node_put(routes);
	of_node_put(report);
	of_node_put(pio);
	of_node_put(ext);
	return ret;
}

int __init apple_j613_25g83_coldplug(void)
{
	struct device_node *nodes[J613_NR_NODES] = {}, *chosen;
	enum t8122_25g83_panel panel;
	const char *status;
	void __iomem *cpu;
	u32 witness[5];
	unsigned int i;
	int ret;

	if (!of_machine_is_compatible("apple,j613") && !of_machine_is_compatible("apple,j615"))
		return 0;
	if (!apple_j613_display_begin())
		return -ENODEV;

	nodes[J613_DCP] = of_find_node_by_path("dcp");
	ret = apple_t8122_25g83_panel(nodes[J613_DCP], &panel);
	if (ret) {
		/* Unmarked trees belong to the ordinary display gate. */
		if (ret == -ENOENT)
			ret = 0;
		else if (ret == -EPERM)
			pr_info("J615/25G83 display requires /chosen/aurora,%s (or asahi,%s) = \"1\"\n",
				J615_25G83_OPT_IN, J615_25G83_OPT_IN);
		goto out;
	}
	chosen = of_find_node_by_path("/chosen");
	ret = chosen && of_property_count_u32_elems(chosen,
		"apple,j613-25g83-display-clock-adt") == 5 ?
		of_property_read_u32_array(chosen, "apple,j613-25g83-display-clock-adt", witness, 5) : -EINVAL;
	of_node_put(chosen);
	if (ret || !j613_25g83_clock(witness, 5)) {
		ret = -EINVAL;
		goto out;
	}
	j613_resolve(nodes);
	for (i = 0; i < ARRAY_SIZE(nodes); i++) {
		if (!nodes[i]) {
			ret = -ENODEV;
			goto out;
		}
		if (of_property_read_string(nodes[i], "status", &status) ||
		    strcmp(status, "disabled")) {
			ret = -EBUSY;
			goto out;
		}
	}
	if (nodes[J613_DCP_DART] == nodes[J613_DISP0_DART]) {
		ret = -EINVAL;
		goto out;
	}
	if (!apple_t8122_25g83_mapped(nodes[J613_DISPLAY], nodes[J613_PIODMA], nodes[J613_DCP])) {
		ret = -EINVAL;
		goto out;
	}
	ret = j613_power_ready();
	if (ret)
		goto out;
	cpu = of_iomap(nodes[J613_DCP], 0);
	if (!cpu) {
		ret = -ENOMEM;
		goto out;
	}
	ret = readl(cpu + 0x44) & BIT(4) ? 0 : -EBUSY;
	iounmap(cpu);
	if (ret)
		goto out;
	of_changeset_init(&gate);
	ret = j613_pmp_values(nodes[J613_PMP]);
	for (i = 0; i < ARRAY_SIZE(nodes) && !ret; i++)
		ret = of_changeset_update_prop_string(&gate, nodes[i], "status", "okay");
	if (!ret) {
		j613_external_gate(nodes[J613_DISPLAY]);
		display_clock_hz = witness[3];
		ret = of_changeset_apply(&gate);
	}
	if (ret) {
		display_clock_hz = 0;
		if (external_gate_applied) {
			of_changeset_revert(&external_gate);
			of_changeset_destroy(&external_gate);
			external_gate_applied = false;
		}
		of_changeset_destroy(&gate);
	} else {
		display_clock_hz = witness[3];
		pr_info("%s/25G83 display handoff accepted; ADT clock %u Hz\n",
			panel == T8122_25G83_PANEL_15 ? "J615 (experimental)" : "J613",
			display_clock_hz);
	}
out:
	/* Every exit after begin publishes a terminal state, without allocation. */
	apple_j613_display_end(ret ?: (external_gate_applied ? 0 : -ENODEV));
	for (i = 0; i < ARRAY_SIZE(nodes); i++)
		of_node_put(nodes[i]);
	return ret;
}
