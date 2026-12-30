#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check that a USB disk outlives the sleep of a T6040 Type-C port, with and without a monitor.

Builds the production code that decides over the disk against host mocks and runs whole sleeps
through it: the deep-sleep veto, prepare, suspend and resume of dwc3-apple, the T6040 PHY's side
of them, the release of the DP PHY by the display driver, and the USB core's comparison of the
devices it has reset after the wake. A disk in use must never be lost, and the sleep must be a
deep one wherever the port can keep its USB host.
"""
from pathlib import Path
import re
import resource
import subprocess
import sys
import tempfile


def function(source, name):
    # The definition, not a forward declaration. None if the source has no such function.
    match = re.search(r"^(?:VISIBLE_IF_KUNIT |static |int |void |bool )[^;(\n]*\b" + name +
                      r"\([^;{]*\)\n\{", source, re.M)
    if not match:
        return None
    brace = source.index("{", match.start())
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return match.start(), source[match.start():end] + "\n"


def functions(source, names, optional=()):
    """@names in the order of @source. A tree without one of @optional is built without it."""
    found = {name: function(source, name) for name in [*names, *optional]}
    for name in names:
        assert found[name], name
    return "".join(text for _, text in sorted(f for f in found.values() if f))


def block(source, start):
    text = source[source.index(start):]
    return text[:text.index("};") + 2] + "\n"


PREAMBLE = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef u16 __le16;
#define cpu_to_le16(x) (x)
#define le16_to_cpu(x) (x)
#define __iomem
#define VISIBLE_IF_KUNIT static
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define lockdep_assert_held(l) assert(*(l))
#define dev_dbg(d, ...) ((void)(d))
#define dev_info(d, ...) ((void)(d))
#define dev_warn(d, ...) ((void)(d))
#define dev_err(d, ...) ((void)(d))
#define msleep(ms) ((void)0)
static bool fail_alloc;
#define kmalloc(n, f) (fail_alloc ? NULL : malloc(n))
#define kfree(p) free(p)
#define max(a, b) ((a) > (b) ? (a) : (b))
#define symbol_get(fn) (fn)
#define symbol_put(fn) ((void)0)
#define PM_RUNTIME_ACQUIRE(dev, var) int var = ((void)(dev), 0)
#define PM_RUNTIME_ACQUIRE_ERR(var) (*(var))
/* A mutex: held is 1, and taking it twice or dropping it unheld asserts. */
static int *mutex_take(int *l) { assert(!*l); *l = 1; return l; }
static void mutex_drop(int **l) { assert(**l); **l = 0; }
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define guard(t) guard_##t
#define guard_mutex(l) int *__attribute__((cleanup(mutex_drop))) CAT(_g, __LINE__) = mutex_take(l)
#define scoped_guard(t, l) \
    for (int *__attribute__((cleanup(mutex_drop))) _sg = mutex_take(l), *_once = _sg; _once; _once = NULL)
struct device_type { const char *name; };
struct device {
    void *drvdata;
    bool wakeup, driver, locked;
    const struct device_type *type;
    struct device *child, *next;
    int openers;
};
struct platform_device { struct device dev; };
struct phy_ops { int unused; };
struct phy { const struct phy_ops *ops; void *drvdata; int count; };
static void *dev_get_drvdata(struct device *d) { return d->drvdata; }
static void *phy_get_drvdata(struct phy *p) { return p->drvdata; }
static bool pm_suspend_no_platform(void) { return false; }

/* What is behind the registers. */
static struct { bool core_reset, usb2; u32 guid; } hw;
'''

PHY_MOCKS = r'''
enum phy_mode { PHY_MODE_INVALID, PHY_MODE_USB_HOST };
#define APPLE_ATCPHY_SLEEP_RESET 2
#define T6040_SLEEP_MISSES_LEN 192
struct t6040_usb2_phy {
    struct device *dev;
    void *pipehandler, *usb2;
    int lock, sleep_wq, dp_rate, sleep_ret;
    enum phy_mode mode;
    struct { bool cycle_pending; } recovery;
    bool powered, shutdown_failed, dwc3_running, usb3_ok, usb3_up, usb3_on, usb3_pipe, usb3_lent,
         pipe_switched, dp_ok, dp_up, dp_alt, dp_two_lanes, dp_mode_two_lanes, dp_mode_flip,
         dp_flip, cio_up, cio_elsewhere, pipe_tunneled, router_running, usb2_cold,
         sleep_armed, sleep_after_dp, dp_leaves, sleep_down, sleep_reset, sleep_usb3,
         sleep_waking, sleep_back, sleep_no_keep;
};
static const struct phy_ops t6040_usb2_phy_ops, t6040_dp_phy_ops;
static struct device phy_dev;
static struct t6040_usb2_phy T;
static struct phy usb2_phy = { &t6040_usb2_phy_ops, &T }, dp_phy = { &t6040_dp_phy_ops, &T };
static void wake_up_all(int *wq) { (void)wq; }
static void t6040_sleep_in_place_misses(const struct t6040_usb2_phy *t, char *why, size_t n)
{ (void)t; (void)n; why[0] = 0; }
static void t6040_usb3_down_locked(struct t6040_usb2_phy *t)
{
    t->pipe_switched = false;
    if (!(t->dp_up && t->dp_mode_two_lanes))
        t->usb3_up = false;
}
static void t6040_usb3_up_locked(struct t6040_usb2_phy *t)
{ if (!t->dp_up && !t->sleep_down) t->usb3_up = true; }
static void t6040_usb3_pipe_switch(struct t6040_usb2_phy *t) { (void)t; }
static int t6040_usb2_off_locked(struct t6040_usb2_phy *t) { (void)t; hw.usb2 = false; return 0; }
static int t6040_usb2_on_locked(struct t6040_usb2_phy *t) { (void)t; hw.usb2 = true; return 0; }
static void t6040_dwc3_reset_hold_locked(struct t6040_usb2_phy *t) { (void)t; hw.core_reset = true; }
static bool hold_reset;
static int t6040_dwc3_reset_release_locked(struct t6040_usb2_phy *t)
{
    if (hold_reset)
        return -ETIMEDOUT;
    if (hw.core_reset)
        hw.guid = 0;
    hw.core_reset = false;
    return 0;
}
static void t6040_dp_wait_host(struct t6040_usb2_phy *t) { assert(!t->sleep_down); }
static void t6040_dp_aux_init(struct t6040_usb2_phy *t) { (void)t; }
static bool t6040_dp_only(struct t6040_usb2_phy *t) { (void)t; return false; }
static int t6040_dp_phy_init(struct t6040_usb2_phy *t, bool flip) { (void)t; (void)flip; return 0; }
static void t6040_dp_mode_setup(struct t6040_usb2_phy *t, bool flip) { (void)t; (void)flip; }
static void t6040_dp_shutdown(struct t6040_usb2_phy *t) { (void)t; }
static int t6040_dp_set_rate(struct t6040_usb2_phy *t, int idx) { t->dp_rate = idx; return 0; }
static int t6040_usb2_sleep(struct device *d, const char *what) { (void)d; (void)what; return 0; }
static void t6040_keep_running_cpu_awake(struct t6040_usb2_phy *t, bool noirq) { (void)t; (void)noirq; }
'''

GLUE_MOCKS = r'''
struct dwc3 {
    struct platform_device *xhci;
    u32 current_dr_role;
    bool dis_u2_susphy_quirk, dis_u3_susphy_quirk;
};
struct work_struct { int unused; };
struct dwc3_apple {
    struct dwc3 dwc;
    struct device *dev;
    struct phy *usb2_phy;
    const struct { bool usb2_no_susphy, ss_port; } *hw;
    struct usb_role_switch *role_sw;
    bool host_only, sleep_phy_pending, sleep_phy_wait;
    bool core_active, core_exit_pending;
    enum dwc3_apple_state state, sleep_state, sleep_role;
    int lock;
    bool fixed_hub, shutting_down, sleep_dead, sleep_stay_stopped, sleep_hibernate, sleep_deep;
    bool sleep_xhci_pending;
    void *drd_regs[1];
    bool sleep_in_place, sleep_restart, sleep_t6050, sleep_t6050_post_resume;
    bool sleep_stopped, sleep_wakeup, sleep_xhci_wakeup, sleep_role_pending, ss_retry;
    bool dt_dis_u2_susphy, dt_dis_u3_susphy;
    u32 sleep_guid, hub_port;
    struct work_struct hub_check;
    int sleep_phase, sleep_stop_ret;
    bool sleep_syscore;
    bool sleep_tunnel, sleep_tunnel_taken, sleep_tunnel_pending;
    int sleep_tunnel_role, sleep_tunnel_result;
    struct work_struct sleep_tunnel_work;
};
#define DWC3_GUID 0
#define DWC3_APPLE_SLEEP_GUID 0x534c5045
#define APPLE_ATCPHY_SLEEP_POWER_LOST 1
enum { APPLE_T6050_USB_SLEEP_PREPARE, APPLE_T6050_USB_SLEEP_ENTER, APPLE_T6050_USB_SLEEP_RESULT,
       APPLE_T6050_USB_SLEEP_FINISH, APPLE_T6050_USB_SLEEP_CHECK };
static const typeof(*((struct dwc3_apple *)0)->hw) t6040_hw;
static struct platform_device xhci;
static struct device glue_dev;
static struct dwc3_apple A;
static bool s2idle_stop = true;
static struct usb_device usb2_root, usb3_root, usb2_hub;
struct usb_hcd {
    struct { struct usb_device *root_hub; } self;
    struct usb_hcd *shared_hcd;
};
static struct usb_hcd primary, shared;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define platform_get_drvdata(p) dev_get_drvdata(&(p)->dev)
static void device_lock(struct device *d) { assert(!d->locked); d->locked = true; }
static void device_unlock(struct device *d) { assert(d->locked); d->locked = false; }
#define to_delayed_work(w) (w)
#define usb_hub_find_child(h,p) ((h)->children[p])
#define usb_lock_device(u) device_lock(&(u)->dev)
#define usb_unlock_device(u) device_unlock(&(u)->dev)
#define usb_hub_for_each_child(root, port, child) \
    for ((port) = 1; (port) <= 2; (port)++) \
        if (((child) = (root)->children[(port) - 1]) != NULL)
static unsigned lost;
static struct dwc3_apple *to_dwc3_apple(void *d) { return d; }
#define CONFIG_BLOCK 1
#define dev_to_disk(d) (d)
static const struct device_type disk_type = { "disk" }, partition_type = { "partition" };
static struct device block_disk, other_disk, partition;
static int disk_openers(struct device *d)
{
    assert(d->type == &disk_type);
    return d->openers;
}
static int device_for_each_child(struct device *d, void *data, int (*fn)(struct device *, void *))
{
    for (struct device *child = d->child; child; child = child->next) {
        int ret = fn(child, data);
        if (ret)
            return ret;
    }
    return 0;
}
static void flush_work(struct work_struct *w) { (void)w; }
static bool device_may_wakeup(struct device *d) { return d->wakeup; }
static void device_set_wakeup_enable(struct device *d, bool on) { d->wakeup = on; }
static void device_set_out_band_wakeup(struct device *d) { (void)d; }
/* The core answers only out of reset. */
static u32 dwc3_readl(struct dwc3 *d, int reg) { (void)d; (void)reg; assert(!hw.core_reset); return hw.guid; }
static void dwc3_writel(struct dwc3 *d, int reg, u32 v) { (void)d; (void)reg; assert(!hw.core_reset); hw.guid = v; }
static void dwc3_enable_susphy(struct dwc3 *d, bool on) { (void)d; (void)on; assert(!hw.core_reset); }
static int native_result, route_error, port_error;
static unsigned routes, pulses;
#define phy_set_mode(p, mode) (assert(A.sleep_t6050), routes++, route_error)
#define phy_reset(p) (assert(A.sleep_t6050), pulses++, port_error)
static bool dwc3_apple_xhci_suspended(struct dwc3_apple *a) { (void)a; return true; }
/* Exercise the post-freezer prepare callback after a completed host worker. */
enum { DWC3_APPLE_SLEEP_PREPARING, DWC3_APPLE_SLEEP_PREPARED, DWC3_APPLE_SLEEP_IDLE };
#define wait_for_completion_timeout(c,t) true
#define spin_lock_irqsave(l,f) ((f) = 0)
#define spin_unlock_irqrestore(l,f) ((void)(f))
#define dev_pm_syscore_device(d,v) assert(0)
#define dwc3_apple_sleep_gadget(a) NULL
#define dwc3_apple_sleep_gadget_off(a,g) (-EINVAL)
static bool mutex_trylock(int *lock)
{
    if (*lock)
        return false;
    *lock = 1;
    return true;
}
static void mutex_unlock(int *lock) { assert(*lock); *lock = 0; }
struct usb_role_switch { struct dwc3_apple *data; };
static struct usb_role_switch sw = { .data = &A };
#define usb_role_switch_get_drvdata(sw) ((sw)->data)
static bool live_start;
#define dwc3_apple_init(a, s) (assert(live_start), dwc3_apple_start_after_sleep(a, s))
static bool router_present;
static unsigned tunnel_requests;
static bool apple_t6050_sleep_described(void) { return router_present; }
enum usb_role { USB_ROLE_NONE, USB_ROLE_HOST, USB_ROLE_DEVICE };
enum { APPLE_T6050_CIO_USB_KEEP, APPLE_T6050_CIO_USB_RESULT };
enum { APPLE_T6050_CIO_USB_KEPT, APPLE_T6050_CIO_USB_PARKED,
       APPLE_T6050_CIO_USB_LOST, DWC3_APPLE_TUNNEL_REINIT, DWC3_APPLE_TUNNEL_XHCI_FAILED };
static bool dark, refuse_keep;
static int tunnel_result;
static unsigned tunnel_reads, restarts;
#undef dev_info
static void tunnel_log(void *dev, const char *fmt, ...) { }
#define dev_info(d, ...) tunnel_log(d, __VA_ARGS__)
#undef dev_warn
static int warnings;
#define dev_warn(d, ...) do { warnings++; tunnel_log(d, __VA_ARGS__); } while (0)
#define DWC3_GDBGLTSSM 1
static int replugs, puts_usb2;
static int tipd_port_replug(struct usb_role_switch *role, u8 seconds)
{
    assert(role == &sw && !A.lock && seconds == 1);
    replugs++;
    return 0;
}
static void usb_put_dev(struct usb_device *usb)
{
    assert(usb == &usb2_hub);
    puts_usb2++;
}
static int dwc3_apple_ss_ports(struct dwc3_apple *a, struct usb_device **usb2, bool *ss,
                               u32 *portsc, unsigned int *nports)
{
    assert(a == &A && a->lock && a->dwc.xhci == &xhci);
    *usb2 = &usb2_hub;
    *ss = !!usb3_root.children[1];
    return 0;
}
#define pm_resume_via_firmware() true
#define pm_dark_wake() dark
static int tunnel_reset_error;
#define reset_control_deassert(r) tunnel_reset_error
#define queue_work(q,w) do { assert((w) == &A.sleep_tunnel_work); restarts++; } while (0)
static bool dwc3_apple_tunnel_keep(struct dwc3_apple *a);
static int dwc3_apple_tunnel_phy(struct dwc3_apple *a, int op)
{
    assert(a == &A && a->lock);
    if (op == APPLE_T6050_CIO_USB_KEEP) {
        tunnel_requests++;
        return refuse_keep ? -EBUSY : 0;
    }
    assert(op == APPLE_T6050_CIO_USB_RESULT);
    tunnel_reads++;
    return tunnel_result;
}
static bool native_supported;
static unsigned native_prepares;
static int dwc3_apple_t6050_sleep(struct dwc3_apple *a, int step)
{
    if (step == APPLE_T6050_USB_SLEEP_CHECK) {
        assert(a == &A && !a->lock);
        return native_supported && !router_present ? 0 : -EBUSY;
    }
    if (step == APPLE_T6050_USB_SLEEP_ENTER) {
        /* The dummy PIPE check can fail after RESET_N was asserted. */
        assert(a == &A && a->sleep_t6050);
        hw.core_reset = true;
        return -EIO;
    }
    if (step == APPLE_T6050_USB_SLEEP_RESULT) {
        int ret = native_result;
        native_result = 0; /* The PHY releases reset only once. */
        return ret;
    }
    if (step == APPLE_T6050_USB_SLEEP_FINISH)
        return 0;
    assert(a == &A && step == APPLE_T6050_USB_SLEEP_PREPARE);
    native_prepares++;
    return -EBUSY;
}
static int dwc3_apple_t6050_reinit(struct dwc3_apple *a)
{
    assert(a == &A && a->sleep_t6050);
    return 0;
}
static bool apple_atcphy_can_sleep_in_place(struct phy *p) { (void)p; return false; }
static int apple_atcphy_sleep_prepare(struct phy *p) { (void)p; return -EOPNOTSUPP; }
/* Fixed USB2 hub. No separate PIPE status register in this fixture. */
#define readl_poll_timeout(addr, val, cond, delay, timeout) ((val) = 0, (void)(val), 0)
static int fixed_result, fixed_error;
static unsigned fixed_inits, fixed_finishes;
static bool fixed_kept;
static int apple_atcphy_sleep_result(struct phy *p)
{ assert(A.fixed_hub && p == A.usb2_phy); return fixed_result; }
static void apple_atcphy_sleep_finish_async(struct phy *p, bool kept)
{
    assert(A.fixed_hub && p == A.usb2_phy);
    fixed_finishes++;
    fixed_kept = kept;
}
static bool dwc3_apple_ss_seen(struct dwc3_apple *a) { (void)a; return false; }
static unsigned long dwc3_apple_hub_wake_ports(struct dwc3_apple *a) { (void)a; return 0; }
static void apple_sleep_usb_set_wake_ports(unsigned long m) { (void)m; }
static void dwc3_apple_check_hub_later(struct dwc3_apple *a) { (void)a; }
static void dwc3_apple_syscore(struct dwc3_apple *a, bool on) { (void)a; (void)on; }
static struct phy generic_phy;
static int apple_atcphy_sleep_recover(struct phy *p)
{ return p == &generic_phy ? 0 : -EOPNOTSUPP; }
static int dwc3_apple_core_stop(struct dwc3_apple *a) { (void)a; return 0; }
/* xHCI and every device behind it go. */
static int dwc3_apple_exit(struct dwc3_apple *a)
{
    lost++;
    t6040_usb3_down_locked(&T);
    T.powered = T.usb3_on = T.usb3_pipe = T.dwc3_running = false;
    hw.usb2 = false; hw.core_reset = true;
    a->dwc.xhci = NULL; a->state = DWC3_APPLE_NO_CABLE;
    a->sleep_xhci_pending = false;
    return 0;
}
static bool fail_start;
static int dwc3_apple_start_after_sleep(struct dwc3_apple *a, enum dwc3_apple_state s)
{
    if (fail_start)
        return -EIO;
    hw.usb2 = true; hw.core_reset = false; hw.guid = 0;
    T.powered = T.usb3_on = T.usb3_pipe = T.dwc3_running = true;
    if (!T.dp_up && !(T.dp_alt && !T.dp_two_lanes))
        T.usb3_up = true;
    T.pipe_switched = T.usb3_up;
    a->dwc.xhci = s == DWC3_APPLE_HOST ? &xhci : NULL; a->state = s;
    return 0;
}
static int dwc3_apple_core_reinit(struct dwc3_apple *a, bool phy_down)
{
    int ret;

    if (!phy_down && a->sleep_tunnel)
        return 0;
    if (!phy_down && a->fixed_hub) {
        fixed_inits++;
        hw.guid = 0x5678;
        return fixed_error;
    }
    assert(phy_down && !hw.core_reset);
    ret = apple_t6040_atcphy_sleep_power_up(a->usb2_phy);
    if (!ret)
        T.pipe_switched = T.usb3_up;
    return ret;
}
'''

DISPLAY_MOCKS = r'''
enum { DCP_FIRMWARE_V_26_6_DESKTOP, DCP_FIRMWARE_V_27_0 };
struct apple_dcp;
struct apple_dcp_typec_route { struct apple_dcp *dcp; struct phy *phy; bool phy_powered; };
struct apple_dcp {
    struct device *dev;
    void *avep, *dp2hdmi_pwren;
    struct phy *fixed_phy;
    struct apple_dcp_typec_route *active_typec_route;
    struct { bool active; } split;
    int fw_compat, hdmi_hpd_irq, tb_lock;
    bool ext_relinking, fixed_phy_off, sleep_host_stop, crashed;
};
static struct apple_dcp D;
static struct apple_dcp_typec_route R = { &D, &dp_phy };
static int phy_init(struct phy *p) { (void)p; return 0; }
static void phy_exit(struct phy *p) { (void)p; }
static int phy_power_on(struct phy *p)
{ int ret = p->count ? 0 : t6040_dp_power_on(p); if (!ret) p->count++; return ret; }
static int phy_power_off(struct phy *p)
{ int ret = p->count == 1 ? t6040_dp_power_off(p) : 0; if (!ret) p->count--; return ret; }
static bool dcp_ext_relinks(struct apple_dcp *d) { (void)d; return true; }
static bool dcp_t6041_ext_v27(const struct apple_dcp *d) { (void)d; return false; }
static bool dcp_is_typec_output(struct apple_dcp *d) { return d->active_typec_route; }
static bool dcp_fixed_hdmi(struct apple_dcp *d) { return d->fixed_phy && !d->active_typec_route; }
static void dcp_disable_typec_work(struct apple_dcp *d, bool x) { (void)d; (void)x; }
static void av_service_disconnect(struct apple_dcp *d) { (void)d; }
static void disable_irq(int irq) { (void)irq; }
static void dcp_ext_drop_hpd(struct apple_dcp *d, u32 port) { (void)d; (void)port; }
static int dcp_dptx_disconnect(struct apple_dcp *d, u32 port) { (void)d; (void)port; return 0; }
static void gpiod_set_value_cansleep(void *g, int v) { (void)g; (void)v; }
'''

USB_MOCKS = r'''
#define USB_CLASS_HUB 9
#define USB_DT_CONFIG 2
#define GFP_NOIO 0
union config_reply { struct usb_config_descriptor desc; u8 bytes[41]; };
union bos_reply { struct usb_bos_descriptor desc; u8 bytes[73]; };
struct usb_host_bos { struct usb_bos_descriptor *desc; };
struct usb_device {
    struct usb_device *children[2];
    struct device dev;
    struct usb_device_descriptor descriptor;
    struct usb_host_bos *bos;
    const char *serial;
    struct { struct usb_config_descriptor desc; } config[1];
    char *rawdescriptors[1];
    /* What the device answers now. */
    struct usb_device_descriptor now;
    union config_reply now_config;
    const char *now_serial;
};
static bool inject_reply;
static int reply_length;
static int usb_get_descriptor(struct usb_device *u, u8 type, u8 index, void *buf, int size)
{
    assert(type == USB_DT_CONFIG && !index && size <= sizeof(u->now_config));
    /* Matching stale bytes must not hide a short transfer or an error. */
    memcpy(buf, u->now_config.bytes, size);
    return inject_reply ? reply_length : size;
}
static int usb_string(struct usb_device *u, int index, char *buf, size_t size)
{ (void)index; snprintf(buf, size, "%s", u->now_serial); return strlen(buf); }
'''

TESTS = r'''
enum outcome { LIGHT, DEEP, REFUSED };
static const char *const outcomes[] = { "light", "deep", "refused" };
static struct usb_device hub, disk;
static unsigned resets, usb2_lost;
static struct usb_host_bos *old_hub_bos;
static void (*after_prepare)(void);
static bool failed, any_failed;

static void device_init(struct usb_device *u, u8 class, u16 vendor, u16 product, const char *serial)
{
    memset(u, 0, sizeof(*u));
    u->descriptor = (struct usb_device_descriptor){
        .bLength = 18, .bDescriptorType = 1, .bDeviceClass = class, .idVendor = vendor,
        .idProduct = product, .bcdDevice = 0x104, .iSerialNumber = serial ? 3 : 0,
        .bNumConfigurations = 1,
    };
    u->config[0].desc = (struct usb_config_descriptor){
        .bLength = 9, .bDescriptorType = USB_DT_CONFIG, .wTotalLength = 9, .bConfigurationValue = 1,
    };
    u->rawdescriptors[0] = (char *)&u->config[0].desc;
    u->serial = serial;
    u->now = u->descriptor; u->now_config.desc = u->config[0].desc; u->now_serial = serial;
}

/* The port of the 16-inch M4 Pro in the report: a USB3 hub with a disk, no monitor yet. */
static void plug_hub(bool open)
{
    memset(&T, 0, sizeof(T)); memset(&A, 0, sizeof(A)); memset(&D, 0, sizeof(D));
    T.dev = &phy_dev; phy_dev.drvdata = &T;
    T.pipehandler = T.usb2 = &hw;
    T.mode = PHY_MODE_USB_HOST; T.usb3_ok = T.dp_ok = true; T.dp_rate = -1;
    A.dev = &glue_dev; glue_dev.drvdata = &A;
    A.usb2_phy = &usb2_phy; A.hw = (const void *)&t6040_hw;
    D.dev = &glue_dev; D.active_typec_route = &R; R.phy_powered = false; dp_phy.count = 0;
    old_hub_bos = NULL;
    device_init(&usb2_hub, USB_CLASS_HUB, 0x0bda, 0x5423, NULL);
    device_init(&hub, USB_CLASS_HUB, 0x0bda, 0x0423, NULL);
    resets = usb2_lost = 0;
    device_init(&disk, 0, 0x04e8, 0x61f5, "S5SY");
    dwc3_apple_start_after_sleep(&A, DWC3_APPLE_HOST);
    lost = 0; after_prepare = NULL;
    /* Two roots. The target disk follows an idle disk on the second hub. */
    xhci.dev.child = &usb2_root.dev;
    usb2_root.dev.next = &usb3_root.dev;
    usb2_root.dev.child = &usb2_hub.dev;
    usb2_hub.dev.child = NULL;
    usb3_root.dev.child = &hub.dev;
    hub.dev.child = &disk.dev;
    disk.dev.child = &other_disk;
    other_disk = (struct device){ .type = &disk_type, .next = &block_disk };
    block_disk = (struct device){ .type = &disk_type, .openers = open, .child = &partition };
    partition = (struct device){ .type = &partition_type };
    xhci.dev.driver = true; xhci.dev.drvdata = &primary;
    primary.self.root_hub = &usb2_root; primary.shared_hcd = &shared;
    shared.self.root_hub = &usb3_root;
    usb2_root.children[1] = &usb2_hub; usb3_root.children[1] = &hub;
}

/* A monitor on the hub: pin assignment D, or C with DisplayPort on all four lanes. */
static void plug_monitor(bool two_lanes, bool hdmi_dcp)
{
    T.dp_alt = true; T.dp_two_lanes = two_lanes;
    if (hdmi_dcp)
        D.hdmi_hpd_irq = 1;
    assert(!dcp_typec_route_phy_on(&R) && T.dp_up);
}

/* The DCP's stop: a firmware that doesn't run any more never gets to the link. */
static void display_suspend(void)
{
    if (!D.crashed)
        dcp_ext_link_down(&D);
}

/* A hub that comes up again gives the devices behind it their own comparison. */
static void usb_reset_resume(void)
{
    resets++;
    if (descriptors_changed(&usb2_hub, &usb2_hub.now, NULL))
        usb2_lost++;
    if (descriptors_changed(&hub, &hub.now, old_hub_bos) || descriptors_changed(&disk, &disk.now, NULL))
        lost++;
}

static enum outcome mac_sleep(bool display_first)
{
    bool kept = false;
    int ret;

    /* A veto still runs the worker, which may stop an empty host. */
    if (dwc3_apple_vetoes_deep(&glue_dev)) {
        A.sleep_deep = false;
        ret = dwc3_apple_sleep_prepare_work(&A);
        return ret ? REFUSED : LIGHT;
    }
    A.sleep_deep = true;
    assert(!dwc3_apple_sleep_prepare_work(&A));
    if (after_prepare)
        after_prepare();
    /* The two aren't ordered against each other, but both suspend before the PHY. */
    if (display_first)
        display_suspend();
    ret = dwc3_apple_suspend(&glue_dev);
    if (!ret && !display_first)
        display_suspend();
    if (!ret)
        ret = t6040_usb2_suspend(&phy_dev);
    /* The SoC loses power with a host kept: nothing on the PHY may run any more. */
    if (!ret && A.sleep_in_place)
        assert(hw.core_reset && !hw.usb2 && !T.usb3_up && !T.dp_up);

    /* The PM core resumes only what has suspended; xHCI had, before any of the two. */
    if (!ret)
        assert(!t6040_usb2_resume(&phy_dev));
    if (A.sleep_in_place) {
        int resume = dwc3_apple_restart_resume(&A);

        if (resume >= 0)
            assert(!dwc3_apple_post_host_resume(&A.dwc));
        /* After an error xHCI isn't resumed, and its devices are gone. */
        if (resume < 0)
            lost++;
        else if (resume > 0)
            usb_reset_resume();
        else
            assert(ret);
        scoped_guard(mutex, &A.lock) {
            assert(!dwc3_apple_sleep_kept(&A, &kept));
            dwc3_apple_sleep_finish(&A, kept);
        }
    } else {
        scoped_guard(mutex, &A.lock)
            assert(!dwc3_apple_sleep_start(&A));
    }
    assert(hw.usb2 && !hw.core_reset && T.powered && !T.sleep_down && !T.sleep_armed);
    /* The link work after the wake. */
    if (T.dp_alt && !D.crashed)
        assert(!dcp_typec_route_phy_on(&R) && T.dp_up);
    return ret ? REFUSED : DEEP;
}

static void check(const char *what, enum outcome got, enum outcome want, unsigned want_lost)
{
    if (got == want && lost == want_lost)
        return;
    failed = true;
    printf("# %s: %s sleep, disk lost %u times; expected %s, %u\n", what, outcomes[got], lost,
           outcomes[want], want_lost);
}

static void result(int nr, const char *name)
{
    printf("%sok %d - %s\n", failed ? "not " : "", nr, name);
    any_failed |= failed;
    failed = false;
}

/* Each half can already answer 0b00 while the kernel caches 0bda.
 * Use the lengths seen on J616s with synthetic payloads. */
static void check_dock_half(u16 product, u16 length, bool faults)
{
    union bos_reply saved = { .desc = { .bLength = 5, .bDescriptorType = 15,
                                       .wTotalLength = sizeof(saved), .bNumDeviceCaps = 1 } };
    union bos_reply reply = saved;
    struct usb_host_bos old = { &saved.desc }, now = { &reply.desc };
    union config_reply config = { 0 };
    struct usb_device u;

    device_init(&u, USB_CLASS_HUB, 0x0bda, product, NULL);
    u.now.idVendor = 0x0b00;
    u.bos = &now;
    u.config[0].desc.wTotalLength = length;
    config.desc = u.config[0].desc;
    u.rawdescriptors[0] = (char *)config.bytes;
    u.now_config = config;
    if (descriptors_changed(&u, &u.now, &old))
        failed = true;

    if (faults) {
        inject_reply = true;
        for (reply_length = 0; reply_length < length; reply_length++) {
            if (!descriptors_changed(&u, &u.now, &old)) {
                printf("# %04x accepted %d of %u bytes\n", product, reply_length, length);
                failed = true;
            }
        }
        reply_length = -ETIMEDOUT;
        if (!descriptors_changed(&u, &u.now, &old))
            failed = true;
        inject_reply = false;
        fail_alloc = true;
        if (!descriptors_changed(&u, &u.now, &old))
            failed = true;
        fail_alloc = false;
        if (descriptors_changed(&u, &u.now, &old))
            failed = true;
        return;
    }

    /* Flip each byte separately, including the last byte of each payload. */
    u8 *parts[] = { (u8 *)&u.now, u.now_config.bytes, reply.bytes };
    size_t sizes[] = { sizeof(u.now), length, sizeof(reply) };
    for (int n = 0; n < 3; n++) {
        for (size_t i = 0; i < sizes[n]; i++) {
            parts[n][i] ^= 1;
            if (!descriptors_changed(&u, &u.now, &old)) {
                printf("# %04x accepted change in part %d byte %zu\n", product, n, i);
                failed = true;
            }
            parts[n][i] ^= 1;
        }
    }
}

static void monitor_comes(void) { plug_monitor(true, false); }
static void hdmi_monitor_comes(void) { plug_monitor(true, true); }

int main(void)
{
    puts("TAP version 13\n1..38");
    for (int display_first = 0; display_first < 2; display_first++) {
        plug_hub(true); plug_monitor(true, false);
        for (int i = 0; i < 3; i++) {
            /* The live vendor ID may already differ before the first sleep. */
            hub.now.idVendor = 0x0b00;
            check("hub with a monitor, disk mounted", mac_sleep(display_first), DEEP, 0);
        }
    }
    result(1, "a mounted disk beside a monitor stays, and the sleep is deep");

    for (int display_first = 0; display_first < 2; display_first++) {
        plug_hub(false); plug_monitor(true, false);
        for (int i = 0; i < 3; i++)
            check("hub with a monitor, disk not in use", mac_sleep(display_first), DEEP, 0);
    }
    result(2, "so do devices that nothing uses");

    plug_hub(true);
    check("hub without a monitor", mac_sleep(false), DEEP, 0);
    /* The display driver says nothing about a monitor that isn't there. */
    T.dp_alt = T.dp_two_lanes = true; D.active_typec_route = NULL;
    assert(!T.dp_up);
    check("dock without a display", mac_sleep(true), DEEP, 0);
    result(3, "a hub without a monitor sleeps deep as before");

    for (int hdmi = 0; hdmi < 2; hdmi++) {
        plug_hub(true); plug_monitor(hdmi, hdmi);
        for (int i = 0; i < 2; i++)
            check(hdmi ? "monitor on the HDMI port's DCP" : "monitor on four lanes",
                  mac_sleep(i), LIGHT, 0);
        plug_hub(false); plug_monitor(hdmi, hdmi);
        check(hdmi ? "the same, disk not in use" : "four lanes, disk not in use",
              mac_sleep(false), DEEP, 1);
    }
    plug_hub(true); plug_monitor(true, false);
    dcp_typec_route_phy_off(&R);
    assert(!T.dp_up);
    plug_monitor(true, true);
    check("monitor moved to the HDMI port's DCP", mac_sleep(false), LIGHT, 0);
    result(4, "a link the port can't sleep beside turns the sleep light for a mounted disk");

    for (int display_first = 0; display_first < 2; display_first++) {
        plug_hub(true); after_prepare = monitor_comes;
        check("monitor after the prepare", mac_sleep(display_first), DEEP, 0);
        plug_hub(true); after_prepare = hdmi_monitor_comes;
        check("monitor on the HDMI port's DCP after the prepare", mac_sleep(display_first), REFUSED, 0);
        after_prepare = NULL;
        check("the sleep after that", mac_sleep(display_first), LIGHT, 0);
    }
    result(5, "a monitor that comes after the prepare costs no disk");

    plug_hub(true); plug_monitor(true, false); D.crashed = true;
    check("crashed display processor", mac_sleep(false), REFUSED, 0);
    check("the sleep after that", mac_sleep(false), LIGHT, 0);
    plug_hub(false); plug_monitor(true, false); D.crashed = true;
    check("crashed display processor, disk not in use", mac_sleep(true), REFUSED, 0);
    check("the sleep after that, disk not in use", mac_sleep(true), DEEP, 1);
    result(6, "a crashed display processor costs one refused sleep and no disk");

    plug_hub(true); plug_monitor(true, false);
    hub.now.idVendor = 0x0b00; disk.now_serial = "S5SZ";
    check("another disk of the same model", mac_sleep(false), DEEP, 1);
    plug_hub(true); plug_monitor(true, false);
    disk.descriptor.idVendor = 0x0bda; disk.now.idVendor = 0x0b00;
    check("another vendor's disk", mac_sleep(false), DEEP, 1);
    result(7, "a disk that was swapped during the sleep is not taken for the old one");

    plug_hub(true); plug_monitor(true, false);
    hub.now.idVendor = 0x0b00; hub.now.idProduct = 0x0424;
    check("another hub", mac_sleep(false), DEEP, 1);
    plug_hub(true); plug_monitor(true, false);
    hub.now.idVendor = 0x05e3;
    check("another vendor's hub", mac_sleep(false), DEEP, 1);
    plug_hub(true); plug_monitor(true, false);
    hub.descriptor.idVendor = 0x05e3; hub.now.idVendor = 0x0b00;
    check("another vendor's hub before the sleep", mac_sleep(false), DEEP, 1);
    plug_hub(true); plug_monitor(true, false);
    hub.now.idVendor = 0x0b00; hub.now_config.desc.bConfigurationValue = 2;
    check("another configuration of the hub", mac_sleep(false), DEEP, 1);
    result(8, "nor is another hub");
    /* The vendor exception must not bypass the BOS comparison. */
    struct usb_bos_descriptor before = { .wTotalLength = sizeof(before), .bNumDeviceCaps = 1 };
    struct usb_bos_descriptor after;
    struct usb_host_bos old = { &before }, now = { &after };
    for (int reverse = 0; reverse < 2; reverse++) {
        for (int change = 0; change < 5; change++) {
            plug_hub(true); plug_monitor(true, false);
            hub.descriptor.idVendor = reverse ? 0x0b00 : 0x0bda;
            hub.now.idVendor = reverse ? 0x0bda : 0x0b00;
            hub.descriptor.idProduct = hub.now.idProduct = 0x0423;
            after = before;
            old_hub_bos = change == 1 ? NULL : &old;
            hub.bos = change == 2 ? NULL : &now;
            if (change == 3)
                after.wTotalLength--;
            if (change == 4)
                after.bNumDeviceCaps++;
            check("hub BOS comparison", mac_sleep(false), DEEP, change != 0);
        }
    }
    result(9, "a hub vendor change still requires an identical BOS");
    /* A change after the early veto but before the notifier worker. */
    for (int opened_late = 0; opened_late < 2; opened_late++) {
        plug_hub(!opened_late);
        if (opened_late)
            hdmi_monitor_comes();
        if (dwc3_apple_vetoes_deep(&glue_dev))
            failed = true;
        if (opened_late)
            block_disk.openers = 1;
        else
            hdmi_monitor_comes();
        A.sleep_deep = true;
        int ret = dwc3_apple_sleep_prepare_work(&A);
        if (ret != -EBUSY || lost || A.sleep_stopped || !A.dwc.xhci || T.sleep_armed) {
            printf("# late %s: prepare %d, lost %u\n", opened_late ? "open" : "monitor", ret, lost);
            failed = true;
        } else {
            check("retry after refusal", mac_sleep(false), LIGHT, 0);
        }
    }
    result(10, "a monitor or disk opener arriving between veto and prepare costs no disk");
    /* A native port with neither PHY keep path available, as on T6050 by default. */
    for (int primary_only = 0; primary_only < 2; primary_only++) {
        plug_hub(true);
        struct phy other_phy = {0};
        A.usb2_phy = &other_phy;
        if (primary_only) {
            usb3_root.children[1] = NULL;
            usb3_root.dev.child = NULL;
            usb2_hub.dev.child = &disk.dev;
        } else {
            usb2_root.children[1] = NULL;
            usb2_root.dev.child = NULL;
        }
        for (int i = 0; i < 3; i++) {
            check("disk veto with a populated root", mac_sleep(false), LIGHT, 0);
            if (lost || A.sleep_stopped || A.dwc.xhci != &xhci) {
                failed = true;
                break;
            }
        }
        assert(!xhci.dev.locked && !usb2_root.dev.locked && !usb3_root.dev.locked);
    }
    result(11, "either root hub keeps the host through repeated light sleeps");

    enum { EMPTY, UNBOUND, NO_HCD, NO_PRIMARY_ROOT, NO_SHARED_ROOT, STOP_DISABLED, SINGLE_HCD };
    for (int i = EMPTY; i <= SINGLE_HCD; i++) {
        plug_hub(false);
        usb2_root.children[1] = usb3_root.children[1] = NULL;
        usb2_root.dev.child = usb3_root.dev.child = NULL;
        if (i == UNBOUND)
            xhci.dev.driver = false;
        if (i == NO_HCD)
            xhci.dev.drvdata = NULL;
        if (i == NO_PRIMARY_ROOT)
            primary.self.root_hub = NULL;
        if (i == NO_SHARED_ROOT)
            shared.self.root_hub = NULL;
        if (i == SINGLE_HCD)
            primary.shared_hcd = NULL;
        s2idle_stop = i != STOP_DISABLED;
        bool stop = i == EMPTY || i == SINGLE_HCD;
        if (dwc3_apple_sleep_prepare_work(&A) || A.sleep_stopped != stop ||
            lost != stop || (A.dwc.xhci == NULL) != stop) {
            printf("# light sleep host case %d: stops %u\n", i, lost);
            failed = true;
        }
        assert(!xhci.dev.locked && !usb2_root.dev.locked && !usb3_root.dev.locked);
    }
    result(12, "light sleep stops only a known empty host with stopping enabled");
    plug_hub(false);
    hdmi_monitor_comes();
    /* Keep the same host as users close one disk and open another. */
    block_disk.openers = 2;
    check("two openers", mac_sleep(false), LIGHT, 0);
    block_disk.openers--;
    check("one remaining opener", mac_sleep(false), LIGHT, 0);
    other_disk.openers = 1;
    block_disk.openers--;
    check("only the sibling in use", mac_sleep(false), LIGHT, 0);
    other_disk.openers = 0;
    check("last close", mac_sleep(false), DEEP, 1);
    result(13, "either disk below a hub vetoes deep sleep until its last close");
    /* The actual parameter default, with every other retention condition met. */
    struct phy native = {0};
    const typeof(*A.hw) ss = { .ss_port = true };
    plug_hub(true);
    A.hw = &ss;
    A.role_sw = &sw;
    native_supported = true;
    A.usb2_phy = &native;
    if (!dwc3_apple_vetoes_deep(&glue_dev))
        failed = true;
    else
        check("native USB default", mac_sleep(false), LIGHT, 0);

    /* Permission at veto time cannot guarantee the PHY will accept PREPARE. */
    for (int enabled = 0; enabled < 2; enabled++) {
        t6050_sleep_keep = true;
        if (dwc3_apple_vetoes_deep(&glue_dev))
            failed = true;
        t6050_sleep_keep = enabled;
        A.sleep_deep = true;
        native_prepares = 0;
        if (dwc3_apple_sleep_prepare_work(&A) != -EBUSY || lost || A.sleep_stopped ||
            A.dwc.xhci != &xhci || A.sleep_in_place || native_prepares != (unsigned)enabled)
            failed = true;
    }
    t6050_sleep_keep = false;
    if (dwc3_apple_vetoes_deep(&glue_dev))
        check("native USB retry", mac_sleep(false), LIGHT, 0);
    else
        failed = true;
    result(14, "native USB keeps the disk if opt-in is withdrawn or the PHY refuses");
    check_dock_half(0x0423, 31, false);
    check_dock_half(0x5423, 41, false);
    result(15, "both dock halves reject every single-byte change to the expected reply");
    /* Abort after prepare, before xHCI or either supplier has suspended.
     * The finish worker gets no device resume callback on this path.
     */
    for (int wake = 0; wake < 2; wake++) {
        for (int display_first = 0; display_first < 2; display_first++) {
            bool kept = false;
            const u32 original = 0x12345678;

            plug_hub(true);
            plug_monitor(true, false);
            hw.guid = original;
            xhci.dev.wakeup = wake;
            A.sleep_deep = true;
            if (dwc3_apple_vetoes_deep(&glue_dev) || dwc3_apple_sleep_prepare_work(&A) ||
                !A.sleep_in_place || !A.sleep_restart || !T.sleep_armed ||
                xhci.dev.wakeup || hw.guid != DWC3_APPLE_SLEEP_GUID) {
                failed = true;
                continue;
            }
            scoped_guard(mutex, &A.lock) {
                if (dwc3_apple_sleep_kept(&A, &kept))
                    failed = true;
                dwc3_apple_sleep_finish(&A, kept);
            }
            if (!kept || lost || A.dwc.xhci != &xhci || A.sleep_in_place || A.sleep_restart ||
                T.sleep_armed || T.sleep_no_keep || !T.dp_up || !T.usb3_up ||
                xhci.dev.wakeup != wake || hw.guid != original) {
                failed = true;
                continue;
            }
            check("retry after early abort", mac_sleep(display_first), DEEP, 0);
            if (xhci.dev.wakeup != wake || hw.guid == DWC3_APPLE_SLEEP_GUID)
                failed = true;
        }
    }
    result(16, "abort before device suspend restores wakeup and GUID for a deep retry");
    check_dock_half(0x0423, 31, true);
    check_dock_half(0x5423, 41, true);
    result(17, "a matching buffer cannot mask incomplete dock configuration reads");
    /* Two light prepares before the first deep wake, with and without a vendor change. */
    s2idle_stop = true;
    for (int cached = 0; cached < 2; cached++) {
        plug_hub(true);
        if (cached)
            hub.descriptor.idVendor = usb2_hub.descriptor.idVendor = 0x0b00;
        hub.now.idVendor = usb2_hub.now.idVendor = 0x0b00;
        A.sleep_deep = false;
        for (int i = 0; i < 2; i++)
            if (dwc3_apple_sleep_prepare_work(&A) || A.sleep_stopped ||
                A.dwc.xhci != &xhci || lost || resets)
                failed = true;
        for (unsigned i = 1; i <= 63; i++) {
            check("paired dock hubs", mac_sleep(i & 1), DEEP, 0);
            if (resets != i || usb2_lost)
                failed = true;
        }
        /* Only the SuperSpeed hub has the disk downstream. */
        usb2_hub.now_config.desc.bConfigurationValue = 2;
        check("USB2 hub changed", mac_sleep(false), DEEP, 0);
        if (usb2_lost != 1)
            failed = true;
        usb2_hub.now_config.desc.bConfigurationValue = 1;
        hub.now_config.desc.bConfigurationValue = 2;
        check("USB3 hub changed", mac_sleep(true), DEEP, 1);
        if (usb2_lost != 1 || resets != 65)
            failed = true;
    }
    result(18, "both dock hubs survive repeated resets and detect independent changes");
    /* A dark wake repeats device suspend without a second notifier prepare. */
    for (int pass = 0; pass < 3; pass++) {
        bool kept = false;
        const u32 original = 0x70300;

        plug_hub(true);
        hub.now.idVendor = usb2_hub.now.idVendor = 0x0b00;
        hw.guid = original;
        A.sleep_deep = true;
        assert(!dwc3_apple_vetoes_deep(&glue_dev));
        assert(!dwc3_apple_sleep_prepare_work(&A));
        for (int i = 0; i < 2; i++) {
            bool refused = i && pass;
            int resume;

            if (!refused) {
                assert(!dwc3_apple_suspend(&glue_dev));
                assert(!t6040_usb2_suspend(&phy_dev) && hw.core_reset);
                assert(!t6040_usb2_resume(&phy_dev));
            } else if (pass == 2) {
                /* A new link fails to leave after the glue suspended. */
                plug_monitor(true, false);
                assert(!dwc3_apple_suspend(&glue_dev));
                assert(t6040_usb2_suspend(&phy_dev) == -EBUSY && !hw.core_reset);
            }
            /* Pass 1 aborts after xHCI suspended but before glue suspend. */
            resume = dwc3_apple_restart_resume(&A);
            if (resume != !refused) {
                printf("# pass %d wake %d: restart %d, expected %d\n", pass, i, resume, !refused);
                failed = true;
            }
            if (resume >= 0)
                assert(!dwc3_apple_post_host_resume(&A.dwc));
            if (resume > 0)
                usb_reset_resume();
        }
        scoped_guard(mutex, &A.lock) {
            assert(!dwc3_apple_sleep_kept(&A, &kept));
            dwc3_apple_sleep_finish(&A, kept);
        }
        if (!kept || lost || usb2_lost || resets != (pass ? 1U : 2U) ||
            A.dwc.xhci != &xhci || T.sleep_armed || T.sleep_down || hw.guid != original)
            failed = true;
    }
    result(19, "a refused dark re-entry cannot replay the previous controller reset");
    /* A successful first pass is no evidence about the next one. */
    for (int fault = 0; fault < 3; fault++) {
        bool kept = false;

        plug_hub(true);
        A.sleep_deep = true;
        assert(!dwc3_apple_sleep_prepare_work(&A));
        assert(!dwc3_apple_suspend(&glue_dev));
        assert(!t6040_usb2_suspend(&phy_dev));
        assert(!t6040_usb2_resume(&phy_dev));
        assert(dwc3_apple_restart_resume(&A) == 1);
        assert(!dwc3_apple_post_host_resume(&A.dwc));
        usb_reset_resume();
        if (fault == 0) {
            /* Re-entry aborted before glue suspend, but the marker was lost. */
            hw.guid = 0;
            if (dwc3_apple_restart_resume(&A) != -EIO)
                failed = true;
        } else {
            assert(!dwc3_apple_suspend(&glue_dev));
            assert(!t6040_usb2_suspend(&phy_dev));
            assert(!t6040_usb2_resume(&phy_dev));
            /* Either USB2 cannot come back or the xHCI resume never runs. */
            if (fault == 1) {
                T.shutdown_failed = true;
                if (dwc3_apple_restart_resume(&A) != -EIO)
                    failed = true;
                T.shutdown_failed = false;
            }
        }
        scoped_guard(mutex, &A.lock) {
            assert(!dwc3_apple_sleep_kept(&A, &kept));
            dwc3_apple_sleep_finish(&A, kept);
        }
        if (kept || lost != 1 || resets != 1 || T.sleep_armed ||
            T.sleep_no_keep != (fault == 1)) {
            printf("# second wake fault %d: kept %d, teardowns %u\n", fault, kept, lost);
            failed = true;
        }
    }
    result(20, "a failed second wake cannot inherit the first wake's success");
    /* A parked USB4 tunnel can restart the host even on a refused sleep. */
    router_present = true;
    for (int opened = 0; opened < 3; opened++) {
        plug_hub(false);
        A.hw = &ss;
        A.role_sw = &sw;
        A.usb2_phy = &native;
        if (dwc3_apple_vetoes_deep(&glue_dev))
            failed = true;
        if (opened == 1)
            block_disk.openers = 1;
        if (opened == 2)
            other_disk.openers = 1;
        A.sleep_deep = true;
        tunnel_requests = 0;
        int ret = dwc3_apple_sleep_prepare_work(&A);
        if (ret != (opened ? -EBUSY : 0) || tunnel_requests != !opened ||
            A.sleep_stopped || lost || A.dwc.xhci != &xhci) {
            printf("# tunnel: open %d, prepare %d, requests %u\n", opened, ret, tunnel_requests);
            failed = true;
        }
        if (opened) {
            if (!dwc3_apple_vetoes_deep(&glue_dev))
                failed = true;
            else
                check("tunnel retry", mac_sleep(false), LIGHT, 0);
        }
    }
    result(21, "a late disk opener blocks a USB4 tunnel request before the PHY takes it");
    /* A role request during the first suspend must survive a dark rearm. */
    for (int role = USB_ROLE_NONE; role <= USB_ROLE_DEVICE; role++) {
        for (int refuse = 0; refuse < 2; refuse++) {
            plug_hub(false);
            A.hw = &ss;
            A.usb2_phy = &native;
            A.role_sw = &sw;
            A.sleep_deep = true;
            tunnel_reads = restarts = tunnel_requests = 0;
            refuse_keep = false;
            if (dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel ||
                A.sleep_tunnel_role != USB_ROLE_HOST) {
                failed = true;
                continue;
            }
            /* Model dwc3_usb_role_switch_set while sleep_tunnel is set. */
            A.sleep_tunnel_role = role;
            tunnel_result = APPLE_T6050_CIO_USB_LOST;
            dark = true;
            refuse_keep = refuse;
            if (dwc3_apple_tunnel_resume(&A) != 1 ||
                dwc3_apple_post_host_resume(&A.dwc) || tunnel_requests != 2 ||
                A.sleep_tunnel_role != role || A.sleep_tunnel_taken != refuse)
                failed = true;
            dark = false;
            tunnel_result = APPLE_T6050_CIO_USB_KEPT;
            if (!refuse && (dwc3_apple_tunnel_resume(&A) ||
                            dwc3_apple_post_host_resume(&A.dwc)))
                failed = true;
            scoped_guard(mutex, &A.lock)
                dwc3_apple_tunnel_done(&A);
            if (A.sleep_tunnel || restarts != (role != USB_ROLE_HOST) ||
                tunnel_reads != 2 - refuse)
                failed = true;
        }
    }
    result(22, "a dark router wake preserves the requested USB role");
    /* A userspace open after the worker but before the freezer. */
    for (int scenario = 0; scenario < 10; scenario++) {
        plug_hub(false);
        A.hw = &ss;
        A.usb2_phy = &native;
        A.role_sw = &sw;
        A.sleep_deep = true;
        A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
        refuse_keep = false;
        restarts = tunnel_reads = 0;
        /* Opt in before the worker, or only once the tunnel is kept. */
        t6050_sleep_keep = scenario == 6 || scenario == 7 || scenario == 9;
        if (scenario == 6 || scenario == 7) {
            block_disk.openers = scenario == 6;
            other_disk.openers = scenario == 7;
            tunnel_requests = 0;
            if (!dwc3_apple_vetoes_deep(&glue_dev) ||
                dwc3_apple_sleep_prepare_work(&A) != -EBUSY || tunnel_requests ||
                A.sleep_tunnel || lost || A.dwc.xhci != &xhci)
                failed = true;
            t6050_sleep_keep = false;
            continue;
        }
        if (dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel)
            failed = true;
        block_disk.openers |= scenario == 1 || scenario == 4;
        other_disk.openers |= scenario == 2 || scenario == 8;
        A.lock = scenario == 3;
        t6050_sleep_keep |= scenario == 4 || scenario == 8;
        A.sleep_stop_ret = scenario == 5 ? -EIO : 0;
        bool busy = block_disk.openers || other_disk.openers;
        int want = scenario == 5 ? -EIO : busy || A.lock ? -EBUSY : 0;
        int ret = dwc3_apple_pm_prepare(&glue_dev);
        if (ret != want || A.lock != (scenario == 3) ||
            A.sleep_phase != (want ? DWC3_APPLE_SLEEP_PREPARING : DWC3_APPLE_SLEEP_PREPARED))
            failed = true;
        A.lock = 0;
        t6050_sleep_keep = false;
        /* On abort the router did not park. Finish consumes the PHY token. */
        tunnel_result = !ret && busy ? APPLE_T6050_CIO_USB_PARKED : APPLE_T6050_CIO_USB_KEPT;
        scoped_guard(mutex, &A.lock)
            dwc3_apple_tunnel_done(&A);
        if (restarts) {
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            dwc3_apple_tunnel_work(&A.sleep_tunnel_work);
            printf("# opt-in scenario %d: prepare %d, teardowns %u\n", scenario, ret, lost);
        }
        if (A.sleep_tunnel || tunnel_reads != 1 || restarts || lost || A.dwc.xhci != &xhci)
            failed = true;
    }
    result(23, "a USB4 disk opened before freeze stops device prepare before router park");
    /* A later port request supersedes the one deferred before tunnel keep. */
    for (int first = USB_ROLE_NONE; first <= USB_ROLE_DEVICE; first++) {
        for (int last = USB_ROLE_NONE; last <= USB_ROLE_DEVICE; last++) {
            plug_hub(false);
            A.hw = &ss;
            A.usb2_phy = &native;
            A.role_sw = &sw;
            A.sleep_deep = A.core_active = true;
            A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
            restarts = 0;
            if (dwc3_usb_role_switch_set(&sw, first) || !A.sleep_role_pending ||
                dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel ||
                dwc3_usb_role_switch_get(&sw) != first ||
                dwc3_usb_role_switch_set(&sw, last) ||
                dwc3_usb_role_switch_get(&sw) != last)
                failed = true;
            tunnel_result = APPLE_T6050_CIO_USB_KEPT;
            scoped_guard(mutex, &A.lock) {
                dwc3_apple_tunnel_done(&A);
                if (dwc3_apple_sleep_role(&A))
                    failed = true;
            }
            if (lost || A.sleep_role_pending || A.sleep_tunnel_role != last ||
                restarts != (last != USB_ROLE_HOST))
                failed = true;
        }
    }
    result(24, "the latest USB4 role supersedes a request before tunnel keep");
    /* Run the queued worker too: a device request needs the gadget, not just host exit. */
    for (int outcome = APPLE_T6050_CIO_USB_KEPT; outcome <= DWC3_APPLE_TUNNEL_REINIT; outcome++) {
        if (outcome == APPLE_T6050_CIO_USB_LOST)
            continue; /* A lost core has a separate reset path. */
        for (int role = USB_ROLE_NONE; role <= USB_ROLE_DEVICE; role++) {
            plug_hub(false);
            A.hw = &ss;
            A.usb2_phy = &native;
            A.role_sw = &sw;
            A.sleep_deep = A.core_active = true;
            A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
            restarts = 0;
            if (dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel ||
                dwc3_usb_role_switch_set(&sw, role)) {
                failed = true;
                continue;
            }
            /* REINIT is a glue result, never a PHY reply. */
            tunnel_result = outcome == DWC3_APPLE_TUNNEL_REINIT ?
                            APPLE_T6050_CIO_USB_LOST : outcome;
            if (dwc3_apple_tunnel_resume(&A) != (outcome == DWC3_APPLE_TUNNEL_REINIT) ||
                dwc3_apple_post_host_resume(&A.dwc))
                failed = true;
            scoped_guard(mutex, &A.lock)
                dwc3_apple_tunnel_done(&A);
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            if (restarts)
                dwc3_apple_tunnel_work(&A.sleep_tunnel_work);
            if (dwc3_usb_role_switch_get(&sw) != role ||
                !!A.dwc.xhci != (role == USB_ROLE_HOST))
                failed = true;
        }
    }
    result(25, "the USB4 worker restores the requested host, device or disconnected state");
    /* The role switch can run after finish unlocks and before the worker takes the lock. */
    for (int outcome = APPLE_T6050_CIO_USB_KEPT; outcome <= DWC3_APPLE_TUNNEL_REINIT; outcome++) {
        if (outcome == APPLE_T6050_CIO_USB_LOST)
            continue;
        for (int first = USB_ROLE_NONE; first <= USB_ROLE_DEVICE; first++) {
            if (first == USB_ROLE_HOST)
                continue;
            plug_hub(false);
            A.hw = &ss;
            A.usb2_phy = &native;
            A.role_sw = &sw;
            A.sleep_deep = A.core_active = true;
            A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
            restarts = 0;
            if (dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel ||
                dwc3_usb_role_switch_set(&sw, first)) {
                failed = true;
                continue;
            }
            /* REINIT is a glue result, never a PHY reply. */
            tunnel_result = outcome == DWC3_APPLE_TUNNEL_REINIT ?
                            APPLE_T6050_CIO_USB_LOST : outcome;
            if (dwc3_apple_tunnel_resume(&A) != (outcome == DWC3_APPLE_TUNNEL_REINIT) ||
                dwc3_apple_post_host_resume(&A.dwc))
                failed = true;
            scoped_guard(mutex, &A.lock)
                dwc3_apple_tunnel_done(&A);
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            if (restarts != 1 || dwc3_usb_role_switch_get(&sw) != first)
                failed = true;
            if (dwc3_usb_role_switch_set(&sw, USB_ROLE_HOST))
                failed = true;
            dwc3_apple_tunnel_work(&A.sleep_tunnel_work);
            if (A.sleep_tunnel_pending || dwc3_usb_role_switch_get(&sw) != USB_ROLE_HOST ||
                A.dwc.xhci != &xhci ||
                lost != (outcome == APPLE_T6050_CIO_USB_PARKED))
                failed = true;
        }
    }
    result(26, "a host request before tunnel work keeps a live host and restarts a parked one");
    /* No second request: only the tunnel worker may stop xHCI on a lost core. */
    for (int role = USB_ROLE_NONE; role <= USB_ROLE_DEVICE; role++) {
        plug_hub(false);
        A.hw = &ss;
        A.usb2_phy = &native;
        A.role_sw = &sw;
        A.sleep_deep = A.core_active = true;
        A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
        restarts = 0;
        if (dwc3_usb_role_switch_set(&sw, role) || !A.sleep_role_pending ||
            dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel)
            failed = true;
        tunnel_result = APPLE_T6050_CIO_USB_LOST;
        scoped_guard(mutex, &A.lock) {
            dwc3_apple_tunnel_done(&A);
            if (dwc3_apple_sleep_role(&A))
                failed = true;
        }
        if (lost || A.dwc.xhci != &xhci || A.sleep_role_pending ||
            dwc3_apple_pre_host_suspend(&A.dwc) != -EBUSY ||
            restarts != 1 || !A.sleep_tunnel_pending || A.sleep_tunnel_role != role)
            failed = true;
    }
    result(27, "a role accepted before tunnel keep waits for lost-core recovery");
    /* xhci_plat_resume_common skips post-resume if xhci_resume fails. */
    router_present = false;
    for (int pass = 0; pass < 3; pass++) {
        bool kept = false;

        plug_hub(true);
        A.sleep_deep = true;
        assert(!dwc3_apple_sleep_prepare_work(&A));
        if (pass) {
            assert(!dwc3_apple_suspend(&glue_dev));
            assert(!t6040_usb2_suspend(&phy_dev));
            assert(!t6040_usb2_resume(&phy_dev));
            assert(dwc3_apple_restart_resume(&A) == 1);
            assert(!dwc3_apple_post_host_resume(&A.dwc));
            usb_reset_resume();
        }
        /* Pass 2 aborts a dark re-entry after xHCI but before glue suspend. */
        if (pass != 2) {
            assert(!dwc3_apple_suspend(&glue_dev));
            assert(!t6040_usb2_suspend(&phy_dev));
            assert(!t6040_usb2_resume(&phy_dev));
        }
        if (dwc3_apple_restart_resume(&A) != (pass != 2))
            failed = true;
        if (hw.guid != DWC3_APPLE_SLEEP_GUID)
            failed = true;
        /* A dark wake attempts device prepare again before finish runs. */
        A.sleep_phase = DWC3_APPLE_SLEEP_PREPARED;
        if (dwc3_apple_pre_host_suspend(&A.dwc) != -EBUSY ||
            dwc3_apple_pm_prepare(&glue_dev) != -EBUSY) {
            printf("# failed re-entry T6040 pass %d\n", pass);
            failed = true;
        }
        scoped_guard(mutex, &A.lock) {
            assert(!dwc3_apple_sleep_kept(&A, &kept));
            dwc3_apple_sleep_finish(&A, kept);
        }
        if (kept || lost != 1 || resets != !!pass || !A.dwc.xhci ||
            A.sleep_xhci_pending || T.sleep_armed || T.sleep_no_keep) {
            printf("# xHCI failure %d: kept %d, teardowns %u\n", pass, kept, lost);
            failed = true;
        }
    }
    result(28, "a valid core marker cannot mask a failed xHCI resume");
    /* An idle disk may open or a SuperSpeed device arrive after the check. */
    for (int back = 0; back <= 1; back++) {
        for (int opened = 0; opened <= 2; opened++) {
            plug_hub(false);
            A.role_sw = &sw;
            A.core_active = A.ss_retry = true;
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            if (!back) {
                usb3_root.children[1] = NULL;
                usb3_root.dev.child = NULL;
                usb2_hub.dev.child = &disk.dev;
            }
            block_disk.openers = opened;
            replugs = puts_usb2 = warnings = 0;
            dwc3_apple_hub_check(&A.hub_check);
            dwc3_apple_hub_check(&A.hub_check);
            if (replugs || lost || puts_usb2 != 1 || warnings != !back ||
                A.ss_retry || A.lock || A.dwc.xhci != &xhci) {
                printf("# SS back %d, openers %d: %d replug requests, %d warnings\n",
                       back, opened, replugs, warnings);
                failed = true;
            }
        }
    }
    result(29, "a missing SuperSpeed device is reported once without requesting a replug");
    /* The reset sticks through finish and the first later recovery attempt. */
    plug_hub(true);
    A.sleep_deep = true;
    assert(!dwc3_apple_sleep_prepare_work(&A));
    assert(!dwc3_apple_suspend(&glue_dev));
    assert(!t6040_usb2_suspend(&phy_dev));
    assert(!t6040_usb2_resume(&phy_dev));
    hold_reset = true;
    assert(dwc3_apple_restart_resume(&A) == -ENODEV);
    scoped_guard(mutex, &A.lock) {
        bool kept = false;

        assert(dwc3_apple_sleep_kept(&A, &kept) == -ENODEV);
        dwc3_apple_sleep_finish(&A, kept);
        if (kept || T.sleep_armed || A.sleep_restart ||
            dwc3_apple_pre_host_suspend(&A.dwc) != -EBUSY ||
            dwc3_apple_recover(&A) != -ENODEV || !A.sleep_dead || !hw.core_reset || lost)
            failed = true;
        hold_reset = false;
        if (dwc3_apple_recover(&A) || A.sleep_dead || dwc3_apple_pre_host_suspend(&A.dwc) ||
            T.sleep_reset || hw.core_reset || lost != 1 || A.dwc.xhci != &xhci)
            failed = true;
    }
    result(30, "a late reset release still uses the T6040 PHY after sleep finish");
    plug_hub(false);
    A.usb2_phy = &generic_phy;
    A.sleep_dead = true;
    scoped_guard(mutex, &A.lock) {
        if (dwc3_apple_recover(&A) || A.sleep_dead || lost != 1 || A.dwc.xhci != &xhci)
            failed = true;
    }
    result(31, "a non-T6040 PHY still gets its own recovery");
    /* A failed xHCI restore and fallback leave post_host_resume uncalled. */
    router_present = true;
    for (int pass = 0; pass < 5; pass++) {
        for (int change = 0; change < 2; change++) {
            plug_hub(false);
            A.hw = &ss;
            A.usb2_phy = &native;
            A.role_sw = &sw;
            A.sleep_deep = A.core_active = true;
            A.sleep_phase = DWC3_APPLE_SLEEP_PREPARING;
            restarts = tunnel_reads = 0;
            refuse_keep = false;
            if (dwc3_apple_sleep_prepare_work(&A) || !A.sleep_tunnel) {
                failed = true;
                continue;
            }
            if (change && dwc3_usb_role_switch_set(&sw, USB_ROLE_DEVICE))
                failed = true;
            /* The dark rearm can succeed or be refused before xHCI fails. */
            tunnel_result = pass ? APPLE_T6050_CIO_USB_LOST : APPLE_T6050_CIO_USB_KEPT;
            dark = pass >= 2;
            refuse_keep = pass == 3;
            if (dwc3_apple_tunnel_resume(&A) != !!pass)
                failed = true;
            dark = refuse_keep = false;
            /* If the rearmed PHY lost the core, even teardown needs a reset release. */
            tunnel_result = pass == 4 ? APPLE_T6050_CIO_USB_LOST : APPLE_T6050_CIO_USB_KEPT;
            tunnel_reset_error = pass == 4 ? -EIO : 0;
            scoped_guard(mutex, &A.lock)
                dwc3_apple_tunnel_done(&A);
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            if (change && dwc3_usb_role_switch_set(&sw, USB_ROLE_HOST))
                failed = true;
            if (dwc3_apple_pre_host_suspend(&A.dwc) != -EBUSY)
                failed = true;
            if (restarts)
                dwc3_apple_tunnel_work(&A.sleep_tunnel_work);
            tunnel_reset_error = 0;
            if (restarts != 1 || lost != (pass != 4) || A.sleep_dead != (pass == 4) ||
                A.dwc.xhci != &xhci || A.sleep_tunnel_pending ||
                dwc3_apple_pre_host_suspend(&A.dwc) != (pass == 4 ? -EBUSY : 0) ||
                tunnel_reads != 1 + (pass == 2 || pass == 4)) {
                printf("# USB4 pass %d role change %d queued %u stops %u\n",
                       pass, change, restarts, lost);
                failed = true;
            }
        }
    }
    router_present = false;
    result(32, "a failed USB4 xHCI resume needs a restart even after a late HOST request");
    /* T6050 can re-enter sleep without a new prepare or another glue suspend. */
    for (int pass = 0; pass < 10; pass++) {
        bool reset = pass >= 2 && pass <= 8;
        bool success = pass == 1 || pass == 2 || pass == 4 || pass == 9;
        bool kept = false;

        plug_hub(false);
        A.hw = &ss;
        A.usb2_phy = &native;
        A.sleep_deep = A.sleep_in_place = A.sleep_restart = A.sleep_t6050 = true;
        A.sleep_guid = 0x1234;
        hw.guid = DWC3_APPLE_SLEEP_GUID;
        routes = pulses = 0;
        route_error = pass == 6 ? -EIO : 0;
        port_error = pass == 7 ? -EIO : 0;
        native_result = reset ? APPLE_ATCPHY_SLEEP_RESET : 0;
        /* Pass 9 aborts before xHCI. In 0 and 5 the post callback never runs. */
        if (pass != 9 && dwc3_apple_restart_resume(&A) != reset)
            failed = true;
        if (pass != 9 && pass != 0 && pass != 5 &&
            dwc3_apple_post_host_resume(&A.dwc) != (route_error ?: port_error))
            failed = true;
        if (pass == 3 || pass == 4) {
            if (dwc3_apple_restart_resume(&A))
                failed = true;
            if (pass == 4 && dwc3_apple_post_host_resume(&A.dwc))
                failed = true;
        }
        A.sleep_phase = DWC3_APPLE_SLEEP_PREPARED;
        if (dwc3_apple_pre_host_suspend(&A.dwc) != (success || pass == 8 ? 0 : -EBUSY) ||
            dwc3_apple_pm_prepare(&glue_dev) != (success || pass == 8 ? 0 : -EBUSY)) {
            printf("# failed re-entry T6050 pass %d\n", pass);
            failed = true;
        }
        if (pass == 8)
            hw.guid = 0;
        scoped_guard(mutex, &A.lock) {
            if (dwc3_apple_sleep_kept(&A, &kept))
                failed = true;
            dwc3_apple_sleep_finish(&A, kept);
        }
        if (kept != success || lost != !success || A.sleep_xhci_pending ||
            A.sleep_t6050_post_resume || A.dwc.xhci != &xhci || (kept && hw.guid != 0x1234) ||
            routes != (reset && pass != 5) || pulses != (routes && !route_error)) {
            printf("# native pass %d kept %d stops %u\n", pass, kept, lost);
            failed = true;
        }
    }
    result(33, "native T6050 retention requires the latest marker and completed host resume");
    /* A missing fixed USB2 hub says nothing about disks on the other root. */
    for (int present = 0; present < 2; present++) {
        for (int opened = 0; opened <= 2; opened++) {
            plug_hub(false);
            A.fixed_hub = A.core_active = true;
            A.hub_port = 1;
            A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
            block_disk.openers = opened;
            warnings = replugs = 0;
            if (!present) {
                usb2_root.children[1] = NULL;
                usb2_root.dev.child = NULL;
            }
            dwc3_apple_hub_check(&A.hub_check);
            if (lost || replugs || warnings != !present || A.dwc.xhci != &xhci ||
                A.lock || usb2_root.dev.locked || xhci.dev.locked) {
                printf("# USB2 hub %d SS openers %d stops %u\n", present, opened, lost);
                failed = true;
            }
        }
    }
    result(34, "a missing fixed USB2 hub is reported without restarting either bus");
    plug_hub(true);
    A.hw = &ss;
    A.usb2_phy = &native;
    A.sleep_deep = A.sleep_in_place = A.sleep_restart = A.sleep_t6050 = true;
    if (dwc3_apple_suspend(&glue_dev) != -EIO || !hw.core_reset || lost)
        failed = true;
    result(35, "a failed T6050 sleep can leave the host in reset");
    /* Reset release succeeds but the following host start fails. */
    for (int wake = 0; wake < 2; wake++) {
        plug_hub(false);
        A.sleep_phase = DWC3_APPLE_SLEEP_PREPARED;
        A.dev->wakeup = wake;
        A.sleep_dead = T.sleep_reset = hw.core_reset = true;
        fail_start = true;
        scoped_guard(mutex, &A.lock) {
            if (dwc3_apple_recover(&A) != -EIO)
                failed = true;
        }
        fail_start = false;
        if (!A.sleep_stopped || A.sleep_dead || A.dwc.xhci)
            failed = true;
        live_start = true;
        A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
        if (dwc3_usb_role_switch_get(&sw) != USB_ROLE_HOST ||
            dwc3_usb_role_switch_set(&sw, USB_ROLE_HOST) || A.sleep_stopped ||
            A.dwc.xhci != &xhci || A.dev->wakeup != wake || A.lock)
            failed = true;
        live_start = false;
        if (dwc3_usb_role_switch_set(&sw, USB_ROLE_NONE) || A.dwc.xhci ||
            dwc3_usb_role_switch_get(&sw) != USB_ROLE_NONE || A.sleep_stopped || A.lock)
            failed = true;
    }
    result(36, "a live host request retries a failed start without another sleep");
    /* The port controller checks the current role before sending an unplug. */
    plug_hub(false);
    A.sleep_phase = DWC3_APPLE_SLEEP_PREPARED;
    assert(!dwc3_usb_role_switch_set(&sw, USB_ROLE_NONE));
    assert(dwc3_usb_role_switch_get(&sw) == USB_ROLE_NONE);
    A.sleep_dead = T.sleep_reset = hw.core_reset = true;
    A.sleep_phase = DWC3_APPLE_SLEEP_IDLE;
    if (dwc3_usb_role_switch_get(&sw) != USB_ROLE_HOST ||
        dwc3_usb_role_switch_set(&sw, USB_ROLE_NONE) || A.dwc.xhci ||
        A.sleep_dead || A.sleep_role_pending || lost != 1 || A.lock)
        failed = true;
    result(37, "a deferred unplug cannot hide the old host after a failed wake");
    /* A fixed hub keeps its parent in syscore. Only the child sees re-entry. */
    for (int dark = 0; dark < 2; dark++) {
        for (int pass = 0; pass < 8; pass++) {
            bool kept = false, success = pass < 3;
            bool missing = pass == 1 || pass == 2 || pass == 4 || pass == 5;
            bool incomplete = pass == 3 || pass == 4 || pass == 5 || pass == 6;

            plug_hub(true);
            A.fixed_hub = A.sleep_deep = A.sleep_in_place = true;
            A.sleep_guid = 0x1234;
            fixed_inits = fixed_finishes = 0;
            fixed_error = fixed_result = 0;
            if (dark) {
                hw.guid = 0;
                assert(!dwc3_apple_pre_host_resume(&A.dwc));
                assert(!dwc3_apple_post_host_resume(&A.dwc));
                assert(!dwc3_apple_pre_host_suspend(&A.dwc));
            }
            /* Intact, reinitialized, power lost, or a failure on this wake. */
            hw.guid = missing ? 0 : DWC3_APPLE_SLEEP_GUID;
            fixed_result = pass == 2 ? APPLE_ATCPHY_SLEEP_POWER_LOST :
                           pass == 6 ? -EIO : pass == 0 ? -EBUSY : 0;
            fixed_error = pass == 5 ? -EIO : 0;
            if (dwc3_apple_pre_host_resume(&A.dwc) !=
                (pass == 5 || pass == 6 ? -EIO : pass == 2))
                failed = true;
            /* No post callback on either core or xHCI failure. */
            if (!incomplete && dwc3_apple_post_host_resume(&A.dwc))
                failed = true;
            if (dwc3_apple_pre_host_suspend(&A.dwc) != (incomplete ? -EBUSY : 0))
                failed = true;
            if (pass == 7)
                hw.guid = 0;
            scoped_guard(mutex, &A.lock) {
                if (dwc3_apple_sleep_kept(&A, &kept))
                    failed = true;
                dwc3_apple_sleep_finish(&A, kept);
            }
            if (kept != success || lost != !success || fixed_inits != dark + missing ||
                fixed_finishes != 1 || fixed_kept != success || A.sleep_xhci_pending ||
                (success && hw.guid != A.sleep_guid)) {
                printf("# fixed hub dark %d pass %d kept %d stops %u\n", dark, pass, kept, lost);
                failed = true;
            }
        }
    }
    result(38, "a fixed hub needs the latest marker and successful xHCI resume");
    return any_failed;
}
'''


def run(directory, name, program, expected=None):
    path = directory / (name + ".c")
    binary = directory / name
    path.write_text(program)
    subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-Wno-unused-function",
                    "-Wno-unused-variable", str(path), "-o", str(binary)], check=True)
    result = subprocess.run([str(binary)], capture_output=True, text=True)
    if expected:
        # The defect must show where it is expected, not break the program elsewhere.
        assert result.returncode and expected in result.stdout + result.stderr, \
            name + " negative control passed\n" + result.stdout + result.stderr
        print("# " + name + ": rejected as expected")
        return 0
    sys.stdout.write(result.stdout)
    sys.stderr.write(result.stderr)
    return result.returncode


def main():
    root = Path(__file__).resolve().parents[5]
    if not (root / "drivers/phy/apple/t6040-usb2.c").exists():
        print("# SKIP: requires matching kernel source tree")
        return 4
    phy = (root / "drivers/phy/apple/t6040-usb2.c").read_text()
    glue = (root / "drivers/usb/dwc3/dwc3-apple.c").read_text()
    states = (root / "drivers/usb/dwc3/dwc3-apple-state.h").read_text()
    dcp = (root / "drivers/gpu/drm/apple/dcp.c").read_text()
    fabric = (root / "drivers/gpu/drm/apple/dcp-fabric.c").read_text()
    hub = (root / "drivers/usb/core/hub.c").read_text()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))

    program = PREAMBLE + PHY_MOCKS + functions(phy, [
        "t6040_sleep_back_done", "t6040_usb3_reclaim_locked", "t6040_dp_power_on", "t6040_dp_power_off",
        "t6040_from_usb2_phy", "t6040_can_sleep_in_place", "apple_t6040_atcphy_can_sleep_in_place",
        "apple_t6040_atcphy_sleep_prepare", "apple_t6040_atcphy_sleep_enter",
        "t6040_sleep_release_locked", "apple_t6040_atcphy_sleep_result", "t6040_sleep_wake_usb3",
        "apple_t6040_atcphy_sleep_power_up", "apple_t6040_atcphy_sleep_recover",
        "t6040_sleep_keep_failed", "apple_t6040_atcphy_sleep_finish", "t6040_usb2_suspend",
        "t6040_usb2_resume",
    ], ["__t6040_can_sleep_in_place", "t6040_sleep_enter_locked",
        "apple_t6040_atcphy_dp_leaves", "t6040_sleep_enter_after_dp"])
    default = re.search(r"^static bool t6050_sleep_keep[^;]*;", glue, re.M)
    assert default
    program += default.group() + "\n"
    ch9 = (root / "include/uapi/linux/usb/ch9.h").read_text()
    program += "typedef u8 __u8;\n"
    for kind in ("device", "config", "bos"):
        start = ch9.index("struct usb_" + kind + "_descriptor {")
        program += ch9[start:ch9.index(";", ch9.index("}", start)) + 1] + "\n"
    program += block(states, "enum dwc3_apple_state {") + USB_MOCKS + GLUE_MOCKS
    program += functions(states, ["dwc3_apple_state_for_role"])
    program += functions(glue, [
        "dwc3_apple_phy_sleep_recover", "dwc3_apple_role_set", "dwc3_apple_role_get",
        "dwc3_usb_role_switch_set", "dwc3_apple_role_locked", "dwc3_usb_role_switch_get",
        "dwc3_apple_sleep_role",
        "dwc3_apple_tunnel_keep", "dwc3_apple_tunnel_resume",
        "dwc3_apple_tunnel_host_live", "dwc3_apple_tunnel_done",
        "dwc3_apple_tunnel_work",
        "dwc3_apple_t6050_can_keep", "dwc3_apple_t6050_prepare",
        "dwc3_apple_host_has_devices", "dwc3_apple_disk_in_use",
        "dwc3_apple_restart_result", "dwc3_apple_restart_resume",
        "dwc3_apple_pre_host_suspend", "dwc3_apple_pre_host_resume",
        "dwc3_apple_post_host_resume", "dwc3_apple_sleep_stop",
        "dwc3_apple_sleep_take_role", "dwc3_apple_sleep_start", "dwc3_apple_recover",
        "dwc3_apple_sleep_kept",
        "dwc3_apple_restart_begin", "dwc3_apple_sleep_finish", "dwc3_apple_vetoes_deep",
        "dwc3_apple_sleep_prepare_work", "dwc3_apple_pm_prepare", "dwc3_apple_suspend",
    ])
    program += functions(glue, ["dwc3_apple_ss_check"])
    program += functions(glue, ["dwc3_apple_hub_present", "dwc3_apple_hub_check"])
    program += DISPLAY_MOCKS
    program += functions(fabric, ["dcp_typec_route_phy_on", "dcp_typec_route_phy_off",
                                  "dcp_typec_phy_release"],
                         ["dcp_typec_phy_leaves", "dcp_typec_phy_tell_leaves"])
    program += functions(dcp, ["dcp_ext_link_down"])
    program += "".join(
        re.findall(r"^#define USB_VENDOR_REALTEK\w*\s+0x[0-9a-f]{4}\n", hub, re.M))
    program += functions(hub, ["descriptors_changed"],
                         ["usb_vendor_is_realtek_hub", "usb_device_descriptor_changed"])
    program += TESTS

    mutants = {
        "swallow-live-role": ("if (appledwc->sleep_stopped)\n\t\tappledwc->sleep_state = dwc3_apple_state_for_role(role);",
                              "if (appledwc->sleep_stopped) return 0;", "not ok 36 "),
        "stale-unplug": ("sleep_active && appledwc->sleep_role_pending ?",
                         "(void)sleep_active, appledwc->sleep_role_pending ?", "not ok 37 "),
        "drop-early-role": ("appledwc->sleep_tunnel_role = dwc3_apple_role_locked(appledwc);",
                            "appledwc->sleep_tunnel_role = USB_ROLE_HOST;", "not ok 27 "),
        "forget-queued-role": ("appledwc->sleep_tunnel_pending = true;", "", "not ok 26 "),
        "stale-queued-role": ("if (appledwc->sleep_tunnel || appledwc->sleep_tunnel_pending)",
                              "if (appledwc->sleep_tunnel)", "not ok 26 "),
        "worker-still-pending": ("appledwc->sleep_tunnel_pending = false;", "", "not ok 26 "),
        "drop-tunnel-device": ("if (appledwc->sleep_tunnel_role != USB_ROLE_NONE)",
                               "if (appledwc->sleep_tunnel_role == USB_ROLE_HOST)", "not ok 25 "),
        "stale-admission-role": ("appledwc->sleep_role_pending = false;\n\t\tappledwc->sleep_tunnel_role = role;",
                                 "appledwc->sleep_tunnel_role = role;", "not ok 24 "),
        "hide-tunnel-role": ("return appledwc->sleep_tunnel_role;", "return USB_ROLE_HOST;",
                             "not ok 24 "),
        "leave-wakeup-off": ("device_set_wakeup_enable(&xhci->dev, true);",
                             "device_set_wakeup_enable(&xhci->dev, false);", "not ok 16 "),
        "forget-wakeup-state": ("xhci && appledwc->sleep_xhci_wakeup)",
                                "xhci)", "not ok 16 "),
        "forget-original-guid": ("appledwc->sleep_guid = dwc3_readl(&appledwc->dwc, DWC3_GUID);",
                                 "appledwc->sleep_guid = 0;", "not ok 16 "),
        "native-opt-in-default": (default.group(), "static bool t6050_sleep_keep = true;",
                                  "not ok 14 "),
        "native-never-asks": ("return dwc3_apple_t6050_can_keep(appledwc) &&",
                              "return false &&", "not ok 14 "),
        "native-ignores-refusal": ("!dwc3_apple_t6050_sleep(appledwc, APPLE_T6050_USB_SLEEP_PREPARE)",
                                   "true", "not ok 14 "),
        "skip-descendants": ("return device_for_each_child(dev, NULL, dwc3_apple_disk_in_use);",
                             "return 0;", "not ok 13 "),
        "ignore-multiple-openers": ("disk_openers(dev_to_disk(dev)))",
                                    "disk_openers(dev_to_disk(dev)) == 1)", "not ok 13 "),
        "closed-disk-vetoes": ("disk_openers(dev_to_disk(dev)))",
                               "disk_openers(dev_to_disk(dev)) >= 0)", "not ok 13 "),
        "skip-shared-root": ("{ hcd, hcd->shared_hcd }", "{ hcd }", "not ok 11 "),
        "skip-primary-root": ("{ hcd, hcd->shared_hcd }", "{ hcd->shared_hcd }", "not ok 11 "),
        "ignore-stop-option": ("!READ_ONCE(s2idle_stop)", "false", "not ok 12 "),
        "unknown-host-empty": ("bool attached = true;", "bool attached = false;", "not ok 12 "),
        "empty-host-kept": ("attached = false;", "attached = true;", "not ok 12 "),
        "lost-tunnel-role": ("if (!appledwc->sleep_tunnel)\n\t\tappledwc->sleep_tunnel_role = USB_ROLE_HOST;",
                             "appledwc->sleep_tunnel_role = USB_ROLE_HOST;", "not ok 22 "),
        "post-freeze-unchecked": ("if (READ_ONCE(appledwc->sleep_tunnel)) {\n\t\tbool busy;",
                                  "if (false) {\n\t\tbool busy;", "not ok 23 "),
        "touch-reset-core": ('dev_err(dev, "PHY did not take the host through the sleep:',
                             'dwc3_enable_susphy(dwc, true); dev_err(dev, "PHY did not take the host through the sleep:',
                             "!hw.core_reset"),
        "reenter-failed-host": ("if (READ_ONCE(appledwc->sleep_phase) == DWC3_APPLE_SLEEP_PREPARED &&",
                                "if (false &&", "not ok 28 "),
        "native-exempts-tunnel": ("if (READ_ONCE(appledwc->sleep_tunnel)) {\n\t\tbool busy;",
                                  "if (READ_ONCE(appledwc->sleep_tunnel) && "
                                  "!dwc3_apple_t6050_can_keep(appledwc)) {\n\t\tbool busy;",
                                  "not ok 23 "),
        "native-on-tunnel": ("!dwc3_apple_t6050_sleep(appledwc, APPLE_T6050_USB_SLEEP_CHECK)",
                             "true", "not ok 23 "),
        "late-tunnel-unchecked": ("if (appledwc->dwc.xhci &&\n\t\t\t    dwc3_apple_disk_in_use(",
                                  "if (false && dwc3_apple_disk_in_use(", "not ok 21 "),
        "late-disk-unchecked": ("if (appledwc->state == DWC3_APPLE_HOST && appledwc->dwc.xhci &&",
                                "if (false &&", "not ok 10 "),
        # The veto asks whether the PHY could go down now, with the monitor still on.
        "veto-asks-too-early": ("\treturn __t6040_can_sleep_in_place(tphy, true);\n}\n",
                                "\treturn __t6040_can_sleep_in_place(tphy, false);\n}\n",
                                "not ok 1 "),
        "hub-id-is-another-hub": ("\t\tsame.idVendor = new->idVendor;", "\t\t;", "not ok 1 "),
        "restart-fixed-hub": ("|| dwc3_apple_hub_present(appledwc))\n\t\treturn;",
                              "|| dwc3_apple_hub_present(appledwc))\n\t\treturn;\n\tdwc3_apple_exit(appledwc);",
                              "not ok 34 "),
        "replug-missing-ss": ("ltssm = dwc3_readl(&appledwc->dwc, DWC3_GDBGLTSSM);\n\t}",
                              "ltssm = dwc3_readl(&appledwc->dwc, DWC3_GDBGLTSSM);\n\t}\n"
                              "\ttipd_port_replug(appledwc->role_sw, 1);", "not ok 29 "),
        "forget-reset-owner": ("ret = apple_t6040_atcphy_sleep_recover(",
                               "if (!appledwc->sleep_restart) ret = -EOPNOTSUPP; "
                               "else ret = apple_t6040_atcphy_sleep_recover(", "not ok 30 "),
        "skip-generic": ("ret = apple_atcphy_sleep_recover(appledwc->usb2_phy);",
                         "ret = -EOPNOTSUPP;", "not ok 31 "),
        "unguarded-lost-tunnel": ("if (appledwc->sleep_tunnel_result == APPLE_T6050_CIO_USB_LOST)\n"
                                  "\t\tWRITE_ONCE(appledwc->sleep_xhci_pending, true);",
                                  "if (false) {}", "not ok 27 "),
        "ignore-tunnel-reset": ("else if (READ_ONCE(appledwc->sleep_xhci_pending))",
                                "if (READ_ONCE(appledwc->sleep_xhci_pending))", "not ok 32 "),
        "failed-tunnel-host": ("appledwc->sleep_tunnel_result = DWC3_APPLE_TUNNEL_XHCI_FAILED;",
                               "appledwc->sleep_tunnel_result = APPLE_T6050_CIO_USB_KEPT;",
                               "not ok 32 "),
        "native-unconfirmed": ("dwc3_writel(dwc, DWC3_GUID, DWC3_APPLE_SLEEP_GUID);\n\t"
                           "WRITE_ONCE(appledwc->sleep_xhci_pending, false);",
                           "dwc3_writel(dwc, DWC3_GUID, DWC3_APPLE_SLEEP_GUID); "
                           "appledwc->sleep_xhci_pending = true;", "not ok 33 "),
        "native-early-success": ("ret = phy_set_mode(appledwc->usb3_phy, PHY_MODE_USB_HOST);",
                                 "appledwc->sleep_xhci_pending = false; ret = "
                                 "phy_set_mode(appledwc->usb3_phy, PHY_MODE_USB_HOST);",
                                 "not ok 33 "),
        "ignore-xhci": (" && !READ_ONCE(appledwc->sleep_xhci_pending)", "", "not ok 28 "),
        "stale-reinit": ("if (ret == -ENODEV)\n\t\treturn dwc3_apple_recover(appledwc);",
                         "if (ret == -ENODEV) return dwc3_apple_recover(appledwc);\n"
                         "if (appledwc->sleep_restart) { *kept = true; return 0; }", "not ok 20 "),
        "restart-unchecked": ("if (READ_ONCE(appledwc->sleep_xhci_pending))\n\t\treturn -EBUSY;",
                              "if (!appledwc->sleep_restart && appledwc->sleep_xhci_pending) "
                              "return -EBUSY;", "not ok 28 "),
        "fixed-hub-unchecked": ("if (READ_ONCE(appledwc->sleep_xhci_pending))\n\t\treturn -EBUSY;",
                                "if (!appledwc->fixed_hub && appledwc->sleep_xhci_pending) "
                                "return -EBUSY;", "not ok 38 "),
        "fixed-hub-no-marker": ("if (!ret)\n\t\t\tdwc3_writel(dwc, DWC3_GUID, DWC3_APPLE_SLEEP_GUID);",
                                "", "not ok 38 "),
        "fixed-hub-early-success": ("WRITE_ONCE(appledwc->sleep_xhci_pending, true);\n"
                                    "\tret = apple_atcphy_sleep_result(appledwc->usb2_phy);",
                                    "ret = apple_atcphy_sleep_result(appledwc->usb2_phy);",
                                    "not ok 38 "),
        "stale-reset": ("tphy->sleep_ret = 0;\n\ttried =", "tried =", "not ok 19 "),
        "no-dark-marker": ("\t\t\t\tdwc3_writel(dwc, DWC3_GUID, DWC3_APPLE_SLEEP_GUID);",
                           "(void)0;", "not ok 19 "),
        "skip-reset": ("usb_reset_resume();\n        else", "(void)0;\n        else", "not ok 18 "),
        "ignore-usb2-config": ("memcmp(buf, udev->rawdescriptors[index], old_length)",
                               "udev->descriptor.idProduct != 0x5423 && "
                               "memcmp(buf, udev->rawdescriptors[index], old_length)", "not ok 18 "),
        "short-device": ("memcmp(&same, new, sizeof(same))",
                         "memcmp(&same, new, sizeof(same) - 1)", "not ok 15 "),
        "accept-short": ("if (length != old_length)", "if (length < 0)", "not ok 17 "),
        "accept-timeout": ("if (length != old_length)",
                           "if (length >= 0 && length != old_length)", "not ok 17 "),
        "accept-no-buffer": ("if (!buf)\n\t\t/* assume the worst */\n\t\treturn 1;",
                             "if (!buf) return 0;", "not ok 17 "),
        "config-header-only": ("memcmp(buf, udev->rawdescriptors[index], old_length)",
                               "memcmp(buf, udev->rawdescriptors[index], 9)", "not ok 15 "),
        "bos-header-only": ("memcmp(udev->bos->desc, old_bos->desc, len)",
                            "memcmp(udev->bos->desc, old_bos->desc, 5)", "not ok 15 "),
        "ignored-bos-content": ("if (memcmp(udev->bos->desc, old_bos->desc, len))",
                                "if (false)", "not ok 9 "),
        "any-device": ("\tif (old->bDeviceClass == USB_CLASS_HUB && ", "\tif (", "not ok 7 "),
        "any-new-vendor": (" &&\n\t    usb_vendor_is_realtek_hub(new->idVendor))", ")", "not ok 8 "),
        "any-old-vendor": (" && usb_vendor_is_realtek_hub(old->idVendor) &&", " &&", "not ok 8 "),
        "phy-stays-up": ("\t\tret = t6040_sleep_enter_after_dp(dev_get_drvdata(dev));", "\t\tret = 0;",
                         "hw.core_reset && !hw.usb2"),
        "hdmi-dcp-leaves": ("dcp_ext_relinks(dcp) && !dcp->hdmi_hpd_irq && ", "dcp_ext_relinks(dcp) && ",
                            "not ok 4 "),
        "refusal-is-an-error": ("\t\t\ttphy->cio_up, why);\n\t\treturn -EBUSY;",
                                "\t\t\ttphy->cio_up, why);\n\t\ttphy->sleep_ret = -EBUSY;\n\t\treturn -EBUSY;",
                                "not ok 5 "),
        "crashed-link-trusted": ("\tif (ret)\n\t\ttphy->dp_leaves = false;\n", "", "not ok 6 "),
        "link-stays-announced": ("\ttphy->dp_up = false;\n\ttphy->dp_leaves = false;\n",
                                 "\ttphy->dp_up = false;\n", "not ok 4 "),
    }
    with tempfile.TemporaryDirectory(prefix="t6040-usb-sleep-") as directory:
        directory = Path(directory)
        ret = run(directory, "t6040-usb-sleep", program)
        if ret:
            return 1
        for name, (old, new, where) in mutants.items():
            assert program.count(old) == 1, name
            run(directory, "negative-" + name, program.replace(old, new), where)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
