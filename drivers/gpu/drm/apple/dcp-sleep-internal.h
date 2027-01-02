/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * The state of the firmware 27 display sleep (dcp-v27-sleep.c) and of a T6030
 * dcpext on the 27.2 image (dcp-t6030-ext272.c), for the two and the KUnit
 * cases in dcp-firmware-test.c.
 */
#ifndef __APPLE_DCP_SLEEP_INTERNAL_H__
#define __APPLE_DCP_SLEEP_INTERNAL_H__

#include <linux/ioport.h>
#include <linux/ktime.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "afk.h"
#include "dcp-internal.h"

struct apple_dart_v27_cycle;
struct apple_dart_v27_lease;
struct apple_rtkit_v27_scope;

/* The endpoints whose sessions the sleep closes and opens again. */
#define DCP_V27_SLEEP_ENDPOINTS	13

enum v27_phase { V27_LIVE, V27_PREPARED, V27_ARMED, V27_STOPPED, V27_FAILED };

struct dcp_v27_sleep {
	struct apple_dcp *dcp;
	struct device *scanout;
	struct apple_rtkit_v27_scope *rx;
	struct apple_dart_v27_lease *firmware, *display;
	enum v27_phase phase;
	unsigned long closed;
	bool workers_disabled, paused, power_off, registered, restore_on, soft_off;
	/* A DCP cycle failed this wake: no more cycles until the next one */
	bool cycle_failed;
	bool display_early;	/* the display DART's lease taken and stopped at the prepare */
	/* External: the wake's two calls are owed; the pipe state the driver tracked before. */
	bool ext_wake, ext_pipe;
	/* External: already stopped and powered off from failed runtime idle wake. */
	bool ext_failed_dark;
	/* External: cleanly powered off by runtime V27 idle gating; stays dark across sleep. */
	bool ext_idle_dark;
	/*
	 * External: a dark wake skipped the wake's replug; the next resume, or the
	 * sleep's end, owes it.
	 */
	bool ext_dark_owed;
	/* External: the queue of the calls that follow an interface's opening. */
	struct workqueue_struct *ext_wq;
	bool ext_wq_owned;
	/* A released display's return is reported on the console. */
	struct delayed_work ext_watch;
	bool ext_watch_ready, ext_torn;
	/* The released display was the fixed HDMI output's: its watch reads that connector. */
	bool ext_hdmi;
	/* External: fixed HDMI HPD IRQ was disabled for this sleep and must be re-enabled. */
	bool ext_hdmi_irq_disabled;
	unsigned int ext_polls;
	ktime_t ext_resumed;
	/* The sleep step's calls, each with its result and time, for one line. */
	char steps[224];
	unsigned int steps_len;
	ktime_t steps_start;
	int stop_error, recovery_error;
	u64 attempt;
};

enum dcp_v27_ext_wake_mode {
	DCP_V27_EXT_WAKE_SYSTEM,
	DCP_V27_EXT_WAKE_IDLE,
	DCP_V27_EXT_WAKE_ROLLBACK,
};

/* Takes whatever a service endpoint announces and leaves it unanswered. */
extern const struct apple_epic_service_ops dcp_v27_early_any_service[];

#define EXT272_GATES		12

enum { EXT272_CPU, EXT272_FE, EXT272_SYS, EXT272_NPS };

struct dcp_ext272 {
	/* ext272_win5: display window 5 (the PMP report block) */
	struct resource win5;
	/* The dispext-power window: optional gate words and CPU retention words */
	void __iomem *gates;
	u32 gate_off[EXT272_GATES];
	u32 ret_ff;
	u32 ret_mem;
	bool fe_first;
	bool has_ret_mem;
	bool has_gates;
	/* CPU, FE and SYS: their nodes (the processor's power-domains chain) and words */
	struct device_node *np[EXT272_NPS];
	void __iomem *ps[EXT272_NPS];
	u32 min[EXT272_NPS];
	bool min_saved;
	struct apple_dart_v27_cycle *dart;
	struct apple_dart_v27_cycle *disp_dart;
	/* Started at probe/bind; stopped (RUN off) by a suspend; its domains lowered by it */
	bool running, stopped, powered_off;
	/* Kept stopped through a dark wake; restarted on the next resume or sleep end */
	bool dark_held;
	/* Stopped without its idle: its transport is reset before it runs again */
	bool cold;
	/* Sleep RPCs (A534/A550) ran at suspend: send wake counterpart after restart */
	bool rpcs_sent;
	ktime_t off_at;
	char steps[256];
	unsigned int steps_len;
	ktime_t steps_start;
};

/* The DCP's power domain and its two parents, leaf first. */
enum { V27_EARLY_PS_SYS = 2, V27_EARLY_PS_N };

struct dcp_v27_early {
	/* The firmware's DART and the display's, held while the domains are off */
	struct apple_dart_v27_cycle *firmware, *display;
	/*
	 * Each DART that came back without what it held, left dark and gated: the firmware
	 * never runs again until a reboot. Kept across sleeps, as the stopped CPU is.
	 */
	bool firmware_lost, display_lost;
	/* The domains' floors, cleared for the power cycle as macOS has them, until put back */
	u32 min[V27_EARLY_PS_N];
	bool min_saved;
	/* When the last domain read off */
	ktime_t off_at;
	bool closed, workers_off, bl_work_off, soft_off;
	/* RUN off by this sleep, and the domains lowered by it: the resume undoes both. */
	bool stopped, powered_off;
	/* Include a domain whose request timed out. Its parent can still be live. */
	unsigned int domains_touched;
	/* The sleep's steps, each with its result and time, for one line. */
	char steps[384];
	unsigned int steps_len;
	ktime_t steps_start;
};

#if IS_ENABLED(CONFIG_KUNIT)
int dcp_v27_sessions_checked(struct apple_dcp *dcp, bool open);
int dcp_v27_ext_idle_cycle(struct apple_dcp *dcp);
unsigned long dcp_v27_ext_round(struct apple_dcp *dcp, enum dcp_v27_ext_wake_mode mode,
				int *err_out);
bool dcp_v27_rtkit_live(struct apple_dcp *dcp);
int dcp_v27_ext_wake_calls(struct dcp_v27_sleep *s, enum dcp_v27_ext_wake_mode mode);
int dcp_v27_late_arm(void *data);
int dcp_v27_late_check(void *data, bool committed);
int dcp_v27_late_stop(void *data);
int dcp_v27_late_disarm(void *data, bool stopped);
int dcp_v27_sleep_register(struct apple_dcp *dcp, struct dcp_v27_sleep *s);
#endif

#endif /* __APPLE_DCP_SLEEP_INTERNAL_H__ */
