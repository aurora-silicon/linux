/* SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause */
/*
 * Apple Type-C PHY driver: state, register helpers and functions shared by the
 * files of the phy-apple-atc module.
 *
 * Copyright (C) The Asahi Linux Contributors
 * Copyright 2026 Aurora Silicon
 */
#ifndef _APPLE_ATC_INTERNAL_H
#define _APPLE_ATC_INTERNAL_H

#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/io.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/reset-controller.h>
#include <linux/types.h>
#include <linux/workqueue.h>

struct apple_tunable;
struct dev_pm_domain_list;
struct device;
struct device_node;
struct phy;
struct phy_configure_opts_dp;
struct phy_provider;
struct resource;

#define ACIOPHY_DP_PCLK_STAT 0x7044

/* T8122 AUX channel block */
#define ATC_T8122_AUX_CTRL 0x16000
#define ATC_T8122_AUX_PWR 0x16400

/* T8152 lane power controls in the always-on top block (ACIOPHY_TOP_AON_BLK) */
#define ACIOPHY_T8152_AON_LANE(n) (0x1e18 + 4 * (n))
#define ACIOPHY_T8152_AON_LANE0 ACIOPHY_T8152_AON_LANE(0)
#define ACIOPHY_T8152_AON_LANE_CLAMP_EN BIT(0)
#define ACIOPHY_T8152_AON_LANE_SLEEP_SMALL BIT(1)
#define ACIOPHY_T8152_AON_LANE_SLEEP_BIG BIT(2)
#define ACIOPHY_T8152_AON_LANE_AHB_RESET_N BIT(5)

#define ACIOPHY_T8152_AON_SLEEP_CTRL2 0x1e24
#define ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_SLEEP_BIG BIT(6)
#define ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_SLEEP_SMALL BIT(8)
#define ACIOPHY_T8152_AON_SLEEP_CTRL2_AUX_CLAMP_EN BIT(10)
#define ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_SMALL(n) BIT(12 + 2 * (n))
#define ACIOPHY_T8152_AON_SLEEP_CTRL2_RXA_LFPS_BIG(n) BIT(16 + 2 * (n))

enum atcphy_lane_mode {
	ACIOPHY_LANE_MODE_USB4 = 0,
	ACIOPHY_LANE_MODE_USB3 = 1,
	ACIOPHY_LANE_MODE_DP = 2,
	ACIOPHY_LANE_MODE_OFF = 3,
};

/* The controller's DARTs the PHY saves and restores around its power for a sleep */
#define ATCPHY_SLEEP_DARTS 4

enum atcphy_generation {
	ATCPHY_GENERATION_T8103,
	ATCPHY_GENERATION_T8122,
	ATCPHY_GENERATION_T8132,
	ATCPHY_GENERATION_T8152,
};

enum atcphy_dp_link_rate {
	ATCPHY_DP_LINK_RATE_RBR,
	ATCPHY_DP_LINK_RATE_HBR,
	ATCPHY_DP_LINK_RATE_HBR2,
	ATCPHY_DP_LINK_RATE_HBR3,
};

/**
 * enum atcphy_pipehandler_state - States of the PIPE mux interface ("pipehandler")
 * @ATCPHY_PIPEHANDLER_STATE_DUMMY: "Dummy PHY" (disables USB3, USB2 only)
 * @ATCPHY_PIPEHANDLER_STATE_USB3: USB3 directly connected to the Type-C port
 * @ATCPHY_PIPEHANDLER_STATE_USB4: USB3 tunneled via USB4/Thunderbolt
 *
 * DWC3's USB3 PIPE interface is connected to a multiplexer inside this PHY
 * which can switch between a dummy state (which effectively disables any USB3
 * support and falls back to USB2 only operation via the separate ULPI interface),
 * a USB3 state (for regular USB3 or USB3+DisplayPort operation) and a USB4 state
 * (for USB3 tunneled via USB4/Thunderbolt).
 */
enum atcphy_pipehandler_state {
	ATCPHY_PIPEHANDLER_STATE_DUMMY,
	ATCPHY_PIPEHANDLER_STATE_USB3,
	ATCPHY_PIPEHANDLER_STATE_USB4,
};

/**
 * enum atcphy_mode - Operating modes of the PHY
 * @APPLE_ATCPHY_MODE_OFF: all PHYs powered off
 * @APPLE_ATCPHY_MODE_USB2: Nothing on the four SS lanes (i.e. USB2 only on D-/+)
 * @APPLE_ATCPHY_MODE_USB3: USB3 on two lanes, nothing on the other two
 * @APPLE_ATCPHY_MODE_USB3_DP: USB3 on two lanes and DisplayPort on the other two
 * @APPLE_ATCPHY_MODE_TBT: Thunderbolt on all lanes
 * @APPLE_ATCPHY_MODE_USB4: USB4 on all lanes
 * @APPLE_ATCPHY_MODE_DP: DisplayPort on all lanes
 */
enum atcphy_mode {
	APPLE_ATCPHY_MODE_OFF,
	APPLE_ATCPHY_MODE_USB2,
	APPLE_ATCPHY_MODE_USB3,
	APPLE_ATCPHY_MODE_USB3_DP,
	APPLE_ATCPHY_MODE_TBT,
	APPLE_ATCPHY_MODE_USB4,
	APPLE_ATCPHY_MODE_DP,
};

enum atcphy_lane {
	APPLE_ATCPHY_LANE_0,
	APPLE_ATCPHY_LANE_1,
};

/* Link rate configuration, field names are taken from XNU debug output or register names */
struct atcphy_dp_link_rate_configuration {
	u16 freqinit_count_target;
	u16 fbdivn_frac_den;
	u16 fbdivn_frac_num;
	u16 pclk_div_sel;
	u8 lfclk_ctrl;
	u8 vclk_op_divn;
	bool plla_clkout_vreg_bypass;
	bool txa_ldoclk_bypass;
	bool txa_div2_en;
};

/* Crossbar and lane configuration */
struct atcphy_mode_configuration {
	u32 crossbar;
	u32 crossbar_dp_single_pma;
	bool crossbar_dp_both_pma;
	enum atcphy_lane_mode lane_mode[2];
	bool dp_lane[2];
	bool set_swap;
};

struct apple_atcphy;

/**
 * struct atcphy_hw - SoC-specific PHY description
 * @configure_post_tunable: Generation-specific setup after the tunables, if any
 * @gen: Register programming generation
 * @aciophy_lane_mode: Lane mode register offset, or zero to leave the lane
 *                     mode alone (T8152 sets its lanes up through the crossbar)
 * @aciophy_crossbar: Crossbar register offset
 * @cfg_offset: Offset of the power and reset block (ATCPHY_POWER_CTRL,
 *              ATCPHY_POWER_STAT, ATCPHY_MISC) from where those definitions
 *              place it
 * @sync_reset: Register whose bit 0 is the reset the PHY's power-up releases
 *              first and its power-down asserts last, instead of
 *              ATCPHY_MISC_RESET_N, or zero
 * @lane_swap: Lane swap bit in ATCPHY_MISC, or zero for ATCPHY_MISC_LANE_SWAP
 * @cio_lane_swap: CIO (USB4) mode sets @lane_swap for a reversed plug as well,
 *                 next to the swapped crossbar
 * @typec_cio_only: On a Type-C port the PHY runs only CIO (USB4) mode, see
 *                  apple_atcphy.cio_only
 * @has_usb4: A USB4/Thunderbolt controller sits behind the PHY
 * @usb2_only: Uses the USB2 subset unless its banked SuperSpeed resources exist
 * @usb2phy_sig_host: Host role field mask, or zero for the original layout
 * @pipe_mux_clk: PIPE clock selection field mask
 * @pipe_mux_data: PIPE data selection field mask
 * @has_usb2phy_reg: The PHY has the secondary eUSB2 register bank (T8140)
 * @has_t8140_dp: Uses the T8140 DisplayPort tunable bundle
 * @optional_tunables: The bootloader may leave out the common-a tunables (T8122
 *                     has none) and the SuperSpeed tunables (an older loader
 *                     copies no T8152 ones); the PHY still probes, and USB2
 *                     works without the latter
 * @park_pipe_unlocked: A stopped controller may park without a PIPE handshake
 * @clear_boot_hold: Release the boot PIPE hold before dummy backend selection
 * @pipe_lock_unacked: The PIPE handler takes the lock request but never
 *                     acknowledges it, so the PIPE changes under the request
 *                     without waiting for the acknowledge
 * @dp_banked_tunables: DisplayPort requires separate LIOA/common calibration
 * @dp_t8122: DisplayPort runs the T8122 AUX, AUSPLL and lane sequences
 * @park_dummy_phy: Enable the dummy PIPE backend whenever the PIPE is parked on
 *                  it; the lock handshake that starts the next PIPE change is
 *                  only acknowledged while it runs
 * @restore_after_pd_off: The PHY's power domain may be switched off in system
 *                        sleep, or at runtime with @idle_power_off, which
 *                        resets the block; bring the tracked state back once
 *                        the domain is on again
 * @sleep_drops_common: Deep sleep lowers the common power domain behind
 *                      genpd's back, so resume must mark @pd_was_off even
 *                      without a genpd power-off notification
 * @idle_power_off: Default-enable runtime idle power-off even when the DT
 *                  node lacks @apple,idle-power-off (for older T8132 DTs);
 *                  other PHYs with @restore_after_pd_off require
 *                  @apple,idle-power-off, and the DT power-domain hierarchy
 *                  must still allow power-off, see atcphy_rpm_get()
 * @no_ss_device: No SuperSpeed device mode. .validate refuses PHY_MODE_USB_DEVICE
 *                on the USB3 PHY, so that the controller sets itself up as a
 *                high-speed device, and a device role keeps the lanes off USB3
 *                (usb2_device in struct apple_atcphy)
 */
struct atcphy_hw {
	void (*configure_post_tunable)(struct apple_atcphy *, enum atcphy_mode);
	enum atcphy_generation gen;
	int aciophy_lane_mode;
	int aciophy_crossbar;
	u32 cfg_offset;
	u32 sync_reset;
	u32 lane_swap;
	bool cio_lane_swap;
	bool typec_cio_only;
	bool has_usb4;
	bool usb2_only;
	u32 usb2phy_sig_host;
	u32 pipe_mux_clk;
	u32 pipe_mux_data;
	bool has_usb2phy_reg;
	bool optional_tunables;
	bool has_t8140_dp;
	bool dp_t8122;
	bool dp_banked_tunables;
	bool park_pipe_unlocked;
	bool park_dummy_phy;
	bool clear_boot_hold;
	bool pipe_lock_unacked;
	bool restore_after_pd_off;
	bool sleep_drops_common;
	bool idle_power_off;
	bool no_ss_device;
};

enum atcphy_t8132_bank {
	T8132_AXI2AF,
	T8132_LIOA,
	T8132_FABRIC,
	T8132_CONFIG,
	T8132_COMMON,
	T8132_EFUSE,
	T8132_NR_BANKS,
};

/* CIO (USB4/Thunderbolt) calibration, applied in this order. */
enum atcphy_t8132_cio_tunable {
	T8132_CIO_AXI2AF,
	T8132_CIO_LIOA,
	T8132_CIO_FABRIC,
	T8132_CIO_CONFIG,
	T8132_CIO_COMMON,
	T8132_CIO_LANE0_DFLT,
	T8132_CIO_LANE0_EQA,
	T8132_CIO_LANE1_DFLT,
	T8132_CIO_LANE1_EQA,
	T8132_CIO_POST,
	T8132_CIO_NR,
};

struct atcphy_cio_sleep {
	bool prepared, changed, off, restored;
	enum atcphy_mode mode;
	bool swap;
	u32 misc, lane_mode, crossbar;
	u8 clock_users, clock_rate[2];
	unsigned int clock_source[2];
};

/**
 * struct apple_atcphy - Apple Type-C PHY device struct
 * @np: Device node pointer
 * @dev: Device pointer
 * @tunables: Firmware-provided tunable parameters
 * @tunables.axi2af: AXI to AF interface tunables
 * @tunables.common: Common tunables for all lanes
 * @tunables.lane_usb3: USB3 lane-specific tunables
 * @tunables.lane_dp: DisplayPort lane-specific tunables
 * @tunables.lane_usb4: USB4 lane-specific tunables
 * @tunables.dp_common_pre: T8140 DisplayPort common setup
 * @tunables.dp_lpdptx: T8140 DisplayPort LPDPTX setup
 * @tunables.dp_common_post: T8140 DisplayPort common completion
 * @tunables.usb2phy_reg_dflt: Defaults for the secondary eUSB2 register bank
 * @hw: SoC-specific PHY description
 * @ss_tunables: The complete SuperSpeed tunable set was supplied
 * @dp_tunables: T8140 has its complete DP bundle, or T8122 its common calibration
 * @aux_power_requested: AUX power-up began and needs matching shutdown
 * @mode_dirty: Mode transition needs cleanup before it can be retried
 * @pipe_dirty: @mode_dirty was set only by a PIPE/BIST failure (lanes are clean)
 * @dp_idle_pmas: J700 PMAs with an incomplete routing idle sequence
 * @dp_owned_pmas: J700 PMAs requiring main-link cleanup
 * @dp_usb_context_valid: Physical PMAs retaining their pre-DP USB field values
 * @dp_usb_context_dirty: PMAs whose static fields were programmed by DP
 * @usb_off_pending: Failed full OFF must finish before a new powered epoch
 * @usb_off_drained: Masked recovery data was discharged before OFF began
 * @pipe_pending: PIPE handoff still requires acknowledged dummy parking
 * @dp_usb_context: Saved bits from the public per-PMA DP write masks
 * @dp_spread_spectrum: J700 main-link spread-spectrum state
 * @dp_presets: Firmware-derived per-rate drive presets
 * @dp_presets_valid: Firmware supplied each drive-preset table
 * @dp_only: A DisplayPort-only instance without a USB side, such as the PHY
 *           behind the T6030 HDMI port; it maps only its core window
 * @fixed_usb2: The USB2 pairs go to a fixed hub on the USB controller, which
 *              stays in host mode; the PHY provides USB2 from probe on
 * @fixed_usb3: The SuperSpeed lanes go straight to a USB3 device or hub, with
 *              no Type-C mux in between (apple,fixed-usb3): the PHY runs USB3
 *              on lane 0 from probe on and provides only the USB3 PHY of the
 *              controller, which is a host; its USB2 side and its reset are
 *              left to the bootloader
 * @fixed_ss: The SuperSpeed lanes of a fixed-hub port go to that hub as well,
 *            in the lane configuration and orientation of apple,lane-config
 *            and apple,plug-orientation; the PHY runs them from probe on and
 *            routes the PIPE to them before the controller leaves reset
 * @cio_only: A Type-C port on which the PHY runs CIO (USB4) mode alone
 *            (atcphy_hw.typec_cio_only): its DisplayPort mode is the display
 *            driver's, which powers the DP PHY while it drives the PHY itself,
 *            and its USB2 side is left to the bootloader. See
 *            atcphy_cio_mux_set().
 * @cio_pds: The power domains of a @cio_only PHY, in power-up order
 * @cio_powered: The PHY holds @cio_pds for CIO mode
 * @display_owned: The display driver drives a @cio_only PHY and holds @cio_pds
 *                 through the DP PHY, or the bootloader left it driving a
 *                 display, which the display driver takes over
 * @usb2_follows_mux: The port has a Type-C mux: the USB2 side of a @cio_only PHY
 *                    is let go only once the mux has routed the lanes
 * @usb2_partner: The Type-C mux last had a partner with a data connection
 * @usb2_need_reset: The USB2 side is isolated: reset it when the mux is done with
 *                   the next partner
 * @usb2_before_lanes: The USB2 side was let go although the lanes could not be
 *                     routed: reset it once they are
 * @typec_mode: Mode the Type-C mux last asked for, or the mode of fixed
 *              SuperSpeed lanes; a fixed-hub port returns to it when the PHY is
 *              brought back up after a power-off
 * @host_active: dwc3 has selected host mode on the USB3 PHY; a fixed-hub port
 *               then routes the PIPE itself on later Type-C mode changes
 * @dwc3_running: dwc3 is out of the reset this PHY provides, in either role; follows
 *                the reset controller's assert/deassert only, not the register (the
 *                sleep hibernation steps toggle DWC3_RESET_N within one controller run)
 * @usb_sleep_reset: A Type-C port's controller is held in reset for a system sleep, see
 *                   apple_atcphy_usb_sleep()
 * @usb_sleep_ret: What kept the PHY from being set up again after @usb_sleep_reset, or 0
 * @usb3_port_off: The SuperSpeed root port of a fixed-hub controller was powered
 *                 off for a PIPE or lane change and is not powered on again yet
 * @usb3_port_work: Retries the power-on of @usb3_port_off after a USB failure
 * @usb3_port_retries: Retries left for @usb3_port_work
 * @pipe_retry_work: Retries the PIPE handoff that a fixed-hub host's start left owed
 * @pipe_retries: Retries left for @pipe_retry_work
 * @sleep_finish_work: Ends a sleep for the controller, outside its device lock
 * @sleep_finish_kept: Whether the controller kept its state, for @sleep_finish_work
 * @mode: Current PHY operating mode
 * @swap_lanes: True if lanes must be swapped due to cable orientation
 * @dp_link_rate: DisplayPort link rate
 * @pipe_state: Backend the PIPE mux ("pipehandler") is routed to
 * @tunnel_dual_stream: This PHY connector has qualified dual-stream tunnel wiring
 * @tunnel_clock_on: True while the DisplayPort-over-Thunderbolt pixel clock runs
 * @tunnel_stop_pending: The last DP IN requested a stop that did not complete
 * @tunnel_attempted: A T602X tunnel clock setup has been attempted
 * @tunnel_saved: T602X PHY registers have been saved for tunnel teardown
 * @tunnel_saved_regs: Original values of the T602X tunnel clock registers
 * @tunnel_rate: DP link rate code the t8103 tunnel pixel clock is set up for
 * @tunnel_users: DP IN adapters (BIT(dpin)) whose tunnel pixel clock runs; on
 *	t8103 and t600x both share the one clock
 * @tunnel_dpin_rate: DP link rate code each T602X/T6030 DP IN clock runs at
 * @tunnel_source: T6030 display source owning each DP IN clock
 * @dp_t8122: DisplayPort state of a T8122 generation PHY
 * @dp_t8122.aux: The AUX channel block is powered
 * @dp_t8122.pll: The AUSPLL runs for the DisplayPort main link
 * @dp_t8122.pairs: Lane pairs (bit mask) whose DisplayPort transmitters run
 * @dp_t8122.rate: Main link rate in Mb/s per lane, 0 while stopped
 * @pipe_state: Backend the PIPE mux ("pipehandler") is routed to
 * @t8103_dummy_pending: A live T8103-generation handoff still needs its unlock ACK
 * @t8103_usb3_retry: USB3 routing owed after a deferred role or parked lane change
 * @t8103_usb3_workaround: Base M1 admission for the USB3 handoff workaround
 * @pd_nb: Power domain notifier, registered with restore_after_pd_off
 * @pd_was_off: The power domain was switched off since the state was last
 *              brought back; set from the notifier, cleared under @lock
 * @pd_state_forgotten: Cached state lost on @pd_was_off was already forgotten
 * @idle_rpm: An idle PHY runtime-suspends, see atcphy_rpm_get()
 * @rpm_held: A runtime PM reference is held while busy, see atcphy_rpm_busy();
 *            under @lock
 * @pd_hold: Second, syscore, consumer of the PHY's own power domain, so that a
 *           CIO-mode port can keep the domain on across suspend-to-idle and
 *           hibernation freeze/thaw, see atcphy_cio_can_hold()
 * @pd_hold_sleep: This suspend-to-idle keeps the domain on through @pd_hold;
 *                 under @lock
 * @pd_hold_released: @pd_hold is counted as suspended for this system sleep;
 *                    under @lock
 * @regs: Memory-mapped registers
 * @regs.core: Core registers
 * @regs.axi2af: AXI to Apple Fabric interface registers
 * @regs.usb2phy: USB2 PHY registers
 * @regs.usb2phy_reg: Secondary eUSB2 register bank (T8140)
 * @regs.pipehandler: USB3 PIPE interface ("pipehandler") registers
 * @regs.lpdptx: DisplayPort registers
 * @res: Resources for memory-mapped registers, used to verify that tunables aren't out of bounds
 * @res.core: Core register resource
 * @res.lpdptx: DisplayPort register resource
 * @res.axi2af: AXI to Apple Fabric interface resource
 * @res.usb2phy_reg: Secondary eUSB2 register bank resource
 * @phys: PHY instances
 * @phys.usb2: USB2 PHY instance
 * @phys.usb3: USB3 PHY instance
 * @phys.dp: DisplayPort PHY instance
 * @usb2_repeater: Optional external eUSB2 to USB 2.0 repeater
 * @phy_provider: PHY provider instance
 * @rcdev: Reset controller device
 * @lock: Mutex for synchronizing register access across PHY, Type-C switch/mux and reset controller
 */
struct apple_atcphy {
	struct device_node *np;
	struct device *dev;

	struct {
		struct apple_tunable *axi2af;
		struct apple_tunable *common[2];
		struct apple_tunable *lane_usb3[2];
		struct apple_tunable *lane_dp[2];
		struct apple_tunable *lane_usb4[2];
		struct apple_tunable *usb2phy_reg_dflt;
		struct apple_tunable *usb3_dp;
		struct apple_tunable *dp_lioa;
		struct apple_tunable *dp_common_config;
		struct apple_tunable *dp_common_pre;
		struct apple_tunable *dp_lpdptx;
		struct apple_tunable *dp_common_post;
	} tunables;

	const struct atcphy_hw *hw;
	/* T8132 keeps USB2 support when its optional SuperSpeed banks are absent. */
	bool t8132_ss;
	/*
	 * No SuperSpeed device mode (hw->no_ss_device): while the controller
	 * holds the device role, the lanes run USB2 instead of a partner's
	 * SuperSpeed mode. Cleared when the USB3 PHY powers off or the
	 * controller switches to host mode.
	 */
	bool usb2_device;
	/* Only this driver's admitted common-power epoch may be stopped. */
	bool t8132_common_owned;
	/* A touched failure has no qualified partial rollback or retry. */
	bool t8132_failed;
	bool t8132_suspended;
	/* T8132: the board wires this port for DisplayPort alt mode */
	bool t8132_dp_alt;
	struct atcphy_cio_sleep cio_sleep;
	/*
	 * Its router's owner takes the CIO sleep for the suspend-to-idle being entered, as for
	 * a deep sleep: see apple_atcphy_cio_sleep_plan().
	 */
	bool cio_sleep_planned;
	/*
	 * T8132: the USB4 router carries a USB3 tunnel for this port's controller, see
	 * apple_atcphy_cio_usb3_tunnel(). Only meaningful in CIO; cleared when the PHY leaves it.
	 */
	bool cio_usb3_tunnel;
	struct {
		void __iomem *regs;
		struct resource *resource;
		struct apple_tunable *tunable;
	} t8132_banks[T8132_NR_BANKS];
	struct apple_tunable *t8132_cio[T8132_CIO_NR];
	bool cio_tunables;
	bool ss_tunables;
	bool usb3_tunables;
	bool dp_tunables;
	bool aux_power_requested;
	bool mode_dirty;
	bool pipe_dirty;
	u8 dp_idle_pmas;
	u8 dp_owned_pmas;
	u8 dp_usb_context_valid, dp_usb_context_dirty;
	u32 dp_usb_context[2][27];
	bool usb_off_pending, usb_off_drained, pipe_pending;
	bool dp_spread_spectrum;
	u32 dp_presets[5][16];
	bool dp_presets_valid[5];
	bool dp_only;
	bool fixed_usb2;
	bool fixed_usb3;
	bool fixed_ss;
	bool cio_only;
	struct dev_pm_domain_list *cio_pds;
	bool cio_powered;
	bool display_owned;
	bool dp_usb3_wanted;
	bool dp_usb3_active;
	u8 dp_lanes;
	u8 dp_usb3_lane;
	enum atcphy_mode typec_mode;
	bool host_active;
	bool dwc3_running;
	bool usb_sleep_reset;
	int usb_sleep_ret;
	/*
	 * The controller sleeps in place for this system sleep, the SuperSpeed side is checked
	 * against the mux after it, and the controller is in hibernation now.
	 */
	bool sleep_in_place;
	bool sleep_ss_down;
	bool hibernated;
	int sleep_ret;
	/* Going through hibernation failed on this boot: the controller stops from now on. */
	bool sleep_no_keep;
	/*
	 * What macOS's controller driver takes down after the hibernation and brings up at
	 * the wake: the controller's DARTs, the PHY's power domain and that domain's parent,
	 * and the fabric bridge bits around the parent. Found at probe; this sleep took them
	 * down.
	 */
	bool sleep_power;
	bool sleep_powered_down;
	/* They didn't come back on: nothing in them may be touched until a reboot. */
	bool sleep_dead;
	struct device *sleep_darts[ATCPHY_SLEEP_DARTS];
	unsigned int sleep_ndarts;
	struct device_node *pd_usb, *pd_common, *pd_aon;
	u32 *bridge_gate;
	u32 *bridge_saved;
	unsigned int bridge_count;
	bool bridge_gated;
	bool usb3_port_off;
	struct delayed_work usb3_port_work;
	unsigned int usb3_port_retries;
	struct delayed_work pipe_retry_work;
	unsigned int pipe_retries;
	struct work_struct sleep_finish_work;
	struct completion sleep_finish_done;
	bool sleep_finish_kept;
	enum atcphy_mode mode;
	int dp_link_rate;
	bool swap_lanes;
	enum atcphy_pipehandler_state pipe_state;
	bool t8103_dummy_pending;
	bool t8103_usb3_retry;
	bool t8103_usb3_workaround;
	bool usb2_need_reset;
	bool usb2_before_lanes;
	bool usb2_partner;
	bool usb2_follows_mux;

	struct notifier_block pd_nb;
	bool pd_was_off;
	bool pd_state_forgotten;
	bool idle_rpm;
	bool rpm_held;
	struct device *pd_hold;
	bool pd_hold_sleep;
	bool pd_hold_released;

	bool tunnel_dual_stream;
	bool tunnel_clock_on;
	bool tunnel_stop_pending;
	/* The clock block was reset by a CIO sleep and no clock start has run since. */
	bool tunnel_ack_stale;
	bool tunnel_attempted, tunnel_saved;
	u32 tunnel_saved_regs[12];
	u8 tunnel_rate;
	u8 tunnel_users;
	u8 tunnel_dpin_rate[2];
	unsigned int tunnel_source[2]; /* T6030 source owning each DP IN clock */

	struct {
		bool aux;
		bool pll;
		u8 pairs;
		unsigned int rate;
	} dp_t8122;

	struct {
		u8 lanes;
		unsigned int rate;
	} dp_t8152;

	struct {
		void __iomem *core;
		void __iomem *axi2af;
		void __iomem *usb2phy;
		void __iomem *usb2phy_reg;
		void __iomem *usb2evt;
		void __iomem *pipehandler;
		void __iomem *lpdptx;
		void __iomem *pwrctl;
		void __iomem *lioa;
		void __iomem *dp_clock;
	} regs;

	struct {
		struct resource *core;
		struct resource *lpdptx;
		struct resource *lioa;
		struct resource *axi2af;
		struct resource *usb2phy_reg;
	} res;

	struct {
		struct phy *usb2;
		struct phy *usb3;
		struct phy *dp;
	} phys;
	struct phy *usb2_repeater;
	struct phy_provider *phy_provider;

	struct reset_controller_dev rcdev;

	struct mutex lock;
};

static inline void mask32(void __iomem *reg, u32 mask, u32 set)
{
	u32 value = readl(reg);

	value &= ~mask;
	value |= set;
	writel(value, reg);
}

static inline void core_mask32(struct apple_atcphy *atcphy, u32 reg, u32 mask, u32 set)
{
	mask32(atcphy->regs.core + reg, mask, set);
}

static inline void set32(void __iomem *reg, u32 set)
{
	mask32(reg, 0, set);
}

static inline void core_set32(struct apple_atcphy *atcphy, u32 reg, u32 set)
{
	core_mask32(atcphy, reg, 0, set);
}

static inline void clear32(void __iomem *reg, u32 clear)
{
	mask32(reg, clear, 0);
}

static inline void core_clear32(struct apple_atcphy *atcphy, u32 reg, u32 clear)
{
	core_mask32(atcphy, reg, clear, 0);
}

/* Readback only; callers hold the PHY mutex and keep the fixed host live. */
static inline u32 core_read32(struct apple_atcphy *atcphy, u32 reg)
{
	return readl(atcphy->regs.core + reg);
}

/* atc.c */
const struct atcphy_mode_configuration *atcphy_get_mode_config(struct apple_atcphy *atcphy,
							       enum atcphy_mode mode);
int atcphy_j700_pma_idle(struct apple_atcphy *atcphy, unsigned int lane);
int atcphy_restore_after_pd_off(struct apple_atcphy *atcphy);

/* atc-t8122-dp.c */

/*
 * How the T8132 lane start differs from the T8122 one; 0 is the T8122
 * sequence.
 */
#define ATC_T8132_DP_START_EQ BIT(0)	/* both blocks start at swing 0 / pre-emphasis 0 */
#define ATC_T8132_DP_VREF BIT(1)	/* RX VREF filter 3, held over both DTVREG enables */
#define ATC_T8132_DP_NO_LDOCLK_BYPASS BIT(2)	/* HBR3: no LDOCLK1 bypass in the TX start */

/**
 * struct atcphy_t8122_dp_rate - AUSPLL descriptor for one DisplayPort link rate
 * @link_rate: Link rate in Mb/s per lane
 * @freq_desc: AUSPLL_FREQ_DESC_A, _B and _C
 * @div2: The lane transmitters run their clock dividers (RBR only)
 */
struct atcphy_t8122_dp_rate {
	unsigned int link_rate;
	u32 freq_desc[3];
	bool div2;
};

const struct atcphy_t8122_dp_rate *atcphy_t8122_dp_rate(unsigned int link_rate);
int atcphy_t8122_dp_preset(unsigned int voltage, unsigned int pre, u32 *preset);
int atcphy_t8122_dp_lane_map(u8 pairs, unsigned int lane, unsigned int *pair, bool *tx);
void atcphy_t8122_dp_aux_on(void __iomem *core);
void atcphy_t8122_dp_aux_off(void __iomem *core);
bool atcphy_t8122_dp_aux_is_on(void __iomem *core);
void atcphy_t8122_dp_lane_pre_reset(void __iomem *core, unsigned int pair);
void atcphy_t8122_dp_lane_start(void __iomem *core, unsigned int pair, bool div2,
				unsigned int flags);
void atcphy_t8122_dp_lane_stop(void __iomem *core, unsigned int pair);
void atcphy_t8122_dp_lane_drive(void __iomem *core, unsigned int pair, bool tx, u32 preset);

/* atc-t8140-dp.c; atcphy_j700_dp_configure() takes the PHY lock */
int atcphy_j700_usb_capture(struct apple_atcphy *p, enum atcphy_mode mode);
int atcphy_j700_usb_restore(struct apple_atcphy *p, enum atcphy_mode mode);
int atcphy_j700_dp_idle_pending(struct apple_atcphy *p);
int atcphy_j700_dp_route(struct apple_atcphy *p, bool four_lanes);
int atcphy_j700_dp_stop(struct apple_atcphy *p);
int atcphy_j700_dp_configure(struct apple_atcphy *p, const struct phy_configure_opts_dp *o);

/* atc-t8152-dp.c; atcphy_t8152_dp_configure() takes the PHY lock */
int atcphy_t8152_dp_start(struct apple_atcphy *atcphy, enum atcphy_mode mode);
int atcphy_t8152_dp_stop(struct apple_atcphy *atcphy);
int atcphy_t8152_dp_teardown_boot(struct apple_atcphy *atcphy);
int atcphy_t8152_dp_configure(struct apple_atcphy *atcphy,
			      const struct phy_configure_opts_dp *opts);

/* atc-tunnel.c */
bool atcphy_t602x_phy(const struct device_node *np);
int atcphy_t602x_gate(bool own_wiring, u64 base, u64 size);

#endif
