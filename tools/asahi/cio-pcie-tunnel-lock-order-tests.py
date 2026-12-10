#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Check that the ACIO PCIe tunnel callbacks never wait for PCI drivers under tb->lock.

The production PCIe-C hand-off from drivers/thunderbolt/apple.c (the tunnel
post-activation and deactivation callbacks, pcie_tunnel_work, the quiesce
helper and the stop/reopen pair) is compiled unchanged against a lock-class
model. The Thunderbolt core runs both callbacks with tb->lock held. PCI
probe and removal run under pci_rescan_remove_lock, and a network function
driver takes rtnl_mutex there; thunderbolt_net takes tb->lock under rtnl_mutex
and its connection_lock (tbnet_stop() -> tb_xdomain_disable_paths()). Every
acquisition records an edge from each lock already held, and the cases fail
on a cycle, on PCI function drivers unbinding under tb->lock, and on a
sleeping call under the hand-off spinlock.

- A callback only posts its request under pcie_req_lock and queues the
  worker; the worker probes and removes the hierarchy under pcie_tunnel_lock.
- A teardown removes the hierarchy from the worker, before a new activation
  that arrived meanwhile.
- Shutdown refuses a later activation and returns the earlier request for the
  reopen.
- A teardown during system sleep waits for resume to finish.
- A bind retry does not delay a run a callback queued meanwhile, and the
  retries end in a reported failure.

--old-ref REV compiles the functions from REV and expects failure
(dea0e6bc0f89: the callbacks take pcie_tunnel_lock, held across PCI probe, and
the deactivation unbinds the PCI functions under tb->lock).
--mutation NAME mutates the production source and expects failure.
"""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = 'drivers/thunderbolt/apple.c'
FUNCTIONS = ('apple_cio_quiesce_pcie_tunnel_locked', 'apple_cio_pcie_tunnel_work',
             'apple_nhi_pci_tunnel_deactivate', 'apple_nhi_pci_tunnel_post_activate',
             'apple_cio_stop_pcie_tunnel', 'apple_cio_reopen_pcie_tunnel')

MUTATIONS = {
    # The post-activation callback waits for the worker again.
    'post-activate-waits': ('apple_nhi_pci_tunnel_post_activate',
                            'guard(spinlock)(&acio->pcie_req_lock);',
                            'guard(mutex)(&acio->pcie_tunnel_lock);'),
    # The deactivation callback removes the hierarchy itself, under tb->lock.
    'deactivate-quiesces': ('apple_nhi_pci_tunnel_deactivate',
                            'WRITE_ONCE(acio->pcie_quiesce_pending, true);',
                            'WRITE_ONCE(acio->pcie_quiesce_pending, true);\n'
                            '\tapple_pcie_tunnel_quiesce(acio->dev);'),
    # A bind retry pushes back a run a callback queued meanwhile.
    'retry-overrides-kick': ('apple_cio_pcie_tunnel_work', 'queue_delayed_work(',
                             'mod_delayed_work('),
    # A teardown leaves the hierarchy in place.
    'teardown-keeps-hierarchy': ('apple_nhi_pci_tunnel_deactivate',
                                 'WRITE_ONCE(acio->pcie_quiesce_pending, true);', ''),
}


def show(ref, path):
    if not ref:
        return (ROOT / path).read_text()
    return subprocess.run(['git', '-C', str(ROOT), 'show', f'{ref}:{path}'], check=True,
                          capture_output=True, text=True).stdout


def function(source, name):
    start = re.search(r'^(?:static\s+)?(?:bool|int|void)\s+' + name + r'\([^{;]*\)\s*\{',
                      source, re.M).start()
    end = source.index('{', start) + 1
    depth = 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]


def define(source, name):
    return re.search(r'^#define\s+' + name + r'\s+.*$', source, re.M).group(0)


PREFIX = r'''
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FAIL(...) do { fprintf(stderr, "FAIL line %d: ", __LINE__); \
	fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); abort(); } while (0)
#define CHECK(cond) do { if (!(cond)) FAIL("%s", #cond); } while (0)

#define container_of(p, type, member) ((type *)((char *)(p) - offsetof(type, member)))
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))
#define msecs_to_jiffies(ms) ((unsigned long)(ms))
#define system_freezable_wq NULL
#define dev_err(dev, ...) fprintf(stderr, __VA_ARGS__)
#define dev_warn(dev, ...) fprintf(stderr, __VA_ARGS__)

enum { L_TB, L_TUNNEL, L_REQ, L_RESCAN, L_RTNL, L_CONN, L_N };
static const char *const lock_name[L_N] = {
	"tb->lock", "pcie_tunnel_lock", "pcie_req_lock", "pci_rescan_remove_lock",
	"rtnl_mutex", "tbnet connection_lock",
};
struct lockmodel { int cls; bool held, spin; };
struct mutex { struct lockmodel m; };
typedef struct { struct lockmodel m; } spinlock_t;

static bool held[L_N], edge[L_N][L_N];
static int atomic_depth;

static void might_sleep(void)
{
	if (atomic_depth)
		FAIL("sleeping call under a spinlock");
}

static void lm_acquire(struct lockmodel *l)
{
	if (l->held)
		FAIL("%s taken again while held (a waiter on its holder)", lock_name[l->cls]);
	if (!l->spin)
		might_sleep();
	for (int i = 0; i < L_N; i++)
		if (held[i])
			edge[i][l->cls] = true;
	held[l->cls] = l->held = true;
	atomic_depth += l->spin;
}

static void lm_release(struct lockmodel *l)
{
	CHECK(l->held);
	held[l->cls] = l->held = false;
	atomic_depth -= l->spin;
}

static struct mutex tb_lock = { { .cls = L_TB } }, rescan_lock = { { .cls = L_RESCAN } },
	rtnl = { { .cls = L_RTNL } }, conn = { { .cls = L_CONN } };

static void mutex_lock(struct mutex *l) { lm_acquire(&l->m); }
static void mutex_unlock(struct mutex *l) { lm_release(&l->m); }
#define lockdep_assert_held(l) CHECK((l)->m.held)

typedef struct { struct lockmodel *l; } guard_t;
static void guard_release(guard_t *g) { lm_release(g->l); }
static guard_t guard_ctor_mutex(struct mutex *l) { lm_acquire(&l->m); return (guard_t){ &l->m }; }
static guard_t guard_ctor_spinlock(spinlock_t *l) { lm_acquire(&l->m); return (guard_t){ &l->m }; }
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define guard(type) guard_t __attribute__((cleanup(guard_release), unused)) \
	CAT(guard_, __COUNTER__) = guard_ctor_##type
#define scoped_guard(type, l) \
	for (int CAT(once_, __LINE__) = 1; CAT(once_, __LINE__); CAT(once_, __LINE__) = 0) \
		for (guard_t __attribute__((cleanup(guard_release), unused)) \
		     CAT(sguard_, __LINE__) = guard_ctor_##type(l); \
		     CAT(once_, __LINE__); CAT(once_, __LINE__) = 0)

struct device { int unused; };
struct platform_device { struct device dev; };
struct work_struct { int unused; };
struct delayed_work { struct work_struct work; bool pending; unsigned long delay; };
#define to_delayed_work(w) container_of(w, struct delayed_work, work)
struct typec_thunderbolt_switch_dev { int ready, revalidate; };

struct apple_cio {
	struct device *dev;
	struct typec_thunderbolt_switch_dev *tbt_switch;
	struct mutex pcie_tunnel_lock;
	spinlock_t pcie_req_lock;
	struct delayed_work pcie_tunnel_work;
	bool pcie_tunnel_requested;
	bool pcie_tunnel_populated;
	unsigned int pcie_bind_retries;
	bool pcie_tunnel_stopping;
	bool pcie_pm_prepared;
	bool pcie_resume_expected;
	bool pcie_quiesce_pending;
};
struct tb_nhi { int unused; };
struct apple_nhi { struct tb_nhi nhi; struct apple_cio *acio; };
static struct apple_nhi *nhi_to_anhi(struct tb_nhi *nhi)
{
	return container_of(nhi, struct apple_nhi, nhi);
}

static struct apple_cio *cur;
static struct platform_device host;
static char events[64];
static int activate_ret, quiesce_ret;
static void (*during_activate)(void);

static void event(char c)
{
	size_t n = strlen(events);

	CHECK(n + 1 < sizeof(events));
	events[n] = c;
}

static bool mod_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	bool was = dw->pending;

	dw->pending = true;
	dw->delay = delay;
	return was;
}

static bool queue_delayed_work(void *wq, struct delayed_work *dw, unsigned long delay)
{
	if (dw->pending)
		return false;
	dw->pending = true;
	dw->delay = delay;
	return true;
}

static bool cancel_delayed_work(struct delayed_work *dw)
{
	bool was = dw->pending;

	dw->pending = false;
	return was;
}

static bool cancel_delayed_work_sync(struct delayed_work *dw)
{
	might_sleep();
	/* The work takes pcie_tunnel_lock: draining it under that lock never ends. */
	CHECK(!cur->pcie_tunnel_lock.m.held);
	return cancel_delayed_work(dw);
}

static struct platform_device *apple_cio_find_pcie_tunnel(struct apple_cio *acio)
{
	return acio->pcie_tunnel_populated ? &host : NULL;
}

static void put_device(struct device *dev) { }

/* PCI probe or removal: a network function driver (un)registers its netdev. */
static void pci_function_drivers(void)
{
	might_sleep();
	if (tb_lock.m.held)
		FAIL("PCI function drivers probe or unbind under tb->lock");
	mutex_lock(&rescan_lock);
	mutex_lock(&rtnl);
	mutex_unlock(&rtnl);
	mutex_unlock(&rescan_lock);
}

static int apple_pcie_tunnel_quiesce(struct device *dev)
{
	pci_function_drivers();
	event('Q');
	return quiesce_ret;
}

static int apple_cio_activate_pcie_tunnel_locked(struct apple_cio *acio)
{
	lockdep_assert_held(&acio->pcie_tunnel_lock);
	pci_function_drivers();
	event('A');
	if (during_activate)
		during_activate();
	if (!activate_ret)
		acio->pcie_tunnel_populated = true;
	return activate_ret;
}

static void typec_thunderbolt_switch_notify_ready(struct typec_thunderbolt_switch_dev *sw)
{
	sw->ready++;
}

static void typec_thunderbolt_switch_notify(struct typec_thunderbolt_switch_dev *sw)
{
	sw->revalidate++;
}
'''

MAIN = r'''
static struct device cio_dev;
static struct typec_thunderbolt_switch_dev tbt;
static struct apple_cio acio;
static struct apple_nhi anhi;

static void setup(void)
{
	memset(&acio, 0, sizeof(acio));
	acio.dev = &cio_dev;
	acio.tbt_switch = &tbt;
	acio.pcie_tunnel_lock.m.cls = L_TUNNEL;
	acio.pcie_req_lock.m = (struct lockmodel){ .cls = L_REQ, .spin = true };
	anhi.acio = &acio;
	cur = &acio;
	memset(&tbt, 0, sizeof(tbt));
	memset(events, 0, sizeof(events));
	activate_ret = quiesce_ret = 0;
	during_activate = NULL;
}

/* The Thunderbolt core runs both callbacks with tb->lock held. */
static int post_activate(void)
{
	int ret;

	mutex_lock(&tb_lock);
	ret = apple_nhi_pci_tunnel_post_activate(&anhi.nhi);
	mutex_unlock(&tb_lock);
	return ret;
}

static int deactivate(void)
{
	int ret;

	mutex_lock(&tb_lock);
	ret = apple_nhi_pci_tunnel_deactivate(&anhi.nhi);
	mutex_unlock(&tb_lock);
	return ret;
}

static void run_work(void)
{
	CHECK(acio.pcie_tunnel_work.pending);
	acio.pcie_tunnel_work.pending = false;
	apple_cio_pcie_tunnel_work(&acio.pcie_tunnel_work.work);
	CHECK(!atomic_depth);
	for (int i = 0; i < L_N; i++)
		CHECK(!held[i]);
}

/* Orders that exist without the ACIO code. */
static void upstream_orders(void)
{
	/* tbnet_stop() -> tbnet_tear_down() -> tb_xdomain_disable_paths() */
	mutex_lock(&rtnl);
	mutex_lock(&conn);
	mutex_lock(&tb_lock);
	mutex_unlock(&tb_lock);
	mutex_unlock(&conn);
	mutex_unlock(&rtnl);
	/* tbnet_connected_work() -> tb_xdomain_enable_paths() */
	mutex_lock(&conn);
	mutex_lock(&tb_lock);
	mutex_unlock(&tb_lock);
	mutex_unlock(&conn);
}

static int path[L_N + 1], depth;
static bool on_path[L_N], done[L_N];

static bool cycle_from(int v)
{
	path[depth++] = v;
	on_path[v] = true;
	for (int w = 0; w < L_N; w++) {
		if (!edge[v][w])
			continue;
		if (on_path[w]) {
			path[depth++] = w;
			return true;
		}
		if (!done[w] && cycle_from(w))
			return true;
	}
	on_path[v] = false;
	done[v] = true;
	depth--;
	return false;
}

static void check_acyclic(void)
{
	memset(on_path, 0, sizeof(on_path));
	memset(done, 0, sizeof(done));
	for (int v = 0; v < L_N; v++) {
		depth = 0;
		if (!done[v] && cycle_from(v)) {
			for (int i = 0; i < depth; i++)
				fprintf(stderr, "%s%s", i ? " -> " : "lock cycle: ", lock_name[path[i]]);
			fputc('\n', stderr);
			FAIL("circular lock dependency");
		}
	}
}

static void case_lock_order(void)
{
	setup();
	upstream_orders();
	CHECK(!post_activate());
	run_work();
	check_acyclic();
	CHECK(!deactivate());
	check_acyclic();
	run_work();
	CHECK(!post_activate());
	run_work();
	CHECK(apple_cio_stop_pcie_tunnel(&acio));
	apple_cio_reopen_pcie_tunnel(&acio, true);
	run_work();
	check_acyclic();
	/* The callbacks only nest the hand-off spinlock in tb->lock. */
	CHECK(edge[L_TB][L_REQ] && !edge[L_TB][L_TUNNEL] && !edge[L_TB][L_RESCAN]);
	CHECK(!edge[L_REQ][L_TUNNEL] && !edge[L_REQ][L_RESCAN]);
}

static void case_teardown_defers(void)
{
	setup();
	CHECK(!post_activate());
	CHECK(acio.pcie_tunnel_work.pending && !acio.pcie_tunnel_work.delay);
	run_work();
	CHECK(!strcmp(events, "A") && acio.pcie_tunnel_populated && tbt.ready == 1);
	CHECK(!acio.pcie_tunnel_work.pending);

	CHECK(!deactivate());
	CHECK(!strcmp(events, "A"));
	CHECK(!acio.pcie_tunnel_requested && acio.pcie_quiesce_pending);
	CHECK(acio.pcie_tunnel_work.pending && !acio.pcie_tunnel_work.delay);
	run_work();
	CHECK(!strcmp(events, "AQ") && !acio.pcie_quiesce_pending);
	CHECK(!acio.pcie_tunnel_work.pending && tbt.ready == 1 && !tbt.revalidate);
}

static void case_teardown_then_activation(void)
{
	setup();
	CHECK(!post_activate());
	run_work();
	CHECK(!deactivate());
	CHECK(!post_activate());
	run_work();
	/* The old hierarchy goes before the new tunnel's is brought up. */
	CHECK(!strcmp(events, "AQA") && !acio.pcie_quiesce_pending);
	CHECK(acio.pcie_tunnel_requested && tbt.ready == 2);
}

static void case_stopping(void)
{
	setup();
	CHECK(!post_activate());
	run_work();
	CHECK(apple_cio_stop_pcie_tunnel(&acio));
	CHECK(!strcmp(events, "AQ") && acio.pcie_tunnel_stopping);
	CHECK(!acio.pcie_tunnel_requested && !acio.pcie_tunnel_work.pending);

	/* Domain removal deactivates the tunnel; a late activation is refused. */
	CHECK(!deactivate());
	CHECK(!acio.pcie_quiesce_pending && !acio.pcie_tunnel_work.pending);
	CHECK(post_activate() == -ESHUTDOWN);
	CHECK(!acio.pcie_tunnel_requested && !acio.pcie_tunnel_work.pending);

	/* A port that stays up gets its tunnel back. */
	apple_cio_reopen_pcie_tunnel(&acio, true);
	CHECK(!acio.pcie_tunnel_stopping && acio.pcie_tunnel_requested);
	run_work();
	CHECK(!strcmp(events, "AQA"));
}

static void case_stop_returns_request(void)
{
	setup();
	CHECK(!post_activate());
	CHECK(apple_cio_stop_pcie_tunnel(&acio));
	CHECK(!acio.pcie_tunnel_requested && !acio.pcie_tunnel_work.pending);
	CHECK(!strcmp(events, ""));
	apple_cio_reopen_pcie_tunnel(&acio, false);
	CHECK(!acio.pcie_tunnel_work.pending);
	CHECK(!apple_cio_stop_pcie_tunnel(&acio));
}

static void case_system_sleep(void)
{
	setup();
	CHECK(!post_activate());
	run_work();
	acio.pcie_pm_prepared = true;
	CHECK(!deactivate());
	run_work();
	/* Endpoint drivers are suspended: their removal waits for resume. */
	CHECK(!strcmp(events, "A") && acio.pcie_quiesce_pending);
	acio.pcie_pm_prepared = false;
	mod_delayed_work(NULL, &acio.pcie_tunnel_work, 0); /* apple_nhi_complete() */
	run_work();
	CHECK(!strcmp(events, "AQ") && !acio.pcie_quiesce_pending);
}

static void teardown_during_activation(void)
{
	during_activate = NULL;
	CHECK(!deactivate());
}

static void case_retry_keeps_callback_run(void)
{
	setup();
	activate_ret = -EAGAIN;
	CHECK(!post_activate());
	during_activate = teardown_during_activation;
	run_work();
	CHECK(acio.pcie_tunnel_work.pending);
	/* The teardown queued during the bind wait runs at once. */
	CHECK(!acio.pcie_tunnel_work.delay);
	run_work();
	/* Nothing was populated: the queued teardown has nothing to remove. */
	CHECK(!strcmp(events, "A") && !acio.pcie_quiesce_pending);
	CHECK(!acio.pcie_tunnel_work.pending && !acio.pcie_tunnel_requested);
}

static void case_retries_end(void)
{
	setup();
	activate_ret = -EAGAIN;
	CHECK(!post_activate());
	run_work();
	CHECK(acio.pcie_tunnel_work.pending && acio.pcie_tunnel_work.delay == APPLE_CIO_PCIE_BIND_WAIT_MS);
	for (int i = 0; i < APPLE_CIO_PCIE_BIND_RETRIES; i++)
		run_work();
	CHECK(!acio.pcie_tunnel_work.pending && !acio.pcie_bind_retries);
	CHECK(tbt.revalidate == 1 && !tbt.ready);
	CHECK((int)strlen(events) == APPLE_CIO_PCIE_BIND_RETRIES + 1);
}

int main(void)
{
	case_lock_order();
	case_teardown_defers();
	case_teardown_then_activation();
	case_stopping();
	case_stop_returns_request();
	case_system_sleep();
	case_retry_keeps_callback_run();
	case_retries_end();
	printf("cio-pcie-tunnel-lock-order: 8 cases passed\n");
	return 0;
}
'''


def build(ref, mutation):
    source = show(ref, DRIVER)
    funcs = {name: function(source, name) for name in FUNCTIONS}
    if mutation:
        name, old, new = MUTATIONS[mutation]
        if old not in funcs[name]:
            raise SystemExit(f'mutation {mutation}: pattern not found')
        funcs[name] = funcs[name].replace(old, new, 1)
    defines = '\n'.join(define(source, name) for name in
                        ('APPLE_CIO_PCIE_BIND_RETRIES', 'APPLE_CIO_PCIE_BIND_WAIT_MS'))
    return PREFIX + defines + '\n' + '\n\n'.join(funcs[n] for n in FUNCTIONS) + MAIN


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--out', type=Path, help='keep build and result files here')
    parser.add_argument('--cc', default='cc')
    parser.add_argument('--old-ref', help='compile the functions from this revision')
    parser.add_argument('--mutation', choices=sorted(MUTATIONS),
                        help='apply a named mutation and expect failure')
    args = parser.parse_args()
    code = build(args.old_ref, args.mutation)

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        cfile, exe = out / 'cio-pcie-tunnel-lock-order.c', out / 'cio-pcie-tunnel-lock-order'
        cfile.write_text(code)
        subprocess.run([args.cc, '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                        '-Wno-unused-parameter', '-Wno-unused-function',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(cfile), '-o', str(exe)], check=True)
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        print(res.stdout + res.stderr, end='')
        return res.returncode

    if args.out:
        return run(args.out)
    with tempfile.TemporaryDirectory(prefix='cio-pcie-tunnel-lock-order-') as out:
        return run(Path(out))


if __name__ == '__main__':
    raise SystemExit(main())
