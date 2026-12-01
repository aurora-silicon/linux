/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * T6000 (M1 Pro, J314s: two E cores and two P clusters of three). Included by sleep.c.
 *
 * The sequence is macOS 13's (its PMGR's sleep entry and exit, and the kernel's last
 * steps before the sleep): the boot core quiesces the memory controller, the error and counter
 * blocks, the internal PCIe block's handshake, the CPU complexes, the memory clock and the AFR
 * fabric, takes every cluster's target to 0 and parks the SoC clocks on the reference clock.
 * Only then are the parked cores stopped, the late power-state image written, and the S2R
 * timer started. Every core then writes back its L1 and takes a WFI without retention.
 *
 * Register map: the PMGR power-state blocks, CPU start, wake, watchdog, S2R timer, NUB SPMI
 * vector enables and PMP telemetry are the sleep node's reg, the NCO its apple,nco; the CPU
 * complexes, memory controllers and the other blocks the sequence touches once are fixed for
 * the SoC and mapped here, as on T8103. None of them is claimed: their own drivers map them too.
 */

/* In "ps" (ADT /arm-io/pmgr reg[0], 0x28e080000) */
#define T6000_PS_AFR			0x1e8
#define T6000_PS_PMP			0x2d8
#define T6000_CLUSTER_PS		0x18000

#define T6000_PS_BASE			0x28e080000ULL
#define T6000_PS_EAST_BASE		0x28e580000ULL
#define T6000_PS_SIZE			0x1000

/*
 * The PMGR's cluster words, one per ADT soc-clusters entry: target in [3:0], bit 4 set while
 * it changes. The three CPU clusters go down with their cores.
 */
#define T6000_CLUSTERS			9
#define T6000_CLUSTER_EACC		0
#define T6000_CLUSTER_PACC0		1
#define T6000_CLUSTER_PACC1		2
#define T6000_CLUSTER_ANE0		3
#define T6000_CLUSTER_AFR		5
#define T6000_CLUSTER_DISPLAY		6
#define T6000_CLUSTER_AVEMSR		8
#define T6000_CLUSTERS_CPU		(BIT(T6000_CLUSTER_EACC) | BIT(T6000_CLUSTER_PACC0) | \
					 BIT(T6000_CLUSTER_PACC1))
#define T6000_CLUSTERS_VALID		(T6000_CLUSTERS_CPU | BIT(T6000_CLUSTER_ANE0) | \
					 BIT(T6000_CLUSTER_AFR) | BIT(T6000_CLUSTER_DISPLAY) | \
					 BIT(T6000_CLUSTER_AVEMSR))
#define T6000_CLUSTER_TARGET		GENMASK(3, 0)
#define T6000_CLUSTER_BUSY		BIT(4)

/* The CPU complexes' ACC blocks (64-bit registers): ECPU, PCPU0, PCPU1 */
#define T6000_ACC_BASE			0x210e20000ULL
#define T6000_ACC_STRIDE		0x1000000ULL
#define T6000_ACCS			3
#define T6000_ACC_SIZE			0x29000
#define T6000_ACC_DVFS			0x00020
#define T6000_ACC_DVFS_APSC_OFF		BIT_ULL(22)
#define T6000_ACC_DVFS_BUSY		BIT_ULL(7)
#define T6000_ACC_DVFS_RELOCK		0x100101ULL
#define T6000_ACC_DVFS_APSC_MACOS	0x40000500101ULL
#define T6000_ACC_LLC_THRTL		0x20240
#define T6000_ACC_AMX_THRTL		0x20250
#define T6000_ACC_THRTL_EN		BIT_ULL(63)
#define T6000_ACC_PERF			0x00660
#define T6000_ACC_PERF_EN		0x15ULL
#define T6000_ACC_ENERGY		0x28080
#define T6000_ACC_ENERGY_EN		(BIT_ULL(63) | BIT_ULL(61))
#define T6000_ACC_PPT_THRTL		0x28400

enum { T6000_ACCR_PERF, T6000_ACCR_ENERGY, T6000_ACCR_AMX, T6000_ACCR_LLC, T6000_ACCR_PPT,
	T6000_ACCR_DVFS, T6000_ACCR_N };

static const u32 t6000_acc_regs[T6000_ACCR_N] = {
	[T6000_ACCR_PERF] = T6000_ACC_PERF,
	[T6000_ACCR_ENERGY] = T6000_ACC_ENERGY,
	[T6000_ACCR_AMX] = T6000_ACC_AMX_THRTL,
	[T6000_ACCR_LLC] = T6000_ACC_LLC_THRTL,
	[T6000_ACCR_PPT] = T6000_ACC_PPT_THRTL,
	[T6000_ACCR_DVFS] = T6000_ACC_DVFS,
};

/* ClkGenSOC: five muxes onto the reference clock, in macOS's order (0x160 stays) */
#define T6000_CLKGEN_MUX		0x28e03815cULL
#define T6000_CLKGEN_SIZE		0x18
#define T6000_CLKGEN_MUXES		5
#define T6000_CLKGEN_ON			BIT(31)
#define T6000_CLKGEN_BUSY		BIT(30)
#define T6000_CLKGEN_SEL		GENMASK(27, 24)
static const u8 t6000_clkgen_mux_off[T6000_CLKGEN_MUXES] = { 0x08, 0x10, 0x0c, 0x00, 0x14 };

/* PLL 0, left in off mode 3 as macOS's setPLLOffMode() leaves it */
#define T6000_PLL0			0x28e224000ULL
#define T6000_PLL_ON			BIT(0)
#define T6000_PLL_OFF_OK		BIT(1)
#define T6000_PLL_OFF_MODE		GENMASK(5, 3)
#define T6000_PLL_BUSY			BIT(31)

/* The memory clock's performance state (_setDCSPerfState) */
#define T6000_DCS_PS			0x28e20c800ULL
#define T6000_DCS_PS_TARGET		GENMASK(3, 0)
#define T6000_DCS_PS_BUSY		BIT(31)

/*
 * The memory controllers: each AMCC drained (+0x1c00 = 0 under the +0x10000c lock, +0x1c04
 * polled to 0), and each DCS's +0x10 with bit 12 on as XNU sets it at boot.
 */
#define T6000_AMCCS			4
#define T6000_AMCC_BASE			0x200000000ULL
#define T6000_AMCC_STRIDE		0x1000000ULL
#define T6000_AMCC_MAP			0x160000
#define T6000_AMCC_DRAIN_CTL		0x1c00
#define T6000_AMCC_DRAIN_CNT		0x1c04
#define T6000_AMCC_LOCK			0x10000c
#define T6000_DCS_PER_AMCC		4
#define T6000_DCS_OFF(k)		(0x200000ULL * ((k) + 1))
#define T6000_DCS_CTL			0x10
#define T6000_DCS_CTL_IBOOT		0x70a0100
#define T6000_DCS_CTL_MACOS		0x70a1100

/* The internal PCIe block's quiesce handshake: 0x8014 = 1, then 0x82bc = 1, 2, 4 */
#define T6000_APCIE_Q_8014		0x58c008014ULL
#define T6000_APCIE_Q_82BC		0x58c0082bcULL

/* In "ptd" (PMP telemetry): the word macOS sets to 4 right after slpw */
#define T6000_PTD_SLEEP			0x18328

/* In "spmi-irq": the NUB SPMI vector enables, the clear words 0x40 above */
#define T6000_SPMI_WORDS		7
#define T6000_SPMI_CLEAR		0x40
/* Vector 2: the PMU RTC's alarm, on before the S2R timer as macOS has it */
#define T6000_SPMI_VEC_RTC		BIT(2)

/*
 * The NCO block (apple,nco): its five channels clock the MCA clusters. Every enable bit
 * stays on across the sleep, and the sleep resets each channel's rate registers.
 */
#define T6000_NCO_CHANS			5
#define T6000_NCO_STRIDE		0x4000
#define T6000_NCO_REG_CTRL		0x00
#define T6000_NCO_REG_DIV		0x04
#define T6000_NCO_REG_INC1		0x08
#define T6000_NCO_REG_INC2		0x0c
#define T6000_NCO_REG_ACCINIT		0x10
#define T6000_NCO_CTRL_EN		BIT(31)

/* The NUB PMGR's power words: they keep their state through the sleep */
#define T6000_NUB_PS			0x292280000ULL

/* WD1 from the late image to the wake: it keeps counting through the sleep */
#define T6000_WDT_GO_SECS		120
/* WD1 from the wake to .end: counted again from 0, for the device resume */
#define T6000_WDT_WAKE_SECS		170U

/* After the late image, before the S2R timer */
#define T6000_PS_LATE_MS		200
/* The wake's power-domain walk: passes, 10 ms apart, while some are still off */
#define T6000_PSALL_PASSES		30
#define T6000_PSALL_MAX			256
#define T6000_PSALL_BASES		8

/* SIQ_CFG (SYS_APL_SIQ_CFG_EL1): whether the AIC delivers IRQs to this core */
#define T6000_SIQ_CFG_ROUTE		GENMASK_ULL(1, 0)
#define T6000_SIQ_CFG_ROUTE_NONE	3

/* Each core's power-down overrides */
#define T6000_CYC_OVRD			sys_reg(3, 5, 15, 5, 0)
#define T6000_CYC_DISABLE_WFI_RET	BIT_ULL(0)
#define T6000_CYC_FIQ_MODE		GENMASK_ULL(21, 20)
#define T6000_CYC_IRQ_MODE		GENMASK_ULL(23, 22)
#define T6000_CYC_WFI_MODE		GENMASK_ULL(25, 24)
#define T6000_ACC_OVRD			sys_reg(3, 5, 15, 6, 0)
#define T6000_ACC_PWR_DN_SRM		GENMASK_ULL(14, 13)
#define T6000_ACC_DIS_L2_FLUSH		GENMASK_ULL(16, 15)
#define T6000_ACC_TRAIN_DOWN_LINK	GENMASK_ULL(18, 17)
#define T6000_ACC_POWER_DOWN_CPM	GENMASK_ULL(26, 25)
#define T6000_ACC_DISABLE_PIO_ON_WFI	BIT_ULL(32)
#define T6000_ACC_DEEP_SLEEP		BIT_ULL(34)

/*
 * The head of macOS's PMGR sleep entry, in its order: the error-handler enables, the
 * performance counters, then the SoC voltage monitors. Each written 0, and put back in reverse
 * at the wake.
 */
static const u64 t6000_zero_pa[] = {
	0x282000a00, 0x304000a00, 0x383000a00, 0x402000a00,
	0x28e0ad000, 0x28e0f8000, 0x28e0f9000, 0x28e0fa000, 0x28e0fb000, 0x28e0fc000,
	0x28e0fd000, 0x28e070000, 0x28e5d8000,
	0x28e5e0000, 0x28e5e4000, 0x28e0c8200, 0x28e0c8400, 0x28e0c8600, 0x28e0c8000,
};

/*
 * The PMGR as macOS has it at the S2R timer, written raw right before it, without polling:
 * address, value. Address 0 waits that many microseconds.
 */
static const u64 t6000_ps_late[][2] = {
	{ 0x28e580160, 0x1f0000ff }, { 0x28e580180, 0x1f0000ff }, { 0x0, 0x7d0 },
	{ 0x2922800d0, 0x300 }, { 0x2922800e0, 0x300 }, { 0x2922800d8, 0x300 },
	{ 0x292280088, 0x300 }, { 0x292280098, 0x300 }, { 0x292280090, 0x300 },
	{ 0x2922800a0, 0x300 }, { 0x28e080330, 0x300 }, { 0x28e080340, 0x300 },
	{ 0x28e080350, 0x300 }, { 0x28e080360, 0x300 }, { 0x28e080238, 0x300 },
	{ 0x28e0802f8, 0x300 }, { 0x28e080300, 0x300 }, { 0x28e580250, 0x200 },
	{ 0x28e580258, 0x200 }, { 0x28e580260, 0x200 }, { 0x28e580268, 0x200 },
	{ 0x28e580270, 0x200 }, { 0x292280078, 0x200 }, { 0x28e080220, 0x1000030f },
	{ 0x28e580160, 0x1000030f }, { 0x28e580178, 0x1000030f }, { 0x28e080320, 0x1000030f },
	{ 0x28e080138, 0x1400024f }, { 0x28e080140, 0x1400024f }, { 0x28e0802e8, 0x1f0003ff },
	{ 0x28e0802f0, 0x1f0003ff }, { 0x28e080148, 0xff }, { 0x28e080120, 0xff },
	{ 0x28e080130, 0xff }, { 0x28e580188, 0xf0002ff }, { 0x28e580190, 0x2ff },
	{ 0x28e5801e8, 0xff }, { 0x28e580218, 0x1f0000ff }, { 0x28e580220, 0x1f0000ff },
	{ 0x28e580228, 0x1f0000ff }, { 0x28e580238, 0xff }, { 0x28e580248, 0xff },
	{ 0x28e580278, 0x2ff }, { 0x28e5802d0, 0x3ff }, { 0x28e5803b8, 0x1f0003ff },
	{ 0x28e038104, 0x80100000 }, { 0x28e038108, 0x80100000 }, { 0x28e03810c, 0x80100000 },
	{ 0x28e038114, 0x8a100100 }, { 0x28e038120, 0x85100100 }, { 0x28e038124, 0x85100100 },
	{ 0x28e038128, 0x87100100 }, { 0x28e03812c, 0x87100100 }, { 0x28e038130, 0x87100100 },
	{ 0x28e038134, 0x87100100 }, { 0x28e038138, 0x87100100 }, { 0x28e03813c, 0x87100100 },
	{ 0x28e038148, 0x80100100 }, { 0x28e03814c, 0x85100100 }, { 0x28e038160, 0x85100100 },
	{ 0x28e038180, 0x87100000 }, { 0x28e038184, 0x87100000 }, { 0x28e038188, 0x87100000 },
	{ 0x28e03818c, 0x87100100 }, { 0x292240000, 0x80100010 }, { 0x28e20c000, 0x333 },
	{ 0x0, 0x7d0 }, { 0x28e580188, 0xf00000f }, { 0x39bc00044, 0x0 },
	{ 0x39bc08114, 0x0 }, { 0x39b0040fc, 0x0 }, { 0x39b0080fc, 0x0 },
	{ 0x28e080138, 0x0 }, { 0x28e080320, 0x0 }, { 0x28e038098, 0x0 },
	{ 0x28e03809c, 0x0 }, { 0x28e0380a0, 0x0 }, { 0x28e0380a4, 0x0 },
	{ 0x0, 0x64 },
};

#define T6000_PS_LATE_N			ARRAY_SIZE(t6000_ps_late)
#define T6000_PS_LATE_SIO_CPU_PS	0x28e580188ULL
#define T6000_PS_LATE_SIO_ASC		0x39bc00000ULL

static struct t6000_sleep {
	void __iomem *ps_east, *spmi_irq, *nco, *ptd;
	void __iomem *cluster_ps, *afr_ps, *pmp_ps;
	void __iomem *dcs, *pll, *clkgen, *apcie_8014, *apcie_82bc;
	void __iomem *acc[T6000_ACCS];
	void __iomem *amcc[T6000_AMCCS], *dcs_blk[T6000_AMCCS][T6000_DCS_PER_AMCC];
	void __iomem *zero[ARRAY_SIZE(t6000_zero_pa)];
	void __iomem *ps_late_reg[T6000_PS_LATE_N];
	/* The PMP, whose stop lets the commit take the memory clock down */
	struct device_node *pmp_np;
	/* The boot core, which takes its WFI last */

	/* This attempt */
	bool committed, quiesce, pmp_idled;
	u32 socq_done;

	/* The cluster words the quiesce wrote, as it found them */
	u32 cluster_written, cluster_saved[T6000_CLUSTERS];
	/*
	 * The AFR cluster word as it was before the GPU's lowering took it to 0 (written by
	 * sleep-t6000-display.inc): a quiesce restore of 0 leaves it busy and the next sleep
	 * stalls. Put back once: by the display's undo after a sleep given up, else by the
	 * quiesce restore.
	 */
	u32 afr_cl_pre;
	bool afr_cl_valid;

	u64 acc_saved[T6000_ACCS][T6000_ACCR_N];
	u64 relock_saved[2];
	u32 mux_saved[T6000_CLKGEN_MUXES], mux_n;
	u32 pll_saved, dcs_saved, afr_saved;
	u32 zero_saved[ARRAY_SIZE(t6000_zero_pa)];
	u32 apcie_saved[2];
	u32 mcc_done;

	/* The SPMI vector enables as their irqchip had them */
	u32 spmi_saved[T6000_SPMI_WORDS];
	bool spmi_written;

	/* The NCO channels whose enable bit prepare_regs set */
	u8 nco_forced;
	/* Each NCO channel's control, divider and increments as prepare_regs found them */
	u32 nco_saved[T6000_NCO_CHANS][4];

	/* The PTD sleep word before .prepare set it to 4 */
	u32 ptd_sleep_saved;
	bool ptd_noticed;

	/* The late image's words as Linux had them, for the wake */
	u32 ps_late_saved[T6000_PS_LATE_N];
	DECLARE_BITMAP(ps_late_is_ps, T6000_PS_LATE_N);
	DECLARE_BITMAP(ps_late_has_saved, T6000_PS_LATE_N);
	bool ps_late_applied;

	/* The display blocks are down for this sleep and come back with a given-up one */
	bool disp_undo_due;

	/* Every PMGR power word with a node, as before the sleep, walked back up at the wake */
	struct {
		struct device_node *np;
		void __iomem *reg;
		const char *name;
		u64 pa;
		u32 saved;
	} psall[T6000_PSALL_MAX];
	unsigned int psall_n, psall_pass, psall_stuck;
	bool psall_armed;
	struct {
		resource_size_t start;
		void __iomem *base;
	} psall_base[T6000_PSALL_BASES];
	unsigned int psall_nbase;

	/* The memory controllers' power words at the first sleep's S2R timer */
	u32 go_base[T6000_PSALL_MAX];
	bool go_base_taken;
} t6000_sleep;

#define T6000_SOCQ_COUNTERS		BIT(0)
#define T6000_SOCQ_THROTTLERS		BIT(1)
#define T6000_SOCQ_APSC			BIT(2)
#define T6000_SOCQ_CLKGEN		BIT(3)
#define T6000_SOCQ_PLL			BIT(4)
#define T6000_SOCQ_DCS			BIT(5)
#define T6000_SOCQ_AFR			BIT(6)
#define T6000_SOCQ_ZEROS		BIT(7)
#define T6000_SOCQ_APCIE		BIT(8)
#define T6000_SOCQ_RELOCK		BIT(9)
#define T6000_SOCQ_MCC			BIT(10)
#define T6000_MCC_DCS_LP		BIT(2)

#include "sleep-t6000-display.inc"

/* Mapped for good, non-posted, or NULL */
static void __iomem *t6000_ioremap(struct apple_sleep *s, phys_addr_t pa, size_t len)
{
	void __iomem *base = ioremap_np(pa, len);

	if (base && devm_add_action_or_reset(s->dev, apple_sleep_iounmap, (void __force *)base))
		return NULL;
	return base;
}

static void __iomem *t6000_ps(u64 pa)
{
	struct apple_sleep *s = apple_sleep;

	if (pa >= T6000_PS_BASE && pa < T6000_PS_BASE + T6000_PS_SIZE)
		return s->ps + (pa - T6000_PS_BASE);
	if (pa >= T6000_PS_EAST_BASE && pa < T6000_PS_EAST_BASE + T6000_PS_SIZE)
		return t6000_sleep.ps_east + (pa - T6000_PS_EAST_BASE);
	return NULL;
}

/* E cores 0.0.n, P cores 0.1.n and 0.2.n: MPIDR's affinity 1 is the cluster */
static bool t6000_sleep_cpu_valid(u64 mpidr)
{
	unsigned int cluster = MPIDR_AFFINITY_LEVEL(mpidr, 1);

	return !(mpidr & ~MPIDR_HWID_BITMASK) && !MPIDR_AFFINITY_LEVEL(mpidr, 3) &&
	       MPIDR_AFFINITY_LEVEL(mpidr, 2) == !!cluster && cluster < 3;
}

/*
 * Each core's power-down overrides as Linux has them, back after a refusal, and its SIQ_CFG
 * from before it went offline. @held: it answered a sleep's hold and has not been restored
 * since. @siq_saved: @siq holds what the core had before it went offline, and is not back
 * yet; any value is one, 0 included (route field 0 is a route).
 */
struct t6000_cpu_control {
	u64 cyc, acc, siq;
	bool saved, held, siq_saved;
};

static DEFINE_PER_CPU(struct t6000_cpu_control, t6000_cpu_control);

/*
 * As XNU does for a core going offline: the AIC stops delivering IRQs to it while it can
 * still take them. AICv2 can't steer an IRQ, so one delivered after the core masked them
 * would stay pending there: its device never sees it handled, and the core keeps aborting
 * its power down at the sleep's commit. Runs on that core, interrupts on.
 */
static int t6000_cpu_down_prep(unsigned int cpu)
{
	struct t6000_cpu_control *c = this_cpu_ptr(&t6000_cpu_control);
	u64 siq = read_sysreg_s(SYS_APL_SIQ_CFG_EL1);

	c->siq = siq;
	c->siq_saved = true;
	write_sysreg_s(siq | FIELD_PREP(T6000_SIQ_CFG_ROUTE, T6000_SIQ_CFG_ROUTE_NONE),
		       SYS_APL_SIQ_CFG_EL1);
	isb();

	return 0;
}

/* Back online, after an offline that was rolled back or through a reset after a wake */
static void t6000_cpu_siq_restore(struct t6000_cpu_control *c)
{
	if (!c->siq_saved)
		return;
	if (FIELD_GET(T6000_SIQ_CFG_ROUTE, read_sysreg_s(SYS_APL_SIQ_CFG_EL1)) ==
	    T6000_SIQ_CFG_ROUTE_NONE) {
		write_sysreg_s(c->siq, SYS_APL_SIQ_CFG_EL1);
		isb();
	}
	c->siq_saved = false;
}

static int t6000_cpu_online(unsigned int cpu)
{
	t6000_cpu_siq_restore(this_cpu_ptr(&t6000_cpu_control));

	return 0;
}

static void t6000_cpuhp_remove(void *data)
{
	cpuhp_remove_state_nocalls((enum cpuhp_state)(uintptr_t)data);
}

static int t6000_sleep_cpu_prepare(u64 mpidr)
{
	struct t6000_cpu_control *c = this_cpu_ptr(&t6000_cpu_control);

	if (!is_kernel_in_hyp_mode())
		return -EOPNOTSUPP;
	c->held = true;
	if (!c->saved) {
		c->cyc = read_sysreg_s(T6000_CYC_OVRD);
		c->acc = read_sysreg_s(T6000_ACC_OVRD);
		c->saved = true;
	}
	return 0;
}

/*
 * Called by a held core that a refused sleep sends back to the park, and by every core that
 * comes online through the spin table, before any CPU hotplug callback of its own runs: the
 * AIC's reads the route there. A core still parked keeps the route at none until then.
 */
static void t6000_sleep_cpu_restore(u64 mpidr)
{
	struct t6000_cpu_control *c = this_cpu_ptr(&t6000_cpu_control);
	bool parked = c->held && !pm_resume_via_firmware();

	c->held = false;
	if (!parked)
		t6000_cpu_siq_restore(c);
	if (!c->saved)
		return;
	write_sysreg_s(c->acc, T6000_ACC_OVRD);
	write_sysreg_s(c->cyc, T6000_CYC_OVRD);
	isb();
	c->saved = false;
}

/*
 * void t6000_cpu_off(u64 cyc_ovrd, u64 acc_ovrd): a core's last instructions, as XNU takes
 * them. The data cache off and L1 written back and invalidated by set and way (the L2 and the
 * memory cache are the hardware's), the timers off, ACC_OVRD then CYC_OVRD written, then WFI
 * until the power goes. Uses no stack once the cache is off. Never returns.
 *
 * int t6000_cpu_sleep(u64 cyc_ovrd, u64 acc_ovrd): the same for the boot core, the last one.
 * A pending fast IPI is acknowledged before each WFI, as on T8103. Another interrupt already
 * pending keeps the core from powering down and its WFI returns at once: the data cache goes
 * back on and it returns -EBUSY rather than wait there for the watchdog.
 */
asm("	.pushsection .text, \"ax\"\n"
"	.type	t6000_cpu_off, %function\n"
"t6000_cpu_off:\n"
"	mov	x11, #0\n"
"	b	0f\n"
"	.size	t6000_cpu_off, . - t6000_cpu_off\n"
"	.type	t6000_cpu_sleep, %function\n"
"t6000_cpu_sleep:\n"
"	mov	x11, #1\n"
"0:	msr	daifset, #0xf\n"
"	mrs	x3, sctlr_el1\n"
"	bic	x3, x3, #(1 << 2)\n"
"	msr	sctlr_el1, x3\n"
"	isb\n"
"	msr	csselr_el1, xzr\n"
"	isb\n"
"	mrs	x3, ccsidr_el1\n"
"	and	x4, x3, #7\n"
"	add	x4, x4, #4\n"
"	ubfx	x5, x3, #3, #10\n"
"	ubfx	x6, x3, #13, #15\n"
"	clz	w7, w5\n"
"1:	mov	x8, x6\n"
"2:	lsl	x9, x5, x7\n"
"	lsl	x10, x8, x4\n"
"	orr	x9, x9, x10\n"
"	dc	cisw, x9\n"
"	subs	x8, x8, #1\n"
"	b.ge	2b\n"
"	subs	x5, x5, #1\n"
"	b.ge	1b\n"
"	dsb	sy\n"
"	isb\n"
/* A pending timer, even a masked one, keeps the core from powering down */
"	msr	cntp_ctl_el0, xzr\n"
"	msr	cntv_ctl_el0, xzr\n"
"	mrs	x3, CurrentEL\n"
"	cmp	x3, #(2 << 2)\n"
"	b.ne	3f\n"
"	msr	s3_5_c14_c2_1, xzr\n"	/* CNTP_CTL_EL02 */
"	msr	s3_5_c14_c3_1, xzr\n"	/* CNTV_CTL_EL02 */
"3:	msr	s3_5_c15_c6_0, x1\n"	/* ACC_OVRD */
"	msr	s3_5_c15_c5_0, x0\n"	/* CYC_OVRD */
"	isb\n"
"	mov	x9, #1\n"
"4:	msr	s3_5_c15_c1_1, x9\n"	/* IPI_SR: a fast IPI ends WFI */
"	dsb	sy\n"
"	isb\n"
"	wfi\n"
"	cbnz	x11, 5f\n"
"	b	4b\n"
"5:	mrs	x3, sctlr_el1\n"
"	orr	x3, x3, #(1 << 2)\n"
"	msr	sctlr_el1, x3\n"
"	isb\n"
"	mov	x0, #-16\n"	/* -EBUSY */
"	ret\n"
"	.size	t6000_cpu_sleep, . - t6000_cpu_sleep\n"
"	.popsection\n"
);
void t6000_cpu_off(u64 cyc_ovrd, u64 acc_ovrd);
int t6000_cpu_sleep(u64 cyc_ovrd, u64 acc_ovrd);

/* macOS's enableCluster(false): the target to 0; a CPU cluster goes down with its cores */
static void t6000_cluster_write(struct t6000_sleep *t, unsigned int i)
{
	void __iomem *reg = t->cluster_ps + 4 * i;
	u32 val;

	t->cluster_saved[i] = readl(reg);
	writel(t->cluster_saved[i] & ~T6000_CLUSTER_TARGET, reg);
	t->cluster_written |= BIT(i);
	if (!(T6000_CLUSTERS_CPU & BIT(i)))
		readl_poll_timeout_atomic(reg, val, !(val & T6000_CLUSTER_BUSY), 1, 10000);
}

/* The boot core's own cluster, if the quiesce left it */
static void t6000_cluster_eacc(struct t6000_sleep *t)
{
	if (!t->quiesce || (t->cluster_written & BIT(T6000_CLUSTER_EACC)))
		return;
	t6000_cluster_write(t, T6000_CLUSTER_EACC);
}

/*
 * On every core before its last WFI: no retention, woken by a reset; IRQ and FIQ modes 0 so
 * a wake interrupt still reaches the core.
 */
static void t6000_deep_ovrd(u64 *cyc, u64 *acc)
{
	*cyc &= ~(T6000_CYC_WFI_MODE | T6000_CYC_IRQ_MODE | T6000_CYC_FIQ_MODE);
	*cyc |= FIELD_PREP(T6000_CYC_WFI_MODE, 3) | T6000_CYC_DISABLE_WFI_RET;
	*acc &= ~(T6000_ACC_PWR_DN_SRM | T6000_ACC_DIS_L2_FLUSH | T6000_ACC_TRAIN_DOWN_LINK |
		  T6000_ACC_POWER_DOWN_CPM);
	*acc |= FIELD_PREP(T6000_ACC_PWR_DN_SRM, 3) | FIELD_PREP(T6000_ACC_DIS_L2_FLUSH, 2) |
		FIELD_PREP(T6000_ACC_TRAIN_DOWN_LINK, 3) | FIELD_PREP(T6000_ACC_POWER_DOWN_CPM, 3) |
		T6000_ACC_DISABLE_PIO_ON_WFI | T6000_ACC_DEEP_SLEEP;
}

/* A stopped core's last WFI; the boot core's is t6000_sleep_boot_sleep() */
static void t6000_deep_wfi_arm(void)
{
	u64 cyc = read_sysreg_s(T6000_CYC_OVRD), acc = read_sysreg_s(T6000_ACC_OVRD);

	t6000_deep_ovrd(&cyc, &acc);
	t6000_cpu_off(cyc, acc);
	unreachable();
}

static void t6000_quiesce_restore(struct t6000_sleep *t);
static void t6000_spmi_restore(struct t6000_sleep *t);

/*
 * The boot core, the last one, first gives its own cluster's target a last chance, as macOS
 * does after it releases the others. Back only if an interrupt already pending ended its WFI:
 * the sleep is given up, and the quiesce and the RTC alarm's vector go back first.
 */
static int t6000_sleep_boot_sleep(void)
{
	struct t6000_sleep *t = &t6000_sleep;
	u64 cyc = read_sysreg_s(T6000_CYC_OVRD), acc = read_sysreg_s(T6000_ACC_OVRD);
	int ret;

	t6000_cluster_eacc(t);
	t6000_deep_ovrd(&cyc, &acc);
	ret = t6000_cpu_sleep(cyc, acc);
	t6000_quiesce_restore(t);
	t6000_spmi_restore(t);
	return ret;
}

/* The late image touches SIO's CPU, mailbox and DARTs only while SIO's CPU word is on. */
static bool t6000_ps_late_sio_pa(u64 pa)
{
	return (pa >= T6000_PS_LATE_SIO_ASC && pa < T6000_PS_LATE_SIO_ASC + 0x100) ||
	       (pa >= 0x39bc08100ULL && pa < 0x39bc08120ULL) ||
	       (pa >= 0x39b004000ULL && pa < 0x39b004200ULL) ||
	       (pa >= 0x39b008000ULL && pa < 0x39b008200ULL);
}

/* PMGR registers only, and none that iBoot armed or that must never be touched */
static bool t6000_restore_pa_ok(u64 pa)
{
	if (pa < 0x28e000000ULL || pa >= 0x293000000ULL)
		return false;
	if ((pa >= 0x28e200000ULL && pa < 0x28e208000ULL) ||
	    (pa >= 0x28e941000ULL && pa < 0x28e942000ULL) ||
	    (pa >= 0x28e59c000ULL && pa < 0x28e59d000ULL) ||
	    (pa >= 0x28e099000ULL && pa < 0x28e099078ULL) ||
	    (pa >= 0x292000200ULL && pa < 0x292000204ULL) ||
	    (pa >= 0x2922b0000ULL && pa < 0x2922b0100ULL) ||
	    (pa >= 0x2922c0000ULL && pa < 0x2922c0314ULL) ||
	    (pa >= 0x2922dc21cULL && pa < 0x2922dc22cULL) ||
	    (pa >= 0x2925c0000ULL && pa < 0x2925d4000ULL) ||
	    (pa >= 0x292f00000ULL && pa < 0x292f70000ULL))
		return false;
	return true;
}

/* A power word some PMGR power-state node describes */
static bool t6000_pa_is_ps(u64 pa)
{
	struct device_node *np, *parent;
	struct resource res;
	bool found = false;
	u32 off;

	for_each_compatible_node(np, NULL, "apple,pmgr-pwrstate") {
		if (of_property_read_u32(np, "reg", &off))
			continue;
		parent = of_get_parent(np);
		if (parent && !of_address_to_resource(parent, 0, &res) && res.start + off == pa)
			found = true;
		of_node_put(parent);
		if (found) {
			of_node_put(np);
			break;
		}
	}
	return found;
}

static void __iomem *t6000_psall_map(struct apple_sleep *s, struct device_node *parent,
				     resource_size_t *start)
{
	struct t6000_sleep *t = &t6000_sleep;
	struct resource res;
	unsigned int b;

	if (of_address_to_resource(parent, 0, &res))
		return NULL;
	*start = res.start;
	for (b = 0; b < t->psall_nbase; b++)
		if (t->psall_base[b].start == res.start)
			return t->psall_base[b].base;
	if (t->psall_nbase == T6000_PSALL_BASES)
		return NULL;
	t->psall_base[b].start = res.start;
	t->psall_base[b].base = t6000_ioremap(s, res.start, resource_size(&res));
	if (t->psall_base[b].base)
		t->psall_nbase++;
	return t->psall_base[b].base;
}

/* Every PMGR power word with a node, but SEP's, AFC's and AFI's */
static int t6000_psall_init(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;
	struct device_node *np, *parent;
	resource_size_t start;
	void __iomem *base;
	const char *label;
	u32 off;

	for_each_compatible_node(np, NULL, "apple,pmgr-pwrstate") {
		if (t->psall_n == T6000_PSALL_MAX) {
			of_node_put(np);
			break;
		}
		label = NULL;
		of_property_read_string(np, "label", &label);
		if (!label || !strcmp(label, "sep") || !strcmp(label, "afc") ||
		    !strcmp(label, "afi"))
			continue;
		if (of_property_read_u32(np, "reg", &off))
			continue;
		parent = of_get_parent(np);
		base = parent ? t6000_psall_map(s, parent, &start) : NULL;
		of_node_put(parent);
		if (!base || !t6000_restore_pa_ok(start + off))
			continue;
		of_node_get(np);
		if (devm_add_action_or_reset(s->dev, apple_sleep_put_node, np)) {
			of_node_put(np);
			return -ENOMEM;
		}
		t->psall[t->psall_n].np = np;
		t->psall[t->psall_n].reg = base + off;
		t->psall[t->psall_n].name = label;
		t->psall[t->psall_n].pa = start + off;
		t->psall_n++;
	}
	return 0;
}

/* The NCO block of the sleep node's apple,nco: mapped, not requested, as its driver has it. */
static void __iomem *t6000_map_nco(struct apple_sleep *s)
{
	struct device_node *np = of_parse_phandle(s->dev->of_node, "apple,nco", 0);
	struct resource res;
	void __iomem *base;
	int ret;

	if (!np)
		return IOMEM_ERR_PTR(-ENODEV);
	ret = of_address_to_resource(np, 0, &res);
	of_node_put(np);
	if (ret || resource_size(&res) < T6000_NCO_CHANS * T6000_NCO_STRIDE)
		return IOMEM_ERR_PTR(-EINVAL);
	base = ioremap_np(res.start, resource_size(&res));
	if (!base || devm_add_action_or_reset(s->dev, apple_sleep_iounmap, (void __force *)base))
		return IOMEM_ERR_PTR(-ENOMEM);
	return base;
}

static int t6000_sleep_map_regs(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;
	unsigned int i, a;
	int ret;

	s->ps = apple_sleep_map(s->dev, "ps");
	t->ps_east = apple_sleep_map(s->dev, "ps-east");
	s->cpu_start = apple_sleep_map(s->dev, "cpu-start");
	s->wake = apple_sleep_map(s->dev, "wake");
	s->wdt = apple_sleep_map(s->dev, "wdt");
	s->commit = apple_sleep_map(s->dev, "commit");
	t->spmi_irq = apple_sleep_map(s->dev, "spmi-irq");
	t->nco = t6000_map_nco(s);
	t->ptd = apple_sleep_map(s->dev, "ptd");
	if (IS_ERR(s->ps) || IS_ERR(t->ps_east) || IS_ERR(s->cpu_start) || IS_ERR(s->wake) ||
	    IS_ERR(s->wdt) || IS_ERR(s->commit) || IS_ERR(t->spmi_irq) || IS_ERR(t->nco) ||
	    IS_ERR(t->ptd))
		return dev_err_probe(s->dev, -EINVAL,
				     "ps, ps-east, cpu-start, wake, wdt, commit, spmi-irq, ptd and apple,nco must all be mapped\n");
	t->cluster_ps = s->ps + T6000_CLUSTER_PS;
	t->afr_ps = s->ps + T6000_PS_AFR;
	t->pmp_ps = s->ps + T6000_PS_PMP;
	s->cluster = t->cluster_ps;

	/* The blocks the quiesce writes once: none in the sleep node's reg */
	for (i = 0; i < T6000_ACCS; i++) {
		t->acc[i] = t6000_ioremap(s, T6000_ACC_BASE + i * T6000_ACC_STRIDE,
					  T6000_ACC_SIZE);
		if (!t->acc[i])
			return dev_err_probe(s->dev, -ENOMEM, "ACC blocks not mapped\n");
	}
	for (a = 0; a < T6000_AMCCS; a++) {
		t->amcc[a] = t6000_ioremap(s, T6000_AMCC_BASE + a * T6000_AMCC_STRIDE,
					   T6000_AMCC_MAP);
		for (i = 0; i < T6000_DCS_PER_AMCC; i++)
			t->dcs_blk[a][i] = t6000_ioremap(s, T6000_AMCC_BASE +
							 a * T6000_AMCC_STRIDE +
							 T6000_DCS_OFF(i), 0x1000);
	}
	for (i = 0; i < ARRAY_SIZE(t6000_zero_pa); i++)
		t->zero[i] = t6000_ioremap(s, t6000_zero_pa[i], 4);
	t->clkgen = t6000_ioremap(s, T6000_CLKGEN_MUX, T6000_CLKGEN_SIZE);
	t->pll = t6000_ioremap(s, T6000_PLL0, 4);
	t->dcs = t6000_ioremap(s, T6000_DCS_PS, 4);
	t->apcie_8014 = t6000_ioremap(s, T6000_APCIE_Q_8014, 4);
	t->apcie_82bc = t6000_ioremap(s, T6000_APCIE_Q_82BC, 4);
	for (i = 0; i < T6000_PS_LATE_N; i++) {
		u64 pa = t6000_ps_late[i][0];

		if ((pa >= 0x28e000000ULL && pa < 0x293000000ULL) || t6000_ps_late_sio_pa(pa))
			t->ps_late_reg[i] = t6000_ioremap(s, pa & ~3ULL, 4);
		if (t->ps_late_reg[i] && t6000_restore_pa_ok(pa) && t6000_pa_is_ps(pa))
			__set_bit(i, t->ps_late_is_ps);
	}

	ret = t6000_psall_init(s);
	if (ret)
		return ret;

	t->pmp_np = of_find_compatible_node(NULL, NULL, "apple,t6000-pmp-v2");
	if (t->pmp_np && devm_add_action_or_reset(s->dev, apple_sleep_put_node, t->pmp_np))
		return -ENOMEM;

	ret = apple_sleep_read_wake_sources(s);
	if (ret)
		return ret;

	/*
	 * Every core that goes offline, for a sleep or not, has its IRQs routed away first. Only
	 * at EL2, where SIQ_CFG is the kernel's to write and the sleep can run at all.
	 */
	if (is_kernel_in_hyp_mode()) {
		ret = cpuhp_setup_state_nocalls(CPUHP_AP_ONLINE_DYN, "soc/apple-sleep-t6000:siq",
						t6000_cpu_online, t6000_cpu_down_prep);
		if (ret < 0)
			return ret;
		ret = devm_add_action_or_reset(s->dev, t6000_cpuhp_remove,
					       (void *)(uintptr_t)ret);
		if (ret)
			return ret;
	}

	return t6000_display_map(s);
}

/* Awake, at .begin: what Linux has in every PMGR register the late image writes */
static void t6000_ps_late_save(struct t6000_sleep *t)
{
	unsigned int i;

	bitmap_zero(t->ps_late_has_saved, T6000_PS_LATE_N);
	t->ps_late_applied = false;
	for (i = 0; i < T6000_PS_LATE_N; i++) {
		u64 pa = t6000_ps_late[i][0];

		if (!pa || !t->ps_late_reg[i] || !t6000_restore_pa_ok(pa))
			continue;
		t->ps_late_saved[i] = readl(t->ps_late_reg[i]);
		__set_bit(i, t->ps_late_has_saved);
	}
}

static void t6000_psall_save(struct t6000_sleep *t)
{
	unsigned int i;

	t->psall_armed = false;
	for (i = 0; i < t->psall_n; i++)
		t->psall[i].saved = readl(t->psall[i].reg);
}

/*
 * Two of .enter's refusals (apple_sleep_refuse()) are known before anything is stopped, and
 * are made here too, before the AOP is stopped at .prepare and the display coprocessors and
 * the SIO are parked in suspend_late, which a refusal after them has to undo.
 * The enclave's driver bound (apple_sleep_gate_failed(); its sleep request is registered only
 * when that driver suspends, so that half stays with .enter), and a driver bound to the
 * internal display coprocessor.
 */
static int t6000_sleep_refuse_early(struct apple_sleep *s)
{
	struct platform_device *pdev;
	bool bound = false;
	unsigned int i;

	apple_sleep_gate_prepare(s);
	for (i = 0; i < s->gate_count; i++) {
		if (s->gate[i].sep && !s->gate[i].bound) {
			dev_err(s->dev, "refused: SEP has no prepared irreversible sleep request\n");
			return -EBUSY;
		}
	}
	if (!s->soc->ndisp)
		return 0;
	pdev = s->display[0].np ? of_find_device_by_node(s->display[0].np) : NULL;
	if (pdev) {
		bound = device_is_bound(&pdev->dev);
		put_device(&pdev->dev);
	}
	if (!bound) {
		dev_err(s->dev, "refused: no driver bound to the display coprocessor\n");
		return -EBUSY;
	}
	return 0;
}

static int t6000_sleep_begin(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;
	int ret;

	ret = t6000_sleep_refuse_early(s);
	if (ret)
		return ret;

	t->committed = false;
	t->quiesce = false;
	t->pmp_idled = false;
	t->socq_done = 0;
	t->mcc_done = 0;
	t->mux_n = 0;
	t->cluster_written = 0;
	t->disp_undo_due = false;
	t->afr_cl_valid = false;
	t6000_display.cycled = 0;
	t6000_display.gpu_port_down = false;
	t6000_ps_late_save(t);
	t6000_psall_save(t);
	return t6000_display_own(s, true);
}

/* Right after the SMC's slpw, as macOS does: the PMP told too, long before its own last word */
static void t6000_sleep_smc_warned(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	if (t->ptd_noticed)
		return;
	t->ptd_sleep_saved = readl(t->ptd + T6000_PTD_SLEEP);
	writel(4, t->ptd + T6000_PTD_SLEEP);
	t->ptd_noticed = true;
}

/* At .prepare, every device suspended: the PMP told here if a debug link held slpw back */
static void t6000_sleep_prepare(struct apple_sleep *s)
{
	t6000_sleep_smc_warned(s);
}

/* An interrupt raised since they were masked would end the last WFI right away. */
static int t6000_isr_check(struct apple_sleep *s)
{
	if (read_sysreg(isr_el1) & (PSR_I_BIT | PSR_F_BIT)) {
		dev_err(s->dev, "refused: an interrupt is pending\n");
		return -EBUSY;
	}
	return 0;
}

/* The SoC's first refusals in .enter: nothing has been written yet. */
static int t6000_sleep_check(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	t->psall_armed = t->psall_n;
	return t6000_isr_check(s);
}

/*
 * The last refusals. SEP's sleep and its power gate are its driver's, at the commit: the gate
 * entry (t6000_gate_coprocs) refuses a sleep without them.
 */
static int t6000_sleep_final_check(struct apple_sleep *s)
{
	return t6000_isr_check(s);
}

/*
 * From the display blocks' lowering on, a sleep that is given up puts them back, as one that
 * fails halfway does; a real one wakes them.
 */
static int t6000_display_off(struct apple_sleep *s)
{
	t6000_sleep.disp_undo_due = true;
	return t6000_sleep_display_off(s);
}

/* The NCO channels' enable bits restored where prepare_regs set them */
static void t6000_nco_restore(struct t6000_sleep *t)
{
	unsigned int i;

	for (i = 0; i < T6000_NCO_CHANS; i++) {
		void __iomem *reg = t->nco + i * T6000_NCO_STRIDE;

		if (t->nco_forced & BIT(i))
			writel(readl(reg) & ~T6000_NCO_CTRL_EN, reg);
	}
	t->nco_forced = 0;
}

/*
 * A deep sleep resets the NCO channels' rate registers, and the clock driver, which keeps the
 * rate it set, does not program them again: an audio channel would run many times too fast.
 * Put back what prepare_regs read, as the T8122 profile does, each channel running until
 * t6000_nco_restore() stops the ones prepare_regs started.
 */
static void t6000_nco_put_back(struct t6000_sleep *t)
{
	unsigned int i;

	for (i = 0; i < T6000_NCO_CHANS; i++) {
		void __iomem *ch = t->nco + i * T6000_NCO_STRIDE;
		u32 ctrl = t->nco_saved[i][0];

		writel(ctrl & ~T6000_NCO_CTRL_EN, ch + T6000_NCO_REG_CTRL);
		writel(t->nco_saved[i][1], ch + T6000_NCO_REG_DIV);
		writel(t->nco_saved[i][2], ch + T6000_NCO_REG_INC1);
		writel(t->nco_saved[i][3], ch + T6000_NCO_REG_INC2);
		writel(BIT(31), ch + T6000_NCO_REG_ACCINIT);
		writel(ctrl | T6000_NCO_CTRL_EN, ch + T6000_NCO_REG_CTRL);
	}
}

/*
 * After the enclave's stop and the wake mask, before the other coprocessors stop: each NCO
 * channel's rate kept for the wake, and, as a channel of the NCO that clocks an MCA cluster
 * and was disabled keeps the PMGR from power-gating the SIO island, every channel's enable
 * bit on until the wake.
 */
static void t6000_sleep_prepare_regs(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;
	unsigned int i;
	u32 v;

	t->nco_forced = 0;
	for (i = 0; i < T6000_NCO_CHANS; i++) {
		void __iomem *ch = t->nco + i * T6000_NCO_STRIDE;

		v = readl(ch + T6000_NCO_REG_CTRL);
		t->nco_saved[i][0] = v;
		t->nco_saved[i][1] = readl(ch + T6000_NCO_REG_DIV);
		t->nco_saved[i][2] = readl(ch + T6000_NCO_REG_INC1);
		t->nco_saved[i][3] = readl(ch + T6000_NCO_REG_INC2);
		if (!(v & T6000_NCO_CTRL_EN)) {
			writel(v | T6000_NCO_CTRL_EN, ch + T6000_NCO_REG_CTRL);
			t->nco_forced |= BIT(i);
		}
	}
}

static void t6000_sleep_undo_regs(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	t6000_nco_restore(t);
}

/* The memory controllers first: each DCS's low-power bit as XNU sets it, each AMCC drained */
static void t6000_quiesce_mcc(struct t6000_sleep *t)
{
	unsigned int a, i;
	u32 val;

	for (a = 0; a < T6000_AMCCS; a++)
		if (!t->amcc[a])
			return;

	for (a = 0; a < T6000_AMCCS; a++)
		for (i = 0; i < T6000_DCS_PER_AMCC; i++)
			if (t->dcs_blk[a][i])
				writel(T6000_DCS_CTL_MACOS, t->dcs_blk[a][i] + T6000_DCS_CTL);
	t->mcc_done |= T6000_MCC_DCS_LP;

	for (a = 0; a < T6000_AMCCS; a++)
		writel(1, t->amcc[a] + T6000_AMCC_LOCK);
	for (a = 0; a < T6000_AMCCS; a++)
		writel(0, t->amcc[a] + T6000_AMCC_DRAIN_CTL);
	for (a = 0; a < T6000_AMCCS; a++)
		writel(0, t->amcc[a] + T6000_AMCC_LOCK);
	for (a = 0; a < T6000_AMCCS; a++)
		readl_poll_timeout_atomic(t->amcc[a] + T6000_AMCC_DRAIN_CNT, val, !val, 1, 20000);
	t->socq_done |= T6000_SOCQ_MCC;
}

/* The same bits off in one register of each CPU complex */
static void t6000_acc_clear(struct t6000_sleep *t, int r, u64 bits)
{
	unsigned int i;

	for (i = 0; i < T6000_ACCS; i++) {
		void __iomem *reg = t->acc[i] + t6000_acc_regs[r];

		t->acc_saved[i][r] = readq(reg);
		writeq(t->acc_saved[i][r] & ~bits, reg);
	}
}

/* quiesceACC: counters, throttlers, the PLL relock of ACC0 and ACC1, then the APSC value */
static void t6000_quiesce_acc(struct t6000_sleep *t)
{
	unsigned int i, n;
	u64 val;

	t6000_acc_clear(t, T6000_ACCR_PERF, T6000_ACC_PERF_EN);
	t6000_acc_clear(t, T6000_ACCR_ENERGY, T6000_ACC_ENERGY_EN);
	t->socq_done |= T6000_SOCQ_COUNTERS;

	t6000_acc_clear(t, T6000_ACCR_AMX, T6000_ACC_THRTL_EN);
	t6000_acc_clear(t, T6000_ACCR_LLC, T6000_ACC_THRTL_EN);
	t6000_acc_clear(t, T6000_ACCR_PPT, T6000_ACC_THRTL_EN);
	t->socq_done |= T6000_SOCQ_THROTTLERS;

	for (i = 0; i < 2; i++) {
		void __iomem *reg = t->acc[i] + T6000_ACC_DVFS;

		t->relock_saved[i] = readq(reg);
		writeq(T6000_ACC_DVFS_RELOCK, reg);
		readq_poll_timeout_atomic(reg, val, !(val & T6000_ACC_DVFS_BUSY), 1, 8000);
	}
	t->socq_done |= T6000_SOCQ_RELOCK;

	/* Twice, as macOS writes it */
	for (i = 0; i < T6000_ACCS; i++) {
		void __iomem *reg = t->acc[i] + T6000_ACC_DVFS;

		t->acc_saved[i][T6000_ACCR_DVFS] = readq(reg);
		for (n = 0; n < 2; n++) {
			writeq(T6000_ACC_DVFS_APSC_MACOS, reg);
			readq_poll_timeout_atomic(reg, val, !(val & T6000_ACC_DVFS_BUSY), 1, 8000);
		}
	}
	t->socq_done |= T6000_SOCQ_APSC;
}

static bool t6000_dcs_set(struct t6000_sleep *t, u32 ps)
{
	u32 val = readl(t->dcs);

	writel((val & ~T6000_DCS_PS_TARGET) | FIELD_PREP(T6000_DCS_PS_TARGET, ps), t->dcs);
	return !readl_poll_timeout_atomic(t->dcs, val, !(val & T6000_DCS_PS_BUSY), 1, 8000);
}

/* A stopped PMP: it owns the memory clock while it runs. */
static bool t6000_pmp_stopped(struct t6000_sleep *t)
{
	int i;

	for (i = 0; t->pmp_np && i < SLEEP_COPROCS; i++)
		if (apple_sleep_coprocs[i].dev && apple_sleep_coprocs[i].dev->of_node == t->pmp_np)
			return apple_sleep_coprocs[i].stopped;
	return false;
}

/* quiescePerfState, then the start of the T6000 tail: memory clock 7 then 5, AFR's word 0 */
static void t6000_quiesce_dcs_afr(struct t6000_sleep *t)
{
	u32 val;

	t->pmp_idled = t6000_pmp_stopped(t);
	if (t->pmp_idled && !FIELD_GET(PS_ACTUAL, readl(t->pmp_ps))) {
		t->dcs_saved = readl(t->dcs);
		t->socq_done |= T6000_SOCQ_DCS;
		t6000_dcs_set(t, 7);
		t6000_dcs_set(t, 5);
	}

	t->afr_saved = readl(t->afr_ps);
	t->socq_done |= T6000_SOCQ_AFR;
	writel(0, t->afr_ps);
	readl_poll_timeout_atomic(t->afr_ps, val, !(val & PS_ACTUAL), 1, 8000);
}

/* The blocks in a cluster, which have to be off before it goes down */
static bool t6000_cluster_gate(unsigned int cluster)
{
	static const u64 ane0[] = { 0x28e080268, 0x28e0802c8, 0 };
	static const u64 afr[] = { 0x28e0801e8, 0x28e5803c0, 0x28e080268, 0x28e080270,
				   0x28e580390, 0x28e580398, 0x28e5803b0, 0 };
	/* disp0, dispext0 and dispext1 */
	static const u64 display[] = { 0x28e580350, 0x28e080280, 0x28e0802a8, 0 };
	static const u64 avemsr[] = { 0x28e080270, 0x28e580398, 0x28e5803b0, 0 };
	const u64 *ps;

	switch (cluster) {
	case T6000_CLUSTER_ANE0:
		ps = ane0;
		break;
	case T6000_CLUSTER_AFR:
		ps = afr;
		break;
	case T6000_CLUSTER_DISPLAY:
		ps = display;
		break;
	case T6000_CLUSTER_AVEMSR:
		ps = avemsr;
		break;
	default:
		return true;
	}

	for (; *ps; ps++) {
		void __iomem *reg = t6000_ps(*ps);

		if (!reg || FIELD_GET(PS_ACTUAL, readl(reg)))
			return false;
	}
	return true;
}

/* The SoC clocks onto the reference clock, then PLL 0 off, twice as macOS does */
static void t6000_quiesce_clocks(struct t6000_sleep *t)
{
	unsigned int i, n;
	u32 val;

	for (i = 0; i < T6000_CLKGEN_MUXES; i++) {
		void __iomem *reg = t->clkgen + t6000_clkgen_mux_off[i];

		t->mux_saved[i] = readl(reg);
		writel((t->mux_saved[i] & ~T6000_CLKGEN_SEL) | T6000_CLKGEN_ON, reg);
		t->mux_n = i + 1;
		if (readl_poll_timeout_atomic(reg, val, !(val & T6000_CLKGEN_BUSY), 1, 8000))
			return;
	}
	t->socq_done |= T6000_SOCQ_CLKGEN;

	t->pll_saved = readl(t->pll);
	t->socq_done |= T6000_SOCQ_PLL;
	for (n = 0; n < 2; n++) {
		writel((readl(t->pll) & ~T6000_PLL_OFF_MODE) | FIELD_PREP(T6000_PLL_OFF_MODE, 3),
		       t->pll);
		writel(readl(t->pll) | T6000_PLL_OFF_OK, t->pll);
		writel(readl(t->pll) & ~T6000_PLL_ON, t->pll);
		if (readl_poll_timeout_atomic(t->pll, val, !(val & T6000_PLL_BUSY), 1, 8000))
			break;
	}
}

/* The PMGR's sleep entry, on the boot core alone while the parked cores still wait */
static void t6000_quiesce(struct t6000_sleep *t)
{
	unsigned int i;

	t->quiesce = true;
	t6000_quiesce_mcc(t);

	for (i = 0; i < ARRAY_SIZE(t6000_zero_pa); i++) {
		if (!t->zero[i])
			continue;
		t->zero_saved[i] = readl(t->zero[i]);
		writel(0, t->zero[i]);
	}
	t->socq_done |= T6000_SOCQ_ZEROS;
	/*
	 * No power-word reads here: reading the PCIe block's three words this late left the SoC
	 * stuck before the sleep.
	 */
	if (t->apcie_8014 && t->apcie_82bc) {
		t->apcie_saved[0] = readl(t->apcie_8014);
		t->apcie_saved[1] = readl(t->apcie_82bc);
		writel(1, t->apcie_8014);
		writel(1, t->apcie_82bc);
		writel(2, t->apcie_82bc);
		writel(4, t->apcie_82bc);
		t->socq_done |= T6000_SOCQ_APCIE;
	}
	t6000_quiesce_acc(t);
	t6000_quiesce_dcs_afr(t);

	for (i = 0; i < T6000_CLUSTERS; i++) {
		if (!(T6000_CLUSTERS_VALID & BIT(i)) || !t6000_cluster_gate(i))
			continue;
		t6000_cluster_write(t, i);
	}

	t6000_quiesce_clocks(t);
}

/*
 * The wake engines wait for each DCS power word to drop to 0 on the way back, and one that
 * goes to sleep in another state holds them until the watchdog. The first sleep keeps the
 * words at the S2R timer as the baseline; later ones put a changed one back.
 */
static u32 t6000_go_mask(u32 a, u32 b)
{
	u32 m = PS_TARGET | PS_ACTUAL | BIT(10) | GENMASK(19, 16) | PS_AUTO_ENABLE;

	if (a & b & PS_AUTO_ENABLE)
		m &= ~PS_ACTUAL;
	return m;
}

/*
 * 100 us after each of the first eight words put back in a sleep, as the sequence that runs on
 * the hardware has it, and none after the rest.
 */
#define T6000_GO_SETTLE_N	8

static void t6000_go_check(struct t6000_sleep *t)
{
	unsigned int i, put_back = 0;
	u32 v, base, d;

	for (i = 0; i < t->psall_n; i++) {
		void __iomem *reg = t->psall[i].reg;

		if (strncmp(t->psall[i].name, "dcs_", 4))
			continue;
		v = readl(reg);
		if (!t->go_base_taken) {
			/* A floor there on the first sleep must not end up in the baseline. */
			if (v & GENMASK(19, 16)) {
				writel(v & ~(GENMASK(19, 16) | BIT(31) | BIT(9) | BIT(8)), reg);
				udelay(100);
				v = readl(reg);
			}
			t->go_base[i] = v;
			continue;
		}
		base = t->go_base[i];
		d = (v ^ base) & t6000_go_mask(v, base);
		if (!d || (base & GENMASK(19, 16)))
			continue;
		writel((v & ~(PS_TARGET | PS_AUTO_ENABLE | GENMASK(19, 16) | BIT(31) | BIT(9) |
			      BIT(8))) |
		       (base & (PS_TARGET | PS_AUTO_ENABLE | GENMASK(19, 16))), reg);
		if (put_back++ < T6000_GO_SETTLE_N)
			udelay(100);
	}
	if (t->psall_n)
		t->go_base_taken = true;
}

/* The late image, every entry, unconditionally, with its waits; then 200 ms */
static void t6000_ps_late_write(struct t6000_sleep *t)
{
	void __iomem *sio_ps = NULL;
	unsigned int i, j;

	for (j = 0; j < T6000_PS_LATE_N; j++)
		if (t6000_ps_late[j][0] == T6000_PS_LATE_SIO_CPU_PS && t->ps_late_reg[j])
			sio_ps = t->ps_late_reg[j];

	t->ps_late_applied = !bitmap_empty(t->ps_late_has_saved, T6000_PS_LATE_N);
	for (i = 0; i < T6000_PS_LATE_N; i++) {
		if (!t6000_ps_late[i][0]) {
			udelay(min_t(u64, t6000_ps_late[i][1], 20000));
			continue;
		}
		if (!t->ps_late_reg[i])
			continue;
		if (t6000_ps_late_sio_pa(t6000_ps_late[i][0])) {
			unsigned int us;

			/* SIO's word needs a moment after its target is raised */
			for (us = 0; sio_ps && us < 2000 &&
			     FIELD_GET(PS_ACTUAL, readl(sio_ps)) != 0xf; us++)
				udelay(1);
			if (!sio_ps || FIELD_GET(PS_ACTUAL, readl(sio_ps)) != 0xf)
				continue;
		}
		writel((u32)t6000_ps_late[i][1], t->ps_late_reg[i]);
	}
	dsb(sy);
	mdelay(T6000_PS_LATE_MS);
}

/* The PMU RTC alarm's vector on, unless its driver has it on already */
static void t6000_spmi_arm(struct t6000_sleep *t)
{
	unsigned int i;

	for (i = 0; i < T6000_SPMI_WORDS; i++)
		t->spmi_saved[i] = readl(t->spmi_irq + 4 * i);
	t->spmi_written = true;
	if (t->spmi_saved[0] & T6000_SPMI_VEC_RTC)
		return;
	writel(T6000_SPMI_VEC_RTC, t->spmi_irq + T6000_SPMI_CLEAR);
	writel(t->spmi_saved[0] | T6000_SPMI_VEC_RTC, t->spmi_irq);
	dsb(sy);
}

/*
 * The enables back as the irqchip had them. A latched alarm stays for the irqchip if it has
 * the vector on, and is cleared if only the sleep turned it on.
 */
static void t6000_spmi_restore(struct t6000_sleep *t)
{
	unsigned int i;

	if (!t->spmi_written)
		return;
	t->spmi_written = false;
	for (i = 0; i < T6000_SPMI_WORDS; i++)
		writel(t->spmi_saved[i], t->spmi_irq + 4 * i);
	if (!(t->spmi_saved[0] & T6000_SPMI_VEC_RTC))
		writel(T6000_SPMI_VEC_RTC, t->spmi_irq + T6000_SPMI_CLEAR);
	dsb(sy);
}

/*
 * The commit, from the quiesced SoC (t6000_sleep_commit_quiesce()) to the mailbox, in macOS's
 * order: the memory controllers' words checked, the parked cores stopped and the boot
 * cluster's target, WD1, the late image, the RTC alarm's vector and WD1 again. The shared
 * commit then arms the mailbox and starts the S2R timer. Nothing printed, nothing can fail.
 */
static void t6000_sleep_commit_regs(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	t6000_go_check(t);

	/* PE_cpu_machine_quiesce: the PMGR has to know each core is down for the sleep */
	s->cpus_stop_ret = spin_table_stop_parked();
	t6000_cluster_eacc(t);
	dsb(sy);

	/* A fabric hang in the raw writes below still ends in a reset */
	apple_sleep_set_wd2(s, T6000_WDT_GO_SECS);
	dsb(sy);
	t6000_ps_late_write(t);
	t6000_spmi_arm(t);
	/* From here to the wake: it keeps counting through the sleep */
	apple_sleep_set_wd2(s, T6000_WDT_GO_SECS);
	dsb(sy);
}

/* The PMGR's wake: AFR's word first, then the memory clock 7 and back to what the PMP had */
static void t6000_dcs_afr_restore(struct t6000_sleep *t)
{
	u32 val;

	if (t->socq_done & T6000_SOCQ_AFR) {
		writel(t->afr_saved, t->afr_ps);
		readl_poll_timeout_atomic(t->afr_ps, val,
					  FIELD_GET(PS_ACTUAL, val) == FIELD_GET(PS_TARGET, val),
					  1, 8000);
	}
	if (t->socq_done & T6000_SOCQ_DCS) {
		t6000_dcs_set(t, 7);
		t6000_dcs_set(t, FIELD_GET(T6000_DCS_PS_TARGET, t->dcs_saved));
	}
}

/* PLL 0 back on and locked before any mux goes back to it */
static void t6000_clocks_restore(struct t6000_sleep *t)
{
	u32 val = 0;
	int i;

	if (t->socq_done & T6000_SOCQ_PLL) {
		writel(readl(t->pll) | T6000_PLL_ON, t->pll);
		readl_poll_timeout_atomic(t->pll, val, !(val & T6000_PLL_BUSY), 1, 8000);
		writel(t->pll_saved, t->pll);
		readl_poll_timeout_atomic(t->pll, val, !(val & T6000_PLL_BUSY), 1, 8000);
		/* Better slow on the reference clock than on a PLL that never locked */
		if (val & T6000_PLL_BUSY)
			return;
	}

	for (i = t->mux_n - 1; i >= 0; i--) {
		void __iomem *reg = t->clkgen + t6000_clkgen_mux_off[i];

		writel(t->mux_saved[i], reg);
		readl_poll_timeout_atomic(reg, val, !(val & T6000_CLKGEN_BUSY), 1, 8000);
	}
}

/* Once the CPU complexes have power again */
static void t6000_acc_restore(struct t6000_sleep *t)
{
	u32 regs = 0;
	unsigned int i;
	int r;
	u64 val;

	if (t->socq_done & T6000_SOCQ_COUNTERS)
		regs |= BIT(T6000_ACCR_PERF) | BIT(T6000_ACCR_ENERGY);
	if (t->socq_done & T6000_SOCQ_THROTTLERS)
		regs |= BIT(T6000_ACCR_AMX) | BIT(T6000_ACCR_LLC) | BIT(T6000_ACCR_PPT);
	if (t->socq_done & T6000_SOCQ_APSC)
		regs |= BIT(T6000_ACCR_DVFS);

	for (i = 0; i < T6000_ACCS; i++) {
		for (r = T6000_ACCR_N - 1; r >= 0; r--) {
			void __iomem *reg = t->acc[i] + t6000_acc_regs[r];

			if (!(regs & BIT(r)))
				continue;
			/* Only the APSC bit: cpufreq owns the rest of the DVFS word */
			if (r == T6000_ACCR_DVFS) {
				val = readq(reg) & ~T6000_ACC_DVFS_APSC_OFF;
				writeq(val | (t->acc_saved[i][r] & T6000_ACC_DVFS_APSC_OFF), reg);
				readq_poll_timeout_atomic(reg, val, !(val & T6000_ACC_DVFS_BUSY),
							  1, 8000);
			} else {
				writeq(t->acc_saved[i][r], reg);
			}
		}
	}
}

/* The PCIe block's three words: a write to it with any of them off never completes */
static bool t6000_apcie_on(void)
{
	static const u64 apcie_ps[] = { 0x28e080138ULL, 0x28e080150ULL, 0x28e080320ULL };
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(apcie_ps); i++)
		if (FIELD_GET(PS_ACTUAL, readl(t6000_ps(apcie_ps[i]))) != 0xf)
			return false;
	return true;
}

/* The PMGR's wake, before any parked core comes back */
static void t6000_quiesce_restore(struct t6000_sleep *t)
{
	unsigned int done = t->socq_done, a, i;
	u32 val, now;

	if (t->mcc_done & T6000_MCC_DCS_LP)
		for (a = 0; a < T6000_AMCCS; a++)
			for (i = 0; i < T6000_DCS_PER_AMCC; i++)
				if (t->dcs_blk[a][i])
					writel(T6000_DCS_CTL_IBOOT,
					       t->dcs_blk[a][i] + T6000_DCS_CTL);
	t6000_clocks_restore(t);

	for (i = 0; i < T6000_CLUSTERS; i++) {
		void __iomem *reg = t->cluster_ps + 4 * i;

		if (!(t->cluster_written & BIT(i)))
			continue;
		now = readl(reg);
		if (i == T6000_CLUSTER_AFR && t->afr_cl_valid &&
		    !(t->cluster_saved[i] & T6000_CLUSTER_TARGET)) {
			/* The GPU's lowering took it to 0 first: back to what it was before that */
			if ((now ^ t->afr_cl_pre) & T6000_CLUSTER_TARGET)
				writel(t->afr_cl_pre, reg);
		} else {
			writel(t->cluster_saved[i], reg);
		}
		readl_poll_timeout_atomic(reg, val, !(val & T6000_CLUSTER_BUSY), 1, 10000);
	}

	t6000_dcs_afr_restore(t);
	t6000_acc_restore(t);

	for (i = 2; (done & T6000_SOCQ_RELOCK) && i-- > 0;) {
		void __iomem *reg = t->acc[i] + T6000_ACC_DVFS;
		u64 v;

		writeq(t->relock_saved[i], reg);
		readq_poll_timeout_atomic(reg, v, !(v & T6000_ACC_DVFS_BUSY), 1, 8000);
	}
	/* After a real sleep the block comes back powered off and reset: nothing to restore */
	if ((done & T6000_SOCQ_APCIE) && t6000_apcie_on()) {
		writel(t->apcie_saved[1], t->apcie_82bc);
		writel(t->apcie_saved[0], t->apcie_8014);
	}

	/* The voltage monitors first, then the counters, then the error handlers */
	for (i = ARRAY_SIZE(t6000_zero_pa); (done & T6000_SOCQ_ZEROS) && i-- > 0;)
		if (t->zero[i])
			writel(t->zero_saved[i], t->zero[i]);
	t->socq_done = 0;
	t->mcc_done = 0;
	t->mux_n = 0;
	t->cluster_written = 0;
	t->afr_cl_valid = false;
}

/*
 * The commit's first step: the PMGR's sleep entry, from the stopped coprocessors, then the
 * interrupt check once more. One raised since .enter's checks would end the last WFI at once,
 * with the parked cores not yet stopped: give up there, the quiesce put back first. Nothing
 * printed.
 */
static int t6000_sleep_commit_quiesce(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	t->committed = true;
	t6000_quiesce(t);
	if (read_sysreg(isr_el1) & (PSR_I_BIT | PSR_F_BIT)) {
		t6000_quiesce_restore(t);
		/* Given up: as before the commit, until .enter restarts the machine */
		t->committed = false;
		return -EBUSY;
	}
	return 0;
}

/* Back on the boot core, the AIC restored, before any other core starts */
static void t6000_sleep_wake(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	/*
	 * Only when the commit armed it: counted again from 0 with the wake's time, so a slow
	 * device resume has it and a hung one still ends in a reset. The control word stays as
	 * it is; .end puts user space's back.
	 */
	if (readl(s->wdt + WDT_WD1_CTL) & WDT_WD1_RESET_EN) {
		writel(0, s->wdt + WDT_WD1_COUNT);
		writel(T6000_WDT_WAKE_SECS * WDT_TICKS_PER_S, s->wdt + WDT_WD1_BITE);
	}

	/* A real sleep woke the display blocks: nothing to undo at .wake */
	t->disp_undo_due = false;
	t6000_quiesce_restore(t);
	t6000_spmi_restore(t);
	t6000_nco_put_back(t);
	t6000_nco_restore(t);
}

/*
 * After a sleep, before any device resumes: the late image's registers back as Linux had
 * them. Walked backwards, so parents come back before children, each address once.
 */
static void t6000_ps_late_put_back(struct apple_sleep *s, struct t6000_sleep *t)
{
	DECLARE_BITMAP(done, T6000_PS_LATE_N);
	unsigned int i, j, us;

	if (!t->ps_late_applied)
		return;
	t->ps_late_applied = false;
	bitmap_zero(done, T6000_PS_LATE_N);
	for (i = T6000_PS_LATE_N; i-- > 0;) {
		u64 pa = t6000_ps_late[i][0];
		bool again = false;
		u32 v;

		if (!test_bit(i, t->ps_late_has_saved))
			continue;
		for (j = i + 1; j < T6000_PS_LATE_N; j++)
			if (t6000_ps_late[j][0] == pa && test_bit(j, done))
				again = true;
		if (again)
			continue;
		__set_bit(i, done);
		v = t->ps_late_saved[i];
		/* One Linux had on comes back through the walk below, parents first. */
		if (test_bit(i, t->ps_late_is_ps) && FIELD_GET(PS_ACTUAL, v))
			continue;
		if (!test_bit(i, t->ps_late_is_ps)) {
			writel(v, t->ps_late_reg[i]);
			continue;
		}
		/* The was-gated bits are write-one-to-clear, the actual state read only */
		writel(v & ~(BIT(9) | BIT(8) | PS_ACTUAL), t->ps_late_reg[i]);
		for (us = 0; us < 10000; us++) {
			if (FIELD_GET(PS_ACTUAL, readl(t->ps_late_reg[i])) ==
			    FIELD_GET(PS_TARGET, v))
				break;
			udelay(10);
		}
		if (us == 10000)
			dev_warn(s->dev, "T6000: power word %#llx not back at %lu: %#x\n", pa,
				 FIELD_GET(PS_TARGET, v), readl(t->ps_late_reg[i]));
	}
}

static int t6000_psall_find(struct t6000_sleep *t, struct device_node *np)
{
	unsigned int i;

	for (i = 0; i < t->psall_n; i++)
		if (t->psall[i].np == np)
			return i;
	return -1;
}

/* One saved power word back on, its parents first */
static void t6000_psall_on(struct apple_sleep *s, struct t6000_sleep *t, unsigned int i,
			   unsigned int depth, unsigned long *seen)
{
	struct of_phandle_iterator it;
	void __iomem *reg = t->psall[i].reg;
	u32 saved = t->psall[i].saved, cur;
	unsigned int us;
	int err, j;

	if (test_and_set_bit(i, seen) || depth > 8)
		return;
	/*
	 * The NUB PMGR keeps its state through the sleep. Its domains are auto-PM: a saved
	 * actual state only says a transfer was running, and raising one would cost it
	 * AUTO_ENABLE for the rest of the boot.
	 */
	if (t->psall[i].pa >= T6000_NUB_PS)
		return;
	/* Linux had it off: genpd's to bring up */
	if (!FIELD_GET(PS_ACTUAL, saved))
		return;
	of_for_each_phandle(&it, err, t->psall[i].np, "power-domains", "#power-domain-cells", 0) {
		j = t6000_psall_find(t, it.node);
		if (j >= 0)
			t6000_psall_on(s, t, j, depth + 1, seen);
	}
	cur = readl(reg);
	/* The minimum state (the DCP CPUs') is lost with the power: back first */
	if ((cur ^ saved) & GENMASK(19, 16)) {
		writel((cur & ~(BIT(12) | BIT(11) | BIT(10) | BIT(9) | BIT(8) | GENMASK(19, 16))) |
		       (saved & GENMASK(19, 16)), reg);
		cur = readl(reg);
	}
	if (FIELD_GET(PS_TARGET, cur) == FIELD_GET(PS_TARGET, saved) &&
	    FIELD_GET(PS_ACTUAL, cur) >= FIELD_GET(PS_ACTUAL, saved))
		return;
	cur &= ~(BIT(12) | BIT(11) | BIT(10) | BIT(9) | BIT(8) | BIT(28) | PS_TARGET |
		 GENMASK(27, 24));
	cur |= saved & GENMASK(27, 24);
	if (t->psall_pass && !FIELD_GET(PS_ACTUAL, readl(reg))) {
		writel(cur & ~PS_ACTUAL, reg);
		udelay(100);
	}
	writel(cur | (saved & PS_TARGET), reg);
	for (us = 0; us < 2000 && FIELD_GET(PS_ACTUAL, readl(reg)) < FIELD_GET(PS_ACTUAL, saved);
	     us++)
		udelay(10);
	cur = readl(reg) & ~(BIT(12) | BIT(11) | BIT(10) | BIT(9) | BIT(8) | PS_ACTUAL);
	/*
	 * After the first pass, a word still off comes up without AUTO_ENABLE: with it the PMGR
	 * keeps an idle fabric domain off even when a DART behind it is accessed.
	 */
	if ((saved & BIT(28)) && !t->psall_pass)
		writel(cur | BIT(28), reg);
	cur = readl(reg);
	if ((cur & BIT(31)) && !(saved & BIT(31)) && FIELD_GET(PS_ACTUAL, cur)) {
		writel(cur & ~(BIT(31) | BIT(11) | BIT(9) | BIT(8) | PS_ACTUAL), reg);
		udelay(1);
		cur = readl(reg);
	}
	if (FIELD_GET(PS_ACTUAL, cur) < FIELD_GET(PS_ACTUAL, saved)) {
		t->psall_stuck++;
		if (t->psall_pass == T6000_PSALL_PASSES - 1)
			dev_warn(s->dev, "T6000: %s stays off (%#x, was %#x)\n", t->psall[i].name,
				 cur, saved);
	}
}

/*
 * Every PMGR domain that was on before the sleep back on, parents first, before any device
 * resumes (never SEP, AFC or AFI): up to 30 passes 10 ms apart while some are still off, as a
 * fabric parent can take longer than one poll.
 */
static void t6000_psall_restore(struct apple_sleep *s, struct t6000_sleep *t)
{
	DECLARE_BITMAP(seen, T6000_PSALL_MAX);
	unsigned int i, pass;

	if (!t->psall_armed)
		return;
	t->psall_armed = false;
	for (pass = 0; pass < T6000_PSALL_PASSES; pass++) {
		if (pass)
			mdelay(10);
		t->psall_pass = pass;
		t->psall_stuck = 0;
		bitmap_zero(seen, T6000_PSALL_MAX);
		for (i = 0; i < t->psall_n; i++)
			t6000_psall_on(s, t, i, 0, seen);
		if (!t->psall_stuck)
			break;
	}
}

/*
 * Display blocks whose coprocessor its driver parked, and that no .display_off took down, down
 * and up: the lowering without the GPU's port, the PMP requests back, then the blocks' CPU and
 * front-end words raised to what they were at .begin, block by block.
 */
static void t6000_sleep_display_cycle(struct apple_sleep *s, unsigned long blocks)
{
	struct t6000_display *d = &t6000_display;
	struct t6000_sleep *t = &t6000_sleep;
	DECLARE_BITMAP(seen, T6000_PSALL_MAX);
	unsigned int b, i;

	t6000_sleep_disp_down(s, blocks);
	d->undo_due = true;
	t6000_sleep_display_undo(s);
	t->psall_pass = 0;
	bitmap_zero(seen, T6000_PSALL_MAX);
	for_each_set_bit(b, &blocks, T6000_DISP_BLOCKS) {
		const struct t6000_disp_block *db = &t6000_disp_blocks[b];

		for (i = 0; i < t->psall_n; i++)
			if (t->psall[i].pa == db->cpu0)
				t6000_psall_on(s, t, i, 0, seen);
		for (i = 0; i < t->psall_n; i++)
			if (t->psall[i].pa == db->fe)
				t6000_psall_on(s, t, i, 0, seen);
	}
}

/*
 * A sleep given up after a display coprocessor was parked and before .display_off took its
 * block down: the parked firmware starts again only once its block lost power. Done here, at
 * .wake, ahead of resume_noirq, which writes the blocks' DARTs back: a block cycled after that
 * loses them again under the restarting firmware.
 */
static void t6000_sleep_restart_displays(struct apple_sleep *s)
{
	struct t6000_display *d = &t6000_display;
	unsigned long blocks = d->parked & ~d->cycled;

	if (t6000_sleep.committed || !blocks || !d->pmgr_ps || !d->east_ps)
		return;
	t6000_sleep_display_cycle(s, blocks);
}

/*
 * At .wake (and again at .end, when each step has already run): the late image put back, the
 * display blocks back after a sleep that was given up, then every domain that was on, the GPU's
 * port as the commit found it, then the blocks of the parked display coprocessors that the entry
 * did not take down.
 */
static void t6000_sleep_finish(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	t6000_ps_late_put_back(s, t);
	if (t->disp_undo_due) {
		t->disp_undo_due = false;
		t6000_sleep_display_undo(s);
	}
	t6000_psall_restore(s, t);
	t6000_sleep_gpu_port_back(s);
	t6000_sleep_restart_displays(s);
	t6000_display_own(s, false);
}

/* The display coprocessor of a block parked, or started again, by its driver */
static void t6000_sleep_display_parked(struct apple_sleep *s, struct device *dev, bool parked)
{
	struct device_node *pd = of_parse_phandle(dev->of_node, "resets", 0);
	int b = pd ? t6000_disp_block_of(pd) : -1;

	of_node_put(pd);
	if (b < 0)
		return;
	if (parked)
		set_bit(b, &t6000_display.parked);
	else
		clear_bit(b, &t6000_display.parked);
}

/*
 * A display coprocessor's driver parks its firmware for a sleep that commits, and a parked
 * firmware starts again only once its display block lost its power. Asked by that driver's
 * resume after a sleep that was given up: if .display_off or .wake took the block down, it is
 * up again. If not (the sleep was given up in suspend_late or suspend_noirq, where .wake does
 * not run), the block goes down and up now.
 */
static bool t6000_sleep_refusal_cycled(struct apple_sleep *s, struct device_node *pd)
{
	struct t6000_display *d = &t6000_display;
	struct t6000_sleep *t = &t6000_sleep;
	const struct t6000_disp_block *db;
	int b;

	if (!pd || t->committed || !d->pmgr_ps || !d->east_ps)
		return false;
	b = t6000_disp_block_of(pd);
	if (b < 0)
		return false;
	if (test_bit(b, &d->cycled))
		return true;

	db = &t6000_disp_blocks[b];
	t6000_sleep_display_cycle(s, BIT(b));

	return !(d->disp_stuck & BIT(2 * b)) &&
	       FIELD_GET(PS_ACTUAL, readl(t6000_disp_ps(d, db->cpu0)));
}

/* At .end: the PTD sleep word back */
static void t6000_sleep_end(struct apple_sleep *s)
{
	struct t6000_sleep *t = &t6000_sleep;

	if (!t->ptd_noticed)
		return;
	writel(t->ptd_sleep_saved, t->ptd + T6000_PTD_SLEEP);
	t->ptd_noticed = false;
}

static const struct apple_sleep_wake_name t6000_wake_names[] = {
	{ 12, "AOP.GPIO.IRQ4" }, { 14, "AOP.GPIO.IRQ6" },
	{ 26, "AOP.OutboxNotEmpty" }, { 27, "AOP.CPUWakeupAP" },
	{ 40, "NUB.WakeupAP" }, { 43, "NUB.GPIO.IRQ2" },
	{ 49, "NUB.APWatchdog" }, { 50, "NUB.APWakeupTime" },
	{ 51, "NUB.SPMISw0IRQ" }, { 52, "NUB.SPMISw1IRQ" }, { 54, "NUB.SPMISw3IRQ" },
	{ 85, "SMC.CPUWakeupAP" }, { 90, "SMC.OutboxNotEmpty" },
	{ 126, "ATC0.CIOWakeup" }, { 127, "ATC1.CIOWakeup" },
	{ 128, "ATC2.CIOWakeup" }, { 129, "ATC3.CIOWakeup" },
	{ 130, "ATC0.USBWakeup" }, { 131, "ATC1.USBWakeup" },
	{ 132, "ATC2.USBWakeup" }, { 133, "ATC3.USBWakeup" },
};

/* The enclave's driver must be bound and have staged its sleep request for the commit */
static const struct apple_sleep_gate_coproc t6000_gate_coprocs[] = {
	{ "/soc/sep@396400000" },
};

static const struct apple_sleep_ops t6000_sleep_ops = {
	.deep_wfi_arm = t6000_deep_wfi_arm,
	.boot_sleep = t6000_sleep_boot_sleep,
	.resume = cpu_resume,
	/* Wake-armed lines stay open for the last WFI, as the AIC's syscore suspend left them */
	.aic_mask_all = aic_sleep_mask_all_but_wake,
	.aic_ack = aic_sleep_ack,
	.aic_restore = aic_sleep_restore,
	.map_regs = t6000_sleep_map_regs,
	.begin = t6000_sleep_begin,
	.prepare = t6000_sleep_prepare,
	.smc_warned = t6000_sleep_smc_warned,
	.check = t6000_sleep_check,
	.final_check = t6000_sleep_final_check,
	.display_off = t6000_display_off,
	.first_stopped = t6000_sleep_gpu_port_off,
	.prepare_regs = t6000_sleep_prepare_regs,
	.undo_regs = t6000_sleep_undo_regs,
	.commit_quiesce = t6000_sleep_commit_quiesce,
	.commit_regs = t6000_sleep_commit_regs,
	.wake = t6000_sleep_wake,
	.finish = t6000_sleep_finish,
	.end = t6000_sleep_end,
	.refusal_cycled = t6000_sleep_refusal_cycled,
	.display_parked = t6000_sleep_display_parked,
	.cpu_prepare = t6000_sleep_cpu_prepare,
	.cpu_restore = t6000_sleep_cpu_restore,
};

static const struct apple_sleep_soc t6000_sleep_soc = {
	.ops = &t6000_sleep_ops,
	/*
	 * Deep sleep offered only with apple_sleep.deep=1, a commit only with
	 * untested_commit=1, until J314s rows on the default command line exist
	 */
	.untested = true,
	.no_pmu_notes = true,
	.early_context = true,
	.commit_stops_cpus = true,
	/* Its driver parks the DCP only for a sleep that commits: a dry run leaves it running. */
	.display_no_restart = true,
	.wdt_wd1 = true,
	.smc_gen1_keys = true,
	.smc_keys_refuse = true,
	/* slpa and the SMC's AP 0x201 before the PMP's stop, as macOS has them */
	.smc_before_peers = true,
	/*
	 * The display coprocessors and the SIO park in suspend_late; the enclave and the GPU
	 * firmware stop only at the commit, past the last refusal.
	 */
	.wakeup_hold = true,
	.boot_mpidr = 0x0,
	.cpu_count = 8,
	/*
	 * MPIDR affinity 1 is the cluster: E 0.0.n, P0 0.1.n, P1 0.2.n. Start bits 4 * cluster +
	 * core; a binned cluster keeps its cores' numbers, so 4 bounds the core, not the count.
	 */
	.cpu_cluster_affinity = 1,
	.cpu_clusters = 3,
	.cpu_cores_per_cluster = 4,
	.cpu_start_stride = 4,
	.cpu_valid = t6000_sleep_cpu_valid,
	.cluster_cpu = { T6000_CLUSTER_EACC * 4, T6000_CLUSTER_PACC0 * 4,
			 T6000_CLUSTER_PACC1 * 4 },
	.ncluster_cpu = 3,
	.ndisp = 1,
	.gate_coprocs = t6000_gate_coprocs,
	.ngate_coprocs = ARRAY_SIZE(t6000_gate_coprocs),
	/* The PMGR's AP wake block: 7 mask words, then 7 status words */
	.wake_mask = 0x08,
	.wake_status = 0x24,
	.wake_words = 7,
	.wake_last_word = 0x00001fff,
	.wake_names = t6000_wake_names,
	.nwake_names = ARRAY_SIZE(t6000_wake_names),
};
