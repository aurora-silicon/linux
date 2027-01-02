// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The DPTX port service of a T8152 iBoot interface DCP: the calls the
 * firmware makes into the AP for the PHY behind its DPTX port, and the
 * port's release and HPD calls.
 *
 * dptxep.c serves the same calls for the PHYs of the PHY framework, the
 * display crossbar mux and Thunderbolt tunnels. The T8152 PHYs are
 * programmed by t8152_atc.c and t8152_hdmi.c instead: their link rate,
 * lanes and drive settings are applied here, and the drive settings are
 * read back as they were set. The port's connect and display request are
 * dptxep.c's. Interim, until the T8152 PHYs are PHY framework providers
 * and dptxep.c can host this service.
 */

#include <linux/device.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "afk.h"
#include "dcp-internal.h"
#include "dptx-service.h"
#include "dptxep.h"
#include "t8152_display.h"

/* IOReturn values the firmware takes as call status */
#define KIO_RETURN_ERROR	0xe00002bcU
#define KIO_RETURN_BAD_ARG	0xe00002c2U
#define KIO_RETURN_UNSUPPORTED	0xe00002c7U
#define KIO_RETURN_NOT_READY	0xe00002d8U

static u32 dptx_max_link_rate(struct t8152_display *disp, struct t8152_port *port)
{
	if (port == &disp->port[0] && t8152_hbr3_enabled(disp))
		return LINK_RATE_HBR3;
	return disp->phy ? disp->phy->max_link_rate : LINK_RATE_HBR;
}

/* Never claim that a lower rate satisfied an HBR3 request. The DCP retries. */
void t8152_block_hbr3(struct t8152_display *disp, const char *reason)
{
	enum t8152_hbr3_state state = READ_ONCE(disp->hbr3);

	while (state == T8152_HBR3_READY || state == T8152_HBR3_SET) {
		if (try_cmpxchg(&disp->hbr3, &state, T8152_HBR3_FAILED)) {
			dev_dbg(disp->dev, "HBR3 disabled until disconnect: %s\n", reason);
			break;
		}
	}
}

/* Link reports can race a KMS power-off. Only fail an active request. */
static void dptx_hbr3_fault(struct t8152_display *disp, struct t8152_port *port,
			    const char *reason)
{
	if (port == &disp->port[0] &&
	    cmpxchg(&disp->hbr3, T8152_HBR3_SET, T8152_HBR3_FAILED) == T8152_HBR3_SET)
		dev_dbg(disp->dev, "HBR3 disabled until disconnect: %s\n", reason);
}

static bool dptx_needs_port(u32 command)
{
	switch (command) {
	case DPTX_APCALL_ACTIVATE:
	case DPTX_APCALL_DEACTIVATE:
	case DPTX_APCALL_WILL_CHANGE_LINKG_CONFIG:
	case DPTX_APCALL_DID_CHANGE_LINK_CONFIG:
	case DPTX_APCALL_SET_LINK_RATE:
	case DPTX_APCALL_SET_DOWN_SPREAD:
	case DPTX_APCALL_SET_ACTIVE_LANE_COUNT:
	case DPTX_APCALL_SET_DRIVE_SETTINGS:
	case DPTX_APCALL_GET_LINK_RATE:
	case DPTX_APCALL_GET_ACTIVE_LANE_COUNT:
	case DPTX_APCALL_GET_DRIVE_SETTINGS:
		return true;
	default:
		return false;
	}
}

/*
 * One call; the IOReturn status. Requests carry their argument, replies
 * their value, at offset 16. @reply holds a copy of the request.
 */
static u32 dptx_apcall(struct t8152_display *disp, struct t8152_port *port,
		       u16 group, u32 command, const void *data, size_t data_size,
		       void *reply, size_t reply_size)
{
	const struct t8152_phy_ops *phy = disp->phy;
	u64 value;
	u32 arg;

	if (group && !(group == 1 && (command == DPTX_APCALL_SET_DRIVE_SETTINGS ||
				      command == DPTX_APCALL_GET_DRIVE_SETTINGS)))
		return KIO_RETURN_UNSUPPORTED;

	if ((!port || !phy) && dptx_needs_port(command))
		return KIO_RETURN_NOT_READY;

	switch (command) {
	case DPTX_APCALL_ACTIVATE:
		if (phy->activate(disp))
			return KIO_RETURN_ERROR;
		if (port == &disp->port[0])
			t8152_hbr3_idle(disp);
		WRITE_ONCE(port->link_rate, LINK_RATE_HBR);
		return 0;
	case DPTX_APCALL_DEACTIVATE:
		if (phy->deactivate(disp))
			return KIO_RETURN_ERROR;
		WRITE_ONCE(port->link_rate, 0);
		if (port == &disp->port[0])
			t8152_hbr3_idle(disp);
		WRITE_ONCE(port->needs_retrain, false);
		return 0;
	case DPTX_APCALL_WILL_CHANGE_LINKG_CONFIG:
	case DPTX_APCALL_DID_CHANGE_LINK_CONFIG:
		if (phy->set_route(disp, command == DPTX_APCALL_DID_CHANGE_LINK_CONFIG)) {
			dptx_hbr3_fault(disp, port, "crossbar rejected route");
			return KIO_RETURN_ERROR;
		}
		return 0;
	case DPTX_APCALL_GET_MAX_LINK_RATE:
		value = dptx_max_link_rate(disp, port);
		break;
	case DPTX_APCALL_GET_LINK_RATE:
		value = port->link_rate;
		break;
	case DPTX_APCALL_SET_LINK_RATE:
		if (data_size < 17)
			return KIO_RETURN_BAD_ARG;
		arg = ((const u8 *)data)[16];
		if (t8152_hbr3_enabled(disp) && arg && arg != LINK_RATE_RBR &&
		    arg != LINK_RATE_HBR && arg != LINK_RATE_HBR2 && arg != LINK_RATE_HBR3)
			return KIO_RETURN_UNSUPPORTED;
		if (arg > dptx_max_link_rate(disp, port) ||
		    (arg > phy->max_link_rate && arg != LINK_RATE_HBR3))
			return KIO_RETURN_UNSUPPORTED;
		if (phy->set_link_rate(disp, arg)) {
			if (port == &disp->port[0] && arg == LINK_RATE_HBR3)
				t8152_block_hbr3(disp, "PHY rejected rate");
			return KIO_RETURN_ERROR;
		}
		if (port == &disp->port[0] && t8152_hbr3_enabled(disp)) {
			if (arg == LINK_RATE_HBR3)
				cmpxchg(&disp->hbr3, T8152_HBR3_READY, T8152_HBR3_SET);
			else if (arg)
				dptx_hbr3_fault(disp, port, "DCP selected a lower rate");
		}
		WRITE_ONCE(port->link_rate, arg);
		return 0;
	case DPTX_APCALL_GET_MAX_LANE_COUNT:
		value = phy && phy->max_lane_count ? phy->max_lane_count(disp) : 4;
		break;
	case DPTX_APCALL_GET_ACTIVE_LANE_COUNT:
		value = port->lanes;
		break;
	case DPTX_APCALL_SET_ACTIVE_LANE_COUNT:
		if (data_size < 20)
			return KIO_RETURN_BAD_ARG;
		arg = get_unaligned_le32(data + 16);
		if (arg == 3 || arg > 4)
			return KIO_RETURN_BAD_ARG;
		dev_info(disp->dev, "DPTX: %u active lanes\n", arg);
		if (phy->set_lane_count && phy->set_lane_count(disp, arg))
			return KIO_RETURN_ERROR;
		WRITE_ONCE(port->lanes, arg);
		return 0;
	case DPTX_APCALL_GET_MAX_DRIVE_SETTINGS: {
		const struct t8152_drive_settings maximum = {
			0, cpu_to_le32(3), cpu_to_le32(3)
		};

		if (reply_size < 16 + sizeof(maximum))
			return KIO_RETURN_BAD_ARG;
		memcpy(reply + 16, &maximum, sizeof(maximum));
		return 0;
	}
	case DPTX_APCALL_SET_DRIVE_SETTINGS: {
		struct t8152_drive_settings settings[4];

		if (group != 1)
			return KIO_RETURN_UNSUPPORTED;
		if (data_size < 32)
			return KIO_RETURN_BAD_ARG;
		arg = get_unaligned_le32(data + 16);
		if (arg > 4 || data_size < 32 + arg * sizeof(settings[0]))
			return KIO_RETURN_BAD_ARG;
		memcpy(settings, data + 32, arg * sizeof(settings[0]));
		if (phy->set_drive(disp, settings, arg)) {
			dptx_hbr3_fault(disp, port, "PHY rejected drive");
			return KIO_RETURN_ERROR;
		}
		memcpy(port->drive, settings, arg * sizeof(settings[0]));
		port->drive_count = arg;
		WRITE_ONCE(port->needs_retrain, false);
		return 0;
	}
	case DPTX_APCALL_GET_DRIVE_SETTINGS: {
		u32 count;

		/*
		 * Firmware 27 GetDriveSettings carries the lane count at +0 and
		 * the IOReturn status at +16 (swapped relative to SET), with
		 * the lane entries from +32.
		 */
		if (group != 1)
			return KIO_RETURN_UNSUPPORTED;
		if (data_size < 32 || reply_size < 32)
			return KIO_RETURN_BAD_ARG;
		if (READ_ONCE(port->needs_retrain)) {
			put_unaligned_le32(0, reply);
			return KIO_RETURN_NOT_READY;
		}
		count = get_unaligned_le32(data);
		if (count > 4 || reply_size < 32 + count * sizeof(port->drive[0]))
			return KIO_RETURN_BAD_ARG;
		memset(reply + 32, 0, reply_size - 32);
		put_unaligned_le32(count, reply);
		memcpy(reply + 32, port->drive,
		       min(count, port->drive_count) * sizeof(port->drive[0]));
		return 0;
	}
	case DPTX_APCALL_SET_DOWN_SPREAD:
		if (data_size < 17)
			return KIO_RETURN_BAD_ARG;
		/* The link is set up with downspread disabled. */
		return ((const u8 *)data)[16] ? KIO_RETURN_UNSUPPORTED : 0;
	case DPTX_APCALL_GET_SUPPORTS_DOWN_SPREAD:
	case DPTX_APCALL_GET_DOWN_SPREAD:
	case DPTX_APCALL_GET_SUPPORTS_LANE_MAPPING:
	case DPTX_APCALL_GET_VIRTUAL_DEVICE_MODE:
		value = 0;
		break;
	case DPTX_APCALL_GET_SUPPORTS_HPD:
		value = 1;
		break;
	case DPTX_APCALL_INACTIVE_SINK_DETECTED:
	case DPTX_APCALL_DEVICE_NOT_RESPONDING:
	case DPTX_APCALL_DEVICE_BUSY_TIMEOUT:
	case DPTX_APCALL_DEVICE_NOT_STARTED:
		dptx_hbr3_fault(disp, port, "DCP reported a link fault");
		/* Link fault reports: acknowledged with a zero status. */
		dev_info(disp->dev, "DPTX: firmware reports link fault %u\n",
			 command);
		return 0;
	case DPTX_APCALL_SET_TILED_DISPLAY_HINTS:
		/* Acknowledged, the hints unused. */
		return 0;
	default:
		dev_info(disp->dev, "DPTX: unsupported call %u\n", command);
		return KIO_RETURN_UNSUPPORTED;
	}

	if (reply_size < 16 + sizeof(value))
		return KIO_RETURN_BAD_ARG;
	put_unaligned_le64(value, reply + 16);
	return 0;
}

/*
 * The reply starts as a copy of the request and carries the call's status
 * in its first word; the transport status is success unless the reply has
 * no room for that word.
 */
static int t8152_dptx_call(struct apple_epic_service *service, u16 group,
			   u32 command, const void *data, size_t size,
			   void *reply, size_t room)
{
	struct apple_dcp *dcp = service->ep->dcp;
	struct dptx_port *dptx = service->cookie;
	struct t8152_display *disp = READ_ONCE(dcp->t8152);
	bool status_at_16 = group == 1 &&
			    command == DPTX_APCALL_GET_DRIVE_SETTINGS;
	u32 status;

	dev_dbg(dcp->dev, "DPTX: port %d group %u command %u size %zu\n",
		dptx ? (int)dptx->unit : -1, group, command, size);
	/* The firmware sizes the reply; it has to hold the status word. */
	if (room < (status_at_16 ? 20 : sizeof(__le32))) {
		dev_warn_ratelimited(dcp->dev,
				     "DPTX: group %u command %u reply of %zu bytes has no room for its status\n",
				     group, command, room);
		return -EINVAL;
	}
	memcpy(reply, data, min(room, size));
	if (disp)
		status = dptx_apcall(disp, dptx ? &disp->port[dptx->unit] : NULL,
				     group, command, data, size, reply, room);
	else
		status = KIO_RETURN_NOT_READY;
	if (status)
		dev_dbg(dcp->dev, "DPTX: group %u command %u -> %#x\n", group,
			command, status);
	put_unaligned_le32(status, reply + (status_at_16 ? 16 : 0));
	return 0;
}

/*
 * The ports in the order the firmware announces them. A further service is
 * opened as well, without a port.
 */
static int t8152_dptx_prepare(struct apple_epic_service *service,
			      const char *name, const char *class, s64 unit)
{
	struct apple_dcp *dcp = service->ep->dcp;

	for (unsigned int i = 0; i < ARRAY_SIZE(dcp->dptxport); i++)
		if (!dcp->dptxport[i].service)
			return dptx_service_bind(service, &dcp->dptxport[i], i);
	return 0;
}

static void t8152_dptx_init(struct apple_epic_service *service,
			    const char *name, const char *class, s64 unit)
{
	if (service->cookie)
		dptx_service_publish(service);
}

/* Bound to every service of the DPTX endpoint (afk unmatched_ops). */
const struct apple_epic_service_ops t8152_dptx_port_ops = {
	.name = "dcpdptx-port",
	.prepare = t8152_dptx_prepare,
	.init = t8152_dptx_init,
	.call_v2 = t8152_dptx_call,
};

static struct apple_epic_service *t8152_dptx_service(struct t8152_display *disp,
						     unsigned int port)
{
	struct dptx_port *dptx = &disp->dcp->dptxport[port];

	return dptx_service_available(dptx) ? dptx->service : NULL;
}

/* Connect the port to the PHY the DCP drives and request the display. */
int t8152_dptx_connect(struct t8152_display *disp, unsigned int port)
{
	struct apple_epic_service *service = t8152_dptx_service(disp, port);
	int ret;

	if (!service)
		return -ENODEV;
	ret = dptxport_connect(service, 0, disp->dcp_output, disp->die, true);
	if (!ret)
		ret = dptxport_request_display(service);
	return ret;
}

/*
 * HPD as the port reports it to the firmware (group 8, command 8): the
 * reply's first word is the call's status.
 */
int t8152_dptx_set_hpd(struct t8152_display *disp, unsigned int port, bool hpd)
{
	struct apple_epic_service *service = t8152_dptx_service(disp, port);
	struct {
		u8 pad[16];
		__le32 hpd;
	} __packed cmd = { .hpd = cpu_to_le32(hpd) }, resp = {};
	size_t received;
	int ret;

	if (!service)
		return -ENODEV;
	ret = afk_service_call_len(service, 8, 8, &cmd, sizeof(cmd), 12, &resp,
				   sizeof(resp), 12, &received);
	if (ret)
		return ret;
	return get_unaligned_le32(resp.pad) ? -EIO : 0;
}

/*
 * Tell the firmware that the sink raised IRQ_HPD (group 8, command 9): it
 * reads the sink's status and does what the sink asks for.
 */
int t8152_dptx_sink_irq(struct t8152_display *disp, unsigned int port)
{
	struct apple_epic_service *service = t8152_dptx_service(disp, port);
	__le32 status = 0;
	size_t received;
	int ret;

	if (!service)
		return -ENODEV;
	ret = afk_service_call_len(service, 8, 9, NULL, 0, 16, &status,
				   sizeof(status), 12, &received);
	if (ret)
		return ret;
	return status ? -EIO : 0;
}

/*
 * HPD low, then release the display (group 8, command 7), as dcp.c does. Released
 * first, the firmware takes the HDMI converter's link configuration down with the
 * sink still reported as there, and the converter trains no FRL link afterwards.
 */
int t8152_dptx_disconnect(struct t8152_display *disp, unsigned int port)
{
	struct apple_epic_service *service = t8152_dptx_service(disp, port);
	__le32 status = 0;
	size_t received;
	int ret;

	if (!service)
		return -ENODEV;
	ret = t8152_dptx_set_hpd(disp, port, false);
	if (ret)
		return ret;
	ret = afk_service_call_len(service, 8, 7, NULL, 0, 16, &status,
				   sizeof(status), 12, &received);
	if (ret)
		return ret;
	return status ? -EIO : 0;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/device.h>
#include <kunit/test.h>

struct hbr3_phy_test {
	u32 attempted;
	int error;
};

static int hbr3_test_rate(struct t8152_display *disp, u32 rate)
{
	struct hbr3_phy_test *state = disp->phy_priv;

	state->attempted = rate;
	return state->error;
}

static u32 hbr3_request(struct t8152_display *disp, u8 rate)
{
	u8 msg[17] = { [16] = rate };

	return dptx_apcall(disp, &disp->port[0], 0, DPTX_APCALL_SET_LINK_RATE,
			   msg, sizeof(msg), NULL, 0);
}

static void dptx_hbr3_test(struct kunit *test)
{
	struct t8152_phy_ops ops = {
		.set_link_rate = hbr3_test_rate,
		.max_link_rate = LINK_RATE_HBR2,
	};
	struct hbr3_phy_test state = {};
	struct t8152_display d = { .phy = &ops, .phy_priv = &state, .usbc = true };
	u8 reply[24];

	d.dev = kunit_device_register(test, "hbr3-dptx");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d.dev);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_UNSUPPORTED);
	d.hbr3 = T8152_HBR3_READY;
	KUNIT_EXPECT_EQ(test, dptx_max_link_rate(&d, &d.port[1]), (u32)LINK_RATE_HBR2);
	d.on_hdmi = true;
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_UNSUPPORTED);
	d.on_hdmi = false;
	KUNIT_ASSERT_EQ(test, dptx_apcall(&d, &d.port[0], 0, DPTX_APCALL_GET_MAX_LINK_RATE,
					  NULL, 0, reply, sizeof(reply)), 0U);
	KUNIT_EXPECT_EQ(test, get_unaligned_le64(reply + 16), (u64)LINK_RATE_HBR3);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR2 - 1), KIO_RETURN_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3 - 1), KIO_RETURN_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_UHBR10), KIO_RETURN_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, state.attempted, 0U);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	d.port[0].lanes = 2;
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	d.port[0].lanes = 4;
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR3);
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, 0), 0U);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_SET);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR2), 0U);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_FAILED);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_UNSUPPORTED);
	KUNIT_EXPECT_EQ(test, state.attempted, (u32)LINK_RATE_HBR2);
	t8152_hbr3_reset(&d, false);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_FAILED);
	t8152_hbr3_reset(&d, true);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_OFF);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_UNSUPPORTED);
	d.hbr3 = T8152_HBR3_READY;
	state.error = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_ERROR);
	KUNIT_EXPECT_EQ(test, d.port[0].link_rate, (u32)LINK_RATE_HBR2);
	KUNIT_EXPECT_EQ(test, dptx_max_link_rate(&d, &d.port[0]), (u32)LINK_RATE_HBR2);
	state.error = 0;
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR2), 0U);
	d.hbr3 = T8152_HBR3_READY;
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
	KUNIT_ASSERT_EQ(test, dptx_apcall(&d, &d.port[0], 0, DPTX_APCALL_DEVICE_NOT_RESPONDING,
					  NULL, 0, NULL, 0), 0U);
	KUNIT_EXPECT_EQ(test, dptx_max_link_rate(&d, &d.port[0]), (u32)LINK_RATE_HBR2);
	d.on_hdmi = true;
	ops.max_link_rate = LINK_RATE_HBR3;
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
}

/* The same report can follow a deliberate power-off or a live unplug. */
static void dptx_hbr3_power_off_test(struct kunit *test)
{
	const struct t8152_phy_ops ops = {
		.set_link_rate = hbr3_test_rate,
		.max_link_rate = LINK_RATE_HBR2,
	};
	struct hbr3_phy_test state = {};
	struct t8152_display d = {
		.phy = &ops, .phy_priv = &state, .usbc = true, .hbr3 = T8152_HBR3_READY,
	};
	struct t8152_port *port = &d.port[0];

	d.dev = kunit_device_register(test, "hbr3-power-off");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, d.dev);
	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
	port->lanes = 4;
	KUNIT_ASSERT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR3);

	/* KMS powered down without a firmware DEACTIVATE call. */
	t8152_hbr3_idle(&d);
	port->link_rate = 0;
	port->lanes = 0;
	KUNIT_ASSERT_EQ(test, dptx_apcall(&d, port, 0, DPTX_APCALL_DEVICE_NOT_RESPONDING,
					  NULL, 0, NULL, 0), 0U);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_READY);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);

	KUNIT_ASSERT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), 0U);
	KUNIT_EXPECT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR2);
	port->lanes = 4;
	KUNIT_ASSERT_EQ(test, t8152_mode_rate(&d), (u32)LINK_RATE_HBR3);

	/* A live fault still wins if the display is powered down afterwards. */
	KUNIT_ASSERT_EQ(test, dptx_apcall(&d, port, 0, DPTX_APCALL_DEVICE_NOT_RESPONDING,
					  NULL, 0, NULL, 0), 0U);
	t8152_hbr3_idle(&d);
	KUNIT_EXPECT_EQ(test, d.hbr3, T8152_HBR3_FAILED);
	KUNIT_EXPECT_EQ(test, hbr3_request(&d, LINK_RATE_HBR3), KIO_RETURN_UNSUPPORTED);
}

static struct kunit_case hbr3_cases[] = {
	KUNIT_CASE(dptx_hbr3_power_off_test),
	KUNIT_CASE(dptx_hbr3_test),
	{}
};

static struct kunit_suite hbr3_suite = {
	.name = "apple-t8152-hbr3",
	.test_cases = hbr3_cases,
};

kunit_test_suite(hbr3_suite);
#endif
