// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2023 Eileen Yoon <eyn@gmx.com> */

#include "isp-fw.h"
#include "isp-ipc-layout.h"

#include <asm/io.h>
#include <kunit/static_stub.h>
#include <linux/cacheflush.h>
#include <linux/delay.h>
#include <linux/highmem.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include <linux/limits.h>
#include <linux/overflow.h>
#include <linux/pm_runtime.h>
#include <linux/soc/apple/sleep.h>
#include <linux/types.h>
#include <linux/unaligned.h>
#include <linux/wordpart.h>

#include "isp-ane.h"
#include "isp-cam.h"
#include "isp-cmd.h"
#include "isp-fw.h"
#include "isp-iommu.h"
#include "isp-ipc.h"
#include "isp-regs.h"
#include "isp-v4l2.h"

#define ISP_FIRMWARE_POLL_US	  1000
#define ISP_FIRMWARE_TIMEOUT_US	  1000000

#define ISP_FIRMWARE_IPC_SIZE  0x1c000
#define ISP_FIRMWARE_DATA_SIZE 0x28000
#define ISP_LEGACY_SHARED_LIMIT 0x10000000U

#define ISP_COPROC_IN_WFI      0x3

/* the waits for firmware that has been told to power down */
#define ISP_STOP_KEY_TRIES     20
#define ISP_STOP_KEY_MS	       10
#define ISP_STOP_WFI_POLL_US   (10 * USEC_PER_MSEC)
#define ISP_STOP_WFI_US	       (190 * USEC_PER_MSEC)

static inline u32 isp_coproc_read32(struct apple_isp *isp, u32 reg)
{
	return readl(isp->coproc + reg);
}

static inline void isp_coproc_write32(struct apple_isp *isp, u32 reg, u32 val)
{
	writel(val, isp->coproc + reg);
}

static inline u32 isp_gpio_read32(struct apple_isp *isp, u32 reg)
{
	return readl(isp->gpio + reg);
}

static inline void isp_gpio_write32(struct apple_isp *isp, u32 reg, u32 val)
{
	writel(val, isp->gpio + reg);
}

static inline u32 isp_coproc_control(struct apple_isp *isp)
{
	return isp->hw->coproc_control ?: ISP_COPROC_CONTROL;
}

static inline u32 isp_coproc_status(struct apple_isp *isp)
{
	return isp->hw->coproc_status ?: ISP_COPROC_STATUS;
}

/* Wait for the firmware to write @expected to a GPIO word. */
static int isp_gpio_wait(struct apple_isp *isp, u32 reg, u32 expected)
{
	u32 val;

	return readl_poll_timeout(isp->gpio + reg, val, val == expected,
				  ISP_FIRMWARE_POLL_US,
				  ISP_FIRMWARE_TIMEOUT_US);
}

static int apple_isp_power_up_domains(struct apple_isp *isp)
{
	int ret;

	if (isp->pds_active)
		return 0;

	for (int i = 1; i < isp->pd_count; i++) {
		ret = pm_runtime_resume_and_get(isp->pd_dev[i]);
		if (ret < 0) {
			dev_err(isp->dev,
				"Failed to power up power domain %d: %d\n", i, ret);
			while (--i >= 1)
				pm_runtime_put_sync(isp->pd_dev[i]);
			return ret;
		}
	}

	isp->pds_active = true;

	return 0;
}

static void apple_isp_power_down_domains(struct apple_isp *isp)
{
	int ret;

	if (!isp->pds_active)
		return;

	for (int i = isp->pd_count - 1; i >= 1; i--) {
		ret = pm_runtime_put_sync(isp->pd_dev[i]);
		if (ret < 0)
			dev_err(isp->dev,
				"Failed to power down power domain %d: %d\n", i, ret);
	}

	isp->pds_active = false;
}

void *apple_isp_translate(struct apple_isp *isp, struct isp_surf *surf,
			  dma_addr_t iova, size_t size)
{
	dma_addr_t end = iova + size;
	if (!surf) {
		dev_err_ratelimited(isp->dev,
				    "Failed to translate IPC iova 0x%llx (0x%zx): No surface\n",
				    (long long)iova, size);
		return NULL;
	}

	if (end < iova || iova < surf->iova ||
	    end > (surf->iova + surf->size)) {
		dev_err_ratelimited(isp->dev,
				    "Failed to translate IPC iova 0x%llx (0x%zx): Out of bounds\n",
				    (long long)iova, size);
		return NULL;
	}

	if (!surf->virt) {
		dev_err_ratelimited(isp->dev,
				    "Failed to translate IPC iova 0x%llx (0x%zx): No VMap\n",
				    (long long)iova, size);
		return NULL;
	}

	return surf->virt + (iova - surf->iova);
}

struct isp_firmware_bootargs {
	u32 pad_0[2];
	u64 ipc_iova;
	u64 shared_base;
	u64 shared_size;
	u64 extra_iova;
	u64 extra_size;
	u32 platform_id;
	u32 pad_40;
	u64 logbuf_addr;
	u64 logbuf_size;
	u64 logbuf_entsize;
	u32 ipc_size;
	u32 pad_60[5];
	u32 unk5;
	u32 pad_7c[13];
	u32 pad_b0;
	u32 unk7;
	u32 pad_b8[5];
	u32 unk_iova1;
	u32 pad_c0[47];
	u32 unk9;
} __packed;
static_assert(sizeof(struct isp_firmware_bootargs) == 0x180);

/*
 * Boot descriptor of the H17 firmware. The values the driver fills in are
 * the ones this firmware boots with; how they derive from the rest of the
 * setup is not known.
 */
#define ISP_H16_DESCRIPTOR_SIZE		0x200
#define ISP_H16_SHARED_SIZE		0xee000000ULL
#define ISP_H16_DESC_CAM_SCHEME		0x60
#define ISP_H16_DESC_NO_OPTICAL_CARD_ID 0xb0

struct isp_firmware_bootargs_h16 {
	u32 pad_0[2];
	u64 ipc_iova;
	u64 shared_base;
	u64 shared_size;
	u64 extra_iova;
	u64 extra_size;
	u32 platform_id;
	u32 pad_34;
	u64 logbuf_addr;
	u64 logbuf_size;
	u64 logbuf_entsize;
	u64 ipc_queue_size;
	u32 pad_58[4];
	u32 unk_68;
	u32 pad_6c;
	u8 descriptor[ISP_H16_DESCRIPTOR_SIZE];
	u32 pad_270[8];
} __packed;
static_assert(sizeof(struct isp_firmware_bootargs_h16) == 0x290);

/* set in ISP_GPIO_2 by firmware that takes the H16 boot descriptor */
#define ISP_GPIO2_H16_DESCRIPTOR BIT(1)

struct isp_chan_desc {
	char name[64];
	u32 type;
	u32 src;
	u32 num;
	u32 pad;
	u64 iova;
	u32 padding[0x2a];
} __packed;
static_assert(sizeof(struct isp_chan_desc) == 0x100);

static const struct isp_chan_ops tm_ops = {
	.handle = ipc_tm_handle,
};

static const struct isp_chan_ops sm_ops = {
	.handle = ipc_sm_handle,
};

static const struct isp_chan_ops bt_ops = {
	.handle = ipc_bt_handle,
	.complete = ipc_bt_complete,
};

static irqreturn_t apple_isp_isr(int irq, void *dev)
{
	struct apple_isp *isp = dev;

	isp_mbox2_write32(isp, ISP_MBOX2_IRQ_ACK,
			 isp_mbox_read32(isp, ISP_MBOX_IRQ_INTERRUPT));

	return IRQ_WAKE_THREAD;
}

static irqreturn_t apple_isp_isr_thread(int irq, void *dev)
{
	struct apple_isp *isp = dev;
	bool more;

	do {
		wake_up_all(&isp->wait);

		more = ipc_chan_handle(isp, isp->chan_sm) == -EAGAIN;
		wake_up_all(&isp->wait); /* Some commands depend on sm */

		more |= ipc_chan_handle(isp, isp->chan_tm) == -EAGAIN;
		more |= ipc_chan_handle(isp, isp->chan_bt) == -EAGAIN;
		wake_up_all(&isp->wait);

		/* Fair turns across channels, without depending on another IRQ. */
		cond_resched();
	} while (more && !READ_ONCE(isp->ipc_error) &&
		 !READ_ONCE(isp->ipc_quiescing));

	apple_isp_video_error(isp);

	return IRQ_HANDLED;
}

static void isp_disable_irq(struct apple_isp *isp)
{
	isp_mbox_write32(isp, isp->hw->mbox_irq_enable, 0x0);
	if (isp->hw->mbox_irq_route || isp->hw->mbox_extra_enables) {
		isp_mbox_write32(isp, ISP_MBOX_IRQ_ENABLE1_T8140, 0x0);
		isp_mbox_write32(isp, ISP_MBOX_IRQ_ENABLE2_T8140, 0x0);
		if (isp->hw->mbox_irq_route)
			isp_mbox_write32(isp, ISP_MBOX_IRQ_ROUTE_T8140, 0x0);
	}
	free_irq(isp->irq, isp);
	isp_gpio_write32(isp, ISP_GPIO_1, 0xfeedbabe); /* real funny */
	fsleep(10);
}

static int isp_enable_irq(struct apple_isp *isp)
{
	int err;

	err = request_threaded_irq(isp->irq, apple_isp_isr,
				   apple_isp_isr_thread, 0, "apple-isp", isp);
	if (err < 0) {
		isp_err(isp, "failed to request IRQ#%u (%d)\n", isp->irq, err);
		return err;
	}

	isp_dbg(isp, "about to enable interrupts...\n");

	isp_mbox_write32(isp, isp->hw->mbox_irq_enable, 0xf);
	if (isp->hw->mbox_irq_route || isp->hw->mbox_extra_enables) {
		isp_mbox_write32(isp, ISP_MBOX_IRQ_ENABLE1_T8140,
				 ISP_MBOX_IRQ_ENABLE1_T8140_VAL);
		isp_mbox_write32(isp, ISP_MBOX_IRQ_ENABLE2_T8140,
				 ISP_MBOX_IRQ_ENABLE2_T8140_VAL);
		if (isp->hw->mbox_irq_route)
			isp_mbox_write32(isp, ISP_MBOX_IRQ_ROUTE_T8140,
					 ISP_MBOX_IRQ_ROUTE_T8140_VAL);
	}

	return 0;
}

/*
 * The ISP17a reset as observed when the firmware boots on T8140. Only the
 * reset request bit is known to signal completion. The acknowledge words
 * change between the eight reads, but no condition on them is known, and
 * the coprocessor status is not polled for WFI on this generation. Which
 * of the writes, reads and waits are required has not been established.
 */
static int isp_reset_coproc_t8140(struct apple_isp *isp)
{
	u32 val;

	isp_coproc_write32(isp, ISP_COPROC_EDPRCR, 0x2);
	if (readl_poll_timeout(isp->coproc + ISP_COPROC_EDPRCR, val,
			       !(val & 0x2), ISP_FIRMWARE_POLL_US,
			       100 * USEC_PER_MSEC)) {
		isp_err(isp, "coprocessor reset request did not clear\n");
		return -ETIMEDOUT;
	}
	msleep(50);

	isp_coproc_write32(isp, ISP_COPROC_FABRIC_0_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_1_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_2_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_3_T8140, 0xffffffff);

	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_0_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_1_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_2_T8140, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_3_T8140, 0xffffffff);

	for (int i = 0; i < 8; i++) {
		isp_coproc_read32(isp, ISP_COPROC_RESET_ACK_0_T8140);
		isp_coproc_read32(isp, ISP_COPROC_RESET_ACK_1_T8140);
	}
	msleep(50);

	return 0;
}

/*
 * The T6040 firmware is started as the bootloader left it, without a reset:
 * the coprocessor must never have run, and its reset vector must be the
 * entry of the firmware text at the base of the heap region.
 */
static int isp_check_coproc_t6040(struct apple_isp *isp)
{
	u32 control = isp_coproc_read32(isp, isp_coproc_control(isp));
	u64 rvbar = readq(isp->coproc + ISP_COPROC_RVBAR);

	/*
	 * Our own power-down leaves the start word where the domain kept
	 * it; the boot writes 0 then the start word as for a fresh start.
	 */
	if (control &&
	    !(isp->coproc_left && control == ISP_COPROC_CONTROL_START)) {
		isp_err(isp, "coprocessor already started (control 0x%x)\n",
			control);
		isp->coproc_left = false;
		return -EBUSY;
	}

	if (rvbar != (isp->fw.heap_base | 1)) {
		isp_err(isp, "reset vector 0x%llx is not the firmware at 0x%llx\n",
			rvbar, isp->fw.heap_base);
		return -ENODEV;
	}

	return 0;
}

/*
 * Drain pending entries from a pre-T8140 coprocessor reset acknowledge word
 * until it reads 0, bounded so a stuck register cannot hang reset. The
 * 128-read bound and read sequence come from the original driver with no
 * known source (aurora-silicon/linux#2318); the WFI poll that follows remains
 * the hard gate for reset completion.
 */
#define ISP_COPROC_DRAIN_READS 128

static void isp_drain_coproc_word(struct apple_isp *isp, u32 reg)
{
	unsigned int reads = 0;
	u32 val;

	do {
		val = isp_coproc_read32(isp, reg);
		reads++;
	} while (val && reads < ISP_COPROC_DRAIN_READS);

	if (val)
		dev_warn_once(isp->dev,
			      "coprocessor reset ack %#x still %#x after %u reads\n",
			      reg, val, reads);
	else
		isp_dbg(isp, "coprocessor reset ack %#x drained in %u reads\n",
			reg, reads);
}

static int isp_reset_coproc(struct apple_isp *isp)
{
	u32 status;

	if (isp->hw->gen == ISP_GEN_T8140)
		return isp_reset_coproc_t8140(isp);
	if (isp->hw->gen == ISP_GEN_T6040)
		return isp_check_coproc_t6040(isp);

	isp_coproc_write32(isp, ISP_COPROC_EDPRCR, 0x2);

	isp_coproc_write32(isp, ISP_COPROC_FABRIC_0, 0xff00ff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_1, 0xff00ff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_2, 0xff00ff);
	isp_coproc_write32(isp, ISP_COPROC_FABRIC_3, 0xff00ff);

	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_0, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_1, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_2, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_3, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_4, 0xffffffff);
	isp_coproc_write32(isp, ISP_COPROC_IRQ_MASK_5, 0xffffffff);

	isp_drain_coproc_word(isp, ISP_COPROC_RESET_ACK_0);
	isp_drain_coproc_word(isp, ISP_COPROC_RESET_ACK_1);

	if (readl_poll_timeout(isp->coproc + ISP_COPROC_STATUS, status,
			       status & ISP_COPROC_IN_WFI,
			       ISP_FIRMWARE_POLL_US, ISP_FIRMWARE_TIMEOUT_US)) {
		isp_err(isp, "coproc NOT in WFI (status: 0x%x)\n", status);
		return -ENODEV;
	}
	isp_dbg(isp, "coproc in WFI (status: 0x%x)\n", status);

	return 0;
}

/* Write CPU stores out to memory, for a coprocessor that might not snoop them. */
static void isp_clean_to_poc(void *addr, size_t size)
{
#ifdef CONFIG_ARM64
	dcache_clean_poc((unsigned long)addr, (unsigned long)addr + size);
#endif
}

/*
 * With hw->fw_restore, put the firmware memory back as the boot loader left
 * it: the data segment, and a heap the boot loader provides, from their
 * copies, and the host-backed main memory above the data cleared. All of it
 * is cleaned to the point of coherency before the coprocessor starts.
 */
static void isp_restore_fw_memory(struct apple_isp *isp)
{
	struct isp_surf *tail = isp->main_tail_surf;

	if (!isp->fw_data_copy)
		return;

	memcpy(isp->fw_data, isp->fw_data_copy, isp->fw_data_size);
	isp_clean_to_poc(isp->fw_data, isp->fw_data_size);
	if (isp->fw_heap) {
		memcpy(isp->fw_heap, isp->fw_heap_copy, isp->fw_heap_size);
		isp_clean_to_poc(isp->fw_heap, isp->fw_heap_size);
	}
	if (tail)
		for (u32 i = 0; i < tail->num_pages; i++) {
			clear_highpage(tail->pages[i]);
			isp_clean_to_poc(page_address(tail->pages[i]), PAGE_SIZE);
		}
}

/*
 * The coprocessor starts at its reset vector, which the bootloader sets and
 * which bit 0 latches. Note it at the first start; where a power-off cleared
 * it, set it again.
 */
static int isp_coproc_entry(struct apple_isp *isp)
{
	struct isp_firmware *fw = &isp->fw;
	u64 rvbar = readq(isp->coproc + ISP_COPROC_RVBAR);

	if (!fw->started) {
		fw->entry = rvbar & ~1ULL;
		dev_dbg(isp->dev, "firmware reset vector %#llx\n", rvbar);
		return 0;
	}

	if (!fw->entry || rvbar == (fw->entry | 1))
		return 0;

	if (rvbar & 1) {
		isp_err(isp, "reset vector %#llx latched, not the firmware's %#llx\n",
			rvbar, fw->entry);
		return -EIO;
	}

	writeq(fw->entry | 1, isp->coproc + ISP_COPROC_RVBAR);
	dev_dbg(isp->dev, "reset vector was %#llx, set to %#llx\n", rvbar,
		readq(isp->coproc + ISP_COPROC_RVBAR));

	return (readq(isp->coproc + ISP_COPROC_RVBAR) & ~1ULL) == fw->entry ?
		       0 : -EIO;
}

static void isp_firmware_shutdown_stage1(struct apple_isp *isp)
{
	/* Only a coprocessor that was started has to settle and quiesce */
	bool started = isp->hw->coproc_quiesce &&
		       isp_coproc_read32(isp, isp_coproc_control(isp));
	u32 val;

	/* A coprocessor that powered down waits in WFI */
	if (started &&
	    readl_poll_timeout(isp->coproc + isp_coproc_status(isp), val,
			       val & ISP_COPROC_IN_WFI, 100, 200 * USEC_PER_MSEC))
		dev_warn(isp->dev, "coproc not in WFI before power-down (status 0x%x)\n",
			 val);

	/*
	 * Leave the coprocessor control word as it is, on every generation.
	 * macOS powers the T8132 ISP down without writing it, and T8140's ISP
	 * off from WFI with the run bit still set. On T8140 the sleep engine's
	 * own restore of the ISP in a wake that kept DRAM up depends on it: with
	 * the bit cleared that wake stalls until the SoC's watchdog resets it.
	 */

	if (started) {
		/* The request bit alone asks for it, and reads back once done */
		isp_coproc_write32(isp, isp->hw->coproc_quiesce, ISP_COPROC_QUIESCED);
		if (readl_poll_timeout(isp->coproc + isp->hw->coproc_quiesce, val,
				       val & ISP_COPROC_QUIESCED, 10, 50 * USEC_PER_MSEC))
			dev_warn(isp->dev, "coproc did not quiesce (0x%x)\n", val);
	}

	apple_isp_power_down_domains(isp);
}

static int isp_firmware_boot_stage1(struct apple_isp *isp)
{
	int err;

	KUNIT_STATIC_STUB_REDIRECT(isp_firmware_boot_stage1, isp);

	isp_restore_fw_memory(isp);

	err = apple_isp_power_up_domains(isp);
	if (err < 0)
		return err;

	if (isp->dapf) {
		err = apple_isp_program_dapf(isp);
		if (err)
			goto shutdown;
	}

	/* ISP17a and T6040 have no clock enable word */
	if (isp->hw->gen != ISP_GEN_T8140 && isp->hw->gen != ISP_GEN_T6040)
		isp_gpio_write32(isp, ISP_GPIO_CLOCK_EN, 0x1);

	err = isp_reset_coproc(isp);
	if (err < 0)
		goto shutdown;

	if (isp->hw->fw_restart) {
		err = isp_coproc_entry(isp);
		if (err < 0)
			goto shutdown;
	}

	isp_gpio_write32(isp, ISP_GPIO_0, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_1, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_2, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_3, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_4, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_5, 0x0);
	isp_gpio_write32(isp, ISP_GPIO_6, isp->hw->boot_mode);
	isp_gpio_write32(isp, ISP_GPIO_7, 0x0);

	isp_mbox_write32(isp, isp->hw->mbox_irq_enable, 0x0);

	isp_coproc_write32(isp, isp_coproc_control(isp), 0x0);
	isp_coproc_write32(isp, isp_coproc_control(isp),
			   ISP_COPROC_CONTROL_START);
	isp->fw.started = true;
	/* Power-down leaves the start word, for the next boot's check */
	isp->coproc_left = true;

	/* Wait for ISP_GPIO_7 to 0x0 -> 0x8042006 */
	if (isp_gpio_wait(isp, ISP_GPIO_7, 0x8042006)) {
		isp_err(isp,
			"never received first magic number from firmware\n");
		err = -ENODEV;
		goto shutdown;
	}
	isp_dbg(isp, "got first magic number from firmware\n");

	return 0;

shutdown:
	isp_firmware_shutdown_stage1(isp);
	return err;
}

int apple_isp_alloc_firmware_surface(struct apple_isp *isp)
{
	/* These are static, so let's do it once and for all */
	isp->ipc_surf = isp_alloc_surface_vmap(isp, ISP_FIRMWARE_IPC_SIZE);
	if (!isp->ipc_surf) {
		isp_err(isp, "failed to alloc shared surface for ipc\n");
		return -ENOMEM;
	}
	dev_dbg(isp->dev, "IPC surface iova: 0x%llx\n",
		(long long)isp->ipc_surf->iova);

	isp->data_surf = isp_alloc_surface_vmap(isp, ISP_FIRMWARE_DATA_SIZE);
	if (!isp->data_surf) {
		isp_err(isp, "failed to alloc shared surface for data files\n");
		apple_isp_free_firmware_surface(isp);
		return -ENOMEM;
	}
	dev_dbg(isp->dev, "Data surface iova: 0x%llx\n",
		(long long)isp->data_surf->iova);

	/* Without it, the firmware faults on its first writes there. */
	if (isp->fw.data_top && isp->fw.data_top < isp->fw.heap_top) {
		isp->main_tail_surf =
			isp_alloc_surface_at(isp, isp->fw.data_top,
					     isp->fw.heap_top - isp->fw.data_top);
		if (!isp->main_tail_surf) {
			isp_err(isp, "failed to back main memory 0x%llx-0x%llx\n",
				isp->fw.data_top, isp->fw.heap_top);
			apple_isp_free_firmware_surface(isp);
			return -ENOMEM;
		}
	}

	return 0;
}

static void isp_clear_boot_area(struct apple_isp *isp)
{
	isp->cmd_virt = NULL;
	isp->cmd_iova = 0;
	isp->ipc_boot_iova = 0;
	isp->ipc_boot_size = 0;
}

void apple_isp_free_firmware_surface(struct apple_isp *isp)
{
	if (isp->main_tail_surf) {
		isp_free_surface(isp, isp->main_tail_surf);
		isp->main_tail_surf = NULL;
	}
	if (isp->data_surf) {
		isp_free_surface(isp, isp->data_surf);
		isp->data_surf = NULL;
	}
	if (isp->ipc_surf) {
		isp_clear_boot_area(isp);
		isp_free_surface(isp, isp->ipc_surf);
		isp->ipc_surf = NULL;
	}
}

static void isp_firmware_shutdown_stage2(struct apple_isp *isp)
{
	isp_clear_boot_area(isp);
	if (!isp->extra_surf)
		return;

	isp_free_surface(isp, isp->extra_surf);
	isp->extra_surf = NULL;
}

static void isp_write_bootargs(struct apple_isp *isp, void *virt,
			       dma_addr_t iova)
{
	struct isp_firmware_bootargs args;

	memset(&args, 0, sizeof(args));
	args.ipc_iova = isp->ipc_surf->iova;
	args.ipc_size = isp->ipc_surf->size;
	args.shared_base = lower_32_bits(isp->fw.heap_top);
	args.shared_size = ISP_LEGACY_SHARED_LIMIT - args.shared_base;
	args.extra_iova = isp->extra_surf->iova;
	args.extra_size = isp->extra_surf->size;
	args.platform_id = isp->platform_id;
	args.unk5 = 0x40;
	args.unk7 = 0x1; // 0?
	args.unk_iova1 = lower_32_bits(iova + sizeof(args) - 0xc);
	args.unk9 = 0x3;
	memcpy(virt, &args, sizeof(args));
}

static void isp_write_bootargs_h16(struct apple_isp *isp, void *virt,
				   u32 args_offset)
{
	struct isp_firmware_bootargs_h16 args;

	memset(&args, 0, sizeof(args));
	args.ipc_iova = isp->ipc_surf->iova;
	args.shared_base = isp->fw.heap_top & 0xffffffff;
	args.shared_size = isp->hw->shared_size ?: ISP_H16_SHARED_SIZE;
	args.extra_iova = isp->extra_surf->iova;
	args.extra_size = isp->extra_surf->size;
	args.platform_id = isp->platform_id;
	args.ipc_queue_size = (u64)args_offset + 1;
	args.unk_68 = 0x40;
	put_unaligned_le64(isp->cam_connections_scheme,
			   &args.descriptor[ISP_H16_DESC_CAM_SCHEME]);
	args.descriptor[ISP_H16_DESC_NO_OPTICAL_CARD_ID] = 1;
	memcpy(virt, &args, sizeof(args));
}

static int isp_firmware_boot_stage2(struct apple_isp *isp)
{
	bool h17;
	size_t args_size, cmd_size;
	dma_addr_t args_iova = 0, cmd_iova = 0;
	void *args_virt, *cmd_virt;
	u32 num_ipc_chans, args_offset, desc_flags, extra_size;

	KUNIT_STATIC_STUB_REDIRECT(isp_firmware_boot_stage2, isp);

	if (!isp->ipc_surf)
		return -ENODEV;

	h17 = isp->hw->fw_abi == ISP_FW_ABI_H17;
	args_size = h17 ? sizeof(struct isp_firmware_bootargs_h16) :
			  sizeof(struct isp_firmware_bootargs);
	cmd_size = ISP_CMD_AREA_SIZE(isp_num_capmeta(isp));

	num_ipc_chans = isp_gpio_read32(isp, ISP_GPIO_0);
	args_offset = isp_gpio_read32(isp, ISP_GPIO_1);
	desc_flags = isp_gpio_read32(isp, ISP_GPIO_2);
	extra_size = isp_gpio_read32(isp, ISP_GPIO_3);

	if (!num_ipc_chans || num_ipc_chans > ISP_IPC_MAX_CHANNELS) {
		dev_err(isp->dev, "invalid IPC channel count %u\n",
			num_ipc_chans);
		return -ENODEV;
	}

	if (num_ipc_chans != 7)
		dev_warn(isp->dev, "unexpected channel count (%u)\n",
			 num_ipc_chans);

	/* Only hand the H16 descriptor to firmware that asks for it. */
	if (h17 && !(desc_flags & ISP_GPIO2_H16_DESCRIPTOR)) {
		dev_err(isp->dev,
			"firmware did not request the H16 boot descriptor (0x%x)\n",
			desc_flags);
		return -ENODEV;
	}

	if (!h17 && lower_32_bits(isp->fw.heap_top) >= ISP_LEGACY_SHARED_LIMIT) {
		dev_err(isp->dev, "invalid legacy firmware heap_top 0x%llx\n",
			isp->fw.heap_top);
		return -EINVAL;
	}

	/*
	 * The firmware picks the offset of the boot arguments in the IPC
	 * surface, and the command area follows them. Both must be 16-byte
	 * aligned (keeping bit 0 clear for ISP_IPC_FLAG_ACK in cmd_iova) and
	 * lie inside the surface, and the command area must hold the largest
	 * buffer batch, which is more than any command needs.
	 */
	args_virt = NULL;
	cmd_virt = NULL;
	if (IS_ALIGNED(args_offset, 16) &&
	    !check_add_overflow(isp->ipc_surf->iova, (u64)args_offset + 0x40,
				&args_iova) &&
	    !check_add_overflow(args_iova, args_size + 0x40, &cmd_iova) &&
	    IS_ALIGNED(args_iova, 16) && IS_ALIGNED(cmd_iova, 16) &&
	    (h17 || (u64)lower_32_bits(args_iova) +
	     sizeof(struct isp_firmware_bootargs) - 0xc <= U32_MAX)) {
		args_virt = apple_isp_ipc_translate(isp, args_iova, args_size);
		cmd_virt = apple_isp_ipc_translate(isp, cmd_iova, cmd_size);
	}
	if (!args_virt || !cmd_virt) {
		dev_err(isp->dev, "invalid boot arguments offset 0x%x\n",
			args_offset);
		return -EIO;
	}

	isp->extra_surf = isp_alloc_surface_vmap(isp, extra_size);
	if (!isp->extra_surf) {
		isp_err(isp, "failed to alloc surface for extra heap\n");
		return -ENOMEM;
	}

	isp->cmd_iova = cmd_iova;
	isp->ipc_boot_iova = args_iova;
	isp->ipc_boot_size = args_size + 0x40 + cmd_size;
	isp->cmd_virt = cmd_virt;

	if (h17)
		isp_write_bootargs_h16(isp, args_virt, args_offset);
	else
		isp_write_bootargs(isp, args_virt, args_iova);

	isp_gpio_write32(isp, ISP_GPIO_0, args_iova);
	/* TODO: handle this via Kconfig depends? hardware is only present on
	 *       64-bit SoCs.
	 */
	if (IS_ENABLED(CONFIG_ARCH_DMA_ADDR_T_64BIT))
		isp_gpio_write32(isp, ISP_GPIO_1, args_iova >> 32);
	dma_wmb();

	/* Wait for ISP_GPIO_7 to 0xf7fbdff9 -> 0x8042006 */
	isp_gpio_write32(isp, ISP_GPIO_7, 0xf7fbdff9);

	/*
	 * The firmware may already use the extra heap: it is freed only once
	 * the coprocessor has stopped, see isp_firmware_boot().
	 */
	if (isp_gpio_wait(isp, ISP_GPIO_7, 0x8042006)) {
		isp_err(isp,
			"never received second magic number from firmware\n");
		return -ENODEV;
	}
	isp->num_ipc_chans = num_ipc_chans;
	isp_dbg(isp, "got second magic number from firmware\n");

	return 0;
}

static inline struct isp_channel *isp_get_chan_index(struct apple_isp *isp,
						     const char *name)
{
	for (int i = 0; i < isp->num_ipc_chans; i++) {
		if (!strcasecmp(isp->ipc_chans[i]->name, name))
			return isp->ipc_chans[i];
	}
	return NULL;
}

static void isp_free_channel_info(struct apple_isp *isp)
{
	if (isp->ipc_chans) {
		for (int i = 0; i < isp->num_ipc_chans; i++) {
			struct isp_channel *chan = isp->ipc_chans[i];

			if (!chan)
				continue;
			mutex_destroy(&chan->lock);
			kfree(chan->name);
			kfree(chan);
			isp->ipc_chans[i] = NULL;
		}
		kfree(isp->ipc_chans);
		isp->ipc_chans = NULL;
	}
	isp->chan_tm = NULL;
	isp->chan_io = NULL;
	isp->chan_dg = NULL;
	isp->chan_bh = NULL;
	isp->chan_bt = NULL;
	isp->chan_sm = NULL;
	isp->chan_it = NULL;
	isp->num_ipc_chans = 0;
}

static int isp_fill_channel_info(struct apple_isp *isp)
{
	struct isp_ipc_extent reserved[ISP_IPC_MAX_CHANNELS + 2];
	struct isp_ipc_extent ipc;
	u64 table_iova;
	void *table_virt;
	int err = -EIO;

	if (!isp->ipc_surf || isp->num_ipc_chans <= 0 ||
	    isp->num_ipc_chans > ISP_IPC_MAX_CHANNELS) {
		dev_err(isp->dev, "invalid IPC channel count %d\n",
			isp->num_ipc_chans);
		return -EIO;
	}

	ipc.iova = isp->ipc_surf->iova;
	ipc.size = isp->ipc_surf->size;
	table_iova = isp_gpio_read32(isp, ISP_GPIO_0) |
		     ((u64)isp_gpio_read32(isp, ISP_GPIO_1)) << 32;
	table_virt = apple_isp_ipc_translate(isp, isp_fw_iova(isp, table_iova),
					     array_size(sizeof(struct isp_chan_desc),
							isp->num_ipc_chans));

	if (!table_virt) {
		dev_err(isp->dev, "Failed to find channel table\n");
		return -EIO;
	}
	reserved[0].iova = isp_fw_iova(isp, table_iova);
	reserved[0].size = array_size(sizeof(struct isp_chan_desc),
				      isp->num_ipc_chans);
	/* Use the argument/command span already validated by stage 2. */
	reserved[1].iova = isp->ipc_boot_iova;
	reserved[1].size = isp->ipc_boot_size;
	if (!isp_ipc_extent_contains(ipc, reserved[0]) ||
	    !isp_ipc_extent_contains(ipc, reserved[1]) ||
	    isp_ipc_extents_overlap(reserved[0], reserved[1])) {
		isp_err(isp, "invalid ipc channel table or boot storage\n");
		return -EIO;
	}

	isp->ipc_chans = kcalloc(isp->num_ipc_chans,
				 sizeof(struct isp_channel *), GFP_KERNEL);
	if (!isp->ipc_chans)
		return -ENOMEM;

	for (int i = 0; i < isp->num_ipc_chans; i++) {
		struct isp_chan_desc desc;
		void *desc_virt = table_virt + (i * sizeof(desc));
		struct isp_channel *chan =
			kzalloc(sizeof(struct isp_channel), GFP_KERNEL);
		if (!chan) {
			err = -ENOMEM;
			goto out;
		}
		mutex_init(&chan->lock);
		isp->ipc_chans[i] = chan;

		memcpy(&desc, desc_virt, sizeof(desc));
		/* The firmware does not have to NUL-terminate the name. */
		chan->name = kstrndup(desc.name, sizeof(desc.name), GFP_KERNEL);
		if (!chan->name) {
			err = -ENOMEM;
			goto out;
		}
		chan->type = desc.type;
		chan->src = desc.src;
		chan->num = desc.num;
		chan->size = (u64)desc.num * ISP_IPC_MESSAGE_SIZE;
		chan->iova = isp_fw_iova(isp, desc.iova);
		chan->cursor = 0;

		if ((chan->type != ISP_IPC_CHAN_TYPE_COMMAND) &&
		    (chan->type != ISP_IPC_CHAN_TYPE_REPLY) &&
		    (chan->type != ISP_IPC_CHAN_TYPE_REPORT)) {
			isp_err(isp, "invalid ipc chan type (%d)\n",
				chan->type);
			goto out;
		}

		/* Each channel has its own doorbell bit and at least one slot. */
		if (chan->src >= ISP_IPC_MAX_CHANNELS || !chan->num) {
			isp_err(isp, "invalid ipc chan %s (src %u, num %u)\n",
				chan->name, chan->src, chan->num);
			goto out;
		}
		chan->doorbell = BIT(chan->src);
		reserved[i + 2].iova = chan->iova;
		reserved[i + 2].size = chan->size;
		if (!isp_ipc_ring_valid(ipc, reserved[i + 2], reserved, i + 2)) {
			isp_err(isp, "invalid ipc chan %s layout\n",
				chan->name);
			goto out;
		}

		chan->virt =
			apple_isp_ipc_translate(isp, chan->iova, chan->size);
		if (!chan->virt) {
			dev_err(isp->dev, "Failed to find channel buffer\n");
			goto out;
		}

		isp_dbg(isp, "chan: %s type: %d src: %d num: %d iova: %pad\n",
			chan->name, chan->type, chan->src, chan->num,
			&chan->iova);
	}

	isp->chan_tm = isp_get_chan_index(isp, "TERMINAL");
	isp->chan_io = isp_get_chan_index(isp, "IO");
	isp->chan_dg = isp_get_chan_index(isp, "DEBUG");
	isp->chan_bh = isp_get_chan_index(isp, "BUF_H2T");
	isp->chan_bt = isp_get_chan_index(isp, "BUF_T2H");
	isp->chan_sm = isp_get_chan_index(isp, "SHAREDMALLOC");
	isp->chan_it = isp_get_chan_index(isp, "IO_T2H");

	if (!isp->chan_tm || !isp->chan_io || !isp->chan_dg || !isp->chan_bh ||
	    !isp->chan_bt || !isp->chan_sm || !isp->chan_it) {
		isp_err(isp, "did not find all of the required ipc chans\n");
		goto out;
	}

	/*
	 * Host-to-target rings (IO, DEBUG, BUF_H2T) must be COMMAND so stage 3
	 * pre-ACKs their slots; target-to-host rings (TERMINAL, BUF_T2H,
	 * SHAREDMALLOC, IO_T2H) must be REPLY or REPORT so stage 3 leaves
	 * firmware-owned slots intact.
	 */
	if (isp->chan_io->type != ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_dg->type != ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_bh->type != ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_tm->type == ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_bt->type == ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_sm->type == ISP_IPC_CHAN_TYPE_COMMAND ||
	    isp->chan_it->type == ISP_IPC_CHAN_TYPE_COMMAND) {
		isp_err(isp, "invalid required ipc channel direction (tm=%u io=%u dg=%u bh=%u bt=%u sm=%u it=%u)\n",
			isp->chan_tm->type, isp->chan_io->type,
			isp->chan_dg->type, isp->chan_bh->type,
			isp->chan_bt->type, isp->chan_sm->type,
			isp->chan_it->type);
		goto out;
	}

	isp->chan_tm->ops = &tm_ops;
	isp->chan_sm->ops = &sm_ops;
	isp->chan_bt->ops = &bt_ops;

	return 0;
out:
	isp_free_channel_info(isp);
	return err;
}

static void isp_firmware_shutdown_stage3(struct apple_isp *isp)
{
	isp_free_channel_info(isp);
}

static int isp_firmware_boot_stage3(struct apple_isp *isp)
{
	int err;

	KUNIT_STATIC_STUB_REDIRECT(isp_firmware_boot_stage3, isp);

	err = isp_fill_channel_info(isp);
	if (err < 0)
		return err;

	/* Mask the command channels to prepare for submission */
	for (int i = 0; i < isp->num_ipc_chans; i++) {
		struct isp_channel *chan = isp->ipc_chans[i];
		if (chan->type != ISP_IPC_CHAN_TYPE_COMMAND)
			continue;
		for (int j = 0; j < chan->num; j++) {
			struct isp_message msg;
			void *msg_virt = chan->virt + (j * sizeof(msg));

			memset(&msg, 0, sizeof(msg));
			msg.arg0 = ISP_IPC_FLAG_ACK;
			memcpy(msg_virt, &msg, sizeof(msg));
		}
	}
	dma_wmb();

	/* Wait for ISP_GPIO_3 to 0x8042006 -> 0x0 */
	isp_gpio_write32(isp, ISP_GPIO_3, 0x8042006);

	if (isp_gpio_wait(isp, ISP_GPIO_3, 0x0)) {
		isp_err(isp,
			"never received third magic number from firmware\n");
		isp_free_channel_info(isp);
		return -ENODEV;
	}

	isp_dbg(isp, "firmware booted!\n");

	return 0;
}

/* Wait for the word of its own memory the firmware sets once it has stopped. */
static void isp_wait_stop_key(struct apple_isp *isp, u64 addr, u32 key)
{
	u64 iova = isp_fw_iova(isp, addr);
	phys_addr_t phys = 0;
	u32 *word = NULL;

	if (iova < isp_fw_iova(isp, isp->fw.heap_top))
		phys = iommu_iova_to_phys(isp->domain, iova);
	if (phys)
		word = memremap(phys, sizeof(*word), MEMREMAP_WC);
	if (!word) {
		dev_warn(isp->dev, "stop key at 0x%llx isn't in firmware memory\n",
			 addr);
		return;
	}

	for (int i = 0; i < ISP_STOP_KEY_TRIES && READ_ONCE(*word) != key; i++)
		msleep(ISP_STOP_KEY_MS);

	if (READ_ONCE(*word) != key)
		dev_warn(isp->dev, "stop key at 0x%llx reads 0x%x, not 0x%x\n",
			 addr, READ_ONCE(*word), key);

	memunmap(word);
}

/*
 * Stop firmware that starts cold next time. CISP_CMD_SUSPEND is for firmware
 * that resumes: it isn't followed by a cold start.
 */
static int isp_stop_firmware_cold(struct apple_isp *isp)
{
	struct cmd_stop_key stop_key = {};
	ktime_t start = ktime_get();
	u32 status;
	int err;

	/* Without the key the rest of the stop still works. */
	if (isp_cmd_stop_key_get(isp, &stop_key))
		stop_key.addr = 0;

	err = isp_cmd_stop_cold(isp, 0);
	if (err) {
		isp_err(isp, "isp_cmd_stop_cold() failed\n");
		return err;
	}

	/* The firmware answers the power-down in this word, not on the ring. */
	isp_gpio_write32(isp, ISP_GPIO_0, 0xf7fbdff9);

	err = isp_cmd_power_down(isp);
	if (err) {
		isp_err(isp, "isp_cmd_power_down() failed\n");
		return err;
	}

	if (isp_gpio_wait(isp, ISP_GPIO_0, 0x8042006)) {
		isp_err(isp, "never received magic number from firmware\n");
		return -ENODEV;
	}

	if (stop_key.addr)
		isp_wait_stop_key(isp, stop_key.addr, stop_key.key);

	/* Its domains go off next, so its CPU should be idle by now. */
	if (readl_poll_timeout(isp->coproc + ISP_COPROC_STATUS_T8140, status,
			       status & ISP_COPROC_IN_WFI, ISP_STOP_WFI_POLL_US,
			       ISP_STOP_WFI_US))
		dev_warn(isp->dev, "coprocessor not in WFI (status: 0x%x)\n",
			 status);
	else
		dev_dbg(isp->dev, "firmware stopped in %lld ms (key at 0x%llx, status 0x%x)\n",
			ktime_ms_delta(ktime_get(), start), stop_key.addr,
			status);

	return 0;
}

static int isp_stop_command_processor(struct apple_isp *isp)
{
	int res, ret;

	if (READ_ONCE(isp->ipc_error))
		return READ_ONCE(isp->ipc_error);

	if (isp->hw->fw_restart)
		return isp_stop_firmware_cold(isp);

	isp_gpio_write32(isp, ISP_GPIO_0, 0xf7fbdff9);

	/*
	 * Firmware that starts again (hw->fw_restore) is stopped for good:
	 * STOP also powers the camera module down, which SUSPEND leaves on,
	 * even across a reboot. POWER_DOWN follows even if STOP failed.
	 */
	if (isp->hw->fw_restore) {
		res = isp_cmd_stop(isp, 0);
		ret = isp_cmd_power_down(isp);
		res = res ?: ret;
	} else {
		res = isp_cmd_suspend(isp);
	}
	if (res) {
		isp_err(isp, "failed to stop the firmware: %d\n", res);
		return res;
	}

	if (isp_gpio_wait(isp, ISP_GPIO_0, 0x8042006)) {
		isp_err(isp, "never received magic number from firmware\n");
		return -ENODEV;
	}

	return 0;
}

/* Pass the PMU base and the DSID broadcast-clear windows. */
static int isp_set_dsid_clr(struct apple_isp *isp)
{
	const struct apple_isp_hw *hw = isp->hw;
	int err;

	/*
	 * The H17 firmware takes no PMU base, and its broadcast-clear windows
	 * in the multi-window form.
	 */
	if (hw->fw_abi == ISP_FW_ABI_H17) {
		const u64 used[] = { hw->dsid_clr_base0, hw->dsid_clr_base1,
				     hw->dsid_clr_base2, hw->dsid_clr_base3 };
		u64 bases[ISP_DSID_MULTI_BC_MAX];
		unsigned int slots = max_t(unsigned int, hw->dsid_count,
					   hw->dsid_slots);

		if (WARN_ON((!hw->dsid_clr_bases && hw->dsid_count > ARRAY_SIZE(used)) ||
			    slots > ARRAY_SIZE(bases)))
			return -EINVAL;

		for (unsigned int i = 0; i < slots; i++)
			bases[i] = i < hw->dsid_count ?
				(hw->dsid_clr_bases ? hw->dsid_clr_bases[i] : used[i]) : U64_MAX;

		return isp_cmd_set_dsid_clr_multi_bc(isp, bases, slots,
						     hw->dsid_clr_range0);
	}

	err = isp_cmd_set_isp_pmu_base(isp, hw->pmu_base);
	if (err)
		return err;

	if (hw->dsid_count == 1)
		return isp_cmd_set_dsid_clr_req_base(isp, hw->dsid_clr_base0,
						     hw->dsid_clr_range0);

	return isp_cmd_set_dsid_clr_req_base2(isp, hw->dsid_clr_base0,
					      hw->dsid_clr_base1,
					      hw->dsid_clr_base2,
					      hw->dsid_clr_base3,
					      hw->dsid_clr_range0,
					      hw->dsid_clr_range1,
					      hw->dsid_clr_range2,
					      hw->dsid_clr_range3);
}

static int isp_start_command_processor(struct apple_isp *isp)
{
	int err;

	err = isp_cmd_print_enable(isp, 1);
	if (err)
		return err;

	err = isp_set_dsid_clr(isp);
	if (err)
		return err;

	if (isp->hw->clock_scratch) {
		err = isp_cmd_pmp_ctrl_set(
			isp, isp->hw->clock_scratch, isp->hw->clock_base,
			isp->hw->clock_bit, isp->hw->clock_size,
			isp->hw->bandwidth_scratch, isp->hw->bandwidth_base,
			isp->hw->bandwidth_bit, isp->hw->bandwidth_size);
		if (err)
			return err;
	}

	err = isp_cmd_start(isp, 0);
	if (err)
		return err;

	isp_ane_attach(isp);

	/* Now we can access CISP_CMD_CH_* commands */

	return 0;
}

static void isp_collect_gc_surface(struct apple_isp *isp)
{
	struct isp_surf *tmp, *surf;

	isp->log_surf = NULL;
	isp->bt_surf = NULL;

	isp_free_released_surfaces(isp);

	list_for_each_entry_safe_reverse(surf, tmp, &isp->gc, head) {
		isp_dbg(isp, "freeing iova: %pad size: 0x%llx virt: %pS\n",
			&surf->iova, surf->size, (void *)surf->virt);
		isp_free_surface(isp, surf);
	}
}

/*
 * Stop the coprocessor and power its domains down, then release the memory
 * the firmware may still be using: its channel table, extra heap and the
 * surfaces it requested.
 */
static void isp_firmware_stop(struct apple_isp *isp)
{
	/*
	 * The ANE lets go of the endpoint while the ISP is still powered, as
	 * on macOS: the ANE firmware may ring the ISP's doorbell until then,
	 * and an access to the powered-down block hangs the fabric.
	 */
	isp_ane_detach(isp);
	isp_firmware_shutdown_stage1(isp);

	isp_firmware_shutdown_stage3(isp);
	isp_firmware_shutdown_stage2(isp);
	isp_collect_gc_surface(isp);

	/* Also leave it as loaded for a rebound driver or another kernel. */
	isp_restore_fw_memory(isp);
}

static int isp_firmware_boot(struct apple_isp *isp)
{
	int err;

	err = isp_firmware_boot_stage1(isp);
	if (err < 0) {
		/* Stage 1 stops the coprocessor and powers it down itself. */
		isp_err(isp, "failed firmware boot stage 1: %d\n", err);
		isp_collect_gc_surface(isp);
		if (cmpxchg(&isp->ipc_error, 0, err) == -ESHUTDOWN)
			cmpxchg(&isp->ipc_error, -ESHUTDOWN, err);
		/* The firmware may have run: leave its memory as loaded. */
		isp_restore_fw_memory(isp);
		return err;
	}

	/* From here on the firmware runs, and may use what it was given. */
	err = isp_firmware_boot_stage2(isp);
	if (err < 0) {
		isp_err(isp, "failed firmware boot stage 2: %d\n", err);
		goto stop;
	}

	err = isp_firmware_boot_stage3(isp);
	if (err < 0) {
		isp_err(isp, "failed firmware boot stage 3: %d\n", err);
		goto stop;
	}

	/* The old coprocessor stopped and all channel slots were initialized. */
	WRITE_ONCE(isp->ipc_error, 0);
	WRITE_ONCE(isp->ipc_quiescing, false);

	err = isp_enable_irq(isp);
	if (err < 0) {
		isp_err(isp, "failed to enable interrupts: %d\n", err);
		goto stop;
	}

	err = isp_start_command_processor(isp);
	if (err < 0) {
		isp_err(isp, "failed to start command processor: %d\n", err);
		goto disable_irqs;
	}

	flush_workqueue(isp->wq);

	return 0;

disable_irqs:
	cmpxchg(&isp->ipc_error, 0, err);
	isp_disable_irq(isp);
stop:
	if (cmpxchg(&isp->ipc_error, 0, err) == -ESHUTDOWN)
		cmpxchg(&isp->ipc_error, -ESHUTDOWN, err);
	isp_firmware_stop(isp);
	return err;
}

/* Returns true when the firmware did not stop and was forced off. */
static bool isp_firmware_shutdown(struct apple_isp *isp)
{
	bool forced;

	flush_workqueue(isp->wq);

	if (!READ_ONCE(isp->ipc_error))
		isp_ane_unset(isp);

	/*
	 * Stop the coprocessor before releasing any memory the firmware
	 * uses, also when it did not acknowledge the stop request.
	 */
	forced = isp_stop_command_processor(isp);
	if (forced) {
		dev_warn(isp->dev, "firmware did not stop, stopping the coprocessor\n");
		isp_ane_firmware_failed(isp);
	}
	/* Also stop a receive thread whose producer never leaves a gap. */
	cmpxchg(&isp->ipc_error, 0, -ESHUTDOWN);
	isp_disable_irq(isp);
	isp_firmware_stop(isp);
	return forced;
}

/*
 * After a restart, the firmware must find the camera found at probe. The
 * query also shows that it takes commands.
 */
static int isp_check_restarted(struct apple_isp *isp)
{
	struct cmd_config_get args = {};
	int err;

	err = isp_cmd_config_get(isp, &args);
	if (err)
		return err;

	if (min_t(u32, args.num_channels, ISP_MAX_CHANNELS) != isp->num_channels) {
		isp_err(isp, "firmware found %u channels after a restart, %d before\n",
			args.num_channels, isp->num_channels);
		return -ENODEV;
	}

	return 0;
}

/*
 * Resident firmware (hw->resident_fw) is loaded by the bootloader and
 * changes its own memory as it runs. It is booted at probe, or with
 * deferred_start at the first stream, and runs until the driver is unbound,
 * probe fails, the system hibernates or a sleep powers the SoC down;
 * suspend-to-idle keeps it running. With hw->fw_restart it starts again, and
 * rebuilds that memory itself; other stopped firmware stays down until the
 * next system boot.
 */
int apple_isp_firmware_boot(struct apple_isp *isp)
{
	bool restart = isp->hw->resident_fw && isp->fw.started;
	int err;

	switch (isp->fw_state) {
	case ISP_FW_OFF:
		break;
	case ISP_FW_RUNNING:
		/* Resident or idling firmware keeps running between streams. */
		err = READ_ONCE(isp->ipc_error);
		if (err)
			return err;
		isp->fw_idle = false;
		return 0;
	case ISP_FW_DEAD:
		dev_err_ratelimited(isp->dev,
				    "firmware was stopped and cannot be restarted before the next boot\n");
		return -EIO;
	}

	/* The firmware starts with new rings. */
	isp->ipc_stale = NULL;
	isp->ipc_failed = false;

	/* Needs to be power cycled for IOMMU to behave correctly */
	err = pm_runtime_resume_and_get(isp->dev);
	if (err < 0) {
		dev_err(isp->dev, "failed to enable power: %d\n", err);
		return err;
	}

	err = isp_firmware_boot(isp);
	if (!err && restart) {
		err = isp_check_restarted(isp);
		if (err)
			isp_firmware_shutdown(isp);
	}
	if (err) {
		dev_err(isp->dev, "failed to boot firmware: %d\n", err);
		pm_runtime_put_sync(isp->dev);
		/* Firmware that starts again can be tried again at the next open. */
		if (isp->hw->resident_fw && !isp->hw->fw_restart)
			isp->fw_state = ISP_FW_DEAD;
		return err;
	}

	isp->fw_state = ISP_FW_RUNNING;

	return 0;
}

/* The end of a stream or of the camera detection */
void apple_isp_firmware_shutdown(struct apple_isp *isp)
{
	if ((!isp->hw->resident_fw && !isp->hw->fw_idle_ms) ||
	    READ_ONCE(isp->ipc_error)) {
		apple_isp_firmware_halt(isp);
		return;
	}

	/*
	 * Resident or idling firmware keeps running, so the surfaces it
	 * allocated for the stream and freed again are not collected by a
	 * firmware stop. The stream has stopped, so free them now: wait for
	 * the interrupt thread to finish the free requests the firmware has
	 * already sent.
	 */
	if (isp->fw_state != ISP_FW_RUNNING)
		return;

	/* Finish a fair receive round even if the producer keeps refilling. */
	WRITE_ONCE(isp->ipc_quiescing, true);
	disable_irq(isp->irq);
	/* No receive handler can race this lifetime decision while disabled. */
	if (READ_ONCE(isp->ipc_error)) {
		apple_isp_firmware_halt(isp);
		return;
	}
	isp_free_released_surfaces(isp);
	WRITE_ONCE(isp->ipc_quiescing, false);
	enable_irq(isp->irq);

	/*
	 * Firmware that starts again goes down after the stream, at once or, with
	 * hw->fw_idle_ms, once it has idled that long, as macOS's camera service
	 * powers it off. A system sleep finds it off either way: idle firmware is
	 * stopped before the sleep begins (apple_isp_pm_notify()). The DRAM-kept
	 * wake runs the ISP itself and needs it left that way.
	 */
	if (isp->hw->fw_restart && !isp->hw->fw_idle_ms)
		apple_isp_firmware_halt(isp);

	/* Not on isp->wq: the stop flushes that. */
	if (isp->hw->fw_idle_ms && isp->fw_state == ISP_FW_RUNNING) {
		isp->fw_idle = true;
		mod_delayed_work(system_dfl_wq, &isp->fw_idle_work,
				 msecs_to_jiffies(isp->hw->fw_idle_ms));
	}
}

static void apple_isp_fw_idle_work(struct work_struct *work)
{
	struct apple_isp *isp = container_of(to_delayed_work(work),
					     struct apple_isp, fw_idle_work);

	mutex_lock(&isp->video_lock);
	if (isp->fw_idle)
		apple_isp_firmware_halt(isp);
	mutex_unlock(&isp->video_lock);
}

/*
 * A firmware that did not stop was forced off (an ISP assert, 2026-11-21, or
 * a stop command that timed out, "coproc not in WFI"), so it never sent the
 * camera module its power-down: the sensor stayed powered and its green light
 * on until the next camera use. Firmware that starts again (hw->fw_restart) is
 * booted once more and stopped the normal way, which powers the module down.
 * Only once: a second forced stop is left as it is.
 */
static void apple_isp_fw_recover_work(struct work_struct *work)
{
	struct apple_isp *isp = container_of(to_delayed_work(work),
					     struct apple_isp, fw_recover_work);
	int err;

	mutex_lock(&isp->video_lock);
	if (isp->fw_state == ISP_FW_OFF) {
		isp->fw_recovering = true;
		err = apple_isp_firmware_boot(isp);
		/* A second forced stop powers nothing down either. */
		if (!err && apple_isp_firmware_halt(isp))
			err = -ETIMEDOUT;
		isp->fw_recovering = false;
		if (err)
			dev_warn(isp->dev, "crashed firmware: restart to power the camera down failed (%d); the camera light may stay on until the next camera start\n",
				 err);
		else
			dev_info(isp->dev, "crashed firmware: restarted and stopped it to power the camera down\n");
	}
	mutex_unlock(&isp->video_lock);
}

void apple_isp_firmware_init(struct apple_isp *isp)
{
	INIT_DELAYED_WORK(&isp->fw_idle_work, apple_isp_fw_idle_work);
	INIT_DELAYED_WORK(&isp->fw_recover_work, apple_isp_fw_recover_work);
}

/*
 * Stop idling firmware now, and wait for a stop that was due. If a stop was
 * forced, fw_recover_work stays due: the camera module still has power.
 */
void apple_isp_firmware_flush(struct apple_isp *isp)
{
	if (isp->hw->fw_idle_ms) {
		cancel_delayed_work_sync(&isp->fw_idle_work);
		mutex_lock(&isp->video_lock);
		if (isp->fw_idle)
			apple_isp_firmware_halt(isp);
		mutex_unlock(&isp->video_lock);
	}
}

/*
 * Stop the firmware; resident firmware without hw->fw_restart stays down.
 * Returns true when it did not stop and was forced off.
 */
bool apple_isp_firmware_halt(struct apple_isp *isp)
{
	bool forced;

	/* Only a capture services the watchdog, but be sure. */
	apple_isp_wdt_stop(isp);

	if (isp->fw_state != ISP_FW_RUNNING)
		return false;

	/* After an IPC error the stop is forced too: the firmware takes no stop. */
	forced = isp_firmware_shutdown(isp);
	pm_runtime_put_sync(isp->dev);
	isp->ipc_stale = NULL;
	isp->fw_idle = false;
	isp->fw_state = isp->hw->resident_fw && !isp->hw->fw_restart ?
				ISP_FW_DEAD : ISP_FW_OFF;
	/* Freezable: a restart due when the system sleeps runs after the wake. */
	if (forced && isp->hw->fw_restart && !isp->fw_recovering)
		mod_delayed_work(system_freezable_wq, &isp->fw_recover_work,
				 msecs_to_jiffies(500));
	return forced;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_VIDEO_APPLE_ISP_KUNIT_TEST) && !defined(MODULE)
/*
 * KUnit tests for Apple ISP firmware channel and surface lifecycle cleanup,
 * built into isp-fw.c.
 */

#include <kunit/device.h>
#include <kunit/test.h>
#include <linux/iommu.h>
#include <linux/sizes.h>

struct isp_fw_test_iommu {
	struct iommu_domain domain;
};

static int isp_fw_test_map_pages(struct iommu_domain *domain,
				 unsigned long iova, phys_addr_t paddr,
				 size_t pgsize, size_t pgcount, int prot,
				 gfp_t gfp, size_t *mapped)
{
	*mapped = pgsize * pgcount;
	return 0;
}

static size_t isp_fw_test_unmap_pages(struct iommu_domain *domain,
				      unsigned long iova, size_t pgsize,
				      size_t pgcount,
				      struct iommu_iotlb_gather *gather)
{
	return pgsize * pgcount;
}

static const struct iommu_domain_ops isp_fw_test_iommu_ops = {
	.map_pages = isp_fw_test_map_pages,
	.unmap_pages = isp_fw_test_unmap_pages,
};

static const struct apple_isp_hw isp_fw_test_hw = {
	.gen = ISP_GEN_T8103,
	.fw_abi = ISP_FW_ABI_LEGACY,
};

static void isp_fw_test_destroy_iovas(void *data)
{
	mtree_destroy(data);
}

static struct apple_isp *isp_fw_test_alloc(struct kunit *test, u32 **gpio_regs,
					   struct isp_surf **ipc_surf_out)
{
	struct isp_fw_test_iommu *fake;
	struct apple_isp *isp;
	struct isp_surf *ipc_surf;
	u32 *gpio;

	isp = kunit_kzalloc(test, sizeof(*isp), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, isp);

	isp->dev = kunit_device_register(test, "apple-isp-fw-test");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, isp->dev);
	isp->hw = &isp_fw_test_hw;
	isp->shift = PAGE_SHIFT;
	isp->fw_iova_mask = GENMASK_ULL(31, 0);
	isp->fw.heap_top = SZ_1M;
	isp->iova_size = SZ_1M;
	mt_init_flags(&isp->iovas, MT_FLAGS_ALLOC_RANGE);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, isp_fw_test_destroy_iovas,
						  &isp->iovas),
			0);
	INIT_LIST_HEAD(&isp->gc);
	INIT_LIST_HEAD(&isp->gc_released);
	mutex_init(&isp->gc_lock);

	fake = kunit_kzalloc(test, sizeof(*fake), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake);
	fake->domain.type = IOMMU_DOMAIN_UNMANAGED;
	fake->domain.ops = &isp_fw_test_iommu_ops;
	fake->domain.pgsize_bitmap = PAGE_SIZE | SZ_16K;
	fake->domain.geometry.aperture_end = ~0ULL;
	isp->domain = &fake->domain;

	gpio = kunit_kcalloc(test, 16, sizeof(*gpio), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, gpio);
	isp->gpio = (void __iomem *)gpio;
	if (gpio_regs)
		*gpio_regs = gpio;

	if (ipc_surf_out) {
		ipc_surf = kunit_kzalloc(test, sizeof(*ipc_surf), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ipc_surf);
		ipc_surf->iova = 0x100000;
		ipc_surf->size = ISP_FIRMWARE_IPC_SIZE;
		ipc_surf->virt = kunit_kzalloc(test, ipc_surf->size, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, ipc_surf->virt);
		isp->ipc_surf = ipc_surf;
		isp->ipc_boot_iova = ipc_surf->iova + 0x1000;
		isp->ipc_boot_size = 0x1000;
		*ipc_surf_out = ipc_surf;
	}

	return isp;
}

static void isp_fw_test_populate_chans(struct isp_surf *ipc_surf,
				       unsigned int count)
{
	static const char *const names[7] = {
		"TERMINAL", "IO", "DEBUG", "BUF_H2T",
		"BUF_T2H", "SHAREDMALLOC", "IO_T2H",
	};
	static const u32 types[7] = {
		ISP_IPC_CHAN_TYPE_REPORT,
		ISP_IPC_CHAN_TYPE_COMMAND,
		ISP_IPC_CHAN_TYPE_COMMAND,
		ISP_IPC_CHAN_TYPE_COMMAND,
		ISP_IPC_CHAN_TYPE_REPORT,
		ISP_IPC_CHAN_TYPE_REPORT,
		ISP_IPC_CHAN_TYPE_REPLY,
	};
	struct isp_chan_desc *table = ipc_surf->virt;

	for (unsigned int i = 0; i < count; i++) {
		strscpy(table[i].name, names[i], sizeof(table[i].name));
		table[i].type = types[i];
		table[i].src = i;
		table[i].num = 4;
		table[i].iova = ipc_surf->iova + 0x4000 + i * 0x1000;
	}
}

static void isp_fw_test_free_channel_info_clears_ptrs(struct kunit *test)
{
	struct isp_surf *ipc_surf;
	struct cmd_stop_key key;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	isp->num_ipc_chans = 7;
	isp_fw_test_populate_chans(ipc_surf, 7);
	gpio[ISP_GPIO_0 / sizeof(u32)] = lower_32_bits(ipc_surf->iova);
	gpio[ISP_GPIO_1 / sizeof(u32)] = upper_32_bits(ipc_surf->iova);

	KUNIT_ASSERT_EQ(test, isp_fill_channel_info(isp), 0);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_tm);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_io);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_dg);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bh);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_bt);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_sm);
	KUNIT_ASSERT_NOT_NULL(test, isp->chan_it);

	isp_free_channel_info(isp);

	KUNIT_EXPECT_NULL(test, isp->ipc_chans);
	KUNIT_EXPECT_EQ(test, isp->num_ipc_chans, 0);
	KUNIT_EXPECT_NULL(test, isp->chan_tm);
	KUNIT_EXPECT_NULL(test, isp->chan_io);
	KUNIT_EXPECT_NULL(test, isp->chan_dg);
	KUNIT_EXPECT_NULL(test, isp->chan_bh);
	KUNIT_EXPECT_NULL(test, isp->chan_bt);
	KUNIT_EXPECT_NULL(test, isp->chan_sm);
	KUNIT_EXPECT_NULL(test, isp->chan_it);

	/* Only call stop_key_get once chan_dg is cleared to avoid UAF. */
	KUNIT_ASSERT_NULL(test, isp->chan_dg);
	KUNIT_EXPECT_EQ(test, isp_cmd_stop_key_get(isp, &key), -ENODEV);
}

static void isp_fw_test_fill_channel_partial_failure_clears_ptrs(struct kunit *test)
{
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	isp->num_ipc_chans = 6;
	isp_fw_test_populate_chans(ipc_surf, 6);
	gpio[ISP_GPIO_0 / sizeof(u32)] = lower_32_bits(ipc_surf->iova);
	gpio[ISP_GPIO_1 / sizeof(u32)] = upper_32_bits(ipc_surf->iova);

	KUNIT_EXPECT_EQ(test, isp_fill_channel_info(isp), -EIO);
	KUNIT_EXPECT_NULL(test, isp->ipc_chans);
	KUNIT_EXPECT_EQ(test, isp->num_ipc_chans, 0);
	KUNIT_EXPECT_NULL(test, isp->chan_tm);
	KUNIT_EXPECT_NULL(test, isp->chan_io);
	KUNIT_EXPECT_NULL(test, isp->chan_dg);
	KUNIT_EXPECT_NULL(test, isp->chan_bh);
	KUNIT_EXPECT_NULL(test, isp->chan_bt);
	KUNIT_EXPECT_NULL(test, isp->chan_sm);
	KUNIT_EXPECT_NULL(test, isp->chan_it);
}

static void isp_fw_test_stage2_invalid_count_preserves_state(struct kunit *test)
{
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	gpio[ISP_GPIO_0 / sizeof(u32)] = ISP_IPC_MAX_CHANNELS + 1;
	gpio[ISP_GPIO_1 / sizeof(u32)] = 0;

	KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -ENODEV);
	KUNIT_EXPECT_EQ(test, isp->num_ipc_chans, 0);

	/* Valid count but out-of-range args_offset must not leave num_ipc_chans set. */
	gpio[ISP_GPIO_0 / sizeof(u32)] = 7;
	gpio[ISP_GPIO_1 / sizeof(u32)] = 0xffffffff;

	KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -EIO);
	KUNIT_EXPECT_EQ(test, isp->num_ipc_chans, 0);
}

static void isp_fw_test_surface_cleanup_clears_ptrs(struct kunit *test)
{
	struct apple_isp *isp;

	isp = isp_fw_test_alloc(test, NULL, NULL);

	KUNIT_ASSERT_EQ(test, apple_isp_alloc_firmware_surface(isp), 0);
	KUNIT_ASSERT_NOT_NULL(test, isp->ipc_surf);
	KUNIT_ASSERT_NOT_NULL(test, isp->data_surf);

	apple_isp_free_firmware_surface(isp);

	KUNIT_EXPECT_NULL(test, isp->ipc_surf);
	KUNIT_EXPECT_NULL(test, isp->data_surf);
	KUNIT_EXPECT_NULL(test, isp->main_tail_surf);

	/* Safe idempotent free once pointers are cleared. */
	KUNIT_ASSERT_NULL(test, isp->ipc_surf);
	KUNIT_ASSERT_NULL(test, isp->data_surf);
	apple_isp_free_firmware_surface(isp);

	/* Force data_surf allocation failure after ipc_surf succeeds. */
	isp->iova_size = ISP_FIRMWARE_IPC_SIZE;
	KUNIT_EXPECT_EQ(test, apple_isp_alloc_firmware_surface(isp), -ENOMEM);
	KUNIT_EXPECT_NULL(test, isp->ipc_surf);
	KUNIT_EXPECT_NULL(test, isp->data_surf);
	KUNIT_EXPECT_NULL(test, isp->main_tail_surf);
}

static void isp_fw_test_stage2_alignment_and_legacy_bounds(struct kunit *test)
{
	static const u32 bad_offsets[] = { 0x1, 0x4, 0x8, 0xc, 0xf };
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	gpio[ISP_GPIO_0 / sizeof(u32)] = 7;
	gpio[ISP_GPIO_2 / sizeof(u32)] = 0;
	gpio[ISP_GPIO_3 / sizeof(u32)] = SZ_16K;

	/* Unaligned args_offset must be rejected before setting cmd_iova/cmd_virt. */
	for (unsigned int i = 0; i < ARRAY_SIZE(bad_offsets); i++) {
		gpio[ISP_GPIO_1 / sizeof(u32)] = bad_offsets[i];
		KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -EIO);
		KUNIT_EXPECT_NULL(test, isp->cmd_virt);
		KUNIT_EXPECT_EQ(test, isp->cmd_iova, (dma_addr_t)0);
	}

	/* Legacy heap_top low 32 bits >= 0x10000000 would underflow shared_size. */
	gpio[ISP_GPIO_1 / sizeof(u32)] = 0;
	isp->fw.heap_top = ISP_LEGACY_SHARED_LIMIT;
	KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -EINVAL);
	isp->fw.heap_top = 0x10000000000ULL + ISP_LEGACY_SHARED_LIMIT;
	KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -EINVAL);

	/* Legacy args_iova crossing a 4 GiB boundary would wrap u32 unk_iova1. */
	isp->fw.heap_top = SZ_1M;
	ipc_surf->iova = 0x100000000ULL - 0x100;
	ipc_surf->size = ISP_FIRMWARE_IPC_SIZE;
	gpio[ISP_GPIO_1 / sizeof(u32)] = 0;
	KUNIT_EXPECT_EQ(test, isp_firmware_boot_stage2(isp), -EIO);
	KUNIT_EXPECT_NULL(test, isp->cmd_virt);
}

static void isp_fw_test_clear_dangling_cmd_virt(struct kunit *test)
{
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;

	isp = isp_fw_test_alloc(test, NULL, &ipc_surf);
	isp->cmd_virt = ipc_surf->virt;
	isp->cmd_iova = ipc_surf->iova + 0x200;
	isp->ipc_boot_iova = ipc_surf->iova + 0x40;
	isp->ipc_boot_size = 0x1000;

	/* Shutdown stage 2 clears boot-area pointers even without extra_surf. */
	isp_firmware_shutdown_stage2(isp);
	KUNIT_EXPECT_NULL(test, isp->cmd_virt);
	KUNIT_EXPECT_EQ(test, isp->cmd_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, isp->ipc_boot_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, isp->ipc_boot_size, (size_t)0);

	/* Freeing firmware surfaces also clears cmd_virt before vmap release. */
	isp->ipc_surf = NULL;
	KUNIT_ASSERT_EQ(test, apple_isp_alloc_firmware_surface(isp), 0);
	isp->cmd_virt = isp->ipc_surf->virt;
	isp->cmd_iova = isp->ipc_surf->iova + 0x200;
	isp->ipc_boot_iova = isp->ipc_surf->iova + 0x40;
	isp->ipc_boot_size = 0x1000;

	apple_isp_free_firmware_surface(isp);
	KUNIT_EXPECT_NULL(test, isp->ipc_surf);
	KUNIT_EXPECT_NULL(test, isp->cmd_virt);
	KUNIT_EXPECT_EQ(test, isp->cmd_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, isp->ipc_boot_iova, (dma_addr_t)0);
	KUNIT_EXPECT_EQ(test, isp->ipc_boot_size, (size_t)0);
}

static void isp_fw_test_channel_bounds_and_directions(struct kunit *test)
{
	struct isp_chan_desc *table;
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	gpio[ISP_GPIO_0 / sizeof(u32)] = lower_32_bits(ipc_surf->iova);
	gpio[ISP_GPIO_1 / sizeof(u32)] = upper_32_bits(ipc_surf->iova);

	/* Out-of-bounds num_ipc_chans must fail before indexing stack reserved[]. */
	isp->num_ipc_chans = 0;
	KUNIT_EXPECT_EQ(test, isp_fill_channel_info(isp), -EIO);
	isp->num_ipc_chans = -1;
	KUNIT_EXPECT_EQ(test, isp_fill_channel_info(isp), -EIO);
	isp->num_ipc_chans = ISP_IPC_MAX_CHANNELS + 1;
	KUNIT_EXPECT_EQ(test, isp_fill_channel_info(isp), -EIO);

	/*
	 * Real T8103 firmware uses REPLY for BUF_T2H/SHAREDMALLOC/IO_T2H,
	 * REPORT for TERMINAL, COMMAND for IO/DEBUG/BUF_H2T, and shared
	 * doorbell bits across IO/DEBUG (src 1) and T2H rings (src 3).
	 */
	isp->num_ipc_chans = 7;
	isp_fw_test_populate_chans(ipc_surf, 7);
	table = ipc_surf->virt;
	table[0].type = ISP_IPC_CHAN_TYPE_REPORT;
	table[0].src = 0;
	table[1].src = 1;
	table[2].src = 1;
	table[3].src = 2;
	table[4].type = ISP_IPC_CHAN_TYPE_REPLY;
	table[4].src = 3;
	table[5].type = ISP_IPC_CHAN_TYPE_REPLY;
	table[5].src = 3;
	table[6].type = ISP_IPC_CHAN_TYPE_REPLY;
	table[6].src = 3;
	KUNIT_ASSERT_EQ(test, isp_fill_channel_info(isp), 0);
	isp_free_channel_info(isp);

	/* Every required channel must match its H2T vs T2H direction. */
	for (unsigned int i = 0; i < 7; i++) {
		u32 bad_type;

		isp->num_ipc_chans = 7;
		isp_fw_test_populate_chans(ipc_surf, 7);
		bad_type = table[i].type == ISP_IPC_CHAN_TYPE_COMMAND ?
			   ISP_IPC_CHAN_TYPE_REPLY : ISP_IPC_CHAN_TYPE_COMMAND;
		table[i].type = bad_type;
		KUNIT_EXPECT_EQ_MSG(test, isp_fill_channel_info(isp), -EIO,
				    "channel %u accepted wrong direction %u",
				    i, bad_type);
		KUNIT_EXPECT_NULL(test, isp->ipc_chans);
		KUNIT_EXPECT_EQ(test, isp->num_ipc_chans, 0);
	}
}

static int isp_fw_test_stub_err;

static int isp_fw_test_stage_ok(struct apple_isp *isp)
{
	return 0;
}

static int isp_fw_test_stage_fail(struct apple_isp *isp)
{
	return isp_fw_test_stub_err;
}

static void isp_fw_test_boot_replaces_eshutdown_preserves_error(struct kunit *test)
{
	struct isp_surf *ipc_surf;
	struct apple_isp *isp;
	u32 *gpio;

	isp = isp_fw_test_alloc(test, &gpio, &ipc_surf);
	isp_fw_test_stub_err = -ENODEV;

	/* Stage 1 failure replaces stale -ESHUTDOWN but preserves real -ETIME. */
	kunit_activate_static_stub(test, isp_firmware_boot_stage1,
				   isp_fw_test_stage_fail);
	WRITE_ONCE(isp->ipc_error, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -ENODEV);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -ENODEV);

	WRITE_ONCE(isp->ipc_error, -ETIME);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -ENODEV);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -ETIME);

	/* Stage 2 failure replaces stale -ESHUTDOWN but preserves real -ETIME. */
	kunit_activate_static_stub(test, isp_firmware_boot_stage1,
				   isp_fw_test_stage_ok);
	kunit_activate_static_stub(test, isp_firmware_boot_stage2,
				   isp_fw_test_stage_fail);
	isp_fw_test_stub_err = -EIO;
	WRITE_ONCE(isp->ipc_error, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -EIO);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -EIO);

	WRITE_ONCE(isp->ipc_error, -ETIME);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -EIO);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -ETIME);

	/* Stage 3 failure replaces stale -ESHUTDOWN but preserves real -ETIME. */
	kunit_activate_static_stub(test, isp_firmware_boot_stage2,
				   isp_fw_test_stage_ok);
	kunit_activate_static_stub(test, isp_firmware_boot_stage3,
				   isp_fw_test_stage_fail);
	isp_fw_test_stub_err = -ENOMEM;
	WRITE_ONCE(isp->ipc_error, -ESHUTDOWN);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -ENOMEM);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -ENOMEM);

	WRITE_ONCE(isp->ipc_error, -ETIME);
	KUNIT_EXPECT_EQ(test, isp_firmware_boot(isp), -ENOMEM);
	KUNIT_EXPECT_EQ(test, READ_ONCE(isp->ipc_error), -ETIME);
}

static struct kunit_case apple_isp_fw_test_cases[] = {
	KUNIT_CASE(isp_fw_test_free_channel_info_clears_ptrs),
	KUNIT_CASE(isp_fw_test_fill_channel_partial_failure_clears_ptrs),
	KUNIT_CASE(isp_fw_test_stage2_invalid_count_preserves_state),
	KUNIT_CASE(isp_fw_test_surface_cleanup_clears_ptrs),
	KUNIT_CASE(isp_fw_test_stage2_alignment_and_legacy_bounds),
	KUNIT_CASE(isp_fw_test_clear_dangling_cmd_virt),
	KUNIT_CASE(isp_fw_test_channel_bounds_and_directions),
	KUNIT_CASE(isp_fw_test_boot_replaces_eshutdown_preserves_error),
	{}
};

static struct kunit_suite apple_isp_fw_test_suite = {
	.name = "apple-isp-fw",
	.test_cases = apple_isp_fw_test_cases,
};

kunit_test_suite(apple_isp_fw_test_suite);
#endif
