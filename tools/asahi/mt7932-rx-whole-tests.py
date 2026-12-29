#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the driver's RX drain with two four-slot rings."""
import argparse
from pathlib import Path
import subprocess

DRIVER = Path(__file__).resolve().parents[2] / 'drivers/net/wireless/mediatek/mt7932'
MODEL = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef uint8_t u8;
typedef uint32_t u32;
#define BIT(n) (1U << (n))
#define DONE BIT(31)
#define MT7932_RX_CAPACITY 2352
#define RX_STRIDE 2368
#define READ_ONCE(x) (x)
#define le32_to_cpu(x) (x)
#define dma_rmb() ((void)0)
#define dma_wmb() ((void)0)
#define dev_err_ratelimited(...) ((void)0)
#define dev_err(...) ((void)0)
#define W 0
struct mt7932_ring {
	struct { u32 control; } desc[4];
	u8 buffers[4 * RX_STRIDE];
	unsigned head, tail, count, reg;
	bool partial, rx_failed;
};
struct mt7932 {
	struct mt7932_ring rx[2];
	unsigned rx_ring_records[2], waiting;
	bool runtime_epoch, ram_config;
};
static struct mt7932 m;
static unsigned reposted, received, writes;

/* The normal driver: none of the mac80211 station's own ways is taken. */
#define mt_sta_enabled(dev) false
#define mt_sta_rx_piece(...) false
#define mt_sta_rx_fault(dev) assert(false)

static void mt_receive(struct mt7932 *dev, const u8 *data, unsigned length, unsigned ring)
{
	assert(dev == &m && length == 64 && ring < 2);
	received++;
}
static void mt_rx_post(struct mt7932_ring *q, unsigned index)
{
	assert(index == q->tail);
	q->desc[index].control = 0;
	reposted++;
}
static void mt_write(struct mt7932 *dev, unsigned reg, unsigned index)
{
	assert(dev == &m && reg == 8 && index < 4);
	writes++;
}
@DRAIN@
static void push(unsigned ring, bool last, unsigned length)
{
	struct mt7932_ring *q = &m.rx[ring];

	q->desc[q->tail].control = DONE | (length << 16) | (last ? BIT(30) : 0);
	mt_rx_drain(&m, q);
	assert(writes == reposted && writes == m.rx_ring_records[0] + m.rx_ring_records[1]);
}
int main(void)
{
	m.runtime_epoch = true;
	m.rx[0].count = m.rx[1].count = 4;
	push(0, true, 64);
	assert(received == 1);
	for (unsigned n = 2; n <= 9; n++) {
		unsigned before = received;

		for (unsigned i = 1; i < n; i++) {
			push(0, false, MT7932_RX_CAPACITY);
			assert(m.rx[0].partial && received == before);
			push(1, true, 64);
			assert(received == ++before);
		}
		push(0, true, 581);
		assert(!m.rx[0].partial && received == before);
		push(0, true, 64);
		assert(received == before + 1);
	}
	unsigned before = received;
	push(0, false, 2353);
	push(0, false, 0);
	push(0, true, 64);
	assert(received == before);
	push(0, false, 2352);
	assert(m.rx[0].partial);
	/* Fresh descriptors after a full rebuild. */
	struct mt7932_ring *q = &m.rx[0];
	@RESET@
	push(0, true, 64);
	assert(received == before + 1);
	/* Two complete packets around a split one in a single poll. */
	for (unsigned i = 0; i < 4; i++)
		q->desc[(q->tail + i) % 4].control = DONE | (64U << 16) |
						      (i == 1 ? 0 : BIT(30));
	mt_rx_drain(&m, q);
	assert(received == before + 3 && !q->partial);
	printf("PASS %u posted, %u received, %u writes\n", reposted, received, writes);
}
"""


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--out', type=Path, required=True)
    out = parser.parse_args().out.resolve()
    out.mkdir(parents=True, exist_ok=True)
    source = (DRIVER / 'mt7932.c').read_text()
    recovery = (DRIVER / 'recovery.c').read_text()
    start = source.rindex('static void mt_rx_drain(')
    drain = source[start:source.index('\n}', start) + 2]
    start = recovery.index('q->partial = false;')
    reset = recovery[start:recovery.index('q->queued =', start)]
    assert 'q->partial = false;' in source[:source.index('q->count = count;')]
    cfile = out / 'rx.c'
    cfile.write_text(MODEL.replace('@DRAIN@', drain).replace('@RESET@', reset))
    binary = out / 'rx'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Werror', str(cfile),
                    '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)


if __name__ == '__main__':
    main()
