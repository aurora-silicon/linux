// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - path/tunnel functionality
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2019, Intel Corporation
 */

#include <linux/slab.h>
#include <linux/errno.h>
#include <linux/delay.h>
#include <linux/ktime.h>
#include <kunit/static_stub.h>

#include "tb.h"

static int tb_path_port_read(struct tb_port *port, void *buffer,
			     enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_path_port_read, port, buffer, space,
				   offset, length);
	return tb_port_read(port, buffer, space, offset, length);
}

static int tb_path_port_write(struct tb_port *port, const void *buffer,
			      enum tb_cfg_space space, u32 offset, u32 length)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_path_port_write, port, buffer, space,
				   offset, length);
	return tb_port_write(port, buffer, space, offset, length);
}

static int tb_path_add_nfc_credits(struct tb_port *port, int credits)
{
	KUNIT_STATIC_STUB_REDIRECT(tb_path_add_nfc_credits, port, credits);
	return tb_port_add_nfc_credits(port, credits);
}

static void tb_dump_hop(const struct tb_path_hop *hop, const struct tb_regs_hop *regs)
{
	const struct tb_port *port = hop->in_port;

	tb_port_dbg(port, " In HopID: %d => Out port: %d Out HopID: %d\n",
		    hop->in_hop_index, regs->out_port, regs->next_hop);
	tb_port_dbg(port, "  Weight: %d Priority: %d Credits: %d Drop: %d PM: %d\n",
		    regs->weight, regs->priority, regs->initial_credits,
		    regs->drop_packages, regs->pmps);
	tb_port_dbg(port, "   Counter enabled: %d Counter index: %d\n",
		    regs->counter_enable, regs->counter);
	tb_port_dbg(port, "  Flow Control (In/Eg): %d/%d Shared Buffer (In/Eg): %d/%d\n",
		    regs->ingress_fc, regs->egress_fc,
		    regs->ingress_shared_buffer, regs->egress_shared_buffer);
	tb_port_dbg(port, "  Unknown1: %#x Unknown2: %#x Unknown3: %#x\n",
		    regs->unknown1, regs->unknown2, regs->unknown3);
}

/*
 * The adapter that @hop, read from @port, sends the path out of: the router
 * reports it, so it is NULL if the router has no such adapter.
 */
static struct tb_port *tb_path_hop_out_port(struct tb_port *port,
					    const struct tb_regs_hop *hop)
{
	struct tb_switch *sw = port->sw;

	/* Adapter 0 is the control adapter: no tunnel path leaves through it */
	if (!hop->out_port || hop->out_port > sw->config.max_port_number) {
		tb_port_warn_ratelimited(port, "path goes out of invalid adapter %u\n",
					 hop->out_port);
		return NULL;
	}

	return &sw->ports[hop->out_port];
}

static struct tb_port *tb_path_find_dst_port(struct tb_port *src, int src_hopid,
					     int dst_hopid)
{
	struct tb_port *port, *out_port = NULL;
	struct tb_regs_hop hop;
	int i, ret, hopid;

	hopid = src_hopid;
	port = src;

	for (i = 0; port && i < TB_PATH_MAX_HOPS; i++) {
		ret = tb_path_port_read(port, &hop, TB_CFG_HOPS, 2 * hopid, 2);
		if (ret) {
			tb_port_warn(port, "failed to read path at %d\n", hopid);
			return NULL;
		}

		if (!hop.enable)
			return NULL;

		out_port = tb_path_hop_out_port(port, &hop);
		if (!out_port)
			return NULL;
		hopid = hop.next_hop;
		port = out_port->remote;
	}

	return out_port && hopid == dst_hopid ? out_port : NULL;
}

static int tb_path_find_src_hopid(struct tb_port *src,
	const struct tb_port *dst, int dst_hopid)
{
	struct tb_port *out;
	int i;

	for (i = TB_PATH_MIN_HOPID; i <= src->config.max_in_hop_id; i++) {
		out = tb_path_find_dst_port(src, i, dst_hopid);
		if (out == dst)
			return i;
	}

	return 0;
}

/**
 * tb_path_discover() - Discover a path
 * @src: First input port of a path
 * @src_hopid: Starting HopID of a path (%-1 if don't care)
 * @dst: Expected destination port of the path (%NULL if don't care)
 * @dst_hopid: HopID to the @dst (%-1 if don't care)
 * @last: Last port is filled here if not %NULL
 * @name: Name of the path
 * @alloc_hopid: Allocate HopIDs for the ports
 *
 * Follows a path starting from @src and @src_hopid to the last output
 * port of the path. Allocates HopIDs for the visited ports (if
 * @alloc_hopid is true). Call tb_path_free() to release the path and
 * allocated HopIDs when the path is not needed anymore.
 *
 * Note function discovers also incomplete paths so caller should check
 * that the @dst port is the expected one. If it is not, the path can be
 * cleaned up by calling tb_path_deactivate() before tb_path_free().
 *
 * Return: Pointer to &struct tb_path, %NULL in case of failure.
 */
struct tb_path *tb_path_discover(struct tb_port *src, int src_hopid,
				 struct tb_port *dst, int dst_hopid,
				 struct tb_port **last, const char *name,
				 bool alloc_hopid)
{
	struct tb_port *out_port;
	struct tb_regs_hop hop;
	struct tb_path *path;
	struct tb_port *p;
	size_t num_hops;
	int ret, i, h;

	if (src_hopid < 0 && dst) {
		/*
		 * For incomplete paths the intermediate HopID can be
		 * different from the one used by the protocol adapter
		 * so in that case find a path that ends on @dst with
		 * matching @dst_hopid. That should give us the correct
		 * HopID for the @src.
		 */
		src_hopid = tb_path_find_src_hopid(src, dst, dst_hopid);
		if (!src_hopid)
			return NULL;
	}
	if (src_hopid < 0)
		return NULL;

	p = src;
	h = src_hopid;
	num_hops = 0;

	for (i = 0; p && i < TB_PATH_MAX_HOPS; i++) {
		ret = tb_path_port_read(p, &hop, TB_CFG_HOPS, 2 * h, 2);
		if (ret) {
			tb_port_warn(p, "failed to read path at %d\n", h);
			return NULL;
		}

		/* If the hop is not enabled we got an incomplete path */
		if (!hop.enable)
			break;

		out_port = tb_path_hop_out_port(p, &hop);
		if (!out_port)
			return NULL;
		if (last)
			*last = out_port;

		h = hop.next_hop;
		p = out_port->remote;
		num_hops++;
	}
	if (!num_hops)
		return NULL;

	path = kzalloc_flex(*path, hops, num_hops);
	if (!path)
		return NULL;

	path->path_length = num_hops;

	path->name = name;
	path->tb = src->sw->tb;
	path->activated = true;
	path->alloc_hopid = alloc_hopid;

	tb_dbg(path->tb, "discovering %s path starting from %llx:%u\n",
	       path->name, tb_route(src->sw), src->port);

	p = src;
	h = src_hopid;

	for (i = 0; i < num_hops; i++) {
		int next_hop;

		/* Ended early: a router reported an adapter without a link this time */
		if (!p)
			goto err;

		ret = tb_path_port_read(p, &hop, TB_CFG_HOPS, 2 * h, 2);
		if (ret) {
			tb_port_warn(p, "failed to read path at %d\n", h);
			goto err;
		}

		/* The hop may have been disabled since the first pass */
		if (!hop.enable)
			goto err;

		/* Read again: the router may report another adapter this time */
		out_port = tb_path_hop_out_port(p, &hop);
		if (!out_port)
			goto err;

		if (alloc_hopid && tb_port_alloc_in_hopid(p, h, h) < 0)
			goto err;

		next_hop = hop.next_hop;

		if (alloc_hopid &&
		    tb_port_alloc_out_hopid(out_port, next_hop, next_hop) < 0) {
			tb_port_release_in_hopid(p, h);
			goto err;
		}

		path->hops[i].in_port = p;
		path->hops[i].in_hop_index = h;
		path->hops[i].in_counter_index = -1;
		path->hops[i].out_port = out_port;
		path->hops[i].next_hop_index = next_hop;

		tb_dump_hop(&path->hops[i], &hop);

		h = next_hop;
		p = out_port->remote;
	}

	tb_dbg(path->tb, "path discovery complete\n");
	return path;

err:
	tb_port_warn(src, "failed to discover path starting at HopID %d\n",
		     src_hopid);
	tb_path_free(path);
	return NULL;
}

/**
 * tb_path_alloc() - allocate a thunderbolt path between two ports
 * @tb: Domain pointer
 * @src: Source port of the path
 * @src_hopid: HopID used for the first ingress port in the path
 * @dst: Destination port of the path
 * @dst_hopid: HopID used for the last egress port in the path
 * @link_nr: Preferred link if there are dual links on the path
 * @name: Name of the path
 *
 * Creates path between two ports starting with given @src_hopid. Reserves
 * HopIDs for each port (they can be different from @src_hopid depending on
 * how many HopIDs each port already have reserved). If there are dual
 * links on the path, prioritizes using @link_nr but takes into account
 * that the lanes may be bonded.
 *
 * Return: Pointer to &struct tb_path, %NULL in case of failure.
 */
struct tb_path *tb_path_alloc(struct tb *tb, struct tb_port *src, int src_hopid,
			      struct tb_port *dst, int dst_hopid, int link_nr,
			      const char *name)
{
	struct tb_port *in_port, *out_port, *first_port, *last_port;
	int in_hopid, out_hopid;
	struct tb_path *path;
	size_t num_hops;
	int i, ret;

	first_port = last_port = NULL;
	i = 0;
	tb_for_each_port_on_path(src, dst, in_port) {
		if (!first_port)
			first_port = in_port;
		last_port = in_port;
		i++;
	}

	/* Check that src and dst are reachable */
	if (first_port != src || last_port != dst)
		return NULL;

	/* Each hop takes two ports */
	num_hops = i / 2;
	if (!num_hops)
		return NULL;

	path = kzalloc_flex(*path, hops, num_hops);
	if (!path)
		return NULL;

	path->path_length = num_hops;
	path->alloc_hopid = true;

	in_hopid = src_hopid;
	out_port = NULL;

	for (i = 0; i < num_hops; i++) {
		in_port = tb_next_port_on_path(src, dst, out_port);
		if (!in_port)
			goto err;

		/* When lanes are bonded primary link must be used */
		if (!in_port->bonded && in_port->dual_link_port &&
		    in_port->link_nr != link_nr)
			in_port = in_port->dual_link_port;

		ret = tb_port_alloc_in_hopid(in_port, in_hopid, in_hopid);
		if (ret < 0)
			goto err;
		in_hopid = ret;

		/*
		 * Record ingress HopID ownership immediately so tb_path_free()
		 * releases it if out_port lookup or egress allocation fails.
		 */
		path->hops[i].in_port = in_port;
		path->hops[i].in_hop_index = in_hopid;
		path->hops[i].in_counter_index = -1;

		out_port = tb_next_port_on_path(src, dst, in_port);
		if (!out_port)
			goto err;

		/*
		 * Pick up right port when going from non-bonded to
		 * bonded or from bonded to non-bonded.
		 */
		if (out_port->dual_link_port) {
			if (!in_port->bonded && out_port->bonded &&
			    out_port->link_nr) {
				/*
				 * Use primary link when going from
				 * non-bonded to bonded.
				 */
				out_port = out_port->dual_link_port;
			} else if (!out_port->bonded &&
				   out_port->link_nr != link_nr) {
				/*
				 * If out port is not bonded follow
				 * link_nr.
				 */
				out_port = out_port->dual_link_port;
			}
		}

		if (i == num_hops - 1)
			ret = tb_port_alloc_out_hopid(out_port, dst_hopid,
						      dst_hopid);
		else
			ret = tb_port_alloc_out_hopid(out_port, -1, -1);

		if (ret < 0)
			goto err;
		out_hopid = ret;

		path->hops[i].out_port = out_port;
		path->hops[i].next_hop_index = out_hopid;

		in_hopid = out_hopid;
	}

	path->tb = tb;
	path->name = name;

	return path;

err:
	tb_path_free(path);
	return NULL;
}

/**
 * tb_path_free() - free a path
 * @path: Path to free
 *
 * Frees a path. The path does not need to be deactivated.
 */
void tb_path_free(struct tb_path *path)
{
	if (path->alloc_hopid) {
		int i;

		for (i = 0; i < path->path_length; i++) {
			const struct tb_path_hop *hop = &path->hops[i];

			if (hop->in_port)
				tb_port_release_in_hopid(hop->in_port,
							 hop->in_hop_index);
			if (hop->out_port)
				tb_port_release_out_hopid(hop->out_port,
							  hop->next_hop_index);
		}
	}

	kfree(path->sleep_hops);
	kfree(path);
}

static void __tb_path_deallocate_nfc(struct tb_path *path, int first_hop)
{
	int i, res;
	for (i = first_hop; i < path->path_length; i++) {
		res = tb_path_add_nfc_credits(path->hops[i].in_port,
					      -path->hops[i].nfc_credits);
		if (res)
			tb_port_warn(path->hops[i].in_port,
				     "nfc credits deallocation failed for hop %d\n",
				     i);
	}
}

static int __tb_path_deactivate_hop(struct tb_port *port, int hop_index,
				    bool clear_fc)
{
	struct tb_regs_hop hop;
	ktime_t timeout;
	int ret;

	/* Disable the path */
	ret = tb_path_port_read(port, &hop, TB_CFG_HOPS, 2 * hop_index, 2);
	if (ret)
		return ret;

	/* Already disabled */
	if (!hop.enable)
		return 0;

	hop.enable = 0;

	ret = tb_path_port_write(port, &hop, TB_CFG_HOPS, 2 * hop_index, 2);
	if (ret)
		return ret;

	/* Wait until it is drained */
	timeout = ktime_add_ms(ktime_get(), port->pp_timeout_msec);
	do {
		ret = tb_path_port_read(port, &hop, TB_CFG_HOPS, 2 * hop_index, 2);
		if (ret)
			return ret;

		if (!hop.pending) {
			if (clear_fc) {
				/*
				 * Clear flow control. Protocol adapters
				 * IFC and ISE bits are vendor defined
				 * in the USB4 spec so we clear them
				 * only for pre-USB4 adapters.
				 */
				if (tb_port_is_null(port) ||
				    !tb_switch_is_usb4(port->sw)) {
					hop.ingress_fc = 0;
					hop.ingress_shared_buffer = 0;
				}
				hop.egress_fc = 0;
				hop.egress_shared_buffer = 0;

				return tb_path_port_write(port, &hop, TB_CFG_HOPS,
						     2 * hop_index, 2);
			}

			return 0;
		}

		usleep_range(10, 20);
	} while (ktime_before(ktime_get(), timeout));

	return -ETIMEDOUT;
}

/**
 * tb_path_deactivate_hop() - Deactivate one path in path config space
 * @port: Lane or protocol adapter
 * @hop_index: HopID of the path to be cleared
 *
 * This deactivates or clears a single path config space entry at
 * @hop_index.
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_path_deactivate_hop(struct tb_port *port, int hop_index)
{
	return __tb_path_deactivate_hop(port, hop_index, true);
}

static void __tb_path_deactivate_hops(struct tb_path *path, int first_hop)
{
	int i, res;

	for (i = first_hop; i < path->path_length; i++) {
		res = __tb_path_deactivate_hop(path->hops[i].in_port,
					       path->hops[i].in_hop_index,
					       path->clear_fc);
		if (res && res != -ENODEV)
			tb_port_warn(path->hops[i].in_port,
				     "hop deactivation failed for hop %d, index %d\n",
				     i, path->hops[i].in_hop_index);
	}
}

void tb_path_deactivate(struct tb_path *path)
{
	if (!path->path_length) {
		path->activated = false;
		return;
	}
	if (!path->activated) {
		tb_WARN(path->tb, "trying to deactivate an inactive path\n");
		return;
	}
	tb_dbg(path->tb,
	       "deactivating %s path from %llx:%u to %llx:%u\n",
	       path->name, tb_route(path->hops[0].in_port->sw),
	       path->hops[0].in_port->port,
	       tb_route(path->hops[path->path_length - 1].out_port->sw),
	       path->hops[path->path_length - 1].out_port->port);
	__tb_path_deactivate_hops(path, 0);
	__tb_path_deallocate_nfc(path, 0);
	path->activated = false;
}

#include "path-sleep.c"

/**
 * tb_path_activate() - activate a path
 * @path: Path to activate
 *
 * Activate a path starting with the first hop and ending on the last hop. The
 * caller must fill path->hops before calling tb_path_activate().
 *
 * Return: %0 on success, negative errno otherwise.
 */
int tb_path_activate(struct tb_path *path)
{
	int i, res;
	enum tb_path_port out_mask, in_mask;

	if (!path->path_length)
		return -EINVAL;
	if (path->activated) {
		tb_WARN(path->tb, "trying to activate already activated path\n");
		return -EINVAL;
	}

	tb_dbg(path->tb,
	       "activating %s path from %llx:%u to %llx:%u\n",
	       path->name, tb_route(path->hops[0].in_port->sw),
	       path->hops[0].in_port->port,
	       tb_route(path->hops[path->path_length - 1].out_port->sw),
	       path->hops[path->path_length - 1].out_port->port);

	/* Clear counters. */
	for (i = path->path_length - 1; i >= 0; i--) {
		if (path->hops[i].in_counter_index == -1)
			continue;
		res = tb_port_clear_counter(path->hops[i].in_port,
					    path->hops[i].in_counter_index);
		if (res)
			goto err;
	}

	/* Add non flow controlled credits. */
	for (i = path->path_length - 1; i >= 0; i--) {
		res = tb_path_add_nfc_credits(path->hops[i].in_port,
					      path->hops[i].nfc_credits);
		if (res) {
			__tb_path_deallocate_nfc(path, i);
			goto err;
		}
	}

	/* Activate hops. */
	for (i = 0; i < path->path_length; i++) {
		struct tb_regs_hop hop = { 0 };

		/* If it is left active deactivate it first */
		__tb_path_deactivate_hop(path->hops[i].in_port,
				path->hops[i].in_hop_index, path->clear_fc);

		/* Needed for USB4 routers, read path config space before write */
		res = tb_path_port_read(path->hops[i].in_port, &hop, TB_CFG_HOPS,
					2 * path->hops[i].in_hop_index, 2);
		if (res)
			goto err_deactivate;

		hop.next_hop = path->hops[i].next_hop_index;
		hop.out_port = path->hops[i].out_port->port;
		hop.pmps = path->hops[i].pm_support;
		hop.unknown1 = 0;
		hop.enable = 1;

		out_mask = (i == path->path_length - 1) ?
				TB_PATH_DESTINATION : TB_PATH_INTERNAL;
		in_mask = (i == 0) ? TB_PATH_SOURCE : TB_PATH_INTERNAL;
		hop.weight = path->weight;
		hop.unknown2 = 0;
		hop.priority = path->priority;
		hop.drop_packages = path->drop_packages;
		hop.counter = path->hops[i].in_counter_index;
		hop.counter_enable = path->hops[i].in_counter_index != -1;
		hop.egress_fc = path->egress_fc_enable & out_mask;
		hop.egress_shared_buffer = path->egress_shared_buffer & out_mask;
		/*
		 * Protocol adapters IFC and ISE bits, and Path Credits
		 * Allocated are vendor defined in the USB4 spec so we
		 * program them only for pre-USB4 and lane adapters.
		 */
		if (tb_port_is_null(path->hops[i].in_port) ||
		    !tb_switch_is_usb4(path->hops[i].in_port->sw)) {
			hop.initial_credits = path->hops[i].initial_credits;
			hop.ingress_fc = path->ingress_fc_enable & in_mask;
			hop.ingress_shared_buffer =
				path->ingress_shared_buffer & in_mask;
		}

		hop.unknown3 = 0;

		tb_port_dbg(path->hops[i].in_port, "Writing hop %d\n", i);
		tb_dump_hop(&path->hops[i], &hop);
		res = tb_path_port_write(path->hops[i].in_port, &hop, TB_CFG_HOPS,
					 2 * path->hops[i].in_hop_index, 2);
		if (res)
			goto err_deactivate;
	}
	path->activated = true;
	tb_dbg(path->tb, "%s path activation complete\n", path->name);
	return 0;
err_deactivate:
	__tb_path_deactivate_hops(path, 0);
	__tb_path_deallocate_nfc(path, 0);
err:
	tb_warn(path->tb, "%s path activation failed: %d\n", path->name, res);
	return res;
}

/**
 * tb_path_is_invalid() - check whether any ports on the path are invalid
 * @path: Path to check
 *
 * Return: %true if the path is invalid, %false otherwise.
 */
bool tb_path_is_invalid(struct tb_path *path)
{
	int i = 0;
	for (i = 0; i < path->path_length; i++) {
		if (path->hops[i].in_port->sw->is_unplugged)
			return true;
		if (path->hops[i].out_port->sw->is_unplugged)
			return true;
	}
	return false;
}

/**
 * tb_path_port_on_path() - Does the path go through certain port
 * @path: Path to check
 * @port: Switch to check
 *
 * Goes over all hops on path and checks if @port is any of them.
 * Direction does not matter.
 *
 * Return: %true if port is on the path, %false otherwise.
 */
bool tb_path_port_on_path(const struct tb_path *path, const struct tb_port *port)
{
	int i;

	for (i = 0; i < path->path_length; i++) {
		if (path->hops[i].in_port == port ||
		    path->hops[i].out_port == port)
			return true;
	}

	return false;
}

#if IS_ENABLED(CONFIG_USB4_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>

struct tb_path_test_state {
	struct tb_port *hop_ports[2];
	struct tb_regs_hop regs[2];
	int nfc_credits[2];
	unsigned int read_calls;
	unsigned int write_calls;
	unsigned int hop1_reads;
	bool fail_hop1_read;
	bool hop1_read_failed;
};

static struct tb_path_test_state *tb_path_test_ctx;

static int tb_path_test_port_idx(const struct tb_port *port)
{
	if (port == tb_path_test_ctx->hop_ports[0])
		return 0;
	if (port == tb_path_test_ctx->hop_ports[1])
		return 1;
	return -1;
}

static int tb_path_test_port_read_stub(struct tb_port *port, void *buffer,
				       enum tb_cfg_space space, u32 offset,
				       u32 length)
{
	int idx = tb_path_test_port_idx(port);

	tb_path_test_ctx->read_calls++;
	if (idx < 0 || space != TB_CFG_HOPS || length != 2)
		return -EINVAL;

	/*
	 * Fail hop 1's activation read (the second read on hop 1, right after
	 * __tb_path_deactivate_hop() confirmed hop 1 was inactive).
	 */
	if (idx == 1 && tb_path_test_ctx->fail_hop1_read &&
	    !tb_path_test_ctx->hop1_read_failed &&
	    tb_path_test_ctx->regs[0].enable) {
		tb_path_test_ctx->hop1_reads++;
		if (tb_path_test_ctx->hop1_reads == 2) {
			tb_path_test_ctx->hop1_read_failed = true;
			return -EIO;
		}
	}

	memcpy(buffer, &tb_path_test_ctx->regs[idx], sizeof(struct tb_regs_hop));
	return 0;
}

static int tb_path_test_port_write_stub(struct tb_port *port, const void *buffer,
					enum tb_cfg_space space, u32 offset,
					u32 length)
{
	int idx = tb_path_test_port_idx(port);

	tb_path_test_ctx->write_calls++;
	if (idx < 0 || space != TB_CFG_HOPS || length != 2)
		return -EINVAL;

	memcpy(&tb_path_test_ctx->regs[idx], buffer, sizeof(struct tb_regs_hop));
	return 0;
}

static int tb_path_test_add_nfc_stub(struct tb_port *port, int credits)
{
	int idx = tb_path_test_port_idx(port);

	if (idx < 0)
		return -EINVAL;
	tb_path_test_ctx->nfc_credits[idx] += credits;
	return 0;
}

static void tb_path_test_destroy_ida(void *data)
{
	ida_destroy(data);
}

static void tb_path_test_sw_release(struct device *dev)
{
	/* Memory is owned by KUnit. */
}

static void tb_path_test_sw_put(void *data)
{
	struct tb_switch *sw = data;

	put_device(&sw->dev);
}

static struct tb_switch *tb_path_test_alloc_switch(struct kunit *test,
						   struct tb *tb, u64 route)
{
	struct tb_switch *sw;
	int i, ret;

	sw = kunit_kzalloc(test, sizeof(*sw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw);
	device_initialize(&sw->dev);
	sw->dev.release = tb_path_test_sw_release;
	ret = kunit_add_action_or_reset(test, tb_path_test_sw_put, sw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	sw->tb = tb;
	sw->config.route_lo = lower_32_bits(route);
	sw->config.route_hi = upper_32_bits(route);
	sw->config.max_port_number = 2;
	sw->ports = kunit_kcalloc(test, 3, sizeof(*sw->ports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, sw->ports);

	for (i = 0; i <= 2; i++) {
		sw->ports[i].sw = sw;
		sw->ports[i].port = i;
		sw->ports[i].config.max_in_hop_id = 8;
		sw->ports[i].config.max_out_hop_id = 8;
		sw->ports[i].pp_timeout_msec = 50;
		ida_init(&sw->ports[i].in_hopids);
		ret = kunit_add_action_or_reset(test, tb_path_test_destroy_ida,
						&sw->ports[i].in_hopids);
		KUNIT_ASSERT_EQ(test, ret, 0);
		ida_init(&sw->ports[i].out_hopids);
		ret = kunit_add_action_or_reset(test, tb_path_test_destroy_ida,
						&sw->ports[i].out_hopids);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	sw->ports[1].config.type = TB_TYPE_DP_HDMI_IN;
	sw->ports[2].config.type = TB_TYPE_PORT;
	return sw;
}

static void tb_path_test_activate_read_failure_rolls_back(struct kunit *test)
{
	struct device *dev = kunit_device_register(test, "tb_path_act_test");
	struct tb_path_test_state st = {};
	struct tb_nhi *nhi;
	struct tb *tb;
	struct tb_switch *sw0, *sw1;
	struct tb_path *path;

	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);
	nhi = kunit_kzalloc(test, sizeof(*nhi), GFP_KERNEL);
	tb = kunit_kzalloc(test, sizeof(*tb), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nhi);
	KUNIT_ASSERT_NOT_NULL(test, tb);
	nhi->dev = dev;
	tb->nhi = nhi;

	sw0 = tb_path_test_alloc_switch(test, tb, 0);
	sw1 = tb_path_test_alloc_switch(test, tb, 1);

	path = kunit_kzalloc(test, struct_size(path, hops, 2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, path);
	path->tb = tb;
	path->name = "test-rollback";
	path->path_length = 2;
	path->hops[0].in_port = &sw0->ports[1];
	path->hops[0].out_port = &sw0->ports[2];
	path->hops[0].in_hop_index = 8;
	path->hops[0].next_hop_index = 8;
	path->hops[0].in_counter_index = -1;
	path->hops[0].nfc_credits = 5;
	path->hops[1].in_port = &sw1->ports[2];
	path->hops[1].out_port = &sw1->ports[1];
	path->hops[1].in_hop_index = 8;
	path->hops[1].next_hop_index = 8;
	path->hops[1].in_counter_index = -1;
	path->hops[1].nfc_credits = 18;

	st.hop_ports[0] = &sw0->ports[1];
	st.hop_ports[1] = &sw1->ports[2];
	st.fail_hop1_read = true;
	tb_path_test_ctx = &st;

	kunit_activate_static_stub(test, tb_path_port_read,
				   tb_path_test_port_read_stub);
	kunit_activate_static_stub(test, tb_path_port_write,
				   tb_path_test_port_write_stub);
	kunit_activate_static_stub(test, tb_path_add_nfc_credits,
				   tb_path_test_add_nfc_stub);

	KUNIT_EXPECT_EQ(test, tb_path_activate(path), -EIO);
	KUNIT_EXPECT_TRUE(test, st.hop1_read_failed);
	KUNIT_EXPECT_FALSE(test, path->activated);
	/* Hop 0 was activated then rolled back on hop 1 read error. */
	KUNIT_EXPECT_FALSE(test, st.regs[0].enable);
	KUNIT_EXPECT_EQ(test, st.nfc_credits[0], 0);
	KUNIT_EXPECT_EQ(test, st.nfc_credits[1], 0);

	tb_path_test_ctx = NULL;
}

static void tb_path_test_alloc_releases_in_hopid_on_out_failure(struct kunit *test)
{
	struct tb_switch *sw = tb_path_test_alloc_switch(test, NULL, 0);
	struct tb_port *in_port = &sw->ports[1];
	struct tb_port *out_port = &sw->ports[2];
	struct tb_path *path;
	int hop;

	/* Occupy dst_hopid=8 on out_port so tb_port_alloc_out_hopid() fails. */
	hop = tb_port_alloc_out_hopid(out_port, 8, 8);
	KUNIT_ASSERT_EQ(test, hop, 8);

	path = tb_path_alloc(NULL, in_port, 8, out_port, 8, 0, "fail-out");
	KUNIT_EXPECT_NULL(test, path);

	/* in_hopid=8 must have been released on error (re-alloc succeeds). */
	hop = tb_port_alloc_in_hopid(in_port, 8, 8);
	KUNIT_EXPECT_EQ(test, hop, 8);
	if (hop >= 0)
		tb_port_release_in_hopid(in_port, hop);
	tb_port_release_out_hopid(out_port, 8);
}

static void tb_path_test_rejects_zero_hop_paths(struct kunit *test)
{
	struct tb_switch *sw = tb_path_test_alloc_switch(test, NULL, 0);
	struct tb_path empty = {
		.name = "empty",
		.path_length = 0,
		.activated = true,
	};

	KUNIT_EXPECT_NULL(test, tb_path_alloc(NULL, &sw->ports[1], 8,
					      &sw->ports[1], 8, 0, "self"));

	KUNIT_EXPECT_EQ(test, tb_path_activate(&empty), -EINVAL);
	tb_path_deactivate(&empty);
	KUNIT_EXPECT_FALSE(test, empty.activated);
}

static void tb_path_test_discover_guards_neg_hopid_and_zero_hops(struct kunit *test)
{
	struct tb_path_test_state st = {};
	struct tb_switch *sw = tb_path_test_alloc_switch(test, NULL, 0);
	struct tb_port *sentinel = &sw->ports[2];
	struct tb_port *last = sentinel;

	st.hop_ports[0] = &sw->ports[1];
	tb_path_test_ctx = &st;
	kunit_activate_static_stub(test, tb_path_port_read,
				   tb_path_test_port_read_stub);

	/* Negative src_hopid with NULL dst must fail without config reads. */
	KUNIT_EXPECT_NULL(test, tb_path_discover(&sw->ports[1], -1, NULL, -1,
						 &last, "neg", false));
	KUNIT_EXPECT_EQ(test, st.read_calls, 0U);
	KUNIT_EXPECT_PTR_EQ(test, last, sentinel);

	/* First hop disabled (num_hops == 0) must return NULL, leaving last untouched. */
	st.regs[0].enable = 0;
	KUNIT_EXPECT_NULL(test, tb_path_discover(&sw->ports[1], 8, NULL, -1,
						 &last, "disabled", false));
	KUNIT_EXPECT_EQ(test, st.read_calls, 1U);
	KUNIT_EXPECT_PTR_EQ(test, last, sentinel);

	tb_path_test_ctx = NULL;
}

static struct kunit_case tb_path_test_cases[] = {
	KUNIT_CASE(tb_path_test_activate_read_failure_rolls_back),
	KUNIT_CASE(tb_path_test_alloc_releases_in_hopid_on_out_failure),
	KUNIT_CASE(tb_path_test_rejects_zero_hop_paths),
	KUNIT_CASE(tb_path_test_discover_guards_neg_hopid_and_zero_hops),
	{ }
};

static struct kunit_suite tb_path_test_suite = {
	.name = "thunderbolt_path",
	.test_cases = tb_path_test_cases,
};

kunit_test_suite(tb_path_test_suite);
#endif
