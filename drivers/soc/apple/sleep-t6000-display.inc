/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * T6000 (M1 Pro): the internal display block and the GPU's fabric port taken down for a deep
 * sleep, in the order macOS 13.7.8 takes them down at sleep entry, while the PMP still runs.
 * Included by the T6000 profile, which calls t6000_display_map() from its .map_regs,
 * t6000_sleep_display_off() as its .display_off and t6000_sleep_display_undo() when an entry
 * that ran .display_off is given up before the SoC went down.
 *
 * Its driver has stopped the display coprocessor (IDLE, CPU stopped) by then. Each block is
 * first dropped from the PMP's device requests and acknowledged, then its power states are
 * lowered. Before a power state goes, the fabric block behind it gets the setup macOS writes
 * when it powers the block up (Linux leaves it at reset values) and the fabric handshake. A
 * display block still up after its waits refuses the sleep, before SEP and the SMC are told.
 *
 * Only disp0, the internal display. The external display blocks (dispext0, dispext1) are not
 * touched here.
 */

/* Power state words, in the PMGR blocks at 0x28e080000 and 0x28e580000 */
#define T6000_DISP_PS_EAST		0x28e580000ULL
#define T6000_DISP_PS_EAST_LEN		0x1000
#define T6000_DISP0_CPU0_PS		0x350	/* east */
#define T6000_DISP0_FE_PS		0x328	/* east */
#define T6000_GFX_PS			0x3c0	/* east */
#define T6000_AFR_PS			0x28e0801e8ULL
/* The AFR cluster's word (cluster 5) of the PMGR cluster power states */
#define T6000_AFR_CLUSTER_PS		(0x28e098000ULL + 4 * 5)
#define T6000_AFR_CLUSTER_TARGET	GENMASK(3, 0)
#define T6000_AFR_CLUSTER_UP		BIT(5)
#define T6000_AFR_CLUSTER_BUSY		BIT(4)
#define T6000_AFR_GATE			0x28e5e4000ULL
/* The fabric blocks set up below: the GPU's and disp0's */
#define T6000_GFX_BLK			0x405000000ULL
#define T6000_DISP0_BLK			0x38c000000ULL
#define T6000_FABRIC_BLK_LEN		0xc000
#define T6000_FABRIC_HS_8014		0x8014
#define T6000_FABRIC_HS_82BC		0x82bc

/* PMP device requests (bits of SOC-DEV-PS-REQ): the GPU and disp0 */
#define T6000_PMP_AGX_ID		9
#define T6000_PMP_DISP0_ID		12
#define T6000_PMP_ACK_US		200000

/* What .display_off found stuck: the bits macOS's order would give them, disp0 refuses */
#define T6000_DISP0_STUCK_CPU0		BIT(2)
#define T6000_DISP0_STUCK_FE		BIT(3)
#define T6000_DISP0_STUCK_PMP		BIT(9)
#define T6000_DISP0_STUCK		(T6000_DISP0_STUCK_CPU0 | T6000_DISP0_STUCK_FE | \
					 T6000_DISP0_STUCK_PMP)

/*
 * The disp0 fabric block's setup, as macOS writes it when it powers the block up (hv trace,
 * macOS 13.7.8 boot, 0x38c000000).
 */
static const u32 t6000_disp0_init[][2] = {
	{ 0x00000, 0x11 }, { 0x00010, 0x610000 }, { 0x00014, 0x8 }, { 0x00018, 0x8 },
	{ 0x0001c, 0x18 }, { 0x00020, 0x18 }, { 0x00024, 0x1 }, { 0x00028, 0x1 },
	{ 0x0002c, 0x18 }, { 0x00030, 0x18 }, { 0x00034, 0x18 }, { 0x00400, 0x40a10001 },
	{ 0x00600, 0xaab }, { 0x00700, 0x1ffffff }, { 0x008a8, 0x2000005 }, { 0x008ac, 0x14d004e },
	{ 0x008b0, 0x14d004e }, { 0x008b4, 0x14d004e }, { 0x008b8, 0x14d004e },
	{ 0x008bc, 0x14d004e }, { 0x008c0, 0x14d004e }, { 0x008c4, 0x14d004e },
	{ 0x008c8, 0x14d004e }, { 0x00410, 0x1100 },
	{ 0x00420, 0x1100 }, { 0x00430, 0x1100 }, { 0x08000, 0x9 }, { 0x00a20, 0x2 },
	{ 0x08008, 0x7 }, { 0x08014, 0x1 }, { 0x08018, 0x1 }, { 0x00920, 0x3fff0001 },
	{ 0x08208, 0x8 }, { 0x08280, 0x20 }, { 0x08288, 0x3 }, { 0x0828c, 0xc },
	{ 0x08290, 0x18 }, { 0x08294, 0x30 }, { 0x08298, 0x78 }, { 0x0829c, 0xf0 },
	{ 0x082b8, 0x1 }, { 0x082bc, 0x1 }, { 0x082c0, 0x1 }, { 0x00860, 0x1 },
	{ 0x0820c, 0x5 }, { 0x08284, 0x20 }, { 0x082a0, 0x3 }, { 0x082a4, 0xc },
	{ 0x082a8, 0x18 }, { 0x082ac, 0x30 }, { 0x082b0, 0x78 }, { 0x082b4, 0xf0 },
	{ 0x082b8, 0x3 }, { 0x082bc, 0x2 }, { 0x082c0, 0x3 }, { 0x08210, 0x0 },
	{ 0x08408, 0x3 }, { 0x08418, 0x3 }, { 0x0841c, 0x0 }, { 0x08420, 0xffffffff },
	{ 0x08424, 0x0 }, { 0x08428, 0xfff }, { 0x082b8, 0x7 }, { 0x082bc, 0x4 },
	{ 0x082c0, 0x7 },
};

/* The GPU fabric block's setup, macOS 13.7.8 sleep entry, after the GFX power state is on */
static const u32 t6000_gfx_init[][2] = {
	{ 0x714, 0x2000000 }, { 0x718, 0x400080 }, { 0x71c, 0x400080 }, { 0x720, 0x400080 },
	{ 0x724, 0x400080 }, { 0x728, 0x400080 }, { 0x72c, 0x400080 }, { 0x730, 0x400080 },
	{ 0x734, 0x400080 }, { 0x00, 0x11 }, { 0x10, 0xd0000 }, { 0x14, 0x1 },
	{ 0x18, 0x1 }, { 0x1c, 0x3 }, { 0x20, 0x3 }, { 0x24, 0x3 },
	{ 0x28, 0x3 }, { 0x2c, 0x3 }, { 0x400, 0x40a10001 }, { 0x600, 0x1ffffff },
	{ 0x800, 0x101 }, { 0x410, 0x1100 }, { 0x420, 0x1100 }, { 0x430, 0x1100 },
	{ 0x8000, 0x9 }, { 0x820, 0x80 }, { 0x8008, 0x7 }, { 0x8014, 0x1 },
	{ 0x8018, 0x1 }, { 0x748, 0x1 }, { 0x8208, 0x2 }, { 0x8280, 0x20 },
	{ 0x8288, 0x3 }, { 0x828c, 0xc }, { 0x8290, 0x18 }, { 0x8294, 0x30 },
	{ 0x8298, 0x78 }, { 0x829c, 0xf0 }, { 0x82b8, 0x7 }, { 0x82bc, 0x1 },
	{ 0x82c0, 0x7 }, { 0x7a8, 0x1 }, { 0x820c, 0x5 }, { 0x8284, 0x20 },
	{ 0x82a0, 0x3 }, { 0x82a4, 0xc }, { 0x82a8, 0x18 }, { 0x82ac, 0x30 },
	{ 0x82b0, 0x78 }, { 0x82b4, 0xf0 }, { 0x82b8, 0x7 }, { 0x82bc, 0x2 },
	{ 0x82c0, 0x7 }, { 0x8210, 0x0 }, { 0x8408, 0xd }, { 0x8418, 0x3 },
	{ 0x841c, 0x0 }, { 0x8420, 0xffffffff }, { 0x8424, 0x0 }, { 0x8428, 0xfff },
	{ 0x82b8, 0x7 }, { 0x82bc, 0x4 }, { 0x82c0, 0x7 },
};

/* macOS's AFR power state writes after GFX goes down, in order */
static const u32 t6000_gfx_afr_down[] = {
	0x404004f, 0xf0403ff, 0x1f0400ff, 0x140f024f, 0xf0f02ff, 0x4040340,
};

static struct t6000_display {
	void __iomem *east_ps;
	void __iomem *afr_ps;
	void __iomem *afr_cluster;
	void __iomem *afr_gate;
	void __iomem *gfx_blk;
	void __iomem *disp0_blk;
	/* The PMP report and disp0's entry in it */
	struct device_node *pmp_report;
	struct device_node *pmp_disp0;

	/*
	 * What the last .display_off changed, for t6000_sleep_display_undo(). The AFR cluster
	 * word as it was is the profile's t6000_sleep.afr_cl_pre: its quiesce restore after a
	 * wake uses it too.
	 */
	bool agx_was_requested;
	bool disp0_was_requested;
	bool undo_due;
	/* disp0's entry is dropped here, not by the PMP's own suspend */
	bool disp0_owned;
	/* disp0 went down in this attempt: a sleep given up then raises it again */
	bool disp0_cycled;

	/* For the report */
	u32 gfx_stuck, disp_stuck;
	u32 gfx_seen[4], disp_read[2];
} t6000_display;

static void __iomem *t6000_display_ioremap(struct apple_sleep *s, phys_addr_t pa, size_t len)
{
	void __iomem *base = ioremap_np(pa, len);

	if (base && devm_add_action_or_reset(s->dev, apple_sleep_iounmap, (void __force *)base))
		return NULL;
	return base;
}

static int t6000_display_map(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	struct device_node *np;
	u32 id;

	d->east_ps = t6000_display_ioremap(s, T6000_DISP_PS_EAST, T6000_DISP_PS_EAST_LEN);
	d->afr_ps = t6000_display_ioremap(s, T6000_AFR_PS, 4);
	d->afr_cluster = t6000_display_ioremap(s, T6000_AFR_CLUSTER_PS, 4);
	d->afr_gate = t6000_display_ioremap(s, T6000_AFR_GATE, 4);
	d->gfx_blk = t6000_display_ioremap(s, T6000_GFX_BLK, T6000_FABRIC_BLK_LEN);
	d->disp0_blk = t6000_display_ioremap(s, T6000_DISP0_BLK, T6000_FABRIC_BLK_LEN);
	if (!d->east_ps)
		return -ENOMEM;

	/* Kept for good, as the report is */
	d->pmp_report = of_find_compatible_node(NULL, NULL, "apple,t6000-pmp-v2-report");
	for_each_child_of_node(d->pmp_report, np) {
		if (!of_property_read_u32(np, "reg", &id) && id == T6000_PMP_DISP0_ID) {
			d->pmp_disp0 = np;
			break;
		}
	}
	if (!d->pmp_report || !d->pmp_disp0)
		dev_warn(s->dev, "T6000: no PMP report entry for disp0, its request stays up\n");

	return 0;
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
		writel(0xf, d->afr_cluster);
		if (readl_poll_timeout_atomic(d->afr_cluster, v, v & T6000_AFR_CLUSTER_UP, 1, 50000))
			d->gfx_stuck |= BIT(6);
		writel(0x2f, d->afr_cluster);
	}
	if (d->afr_gate)
		writel(1, d->afr_gate);
	writel(0xf040000, d->afr_ps);
	writel(0xf04000f, d->afr_ps);
	writel(0x1f04000f, d->afr_ps);
	if (readl_poll_timeout_atomic(d->afr_ps, v, FIELD_GET(PS_ACTUAL, v), 1, 50000))
		d->gfx_stuck |= BIT(0);
	writel(0xf000000, gfx);
	writel(0xf00000f, gfx);
	writel(0x1f00000f, gfx);
	/* GFX reaches 4, and the PMP drops it again unless its request is up: raise that first. */
	ret = apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_AGX_ID, true,
					     T6000_PMP_ACK_US, &was);
	d->agx_was_requested = !ret && was;
	if (ret)
		d->gfx_stuck |= BIT(2);
	/* The fabric block is in the GFX domain: never write it unpowered. */
	if (readl_poll_timeout_atomic(gfx, v, FIELD_GET(PS_ACTUAL, v), 1, 50000)) {
		d->gfx_stuck |= BIT(1);
	} else {
		for (j = 0; j < ARRAY_SIZE(t6000_gfx_init); j++)
			writel(t6000_gfx_init[j][1], d->gfx_blk + t6000_gfx_init[j][0]);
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
	writel(0xf0000ff, gfx);
	writel(0xf0003f0, gfx);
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
		writel(0, d->afr_cluster);
	dev_dbg(s->dev, "T6000: GFX down: stuck %#x, gfx %#x -> %#x, afr %#x -> %#x\n",
		d->gfx_stuck, d->gfx_seen[0], d->gfx_seen[2], d->gfx_seen[1], d->gfx_seen[3]);
}

/*
 * disp0 in macOS's order: its CPU's power state, then its front end's (hv trace, macOS 13.7.8
 * sleep entry). Before the CPU's: the fabric block's setup and the PMP's disp0 request dropped
 * and acknowledged. Before the front end's: the fabric handshake, +0x8014 = 1, +0x82bc = 1, 2,
 * 4. The fabric block only answers while the front end has power: a write to it otherwise is
 * an SError.
 */
static void t6000_sleep_disp0_down(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	void __iomem *cpu0 = d->east_ps + T6000_DISP0_CPU0_PS;
	void __iomem *fe = d->east_ps + T6000_DISP0_FE_PS;
	void __iomem *blk = d->disp0_blk;
	unsigned int j;
	u32 v;

	d->disp_stuck = 0;
	d->disp0_was_requested = false;
	d->disp0_cycled = true;

	if (blk && !FIELD_GET(PS_ACTUAL, readl(fe)))
		blk = NULL;
	if (blk)
		for (j = 0; j < ARRAY_SIZE(t6000_disp0_init); j++)
			writel(t6000_disp0_init[j][1], blk + t6000_disp0_init[j][0]);
	/*
	 * The request word only: the report's books keep disp0 on, as the PMP's wake rewrites
	 * them. Acknowledged within 200 ms, as macOS waits.
	 */
	if (d->pmp_disp0) {
		bool was = false;

		if (apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_DISP0_ID, false,
						   T6000_PMP_ACK_US, &was))
			d->disp_stuck |= T6000_DISP0_STUCK_PMP;
		d->disp0_was_requested = was;
	}
	writel(0xf0400ff, cpu0);
	writel(0xf0403f0, cpu0);
	if (readl_poll_timeout_atomic(cpu0, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= T6000_DISP0_STUCK_CPU0;
	d->disp_read[0] = readl(cpu0);

	if (blk && !FIELD_GET(PS_ACTUAL, readl(fe)))
		blk = NULL;
	if (blk) {
		writel(1, blk + T6000_FABRIC_HS_8014);
		writel(1, blk + T6000_FABRIC_HS_82BC);
		writel(2, blk + T6000_FABRIC_HS_82BC);
		writel(4, blk + T6000_FABRIC_HS_82BC);
	}
	writel(0x3f0, fe);
	if (readl_poll_timeout_atomic(fe, v, !FIELD_GET(PS_ACTUAL, v), 1, 10000))
		d->disp_stuck |= T6000_DISP0_STUCK_FE;
	d->disp_read[1] = readl(fe);
	dev_dbg(s->dev, "T6000: disp0 down: stuck %#x, cpu0 %#x, fe %#x\n", d->disp_stuck,
		d->disp_read[0], d->disp_read[1]);
}

/*
 * The GPU's fabric port, then disp0, before SEP and the SMC are told. A display block that
 * stays up refuses the sleep: the SoC must never go down around it.
 */
static int t6000_sleep_display_off(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;

	if (!d->east_ps)
		return -ENODEV;
	d->undo_due = true;
	t6000_sleep_gfx_down(s);
	t6000_sleep_disp0_down(s);
	if (d->disp_stuck & T6000_DISP0_STUCK) {
		dev_err(s->dev, "disp0 did not power down (%#x), not sleeping\n", d->disp_stuck);
		return -EBUSY;
	}

	return 0;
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
	u32 v;

	if (!d->undo_due)
		return;
	d->undo_due = false;
	if (d->disp0_was_requested &&
	    apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_DISP0_ID, true,
					   T6000_PMP_ACK_US, NULL))
		dev_warn(s->dev, "T6000: PMP did not take the disp0 request back\n");
	d->disp0_was_requested = false;
	if (d->agx_was_requested &&
	    apple_pmp_report_sleep_request(d->pmp_report, T6000_PMP_AGX_ID, true,
					   T6000_PMP_ACK_US, NULL))
		dev_warn(s->dev, "T6000: PMP did not take the GFX request back\n");
	d->agx_was_requested = false;
	if (d->afr_cluster && t6000_sleep.afr_cl_valid) {
		if ((readl(d->afr_cluster) ^ t6000_sleep.afr_cl_pre) & T6000_AFR_CLUSTER_TARGET)
			writel(t6000_sleep.afr_cl_pre, d->afr_cluster);
		readl_poll_timeout_atomic(d->afr_cluster, v, !(v & T6000_AFR_CLUSTER_BUSY), 1,
					  10000);
		t6000_sleep.afr_cl_valid = false;
	}
	dev_info(s->dev, "sleep given up, powering the displays back up\n");
}

/*
 * disp0's request is dropped by t6000_sleep_disp0_down(), in .enter: the PMP's own
 * suspend_late must leave it, or disp0's request drops while its coprocessor still runs.
 * From the profile's .begin to its .finish.
 */
static int t6000_display_own(struct apple_sleep *s, bool own)
{
	struct t6000_display *d = &t6000_display;
	int ret;

	if (!d->pmp_disp0 || d->disp0_owned == own)
		return 0;
	ret = apple_pmp_report_entry_commit_owned(d->pmp_disp0, own);
	if (ret) {
		dev_err(s->dev, "T6000: disp0's PMP report entry not held for the commit: %d\n", ret);
		return ret;
	}
	d->disp0_owned = own;
	return 0;
}
