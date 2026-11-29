#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only OR MIT
"""Run the brcmfmac msgbuf packet-id slot code against observing stubs.

The production claim, fill, publish, completion and teardown functions are
compiled with stubbed DMA, atomics and skbs. The cases check that a TX or RX
slot is published READY only after all of its fields are written, with a
release store; that a completion reads the slot only after an acquire load
of READY; and that a completion arriving while the slot is still RESERVED
(between claim and publish) neither returns a frame nor frees the previous
one, and leaves the slot and its buffer with their owner.
"""
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
DRIVER = ROOT / 'drivers/net/wireless/broadcom/brcm80211/brcmfmac'


def block_end(source, opening):
    depth = 1
    end = opening + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return end


def function(source, name):
    match = re.search(r'^static [^;{]*?\b' + name + r'\([^;]*?\)\s*\{', source, re.M)
    if not match:
        raise ValueError('Missing function ' + name)
    end = block_end(source, source.index('{', match.start()))
    return source[match.start():end] + '\n'


def struct(source, name):
    match = re.search(r'^struct ' + name + r' \{', source, re.M)
    if not match:
        raise ValueError('Missing struct ' + name)
    end = block_end(source, source.index('{', match.start()))
    return source[match.start():end] + ';\n'


PREFIX = r'''
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t dma_addr_t;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); abort(); } } while (0)
#define container_of(p,t,m) ((t *)((char *)(p)-offsetof(t,m)))
#define min(a,b) ((a) < (b) ? (a) : (b))
#define brcmf_err(...) (errors++)
#define WARN_ON_ONCE(c) ((c) ? (warns++, 1) : 0)
#define BITS_PER_LONG 64
static int errors, warns;
enum dma_data_direction { DMA_BIDIRECTIONAL, DMA_TO_DEVICE, DMA_FROM_DEVICE };
struct device { int unused; };
typedef struct { int unused; } spinlock_t;
#define spin_lock_irqsave(l,f) ((void)(l),(f)=0)
#define spin_unlock_irqrestore(l,f) ((void)(l),(void)(f))
static void __set_bit(u32 b, unsigned long *p) { p[b / BITS_PER_LONG] |= 1UL << (b % BITS_PER_LONG); }
static bool __test_and_clear_bit(u32 b, unsigned long *p)
{ bool was = p[b / BITS_PER_LONG] >> (b % BITS_PER_LONG) & 1; p[b / BITS_PER_LONG] &= ~(1UL << (b % BITS_PER_LONG)); return was; }
static bool test_bit(u32 b, unsigned long *p) { return p[b / BITS_PER_LONG] >> (b % BITS_PER_LONG) & 1; }

struct sk_buff { u32 len; u8 *data; int freed; };
static int skb_frees;
static void brcmu_pkt_buf_free_skb(struct sk_buff *s) { if (s) { CHECK(!s->freed); s->freed = 1; skb_frees++; } }
static struct sk_buff rx_skbs[8]; static u8 rx_mem[8][256]; static int rx_next;
static struct sk_buff *brcmu_pkt_buf_get_skb(u32 len)
{ struct sk_buff *s = &rx_skbs[rx_next]; s->data = rx_mem[rx_next++]; s->len = len; return s; }

/* Atomics: every access is observed. */
typedef struct { int counter; } atomic_t;
static bool in_completion;
static int releases, acquires;
static void on_publish(atomic_t *a);
static int atomic_read(const atomic_t *a) { CHECK(!in_completion); return a->counter; }
static int atomic_read_acquire(const atomic_t *a) { acquires++; return a->counter; }
static void atomic_set(atomic_t *a, int v) { (void)a; (void)v; CHECK(!"plain store to a slot state"); }
static void atomic_set_release(atomic_t *a, int v) { a->counter = v; releases++; if (v == 2) on_publish(a); }
static int atomic_cmpxchg(atomic_t *a, int o, int n) { int c = a->counter; if (c == o) a->counter = n; return c; }

/* DMA: the hook runs between claim and publish, as an IRQ could. */
static void (*mid_fill)(void);
static void dma_sync_single_for_device(struct device *d, dma_addr_t a, u32 l, int dir)
{ (void)d; (void)a; (void)l; (void)dir; if (mid_fill) { void (*f)(void) = mid_fill; mid_fill = NULL; f(); } }
static void dma_sync_single_for_cpu(struct device *d, dma_addr_t a, u32 l, int dir)
{ (void)d; (void)a; (void)l; (void)dir; }
'''

MAIN = r'''
#define NBUF 4
static struct device dev;
static u8 chunk[NBUF][64];
static void *chunk_cpu[NBUF]; static dma_addr_t chunk_dma[NBUF];
static u32 freelist[NBUF]; static unsigned long busy[1];
static struct brcmf_msgbuf_pool pool;
static struct brcmf_msgbuf_pktid slots[4];
static struct brcmf_msgbuf_pktids ids;

static void setup(void)
{
	memset(&pool, 0, sizeof(pool)); memset(slots, 0, sizeof(slots)); busy[0] = 0;
	pool.dev = &dev; pool.buf_size = 64; pool.chunk_size = 64; pool.bufs_per_chunk = 1;
	pool.nr_chunks = NBUF; pool.chunk_cpu = chunk_cpu; pool.chunk_dma = chunk_dma;
	pool.free = freelist; pool.busy = busy;
	for (int i = 0; i < NBUF; i++) {
		chunk_cpu[i] = chunk[i]; chunk_dma[i] = 0x1000 * (i + 1);
		freelist[i] = NBUF - 1 - i;
	}
	pool.nr_free = NBUF;
	ids = (struct brcmf_msgbuf_pktids){ 4, 3, DMA_TO_DEVICE, slots };
}

/* A slot is published READY only when every field the completion reads is in. */
static struct sk_buff *expect_skb;
static void on_publish(atomic_t *a)
{
	struct brcmf_msgbuf_pktid *p = container_of(a, struct brcmf_msgbuf_pktid, allocated);
	CHECK(p->pool == &pool);
	CHECK(p->physaddr == brcmf_msgbuf_buf_dma(&pool, p->buf));
	CHECK(test_bit(p->buf, pool.busy));
	CHECK(p->skb == expect_skb);
}

static struct sk_buff *complete_tx(u32 idx)
{
	struct sk_buff *s;
	int acq = acquires;
	in_completion = true;
	s = brcmf_msgbuf_get_pktid(&ids, idx);
	in_completion = false;
	CHECK(acquires == acq + 1);
	return s;
}

static struct sk_buff *complete_rx(u32 idx)
{
	struct sk_buff *s;
	int acq = acquires;
	in_completion = true;
	s = brcmf_msgbuf_get_rx_pktid(&ids, idx, 0, 8);
	in_completion = false;
	CHECK(acquires == acq + 1);
	return s;
}

static u32 filling;
static struct sk_buff *stray_result;
static int stray_calls;
static void stray_completion(void)
{
	/* The firmware names the packet id the TX worker is filling. */
	struct brcmf_msgbuf_pktid *p = &slots[filling];
	u32 nr_free = pool.nr_free;
	stray_calls++;
	CHECK(p->allocated.counter == BRCMF_MSGBUF_PKTID_RESERVED);
	stray_result = complete_tx(filling);
	CHECK(stray_result == NULL);
	CHECK(p->allocated.counter == BRCMF_MSGBUF_PKTID_RESERVED);
	CHECK(pool.nr_free == nr_free);
}

static void stray_rx_completion(void)
{
	struct brcmf_msgbuf_pktid *p = &slots[filling];
	u32 nr_free = pool.nr_free;
	stray_calls++;
	CHECK(p->allocated.counter == BRCMF_MSGBUF_PKTID_RESERVED);
	CHECK(complete_rx(filling) == NULL);
	CHECK(p->allocated.counter == BRCMF_MSGBUF_PKTID_RESERVED);
	CHECK(pool.nr_free == nr_free);
}

int main(void)
{
	u8 payload[16] = "0123456789abcde";
	struct sk_buff a = { 16, payload, 0 }, b = { 16, payload, 0 };
	dma_addr_t phys;
	u32 idx, idx2;

	/* Plain post and completion. */
	setup();
	expect_skb = &a;
	CHECK(brcmf_msgbuf_alloc_tx_pktid(&ids, &pool, &a, 4, &phys, &idx) == 0);
	CHECK(slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_READY);
	CHECK(!memcmp(chunk[slots[idx].buf], payload + 4, 12));
	CHECK(complete_tx(idx) == &a);
	CHECK(slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_FREE);
	CHECK(slots[idx].skb == NULL && pool.nr_free == NBUF);
	/* A second completion for the same id is refused. */
	errors = 0;
	CHECK(complete_tx(idx) == NULL && errors == 1 && pool.nr_free == NBUF);

	/* Completion during reservation: the same slot is reused for b, and the
	 * firmware completes its id while b is being copied in. Neither a nor b
	 * may come back, and the slot and buffer stay with the TX worker. */
	ids.last_allocated_idx = idx ? idx - 1 : 3;
	filling = idx;
	mid_fill = stray_completion;
	expect_skb = &b;
	warns = 0;
	CHECK(brcmf_msgbuf_alloc_tx_pktid(&ids, &pool, &b, 0, &phys, &idx2) == 0);
	CHECK(idx2 == idx && stray_calls == 1 && warns == 1);
	CHECK(slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_READY);
	/* The real completion then returns b exactly once. */
	CHECK(complete_tx(idx) == &b);
	CHECK(pool.nr_free == NBUF && slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_FREE);

	/* Teardown frees only published frames, never a reserved slot's. */
	setup();
	expect_skb = &a; a.freed = 0;
	CHECK(brcmf_msgbuf_alloc_tx_pktid(&ids, &pool, &a, 0, &phys, &idx) == 0);
	CHECK(brcmf_msgbuf_claim_pktid(&ids, &idx2) == 0 && idx2 != idx);
	slots[idx2].skb = &b; b.freed = 0;		/* stale pointer in a reserved slot */
	skb_frees = 0;
	{
		struct brcmf_msgbuf_pktid *arr = malloc(sizeof(slots));
		struct brcmf_msgbuf_pktids *p = malloc(sizeof(*p));
		memcpy(arr, slots, sizeof(slots));
		*p = ids; p->array = arr;
		brcmf_msgbuf_release_array(p);
	}
	CHECK(skb_frees == 1 && a.freed && !b.freed);

	/* RX slots follow the same states. */
	setup();
	ids.direction = DMA_FROM_DEVICE;
	expect_skb = NULL;
	CHECK(brcmf_msgbuf_alloc_rx_pktid(&ids, &pool, 2, &phys, &idx) == 0);
	CHECK(slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_READY);
	CHECK(complete_rx(idx) != NULL);
	CHECK(slots[idx].allocated.counter == BRCMF_MSGBUF_PKTID_FREE && pool.nr_free == NBUF);
	ids.last_allocated_idx = idx ? idx - 1 : 3;
	filling = idx;
	mid_fill = stray_rx_completion;
	CHECK(brcmf_msgbuf_alloc_rx_pktid(&ids, &pool, 2, &phys, &idx2) == 0);
	CHECK(idx2 == idx && stray_calls == 2);
	CHECK(complete_rx(idx) != NULL && pool.nr_free == NBUF);

	printf("msgbuf pktid: all cases passed (%d release, %d acquire)\n", releases, acquires);
	return 0;
}
'''

NAMES = ['brcmf_msgbuf_claim_pktid', 'brcmf_msgbuf_buf_dma', 'brcmf_msgbuf_buf_cpu',
         'brcmf_msgbuf_buf_get', 'brcmf_msgbuf_buf_put', 'brcmf_msgbuf_alloc_rx_pktid',
         'brcmf_msgbuf_alloc_tx_pktid', 'brcmf_msgbuf_get_rx_pktid', 'brcmf_msgbuf_get_pktid']

MUTATIONS = {
    # Publish at claim time, before the fields are written.
    'publish-at-claim': ('BRCMF_MSGBUF_PKTID_RESERVED) ==', 'BRCMF_MSGBUF_PKTID_READY) =='),
    # Treat a reserved slot as ready in the TX completion.
    'reserved-is-ready': ('\tcase BRCMF_MSGBUF_PKTID_READY:\n\t\tbreak;\n\tcase BRCMF_MSGBUF_PKTID_RESERVED:\n\t\t/*',
                          '\tcase BRCMF_MSGBUF_PKTID_READY:\n\tcase BRCMF_MSGBUF_PKTID_RESERVED:\n\t\tbreak;\n\t\t/*'),
    # Plain load of the slot state in the TX completion.
    'plain-read': ('\tskb = pktid->skb;\n\tpool = pktid->pool;',
                   '\tskb = pktid->skb;\n\t(void)atomic_read(&pktid->allocated);\n\tpool = pktid->pool;'),
    # Publish the TX slot before its skb is stored.
    'publish-before-skb': ('\tpktid->skb = skb;\n\tpktid->pool = pool;\n\tpktid->buf = buf;\n\t/* Publish',
                           '\tatomic_set_release(&pktid->allocated, BRCMF_MSGBUF_PKTID_READY);\n\tpktid->skb = skb;\n\tpktid->pool = pool;\n\tpktid->buf = buf;\n\t/* Publish'),
    # Teardown frees whatever a claimed slot points at.
    'release-reserved': ('BRCMF_MSGBUF_PKTID_READY)\n\t\t\tbrcmu_pkt_buf_free_skb',
                         'BRCMF_MSGBUF_PKTID_READY || 1)\n\t\t\tbrcmu_pkt_buf_free_skb'),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path)
    parser.add_argument('--mutation', choices=sorted(MUTATIONS))
    args = parser.parse_args()

    source = (DRIVER / 'msgbuf.c').read_text()
    states = ''.join(re.findall(r'^#define BRCMF_MSGBUF_PKTID_\w+\s+\d+\n', source, re.M))
    if len(states.splitlines()) != 3:
        raise SystemExit('missing BRCMF_MSGBUF_PKTID_* states')
    structs = ''.join(struct(source, n) for n in
                      ('brcmf_msgbuf_pool', 'brcmf_msgbuf_pktid', 'brcmf_msgbuf_pktids'))
    body = ''.join(function(source, n) for n in NAMES)
    release = function(source, 'brcmf_msgbuf_release_array').replace('kfree(', 'free(')
    body += release
    if args.mutation:
        old, new = MUTATIONS[args.mutation]
        if body.count(old) != 1:
            raise SystemExit(f'mutation {args.mutation} does not apply')
        body = body.replace(old, new)
    # The test reads atomic state directly; the code under test may not.
    code = (PREFIX + states + structs.replace('atomic_t  allocated', 'atomic_t allocated')
            + body + MAIN)

    def run(out):
        out.mkdir(parents=True, exist_ok=True)
        src = out / 'pktid.c'
        src.write_text(code)
        exe = out / 'pktid'
        subprocess.run(['clang', '-std=gnu11', '-O1', '-g', '-Wall', '-Wno-unused-function',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        str(src), '-o', str(exe)], check=True)
        result = subprocess.run([str(exe)], capture_output=True, text=True)
        receipt = {'exit': result.returncode, 'stdout': result.stdout, 'stderr': result.stderr,
                   'limits': 'Observing host stubs, single-threaded; the IRQ is modelled at the '
                             'DMA sync inside the fill, not as a concurrent CPU.'}
        (out / 'results.json').write_text(json.dumps(receipt, indent=2) + '\n')
        print(json.dumps(receipt))
        return result.returncode

    if args.out:
        raise SystemExit(run(args.out))
    with tempfile.TemporaryDirectory(prefix='brcmf-msgbuf-pktid-') as temp:
        raise SystemExit(run(Path(temp)))


if __name__ == '__main__':
    main()
