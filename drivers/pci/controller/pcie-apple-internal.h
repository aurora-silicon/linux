/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Shared by the files of the pcie-apple module only: nothing here is exported.
 *
 * Copyright (C) 2021 Alyssa Rosenzweig <alyssa@rosenzweig.io>
 * Copyright (C) 2021 Google LLC
 * Copyright (C) 2021 Corellium LLC
 * Copyright (C) 2021 Mark Kettenis <kettenis@openbsd.org>
 */
#ifndef __PCIE_APPLE_INTERNAL_H
#define __PCIE_APPLE_INTERNAL_H

#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/io.h>
#include <linux/irqdomain.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mfd/macsmc.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/pci.h>
#include <linux/pci-ecam.h>
#include <linux/pm_domain.h>
#include <linux/soc/apple/dart-sleep.h>
#include <linux/soc/apple/sleep.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

/* T8103 (original M1) and related SoCs */
#define CORE_RC_PHYIF_CTL		0x00024
#define   CORE_RC_PHYIF_CTL_RUN		BIT(0)
#define CORE_RC_PHYIF_STAT		0x00028
#define   CORE_RC_PHYIF_STAT_REFCLK	BIT(4)
#define CORE_RC_CTL			0x00050
#define   CORE_RC_CTL_RUN		BIT(0)
#define CORE_RC_STAT			0x00058
#define   CORE_RC_STAT_READY		BIT(0)
#define CORE_FABRIC_STAT		0x04000
#define   CORE_FABRIC_STAT_MASK		0x001F001F

#define CORE_PHY_DEFAULT_BASE(port)	(0x84000 + 0x4000 * (port))

#define PHY_LANE_CFG			0x00000
#define   PHY_LANE_CFG_REFCLK0REQ	BIT(0)
#define   PHY_LANE_CFG_REFCLK1REQ	BIT(1)
#define   PHY_LANE_CFG_REFCLK0ACK	BIT(2)
#define   PHY_LANE_CFG_REFCLK1ACK	BIT(3)
#define   PHY_LANE_CFG_REFBUF_OFF	BIT(4)
#define   PHY_LANE_CFG_REFCLKEN		(BIT(9) | BIT(10))
#define   PHY_LANE_CFG_REFCLKCGEN	(BIT(30) | BIT(31))
/* Bit 31 of the pair: the only one a trace of macOS shows cleared, after PERST# is asserted */
#define   PHY_LANE_CFG_REFCLKCGEN_B31	BIT(31)
#define PHY_LANE_CTL			0x00004
#define   PHY_LANE_CTL_CFGACC		BIT(15)

#define PORT_LTSSMCTL			0x00080
#define   PORT_LTSSMCTL_START		BIT(0)
/* T6050: a trace of macOS shows 0x11 written here to send PME_Turn_Off */
#define PORT_PME_TURN_OFF		0x00088
/* Reads back 0 within a few reads of the write (the trace reads 0x1, then 0x10) */
#define   PORT_PME_TURN_OFF_SEND	BIT(0)
/* Written with bit 0 and still set afterwards; meaning not known */
#define   PORT_PME_TURN_OFF_BIT4	BIT(4)
/*
 * T6050 PCIe-C, the root port of a USB4 router's PCIe tunnel: macOS sends PME_Turn_Off
 * through this register of the port, with the same two bits, waits for the send bit to
 * clear and reads the link in L2 before it stops the link. It writes nothing at
 * PORT_PME_TURN_OFF on that port. The port's tunnel control words sit elsewhere on this
 * block as well (PORT_T6050_TUNCTRL).
 */
#define PORT_T6050_PCIEC_PME_TURN_OFF	0x0008c
/*
 * Legacy (T8103/T8112/T6000) conventional APCIe ports send PME_Turn_Off at
 * +0x8c (+0x88 reads and writes as zero on T8103): writing 0x11 clears bit 4
 * and triggers bit 0, then hardware clears bit 0 and sets bit 4 on PME_TO_Ack
 * while the LTSSM transitions L1 -> L123_SEND_EIDLE -> L2_IDLE (PORT_LINKSTS_L2).
 */
#define PORT_T8103_PME_TURN_OFF		0x0008c
#define PORT_INTSTAT			0x00100
#define   PORT_INT_TUNNEL_ERR		31
#define   PORT_INT_CPL_TIMEOUT		23
#define   PORT_INT_RID2SID_MAPERR	22
#define   PORT_INT_CPL_ABORT		21
#define   PORT_INT_MSI_BAD_DATA		19
#define   PORT_INT_MSI_ERR		18
#define   PORT_INT_REQADDR_GT32		17
#define   PORT_INT_AF_TIMEOUT		15
#define   PORT_INT_LINK_DOWN		14
#define   PORT_INT_LINK_UP		12
#define   PORT_INT_LINK_BWMGMT		11
/*
 * The root port received a PME message (it sets its Root Status PME bit too).
 * The root port does not raise its own MSI for a PME (measured on T8132).
 */
#define   PORT_INT_PME			8
#define   PORT_INT_AER_MASK		(15 << 4)
#define   PORT_INT_PORT_ERR		4
#define   PORT_INT_INTx(i)		i
#define   PORT_INT_INTx_MASK		15
#define PORT_INTMSK			0x00104
#define PORT_INTMSKSET			0x00108
#define PORT_INTMSKCLR			0x0010c
#define PORT_MSICFG			0x00124
#define   PORT_MSICFG_EN		BIT(0)
#define   PORT_MSICFG_L2MSINUM_SHIFT	4
#define PORT_MSIBASE			0x00128
#define   PORT_MSIBASE_1_SHIFT		16
#define PORT_MSIADDR			0x00168
#define PORT_LINKSTS			0x00208
#define   PORT_LINKSTS_UP		BIT(0)
#define   PORT_LINKSTS_BUSY		BIT(2)
/* In traces of macOS: 0x9b00134d for a port that reached L2, 0x9b001001 for one that did not */
#define   PORT_LINKSTS_L2		BIT(6)
#define PORT_LINKCMDSTS			0x00210
#define PORT_OUTS_NPREQS		0x00284
#define   PORT_OUTS_NPREQS_REQ		BIT(24)
#define   PORT_OUTS_NPREQS_CPL		BIT(16)
#define PORT_RXWR_FIFO			0x00288
#define   PORT_RXWR_FIFO_HDR		GENMASK(15, 10)
#define   PORT_RXWR_FIFO_DATA		GENMASK(9, 0)
#define PORT_RXRD_FIFO			0x0028C
#define   PORT_RXRD_FIFO_REQ		GENMASK(6, 0)
#define PORT_OUTS_CPLS			0x00290
#define   PORT_OUTS_CPLS_SHRD		GENMASK(14, 8)
#define   PORT_OUTS_CPLS_WAIT		GENMASK(6, 0)
#define PORT_APPCLK			0x00800
#define   PORT_APPCLK_EN		BIT(0)
#define   PORT_APPCLK_CGDIS		BIT(8)
#define PORT_STATUS			0x00804
#define   PORT_STATUS_READY		BIT(0)
#define PORT_REFCLK			0x00810
#define   PORT_REFCLK_EN		BIT(0)
#define   PORT_REFCLK_CGDIS		BIT(8)
#define PORT_PERST			0x00814
#define   PORT_PERST_OFF		BIT(0)
#define PORT_RID2SID			0x00828
#define   PORT_RID2SID_VALID		BIT(31)
#define   PORT_RID2SID_SID_SHIFT	16
#define   PORT_RID2SID_BUS_SHIFT	8
#define   PORT_RID2SID_DEV_SHIFT	3
#define   PORT_RID2SID_FUNC_SHIFT	0
#define PORT_OUTS_PREQS_HDR		0x00980
#define   PORT_OUTS_PREQS_HDR_MASK	GENMASK(9, 0)
#define PORT_OUTS_PREQS_DATA		0x00984
#define   PORT_OUTS_PREQS_DATA_MASK	GENMASK(15, 0)
#define PORT_TUNCTRL			0x00988
#define   PORT_TUNCTRL_PERST_ON		BIT(0)
#define   PORT_TUNCTRL_PERST_ACK_REQ	BIT(1)
#define PORT_TUNSTAT			0x0098c
#define   PORT_TUNSTAT_PERST_ON		BIT(0)
#define   PORT_TUNSTAT_PERST_ACK_PEND	BIT(1)
#define PORT_PREFMEM_ENABLE		0x00994
#define PORT_COUNTER_CTRL		0x04020
#define   PORT_COUNTER_ENABLE		0x3

#define PCIEC_INTR2AXI_CTRL		0x00080
#define   PCIEC_INTR2AXI_ENABLE		BIT(0)

#define APPLE_PCIE_AXI2AF_EN0		0x104
#define APPLE_PCIE_AXI2AF_EN1		0x108
#define   APPLE_PCIE_AXI2AF_EN_BIT	BIT(0)
#define APPLE_PCIE_AXI2AF_MIN_SIZE	(APPLE_PCIE_AXI2AF_EN1 + sizeof(u32))

/* T602x (M2-pro and co) */
#define PORT_T602X_MSIADDR	0x016c
#define PORT_T602X_MSIADDR_HI	0x0170
#define PORT_T602X_PERST	0x082c
/* T8152: lane PIPE reset is released by clearing this after PERST#. */
#define   PORT_T8152_PIPE_RST	BIT(16)
#define   PORT_T8152_UCTRL_IDLE	BIT(24)
#define PORT_T8152_PIPE_RST_STS	0x00a8
#define   PORT_T8152_PIPE_RST_STS_LANES	GENMASK(3, 0)
#define   PORT_T8152_PIPE_RST_STS_IDLE	BIT(16)
#define PORT_T8152_CFG		0x0130
#define PORT_T8152_PERST_GUARD	0x013c
#define   PORT_T8152_PERST_GUARD_EN	BIT(8)
#define PORT_T602X_RID2SID	0x3000
#define PORT_T602X_MSIMAP	0x3800

#define PORT_MSIMAP_ENABLE	BIT(31)
#define PORT_MSIMAP_TARGET	GENMASK(7, 0)

/* T6050: the root port's port logic, laid out as DesignWare's */
#define RC_T6050_PORT_LINK_CTRL		0x710
#define   RC_T6050_LINK_MODE		GENMASK(21, 16)
#define RC_T6050_PORT_DEBUG0		0x728
#define   RC_T6050_LTSSM_STATE		GENMASK(5, 0)
#define   RC_T6050_LTSSM_L1_IDLE	0x14
#define RC_T6050_LINK_WIDTH_SPEED_CTRL	0x80c
#define   RC_T6050_LINK_WIDTH		GENMASK(12, 8)
#define   RC_T6050_SPEED_CHANGE		BIT(17)
#define RC_T6050_GEN3_RELATED		0x890
#define   RC_T6050_RATE_SHADOW_SEL	GENMASK(25, 24)
#define RC_T6050_MISC_CONTROL_1		0x8bc
#define   RC_T6050_DBI_RO_WR_EN		BIT(0)

/*
 * T6050 PCIe-C: the 256-entry RID2SID table runs over the T8103 tunnel block,
 * which moves up by 0x700 (posted request counters, TUNCTRL and TUNSTAT).
 */
#define PORT_T6050_TUNCTRL	0x1088

/* T6050 PCIe-C root port config space: the MPS-dependent link timers */
#define PCIEC_RP_DEVCAP		0x074
#define PCIEC_RP_DEVCTL		0x078
#define PCIEC_RP_ACK_LATENCY	0x700
#define PCIEC_RP_FC_TIMER	0x73c
#define   PCIEC_RP_FC_TIMER_KEEP	0x6000ffff
#define   PCIEC_RP_FC_TIMER_LIMIT	GENMASK(28, 16)
#define   PCIEC_RP_FC_TIMER_EN		BIT(31)

/*
 * The doorbell address must be in the bottom 4GB because the base register
 * is only 32 bits wide. Exclude it from the IOVA range and share the same
 * configured address with the DART driver.
 */
#define DOORBELL_ADDR		CONFIG_PCIE_APPLE_MSI_DOORBELL_ADDR

struct apple_pcie_reset_reg {
	u16 offset;
	u32 value;
};

struct hw_info {
	u32 phy_lane_ctl;
	u32 port_msiaddr;
	u32 port_msiaddr_hi;
	u32 port_refclk;
	u32 port_perst;
	u32 port_pme_turn_off;
	u32 port_rid2sid;
	u32 port_msimap;
	u32 port_tunctrl;
	u32 max_rid2sid;
	u32 pwren_off_ms;
	u32 pwren_on_ms;
	bool sid_indexed_rid2sid;
	bool retain_clocks;
	bool adopt_link;
	bool root_bus_only;
	bool tunneled;
	bool tunnel_intr2axi;
	/* Endpoint BARs behind the tunnel take posted writes. */
	bool posted_endpoint_bars;
	bool t8132_reset;
	/* Set up again after a deep sleep, see apple_pcie_t8132_resume_noirq() */
	bool t8132_sleep;
	bool msimap_by_vector;
	/*
	 * In suspend-to-idle a tunnel host whose power domain is not always-on
	 * keeps its link while the domain stays on, see apple_pcie_hold_domains().
	 */
	bool s2idle_hold_domain;
	/* Port init clears REFBUF_OFF in the refclk buffer control. */
	bool refbuf_off;
	/*
	 * Port enable: after PERST#, wait for the
	 * lane PIPE reset status, then release PORT_T8152_PIPE_RST.
	 */
	bool pipe_rst;
	bool no_port_reset;
	bool mps_timers;
	/*
	 * Keep endpoints at their reset Max_Read_Request_Size (512 bytes).
	 * On T8152 an RTL8127 at MRRS 4096 (what r8169 asks for) transmits
	 * 9000-byte frames at 7.0 Gbit/s; at 512 it reaches 9.93.
	 */
	bool no_inc_mrrs;
	/*
	 * Clamp Max_Read_Request_Size (bytes) and disable endpoint ASPM L0s/L1
	 * for discrete display-class GPUs behind a tunneled PCIe-C host, and
	 * raise the host's root-port Completion Timeout to Range C (1s - 3.5s)
	 * while a display endpoint is attached. T6050 PCIe-C advertises 128B
	 * MPS and discrete GPUs over TB5 stall with 512B reads or endpoint ASPM
	 * transitions; non-display tunnel devices keep default MRRS, ASPM, and
	 * 50 ms Completion Timeout.
	 */
	u16 egpu_max_mrrs;
	/*
	 * A firmware sleep takes the conventional ports' power: the noirq resume
	 * sets them up again, after the PWREN GPIOs' provider and before the
	 * functions behind them.
	 */
	bool s2r_noirq;
	bool host_resumes_dart;
	/* The root ports' setup is kept at probe and written again after a sleep */
	bool s2r_rc_setup;
	/*
	 * Firmware wake restores the root ports' bootloader configuration across
	 * S2R; keep L1.2 enabled after retraining when root-port link and L1SS
	 * capabilities match their boot snapshot.
	 */
	bool s2r_keep_l1_2;
	/*
	 * Arm AXI2AF idle fabric gating (+0x104/+0x108 bit 0) at host probe
	 * before enumerating root ports so hardware auto-PM on ps_apcie_sys_gp
	 * can clock-gate on cold boot prior to the first deep sleep.
	 */
	bool arm_axi2af_on_probe;
};

struct apple_pcie_pd {
	struct device		*dev;
	struct notifier_block	nb;
	unsigned int		vetoed;
};

struct apple_pcie {
	struct mutex		lock;
	struct device		*dev;
	bool			t8122_native;
	void __iomem            *base;
	void __iomem		*axi2af;
	void __iomem		*fabric_base;
	void __iomem		*debug_base;
	void __iomem		*intr2axi_base;
	void __iomem		*oe_fabric_base;
	void __iomem		*early_cfg;
	void __iomem		*t6050_phy;	/* shared PHY, mapped by a cold train */
	/* Firmware sleep of an adopted host: its DART, three more port blocks, the port taken down */
	struct device		*t6050_dart;
	/* The port a boot loader trained and the firmware sleep shuts down and brings back */
	struct apple_pcie_port	*t6050_port;
	bool			t6050_down;
	bool			t6050_lost;
	bool			t6050_smc_locked;
	/* Ports Linux powers and trains, parked over a firmware sleep: their functions removed */
	struct notifier_block	t6050_pm_nb;
	/* The disk check again, just before the freeze: a disk opened after the veto */
	struct notifier_block	disk_check_nb;
	/* Those ports back, and their functions looked for, once the resume is over */
	struct work_struct	t6050_unpark_work;
	/* Serializes radio port recycle against deferred sibling cold-port wake */
	struct mutex		t6050_recycle_lock;
	/* The endpoint's warm reset, given by this host while the port is down */
	struct apple_smc_warm_reset t6050_warm;
	bool			t6050_warm_done;
	/* When this wake's bring-up of that port had the link up and its 100 ms over; 0 before */
	ktime_t			t6050_link_up;
	/* Endpoint requests warm reset after link shutdown (no radio wake armed). */
	bool			t6050_reset_before_sleep;
	/* Functions the endpoint driver will re-enumerate after a warm reset. */
	u8			t6050_reset_slot;
	u8			t6050_retired_fns;
	/* Endpoint kept its firmware alive for this sleep; skip the wake warm reset. */
	bool			t6050_keep_alive;
	unsigned long		t6050_parked;
	/* Parked ports whose registers a firmware sleep has taken: not even their root port answers */
	unsigned long		t6050_cold_lost;
	bool			managed_pinned;
	/* Ports back up whose functions are still to be looked for, and whose root port is restored */
	unsigned long		t6050_rescan;
	unsigned long		t6050_rp_restored;
	/* This wake brought the radio's port back, its endpoint reset: the port stays up from here */
	bool			t6050_woke;
	struct pci_config_window *cfg;
	struct apple_tunable	*rc_tunable;
	struct apple_tunable	*fabric_tunable;
	struct apple_tunable	*debug_tunable;
	struct apple_tunable	*oe_fabric_tunable;
	bool			power_retained;
	bool			kernel_init;
	bool			tunnel_cold_init;
	unsigned long		tunnel_ready_at;
	struct notifier_block	tunnel_pci_nb;
	bool			bus_stopped;
	bool			reset_on_resume;
	bool			link_kept;
	struct dev_pm_domain_list *pd_list;
	struct apple_pcie_pd	*pds;
	unsigned int		num_pds;
	unsigned int		pd_held;
	bool			resume_failed; /* cleared only by teardown and reprobe */
	struct reset_control	*reset;
	u16			managed_sids;
	u32			unpowered_ports;
	struct apple_radio_sleep *radio;
	struct apple_dart_cio *cio_dart;
	/* orders cio_changed against config cycles already past map_bus() */
	raw_spinlock_t cio_cfg_lock;
	bool cio_prepared, cio_changed, cio_stopped, cio_port_reset, cio_lost;
	unsigned int radio_writers;
	bool radio_closed;
	bool			neo_config_ready;
	u8			neo_secondary_bus;
	struct device		*piodma_supplier;
	/* What it takes to come back from a deep sleep, if the loader gave it. */
	struct apple_pcie_neo_cold *neo_cold;
	struct notifier_block	neo_pm_nb;
	bool			neo_sleep_armed;
	struct work_struct	neo_recover_work;
	bool			neo_recover;
	/* The link and the functions back after a sleep, while the rest resumes */
	struct work_struct	neo_radio_work;
	struct completion	neo_noirq_done;
	bool			neo_radio_waking;
	u8			neo_fn_pm_cap[2];
	/* The functions' state from the last sleep that found them answering */
	struct pci_saved_state	*neo_fn_state[2];
	/* Their MSI-X, set aside while they're out of reach */
	bool			neo_fn_msix[2];
	bool			neo_rc_down;
	/* Down already when the sleep began: a failed wake left it unprogrammed */
	bool			neo_rc_was_down;
	/* T8132 host without the managed radio: it sets its ports up again after a deep sleep */
	bool			t8132_sleep;
	bool			t8132_sleep_down;
	const struct hw_info	*hw;
	unsigned long		*bitmap;
	struct list_head	ports;
	struct list_head	hib_fns;
	struct list_head	hib_l1ss;
	struct list_head	hib_l1ss_pending;
	struct list_head	hib_l1ss_rpm;
	/* Protects hib_l1ss, hib_l1ss_pending, and hib_l1ss_rpm. */
	struct mutex		hib_l1ss_lock;
	/* Serialises L1SS hold/release across system sleep and PIODMA. */
	struct mutex		l1ss_hold_lock;
	unsigned int		l1ss_hold_count;
	bool			hib_l1ss_held;
	struct work_struct	hib_l1ss_work;
	struct notifier_block	hib_l1ss_pci_nb;
	atomic_t		hib_l1ss_pending_cnt;
	bool			hib_l1ss_closing;
	bool			hib_saved;
	struct completion	event;
	struct irq_fwspec	fwspec;
	struct irq_domain	*msi_domain;
	u32			nvecs;
	u32			msi_vector_base;
};

#define MAX_AUX_PERST 3

struct apple_pcie_port {
	bool sleep_transition;
	raw_spinlock_t		lock;
	raw_spinlock_t		irq_lock;
	struct apple_pcie	*pcie;
	struct device_node	*np;
	void __iomem		*base;
	void __iomem		*phy;
	/* PERST# of a conventional or adopted port with a single reset line. */
	struct gpio_desc	*perst;
	/* Adopted endpoint, reset only for recovery after loss of power. */
	struct gpio_desc	*resume_perst;
	u32			refclk_to_perst_us;
	struct irq_domain	*domain;
	struct list_head	entry;
	unsigned long		*sid_map;
	u32			*saved_rid2sid;
	struct apple_tunable	*tunable;
	unsigned int		irq;
	unsigned int		link_irqs[2];
	/* PORT_INT_PME's interrupt (0: none), see apple_pcie_port_pme_thread() */
	unsigned int		pme_irq;
	bool			pme_irq_disabled;
	u32			saved_intmask;
	u32			saved_port_cfg;
	int			sid_map_sz;
	struct gpio_desc	*perst_gpio;
	struct gpio_desc	*aux_reset_gpios[MAX_AUX_PERST];
	u32			num_aux_resets;
	struct gpio_desc	*pwren_gpio;
	struct device_node	*slot_np;
	struct regulator_dev	*slot_rdev;
	struct device_node	*commit_perst_np;
	struct apple_sleep_pcie_pwren commit_pwren;
	struct apple_smc_warm_reset hib_warm_reset;
	int			idx;
	/* Conventional port: link up when the sleep began, and found down after it */
	bool			hib_link_up;
	bool			hib_cold;
	bool			hib_config_blocked;
	/* Set up again after the sleep: its link keeps L1.2 off unless verified */
	bool			hib_retrained;
	bool			l1_2_off;
	u32			s2r_rp_lnkcap;
	u32			s2r_rp_lnkcap2;
	u32			s2r_rp_l1ss_cap;
	bool			s2r_rp_caps_valid;
	bool			started;
	bool			needs_stop;
	bool			link_failed;
	bool			sleep_clock_failed;
	bool			irq_disabled;
	/* Parent masked for a while: asserted with nothing pending, see apple_pcie_port_note_empty() */
	bool			storm_masked;
	/* Set by teardown: no new hold may start once the work is cancelled. */
	bool			storm_stopped;
	unsigned int		storm_count;
	unsigned long		storm_window;
	unsigned int		storm_trips;
	struct delayed_work	storm_work;
	bool			no_refclk_gating;
	/* Under the host's managed contract: its DART carries apple,managed-sids */
	bool			managed;
	void __iomem		*intr2axi;	/* adopt_link: this port's */
	u8			adopted_bus;	/* adopt_link: the secondary bus */
	unsigned long		adopted_slots;	/* adopt_link: RID2SID slots routed (slot == SID) */
	bool			supports_clkreq; /* adopt_link: CLKREQ# wired and muxed */
	struct gpio_desc	*pwren;		/* adopt_link: endpoint power, if Linux trained */
	u32			pwren_off_ms;	/* cold train: power-off discharge wait */
	u32			pwren_on_ms;	/* cold train / wake: power-on Tpvperl wait */
	u8			cold_bus;	/* cold train: target secondary bus */
	bool			cold_boot;	/* phased init: brought up cold at boot */
	bool			cold_link_up;	/* phased init: link trained */
	unsigned long		cold_link_at;	/* phased init: jiffies when link rose */
	bool			powered;	/* cold train: pwren raised, port not parked yet */
	struct device		*cold_dart;	/* a parked port's DART: gated while the port is parked */
	struct pci_dev		*cold_pm_hold;	/* runtime PM disabled until the port returns */
	struct pci_saved_state	*cold_rp_state;	/* a parked port's root port, as it was before the park */
	/* t8132_sleep: what a deep sleep takes from the port, and what sets it up again */
	struct gpio_desc	*sleep_perst;
	struct gpio_desc	*sleep_clkreq;
	struct device		*sleep_dart;
	struct apple_tunable	*sleep_tables[4];
	u32			*saved_msimap;
	u32			saved_appclk;
	u32			saved_msicfg;
	u32			saved_msibase;
	u32			saved_msiaddr;
	u32			saved_msiaddr_hi;
	u32			saved_link_mode;
	u32			saved_link_width;
	u32			saved_lnkcap;
	/* s2r_rc_setup: the three above were kept at probe and all sleep_tables are there */
	bool			saved_rc_valid;
};

enum apple_radio_phase {
	APPLE_RADIO_IDLE,
	APPLE_RADIO_OPEN,
	APPLE_RADIO_SEALING,
	APPLE_RADIO_SEALED,
	APPLE_RADIO_VERIFIED,
	APPLE_RADIO_ABORTED,
	APPLE_RADIO_FAILED,
	APPLE_RADIO_STOPPING,
	APPLE_RADIO_STOPPED,
	APPLE_RADIO_RECOVERING,
};

struct apple_radio_function {
	struct pci_dev *pdev;
	u16 command;
	bool attempted, held;
	u64 suspended, resumed;
	int error;
	void (*finish)(struct device *dev);
};

/* Another port of the host: ordinary routing, behind a DART of its own */
struct apple_radio_port {
	struct apple_pcie_port *port;
	struct device *dart;
	bool up;
	u32 msi[32], msicfg, msibase, msiaddr, msiaddr_hi;
};

struct apple_radio_sleep {
	struct apple_pcie *pcie;
	struct apple_pcie_port *port;
	struct apple_dart_sleep dart;
	struct apple_radio_function fn[2];
	/* Each function's SID, in RID order, from the host's apple,managed-sids */
	unsigned int sid[2];
	struct task_struct *owner;
	u64 generation;
	enum apple_radio_phase phase;
	bool bound, host_suspended, snapshot;
	bool recovery_ready, config_ready;
	struct gpio_desc *perst, *clkreq;
	struct pci_dev *root;
	struct apple_tunable *tables[4];
	u32 intmask, appclk;
	u32 rid[16], msi[32], msicfg, msibase, msiaddr, msiaddr_hi;
	DECLARE_BITMAP(vectors, 32);
	DECLARE_BITMAP(sids, 16);
	struct apple_radio_port other[2];
	unsigned int nothers;
	/* A DART of another port had not probed at bind: bound before a sleep */
	bool ports_pending;
	/* ASPM control bits held off in the saved LNKCTL: root port, fn[0], fn[1] */
	u16 aspm_held[3];
	bool aspm_holding;
	struct notifier_block pm_nb;
};

static inline void rmw_set(u32 set, void __iomem *addr)
{
	writel_relaxed(readl_relaxed(addr) | set, addr);
}

static inline void rmw_clear(u32 clr, void __iomem *addr)
{
	writel_relaxed(readl_relaxed(addr) & ~clr, addr);
}

/*
 * PCIe-C lives behind the same tunneled fabric as its DART.  A live Linux
 * /dev/mem replay of the root-port setup sequence showed that the aperture is
 * available, but each access needs a full completion barrier.  Without it,
 * back-to-back relaxed accesses can leave a transaction pending until a later
 * access reports an asynchronous SError.  Keep conventional root ports on the
 * existing fast path.
 */
static inline void apple_pcie_port_writel(struct apple_pcie_port *port,
					  u32 value, u32 offset)
{
	writel_relaxed(value, port->base + offset);
	if (port->pcie->hw->tunneled) {
		mb();
		isb();
	}
}

static inline u32 apple_pcie_port_readl(struct apple_pcie_port *port,
					u32 offset)
{
	u32 value = readl_relaxed(port->base + offset);

	if (port->pcie->hw->tunneled) {
		mb();
		isb();
	}

	return value;
}

static inline void apple_pcie_port_rmw_set(struct apple_pcie_port *port, u32 set,
					   u32 offset)
{
	apple_pcie_port_writel(port, apple_pcie_port_readl(port, offset) | set,
				 offset);
}

static inline void apple_pcie_port_rmw_clear(struct apple_pcie_port *port, u32 clear,
					     u32 offset)
{
	apple_pcie_port_writel(port,
				 apple_pcie_port_readl(port, offset) & ~clear,
				 offset);
}

static inline u32 apple_pcie_port_tunctrl(struct apple_pcie_port *port)
{
	return port->pcie->hw->port_tunctrl ?: PORT_TUNCTRL;
}

static inline u32 apple_pcie_port_tunstat(struct apple_pcie_port *port)
{
	return apple_pcie_port_tunctrl(port) + PORT_TUNSTAT - PORT_TUNCTRL;
}

static inline u32 port_rid2sid_offset(struct apple_pcie_port *port, int idx)
{
	return port->pcie->hw->port_rid2sid + 4 * idx;
}

static inline struct apple_pcie *apple_pcie_lookup(struct device *dev)
{
	return pci_host_bridge_priv(dev_get_drvdata(dev));
}

/* pcie-apple-core.c */
extern int apple_pcie_link_up_timeout;
extern const struct hw_info apple_pcie_t6050_pciec_hw;
/* Sized for ARRAY_SIZE() in the other files; the compiler checks it against the table. */
extern const struct apple_pcie_reset_reg apple_pcie_t8132_port_regs[19];

void apple_pcie_port_disable_irq(struct apple_pcie_port *port);
void apple_pcie_port_enable_irq(struct apple_pcie_port *port);
u32 apple_pcie_rid2sid_write(struct apple_pcie_port *port, int idx, u32 val);
int apple_pcie_managed_word(u16 managed, u32 rid, u32 sid, u32 *word);
int apple_pcie_setup_refclk(struct apple_pcie *pcie, struct apple_pcie_port *port);
int apple_pcie_setup_link(struct apple_pcie *pcie, struct apple_pcie_port *port,
			  struct device_node *np);

void apple_pcie_tunnel_pulse_intr2axi(struct apple_pcie *pcie);
int apple_pcie_tunnel_release_reset(struct apple_pcie_port *port);
int apple_pcie_tunnel_cold_init(struct apple_pcie_port *port);
void apple_pcie_tunnel_restore_irq_hw(struct apple_pcie_port *port);
void apple_pcie_tunnel_link_up(struct apple_pcie *pcie);
void apple_pcie_tunnel_wait_resume_ready(struct apple_pcie *pcie);
bool apple_pcie_tunnel_transactions_idle(struct apple_pcie_port *port);
void apple_pcie_tunnel_hierarchy_lost(struct device *dev);
void apple_pcie_tunnel_hierarchy_gone(struct device *dev);
bool apple_pcie_tunnel_link_healthy(struct apple_pcie *pcie);

/* pcie-apple-radio.c */
extern struct apple_radio_sleep *apple_pcie_radio_active;

void __noreturn apple_pcie_radio_terminal(void);
void apple_pcie_radio_register(struct platform_device *pdev, struct apple_pcie *pcie);
int apple_pcie_radio_prepare(struct device *dev);
int apple_pcie_radio_suspend_noirq(struct apple_pcie *pcie);
int apple_pcie_radio_resume_noirq(struct apple_pcie *pcie);
void apple_pcie_radio_complete(struct device *dev);

/* pcie-apple-cio.c */
int apple_pcie_cio_suspend(struct apple_pcie *pcie);
int apple_pcie_cio_resume(struct apple_pcie *pcie);

#endif /* __PCIE_APPLE_INTERNAL_H */
