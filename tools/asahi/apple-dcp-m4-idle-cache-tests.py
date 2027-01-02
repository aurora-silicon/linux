#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for lazy M4 panel idle-cache surface allocation in iomfb_m4.c."""
from pathlib import Path
import argparse
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
IOMFB = "drivers/gpu/drm/apple/iomfb_m4.c"

FUNCTIONS = (
    "dcp_m4_runtime_idle_cache",
    "dcp_m4_prepare_scanout",
    "dcp_m4_ensure_idle_surface",
    "dcp_m4_idle_cache_enter",
    "iomfb_m4_idle_cache_kick",
    "iomfb_m4_idle_cache_work",
)

MUTATIONS = {
    "eager-alloc": (
        "dcp_m4_prepare_scanout",
        "\tdma_wmb();\n\treturn dcp_m4_runtime_health(r);",
        "\tdma_wmb();\n\tr->idle_cpu = apple_dart_dcp_scanout_alloc(dcp->scanout, r->scanout_frame.backing_size, &dva);\n"
        "\tr->idle_frame = r->scanout_frame;\n\tr->idle_frame.dva = dva;\n"
        "\treturn dcp_m4_runtime_health(r);",
    ),
    "skip-lazy-alloc": (
        "dcp_m4_idle_cache_enter",
        "\tret = dcp_m4_ensure_idle_surface(dcp);\n\tif (ret)\n\t\treturn ret == -ENOENT ? 0 : ret;\n",
        "",
    ),
    "ignore-disabled-retry": (
        "dcp_m4_runtime_idle_cache",
        "if (ms && !READ_ONCE(r->idle_unavailable) && !READ_ONCE(dcp->owner->quiescing))",
        "if (!READ_ONCE(r->idle_unavailable) && !READ_ONCE(dcp->owner->quiescing))",
    ),
}


def extract_function(text, name):
    match = re.search(rf"^static (?:int|void)\s+{re.escape(name)}\([^;{{]*\)\n\{{\n.*?^\}}\n",
                      text, re.M | re.S)
    if not match:
        raise RuntimeError(f"missing production function {name}")
    return match.group(0)


SHIM = r"""
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;
typedef uint32_t __le32;
typedef uint64_t dma_addr_t;

#define DCP_M4_PANEL_WIDTH		2560U
#define DCP_M4_PANEL_HEIGHT		1664U
#define DCP_M4_XRGB8888			0x34325258U
#define DCP_M4_SWAP_INTENT_IDLE_CACHE	1U
#define DCP_M4_IDLE_SURFACE_ID		2U

#define READ_ONCE(x)			(x)
#define WRITE_ONCE(x, val)		((x) = (val))
#define cpu_to_le32(x)			((__le32)(x))
#define le32_to_cpu(x)			((u32)(x))
#define dma_wmb()			do {} while (0)
#define dev_warn(dev, fmt, ...)		do { (void)(dev); } while (0)
#define msecs_to_jiffies(ms)		((unsigned long)(ms))
#define IS_ERR(ptr)			((uintptr_t)(ptr) >= (uintptr_t)-4095)
#define PTR_ERR(ptr)			((long)(intptr_t)(ptr))
#define ERR_PTR(err)			((void *)(intptr_t)(err))

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))

static inline u32 get_unaligned_le32(const void *p)
{
	u32 v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static inline void put_unaligned_le32(u32 v, void *p)
{
	memcpy(p, &v, sizeof(v));
}

struct device { int dummy; };
struct work_struct { int dummy; };
struct delayed_work { struct work_struct work; };
static inline struct delayed_work *to_delayed_work(struct work_struct *work)
{
	return container_of(work, struct delayed_work, work);
}
struct workqueue_struct { int dummy; };
struct mutex { bool locked; };

static void mutex_lock(struct mutex *m) { assert(!m->locked); m->locked = true; }
static void mutex_unlock(struct mutex *m) { assert(m->locked); m->locked = false; }
static void lockdep_assert_held(struct mutex *m) { assert(m->locked); }

struct drm_display_mode { u32 hdisplay, vdisplay; };
struct dcp_m4_frame {
	dma_addr_t dva;
	u64 backing_size;
	u32 width, height, stride, format;
};

struct apple_dcp {
	bool quiescing;
	bool output_edr;
	bool edr_hm;
};

struct iomfb_m4;
struct dcp_m4_runtime {
	struct iomfb_m4 *dcp;
	struct workqueue_struct *wq;
	struct drm_display_mode timing;
	bool scanout_started;
	void *scanout_cpu;
	struct dcp_m4_frame scanout_frame;
	void *idle_cpu;
	struct dcp_m4_frame idle_frame;
	u32 idle_state, idle_fences;
	bool idle_registered;
	bool idle_unavailable;
	u64 idle_entries;
};

struct iomfb_m4 {
	struct apple_dcp *owner;
	struct device *dev;
	struct device *scanout;
	struct dcp_m4_runtime *runtime;
	struct mutex lock;
	struct delayed_work idle_cache;
	bool powered_off, display_off;
	void *active_fb;
};

static unsigned int idle_cache_ms = 1000;

/* Test instrumentation */
static unsigned int g_alloc_calls;
static int g_alloc_fail_on;
static int g_alloc_fail_err;
static int g_health_ret;
static int g_frame_check_fail_on;
static unsigned int g_frame_check_calls;
static unsigned int g_call_stream_calls;
static u32 g_call_stream_out;
static unsigned int g_swap_calls;
static dma_addr_t g_last_swap_dva;
static unsigned int g_queue_calls;
static unsigned long g_last_queue_delay;
static unsigned int g_mod_calls;
static unsigned long g_last_mod_delay;
static int g_failed_ret;
static u8 g_buf_pool[4][DCP_M4_PANEL_WIDTH * 4 * DCP_M4_PANEL_HEIGHT];

static void reset_stubs(void)
{
	g_alloc_calls = 0;
	g_alloc_fail_on = 0;
	g_alloc_fail_err = 0;
	g_health_ret = 0;
	g_frame_check_fail_on = 0;
	g_frame_check_calls = 0;
	g_call_stream_calls = 0;
	g_call_stream_out = 0;
	g_swap_calls = 0;
	g_last_swap_dva = 0;
	g_queue_calls = 0;
	g_last_queue_delay = 0;
	g_mod_calls = 0;
	g_last_mod_delay = 0;
	g_failed_ret = 0;
}

static bool queue_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
			       unsigned long delay)
{
	(void)wq; (void)dw;
	g_queue_calls++;
	g_last_queue_delay = delay;
	return true;
}

static bool mod_delayed_work(struct workqueue_struct *wq, struct delayed_work *dw,
			     unsigned long delay)
{
	(void)wq; (void)dw;
	g_mod_calls++;
	g_last_mod_delay = delay;
	return true;
}

static int dcp_m4_dart_check(struct device *dev) { (void)dev; return 0; }
static int dcp_m4_runtime_health(struct dcp_m4_runtime *r) { (void)r; return g_health_ret; }
static int dcp_m4_runtime_live(struct dcp_m4_runtime *r) { (void)r; return g_health_ret; }
static void dcp_m4_failed(struct iomfb_m4 *dcp, int ret) { (void)dcp; g_failed_ret = ret; }

static int dcp_m4_frame_check(const struct dcp_m4_frame *f)
{
	g_frame_check_calls++;
	if (g_frame_check_fail_on && (int)g_frame_check_calls == g_frame_check_fail_on)
		return -EINVAL;
	return f->dva && f->backing_size ? 0 : -EINVAL;
}

static void *apple_dart_dcp_scanout_alloc(struct device *dev, size_t size, dma_addr_t *dva)
{
	(void)dev;
	assert(size == (size_t)DCP_M4_PANEL_WIDTH * 4 * DCP_M4_PANEL_HEIGHT);
	g_alloc_calls++;
	if (g_alloc_fail_on && (int)g_alloc_calls == g_alloc_fail_on) {
		if (g_alloc_fail_err == -EIO)
			g_health_ret = -EIO;
		return ERR_PTR(g_alloc_fail_err);
	}
	assert(g_alloc_calls <= 4);
	*dva = 0x100000000ULL + (u64)g_alloc_calls * 0x2000000ULL;
	return g_buf_pool[g_alloc_calls - 1];
}

static int dcp_m4_runtime_call_stream(struct dcp_m4_runtime *r, unsigned int method,
				      unsigned int stream, bool remote,
				      const void *in, size_t in_size,
				      void *out, size_t out_size)
{
	(void)r; (void)stream; (void)remote; (void)in; (void)in_size;
	assert(method == 467);
	assert(out_size == sizeof(__le32));
	g_call_stream_calls++;
	put_unaligned_le32(g_call_stream_out, out);
	return 0;
}

static int dcp_m4_runtime_swap_full(struct dcp_m4_runtime *r, bool sync,
				    const struct dcp_m4_frame *f,
				    const void *p, unsigned int n, bool b, u32 u,
				    u32 intent, u32 sid)
{
	(void)r; (void)sync; (void)p; (void)n; (void)b; (void)u;
	assert(intent == DCP_M4_SWAP_INTENT_IDLE_CACHE);
	assert(sid == DCP_M4_IDLE_SURFACE_ID);
	assert(f && f->dva != 0);
	g_swap_calls++;
	g_last_swap_dva = f->dva;
	return 0;
}

static int dcp_m4_idle_cache_enter(struct iomfb_m4 *dcp);
static void iomfb_m4_idle_cache_work(struct work_struct *work);
"""

TESTS = r"""
static void init_fixture(struct apple_dcp *owner, struct iomfb_m4 *dcp,
			 struct dcp_m4_runtime *r, struct device *dev,
			 struct device *scanout, struct workqueue_struct *wq)
{
	memset(owner, 0, sizeof(*owner));
	memset(dcp, 0, sizeof(*dcp));
	memset(r, 0, sizeof(*r));
	r->dcp = dcp;
	r->wq = wq;
	r->timing.hdisplay = DCP_M4_PANEL_WIDTH;
	r->timing.vdisplay = DCP_M4_PANEL_HEIGHT;
	dcp->owner = owner;
	dcp->dev = dev;
	dcp->scanout = scanout;
	dcp->runtime = r;
	dcp->active_fb = (void *)0x1;
}

static void test_disabled_zero_alloc_then_lazy_enable(void)
{
	struct apple_dcp owner;
	struct iomfb_m4 dcp;
	struct dcp_m4_runtime r;
	struct device dev = {0}, scanout = {0};
	struct workqueue_struct wq = {0};
	u32 in = 0, out = 0;

	reset_stubs();
	idle_cache_ms = 0;
	init_fixture(&owner, &dcp, &r, &dev, &scanout, &wq);

	/* Startup allocates only the primary scanout surface, never the idle cache. */
	assert(dcp_m4_prepare_scanout(&dcp) == 0);
	assert(g_alloc_calls == 1);
	assert(r.scanout_cpu != NULL && r.idle_cpu == NULL);
	assert(!r.idle_registered && !r.idle_unavailable);

	/* While disabled, kicks, work runs, and D117 rollbacks allocate nothing. */
	iomfb_m4_idle_cache_kick(&dcp);
	assert(g_mod_calls == 0);
	iomfb_m4_idle_cache_work(&dcp.idle_cache.work);
	assert(g_alloc_calls == 1 && g_call_stream_calls == 0 && g_swap_calls == 0);
	assert(dcp_m4_runtime_idle_cache(&r, 117, &in, &out) == 0);
	assert(g_queue_calls == 0);

	/* D578 must not grant a fence before registration. */
	in = 1;
	assert(dcp_m4_runtime_idle_cache(&r, 578, &in, &out) == 0);
	assert(out == 0 && r.idle_fences == 0);

	/* Enabling idle_cache_ms lazily allocates once before intent swap. */
	idle_cache_ms = 1000;
	iomfb_m4_idle_cache_kick(&dcp);
	assert(g_mod_calls == 1 && g_last_mod_delay == 1000);
	iomfb_m4_idle_cache_work(&dcp.idle_cache.work);
	assert(g_alloc_calls == 2);
	assert(r.idle_cpu != NULL && r.idle_frame.dva != 0);
	assert(r.idle_registered && r.idle_entries == 1);
	assert(g_call_stream_calls == 1 && g_swap_calls == 1);
	assert(g_last_swap_dva == r.idle_frame.dva);

	/* D578/D579/D580 fence & release handling works and retains the surface. */
	in = 1;
	assert(dcp_m4_runtime_idle_cache(&r, 578, &in, &out) == 0);
	assert(out == 1 && r.idle_fences == 1);
	assert(dcp_m4_runtime_idle_cache(&r, 579, &in, &out) == 0);
	assert(r.idle_fences == 0);
	assert(dcp_m4_runtime_idle_cache(&r, 580, &in, &out) == 0);
	assert(!r.idle_registered && r.idle_cpu != NULL);

	/* D117 rollback retries with 10x backoff and reuses the retained surface. */
	in = 0;
	assert(dcp_m4_runtime_idle_cache(&r, 117, &in, &out) == 0);
	assert(g_queue_calls == 1 && g_last_queue_delay == 10000);
	iomfb_m4_idle_cache_work(&dcp.idle_cache.work);
	assert(g_alloc_calls == 2);
	assert(r.idle_registered && r.idle_entries == 2 && g_swap_calls == 2);
	puts("PASS disabled zero-alloc, lazy enable, fence lifecycle, and reuse");
}

static void test_alloc_failure_paths(void)
{
	struct apple_dcp owner;
	struct iomfb_m4 dcp;
	struct dcp_m4_runtime r;
	struct device dev = {0}, scanout = {0};
	struct workqueue_struct wq = {0};
	u32 in = 0, out = 0;

	/* Benign -ENOMEM: disables idle caching cleanly without RPC or session failure. */
	reset_stubs();
	idle_cache_ms = 1000;
	g_alloc_fail_on = 2;
	g_alloc_fail_err = -ENOMEM;
	init_fixture(&owner, &dcp, &r, &dev, &scanout, &wq);
	assert(dcp_m4_prepare_scanout(&dcp) == 0);
	assert(g_alloc_calls == 1);
	iomfb_m4_idle_cache_work(&dcp.idle_cache.work);
	assert(g_alloc_calls == 2);
	assert(r.idle_unavailable && r.idle_cpu == NULL && !r.idle_registered);
	assert(g_call_stream_calls == 0 && g_swap_calls == 0 && g_failed_ret == 0);
	iomfb_m4_idle_cache_kick(&dcp);
	assert(g_mod_calls == 0);
	assert(dcp_m4_runtime_idle_cache(&r, 117, &in, &out) == 0);
	assert(g_queue_calls == 0);

	/* Mapping failure (-EIO): marks session failed via dcp_m4_failed(). */
	reset_stubs();
	idle_cache_ms = 1000;
	g_alloc_fail_on = 2;
	g_alloc_fail_err = -EIO;
	init_fixture(&owner, &dcp, &r, &dev, &scanout, &wq);
	assert(dcp_m4_prepare_scanout(&dcp) == 0);
	iomfb_m4_idle_cache_work(&dcp.idle_cache.work);
	assert(r.idle_unavailable && g_failed_ret == -EIO && g_call_stream_calls == 0);
	puts("PASS lazy idle-surface allocation error containment");
}

int main(void)
{
	test_disabled_zero_alloc_then_lazy_enable();
	test_alloc_failure_paths();
	return 0;
}
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mutation", choices=MUTATIONS)
    args = parser.parse_args()

    text = (ROOT / IOMFB).read_text()
    bodies = {name: extract_function(text, name) for name in FUNCTIONS}
    if args.mutation:
        fn_name, old, new = MUTATIONS[args.mutation]
        assert old in bodies[fn_name], f"mutation anchor missing in {fn_name}"
        bodies[fn_name] = bodies[fn_name].replace(old, new, 1)

    source = "\n\n".join([SHIM, *[bodies[n] for n in FUNCTIONS], TESTS])
    with tempfile.TemporaryDirectory(prefix="dcp-m4-idle-cache-") as tmp:
        c_path = Path(tmp) / "test.c"
        bin_path = Path(tmp) / "test"
        c_path.write_text(source)
        subprocess.run(
            ["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
             str(c_path), "-o", str(bin_path)],
            check=True,
        )
        res = subprocess.run([str(bin_path)])
        if res.returncode:
            raise SystemExit(res.returncode)


if __name__ == "__main__":
    main()
