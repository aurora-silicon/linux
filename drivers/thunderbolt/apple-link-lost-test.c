// SPDX-License-Identifier: GPL-2.0-only
/*
 * When the Apple USB4 driver may restart a port whose peer link went away
 * with the cable attached, as far as the port's USB side is concerned
 * (apple-link-lost.h). No hardware is used.
 */
#include <kunit/test.h>
#include <linux/module.h>

#include "apple-link-lost.h"

#define SETTLE msecs_to_jiffies(APPLE_LINK_LOST_USB_SETTLE_MS)

/* apple.c checks a lost link this long after the loss (APPLE_CIO_LINK_LOST_MS) */
#define LINK_LOST_CHECK_MS 3000

static void link_lost_usb_partner_classes(struct kunit *test)
{
	/* A host's USB function: a CDC ACM proxy, a composite gadget, DFU */
	KUNIT_EXPECT_TRUE(test, apple_link_lost_usb_partner(true, USB_CLASS_PER_INTERFACE));
	KUNIT_EXPECT_TRUE(test, apple_link_lost_usb_partner(true, USB_CLASS_COMM));
	KUNIT_EXPECT_TRUE(test, apple_link_lost_usb_partner(true, USB_CLASS_MISC));
	KUNIT_EXPECT_TRUE(test, apple_link_lost_usb_partner(true, USB_CLASS_VENDOR_SPEC));
	/* A dock's USB 2.0 hub and an alternate mode Billboard are not hosts */
	KUNIT_EXPECT_FALSE(test, apple_link_lost_usb_partner(true, USB_CLASS_HUB));
	KUNIT_EXPECT_FALSE(test, apple_link_lost_usb_partner(true, USB_CLASS_BILLBOARD));
	/* Whatever sits behind a hub is the hub's */
	KUNIT_EXPECT_FALSE(test, apple_link_lost_usb_partner(false, USB_CLASS_PER_INTERFACE));
	KUNIT_EXPECT_FALSE(test, apple_link_lost_usb_partner(false, USB_CLASS_COMM));
	KUNIT_EXPECT_FALSE(test, apple_link_lost_usb_partner(false, USB_CLASS_HUB));
}

static void link_lost_usb_present_holds(struct kunit *test)
{
	unsigned long delay = 1234;

	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_PRESENT,
						       false, 0, 0, &delay),
			APPLE_LINK_LOST_HOLD);
	/* However long the link has been down, and whatever left before */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_PRESENT,
						       true, 0, 100 * SETTLE, &delay),
			APPLE_LINK_LOST_HOLD);
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_PRESENT,
						       true, 5, 5, &delay),
			APPLE_LINK_LOST_HOLD);
	/* A hold sets no delay: the device's disconnect asks for the next look */
	KUNIT_EXPECT_EQ(test, delay, 1234UL);
}

static void link_lost_usb_leaving_settles(struct kunit *test)
{
	unsigned long delay = 0;

	/* Being disconnected right now: a full settle, whatever came before */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_LEAVING,
						       false, 0, 1000, &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, SETTLE);
	delay = 0;
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_LEAVING,
						       true, 0, 100 * SETTLE, &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, SETTLE);
}

/* A port that never had such a device keeps the restart rules it had */
static void link_lost_usb_none_proceeds(struct kunit *test)
{
	unsigned long delay = 1234;

	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       false, 0, 0, &delay),
			APPLE_LINK_LOST_PROCEED);
	/* left_at means nothing without left */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       false, 1000, 1001, &delay),
			APPLE_LINK_LOST_PROCEED);
	KUNIT_EXPECT_EQ(test, delay, 1234UL);
}

static void link_lost_usb_left_settles(struct kunit *test)
{
	unsigned long left_at = 50000, delay;

	/* Gone just now: wait out the whole settle */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at, &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, SETTLE);
	/* Partway: only the rest */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + SETTLE / 2,
						       &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, SETTLE - SETTLE / 2);
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + SETTLE - 1,
						       &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, 1UL);
	/* Settled: the usual rules again */
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + SETTLE,
						       &delay),
			APPLE_LINK_LOST_PROCEED);
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + 1000 * SETTLE,
						       &delay),
			APPLE_LINK_LOST_PROCEED);
}

static void link_lost_usb_jiffies_wrap(struct kunit *test)
{
	unsigned long left_at = ULONG_MAX - 5, delay;

	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + 10, &delay),
			APPLE_LINK_LOST_SETTLE);
	KUNIT_EXPECT_EQ(test, delay, SETTLE - 10);
	KUNIT_EXPECT_EQ(test, apple_link_lost_usb_gate(APPLE_LINK_LOST_USB_NONE,
						       true, left_at, left_at + SETTLE,
						       &delay),
			APPLE_LINK_LOST_PROCEED);
}

/*
 * Replay of a port: the cable partner's own USB device coming and going and
 * the link going away, at times in ms. The driver's checks are modelled as
 * apple.c schedules them: LINK_LOST_CHECK_MS after a loss, after the gate's
 * delay for a settle, and APPLE_LINK_LOST_USB_SETTLE_MS after the
 * disconnect of a device that held the restart back. Restarts allowed are
 * recorded, in jiffies from the start, and end the replay's checks, as a
 * restart starts the port anew.
 */
enum replay_what {
	REPLAY_DEV_ADD,
	REPLAY_DEV_REMOVE,
	REPLAY_LINK_LOST,
	REPLAY_END,
};

struct replay_event {
	unsigned int ms;
	enum replay_what what;
};

#define REPLAY_MAX_RESTARTS 4

struct replay_result {
	unsigned int restarts;
	unsigned long restart_at[REPLAY_MAX_RESTARTS];
	unsigned int holds;
};

static void replay(const struct replay_event *ev, unsigned long base,
		   struct replay_result *res)
{
	unsigned long left_at = 0, next = 0, delay, j;
	bool present = false, left = false, held = false, pending = false;

	memset(res, 0, sizeof(*res));
	for (j = 0; ; j++) {
		unsigned long now = base + j;

		for (; ev->what != REPLAY_END && msecs_to_jiffies(ev->ms) <= j; ev++) {
			switch (ev->what) {
			case REPLAY_DEV_ADD:
				present = true;
				break;
			case REPLAY_DEV_REMOVE:
				present = false;
				left = true;
				left_at = now;
				if (held) {
					pending = true;
					next = now + SETTLE;
				}
				break;
			case REPLAY_LINK_LOST:
				pending = true;
				next = now + msecs_to_jiffies(LINK_LOST_CHECK_MS);
				break;
			case REPLAY_END:
				break;
			}
		}
		if (ev->what == REPLAY_END && msecs_to_jiffies(ev->ms) <= j)
			return;
		if (!pending || time_before(now, next))
			continue;
		pending = false;
		switch (apple_link_lost_usb_gate(present ? APPLE_LINK_LOST_USB_PRESENT :
						 APPLE_LINK_LOST_USB_NONE,
						 left, left_at, now, &delay)) {
		case APPLE_LINK_LOST_HOLD:
			held = true;
			res->holds++;
			break;
		case APPLE_LINK_LOST_SETTLE:
			held = false;
			pending = true;
			next = now + delay;
			break;
		case APPLE_LINK_LOST_PROCEED:
			held = false;
			if (res->restarts < REPLAY_MAX_RESTARTS)
				res->restart_at[res->restarts] = j;
			res->restarts++;
			break;
		}
	}
}

/* Jiffies from the start of a replay: an event at @ms plus @after_ms */
static unsigned long replay_at(unsigned int ms, unsigned int after_ms)
{
	return msecs_to_jiffies(ms) + msecs_to_jiffies(after_ms);
}

/*
 * linux#6631, J773g Back Left, 19:59:00Z as 0: the peer's Stage 1 proxy is
 * connected when the sideband drops, leaves at 14 s for the chainloaded
 * proxy, which is there 2 s later and stays. Main restarted the port at 3,
 * 17 and 29 s and disconnected the proxy each time. Then the peer boots on
 * without a proxy: once its device has been gone for the settle, the port
 * may be restarted again.
 */
static const struct replay_event replay_6631[] = {
	{ 0, REPLAY_DEV_ADD },		/* Stage 1 proxy, enumerated earlier */
	{ 1000, REPLAY_LINK_LOST },	/* "SBX disconnected!" */
	{ 14000, REPLAY_DEV_REMOVE },	/* the chainload */
	{ 16000, REPLAY_DEV_ADD },	/* chainloaded proxy */
	{ 600000, REPLAY_DEV_REMOVE },	/* the peer boots on, no proxy */
	{ 700000, REPLAY_END },
};

static void link_lost_usb_replay_6631(struct kunit *test)
{
	struct replay_result res;

	replay(replay_6631, 0, &res);
	KUNIT_EXPECT_EQ(test, res.holds, 2U);
	KUNIT_EXPECT_EQ(test, res.restarts, 1U);
	KUNIT_EXPECT_EQ(test, res.restart_at[0],
			replay_at(600000, APPLE_LINK_LOST_USB_SETTLE_MS));

	/* The same across a jiffies wrap */
	replay(replay_6631, ULONG_MAX - msecs_to_jiffies(15000), &res);
	KUNIT_EXPECT_EQ(test, res.holds, 2U);
	KUNIT_EXPECT_EQ(test, res.restarts, 1U);
	KUNIT_EXPECT_EQ(test, res.restart_at[0],
			replay_at(600000, APPLE_LINK_LOST_USB_SETTLE_MS));
}

/*
 * The proxy is between two stages exactly when the first check runs: gone
 * at 1 s, back at 4 s. The check at 3 s waits out the settle instead of
 * restarting into the next proxy's enumeration.
 */
static const struct replay_event replay_gap[] = {
	{ 0, REPLAY_DEV_ADD },
	{ 0, REPLAY_LINK_LOST },
	{ 1000, REPLAY_DEV_REMOVE },
	{ 4000, REPLAY_DEV_ADD },
	{ 120000, REPLAY_END },
};

static void link_lost_usb_replay_gap(struct kunit *test)
{
	struct replay_result res;

	replay(replay_gap, 0, &res);
	KUNIT_EXPECT_EQ(test, res.restarts, 0U);
	KUNIT_EXPECT_EQ(test, res.holds, 1U);
}

/*
 * A peer Mac that reboots with no USB device of its own on the port (the
 * case the restart was added for, linux#1338 and #3109), or a dock whose
 * only device on a root port is its hub: the first check restarts, at
 * LINK_LOST_CHECK_MS, as before.
 */
static const struct replay_event replay_host_reboot[] = {
	{ 5000, REPLAY_LINK_LOST },
	{ 60000, REPLAY_END },
};

static void link_lost_usb_replay_unchanged(struct kunit *test)
{
	struct replay_result res;

	replay(replay_host_reboot, 0, &res);
	KUNIT_EXPECT_EQ(test, res.holds, 0U);
	KUNIT_EXPECT_EQ(test, res.restarts, 1U);
	KUNIT_EXPECT_EQ(test, res.restart_at[0], replay_at(5000, LINK_LOST_CHECK_MS));
}

/* A proxy that left long before the link went does not delay the restart */
static const struct replay_event replay_old_proxy[] = {
	{ 0, REPLAY_DEV_ADD },
	{ 2000, REPLAY_DEV_REMOVE },
	{ 60000, REPLAY_LINK_LOST },
	{ 120000, REPLAY_END },
};

static void link_lost_usb_replay_old_proxy(struct kunit *test)
{
	struct replay_result res;

	replay(replay_old_proxy, 0, &res);
	KUNIT_EXPECT_EQ(test, res.restarts, 1U);
	KUNIT_EXPECT_EQ(test, res.restart_at[0], replay_at(60000, LINK_LOST_CHECK_MS));
}

static struct kunit_case apple_link_lost_cases[] = {
	KUNIT_CASE(link_lost_usb_partner_classes),
	KUNIT_CASE(link_lost_usb_present_holds),
	KUNIT_CASE(link_lost_usb_leaving_settles),
	KUNIT_CASE(link_lost_usb_none_proceeds),
	KUNIT_CASE(link_lost_usb_left_settles),
	KUNIT_CASE(link_lost_usb_jiffies_wrap),
	KUNIT_CASE(link_lost_usb_replay_6631),
	KUNIT_CASE(link_lost_usb_replay_gap),
	KUNIT_CASE(link_lost_usb_replay_unchanged),
	KUNIT_CASE(link_lost_usb_replay_old_proxy),
	{}
};

static struct kunit_suite apple_link_lost_suite = {
	.name = "apple-link-lost",
	.test_cases = apple_link_lost_cases,
};

kunit_test_suite(apple_link_lost_suite);

MODULE_DESCRIPTION("KUnit tests for the Apple USB4 link-lost restart decision");
MODULE_LICENSE("GPL");
