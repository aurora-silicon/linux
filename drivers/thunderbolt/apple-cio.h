/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Apple Silicon USB4 and Thunderbolt driver internal definitions shared
 * between apple.c and apple-cio-sleep.c.
 *
 * Copyright (c) Sven Peter <sven@kernel.org>
 */

#ifndef _APPLE_CIO_H
#define _APPLE_CIO_H

#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/phy/apple-t6040-cio.h>
#include <linux/ratelimit.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "apple-dpin-state.h"
#include "apple-router-sleep.h"
#include "nhi.h"
#include "tb.h"

struct apple_dart_cio;
struct apple_dpin_binding;
struct apple_dpin_policy;
struct apple_rtkit;
struct apple_tunable;
struct dev_pm_domain_list;
struct device;
struct device_node;
struct gpio_desc;
struct phy;
struct pinctrl;
struct pinctrl_state;
struct platform_device;
struct reset_control;
struct resource;
struct tb_standby_domain;
struct typec_thunderbolt_switch_dev;

#define APPLE_CIO_M3_CTRL 0x0c
#define APPLE_CIO_M3_CTRL_START BIT(1)
#define APPLE_CIO_LSTX_CTRL_LEVEL BIT(0)
#define APPLE_CIO_LSTX_CTRL_ENABLE BIT(1)
#define APPLE_CIO_M3_STAT 0xa8
#define APPLE_CIO_M3_STAT_STATE GENMASK(30, 24)
#define APPLE_CIO_M3_STAT_STATE_READY 1
#define APPLE_CIO_M3_STAT_CODE_VALID BIT(31)
#define APPLE_CIO_M3_STAT_CODE GENMASK(23, 0)

/* MxWrap coprocessor wrapper (t6030 "cpu" region) */
#define APPLE_MXWRAP_CPU_CTRL 0x28
#define APPLE_MXWRAP_CPU_CTRL_RUN BIT(4)
#define APPLE_MXWRAP_CPU_STATUS 0x44
#define APPLE_CIO_T8122_LINK_CHECK_MS 8000

/* DP IN adapter blocks a host router may have (T6050 has four) */
#define APPLE_DPIN_MAX 4

#define TB_VSE_CAP_APPLE 0x00
#define TB_VSE_CAP_APPLE_CABLE_INFO 0x01

struct apple_cio_hw {
	/* DP IN adapter blocks of the router; 0 means the two of t8103 */
	unsigned int dpin_count;
	bool strict_power_cycle;
	bool mxwrap;
	bool lstx_explicit;
	/* Leave MxWrap RUN alone: the CIO reconfig restarts the CPU. */
	bool skip_run;
	/* Hand LSTX to the router after RTKit boot, not before it. */
	bool lstx_after_boot;
	bool strict_fw_ready;
	/* Keep the links of the host router out of CL states. */
	bool no_host_clx;
	/* Keep the domain's links symmetric. */
	bool no_asym;
	/* Type 7 router: Enter_USB cable words, bootloader RC tuning, Type 7 NHI. */
	bool type7;
	/*
	 * Release the CPU with a plain store of the RUN value rather than a
	 * read-modify-write, and halt it again when the router stops.
	 */
	bool run_store;
	/* Hold LSTX low as a GPIO from probe until the router first takes it. */
	bool lstx_hold_from_probe;
	/* Leave the host router's TMU to its firmware; host TMU constants. */
	bool host_tmu;
	/* Drain PSD runtime power-off before the PHY is reset or reused. */
	bool psd_power_cycle;
	/* Stop a started router before a reboot shuts its PCIe and DARTs down. */
	bool stop_at_reboot;
	/*
	 * Put the host router into ACIO sleep before powering off its domains,
	 * and detach the RTKit mailbox before freeing it.
	 */
	bool sleep_router_on_stop;
	/* Deep sleep removes the CIO domains, including an attached router. */
	bool sleep_removes_domains;
	/* Start the router again at once after a wake. */
	bool restart_on_wake;
	/*
	 * The PHY is shared with DWC3: release PCIe, or refuse the sleep,
	 * before DWC3's default-priority PM notifier queues its PHY shutdown.
	 */
	bool phy_shared_with_dwc3;
	/*
	 * Release the displays behind the port before its router is put to sleep for a deep
	 * sleep, not from the router's teardown.
	 */
	bool sleep_displays_first;
	const struct apple_dpin_policy *dp;
};

/*
 * struct apple_cio - Apple Converged I/O host router complex
 * @dev: ACIO device
 * @np: ACIO device tree node
 * @rtk: RTKit instance for the ACIO co-processor
 * @rc_base: ACIO root controller registers
 * @rc_res: ACIO root controller MMIO resource
 * @rc_tunable: Tunable sequence for the ACIO root controller
 * @sram_res: ACIO co-processor SRAM resource
 * @sram_base: ACIO co-processor SRAM
 * @reset: ACIO reset controller
 * @pd_list: Power domains used by the ACIO complex
 * @pd_held: Bitmask of power domains with an active runtime PM reference
 * @lock: Serializes cable transitions and ACIO power changes
 * @current_cable_info: Cable information currently programmed into ACIO
 * @target_cable_info: Cable information requested by the Type-C PD driver
 * @nhi_boot_completion: Signals completion of the NHI bringup
 * @nhi_boot_status: Status returned by the NHI bringup
 * @tbt_switch: USB4/Thunderbolt switch triggered by the Type-C PD driver
 * @link_lost_recheck: Re-check for a peer after a link-lost port restart
 */
struct apple_cio {
	struct device *dev;
	bool type7;
	struct device_node *np;
	const struct apple_cio_hw *hw;
	const struct apple_dpin_policy *dp;
	struct pinctrl *pinctrl;
	struct pinctrl_state *lstx_pins;
	struct gpio_desc *lstx_gpio;
	bool lstx_hold;
	bool lstx_high;
	void __iomem *cpu_base;
	struct device_node *pcie_tunnel_np;
	bool pcie_tunnel_preinitialized;
	struct reset_control *pcie_reset;
	void __iomem *pcie_intr2axi_base;
	struct apple_rtkit *rtk;
	/* T6040: the Type-C PHY whose CIO link the router runs on, from "phys" */
	struct phy *t6040_phy;
	/* T8132: the same Type-C PHY, the "cio" entry of "phys" */
	struct phy *atc_phy;

	void __iomem *rc_base;
	struct resource *rc_res;
	struct apple_tunable *rc_tunable;
	void __iomem *pcie_adapter_base;
	struct apple_tunable *pcie_adapter_tunable;
	void __iomem *router_ap_fw_base;
	struct apple_tunable *router_ap_fw_tunable;
	/* A run_store router CPU that apple_cio_start() released */
	bool cpu_running;

	struct resource *sram_res;
	void __iomem *sram_base;

	struct reset_control *reset;

	struct dev_pm_domain_list *pd_list;
	unsigned int pd_held;
	bool reset_failed;

	struct mutex lock; /* serializes cable transitions and ACIO power up/down */
	bool removing; /* protected by lock */
	bool native_sleep; /* freeze cable transitions for the bound NHI */
	struct delayed_work resume_link_work;
	unsigned int resume_link_failures; /* protected by lock */
	u64 resume_activity; /* snapshot before the stock resume path */
	bool resume_had_peer; /* peer present before suspend */
	bool resume_recovery_active; /* forced cable cycle is in progress */
	unsigned long resume_recovery_until; /* jiffies: the cycle is over after */
	bool resume_recovery_failed; /* terminal recovery failure */
	bool resume_link_failed; /* protected by lock */
	bool resume_link_pending; /* set by NHI resume, consumed by ACIO complete */
	struct delayed_work link_lost_work;
	unsigned int start_gen; /* protected by lock: bumped by every start */
	unsigned int link_lost_gen; /* start_gen when the peer went away */
	unsigned int link_lost_cycles; /* protected by lock */
	struct ratelimit_state link_lost_limit; /* survives domain rebuilds */
	u64 link_lost_cycle_activity; /* remote activity of this domain at the last cycle */
	bool link_lost_restart; /* protected by lock: cycle requested */
	bool link_lost_recheck; /* protected by lock: re-check after a restart */
	/*
	 * The port's USB controller, at the connector's USB 2.0 port, and the
	 * cable partner's own USB devices on it, which hold a link-lost restart
	 * back (apple-link-lost.h). usb_lock nests inside lock. The USB
	 * notifier takes only usb_lock, including when it queues a check.
	 */
	struct device_node *usb_np;
	struct notifier_block usb_nb;
	spinlock_t usb_lock; /* protects USB presence, hold and PM pause below */
	unsigned long usb_ports[2]; /* root port bits on the USB 2 and USB 3 buses */
	bool usb_paused; /* PM prepare through complete */
	bool link_lost_usb_held; /* waiting for disconnect or its settle time */
	bool usb_left;
	unsigned long usb_left_at;
	struct notifier_block pm_notifier;
	struct notifier_block pm_notifier_check;
	/* T8132: plans the CIO sleep for a suspend-to-idle (apple_cio_s2idle_pm_notify()) */
	struct notifier_block pm_notifier_s2idle;
	bool s2idle_asked; /* protected by lock: asked at this sleep's PM_SUSPEND_PREPARE */
	/*
	 * Deferred PM_POST_* cleanup when a PM notifier cannot take acio->lock
	 * (or nhi_pdev's device lock) without inverting pm_chain_head.rwsem
	 * against concurrent PCIe-C probe/unplug.
	 */
	struct work_struct pm_post_work;
	unsigned long pm_post_pending;
	struct notifier_block reboot_notifier;
	/*
	 * T6050: the displays behind this port go at the start of the sleep's entry, before any
	 * port's power-off. @sleep_dp_paused: this entry closed the DP IN admission;
	 * @sleep_dp_released: displays it released, with the port still up; @sleep_dp_undo: the
	 * sleep was given up with the port as that, and its restart is owed. Protected by lock.
	 */
	struct notifier_block pm_notifier_dp;
	struct work_struct sleep_dp_undo_work;
	/* A dock or host was on this port when it was powered off for a sleep: expected back. */
	bool sleep_peer_wanted;
	bool sleep_dp_paused;
	unsigned int sleep_dp_released;
	bool sleep_dp_undo;
	struct delayed_work sleep_restart_work;
	enum {
		APPLE_CIO_SLEEP_OPEN,		/* cable changes apply normally */
		APPLE_CIO_SLEEP_CLOSED,		/* torn down for sleep: changes recorded only */
		APPLE_CIO_SLEEP_RESUMED,	/* next cable state is a post-resume snapshot */
	} sleep_phase; /* protected by lock */
	bool sleep_restart_owed; /* protected by lock */
	/* Aborted CIO wake still waits for a full port restart; cleared in stop. */
	bool wake_restart_owed;
	bool wake_restart_refused;
	bool wake_restart_degraded;
	bool rtk_off; /* RTKit failed to restart on wake; skip poweroff in stop */
	bool sleep_t6050; /* powered off for a T6050 firmware sleep; protected by lock */
	bool sleep_in_place; /* T6050: the bound NHI sleeps the router in place */
	/* TEST: what the router firmware's log said last, for the sleep in place's lines */
	atomic_t fw_lane_action;	/* "Entering Phase 1. action=N", -1 before the first */
	atomic_t fw_sleep_done;		/* "ACIO SLEEP process completed" */
	atomic_t fw_wake_seen;		/* "Waking up from sleep!" */
	atomic_t fw_at_answers;		/* "Got AT register 12" */
	atomic_t fw_at_timeouts;	/* "Timeout for at_rt command response" */
	atomic_t fw_at_read_timeout_logged; /* suppress repeated Phase 3 AT read timeout spam */
	atomic_t fw_dead_end;		/* "entering Dead End state": firmware needs power cycle */
	atomic_t fw_dead_end_logged;	/* suppress repeated "in Dead-End state" syslog spam */
	bool sleep_aborted_early; /* protected by lock: devices never suspended */
	/* Torn down for a hibernation: stays closed until its POST event. Protected by lock. */
	bool sleep_hibernation;

	u32 current_cable_info;
	u32 target_cable_info;
	struct completion nhi_boot_completion;
	int nhi_boot_status;
	struct platform_device *nhi_pdev;
	struct tb_standby_domain *standby_domain;

	struct typec_thunderbolt_switch_dev *tbt_switch;
	struct notifier_block pcie_notifier;
	/*
	 * Serializes PCIe-C population with cable teardown. PCI function
	 * drivers probe and unbind under it, a network driver taking
	 * rtnl_mutex, which thunderbolt_net holds while it takes tb->lock:
	 * never take it under tb->lock.
	 */
	struct mutex pcie_tunnel_lock;
	/*
	 * Hands the tunnel callbacks, which run under tb->lock, over to
	 * pcie_tunnel_work. Taken alone or inside pcie_tunnel_lock.
	 */
	spinlock_t pcie_req_lock;
	struct delayed_work pcie_tunnel_work;
	bool pcie_tunnel_requested;	/* written under pcie_req_lock */
	bool pcie_tunnel_populated;
	unsigned int pcie_bind_retries; /* protected by pcie_req_lock */
	bool pcie_tunnel_stopping;	/* written under both locks */
	bool pcie_pm_prepared;
	bool pcie_resume_expected;
	bool pcie_quiesce_pending;	/* written under pcie_req_lock */
	/* Deauthorizations that removed the hierarchy first: no activation until they end. */
	unsigned int pcie_tunnel_holds;	/* written under pcie_req_lock */

	/* Type-C connector this router is wired to, for DP tunnel routing */
	struct device_node *connector_np;
	bool dp_dual_stream;
	unsigned int dpin_count;
	struct workqueue_struct *dp_wq;
	struct apple_dpin_ctx {
		struct apple_cio *acio;
		struct work_struct work;
		struct delayed_work retry;	/* re-queues work while waiting */
		struct mutex lock;	/* protects regs, alive, waiting, paused */
		void __iomem *regs;	/* mapped while a DP tunnel uses this adapter */
		unsigned int idx;
		struct apple_dpin_state state;
		struct apple_dpin_tokens tokens;
		u64 sleep_reoffer; /* released display, retained tunnel */
		unsigned int reoffer_tries;
		unsigned long settle_until;	/* new tunnel's admission deadline */
		struct apple_dpin_binding *binding; /* worker-owned, handed to DCP */
		bool dcp_touched;	/* DCP ran the handshake on this mapping */
		bool dcp_active;	/* DCP activated the link (DPTX_INACTIVE clear) */
		/* DP IN interrupts: the line, or a poll where there is none */
		int irq;
		bool irq_enabled;
		struct delayed_work poll;
		struct work_struct event_work;	/* passes events on, on dp_wq */
		unsigned int events;	/* APPLE_DP_TUNNEL_*, under lock */
		bool hpd;		/* HPD level last seen, under lock */
		unsigned int irq_count;
	} dpin[APPLE_DPIN_MAX];
};

/*
 * struct apple_nhi - Apple Native Host Interface
 * @dev: NHI device
 * @pdev: NHI platform device
 * @np: NHI device tree node
 * @acio: Parent ACIO complex
 * @tb: USB4 domain and software connection manager
 * @nhi: NHI struct
 * @nhi_base: NHI registers
 * @pdf_base: PDF (Protocol Defined Field) configuration registers
 * @tx_irqs: Transmit ring interrupts indexed by HopID
 * @rx_irqs: Receive ring interrupts indexed by HopID
 * @tx_irq_names: Names of the transmit ring interrupts
 * @rx_irq_names: Names of the receive ring interrupts
 * @n_rings: Number of rings in each direction
 */
struct apple_nhi {
	struct device *dev;
	struct platform_device *pdev;
	struct device_node *np;

	struct apple_cio *acio;

	struct tb *tb;
	struct tb_nhi nhi;
	struct tb_nhi_ops ops;
	/* the host router's lane adapters report Gen4 (read once at probe) */
	bool host_gen4;

	void __iomem *nhi_base;
	struct apple_tunable *nhi_tunable;
	struct apple_dart_cio *cio_dart;
	struct phy *cio_phy;
	/* T6050: the port's combo PHY and its four calls, taken from its module */
	struct device *cio_phy_dev;
	int (*cio_phy_fn[5])(struct device *dev);
	/* TEST (J714s): the PHY's call for the port's USB host kept through the router's sleep */
	int (*cio_phy_usb)(struct device *dev, enum apple_t6050_cio_usb step);
	ktime_t cio_test_asleep;	/* TEST (sv6t11): the firmware's state word read asleep */
	bool cio_t6050;
	/*
	 * The bound CIO sleep power-cycles the router, and so the tunnels' far ends too: it
	 * also stands in for a suspend-to-idle with a PCIe tunnel up (see cio_s2idle).
	 */
	bool cio_cycles;
	/*
	 * This suspend-to-idle takes the CIO sleep: planned at PM_SUSPEND_PREPARE by the port's
	 * notifier, under acio->lock and this device's lock (apple_nhi_cio_s2idle_plan()).
	 */
	bool cio_s2idle;
	struct device *cio_pcie;
	struct apple_router_sleep cio_router;
	u8 cio_pd_suspended;
	bool cio_prepared, cio_rtk_off, cio_cycled, cio_aborted_sleep;
	bool cio_restart_failed, cio_cpu_started;
	/* ATC2_CIO is down for a router's sleep in place, until the PHY's CIO mode is up again */
	bool cio_router_pd_down;
	void __iomem *pdf_base;

	int *tx_irqs;
	int *rx_irqs;
	const char **tx_irq_names;
	const char **rx_irq_names;
	size_t n_rings;

	/* DP IN analog/AUX: poll adapter CS after the tunnel is up. */
	struct delayed_work dp_aux_work;
	u8 dp_in_port;
	u32 dp_in_cs[14];
	bool dp_aux_armed;
	unsigned int dp_aux_polls;
};

#define nhi_to_anhi(nhi_) container_of((nhi_), struct apple_nhi, nhi)

extern const struct apple_cio_hw apple_cio_t8132_hw;
extern const struct apple_cio_hw apple_cio_t6050_hw;

struct platform_device *apple_cio_find_pcie_tunnel(struct apple_cio *acio);
int apple_cio_lstx_hold(struct apple_cio *acio, bool high);
int apple_cio_lstx_release(struct apple_cio *acio);
void apple_cio_cpu_halt(struct apple_cio *acio);
void apple_cio_log_state(struct apple_cio *acio, const char *when);
int apple_cio_check_pcie_sleep(struct apple_cio *acio);
void apple_nhi_link_lost(struct tb_nhi *nhi);
u32 apple_nhi_cable_info(struct apple_nhi *anhi, u32 info);

int apple_nhi_cio_router_sleep(struct tb_nhi *nhi);
int apple_nhi_cio_s2idle_plan(struct apple_nhi *anhi, bool plan);
int apple_nhi_cio_bind(struct apple_nhi *anhi);
int apple_nhi_cio_prepare(struct apple_nhi *anhi);
int apple_nhi_cio_suspend(struct apple_nhi *anhi);
int apple_nhi_cio_resume(struct apple_nhi *anhi);
void apple_nhi_cio_complete(struct apple_nhi *anhi);

#endif
