#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the H16 power-down path with a CPU that ignores the stop write."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

BACKEND = Path(__file__).resolve().parents[2] / "drivers/accel/ane/ane_h16_backend.c"

MOCK = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define WRITE_ONCE(x, v) ((x) = (v))
#define ANE_H16_ENGINE 0
#define dev_err(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define ane_h16_busy(...) ((void)0)
#define ane_h16_irq_wait_set(...) ((void)0)
#define apple_pmgr_ps_verify_state(...) 0
#define apple_dart_wait_drained(...) 0
typedef unsigned int u32;
struct ane_h16_build { u32 cpu_control, run; };
struct soc { bool sleep_warm; };
struct ops {
	void (*write32)(void *, int, u32, u32);
	u32 (*read32)(void *, int, u32);
	void (*write_barrier)(void *);
};
struct ane_h16_device {
	struct {
		struct soc *soc;
		struct ane_h16_build *build;
		struct ops *ops, *transport_ops;
		void *ctx;
	} boot;
	bool engine_on, sys_on;
	unsigned int powered, power[5], dart[3];
};

static u32 control, after;
static unsigned int puts_seen, writes, stops;
static void ane_h16_stop_firmware(struct ane_h16_device *h)
{
	assert(h->engine_on && h->sys_on && !puts_seen && !writes);
	stops++;
}
static void pm_runtime_put_sync(int dev) { (void)dev; puts_seen++; }
static void barrier(void *ctx) { (void)ctx; }
static void usleep_range(int a, int b) { (void)a; (void)b; control = after; }
static void write32(void *ctx, int window, u32 reg, u32 value)
{
	assert(!ctx && window == ANE_H16_ENGINE && reg == 42 && !value);
	assert(stops == 1);
	writes++;
}
static u32 read32(void *ctx, int window, u32 reg)
{
	assert(!ctx && window == ANE_H16_ENGINE && reg == 42 && writes == 1);
	return control;
}
"""

CASES = r"""
static void run(bool warm, u32 readback, u32 settled, int expected)
{
	struct ane_h16_build build = { .cpu_control = 42, .run = 8 };
	struct soc soc = { .sleep_warm = warm };
	struct ops ops = { write32, read32, barrier };
	struct ane_h16_device h = {
		.boot = { &soc, &build, &ops, &ops, NULL },
		.engine_on = true, .sys_on = true, .powered = 5,
	};

	control = readback;
	after = settled;
	puts_seen = writes = stops = 0;
	assert(ane_h16_power_down(&h) == expected);
	assert(stops == !warm && writes == !warm);
	assert(puts_seen == (expected ? 0 : 8));
	assert(h.engine_on == !!expected && h.sys_on == !!expected);
}

int main(void)
{
	run(false, 0, 0, 0);
	run(false, 1, 1, 0);
	run(false, 8, 0, 0);
	run(true, 8, 8, 0);
	run(false, 9, 9, -EBUSY);
	puts("PASS: normal stop, unrelated flag, delayed clear, warm path and stuck RUN");
}
"""


def main():
    src = BACKEND.read_text()
    begin = src.index("static int ane_h16_power_down(")
    end = src.index("\n}", begin) + 2
    with tempfile.TemporaryDirectory() as tmp:
        host = Path(tmp) / "park.c"
        exe = host.with_suffix("")
        host.write_text(MOCK + src[begin:end] + CASES)
        subprocess.run(shlex.split(os.environ.get("CC", "cc")) +
                       ["-std=gnu11", "-Wall", "-Wextra", "-Werror", str(host), "-o", str(exe)],
                       check=True)
        subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
