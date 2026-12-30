#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Host tests for deterministic unbound DCP fabric ordering and route insertion."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CORE = (ROOT / 'drivers/gpu/drm/apple/dcp-fabric-core.c').read_text()
FABRIC = (ROOT / 'drivers/gpu/drm/apple/dcp-fabric.c').read_text()
HEADER = (ROOT / 'drivers/gpu/drm/apple/dcp-fabric-core.h').read_text()

CORE_NAMES = [
    'dcp_fabric_available',
    'dcp_fabric_score',
    'dcp_fabric_fits',
    'dcp_fabric_direct_available',
    'dcp_fabric_free_route',
    'dcp_fabric_lowest',
    'dcp_fabric_second_yields',
    'dcp_fabric_tunnel_keeps_direct',
    'dcp_fabric_first_spares',
    'dcp_fabric_tunnel_candidate',
]


def extract(text, name):
    match = re.search(
        r'^(?:\w[^\n;{}]*?\b)?' + re.escape(name) + r'\([^;{]*?\)\n\{',
        text, re.M | re.S,
    )
    assert match, f'missing function {name}'
    start = match.start()
    if not re.match(
        r'(?:static\s+)?(?:bool|void|u32|u8|int|unsigned int|enum \w+|struct \w+ \*)\s+\w',
        text[start:],
    ):
        start = text.rindex('\n', 0, start - 1) + 1
    pos = text.index('{', match.end() - 1) + 1
    depth = 1
    while depth:
        depth += (text[pos] == '{') - (text[pos] == '}')
        pos += 1
    return text[start:pos] + '\n'


def strip_header(text):
    lines = []
    for line in text.splitlines():
        if line.startswith('#include <linux/'):
            continue
        lines.append(line)
    return '\n'.join(lines) + '\n'


SHIM = r'''
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

#define BIT(n) (1U << (n))
#define EXPORT_SYMBOL_GPL(x)
#define lockdep_assert_held(x) ((void)(x))

struct list_head {
	struct list_head *next, *prev;
};

static inline void INIT_LIST_HEAD(struct list_head *head)
{
	head->next = head;
	head->prev = head;
}

static inline void list_add_tail(struct list_head *entry, struct list_head *head)
{
	entry->next = head;
	entry->prev = head->prev;
	head->prev->next = entry;
	head->prev = entry;
}

#define container_of(ptr, type, member) \
	((type *)((char *)(ptr) - offsetof(type, member)))
#define list_first_entry(ptr, type, member) \
	container_of((ptr)->next, type, member)
#define list_next_entry(pos, member) \
	container_of((pos)->member.next, typeof(*(pos)), member)
#define list_entry_is_head(pos, head, member) \
	(&(pos)->member == (head))
#define list_for_each_entry(pos, head, member) \
	for (pos = list_first_entry(head, typeof(*pos), member); \
	     !list_entry_is_head(pos, head, member); \
	     pos = list_next_entry(pos, member))

static int dcp_typec_fabric_lock;

struct device_node {
	const char *full_name;
};

static inline const char *of_node_full_name(const struct device_node *np)
{
	return np ? np->full_name : "<no-node>";
}

struct device {
	struct device_node *of_node;
};

struct apple_dcp {
	struct device *dev;
	unsigned int index;
};

struct apple_dcp_typec_port {
	struct list_head routes;
};

struct apple_dcp_typec_route {
	struct list_head port_link;
	struct apple_dcp *dcp;
};
'''

TESTS = r'''
static void test_unbound_dcp_index_scoring(void)
{
	struct dcp_fabric_pipeline ext1 = {
		.dcp_index = 2, .services_ready = true, .external = true,
	};
	struct dcp_fabric_pipeline ext0 = {
		.dcp_index = 1, .services_ready = true, .external = true,
	};
	struct dcp_fabric_pipeline unindexed = {
		.dcp_index = 0, .services_ready = true, .external = true,
	};
	struct dcp_fabric_pipeline bound = {
		.bound = true, .crtc_index = 10, .has_fixed = true,
		.lent_active = true, .services_ready = true,
	};
	struct dcp_fabric_route r_ext0 = { .pipeline = &ext0 };
	struct dcp_fabric_route r_ext1 = { .pipeline = &ext1, .next = &r_ext0 };
	struct dcp_fabric_port port = { .routes = &r_ext1 };
	struct dcp_fabric_policy policy = {};
	int error = -1;

	/* Unindexed unbound preserves UINT_MAX - 1 contract. */
	assert(dcp_fabric_score(&unindexed, &policy) == UINT_MAX - 1);
	/* Bound always beats unbound; lower dcp_index beats higher dcp_index. */
	assert(dcp_fabric_score(&bound, &policy) < dcp_fabric_score(&ext0, &policy));
	assert(dcp_fabric_score(&ext0, &policy) < dcp_fabric_score(&ext1, &policy));
	assert(dcp_fabric_score(&ext1, &policy) < dcp_fabric_score(&unindexed, &policy));

	/* Even with ext1 ahead of ext0 in port->routes, free_route picks ext0. */
	assert(dcp_fabric_free_route(&port, &policy) == &r_ext0);

	/* Even when port->preferred remembers ext1 from an earlier 2-monitor session. */
	port.preferred = &r_ext1;
	assert(dcp_fabric_free_route(&port, &policy) == &r_ext0);

	/* Same under dual_stream = true (adopted T8132 has dual-named DPIN wiring). */
	policy.dual_stream = true;
	assert(dcp_fabric_free_route(&port, &policy) == &r_ext0);
	policy.dual_stream = false;

	/* Tunnel candidate also prefers ext0 over ext1 without overflowing score. */
	assert(dcp_fabric_tunnel_candidate(&port, &policy, NULL, false, 0, false, &error) == &r_ext0);
	assert(error == 0);

	/* Once ext0 is owned, ext1 is selected for a second display. */
	ext0.owned = true;
	assert(dcp_fabric_free_route(&port, &policy) == &r_ext1);
	puts("PASS unbound dcp_index scoring and preferred-route upgrade");
}

static void test_route_insert_order(void)
{
	struct device_node np0 = { .full_name = "dcp@286e00000" };
	struct device_node np1 = { .full_name = "dcp@48ae00000" };
	struct device_node np_a = { .full_name = "dcp@100000000" };
	struct device_node np_b = { .full_name = "dcp@200000000" };
	struct device dev0 = { .of_node = &np0 }, dev1 = { .of_node = &np1 };
	struct device dev_a = { .of_node = &np_a }, dev_b = { .of_node = &np_b };
	struct apple_dcp dcp0 = { .dev = &dev0, .index = 1 };
	struct apple_dcp dcp1 = { .dev = &dev1, .index = 2 };
	struct apple_dcp dcp_a = { .dev = &dev_a, .index = 0 };
	struct apple_dcp dcp_b = { .dev = &dev_b, .index = 0 };
	struct apple_dcp_typec_route r0 = { .dcp = &dcp0 };
	struct apple_dcp_typec_route r1 = { .dcp = &dcp1 };
	struct apple_dcp_typec_route ra = { .dcp = &dcp_a };
	struct apple_dcp_typec_route rb = { .dcp = &dcp_b };
	struct apple_dcp_typec_port port;
	struct apple_dcp_typec_route *cur;

	/* Async probe race: dispext1 (index 2) registers before dispext0 (index 1). */
	INIT_LIST_HEAD(&port.routes);
	dcp_typec_route_insert(&port, &r1);
	dcp_typec_route_insert(&port, &r0);
	cur = list_first_entry(&port.routes, struct apple_dcp_typec_route, port_link);
	assert(cur == &r0);
	cur = list_next_entry(cur, port_link);
	assert(cur == &r1);

	/* 3-element insertion: head, middle, and tail positions (2, 4, 1, 3 -> 1, 2, 3, 4). */
	{
		struct device_node np2 = { .full_name = "dcp@500000000" };
		struct device_node np3 = { .full_name = "dcp@600000000" };
		struct device dev2 = { .of_node = &np2 }, dev3 = { .of_node = &np3 };
		struct apple_dcp dcp2 = { .dev = &dev2, .index = 3 };
		struct apple_dcp dcp3 = { .dev = &dev3, .index = 4 };
		struct apple_dcp_typec_route r2 = { .dcp = &dcp2 };
		struct apple_dcp_typec_route r3 = { .dcp = &dcp3 };

		INIT_LIST_HEAD(&port.routes);
		dcp_typec_route_insert(&port, &r1); /* [2] */
		dcp_typec_route_insert(&port, &r3); /* tail: [2, 4] */
		dcp_typec_route_insert(&port, &r0); /* head: [1, 2, 4] */
		dcp_typec_route_insert(&port, &r2); /* middle: [1, 2, 3, 4] */
		cur = list_first_entry(&port.routes, struct apple_dcp_typec_route, port_link);
		assert(cur == &r0);
		cur = list_next_entry(cur, port_link);
		assert(cur == &r1);
		cur = list_next_entry(cur, port_link);
		assert(cur == &r2);
		cur = list_next_entry(cur, port_link);
		assert(cur == &r3);
	}

	/* Equal dcp->index (0): deterministic device-tree name order regardless of probe order. */
	INIT_LIST_HEAD(&port.routes);
	dcp_typec_route_insert(&port, &rb);
	dcp_typec_route_insert(&port, &ra);
	cur = list_first_entry(&port.routes, struct apple_dcp_typec_route, port_link);
	assert(cur == &ra);
	cur = list_next_entry(cur, port_link);
	assert(cur == &rb);

	puts("PASS dcp_typec_route_insert deterministic dcp->index and DT order");
}

int main(void)
{
	test_unbound_dcp_index_scoring();
	test_route_insert_order();
	return 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mutation',
                        choices=('unbound-flat-score', 'route-insert-tail',
                                 'no-unbound-dual-stream-upgrade'))
    args = parser.parse_args()

    core_funcs = {name: extract(CORE, name) for name in CORE_NAMES}
    insert_fn = extract(FABRIC, 'dcp_typec_route_insert')

    if args.mutation == 'unbound-flat-score':
        old = 'if (pipeline->dcp_index)'
        new = 'if (false && pipeline->dcp_index)'
        assert old in core_funcs['dcp_fabric_score']
        core_funcs['dcp_fabric_score'] = core_funcs['dcp_fabric_score'].replace(old, new, 1)
    elif args.mutation == 'no-unbound-dual-stream-upgrade':
        old = 'if ((!policy->dual_stream || !last->pipeline->bound) && best &&'
        new = 'if (!policy->dual_stream && best &&'
        assert old in core_funcs['dcp_fabric_free_route']
        core_funcs['dcp_fabric_free_route'] = core_funcs['dcp_fabric_free_route'].replace(
            old, new, 1)
    elif args.mutation == 'route-insert-tail':
        old = 'list_for_each_entry(pos, &port->routes, port_link) {'
        new = 'if (0) list_for_each_entry(pos, &port->routes, port_link) {'
        assert old in insert_fn
        insert_fn = insert_fn.replace(old, new, 1)
        insert_fn = insert_fn.replace(
            'list_add_tail(&route->port_link, &pos->port_link);',
            'list_add_tail(&route->port_link, &port->routes);',
            1,
        )

    code = (
        SHIM
        + strip_header(HEADER)
        + '\n'.join(core_funcs[name] for name in CORE_NAMES)
        + '\n'
        + insert_fn
        + '\n'
        + TESTS
    )
    with tempfile.TemporaryDirectory(prefix='dcp-fabric-unbound-') as directory:
        src = Path(directory) / 'test.c'
        binary = Path(directory) / 'test'
        src.write_text(code)
        subprocess.run(
            ['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', str(src), '-o', str(binary)],
            check=True,
        )
        run = subprocess.run([str(binary)])
        if run.returncode:
            raise SystemExit(1)


if __name__ == '__main__':
    main()
