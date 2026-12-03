#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for apple-pmp-thermal polling state machine and sleep pause/resume."""
import os
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = (ROOT / 'drivers/thermal/apple-pmp-thermal.c').read_text()


def extract_fn(name):
    start = SRC.index(name)
    end = SRC.index('\n}\n', start) + 3
    return SRC[start:end]


# Ensure prepare() never bypasses sleep pausing or cancels poll_timer outside apple_pmp_poll_stop().
prep_fn = extract_fn('static int apple_pmp_thermal_prepare(')
assert 'pm_suspend_via_firmware' not in prep_fn, 'prepare() must pause samplers across s2idle too'
assert 'hrtimer_cancel' not in prep_fn, 'prepare() must stop polling via apple_pmp_poll_stop()'

code = '\n'.join([
    extract_fn('static void apple_pmp_poll_ensure_fast('),
    extract_fn('static void apple_pmp_poll_reschedule('),
    extract_fn('static void apple_pmp_poll_stop('),
    extract_fn('static enum hrtimer_restart apple_pmp_poll_timer('),
    prep_fn,
    extract_fn('static void apple_pmp_thermal_complete('),
])

HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint64_t u64;
typedef uint64_t ktime_t;
struct device { int dummy; };
struct work_struct { int dummy; };
struct delayed_work { struct work_struct work; };
struct hrtimer { int dummy; };
struct workqueue_struct { int dummy; };
struct mutex { int locked; };
typedef struct { int locked; } spinlock_t;
enum hrtimer_restart { HRTIMER_NORESTART = 0, HRTIMER_RESTART = 1 };
#define HRTIMER_MODE_REL 0
#define BIT(x) (1U << (x))
#define APPLE_PMP_POLL_MS 5
#define APPLE_PMP_SLOW_POLL_MS 100
#define APPLE_PMP_COOL_POLL_MS 200
#define APPLE_PMP_POWER_POLL_MS 500
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))

static struct workqueue_struct mock_dfl_wq, mock_poll_wq;
static struct workqueue_struct *system_dfl_wq = &mock_dfl_wq;

static bool timer_active;
static bool poll_work_pending;
static unsigned long poll_work_delay;
static bool power_work_pending;
static unsigned int poll_work_queued;
static unsigned int gpu_publishes;
static u64 mock_now_ns = 1000000000ULL;

static u64 ktime_get_ns(void) { return mock_now_ns; }
static ktime_t ms_to_ktime(unsigned int ms) { return (ktime_t)ms * 1000000ULL; }
static unsigned long msecs_to_jiffies(unsigned int ms) { return ms; }

static void hrtimer_start(struct hrtimer *t, ktime_t tim, int mode)
{
	(void)t; (void)tim; (void)mode;
	timer_active = true;
}

static int hrtimer_cancel(struct hrtimer *t)
{
	(void)t;
	bool was = timer_active;
	timer_active = false;
	return was;
}

static u64 hrtimer_forward_now(struct hrtimer *t, ktime_t interval)
{
	(void)t; (void)interval;
	return 1;
}

struct apple_pmp_power_policy {
	u64 last_ns;
	unsigned int active;
	unsigned int level[3];
};

/* Gated hold, GPU gate, and idle tracker: their logic is covered by KUnit. */
struct apple_pmp_gated_hold { u64 valid_ns; };
struct apple_pmp_gpu_gate { int dummy; };
struct apple_pmp_idle_tracker { u64 window_ns; };
static unsigned int hold_resumes;
static unsigned int gpu_gate_resets;
static void apple_pmp_gated_hold_resume(struct apple_pmp_gated_hold *h, u64 now)
{
	(void)h;
	(void)now;
	hold_resumes++;
}
static void apple_pmp_gpu_gate_reset(struct apple_pmp_gpu_gate *g)
{
	(void)g;
	gpu_gate_resets++;
}
static void apple_pmp_idle_tracker_reset(struct apple_pmp_idle_tracker *t)
{
	t->window_ns = 0;
}

static struct {
	const void *sensors;
	struct apple_pmp_gated_hold hold;
	struct apple_pmp_gpu_gate gpu_gate;
	struct apple_pmp_idle_tracker idle;
	struct mutex lock;
	struct mutex lifecycle_lock;
	spinlock_t poll_lock;
	struct workqueue_struct *poll_wq;
	struct apple_pmp_power_policy power;
	struct delayed_work power_work;
	u64 rail_ns;
	u64 gpu_epoch;
	bool power_polling;
	struct hrtimer poll_timer;
	struct delayed_work poll_work;
	bool polling;
	bool poll_armed;
	bool fast_timer_armed;
	bool fast_poll;
	unsigned int slow_poll_ms;
	bool sleep_paused;
} pmp_thermal = {
	.poll_wq = &mock_poll_wq,
};

static bool queue_delayed_work(struct workqueue_struct *wq,
			       struct delayed_work *dw, unsigned long delay)
{
	if (dw == &pmp_thermal.poll_work) {
		assert(wq == pmp_thermal.poll_wq);
		poll_work_pending = true;
		poll_work_delay = delay;
		poll_work_queued++;
	} else if (dw == &pmp_thermal.power_work) {
		assert(wq == system_dfl_wq);
		power_work_pending = true;
	}
	return true;
}

static bool cancel_delayed_work(struct delayed_work *dw)
{
	if (dw == &pmp_thermal.poll_work) {
		bool was = poll_work_pending;
		poll_work_pending = false;
		poll_work_delay = 0;
		return was;
	}
	if (dw == &pmp_thermal.power_work) {
		bool was = power_work_pending;
		power_work_pending = false;
		return was;
	}
	return false;
}

static bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	if (dw == &pmp_thermal.poll_work)
		poll_work_queued = 0;
	return cancel_delayed_work(dw);
}

static void apple_pmp_gpu_publish(const void *s, u64 epoch, unsigned int level, u64 ns)
{
	(void)s; (void)epoch; (void)level; (void)ns;
	gpu_publishes++;
}

static inline struct mutex *guard_mutex_enter(struct mutex *m)
{
	assert(!m->locked);
	m->locked = 1;
	return m;
}
static inline void guard_mutex_exit(struct mutex **m)
{
	assert((*m)->locked);
	(*m)->locked = 0;
}
static inline spinlock_t *guard_spin_enter(spinlock_t *s)
{
	assert(!s->locked);
	s->locked = 1;
	return s;
}
static inline void guard_spin_exit(spinlock_t **s)
{
	assert((*s)->locked);
	(*s)->locked = 0;
}

#define CONCAT2(a, b) a##b
#define CONCAT(a, b) CONCAT2(a, b)
#define guard_mutex(m) struct mutex *CONCAT(_gm_, __LINE__) __attribute__((cleanup(guard_mutex_exit))) = guard_mutex_enter(m)
#define guard_spinlock_irqsave(s) spinlock_t *CONCAT(_gs_, __LINE__) __attribute__((cleanup(guard_spin_exit))) = guard_spin_enter(s)
#define guard(type) guard_##type
#define scoped_guard_mutex(m) for (struct mutex *_sgm __attribute__((cleanup(guard_mutex_exit))) = guard_mutex_enter(m), *_once = (struct mutex *)1; _once; _once = NULL)
#define scoped_guard_spinlock_irqsave(s) for (spinlock_t *_sgs __attribute__((cleanup(guard_spin_exit))) = guard_spin_enter(s), *_once = (spinlock_t *)1; _once; _once = NULL)
#define scoped_guard(type, arg) scoped_guard_##type(arg)

''' + code + r'''

static void reset_live(bool fast)
{
	memset(&pmp_thermal, 0, sizeof(pmp_thermal));
	pmp_thermal.poll_wq = &mock_poll_wq;
	pmp_thermal.polling = true;
	pmp_thermal.power_polling = true;
	pmp_thermal.poll_armed = true;
	pmp_thermal.fast_poll = fast;
	pmp_thermal.slow_poll_ms = APPLE_PMP_COOL_POLL_MS;
	pmp_thermal.power.last_ns = 500000000ULL;
	pmp_thermal.rail_ns = 900000000ULL;
	pmp_thermal.power.active = BIT(0) | BIT(1) | BIT(2);
	pmp_thermal.power.level[2] = 3;
	timer_active = fast;
	pmp_thermal.fast_timer_armed = fast;
	poll_work_pending = !fast;
	poll_work_delay = fast ? 0 : APPLE_PMP_SLOW_POLL_MS;
	power_work_pending = true;
	poll_work_queued = 0;
	gpu_publishes = 0;
	gpu_gate_resets = 0;
}

int main(void)
{
	struct device dev = {};

	/* 1. Hot s2idle: prepare stops fast timer + power_work, complete re-arms both. */
	reset_live(true);
	assert(apple_pmp_thermal_prepare(&dev) == 0);
	assert(pmp_thermal.sleep_paused);
	assert(!pmp_thermal.poll_armed && !pmp_thermal.fast_timer_armed);
	assert(!timer_active && !poll_work_pending && !power_work_pending);
	assert(pmp_thermal.slow_poll_ms == APPLE_PMP_SLOW_POLL_MS);

	mock_now_ns = 20000000000ULL;
	apple_pmp_thermal_complete(&dev);
	assert(!pmp_thermal.sleep_paused);
	assert(pmp_thermal.poll_armed && pmp_thermal.fast_timer_armed);
	assert(timer_active && power_work_pending);
	assert(pmp_thermal.power.last_ns == mock_now_ns);
	assert(pmp_thermal.rail_ns == 0 && gpu_gate_resets == 1);
	assert(gpu_publishes == 1);
	assert(apple_pmp_poll_timer(&pmp_thermal.poll_timer) == HRTIMER_RESTART);
	assert(poll_work_queued == 1 && timer_active && pmp_thermal.fast_timer_armed);

	/* 2. Cool s2idle: prepare stops poll_work + power_work, complete re-arms and hands off. */
	reset_live(false);
	assert(apple_pmp_thermal_prepare(&dev) == 0);
	assert(pmp_thermal.sleep_paused && !timer_active && !poll_work_pending && !power_work_pending);
	apple_pmp_thermal_complete(&dev);
	assert(!pmp_thermal.sleep_paused && timer_active && power_work_pending);
	assert(pmp_thermal.rail_ns == 0 && gpu_gate_resets == 1);
	assert(apple_pmp_poll_timer(&pmp_thermal.poll_timer) == HRTIMER_NORESTART);
	assert(!pmp_thermal.fast_timer_armed && poll_work_pending && poll_work_delay == 0);
	poll_work_pending = false; /* worker runs and reschedules directly on poll_wq */
	apple_pmp_poll_reschedule();
	assert(!pmp_thermal.fast_timer_armed && poll_work_pending &&
	       poll_work_delay == APPLE_PMP_SLOW_POLL_MS);

	/* 2b. Cool slow poll uses 200 ms cadence once confirmed cool (< 90 C). */
	pmp_thermal.slow_poll_ms = APPLE_PMP_COOL_POLL_MS;
	poll_work_pending = false;
	poll_work_delay = 0;
	apple_pmp_poll_reschedule();
	assert(!pmp_thermal.fast_timer_armed && poll_work_pending &&
	       poll_work_delay == APPLE_PMP_COOL_POLL_MS);

	/* 2c. Entering 90-95 C warm band switches the very next poll to 100 ms. */
	pmp_thermal.slow_poll_ms = APPLE_PMP_SLOW_POLL_MS;
	poll_work_pending = false;
	poll_work_delay = 0;
	apple_pmp_poll_reschedule();
	assert(!pmp_thermal.fast_timer_armed && poll_work_pending &&
	       poll_work_delay == APPLE_PMP_SLOW_POLL_MS);

	/* 3. Race: poll_reschedule enters after ensure_fast() armed poll_timer and fast_poll flipped false. */
	reset_live(false);
	poll_work_pending = false; /* timer fired and worker is finishing callback */
	pmp_thermal.fast_poll = true;
	apple_pmp_poll_ensure_fast();
	assert(timer_active && pmp_thermal.fast_timer_armed);
	pmp_thermal.fast_poll = false;
	poll_work_queued = 0;
	apple_pmp_poll_reschedule();
	assert(!poll_work_pending && poll_work_queued == 0 && timer_active && pmp_thermal.fast_timer_armed);

	puts("PASS pmp-thermal-poll: s2idle/sleep prepare+complete and fast/slow handoff invariants");
	return 0;
}
'''

with tempfile.TemporaryDirectory() as td:
    c = Path(td) / 'pmp-thermal-poll.c'
    b = Path(td) / 'pmp-thermal-poll'
    c.write_text(HARNESS)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-function', '-Wno-unused-parameter',
                    '-fsanitize=undefined', '-fno-sanitize-recover=all',
                    str(c), '-o', str(b)], check=True)
    subprocess.run([str(b)], check=True)
