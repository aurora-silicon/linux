// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/list.h>
#include <linux/ssb/ssb_regs.h>
#include <linux/bcma/bcma.h>
#include <linux/bcma/bcma_regs.h>

#include <defs.h>
#include <soc.h>
#include <brcm_hw_ids.h>
#include <brcmu_utils.h>
#include <chipcommon.h>
#include "debug.h"
#include "chip.h"

/* SOC Interconnect types (aka chip types) */
#define SOCI_SB		0
#define SOCI_AI		1

/* PL-368 DMP definitions */
#define DMP_DESC_TYPE_MSK	0x0000000F
#define  DMP_DESC_EMPTY		0x00000000
#define  DMP_DESC_VALID		0x00000001
#define  DMP_DESC_COMPONENT	0x00000001
#define  DMP_DESC_MASTER_PORT	0x00000003
#define  DMP_DESC_ADDRESS	0x00000005
#define  DMP_DESC_ADDRSIZE_GT32	0x00000008
#define  DMP_DESC_EOT		0x0000000F

#define DMP_COMP_DESIGNER	0xFFF00000
#define DMP_COMP_DESIGNER_S	20
#define DMP_COMP_PARTNUM	0x000FFF00
#define DMP_COMP_PARTNUM_S	8
#define DMP_COMP_CLASS		0x000000F0
#define DMP_COMP_CLASS_S	4
#define DMP_COMP_REVISION	0xFF000000
#define DMP_COMP_REVISION_S	24
#define DMP_COMP_NUM_SWRAP	0x00F80000
#define DMP_COMP_NUM_SWRAP_S	19
#define DMP_COMP_NUM_MWRAP	0x0007C000
#define DMP_COMP_NUM_MWRAP_S	14
#define DMP_COMP_NUM_SPORT	0x00003E00
#define DMP_COMP_NUM_SPORT_S	9
#define DMP_COMP_NUM_MPORT	0x000001F0
#define DMP_COMP_NUM_MPORT_S	4

#define DMP_MASTER_PORT_UID	0x0000FF00
#define DMP_MASTER_PORT_UID_S	8
#define DMP_MASTER_PORT_NUM	0x000000F0
#define DMP_MASTER_PORT_NUM_S	4

#define DMP_SLAVE_ADDR_BASE	0xFFFFF000
#define DMP_SLAVE_ADDR_BASE_S	12
#define DMP_SLAVE_PORT_NUM	0x00000F00
#define DMP_SLAVE_PORT_NUM_S	8
#define DMP_SLAVE_TYPE		0x000000C0
#define DMP_SLAVE_TYPE_S	6
#define  DMP_SLAVE_TYPE_SLAVE	0
#define  DMP_SLAVE_TYPE_BRIDGE	1
#define  DMP_SLAVE_TYPE_SWRAP	2
#define  DMP_SLAVE_TYPE_MWRAP	3
#define DMP_SLAVE_SIZE_TYPE	0x00000030
#define DMP_SLAVE_SIZE_TYPE_S	4
#define  DMP_SLAVE_SIZE_4K	0
#define  DMP_SLAVE_SIZE_8K	1
#define  DMP_SLAVE_SIZE_16K	2
#define  DMP_SLAVE_SIZE_DESC	3

/* EROM CompIdentB */
#define CIB_REV_MASK		0xff000000
#define CIB_REV_SHIFT		24

/* ARM CR4 core specific control flag bits */
#define ARMCR4_BCMA_IOCTL_CPUHALT	0x0020

/* D11 core specific control flag bits */
#define D11_BCMA_IOCTL_PHYCLOCKEN	0x0004
#define D11_BCMA_IOCTL_PHYRESET		0x0008

/* chip core base & ramsize */
/* bcm4329 */
/* SDIO device core, ID 0x829 */
#define BCM4329_CORE_BUS_BASE		0x18011000
/* internal memory core, ID 0x80e */
#define BCM4329_CORE_SOCRAM_BASE	0x18003000
/* ARM Cortex M3 core, ID 0x82a */
#define BCM4329_CORE_ARM_BASE		0x18002000

/* Max possibly supported memory size (limited by IO mapped memory) */
#define BRCMF_CHIP_MAX_MEMSIZE		(4 * 1024 * 1024)

/* Hardware AXI EROM table fits within a single 4 KiB page */
#define BRCMF_CHIP_EROM_MAX_SIZE	0x1000

#define CORE_SB(base, field) \
		(base + SBCONFIGOFF + offsetof(struct sbconfig, field))
#define	SBCOREREV(sbidh) \
	((((sbidh) & SSB_IDHIGH_RCHI) >> SSB_IDHIGH_RCHI_SHIFT) | \
	  ((sbidh) & SSB_IDHIGH_RCLO))

struct sbconfig {
	u32 PAD[2];
	u32 sbipsflag;	/* initiator port ocp slave flag */
	u32 PAD[3];
	u32 sbtpsflag;	/* target port ocp slave flag */
	u32 PAD[11];
	u32 sbtmerrloga;	/* (sonics >= 2.3) */
	u32 PAD;
	u32 sbtmerrlog;	/* (sonics >= 2.3) */
	u32 PAD[3];
	u32 sbadmatch3;	/* address match3 */
	u32 PAD;
	u32 sbadmatch2;	/* address match2 */
	u32 PAD;
	u32 sbadmatch1;	/* address match1 */
	u32 PAD[7];
	u32 sbimstate;	/* initiator agent state */
	u32 sbintvec;	/* interrupt mask */
	u32 sbtmstatelow;	/* target state */
	u32 sbtmstatehigh;	/* target state */
	u32 sbbwa0;		/* bandwidth allocation table0 */
	u32 PAD;
	u32 sbimconfiglow;	/* initiator configuration */
	u32 sbimconfighigh;	/* initiator configuration */
	u32 sbadmatch0;	/* address match0 */
	u32 PAD;
	u32 sbtmconfiglow;	/* target configuration */
	u32 sbtmconfighigh;	/* target configuration */
	u32 sbbconfig;	/* broadcast configuration */
	u32 PAD;
	u32 sbbstate;	/* broadcast state */
	u32 PAD[3];
	u32 sbactcnfg;	/* activate configuration */
	u32 PAD[3];
	u32 sbflagst;	/* current sbflags */
	u32 PAD[3];
	u32 sbidlow;		/* identification */
	u32 sbidhigh;	/* identification */
};

#define INVALID_RAMBASE			((u32)(~0))

/* bankidx and bankinfo reg defines corerev >= 8 */
#define SOCRAM_BANKINFO_RETNTRAM_MASK	0x00010000
#define SOCRAM_BANKINFO_SZMASK		0x0000007f
#define SOCRAM_BANKIDX_ROM_MASK		0x00000100

#define SOCRAM_BANKIDX_MEMTYPE_SHIFT	8
/* socram bankinfo memtype */
#define SOCRAM_MEMTYPE_RAM		0
#define SOCRAM_MEMTYPE_R0M		1
#define SOCRAM_MEMTYPE_DEVRAM		2

#define SOCRAM_BANKINFO_SZBASE		8192
#define SRCI_LSS_MASK		0x00f00000
#define SRCI_LSS_SHIFT		20
#define	SRCI_SRNB_MASK		0xf0
#define	SRCI_SRNB_MASK_EXT	0x100
#define	SRCI_SRNB_SHIFT		4
#define	SRCI_SRBSZ_MASK		0xf
#define	SRCI_SRBSZ_SHIFT	0
#define SR_BSZ_BASE		14

#define SYSMEM_SRCI_ROMNB_MASK		0x3e0
#define SYSMEM_SRCI_ROMNB_SHIFT		5
#define SYSMEM_SRCI_SRNB_MASK		0x1f
#define SYSMEM_SRCI_SRNB_SHIFT		0
#define SYSMEM_SRCI_NEW_ROMNB_MASK	0xff000000
#define SYSMEM_SRCI_NEW_ROMNB_SHIFT	24
#define SYSMEM_SRCI_NEW_SRNB_MASK	0xff0000
#define SYSMEM_SRCI_NEW_SRNB_SHIFT	16

struct sbsocramregs {
	u32 coreinfo;
	u32 bwalloc;
	u32 extracoreinfo;
	u32 biststat;
	u32 bankidx;
	u32 standbyctrl;

	u32 errlogstatus;	/* rev 6 */
	u32 errlogaddr;	/* rev 6 */
	/* used for patching rev 3 & 5 */
	u32 cambankidx;
	u32 cambankstandbyctrl;
	u32 cambankpatchctrl;
	u32 cambankpatchtblbaseaddr;
	u32 cambankcmdreg;
	u32 cambankdatareg;
	u32 cambankmaskreg;
	u32 PAD[1];
	u32 bankinfo;	/* corev 8 */
	u32 bankpda;
	u32 PAD[14];
	u32 extmemconfig;
	u32 extmemparitycsr;
	u32 extmemparityerrdata;
	u32 extmemparityerrcnt;
	u32 extmemwrctrlandsize;
	u32 PAD[84];
	u32 workaround;
	u32 pwrctl;		/* corerev >= 2 */
	u32 PAD[133];
	u32 sr_control;     /* corerev >= 15 */
	u32 sr_status;      /* corerev >= 15 */
	u32 sr_address;     /* corerev >= 15 */
	u32 sr_data;        /* corerev >= 15 */
};

#define SOCRAMREGOFFS(_f)	offsetof(struct sbsocramregs, _f)
#define SYSMEMREGOFFS(_f)	offsetof(struct sbsocramregs, _f)

#define ARMCR4_CAP		(0x04)
#define ARMCR4_BANKIDX		(0x40)
#define ARMCR4_BANKINFO		(0x44)
#define ARMCR4_BANKPDA		(0x4C)

#define	ARMCR4_TCBBNB_MASK	0xf0
#define	ARMCR4_TCBBNB_SHIFT	4
#define	ARMCR4_TCBANB_MASK	0xf
#define	ARMCR4_TCBANB_SHIFT	0

#define	ARMCR4_BSZ_MASK		0x7f
#define	ARMCR4_BSZ_MULT		8192
#define	ARMCR4_BLK_1K_MASK	0x200

struct brcmf_core_priv {
	struct brcmf_core pub;
	u32 wrapbase;
	struct list_head list;
	struct brcmf_chip_priv *chip;
};

struct brcmf_chip_priv {
	struct brcmf_chip pub;
	const struct brcmf_buscore_ops *ops;
	void *ctx;
	/* assured first core is chipcommon, second core is buscore */
	struct list_head cores;
	u16 num_cores;

	bool (*iscoreup)(struct brcmf_core_priv *core);
	void (*coredisable)(struct brcmf_core_priv *core, u32 prereset,
			    u32 reset);
	void (*resetcore)(struct brcmf_core_priv *core, u32 prereset, u32 reset,
			  u32 postreset);
};

static void brcmf_chip_sb_corerev(struct brcmf_chip_priv *ci,
				  struct brcmf_core *core)
{
	u32 regdata;

	regdata = ci->ops->read32(ci->ctx, CORE_SB(core->base, sbidhigh));
	core->rev = SBCOREREV(regdata);
}

static bool brcmf_chip_sb_iscoreup(struct brcmf_core_priv *core)
{
	struct brcmf_chip_priv *ci;
	u32 regdata;
	u32 address;

	ci = core->chip;
	address = CORE_SB(core->pub.base, sbtmstatelow);
	regdata = ci->ops->read32(ci->ctx, address);
	regdata &= (SSB_TMSLOW_RESET | SSB_TMSLOW_REJECT |
		    SSB_IMSTATE_REJECT | SSB_TMSLOW_CLOCK);
	return SSB_TMSLOW_CLOCK == regdata;
}

static bool brcmf_chip_ai_iscoreup(struct brcmf_core_priv *core)
{
	struct brcmf_chip_priv *ci;
	u32 regdata;
	bool ret;

	ci = core->chip;
	regdata = ci->ops->read32(ci->ctx, core->wrapbase + BCMA_IOCTL);
	ret = (regdata & (BCMA_IOCTL_FGC | BCMA_IOCTL_CLK)) == BCMA_IOCTL_CLK;

	regdata = ci->ops->read32(ci->ctx, core->wrapbase + BCMA_RESET_CTL);
	ret = ret && ((regdata & BCMA_RESET_CTL_RESET) == 0);

	return ret;
}

static void brcmf_chip_sb_coredisable(struct brcmf_core_priv *core,
				      u32 prereset, u32 reset)
{
	struct brcmf_chip_priv *ci;
	u32 val, base;

	ci = core->chip;
	base = core->pub.base;
	val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
	if (val & SSB_TMSLOW_RESET)
		return;

	val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
	if ((val & SSB_TMSLOW_CLOCK) != 0) {
		/*
		 * set target reject and spin until busy is clear
		 * (preserve core-specific bits)
		 */
		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
		ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow),
					 val | SSB_TMSLOW_REJECT);

		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
		udelay(1);
		SPINWAIT((ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatehigh))
			  & SSB_TMSHIGH_BUSY), 100000);

		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatehigh));
		if (val & SSB_TMSHIGH_BUSY)
			brcmf_err("core state still busy\n");

		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbidlow));
		if (val & SSB_IDLOW_INITIATOR) {
			val = ci->ops->read32(ci->ctx,
					      CORE_SB(base, sbimstate));
			val |= SSB_IMSTATE_REJECT;
			ci->ops->write32(ci->ctx,
					 CORE_SB(base, sbimstate), val);
			val = ci->ops->read32(ci->ctx,
					      CORE_SB(base, sbimstate));
			udelay(1);
			SPINWAIT((ci->ops->read32(ci->ctx,
						  CORE_SB(base, sbimstate)) &
				  SSB_IMSTATE_BUSY), 100000);
		}

		/* set reset and reject while enabling the clocks */
		val = SSB_TMSLOW_FGC | SSB_TMSLOW_CLOCK |
		      SSB_TMSLOW_REJECT | SSB_TMSLOW_RESET;
		ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow), val);
		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
		udelay(10);

		/* clear the initiator reject bit */
		val = ci->ops->read32(ci->ctx, CORE_SB(base, sbidlow));
		if (val & SSB_IDLOW_INITIATOR) {
			val = ci->ops->read32(ci->ctx,
					      CORE_SB(base, sbimstate));
			val &= ~SSB_IMSTATE_REJECT;
			ci->ops->write32(ci->ctx,
					 CORE_SB(base, sbimstate), val);
		}
	}

	/* leave reset and reject asserted */
	ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow),
			 (SSB_TMSLOW_REJECT | SSB_TMSLOW_RESET));
	udelay(1);
}

static void brcmf_chip_ai_coredisable(struct brcmf_core_priv *core,
				      u32 prereset, u32 reset)
{
	struct brcmf_chip_priv *ci;
	u32 regdata;

	ci = core->chip;

	/* if core is already in reset, skip reset */
	regdata = ci->ops->read32(ci->ctx, core->wrapbase + BCMA_RESET_CTL);
	if ((regdata & BCMA_RESET_CTL_RESET) != 0)
		goto in_reset_configure;

	/* configure reset */
	ci->ops->write32(ci->ctx, core->wrapbase + BCMA_IOCTL,
			 prereset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
	ci->ops->read32(ci->ctx, core->wrapbase + BCMA_IOCTL);

	/* put in reset */
	ci->ops->write32(ci->ctx, core->wrapbase + BCMA_RESET_CTL,
			 BCMA_RESET_CTL_RESET);
	usleep_range(10, 20);

	/* wait till reset is 1 */
	SPINWAIT(ci->ops->read32(ci->ctx, core->wrapbase + BCMA_RESET_CTL) !=
		 BCMA_RESET_CTL_RESET, 300);

in_reset_configure:
	/* in-reset configure */
	ci->ops->write32(ci->ctx, core->wrapbase + BCMA_IOCTL,
			 reset | BCMA_IOCTL_FGC | BCMA_IOCTL_CLK);
	ci->ops->read32(ci->ctx, core->wrapbase + BCMA_IOCTL);
}

static void brcmf_chip_sb_resetcore(struct brcmf_core_priv *core, u32 prereset,
				    u32 reset, u32 postreset)
{
	struct brcmf_chip_priv *ci;
	u32 regdata;
	u32 base;

	ci = core->chip;
	base = core->pub.base;
	/*
	 * Must do the disable sequence first to work for
	 * arbitrary current core state.
	 */
	brcmf_chip_sb_coredisable(core, 0, 0);

	/*
	 * Now do the initialization sequence.
	 * set reset while enabling the clock and
	 * forcing them on throughout the core
	 */
	ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow),
			 SSB_TMSLOW_FGC | SSB_TMSLOW_CLOCK |
			 SSB_TMSLOW_RESET);
	regdata = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
	udelay(1);

	/* clear any serror */
	regdata = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatehigh));
	if (regdata & SSB_TMSHIGH_SERR)
		ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatehigh), 0);

	regdata = ci->ops->read32(ci->ctx, CORE_SB(base, sbimstate));
	if (regdata & (SSB_IMSTATE_IBE | SSB_IMSTATE_TO)) {
		regdata &= ~(SSB_IMSTATE_IBE | SSB_IMSTATE_TO);
		ci->ops->write32(ci->ctx, CORE_SB(base, sbimstate), regdata);
	}

	/* clear reset and allow it to propagate throughout the core */
	ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow),
			 SSB_TMSLOW_FGC | SSB_TMSLOW_CLOCK);
	regdata = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
	udelay(1);

	/* leave clock enabled */
	ci->ops->write32(ci->ctx, CORE_SB(base, sbtmstatelow),
			 SSB_TMSLOW_CLOCK);
	regdata = ci->ops->read32(ci->ctx, CORE_SB(base, sbtmstatelow));
	udelay(1);
}

static void brcmf_chip_ai_resetcore(struct brcmf_core_priv *core, u32 prereset,
				    u32 reset, u32 postreset)
{
	struct brcmf_chip_priv *ci;
	int count;

	ci = core->chip;

	/* must disable first to work for arbitrary current core state */
	brcmf_chip_ai_coredisable(core, prereset, reset);

	count = 0;
	while (ci->ops->read32(ci->ctx, core->wrapbase + BCMA_RESET_CTL) &
	       BCMA_RESET_CTL_RESET) {
		ci->ops->write32(ci->ctx, core->wrapbase + BCMA_RESET_CTL, 0);
		count++;
		if (count > 50) {
			brcmf_err("core 0x%x reset clear timed out\n",
				  core->pub.id);
			break;
		}
		usleep_range(40, 60);
	}

	ci->ops->write32(ci->ctx, core->wrapbase + BCMA_IOCTL,
			 postreset | BCMA_IOCTL_CLK);
	ci->ops->read32(ci->ctx, core->wrapbase + BCMA_IOCTL);
}

char *brcmf_chip_name(u32 id, u32 rev, char *buf, uint len)
{
	const char *fmt;

	fmt = ((id > 0xa000) || (id < 0x4000)) ? "BCM%d/%u" : "BCM%x/%u";
	snprintf(buf, len, fmt, id, rev);
	return buf;
}

static struct brcmf_core *brcmf_chip_add_core(struct brcmf_chip_priv *ci,
					      u16 coreid, u32 base,
					      u32 wrapbase)
{
	struct brcmf_core_priv *core;

	core = kzalloc_obj(*core);
	if (!core)
		return ERR_PTR(-ENOMEM);

	core->pub.id = coreid;
	core->pub.base = base;
	core->chip = ci;
	core->wrapbase = wrapbase;

	list_add_tail(&core->list, &ci->cores);
	return &core->pub;
}

/* safety check for chipinfo */
static int brcmf_chip_cores_check(struct brcmf_chip_priv *ci)
{
	struct brcmf_core_priv *core;
	bool need_socram = false;
	bool has_socram = false;
	bool has_cc = false;
	bool cpu_found = false;
	int idx = 1;

	list_for_each_entry(core, &ci->cores, list) {
		brcmf_dbg(INFO, " [%-2d] core 0x%x:%-3d base 0x%08x wrap 0x%08x\n",
			  idx++, core->pub.id, core->pub.rev, core->pub.base,
			  core->wrapbase);

		switch (core->pub.id) {
		case BCMA_CORE_CHIPCOMMON:
			has_cc = true;
			break;
		case BCMA_CORE_ARM_CM3:
			cpu_found = true;
			need_socram = true;
			break;
		case BCMA_CORE_INTERNAL_MEM:
			has_socram = true;
			break;
		case BCMA_CORE_ARM_CR4:
			cpu_found = true;
			break;
		case BCMA_CORE_ARM_CA7:
			cpu_found = true;
			break;
		default:
			break;
		}
	}

	if (!has_cc) {
		brcmf_err("ChipCommon core not detected\n");
		return -ENODEV;
	}
	if (!cpu_found) {
		brcmf_err("CPU core not detected\n");
		return -ENXIO;
	}
	/* check RAM core presence for ARM CM3 core */
	if (need_socram && !has_socram) {
		brcmf_err("RAM core not provided with ARM CM3 core\n");
		return -ENODEV;
	}
	return 0;
}

static u32 brcmf_chip_core_read32(struct brcmf_core_priv *core, u16 reg)
{
	return core->chip->ops->read32(core->chip->ctx, core->pub.base + reg);
}

static void brcmf_chip_core_write32(struct brcmf_core_priv *core,
				    u16 reg, u32 val)
{
	core->chip->ops->write32(core->chip->ctx, core->pub.base + reg, val);
}

static bool brcmf_chip_socram_banksize(struct brcmf_core_priv *core, u8 idx,
				       u32 *banksize)
{
	u32 bankinfo;
	u32 bankidx = (SOCRAM_MEMTYPE_RAM << SOCRAM_BANKIDX_MEMTYPE_SHIFT);

	bankidx |= idx;
	brcmf_chip_core_write32(core, SOCRAMREGOFFS(bankidx), bankidx);
	bankinfo = brcmf_chip_core_read32(core, SOCRAMREGOFFS(bankinfo));
	if (bankinfo == ~0U) {
		*banksize = 0;
		return false;
	}
	*banksize = (bankinfo & SOCRAM_BANKINFO_SZMASK) + 1;
	*banksize *= SOCRAM_BANKINFO_SZBASE;
	return !!(bankinfo & SOCRAM_BANKINFO_RETNTRAM_MASK);
}

static void brcmf_chip_socram_ramsize(struct brcmf_core_priv *sr, u32 *ramsize,
				      u32 *srsize)
{
	u32 coreinfo;
	uint nb, banksize, lss;
	bool retent;
	int i;

	*ramsize = 0;
	*srsize = 0;

	if (WARN_ON(sr->pub.rev < 4))
		return;

	if (!brcmf_chip_iscoreup(&sr->pub))
		brcmf_chip_resetcore(&sr->pub, 0, 0, 0);

	/* Get info for determining size */
	coreinfo = brcmf_chip_core_read32(sr, SOCRAMREGOFFS(coreinfo));
	nb = (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;

	if ((sr->pub.rev <= 7) || (sr->pub.rev == 12)) {
		banksize = (coreinfo & SRCI_SRBSZ_MASK);
		lss = (coreinfo & SRCI_LSS_MASK) >> SRCI_LSS_SHIFT;
		if (lss != 0)
			nb--;
		*ramsize = nb * (1 << (banksize + SR_BSZ_BASE));
		if (lss != 0)
			*ramsize += (1 << ((lss - 1) + SR_BSZ_BASE));
	} else {
		/* length of SRAM Banks increased for corerev greater than 23 */
		if (sr->pub.rev >= 23) {
			nb = (coreinfo & (SRCI_SRNB_MASK | SRCI_SRNB_MASK_EXT))
				>> SRCI_SRNB_SHIFT;
		} else {
			nb = (coreinfo & SRCI_SRNB_MASK) >> SRCI_SRNB_SHIFT;
		}
		for (i = 0; i < nb; i++) {
			retent = brcmf_chip_socram_banksize(sr, i, &banksize);
			if (!banksize) {
				*ramsize = 0;
				*srsize = 0;
				return;
			}
			*ramsize += banksize;
			if (retent)
				*srsize += banksize;
		}
	}

	/* hardcoded save&restore memory sizes */
	switch (sr->chip->pub.chip) {
	case BRCM_CC_4334_CHIP_ID:
		if (sr->chip->pub.chiprev < 2)
			*srsize = (32 * 1024);
		break;
	case BRCM_CC_43430_CHIP_ID:
	case CY_CC_43439_CHIP_ID:
		/* assume sr for now as we can not check
		 * firmware sr capability at this point.
		 */
		*srsize = (64 * 1024);
		break;
	default:
		break;
	}
}

/** Return the SYS MEM size */
static u32 brcmf_chip_sysmem_ramsize(struct brcmf_core_priv *sysmem)
{
	u32 memsize = 0;
	u32 coreinfo;
	u32 idx;
	u32 nrb;
	u32 nb;
	u32 banksize;

	if (!brcmf_chip_iscoreup(&sysmem->pub)) {
		brcmf_chip_resetcore(&sysmem->pub, 0, 0, 0);
		if (!brcmf_chip_iscoreup(&sysmem->pub)) {
			brcmf_err("SYSMEM core is down after reset\n");
			return 0;
		}
	}

	coreinfo = brcmf_chip_core_read32(sysmem, SYSMEMREGOFFS(coreinfo));
	if (coreinfo == ~0U) {
		brcmf_err("failed to read SYSMEM coreinfo\n");
		return 0;
	}
	if (sysmem->pub.rev >= 12) {
		nrb = (coreinfo & SYSMEM_SRCI_NEW_ROMNB_MASK) >> SYSMEM_SRCI_NEW_ROMNB_SHIFT;
		nb = (coreinfo & SYSMEM_SRCI_NEW_SRNB_MASK) >> SYSMEM_SRCI_NEW_SRNB_SHIFT;
	} else {
		nrb = (coreinfo & SYSMEM_SRCI_ROMNB_MASK) >> SYSMEM_SRCI_ROMNB_SHIFT;
		nb = (coreinfo & SYSMEM_SRCI_SRNB_MASK) >> SYSMEM_SRCI_SRNB_SHIFT;
	}

	if (nrb + nb > U8_MAX + 1) {
		brcmf_err("Invalid SYSMEM bank count: nrb=%u nb=%u\n", nrb, nb);
		return 0;
	}

	for (idx = 0; idx < nb; idx++) {
		brcmf_chip_socram_banksize(sysmem, idx + nrb, &banksize);
		if (!banksize) {
			brcmf_err("failed to read SYSMEM bank %u info\n",
				  idx + nrb);
			return 0;
		}
		memsize += banksize;
	}

	return memsize;
}

/** Return the TCM-RAM size of the ARMCR4 core. */
static u32 brcmf_chip_tcm_ramsize(struct brcmf_core_priv *cr4)
{
	u32 corecap;
	u32 memsize = 0;
	u32 nab;
	u32 nbb;
	u32 totb;
	u32 bxinfo;
	u32 blksize;
	u32 idx;

	corecap = brcmf_chip_core_read32(cr4, ARMCR4_CAP);

	nab = (corecap & ARMCR4_TCBANB_MASK) >> ARMCR4_TCBANB_SHIFT;
	nbb = (corecap & ARMCR4_TCBBNB_MASK) >> ARMCR4_TCBBNB_SHIFT;
	totb = nab + nbb;

	for (idx = 0; idx < totb; idx++) {
		brcmf_chip_core_write32(cr4, ARMCR4_BANKIDX, idx);
		bxinfo = brcmf_chip_core_read32(cr4, ARMCR4_BANKINFO);
		blksize = ARMCR4_BSZ_MULT;
		if (bxinfo & ARMCR4_BLK_1K_MASK)
			blksize >>= 3;

		memsize += ((bxinfo & ARMCR4_BSZ_MASK) + 1) * blksize;
	}

	return memsize;
}

static u32 brcmf_chip_tcm_rambase(struct brcmf_chip_priv *ci)
{
	switch (ci->pub.chip) {
	case BRCM_CC_4345_CHIP_ID:
	case BRCM_CC_43454_CHIP_ID:
		return 0x198000;
	case BRCM_CC_4335_CHIP_ID:
	case BRCM_CC_4339_CHIP_ID:
	case BRCM_CC_4350_CHIP_ID:
	case BRCM_CC_4354_CHIP_ID:
	case BRCM_CC_4356_CHIP_ID:
	case BRCM_CC_43567_CHIP_ID:
	case BRCM_CC_43569_CHIP_ID:
	case BRCM_CC_43570_CHIP_ID:
	case BRCM_CC_4358_CHIP_ID:
	case BRCM_CC_43602_CHIP_ID:
	case BRCM_CC_4371_CHIP_ID:
		return 0x180000;
	case BRCM_CC_43465_CHIP_ID:
	case BRCM_CC_43525_CHIP_ID:
	case BRCM_CC_4365_CHIP_ID:
	case BRCM_CC_4366_CHIP_ID:
	case BRCM_CC_43664_CHIP_ID:
	case BRCM_CC_43666_CHIP_ID:
	case BRCM_CC_4388_CHIP_ID:
		return 0x200000;
	case BRCM_CC_4355_CHIP_ID:
	case BRCM_CC_4359_CHIP_ID:
		return (ci->pub.chiprev < 9) ? 0x180000 : 0x160000;
	case BRCM_CC_4364_CHIP_ID:
	case CY_CC_4373_CHIP_ID:
		return 0x160000;
	case BRCM_CC_43751_CHIP_ID:
	case BRCM_CC_43752_CHIP_ID:
	case BRCM_CC_4377_CHIP_ID:
		return 0x170000;
	case BRCM_CC_4378_CHIP_ID:
		return 0x352000;
	case BRCM_CC_4387_CHIP_ID:
		return 0x740000;
	default:
		brcmf_err("unknown chip: %s\n", ci->pub.name);
		break;
	}
	return INVALID_RAMBASE;
}

int brcmf_chip_get_raminfo(struct brcmf_chip *pub)
{
	struct brcmf_chip_priv *ci = container_of(pub, struct brcmf_chip_priv,
						  pub);
	struct brcmf_core_priv *mem_core;
	struct brcmf_core *mem;

	mem = brcmf_chip_get_core(&ci->pub, BCMA_CORE_ARM_CR4);
	if (mem) {
		mem_core = container_of(mem, struct brcmf_core_priv, pub);
		ci->pub.ramsize = brcmf_chip_tcm_ramsize(mem_core);
		ci->pub.rambase = brcmf_chip_tcm_rambase(ci);
		if (ci->pub.rambase == INVALID_RAMBASE) {
			brcmf_err("RAM base not provided with ARM CR4 core\n");
			return -EINVAL;
		}
	} else {
		mem = brcmf_chip_get_core(&ci->pub, BCMA_CORE_SYS_MEM);
		if (mem) {
			mem_core = container_of(mem, struct brcmf_core_priv,
						pub);
			ci->pub.ramsize = brcmf_chip_sysmem_ramsize(mem_core);
			ci->pub.rambase = brcmf_chip_tcm_rambase(ci);
			if (ci->pub.rambase == INVALID_RAMBASE) {
				brcmf_err("RAM base not provided with ARM CA7 core\n");
				return -EINVAL;
			}
		} else {
			mem = brcmf_chip_get_core(&ci->pub,
						  BCMA_CORE_INTERNAL_MEM);
			if (!mem) {
				brcmf_err("No memory cores found\n");
				return -ENOMEM;
			}
			mem_core = container_of(mem, struct brcmf_core_priv,
						pub);
			brcmf_chip_socram_ramsize(mem_core, &ci->pub.ramsize,
						  &ci->pub.srsize);
		}
	}
	brcmf_dbg(INFO, "RAM: base=0x%x size=%d (0x%x) sr=%d (0x%x)\n",
		  ci->pub.rambase, ci->pub.ramsize, ci->pub.ramsize,
		  ci->pub.srsize, ci->pub.srsize);

	if (!ci->pub.ramsize) {
		brcmf_err("RAM size is undetermined\n");
		return -ENOMEM;
	}

	if (ci->pub.ramsize > BRCMF_CHIP_MAX_MEMSIZE) {
		brcmf_err("RAM size is incorrect\n");
		return -ENOMEM;
	}

	return 0;
}

static int brcmf_chip_dmp_get_desc(struct brcmf_chip_priv *ci, u32 *eromaddr,
				   u32 eromend, u32 *val, u8 *type)
{
	if (*eromaddr >= eromend)
		return -EFAULT;

	/* read next descriptor */
	*val = ci->ops->read32(ci->ctx, *eromaddr);
	*eromaddr += 4;

	if (!type)
		return 0;

	/* determine descriptor type */
	*type = (*val & DMP_DESC_TYPE_MSK);
	if ((*type & ~DMP_DESC_ADDRSIZE_GT32) == DMP_DESC_ADDRESS)
		*type = DMP_DESC_ADDRESS;

	return 0;
}

static int brcmf_chip_dmp_get_regaddr(struct brcmf_chip_priv *ci, u32 *eromaddr,
				      u32 eromend, u32 *regbase, u32 *wrapbase,
				      u8 nmw, u8 nsw)
{
	bool need_wrap = (nmw + nsw != 0);
	u8 desc;
	u32 val, szdesc;
	u8 stype, sztype, wraptype;
	int err;

	*regbase = 0;
	*wrapbase = 0;

	err = brcmf_chip_dmp_get_desc(ci, eromaddr, eromend, &val, &desc);
	if (err)
		return err;
	if (desc == DMP_DESC_MASTER_PORT) {
		wraptype = nmw ? DMP_SLAVE_TYPE_MWRAP : DMP_SLAVE_TYPE_SWRAP;
	} else if (desc == DMP_DESC_ADDRESS) {
		/* revert erom address */
		*eromaddr -= 4;
		wraptype = nsw ? DMP_SLAVE_TYPE_SWRAP : DMP_SLAVE_TYPE_MWRAP;
	} else {
		*eromaddr -= 4;
		return -EILSEQ;
	}

	do {
		/* locate address descriptor */
		do {
			err = brcmf_chip_dmp_get_desc(ci, eromaddr, eromend,
						      &val, &desc);
			if (err)
				return err;
			/* unexpected table end */
			if (desc == DMP_DESC_EOT) {
				*eromaddr -= 4;
				if (*regbase && (!need_wrap || *wrapbase))
					return 0;
				return -EFAULT;
			}
		} while (desc != DMP_DESC_ADDRESS &&
			 desc != DMP_DESC_COMPONENT);

		/* stop if we crossed current component border */
		if (desc == DMP_DESC_COMPONENT) {
			*eromaddr -= 4;
			if (!*regbase || (need_wrap && !*wrapbase))
				return -EILSEQ;
			return 0;
		}

		/* skip upper 32-bit address descriptor */
		if (val & DMP_DESC_ADDRSIZE_GT32) {
			err = brcmf_chip_dmp_get_desc(ci, eromaddr, eromend,
						      &szdesc, NULL);
			if (err)
				return err;
		}

		sztype = (val & DMP_SLAVE_SIZE_TYPE) >> DMP_SLAVE_SIZE_TYPE_S;

		/* next size descriptor can be skipped */
		if (sztype == DMP_SLAVE_SIZE_DESC) {
			err = brcmf_chip_dmp_get_desc(ci, eromaddr, eromend,
						      &szdesc, NULL);
			if (err)
				return err;
			/* skip upper size descriptor if present */
			if (szdesc & DMP_DESC_ADDRSIZE_GT32) {
				err = brcmf_chip_dmp_get_desc(ci, eromaddr,
							      eromend, &szdesc,
							      NULL);
				if (err)
					return err;
			}
		}

		/* look for 4K or 8K register regions */
		if (sztype != DMP_SLAVE_SIZE_4K &&
		    sztype != DMP_SLAVE_SIZE_8K)
			continue;

		stype = (val & DMP_SLAVE_TYPE) >> DMP_SLAVE_TYPE_S;

		/* only regular slave and wrapper */
		if (*regbase == 0 && stype == DMP_SLAVE_TYPE_SLAVE)
			*regbase = val & DMP_SLAVE_ADDR_BASE;
		if (*wrapbase == 0 && stype == wraptype)
			*wrapbase = val & DMP_SLAVE_ADDR_BASE;
	} while (*regbase == 0 || (need_wrap && *wrapbase == 0));

	return 0;
}

static
int brcmf_chip_dmp_erom_scan(struct brcmf_chip_priv *ci)
{
	struct brcmf_core *core;
	u32 eromaddr, eromend;
	u8 desc_type = 0;
	u32 val;
	u16 id;
	u8 nmw, nsw, rev;
	u32 base, wrap;
	int err;

	eromaddr = ci->ops->read32(ci->ctx,
				   CORE_CC_REG(ci->pub.enum_base, eromptr));
	if (!eromaddr || eromaddr == ~0U || (eromaddr & 0x3) ||
	    eromaddr > U32_MAX - BRCMF_CHIP_EROM_MAX_SIZE) {
		brcmf_err("invalid EROM pointer: 0x%08x\n", eromaddr);
		return -EFAULT;
	}
	eromend = eromaddr + BRCMF_CHIP_EROM_MAX_SIZE;

	while (desc_type != DMP_DESC_EOT) {
		err = brcmf_chip_dmp_get_desc(ci, &eromaddr, eromend, &val,
					      &desc_type);
		if (err)
			return err;
		if (!(val & DMP_DESC_VALID))
			continue;

		if (desc_type == DMP_DESC_EMPTY)
			continue;

		/* need a component descriptor */
		if (desc_type != DMP_DESC_COMPONENT)
			continue;

		id = (val & DMP_COMP_PARTNUM) >> DMP_COMP_PARTNUM_S;

		/* next descriptor must be component as well */
		err = brcmf_chip_dmp_get_desc(ci, &eromaddr, eromend, &val,
					      &desc_type);
		if (err)
			return err;
		if (WARN_ON((val & DMP_DESC_TYPE_MSK) != DMP_DESC_COMPONENT))
			return -EFAULT;

		/* only look at cores with master port(s) */
		nmw = (val & DMP_COMP_NUM_MWRAP) >> DMP_COMP_NUM_MWRAP_S;
		nsw = (val & DMP_COMP_NUM_SWRAP) >> DMP_COMP_NUM_SWRAP_S;
		rev = (val & DMP_COMP_REVISION) >> DMP_COMP_REVISION_S;

		/* need core with ports */
		if (nmw + nsw == 0 &&
		    id != BCMA_CORE_PMU &&
		    id != BCMA_CORE_GCI)
			continue;

		/* try to obtain register address info */
		err = brcmf_chip_dmp_get_regaddr(ci, &eromaddr, eromend, &base,
						 &wrap, nmw, nsw);
		if (err) {
			if (err == -EFAULT && eromaddr >= eromend)
				return err;
			continue;
		}

		/* finally a core to be added */
		core = brcmf_chip_add_core(ci, id, base, wrap);
		if (IS_ERR(core))
			return PTR_ERR(core);

		core->rev = rev;
	}

	return 0;
}

u32 brcmf_chip_enum_base(u16 devid)
{
	return SI_ENUM_BASE_DEFAULT;
}

static int brcmf_chip_recognition(struct brcmf_chip_priv *ci)
{
	struct brcmf_core *core;
	u32 regdata;
	u32 socitype;
	int ret;
	const u32 READ_FAILED = 0xFFFFFFFF;

	/* Get CC core rev
	 * Chipid is assume to be at offset 0 from SI_ENUM_BASE
	 * For different chiptypes or old sdio hosts w/o chipcommon,
	 * other ways of recognition should be added here.
	 */
	regdata = ci->ops->read32(ci->ctx,
				  CORE_CC_REG(ci->pub.enum_base, chipid));
	if (regdata == READ_FAILED) {
		brcmf_err("MMIO read failed: 0x%08x\n", regdata);
		return -ENODEV;
	}

	ci->pub.chip = regdata & CID_ID_MASK;
	ci->pub.chiprev = (regdata & CID_REV_MASK) >> CID_REV_SHIFT;
	socitype = (regdata & CID_TYPE_MASK) >> CID_TYPE_SHIFT;

	brcmf_chip_name(ci->pub.chip, ci->pub.chiprev,
			ci->pub.name, sizeof(ci->pub.name));
	brcmf_dbg(INFO, "found %s chip: %s\n",
		  socitype == SOCI_SB ? "SB" : "AXI", ci->pub.name);

	if (socitype == SOCI_SB) {
		if (ci->pub.chip != BRCM_CC_4329_CHIP_ID) {
			brcmf_err("SB chip is not supported\n");
			return -ENODEV;
		}
		ci->iscoreup = brcmf_chip_sb_iscoreup;
		ci->coredisable = brcmf_chip_sb_coredisable;
		ci->resetcore = brcmf_chip_sb_resetcore;

		core = brcmf_chip_add_core(ci, BCMA_CORE_CHIPCOMMON,
					   SI_ENUM_BASE_DEFAULT, 0);
		if (IS_ERR(core))
			return PTR_ERR(core);

		brcmf_chip_sb_corerev(ci, core);
		core = brcmf_chip_add_core(ci, BCMA_CORE_SDIO_DEV,
					   BCM4329_CORE_BUS_BASE, 0);
		if (IS_ERR(core))
			return PTR_ERR(core);

		brcmf_chip_sb_corerev(ci, core);
		core = brcmf_chip_add_core(ci, BCMA_CORE_INTERNAL_MEM,
					   BCM4329_CORE_SOCRAM_BASE, 0);
		if (IS_ERR(core))
			return PTR_ERR(core);

		brcmf_chip_sb_corerev(ci, core);
		core = brcmf_chip_add_core(ci, BCMA_CORE_ARM_CM3,
					   BCM4329_CORE_ARM_BASE, 0);
		if (IS_ERR(core))
			return PTR_ERR(core);

		brcmf_chip_sb_corerev(ci, core);

		core = brcmf_chip_add_core(ci, BCMA_CORE_80211, 0x18001000, 0);
		if (IS_ERR(core))
			return PTR_ERR(core);

		brcmf_chip_sb_corerev(ci, core);
	} else if (socitype == SOCI_AI) {
		ci->iscoreup = brcmf_chip_ai_iscoreup;
		ci->coredisable = brcmf_chip_ai_coredisable;
		ci->resetcore = brcmf_chip_ai_resetcore;

		ret = brcmf_chip_dmp_erom_scan(ci);
		if (ret)
			return ret;
	} else {
		brcmf_err("chip backplane type %u is not supported\n",
			  socitype);
		return -ENODEV;
	}

	ret = brcmf_chip_cores_check(ci);
	if (ret)
		return ret;

	/* assure chip is passive for core access */
	brcmf_chip_set_passive(&ci->pub);

	/* Call bus specific reset function now. Cores have been determined
	 * but further access may require a chip specific reset at this point.
	 */
	if (ci->ops->reset) {
		ci->ops->reset(ci->ctx, &ci->pub);
		brcmf_chip_set_passive(&ci->pub);
	}

	return brcmf_chip_get_raminfo(&ci->pub);
}

static void brcmf_chip_disable_arm(struct brcmf_chip_priv *chip, u16 id)
{
	struct brcmf_core *core;
	struct brcmf_core_priv *cpu;
	u32 val;


	core = brcmf_chip_get_core(&chip->pub, id);
	if (!core)
		return;

	switch (id) {
	case BCMA_CORE_ARM_CM3:
		brcmf_chip_coredisable(core, 0, 0);
		break;
	case BCMA_CORE_ARM_CR4:
	case BCMA_CORE_ARM_CA7:
		cpu = container_of(core, struct brcmf_core_priv, pub);

		/* clear all IOCTL bits except HALT bit */
		val = chip->ops->read32(chip->ctx, cpu->wrapbase + BCMA_IOCTL);
		val &= ARMCR4_BCMA_IOCTL_CPUHALT;
		brcmf_chip_resetcore(core, val, ARMCR4_BCMA_IOCTL_CPUHALT,
				     ARMCR4_BCMA_IOCTL_CPUHALT);
		break;
	default:
		brcmf_err("unknown id: %u\n", id);
		break;
	}
}

static int brcmf_chip_setup(struct brcmf_chip_priv *chip)
{
	struct brcmf_chip *pub;
	struct brcmf_core *cc;
	struct brcmf_core *pmu;
	u32 base;
	u32 val;
	int ret = 0;

	pub = &chip->pub;
	cc = brcmf_chip_get_chipcommon(pub);
	if (!cc)
		return -ENODEV;
	base = cc->base;

	/* get chipcommon capabilites */
	pub->cc_caps = chip->ops->read32(chip->ctx,
					 CORE_CC_REG(base, capabilities));
	pub->cc_caps_ext = chip->ops->read32(chip->ctx,
					     CORE_CC_REG(base,
							 capabilities_ext));
	if (pub->cc_caps == ~0U || pub->cc_caps_ext == ~0U) {
		brcmf_err("failed to read chipcommon capabilities\n");
		return -EIO;
	}

	/* get pmu caps & rev */
	pmu = brcmf_chip_get_pmu(pub); /* after reading cc_caps_ext */
	if ((pub->cc_caps & CC_CAP_PMU) && pmu) {
		val = chip->ops->read32(chip->ctx,
					CORE_CC_REG(pmu->base, pmucapabilities));
		if (val == ~0U) {
			brcmf_err("failed to read PMU capabilities\n");
			return -EIO;
		}
		pub->pmurev = val & PCAP_REV_MASK;
		pub->pmucaps = val;
	}

	brcmf_dbg(INFO, "ccrev=%d, pmurev=%d, pmucaps=0x%x\n",
		  cc->rev, pub->pmurev, pub->pmucaps);

	/* execute bus core specific setup */
	if (chip->ops->setup)
		ret = chip->ops->setup(chip->ctx, pub);

	return ret;
}

struct brcmf_chip *brcmf_chip_attach(void *ctx, u16 devid,
				     const struct brcmf_buscore_ops *ops)
{
	struct brcmf_chip_priv *chip;
	int err = 0;

	if (!ops)
		return ERR_PTR(-EINVAL);

	if (WARN_ON(!ops->read32))
		err = -EINVAL;
	if (WARN_ON(!ops->write32))
		err = -EINVAL;
	if (WARN_ON(!ops->prepare))
		err = -EINVAL;
	if (WARN_ON(!ops->activate))
		err = -EINVAL;
	if (err < 0)
		return ERR_PTR(-EINVAL);

	chip = kzalloc_obj(*chip);
	if (!chip)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&chip->cores);
	chip->num_cores = 0;
	chip->ops = ops;
	chip->ctx = ctx;
	chip->pub.enum_base = brcmf_chip_enum_base(devid);

	err = ops->prepare(ctx);
	if (err < 0)
		goto fail;

	err = brcmf_chip_recognition(chip);
	if (err < 0)
		goto fail;

	err = brcmf_chip_setup(chip);
	if (err < 0)
		goto fail;

	return &chip->pub;

fail:
	brcmf_chip_detach(&chip->pub);
	return ERR_PTR(err);
}

void brcmf_chip_detach(struct brcmf_chip *pub)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core_priv *core;
	struct brcmf_core_priv *tmp;

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	list_for_each_entry_safe(core, tmp, &chip->cores, list) {
		list_del(&core->list);
		kfree(core);
	}
	kfree(chip);
}

struct brcmf_core *brcmf_chip_get_d11core(struct brcmf_chip *pub, u8 unit)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core_priv *core;

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	list_for_each_entry(core, &chip->cores, list) {
		if (core->pub.id == BCMA_CORE_80211) {
			if (unit-- == 0)
				return &core->pub;
		}
	}
	return NULL;
}

struct brcmf_core *brcmf_chip_get_core(struct brcmf_chip *pub, u16 coreid)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core_priv *core;

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	list_for_each_entry(core, &chip->cores, list)
		if (core->pub.id == coreid)
			return &core->pub;

	return NULL;
}

struct brcmf_core *brcmf_chip_get_chipcommon(struct brcmf_chip *pub)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core_priv *cc;

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	cc = list_first_entry_or_null(&chip->cores, struct brcmf_core_priv,
				      list);
	if (!cc)
		return NULL;
	if (WARN_ON(cc->pub.id != BCMA_CORE_CHIPCOMMON))
		return brcmf_chip_get_core(pub, BCMA_CORE_CHIPCOMMON);
	return &cc->pub;
}

struct brcmf_core *brcmf_chip_get_pmu(struct brcmf_chip *pub)
{
	struct brcmf_core *cc = brcmf_chip_get_chipcommon(pub);
	struct brcmf_core *pmu;

	if (!cc)
		return NULL;

	/* See if there is separated PMU core available */
	if (cc->rev >= 35 &&
	    pub->cc_caps_ext & BCMA_CC_CAP_EXT_AOB_PRESENT) {
		pmu = brcmf_chip_get_core(pub, BCMA_CORE_PMU);
		if (pmu)
			return pmu;
	}

	/* Fallback to ChipCommon core for older hardware */
	return cc;
}

bool brcmf_chip_iscoreup(struct brcmf_core *pub)
{
	struct brcmf_core_priv *core;

	core = container_of(pub, struct brcmf_core_priv, pub);
	return core->chip->iscoreup(core);
}

void brcmf_chip_coredisable(struct brcmf_core *pub, u32 prereset, u32 reset)
{
	struct brcmf_core_priv *core;

	core = container_of(pub, struct brcmf_core_priv, pub);
	core->chip->coredisable(core, prereset, reset);
}

void brcmf_chip_resetcore(struct brcmf_core *pub, u32 prereset, u32 reset,
			  u32 postreset)
{
	struct brcmf_core_priv *core;

	core = container_of(pub, struct brcmf_core_priv, pub);
	core->chip->resetcore(core, prereset, reset, postreset);
}

static void
brcmf_chip_cm3_set_passive(struct brcmf_chip_priv *chip)
{
	struct brcmf_core *core;
	struct brcmf_core_priv *sr;

	brcmf_chip_disable_arm(chip, BCMA_CORE_ARM_CM3);
	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_80211);
	brcmf_chip_resetcore(core, D11_BCMA_IOCTL_PHYRESET |
				   D11_BCMA_IOCTL_PHYCLOCKEN,
			     D11_BCMA_IOCTL_PHYCLOCKEN,
			     D11_BCMA_IOCTL_PHYCLOCKEN);
	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_INTERNAL_MEM);
	brcmf_chip_resetcore(core, 0, 0, 0);

	/* disable bank #3 remap for this device */
	if (chip->pub.chip == BRCM_CC_43430_CHIP_ID ||
	    chip->pub.chip == CY_CC_43439_CHIP_ID) {
		sr = container_of(core, struct brcmf_core_priv, pub);
		brcmf_chip_core_write32(sr, SOCRAMREGOFFS(bankidx), 3);
		brcmf_chip_core_write32(sr, SOCRAMREGOFFS(bankpda), 0);
	}
}

static bool brcmf_chip_cm3_set_active(struct brcmf_chip_priv *chip)
{
	struct brcmf_core *core;

	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_INTERNAL_MEM);
	if (!core || !brcmf_chip_iscoreup(core)) {
		brcmf_err("SOCRAM core is down after reset?\n");
		return false;
	}

	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_ARM_CM3);
	if (!core)
		return false;

	chip->ops->activate(chip->ctx, &chip->pub, 0);

	brcmf_chip_resetcore(core, 0, 0, 0);
	if (!brcmf_chip_iscoreup(core)) {
		brcmf_err("ARM CM3 core is down after reset\n");
		return false;
	}

	return true;
}

static bool brcmf_chip_has_srpwr(const struct brcmf_chip *pub,
				 const struct brcmf_core *cc)
{
	if (!cc || cc->rev < 65)
		return false;

	switch (pub->chip) {
	case BRCM_CC_4378_CHIP_ID:
	case BRCM_CC_4387_CHIP_ID:
	case BRCM_CC_4388_CHIP_ID:
		return true;
	default:
		return false;
	}
}

/*
 * On BCM4378/BCM4387/BCM4388, firmware dynamically power-gates idle D11
 * sub-regions via ChipCommon pwr_ctl_st (0x1e8) and drops the backplane HT
 * clock during power save. Disabling a D11 core or firing a ChipCommon
 * watchdog reset while its sub-region is power-gated leaves that D11 core
 * returning AXI slave errors on subsequent firmware boots.
 *
 * Call this after halting the ARM CPU so firmware cannot race the request
 * bits while entering sleep, and before disabling the D11 cores.
 */
static void brcmf_chip_srpwr_wake(struct brcmf_chip_priv *chip)
{
	struct brcmf_core *cc = brcmf_chip_get_chipcommon(&chip->pub);
	u32 clk_reg, pwr_reg, val;
	u32 req = CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_REQ_SHIFT;
	u32 stat = CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_STAT_SHIFT;
	int i;

	if (!brcmf_chip_has_srpwr(&chip->pub, cc))
		return;

	clk_reg = CORE_CC_REG(cc->base, clk_ctl_st);
	val = chip->ops->read32(chip->ctx, clk_reg);
	if (val == ~0U)
		return;
	if (!(val & BCMA_CLKCTLST_FORCEHT))
		chip->ops->write32(chip->ctx, clk_reg,
				   val | BCMA_CLKCTLST_FORCEHT);
	for (i = 0; i < 100; i++) {
		val = chip->ops->read32(chip->ctx, clk_reg);
		if (val == ~0U)
			return;
		if (val & BCMA_CLKCTLST_HAVEHT)
			break;
		usleep_range(20, 50);
	}

	pwr_reg = CORE_CC_REG(cc->base, pwr_ctl_st);
	for (i = 0; i < PMU_MAX_TRANSITION_DLY / 50; i++) {
		val = chip->ops->read32(chip->ctx, pwr_reg);
		if (val == ~0U)
			return;
		if ((val & req) == req && (val & stat) == stat)
			return;
		if ((val & req) != req)
			chip->ops->write32(chip->ctx, pwr_reg, val | req);
		usleep_range(20, 50);
	}
}

void brcmf_chip_srpwr_release(struct brcmf_chip *pub)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core *cc;
	u32 reg, val;

	if (!pub)
		return;

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	cc = brcmf_chip_get_chipcommon(pub);
	if (!brcmf_chip_has_srpwr(pub, cc))
		return;

	reg = CORE_CC_REG(cc->base, pwr_ctl_st);
	val = chip->ops->read32(chip->ctx, reg);
	if (val != ~0U) {
		val &= ~(CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_REQ_SHIFT);
		chip->ops->write32(chip->ctx, reg, val);
	}

	reg = CORE_CC_REG(cc->base, clk_ctl_st);
	val = chip->ops->read32(chip->ctx, reg);
	if (val != ~0U) {
		val &= ~BCMA_CLKCTLST_FORCEHT;
		chip->ops->write32(chip->ctx, reg, val);
	}
}

static inline void
brcmf_chip_cr4_set_passive(struct brcmf_chip_priv *chip)
{
	int i;
	struct brcmf_core *core;

	brcmf_chip_disable_arm(chip, BCMA_CORE_ARM_CR4);
	brcmf_chip_srpwr_wake(chip);

	/* Disable the cores only and let the firmware enable them.
	 * Releasing reset ourselves breaks BCM4387 in weird ways.
	 */
	for (i = 0; (core = brcmf_chip_get_d11core(&chip->pub, i)); i++)
		brcmf_chip_coredisable(core, D11_BCMA_IOCTL_PHYRESET |
				       D11_BCMA_IOCTL_PHYCLOCKEN,
				       D11_BCMA_IOCTL_PHYCLOCKEN);
}

static bool brcmf_chip_cr4_set_active(struct brcmf_chip_priv *chip, u32 rstvec)
{
	struct brcmf_core *core;

	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_ARM_CR4);
	if (!core)
		return false;

	chip->ops->activate(chip->ctx, &chip->pub, rstvec);

	/* restore ARM */
	brcmf_chip_resetcore(core, ARMCR4_BCMA_IOCTL_CPUHALT, 0, 0);
	if (!brcmf_chip_iscoreup(core)) {
		brcmf_err("ARM CR4 core is down after reset\n");
		return false;
	}

	return true;
}

static inline void
brcmf_chip_ca7_set_passive(struct brcmf_chip_priv *chip)
{
	struct brcmf_core *core;
	int i;

	brcmf_chip_disable_arm(chip, BCMA_CORE_ARM_CA7);
	brcmf_chip_srpwr_wake(chip);

	/* Disable the cores only and let the firmware enable them. */
	for (i = 0; (core = brcmf_chip_get_d11core(&chip->pub, i)); i++)
		brcmf_chip_coredisable(core, D11_BCMA_IOCTL_PHYRESET |
				       D11_BCMA_IOCTL_PHYCLOCKEN,
				       D11_BCMA_IOCTL_PHYCLOCKEN);
}

static bool brcmf_chip_ca7_set_active(struct brcmf_chip_priv *chip, u32 rstvec)
{
	struct brcmf_core *core;

	core = brcmf_chip_get_core(&chip->pub, BCMA_CORE_ARM_CA7);
	if (!core)
		return false;

	chip->ops->activate(chip->ctx, &chip->pub, rstvec);

	/* restore ARM */
	brcmf_chip_resetcore(core, ARMCR4_BCMA_IOCTL_CPUHALT, 0, 0);
	if (!brcmf_chip_iscoreup(core)) {
		brcmf_err("ARM CA7 core is down after reset\n");
		return false;
	}

	return true;
}

void brcmf_chip_set_passive(struct brcmf_chip *pub)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core *arm;

	brcmf_dbg(TRACE, "Enter\n");

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CR4);
	if (arm) {
		brcmf_chip_cr4_set_passive(chip);
		return;
	}
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CA7);
	if (arm) {
		brcmf_chip_ca7_set_passive(chip);
		return;
	}
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CM3);
	if (arm) {
		brcmf_chip_cm3_set_passive(chip);
		return;
	}
}

bool brcmf_chip_set_active(struct brcmf_chip *pub, u32 rstvec)
{
	struct brcmf_chip_priv *chip;
	struct brcmf_core *arm;

	brcmf_dbg(TRACE, "Enter\n");

	chip = container_of(pub, struct brcmf_chip_priv, pub);
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CR4);
	if (arm)
		return brcmf_chip_cr4_set_active(chip, rstvec);
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CA7);
	if (arm)
		return brcmf_chip_ca7_set_active(chip, rstvec);
	arm = brcmf_chip_get_core(pub, BCMA_CORE_ARM_CM3);
	if (arm)
		return brcmf_chip_cm3_set_active(chip);

	return false;
}

bool brcmf_chip_sr_capable(struct brcmf_chip *pub)
{
	u32 base, addr, reg, pmu_cc3_mask = ~0;
	struct brcmf_chip_priv *chip;
	struct brcmf_core *pmu = brcmf_chip_get_pmu(pub);
	struct brcmf_core *cc;

	brcmf_dbg(TRACE, "Enter\n");

	/* old chips with PMU version less than 17 don't support save restore */
	if (pub->pmurev < 17)
		return false;

	cc = brcmf_chip_get_chipcommon(pub);
	if (!cc || !pmu)
		return false;

	base = cc->base;
	chip = container_of(pub, struct brcmf_chip_priv, pub);

	switch (pub->chip) {
	case BRCM_CC_4354_CHIP_ID:
	case BRCM_CC_4356_CHIP_ID:
	case BRCM_CC_4345_CHIP_ID:
	case BRCM_CC_43454_CHIP_ID:
		/* explicitly check SR engine enable bit */
		pmu_cc3_mask = BIT(2);
		fallthrough;
	case BRCM_CC_43241_CHIP_ID:
	case BRCM_CC_4335_CHIP_ID:
	case BRCM_CC_4339_CHIP_ID:
		/* read PMU chipcontrol register 3 */
		addr = CORE_CC_REG(pmu->base, chipcontrol_addr);
		chip->ops->write32(chip->ctx, addr, 3);
		addr = CORE_CC_REG(pmu->base, chipcontrol_data);
		reg = chip->ops->read32(chip->ctx, addr);
		return (reg & pmu_cc3_mask) != 0;
	case BRCM_CC_43430_CHIP_ID:
	case CY_CC_43439_CHIP_ID:
		addr = CORE_CC_REG(base, sr_control1);
		reg = chip->ops->read32(chip->ctx, addr);
		return reg != 0;
	case BRCM_CC_4355_CHIP_ID:
	case CY_CC_4373_CHIP_ID:
		/* explicitly check SR engine enable bit */
		addr = CORE_CC_REG(base, sr_control0);
		reg = chip->ops->read32(chip->ctx, addr);
		return (reg & CC_SR_CTL0_ENABLE_MASK) != 0;
	case BRCM_CC_4359_CHIP_ID:
	case BRCM_CC_43751_CHIP_ID:
	case BRCM_CC_43752_CHIP_ID:
	case CY_CC_43012_CHIP_ID:
		addr = CORE_CC_REG(pmu->base, retention_ctl);
		reg = chip->ops->read32(chip->ctx, addr);
		return (reg & (PMU_RCTL_MACPHY_DISABLE_MASK |
			       PMU_RCTL_LOGIC_DISABLE_MASK)) == 0;
	default:
		addr = CORE_CC_REG(pmu->base, pmucapabilities_ext);
		reg = chip->ops->read32(chip->ctx, addr);
		if ((reg & PCAPEXT_SR_SUPPORTED_MASK) == 0)
			return false;

		addr = CORE_CC_REG(pmu->base, retention_ctl);
		reg = chip->ops->read32(chip->ctx, addr);
		return (reg & (PMU_RCTL_MACPHY_DISABLE_MASK |
			       PMU_RCTL_LOGIC_DISABLE_MASK)) == 0;
	}
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && \
	!defined(MODULE)
#include <kunit/test.h>

#define BRCMF_CHIP_KUNIT_EROM_BASE	0x1810f000
#define BRCMF_CHIP_KUNIT_CC_BASE	0x18000000
#define BRCMF_CHIP_KUNIT_CC_WRAP	0x18100000
#define BRCMF_CHIP_KUNIT_CA7_BASE	0x18002000
#define BRCMF_CHIP_KUNIT_CA7_WRAP	0x18102000
#define BRCMF_CHIP_KUNIT_SYSMEM_BASE	0x18003000
#define BRCMF_CHIP_KUNIT_SYSMEM_WRAP	0x18103000
#define BRCMF_CHIP_KUNIT_CR4_BASE	0x18004000
#define BRCMF_CHIP_KUNIT_CR4_WRAP	0x18104000
#define BRCMF_CHIP_KUNIT_PMU_BASE	0x18012000
#define BRCMF_CHIP_KUNIT_GCI_BASE	0x18013000
#define BRCMF_CHIP_KUNIT_D11_0_BASE	0x18031000
#define BRCMF_CHIP_KUNIT_D11_0_WRAP	0x18131000
#define BRCMF_CHIP_KUNIT_D11_1_BASE	0x18032000
#define BRCMF_CHIP_KUNIT_D11_1_WRAP	0x18132000

struct brcmf_chip_kunit_ctx {
	u32 chipid;
	u32 eromptr;
	u32 erom[48];
	unsigned int erom_len;
	u32 erom_fill;
	unsigned int erom_reads;
	bool erom_oob_read;
	u32 cc_caps;
	u32 cc_caps_ext;
	u32 pmucaps;
	u32 clk_ctl_st;
	u32 pwr_ctl_st;
	bool srpwr_touched;
	bool srpwr_drop_once;
	bool srpwr_seen_after_arm_halt;
	bool d11_disabled_while_gated;
	unsigned int srpwr_writes;
	u32 d11_ioctl[2];
	u32 d11_reset_ctl[2];
	u32 ca7_ioctl;
	u32 ca7_reset_ctl;
	bool ca7_reset_stuck;
	u32 cr4_ioctl;
	u32 cr4_reset_ctl;
	bool cr4_reset_stuck;
	u32 cr4_cap;
	u32 cr4_bankinfo;
	bool sysmem_down;
	u32 sysmem_coreinfo;
	u32 sysmem_bankinfo;
	unsigned int bankidx_writes;
	u32 written_bankidx[8];
};

static void brcmf_chip_kunit_emit_core(struct brcmf_chip_kunit_ctx *ctx,
				       u16 id, u8 rev, u32 base, u32 wrap)
{
	ctx->erom[ctx->erom_len++] = DMP_DESC_COMPONENT |
				     ((u32)id << DMP_COMP_PARTNUM_S);
	ctx->erom[ctx->erom_len++] = DMP_DESC_COMPONENT |
				     ((u32)rev << DMP_COMP_REVISION_S) |
				     (1U << DMP_COMP_NUM_SWRAP_S);
	ctx->erom[ctx->erom_len++] = DMP_DESC_ADDRESS |
				     (DMP_SLAVE_TYPE_SLAVE << DMP_SLAVE_TYPE_S) |
				     (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
				     (base & DMP_SLAVE_ADDR_BASE);
	ctx->erom[ctx->erom_len++] = DMP_DESC_ADDRESS |
				     (DMP_SLAVE_TYPE_SWRAP << DMP_SLAVE_TYPE_S) |
				     (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
				     (wrap & DMP_SLAVE_ADDR_BASE);
}

static u32 brcmf_chip_kunit_read32(void *data, u32 addr)
{
	struct brcmf_chip_kunit_ctx *ctx = data;

	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, chipid))
		return ctx->chipid;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, capabilities))
		return ctx->cc_caps;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, capabilities_ext))
		return ctx->cc_caps_ext;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, pmucapabilities) ||
	    addr == CORE_CC_REG(BRCMF_CHIP_KUNIT_PMU_BASE, pmucapabilities))
		return ctx->pmucaps;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, eromptr))
		return ctx->eromptr;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, clk_ctl_st))
		return ctx->clk_ctl_st;
	if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, pwr_ctl_st)) {
		ctx->srpwr_touched = true;
		return ctx->pwr_ctl_st;
	}

	if (ctx->eromptr && ctx->eromptr != ~0U &&
	    ctx->eromptr <= U32_MAX - BRCMF_CHIP_EROM_MAX_SIZE &&
	    addr >= ctx->eromptr) {
		if (addr >= ctx->eromptr + BRCMF_CHIP_EROM_MAX_SIZE) {
			ctx->erom_oob_read = true;
			return 0;
		}
		ctx->erom_reads++;
		return ((addr - ctx->eromptr) / 4) < ctx->erom_len ?
			ctx->erom[(addr - ctx->eromptr) / 4] : ctx->erom_fill;
	}

	if (addr == BRCMF_CHIP_KUNIT_CA7_WRAP + BCMA_IOCTL)
		return ctx->ca7_ioctl;
	if (addr == BRCMF_CHIP_KUNIT_CA7_WRAP + BCMA_RESET_CTL)
		return ctx->ca7_reset_stuck ? BCMA_RESET_CTL_RESET :
			ctx->ca7_reset_ctl;
	if (addr == BRCMF_CHIP_KUNIT_CR4_WRAP + BCMA_IOCTL)
		return ctx->cr4_ioctl;
	if (addr == BRCMF_CHIP_KUNIT_CR4_WRAP + BCMA_RESET_CTL)
		return ctx->cr4_reset_stuck ? BCMA_RESET_CTL_RESET :
			ctx->cr4_reset_ctl;
	if (addr == BRCMF_CHIP_KUNIT_CR4_BASE + ARMCR4_CAP)
		return ctx->cr4_cap;
	if (addr == BRCMF_CHIP_KUNIT_CR4_BASE + ARMCR4_BANKINFO)
		return ctx->cr4_bankinfo;
	if (addr == BRCMF_CHIP_KUNIT_SYSMEM_WRAP + BCMA_IOCTL)
		return ctx->sysmem_down ? 0 : BCMA_IOCTL_CLK;
	if (addr == BRCMF_CHIP_KUNIT_SYSMEM_WRAP + BCMA_RESET_CTL)
		return ctx->sysmem_down ? BCMA_RESET_CTL_RESET : 0;
	if (addr == BRCMF_CHIP_KUNIT_SYSMEM_BASE + SYSMEMREGOFFS(coreinfo))
		return ctx->sysmem_coreinfo;
	if (addr == BRCMF_CHIP_KUNIT_SYSMEM_BASE + SYSMEMREGOFFS(bankinfo))
		return ctx->sysmem_bankinfo;
	if (addr == BRCMF_CHIP_KUNIT_D11_0_WRAP + BCMA_IOCTL)
		return ctx->d11_ioctl[0];
	if (addr == BRCMF_CHIP_KUNIT_D11_0_WRAP + BCMA_RESET_CTL)
		return ctx->d11_reset_ctl[0];
	if (addr == BRCMF_CHIP_KUNIT_D11_1_WRAP + BCMA_IOCTL)
		return ctx->d11_ioctl[1];
	if (addr == BRCMF_CHIP_KUNIT_D11_1_WRAP + BCMA_RESET_CTL)
		return ctx->d11_reset_ctl[1];

	return 0;
}

static void brcmf_chip_kunit_write32(void *data, u32 addr, u32 val)
{
	struct brcmf_chip_kunit_ctx *ctx = data;

	if (addr == BRCMF_CHIP_KUNIT_CA7_WRAP + BCMA_IOCTL) {
		ctx->ca7_ioctl = val;
	} else if (addr == BRCMF_CHIP_KUNIT_CA7_WRAP + BCMA_RESET_CTL) {
		if (!ctx->ca7_reset_stuck)
			ctx->ca7_reset_ctl = val;
	} else if (addr == BRCMF_CHIP_KUNIT_CR4_WRAP + BCMA_IOCTL) {
		ctx->cr4_ioctl = val;
	} else if (addr == BRCMF_CHIP_KUNIT_CR4_WRAP + BCMA_RESET_CTL) {
		if (!ctx->cr4_reset_stuck)
			ctx->cr4_reset_ctl = val;
	} else if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, clk_ctl_st)) {
		ctx->clk_ctl_st = val;
		if (val & BCMA_CLKCTLST_FORCEHT)
			ctx->clk_ctl_st |= BCMA_CLKCTLST_HAVEHT;
	} else if (addr == CORE_CC_REG(SI_ENUM_BASE_DEFAULT, pwr_ctl_st)) {
		u32 req = (val >> CC_SRPWR_REQ_SHIFT) & CC_SRPWR_DMN_ALL_MASK;

		ctx->srpwr_touched = true;
		ctx->srpwr_writes++;
		if ((ctx->cr4_ioctl & ARMCR4_BCMA_IOCTL_CPUHALT) ||
		    (ctx->ca7_ioctl & ARMCR4_BCMA_IOCTL_CPUHALT))
			ctx->srpwr_seen_after_arm_halt = true;
		if (ctx->srpwr_drop_once && req == CC_SRPWR_DMN_ALL_MASK) {
			/* Simulate a transient clear on the first request. */
			ctx->srpwr_drop_once = false;
			ctx->pwr_ctl_st = 0x00131100;
		} else {
			ctx->pwr_ctl_st = (val & (CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_REQ_SHIFT)) |
					  ((0x13U | req) << CC_SRPWR_STAT_SHIFT);
		}
	} else if (addr == BRCMF_CHIP_KUNIT_D11_0_WRAP + BCMA_IOCTL) {
		ctx->d11_ioctl[0] = val;
	} else if (addr == BRCMF_CHIP_KUNIT_D11_0_WRAP + BCMA_RESET_CTL) {
		if (((ctx->pwr_ctl_st >> CC_SRPWR_STAT_SHIFT) & CC_SRPWR_DMN_ALL_MASK) !=
		    CC_SRPWR_DMN_ALL_MASK)
			ctx->d11_disabled_while_gated = true;
		ctx->d11_reset_ctl[0] = val;
	} else if (addr == BRCMF_CHIP_KUNIT_D11_1_WRAP + BCMA_IOCTL) {
		ctx->d11_ioctl[1] = val;
	} else if (addr == BRCMF_CHIP_KUNIT_D11_1_WRAP + BCMA_RESET_CTL) {
		if (((ctx->pwr_ctl_st >> CC_SRPWR_STAT_SHIFT) & CC_SRPWR_DMN_ALL_MASK) !=
		    CC_SRPWR_DMN_ALL_MASK)
			ctx->d11_disabled_while_gated = true;
		ctx->d11_reset_ctl[1] = val;
	} else if (addr == BRCMF_CHIP_KUNIT_SYSMEM_BASE + SYSMEMREGOFFS(bankidx)) {
		if (ctx->bankidx_writes < ARRAY_SIZE(ctx->written_bankidx))
			ctx->written_bankidx[ctx->bankidx_writes] = val;
		ctx->bankidx_writes++;
	}
}

static int brcmf_chip_kunit_prepare(void *data)
{
	return 0;
}

static void brcmf_chip_kunit_activate(void *data, struct brcmf_chip *chip,
				      u32 rstvec)
{
}

static const struct brcmf_buscore_ops brcmf_chip_kunit_ops = {
	.read32 = brcmf_chip_kunit_read32,
	.write32 = brcmf_chip_kunit_write32,
	.prepare = brcmf_chip_kunit_prepare,
	.activate = brcmf_chip_kunit_activate,
};

static u32 brcmf_chip_kunit_axi_chipid(void)
{
	return BRCM_CC_4378_CHIP_ID | (3U << CID_REV_SHIFT) |
	       (SOCI_AI << CID_TYPE_SHIFT);
}

static void brcmf_chip_erom_bounds_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip *chip;

	/* Zero EROM pointer must fail with -EFAULT without scanning. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = 0;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EFAULT);
	KUNIT_EXPECT_EQ(test, ctx.erom_reads, 0U);

	/* All-ones EROM pointer must fail with -EFAULT without scanning. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = ~0U;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EFAULT);
	KUNIT_EXPECT_EQ(test, ctx.erom_reads, 0U);

	/* Wrapping EROM pointer must fail with -EFAULT without scanning. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = U32_MAX - 0x7ff;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EFAULT);
	KUNIT_EXPECT_EQ(test, ctx.erom_reads, 0U);

	/* Unterminated EROM must terminate at 4 KiB and return -EFAULT. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.erom_fill = 0;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EFAULT);
	KUNIT_EXPECT_FALSE(test, ctx.erom_oob_read);
	KUNIT_EXPECT_EQ(test, ctx.erom_reads, BRCMF_CHIP_EROM_MAX_SIZE / 4U);

	/* Unterminated component inside get_regaddr must stop at 4 KiB with -EFAULT. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   ((u32)BCMA_CORE_CHIPCOMMON << DMP_COMP_PARTNUM_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   (1U << DMP_COMP_NUM_SWRAP_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_ADDRESS |
				   (DMP_SLAVE_TYPE_SLAVE << DMP_SLAVE_TYPE_S) |
				   (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
				   BRCMF_CHIP_KUNIT_CC_BASE;
	ctx.erom_fill = DMP_DESC_EMPTY;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EFAULT);
	KUNIT_EXPECT_FALSE(test, ctx.erom_oob_read);
	/* get_regaddr() rewinds and re-reads the first address descriptor once. */
	KUNIT_EXPECT_EQ(test, ctx.erom_reads, BRCMF_CHIP_EROM_MAX_SIZE / 4U + 1U);
}

static void brcmf_chip_missing_chipcommon_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx = {};
	struct brcmf_chip_priv empty_ci = {};
	struct brcmf_chip *chip;

	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 12,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -ENODEV);

	INIT_LIST_HEAD(&empty_ci.cores);
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_chipcommon(&empty_ci.pub), NULL);
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_pmu(&empty_ci.pub), NULL);
}

static void brcmf_chip_sysmem_bankidx_bounds_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip *chip;

	/* rev >= 12 with nrb + nb > 256 must be rejected without writing bankidx. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 12,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;
	ctx.sysmem_coreinfo = (200U << SYSMEM_SRCI_NEW_ROMNB_SHIFT) |
			      (57U << SYSMEM_SRCI_NEW_SRNB_SHIFT);
	ctx.sysmem_bankinfo = 7; /* 64 KiB per bank */

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx.bankidx_writes, 0U);

	/* Exact boundary nrb=254, nb=2 (indices 254 and 255) succeeds cleanly. */
	ctx.bankidx_writes = 0;
	ctx.sysmem_coreinfo = (254U << SYSMEM_SRCI_NEW_ROMNB_SHIFT) |
			      (2U << SYSMEM_SRCI_NEW_SRNB_SHIFT);
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, chip->ramsize, 2U * 8U * SOCRAM_BANKINFO_SZBASE);
	KUNIT_ASSERT_EQ(test, ctx.bankidx_writes, 2U);
	KUNIT_EXPECT_EQ(test, ctx.written_bankidx[0], 254U);
	KUNIT_EXPECT_EQ(test, ctx.written_bankidx[1], 255U);
	brcmf_chip_detach(chip);
}

static void brcmf_chip_kunit_emit_aob_core(struct brcmf_chip_kunit_ctx *ctx,
					   u16 id, u8 rev, u32 base)
{
	ctx->erom[ctx->erom_len++] = DMP_DESC_COMPONENT |
				     ((u32)id << DMP_COMP_PARTNUM_S);
	ctx->erom[ctx->erom_len++] = DMP_DESC_COMPONENT |
				     ((u32)rev << DMP_COMP_REVISION_S);
	if (base)
		ctx->erom[ctx->erom_len++] = DMP_DESC_ADDRESS |
					     (DMP_SLAVE_TYPE_SLAVE << DMP_SLAVE_TYPE_S) |
					     (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
					     (base & DMP_SLAVE_ADDR_BASE);
}

static void brcmf_chip_erom_base_wrap_and_aob_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip *chip;
	struct brcmf_core *pmu, *gci;

	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.cc_caps = CC_CAP_PMU;
	ctx.cc_caps_ext = BCMA_CC_CAP_EXT_AOB_PRESENT;
	ctx.pmucaps = 38;
	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_NEW_SRNB_SHIFT;
	ctx.sysmem_bankinfo = 7;

	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	/* Wrapped core missing its wrapper before next component must be skipped. */
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   ((u32)BCMA_CORE_80211 << DMP_COMP_PARTNUM_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   (1U << DMP_COMP_NUM_SWRAP_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_ADDRESS |
				   (DMP_SLAVE_TYPE_SLAVE << DMP_SLAVE_TYPE_S) |
				   (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
				   0x18005000;
	/* Core missing its slave base (wrapper only) must also be skipped. */
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   ((u32)BCMA_CORE_PCIE2 << DMP_COMP_PARTNUM_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_COMPONENT |
				   (1U << DMP_COMP_NUM_SWRAP_S);
	ctx.erom[ctx.erom_len++] = DMP_DESC_ADDRESS |
				   (DMP_SLAVE_TYPE_SWRAP << DMP_SLAVE_TYPE_S) |
				   (DMP_SLAVE_SIZE_4K << DMP_SLAVE_SIZE_TYPE_S) |
				   0x18106000;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 12,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	/* Trailing wrapperless AOB GCI and PMU right before EOT must be kept. */
	brcmf_chip_kunit_emit_aob_core(&ctx, BCMA_CORE_GCI, 1,
				       BRCMF_CHIP_KUNIT_GCI_BASE);
	brcmf_chip_kunit_emit_aob_core(&ctx, BCMA_CORE_PMU, 38,
				       BRCMF_CHIP_KUNIT_PMU_BASE);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_core(chip, BCMA_CORE_80211), NULL);
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_core(chip, BCMA_CORE_PCIE2), NULL);

	gci = brcmf_chip_get_core(chip, BCMA_CORE_GCI);
	KUNIT_ASSERT_NOT_NULL(test, gci);
	KUNIT_EXPECT_EQ(test, gci->base, (u32)BRCMF_CHIP_KUNIT_GCI_BASE);

	pmu = brcmf_chip_get_core(chip, BCMA_CORE_PMU);
	KUNIT_ASSERT_NOT_NULL(test, pmu);
	KUNIT_EXPECT_EQ(test, pmu->base, (u32)BRCMF_CHIP_KUNIT_PMU_BASE);
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_pmu(chip), pmu);
	KUNIT_EXPECT_EQ(test, chip->pmurev, 38U);
	brcmf_chip_detach(chip);

	/* Trailing wrapperless AOB PMU without a slave address must not be added. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_NEW_SRNB_SHIFT;
	ctx.sysmem_bankinfo = 7;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 12,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	brcmf_chip_kunit_emit_aob_core(&ctx, BCMA_CORE_PMU, 38, 0);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_PTR_EQ(test, brcmf_chip_get_core(chip, BCMA_CORE_PMU), NULL);
	brcmf_chip_detach(chip);
}

static void brcmf_chip_arm_set_active_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip_priv empty_ci = {};
	struct brcmf_chip *chip;

	/* Missing ARM cores must return false safely. */
	INIT_LIST_HEAD(&empty_ci.cores);
	empty_ci.ops = &brcmf_chip_kunit_ops;
	KUNIT_EXPECT_FALSE(test, brcmf_chip_ca7_set_active(&empty_ci, 0));
	KUNIT_EXPECT_FALSE(test, brcmf_chip_cr4_set_active(&empty_ci, 0));

	/* CA7 wake succeeds when reset clears, fails when stuck in reset. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_NEW_SRNB_SHIFT;
	ctx.sysmem_bankinfo = 7;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 12,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_TRUE(test, brcmf_chip_set_active(chip, 0));
	ctx.ca7_reset_stuck = true;
	KUNIT_EXPECT_FALSE(test, brcmf_chip_set_active(chip, 0));
	brcmf_chip_detach(chip);

	/* CR4 wake succeeds when reset clears, fails when stuck in reset. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = BRCM_CC_4377_CHIP_ID | (SOCI_AI << CID_TYPE_SHIFT);
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.cr4_cap = 1;
	ctx.cr4_bankinfo = 7;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CR4, 1,
				   BRCMF_CHIP_KUNIT_CR4_BASE,
				   BRCMF_CHIP_KUNIT_CR4_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_TRUE(test, brcmf_chip_set_active(chip, 0));
	ctx.cr4_reset_stuck = true;
	KUNIT_EXPECT_FALSE(test, brcmf_chip_set_active(chip, 0));
	brcmf_chip_detach(chip);
}

static void brcmf_chip_null_ops_and_link_drop_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip *chip;

	/* NULL ops must fail cleanly with -EINVAL without dereferencing ops. */
	chip = brcmf_chip_attach(&ctx, 0, NULL);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EINVAL);

	/* 0xFFFFFFFF chipcommon/PMU capability reads must fail with -EIO. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_SRNB_SHIFT;
	ctx.sysmem_bankinfo = 7;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 10,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	ctx.cc_caps = ~0U;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EIO);

	ctx.cc_caps = 0;
	ctx.cc_caps_ext = ~0U;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EIO);

	ctx.cc_caps = CC_CAP_PMU;
	ctx.cc_caps_ext = 0;
	ctx.pmucaps = ~0U;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -EIO);

	/* SYSMEM stuck down, ~0U coreinfo (rev < 12), or ~0U bankinfo must fail. */
	ctx.cc_caps = 0;
	ctx.pmucaps = 0;
	ctx.sysmem_down = true;
	ctx.bankidx_writes = 0;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx.bankidx_writes, 0U);

	ctx.sysmem_down = false;
	ctx.sysmem_coreinfo = ~0U;
	ctx.bankidx_writes = 0;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -ENOMEM);
	KUNIT_EXPECT_EQ(test, ctx.bankidx_writes, 0U);

	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_SRNB_SHIFT;
	ctx.sysmem_bankinfo = ~0U;
	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_EXPECT_TRUE(test, IS_ERR(chip));
	KUNIT_EXPECT_EQ(test, PTR_ERR(chip), -ENOMEM);
}

static void brcmf_chip_srpwr_passive_test(struct kunit *test)
{
	struct brcmf_chip_kunit_ctx ctx;
	struct brcmf_chip *chip;

	/*
	 * BCM4378 (CR4, CC rev 67) with D11 domains power-gated (0x00130000):
	 * brcmf_chip_set_passive() must halt ARM CR4 first, force HT clock,
	 * wake all srpwr domains (re-asserting if cleared once), and only
	 * then disable D11 cores.
	 */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = brcmf_chip_kunit_axi_chipid();
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.cr4_cap = 1;
	ctx.cr4_bankinfo = 7;
	ctx.clk_ctl_st = 0x00050040;
	ctx.pwr_ctl_st = 0x00130000;
	ctx.srpwr_drop_once = true;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 67,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CR4, 16,
				   BRCMF_CHIP_KUNIT_CR4_BASE,
				   BRCMF_CHIP_KUNIT_CR4_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_80211, 84,
				   BRCMF_CHIP_KUNIT_D11_0_BASE,
				   BRCMF_CHIP_KUNIT_D11_0_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_80211, 84,
				   BRCMF_CHIP_KUNIT_D11_1_BASE,
				   BRCMF_CHIP_KUNIT_D11_1_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_TRUE(test, ctx.srpwr_seen_after_arm_halt);
	KUNIT_EXPECT_FALSE(test, ctx.d11_disabled_while_gated);
	KUNIT_EXPECT_GE(test, ctx.srpwr_writes, 2U);
	KUNIT_EXPECT_EQ(test, ctx.pwr_ctl_st, 0x001f1f00U);
	KUNIT_EXPECT_TRUE(test, !!(ctx.clk_ctl_st & BCMA_CLKCTLST_FORCEHT));
	KUNIT_EXPECT_EQ(test, ctx.d11_reset_ctl[0], BCMA_RESET_CTL_RESET);
	KUNIT_EXPECT_EQ(test, ctx.d11_reset_ctl[1], BCMA_RESET_CTL_RESET);

	brcmf_chip_srpwr_release(chip);
	KUNIT_EXPECT_EQ(test,
			ctx.pwr_ctl_st & (CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_REQ_SHIFT),
			0U);
	KUNIT_EXPECT_FALSE(test, !!(ctx.clk_ctl_st & BCMA_CLKCTLST_FORCEHT));
	brcmf_chip_detach(chip);

	/* BCM4388 (CA7, CC rev 67) follows the same srpwr wake path. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = BRCM_CC_4388_CHIP_ID | (SOCI_AI << CID_TYPE_SHIFT);
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.sysmem_coreinfo = 1U << SYSMEM_SRCI_SRNB_SHIFT;
	ctx.sysmem_bankinfo = 7;
	ctx.clk_ctl_st = 0x00050040;
	ctx.pwr_ctl_st = 0x00130000;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 67,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CA7, 1,
				   BRCMF_CHIP_KUNIT_CA7_BASE,
				   BRCMF_CHIP_KUNIT_CA7_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_SYS_MEM, 10,
				   BRCMF_CHIP_KUNIT_SYSMEM_BASE,
				   BRCMF_CHIP_KUNIT_SYSMEM_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_80211, 84,
				   BRCMF_CHIP_KUNIT_D11_0_BASE,
				   BRCMF_CHIP_KUNIT_D11_0_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	KUNIT_EXPECT_TRUE(test, ctx.srpwr_seen_after_arm_halt);
	KUNIT_EXPECT_FALSE(test, ctx.d11_disabled_while_gated);
	KUNIT_EXPECT_EQ(test, ctx.pwr_ctl_st, 0x001f1f00U);
	brcmf_chip_srpwr_release(chip);
	KUNIT_EXPECT_EQ(test,
			ctx.pwr_ctl_st & (CC_SRPWR_DMN_ALL_MASK << CC_SRPWR_REQ_SHIFT),
			0U);
	brcmf_chip_detach(chip);

	/* Older chips (BCM4377, CC rev 54) must not touch pwr_ctl_st. */
	memset(&ctx, 0, sizeof(ctx));
	ctx.chipid = BRCM_CC_4377_CHIP_ID | (SOCI_AI << CID_TYPE_SHIFT);
	ctx.eromptr = BRCMF_CHIP_KUNIT_EROM_BASE;
	ctx.cr4_cap = 1;
	ctx.cr4_bankinfo = 7;
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_CHIPCOMMON, 54,
				   BRCMF_CHIP_KUNIT_CC_BASE,
				   BRCMF_CHIP_KUNIT_CC_WRAP);
	brcmf_chip_kunit_emit_core(&ctx, BCMA_CORE_ARM_CR4, 1,
				   BRCMF_CHIP_KUNIT_CR4_BASE,
				   BRCMF_CHIP_KUNIT_CR4_WRAP);
	ctx.erom[ctx.erom_len++] = DMP_DESC_EOT;

	chip = brcmf_chip_attach(&ctx, 0, &brcmf_chip_kunit_ops);
	KUNIT_ASSERT_FALSE(test, IS_ERR(chip));
	brcmf_chip_srpwr_release(chip);
	KUNIT_EXPECT_FALSE(test, ctx.srpwr_touched);
	brcmf_chip_detach(chip);
}

static struct kunit_case brcmf_chip_kunit_cases[] = {
	KUNIT_CASE(brcmf_chip_erom_bounds_test),
	KUNIT_CASE(brcmf_chip_missing_chipcommon_test),
	KUNIT_CASE(brcmf_chip_sysmem_bankidx_bounds_test),
	KUNIT_CASE(brcmf_chip_erom_base_wrap_and_aob_test),
	KUNIT_CASE(brcmf_chip_arm_set_active_test),
	KUNIT_CASE(brcmf_chip_null_ops_and_link_drop_test),
	KUNIT_CASE(brcmf_chip_srpwr_passive_test),
	{}
};

static struct kunit_suite brcmf_chip_kunit_suite = {
	.name = "brcmfmac-chip",
	.test_cases = brcmf_chip_kunit_cases,
};

kunit_test_suite(brcmf_chip_kunit_suite);
#endif /* IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !MODULE */
