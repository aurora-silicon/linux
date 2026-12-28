// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The T8152 AP's DisplayPort AUX controllers aux0 and aux1: Analogix-derived
 * DPTX cores with their own request framing. They attach to the display
 * crossbar as UFP endpoints 5 and 6; the PHY code routes one to its port
 * for the time of a read. Used for the sink's EDID, which the DCP firmware
 * does not hand out on its iBoot interface.
 *
 * Interim, until the DCP's DPAV service or a DRM DP AUX channel provides the
 * EDID on T8152.
 */

#include <kunit/static_stub.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_address.h>

#include <drm/display/drm_dp_helper.h>
#include <drm/drm_edid.h>

#include "t8152_display.h"

#define AUX_TIMEOUT_US	10000
#define AUX_SEL		0x000	/* output: 9 crossbar UFP aux0, 0x10 lpdptx PHY */
#define AUX_FUNC_EN_2	0x01c
#define AUX_FUNC_EN_N	BIT(2)
#define AUX_HW_RETRY	0x390
#define AUX_INT_STA	0x3dc
#define AUX_REPLY	BIT(1)
#define AUX_ERROR	BIT(0)
#define AUX_CH_STA	0x780
#define AUX_DEFER_CTL	0x788
#define AUX_RX_COMM	0x78c
#define AUX_BUF_CTL	0x790
#define AUX_BUF_CLR	BIT(9)
#define AUX_BUF_COUNT	GENMASK(8, 0)
#define AUX_LEN		0x794
#define AUX_ADDR_7_0	0x798
#define AUX_ADDR_15_8	0x79c
#define AUX_CMD_ADDR	0x7a0	/* request in [7:4], address [19:16] */
#define AUX_CTL		0x7a4
#define AUX_GO		BIT(0)
#define AUX_ADDR_ONLY	BIT(1)
#define AUX_DATA	0xc00	/* one byte per word */
#define AUX_MAX		16

#define AUX_NATIVE_WRITE	0x80
#define AUX_I2C_WRITE	0x00
#define AUX_I2C_READ	0x10
#define AUX_I2C_MOT	0x40
#define DDC_ADDR	0x50
#define DDC_SEGMENT_ADDR	0x30
#define DDC_SEGMENT_SIZE	(2 * EDID_LENGTH)

static void aux_update(void __iomem *reg, u32 mask, u32 value)
{
	writel((readl(reg) & ~mask) | value, reg);
}

int t8152_aux_init(struct t8152_display *disp, struct t8152_aux *aux)
{
	u32 reg;

	/* PMGR power state of the controller */
	aux_update(aux->ps, 0xf, 0xf);
	if (readl_poll_timeout(aux->ps, reg, ((reg >> 4) & 0xf) == 0xf, 1,
			       AUX_TIMEOUT_US)) {
		dev_err(disp->dev, "AUX: controller does not power up\n");
		return -ETIMEDOUT;
	}
	writel(AUX_REPLY | AUX_ERROR, aux->regs + AUX_INT_STA);
	aux_update(aux->regs + AUX_FUNC_EN_2, AUX_FUNC_EN_N, AUX_FUNC_EN_N);
	usleep_range(10, 20);
	aux_update(aux->regs + AUX_FUNC_EN_2, AUX_FUNC_EN_N, 0);
	/*
	 * Bits 21:8 of AUX_HW_RETRY are a 14-bit reply timeout, not Analogix's
	 * three-bit expected-delay field: the value 3 let native reads pass
	 * but timed out the EDID through a USB-C to HDMI adapter. 3200, with
	 * a retry interval of 3.
	 */
	writel((3200 << 8) | (3 << 3), aux->regs + AUX_HW_RETRY);
	writel(BIT(7) | 1, aux->regs + AUX_DEFER_CTL);
	aux_update(aux->regs + AUX_SEL, 0x3f, aux->sel);
	return 0;
}

/* One AUX request of up to 16 bytes; returns the bytes transferred. */
static int aux_xfer(struct t8152_aux *aux, u32 cmd, u32 addr, u8 *buf,
		    u32 len, bool write)
{
	u32 sta, n;
	int i;

	KUNIT_STATIC_STUB_REDIRECT(aux_xfer, aux, cmd, addr, buf, len, write);
	for (int tries = 0; tries < 7; tries++) {
		writel(AUX_BUF_CLR, aux->regs + AUX_BUF_CTL);
		writel(len ? len - 1 : 0, aux->regs + AUX_LEN);
		writel(addr & 0xff, aux->regs + AUX_ADDR_7_0);
		writel((addr >> 8) & 0xff, aux->regs + AUX_ADDR_15_8);
		writel((cmd & 0xf0) | ((addr >> 16) & 0xf), aux->regs + AUX_CMD_ADDR);
		aux_update(aux->regs + AUX_CTL, AUX_ADDR_ONLY, len ? 0 : AUX_ADDR_ONLY);
		for (i = 0; write && i < len; i++)
			writel(buf[i], aux->regs + AUX_DATA + 4 * i);
		writel(AUX_REPLY | AUX_ERROR, aux->regs + AUX_INT_STA);
		aux_update(aux->regs + AUX_CTL, AUX_GO, AUX_GO);
		if (readl_poll_timeout(aux->regs + AUX_INT_STA, sta,
				       sta & (AUX_REPLY | AUX_ERROR), 10, 20000))
			return -ETIMEDOUT;
		writel(AUX_REPLY | AUX_ERROR, aux->regs + AUX_INT_STA);
		if ((sta & AUX_ERROR) || (readl(aux->regs + AUX_CH_STA) & 0xf))
			return -EIO;
		/* [3:2] I2C and [1:0] AUX reply: 0 ACK, 1 NACK, 2 DEFER */
		sta = readl(aux->regs + AUX_RX_COMM);
		if (sta & 0x5)
			return -ENXIO;
		if (sta & 0xa) {
			usleep_range(500, 1000);
			continue;
		}
		if (write)
			return len;
		n = readl(aux->regs + AUX_BUF_CTL) & AUX_BUF_COUNT;
		if (n > len && cmd == (DP_AUX_NATIVE_READ << 4))
			return -EIO;
		n = min(n, len);
		for (i = 0; i < n; i++)
			buf[i] = readl(aux->regs + AUX_DATA + 4 * i);
		return n;
	}
	return -EBUSY;
}

/* Called under the existing AP AUX lock, with the firmware off the link. */
int t8152_aux_read_receiver(struct t8152_aux *aux, u8 *caps)
{
	u8 ext[DP_RECEIVER_CAP_SIZE];
	int ret;

	KUNIT_STATIC_STUB_REDIRECT(t8152_aux_read_receiver, aux, caps);
	ret = aux_xfer(aux, DP_AUX_NATIVE_READ << 4, DP_DPCD_REV, caps, sizeof(ext), false);
	if (ret != sizeof(ext))
		return ret < 0 ? ret : -EIO;

	if (caps[DP_TRAINING_AUX_RD_INTERVAL] & DP_EXTENDED_RECEIVER_CAP_FIELD_PRESENT) {
		ret = aux_xfer(aux, DP_AUX_NATIVE_READ << 4, DP_DP13_DPCD_REV,
			       ext, sizeof(ext), false);
		if (ret != sizeof(ext) || ext[DP_DPCD_REV] < caps[DP_DPCD_REV])
			return ret < 0 ? ret : -EIO;
		memcpy(caps, ext, sizeof(ext));
	}
	return 0;
}

/* The route already belongs to the AP for DDC. Never borrow it for a poll. */
static void aux_read_dp_caps(struct t8152_display *disp, struct t8152_aux *aux)
{
	u8 caps[DP_RECEIVER_CAP_SIZE], dsc[DP_DSC_RECEIVER_CAP_SIZE], fec;
	int ret;

	if (t8152_aux_read_receiver(aux, caps))
		return;
	memcpy(disp->dpcd, caps, sizeof(caps));
	if (!disp->probe_dsc || caps[DP_DPCD_REV] < DP_DPCD_REV_14 ||
	    (caps[DP_DOWNSTREAMPORT_PRESENT] & DP_DWN_STRM_PORT_PRESENT))
		return;

	/* Publish the pair only after both complete reads on this connection. */
	ret = aux_xfer(aux, DP_AUX_NATIVE_READ << 4, DP_DSC_SUPPORT, dsc, sizeof(dsc), false);
	if (ret != sizeof(dsc) || !(dsc[0] & DP_DSC_DECOMPRESSION_IS_SUPPORTED))
		return;
	ret = aux_xfer(aux, DP_AUX_NATIVE_READ << 4, DP_FEC_CAPABILITY, &fec, 1, false);
	if (ret != 1)
		return;
	memcpy(disp->dsc, dsc, sizeof(dsc));
	disp->fec = fec;
}

/*
 * DDC over I2C-over-AUX: the 256-byte E-DDC segment, offset 0, then 16-byte
 * reads up to @size, which must not pass the segment's end: the sink's
 * offset wraps there.
 */
static int aux_ddc_read(struct t8152_aux *aux, u8 segment, u8 *buf, size_t size)
{
	u8 offset = 0;
	size_t done = 0;
	int ret = 0;

	/* As in the DRM core, a sink may refuse the segment pointer. */
	if (segment)
		ret = aux_xfer(aux, AUX_I2C_WRITE | AUX_I2C_MOT, DDC_SEGMENT_ADDR,
			       &segment, 1, true);
	if (ret >= 0 || ret == -ENXIO)
		ret = aux_xfer(aux, AUX_I2C_WRITE | AUX_I2C_MOT, DDC_ADDR,
			       &offset, 1, true);
	while (ret >= 0 && done < size) {
		ret = aux_xfer(aux, AUX_I2C_READ | AUX_I2C_MOT, DDC_ADDR,
			       buf + done, min_t(size_t, size - done, AUX_MAX),
			       false);
		if (ret > 0)
			done += ret;
		else if (!ret)
			ret = -EIO;
	}
	/* End the I2C transaction with an address-only read without MOT. */
	aux_xfer(aux, AUX_I2C_READ, DDC_ADDR, NULL, 0, false);
	return ret < 0 ? ret : done;
}

/* The first @blocks blocks of the EDID, segment by segment. */
static int aux_read_blocks(struct t8152_aux *aux, u8 *buf, unsigned int blocks)
{
	size_t size = blocks * EDID_LENGTH, done = 0;
	int ret;

	while (done < size) {
		ret = aux_ddc_read(aux, done / DDC_SEGMENT_SIZE, buf + done,
				   min_t(size_t, size - done, DDC_SEGMENT_SIZE));
		if (ret < 0)
			return ret;
		done += ret;
	}
	return done;
}

/*
 * HDMI 2.1 sinks announce one extension in the base block and the real
 * number in the HDMI Forum EDID Extension Override Data Block, which is
 * always at bytes 4 to 6 of the first extension. drm_edid_valid() rejects
 * an EDID without all of them. 0 without an override.
 */
static unsigned int aux_eeodb_extensions(const u8 *edid)
{
	const u8 *cta = edid + EDID_LENGTH;

	/* CTA-861 revision 3, with a data block collection of 3 bytes or more */
	if (cta[0] != 0x02 || cta[1] < 3 || cta[2] < 7 || cta[2] > 127)
		return 0;
	/* Extended tag data block (7) of 2 bytes, extended tag 0x78 */
	return cta[4] == (7 << 5 | 2) && cta[5] == 0x78 ? cta[6] : 0;
}

/*
 * The EDID over DDC, the base block and its extensions; the sink answers
 * AUX only some time after the path is up, and a sink just plugged in a
 * little later still. A request can time out, fail or be deferred for longer
 * than aux_xfer() asks again (-EBUSY) later on, too: start over then,
 * whichever block it was for.
 */
int t8152_aux_read_edid(struct t8152_display *disp, struct t8152_aux *aux,
			u8 *buf, size_t size)
{
	u8 d0 = DP_SET_POWER_D0;
	unsigned int ext, all, max_ext = size / EDID_LENGTH - 1;
	int ret = -EIO;

	if (size < EDID_LENGTH)
		return -EINVAL;

	for (int i = 0; i < 30 && (ret == -EIO || ret == -ETIMEDOUT || ret == -EBUSY); i++) {
		msleep(i ? 100 : 20);
		/*
		 * A sink left in D3 (after an unplug) NACKs DDC: wake it
		 * first, as the DP spec asks before AUX use.
		 */
		ret = aux_xfer(aux, AUX_NATIVE_WRITE, DP_SET_POWER, &d0, 1, true);
		if (ret < 0)
			continue;
		usleep_range(1000, 2000);
		ret = aux_ddc_read(aux, 0, buf, EDID_LENGTH);
		if (ret < 0)
			continue;
		ext = min_t(unsigned int, buf[0x7e], max_ext);
		if (!ext)
			break;
		ret = aux_read_blocks(aux, buf, 1 + ext);
		if (ret < 0)
			continue;
		all = min(aux_eeodb_extensions(buf), max_ext);
		if (all > ext)
			ret = aux_read_blocks(aux, buf, 1 + all);
	}
	/* Probe once after all EDID segments, outside the DDC retry loop. */
	if (ret > 0 && disp->probe_dp)
		aux_read_dp_caps(disp, aux);
	return ret;
}

/*
 * The controller named by np's "aux" and "aux-ps" regs (np need not be the
 * DCP's own node); the PMGR register is mapped without claiming it.
 */
void t8152_aux_probe(struct t8152_display *disp, struct t8152_aux *aux,
		     u32 sel, struct device_node *np)
{
	int ps = of_property_match_string(np, "reg-names", "aux-ps");
	int regs = of_property_match_string(np, "reg-names", "aux");
	struct resource res;

	aux->sel = sel;
	if (ps < 0 || regs < 0 || of_address_to_resource(np, ps, &res))
		return;
	aux->ps = devm_ioremap(disp->dev, res.start, resource_size(&res));
	aux->regs = devm_of_iomap(disp->dev, np, regs, NULL);
	if (IS_ERR(aux->regs) || !aux->ps)
		aux->regs = NULL;
}

#if IS_ENABLED(CONFIG_DRM_APPLE_KUNIT_TEST) && IS_REACHABLE(CONFIG_KUNIT)
#include <kunit/test.h>

/* A sink's DDC: an EDID of up to four blocks behind the segment pointer. */
struct aux_test_sink {
	struct t8152_display disp;
	u8 edid[4 * EDID_LENGTH];
	bool no_segment;
	u8 segment;
	u8 offset;
	/* Request number @fail_at fails with @error, and the next @fail_more ones. */
	unsigned int requests, fail_at, fail_more;
	int error;
};

static int aux_test_xfer(struct t8152_aux *aux, u32 cmd, u32 addr, u8 *buf,
			 u32 len, bool write)
{
	struct aux_test_sink *sink = kunit_get_current_test()->priv;

	sink->requests++;
	if (sink->fail_at && sink->requests >= sink->fail_at &&
	    sink->requests - sink->fail_at <= sink->fail_more)
		return sink->error;
	if (cmd == AUX_NATIVE_WRITE)
		return len;
	if (cmd == (DP_AUX_NATIVE_READ << 4)) {
		if (addr != DP_DPCD_REV || len != DP_RECEIVER_CAP_SIZE)
			return -EINVAL;
		memset(buf, 0, len);
		buf[DP_DPCD_REV] = DP_DPCD_REV_14;
		return len;
	}
	if (addr == DDC_SEGMENT_ADDR) {
		if (sink->no_segment)
			return -ENXIO;
		sink->segment = buf[0];
	} else if (write) {
		sink->offset = buf[0];
	} else {
		/* The offset is eight bits wide and wraps within the segment. */
		for (u32 i = 0; i < len; i++)
			buf[i] = sink->edid[sink->segment * DDC_SEGMENT_SIZE +
					    sink->offset++];
	}
	/* The end of the I2C transaction resets the segment pointer. */
	if (!(cmd & AUX_I2C_MOT))
		sink->segment = 0;
	return len;
}

static void aux_test_checksum(u8 *block)
{
	u8 sum = 0;

	for (int i = 0; i < EDID_LENGTH - 1; i++)
		sum += block[i];
	block[EDID_LENGTH - 1] = -sum;
}

/* A base block with @announced extensions, a CTA block and a DisplayID one. */
static struct aux_test_sink *aux_test_sink_init(struct kunit *test, u8 announced,
						u8 eeodb)
{
	static const u8 header[] = { 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0 };
	struct aux_test_sink *sink;
	u8 *cta, *did;

	sink = kunit_kzalloc(test, sizeof(*sink), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sink);
	memcpy(sink->edid, header, sizeof(header));
	sink->edid[0x12] = 1;
	sink->edid[0x13] = 3;
	sink->edid[0x7e] = announced;
	aux_test_checksum(sink->edid);
	cta = sink->edid + EDID_LENGTH;
	cta[0] = 0x02;
	cta[1] = 3;
	cta[2] = 4;
	if (eeodb) {
		cta[2] = 7;
		cta[4] = 0xe2;
		cta[5] = 0x78;
		cta[6] = eeodb;
	}
	aux_test_checksum(cta);
	did = cta + EDID_LENGTH;
	did[0] = 0x70;
	did[1] = 0x12;
	aux_test_checksum(did);
	test->priv = sink;
	kunit_activate_static_stub(test, aux_xfer, aux_test_xfer);
	return sink;
}

/* Read @sink's EDID as dcp_iboot_update_edid() does and check it. */
static void aux_test_read(struct kunit *test, struct aux_test_sink *sink,
			  int expected)
{
	size_t size = 4 * EDID_LENGTH;
	const struct drm_edid *edid;
	struct t8152_aux aux = {};
	u8 *buf;
	int len;

	buf = kunit_kzalloc(test, size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, buf);
	len = t8152_aux_read_edid(&sink->disp, &aux, buf, size);
	KUNIT_EXPECT_EQ(test, len, expected);
	if (len <= 0)
		return;
	KUNIT_EXPECT_MEMEQ(test, buf, sink->edid, len);
	edid = drm_edid_alloc(buf, len);
	KUNIT_EXPECT_TRUE(test, drm_edid_valid(edid));
	drm_edid_free(edid);
}

/* The base block announces one extension, the override two. */
static void aux_edid_extension_override_test(struct kunit *test)
{
	aux_test_read(test, aux_test_sink_init(test, 1, 2), 3 * EDID_LENGTH);
}

/* The third block is in the second segment, not the base block again. */
static void aux_edid_second_segment_test(struct kunit *test)
{
	aux_test_read(test, aux_test_sink_init(test, 2, 0), 3 * EDID_LENGTH);
}

/* A failed receiver probe must neither lose the EDID nor retry DDC. */
static void aux_edid_dp_probe_test(struct kunit *test)
{
	struct aux_test_sink *sink = aux_test_sink_init(test, 1, 2);
	unsigned int ddc_requests;

	aux_test_read(test, sink, 3 * EDID_LENGTH);
	ddc_requests = sink->requests;
	KUNIT_ASSERT_GT(test, ddc_requests, 1U);
	KUNIT_EXPECT_EQ(test, sink->disp.dpcd[DP_DPCD_REV], 0);

	sink->disp.probe_dp = true;
	sink->requests = 0;
	sink->fail_at = ddc_requests + 1;
	sink->error = -ETIMEDOUT;
	aux_test_read(test, sink, 3 * EDID_LENGTH);
	KUNIT_EXPECT_EQ(test, sink->requests, ddc_requests + 1);
	KUNIT_EXPECT_EQ(test, sink->disp.dpcd[DP_DPCD_REV], 0);

	/* Retry the last segment's final read, just before the I2C stop. */
	sink->requests = 0;
	sink->fail_at = ddc_requests - 1;
	aux_test_read(test, sink, 3 * EDID_LENGTH);
	KUNIT_EXPECT_EQ(test, sink->disp.dpcd[DP_DPCD_REV], DP_DPCD_REV_14);
}

static void aux_edid_short_test(struct kunit *test)
{
	struct aux_test_sink *sink = aux_test_sink_init(test, 1, 0);

	/* Two blocks need no segment pointer. */
	sink->no_segment = true;
	aux_test_read(test, sink, 2 * EDID_LENGTH);
	aux_test_read(test, aux_test_sink_init(test, 0, 0), EDID_LENGTH);
}

/* Whichever request of a read fails, the EDID is complete all the same. */
static void aux_edid_survives_an_error_test(struct kunit *test)
{
	static const int errors[] = { -EIO, -ETIMEDOUT, -EBUSY };
	struct aux_test_sink *sink = aux_test_sink_init(test, 1, 2);
	unsigned int requests;

	aux_test_read(test, sink, 3 * EDID_LENGTH);
	/* One block, then two, then three of them, 16 bytes at a time */
	requests = sink->requests;
	KUNIT_ASSERT_GT(test, requests, 48U);
	for (unsigned int i = 1; i <= requests; i++) {
		sink->requests = 0;
		sink->fail_at = i;
		sink->error = errors[i % ARRAY_SIZE(errors)];
		aux_test_read(test, sink, 3 * EDID_LENGTH);
	}
}

/* A sink that refuses is not asked again, and one that never answers not forever. */
static void aux_edid_gives_up_test(struct kunit *test)
{
	struct aux_test_sink *sink = aux_test_sink_init(test, 1, 0);

	sink->disp.probe_dp = true;
	sink->fail_at = 2;
	sink->fail_more = UINT_MAX;
	sink->error = -ENXIO;
	aux_test_read(test, sink, -ENXIO);
	KUNIT_EXPECT_LE(test, sink->requests, 3U);

	sink->requests = 0;
	sink->fail_at = 1;
	sink->error = -EIO;
	aux_test_read(test, sink, -EIO);
	KUNIT_EXPECT_EQ(test, sink->requests, 30U);
}

static struct kunit_case t8152_aux_test_cases[] = {
	KUNIT_CASE(aux_edid_extension_override_test),
	KUNIT_CASE(aux_edid_second_segment_test),
	KUNIT_CASE(aux_edid_dp_probe_test),
	KUNIT_CASE(aux_edid_short_test),
	KUNIT_CASE_SLOW(aux_edid_survives_an_error_test),
	KUNIT_CASE_SLOW(aux_edid_gives_up_test),
	{}
};

static struct kunit_suite t8152_aux_test_suite = {
	.name = "apple-t8152-aux",
	.test_cases = t8152_aux_test_cases,
};

kunit_test_suite(t8152_aux_test_suite);
#endif
