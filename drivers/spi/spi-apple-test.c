// SPDX-License-Identifier: GPL-2.0
/*
 * KUnit tests for the Apple SPI controller's interrupt handler, which moves
 * the FIFO data of an interrupt-driven transfer itself. The registers are a
 * block of ordinary memory, so each test sets the FIFO levels and interrupt
 * flags the handler will read and checks what it leaves behind.
 *
 * Included by spi-apple.c.
 */

#include <kunit/device.h>
#include <kunit/static_stub.h>
#include <kunit/test.h>
#include <linux/delay.h>
#include <linux/workqueue.h>

#define APPLE_SPI_TEST_REGS	0x200

static struct apple_spi *apple_spi_test_init(struct kunit *test)
{
	struct apple_spi *spi;
	void *regs;

	spi = kunit_kzalloc(test, sizeof(*spi), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, spi);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);
	spi->bytes_per_word = 1;
	return spi;
}

static void apple_spi_test_fifo_level(struct apple_spi *spi, u32 tx, u32 rx)
{
	reg_write(spi, APPLE_SPI_FIFOSTAT,
		  FIELD_PREP(APPLE_SPI_FIFOSTAT_LEVEL_TX, tx) |
		  FIELD_PREP(APPLE_SPI_FIFOSTAT_LEVEL_RX, rx));
}

/* A transmit threshold interrupt refills the FIFO without the thread. */
static void apple_spi_test_irq_refills_tx(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 *buf = kunit_kzalloc(test, 40, GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	for (i = 0; i < 40; i++)
		buf[i] = i;

	/* 16 words primed, 8 of them already shifted out. */
	spi->active = true;
	spi->tx_ptr = buf + 16;
	spi->remaining_tx = 24;
	spi->xfer_flags = APPLE_SPI_XFER_TXCOMPLETE;
	apple_spi_test_fifo_level(spi, 8, 0);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, spi->remaining_tx, 16);
	KUNIT_EXPECT_PTR_EQ(test, spi->tx_ptr, (const void *)(buf + 24));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 23);
	KUNIT_EXPECT_TRUE(test, spi->active);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), APPLE_SPI_FIFO_TXTHRESH);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), APPLE_SPI_XFER_TXCOMPLETE);
}

/* A receive threshold interrupt drains the FIFO into the buffer. */
static void apple_spi_test_irq_drains_rx(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 *buf = kunit_kzalloc(test, 20, GFP_KERNEL);
	int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);
	spi->active = true;
	spi->rx_ptr = buf;
	spi->remaining_rx = 20;
	spi->xfer_flags = APPLE_SPI_XFER_RXCOMPLETE;
	apple_spi_test_fifo_level(spi, 0, 8);
	reg_write(spi, APPLE_SPI_RXDATA, 0xa5);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_RXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, spi->remaining_rx, 12);
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0xa5);
	KUNIT_EXPECT_EQ(test, buf[8], 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), APPLE_SPI_FIFO_RXTHRESH);
}

/* With one half complete, only the other half's interrupt stays enabled. */
static void apple_spi_test_irq_waits_for_both_halves(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 both = APPLE_SPI_XFER_TXCOMPLETE | APPLE_SPI_XFER_RXCOMPLETE;

	spi->active = true;
	spi->xfer_flags = both;
	reg_write(spi, APPLE_SPI_IE_XFER, both);
	reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, spi->xfer_flags, APPLE_SPI_XFER_RXCOMPLETE);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), APPLE_SPI_XFER_RXCOMPLETE);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0);
	KUNIT_EXPECT_TRUE(test, spi->active);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));
}

/* The thread is woken once, when both halves of the transfer are over. */
static void apple_spi_test_irq_completes_transfer(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 both = APPLE_SPI_XFER_TXCOMPLETE | APPLE_SPI_XFER_RXCOMPLETE;

	spi->active = true;
	spi->xfer_flags = both;
	reg_write(spi, APPLE_SPI_IE_XFER, both);
	reg_write(spi, APPLE_SPI_IF_XFER, both);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, spi->xfer_flags, 0);
	KUNIT_EXPECT_FALSE(test, spi->active);
	KUNIT_EXPECT_TRUE(test, completion_done(&spi->done));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0);
}

/* A flag whose interrupt is disabled is not ours to handle. */
static void apple_spi_test_irq_ignores_disabled_flags(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);

	spi->active = true;
	spi->remaining_tx = 4;
	spi->xfer_flags = APPLE_SPI_XFER_TXCOMPLETE;
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, spi->remaining_tx, 4);
	KUNIT_EXPECT_EQ(test, spi->xfer_flags, APPLE_SPI_XFER_TXCOMPLETE);
	KUNIT_EXPECT_TRUE(test, spi->active);
}

/*
 * An interrupt that arrives after the thread gave up on the transfer
 * touches neither the buffers nor the completion, and is switched off.
 */
static void apple_spi_test_irq_after_timeout(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 *buf = kunit_kzalloc(test, 8, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, buf);
	spi->active = false;
	spi->rx_ptr = buf;
	spi->remaining_rx = 8;
	spi->xfer_flags = APPLE_SPI_XFER_RXCOMPLETE;
	apple_spi_test_fifo_level(spi, 0, 8);
	reg_write(spi, APPLE_SPI_RXDATA, 0x5a);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_RXTHRESH);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, spi->remaining_rx, 8);
	KUNIT_EXPECT_PTR_EQ(test, spi->rx_ptr, (void *)buf);
	KUNIT_EXPECT_EQ(test, buf[0], 0);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0);
}

/* The TX-only fallback masks the interrupt and leaves refill to the thread. */
static void apple_spi_test_irq_wakes_tx_thread(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 buf[32] = {};

	spi->active = true;
	spi->threaded_tx = true;
	spi->tx_ptr = buf;
	spi->remaining_tx = sizeof(buf);
	spi->xfer_flags = APPLE_SPI_XFER_TXCOMPLETE;
	apple_spi_test_fifo_level(spi, 8, 0);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, spi->active);
	KUNIT_EXPECT_EQ(test, spi->remaining_tx, sizeof(buf));
	KUNIT_EXPECT_TRUE(test, completion_done(&spi->done));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0);
}

/*
 * Wide-word packing selects 32-bit or 16-bit FIFO words only for 8-bit
 * MSB-first transfers longer than one FIFO. Short, odd, LSB-first and
 * explicitly wide transfers stay unpacked.
 */
static void apple_spi_test_pack_bytes_selection(struct kunit *test)
{
	struct spi_device dev = { .mode = SPI_CPHA };
	struct spi_transfer xfer = { .bits_per_word = 8, .len = 16384 };

	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 4U);

	xfer.len = 29184;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 4U);

	xfer.len = 34;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 2U);

	/* Negative controls: short, odd, LSB-first, and explicit wide words. */
	xfer.len = APPLE_SPI_FIFO_DEPTH;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 0U);

	xfer.len = 23;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 0U);

	xfer.len = 16384;
	dev.mode = SPI_CPHA | SPI_LSB_FIRST;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 0U);

	dev.mode = 0;
	xfer.bits_per_word = 16;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 0U);

	xfer.bits_per_word = 32;
	KUNIT_EXPECT_EQ(test, apple_spi_pack_bytes(&dev, &xfer), 0U);
}

/*
 * A 128-byte RX transfer packed into 32-bit words drains in 4 threshold
 * IRQs (32 bytes per IRQ) instead of 16, preserving MSB-first byte order
 * even into an unaligned buffer.
 */
static void apple_spi_test_irq_packed_rx_reduces_irqs(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 *raw = kunit_kzalloc(test, 130, GFP_KERNEL);
	u8 *buf;
	unsigned int irqs = 0;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, raw);
	buf = raw + 1; /* intentionally unaligned */

	spi->active = true;
	spi->bytes_per_word = 4;
	spi->pack_be = true;
	spi->rx_ptr = buf;
	spi->remaining_rx = 128 / 4;
	spi->xfer_flags = APPLE_SPI_XFER_RXCOMPLETE;
	reg_write(spi, APPLE_SPI_RXDATA, 0x11223344);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_RXCOMPLETE);

	while (spi->remaining_rx) {
		apple_spi_test_fifo_level(spi, 0, APPLE_SPI_FIFO_DEPTH / 2);
		reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_RXTHRESH);
		KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
		irqs++;
	}

	KUNIT_EXPECT_EQ(test, irqs, 4U);
	KUNIT_EXPECT_EQ(test, spi->remaining_rx, 0U);
	KUNIT_EXPECT_PTR_EQ(test, spi->rx_ptr, (void *)(buf + 128));
	KUNIT_EXPECT_EQ(test, raw[0], 0);
	KUNIT_EXPECT_EQ(test, raw[129], 0);
	for (i = 0; i < 128; i += 4) {
		KUNIT_EXPECT_EQ(test, buf[i + 0], 0x11);
		KUNIT_EXPECT_EQ(test, buf[i + 1], 0x22);
		KUNIT_EXPECT_EQ(test, buf[i + 2], 0x33);
		KUNIT_EXPECT_EQ(test, buf[i + 3], 0x44);
	}
}

/*
 * Packed 32-bit and 16-bit TX refills emit big-endian words so MSB-first
 * serialization matches byte-by-byte transmission. Unpacked native 32-bit
 * transfers remain in host word order.
 */
static void apple_spi_test_packed_tx_and_native_word_order(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	const u8 bytes[9] = { 0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0x12, 0x34, 0x56, 0x78 };
	const void *ptr;
	u32 left;
	u32 native_word = 0xdeadbeef;

	/* Packed 32-bit BE from an unaligned buffer. */
	spi->pack_be = true;
	ptr = bytes + 1;
	left = 2;
	apple_spi_test_fifo_level(spi, APPLE_SPI_FIFO_DEPTH - 1, 0);
	apple_spi_tx(spi, &ptr, &left, 4);
	KUNIT_EXPECT_EQ(test, left, 1U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0xaabbccddU);
	apple_spi_tx(spi, &ptr, &left, 4);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0x12345678U);

	/* Packed 16-bit BE from an unaligned buffer. */
	ptr = bytes + 1;
	left = 1;
	apple_spi_test_fifo_level(spi, APPLE_SPI_FIFO_DEPTH - 1, 0);
	apple_spi_tx(spi, &ptr, &left, 2);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0xaabbU);

	/* Negative control: explicit 32-bit transfer keeps native host word order. */
	spi->pack_be = false;
	ptr = &native_word;
	left = 1;
	apple_spi_test_fifo_level(spi, APPLE_SPI_FIFO_DEPTH - 1, 0);
	apple_spi_tx(spi, &ptr, &left, 4);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0xdeadbeefU);
}

/*
 * When FIFOSTAT_LEVEL_RX reports more words than remain in the caller's
 * buffer, apple_spi_rx() must never write past the buffer end or advance
 * rx_ptr beyond the remaining capacity.
 */
static void apple_spi_test_rx_clamps_to_remaining(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 *buf = kunit_kzalloc(test, 32, GFP_KERNEL);
	void *ptr;
	u32 left;
	int i;

	KUNIT_ASSERT_NOT_NULL(test, buf);

	/* 1-byte mode: 6 words in FIFO, only 2 words of buffer left. */
	memset(buf, 0x55, 32);
	ptr = buf;
	left = 2;
	apple_spi_test_fifo_level(spi, 0, 6);
	reg_write(spi, APPLE_SPI_RXDATA, 0xa5);
	apple_spi_rx(spi, &ptr, &left, 1);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ptr, (void *)(buf + 2));
	KUNIT_EXPECT_EQ(test, buf[0], 0xa5);
	KUNIT_EXPECT_EQ(test, buf[1], 0xa5);
	for (i = 2; i < 8; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0x55);

	/* Packed 16-bit BE: 4 words in FIFO, only 1 word (2 bytes) left. */
	memset(buf, 0x55, 32);
	spi->pack_be = true;
	ptr = buf;
	left = 1;
	apple_spi_test_fifo_level(spi, 0, 4);
	reg_write(spi, APPLE_SPI_RXDATA, 0x1234);
	apple_spi_rx(spi, &ptr, &left, 2);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ptr, (void *)(buf + 2));
	KUNIT_EXPECT_EQ(test, buf[0], 0x12);
	KUNIT_EXPECT_EQ(test, buf[1], 0x34);
	for (i = 2; i < 10; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0x55);

	/* Packed 32-bit BE: 3 words in FIFO, only 1 word (4 bytes) left. */
	memset(buf, 0x55, 32);
	ptr = buf;
	left = 1;
	apple_spi_test_fifo_level(spi, 0, 3);
	reg_write(spi, APPLE_SPI_RXDATA, 0x11223344);
	apple_spi_rx(spi, &ptr, &left, 4);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ptr, (void *)(buf + 4));
	KUNIT_EXPECT_EQ(test, buf[0], 0x11);
	KUNIT_EXPECT_EQ(test, buf[3], 0x44);
	for (i = 4; i < 16; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0x55);

	/* Zero remaining capacity: extra FIFO words must not touch rx_ptr. */
	memset(buf, 0x55, 32);
	spi->pack_be = false;
	ptr = buf;
	left = 0;
	apple_spi_test_fifo_level(spi, 0, 4);
	reg_write(spi, APPLE_SPI_RXDATA, 0xaa);
	apple_spi_rx(spi, &ptr, &left, 1);
	KUNIT_EXPECT_EQ(test, left, 0U);
	KUNIT_EXPECT_PTR_EQ(test, ptr, (void *)buf);
	for (i = 0; i < 8; i++)
		KUNIT_EXPECT_EQ(test, buf[i], 0x55);
}

/*
 * FIFOSTAT_LEVEL_TX is an 8-bit field (0..255) while FIFO depth is 16.
 * A level above APPLE_SPI_FIFO_DEPTH must not underflow unsigned subtraction
 * and dump the remaining buffer into a full TX FIFO.
 */
static void apple_spi_test_tx_fifo_level_over_depth(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	const u8 buf[8] = { 0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80 };
	const void *ptr;
	u32 left;

	/* Level = FIFO_DEPTH + 1 (17). */
	ptr = buf;
	left = sizeof(buf);
	reg_write(spi, APPLE_SPI_TXDATA, 0);
	apple_spi_test_fifo_level(spi, APPLE_SPI_FIFO_DEPTH + 1, 0);
	apple_spi_tx(spi, &ptr, &left, 1);
	KUNIT_EXPECT_EQ(test, left, (u32)sizeof(buf));
	KUNIT_EXPECT_PTR_EQ(test, ptr, (const void *)buf);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0U);

	/* Level = 0xff (e.g., all-ones bus read fault). */
	ptr = buf;
	left = sizeof(buf);
	reg_write(spi, APPLE_SPI_TXDATA, 0);
	apple_spi_test_fifo_level(spi, 0xff, 0);
	apple_spi_tx(spi, &ptr, &left, 1);
	KUNIT_EXPECT_EQ(test, left, (u32)sizeof(buf));
	KUNIT_EXPECT_PTR_EQ(test, ptr, (const void *)buf);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXDATA), 0U);
}

/* apple_spi_init() masks all interrupts and clears latched W1C flags. */
static void apple_spi_test_init_clears_irqs(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);

	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);
	reg_write(spi, APPLE_SPI_IF_FIFO, 0);
	reg_write(spi, APPLE_SPI_IF_XFER, 0);

	apple_spi_init(spi);

	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IF_FIFO), ~0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IF_XFER), ~0U);
}

/* apple_spi_init() preserves cached mode_cfg (e.g. Mode 2 CPOL=1). */
static void apple_spi_test_init_preserves_mode_cfg(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 expected_cfg = FIELD_PREP(APPLE_SPI_CFG_FIFO_THRESH, APPLE_SPI_CFG_FIFO_THRESH_8B) |
			   FIELD_PREP(APPLE_SPI_CFG_MODE, APPLE_SPI_CFG_MODE_IRQ) |
			   FIELD_PREP(APPLE_SPI_CFG_WORD_SIZE, APPLE_SPI_CFG_WORD_SIZE_8B) |
			   APPLE_SPI_CFG_CPOL;

	spi->mode_cfg = APPLE_SPI_CFG_CPOL;
	apple_spi_init(spi);

	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CFG), expected_cfg);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_PIN), (u32)APPLE_SPI_PIN_CS);
}

/* Normal runtime resume with intact registers skips re-init and keeps Mode 2 + CS override. */
static void apple_spi_test_runtime_resume_skips_when_intact(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 cfg = FIELD_PREP(APPLE_SPI_CFG_FIFO_THRESH, APPLE_SPI_CFG_FIFO_THRESH_8B) |
		  FIELD_PREP(APPLE_SPI_CFG_MODE, APPLE_SPI_CFG_MODE_IRQ) |
		  FIELD_PREP(APPLE_SPI_CFG_WORD_SIZE, APPLE_SPI_CFG_WORD_SIZE_8B) |
		  APPLE_SPI_CFG_CPOL;

	spi->mode_cfg = APPLE_SPI_CFG_CPOL;
	spi->needs_init = false;
	reg_write(spi, APPLE_SPI_CFG, cfg);
	reg_write(spi, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_OVERRIDE_CS);
	reg_write(spi, APPLE_SPI_PIN, 0);

	apple_spi_runtime_resume_reinit(spi);

	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CFG), cfg);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_SHIFTCFG),
			(u32)APPLE_SPI_SHIFTCFG_OVERRIDE_CS);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_PIN), 0U);
	KUNIT_EXPECT_FALSE(test, spi->needs_init);
}

/* Runtime resume after genpd domain power loss (CFG reset to 0) re-inits with mode_cfg. */
static void apple_spi_test_runtime_resume_reinits_on_power_loss(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 expected_cfg = FIELD_PREP(APPLE_SPI_CFG_FIFO_THRESH, APPLE_SPI_CFG_FIFO_THRESH_8B) |
			   FIELD_PREP(APPLE_SPI_CFG_MODE, APPLE_SPI_CFG_MODE_IRQ) |
			   FIELD_PREP(APPLE_SPI_CFG_WORD_SIZE, APPLE_SPI_CFG_WORD_SIZE_8B) |
			   APPLE_SPI_CFG_CPOL;

	/* Registers are all zero (power-on reset) while needs_init is false. */
	spi->mode_cfg = APPLE_SPI_CFG_CPOL;
	spi->needs_init = false;
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	apple_spi_runtime_resume_reinit(spi);

	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CFG), expected_cfg);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_PIN), (u32)APPLE_SPI_PIN_CS);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0U);
	KUNIT_EXPECT_FALSE(test, spi->needs_init);
}

/* First runtime resume after system sleep/hibernation re-initializes once, keeping mode_cfg. */
static void apple_spi_test_runtime_resume_reinits_after_sleep(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	u32 expected_cfg = FIELD_PREP(APPLE_SPI_CFG_FIFO_THRESH, APPLE_SPI_CFG_FIFO_THRESH_8B) |
			   FIELD_PREP(APPLE_SPI_CFG_MODE, APPLE_SPI_CFG_MODE_IRQ) |
			   FIELD_PREP(APPLE_SPI_CFG_WORD_SIZE, APPLE_SPI_CFG_WORD_SIZE_8B) |
			   APPLE_SPI_CFG_CPOL;

	spi->mode_cfg = APPLE_SPI_CFG_CPOL;
	spi->needs_init = true;

	apple_spi_runtime_resume_reinit(spi);

	KUNIT_EXPECT_FALSE(test, spi->needs_init);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CFG), expected_cfg);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_PIN), (u32)APPLE_SPI_PIN_CS);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0U);

	/* A subsequent runtime resume with MODE_IRQ intact leaves registers alone. */
	reg_write(spi, APPLE_SPI_SHIFTCFG, APPLE_SPI_SHIFTCFG_OVERRIDE_CS);
	apple_spi_runtime_resume_reinit(spi);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_SHIFTCFG),
			(u32)APPLE_SPI_SHIFTCFG_OVERRIDE_CS);
}

struct apple_spi_irq_probe_ctx {
	unsigned int flush_calls;
	unsigned int sync_calls;
	unsigned int flush_seq;
	unsigned int sync_seq;
	unsigned int seq;
	bool done_at_flush;
	bool active_at_flush;
	u32 ie_xfer_at_flush;
	u32 ie_fifo_at_flush;
	bool active_at_sync;
	u32 ie_xfer_at_sync;
	u32 ie_fifo_at_sync;
};

static void apple_spi_test_irq_flush_stub(struct apple_spi *spi)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_irq_probe_ctx *ctx = test->priv;

	lockdep_assert_held(&spi->lock);
	ctx->flush_calls++;
	ctx->flush_seq = ++ctx->seq;
	ctx->done_at_flush = completion_done(&spi->done);
	ctx->active_at_flush = spi->active;
	ctx->ie_xfer_at_flush = reg_read(spi, APPLE_SPI_IE_XFER);
	ctx->ie_fifo_at_flush = reg_read(spi, APPLE_SPI_IE_FIFO);
	(void)readl(spi->regs + APPLE_SPI_IE_FIFO);
}

static void apple_spi_test_sync_irq_stub(struct apple_spi *spi)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_irq_probe_ctx *ctx = test->priv;

	lockdep_assert_not_held(&spi->lock);
	ctx->sync_calls++;
	ctx->sync_seq = ++ctx->seq;
	ctx->active_at_sync = spi->active;
	ctx->ie_xfer_at_sync = reg_read(spi, APPLE_SPI_IE_XFER);
	ctx->ie_fifo_at_sync = reg_read(spi, APPLE_SPI_IE_FIFO);
}

/*
 * Every handled IRQ path flushes posted IE/IF writes while holding spi->lock
 * and before signaling spi->done; IRQ_NONE skips the flush.
 */
static void apple_spi_test_irq_flushes_before_unlock_and_complete(struct kunit *test)
{
	struct apple_spi_irq_probe_ctx ctx = {};
	struct apple_spi *spi = apple_spi_test_init(test);
	u8 tx_buf[40] = {};

	test->priv = &ctx;
	kunit_activate_static_stub(test, apple_spi_irq_flush,
				   apple_spi_test_irq_flush_stub);

	/* 1. IRQ_NONE does not flush. */
	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 0U);

	/* 2. Mid-transfer refill flushes rearmed masks under spi->lock. */
	spi->active = true;
	spi->tx_ptr = tx_buf;
	spi->remaining_tx = 24;
	spi->xfer_flags = APPLE_SPI_XFER_TXCOMPLETE;
	apple_spi_test_fifo_level(spi, 8, 0);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 1U);
	KUNIT_EXPECT_FALSE(test, ctx.done_at_flush);
	KUNIT_EXPECT_TRUE(test, ctx.active_at_flush);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_flush, (u32)APPLE_SPI_XFER_TXCOMPLETE);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_flush, (u32)APPLE_SPI_FIFO_TXTHRESH);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));

	/* 3. RX/duplex completion masks and flushes before complete(). */
	reinit_completion(&spi->done);
	spi->active = true;
	spi->remaining_tx = 0;
	spi->xfer_flags = APPLE_SPI_XFER_RXCOMPLETE;
	reg_write(spi, APPLE_SPI_IE_FIFO, 0);
	reg_write(spi, APPLE_SPI_IF_FIFO, 0);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_RXCOMPLETE);
	reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_RXCOMPLETE);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 2U);
	KUNIT_EXPECT_FALSE(test, ctx.done_at_flush);
	KUNIT_EXPECT_FALSE(test, ctx.active_at_flush);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_flush, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_flush, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&spi->done));

	/* 4. threaded_tx wake masks, clears active, and flushes before complete(). */
	reinit_completion(&spi->done);
	spi->active = true;
	spi->threaded_tx = true;
	spi->xfer_flags = APPLE_SPI_XFER_TXCOMPLETE;
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_TXCOMPLETE);
	reg_write(spi, APPLE_SPI_IF_XFER, 0);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 3U);
	KUNIT_EXPECT_FALSE(test, ctx.done_at_flush);
	KUNIT_EXPECT_FALSE(test, ctx.active_at_flush);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_flush, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_flush, 0U);
	KUNIT_EXPECT_TRUE(test, completion_done(&spi->done));

	/* 5. Late IRQ after timeout masks and flushes without completing. */
	reinit_completion(&spi->done);
	spi->active = false;
	spi->threaded_tx = false;
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_RXTHRESH);
	reg_write(spi, APPLE_SPI_IE_XFER, 0);
	reg_write(spi, APPLE_SPI_IF_XFER, 0);

	KUNIT_EXPECT_EQ(test, apple_spi_irq(0, spi), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 4U);
	KUNIT_EXPECT_FALSE(test, ctx.done_at_flush);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_flush, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_flush, 0U);
	KUNIT_EXPECT_FALSE(test, completion_done(&spi->done));
}

/*
 * apple_spi_quiesce_irq() masks and flushes under spi->lock, then runs
 * synchronize_irq() outside spi->lock.
 */
static void apple_spi_test_quiesce_flushes_before_sync(struct kunit *test)
{
	struct apple_spi_irq_probe_ctx ctx = {};
	struct apple_spi *spi = apple_spi_test_init(test);

	test->priv = &ctx;
	kunit_activate_static_stub(test, apple_spi_irq_flush,
				   apple_spi_test_irq_flush_stub);
	kunit_activate_static_stub(test, apple_spi_sync_irq,
				   apple_spi_test_sync_irq_stub);

	spi->active = true;
	reg_write(spi, APPLE_SPI_IE_XFER, APPLE_SPI_XFER_RXCOMPLETE);
	reg_write(spi, APPLE_SPI_IE_FIFO, APPLE_SPI_FIFO_RXTHRESH);

	apple_spi_quiesce_irq(spi);

	KUNIT_EXPECT_EQ(test, ctx.flush_calls, 1U);
	KUNIT_EXPECT_EQ(test, ctx.sync_calls, 1U);
	KUNIT_EXPECT_LT(test, ctx.flush_seq, ctx.sync_seq);
	KUNIT_EXPECT_FALSE(test, ctx.active_at_flush);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_flush, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_flush, 0U);
	KUNIT_EXPECT_FALSE(test, ctx.active_at_sync);
	KUNIT_EXPECT_EQ(test, ctx.ie_xfer_at_sync, 0U);
	KUNIT_EXPECT_EQ(test, ctx.ie_fifo_at_sync, 0U);
}

struct apple_spi_rx_xfer_ctx {
	struct apple_spi *spi;
	struct work_struct work;
	u8 rx_byte;
	u32 rx_words;
	bool fired;
};

static void apple_spi_test_rx_irq_work(struct work_struct *work)
{
	struct apple_spi_rx_xfer_ctx *rctx =
		container_of(work, struct apple_spi_rx_xfer_ctx, work);
	struct apple_spi *spi = rctx->spi;
	unsigned long deadline = jiffies + msecs_to_jiffies(500);
	unsigned long flags;
	bool ready = false;

	while (time_before(jiffies, deadline)) {
		spin_lock_irqsave(&spi->lock, flags);
		if (spi->active && reg_read(spi, APPLE_SPI_IE_XFER)) {
			apple_spi_test_fifo_level(spi, 0, rctx->rx_words);
			reg_write(spi, APPLE_SPI_RXDATA, rctx->rx_byte);
			reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_RXCOMPLETE);
			ready = true;
		}
		spin_unlock_irqrestore(&spi->lock, flags);
		if (ready)
			break;
		usleep_range(50, 100);
	}
	if (ready) {
		local_irq_disable();
		apple_spi_irq(0, spi);
		local_irq_enable();
		rctx->fired = true;
	}
}

/*
 * Normal RX/duplex completion in apple_spi_transfer_one() must quiesce and
 * synchronize against the IRQ handler before draining/returning, not only on
 * timeout.
 */
static void apple_spi_test_rx_transfer_one_syncs_on_completion(struct kunit *test)
{
	struct apple_spi_irq_probe_ctx pctx = {};
	struct apple_spi_rx_xfer_ctx *rctx;
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 rx_buf[4] = {};
	struct spi_transfer xfer = {
		.rx_buf = rx_buf,
		.len = sizeof(rx_buf),
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};
	int ret, i;

	dev = kunit_device_register(test, "apple-spi-xfer-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	rctx = kunit_kzalloc(test, sizeof(*rctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rctx);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	test->priv = &pctx;
	kunit_activate_static_stub(test, apple_spi_sync_irq,
				   apple_spi_test_sync_irq_stub);

	rctx->spi = spi;
	rctx->rx_byte = 0x5c;
	rctx->rx_words = 4;
	INIT_WORK(&rctx->work, apple_spi_test_rx_irq_work);
	schedule_work(&rctx->work);

	ret = apple_spi_transfer_one(ctlr, &sdev, &xfer);
	cancel_work_sync(&rctx->work);

	KUNIT_EXPECT_TRUE(test, rctx->fired);
	KUNIT_EXPECT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, pctx.sync_calls, 1U);
	KUNIT_EXPECT_FALSE(test, spi->active);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CTRL), 0U);
	for (i = 0; i < sizeof(rx_buf); i++)
		KUNIT_EXPECT_EQ(test, rx_buf[i], 0x5c);
}

static void apple_spi_test_prep_transfer_zero_speed_safe(struct kunit *test)
{
	struct apple_spi *spi = apple_spi_test_init(test);
	struct spi_transfer xfer = {
		.bits_per_word = 8,
		.speed_hz = 0,
		.len = 4,
	};

	KUNIT_EXPECT_FALSE(test, apple_spi_prep_transfer(spi, &xfer, 8));
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CLKDIV),
			(u32)APPLE_SPI_CLKDIV_MAX);
}

static void apple_spi_test_transfer_one_validates_params(struct kunit *test)
{
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 tx_buf[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
	u8 rx_buf[8] = {};
	struct spi_transfer xfer;

	dev = kunit_device_register(test, "apple-spi-validate-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	/* Zero speed_hz must fail before dividing or programming registers. */
	xfer = (struct spi_transfer){
		.tx_buf = tx_buf,
		.len = 4,
		.bits_per_word = 8,
		.speed_hz = 0,
	};
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CLKDIV), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CTRL), 0U);

	/* Out-of-range bits_per_word must fail cleanly. */
	xfer.speed_hz = 1000000;
	xfer.bits_per_word = 0;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);
	xfer.bits_per_word = 33;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);

	/* Unaligned lengths for 16-bit and 32-bit words must fail cleanly. */
	xfer.bits_per_word = 16;
	xfer.len = 3;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);
	xfer.bits_per_word = 32;
	xfer.len = 6;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);

	/* Non-zero length with neither tx_buf nor rx_buf must be rejected. */
	xfer = (struct spi_transfer){
		.len = 4,
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-EINVAL);

	/* Zero-length transfers succeed immediately without touching MMIO. */
	xfer = (struct spi_transfer){
		.tx_buf = tx_buf,
		.len = 0,
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), 0);

	xfer.tx_buf = NULL;
	xfer.rx_buf = rx_buf;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), 0);

	xfer.rx_buf = NULL;
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), 0);

	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CLKDIV), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_CTRL), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_TXCNT), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_RXCNT), 0U);
}

struct apple_spi_timeout_ctx {
	unsigned int sync_calls;
	unsigned int flush_calls;
	u32 ctrl_at_flush;
	u32 if_xfer_at_flush;
	u32 if_fifo_at_flush;
};

static void apple_spi_test_timeout_sync_stub(struct apple_spi *spi)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_timeout_ctx *tctx = test->priv;

	lockdep_assert_not_held(&spi->lock);
	tctx->sync_calls++;
	/* Model W1C clearing from setup with no overflow/underrun faults. */
	reg_write(spi, APPLE_SPI_IF_XFER, 0);
	reg_write(spi, APPLE_SPI_IF_FIFO, 0);
}

static void apple_spi_test_timeout_flush_stub(struct apple_spi *spi)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_timeout_ctx *tctx = test->priv;

	tctx->flush_calls++;
	tctx->ctrl_at_flush = reg_read(spi, APPLE_SPI_CTRL);
	tctx->if_xfer_at_flush = reg_read(spi, APPLE_SPI_IF_XFER);
	tctx->if_fifo_at_flush = reg_read(spi, APPLE_SPI_IF_FIFO);
	(void)readl(spi->regs + APPLE_SPI_IE_FIFO);
}

/*
 * A timed-out transfer must reset both FIFOs, clear latched IF_XFER and
 * IF_FIFO flags, and flush posted writes after stopping the controller so
 * stale state cannot leak into the next transfer.
 */
static void apple_spi_test_timeout_resets_fifos_and_flags(struct kunit *test)
{
	struct apple_spi_timeout_ctx tctx = {};
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 tx_buf[4] = { 0x11, 0x22, 0x33, 0x44 };
	u8 rx_buf[4] = {};
	struct spi_transfer xfer = {
		.tx_buf = tx_buf,
		.rx_buf = rx_buf,
		.len = sizeof(tx_buf),
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};

	dev = kunit_device_register(test, "apple-spi-timeout-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	test->priv = &tctx;
	kunit_activate_static_stub(test, apple_spi_sync_irq,
				   apple_spi_test_timeout_sync_stub);
	kunit_activate_static_stub(test, apple_spi_irq_flush,
				   apple_spi_test_timeout_flush_stub);

	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
			-ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, tctx.sync_calls, 1U);
	KUNIT_EXPECT_EQ(test, tctx.flush_calls, 2U);
	KUNIT_EXPECT_FALSE(test, spi->active);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_XFER), 0U);
	KUNIT_EXPECT_EQ(test, reg_read(spi, APPLE_SPI_IE_FIFO), 0U);
	KUNIT_EXPECT_EQ(test, tctx.ctrl_at_flush,
			(u32)(APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET));
	KUNIT_EXPECT_EQ(test, tctx.if_xfer_at_flush, ~0U);
	KUNIT_EXPECT_EQ(test, tctx.if_fifo_at_flush, ~0U);
}

static bool apple_spi_test_force_poll_stub(struct apple_spi *spi,
					   struct spi_transfer *t,
					   unsigned int bits_per_word)
{
	apple_spi_prep_transfer(spi, t, bits_per_word);
	return true;
}

struct apple_spi_poll_stub_ctx {
	unsigned int poll_calls;
	u32 inject_fifo_err;
	unsigned int rx_words;
	bool inject_thresh_first;
	u32 if_fifo_on_second_poll;
	unsigned int flush_calls;
	u32 ctrl_at_flush;
	u32 if_xfer_at_flush;
	u32 if_fifo_at_flush;
};

static int apple_spi_test_poll_stub(struct apple_spi *spi, u32 fifo_bit,
				    u32 xfer_bit)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_poll_stub_ctx *pctx = test->priv;

	pctx->poll_calls++;
	if (pctx->inject_thresh_first && pctx->poll_calls == 1) {
		/* Model W1C setup clear, then signal TXTHRESH so service refills. */
		reg_write(spi, APPLE_SPI_IF_XFER, 0);
		reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
		apple_spi_test_fifo_level(spi, 8, 0);
		return 0;
	}
	if (pctx->inject_thresh_first && pctx->poll_calls == 2) {
		pctx->if_fifo_on_second_poll = reg_read(spi, APPLE_SPI_IF_FIFO);
		reg_write(spi, APPLE_SPI_IF_FIFO, 0);
		reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_TXCOMPLETE);
		return 0;
	}

	/* Model W1C setup clear, then complete with optional RX data / FIFO error. */
	reg_write(spi, APPLE_SPI_IF_FIFO, pctx->inject_fifo_err);
	if (pctx->rx_words) {
		reg_write(spi, APPLE_SPI_RXDATA, 0x7a);
		apple_spi_test_fifo_level(spi, 0, pctx->rx_words);
	}
	reg_write(spi, APPLE_SPI_IF_XFER,
		  APPLE_SPI_XFER_TXCOMPLETE | APPLE_SPI_XFER_RXCOMPLETE);
	return 0;
}

static void apple_spi_test_poll_flush_stub(struct apple_spi *spi)
{
	struct kunit *test = kunit_get_current_test();
	struct apple_spi_poll_stub_ctx *pctx = test->priv;

	pctx->flush_calls++;
	pctx->ctrl_at_flush = reg_read(spi, APPLE_SPI_CTRL);
	pctx->if_xfer_at_flush = reg_read(spi, APPLE_SPI_IF_XFER);
	pctx->if_fifo_at_flush = reg_read(spi, APPLE_SPI_IF_FIFO);
	(void)readl(spi->regs + APPLE_SPI_IE_FIFO);
}

static void apple_spi_test_truncated_transfer_returns_eio_and_resets(struct kunit *test)
{
	struct apple_spi_poll_stub_ctx pctx = {};
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 rx_buf[4] = {};
	struct spi_transfer xfer = {
		.rx_buf = rx_buf,
		.len = sizeof(rx_buf),
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};

	dev = kunit_device_register(test, "apple-spi-trunc-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	test->priv = &pctx;
	kunit_activate_static_stub(test, apple_spi_start_prep,
				   apple_spi_test_force_poll_stub);
	kunit_activate_static_stub(test, apple_spi_poll,
				   apple_spi_test_poll_stub);
	kunit_activate_static_stub(test, apple_spi_irq_flush,
				   apple_spi_test_poll_flush_stub);

	/* Complete RXCOMPLETE with 0 words in RX FIFO -> truncated transfer. */
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), -EIO);
	KUNIT_EXPECT_EQ(test, pctx.poll_calls, 1U);
	KUNIT_EXPECT_EQ(test, spi->remaining_rx, 4U);
	KUNIT_EXPECT_EQ(test, pctx.flush_calls, 1U);
	KUNIT_EXPECT_EQ(test, pctx.ctrl_at_flush,
			(u32)(APPLE_SPI_CTRL_RX_RESET | APPLE_SPI_CTRL_TX_RESET));
	KUNIT_EXPECT_EQ(test, pctx.if_xfer_at_flush, ~0U);
	KUNIT_EXPECT_EQ(test, pctx.if_fifo_at_flush, ~0U);
}

static void apple_spi_test_fifo_error_returns_eio_and_resets(struct kunit *test)
{
	static const u32 errs[] = {
		APPLE_SPI_FIFO_TXOVERFLOW,
		APPLE_SPI_FIFO_RXUNDERRUN,
	};
	size_t i;

	for (i = 0; i < ARRAY_SIZE(errs); i++) {
		struct apple_spi_poll_stub_ctx pctx = {
			.rx_words = 4,
			.inject_fifo_err = errs[i],
		};
		struct device *dev;
		struct spi_controller *ctlr;
		struct spi_device sdev = {};
		struct apple_spi *spi;
		void *regs;
		u8 rx_buf[4] = {};
		struct spi_transfer xfer = {
			.rx_buf = rx_buf,
			.len = sizeof(rx_buf),
			.bits_per_word = 8,
			.speed_hz = 1000000,
		};

		dev = kunit_device_register(test, "apple-spi-fifoerr-test");
		KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
		ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
		KUNIT_ASSERT_NOT_NULL(test, ctlr);
		regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);

		spi = spi_controller_get_devdata(ctlr);
		spi->regs = (void __iomem __force *)regs;
		init_completion(&spi->done);
		spin_lock_init(&spi->lock);

		test->priv = &pctx;
		kunit_activate_static_stub(test, apple_spi_start_prep,
					   apple_spi_test_force_poll_stub);
		kunit_activate_static_stub(test, apple_spi_poll,
					   apple_spi_test_poll_stub);
		kunit_activate_static_stub(test, apple_spi_irq_flush,
					   apple_spi_test_poll_flush_stub);

		KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer),
				-EIO);
		KUNIT_EXPECT_EQ(test, pctx.flush_calls, 1U);
		KUNIT_EXPECT_EQ(test, pctx.ctrl_at_flush,
				(u32)(APPLE_SPI_CTRL_RX_RESET |
				      APPLE_SPI_CTRL_TX_RESET));
		KUNIT_EXPECT_EQ(test, pctx.if_fifo_at_flush, ~0U);
		kunit_device_unregister(test, dev);
	}
}

static void apple_spi_test_poll_clears_if_fifo(struct kunit *test)
{
	struct apple_spi_poll_stub_ctx pctx = {
		.inject_thresh_first = true,
	};
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 tx_buf[20] = {};
	struct spi_transfer xfer = {
		.tx_buf = tx_buf,
		.len = sizeof(tx_buf),
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};

	dev = kunit_device_register(test, "apple-spi-pollclear-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	test->priv = &pctx;
	kunit_activate_static_stub(test, apple_spi_start_prep,
				   apple_spi_test_force_poll_stub);
	kunit_activate_static_stub(test, apple_spi_poll,
				   apple_spi_test_poll_stub);

	/* Start with TX FIFO full so prime leaves words for poll+service. */
	apple_spi_test_fifo_level(spi, 16, 0);
	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), 0);
	KUNIT_EXPECT_EQ(test, pctx.poll_calls, 2U);
	KUNIT_EXPECT_EQ(test, spi->remaining_tx, 0U);
	KUNIT_EXPECT_EQ(test, pctx.if_fifo_on_second_poll,
			(u32)(APPLE_SPI_FIFO_TXTHRESH | APPLE_SPI_FIFO_RXTHRESH));
}

struct apple_spi_threaded_tx_ctx {
	struct apple_spi *spi;
	struct work_struct work;
	bool second_wake_seen;
	u32 if_fifo_after_first_service;
};

static void apple_spi_test_threaded_tx_work(struct work_struct *work)
{
	struct apple_spi_threaded_tx_ctx *ctx =
		container_of(work, struct apple_spi_threaded_tx_ctx, work);
	struct apple_spi *spi = ctx->spi;
	unsigned int tries = 2000;

	/* First wake: model W1C setup clear, then assert TXTHRESH to refill. */
	while (tries--) {
		if (READ_ONCE(spi->active) &&
		    (reg_read(spi, APPLE_SPI_IE_FIFO) & APPLE_SPI_FIFO_TXTHRESH))
			break;
		usleep_range(50, 100);
	}
	apple_spi_test_fifo_level(spi, 8, 0);
	reg_write(spi, APPLE_SPI_IF_XFER, 0);
	reg_write(spi, APPLE_SPI_IF_FIFO, APPLE_SPI_FIFO_TXTHRESH);
	apple_spi_irq(0, spi);

	/* Second wake: observe W1C clear before re-arm, then finish with TXCOMPLETE. */
	tries = 2000;
	while (tries--) {
		if (READ_ONCE(spi->active) &&
		    (reg_read(spi, APPLE_SPI_IE_XFER) & APPLE_SPI_XFER_TXCOMPLETE)) {
			ctx->second_wake_seen = true;
			break;
		}
		usleep_range(50, 100);
	}
	ctx->if_fifo_after_first_service = reg_read(spi, APPLE_SPI_IF_FIFO);
	reg_write(spi, APPLE_SPI_IF_XFER, APPLE_SPI_XFER_TXCOMPLETE);
	apple_spi_irq(0, spi);
}

static void apple_spi_test_threaded_tx_clears_if_fifo(struct kunit *test)
{
	struct apple_spi_irq_probe_ctx pctx = {};
	struct apple_spi_threaded_tx_ctx *tctx;
	struct device *dev;
	struct spi_controller *ctlr;
	struct spi_device sdev = {};
	struct apple_spi *spi;
	void *regs;
	u8 tx_buf[20] = {};
	struct spi_transfer xfer = {
		.tx_buf = tx_buf,
		.len = sizeof(tx_buf),
		.bits_per_word = 8,
		.speed_hz = 1000000,
	};

	dev = kunit_device_register(test, "apple-spi-threadtx-test");
	KUNIT_ASSERT_FALSE(test, IS_ERR(dev));
	ctlr = devm_spi_alloc_host(dev, sizeof(*spi));
	KUNIT_ASSERT_NOT_NULL(test, ctlr);
	regs = kunit_kzalloc(test, APPLE_SPI_TEST_REGS, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	tctx = kunit_kzalloc(test, sizeof(*tctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tctx);

	spi = spi_controller_get_devdata(ctlr);
	spi->regs = (void __iomem __force *)regs;
	init_completion(&spi->done);
	spin_lock_init(&spi->lock);

	test->priv = &pctx;
	kunit_activate_static_stub(test, apple_spi_sync_irq,
				   apple_spi_test_sync_irq_stub);

	apple_spi_test_fifo_level(spi, 16, 0);
	tctx->spi = spi;
	INIT_WORK(&tctx->work, apple_spi_test_threaded_tx_work);
	schedule_work(&tctx->work);

	KUNIT_EXPECT_EQ(test, apple_spi_transfer_one(ctlr, &sdev, &xfer), 0);
	flush_work(&tctx->work);
	KUNIT_EXPECT_TRUE(test, tctx->second_wake_seen);
	KUNIT_EXPECT_EQ(test, spi->remaining_tx, 0U);
	KUNIT_EXPECT_EQ(test, tctx->if_fifo_after_first_service,
			(u32)(APPLE_SPI_FIFO_TXTHRESH | APPLE_SPI_FIFO_RXTHRESH));
}

static struct kunit_case apple_spi_test_cases[] = {
	KUNIT_CASE(apple_spi_test_irq_refills_tx),
	KUNIT_CASE(apple_spi_test_irq_wakes_tx_thread),
	KUNIT_CASE(apple_spi_test_irq_drains_rx),
	KUNIT_CASE(apple_spi_test_irq_waits_for_both_halves),
	KUNIT_CASE(apple_spi_test_irq_completes_transfer),
	KUNIT_CASE(apple_spi_test_irq_ignores_disabled_flags),
	KUNIT_CASE(apple_spi_test_irq_after_timeout),
	KUNIT_CASE(apple_spi_test_pack_bytes_selection),
	KUNIT_CASE(apple_spi_test_irq_packed_rx_reduces_irqs),
	KUNIT_CASE(apple_spi_test_packed_tx_and_native_word_order),
	KUNIT_CASE(apple_spi_test_rx_clamps_to_remaining),
	KUNIT_CASE(apple_spi_test_tx_fifo_level_over_depth),
	KUNIT_CASE(apple_spi_test_init_clears_irqs),
	KUNIT_CASE(apple_spi_test_init_preserves_mode_cfg),
	KUNIT_CASE(apple_spi_test_runtime_resume_skips_when_intact),
	KUNIT_CASE(apple_spi_test_runtime_resume_reinits_on_power_loss),
	KUNIT_CASE(apple_spi_test_runtime_resume_reinits_after_sleep),
	KUNIT_CASE(apple_spi_test_irq_flushes_before_unlock_and_complete),
	KUNIT_CASE(apple_spi_test_quiesce_flushes_before_sync),
	KUNIT_CASE(apple_spi_test_rx_transfer_one_syncs_on_completion),
	KUNIT_CASE(apple_spi_test_prep_transfer_zero_speed_safe),
	KUNIT_CASE(apple_spi_test_transfer_one_validates_params),
	KUNIT_CASE(apple_spi_test_timeout_resets_fifos_and_flags),
	KUNIT_CASE(apple_spi_test_truncated_transfer_returns_eio_and_resets),
	KUNIT_CASE(apple_spi_test_fifo_error_returns_eio_and_resets),
	KUNIT_CASE(apple_spi_test_poll_clears_if_fifo),
	KUNIT_CASE(apple_spi_test_threaded_tx_clears_if_fifo),
	{}
};

static struct kunit_suite apple_spi_test_suite = {
	.name = "spi-apple-irq",
	.test_cases = apple_spi_test_cases,
};

kunit_test_suite(apple_spi_test_suite);
