// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * The built-in panel's scanned-out notch geometry (panel-notch.h), built in
 * so that the display driver and its readers need not load in any order or
 * at all: a reader without a publisher sees the whole panel.
 */
#include <linux/atomic.h>
#include <linux/export.h>
#include <linux/soc/apple/panel-notch.h>

/* apple_panel_notch_pack(): one state, written and read whole. */
static atomic64_t apple_panel_notch_state = ATOMIC64_INIT(0);

/**
 * apple_panel_notch_publish - record what the built-in panel scans out
 * @panel_rows: active rows of the whole panel; 0 withdraws the geometry
 * @top: panel rows hidden above the picture
 * @bottom: panel rows hidden below the picture
 *
 * A @top and @bottom that leave no picture withdraws the geometry.  Safe in any context.
 */
void apple_panel_notch_publish(u32 panel_rows, u32 top, u32 bottom)
{
	atomic64_set(&apple_panel_notch_state,
		     apple_panel_notch_pack(panel_rows, top, bottom));
}
EXPORT_SYMBOL_GPL(apple_panel_notch_publish);

/**
 * apple_panel_notch_get - the last published geometry
 *
 * Return: the geometry, all zero if none is published.  Safe in any context.
 */
struct apple_panel_notch apple_panel_notch_get(void)
{
	return apple_panel_notch_unpack(atomic64_read(&apple_panel_notch_state));
}
EXPORT_SYMBOL_GPL(apple_panel_notch_get);
