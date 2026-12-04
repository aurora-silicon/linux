/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * T6000 (M1 Pro): the display blocks and the GPU's fabric port taken down for a deep sleep,
 * while the PMP still runs. Included by the T6000 profile, which calls t6000_display_map() from
 * its .map_regs, t6000_sleep_display_off() as its .display_off, t6000_sleep_display_undo() when
 * an entry that ran .display_off is given up before the SoC went down, and
 * t6000_sleep_gpu_port_off() as its .first_stopped, past the last refusal.
 *
 * Their drivers have stopped the display coprocessors that ran (IDLE, CPU stopped) by then.
 * Each block is first dropped from the PMP's device requests and acknowledged, then its power
 * states are lowered. Before a power state goes, the fabric block behind it gets its setup
 * and the fabric handshake. The setup is the device tree's apple,tunable-<block>-fabric list
 * for the block's <block>-fabric reg, each word written whole in the list's order, as macOS
 * writes it when it powers the block up. Linux leaves the blocks at reset values, so there
 * is nothing of the boot loader's to save and write back instead. A display block still up
 * after its waits refuses the sleep, before SEP and the SMC are told.
 *
 * All three blocks go down on every sleep, a display attached or not: disp0 (the internal
 * display) and the external ones, dispext0 and dispext1. The PMGR's sleep engine waits after
 * the commit for what dispext0's fabric handshake sets (0x2922c0044 bit 2, hv trace).
 */

/* Power state words, in the PMGR blocks at 0x28e080000, 0x28e580000 (east), 0x28e680000 (south) */
#define T6000_DISP_PS_PMGR		0x28e080000ULL
#define T6000_DISP_PS_EAST		0x28e580000ULL
#define T6001_DISP_PS_SOUTH		0x28e680000ULL
#define T6000_DISP_PS_LEN		0x1000
#define T6000_GFX_PS			0x3c0	/* east */
#define T6000_AFR_PS			0x28e0801e8ULL
/* The AFR cluster's word (cluster 5) of the PMGR cluster power states */
#define T6000_AFR_CLUSTER_PS		(0x28e098000ULL + 4 * 5)
#define T6001_DISP2_CLUSTER_PS		(0x28e098000ULL + 4 * 7)
#define T6000_AFR_CLUSTER_TARGET	GENMASK(3, 0)
#define T6000_AFR_CLUSTER_UP		BIT(5)
#define T6000_AFR_CLUSTER_BUSY		BIT(4)
#define T6000_AFR_GATE			0x28e5e4000ULL
#define T6001_DISP2_GATE		0x28e0c8800ULL
#define T6000_AFR_GATE_EN		BIT(0)
#define T6000_FABRIC_HS_8014		0x8014
#define T6000_FABRIC_HS_82BC		0x82bc

/*
 * A power-state word as these steps write it, field by field: auto-enable, the auto state, the
 * minimum state, the two latched flags (written back to clear them), the actual state as read
 * back (read-only), and the target. States: on, clock-gated, power-gated.
 */
#define T6000_PS_MIN			GENMASK(19, 16)
#define T6000_PS_ON			0xf
#define T6000_PS_CLKGATE		0x4
#define T6000_PS_OFF			0x0
#define T6000_PSW(en, autostate, min, flags, actual, target)				\
	(((en) ? PS_AUTO_ENABLE : 0) | FIELD_PREP_CONST(PS_AUTO_STATE, autostate) |		\
	 FIELD_PREP_CONST(T6000_PS_MIN, min) | FIELD_PREP_CONST(PS_FLAGS, flags) |		\
	 FIELD_PREP_CONST(PS_ACTUAL, actual) | FIELD_PREP_CONST(PS_TARGET, target))

/* PMP device requests (bits of SOC-DEV-PS-REQ): the GPU's; the displays' are below */
#define T6000_PMP_AGX_ID		9
#define T6000_PMP_ACK_US		200000

/*
 * The display blocks, numbered as the stuck bits count them: block b's CPU word is bit 2 * b,
 * its front end's bit 2 * b + 1, its PMP request bit 16 + b.
 * T6000 has the first 3 blocks (disp0, dispext0, dispext1); T6001 adds South dispext2/dispext3.
 */
enum {
	T6000_DISPEXT0,
	T6000_DISP0,
	T6000_DISPEXT1,
	T6001_DISPEXT2,
	T6001_DISPEXT3,
	T6000_DISP_BLOCKS
};
#define T6000_DISP_NBLOCKS		3
#define T6001_DISP_NBLOCKS		5
#define T6000_DISP_STUCK_PMP(b)		BIT(16 + (b))

static const struct t6000_disp_block {
	const char *name;
	u64 cpu0, fe;
	/* Its fabric block's reg-name, and its setup's apple,tunable-<fabric> */
	const char *fabric;
	/* Its PMP device request */
	unsigned int pmp_id;
	/* North fabric blocks have bridge counters and take the 0x8014/0x82bc handshake */
	bool has_hs;
} t6000_disp_blocks[T6000_DISP_BLOCKS] = {
	[T6000_DISPEXT0] = { "dispext0", 0x28e080280, 0x28e080258, "dispext0-fabric", 13, true },
	[T6000_DISP0] = { "disp0", 0x28e580350, 0x28e580328, "disp0-fabric", 12, true },
	[T6000_DISPEXT1] = { "dispext1", 0x28e0802a8, 0x28e080260, "dispext1-fabric", 14, true },
	[T6001_DISPEXT2] = { "dispext2", 0x28e6801e8, 0x28e6801d0, "dispext2-fabric", 29, false },
	[T6001_DISPEXT3] = { "dispext3", 0x28e680228, 0x28e680210, "dispext3-fabric", 30, false },
};

/* macOS's order, disp0, dispext0, dispext1 (and South dispext2, dispext3 on T6001) */
static const u8 t6000_disp_order[] = {
	T6000_DISP0, T6000_DISPEXT0, T6000_DISPEXT1, T6001_DISPEXT2, T6001_DISPEXT3
};

/* macOS's AFR power state writes after GFX goes down, in order */
static const u32 t6000_gfx_afr_down[] = {
	T6000_PSW(0, T6000_PS_CLKGATE, T6000_PS_CLKGATE, 0, T6000_PS_CLKGATE, T6000_PS_ON),
	T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 3, T6000_PS_ON, T6000_PS_ON),
	T6000_PSW(1, T6000_PS_ON, T6000_PS_CLKGATE, 0, T6000_PS_ON, T6000_PS_ON),
	T6000_PSW(1, T6000_PS_CLKGATE, T6000_PS_ON, 2, T6000_PS_CLKGATE, T6000_PS_ON),
	T6000_PSW(0, T6000_PS_ON, T6000_PS_ON, 2, T6000_PS_ON, T6000_PS_ON),
	T6000_PSW(0, T6000_PS_CLKGATE, T6000_PS_CLKGATE, 3, T6000_PS_CLKGATE, T6000_PS_OFF),
};

static struct t6000_display {
	void __iomem *pmgr_ps;
	void __iomem *east_ps;
	void __iomem *south_ps;
	void __iomem *afr_ps;
	void __iomem *afr_cluster;
	void __iomem *afr_gate;
	void __iomem *disp2_cluster;
	void __iomem *disp2_gate;
	void __iomem *gfx_blk;
	void __iomem *disp_blk[T6000_DISP_BLOCKS];
	unsigned int nblocks;
	/* Their setups, from the device tree */
	struct apple_tunable *gfx_setup;
	struct apple_tunable *disp_setup[T6000_DISP_BLOCKS];
	/* The PMP report and each display block's entry in it */
	struct device_node *pmp_report;
	struct device_node *pmp_entry[T6000_DISP_BLOCKS];

	/*
	 * What the last lowering changed, for t6000_sleep_display_undo(): the PMP requests it
	 * dropped that were up. The AFR cluster word as it was is the profile's
	 * t6000_sleep.afr_cl_pre: its quiesce restore after a wake uses it too.
	 */
	u64 ptd_dropped;
	bool undo_due;
	/* The blocks whose entry is dropped here, not by the PMP's own suspend */
	unsigned long owned;
	/* The blocks that went down in this attempt: a sleep given up then raises them again */
	unsigned long cycled;
	/* The blocks whose display coprocessor its driver has parked, until it starts it again */
	unsigned long parked;
	/*
	 * GFX and AFR as the commit found them, before the GPU's port went down, for the wake:
	 * genpd keeps both on across a sleep whose commit stops the GPU's firmware.
	 */
	u32 gfx_commit, afr_commit;
	bool gpu_port_down;

	/* For the report */
	u32 gfx_stuck, disp_stuck;
	u32 gfx_seen[4], disp_read[2 * T6000_DISP_BLOCKS];
} t6000_display;

static void __iomem *t6000_display_ioremap(struct apple_sleep *s, phys_addr_t pa, size_t len)
{
	void __iomem *base = ioremap_np(pa, len);

	if (base && devm_add_action_or_reset(s->dev, apple_sleep_iounmap, (void __force *)base))
		return NULL;
	return base;
}

/*
 * A fabric block, the sleep node's reg @name, and its setup, apple,tunable-@name: bounded by
 * that reg. Without either the profile does not probe, as no block is written without its
 * setup.
 */
static void __iomem *t6000_fabric_map(struct apple_sleep *s, const char *name,
				      struct apple_tunable **setup)
{
	struct resource *res;
	char prop[40];
	size_t i;

	res = platform_get_resource_byname(to_platform_device(s->dev), IORESOURCE_MEM, name);
	if (!res) {
		dev_err(s->dev, "T6000: no %s reg\n", name);
		return NULL;
	}
	snprintf(prop, sizeof(prop), "apple,tunable-%s", name);
	*setup = devm_apple_tunable_parse(s->dev, s->dev->of_node, prop, res);
	if (IS_ERR(*setup)) {
		dev_err(s->dev, "T6000: %s: %pe\n", prop, *setup);
		*setup = NULL;
		return NULL;
	}
	for (i = 0; i < (*setup)->sz; i++) {
		if ((*setup)->values[i].mask != U32_MAX) {
			dev_err(s->dev, "T6000: %s: entry %zu is not a whole word\n", prop, i);
			*setup = NULL;
			return NULL;
		}
	}
	return t6000_display_ioremap(s, res->start, resource_size(res));
}

/*
 * A fabric block's setup, in the list's order, each word written as listed. Nothing in the
 * block is read: it is at reset, and a read there is not part of the sequence that is known
 * to work while the block powers down. apple_tunable_apply() would read each word first and
 * skip the ones that already hold the value, among them the stage words written again.
 */
static void t6000_fabric_setup(void __iomem *blk, const struct apple_tunable *setup)
{
	size_t i;

	for (i = 0; i < setup->sz; i++)
		writel(setup->values[i].value, blk + setup->values[i].offset);
}

static int t6000_display_map(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	struct device_node *np;
	unsigned int b;
	u32 id;

	/* Inside the sleep node's "ps", "ps-east", and (on T6001) "ps-south" */
	d->pmgr_ps = s->ps + (T6000_DISP_PS_PMGR - T6000_PS_BASE);
	d->east_ps = t6000_sleep.ps_east + (T6000_DISP_PS_EAST - T6000_PS_EAST_BASE);
	d->south_ps = t6000_sleep.is_t6001 ? t6000_sleep.ps_south : NULL;
	d->nblocks = t6000_sleep.is_t6001 ? T6001_DISP_NBLOCKS : T6000_DISP_NBLOCKS;
	d->afr_ps = s->ps + (T6000_AFR_PS - T6000_PS_BASE);
	d->afr_cluster = s->ps + (T6000_AFR_CLUSTER_PS - T6000_PS_BASE);
	d->afr_gate = t6000_display_ioremap(s, T6000_AFR_GATE, 4);
	d->disp2_cluster = t6000_sleep.is_t6001 ?
			   (s->ps + (T6001_DISP2_CLUSTER_PS - T6000_PS_BASE)) : NULL;
	d->disp2_gate = t6000_sleep.is_t6001 ?
			t6000_display_ioremap(s, T6001_DISP2_GATE, 4) : NULL;
	d->gfx_blk = t6000_fabric_map(s, "gfx-fabric", &d->gfx_setup);
	if (!d->gfx_blk)
		return -ENODEV;
	for (b = 0; b < d->nblocks; b++) {
		d->disp_blk[b] = t6000_fabric_map(s, t6000_disp_blocks[b].fabric,
						  &d->disp_setup[b]);
		if (!d->disp_blk[b])
			return -ENODEV;
	}
	if (!d->pmgr_ps || !d->east_ps || (t6000_sleep.is_t6001 && !d->south_ps))
		return -ENOMEM;

	/* Kept for good, as the report is */
	d->pmp_report = of_find_compatible_node(NULL, NULL, "apple,t6000-pmp-v2-report");
	for_each_child_of_node(d->pmp_report, np) {
		if (of_property_read_u32(np, "reg", &id))
			continue;
		for (b = 0; b < d->nblocks; b++)
			if (id == t6000_disp_blocks[b].pmp_id && !d->pmp_entry[b])
				d->pmp_entry[b] = of_node_get(np);
	}
	for (b = 0; b < d->nblocks; b++)
		if (!d->pmp_entry[b])
			dev_warn(s->dev,
				 "T6000: no PMP report entry for %s, not held for the commit\n",
				 t6000_disp_blocks[b].name);

	return 0;
}

/* A display block's power word, or NULL */
static void __iomem *t6000_disp_ps(struct t6000_display *d, u64 pa)
{
	if (pa >= T6000_DISP_PS_PMGR && pa < T6000_DISP_PS_PMGR + T6000_DISP_PS_LEN)
		return d->pmgr_ps ? d->pmgr_ps + (pa - T6000_DISP_PS_PMGR) : NULL;
	if (pa >= T6000_DISP_PS_EAST && pa < T6000_DISP_PS_EAST + T6000_DISP_PS_LEN)
		return d->east_ps ? d->east_ps + (pa - T6000_DISP_PS_EAST) : NULL;
	if (pa >= T6001_DISP_PS_SOUTH && pa < T6001_DISP_PS_SOUTH + T6000_DISP_PS_LEN)
		return d->south_ps ? d->south_ps + (pa - T6001_DISP_PS_SOUTH) : NULL;
	return NULL;
}

/* The display block whose CPU power word is @pd (a PMGR power-state node), or -1 */
static int t6000_disp_block_of(struct device_node *pd)
{
	struct device_node *parent = of_get_parent(pd);
	struct resource res;
	unsigned int b;
	int found = -1;
	u32 off;

	if (parent && !of_address_to_resource(parent, 0, &res) &&
	    !of_property_read_u32(pd, "reg", &off))
		for (b = 0; b < t6000_display.nblocks; b++)
			if (res.start + off == t6000_disp_blocks[b].cpu0)
				found = b;
	of_node_put(parent);
	return found;
}

/*
 * The GPU's fabric port as macOS leaves it for the sleep: the AFR cluster, AFR and GFX up, the
 * PMP's GFX request raised so that GFX stays up, the fabric block set up, the request dropped
 * again, the fabric handshake, then GFX and AFR down. Linux otherwise reaches the sleep with
 * GFX at 0xf000b00. Nothing here refuses the sleep: what got stuck is only reported.
 */
static void t6000_sleep_gfx_down(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	void __iomem *gfx = d->east_ps + T6000_GFX_PS;
	bool was = false;
	unsigned int j;
	int ret;
	u32 v;

	d->gfx_stuck = 0;
	t6000_sleep.afr_cl_valid = false;
	if (!d->gfx_blk || !d->afr_ps || !d->pmp_report)
		return;
	d->gfx_seen[0] = readl(gfx);
	d->gfx_seen[1] = readl(d->afr_ps);
	/* The AFR cluster up first: 0xf, it reads back 0x2f once up, then 0x2f */
	if (d->afr_cluster) {
		t6000_sleep.afr_cl_pre = readl(d->afr_cluster);
		t6000_sleep.afr_cl_valid = true;
		writel(FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_ON), d->afr_cluster);
		if (readl_poll_timeout_atomic(d->afr_cluster, v, v & T6000_AFR_CLUSTER_UP, 1, 50000))
			d->gfx_stuck |= BIT(6);
		writel(T6000_AFR_CLUSTER_UP | FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_ON),
		       d->afr_cluster);
	}
	if (d->afr_gate)
		writel(T6000_AFR_GATE_EN, d->afr_gate);
	/* AFR on, with clock gating as its floor, then auto */
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_OFF), d->afr_ps);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), d->afr_ps);
	writel(T6000_PSW(1, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), d->afr_ps);
	if (readl_poll_timeout_atomic(d->afr_ps, v, FIELD_GET(PS_ACTUAL, v), 1, 50000))
		d->gfx_stuck |= BIT(0);
	/* GFX on, then auto */
	writel(T6000_PSW(0, T6000_PS_ON, 0, 0, 0, T6000_PS_OFF), gfx);
	writel(T6000_PSW(0, T6000_PS_ON, 0, 0, 0, T6000_PS_ON), gfx);
	writel(T6000_PSW(1, T6000_PS_ON, 0, 0, 0, T6000_PS_ON), gfx);
	/* GFX reaches 4, and the PMP drops it again unless its request is up: raise that first. */
	ret = apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_AGX_ID, true,
					     T6000_PMP_ACK_US, &was);
	if (was)
		d->ptd_dropped |= BIT_ULL(T6000_PMP_AGX_ID);
	if (ret)
		d->gfx_stuck |= BIT(2);
	/* The fabric block is in the GFX domain: never write it unpowered. */
	if (readl_poll_timeout_atomic(gfx, v, FIELD_GET(PS_ACTUAL, v), 1, 50000)) {
		d->gfx_stuck |= BIT(1);
	} else {
		t6000_fabric_setup(d->gfx_blk, d->gfx_setup);
	}
	if (apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_AGX_ID, false,
					   T6000_PMP_ACK_US, NULL))
		d->gfx_stuck |= BIT(3);
	if (!(d->gfx_stuck & BIT(1)) && FIELD_GET(PS_ACTUAL, readl(gfx))) {
		writel(1, d->gfx_blk + T6000_FABRIC_HS_8014);
		writel(1, d->gfx_blk + T6000_FABRIC_HS_82BC);
		writel(2, d->gfx_blk + T6000_FABRIC_HS_82BC);
		writel(4, d->gfx_blk + T6000_FABRIC_HS_82BC);
	} else {
		d->gfx_stuck |= BIT(7);
	}
	/* GFX off: auto off, then power-gated with the latched flags cleared */
	writel(T6000_PSW(0, T6000_PS_ON, 0, 0, T6000_PS_ON, T6000_PS_ON), gfx);
	writel(T6000_PSW(0, T6000_PS_ON, 0, 3, T6000_PS_ON, T6000_PS_OFF), gfx);
	if (readl_poll_timeout_atomic(gfx, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->gfx_stuck |= BIT(4);
	d->gfx_seen[2] = v;
	for (j = 0; j < ARRAY_SIZE(t6000_gfx_afr_down); j++)
		writel(t6000_gfx_afr_down[j], d->afr_ps);
	if (readl_poll_timeout_atomic(d->afr_ps, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->gfx_stuck |= BIT(5);
	d->gfx_seen[3] = v;
	if (d->afr_gate)
		writel(0, d->afr_gate);
	if (d->afr_cluster)
		writel(FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_OFF), d->afr_cluster);
	dev_dbg(s->dev, "T6000: GFX down: stuck %#x, gfx %#x -> %#x, afr %#x -> %#x\n",
		d->gfx_stuck, d->gfx_seen[0], d->gfx_seen[2], d->gfx_seen[1], d->gfx_seen[3]);
}

/*
 * The display blocks in @blocks, in macOS's order (hv trace, macOS 13.7.8 sleep entry). Per
 * block: the fabric block's setup, the PMP's request for the
 * block dropped and acknowledged within 200 ms, as macOS waits, the CPU's power state, the
 * fabric handshake (+0x8014 = 1, +0x82bc = 1, 2, 4), then the front end's power state. The
 * fabric block only answers while the front end has power: a write to it otherwise is an
 * SError. The request word only: the report's books keep the block on, as the PMP's wake
 * rewrites them.
 */
static void t6000_sleep_disp_down(struct apple_sleep *s, unsigned long blocks)
{
	struct t6000_display *d = &t6000_display;
	unsigned int k, b;
	u32 v;

	d->ptd_dropped = 0;
	d->cycled |= blocks;
	d->disp_stuck = 0;
	for (k = 0; k < ARRAY_SIZE(t6000_disp_order); k++) {
		const struct t6000_disp_block *db;
		void __iomem *cpu0, *fe, *blk;

		b = t6000_disp_order[k];
		if (b >= d->nblocks || !(blocks & BIT(b)))
			continue;
		db = &t6000_disp_blocks[b];
		cpu0 = t6000_disp_ps(d, db->cpu0);
		fe = t6000_disp_ps(d, db->fe);
		if (!cpu0 || !fe)
			continue;

		blk = d->disp_blk[b];
		if (blk && !FIELD_GET(PS_ACTUAL, readl(fe)))
			blk = NULL;
		if (blk)
			t6000_fabric_setup(blk, d->disp_setup[b]);
		if (d->pmp_report) {
			bool was = false;

			if (apple_pmp_report_sleep_request(d->pmp_report, db->pmp_id, false,
							   T6000_PMP_ACK_US, &was))
				d->disp_stuck |= T6000_DISP_STUCK_PMP(b);
			if (was)
				d->ptd_dropped |= BIT_ULL(db->pmp_id);
		}
		/* The CPU off: auto off, then power-gated with the latched flags cleared */
		writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, T6000_PS_ON, T6000_PS_ON),
		       cpu0);
		writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 3, T6000_PS_ON, T6000_PS_OFF),
		       cpu0);
		if (readl_poll_timeout_atomic(cpu0, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
			d->disp_stuck |= BIT(2 * b);
		d->disp_read[2 * b] = readl(cpu0);

		blk = db->has_hs ? d->disp_blk[b] : NULL;
		if (blk && !FIELD_GET(PS_ACTUAL, readl(fe)))
			blk = NULL;
		if (blk) {
			writel(1, blk + T6000_FABRIC_HS_8014);
			writel(1, blk + T6000_FABRIC_HS_82BC);
			writel(2, blk + T6000_FABRIC_HS_82BC);
			writel(4, blk + T6000_FABRIC_HS_82BC);
		}
		/* The front end power-gated, the latched flags cleared */
		writel(T6000_PSW(0, 0, 0, 3, T6000_PS_ON, T6000_PS_OFF), fe);
		if (readl_poll_timeout_atomic(fe, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
			d->disp_stuck |= BIT(2 * b + 1);
		d->disp_read[2 * b + 1] = readl(fe);
	}
	dev_dbg(s->dev, "T6000: displays down (%u): stuck %#x, ps %#x %#x %#x %#x %#x %#x %#x %#x %#x %#x\n",
		d->nblocks, d->disp_stuck, d->disp_read[0], d->disp_read[1], d->disp_read[2],
		d->disp_read[3], d->disp_read[4], d->disp_read[5], d->disp_read[6],
		d->disp_read[7], d->disp_read[8], d->disp_read[9]);
}

/*
 * Every display block, before the SMC is told. A display block that stays up refuses the sleep:
 * the SoC must never go down around it. The GPU's port is not among them: it goes down only
 * past the last refusal, see t6000_sleep_gpu_port_off().
 */
/*
 * T6001 South display blocks (dispext2, dispext3) and DISPLAY2 cluster (cl[7]):
 * on Linux they stay uninitialized/off at boot while cl[7] stays at 0x2f, so
 * quiesce leaves cl[7] stuck BUSY (0x10). Match macOS 27.2 (Capture 1
 * idx=16735..16768): raise cl[7], disp2-tvm, dispext2 and dispext3 with PMP
 * requests 29/30, apply both South AXI2AF setups and 0x8014/0x82bc handshakes
 * while their front ends have power, lower dispext3 then dispext2, clear
 * disp2-tvm, and drop cl[7] to 0.
 */
static void t6001_sleep_disp2_down(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	const struct t6000_disp_block *db2 = &t6000_disp_blocks[T6001_DISPEXT2];
	const struct t6000_disp_block *db3 = &t6000_disp_blocks[T6001_DISPEXT3];
	void __iomem *fe2, *cpu2, *fe3, *cpu3;
	u32 v, cl7_post = 0, s2_stuck = 0;

	if (!t6000_sleep.is_t6001 || !d->south_ps || !d->disp2_cluster || !d->pmp_report)
		return;
	fe2 = t6000_disp_ps(d, db2->fe);
	cpu2 = t6000_disp_ps(d, db2->cpu0);
	fe3 = t6000_disp_ps(d, db3->fe);
	cpu3 = t6000_disp_ps(d, db3->cpu0);
	if (!fe2 || !cpu2 || !fe3 || !cpu3)
		return;

	t6000_sleep.disp2_cl_pre = readl(d->disp2_cluster);
	t6000_sleep.disp2_cl_valid = true;
	writel(FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_ON), d->disp2_cluster);
	if (readl_poll_timeout_atomic(d->disp2_cluster, v, v & T6000_AFR_CLUSTER_UP, 1, 50000))
		s2_stuck |= BIT(0);
	writel(T6000_AFR_CLUSTER_UP | FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_ON),
	       d->disp2_cluster);
	if (d->disp2_gate)
		writel(T6000_AFR_GATE_EN, d->disp2_gate);

	/* Raise dispext2 */
	writel(T6000_PSW(0, 0, 0, 0, 0, T6000_PS_ON), fe2);
	if (readl_poll_timeout_atomic(fe2, v, FIELD_GET(PS_ACTUAL, v) == T6000_PS_ON, 1, 50000))
		s2_stuck |= BIT(1);
	writel(T6000_PSW(1, 0, 0, 0, 0, T6000_PS_ON), fe2);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_OFF), cpu2);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), cpu2);
	writel(T6000_PSW(1, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), cpu2);
	if (apple_pmp_report_sleep_request(d->pmp_report, db2->pmp_id, true,
					   T6000_PMP_ACK_US, NULL))
		s2_stuck |= BIT(2);
	if (readl_poll_timeout_atomic(cpu2, v, FIELD_GET(PS_ACTUAL, v) == T6000_PS_ON, 1, 50000))
		s2_stuck |= BIT(3);
	if (d->disp_blk[T6001_DISPEXT2] && FIELD_GET(PS_ACTUAL, readl(fe2)))
		t6000_fabric_setup(d->disp_blk[T6001_DISPEXT2], d->disp_setup[T6001_DISPEXT2]);

	/* Raise dispext3 */
	writel(T6000_PSW(0, 0, 0, 0, 0, T6000_PS_ON), fe3);
	if (readl_poll_timeout_atomic(fe3, v, FIELD_GET(PS_ACTUAL, v) == T6000_PS_ON, 1, 50000))
		s2_stuck |= BIT(4);
	writel(T6000_PSW(1, 0, 0, 0, 0, T6000_PS_ON), fe3);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_OFF), cpu3);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), cpu3);
	writel(T6000_PSW(1, T6000_PS_ON, T6000_PS_CLKGATE, 0, 0, T6000_PS_ON), cpu3);
	if (apple_pmp_report_sleep_request(d->pmp_report, db3->pmp_id, true,
					   T6000_PMP_ACK_US, NULL))
		s2_stuck |= BIT(5);
	if (readl_poll_timeout_atomic(cpu3, v, FIELD_GET(PS_ACTUAL, v) == T6000_PS_ON, 1, 50000))
		s2_stuck |= BIT(6);
	if (d->disp_blk[T6001_DISPEXT3] && FIELD_GET(PS_ACTUAL, readl(fe3)))
		t6000_fabric_setup(d->disp_blk[T6001_DISPEXT3], d->disp_setup[T6001_DISPEXT3]);

	/*
	 * South dispext2/dispext3 have no Linux DCP driver yet, so their
	 * firmware-owned sub-domains (BE, DP, GP0, GP1, PPP, DSC) remain
	 * powered on (0x3ff / 0x1f0003ff) and keep DISPLAY2 (cl[7]) BUSY.
	 * Power them down (children before BE, before FE) before lowering FE.
	 */
	{
		static const struct {
			u32 off;
			u32 val;
		} e3_subs[] = {
			{ 0x248, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
			{ 0x220, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
			{ 0x230, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x238, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x240, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x218, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
		};
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(e3_subs); i++) {
			void __iomem *r = d->south_ps + e3_subs[i].off;

			writel(e3_subs[i].val, r);
			if (readl_poll_timeout_atomic(r, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
				s2_stuck |= BIT(8 + i);
		}
	}

	/* Lower dispext3 first, with fabric handshake while fe3 is powered */
	if (apple_pmp_report_sleep_request(d->pmp_report, db3->pmp_id, false,
					   T6000_PMP_ACK_US, NULL))
		d->disp_stuck |= T6000_DISP_STUCK_PMP(T6001_DISPEXT3);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, T6000_PS_ON, T6000_PS_ON), cpu3);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 3, T6000_PS_ON, T6000_PS_OFF), cpu3);
	if (readl_poll_timeout_atomic(cpu3, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= BIT(2 * T6001_DISPEXT3);
	d->disp_read[2 * T6001_DISPEXT3] = readl(cpu3);
	if (d->disp_blk[T6001_DISPEXT3] && FIELD_GET(PS_ACTUAL, readl(fe3))) {
		writel(1, d->disp_blk[T6001_DISPEXT3] + T6000_FABRIC_HS_8014);
		writel(1, d->disp_blk[T6001_DISPEXT3] + T6000_FABRIC_HS_82BC);
		writel(2, d->disp_blk[T6001_DISPEXT3] + T6000_FABRIC_HS_82BC);
		writel(4, d->disp_blk[T6001_DISPEXT3] + T6000_FABRIC_HS_82BC);
	}
	writel(T6000_PSW(0, 0, 0, 3, T6000_PS_ON, T6000_PS_OFF), fe3);
	if (readl_poll_timeout_atomic(fe3, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= BIT(2 * T6001_DISPEXT3 + 1);
	d->disp_read[2 * T6001_DISPEXT3 + 1] = readl(fe3);

	/* Power down dispext2 sub-domains (children before BE, before FE) */
	{
		static const struct {
			u32 off;
			u32 val;
		} e2_subs[] = {
			{ 0x208, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
			{ 0x1e0, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
			{ 0x1f0, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x1f8, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x200, T6000_PSW(0, T6000_PS_ON, 0, 3, 0, T6000_PS_OFF) },
			{ 0x1d8, T6000_PSW(0, 0, 0, 3, 0, T6000_PS_OFF) },
		};
		unsigned int i;

		for (i = 0; i < ARRAY_SIZE(e2_subs); i++) {
			void __iomem *r = d->south_ps + e2_subs[i].off;

			writel(e2_subs[i].val, r);
			if (readl_poll_timeout_atomic(r, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
				s2_stuck |= BIT(16 + i);
		}
	}

	/* Lower dispext2 second, with fabric handshake while fe2 is powered */
	if (apple_pmp_report_sleep_request(d->pmp_report, db2->pmp_id, false,
					   T6000_PMP_ACK_US, NULL))
		d->disp_stuck |= T6000_DISP_STUCK_PMP(T6001_DISPEXT2);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 0, T6000_PS_ON, T6000_PS_ON), cpu2);
	writel(T6000_PSW(0, T6000_PS_ON, T6000_PS_CLKGATE, 3, T6000_PS_ON, T6000_PS_OFF), cpu2);
	if (readl_poll_timeout_atomic(cpu2, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= BIT(2 * T6001_DISPEXT2);
	d->disp_read[2 * T6001_DISPEXT2] = readl(cpu2);
	if (d->disp_blk[T6001_DISPEXT2] && FIELD_GET(PS_ACTUAL, readl(fe2))) {
		writel(1, d->disp_blk[T6001_DISPEXT2] + T6000_FABRIC_HS_8014);
		writel(1, d->disp_blk[T6001_DISPEXT2] + T6000_FABRIC_HS_82BC);
		writel(2, d->disp_blk[T6001_DISPEXT2] + T6000_FABRIC_HS_82BC);
		writel(4, d->disp_blk[T6001_DISPEXT2] + T6000_FABRIC_HS_82BC);
	}
	writel(T6000_PSW(0, 0, 0, 3, T6000_PS_ON, T6000_PS_OFF), fe2);
	if (readl_poll_timeout_atomic(fe2, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= BIT(2 * T6001_DISPEXT2 + 1);
	d->disp_read[2 * T6001_DISPEXT2 + 1] = readl(fe2);

	if (d->disp2_gate) {
		writel(0, d->disp2_gate);
		readl(d->disp2_gate);
	}
	writel(FIELD_PREP(T6000_AFR_CLUSTER_TARGET, T6000_PS_OFF), d->disp2_cluster);
	readl_poll_timeout_atomic(d->disp2_cluster, cl7_post, !(cl7_post & T6000_AFR_CLUSTER_BUSY),
				  1, 10000);
	dev_dbg(s->dev, "T6001: disp2 down: cl7 %#x -> %#x, stuck %#x, e2 %#x/%#x, e3 %#x/%#x\n",
		t6000_sleep.disp2_cl_pre, cl7_post, s2_stuck,
		d->disp_read[2 * T6001_DISPEXT2 + 1], d->disp_read[2 * T6001_DISPEXT2],
		d->disp_read[2 * T6001_DISPEXT3 + 1], d->disp_read[2 * T6001_DISPEXT3]);
}

static int t6000_sleep_display_off(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	unsigned int b;

	if (!d->pmgr_ps || !d->east_ps)
		return -ENODEV;
	d->undo_due = true;
	t6000_sleep_disp_down(s, GENMASK(T6000_DISP_NBLOCKS - 1, 0));
	if (t6000_sleep.is_t6001)
		t6001_sleep_disp2_down(s);
	if (d->disp_stuck) {
		for (b = 0; b < d->nblocks - 1; b++)
			if (d->disp_stuck &
			    (BIT(2 * b) | BIT(2 * b + 1) | T6000_DISP_STUCK_PMP(b)))
				break;
		dev_err(s->dev, "%s did not power down (%#x), not sleeping\n",
			t6000_disp_blocks[b].name, d->disp_stuck);
		return -EBUSY;
	}

	return 0;
}

/*
 * The GPU's fabric port, right after the commit's first pass of coprocessor stops, in which the
 * GPU's driver stopped its firmware (apple_sleep_coproc_register_first()). macOS takes it down
 * before the display blocks; here it waits for the GPU's stop, which comes only once nothing can
 * refuse the sleep any more, so a sleep given up before that leaves the GPU running and its port
 * as its driver had it. Still before the PMP's stop and the SoC's last words.
 */
static void t6000_sleep_gpu_port_off(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;

	if (!d->east_ps || !d->afr_ps)
		return;
	d->gfx_commit = readl(d->east_ps + T6000_GFX_PS);
	d->afr_commit = readl(d->afr_ps);
	d->gpu_port_down = true;
	t6000_sleep_gfx_down(s);
}

/*
 * After a sleep whose commit took the GPU's port down: AFR, then GFX, back as the commit found
 * them, before any device resumes and before the GPU's driver starts its firmware again. genpd
 * counted both on across the sleep and writes neither again; with them on, the media blocks
 * under AFR come back through genpd as before.
 */
static void t6000_sleep_gpu_port_back(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	void __iomem *gfx = d->east_ps + T6000_GFX_PS;
	int ret;

	if (!d->gpu_port_down)
		return;
	d->gpu_port_down = false;
	ret = sleep_ps_restore(d->afr_ps, d->afr_commit);
	if (!ret)
		ret = sleep_ps_restore(gfx, d->gfx_commit);
	if (ret)
		dev_warn(s->dev, "T6000: GPU port not back after the sleep: gfx %#x (was %#x), afr %#x (was %#x)\n",
			 readl(gfx), d->gfx_commit, readl(d->afr_ps), d->afr_commit);
	else
		dev_dbg(s->dev, "T6000: GPU port back: gfx %#x, afr %#x\n", readl(gfx),
			readl(d->afr_ps));
}

/*
 * An entry given up after t6000_sleep_display_off() and before the SoC went down. A running
 * PMP keeps a block down until its request is up again; a stopped one gets its requests back
 * when it starts. The AFR cluster word goes back to what it was. Raising the power states the
 * entry lowered is left to the profile's restore of every power state, after this.
 */
static void t6000_sleep_display_undo(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	unsigned long dropped = d->ptd_dropped;
	u64 failed = 0;
	unsigned int id;
	u32 v;

	if (!d->undo_due)
		return;
	d->undo_due = false;
	d->ptd_dropped = 0;
	for_each_set_bit(id, &dropped, BITS_PER_LONG)
		if (apple_pmp_report_sleep_request(d->pmp_report, id, true, T6000_PMP_ACK_US, NULL))
			failed |= BIT_ULL(id);
	if (failed)
		dev_warn(s->dev, "T6000: PMP did not take device requests %#llx back\n", failed);
	if (d->afr_cluster && t6000_sleep.afr_cl_valid) {
		if ((readl(d->afr_cluster) ^ t6000_sleep.afr_cl_pre) & T6000_AFR_CLUSTER_TARGET)
			writel(t6000_sleep.afr_cl_pre, d->afr_cluster);
		readl_poll_timeout_atomic(d->afr_cluster, v, !(v & T6000_AFR_CLUSTER_BUSY), 1,
					  10000);
		t6000_sleep.afr_cl_valid = false;
	}
	if (d->disp2_cluster && t6000_sleep.disp2_cl_valid) {
		if ((readl(d->disp2_cluster) ^ t6000_sleep.disp2_cl_pre) & T6000_AFR_CLUSTER_TARGET)
			writel(t6000_sleep.disp2_cl_pre, d->disp2_cluster);
		readl_poll_timeout_atomic(d->disp2_cluster, v, !(v & T6000_AFR_CLUSTER_BUSY), 1,
					  10000);
		t6000_sleep.disp2_cl_valid = false;
	}
	dev_info(s->dev, "sleep given up, powering the displays back up\n");
}

/*
 * The display blocks' requests are dropped by t6000_sleep_disp_down(), in .enter: the PMP's
 * own suspend_late must leave them, or a block's request drops while its coprocessor still
 * runs. From the profile's .begin to its .finish; a failure leaves none held.
 */
static int t6000_display_own(struct apple_sleep *s, bool own)
{
	struct t6000_display *d = &t6000_display;
	unsigned int b;
	int ret;

	for (b = 0; b < d->nblocks; b++) {
		if (!d->pmp_entry[b] || test_bit(b, &d->owned) == own)
			continue;
		ret = apple_pmp_report_entry_commit_owned(d->pmp_entry[b], own);
		if (ret) {
			dev_err(s->dev,
				"T6000: %s's PMP report entry not held for the commit: %d\n",
				t6000_disp_blocks[b].name, ret);
			if (own)
				t6000_display_own(s, false);
			return ret;
		}
		if (own)
			__set_bit(b, &d->owned);
		else
			__clear_bit(b, &d->owned);
	}
	return 0;
}
