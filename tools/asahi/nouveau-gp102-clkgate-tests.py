#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host tests for GP102..GP108 ELCG/BLCG/SLCG clock gating."""

import argparse
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]


def extract_block(path, start_marker, end_marker):
    text = path.read_text()
    s = text.index(start_marker)
    e = text.index(end_marker, s) + len(end_marker)
    return text[s:e]


MUTATIONS = {
    "skip-surprise-guard": (
        "\tif (nvkm_rd32(device, 0x000000) == 0xffffffff)\n\t\treturn;\n",
        "\t/* mutated: surprise guard dropped */\n",
    ),
    "elcg-leave-run": (
        "GP102_THERM_GATE_CTRL_ENG_CLK_AUTO |",
        "GP102_THERM_GATE_CTRL_ENG_CLK_RUN |",
    ),
    "fini-skip-disable": (
        "enable ? regs[i].prod : regs[i].disable",
        "regs[i].prod",
    ),
    "oob-engine": (
        "info->engine >= GP102_THERM_GATE_CTRL_MAX_ENGINES",
        "info->engine >= 1024",
    ),
    "elcg-gate-sec2": (
        "\t\tif ((info->type != NVKM_ENGINE_GR &&\n"
        "\t\t     info->type != NVKM_ENGINE_CE) ||\n",
        "\t\tif (info->type == NVKM_SUBDEV_NR ||\n",
    ),
    "dedup-engine": (
        "\t\tif (seen & BIT(info->engine))\n\t\t\tcontinue;\n",
        "\t\tif (0 && (seen & BIT(info->engine)))\n\t\t\tcontinue;\n",
    ),
}


HARNESS_HEAD = r"""
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;

#define BIT(n) (((unsigned int)(n) < 32U) ? (1U << ((unsigned int)(n) & 31U)) : 0U)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define NVKM_ENGINE_GR 1
#define NVKM_ENGINE_CE 2
#define NVKM_ENGINE_SEC2 3
#define NVKM_SUBDEV_NR 99

struct list_head {
	struct list_head *next, *prev;
};

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define list_for_each_entry(pos, head, member) \
	for (pos = container_of((head)->next, typeof(*pos), member); \
	     &pos->member != (head); \
	     pos = container_of(pos->member.next, typeof(*pos), member))

struct nvkm_top_device {
	int type;
	int engine;
	struct list_head head;
};

struct nvkm_top {
	struct list_head device;
};

struct nvkm_device {
	struct nvkm_top *top;
};

struct nvkm_subdev {
	struct nvkm_device *device;
};

struct nvkm_therm {
	struct nvkm_subdev subdev;
};

struct reg_write {
	u32 addr;
	u32 val;
};

#define MAX_WRITES 512
static struct reg_write writes[MAX_WRITES];
static size_t nr_writes;
static u32 fake_boot0 = 0x134000a1U;
static u32 gate_ctrl_regs[32];

static void reset_log(void)
{
	nr_writes = 0;
	memset(writes, 0, sizeof(writes));
}

static u32 nvkm_rd32(struct nvkm_device *dev, u32 addr)
{
	(void)dev;
	if (addr == 0x000000)
		return fake_boot0;
	if (addr >= 0x020200U && addr < 0x020200U + 32U * 4U)
		return gate_ctrl_regs[(addr - 0x020200U) / 4U];
	return 0;
}

static void nvkm_wr32(struct nvkm_device *dev, u32 addr, u32 val)
{
	(void)dev;
	assert(nr_writes < MAX_WRITES);
	writes[nr_writes].addr = addr;
	writes[nr_writes].val = val;
	nr_writes++;
	if (addr >= 0x020200U && addr < 0x020200U + 32U * 4U)
		gate_ctrl_regs[(addr - 0x020200U) / 4U] = val;
}

static u32 nvkm_mask(struct nvkm_device *dev, u32 addr, u32 mask, u32 val)
{
	u32 cur = nvkm_rd32(dev, addr);
	u32 nxt = (cur & ~mask) | val;
	nvkm_wr32(dev, addr, nxt);
	return cur;
}
"""

HARNESS_TESTS = r"""
static size_t count_writes_to(u32 addr)
{
	size_t i, n = 0;
	for (i = 0; i < nr_writes; i++)
		if (writes[i].addr == addr)
			n++;
	return n;
}

static bool has_write(u32 addr, u32 val)
{
	size_t i;
	for (i = 0; i < nr_writes; i++)
		if (writes[i].addr == addr && writes[i].val == val)
			return true;
	return false;
}

static void list_init(struct list_head *h) { h->next = h->prev = h; }
static void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->next = h;
	n->prev = h->prev;
	h->prev->next = n;
	h->prev = n;
}

int main(void)
{
	struct nvkm_top top;
	struct nvkm_device dev = { .top = &top };
	struct nvkm_therm therm = { .subdev = { .device = &dev } };
	struct nvkm_top_device e0 = { .type = NVKM_ENGINE_GR, .engine = 0 };
	struct nvkm_top_device e1 = { .type = NVKM_ENGINE_CE, .engine = 1 };
	struct nvkm_top_device e1_dup = { .type = NVKM_ENGINE_CE, .engine = 1 };
	struct nvkm_top_device e_sec2 = { .type = NVKM_ENGINE_SEC2, .engine = 2 };
	struct nvkm_top_device e_bad_type = { .type = NVKM_SUBDEV_NR, .engine = 3 };
	struct nvkm_top_device e_neg = { .type = NVKM_ENGINE_CE, .engine = -1 };
	struct nvkm_top_device e_oob = { .type = NVKM_ENGINE_CE, .engine = 32 };
	size_t i;

	list_init(&top.device);
	list_add_tail(&e0.head, &top.device);
	list_add_tail(&e1.head, &top.device);
	list_add_tail(&e1_dup.head, &top.device);
	list_add_tail(&e_sec2.head, &top.device);
	list_add_tail(&e_bad_type.head, &top.device);
	list_add_tail(&e_neg.head, &top.device);
	list_add_tail(&e_oob.head, &top.device);

	for (i = 0; i < 32; i++)
		gate_ctrl_regs[i] = 0x22000044U;

	/* 1. Surprise removal: zero BAR0 writes on enable and fini. */
	fake_boot0 = 0xffffffffU;
	reset_log();
	gp102_clkgate_enable(&therm);
	assert(nr_writes == 0);
	gp102_clkgate_fini(&therm, false);
	assert(nr_writes == 0);

	/* 2. Enable: all sys SLCG/BLCG prod values + ELCG AUTO + idle filters. */
	fake_boot0 = 0x134000a1U;
	reset_log();
	gp102_clkgate_enable(&therm);
	for (i = 0; i < ARRAY_SIZE(gp102_clkgate_sys_regs); i++)
		assert(has_write(gp102_clkgate_sys_regs[i].addr,
				 gp102_clkgate_sys_regs[i].prod));
	assert(gate_ctrl_regs[0] == 0x22002245U);
	assert(gate_ctrl_regs[1] == 0x22002245U);
	/* SEC2 (engine 2) and NVKM_SUBDEV_NR (engine 3) must NOT be ELCG-gated. */
	assert(gate_ctrl_regs[2] == 0x22000044U);
	assert(gate_ctrl_regs[3] == 0x22000044U);
	/* Engine 1 duplicated in PTOP: must be written only once (2 masks: filt+clk). */
	assert(count_writes_to(GP102_THERM_GATE_CTRL(1)) == 2);
	/* OOB engine 32 must never be written. */
	assert(count_writes_to(GP102_THERM_GATE_CTRL(32)) == 0);
	assert(has_write(GP102_THERM_FECS_IDLE_FILTER, 0));
	assert(has_write(GP102_THERM_HUBMMU_IDLE_FILTER, 0));

	/* 3. Fini: ELCG back to RUN, all sys regs back to disable. */
	reset_log();
	gp102_clkgate_fini(&therm, false);
	assert(gate_ctrl_regs[0] == 0x22002244U);
	assert(gate_ctrl_regs[1] == 0x22002244U);
	for (i = 0; i < ARRAY_SIZE(gp102_clkgate_sys_regs); i++)
		assert(has_write(gp102_clkgate_sys_regs[i].addr,
				 gp102_clkgate_sys_regs[i].disable));

	puts("PASS: all nouveau GP102 clkgate host tests");
	return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--mutation", choices=sorted(MUTATIONS))
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)

    gp102_c = ROOT / "drivers/gpu/drm/nouveau/nvkm/subdev/therm/gp102.c"
    code = extract_block(gp102_c, "#define GP102_THERM_GATE_CTRL(i)",
                         "\tgp102_clkgate_apply(device, gp102_clkgate_sys_regs,\n"
                         "\t\t\t    ARRAY_SIZE(gp102_clkgate_sys_regs), false);\n}")
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        assert old in code, f"{args.mutation}: mutation target missing"
        code = code.replace(old, new, 1)

    src = args.out / "test_gp102_clkgate.c"
    src.write_text(HARNESS_HEAD + "\n" + code + "\n" + HARNESS_TESTS)

    for cc in ("clang", "gcc"):
        exe = args.out / f"test_gp102_clkgate_{cc}"
        cmd = [cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
               "-Wno-unused-function", "-Wno-unused-parameter",
               "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
               "-O1", "-g", str(src), "-o", str(exe)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        if r.returncode != 0:
            sys.stderr.write(r.stdout + r.stderr)
            return 1
        r = subprocess.run([str(exe)], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        if r.returncode != 0:
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
