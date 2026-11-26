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

#define T8112_MUX_PARK_VAL	0x80100000
#define T8112_DCS_PERF_OFF	0x5c000
#define T8112_DCS_BUSY		BIT(31)
#define T8112_DCS_TIMEOUT_US	10000
#define T8112_TVM_IDLE_OFF	0x3e0
#define T8112_TVM_BUSY		BIT(1)
#define T8112_TVM_TIMEOUT_US	10000

static const u32 t8112_mux_park[] = { 0x40040, 0x40048, 0x40044, 0x40038, 0x40034 };
static const u32 t8112_tvm[] = { 0x400, 0x800, 0xc00, 0x000 };
static const u32 t8112_auto_off[] = { 0x1b0, 0x1a8, 0x1b8 };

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
	void __iomem *mcc_ctl;
	void __iomem *mcc[5];
	u32 notify_saved;
	bool notify_staged;
	u32 mux_saved[ARRAY_SIZE(t8112_mux_park)];
	u32 tvm_saved[ARRAY_SIZE(t8112_tvm)];
	u32 auto_saved[ARRAY_SIZE(t8112_auto_off)];
	u32 dcs_saved;
	bool commit_saved;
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

	t8112.mcc_ctl = t8112_map(s, "mcc-ctl", NULL);
	if (IS_ERR(t8112.mcc_ctl)) {
		dev_warn(s->dev, "no mcc-ctl registers: MCC quiesce unavailable\n");
		t8112.mcc_ctl = NULL;
	}
	{
		static const char *const mcc_names[5] = {
			"mcc-a", "mcc-b", "mcc-c", "mcc-d", "mcc-e",
		};

		for (i = 0; i < ARRAY_SIZE(mcc_names); i++) {
			t8112.mcc[i] = t8112_map(s, mcc_names[i], NULL);
			if (IS_ERR(t8112.mcc[i])) {
				dev_warn(s->dev, "no %s registers: MCC channel stop unavailable\n",
					 mcc_names[i]);
				t8112.mcc[i] = NULL;
			}
		}
	}

	{
		int ret = apple_sleep_read_wake_sources(s);

		if (ret)
			return ret;
	}

	/* Ensure the EL1 deep-WFI stub is clean in DRAM before cores jump to it. */
	{
		bool pcore = t8122_is_pcore();
		u64 hid4_orig = t8122_read_hid4(pcore);

		t8122_write_hid4(pcore, hid4_orig & ~T8112_HID4_DISABLE_DC_MVA);
		t8122_clean_range_slc((unsigned long)t8142_el1_wfi_stub,
				      (unsigned long)t8142_el1_wfi_stub_end);
		t8122_write_hid4(pcore, hid4_orig);
	}

	s->driver_down = devm_bitmap_zalloc(s->dev, resource_size(&s->ps_res) / 4, GFP_KERNEL);
	if (!s->driver_down)
		return -ENOMEM;
	if (apple_sleep_alloc_books(s))
		return -ENOMEM;

	return 0;
}

static int t8112_sleep_check(struct apple_sleep *s)
{
	return 0;
}

static void t8112_ps_lower_if_on(struct apple_sleep *s, u32 off, u32 first, u32 second)
{
	if (!FIELD_GET(PS_ACTUAL, readl(s->ps + off)))
		return;
	if (first)
		writel(first, s->ps + off);
	writel(second, s->ps + off);
}

static int t8112_sleep_display_off(struct apple_sleep *s)
{
	u64 start, hz = arch_timer_get_cntfrq();
	bool off = false;

	if (FIELD_GET(PS_ACTUAL, readl(s->ps + T8112_PS_DISP0_CPU0))) {
		writel(0x0f0000ff, s->ps + T8112_PS_DISP0_CPU0);
		writel(0x0f0003f0, s->ps + T8112_PS_DISP0_CPU0);
	}
	t8112_ps_lower_if_on(s, T8112_PS_DISP0_FE, 0, 0x23f0);
	t8112_ps_lower_if_on(s, T8112_PS_DISP0_SYS, 0, 0x23f0);

	start = read_sysreg(cntvct_el0);
	while (read_sysreg(cntvct_el0) - start < hz / 10) {
		if (!FIELD_GET(PS_ACTUAL, readl(s->ps + T8112_PS_DISP0_CPU0))) {
			off = true;
			break;
		}
		cpu_relax();
	}
	if (!off) {
		dev_err(s->dev, "refused: DISP0_CPU0 stayed on: %#x\n",
			readl(s->ps + T8112_PS_DISP0_CPU0));
		return -EBUSY;
	}

	return 0;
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

static __always_inline void t8112_clean_range_slc(unsigned long start, unsigned long end)
{
	unsigned long line = 4UL << ((read_sysreg(ctr_el0) >> 16) & 0xf);
	unsigned int dpb = read_sysreg(id_aa64isar1_el1) & 0xf;
	unsigned long addr = start & ~(line - 1);

	if (dpb >= 2) {
		for (; addr < end; addr += line)
			asm volatile("sys #3, c7, c13, #1, %0" : : "r"(addr) : "memory");
	} else if (dpb >= 1) {
		for (; addr < end; addr += line)
			asm volatile("sys #3, c7, c12, #1, %0" : : "r"(addr) : "memory");
	} else {
		for (; addr < end; addr += line)
			asm volatile("dc civac, %0" : : "r"(addr) : "memory");
	}
	dsb(sy);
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

static void t8112_sleep_prepare_regs(struct apple_sleep *s)
{
	apple_sleep_pmu_write(s->spmi, s->soc->pmu_usid,
			      s->soc->pmu_sleep_reg, s->soc->pmu_sleep_val);
	t8112.notify_saved = readl(s->spmi + SPMI_NOTIFY_ENABLE);
	t8112.notify_staged = true;
	writel(s->soc->spmi_notify_sleep, s->spmi + SPMI_NOTIFY_ENABLE);
}

static void t8112_sleep_undo_regs(struct apple_sleep *s)
{
	if (!t8112.notify_staged)
		return;
	writel(t8112.notify_saved, s->spmi + SPMI_NOTIFY_ENABLE);
	t8112.notify_staged = false;
}

static void t8112_aon_lower(struct apple_sleep *s, u32 off)
{
	u32 val = readl(s->ps_aon + off);

	if (val & PS_AUTO_ENABLE) {
		val &= ~(PS_AUTO_ENABLE | PS_FLAGS);
		writel(val, s->ps_aon + off);
	}
	writel((val & ~PS_TARGET) | PS_FLAGS, s->ps_aon + off);
}

static void t8112_sleep_atc_off(struct apple_sleep *s)
{
	static const struct {
		u32 usb, usb_aon, common;
	} port[] = {
		{ T8112_AON_ATC0_USB, T8112_AON_ATC0_USB_AON, T8112_PS_ATC0_COMMON },
		{ T8112_AON_ATC1_USB, T8112_AON_ATC1_USB_AON, T8112_PS_ATC1_COMMON },
	};
	unsigned int i;

	if (!s->ps_aon)
		return;
	for (i = 0; i < ARRAY_SIZE(port); i++) {
		t8112_aon_lower(s, port[i].usb);
		t8112_aon_lower(s, port[i].usb_aon);
		sleep_ps_lower(s, port[i].common);
		sleep_ps_wait_off(s, port[i].common);
	}
}

static void t8112_mcc_clear_bits64(void __iomem *reg)
{
	u64 q = readq(reg);

	while (q) {
		q &= q - 1;
		writeq(q, reg);
	}
}

static void t8112_mcc_clear_bits32(void __iomem *reg)
{
	u32 l = readl(reg);

	while (l) {
		l &= l - 1;
		writel(l, reg);
	}
}

static void t8112_mcc_channel_stop(void)
{
	unsigned int i;

	if (!t8112.mcc[0] || !t8112.mcc[1] || !t8112.mcc[2] || !t8112.mcc[3] || !t8112.mcc[4])
		return;

	if (t8112.mcc_ctl) {
		u64 q;

		writel(0x3e, t8112.mcc_ctl + 0x10);
		writel(0, t8112.mcc_ctl + 0x0c);
		writel(2, t8112.mcc_ctl + 0x2004);
		q = readq(t8112.mcc[0]);
		if (q) {
			q &= q - 1;
			writeq(q, t8112.mcc[0]);
		}
		if (q) {
			q &= q - 1;
			writeq(q, t8112.mcc[0]);
		}
		writel(0x3e, t8112.mcc_ctl + 0x10);
		writel(0, t8112.mcc_ctl + 0x0c);
		writel(0, t8112.mcc_ctl + 0x2004);
	}

	for (i = 0; i < 3; i++)
		t8112_mcc_clear_bits64(t8112.mcc[i]);
	for (i = 0; i < 4; i++)
		t8112_mcc_clear_bits64(t8112.mcc[i] + 0x800);
	t8112_mcc_clear_bits32(t8112.mcc[4] + 0x584);
	t8112_mcc_clear_bits32(t8112.mcc[4] + 0x588);
}

static void t8112_dcs_write(u32 val)
{
	u32 cur;

	writel(val, t8112.clk_mux + T8112_DCS_PERF_OFF);
	readl_poll_timeout_atomic(t8112.clk_mux + T8112_DCS_PERF_OFF, cur,
				  !(cur & T8112_DCS_BUSY), 1, T8112_DCS_TIMEOUT_US);
}

static void t8112_sleep_commit_regs(struct apple_sleep *s)
{
	bool pcore;
	u64 hid4_orig;
	unsigned int i;
	u32 val;

	sleep_ps_save(s);
	t8112_sleep_atc_off(s);
	writel(0, s->wdt + WDT_WD0_CTL);

	aic_sleep_mask_all();

	if (s->mbox) {
		s->resumes_before = READ_ONCE(s->mbox->resumes);
		WRITE_ONCE(s->mbox->resume_pa, __pa_symbol(s->soc->ops->resume));
	}

	pcore = t8112_is_pcore();
	hid4_orig = t8112_read_hid4(pcore);
	t8112_write_hid4(pcore, hid4_orig & ~T8112_HID4_DC_MASK);
	t8122_clean_used_ram();
	t8122_clean_kernel_image();
	t8122_clean_percpu_slc();
	t8122_clean_all_kptables();
	t8122_clean_state_poc(s);
	t8112_dcache_clean_all_levels();
	if (s->mbox)
		t8112_clean_range_slc((unsigned long)s->mbox,
				      (unsigned long)(s->mbox + 1));
	t8112_clean_range_slc((unsigned long)s, (unsigned long)(s + 1));
	t8112_clean_range_slc((unsigned long)&t8112, (unsigned long)(&t8112 + 1));
	t8112_clean_range_slc((unsigned long)current,
			      (unsigned long)current + sizeof(*current));
	t8112_clean_range_slc((unsigned long)task_stack_page(current),
			      (unsigned long)task_stack_page(current) + THREAD_SIZE);
	dsb(sy);
	t8112_write_hid4(pcore, hid4_orig);

	t8112_mcc_channel_stop();

	for (i = 0; i < ARRAY_SIZE(t8112_mux_park); i++) {
		t8112.mux_saved[i] = readl(t8112.clk_mux + t8112_mux_park[i]);
		writel(T8112_MUX_PARK_VAL, t8112.clk_mux + t8112_mux_park[i]);
	}

	for (i = 0; i < ARRAY_SIZE(t8112_tvm); i++) {
		t8112.tvm_saved[i] = readl(s->cllt + t8112_tvm[i]);
		writel(0, s->cllt + t8112_tvm[i]);
		readl_poll_timeout_atomic(s->cllt + t8112_tvm[i] + T8112_TVM_IDLE_OFF,
					  val, !(val & T8112_TVM_BUSY), 1,
					  T8112_TVM_TIMEOUT_US);
	}

	t8112.dcs_saved = readl(t8112.clk_mux + T8112_DCS_PERF_OFF);
	t8112_dcs_write(0x335);
	t8112_dcs_write(0x553);

	writel(PWRGATE_ON, s->pwrgate + T8112_PWRGATE_E);
	writel(PWRGATE_ON, s->pwrgate + T8112_PWRGATE_P);
	writel(0, s->cluster + T8112_CLUSTER_E);
	write_sysreg(ARCH_TIMER_CTRL_IT_MASK, cntp_ctl_el0);
	write_sysreg(ARCH_TIMER_CTRL_IT_MASK, cntv_ctl_el0);
	sysreg_clear_set_s(SYS_APL_DEEP_SLEEP, 0, DEEP_SLEEP_ENABLE);
	writel(0, s->cluster + T8112_CLUSTER_P);

	for (i = 0; i < ARRAY_SIZE(t8112_auto_off); i++) {
		val = readl(s->ps + t8112_auto_off[i]);
		t8112.auto_saved[i] = val;
		if (val & PS_AUTO_ENABLE)
			writel(val & ~PS_AUTO_ENABLE, s->ps + t8112_auto_off[i]);
	}
	t8112.commit_saved = true;
}

static void t8112_sleep_pre_commit(struct apple_sleep *s)
{
	bool pcore = t8112_is_pcore();
	u64 hid4_orig = t8112_read_hid4(pcore);

	t8112_write_hid4(pcore, hid4_orig & ~T8112_HID4_DISABLE_DC_MVA);
	if (s->mbox)
		t8112_clean_range_slc((unsigned long)s->mbox,
				      (unsigned long)(s->mbox + 1));
	t8112_clean_range_slc((unsigned long)s, (unsigned long)(s + 1));
	t8112_clean_range_slc((unsigned long)&t8112, (unsigned long)(&t8112 + 1));
	dsb(sy);
	t8112_write_hid4(pcore, hid4_orig);
}

static void t8112_sleep_wake(struct apple_sleep *s)
{
	u32 val;
	int i;

	writel(CLUSTER_ON, s->cluster + T8112_CLUSTER_E);
	s->cluster_e_ret = readl_poll_timeout_atomic(s->cluster + T8112_CLUSTER_E, val,
						     val & CLUSTER_E_READY, 1,
						     CLUSTER_TIMEOUT_US);
	writel(CLUSTER_ON, s->cluster + T8112_CLUSTER_P);

	writel(PWRGATE_ON, s->pwrgate + s->soc->pwrgate_wake[0]);
	writel(PWRGATE_ON, s->pwrgate + s->soc->pwrgate_wake[1]);

	if (t8112.commit_saved) {
		for (i = ARRAY_SIZE(t8112_auto_off) - 1; i >= 0; i--)
			if (t8112.auto_saved[i] & PS_AUTO_ENABLE)
				writel(t8112.auto_saved[i], s->ps + t8112_auto_off[i]);

		if (t8112.dcs_saved)
			t8112_dcs_write(t8112.dcs_saved & ~T8112_DCS_BUSY);

		for (i = ARRAY_SIZE(t8112_tvm) - 1; i >= 0; i--)
			writel(t8112.tvm_saved[i], s->cllt + t8112_tvm[i]);

		for (i = ARRAY_SIZE(t8112_mux_park) - 1; i >= 0; i--)
			writel(t8112.mux_saved[i], t8112.clk_mux + t8112_mux_park[i]);

		t8112.commit_saved = false;
	}

	if (s->ps_aon)
		sleep_ps_rewake(s);
	sleep_ps_raise(s, T8112_PS_GPIO);
	s->pins_lost = s->pins_saved_valid;

	val = readl(s->ps + T8112_PS_SEP);
	if (val & PS_DEV_DISABLE)
		writel(val & ~PS_DEV_DISABLE, s->ps + T8112_PS_SEP);

	writel(PWRGATE_ON, s->pwrgate + T8112_PWRGATE_E);
	writel(PWRGATE_ON, s->pwrgate + T8112_PWRGATE_P);
}

static void t8112_aic_mask_noop(void)
{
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

static const struct apple_sleep_wake_name t8112_wake_names[] = {
	{ 14, "AOP.GPIO.IRQ6" },
	{ 54, "NUB.SPMI0Sw3IRQ" },
	{ 76, "SMC.CPUWakeupAP" },
	{ 81, "SMC.OutboxNotEmpty" },
	{ 133, "ATC0.USBWakeup" },
	{ 134, "ATC1.USBWakeup" },
};

static const u32 t8112_wake_required[] = { 54 };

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
	.pre_commit = t8112_sleep_pre_commit,
	.wake = t8112_sleep_wake,
	.cpu_prepare = t8112_sleep_cpu_prepare,
	.cpu_restore = t8112_sleep_cpu_restore,
};

static const struct apple_sleep_soc t8112_sleep_soc = {
	.ops = &t8112_sleep_ops,
	.untested = true,
	.pen_deep = true,
	.el1_wfi = true,
	.early_context = true,
	.early_cpu_wfi = true,
	.boot_wfi_delay_ms = 2,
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
	.wake_status = 0x1c,
	.wake_words = 5,
	.wake_last_word = 0x03ffffff,
	.wake_names = t8112_wake_names,
	.nwake_names = ARRAY_SIZE(t8112_wake_names),
	.wake_required = t8112_wake_required,
	.nwake_required = ARRAY_SIZE(t8112_wake_required),
	.ps_aon_debug_switch = T8112_AON_DEBUG_SWITCH,
	.ps = {
		.disp = { { T8112_PS_DISP0_CPU0, T8112_PS_DISP0_FE, T8112_PS_DISP0_SYS } },
		.sio_cpu = T8112_PS_SIO_CPU,
		.sep = T8112_PS_SEP,
		.gpio = T8112_PS_GPIO,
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
