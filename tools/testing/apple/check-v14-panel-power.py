#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Exercise the production 14.7 panel power sequence without display hardware."""

import argparse
import pathlib
import re
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[3]
TEST = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
typedef uint8_t u8;
typedef uint32_t u32;
#define A(n) (n)
#define D(n) (n)
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, val) ((x) = (val))
#define mutex_lock(x) do { assert(!*(x)); *(x) = 1; } while (0)
#define mutex_unlock(x) do { assert(*(x)); *(x) = 0; } while (0)
#define dev_info(...) ((void)0)
#define dev_warn_once(...) ((void)0)
#define cpu_to_le32(x) htole32(x)
#define le32_to_cpu(x) le32toh(x)
#include <endian.h>
typedef uint32_t __le32;
static void put_unaligned_le64(uint64_t value, void *p)
{
    value = htole64(value);
    memcpy(p, &value, sizeof(value));
}
#define dev_warn(...) ((void)0)
struct dcp_v14_board { bool panel_power; };
struct apple_dcp_v14 {
    struct apple_dcp *dcp;
    const struct dcp_v14_board *board;
    bool started, failed, panel_off, ctm_valid, opened, powered, external;
    bool clamshell, typec, panel_blank;
    u32 lid;
    int lock, link;
};
struct apple_dcp {
    struct apple_dcp_v14 *v14;
    bool external, clamshell_crtc_on;
    bool edr_restart, edr_ramping;
    void *dev, *avep;
    int mode_state;
};
static u32 get_unaligned_le32(const void *p)
{
    const u8 *b = p;
    return (u32)b[0] | (u32)b[1] << 8 | (u32)b[2] << 16 | (u32)b[3] << 24;
}

struct firmware {
    unsigned int calls, method[4], refuse_method;
    int transport;
    bool on, closed;
};

static struct firmware firmware;
static bool black_ok = true;
static unsigned int black_frames, releases;
static bool backlight_on;
#define KUNIT_STATIC_STUB_REDIRECT(...) ((void)0)
#define dev_dbg(...) ((void)0)
#define dev_err(...) ((void)0)
typedef bool (*dcp_v14_admit_fn)(void *);
typedef int (*callback_fn)(void *, u32, const void *, u32, void *, u32);

static void dcp_v14_external_stopped(struct apple_dcp_v14 *v14)
{
    assert(v14->failed && !v14->external);
}

/* Stub the link beneath the session's production error handling. */
static int dcp_v14_link_call_guarded(int *link, u32 method, const void *in,
                                     u32 in_size, void *out, u32 out_size, u32 completion,
                                     callback_fn callback, void *cookie,
                                     dcp_v14_admit_fn admit, void *admit_cookie, bool *vetoed)
{
    struct apple_dcp_v14 *v14 = cookie;
    struct firmware *fw = &firmware;
    const u8 *bytes = in;
    unsigned int i;

    assert(link == &v14->link && callback && !admit && !admit_cookie);
    *vetoed = false;
    assert(v14->lock && completion == 0);

    assert(fw->calls < 4);
    fw->method[fw->calls++] = method;
    if (method == 475) {
        assert(in_size == 4 && out_size == 0 && !out);
        assert(bytes[0] == (fw->closed ? 2 : 1));
    } else {
        assert(method == 472);
        assert(in_size == 12 && out_size == 8 && out);
        assert(bytes[0] == fw->on);
        if (!fw->on)
            assert(black_frames > releases || v14->lid == 2);
    }
    for (i = 1; i < in_size; i++)
        assert(bytes[i] == 0);
    if (method == fw->refuse_method) {
        if (fw->transport)
            return fw->transport;
        assert(method == 472);
        ((u8 *)out)[4] = 1;
    }
    return 0;
}

struct drm_framebuffer { int ref; };
static bool dcp_v14_bl_dpms_applies(struct apple_dcp_v14 *v14, struct apple_dcp *dcp)
{
    return v14 == dcp->v14 && v14->started;
}
static void dcp_backlight_dpms(struct apple_dcp *dcp, bool on)
{
    assert(dcp->v14 && !dcp->v14->typec);
    if (on)
        assert(!dcp->v14->panel_off && dcp->v14->lid != 2);
    backlight_on = on;
}
static bool dcp_v14_present_locked(struct apple_dcp_v14 *v14, void *fb, u32 width,
                                   u32 height, u32 y, void *ctm, struct drm_framebuffer **retired)
{
    assert(!fb && !width && !height && !y && !ctm && !*retired);
    assert(v14->lock && !v14->panel_off && !v14->typec && v14->lid != 2);
    black_frames++;
    return black_ok;
}
static void dcp_release_all_retained_framebuffers(struct apple_dcp *dcp)
{
    assert(!dcp->v14->lock && black_ok);
    releases++;
}
static void drm_framebuffer_put(struct drm_framebuffer *fb) { (void)fb; assert(0); }
static void av_service_disconnect(void *service) { (void)service; assert(0); }
static void dcp_clamshell_changed(struct apple_dcp *dcp) { assert(!dcp->v14->lock); }
static void iomfb_v14_7_typec_power_off(struct apple_dcp *dcp) { assert(dcp->v14->typec); }
/* The external branch is outside this regression; it must never run here. */
static int dcp_v14_set_power(struct apple_dcp_v14 *v14, bool on)
{
    (void)v14;
    (void)on;
    assert(0);
    return 0;
}
static void dcp_mode_invalidate(void *state) { (void)state; }
@@CALLBACK@@
@@FUNCTIONS@@

static void power_callbacks(void)
{
    struct dcp_v14_board board = {.panel_power = true};
    struct apple_dcp_v14 v14 = {.board = &board};
    u8 in[20] = {}, out[4] = {};

    assert(dcp_v14_callback(&v14, D(2), NULL, 0, NULL, 0) == 0);
    assert(dcp_v14_callback(&v14, D(591), in, 20, NULL, 0) == 0);
    assert(dcp_v14_callback(&v14, D(593), in, 4, NULL, 0) == 0);
    assert(dcp_v14_callback(&v14, D(574), in, 4, out, 4) == 0);
    in[0] = 1;
    assert(dcp_v14_callback(&v14, D(574), in, 4, out, 4) == 0);
    in[0] = 2;
    assert(dcp_v14_callback(&v14, D(574), in, 4, out, 4) == -EINVAL);
    assert(dcp_v14_callback(&v14, D(2), in, 4, NULL, 0) == -ENOENT);
    board.panel_power = false;
    assert(dcp_v14_callback(&v14, D(2), NULL, 0, NULL, 0) == -ENOENT);
}

static void sleep_wake(void)
{
    const struct dcp_v14_board board = {.panel_power = true};
    struct apple_dcp_v14 v14 = {.board = &board, .started = true, .ctm_valid = true};
    struct apple_dcp dcp = {.v14 = &v14};

    firmware = (struct firmware){0};
    black_frames = releases = 0;
    iomfb_v14_7_poweron(&dcp);
    assert(!firmware.calls && !v14.panel_off);
    iomfb_v14_7_poweroff(&dcp);
    assert(v14.panel_off && firmware.calls == 1 && black_frames == 1);
    assert(dcp_v14_panel_dark(&v14) && !backlight_on && releases == 1);
    assert(firmware.method[0] == 472);
    iomfb_v14_7_poweroff(&dcp);
    assert(firmware.calls == 1 && black_frames == 1);
    firmware.on = true;
    v14.ctm_valid = true;
    iomfb_v14_7_poweron(&dcp);
    assert(!v14.panel_off && !v14.ctm_valid && firmware.calls == 3);
    assert(backlight_on && !dcp_v14_panel_dark(&v14));
    assert(firmware.method[1] == 475 && firmware.method[2] == 472);
    iomfb_v14_7_poweron(&dcp);
    assert(firmware.calls == 3);
    firmware = (struct firmware){0};
    iomfb_v14_7_poweroff(&dcp);
    firmware.on = true;
    iomfb_v14_7_poweron(&dcp);
    assert(firmware.calls == 3 && firmware.method[1] == 475 && firmware.method[2] == 472);
    assert(black_frames == 2 && releases == 2 && !v14.panel_off);
}

static void refused_transition(bool on, int error)
{
    const struct dcp_v14_board board = {.panel_power = true};
    struct apple_dcp_v14 v14 = {.board = &board, .started = true, .panel_off = on};
    struct apple_dcp dcp = {.v14 = &v14};
    void (*transition)(struct apple_dcp *) = on ? iomfb_v14_7_poweron : iomfb_v14_7_poweroff;

    firmware = (struct firmware){.on = on, .refuse_method = 472, .transport = error};
    black_frames = releases = 0;
    backlight_on = false;
    transition(&dcp);
    assert(!backlight_on);
    assert(v14.panel_off == on);
    assert(firmware.calls == (on ? 2 : 1));
    /* A link failure stops this session. A refused command can be retried. */
    assert(v14.failed == !!error);
    if (error) {
        unsigned int calls = firmware.calls;

        firmware.refuse_method = 0;
        transition(&dcp);
        assert(v14.failed && v14.panel_off == on);
        assert(firmware.calls == calls && !backlight_on);
        return;
    }
    firmware.calls = 0;
    firmware.refuse_method = 0;
    transition(&dcp);
    assert(v14.panel_off == !on && backlight_on == on);
    assert(firmware.calls == (on ? 2 : 1) && firmware.method[firmware.calls - 1] == 472);
}

static void incomplete_or_unsupported(void)
{
    struct dcp_v14_board board = {.panel_power = true};
    struct apple_dcp_v14 v14 = {.board = &board, .started = true};
    struct apple_dcp dcp = {.v14 = &v14};

    firmware = (struct firmware){0};
    black_frames = releases = 0;
    v14.dcp = &dcp;
    dcp.edr_ramping = true;
    black_ok = false;
    iomfb_v14_7_poweroff(&dcp);
    assert(dcp.edr_restart && !dcp.edr_ramping);
    assert(!v14.panel_off && !firmware.calls && black_frames == 1);
    black_ok = true;
    board.panel_power = false;
    iomfb_v14_7_poweroff(&dcp);
    assert(!v14.panel_off && !firmware.calls && black_frames == 2);
    iomfb_v14_7_poweron(&dcp);
    assert(!firmware.calls);
    board.panel_power = true;
    v14.started = false;
    iomfb_v14_7_poweron(&dcp);
    iomfb_v14_7_poweroff(&dcp);
    assert(!firmware.calls && black_frames == 2);
}

static void refused_panel_selection(void)
{
    struct apple_dcp_v14 v14 = {.started = true, .panel_off = true};
    struct apple_dcp dcp = {.v14 = &v14};
    firmware = (struct firmware){.on = true, .refuse_method = 475, .transport = -EIO};

    iomfb_v14_7_poweron(&dcp);
    assert(v14.failed && v14.panel_off && !v14.lid && firmware.calls == 1);
    assert(firmware.method[0] == 475);
    iomfb_v14_7_poweron(&dcp);
    assert(v14.panel_off && firmware.calls == 1);
}

static void clamshell(void)
{
    const struct dcp_v14_board board = {.panel_power = true};
    struct apple_dcp_v14 v14 = {.board = &board, .started = true, .clamshell = true};
    struct apple_dcp dcp = {.v14 = &v14, .clamshell_crtc_on = true};

    firmware = (struct firmware){.closed = true};
    backlight_on = false;
    v14.dcp = &dcp;
    dcp.edr_ramping = true;
    black_frames = releases = 0;
    iomfb_v14_7_set_lid(&dcp, true);
    assert(dcp.edr_restart && !dcp.edr_ramping);
    assert(v14.panel_off && v14.lid == 2 && firmware.calls == 2 && black_frames == 1);
    iomfb_v14_7_poweroff(&dcp);
    assert(v14.panel_blank && firmware.calls == 2 && black_frames == 1);
    iomfb_v14_7_poweron(&dcp);
    assert(v14.panel_off && firmware.calls == 2 && !backlight_on);
    firmware.closed = false;
    firmware.on = true;
    iomfb_v14_7_set_lid(&dcp, false);
    assert(!v14.panel_off && v14.lid == 1 && firmware.calls == 4 && backlight_on);
    assert(firmware.method[2] == 475 && firmware.method[3] == 472);
    v14.typec = true;
    v14.panel_off = true;
    iomfb_v14_7_poweroff(&dcp);
    iomfb_v14_7_poweron(&dcp);
    assert(v14.panel_off && firmware.calls == 4 && black_frames == 1);
}

int main(void)
{
    unsigned int i;

    for (i = 0; i < 100; i++)
        sleep_wake();
    refused_transition(false, 0);
    refused_transition(true, 0);
    refused_transition(false, -110);
    refused_transition(true, -110);
    refused_panel_selection();
    incomplete_or_unsupported();
    clamshell();
    power_callbacks();
    puts("PASS: sleep/wake ordering, idempotence, wire layouts, refusals, "
         "transport failures, clamshell routing and internal power callbacks");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=pathlib.Path,
                        default=ROOT / "drivers/gpu/drm/apple/iomfb_v14_7.c")
    parser.add_argument("--cc", default="clang")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="v14-panel-power-") as temporary:
        scratch = pathlib.Path(temporary)
        source = scratch / "test.c"
        driver = args.source.read_text()
        functions = {}
        for name in ("dcp_v14_call_guarded", "dcp_v14_call",
                     "dcp_v14_panel_dark", "dcp_v14_power_call",
                     "dcp_v14_panel_off_locked", "dcp_v14_panel_on_locked", "dcp_v14_blank",
                     "iomfb_v14_7_set_lid", "iomfb_v14_7_poweron", "iomfb_v14_7_poweroff"):
            match = re.search(r"^\w[\w *]*?\b" + name + r"\([^;{]+\)\s*(?=\{)", driver, re.M)
            assert match, name
            start = match.end()
            end, depth = start + 1, 1
            while depth:
                depth += (driver[end] == "{") - (driver[end] == "}")
                end += 1
            functions[name] = driver[match.start():end]
        # Exercise the real callback entry and dispatch, before unrelated handlers.
        # This catches accidentally placing panel handling in the external-only path.
        begin = driver.rindex("static int dcp_v14_callback(")
        end = driver.index("\t/*\n\t * Backlight correction notification", begin)
        callback = driver[begin:end]
        callback += r"""
    (void)p;
    (void)count;
    (void)service;
    (void)key_offset;
    (void)id;
    return -ENOENT;
}
#undef SHAPE
"""
        stub = r"""
static int dcp_v14_external_callback(struct apple_dcp_v14 *v, u32 tag,
                                     const u8 *in, u32 a, u8 *out, u32 b)
{
    (void)v;
    (void)tag;
    (void)in;
    (void)a;
    (void)out;
    (void)b;
    assert(0);
    return -ENOENT;
}
"""
        program = TEST.replace("@@FUNCTIONS@@", "\n".join(functions.values()))
        source.write_text(program.replace("@@CALLBACK@@", stub + callback))
        binary = scratch / "test"
        subprocess.run(
            [args.cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-g", str(source), "-o", str(binary)],
            check=True,
        )
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
