/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * T8112 (Apple M2) system suspend-to-RAM dry-run profile.
 *
 * Phase 2 bring-up profile: maps the verified T8112 PMGR, PMGR_MINI, clock mux,
 * wake, CPU start, WDT, and SPMI register windows and registers the full
 * T8112 PMGR power-state inventory and coprocessor gates for d1 dry-run
 * validation. Physical commit is explicitly refused until Phase 3 hardware
 * entry/wake sequences are verified.
 */

#define T8112_PS_SBR		0x100
#define T8112_PS_AIC		0x108
#define T8112_PS_DWI		0x110
#define T8112_PS_GPIO		0x120
#define T8112_PS_SIO_CPU	0x1c0
#define T8112_PS_APCIE		0x348
#define T8112_PS_DISP0_SYS	0x370
#define T8112_PS_DISP0_FE	0x378
#define T8112_PS_APCIE_GP	0x400
#define T8112_PS_ANS		0x428
#define T8112_PS_GFX		0x430
#define T8112_PS_APCIE_ST	0x450
#define T8112_PS_ATC0_COMMON	0x458
#define T8112_PS_ATC1_COMMON	0x480
#define T8112_PS_SEP		0xc00
#define T8112_PS_DISP0_CPU0	0x10000

#define T8112_AON_ATC0_USB_AON	0x88
#define T8112_AON_ATC1_USB_AON	0x90
#define T8112_AON_ATC0_USB	0x98
#define T8112_AON_ATC1_USB	0xa0
#define T8112_AON_NUB_FABRIC	0xa8
#define T8112_AON_DEBUG_SWITCH	0xb8

#define T8112_PWRGATE_E		0x80
#define T8112_PWRGATE_P		0x88
#define T8112_CLUSTER_E		0x0
#define T8112_CLUSTER_P		0x4

#define T8112_SYS_HID4			sys_reg(3, 0, 15, 4, 0)
#define T8112_SYS_EHID4			sys_reg(3, 0, 15, 4, 1)
#define T8112_HID4_DISABLE_DC_MVA	BIT_ULL(11)
#define T8112_HID4_DISABLE_DC_SW_L2	BIT_ULL(44)
#define T8112_HID4_DC_MASK		(T8112_HID4_DISABLE_DC_MVA | T8112_HID4_DISABLE_DC_SW_L2)
#define T8112_MPIDR_P_CORE		BIT_ULL(16)

#define T8112_SYS_CYC_OVRD		sys_reg(3, 5, 15, 5, 0)
#define T8112_CYC_WFI_MODE		GENMASK_ULL(25, 24)

/* Every PMGR power-state word in the T8112 device tree (t8112-pmgr.dtsi). */
static const u32 t8112_ps_all[] = {
	0x100, 0x108, 0x110, 0x118, 0x120, 0x128, 0x130, 0x160, 0x168, 0x170,
	0x178, 0x180, 0x188, 0x190, 0x198, 0x1a0, 0x1a8, 0x1b0, 0x1b8, 0x1c0,
	0x1c8, 0x1d0, 0x1d8, 0x1e0, 0x1e8, 0x1f0, 0x1f8, 0x200, 0x208, 0x210,
	0x218, 0x220, 0x228, 0x230, 0x238, 0x240, 0x248, 0x250, 0x258, 0x260,
	0x268, 0x270, 0x278, 0x280, 0x288, 0x290, 0x298, 0x2a0, 0x2a8, 0x2b0,
	0x2b8, 0x2c0, 0x2c8, 0x2d0, 0x2d8, 0x2e0, 0x2e8, 0x2f0, 0x2f8, 0x300,
	0x308, 0x310, 0x318, 0x320, 0x328, 0x330, 0x338, 0x340, 0x348, 0x350,
	0x358, 0x360, 0x368, 0x370, 0x378, 0x380, 0x388, 0x3c8, 0x3d8, 0x3e0,
	0x3e8, 0x3f0, 0x3f8, 0x400, 0x408, 0x410, 0x418, 0x420, 0x428, 0x430,
	0x438, 0x440, 0x448, 0x450, 0x458, 0x460, 0x468, 0x470, 0x478, 0x480,
	0x488, 0x490, 0x498, 0x4a0, 0x4a8, 0x4b0, 0xc00, 0x4000, 0x4008, 0x4010,
	0x4018, 0x4020, 0x4028, 0x4030, 0x4038, 0x4040, 0x4048, 0x4050, 0x4058,
	0x4060, 0x8000, 0x8008, 0x8010, 0x8018, 0x8020, 0xc008, 0xc010, 0xc018,
	0xc020, 0xc028, 0xc030, 0xc038, 0x10000,
};

/* Every PMGR_MINI (ps-aon) power-state word in t8112-pmgr.dtsi. */
static const u32 t8112_ps_aon_all[] = {
	0x58, 0x60, 0x68, 0x70, 0x78, 0x80, 0x88, 0x90, 0x98, 0xa0, 0xa8, 0xb0,
	0xb8,
};

/* Parent-first wake order for core, PCIe/ANS, and ATC domains (t8112-pmgr.dtsi). */
static const u32 t8112_ps_wake_order[] = {
	T8112_PS_SEP, T8112_PS_SBR, T8112_PS_AIC, T8112_PS_DWI, T8112_PS_GPIO,
	T8112_PS_APCIE, T8112_PS_ANS, T8112_PS_APCIE_GP, T8112_PS_APCIE_ST,
	T8112_PS_ATC0_COMMON, T8112_PS_ATC1_COMMON,
};

static const u32 t8112_ps_aon_wake_order[] = {
	T8112_AON_NUB_FABRIC, T8112_AON_ATC0_USB_AON, T8112_AON_ATC1_USB_AON,
};

static struct {
	void __iomem *clk_mux;
} t8112;

static void __iomem *t8112_map(struct apple_sleep *s, const char *name, struct resource *out)
{
	struct device_node *np = s->dev->of_node;
	struct resource res;
	void __iomem *base;
	int index;

	index = of_property_match_string(np, "reg-names", name);
	if (index < 0)
		return IOMEM_ERR_PTR(index);
	if (of_address_to_resource(np, index, &res))
		return IOMEM_ERR_PTR(-EINVAL);
	base = ioremap_np(res.start, resource_size(&res));
	if (!base)
		return IOMEM_ERR_PTR(-ENOMEM);
	if (out)
		*out = res;

	return base;
}

static int t8112_sleep_map_regs(struct apple_sleep *s)
{
	static const struct {
		const char *name;
		size_t offset;
	} regs[] = {
		{ "pwrgate", offsetof(struct apple_sleep, pwrgate) },
		{ "cpu-start", offsetof(struct apple_sleep, cpu_start) },
		{ "cllt", offsetof(struct apple_sleep, cllt) },
		{ "cluster", offsetof(struct apple_sleep, cluster) },
		{ "commit", offsetof(struct apple_sleep, commit) },
		{ "wdt", offsetof(struct apple_sleep, wdt) },
		{ "spmi", offsetof(struct apple_sleep, spmi) },
		{ "wake", offsetof(struct apple_sleep, wake) },
		{ "ps-aon", offsetof(struct apple_sleep, ps_aon) },
	};
	unsigned int i;

	s->ps = t8112_map(s, "ps", &s->ps_res);
	if (IS_ERR(s->ps))
		return dev_err_probe(s->dev, PTR_ERR(s->ps), "no ps registers\n");
	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		void __iomem **field = (void __iomem **)((u8 *)s + regs[i].offset);

		*field = t8112_map(s, regs[i].name, NULL);
		if (IS_ERR(*field))
			return dev_err_probe(s->dev, PTR_ERR(*field), "no %s registers\n",
					     regs[i].name);
	}
	t8112.clk_mux = t8112_map(s, "clk-mux", NULL);
	if (IS_ERR(t8112.clk_mux))
		return dev_err_probe(s->dev, PTR_ERR(t8112.clk_mux), "no clk-mux registers\n");

	s->driver_down = devm_bitmap_zalloc(s->dev, resource_size(&s->ps_res) / 4, GFP_KERNEL);
	if (!s->driver_down)
		return -ENOMEM;
	if (apple_sleep_alloc_books(s))
		return -ENOMEM;

	return 0;
}

static int t8112_sleep_check(struct apple_sleep *s)
{
	if (!apple_sleep_dry(s)) {
		dev_err(s->dev,
			"T8112: physical sleep commit not yet implemented; run dry-run only\n");
		return -EOPNOTSUPP;
	}
	return 0;
}

static int t8112_sleep_display_off(struct apple_sleep *s)
{
	return 0;
}

static void t8112_sleep_prepare_regs(struct apple_sleep *s)
{
}

static void t8112_sleep_undo_regs(struct apple_sleep *s)
{
}

static void t8112_sleep_commit_regs(struct apple_sleep *s)
{
}

static void t8112_sleep_wake(struct apple_sleep *s)
{
}

static void t8112_aic_mask_noop(void)
{
}

static __always_inline bool t8112_is_pcore(void)
{
	return !!(read_sysreg(mpidr_el1) & T8112_MPIDR_P_CORE);
}

static __always_inline u64 t8112_read_hid4(bool pcore)
{
	return pcore ? read_sysreg_s(T8112_SYS_HID4)
		     : read_sysreg_s(T8112_SYS_EHID4);
}

static __always_inline void t8112_write_hid4(bool pcore, u64 val)
{
	if (pcore)
		write_sysreg_s(val, T8112_SYS_HID4);
	else
		write_sysreg_s(val, T8112_SYS_EHID4);
	isb();
}

/*
 * Register-only dc csw across all implemented data/unified cache levels
 * (L1 + L2 on T8112). Must run with HID4/EHID4 DISABLE_DC_SW_L2 cleared so
 * set/way L2 maintenance instructions are not ignored as NOPs.
 */
static __always_inline void t8112_dcache_clean_all_levels(void)
{
	u64 r_clidr, r_ccidx, r_lvl, r_ctype, r_ccsidr, r_lshift;
	u64 r_way, r_mset, r_wshift, r_set, r_tmp;

	asm volatile(
		"dsb sy\n\t"
		"mrs %[clidr], clidr_el1\n\t"
		"mrs %[ccidx], id_aa64mmfr2_el1\n\t"
		"ubfx %[ccidx], %[ccidx], #20, #4\n\t"
		"mov %[lvl], #0\n\t"
		"1:\n\t"
		"cmp %[lvl], #7\n\t"
		"b.hs 5f\n\t"
		"add %[tmp], %[lvl], %[lvl], lsl #1\n\t"
		"lsr %[ctype], %[clidr], %[tmp]\n\t"
		"and %[ctype], %[ctype], #7\n\t"
		"cbz %[ctype], 5f\n\t"
		"cmp %[ctype], #2\n\t"
		"b.lo 4f\n\t"
		"cmp %[ctype], #4\n\t"
		"b.hi 4f\n\t"
		"lsl %[tmp], %[lvl], #1\n\t"
		"msr csselr_el1, %[tmp]\n\t"
		"isb\n\t"
		"mrs %[ccsidr], ccsidr_el1\n\t"
		"and %[lshift], %[ccsidr], #7\n\t"
		"add %[lshift], %[lshift], #4\n\t"
		"cbnz %[ccidx], 20f\n\t"
		"ubfx %[way], %[ccsidr], #3, #10\n\t"
		"ubfx %[mset], %[ccsidr], #13, #15\n\t"
		"b 21f\n\t"
		"20:\n\t"
		"ubfx %[way], %[ccsidr], #3, #21\n\t"
		"ubfx %[mset], %[ccsidr], #32, #24\n\t"
		"21:\n\t"
		"clz %w[wshift], %w[way]\n\t"
		"2:\n\t"
		"mov %[set], %[mset]\n\t"
		"lsl %[ctype], %[way], %[wshift]\n\t"
		"orr %[ctype], %[ctype], %[lvl], lsl #1\n\t"
		"3:\n\t"
		"lsl %[tmp], %[set], %[lshift]\n\t"
		"orr %[tmp], %[ctype], %[tmp]\n\t"
		"dc csw, %[tmp]\n\t"
		"subs %[set], %[set], #1\n\t"
		"b.ge 3b\n\t"
		"subs %[way], %[way], #1\n\t"
		"b.ge 2b\n\t"
		"dsb sy\n\t"
		"4:\n\t"
		"add %[lvl], %[lvl], #1\n\t"
		"b 1b\n\t"
		"5:\n\t"
		"msr csselr_el1, xzr\n\t"
		"dsb sy\n\t"
		"isb\n\t"
		: [clidr] "=&r"(r_clidr),
		  [ccidx] "=&r"(r_ccidx),
		  [lvl] "=&r"(r_lvl),
		  [ctype] "=&r"(r_ctype),
		  [ccsidr] "=&r"(r_ccsidr),
		  [lshift] "=&r"(r_lshift),
		  [way] "=&r"(r_way),
		  [mset] "=&r"(r_mset),
		  [wshift] "=&r"(r_wshift),
		  [set] "=&r"(r_set),
		  [tmp] "=&r"(r_tmp)
		:
		: "cc", "memory");
}

static void t8112_deep_wfi_arm(void)
{
	bool pcore = t8112_is_pcore();
	u64 hid4 = t8112_read_hid4(pcore);

	t8112_write_hid4(pcore, hid4 & ~T8112_HID4_DC_MASK);
	t8112_dcache_clean_all_levels();
	t8112_write_hid4(pcore, hid4);

	sysreg_clear_set_s(T8112_SYS_CYC_OVRD, 0, T8112_CYC_WFI_MODE);
	isb();
	sysreg_clear_set_s(SYS_APL_DEEP_SLEEP, 0, DEEP_SLEEP_ENABLE);
	isb();
	if (is_kernel_in_hyp_mode()) {
		dsb(sy);
		t8142_el1_wfi();
	}
}

static int t8112_sleep_cpu_prepare(u64 mpidr)
{
	return 0;
}

static void t8112_sleep_cpu_restore(u64 mpidr)
{
}

static const struct apple_sleep_gate_coproc t8112_gate_coprocs[] = {
	{ "/soc/dcp@231c00000", true, T8112_PS_DISP0_CPU0 },
	{ "/soc/pmp@23b500000", true },
	{ "/soc/gpu@206400000", true, T8112_PS_GFX },
	{ "/soc/sep@25e400000" },
	{ "/soc/nvme@27bcc0000" },
	{ "/soc/smc@23e400000" },
};

static const struct apple_sleep_ops t8112_sleep_ops = {
	.deep_wfi_arm = t8112_deep_wfi_arm,
	.resume = cpu_resume,
	.aic_mask_all = t8112_aic_mask_noop,
	.aic_ack = aic_sleep_ack,
	.aic_restore = aic_sleep_restore,
	.map_regs = t8112_sleep_map_regs,
	.check = t8112_sleep_check,
	.display_off = t8112_sleep_display_off,
	.prepare_regs = t8112_sleep_prepare_regs,
	.undo_regs = t8112_sleep_undo_regs,
	.commit_regs = t8112_sleep_commit_regs,
	.wake = t8112_sleep_wake,
	.cpu_prepare = t8112_sleep_cpu_prepare,
	.cpu_restore = t8112_sleep_cpu_restore,
};

static const struct apple_sleep_soc t8112_sleep_soc = {
	.ops = &t8112_sleep_ops,
	.untested = true,
	.early_context = true,
	.no_pmu_notes = true,
	.no_wd2 = true,
	.display_no_restart = true,
	.boot_mpidr = 0x0,
	.cpu_count = 8,
	.cpu_clusters = 2,
	.cpu_cores_per_cluster = 4,
	.cpu_start_stride = 4,
	.cluster_cpu = { T8112_CLUSTER_E, T8112_CLUSTER_P },
	.ncluster_cpu = 2,
	.pwrgate_wake = { 0x000, 0x040 },
	.pwrgate_cpm = { T8112_PWRGATE_E, T8112_PWRGATE_P },
	.ndisp = 1,
	.nmcc = 4,
	.pmu_usid = 0xe,
	/* Stowe PMU on nub-spmi0:0e (info-leg_scrpad = 0xf700, boot-stage = 0xf701). */
	.pmu_sleep_reg = 0xf701,
	.pmu_sleep_val = 0x50,
	.spmi_notify_sleep = 0x2000001,
	.wake_mask = 0x08,
	.wake_status = 0x24,
	.wake_words = 7,
	.wake_last_word = GENMASK(16, 0),
	.ps_aon_debug_switch = T8112_AON_DEBUG_SWITCH,
	.ps = {
		.disp = { { T8112_PS_DISP0_CPU0, T8112_PS_DISP0_FE, T8112_PS_DISP0_SYS } },
		.sio_cpu = T8112_PS_SIO_CPU,
		.sep = T8112_PS_SEP,
		.gpio = T8112_PS_GPIO,
		.ans = T8112_PS_ANS,
		.apcie_gp = T8112_PS_APCIE_GP,
		.apcie_st = T8112_PS_APCIE_ST,
	},
	.ps_all = SLEEP_WORDS(t8112_ps_all),
	.ps_aon_all = SLEEP_WORDS(t8112_ps_aon_all),
	.ps_wake_order = SLEEP_WORDS(t8112_ps_wake_order),
	.ps_aon_wake_order = SLEEP_WORDS(t8112_ps_aon_wake_order),
	.gate_coprocs = t8112_gate_coprocs,
	.ngate_coprocs = ARRAY_SIZE(t8112_gate_coprocs),
};
