// SPDX-License-Identifier: GPL-2.0-only
/* Mock one AUTO domain and let the hardware change ACTUAL after the first read. */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef uint32_t u32;
typedef uint8_t u8;
#define __iomem
#define BIT(n) (1U << (n))
#define GENMASK(h, l) ((BIT((h) + 1) - 1) & ~(BIT(l) - 1))
#define FIELD_GET(mask, v) (((v) & (mask)) >> __builtin_ctz(mask))
#define READ_ONCE(v) (v)

/* DECLARATIONS */

struct apple_sleep_soc {
	struct apple_sleep_words ps_macos_on, ps_macos_off, s2idle_ps_extra;
	struct apple_sleep_words ps_aon_macos_off, ps_aon_macos_no_auto, ps_aon_macos_on;
	const struct apple_sleep_ps_keep *ps_keep;
	unsigned int nps_keep;
	u32 spmi_notify_sleep;
};

struct apple_sleep {
	const struct apple_sleep_soc *soc;
	u32 ps_off_saved[1], ps_on_saved[1], ps_keep_mask;
	u32 ps_aon_saved[1], ps_aon_auto_saved[1], ps_aon_on_saved[1];
	u32 spmi_saved[2], spmi_notify_enable;
	void *ps, *ps_aon, *spmi, *spmi_a0, *wdt, *dev;
	bool matched;
};

#define WDT_WD0_COUNT 0
#define WDT_WD1_COUNT 0
#define sleep_pmu_write_one(...) ((void)0)
#define sleep_spmi_sources(...) ((void)0)
#define readl_poll_timeout_atomic(reg, val, cond, ...) \
	((val) = readl(reg), (cond) ? 0 : -1)

static void dev_dbg(void *dev, const char *format, ...) {}

static unsigned int sleep_ps_keep, reads, writes;
static u32 bank[2], next_actual, last_write;
#define word bank[1]

static void *sleep_power_reg(struct apple_sleep *s, u32 offset)
{
	assert(offset == sizeof(u32) && s->ps == bank);
	return &word;
}

static u32 readl(void *reg)
{
	u32 value = word;

	if (reg != &word)
		return 0;
	if (!reads++)
		word = (word & ~PS_ACTUAL) | next_actual;
	return value;
}

static void writel(u32 value, void *reg)
{
	if (reg != &word)
		return;

	writes++;
	last_write = value;
	/* The mock completes each software request immediately. */
	word = (value & ~(PS_FLAGS | PS_ACTUAL)) |
		(FIELD_GET(PS_TARGET, value) << __builtin_ctz(PS_ACTUAL));
}

/* FUNCTIONS */

static void check(u32 initial, u32 next, bool kept, bool extra)
{
	const u32 offset = sizeof(u32);
	const struct apple_sleep_ps_keep keep = { .offset = offset };
	const struct apple_sleep_soc soc = {
		.ps_macos_off = { &offset, 1 },
		.s2idle_ps_extra = { &offset, extra },
		.ps_keep = &keep,
		.nps_keep = 1,
	};
	struct apple_sleep s = { .soc = &soc, .spmi = &s, .wdt = &s, .ps = bank };
	const u32 policy = PS_AUTO_ENABLE | PS_TARGET;
	bool lower = initial && !kept;
	bool undo_extra = extra && !initial && next && !kept;
	u32 matched;

	reads = writes = 0;
	sleep_ps_keep = kept;
	word = policy | initial;
	next_actual = next;
	apple_sleep_match(&s);
	assert(s.matched && s.ps_off_saved[0] == (policy | initial));
	matched = word & policy;
	/* Undo must also use the keep mask captured at entry. */
	sleep_ps_keep = !kept;
	apple_sleep_match_undo(&s);
	assert(!s.matched);
	assert((word & policy) == (undo_extra ? 0 : policy));
	assert(matched == (lower ? 0 : policy));
	if (!lower && !undo_extra)
		assert(!writes);
}

static void check_on(u32 initial, u32 expected)
{
	const u32 offset = sizeof(u32);
	const struct apple_sleep_soc soc = { .ps_macos_on = { &offset, 1 } };
	struct apple_sleep s = { .soc = &soc, .spmi = &s, .wdt = &s, .ps = bank };
	const u32 policy = PS_TARGET | PS_AUTO_ENABLE;
	unsigned int before, before_reads;

	reads = writes = sleep_ps_keep = 0;
	word = initial;
	next_actual = initial & PS_ACTUAL;
	apple_sleep_match(&s);
	assert(s.matched && s.ps_on_saved[0] == initial);
	assert((word & PS_TARGET) == PS_TARGET);
	/* The hardware's automatic state has changed since entry. */
	word = (word & ~PS_AUTO_STATE) | BIT(24);
	before = writes;
	before_reads = reads;
	apple_sleep_match_undo(&s);
	assert(!s.matched && (word & policy) == expected);
	if ((initial & PS_ACTUAL) == PS_ACTUAL) {
		assert(!writes);
	} else if (!(initial & PS_ACTUAL) && expected) {
		assert(writes == before + 1 && reads == before_reads + 1);
		assert(last_write == (expected | BIT(24) | (initial & BIT(16))));
	}
	before = writes;
	apple_sleep_match_undo(&s);
	assert(writes == before);
}

int main(void)
{
	const u32 active = PS_AUTO_ENABLE | PS_TARGET;

	check(0, PS_ACTUAL, false, false);
	check(PS_ACTUAL, 0, false, false);
	check(4U << __builtin_ctz(PS_ACTUAL), 0, false, false);
	check(0, 0, false, false);
	check(PS_ACTUAL, PS_ACTUAL, false, false);
	check(PS_ACTUAL, 0, true, false);
	check(0, PS_ACTUAL, false, true);
	check_on(active, active);
	check_on(active | PS_FLAGS | PS_AUTO_STATE | BIT(16), active);
	check_on(active | (4U << __builtin_ctz(PS_ACTUAL)), active);
	check_on(active | PS_ACTUAL, active);
	check_on(0, 0);
	check_on(PS_TARGET, 0);
	check_on(PS_AUTO_ENABLE, 0);
	check_on(PS_AUTO_ENABLE | 4, 0);
	check_on(active | PS_DEV_DISABLE, 0);
	check_on(active | PS_RESET, 0);
	check_on(active | PS_UNLATCH, 0);
	check_on(active | PS_BUSY, 0);
	puts("sleep match and undo passed");
	return 0;
}
