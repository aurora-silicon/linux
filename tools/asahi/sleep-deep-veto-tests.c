// SPDX-License-Identifier: GPL-2.0-only
/*
 * A deep sleep that a driver vetoes before it starts: pm_suspend() takes s2idle for that one
 * sleep, and deep again once nothing vetoes. The PM core, the sleep driver's veto list and the
 * USB4 port's check are the production functions; the rest is stubbed.
 */
#include <assert.h>
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t u32;
typedef int suspend_state_t;
#define PM_SUSPEND_ON 0
#define PM_SUSPEND_TO_IDLE 1
#define PM_SUSPEND_STANDBY 2
#define PM_SUSPEND_MEM 3
#define PM_SUSPEND_MAX 4
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define GFP_KERNEL 0
#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)
#define __maybe_unused __attribute__((unused))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))

struct list_head {
	struct list_head *next, *prev;
};

#define LIST_HEAD(name) struct list_head name = { &(name), &(name) }

static void list_add_tail(struct list_head *node, struct list_head *head)
{
	node->prev = head->prev;
	node->next = head;
	head->prev->next = node;
	head->prev = node;
}

static void list_del(struct list_head *node)
{
	node->prev->next = node->next;
	node->next->prev = node->prev;
	node->next = NULL;
	node->prev = NULL;
}

static bool list_empty(const struct list_head *head)
{
	return head->next == head;
}

#define list_for_each_entry(pos, head, member)                                   \
	for (pos = container_of((head)->next, typeof(*pos), member);             \
	     &pos->member != (head);                                             \
	     pos = container_of(pos->member.next, typeof(*pos), member))

/* A mutex taken twice, or released when free, is a bug in the code under test. */
struct mutex {
	bool held;
};

#define DEFINE_MUTEX(name) struct mutex name

static struct mutex *mutex_guard_take(struct mutex *lock)
{
	assert(!lock->held);
	lock->held = true;
	return lock;
}

static void mutex_guard_release(struct mutex **lock)
{
	assert((*lock)->held);
	(*lock)->held = false;
}

#define GUARD_NAME_(n) guard_##n
#define GUARD_NAME(n) GUARD_NAME_(n)
#define guard(type)                                                               \
	struct type *__attribute__((cleanup(type##_guard_release)))               \
	GUARD_NAME(__COUNTER__) = type##_guard_take
#define scoped_guard(type, lock)                                                  \
	for (struct type *scope_ = type##_guard_take(lock); scope_;               \
	     type##_guard_release(&scope_), scope_ = NULL)

/* A device with what devres needs: its allocations and actions, undone at unbind. */
struct device {
	const char *name;
	void *drvdata;
	void *allocs[4];
	unsigned int nallocs;
	void (*actions[4])(void *data);
	void *action_data[4];
	unsigned int nactions;
};

struct platform_device {
	struct device dev;
};

static const char *dev_name(const struct device *dev)
{
	return dev->name;
}

static void *dev_get_drvdata(const struct device *dev)
{
	return dev->drvdata;
}

static void *devm_kzalloc(struct device *dev, size_t size, int gfp)
{
	void *p = calloc(1, size);

	(void)gfp;
	assert(p && dev->nallocs < 4);
	dev->allocs[dev->nallocs++] = p;
	return p;
}

static int devm_add_action_or_reset(struct device *dev, void (*action)(void *data), void *data)
{
	assert(dev->nactions < 4);
	dev->actions[dev->nactions] = action;
	dev->action_data[dev->nactions++] = data;
	return 0;
}

static void unbind(struct device *dev)
{
	while (dev->nactions--)
		dev->actions[dev->nactions](dev->action_data[dev->nactions]);
	dev->nactions = 0;
	while (dev->nallocs--)
		free(dev->allocs[dev->nallocs]);
	dev->nallocs = 0;
}

static char logged[4096];

static void log_line(const char *prefix, const char *fmt, ...)
{
	size_t len = strlen(logged);
	va_list ap;

	va_start(ap, fmt);
	snprintf(logged + len, sizeof(logged) - len, "%s: ", prefix);
	len = strlen(logged);
	vsnprintf(logged + len, sizeof(logged) - len, fmt, ap);
	va_end(ap);
}

#define pr_info(fmt, ...) log_line("PM", fmt, ##__VA_ARGS__)
#define dev_info(dev, fmt, ...) log_line(dev_name(dev), fmt, ##__VA_ARGS__)

/* The PM core around pm_suspend(). */
struct platform_suspend_ops {
	bool (*deep_vetoed)(void);
};

static const char *const mem_sleep_labels[] = {
	[PM_SUSPEND_TO_IDLE] = "s2idle",
	[PM_SUSPEND_STANDBY] = "shallow",
	[PM_SUSPEND_MEM] = "deep",
};

static const struct platform_suspend_ops *suspend_ops __maybe_unused;
static suspend_state_t entered = PM_SUSPEND_ON;
static int enter_error, saved_errno = 1;

struct platform_s2idle_ops {
	int (*suspend_mem)(int (*enter)(void), bool *use_s2idle);
	int (*enter_mem)(int (*suspend_devices)(void));
};

static const struct platform_s2idle_ops *s2idle_ops, *managed_owner;
static DEFINE_MUTEX(system_transition_mutex);
static int (*managed_select)(void);
static const char *mem_sleep_states[PM_SUSPEND_MAX];
static suspend_state_t mem_sleep_current, mem_sleep_default;
static enum { SYSTEM_SCHEDULING, SYSTEM_RUNNING } system_state;
#define smp_load_acquire(ptr) (*(ptr))
/* Single-threaded fixture for managed owner and label publication. */
#define smp_store_release(ptr, value) (*(ptr) = (value))
#define TEST_NONE 0
static int pm_test_level;
static bool cxl_active;

static bool cxl_mem_active(void) { return cxl_active; }

static bool mutex_trylock(struct mutex *lock)
{
	if (lock->held)
		return false;
	mutex_guard_take(lock);
	return true;
}

static void mutex_unlock(struct mutex *lock) { mutex_guard_release(&lock); }

static unsigned int lock_system_sleep(void)
{
	mutex_guard_take(&system_transition_mutex);
	return 0;
}

static void unlock_system_sleep(unsigned int flags)
{
	assert(!flags);
	mutex_unlock(&system_transition_mutex);
}

static unsigned int entries;
static bool entered_managed;

static int enter_state(suspend_state_t state, bool managed)
{
	entries++;
	entered_managed = managed;
	assert(system_transition_mutex.held == managed);
	entered = state;
	return enter_error;
}

static void dpm_save_errno(int error)
{
	saved_errno = error;
}

/* The sleep driver. */
struct apple_sleep_soc {
	bool apcie_ports_host;
	bool require_enclave;
};

struct apple_sleep {
	const struct apple_sleep_soc *soc;
	struct device *dev;
	bool apcie_ports_unowned;
	bool mbox_lost;
	bool untested;
};

static struct apple_sleep *apple_sleep;
static LIST_HEAD(sleep_deep_vetoes);
static DEFINE_MUTEX(sleep_deep_veto_lock);
static bool apcie_ports_host_owned;
static bool enclave_bound;
static unsigned int asked;
static bool panel_dark;
static const char *unbound_running;

/* The device tree's part is in the driver's KUnit tests. */
static bool __maybe_unused apple_sleep_panel_not_handed_over(void)
{
	return panel_dark;
}

static __maybe_unused const char *sleep_gate_unbound_running(struct apple_sleep *s)
{
	(void)s;
	return unbound_running;
}

struct apple_rtkit {
	bool running;
};

struct t8103_pmp {
	struct apple_rtkit *rtk;
	int error;
};

static bool apple_rtkit_is_running(struct apple_rtkit *rtk)
{
	return rtk->running;
}

/* A USB4 port. */
struct apple_cio {
	struct mutex lock, pcie_tunnel_lock;
	bool removing, resume_recovery_failed;
	u32 current_cable_info;
	bool pcie_tunnel_requested, pcie_tunnel_populated;
};

static struct platform_device tunnel_host = { .dev = { .name = "530000000.pcie" } };
static bool tunnel_host_found = true;
static int tunnel_removable = 0, tunnel_refs;
static struct apple_cio *tunnel_acio;

static struct platform_device *apple_cio_find_pcie_tunnel(struct apple_cio *acio)
{
	/* Under both of the port's locks, as the teardown looks it up. */
	assert(acio->lock.held && acio->pcie_tunnel_lock.held);
	if (!acio->pcie_tunnel_populated || !tunnel_host_found)
		return NULL;
	tunnel_refs++;
	return &tunnel_host;
}

static void put_device(struct device *dev)
{
	assert(dev == &tunnel_host.dev && tunnel_refs > 0);
	tunnel_refs--;
}

static int apple_pcie_tunnel_can_remove_orderly(struct device *dev, bool in_use_too,
						bool trylock)
{
	assert(dev == &tunnel_host.dev && !in_use_too && !trylock);
	assert(tunnel_acio && tunnel_acio->lock.held && tunnel_acio->pcie_tunnel_lock.held);
	return tunnel_removable;
}

/* The SEP PM shim around sep_pm_register(), sep_pm_unregister() and sep_pm_notify(). */
#define NOTIFY_DONE 0x0000
#define NOTIFY_OK 0x0001
#define NOTIFY_STOP_MASK 0x8000
#define notifier_from_errno(err) (NOTIFY_STOP_MASK | (NOTIFY_OK - (err)))
#define pr_err(fmt, ...) log_line("err", fmt, ##__VA_ARGS__)
#define PM_HIBERNATION_PREPARE 0x0001
#define PM_POST_HIBERNATION 0x0002
#define PM_SUSPEND_PREPARE 0x0003
#define PM_POST_SUSPEND 0x0004
#define PM_RESTORE_PREPARE 0x0005
#define PM_POST_RESTORE 0x0006

struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long action, void *data);
};

static void (*sep_pm_event)(bool entering);
static void (*sep_pm_hib)(int phase);
static int (*sep_pm_sleep)(void);
static void (*sep_pm_wake)(void);
static bool (*sep_pm_told)(void);
static void (*sep_pm_shutdown)(void);
static bool (*sep_pm_silent)(void);
static DEFINE_MUTEX(sep_pm_silent_lock);
static bool enclave_silent;

/* The driver's answer is in its KUnit tests. An unbind waits for it on the lock. */
static bool test_sep_silent(void)
{
	assert(sep_pm_silent_lock.held);
	return enclave_silent;
}

static struct notifier_block sep_pm_nb, sep_reboot_nb;
static int pm_notifier_err, reboot_notifier_err;
static bool pm_notifier_registered, reboot_notifier_registered;
static bool hibernate_restored_cold, sep_diag_sleeping, last_sep_event;
static int last_hib_phase = -1;
static bool keystore_only, sep_used;

static bool sep_keystore_only(void)
{
	return keystore_only;
}

/* The built-in half: it also refuses once apple_sep is unloaded again. */
static bool aura_restored_cold, aura_sep_claimed;
static bool hibernate_loading, resume_pending;

static bool pm_hibernate_is_loading(void)
{
	assert(system_transition_mutex.held);
	return hibernate_loading;
}

static __attribute__((unused)) bool pm_hibernate_resume_pending(void)
{
	assert(system_transition_mutex.held);
	return resume_pending;
}

static bool aura_hibernate_sep_used(void)
{
	return sep_used;
}

static int register_pm_notifier(struct notifier_block *nb)
{
	assert(nb == &sep_pm_nb && !pm_notifier_registered);
	if (pm_notifier_err)
		return pm_notifier_err;
	pm_notifier_registered = true;
	return 0;
}

static int unregister_pm_notifier(struct notifier_block *nb)
{
	assert(nb == &sep_pm_nb && pm_notifier_registered);
	pm_notifier_registered = false;
	return 0;
}

static int register_reboot_notifier(struct notifier_block *nb)
{
	assert(nb == &sep_reboot_nb && !reboot_notifier_registered);
	if (reboot_notifier_err)
		return reboot_notifier_err;
	reboot_notifier_registered = true;
	return 0;
}

static int unregister_reboot_notifier(struct notifier_block *nb)
{
	assert(nb == &sep_reboot_nb && reboot_notifier_registered);
	reboot_notifier_registered = false;
	return 0;
}

static bool pm_hibernate_restored_cold(void)
{
	return hibernate_restored_cold;
}

static void sep_diag_sleep(bool sleeping)
{
	sep_diag_sleeping = sleeping;
}

static void test_sep_event(bool entering)
{
	last_sep_event = entering;
}

static void test_sep_hib(int phase)
{
	last_hib_phase = phase;
}

/* ACTUAL_FUNCTIONS */

static bool counted_vetoed(void)
{
	asked++;
	return apple_sleep_deep_vetoed();
}

static const struct platform_suspend_ops apple_ops = { .deep_vetoed = counted_vetoed };
static const struct platform_suspend_ops other_ops = { 0 };

#define sleep_as(state, expect, why) sleep_as_at(state, expect, why, __LINE__)

static void sleep_as_at(suspend_state_t state, suspend_state_t expect, const char *why, int line)
{
	char want[64];

	logged[0] = '\0';
	entered = PM_SUSPEND_ON;
	assert(pm_suspend(state) == enter_error);
	assert(saved_errno == enter_error);
	snprintf(want, sizeof(want), "PM: suspend entry (%s)\n", mem_sleep_labels[expect]);
	if (entered != expect || !strstr(logged, want)) {
		fprintf(stderr, "FAIL line %d: %s: asked %s, entered %s\n%s", line, why,
			mem_sleep_labels[state], mem_sleep_labels[entered], logged);
		abort();
	}
	assert(!strstr(logged, "vetoed") == (expect == state));
	printf("ok - %s\n", why);
}

static int managed_suspend(int (*enter)(void))
{
	assert(system_transition_mutex.held);
	return enter();
}

static bool veto_managed;

static int managed_request(int (*enter)(void), bool *use_s2idle)
{
	assert(system_transition_mutex.held);
	if (veto_managed) {
		*use_s2idle = true;
		return 0;
	}
	return enter();
}

static int managed_select_test(void) { return 0; }

static void check_managed_suspend(void)
{
	static const struct platform_s2idle_ops ops = {
		.suspend_mem = managed_request,
		.enter_mem = managed_suspend,
	};

	/* Only successful registration during boot may choose the default. */
	mem_sleep_default = PM_SUSPEND_MAX;
	mem_sleep_current = PM_SUSPEND_TO_IDLE;
	assert(suspend_set_managed_mem(&ops, managed_select_test) == -EBUSY);
	assert(mem_sleep_current == PM_SUSPEND_TO_IDLE);
	s2idle_ops = &ops;
	assert(!suspend_set_managed_mem(&ops, managed_select_test));
	assert(mem_sleep_current == PM_SUSPEND_MEM);
	/* An early veto uses ordinary s2idle outside the managed lock. */
	veto_managed = true;
	assert(pm_suspend(mem_sleep_current) == 0);
	assert(!entered_managed && entered == PM_SUSPEND_TO_IDLE);
	assert(mem_sleep_current == PM_SUSPEND_MEM);
	veto_managed = false;
	/* An error after starting a transition must never retry. */
	enter_error = -EBUSY;
	assert(pm_suspend(mem_sleep_current) == -EBUSY);
	assert(entered_managed && entries == 2);
	enter_error = 0;
	managed_owner = NULL;
	mem_sleep_states[PM_SUSPEND_MEM] = NULL;

	/* Keep mem_sleep_default=s2idle, and leave a late user choice alone. */
	mem_sleep_default = PM_SUSPEND_TO_IDLE;
	mem_sleep_current = PM_SUSPEND_TO_IDLE;
	assert(!suspend_set_managed_mem(&ops, managed_select_test));
	assert(mem_sleep_current == PM_SUSPEND_TO_IDLE);
	assert(mem_sleep_states[PM_SUSPEND_MEM] == mem_sleep_labels[PM_SUSPEND_MEM]);
	managed_owner = NULL;
	mem_sleep_states[PM_SUSPEND_MEM] = NULL;
	mem_sleep_default = PM_SUSPEND_MAX;
	system_state = SYSTEM_RUNNING;
	assert(!suspend_set_managed_mem(&ops, managed_select_test));
	assert(mem_sleep_current == PM_SUSPEND_TO_IDLE);
	managed_owner = NULL;
	mem_sleep_states[PM_SUSPEND_MEM] = NULL;
	system_state = SYSTEM_SCHEDULING;

	mem_sleep_current = PM_SUSPEND_MEM;
	assert(suspend_set_managed_mem(&ops, managed_select_test) == -EBUSY);
	assert(!managed_owner && !mem_sleep_states[PM_SUSPEND_MEM]);

	/* mem_sleep_default=deep already selected deep before driver probe. */
	mem_sleep_default = PM_SUSPEND_MEM;
	assert(!suspend_set_managed_mem(&ops, managed_select_test));
	assert(managed_owner == &ops && managed_select == managed_select_test);
	assert(mem_sleep_current == PM_SUSPEND_MEM);
	assert(mem_sleep_states[PM_SUSPEND_MEM] == mem_sleep_labels[PM_SUSPEND_MEM]);
	s2idle_ops = NULL;
	entered = PM_SUSPEND_ON;
	assert(pm_suspend(PM_SUSPEND_MEM) == -EBUSY);
	s2idle_ops = &ops;
	cxl_active = true;
	assert(pm_suspend(PM_SUSPEND_MEM) == -EBUSY);
	cxl_active = false;
	pm_test_level = 1;
	assert(pm_suspend(PM_SUSPEND_MEM) == -EBUSY);
	pm_test_level = TEST_NONE;
	assert(entered == PM_SUSPEND_ON && !system_transition_mutex.held);
	assert(pm_suspend(PM_SUSPEND_MEM) == 0);
	assert(entered == PM_SUSPEND_TO_IDLE && !system_transition_mutex.held);
	s2idle_ops = managed_owner = NULL;
}

int main(void)
{
	static const struct apple_sleep_soc t8132 = { .apcie_ports_host = true };
	static const struct apple_sleep_soc requires_sep = { .require_enclave = true };
	static const struct apple_sleep_soc other = { 0 };
	struct device sleep_dev = { .name = "23d2b0000.sleep" };
	struct device pmp = { .name = "2a0000000.pmp" };
	struct apple_rtkit rtk = { .running = true };
	struct t8103_pmp m1 = { .rtk = &rtk };
	struct device pmp_dev = { .name = "23bc00000.coprocessor", .drvdata = &m1 };
	struct device sep = { .name = "242400000.sep" };
	struct device port = { .name = "501ac0000.cio" };
	struct apple_cio acio = { .current_cable_info = 0x1 };
	struct apple_sleep s = { .soc = &other, .dev = &sleep_dev };

	check_managed_suspend();

	/* A platform without the callback: deep stays deep. */
	suspend_ops = &other_ops;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "no callback, deep");

	/* A driver that knows at its probe, before the sleep driver's: it still counts. */
	assert(devm_apple_sleep_deep_veto(&pmp, NULL) == 0);
	apple_sleep = &s;
	suspend_ops = &apple_ops;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "static veto: s2idle instead of deep");
	assert(strstr(logged, "deep sleep vetoed by 2a0000000.pmp"));

	/* A sleep that isn't deep asks nothing and stays what it was. */
	asked = 0;
	sleep_as(PM_SUSPEND_TO_IDLE, PM_SUSPEND_TO_IDLE, "s2idle stays s2idle");
	sleep_as(PM_SUSPEND_STANDBY, PM_SUSPEND_STANDBY, "shallow stays shallow");
	assert(!asked);

	/* An error from the s2idle sleep is still the caller's. */
	enter_error = -EBUSY;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "s2idle error returned");
	enter_error = 0;

	/* Unbound, it vetoes no more. */
	unbind(&pmp);
	assert(list_empty(&sleep_deep_vetoes));
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "veto gone: deep again");

	assert(devm_apple_sleep_deep_veto(&pmp_dev, t8103_pmp_deep_vetoed) == 0);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "healthy T8103 PMP: deep");
	rtk.running = false;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "T8103 PMP stopped: s2idle");
	rtk.running = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "T8103 PMP running again: deep");
	m1.error = -ETIMEDOUT;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "T8103 PMP wake failed: s2idle");
	assert(strstr(logged, "deep sleep vetoed by 23bc00000.coprocessor"));
	unbind(&pmp_dev);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "T8103 PMP veto removed: deep");

	/* Cold hibernate restore without a usable S2R mailbox: fall back to s2idle. */
	s.mbox_lost = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "lost S2R mailbox: s2idle");
	assert(strstr(logged, "deep sleep vetoed: no S2R mailbox of this boot"));
	s.mbox_lost = false;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "S2R mailbox restored: deep");

	/* A laptop whose display was not handed over at boot, then one handed over late. */
	panel_dark = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "panel not handed over: s2idle");
	assert(strstr(logged, "deep sleep vetoed: the internal panel was not handed over"));
	s.untested = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "the same on an untested node's opt-in: deep");
	s.untested = false;
	panel_dark = false;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "panel handed over: deep");

	/* T8132 with no host that sets its PCIe ports up again after a deep sleep. */
	s.soc = &t8132;
	s.apcie_ports_unowned = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "orphaned PCIe ports: s2idle");
	apple_sleep_apcie_ports_owned(true);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "host owns the ports: deep");
	s.soc = &other;

	/* T6040/T6000/T8103 require apple_sep: use s2idle while PM is unregistered. */
	s.soc = &requires_sep;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "unbound enclave: s2idle");
	assert(strstr(logged, "deep sleep vetoed: apple_sep PM is not registered"));

	pm_notifier_err = -ENOMEM;
	assert(sep_pm_register(NULL, test_sep_event, test_sep_hib, NULL, NULL, NULL, NULL) ==
	       -ENOMEM);
	assert(!pm_notifier_registered && !reboot_notifier_registered && !sep_pm_event);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "pm notifier register fail: s2idle");
	pm_notifier_err = 0;

	reboot_notifier_err = -ENOMEM;
	assert(sep_pm_register(NULL, test_sep_event, test_sep_hib, NULL, NULL, NULL, NULL) ==
	       -ENOMEM);
	assert(!pm_notifier_registered && !reboot_notifier_registered && !sep_pm_event);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "reboot notifier register fail: s2idle");
	reboot_notifier_err = 0;

	assert(sep_pm_register(NULL, test_sep_event, test_sep_hib, NULL, NULL, NULL, NULL) == 0);
	assert(pm_notifier_registered && reboot_notifier_registered);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "registered enclave: deep");

	hibernate_restored_cold = false;
	last_hib_phase = -1;
	assert(sep_pm_notify(&sep_pm_nb, PM_POST_HIBERNATION, NULL) == NOTIFY_OK);
	assert(last_hib_phase == 1 && !last_sep_event && !sep_diag_sleeping);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "in-place hibernate resume keeps enclave: deep");

	/* An initramfs that uses the enclave: refused before anything is held back. */
	keystore_only = true;
	last_hib_phase = -1;
	assert(sep_pm_notify(&sep_pm_nb, PM_HIBERNATION_PREPARE, NULL) ==
	       notifier_from_errno(-EOPNOTSUPP));
	assert(last_hib_phase == -1 && !last_sep_event && !sep_diag_sleeping);
	keystore_only = false;
	assert(sep_pm_notify(&sep_pm_nb, PM_HIBERNATION_PREPARE, NULL) == NOTIFY_OK);
	assert(last_hib_phase == 0 && last_sep_event && sep_diag_sleeping);
	assert(sep_pm_notify(&sep_pm_nb, PM_POST_HIBERNATION, NULL) == NOTIFY_OK);
	assert(sep_pm_notify(&sep_pm_nb, PM_SUSPEND_PREPARE, NULL) == NOTIFY_OK);
	assert(last_sep_event && sep_diag_sleeping);
	assert(sep_pm_notify(&sep_pm_nb, PM_POST_SUSPEND, NULL) == NOTIFY_OK);
	printf("ok - keystore_only refuses hibernation, not suspend\n");

	/* A bound driver has given the enclave this kernel's buffers. */
	assert(sep_pm_notify(&sep_pm_nb, PM_RESTORE_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(!last_sep_event && !sep_diag_sleeping);
	assert(aura_hibernate_pm_notify(NULL, PM_RESTORE_PREPARE, NULL) == NOTIFY_OK);
	sep_used = true;
	assert(aura_hibernate_pm_notify(NULL, PM_RESTORE_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	assert(aura_hibernate_pm_notify(NULL, PM_HIBERNATION_PREPARE, NULL) == NOTIFY_OK);
	assert(aura_hibernate_pm_notify(NULL, PM_POST_HIBERNATION, NULL) == NOTIFY_OK);
	assert(!aura_restored_cold);
	sep_used = false;
	printf("ok - a used enclave refuses the restore\n");

	/* Active image loading blocks the claim; nothing is marked claimed. */
	hibernate_loading = true;
	resume_pending = true;
	assert(aura_hibernate_claim_sep() == -EBUSY && !aura_sep_claimed && !system_transition_mutex.held);
	assert(aura_hibernate_pm_notify(NULL, PM_RESTORE_PREPARE, NULL) == NOTIFY_OK);
	resume_pending = false;
	assert(aura_hibernate_claim_sep() == -EBUSY && !aura_sep_claimed);
	hibernate_loading = false;
	printf("ok - nothing takes the enclave while an image loads\n");

	/* Pending resume whose device never appears still lets the driver load and claim. */
	resume_pending = true;
	assert(aura_hibernate_claim_sep() == 0 && aura_sep_claimed && !system_transition_mutex.held);
	/* The claim alone refuses any later restore, even if probe failed after DART enable. */
	assert(!sep_used && aura_hibernate_pm_notify(NULL, PM_RESTORE_PREPARE, NULL) ==
	       notifier_from_errno(-EBUSY));
	aura_sep_claimed = false;
	resume_pending = false;
	assert(aura_hibernate_claim_sep() == 0 && aura_sep_claimed);
	aura_sep_claimed = false;
	printf("ok - pending resume without loading lets the driver claim and refuses restore\n");

	hibernate_restored_cold = true;
	last_hib_phase = -1;
	assert(sep_pm_notify(&sep_pm_nb, PM_POST_HIBERNATION, NULL) == NOTIFY_OK);
	assert(last_hib_phase == 2 && !last_sep_event && !sep_diag_sleeping);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "cold hibernate restore vetoes: s2idle");
	hibernate_restored_cold = false;

	sep_pm_unregister();
	assert(!pm_notifier_registered && !reboot_notifier_registered && !sep_pm_event);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "unregistered after cold restore: s2idle");

	assert(sep_pm_register(NULL, test_sep_event, test_sep_hib, NULL, NULL, NULL, NULL) == 0);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "rebound enclave: deep");
	sep_pm_unregister();
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "enclave unregistered again: s2idle");
	s.soc = &other;

	/* An enclave that stopped answering would panic at the sleep request. */
	assert(sep_pm_veto_register(&sep, test_sep_silent) == 0);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "enclave answers: deep");
	enclave_silent = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "silent enclave: s2idle");
	assert(strstr(logged, "deep sleep vetoed by 242400000.sep"));
	enclave_silent = false;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "enclave answers again: deep");
	enclave_silent = true;
	sep_pm_veto_unregister();
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "driver leaving, enclave not asked: deep");
	unbind(&sep);
	assert(list_empty(&sleep_deep_vetoes) && !sep_pm_silent_lock.held);

	/* An unbound running must_stop coprocessor vetoes deep sleep up front. */
	unbound_running = "dcp";
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "unbound running coproc: s2idle");
	assert(strstr(logged, "deep sleep vetoed: dcp runs unbound"));
	unbound_running = NULL;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "unbound coproc stopped: deep");

	/* A USB4 port asks its PCIe tunnel each time. */
	port.drvdata = &acio;
	tunnel_acio = &acio;
	assert(devm_apple_sleep_deep_veto(&port, apple_cio_deep_vetoed) == 0);
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "port, no PCIe tunnel: deep");
	acio.pcie_tunnel_populated = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "port, removable tunnel: deep");
	tunnel_removable = -EOPNOTSUPP;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "eGPU behind the port: s2idle");
	assert(strstr(logged, "deep sleep vetoed by 501ac0000.cio"));
	tunnel_removable = -EBUSY;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_TO_IDLE, "disk in use behind the port: s2idle");
	acio.pcie_tunnel_populated = false;
	acio.pcie_tunnel_requested = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "tunnel asked for, not up yet: deep");
	acio.pcie_tunnel_populated = true;
	tunnel_host_found = false;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "no tunnelled host: deep");
	tunnel_host_found = true;
	acio.current_cable_info = 0;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "nothing plugged in: deep");
	acio.current_cable_info = 0x1;
	acio.removing = true;
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "port going away: deep");
	acio.removing = false;
	unbind(&port);
	assert(list_empty(&sleep_deep_vetoes));
	sleep_as(PM_SUSPEND_MEM, PM_SUSPEND_MEM, "port unbound: deep");

	assert(!tunnel_refs && !acio.lock.held && !acio.pcie_tunnel_lock.held);
	return 0;
}
