// SPDX-License-Identifier: ISC
/*
 * Copyright (c) 2014 Broadcom Corporation
 */

#include <linux/lockdep.h>
#include <linux/types.h>
#include <linux/netdevice.h>

#include <brcmu_utils.h>
#include <brcmu_wifi.h>

#include "core.h"
#include "commonring.h"

void brcmf_commonring_register_cb(struct brcmf_commonring *commonring,
				  int (*cr_ring_bell)(void *ctx),
				  int (*cr_update_rptr)(void *ctx),
				  int (*cr_update_wptr)(void *ctx),
				  int (*cr_write_rptr)(void *ctx),
				  int (*cr_write_wptr)(void *ctx), void *ctx)
{
	commonring->cr_ring_bell = cr_ring_bell;
	commonring->cr_update_rptr = cr_update_rptr;
	commonring->cr_update_wptr = cr_update_wptr;
	commonring->cr_write_rptr = cr_write_rptr;
	commonring->cr_write_wptr = cr_write_wptr;
	commonring->cr_ctx = ctx;
}


void brcmf_commonring_config(struct brcmf_commonring *commonring, u16 depth,
			     u16 item_len, void *buf_addr)
{
	commonring->depth = depth;
	commonring->item_len = item_len;
	commonring->buf_addr = buf_addr;
	if (!commonring->inited) {
		spin_lock_init(&commonring->lock);
		commonring->inited = true;
	}
	commonring->was_full = false;
	commonring->r_ptr = 0;
	commonring->w_ptr = 0;
	commonring->f_ptr = 0;
	if (buf_addr && depth) {
		if (commonring->cr_write_rptr)
			commonring->cr_write_rptr(commonring->cr_ctx);
		if (commonring->cr_write_wptr)
			commonring->cr_write_wptr(commonring->cr_ctx);
	}
}

static bool brcmf_commonring_valid(const struct brcmf_commonring *commonring)
{
	return commonring->buf_addr && commonring->depth &&
	       commonring->r_ptr < commonring->depth &&
	       commonring->w_ptr < commonring->depth;
}

static u16 brcmf_commonring_available(const struct brcmf_commonring *commonring)
{
	if (commonring->r_ptr <= commonring->w_ptr)
		return commonring->depth - commonring->w_ptr +
		       commonring->r_ptr;

	return commonring->r_ptr - commonring->w_ptr;
}

static int brcmf_commonring_update_rptr(struct brcmf_commonring *commonring)
{
	u16 prev_r_ptr = commonring->r_ptr;
	int err;

	err = commonring->cr_update_rptr(commonring->cr_ctx);
	if (err || commonring->r_ptr >= commonring->depth) {
		commonring->r_ptr = prev_r_ptr;
		return err ? err : -EIO;
	}

	return 0;
}

static int brcmf_commonring_update_wptr(struct brcmf_commonring *commonring)
{
	u16 prev_w_ptr = commonring->w_ptr;
	int err;

	err = commonring->cr_update_wptr(commonring->cr_ctx);
	if (err || commonring->w_ptr >= commonring->depth) {
		commonring->w_ptr = prev_w_ptr;
		return err ? err : -EIO;
	}

	return 0;
}

void brcmf_commonring_lock(struct brcmf_commonring *commonring)
		__acquires(&commonring->lock)
{
	unsigned long flags;

	spin_lock_irqsave(&commonring->lock, flags);
	commonring->flags = flags;
}


void brcmf_commonring_unlock(struct brcmf_commonring *commonring)
		__releases(&commonring->lock)
{
	spin_unlock_irqrestore(&commonring->lock, commonring->flags);
}


bool brcmf_commonring_write_available(struct brcmf_commonring *commonring)
{
	u16 available;
	bool retry = true;

	lockdep_assert_held(&commonring->lock);

again:
	if (!brcmf_commonring_valid(commonring))
		return false;

	available = brcmf_commonring_available(commonring);

	if (available > 1) {
		if (!commonring->was_full)
			return true;
		if (available > commonring->depth / 8) {
			commonring->was_full = false;
			return true;
		}
		if (retry && commonring->cr_update_rptr) {
			if (brcmf_commonring_update_rptr(commonring))
				return false;
			retry = false;
			goto again;
		}
		return false;
	}

	if (retry && commonring->cr_update_rptr) {
		if (brcmf_commonring_update_rptr(commonring))
			return false;
		retry = false;
		goto again;
	}

	commonring->was_full = true;
	return false;
}

void *brcmf_commonring_reserve_for_write(struct brcmf_commonring *commonring)
{
	void *ret_ptr;
	u16 available;
	bool retry = true;

again:
	if (!brcmf_commonring_valid(commonring))
		return NULL;

	available = brcmf_commonring_available(commonring);

	if (available > 1) {
		ret_ptr = commonring->buf_addr +
			  ((size_t)commonring->w_ptr * commonring->item_len);
		commonring->w_ptr++;
		if (commonring->w_ptr == commonring->depth)
			commonring->w_ptr = 0;
		return ret_ptr;
	}

	if (retry && commonring->cr_update_rptr) {
		if (brcmf_commonring_update_rptr(commonring))
			return NULL;
		retry = false;
		goto again;
	}

	commonring->was_full = true;
	return NULL;
}

void *
brcmf_commonring_reserve_for_write_multiple(struct brcmf_commonring *commonring,
					    u16 n_items, u16 *alloced)
{
	void *ret_ptr;
	u16 available;
	bool retry = true;

	*alloced = 0;

again:
	if (!brcmf_commonring_valid(commonring))
		return NULL;

	available = brcmf_commonring_available(commonring);

	if (available > 1) {
		ret_ptr = commonring->buf_addr +
			  ((size_t)commonring->w_ptr * commonring->item_len);
		*alloced = min_t(u16, n_items, available - 1);
		if (*alloced > commonring->depth - commonring->w_ptr)
			*alloced = commonring->depth - commonring->w_ptr;
		commonring->w_ptr += *alloced;
		if (commonring->w_ptr == commonring->depth)
			commonring->w_ptr = 0;
		return ret_ptr;
	}

	if (retry && commonring->cr_update_rptr) {
		if (brcmf_commonring_update_rptr(commonring))
			return NULL;
		retry = false;
		goto again;
	}

	commonring->was_full = true;
	return NULL;
}

int brcmf_commonring_write_complete(struct brcmf_commonring *commonring)
{
	int err;

	if (!commonring->buf_addr || !commonring->depth ||
	    commonring->w_ptr >= commonring->depth)
		return -EINVAL;

	if (commonring->cr_write_wptr) {
		err = commonring->cr_write_wptr(commonring->cr_ctx);
		if (err)
			return err;
	}

	commonring->f_ptr = commonring->w_ptr;

	if (commonring->cr_ring_bell)
		return commonring->cr_ring_bell(commonring->cr_ctx);

	return -EIO;
}

void brcmf_commonring_write_cancel(struct brcmf_commonring *commonring,
				   u16 n_items)
{
	if (!commonring->depth || commonring->w_ptr >= commonring->depth)
		return;

	n_items %= commonring->depth;
	if (n_items <= commonring->w_ptr)
		commonring->w_ptr -= n_items;
	else
		commonring->w_ptr = commonring->depth -
				    (n_items - commonring->w_ptr);
}

void *brcmf_commonring_get_read_ptr(struct brcmf_commonring *commonring,
				    u16 *n_items)
{
	*n_items = 0;

	if (!brcmf_commonring_valid(commonring))
		return NULL;

	if (commonring->cr_update_wptr &&
	    brcmf_commonring_update_wptr(commonring))
		return NULL;

	*n_items = (commonring->w_ptr >= commonring->r_ptr) ?
				(commonring->w_ptr - commonring->r_ptr) :
				(commonring->depth - commonring->r_ptr);

	if (*n_items == 0)
		return NULL;

	return commonring->buf_addr +
	       ((size_t)commonring->r_ptr * commonring->item_len);
}

int brcmf_commonring_read_complete(struct brcmf_commonring *commonring,
				   u16 n_items)
{
	if (!commonring->buf_addr || !commonring->depth ||
	    commonring->r_ptr >= commonring->depth ||
	    n_items > commonring->depth - commonring->r_ptr)
		return -EINVAL;

	commonring->r_ptr += n_items;
	if (commonring->r_ptr == commonring->depth)
		commonring->r_ptr = 0;

	if (commonring->cr_write_rptr)
		return commonring->cr_write_rptr(commonring->cr_ctx);

	return -EIO;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_BRCMFMAC_KUNIT_TEST) && !defined(MODULE)
#include <kunit/test.h>
#include <linux/limits.h>

struct brcmf_cr_kunit_ctx {
	struct brcmf_commonring *ring;
	int update_rptr_ret;
	int update_wptr_ret;
	int write_rptr_ret;
	int write_wptr_ret;
	int ring_bell_ret;
	bool set_rptr;
	bool set_wptr;
	u16 next_rptr;
	u16 next_wptr;
	u16 last_written_rptr;
	u16 last_written_wptr;
	unsigned int update_rptr_calls;
	unsigned int update_wptr_calls;
	unsigned int write_rptr_calls;
	unsigned int write_wptr_calls;
	unsigned int ring_bell_calls;
};

static int brcmf_cr_kunit_ring_bell(void *data)
{
	struct brcmf_cr_kunit_ctx *ctx = data;

	ctx->ring_bell_calls++;
	return ctx->ring_bell_ret;
}

static int brcmf_cr_kunit_update_rptr(void *data)
{
	struct brcmf_cr_kunit_ctx *ctx = data;

	ctx->update_rptr_calls++;
	if (ctx->set_rptr)
		ctx->ring->r_ptr = ctx->next_rptr;
	return ctx->update_rptr_ret;
}

static int brcmf_cr_kunit_update_wptr(void *data)
{
	struct brcmf_cr_kunit_ctx *ctx = data;

	ctx->update_wptr_calls++;
	if (ctx->set_wptr)
		ctx->ring->w_ptr = ctx->next_wptr;
	return ctx->update_wptr_ret;
}

static int brcmf_cr_kunit_write_rptr(void *data)
{
	struct brcmf_cr_kunit_ctx *ctx = data;

	ctx->write_rptr_calls++;
	ctx->last_written_rptr = ctx->ring->r_ptr;
	return ctx->write_rptr_ret;
}

static int brcmf_cr_kunit_write_wptr(void *data)
{
	struct brcmf_cr_kunit_ctx *ctx = data;

	ctx->write_wptr_calls++;
	ctx->last_written_wptr = ctx->ring->w_ptr;
	return ctx->write_wptr_ret;
}

static void brcmf_cr_kunit_init(struct brcmf_commonring *ring,
				struct brcmf_cr_kunit_ctx *ctx,
				u16 depth, u16 item_len, void *buf)
{
	memset(ring, 0, sizeof(*ring));
	memset(ctx, 0, sizeof(*ctx));
	ctx->ring = ring;
	brcmf_commonring_register_cb(ring,
				     brcmf_cr_kunit_ring_bell,
				     brcmf_cr_kunit_update_rptr,
				     brcmf_cr_kunit_update_wptr,
				     brcmf_cr_kunit_write_rptr,
				     brcmf_cr_kunit_write_wptr,
				     ctx);
	brcmf_commonring_config(ring, depth, item_len, buf);
	ctx->write_rptr_calls = 0;
	ctx->write_wptr_calls = 0;
}

static bool brcmf_cr_kunit_write_available(struct brcmf_commonring *ring)
{
	bool avail;

	brcmf_commonring_lock(ring);
	avail = brcmf_commonring_write_available(ring);
	brcmf_commonring_unlock(ring);
	return avail;
}

static void brcmf_commonring_invalid_state_rejected_test(struct kunit *test)
{
	struct brcmf_commonring ring;
	struct brcmf_cr_kunit_ctx ctx;
	u8 buf[8 * 16];
	u16 alloced, n_items;

	/* Zero depth must be rejected cleanly without division or OOB. */
	brcmf_cr_kunit_init(&ring, &ctx, 0, 16, buf);
	alloced = 0xdead;
	n_items = 0xdead;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 2,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), -EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 1), -EINVAL);
	brcmf_commonring_write_cancel(&ring, 1);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);
	KUNIT_EXPECT_EQ(test, ctx.update_rptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.update_wptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.write_wptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ring_bell_calls, 0U);

	/* NULL buf_addr with non-zero indices must never return NULL + offset. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, NULL);
	ring.r_ptr = 2;
	ring.w_ptr = 4;
	alloced = 0xbeef;
	n_items = 0xbeef;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 2,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), -EINVAL);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, ctx.ring_bell_calls, 0U);

	/* Out-of-bounds r_ptr >= depth must be rejected. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 8;
	ring.w_ptr = 2;
	alloced = 1;
	n_items = 1;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 2,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 1), -EINVAL);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)8);

	/* Out-of-bounds w_ptr >= depth must be rejected. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 1;
	ring.w_ptr = 12;
	alloced = 1;
	n_items = 1;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 2,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), -EINVAL);
	brcmf_commonring_write_cancel(&ring, 2);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)12);
	KUNIT_EXPECT_EQ(test, ctx.write_wptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ring_bell_calls, 0U);
}

static void brcmf_commonring_update_cb_errors_and_oob_test(struct kunit *test)
{
	struct brcmf_commonring ring;
	struct brcmf_cr_kunit_ctx ctx;
	u8 buf[8 * 16];
	u16 alloced, n_items;

	/* cr_update_rptr failure on full ring must fail and restore r_ptr. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 0;
	ring.w_ptr = 7;
	ctx.update_rptr_ret = -EIO;
	ctx.set_rptr = true;
	ctx.next_rptr = 3;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	alloced = 5;
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 3,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);

	/* cr_update_rptr returning 0 with OOB r_ptr must fail and restore r_ptr. */
	ctx.update_rptr_ret = 0;
	ctx.next_rptr = 8;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	ctx.next_rptr = U16_MAX;
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	KUNIT_EXPECT_NULL(test,
			  brcmf_commonring_reserve_for_write_multiple(&ring, 2,
								      &alloced));
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);

	/* cr_update_rptr error on was_full low-watermark path must fail cleanly. */
	brcmf_cr_kunit_init(&ring, &ctx, 16, 16, buf);
	ring.was_full = true;
	ring.r_ptr = 2;
	ring.w_ptr = 0;
	ctx.update_rptr_ret = -EIO;
	ctx.set_rptr = true;
	ctx.next_rptr = 10;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)2);
	KUNIT_EXPECT_TRUE(test, ring.was_full);

	/* cr_update_wptr error or OOB w_ptr must return NULL with n_items == 0. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 1;
	ring.w_ptr = 3;
	ctx.update_wptr_ret = -EIO;
	ctx.set_wptr = true;
	ctx.next_wptr = 5;
	n_items = 9;
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)3);

	ctx.update_wptr_ret = 0;
	ctx.next_wptr = 8;
	n_items = 9;
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)3);

	ctx.next_wptr = U16_MAX;
	n_items = 9;
	KUNIT_EXPECT_NULL(test, brcmf_commonring_get_read_ptr(&ring, &n_items));
	KUNIT_EXPECT_EQ(test, n_items, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)3);

	/* cr_write_wptr error in write_complete must abort before ringing bell. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.w_ptr = 3;
	ctx.write_wptr_ret = -EIO;
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), -EIO);
	KUNIT_EXPECT_EQ(test, ctx.write_wptr_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.ring_bell_calls, 0U);
	KUNIT_EXPECT_EQ(test, ring.f_ptr, (u16)0);
}

static void brcmf_commonring_write_cancel_wrap_test(struct kunit *test)
{
	struct brcmf_commonring ring;
	struct brcmf_cr_kunit_ctx ctx;
	u8 buf[8 * 16];
	u16 alloced;
	void *ptr;

	/* Zero cancel at w_ptr == 0 must not set w_ptr = depth. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	brcmf_commonring_write_cancel(&ring, 0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);

	/* Wrap backwards from w_ptr == 0. */
	brcmf_commonring_write_cancel(&ring, 3);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)5);

	/* Non-zero w_ptr < n_items must wrap cleanly without u16 underflow. */
	ring.w_ptr = 2;
	brcmf_commonring_write_cancel(&ring, 5);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)5);

	/* Normal non-wrapping cancel. */
	ring.w_ptr = 6;
	brcmf_commonring_write_cancel(&ring, 4);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)2);

	/* Exact depth and > depth cancels stay modulo depth without underflow. */
	brcmf_commonring_write_cancel(&ring, 8);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)2);
	brcmf_commonring_write_cancel(&ring, 19);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)7);

	/* U16_MAX cancel on small ring and large depth must not overflow. */
	ring.w_ptr = 0;
	brcmf_commonring_write_cancel(&ring, U16_MAX);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)1);

	ring.depth = U16_MAX;
	ring.w_ptr = 0;
	brcmf_commonring_write_cancel(&ring, U16_MAX - 1);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)1);

	/* Reserve across wrap boundary to w_ptr == 0, then cancel partial tail. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 2;
	ring.w_ptr = 5;
	ptr = brcmf_commonring_reserve_for_write_multiple(&ring, 4, &alloced);
	KUNIT_ASSERT_PTR_EQ(test, ptr, buf + 5 * 16);
	KUNIT_EXPECT_EQ(test, alloced, (u16)3);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);
	brcmf_commonring_write_cancel(&ring, 2);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)6);
}

static void brcmf_commonring_read_complete_bounds_test(struct kunit *test)
{
	struct brcmf_commonring ring;
	struct brcmf_cr_kunit_ctx ctx;
	u8 buf[8 * 16];
	u16 n_items;
	void *ptr;

	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.r_ptr = 2;
	ring.w_ptr = 7;

	/* Normal advance within ring. */
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 3), 0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)5);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.last_written_rptr, (u16)5);

	/* Zero-item completion keeps r_ptr valid. */
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 0), 0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)5);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 2U);

	/* Oversized completion > depth - r_ptr must fail without mutating r_ptr. */
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 4), -EINVAL);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)5);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 2U);

	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, U16_MAX),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)5);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 2U);

	/* Subsequent read still sees valid r_ptr and in-bounds count. */
	ptr = brcmf_commonring_get_read_ptr(&ring, &n_items);
	KUNIT_ASSERT_PTR_EQ(test, ptr, buf + 5 * 16);
	KUNIT_EXPECT_EQ(test, n_items, (u16)2);

	/* Exact completion to depth wraps r_ptr cleanly to 0. */
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 3), 0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 3U);
	KUNIT_EXPECT_EQ(test, ctx.last_written_rptr, (u16)0);
}

static void brcmf_commonring_normal_write_read_wrap_test(struct kunit *test)
{
	struct brcmf_commonring ring;
	struct brcmf_cr_kunit_ctx ctx;
	u8 buf[8 * 16];
	u16 alloced, n_items;
	void *ptr;

	/* Re-config clears was_full and resets pointers. */
	brcmf_cr_kunit_init(&ring, &ctx, 8, 16, buf);
	ring.was_full = true;
	brcmf_commonring_config(&ring, 8, 16, buf);
	KUNIT_EXPECT_FALSE(test, ring.was_full);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.f_ptr, (u16)0);

	/* Zero-item multi-reserve succeeds without moving w_ptr. */
	ptr = brcmf_commonring_reserve_for_write_multiple(&ring, 0, &alloced);
	KUNIT_ASSERT_PTR_EQ(test, ptr, &buf[0]);
	KUNIT_EXPECT_EQ(test, alloced, (u16)0);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);

	/* Fill all 7 usable slots, verify full detection and r_ptr recovery. */
	ptr = brcmf_commonring_reserve_for_write_multiple(&ring, 10, &alloced);
	KUNIT_ASSERT_PTR_EQ(test, ptr, &buf[0]);
	KUNIT_EXPECT_EQ(test, alloced, (u16)7);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)7);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), 0);
	KUNIT_EXPECT_EQ(test, ring.f_ptr, (u16)7);

	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	KUNIT_EXPECT_TRUE(test, ring.was_full);

	/* Firmware consumes 4 items; write_available recovers and clears was_full. */
	ctx.set_rptr = true;
	ctx.next_rptr = 4;
	KUNIT_EXPECT_TRUE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_FALSE(test, ring.was_full);

	/* Single reserve wraps w_ptr from 7 to 0, then writes slots 0 and 1. */
	ptr = brcmf_commonring_reserve_for_write(&ring);
	KUNIT_ASSERT_PTR_EQ(test, ptr, buf + 7 * 16);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)0);

	ptr = brcmf_commonring_reserve_for_write_multiple(&ring, 2, &alloced);
	KUNIT_ASSERT_PTR_EQ(test, ptr, &buf[0]);
	KUNIT_EXPECT_EQ(test, alloced, (u16)2);
	KUNIT_EXPECT_EQ(test, ring.w_ptr, (u16)2);

	/* Wrapped read: first tail [4, 8), then head [0, 2). */
	ctx.set_wptr = true;
	ctx.next_wptr = 2;
	ptr = brcmf_commonring_get_read_ptr(&ring, &n_items);
	KUNIT_ASSERT_PTR_EQ(test, ptr, buf + 4 * 16);
	KUNIT_EXPECT_EQ(test, n_items, (u16)4);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, n_items), 0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)0);

	ptr = brcmf_commonring_get_read_ptr(&ring, &n_items);
	KUNIT_ASSERT_PTR_EQ(test, ptr, &buf[0]);
	KUNIT_EXPECT_EQ(test, n_items, (u16)2);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, n_items), 0);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)2);

	/* NULL update callbacks keep full/read semantics without crashing. */
	brcmf_commonring_register_cb(&ring, NULL, NULL, NULL, NULL, NULL, NULL);
	ring.r_ptr = 0;
	ring.w_ptr = 7;
	ring.was_full = false;
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));
	KUNIT_EXPECT_TRUE(test, ring.was_full);
	KUNIT_EXPECT_NULL(test, brcmf_commonring_reserve_for_write(&ring));
	ptr = brcmf_commonring_get_read_ptr(&ring, &n_items);
	KUNIT_ASSERT_PTR_EQ(test, ptr, &buf[0]);
	KUNIT_EXPECT_EQ(test, n_items, (u16)7);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_read_complete(&ring, 2), -EIO);
	KUNIT_EXPECT_EQ(test, ring.r_ptr, (u16)2);
	KUNIT_EXPECT_EQ(test, brcmf_commonring_write_complete(&ring), -EIO);
}

static void brcmf_commonring_config_lock_init_and_reconfig_test(struct kunit *test)
{
	struct brcmf_commonring ring = {};
	struct brcmf_cr_kunit_ctx ctx = {};
	u8 buf[8 * 16];

	ctx.ring = &ring;
	brcmf_commonring_register_cb(&ring,
				     brcmf_cr_kunit_ring_bell,
				     brcmf_cr_kunit_update_rptr,
				     brcmf_cr_kunit_update_wptr,
				     brcmf_cr_kunit_write_rptr,
				     brcmf_cr_kunit_write_wptr,
				     &ctx);

	/*
	 * Pre-initializing an empty flowring sets up commonring->lock once
	 * without pushing indices to the device.
	 */
	brcmf_commonring_config(&ring, 0, 0, NULL);
	KUNIT_EXPECT_TRUE(test, ring.inited);
	KUNIT_EXPECT_NULL(test, ring.buf_addr);
	KUNIT_EXPECT_EQ(test, ring.depth, (u16)0);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 0U);
	KUNIT_EXPECT_EQ(test, ctx.write_wptr_calls, 0U);
	KUNIT_EXPECT_FALSE(test, brcmf_cr_kunit_write_available(&ring));

	/*
	 * Reconfiguring under commonring->lock must preserve the held lock,
	 * publish the buffer, and reset device indices once.
	 */
	brcmf_commonring_lock(&ring);
	brcmf_commonring_config(&ring, 8, 16, buf);
	KUNIT_EXPECT_TRUE(test, brcmf_commonring_write_available(&ring));
	brcmf_commonring_unlock(&ring);

	KUNIT_EXPECT_PTR_EQ(test, ring.buf_addr, &buf[0]);
	KUNIT_EXPECT_EQ(test, ring.depth, (u16)8);
	KUNIT_EXPECT_EQ(test, ctx.write_rptr_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.write_wptr_calls, 1U);
}

static struct kunit_case brcmf_commonring_cases[] = {
	KUNIT_CASE(brcmf_commonring_invalid_state_rejected_test),
	KUNIT_CASE(brcmf_commonring_update_cb_errors_and_oob_test),
	KUNIT_CASE(brcmf_commonring_write_cancel_wrap_test),
	KUNIT_CASE(brcmf_commonring_read_complete_bounds_test),
	KUNIT_CASE(brcmf_commonring_normal_write_read_wrap_test),
	KUNIT_CASE(brcmf_commonring_config_lock_init_and_reconfig_test),
	{}
};

static struct kunit_suite brcmf_commonring_suite = {
	.name = "brcmfmac-commonring",
	.test_cases = brcmf_commonring_cases,
};

kunit_test_suite(brcmf_commonring_suite);
#endif
