// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * KUnit tests for the built-in panel's notch geometry (panel-notch.h): the
 * record's packed form, and the translation of a whole-panel touch axis onto the
 * picture between a hidden notch and hidden bottom corners.
 */
#include <kunit/test.h>
#include <linux/soc/apple/panel-notch.h>

/* A 1986-row panel with 96 notch and 54 bottom rows, its touch axis 1986 positions. */
#define ROWS	1986
#define NOTCH	96
#define BOTTOM	54

/* The record's word, on a value of the test's own: the live record is the display's. */
static void panel_notch_state(struct kunit *test)
{
	struct apple_panel_notch n;
	int i;

	/* Neither edge, the top, the bottom, both. */
	for (i = 0; i < 4; i++) {
		u32 top = i & 1 ? NOTCH : 0, bottom = i & 2 ? BOTTOM : 0;

		n = apple_panel_notch_unpack(apple_panel_notch_pack(ROWS, top, bottom));
		KUNIT_EXPECT_EQ(test, n.panel_rows, ROWS);
		KUNIT_EXPECT_EQ(test, n.top, top);
		KUNIT_EXPECT_EQ(test, n.bottom, bottom);
	}

	/* Withdrawn, or no picture left: nothing published. */
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(0, NOTCH, BOTTOM), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(ROWS, ROWS, 0), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(ROWS, 0, ROWS), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(ROWS, ROWS - BOTTOM, BOTTOM), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(ROWS, U32_MAX, 1), 0);
	KUNIT_EXPECT_EQ(test, apple_panel_notch_pack(ROWS, 1, U32_MAX), 0);
	n = apple_panel_notch_unpack(0);
	KUNIT_EXPECT_EQ(test, n.panel_rows, 0);
	KUNIT_EXPECT_EQ(test, n.top, 0);
	KUNIT_EXPECT_EQ(test, n.bottom, 0);
}

static void panel_notch_expect_band(struct kunit *test, struct apple_panel_notch n,
				    u32 size, u32 top, u32 bottom)
{
	struct apple_panel_band band = apple_panel_notch_band(&n, size);

	KUNIT_EXPECT_EQ(test, band.top, top);
	KUNIT_EXPECT_EQ(test, band.bottom, bottom);
}

static void panel_notch_band(struct kunit *test)
{
	struct apple_panel_notch both = { ROWS, NOTCH, BOTTOM };

	panel_notch_expect_band(test, both, ROWS, NOTCH, BOTTOM);
	/* An axis of another size gets the bands in its own positions. */
	panel_notch_expect_band(test, both, ROWS / 2, NOTCH / 2, BOTTOM / 2);
	panel_notch_expect_band(test, both, 2 * ROWS, 2 * NOTCH, 2 * BOTTOM);
	panel_notch_expect_band(test, both, 1, 0, 0);
	panel_notch_expect_band(test, (struct apple_panel_notch){ ROWS, NOTCH, 0 },
				ROWS, NOTCH, 0);
	panel_notch_expect_band(test, (struct apple_panel_notch){ ROWS, 0, BOTTOM },
				ROWS, 0, BOTTOM);
	panel_notch_expect_band(test, (struct apple_panel_notch){ ROWS, 0, 0 }, ROWS, 0, 0);
	panel_notch_expect_band(test, (struct apple_panel_notch){ }, ROWS, 0, 0);
	panel_notch_expect_band(test, (struct apple_panel_notch){ ROWS, ROWS, 0 }, ROWS, 0, 0);
	panel_notch_expect_band(test, (struct apple_panel_notch){ ROWS, NOTCH, ROWS - NOTCH },
				ROWS, 0, 0);
}

static void panel_notch_map_shown(struct kunit *test)
{
	const struct apple_panel_band none = { };
	u32 y, out;

	/* No band: identity everywhere, nothing dropped. */
	for (y = 0; y < ROWS; y += 97) {
		KUNIT_EXPECT_TRUE(test, apple_panel_notch_map(&none, ROWS, y, &out));
		KUNIT_EXPECT_EQ(test, out, y);
	}
	KUNIT_EXPECT_TRUE(test, apple_panel_notch_map(&none, ROWS, ROWS - 1, &out));
	KUNIT_EXPECT_EQ(test, out, ROWS - 1);
}

/* The top hidden, the bottom, and both. */
static void panel_notch_map_hidden(struct kunit *test)
{
	int i;

	for (i = 1; i < 4; i++) {
		const struct apple_panel_band band = {
			.top = i & 1 ? NOTCH : 0,
			.bottom = i & 2 ? BOTTOM : 0,
		};
		u32 end = ROWS - 1 - band.bottom;
		u32 y, out, last = 0;

		/* A band is dropped and pinned to the picture's edge next to it. */
		if (band.top) {
			KUNIT_EXPECT_FALSE(test, apple_panel_notch_map(&band, ROWS, 0, &out));
			KUNIT_EXPECT_EQ(test, out, 0);
			KUNIT_EXPECT_FALSE(test, apple_panel_notch_map(&band, ROWS,
								       band.top - 1, &out));
			KUNIT_EXPECT_EQ(test, out, 0);
		}
		if (band.bottom) {
			KUNIT_EXPECT_FALSE(test, apple_panel_notch_map(&band, ROWS,
								       end + 1, &out));
			KUNIT_EXPECT_EQ(test, out, ROWS - 1);
			KUNIT_EXPECT_FALSE(test, apple_panel_notch_map(&band, ROWS,
								       ROWS - 1, &out));
			KUNIT_EXPECT_EQ(test, out, ROWS - 1);
		}

		/* The picture's edges are the axis's edges. */
		KUNIT_EXPECT_TRUE(test, apple_panel_notch_map(&band, ROWS, band.top, &out));
		KUNIT_EXPECT_EQ(test, out, 0);
		KUNIT_EXPECT_TRUE(test, apple_panel_notch_map(&band, ROWS, end, &out));
		KUNIT_EXPECT_EQ(test, out, ROWS - 1);
		apple_panel_notch_map(&band, ROWS, ROWS + 5, &out);
		KUNIT_EXPECT_EQ(test, out, ROWS - 1);

		/* Monotonic, no gap wider than the stretch. */
		for (y = band.top; y <= end; y++) {
			KUNIT_ASSERT_TRUE(test, apple_panel_notch_map(&band, ROWS, y, &out));
			if (y > band.top) {
				KUNIT_EXPECT_GE(test, out, last);
				KUNIT_EXPECT_LE(test, out - last, 2);
			}
			last = out;
		}
	}
}

static struct kunit_case panel_notch_cases[] = {
	KUNIT_CASE(panel_notch_state),
	KUNIT_CASE(panel_notch_band),
	KUNIT_CASE(panel_notch_map_shown),
	KUNIT_CASE(panel_notch_map_hidden),
	{ }
};

static struct kunit_suite panel_notch_suite = {
	.name = "apple-panel-notch",
	.test_cases = panel_notch_cases,
};

kunit_test_suite(panel_notch_suite);

MODULE_DESCRIPTION("KUnit tests for the Apple panel notch geometry");
MODULE_LICENSE("Dual MIT/GPL");
