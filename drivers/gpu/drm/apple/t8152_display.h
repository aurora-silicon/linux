/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * The T8152 (Mac mini J873g) DisplayPort hardware behind a DCP's DPTX port
 * that no subsystem driver covers yet: the ATC PHYs' DisplayPort lanes and
 * their display crossbar route (t8152_atc.c), the HDMI port's dedicated
 * DisplayPort PHY and PS190 converter (t8152_hdmi.c), the AP's DisplayPort
 * AUX controllers that read the sink's EDID (t8152_aux.c), and the DPTX port
 * service the DCP firmware calls into for the PHY (t8152_dptx.c). The rear
 * USB-C ports' DisplayPort alt mode state comes from their Type-C port
 * driver, through the ports' shared display switches (t8152_typec.c).
 *
 * Interim: the ATC DisplayPort mode moves to drivers/phy/apple/atc.c and the
 * choice of port with DP alt mode to the Type-C route layer of dcp-fabric.c,
 * each in its own change. Until then these files program the registers
 * themselves, for the iBoot interface DCPs of iomfb_iboot.c alone.
 */
#ifndef __APPLE_T8152_DISPLAY_H__
#define __APPLE_T8152_DISPLAY_H__

#include <linux/types.h>
#include <drm/display/drm_dp.h>

struct apple_dcp;
struct apple_epic_service_ops;
struct device;
struct device_node;
struct gpio_desc;
struct t8152_atc_port;
struct t8152_display;
struct t8152_hdmi;
struct t8152_typec;

/* SET_DRIVE_SETTINGS and GET_DRIVE_SETTINGS records, one per lane */
struct t8152_drive_settings {
	__le32 format;
	__le32 voltage;
	__le32 pre_emphasis;
} __packed;

/* The PHY behind the DCP's DPTX port; link rates in DPCD units. */
struct t8152_phy_ops {
	int (*activate)(struct t8152_display *disp);
	int (*deactivate)(struct t8152_display *disp);
	int (*set_link_rate)(struct t8152_display *disp, u32 rate);
	/* optional */
	int (*set_lane_count)(struct t8152_display *disp, u32 lanes);
	u32 (*max_lane_count)(struct t8152_display *disp);
	int (*set_drive)(struct t8152_display *disp,
			 const struct t8152_drive_settings *settings, u32 count);
	int (*set_route)(struct t8152_display *disp, bool enable);
	/* optional: plug orientation for the next activation */
	void (*set_orientation)(struct t8152_display *disp, bool flipped);
	/* optional: the sink's EDID, returns its length */
	int (*read_edid)(struct t8152_display *disp, u8 *buf, size_t size);
	/*
	 * optional: 1 with a sink on one of the PHY's ports, 0 without; the
	 * port it found is taken by select() in the plug path
	 */
	int (*detect)(struct t8152_display *disp, bool *flipped);
	int (*select)(struct t8152_display *disp);
	/* optional: the sink is gone and its link released */
	void (*sink_gone)(struct t8152_display *disp);
	u32 max_link_rate;
};

/* The DPTX port state the firmware's calls set and read back. */
struct t8152_port {
	u32 link_rate;
	u32 lanes;
	/* the drive settings the firmware set last, for GET_DRIVE_SETTINGS */
	struct t8152_drive_settings drive[4];
	u32 drive_count;
	/* crossbar was borrowed (e.g. for EDID) after link training; force retrain */
	bool needs_retrain;
};

/* An AP DisplayPort AUX controller, and its output select */
struct t8152_aux {
	void __iomem *regs;
	void __iomem *ps;
	u32 sel;
};

/* The DisplayPort side of one DCP */
enum t8152_hbr3_state {
	T8152_HBR3_OFF,
	T8152_HBR3_READY,
	T8152_HBR3_SET,
	T8152_HBR3_FAILED,
};

struct t8152_display {
	struct apple_dcp *dcp;
	struct device *dev;
	/* display crossbar UFP endpoint of the DCP; DPTX port 0 */
	u32 dp_source;
	/* display crossbar DFP endpoint the DCP drives */
	u32 dcp_output;
	u32 die;

	const struct t8152_phy_ops *phy;
	void *phy_priv;
	/* optional sink HPD line (HDMI); the last level seen */
	struct gpio_desc *hpd_gpio;
	int hpd;
	/* the sink pulsed HPD low->high while connected (e.g. wake from sleep) */
	bool hpd_bounced;
	/* USB-C: plug and HPD come from the ports' display switches */
	bool usbc;
	struct t8152_typec *typec;
	/* HDMI PHY: DCPEXT0's, or the main DCP's on an HDMI-only boot */
	bool hdmi;
	/*
	 * The HDMI port of the shared ports when the bootloader brought HDMI
	 * up on no DCP: taken while this DCP drives no USB-C display, with
	 * the USB-C PHY kept to switch back.
	 */
	struct t8152_hdmi *hdmi_port;
	bool on_hdmi;
	const struct t8152_phy_ops *usbc_phy;
	void *usbc_phy_priv;
	u32 usbc_output;

	struct t8152_port port[2];

	/* Receiver caps from the current, unpowered USB-C EDID probe. */
	bool probe_dp;
	u8 dpcd[DP_RECEIVER_CAP_SIZE];
	bool probe_dsc;
	u8 dsc[DP_DSC_RECEIVER_CAP_SIZE];
	u8 fec;

	/* KMS qualifies the receiver, DPTX programs the PHY asynchronously. */
	enum t8152_hbr3_state hbr3;
};

static inline bool t8152_hbr3_enabled(const struct t8152_display *d)
{
	enum t8152_hbr3_state state = READ_ONCE(d->hbr3);

	return (state == T8152_HBR3_READY || state == T8152_HBR3_SET) &&
	       d->usbc && !d->hdmi && !d->on_hdmi;
}

/* A deliberate stop ends this training, but does not clear a real fault. */
static inline void t8152_hbr3_idle(struct t8152_display *d)
{
	cmpxchg(&d->hbr3, T8152_HBR3_SET, T8152_HBR3_READY);
}

/* A rate request alone cannot qualify the higher payload budget. */
static inline u32 t8152_mode_rate(const struct t8152_display *d)
{
	if (READ_ONCE(d->hbr3) == T8152_HBR3_SET && d->usbc && !d->hdmi && !d->on_hdmi &&
	    READ_ONCE(d->port[0].link_rate) == DP_LINK_BW_8_1 &&
	    READ_ONCE(d->port[0].lanes) == 4)
		return DP_LINK_BW_8_1;
	return d->phy->max_link_rate;
}

/* HPD pulses and software-initiated retries must not reopen a failed rate. */
static inline void t8152_hbr3_reset(struct t8152_display *d, bool unplugged)
{
	enum t8152_hbr3_state state = READ_ONCE(d->hbr3);

	while (unplugged || state != T8152_HBR3_FAILED)
		if (try_cmpxchg(&d->hbr3, &state, T8152_HBR3_OFF))
			break;
}

void t8152_block_hbr3(struct t8152_display *disp, const char *reason);
void t8152_atc_probe_hbr3(struct t8152_display *disp);
int t8152_aux_read_receiver(struct t8152_aux *aux, u8 *caps);

/* t8152_atc.c */
int t8152_atc_boot_link(struct device *dev);
int t8152_atc_init(struct t8152_display *disp);
bool t8152_atc_boot_sink_unknown(struct t8152_display *disp);
bool t8152_atc_release(struct t8152_display *disp);
int t8152_atc_port_boot_source(struct device_node *np);
struct t8152_atc_port *t8152_atc_hdmi_init(struct t8152_display *disp,
					   struct device_node *hdmi_np,
					   struct device_node *port_np,
					   bool adopt);
u32 t8152_atc_port_dfp(const struct t8152_atc_port *port);
void t8152_atc_port_reset(struct t8152_atc_port *port);
int t8152_atc_port_activate(struct t8152_display *disp,
			    struct t8152_atc_port *port);
int t8152_atc_port_deactivate(struct t8152_display *disp,
			      struct t8152_atc_port *port);
int t8152_atc_port_set_link_rate(struct t8152_display *disp,
				 struct t8152_atc_port *port, u32 rate);
int t8152_atc_port_set_route(struct t8152_display *disp,
			     struct t8152_atc_port *port, bool enable);
int t8152_atc_port_set_drive(struct t8152_display *disp,
			     struct t8152_atc_port *port,
			     const struct t8152_drive_settings *settings,
			     u32 count);
int t8152_atc_port_read_edid(struct t8152_display *disp,
			     struct t8152_atc_port *port, u8 *buf,
			     size_t size);

/* t8152_hdmi.c */
struct device_node *t8152_hdmi_node(void);
int t8152_hdmi_source(struct device_node *np);
int t8152_hdmi_init(struct t8152_display *disp, struct device_node *np);
int t8152_hdmi_port_init(struct t8152_display *disp, struct device_node *np);
int t8152_hdmi_port_poll(struct t8152_display *disp);
struct gpio_desc *t8152_hdmi_hpd_line(struct t8152_display *disp);
void t8152_hdmi_port_reset(struct t8152_display *disp);

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
struct kunit;
void t8152_hdmi_test_bind_owner(struct kunit *test, struct t8152_display *disp,
				int (*read_hpd)(struct gpio_desc *));
#endif

/* t8152_aux.c */
void t8152_aux_probe(struct t8152_display *disp, struct t8152_aux *aux,
		     u32 sel, struct device_node *np);
int t8152_aux_init(struct t8152_display *disp, struct t8152_aux *aux);
int t8152_aux_read_edid(struct t8152_display *disp, struct t8152_aux *aux,
			u8 *buf, size_t size);

/* t8152_typec.c, a module of its own */
int t8152_typec_init(struct t8152_display *disp,
		     void (*changed)(struct t8152_display *disp));
int t8152_typec_sink(struct t8152_display *disp, u32 index, bool *flipped,
		     u32 *lanes);
u32 t8152_typec_hpd_seq(struct t8152_display *disp, u32 index);

/* t8152_dptx.c */
extern const struct apple_epic_service_ops t8152_dptx_port_ops;
int t8152_dptx_connect(struct t8152_display *disp, unsigned int port);
int t8152_dptx_disconnect(struct t8152_display *disp, unsigned int port);
int t8152_dptx_set_hpd(struct t8152_display *disp, unsigned int port, bool hpd);
int t8152_dptx_sink_irq(struct t8152_display *disp, unsigned int port);

#endif
