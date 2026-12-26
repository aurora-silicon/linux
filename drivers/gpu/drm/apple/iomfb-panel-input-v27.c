// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Firmware 27 panel input programming.
 *
 * Inspect the pipeline before registering the connector. A change of input
 * space is a queue transaction: read the slots, reserve the swap, write and
 * verify its program, then submit the matching primary. Only completion can
 * replace the displayed restore point. A failed write can need repair even
 * if the reservation is cancelled.
 */

#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "connector.h"
#include "dcp-edr.h"
#include "iomfb-block.h"
#include "iomfb-panel-input-v27.h"

/*
 * A119 replaces channels and cannot free a curve slot. An incomplete
 * RGB mask can disable the layer's other colour operations as well.
 * Install a complete input transfer function for the next primary instead.
 * The two supported transfers follow the tags set by iomfb_flush_input_v27().
 */
#define DCP_V27_BLOCK_COLOR_MATRIX	0x33U
#define DCP_V27_MATRIX_SIZE		64U

/*
 * Use one common D65 connection space for both halves of the conversion
 * into the pipe's Display P3 working space. Do not mix an explicit input
 * with an implicit output or depend on two implicit matrices cancelling.
 * Row-major binary32, generated from RGB primaries and white point.
 */
static const u32 panel_bt709_to_xyz[9] = {
	0x3ed324e3U, 0x3eb7154bU, 0x3e38cff5U,
	0x3e59be0aU, 0x3f37154bU, 0x3d93d991U,
	0x3c9e5baaU, 0x3df41c65U, 0x3f735613U,
};

static const u32 panel_bt2020_to_xyz[9] = {
	0x3f230fafU, 0x3e141674U, 0x3e2cef22U,
	0x3e8680a4U, 0x3f2d9148U, 0x3d72e65bU,
	0x00000000U, 0x3ce5f8b4U, 0x3f87ce5cU,
};

static const u32 panel_displayp3_to_xyz[9] = {
	0x3ef91fd4U, 0x3e880599U, 0x3e4af979U,
	0x3e6a784fU, 0x3f3115c7U, 0x3da2612dU,
	0x00000000U, 0x3d38c8cfU, 0x3f859ff8U,
};

static const u32 panel_xyz_to_p3[9] = {
	0x401f9574U, 0xbf6e6f28U, 0xbece301cU,
	0xbf545964U, 0x3fe19efaU, 0x3cc1888fU,
	0x3d12d314U, 0xbd9c0045U, 0x3f74f662U,
};

enum panel_input_slot {
	PANEL_RGB_TO_XYZ,
	PANEL_XYZ_TO_P3,
	PANEL_TRC,
	PANEL_INPUT_SLOTS,
};

/* Owned by the IOMFB queue, serialized by iomfb.lock. */
struct dcp_panel_trc {
	/* Firmware ownership, invalidated on a session change. */
	u32 session;
	u32 epoch;
	u32 applied[PANEL_INPUT_SLOTS];
	u32 attempted[PANEL_INPUT_SLOTS];
	unsigned int checked;
	bool managed;
	bool cancel_failed;

	/* Current colour transaction, including a possible repair. */
	struct dcp_iomfb_set_block_req req;
	dcp_panel_ready_t done;
	u32 reserved;
	u32 target;
	u32 failed_space;
	unsigned int slot;
	unsigned long verify;
	int failure;
	bool recheck;
	bool rearm;

	/* Submitted state is not displayed state. */
	struct iomfb_edr_plan_v27 edr;
	u32 sent_space;
	u32 shown_space;
	u32 shown_epoch;
	u8 ramp_retries;
	bool edr_pending;
	bool sent_primary;
	bool wait_primary;
	bool restore_pending;
};

static const u32 *panel_input_matrix(u32 space)
{
	switch (space) {
	case DCP_COLORSPACE_BT709:
		return panel_bt709_to_xyz;
	case DCP_COLORSPACE_BT2020:
		return panel_bt2020_to_xyz;
	case DCP_COLORSPACE_P3_D65:
		return panel_displayp3_to_xyz;
	default:
		return NULL;
	}
}

static u32 panel_surface_space(const struct dcp_surface *p)
{
	u32 space = p->colorspace;
	u32 xfer = space == DCP_COLORSPACE_BT2020 ? DCP_XFER_FUNC_PQ : DCP_XFER_FUNC_SRGB;

	if (!panel_input_matrix(space) || p->xfer_func != xfer)
		return DCP_COLORSPACE_UNSPECIFIED;
	return space;
}

static void panel_matrix_args(struct dcp_iomfb_block_args *args, unsigned int slot)
{
	args->block_type = cpu_to_le32(DCP_V27_BLOCK_COLOR_MATRIX);
	args->params[1] = cpu_to_le64(slot);
	args->param_count = cpu_to_le32(3);
}

static void panel_trc_build(struct dcp_panel_trc *t, u32 space)
{
	struct dcp_iomfb_set_block_req *req = &t->req;
	unsigned int i;

	memset(req, 0, sizeof(*req));
	if (t->slot != PANEL_TRC) {
		const u32 *m = t->slot == PANEL_RGB_TO_XYZ ?
			       panel_input_matrix(space) : panel_xyz_to_p3;

		panel_matrix_args(&req->args, t->slot);
		req->data_size = cpu_to_le64(DCP_V27_MATRIX_SIZE);
		put_unaligned_le32(1, req->data);
		for (i = 0; i < ARRAY_SIZE(panel_xyz_to_p3); i++)
			put_unaligned_le32(m[i], req->data + 16 + 4 * i);
		return;
	}

	iomfb_v27_build_layer_curve(req, space == DCP_COLORSPACE_BT2020);
}

static bool panel_trc_stale(struct apple_dcp *dcp)
{
	return dcp->panel_trc->epoch != (u32)atomic_read(&dcp->panel_curve_epoch) ||
	       dcp->panel_trc->session != (u32)atomic_read(&dcp->panel_curve_session) ||
	       READ_ONCE(dcp->crashed) || READ_ONCE(dcp->quiescing) || dcp->iomfb.stopped;
}

bool dcp_panel_trc_blocks_replay(struct apple_dcp *dcp)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	lockdep_assert_held(&dcp->iomfb.lock);
	return t && (t->cancel_failed || (t->managed &&
		     (t->wait_primary || t->recheck || panel_trc_stale(dcp))));
}

static void panel_trc_read(struct apple_dcp *dcp, bool verify);
static void panel_trc_apply(struct apple_dcp *dcp);

static void panel_trc_release(struct apple_dcp *dcp)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	dcp_panel_ready_t done = t->done;

	t->reserved = 0;
	t->done = NULL;
	if (done)
		done(dcp, t->failure, 0);
}

static void panel_trc_cancelled(struct apple_dcp *dcp, void *out, void *cookie)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	/* Do not accumulate open swaps after an ambiguous cancel. */
	if (!out || get_unaligned_le32(out)) {
		t->cancel_failed = true;
		dev_warn_ratelimited(dcp->dev, "panel swap %u cancellation failed\n",
				     t->reserved);
	}
	panel_trc_release(dcp);
}

static void panel_trc_cancel(struct apple_dcp *dcp)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	u32 id = t->reserved;
	__le32 cancel = cpu_to_le32(id);
	int ret;

	/* A485 cancels a single unsubmitted swap. It does not undo A119. */
	if (id && t->session == (u32)atomic_read(&dcp->panel_curve_session) &&
	    !READ_ONCE(dcp->crashed) && !READ_ONCE(dcp->quiescing) && !dcp->iomfb.stopped) {
		ret = iomfb_v27_push_cmd(dcp, dcpep_v27_swap_cancel,
					 sizeof(cancel), sizeof(__le32), &cancel,
					 panel_trc_cancelled, NULL);
		if (ret)
			panel_trc_cancelled(dcp, NULL, NULL);
		return;
	}
	panel_trc_release(dcp);
}

static bool panel_trc_link_valid(struct apple_dcp *dcp)
{
	return READ_ONCE(dcp->mode_state.valid) && dcp->connector &&
	       READ_ONCE(dcp->connector->connected);
}

bool dcp_panel_trc_can_submit(struct apple_dcp *dcp)
{
	lockdep_assert_held(&dcp->iomfb.lock);
	return !panel_trc_stale(dcp) && panel_trc_link_valid(dcp);
}

void dcp_panel_trc_sent(struct apple_dcp *dcp, const struct dcp_swap_submit_req_h17p *request)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	const struct dcp_surface *p = &request->surf[0].base;

	/* A cleared primary replaces the restore point. A cursor does not. */
	t->edr_pending = false;
	t->sent_primary = request->swap.swap_enabled & BIT(0);
	t->sent_space = t->sent_primary && !request->surf_null[0] ?
			panel_surface_space(p) : DCP_COLORSPACE_UNSPECIFIED;
}

void dcp_panel_trc_plan(struct apple_dcp *dcp, struct dcp_swap_submit_req_v27 *wire)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	u32 space;

	lockdep_assert_held(&dcp->iomfb.lock);
	/* A brightness replay can still carry the primary from before a rejected handoff. */
	space = t->sent_primary ? t->sent_space : t->shown_space;
	t->edr_pending = iomfb_v27_plan_panel(dcp, wire, space == DCP_COLORSPACE_BT2020, &t->edr);
}

/* Invoked on rejection or on completion of this swap, never on acceptance. */
void dcp_panel_trc_retire(struct apple_dcp *dcp, bool shown)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	if (shown && dcp_panel_trc_can_submit(dcp)) {
		/* A power transition or D598 supersedes the pending ramp. */
		if (t->edr_pending && t->edr.bl_off == READ_ONCE(dcp->edr_bl_off)) {
			iomfb_v27_commit_edr(dcp, &t->edr);
			t->ramp_retries = 0;
		}
		if (t->sent_primary) {
			t->shown_space = t->sent_space;
			t->shown_epoch = t->epoch;
			if (t->shown_space && READ_ONCE(dcp->panel_input_blocked))
				WRITE_ONCE(dcp->panel_input_blocked, false);
			if (!t->recheck && t->shown_space == t->target)
				t->wait_primary = false;
		}
	} else if (t->wait_primary) {
		t->rearm = true;
		/* Local send errors already own a repair and an open reservation. */
		if (!shown && t->sent_primary && !t->reserved && !t->failure)
			t->restore_pending = true;
	}
	t->edr_pending = false;
	t->sent_primary = false;
}

/*
 * A119 may survive the failure of its swap. Reconcile the owned slots
 * once, against the last primary displayed in this epoch. A local error
 * still owns its reservation. After A458, panel_trc_apply() must reserve
 * a new ID for any writes. Neither path submits the failed pixels.
 */
static bool panel_trc_restore(struct apple_dcp *dcp, int failure)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	if (!t->managed || !t->shown_space || t->shown_epoch != t->epoch ||
	    !dcp_panel_trc_can_submit(dcp))
		return false;

	t->failure = failure;
	t->failed_space = t->target;
	t->target = t->shown_space;
	t->slot = 0;
	t->verify = 0;
	t->rearm = false;
	panel_trc_read(dcp, false);
	return true;
}

/*
 * A still frame has no compositor present to replace a lost ramp tick.
 * The brightness reservation can already be complete. Retry the tick
 * independently, using the backlight refusal policy and the last shown
 * gain. Only a displayed step earns a fresh retry budget.
 */
static void panel_trc_retry_ramp(struct apple_dcp *dcp, bool new_white)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	unsigned int delay;

	if (READ_ONCE(dcp->edr_wind_down) || READ_ONCE(dcp->edr_bl_off) ||
	    READ_ONCE(dcp->s2r_scanout_hold) || !dcp_panel_trc_can_submit(dcp) ||
	    !dcp->iomfb.scanout || !dcp->iomfb.scanout->fb[0] ||
	    !t->shown_space || t->shown_epoch != t->epoch || t->cancel_failed ||
	    t->wait_primary || t->recheck || t->ramp_retries >= DCP_BL_RETRY_MAX)
		return;

	delay = DCP_BL_RETRY_BASE_MS << t->ramp_retries;
	t->ramp_retries++;
	if (new_white)
		WRITE_ONCE(dcp->edr_ramping, true);
	mod_delayed_work(system_dfl_wq, &dcp->iomfb.edr_tick, msecs_to_jiffies(delay));
}

/* The completion callback and the command channel must both be idle. */
bool dcp_panel_trc_recover(struct apple_dcp *dcp, bool backlight)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	struct iomfb_transaction *tx = dcp->iomfb.active;
	bool restore = t->restore_pending;
	bool new_white, tick;

	/* A completed backlight request can change white even if its gain was dropped. */
	new_white = tx->completed && !tx->shown && dcp->edr_sent &&
		    dcp->edr_present_sdr && dcp->edr_present_sdr != dcp->edr_sdr;
	tick = backlight && !tx->shown && READ_ONCE(dcp->edr_ramping);
	if (!restore && !tick && !new_white)
		return false;
	t->restore_pending = false;
	if (dcp->iomfb.presentation_paused || dcp->iomfb.peer_paused ||
	    READ_ONCE(dcp->sleep_v27_closed))
		return false;

	/* A synchronous send failure leaves no command for the queue to await. */
	if (restore && panel_trc_restore(dcp, -ECANCELED) && !iomfb_channels_idle(dcp))
		return true;
	if (tick || new_white)
		panel_trc_retry_ramp(dcp, new_white);
	return false;
}

static void panel_trc_finish(struct apple_dcp *dcp, int ret)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	u32 id = t->reserved;

	if (!dcp_panel_trc_can_submit(dcp))
		ret = -ESTALE;
	if (!ret && !t->failure) {
		dcp_panel_ready_t done = t->done;

		/* Keep ownership until the synchronous submit path takes the ID. */
		t->done = NULL;
		t->recheck = false;
		t->rearm = false;
		done(dcp, 0, id);
		if (!t->failure)
			t->reserved = 0;
		return;
	}

	if (!t->failure) {
		if (id && (ret == -EIO || ret == -EREMOTEIO || ret == -ETIMEDOUT ||
			   ret == -EAGAIN) && panel_trc_restore(dcp, ret))
			return;
		t->failure = ret;
		t->failed_space = t->target;
	} else if (!ret) {
		/* The retained pixels match again. A fresh primary must still rearm. */
		t->wait_primary = false;
		t->recheck = false;
		t->rearm = true;
		panel_trc_cancel(dcp);
		return;
	}

	t->target = t->failed_space;
	/* A cancelled program must be armed again, even on a cache hit. */
	if (t->managed && (id || t->wait_primary))
		t->rearm = true;
	t->recheck = true;
	t->checked = 0;
	dev_warn_ratelimited(dcp->dev, "panel input space %u failed: %d\n",
			     t->target, t->failure);
	panel_trc_cancel(dcp);
}

/* Only a local failure before sending A458 can return this reservation. */
void dcp_panel_trc_unsubmitted(struct apple_dcp *dcp, u32 id)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	if (!t || !id)
		return;
	if (t->reserved) {
		if (t->reserved == id && !t->done && !t->failure)
			panel_trc_finish(dcp, -EIO);
		return;
	}
	/* Plain SwapStart has no colour work or previous callback to undo. */
	t->reserved = id;
	t->done = NULL;
	panel_trc_cancel(dcp);
}

/*
 * The v27 mailbox waits for space before writing either word. A synchronous
 * send failure has no reply, so unwind the command slot immediately. Once
 * posted, the normal reply and retirement paths own the swap.
 */
void dcp_panel_trc_send_swap(struct apple_dcp *dcp, struct dcp_swap_submit_req_v27 *frame,
			     dcp_callback_t cb, void *cookie)
{
	struct dcp_swap_start_req_h17p start = {};
	int ret;

	lockdep_assert_held(&dcp->iomfb.lock);
	if (frame)
		ret = iomfb_v27_push_cmd(dcp, dcpep_swap_submit,
					 sizeof(*frame), sizeof(struct dcp_swap_submit_resp_v27),
					 frame, cb, cookie);
	else
		ret = iomfb_v27_push_cmd(dcp, dcpep_swap_start,
					 sizeof(start), sizeof(struct dcp_swap_start_resp_h17p),
					 &start, cb, cookie);
	if (ret) {
		if (frame)
			dcp_panel_trc_unsubmitted(dcp, frame->swap.swap_id);
		cb(dcp, NULL, cookie);
	}
}

static void panel_trc_started(struct apple_dcp *dcp, void *out, void *cookie)
{
	const struct dcp_swap_start_resp_h17p *resp = out;
	struct dcp_panel_trc *t = dcp->panel_trc;

	if (!resp || resp->ret || !resp->swap_id) {
		panel_trc_finish(dcp, -EREMOTEIO);
		return;
	}
	t->reserved = resp->swap_id;
	panel_trc_apply(dcp);
}

static void panel_trc_written(struct apple_dcp *dcp, void *out, void *cookie)
{
	struct dcp_panel_trc *t = dcp->panel_trc;

	if (panel_trc_stale(dcp) || !out || get_unaligned_le32(out)) {
		panel_trc_finish(dcp, out ? -EREMOTEIO : -EIO);
		return;
	}
	t->verify |= BIT(t->slot);
	t->slot++;
	panel_trc_apply(dcp);
}

static bool panel_slot_matches(struct dcp_panel_trc *t, u32 space, const u8 *data)
{
	if (!space)
		return false;

	panel_trc_build(t, space);
	return !memcmp(data, t->req.data, le64_to_cpu(t->req.data_size));
}

static bool panel_slot_needs_write(struct dcp_panel_trc *t)
{
	u32 space = t->applied[t->slot];

	if (t->rearm)
		return true;
	switch (t->slot) {
	case PANEL_XYZ_TO_P3:
		return !space;
	case PANEL_TRC:
		/* A partial matrix update may already have enabled layer CM. */
		return !space || (space == DCP_COLORSPACE_BT2020) !=
		       (t->target == DCP_COLORSPACE_BT2020);
	default:
		return space != t->target;
	}
}

static void panel_trc_apply(struct apple_dcp *dcp)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	bool managed = t->managed;
	int ret;

	if (!dcp_panel_trc_can_submit(dcp)) {
		panel_trc_finish(dcp, -ESTALE);
		return;
	}
	while (t->slot < PANEL_INPUT_SLOTS && !panel_slot_needs_write(t))
		t->slot++;
	if (t->slot == PANEL_INPUT_SLOTS) {
		if (!t->verify) {
			panel_trc_finish(dcp, 0);
			return;
		}
		/* Group the writes. Read back the final program afterwards. */
		t->slot = __ffs(t->verify);
		panel_trc_build(t, t->target);
		panel_trc_read(dcp, true);
		return;
	}
	if (!t->reserved) {
		struct dcp_swap_start_req_h17p start = {};

		if (!READ_ONCE(dcp->brightness.maximum)) {
			panel_trc_finish(dcp, -EAGAIN);
			return;
		}
		ret = iomfb_v27_push_cmd(dcp, dcpep_swap_start,
					 sizeof(start), sizeof(struct dcp_swap_start_resp_h17p),
					 &start, panel_trc_started, NULL);
		if (ret)
			panel_trc_finish(dcp, ret);
		return;
	}

	panel_trc_build(t, t->target);
	t->req.args.params[0] = cpu_to_le64(t->reserved);
	t->managed = true;
	t->wait_primary = true;
	t->sent_primary = false;
	t->attempted[t->slot] = t->target;
	ret = iomfb_v27_push_cmd(dcp, dcpep_v27_set_block_a119,
				 sizeof(t->req), sizeof(__le32), &t->req,
				 panel_trc_written, NULL);
	if (ret) {
		/* Never claim a matching foreign slot for a write that did not leave. */
		t->attempted[t->slot] = 0;
		if (!managed) {
			t->managed = false;
			t->wait_primary = false;
		}
		panel_trc_finish(dcp, ret);
	}
}

/*
 * An incomplete RGB record at any other stage on this layer disables
 * the entire layer program, even if the PQ record reads back correctly.
 * A shared curve at stage 14 may also be composed with the input curve.
 * The two later matrices can transform the result independently.
 * Inspect these once per display epoch. Never take ownership of them.
 */
static const u8 panel_peer_stages[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 14 };
static const u8 panel_peer_matrices[] = { 2, 3 };

#define PANEL_PEER_COUNT (ARRAY_SIZE(panel_peer_stages) + ARRAY_SIZE(panel_peer_matrices))
#define DCP_V27_BLOCK_CONTRAST	0x8dU

/* Only the fields used to decide whether the gain stage is idle. */
struct dcp_v27_contrast {
	u8 enabled;
	u8 supported;
	u8 reserved_02[6];
	__le64 strength;
	u8 manual;
	u8 reserved_11[47];
} __packed;

static_assert(sizeof(struct dcp_v27_contrast) == 64);

static bool panel_contrast_idle(const struct dcp_v27_contrast *contrast)
{
	return contrast->supported == 1 && !contrast->enabled &&
	       !contrast->manual && !contrast->strength;
}

static bool panel_trc_checking_peers(const struct dcp_panel_trc *t)
{
	/* Repairing the displayed program is not admission of a new PQ frame. */
	return t->checked < PANEL_PEER_COUNT ||
	       (t->checked == PANEL_PEER_COUNT && !t->failure &&
		t->target == DCP_COLORSPACE_BT2020);
}

static void panel_peer_query(struct dcp_iomfb_get_block_req *req, unsigned int index)
{
	if (index < ARRAY_SIZE(panel_peer_stages)) {
		dcp_color_curve_args(&req->args, panel_peer_stages[index], 7);
		req->data_size = cpu_to_le64(DCP_IOMFB_COLOR_CURVE_SIZE);
	} else if (index < PANEL_PEER_COUNT) {
		unsigned int i = index - ARRAY_SIZE(panel_peer_stages);

		panel_matrix_args(&req->args, panel_peer_matrices[i]);
		req->data_size = cpu_to_le64(DCP_V27_MATRIX_SIZE);
	} else {
		req->args.block_type = cpu_to_le32(DCP_V27_BLOCK_CONTRAST);
		req->data_size = cpu_to_le64(sizeof(struct dcp_v27_contrast));
	}
}

static bool panel_peer_neutral(const struct dcp_panel_trc *t, const u8 *data)
{
	/* Version 1, binary32 identity at byte 16 and zero input/output offsets. */
	static const __le32 identity[DCP_V27_MATRIX_SIZE / sizeof(__le32)] = {
		[0] = cpu_to_le32(1),
		[4] = cpu_to_le32(0x3f800000),
		[8] = cpu_to_le32(0x3f800000),
		[12] = cpu_to_le32(0x3f800000),
	};

	if (t->checked < ARRAY_SIZE(panel_peer_stages))
		return !memchr_inv(data, 0, DCP_IOMFB_COLOR_CURVE_SIZE);

	/*
	 * Contrast preservation can apply gain independently of the layer.
	 * Require a supported, idle block with no manual override. Neither
	 * a missing update nor a last-headroom value proves it is inactive.
	 */
	if (t->checked == PANEL_PEER_COUNT)
		return panel_contrast_idle((const struct dcp_v27_contrast *)data);

	return !memchr_inv(data, 0, sizeof(identity)) || !memcmp(data, identity, sizeof(identity));
}

/*
 * Before advertising standard PQ, check that the layer can be taken over
 * without editing another client's program. An A120 curve reply shows only
 * the first channel. Even a matching non-empty record is insufficient.
 * Use one RPC timeout budget for the entire probe. The first real swap
 * repeats the checks under queue ownership before touching any colour slot.
 */
static int panel_trc_probe(struct apple_dcp *dcp, struct dcp_panel_trc *t)
{
	struct dcp_iomfb_get_block_resp *resp __free(kfree) = kzalloc_obj(*resp);
	unsigned long end = jiffies + msecs_to_jiffies(DCP_IOMFB_BLOCK_TIMEOUT_MS);
	int epoch = atomic_read(&dcp->panel_curve_epoch);

	if (!resp)
		return -ENOMEM;

	t->target = DCP_COLORSPACE_BT2020;
	while (t->slot < PANEL_INPUT_SLOTS) {
		struct dcp_iomfb_get_block_req req = {};
		unsigned long now = jiffies;
		bool peer = panel_trc_checking_peers(t);
		int ret;

		if (time_after_eq(now, end))
			return -ETIMEDOUT;
		if (peer) {
			panel_peer_query(&req, t->checked);
		} else {
			panel_trc_build(t, t->target);
			req.args = t->req.args;
			req.data_size = t->req.data_size;
		}
		ret = iomfb_v27_get_block(dcp, &req, resp, end - now);
		if (ret)
			return ret;
		if (epoch != atomic_read(&dcp->panel_curve_epoch) || READ_ONCE(dcp->crashed) ||
		    READ_ONCE(dcp->quiescing))
			return -ESTALE;
		if (peer) {
			if (!panel_peer_neutral(t, resp->data))
				return -EBUSY;
			t->checked++;
		} else {
			if (memchr_inv(resp->data, 0, le64_to_cpu(req.data_size)))
				return -EBUSY;
			t->slot++;
		}
	}

	memset(t, 0, sizeof(*t));
	return 0;
}

int dcp_panel_trc_init(struct apple_dcp *dcp, bool edr)
{
	struct dcp_panel_trc *t;
	int ret;

	if (dcp->panel_trc || !iomfb_v27_linear_fp16(dcp, edr) ||
	    dcp->fw_compat != DCP_FIRMWARE_V_27_0 || !iomfb_uses_queue(dcp) ||
	    memcmp(dcp->v27_methods[dcpep_swap_start].tag, "A456", 4) ||
	    memcmp(dcp->v27_methods[dcpep_v27_swap_cancel].tag, "A485", 4) ||
	    memcmp(dcp->v27_methods[dcpep_v27_set_block_a119].tag, "A119", 4) ||
	    memcmp(dcp->v27_methods[dcpep_v27_get_block_a120].tag, "A120", 4))
		return 0;

	t = devm_kzalloc(dcp->dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;

	ret = panel_trc_probe(dcp, t);
	if (ret) {
		devm_kfree(dcp->dev, t);
		return ret;
	}
	dcp->panel_trc = t;
	return 0;
}

/*
 * The connector's input convention is immutable. Do not overwrite a
 * foreign program or silently reinterpret PQ. Request one modeset, then
 * wait for a primary to reach the panel before reporting another loss.
 */
static void panel_trc_conflict(struct apple_dcp *dcp)
{
	struct apple_connector *panel = dcp->fixed_connector;

	lockdep_assert_held(&dcp->iomfb.lock);
	if (panel && panel == dcp->connector && dcp_panel_trc_can_submit(dcp) &&
	    !READ_ONCE(dcp->panel_input_blocked)) {
		WRITE_ONCE(dcp->panel_input_blocked, true);
		dcp_route_failure_notify(panel);
	}
	panel_trc_finish(dcp, -EBUSY);
}

static void panel_trc_read_done(struct apple_dcp *dcp, void *out, void *cookie)
{
	const struct dcp_iomfb_get_block_resp *resp = out;
	struct dcp_panel_trc *t = dcp->panel_trc;
	unsigned int slot = t->slot;
	size_t size = le64_to_cpu(t->req.data_size);

	if (panel_trc_stale(dcp) || !resp || resp->status) {
		panel_trc_finish(dcp, resp ? -EREMOTEIO : -EIO);
		return;
	}
	if (panel_trc_checking_peers(t)) {
		if (!panel_peer_neutral(t, resp->data)) {
			panel_trc_conflict(dcp);
			return;
		}
		t->checked++;
		panel_trc_read(dcp, false);
		return;
	}
	if (cookie) {
		if (memcmp(resp->data, t->req.data, size)) {
			panel_trc_finish(dcp, -EIO);
			return;
		}
		t->applied[slot] = t->target;
		t->attempted[slot] = 0;
		t->verify &= ~BIT(slot);
		t->slot = PANEL_INPUT_SLOTS;
		panel_trc_apply(dcp);
		return;
	}

	/*
	 * Read all three slots before changing any of them. A120 only
	 * reports the first TRC record. Require an empty initial set and
	 * exclusive ownership. A failed write may already have landed.
	 */
	if (!memchr_inv(resp->data, 0, size)) {
		t->applied[slot] = 0;
	} else if (panel_slot_matches(t, t->attempted[slot], resp->data)) {
		t->applied[slot] = t->attempted[slot];
	} else if (!panel_slot_matches(t, t->applied[slot], resp->data)) {
		panel_trc_conflict(dcp);
		return;
	}
	t->attempted[slot] = 0;
	if (++t->slot < PANEL_INPUT_SLOTS) {
		panel_trc_read(dcp, false);
		return;
	}
	if (t->target != DCP_COLORSPACE_BT2020 &&
	    !memchr_inv(t->applied, 0, sizeof(t->applied))) {
		t->managed = false;
		panel_trc_finish(dcp, 0);
		return;
	}
	t->slot = 0;
	panel_trc_apply(dcp);
}

static void panel_trc_read(struct apple_dcp *dcp, bool verify)
{
	struct dcp_panel_trc *t = dcp->panel_trc;
	struct dcp_iomfb_get_block_req req = {};
	int ret;

	if (panel_trc_checking_peers(t)) {
		panel_peer_query(&req, t->checked);
	} else {
		if (!verify)
			panel_trc_build(t, t->target);
		req.args = t->req.args;
		req.args.params[0] = 0;
		req.data_size = t->req.data_size;
	}
	ret = iomfb_v27_push_cmd(dcp, dcpep_v27_get_block_a120,
				 sizeof(req), sizeof(struct dcp_iomfb_get_block_resp),
				 &req, panel_trc_read_done, verify ? t : NULL);
	if (ret)
		panel_trc_finish(dcp, ret);
}

/* Continue the same queued transaction. Never wait on the queue from its owner. */
void dcp_panel_trc_chain(struct apple_dcp *dcp, dcp_panel_ready_t done)
{
	const struct dcp_swap_submit_req_h17p *req = &dcp->swap.h17p;
	const struct dcp_surface *p = &req->surf[0].base;
	struct dcp_panel_trc *t = dcp->panel_trc;
	u32 epoch = atomic_read(&dcp->panel_curve_epoch);
	u32 session = atomic_read(&dcp->panel_curve_session);
	u32 target;

	lockdep_assert_held(&dcp->iomfb.lock);
	if (t->session != session) {
		memset(t, 0, sizeof(*t));
		t->session = session;
	}
	/* Even a cursor-only SwapStart can outlive the current mode. */
	if (!t->managed && t->epoch != epoch) {
		t->recheck = false;
		t->checked = 0;
		t->epoch = epoch;
	}
	if (t->cancel_failed) {
		done(dcp, -EIO, 0);
		return;
	}
	if (req->surf_null[0] || !(req->swap.swap_enabled & BIT(0))) {
		/* A cursor-only swap can retain pixels from the previous space. */
		if (dcp_panel_trc_blocks_replay(dcp))
			done(dcp, -EAGAIN, 0);
		else
			done(dcp, 0, 0);
		return;
	}
	if (p->xfer_func == DCP_XFER_FUNC_SRGB && !t->managed) {
		/* An untouched SDR primary ends a failed PQ admission. */
		t->target = DCP_COLORSPACE_UNSPECIFIED;
		t->recheck = false;
		done(dcp, 0, 0);
		return;
	}
	target = panel_surface_space(p);
	if (!dcp->main_display || !target) {
		done(dcp, -EOPNOTSUPP, 0);
		return;
	}
	if (t->epoch == epoch && t->target == target) {
		if (!t->recheck && !t->rearm && t->managed && !panel_trc_stale(dcp)) {
			done(dcp, 0, 0);
			return;
		}
		/*
		 * Revisit foreign slots only on a new target or epoch. A missing
		 * brightness range can recover as soon as the panel reports it.
		 * Transport errors require a fresh inspection on the next primary.
		 */
		if (t->recheck && (t->failure == -EBUSY ||
				   (t->failure == -EAGAIN && !READ_ONCE(dcp->brightness.maximum)))) {
			done(dcp, t->failure, 0);
			return;
		}
	}
	if (t->epoch != epoch)
		t->checked = 0;
	else if (t->target != target && t->checked > PANEL_PEER_COUNT)
		t->checked = PANEL_PEER_COUNT;
	t->failure = 0;
	t->verify = 0;
	t->epoch = epoch;
	t->slot = 0;
	t->target = target;
	t->done = done;
	if (panel_trc_stale(dcp) || dcp->ch_cmd.depth) {
		panel_trc_finish(dcp, -EAGAIN);
		return;
	}
	panel_trc_read(dcp, false);
}
