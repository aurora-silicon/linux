// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt DMA configuration based mailbox support
 *
 * Copyright (C) 2017, Intel Corporation
 * Authors: Michael Jamet <michael.jamet@intel.com>
 *          Mika Westerberg <mika.westerberg@linux.intel.com>
 */

#include <linux/delay.h>
#include <linux/slab.h>

#include "dma_port.h"
#include "tb_regs.h"

#define DMA_PORT_CAP			0x3e

#define MAIL_DATA			1
#define MAIL_DATA_DWORDS		16

#define MAIL_IN				17
#define MAIL_IN_CMD_SHIFT		28
#define MAIL_IN_CMD_MASK		GENMASK(31, 28)
#define MAIL_IN_CMD_FLASH_WRITE		0x0
#define MAIL_IN_CMD_FLASH_UPDATE_AUTH	0x1
#define MAIL_IN_CMD_FLASH_READ		0x2
#define MAIL_IN_CMD_POWER_CYCLE		0x4
#define MAIL_IN_DWORDS_SHIFT		24
#define MAIL_IN_DWORDS_MASK		GENMASK(27, 24)
#define MAIL_IN_ADDRESS_SHIFT		2
#define MAIL_IN_ADDRESS_MASK		GENMASK(23, 2)
#define MAIL_IN_CSS			BIT(1)
#define MAIL_IN_OP_REQUEST		BIT(0)

#define MAIL_OUT			18
#define MAIL_OUT_STATUS_RESPONSE	BIT(29)
#define MAIL_OUT_STATUS_CMD_SHIFT	4
#define MAIL_OUT_STATUS_CMD_MASK	GENMASK(7, 4)
#define MAIL_OUT_STATUS_MASK		GENMASK(3, 0)
#define MAIL_OUT_STATUS_COMPLETED	0
#define MAIL_OUT_STATUS_ERR_AUTH	1
#define MAIL_OUT_STATUS_ERR_ACCESS	2

#define DMA_PORT_TIMEOUT		5000 /* ms */
#define DMA_PORT_RETRIES		3

/**
 * struct tb_dma_port - DMA control port
 * @sw: Switch the DMA port belongs to
 * @port: Switch port number where DMA capability is found
 * @base: Start offset of the mailbox registers
 * @buf: Temporary buffer to store a single block
 */
struct tb_dma_port {
	struct tb_switch *sw;
	u8 port;
	u32 base;
	u8 buf[];
};

static bool dma_port_error_matches(u64 req_route,
				   const struct cfg_error_pkg *err)
{
	u64 err_route = tb_cfg_get_route(&err->header) & ~BIT_ULL(63);
	int err_depth;
	u8 next_port;
	u64 mask;

	if (err_route == req_route)
		return true;

	err_depth = tb_route_length(err_route);
	if (err_depth >= tb_route_length(req_route))
		return false;

	if (err_depth) {
		mask = GENMASK_ULL(err_depth * TB_ROUTE_SHIFT - 1, 0);
		if ((req_route & mask) != err_route)
			return false;
	}

	next_port = (req_route >> (err_depth * TB_ROUTE_SHIFT)) & 0xff;
	return !err->port || err->port == next_port;
}

/*
 * When the switch is in safe mode it supports very little functionality
 * so we don't validate that much here.
 */
static bool dma_port_match(const struct tb_cfg_request *req,
			   const struct ctl_pkg *pkg)
{
	u64 req_route;
	u64 route;

	if (pkg->frame.eof == TB_CFG_PKG_ERROR) {
		if (pkg->frame.size < sizeof(struct cfg_error_pkg))
			return false;
		return dma_port_error_matches(tb_cfg_get_route(req->request),
					      pkg->buffer);
	}

	if (pkg->frame.eof != req->response_type)
		return false;
	if (pkg->frame.size < sizeof(struct tb_cfg_header) ||
	    pkg->frame.size != req->response_size)
		return false;

	req_route = tb_cfg_get_route(req->request);
	route = tb_cfg_get_route(pkg->buffer) & ~BIT_ULL(63);
	return route == req_route;
}

static bool dma_port_copy(struct tb_cfg_request *req, const struct ctl_pkg *pkg)
{
	if (pkg->frame.eof == TB_CFG_PKG_ERROR) {
		const struct cfg_error_pkg *err = pkg->buffer;

		if (pkg->frame.size < sizeof(*err)) {
			req->result.err = -EIO;
			return true;
		}
		req->result.response_route = tb_cfg_get_route(&err->header);
		req->result.response_port = err->port;
		req->result.err = 1;
		req->result.tb_error = err->error;
		return true;
	}

	if (pkg->frame.size != req->response_size) {
		req->result.err = -EIO;
		return true;
	}

	memcpy(req->response, pkg->buffer, req->response_size);
	return true;
}

static int dma_port_cfg_err(const struct tb_cfg_result *res)
{
	if (res->err <= 0)
		return res->err;

	switch (res->tb_error) {
	case TB_CFG_ERROR_INVALID_CONFIG_SPACE:
		return -ENODEV;
	case TB_CFG_ERROR_LOCK:
		return -EACCES;
	case TB_CFG_ERROR_PORT_NOT_CONNECTED:
		return -ENOTCONN;
	default:
		return -EIO;
	}
}

static int dma_port_read(struct tb_ctl *ctl, void *buffer, u64 route,
			 u32 port, u32 offset, u32 length, int timeout_msec)
{
	struct cfg_read_pkg request = {};
	struct tb_cfg_request *req;
	struct cfg_write_pkg reply;
	struct tb_cfg_result res;

	if (!buffer || !length || length > MAIL_DATA_DWORDS)
		return -EINVAL;

	request.header = tb_cfg_make_header(route);
	request.addr.seq = 1;
	request.addr.port = port;
	request.addr.space = TB_CFG_PORT;
	request.addr.offset = offset;
	request.addr.length = length;

	req = tb_cfg_request_alloc();
	if (!req)
		return -ENOMEM;

	req->match = dma_port_match;
	req->copy = dma_port_copy;
	req->request = &request;
	req->request_size = sizeof(request);
	req->request_type = TB_CFG_PKG_READ;
	req->response = &reply;
	req->response_size = 12 + 4 * length;
	req->response_type = TB_CFG_PKG_READ;

	res = tb_cfg_request_sync(ctl, req, timeout_msec);

	tb_cfg_request_put(req);

	if (res.err)
		return dma_port_cfg_err(&res);

	memcpy(buffer, &reply.data, 4 * length);
	return 0;
}

static int dma_port_write(struct tb_ctl *ctl, const void *buffer, u64 route,
			  u32 port, u32 offset, u32 length, int timeout_msec)
{
	struct cfg_write_pkg request = {};
	struct tb_cfg_request *req;
	struct cfg_read_pkg reply;
	struct tb_cfg_result res;

	if (!buffer || !length || length > MAIL_DATA_DWORDS)
		return -EINVAL;

	request.header = tb_cfg_make_header(route);
	request.addr.seq = 1;
	request.addr.port = port;
	request.addr.space = TB_CFG_PORT;
	request.addr.offset = offset;
	request.addr.length = length;
	memcpy(&request.data, buffer, length * 4);

	req = tb_cfg_request_alloc();
	if (!req)
		return -ENOMEM;

	req->match = dma_port_match;
	req->copy = dma_port_copy;
	req->request = &request;
	req->request_size = 12 + 4 * length;
	req->request_type = TB_CFG_PKG_WRITE;
	req->response = &reply;
	req->response_size = sizeof(reply);
	req->response_type = TB_CFG_PKG_WRITE;

	res = tb_cfg_request_sync(ctl, req, timeout_msec);

	tb_cfg_request_put(req);

	return dma_port_cfg_err(&res);
}

static int dma_find_port(struct tb_switch *sw)
{
	static const int ports[] = { 3, 5, 7 };
	int i;

	/*
	 * The DMA (NHI) port is either 3, 5 or 7 depending on the
	 * controller. Try all of them.
	 */
	for (i = 0; i < ARRAY_SIZE(ports); i++) {
		u32 type;
		int ret;

		ret = dma_port_read(sw->tb->ctl, &type, tb_route(sw), ports[i],
				    2, 1, DMA_PORT_TIMEOUT);
		if (!ret && (type & 0xffffff) == TB_TYPE_NHI)
			return ports[i];
	}

	return -ENODEV;
}

/**
 * dma_port_alloc() - Finds DMA control port from a switch pointed by route
 * @sw: Switch from where find the DMA port
 *
 * Function checks if the switch NHI port supports DMA configuration
 * based mailbox capability and if it does, allocates and initializes
 * DMA port structure. Returns %NULL if the capabity was not found.
 *
 * The DMA control port is functional also when the switch is in safe
 * mode.
 *
 * Return: &struct tb_dma_port on success, %NULL otherwise.
 */
struct tb_dma_port *dma_port_alloc(struct tb_switch *sw)
{
	struct tb_dma_port *dma;
	int port;

	port = dma_find_port(sw);
	if (port < 0)
		return NULL;

	dma = kzalloc_flex(*dma, buf, MAIL_DATA_DWORDS);
	if (!dma)
		return NULL;

	dma->sw = sw;
	dma->port = port;
	dma->base = DMA_PORT_CAP;

	return dma;
}

/**
 * dma_port_free() - Release DMA control port structure
 * @dma: DMA control port
 */
void dma_port_free(struct tb_dma_port *dma)
{
	kfree(dma);
}

static int dma_port_wait_for_completion(struct tb_dma_port *dma,
					unsigned int timeout)
{
	unsigned long end = jiffies + msecs_to_jiffies(timeout);
	struct tb_switch *sw = dma->sw;

	do {
		int ret;
		u32 in;

		ret = dma_port_read(sw->tb->ctl, &in, tb_route(sw), dma->port,
				    dma->base + MAIL_IN, 1, 50);
		if (ret) {
			if (ret != -ETIMEDOUT)
				return ret;
		} else if (!(in & MAIL_IN_OP_REQUEST)) {
			return 0;
		}

		usleep_range(50, 100);
	} while (time_before(jiffies, end));

	return -ETIMEDOUT;
}

static int status_to_errno(u32 status)
{
	switch (status & MAIL_OUT_STATUS_MASK) {
	case MAIL_OUT_STATUS_COMPLETED:
		return 0;
	case MAIL_OUT_STATUS_ERR_AUTH:
		return -EINVAL;
	case MAIL_OUT_STATUS_ERR_ACCESS:
		return -EACCES;
	}

	return -EIO;
}

static int dma_port_request(struct tb_dma_port *dma, u32 in,
			    unsigned int timeout)
{
	struct tb_switch *sw = dma->sw;
	u32 out;
	int ret;

	ret = dma_port_write(sw->tb->ctl, &in, tb_route(sw), dma->port,
			     dma->base + MAIL_IN, 1, DMA_PORT_TIMEOUT);
	if (ret)
		return ret;

	ret = dma_port_wait_for_completion(dma, timeout);
	if (ret)
		return ret;

	ret = dma_port_read(sw->tb->ctl, &out, tb_route(sw), dma->port,
			    dma->base + MAIL_OUT, 1, DMA_PORT_TIMEOUT);
	if (ret)
		return ret;

	return status_to_errno(out);
}

static int dma_port_flash_read_block(void *data, unsigned int dwaddress,
				     void *buf, size_t dwords)
{
	struct tb_dma_port *dma = data;
	struct tb_switch *sw = dma->sw;
	int ret;
	u32 in;

	if (!buf || !dwords || dwords > MAIL_DATA_DWORDS)
		return -EINVAL;

	in = MAIL_IN_CMD_FLASH_READ << MAIL_IN_CMD_SHIFT;
	if (dwords < MAIL_DATA_DWORDS)
		in |= (dwords << MAIL_IN_DWORDS_SHIFT) & MAIL_IN_DWORDS_MASK;
	in |= (dwaddress << MAIL_IN_ADDRESS_SHIFT) & MAIL_IN_ADDRESS_MASK;
	in |= MAIL_IN_OP_REQUEST;

	ret = dma_port_request(dma, in, DMA_PORT_TIMEOUT);
	if (ret)
		return ret;

	return dma_port_read(sw->tb->ctl, buf, tb_route(sw), dma->port,
			     dma->base + MAIL_DATA, dwords, DMA_PORT_TIMEOUT);
}

static int dma_port_flash_write_block(void *data, unsigned int dwaddress,
				      const void *buf, size_t dwords)
{
	struct tb_dma_port *dma = data;
	struct tb_switch *sw = dma->sw;
	int ret;
	u32 in;

	if (!buf || !dwords || dwords > MAIL_DATA_DWORDS)
		return -EINVAL;

	/* Write the block to MAIL_DATA registers */
	ret = dma_port_write(sw->tb->ctl, buf, tb_route(sw), dma->port,
			     dma->base + MAIL_DATA, dwords, DMA_PORT_TIMEOUT);
	if (ret)
		return ret;

	in = MAIL_IN_CMD_FLASH_WRITE << MAIL_IN_CMD_SHIFT;

	/* CSS header write is always done to the same magic address */
	if (dwaddress >= DMA_PORT_CSS_ADDRESS)
		in |= MAIL_IN_CSS;

	in |= ((dwords - 1) << MAIL_IN_DWORDS_SHIFT) & MAIL_IN_DWORDS_MASK;
	in |= (dwaddress << MAIL_IN_ADDRESS_SHIFT) & MAIL_IN_ADDRESS_MASK;
	in |= MAIL_IN_OP_REQUEST;

	return dma_port_request(dma, in, DMA_PORT_TIMEOUT);
}

/**
 * dma_port_flash_read() - Read from active flash region
 * @dma: DMA control port
 * @address: Address relative to the start of active region
 * @buf: Buffer where the data is read
 * @size: Size of the buffer
 *
 * Return: %0 on success, negative errno otherwise.
 */
int dma_port_flash_read(struct tb_dma_port *dma, unsigned int address,
			void *buf, size_t size)
{
	return tb_nvm_read_data(address, buf, size, DMA_PORT_RETRIES,
				dma_port_flash_read_block, dma);
}

/**
 * dma_port_flash_write() - Write to non-active flash region
 * @dma: DMA control port
 * @address: Address relative to the start of non-active region
 * @buf: Data to write
 * @size: Size of the buffer
 *
 * Writes block of data to the non-active flash region of the switch. If
 * the address is given as %DMA_PORT_CSS_ADDRESS the block is written
 * using CSS command.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int dma_port_flash_write(struct tb_dma_port *dma, unsigned int address,
			 const void *buf, size_t size)
{
	if (address >= DMA_PORT_CSS_ADDRESS && size > DMA_PORT_CSS_MAX_SIZE)
		return -E2BIG;

	return tb_nvm_write_data(address, buf, size, DMA_PORT_RETRIES,
				 dma_port_flash_write_block, dma);
}

/**
 * dma_port_flash_update_auth() - Starts flash authenticate cycle
 * @dma: DMA control port
 *
 * Starts the flash update authentication cycle. If the image in the
 * non-active area was valid, the switch starts upgrade process where
 * active and non-active area get swapped in the end. Caller should call
 * dma_port_flash_update_auth_status() to get status of this command.
 * This is because if the switch in question is root switch the
 * thunderbolt host controller gets reset as well.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int dma_port_flash_update_auth(struct tb_dma_port *dma)
{
	u32 in;

	in = MAIL_IN_CMD_FLASH_UPDATE_AUTH << MAIL_IN_CMD_SHIFT;
	in |= MAIL_IN_OP_REQUEST;

	return dma_port_request(dma, in, 150);
}

/**
 * dma_port_flash_update_auth_status() - Reads status of update auth command
 * @dma: DMA control port
 * @status: Status code of the operation
 *
 * The function checks if there is status available from the last update
 * auth command.
 *
 * Return:
 * * %0 - If there is no status and no further action is required.
 * * %1 - If there is some status. @status holds the failure code.
 * * Negative errno - An error occurred when reading status from the
 *   switch.
 */
int dma_port_flash_update_auth_status(struct tb_dma_port *dma, u32 *status)
{
	struct tb_switch *sw = dma->sw;
	u32 out, cmd;
	int ret;

	ret = dma_port_read(sw->tb->ctl, &out, tb_route(sw), dma->port,
			    dma->base + MAIL_OUT, 1, DMA_PORT_TIMEOUT);
	if (ret)
		return ret;

	/* Check if the status relates to flash update auth */
	cmd = (out & MAIL_OUT_STATUS_CMD_MASK) >> MAIL_OUT_STATUS_CMD_SHIFT;
	if (cmd == MAIL_IN_CMD_FLASH_UPDATE_AUTH) {
		if (status)
			*status = out & MAIL_OUT_STATUS_MASK;

		/* Reset is needed in any case */
		return 1;
	}

	return 0;
}

/**
 * dma_port_power_cycle() - Power cycles the switch
 * @dma: DMA control port
 *
 * Triggers power cycle to the switch.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int dma_port_power_cycle(struct tb_dma_port *dma)
{
	u32 in;

	in = MAIL_IN_CMD_POWER_CYCLE << MAIL_IN_CMD_SHIFT;
	in |= MAIL_IN_OP_REQUEST;

	return dma_port_request(dma, in, 150);
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/static_stub.h>
#include <kunit/test.h>

struct tb_dma_port_test_state {
	unsigned int calls;
	struct tb_cfg_result next_res;
	u32 mail_in_written;
	u32 mail_out_val;
	u32 data_buf[MAIL_DATA_DWORDS];
	bool emulate_mailbox;
};

static struct tb_dma_port_test_state *tb_dma_port_test_ctx;

static struct tb_cfg_result
tb_dma_port_test_request_sync_stub(struct tb_ctl *ctl,
				   struct tb_cfg_request *req,
				   int timeout_msec)
{
	struct tb_dma_port_test_state *st = tb_dma_port_test_ctx;
	struct tb_cfg_result res = {};

	if (!st) {
		res.err = -EIO;
		return res;
	}

	st->calls++;
	if (!st->emulate_mailbox) {
		if (!st->next_res.err && req->request_type == TB_CFG_PKG_READ) {
			const struct cfg_read_pkg *rreq = req->request;
			struct cfg_write_pkg *reply = req->response;

			memcpy(reply->data, st->data_buf,
			       4 * rreq->addr.length);
		} else if (!st->next_res.err &&
			   req->request_type == TB_CFG_PKG_WRITE) {
			const struct cfg_write_pkg *wreq = req->request;

			memcpy(st->data_buf, wreq->data,
			       4 * wreq->addr.length);
		}
		return st->next_res;
	}

	if (req->request_type == TB_CFG_PKG_WRITE) {
		const struct cfg_write_pkg *wreq = req->request;

		if (wreq->addr.offset == DMA_PORT_CAP + MAIL_IN)
			st->mail_in_written = wreq->data[0];
		else if (wreq->addr.offset == DMA_PORT_CAP + MAIL_DATA)
			memcpy(st->data_buf, wreq->data,
			       4 * wreq->addr.length);
		return res;
	}

	if (req->request_type == TB_CFG_PKG_READ) {
		const struct cfg_read_pkg *rreq = req->request;
		struct cfg_write_pkg *reply = req->response;

		if (rreq->addr.offset == DMA_PORT_CAP + MAIL_IN) {
			reply->data[0] = st->mail_in_written &
					 ~MAIL_IN_OP_REQUEST;
		} else if (rreq->addr.offset == DMA_PORT_CAP + MAIL_OUT) {
			reply->data[0] = st->mail_out_val;
		} else if (rreq->addr.offset == DMA_PORT_CAP + MAIL_DATA) {
			memcpy(reply->data, st->data_buf,
			       4 * rreq->addr.length);
		}
	}

	return res;
}

static void tb_dma_port_test_cfg_error_errno(struct kunit *test)
{
	struct tb_dma_port_test_state st = {};
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_dma_port *dma;
	u32 val = 0;
	u32 status = 0xdeadbeef;

	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	dma = kunit_kzalloc(test, sizeof(*dma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	KUNIT_ASSERT_NOT_NULL(test, dma);

	sw->tb = tb;
	sw->config.route_lo = 1;
	dma->sw = sw;
	dma->port = 3;
	dma->base = DMA_PORT_CAP;

	tb_dma_port_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cfg_request_sync,
				   tb_dma_port_test_request_sync_stub);

	/* Positive res.err from TB_CFG_PKG_ERROR must map to negative errno. */
	st.next_res.err = 1;
	st.next_res.tb_error = TB_CFG_ERROR_LINK_ERROR;
	KUNIT_EXPECT_EQ(test, dma_port_read(tb->ctl, &val, 1, 3, 2, 1, 100),
			-EIO);
	KUNIT_EXPECT_EQ(test, dma_port_write(tb->ctl, &val, 1, 3, 2, 1, 100),
			-EIO);
	KUNIT_EXPECT_EQ(test, dma_port_flash_update_auth_status(dma, &status),
			-EIO);
	KUNIT_EXPECT_EQ(test, status, 0xdeadbeefU);

	st.next_res.tb_error = TB_CFG_ERROR_INVALID_CONFIG_SPACE;
	KUNIT_EXPECT_EQ(test, dma_port_read(tb->ctl, &val, 1, 3, 2, 1, 100),
			-ENODEV);

	st.next_res.tb_error = TB_CFG_ERROR_LOCK;
	KUNIT_EXPECT_EQ(test, dma_port_write(tb->ctl, &val, 1, 3, 2, 1, 100),
			-EACCES);

	st.next_res.tb_error = TB_CFG_ERROR_PORT_NOT_CONNECTED;
	KUNIT_EXPECT_EQ(test, dma_port_read(tb->ctl, &val, 1, 3, 2, 1, 100),
			-ENOTCONN);

	/* Negative errno passes through unchanged. */
	st.next_res.err = -ETIMEDOUT;
	KUNIT_EXPECT_EQ(test, dma_port_read(tb->ctl, &val, 1, 3, 2, 1, 100),
			-ETIMEDOUT);

	/* Valid auth status response returns 1 and writes *status. */
	st.emulate_mailbox = true;
	st.mail_out_val = (MAIL_IN_CMD_FLASH_UPDATE_AUTH <<
			   MAIL_OUT_STATUS_CMD_SHIFT) |
			  MAIL_OUT_STATUS_ERR_AUTH;
	KUNIT_EXPECT_EQ(test, dma_port_flash_update_auth_status(dma, &status),
			1);
	KUNIT_EXPECT_EQ(test, status, (u32)MAIL_OUT_STATUS_ERR_AUTH);

	tb_dma_port_test_ctx = NULL;
}

static void tb_dma_port_test_match_and_copy(struct kunit *test)
{
	struct cfg_read_pkg request = {
		.header = tb_cfg_make_header(0x301),
		.addr = {
			.seq = 1,
			.port = 3,
			.space = TB_CFG_PORT,
			.offset = DMA_PORT_CAP + MAIL_DATA,
			.length = 4,
		},
	};
	struct cfg_write_pkg reply = {};
	struct tb_cfg_request req = {
		.request = &request,
		.request_size = sizeof(request),
		.request_type = TB_CFG_PKG_READ,
		.response = &reply,
		.response_size = 12 + 4 * 4,
		.response_type = TB_CFG_PKG_READ,
	};
	struct cfg_error_pkg *err_pkg;
	struct cfg_write_pkg *ok_pkg;
	struct ctl_pkg pkg = {};

	/* Exact-sized allocation catches any OOB read under KASAN/SLUB. */
	err_pkg = kunit_kzalloc(test, sizeof(*err_pkg), GFP_KERNEL);
	ok_pkg = kunit_kzalloc(test, sizeof(*ok_pkg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, err_pkg);
	KUNIT_ASSERT_NOT_NULL(test, ok_pkg);

	/* Error packet from an unrelated router must NOT match. */
	err_pkg->header = tb_cfg_make_header(0x501);
	err_pkg->header.unknown = BIT(9);
	err_pkg->error = TB_CFG_ERROR_LOCK;
	err_pkg->port = 2;
	pkg.buffer = err_pkg;
	pkg.frame.eof = TB_CFG_PKG_ERROR;
	pkg.frame.size = sizeof(*err_pkg);
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Truncated packets must NOT match. */
	err_pkg->header = tb_cfg_make_header(0x301);
	err_pkg->header.unknown = BIT(9);
	pkg.frame.size = sizeof(struct tb_cfg_header) - 1;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	pkg.frame.size = sizeof(*err_pkg) - 1;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Matching route error packet matches and populates req->result. */
	pkg.frame.size = sizeof(*err_pkg);
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	reply.data[0] = 0x55aa55aa;
	KUNIT_EXPECT_TRUE(test, dma_port_copy(&req, &pkg));
	KUNIT_EXPECT_EQ(test, req.result.err, 1);
	KUNIT_EXPECT_EQ(test, req.result.tb_error, TB_CFG_ERROR_LOCK);
	KUNIT_EXPECT_EQ(test, req.result.response_port, 2U);
	KUNIT_EXPECT_EQ(test, reply.data[0], 0x55aa55aaU);

	/* Normal reply with matching route, type, and size copies payload. */
	memset(&req.result, 0, sizeof(req.result));
	ok_pkg->header = tb_cfg_make_header(0x301);
	ok_pkg->header.unknown = BIT(9);
	ok_pkg->data[0] = 0x11223344;
	ok_pkg->data[3] = 0xdeadc0de;
	pkg.buffer = ok_pkg;
	pkg.frame.eof = TB_CFG_PKG_READ;
	pkg.frame.size = req.response_size;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	KUNIT_EXPECT_TRUE(test, dma_port_copy(&req, &pkg));
	KUNIT_EXPECT_EQ(test, req.result.err, 0);
	KUNIT_EXPECT_EQ(test, reply.data[0], 0x11223344U);
	KUNIT_EXPECT_EQ(test, reply.data[3], 0xdeadc0deU);
}

static void tb_dma_port_test_rw_length_bounds(struct kunit *test)
{
	struct tb_dma_port_test_state st = {};
	u32 buf[MAIL_DATA_DWORDS + 2];
	unsigned int i;

	for (i = 0; i < MAIL_DATA_DWORDS; i++)
		st.data_buf[i] = 0xa0000000U + i;

	tb_dma_port_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cfg_request_sync,
				   tb_dma_port_test_request_sync_stub);

	/* Invalid buffer or length rejected before issuing control traffic. */
	KUNIT_EXPECT_EQ(test, dma_port_read(NULL, NULL, 1, 3, 2, 1, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_read(NULL, buf, 1, 3, 2, 0, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dma_port_read(NULL, buf, 1, 3, 2,
				      MAIL_DATA_DWORDS + 1, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_write(NULL, NULL, 1, 3, 2, 1, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_write(NULL, buf, 1, 3, 2, 0, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dma_port_write(NULL, buf, 1, 3, 2,
				       MAIL_DATA_DWORDS + 1, 100),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, st.calls, 0U);

	/* Valid max-length read copies exact dwords without touching guard. */
	memset(buf, 0x5a, sizeof(buf));
	KUNIT_EXPECT_EQ(test,
			dma_port_read(NULL, buf, 1, 3, 2,
				      MAIL_DATA_DWORDS, 100),
			0);
	KUNIT_EXPECT_EQ(test, buf[0], 0xa0000000U);
	KUNIT_EXPECT_EQ(test, buf[MAIL_DATA_DWORDS - 1],
			0xa0000000U + MAIL_DATA_DWORDS - 1);
	KUNIT_EXPECT_EQ(test, buf[MAIL_DATA_DWORDS], 0x5a5a5a5aU);

	tb_dma_port_test_ctx = NULL;
}

static void tb_dma_port_test_flash_block_bounds(struct kunit *test)
{
	struct tb_dma_port_test_state st = { .emulate_mailbox = true };
	struct tb *tb;
	struct tb_switch *sw;
	struct tb_dma_port *dma;
	u32 buf[MAIL_DATA_DWORDS];

	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	dma = kunit_kzalloc(test, sizeof(*dma), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	KUNIT_ASSERT_NOT_NULL(test, dma);

	sw->tb = tb;
	sw->config.route_lo = 1;
	dma->sw = sw;
	dma->port = 3;
	dma->base = DMA_PORT_CAP;

	tb_dma_port_test_ctx = &st;
	kunit_activate_static_stub(test, tb_cfg_request_sync,
				   tb_dma_port_test_request_sync_stub);

	/* Zero and oversized dwords must fail before touching hardware. */
	KUNIT_EXPECT_EQ(test, dma_port_flash_read_block(dma, 0, buf, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dma_port_flash_read_block(dma, 0, buf,
						  MAIL_DATA_DWORDS + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_flash_read_block(dma, 0, NULL, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_flash_write_block(dma, 0, buf, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			dma_port_flash_write_block(dma, 0, buf,
						   MAIL_DATA_DWORDS + 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, dma_port_flash_write_block(dma, 0, NULL, 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, st.calls, 0U);

	/* Boundary dwords 1 and 16 encode MAIL_IN correctly. */
	memset(buf, 0x33, sizeof(buf));
	KUNIT_EXPECT_EQ(test, dma_port_flash_write_block(dma, 0x10, buf, 1), 0);
	KUNIT_EXPECT_EQ(test,
			(st.mail_in_written & MAIL_IN_DWORDS_MASK) >>
				MAIL_IN_DWORDS_SHIFT,
			0U);

	KUNIT_EXPECT_EQ(test,
			dma_port_flash_write_block(dma, 0x10, buf,
						   MAIL_DATA_DWORDS),
			0);
	KUNIT_EXPECT_EQ(test,
			(st.mail_in_written & MAIL_IN_DWORDS_MASK) >>
				MAIL_IN_DWORDS_SHIFT,
			(u32)(MAIL_DATA_DWORDS - 1));

	KUNIT_EXPECT_EQ(test, dma_port_flash_read_block(dma, 0x10, buf, 1), 0);
	KUNIT_EXPECT_EQ(test,
			(st.mail_in_written & MAIL_IN_DWORDS_MASK) >>
				MAIL_IN_DWORDS_SHIFT,
			1U);

	KUNIT_EXPECT_EQ(test,
			dma_port_flash_read_block(dma, 0x10, buf,
						  MAIL_DATA_DWORDS),
			0);
	KUNIT_EXPECT_EQ(test,
			(st.mail_in_written & MAIL_IN_DWORDS_MASK) >>
				MAIL_IN_DWORDS_SHIFT,
			0U);

	tb_dma_port_test_ctx = NULL;
}

static void tb_dma_port_test_ancestor_error_match(struct kunit *test)
{
	struct cfg_read_pkg request = {
		.header = tb_cfg_make_header(0x301),
		.addr = {
			.seq = 1,
			.port = 3,
			.space = TB_CFG_PORT,
			.offset = DMA_PORT_CAP + MAIL_DATA,
			.length = 4,
		},
	};
	struct cfg_write_pkg reply = {};
	struct tb_cfg_request req = {
		.request = &request,
		.request_size = sizeof(request),
		.request_type = TB_CFG_PKG_READ,
		.response = &reply,
		.response_size = 12 + 4 * 4,
		.response_type = TB_CFG_PKG_READ,
	};
	struct cfg_error_pkg *err_pkg;
	struct cfg_write_pkg *ok_pkg;
	struct ctl_pkg pkg = {};

	err_pkg = kunit_kzalloc(test, sizeof(*err_pkg), GFP_KERNEL);
	ok_pkg = kunit_kzalloc(test, sizeof(*ok_pkg), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, err_pkg);
	KUNIT_ASSERT_NOT_NULL(test, ok_pkg);

	pkg.buffer = err_pkg;
	pkg.frame.eof = TB_CFG_PKG_ERROR;
	pkg.frame.size = sizeof(*err_pkg);

	/* Parent router reports unplug on the downstream hop leading to 0x301. */
	err_pkg->header = tb_cfg_make_header(0x1);
	err_pkg->header.unknown = BIT(9);
	err_pkg->error = TB_CFG_ERROR_PORT_NOT_CONNECTED;
	err_pkg->port = 3;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	KUNIT_EXPECT_TRUE(test, dma_port_copy(&req, &pkg));
	KUNIT_EXPECT_EQ(test, req.result.err, 1);
	KUNIT_EXPECT_EQ(test, req.result.response_route, 0x1ULL);
	KUNIT_EXPECT_EQ(test, req.result.response_port, 3U);
	KUNIT_EXPECT_EQ(test, req.result.tb_error,
			TB_CFG_ERROR_PORT_NOT_CONNECTED);
	KUNIT_EXPECT_EQ(test, dma_port_cfg_err(&req.result), -ENOTCONN);

	/* Parent router reports locked port on the hop leading to 0x301. */
	memset(&req.result, 0, sizeof(req.result));
	err_pkg->error = TB_CFG_ERROR_LOCK;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	KUNIT_EXPECT_TRUE(test, dma_port_copy(&req, &pkg));
	KUNIT_EXPECT_EQ(test, dma_port_cfg_err(&req.result), -EACCES);

	/* Host router (depth 0) reports error on hop 0 leading to 0x301. */
	err_pkg->header = tb_cfg_make_header(0x0);
	err_pkg->header.unknown = BIT(9);
	err_pkg->error = TB_CFG_ERROR_PORT_NOT_CONNECTED;
	err_pkg->port = 1;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));

	/* Ancestor router-level errors with unspecified port (0) also match. */
	err_pkg->port = 0;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x1);
	err_pkg->header.unknown = BIT(9);
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));

	/* Sibling port on parent or host router must NOT match 0x301. */
	err_pkg->header = tb_cfg_make_header(0x1);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 5;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x0);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 3;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Sibling, other-branch, and descendant routers must NOT match 0x301. */
	err_pkg->header = tb_cfg_make_header(0x501);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 3;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x3);
	err_pkg->header.unknown = BIT(9);
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x10301);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 1;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Deeper multi-hop target matches every ancestor hop along its path. */
	request.header = tb_cfg_make_header(0x050301);
	err_pkg->header = tb_cfg_make_header(0x301);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 5;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	err_pkg->port = 2;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x1);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 3;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x0);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 1;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x501);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 5;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x07050301);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 1;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Host router request only accepts host router errors, not children. */
	request.header = tb_cfg_make_header(0x0);
	err_pkg->header = tb_cfg_make_header(0x0);
	err_pkg->header.unknown = BIT(9);
	err_pkg->port = 3;
	KUNIT_EXPECT_TRUE(test, dma_port_match(&req, &pkg));
	err_pkg->header = tb_cfg_make_header(0x1);
	err_pkg->header.unknown = BIT(9);
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));

	/* Non-error replies from an ancestor must still be rejected. */
	request.header = tb_cfg_make_header(0x301);
	ok_pkg->header = tb_cfg_make_header(0x1);
	ok_pkg->header.unknown = BIT(9);
	pkg.buffer = ok_pkg;
	pkg.frame.eof = TB_CFG_PKG_READ;
	pkg.frame.size = req.response_size;
	KUNIT_EXPECT_FALSE(test, dma_port_match(&req, &pkg));
}

static struct kunit_case tb_dma_port_test_cases[] = {
	KUNIT_CASE(tb_dma_port_test_cfg_error_errno),
	KUNIT_CASE(tb_dma_port_test_match_and_copy),
	KUNIT_CASE(tb_dma_port_test_ancestor_error_match),
	KUNIT_CASE(tb_dma_port_test_rw_length_bounds),
	KUNIT_CASE(tb_dma_port_test_flash_block_bounds),
	{}
};

static struct kunit_suite tb_dma_port_test_suite = {
	.name = "thunderbolt_dma_port",
	.test_cases = tb_dma_port_test_cases,
};

kunit_test_suite(tb_dma_port_test_suite);
#endif /* IS_ENABLED(CONFIG_USB4_KUNIT_TEST) */
