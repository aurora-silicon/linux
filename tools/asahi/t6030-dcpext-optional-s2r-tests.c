// SPDX-License-Identifier: GPL-2.0-only
/*
 * Verify apple_sleep_domain_check() treats a disabled/absent sleep DT node as
 * -EOPNOTSUPP (even when /chosen/aurora,s2r-mailbox is present), while keeping
 * -ENODEV (-> -EPROBE_DEFER) when an enabled sleep node has not probed yet,
 * and verify apple,t6030-dcpext continues without external S2R on -EOPNOTSUPP.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef uint64_t resource_size_t;

#define __iomem
#define GFP_KERNEL 0
#define EPROBE_DEFER 517
#define READ_ONCE(x) (x)
#define EXPORT_SYMBOL_GPL(sym)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define EXT272_GATES 12
#define DCP_FIRMWARE_V_27_0 270

enum { EXT272_CPU, EXT272_FE, EXT272_SYS, EXT272_NPS };

struct of_device_id {
	const char *compatible;
	const void *data;
};

struct resource {
	resource_size_t start;
	resource_size_t end;
};

struct device_node {
	const char *name;
	const char *compatible;
	bool available;
	bool has_mailbox;
	bool has_reg;
	u32 reg;
	struct device_node *parent;
	struct device_node *pd;
	bool has_resource;
	struct resource res;
	bool has_ext_idle_power;
	struct device_node *ext_idle_win;
	u32 ext_idle_args[2];
	int ext_idle_nargs;
	bool has_gate_words;
	u32 gate_words[EXT272_GATES];
	int refs;
};

struct of_phandle_args {
	struct device_node *np;
	int args_count;
	u32 args[4];
};

struct device {
	struct device_node *of_node;
};

struct dcp_ext272 {
	void __iomem *gates;
	u32 gate_off[EXT272_GATES];
	u32 ret_ff;
	u32 ret_mem;
	bool fe_first;
	bool has_ret_mem;
	bool has_gates;
	struct device_node *np[EXT272_NPS];
	void __iomem *ps[EXT272_NPS];
};

enum { DPTX_ENDPOINT_V2 = 0x2c, DPAVSERV_ENDPOINT_V2 = 0x2a };

struct apple_dcp_hw_data {
	bool external_processor, desktop_external, ext_session_14_7;
	bool ext_idle_power_required, sink_metadata_edid;
	bool s2r_ext, s2r_dart_save_restore;
	unsigned int dptx_endpoint, dpavserv_endpoint;
	unsigned int firmware_dma_bits;
	unsigned int num_dptx_ports;
	bool afk_name_fallback;
	bool fw_14_7_endpoints;
	bool adopt_live_session;
	bool no_ext_idle;
};

struct apple_dcp {
	struct device *dev;
	struct apple_dcp_hw_data hw;
	struct dcp_ext272 *ext272;
	int fw_compat;
	bool external;
};

struct apple_sleep {
	int ps_offset_ret;
};

static struct apple_sleep *apple_sleep;
static bool apple_sleep_unavailable;

static const struct of_device_id apple_sleep_of_match[] = {
	{ .compatible = "apple,t6030-sleep" },
	{ .compatible = "apple,t6031-sleep" },
	{ .compatible = "apple,t8132-sleep" },
	{ }
};

static struct device_node *fake_chosen;
static struct device_node *fake_nodes[8];
static size_t fake_node_count;

struct devm_action {
	void (*fn)(void *data);
	void *data;
};

static struct devm_action devm_actions[16];
static size_t devm_action_count;
static void *devm_allocs[16];
static size_t devm_alloc_count;
static unsigned int info_count;
static char last_info[256];
static char fake_io_backing;

static void devm_reset(void)
{
	while (devm_action_count > 0) {
		devm_action_count--;
		devm_actions[devm_action_count].fn(devm_actions[devm_action_count].data);
	}
	while (devm_alloc_count > 0) {
		devm_alloc_count--;
		free(devm_allocs[devm_alloc_count]);
	}
}

static void *devm_kzalloc(struct device *dev, size_t size, int gfp)
{
	void *p;

	(void)dev;
	(void)gfp;
	p = calloc(1, size);
	assert(p);
	assert(devm_alloc_count < ARRAY_SIZE(devm_allocs));
	devm_allocs[devm_alloc_count++] = p;
	return p;
}

static int devm_add_action_or_reset(struct device *dev, void (*fn)(void *data), void *data)
{
	(void)dev;
	assert(devm_action_count < ARRAY_SIZE(devm_actions));
	devm_actions[devm_action_count++] = (struct devm_action){
		.fn = fn,
		.data = data,
	};
	return 0;
}

static void dev_info(struct device *dev, const char *fmt, ...)
{
	va_list ap;

	(void)dev;
	info_count++;
	va_start(ap, fmt);
	vsnprintf(last_info, sizeof(last_info), fmt, ap);
	va_end(ap);
}

static struct device_node *of_node_get(struct device_node *np)
{
	if (np)
		np->refs++;
	return np;
}

static void of_node_put(struct device_node *np)
{
	if (!np)
		return;
	assert(np->refs > 0);
	np->refs--;
}

static bool of_device_is_available(const struct device_node *np)
{
	return np && np->available;
}

static bool of_device_is_compatible(const struct device_node *np, const char *compat)
{
	return np && np->compatible && !strcmp(np->compatible, compat);
}

static struct device_node *of_find_node_by_path(const char *path)
{
	if (!strcmp(path, "/chosen") && fake_chosen)
		return of_node_get(fake_chosen);
	return NULL;
}

static bool of_property_present(const struct device_node *np, const char *prop)
{
	if (!np)
		return false;
	if (!strcmp(prop, "aurora,s2r-mailbox"))
		return np->has_mailbox;
	if (!strcmp(prop, "apple,ext-idle-power"))
		return np->has_ext_idle_power;
	if (!strcmp(prop, "apple,gate-words"))
		return np->has_gate_words;
	return false;
}

static bool match_node(const struct device_node *np, const struct of_device_id *matches)
{
	for (; matches && matches->compatible; matches++) {
		if (of_device_is_compatible(np, matches->compatible))
			return true;
	}
	return false;
}

static struct device_node *of_find_matching_node(struct device_node *from,
						 const struct of_device_id *matches)
{
	size_t i = 0;

	if (from) {
		for (i = 0; i < fake_node_count; i++) {
			if (fake_nodes[i] == from) {
				i++;
				break;
			}
		}
		of_node_put(from);
	}
	for (; i < fake_node_count; i++) {
		if (fake_nodes[i] && match_node(fake_nodes[i], matches))
			return of_node_get(fake_nodes[i]);
	}
	return NULL;
}

#define for_each_matching_node(dn, matches) \
	for (dn = of_find_matching_node(NULL, matches); dn; \
	     dn = of_find_matching_node(dn, matches))

static struct device_node *of_parse_phandle(const struct device_node *np,
					    const char *name, int index)
{
	if (!np || index != 0 || strcmp(name, "power-domains"))
		return NULL;
	return of_node_get(np->pd);
}

static int of_property_read_u32(const struct device_node *np, const char *prop, u32 *out)
{
	if (!np || strcmp(prop, "reg") || !np->has_reg)
		return -EINVAL;
	*out = np->reg;
	return 0;
}

static struct device_node *of_get_parent(const struct device_node *np)
{
	if (!np)
		return NULL;
	return of_node_get(np->parent);
}

static int of_address_to_resource(struct device_node *np, int index, struct resource *r)
{
	if (!np || index != 0 || !np->has_resource)
		return -EINVAL;
	*r = np->res;
	return 0;
}

static resource_size_t resource_size(const struct resource *r)
{
	return r->end - r->start + 1;
}

static int of_parse_phandle_with_fixed_args(const struct device_node *np,
					    const char *list_name, int cell_count,
					    int index, struct of_phandle_args *out)
{
	int i;

	if (!np || index != 0 || strcmp(list_name, "apple,ext-idle-power"))
		return -ENOENT;
	if (!np->has_ext_idle_power || !np->ext_idle_win || np->ext_idle_nargs != cell_count)
		return -ENOENT;
	out->np = of_node_get(np->ext_idle_win);
	out->args_count = cell_count;
	for (i = 0; i < cell_count; i++)
		out->args[i] = np->ext_idle_args[i];
	return 0;
}

static int of_property_read_u32_array(const struct device_node *np, const char *prop,
				      u32 *out, size_t sz)
{
	if (!np || strcmp(prop, "apple,gate-words") || !np->has_gate_words || sz != EXT272_GATES)
		return -EINVAL;
	memcpy(out, np->gate_words, sz * sizeof(*out));
	return 0;
}

static void __iomem *dcp_ext272_ioremap(struct device *dev, const struct resource *res,
					resource_size_t start, resource_size_t size)
{
	(void)dev;
	(void)res;
	(void)start;
	(void)size;
	return &fake_io_backing;
}

static void dcp_ext272_put_nodes(void *data)
{
	struct dcp_ext272 *x = data;
	unsigned int i;

	for (i = 0; i < EXT272_NPS; i++)
		of_node_put(x->np[i]);
}

static int sleep_ps_offset(struct apple_sleep *s, struct device_node *pd)
{
	(void)pd;
	return s->ps_offset_ret;
}

/* ACTUAL_SLEEP_FUNCTIONS */

/* ACTUAL_EXT272_FUNCTIONS */

/* ACTUAL_CONFIGURE */

struct fixture {
	struct device_node chosen;
	struct device_node sleep_node;
	struct device_node other_sleep_node;
	struct device_node pmgr;
	struct device_node pd_sys;
	struct device_node pd_fe;
	struct device_node pd_cpu;
	struct device_node ext_win;
	struct device_node dcpext_node;
	struct device dev;
	struct apple_dcp dcp;
};

static void fixture_init(struct fixture *f)
{
	unsigned int i;

	memset(f, 0, sizeof(*f));
	apple_sleep = NULL;
	apple_sleep_unavailable = false;
	info_count = 0;
	last_info[0] = '\0';

	f->chosen = (struct device_node){
		.name = "chosen",
		.available = true,
		.has_mailbox = true,
	};
	f->sleep_node = (struct device_node){
		.name = "sleep-controller",
		.compatible = "apple,t6030-sleep",
		.available = false,
	};
	f->other_sleep_node = (struct device_node){
		.name = "other-sleep",
		.compatible = "apple,t6041-sleep",
		.available = true,
	};
	f->pmgr = (struct device_node){
		.name = "pmgr",
		.available = true,
		.has_resource = true,
		.res = { .start = 0x350700000ULL, .end = 0x350717fffULL },
	};
	f->pd_sys = (struct device_node){
		.name = "ps_dispext0_sys",
		.available = true,
		.has_reg = true,
		.reg = 0x100,
		.parent = &f->pmgr,
	};
	f->pd_fe = (struct device_node){
		.name = "ps_dispext0_fe",
		.available = true,
		.has_reg = true,
		.reg = 0x108,
		.parent = &f->pmgr,
		.pd = &f->pd_sys,
	};
	f->pd_cpu = (struct device_node){
		.name = "ps_dispext0_cpu",
		.available = true,
		.has_reg = true,
		.reg = 0x110,
		.parent = &f->pmgr,
		.pd = &f->pd_fe,
	};
	f->ext_win = (struct device_node){
		.name = "dispext-power",
		.available = true,
		.has_resource = true,
		.res = { .start = 0x350720000ULL, .end = 0x350720fffULL },
		.has_gate_words = true,
	};
	for (i = 0; i < EXT272_GATES; i++)
		f->ext_win.gate_words[i] = 0x100 + i * 4;

	f->dcpext_node = (struct device_node){
		.name = "dcpext",
		.compatible = "apple,t6030-dcpext",
		.available = true,
		.pd = &f->pd_cpu,
		.has_ext_idle_power = true,
		.ext_idle_win = &f->ext_win,
		.ext_idle_args = { 0x36c, 0 },
		.ext_idle_nargs = 1,
	};
	f->dev.of_node = &f->dcpext_node;
	f->dcp.dev = &f->dev;
	f->dcp.fw_compat = DCP_FIRMWARE_V_27_0;
	f->dcp.hw = (struct apple_dcp_hw_data){
		/* ACTUAL_PROFILE */
	};

	fake_chosen = &f->chosen;
	fake_nodes[0] = &f->sleep_node;
	fake_node_count = 1;
}

static void assert_refs_zero(struct fixture *f)
{
	assert(f->chosen.refs == 0);
	assert(f->sleep_node.refs == 0);
	assert(f->other_sleep_node.refs == 0);
	assert(f->pmgr.refs == 0);
	assert(f->pd_sys.refs == 0);
	assert(f->pd_fe.refs == 0);
	assert(f->pd_cpu.refs == 0);
	assert(f->ext_win.refs == 0);
	assert(f->dcpext_node.refs == 0);
}

int main(void)
{
	struct fixture f;
	struct apple_sleep probed = { .ps_offset_ret = 0x110 };

	/* 1. J514s: disabled apple,t6030-sleep + present aurora,s2r-mailbox. */
	fixture_init(&f);
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EOPNOTSUPP);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(!f.dcp.ext272);
	assert(f.dcp.hw.no_ext_idle);
	assert(info_count == 1);
	assert(strstr(last_info, "continuing without external S2R"));
	devm_reset();
	assert_refs_zero(&f);

	/* 2. Disabled apple,t6030-sleep alongside an unrelated enabled sleep node. */
	fixture_init(&f);
	fake_nodes[0] = &f.other_sleep_node;
	fake_nodes[1] = &f.sleep_node;
	fake_node_count = 2;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EOPNOTSUPP);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	/* 3. No sleep DT node at all + present aurora,s2r-mailbox. */
	fixture_init(&f);
	fake_node_count = 0;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EOPNOTSUPP);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	/* 4. J516s before apple_sleep probes: enabled sleep node + mailbox -> defer. */
	fixture_init(&f);
	f.sleep_node.available = true;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -ENODEV);
	assert(dcp_configure_v27_external(&f.dcp) == -EPROBE_DEFER);
	assert(!f.dcp.ext272);
	assert(info_count == 0);
	devm_reset();
	assert_refs_zero(&f);

	/* 5. Enabled sleep node + missing aurora,s2r-mailbox -> -EOPNOTSUPP, continues. */
	fixture_init(&f);
	f.sleep_node.available = true;
	f.chosen.has_mailbox = false;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EOPNOTSUPP);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	/* 6. Enabled sleep node + apple_sleep_unavailable -> -EOPNOTSUPP, continues. */
	fixture_init(&f);
	f.sleep_node.available = true;
	apple_sleep_unavailable = true;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EOPNOTSUPP);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	/* 7. J516s after apple_sleep probes: ext272 S2R is initialized cleanly. */
	fixture_init(&f);
	f.sleep_node.available = true;
	apple_sleep = &probed;
	assert(apple_sleep_domain_check(&f.pd_cpu) == 0);
	assert(dcp_configure_v27_external(&f.dcp) == 0);
	assert(f.dcp.ext272);
	assert(f.dcp.ext272->gates == &fake_io_backing);
	assert(f.dcp.ext272->ret_ff == 0x36c);
	assert(f.dcp.ext272->has_gates);
	assert(info_count == 0);
	devm_reset();
	assert_refs_zero(&f);

	/* 8. Hard failure (-EINVAL from domain check) is propagated, not swallowed. */
	fixture_init(&f);
	f.sleep_node.available = true;
	probed.ps_offset_ret = -EINVAL;
	apple_sleep = &probed;
	assert(apple_sleep_domain_check(&f.pd_cpu) == -EINVAL);
	assert(dcp_configure_v27_external(&f.dcp) == -EINVAL);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	/* 9. With sleep available, the required power window cannot be skipped. */
	fixture_init(&f);
	f.sleep_node.available = true;
	probed.ps_offset_ret = 0x110;
	apple_sleep = &probed;
	f.dcpext_node.has_ext_idle_power = false;
	assert(dcp_configure_v27_external(&f.dcp) == -ENOENT);
	assert(!f.dcp.ext272);
	devm_reset();
	assert_refs_zero(&f);

	printf("t6030-dcpext-optional-s2r: all 9 checks passed\n");
	return 0;
}
