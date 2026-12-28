/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared by the files of the apple-dart module only: nothing here is exported. */
#ifndef __APPLE_DART_INTERNAL_H
#define __APPLE_DART_INTERNAL_H

#include <kunit/static_stub.h>
#include <linux/apple_gl2_dma.h>
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/dev_printk.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/list.h>
#include <linux/platform_device.h>
#include <linux/ratelimit.h>
#include <linux/semaphore.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/wait.h>

#define DART_MAX_STREAMS 256
#define DART_MAX_TTBR 4
#define MAX_DARTS_PER_DEVICE 8
#define DART_PCIEC_PAGE_SHIFT 14
#define DART_PCIEC_ADDR_WIDTH 42
#define DART_PCIEC_STREAMS 64

/* Common registers */

#define DART_PARAMS1 0x00
#define DART_PARAMS1_PAGE_SHIFT GENMASK(27, 24)

#define DART_PARAMS2 0x04
#define DART_PARAMS2_BYPASS_SUPPORT BIT(0)

/* T8020/T6000 registers */

#define DART_T8020_STREAM_COMMAND 0x20
#define DART_T8020_STREAM_COMMAND_BUSY BIT(2)
#define DART_T8020_STREAM_COMMAND_INVALIDATE BIT(20)

#define DART_T8020_STREAM_SELECT 0x34

#define DART_T8020_ERROR 0x40
#define DART_T8020_ERROR_STREAM GENMASK(27, 24)
#define DART_T8020_ERROR_CODE GENMASK(11, 0)
#define DART_T8020_ERROR_FLAG BIT(31)

#define DART_T8020_ERROR_READ_FAULT BIT(4)
#define DART_T8020_ERROR_WRITE_FAULT BIT(3)
#define DART_T8020_ERROR_NO_PTE BIT(2)
#define DART_T8020_ERROR_NO_PMD BIT(1)
#define DART_T8020_ERROR_NO_TTBR BIT(0)

#define DART_T8020_CONFIG 0x60
#define DART_T8020_CONFIG_LOCK BIT(15)

#define DART_STREAM_COMMAND_BUSY_TIMEOUT 100

#define DART_T8020_ERROR_ADDR_HI 0x54
#define DART_T8020_ERROR_ADDR_LO 0x50

#define DART_T8020_STREAMS_ENABLE 0xfc

#define DART_T8020_REMAP       	0x80

#define DART_REMAP_MASK(sid)  GENMASK(7 + (8 * (sid % 4)), 8 * (sid % 4))
#define DART_REMAP(dart, sid) ((dart)->regs + DART_T8020_REMAP + ((sid) & ~0x3))

#define DART_T8020_TCR                  0x100
#define DART_T8020_TCR_TRANSLATE_ENABLE BIT(7)
#define DART_T8020_TCR_BYPASS_DART      BIT(8)
#define DART_T8020_TCR_BYPASS_DAPF      BIT(12)
#define DART_T8020_TCR_REMAP_ENABLE     BIT(24)

#define DART_T8020_TTBR       0x200
#define DART_T8020_USB4_TTBR  0x400
#define DART_T8020_TTBR_VALID BIT(31)
#define DART_T8020_TTBR_ADDR_FIELD_SHIFT 0
#define DART_T8020_TTBR_SHIFT 12

/* T8110 registers */

#define DART_T8110_PARAMS3 0x08
#define DART_T8110_PARAMS3_PA_WIDTH GENMASK(29, 24)
#define DART_T8110_PARAMS3_VA_WIDTH GENMASK(21, 16)
#define DART_T8110_PARAMS3_VER_MAJ GENMASK(15, 8)
#define DART_T8110_PARAMS3_VER_MIN GENMASK(7, 0)

#define DART_T8110_PARAMS4 0x0c
#define DART_T8110_PARAMS4_NUM_CLIENTS GENMASK(24, 16)
#define DART_T8110_PARAMS4_NUM_SIDS GENMASK(8, 0)

#define DART_T8110_TLB_CMD              0x80
#define DART_T8110_TLB_CMD_BUSY         BIT(31)
#define DART_T8110_TLB_CMD_OP           GENMASK(10, 8)
#define DART_T8110_TLB_CMD_OP_FLUSH_ALL 0
#define DART_T8110_TLB_CMD_OP_FLUSH_SID 1
#define DART_T8110_TLB_CMD_OP_FLUSH_UNLOCK 4
#define DART_T8110_TLB_CMD_V2 BIT(15)
#define DART_T8110_TLB_CMD_RANGE BIT(14)
#define DART_T8110_TLB_CMD_STT BIT(13)
/* A second TLB busy flag (bit 0), polled on the J713 external display DARTs */
#define DART_T8110_TLB_BUSY2 0x604
#define DART_T8110_TLB_START 0x98
#define DART_T8110_TLB_END 0xa0
#define DART_T8110_FLUSH_BUSY_TIMEOUT 2000
/* How much longer a range invalidate may stall, polled how often: apple_dart_t8110_tlb_wait() */
#define DART_T8110_FLUSH_STALL_TIMEOUT 250000
#define DART_T8110_FLUSH_STALL_POLL 10
#define DART_T8110_TLB_CMD_STREAM       GENMASK(7, 0)

#define DART_T8110_ERROR 0x100
#define DART_T8110_ERROR_STREAM GENMASK(27, 20)
#define DART_T8110_ERROR_CODE GENMASK(14, 0)
#define DART_T8110_ERROR_FLAG BIT(31)

#define DART_T8110_ERROR_MASK 0x104
#define DART_T8110_V2_ERROR_MASK 0x4060

#define DART_T8110_ERROR_READ_FAULT BIT(5)
#define DART_T8110_ERROR_WRITE_FAULT BIT(4)
#define DART_T8110_ERROR_NO_PTE BIT(3)
#define DART_T8110_ERROR_NO_PMD BIT(2)
#define DART_T8110_ERROR_NO_PGD BIT(1)
#define DART_T8110_ERROR_NO_TTBR BIT(0)

#define DART_T8110_ERROR_ADDR_LO 0x170
#define DART_T8110_ERROR_ADDR_HI 0x174

#define DART_T8110_ERROR_STREAMS 0x1c0

#define DART_T8110_EXCEPTION(i) (0x4000 + 4 * (i))
#define DART_T8110_ERR_SID(sid) (0x8000 + 0x40 * (sid))
#define DART_T8110_ERR_SID_STATUS(sid) (DART_T8110_ERR_SID(sid) + 0x00)
#define DART_T8110_ERR_SID_STATUS_WRITE BIT(8)
#define DART_T8110_EXCEPTION_CODE GENMASK(3, 0)
#define DART_T8110_EXCEPTION_LEVEL GENMASK(13, 12)

/* DART v2.3 adds a block-level exception summary. */
#define DART_T8110_BLOCK_ERROR 0x704
#define DART_T8110_BLOCK_ERROR_MASK 0x777

#define DART_T8110_EXCEPTION_INFO(sid) (0x8000 + 0x40 * (sid))
#define DART_T8110_EXCEPTION_ADDR_LO(sid) (DART_T8110_ERR_SID(sid) + 0x8)
#define DART_T8110_EXCEPTION_ADDR_HI(sid) (DART_T8110_ERR_SID(sid) + 0xc)

#define DART_T8110_PROTECT 0x200
#define DART_T8110_UNPROTECT 0x204
#define DART_T8110_PROTECT_LOCK 0x208
#define DART_T8110_PROTECT_TTBR_TCR BIT(0)
#define DART_T8110_DIAG_LOCK 0x210
#define DART_T8110_DIAG_LOCK_ON_ERR BIT(1)

#define DART_T8110_ENABLE_STREAMS  0xc00
#define DART_T8110_DISABLE_STREAMS 0xc20

/*
 * Revision 2.2 and later moved the error mask; 2.4 also moved the error
 * status, the error interrupt enable and the per-stream error enables.
 */
#define DART_T8110_V2_ERROR_MASK 0x4060
#define DART_T8110_ERR_IRQ_STATUS 0x704
#define DART_T8110_ERR_IRQ_ENABLE 0x700
#define DART_T8110_ERR_SID_ENABLE(i) (0x720 + 4 * (i))
#define DART_T8110_V24_ERR_IRQ_STATUS 0x4204
#define DART_T8110_V24_ERR_IRQ_ENABLE 0x4200
#define DART_T8110_V24_ERR_SID_ENABLE(i) (0x4220 + 4 * (i))

/* PARAMS1 bit 29: client partitions (the 0x800.. registers) exist. */
#define DART_T8110_PARAMS1_CLIENT_PARTITIONS BIT(29)
#define DART_T8110_CLIENT_PARTITION_BASE 0x800
#define DART_T8110_CLIENT_PARTITION_END 0x1000
/* PARAMS2 bit 4: a translation context cache that a full flush leaves alone. */
#define DART_T8110_PARAMS2_CTC BIT(4)
#define DART_T8110_CTC_FLUSH 0x600

/* Per-port outstanding transactions; the port counts are in PARAMS2. */
#define DART_T8110_OUTSTANDING(port) (0x230 + 4 * (port))
#define DART_T8110_PARAMS2_READ_PORTS  GENMASK(18, 16)
#define DART_T8110_PARAMS2_WRITE_PORTS GENMASK(22, 20)
/* How long the power-down and power-up wait for transactions to drain. */
#define DART_T8110_IDLE_TIMEOUT_US 1000
/* TLB command of the power-down path: flush everything, also stream table state. */
#define DART_T8110_TLB_CMD_POWERDOWN (DART_T8110_TLB_CMD_V2 | DART_T8110_TLB_CMD_STT)

/*
 * PS_PROT ("clock protection") bank: one slice per protected DART. An
 * enabled slice (bit 4) guards a power-state register of the DART's power
 * domain; the native DART power-down clears bit 4 after its streams are
 * disabled and flushed, and power-up sets it again.
 */
#define APPLE_PS_PROT_ENABLE		0x20
#define APPLE_PS_PROT_LOCK		0x24
#define APPLE_PS_PROT_SLICE(n)		(0x100 + 0x40 * (n))
#define APPLE_PS_PROT_SLICES		64
#define APPLE_PS_PROT_SLICE_ON		BIT(4)

#define DART_T8110_TCR                  0x1000
#define DART_T8110_TCR_REMAP            GENMASK(11, 8)
#define DART_T8110_TCR_REMAP_ENABLE     BIT(7)
#define DART_T8110_TCR_FOUR_LEVEL       BIT(3)
#define DART_T8110_TCR_BYPASS_DAPF      BIT(2)
#define DART_T8110_TCR_BYPASS_DART      BIT(1)
#define DART_T8110_TCR_TRANSLATE_ENABLE BIT(0)

#define DART_T8110_TTBR       0x1400
#define DART_T8110_TTBR_VALID BIT(0)
#define DART_T8110_TTBR_ADDR_FIELD_SHIFT 2
#define DART_T8110_TTBR_SHIFT 14

#define DART_TCR(dart, sid) ((dart)->hw->tcr + ((sid) << 2))

#define DART_TTBR(dart, sid, idx) ((dart)->hw->ttbr + \
				   (((dart)->hw->ttbr_count * (sid)) << 2) + \
				   ((idx) << 2))

struct apple_dart_stream_map;
struct apple_dart_dcp;

enum dart_type {
	DART_T8020,
	DART_T6000,
	DART_T8110,
};

struct apple_dart;

struct apple_dart_hw {
	enum dart_type type;
	/* T8110 register layout, SPTM-owned TLB invalidation (T8152) */
	bool gen3;
	irqreturn_t (*irq_handler)(int irq, void *dev);
	int (*invalidate_tlb)(struct apple_dart_stream_map *stream_map);
	int (*enable_remap)(struct apple_dart *dart, int sid, int remap_to);

	u32 oas;
	enum io_pgtable_fmt fmt;

	int max_sid_count;

	u32 lock;
	u32 lock_bit;
	/* A firmware sleep resets the DART and its lock: a locked DART is saved and restored. */
	bool sleep_clears_lock;

	u32 error;

	u32 enable_streams;

	u32 tcr;
	u32 tcr_enabled;
	u32 tcr_disabled;
	u32 tcr_bypass;
	u32 tcr_4level;

	u32 ttbr;
	u32 ttbr_valid;
	u32 ttbr_addr_field_shift;
	u32 ttbr_shift;
	int ttbr_count;
};

/*
 * Snapshot of a locked root's firmware-owned slots, taken in process context
 * when the root is mapped: the root entry and a mapping of its leaf table.
 */
struct apple_dart_fw_root {
	u64 *entry;
	u64 **leaf;
	/* Linux root entry already verified against each firmware slot. */
	u64 *accepted;
};

struct apple_dart_sleep_list {
	const u32 *pairs;
	unsigned int count;
};

/*
 * The subtrees behind the slots firmware holds in a four-level locked root
 * (fw_mirror), recorded when the root is mapped: per slot, the root entry and
 * a mapping of its mid-level table, and per mid entry the entry and a mapping
 * of its leaf table. Leaf entries are read live. A table entry that no longer
 * matches what was recorded resolves nothing. Only lookups use it: Linux
 * still never publishes into those slots.
 */
struct apple_dart_fw_tree {
	u64 *entry;
	u64 **mid;
	u64 **mid_entry;
	u64 ***leaf;
};

/*
 * Private structure associated with each DART device.
 *
 * @dev: device struct
 * @hw: SoC-specific hardware data
 * @regs: mapped MMIO region
 * @irq: interrupt number, can be shared with other DARTs
 * @clks: clocks associated with this DART
 * @num_clks: number of @clks
 * @lock: lock for hardware operations involving this dart
 * @pgsize: pagesize supported by this DART
 * @supports_bypass: indicates if this DART supports bypass mode
 * @locked: indicates if this DART is locked
 * @sid2group: maps stream ids to iommu_groups
 * @sid2dev: maps stream ids to the first device probed on them
 * @sid_users: number of grouped devices currently referencing each stream id
 * @iommu: iommu core device
 */
#define APPLE_DART_GAPF_PROTECT BIT(4)

/* One address filter entry as a T8020-layout DART reads it back */
struct apple_dart_dapf_entry {
	u32 ctrl;
	u32 r4;
	u64 start;
	u64 end; /* inclusive */
};

struct apple_dart {
	bool cold_gen3;
	u32 cold_gen3_sids;
	bool cold_gen3_pcie;
	bool cold_gen3_4level;
	struct device *dev;
	const struct apple_dart_hw *hw;

	void __iomem *regs;
	void __iomem *gapf;
	/*
	 * The GAPF slice as the boot left it, read before the first write (U32_MAX until
	 * then); a deep sleep resets it to 0. Stays 0 for a shared PS write-disable
	 * register, of which only gapf_protect is ever written.
	 */
	u32 gapf_boot;
	/*
	 * The bit that protects the coprocessor's power state: bit 4 of a GAPF slice, or
	 * this DART's bit in a shared PS write-disable register (T8142)
	 */
	u32 gapf_protect;
	bool sleep_flushed;
	/* The firmware 27 display sleep owns it: never replay locked trees. */
	struct device *m5_sleep_owner;
	u32 m5_disp_streams;	/* the display pipe's streams before its domain went off */
	bool m5_display;
	/* Optional cached evidence; never a sleep-ownership grant. */
	/*
	 * Held for as long as a sleep lease lasts: taken by the suspend that claims the lease and
	 * released by the resume that finishes it, in another task. So a semaphore, not a mutex.
	 */
	struct semaphore v27_lifecycle;
	struct list_head v27_clients;
	atomic_t v27_ops;
	bool v27_provider, v27_lost, v27_noirq_skip, v27_restoring;
	/* Streams whose stray table word after a sleep was logged, once per boot */
	u32 v27_stray[BITS_TO_U32(DART_MAX_STREAMS)];
	/*
	 * A display DART whose streams are off for a power-down: its registers may be
	 * unpowered, so maps use TCR as it was, and invalidations wait for the streams.
	 */
	bool display_dark;
	bool display_tlb_stale;
	unsigned int display_writers;
	unsigned int display_dark_writers;
	/*
	 * Its block was powered down by its display consumer (the DCP's power word step), which
	 * raises it again: a hibernation .restore defers to apple_dart_display_restore().
	 */
	bool display_unpowered;
	bool display_irq_disabled;
	bool restore_pending;
	bool restore_resume_pending;
	bool sleep_clears_lock;
	DECLARE_BITMAP(display_tcr_four, DART_MAX_STREAMS);
	bool display_tcr_cached;
	/* T8020: its enabled streams and translations, saved at the display's power-down */
	u32 display_enable;
	bool display_saved;
	/* The address filter the loader programs, from the device tree, replayed after a sleep. */
	void __iomem *dapf;
	u64 *dapf_ranges;
	u32 *dapf_ctrl;
	u32 *dapf_r20;
	unsigned int dapf_count;
	bool dapf_has_ctrl;
	/*
	 * T8020 layout: the entries the loader left programmed, read back at probe, and how
	 * many of them, through the last enabled one. Written back after a sleep.
	 */
	struct apple_dart_dapf_entry *dapf_saved;
	unsigned int dapf_saved_count;

	int irq;
	bool host_irq_disabled;
	struct clk_bulk_data *clks;
	int num_clks;

	spinlock_t lock;

	u32 ias;
	u32 oas;
	u32 pgsize;
	u32 num_streams;
	u32 supports_bypass : 1;
	/* J613 MTP keeps issuing DMA in the boot loader identity domain. */
	bool live_mtp;
	bool live_mtp_sleep;
	/* Self-started live consumer (e.g., T8112 MTP) kept running across hibernation restore. */
	bool hib_live_consumer;
	bool hib_sink_parked;
	bool hib_live_restored;
	DECLARE_BITMAP(hib_live_sids, DART_MAX_STREAMS);
	u32 four_level : 1;
	u32 locked : 1;
	u32 tunneled : 1;
	u32 per_stream : 1;
	u32 isp_host : 1;
	/* An ISP DART on the board its restore after a sleep has run on (J714s) */
	u32 isp_sleep : 1;
	u32 power_retained : 1;
	/* State a consumer saved for a firmware-driven suspend and will restore. */
	u32 sleep_saved : 1;
	/* apple,keep-live-across-sleep: its consumer stays running through sleep. */
	u32 keep_live : 1;
	/* Its prepare list stopped the streams, and TLB commands wait for the restore. */
	u32 sleep_gated : 1;
	/* Locked roots may hold firmware slots that mirror Linux mappings. */
	u32 fw_mirror : 1;
	/*
	 * fw_mirror's four-level locked roots hold firmware's own subtrees, which
	 * are recorded and reserved (apple_dart_snapshot_fw_tree()). Set only for
	 * apple,t6050-dart, where it was tested (the DCP's log and crash log). Before
	 * widening it, check on T6041/T8140/T8142 whether any locked stream is
	 * four-level and what its foreign slots hold: the reservation moves DMA
	 * placement for every client of that stream.
	 */
	u32 fw_tree : 1;
	u32 fw_handoff : 1;
	u32 tunnel_state_saved : 1;
	u32 tunnel_state_restored : 1;
	/* Clocked by its host's port: the host resumes it after a real sleep. */
	u32 host_resumes : 1;
	/* Its host's sleep entry stopped the streams: reset even if the registers kept their values. */
	u32 host_restart : 1;
	/* Reset and restored, its address filter written, at every power-up. */
	u32 restore_on_power_up : 1;
	/* Powered down by its DCP across a real sleep: see apple_dart_host_power_on(). */
	u32 host_off_slept : 1;
	bool commands_gated;
	bool pmp_sleep_managed;
	bool pmp_wake_gated;
	/* TLB commands written, counted under the lock: see apple_dart_t8110_tlb_wait(). */
	unsigned long tlb_commands;
	/* A locked DART a display subsystem scans out through: apple_dart_display_scanout(). */
	bool display_scanout;
	/*
	 * System sleep or a failed restore left the ISP host streams' registers
	 * lost: the next runtime resume resets them and writes back what the
	 * last suspend saved.
	 */
	bool isp_sleep_lost;
	u32 save_err_irq_enable;
	/* Resume restored the translations, but the last steps of its reset failed. */
	bool reset_incomplete;
	struct apple_tunable *tunables;
	/* The bootloader sets these; written back where a power-off lost them. */
	struct apple_tunable *resume_tunables;
	u16 version;

	/*
	 * Set up from the device tree for a DART nothing else initialised:
	 * tunables applied at every reset, streams kept in static bypass, every
	 * error reported, and the context cache flushed after a full TLB flush.
	 */
	DECLARE_BITMAP(static_bypass, DART_MAX_STREAMS);
	bool full_errors;
	bool ctc_flush;
	bool client_partitions;

	/* J713 internal display DARTs, borrowed from the running DCP. */
	struct apple_dart_dcp *dcp;
	struct apple_dart_dcp *frontend[2];
	/* The display coprocessor whose firmware DART (SID23) this is. */
	const struct dcp_adt_instance *dcp_instance;
	bool preserve_display;
	/* A J713 external display DART, borrowed from its external DCP */
	bool dispext;
	/*
	 * A display DART whose power can go away under its borrowed streams:
	 * an external display DART across sleep (its firmware powers it), or an
	 * internal one powered down by its DCP. Its registers are used only
	 * with its power confirmed (apple_dart_pm_get()).
	 */
	bool power_gated;
	/*
	 * Internal display DART: powered down by its DCP (from
	 * apple_dart_dcp_power_off() until apple_dart_dcp_power_on(); changed
	 * only under apple_dart_host_lock()), with what the power-up checks
	 * and restores.
	 */
	bool host_off;
	u32 off_streams, off_protect, off_lock;
	/* Its clock-protection slice in the PS_PROT bank, if it has one. */
	struct regmap *ps_prot;
	u32 ps_prot_slice, ps_prot_saved;
	/*
	 * Power-gated display DART: its power confirmation across
	 * sleep, under pm_gate_lock (a spinlock: only these fields, never
	 * across a register access): unverified from suspend until a state
	 * check at a D572(1) of the current generation, which every suspend
	 * and resume moves on; sleeping between suspend and resume; and the
	 * register uses in flight (apple_dart_pm_get()), which an
	 * invalidation waits for (pm_wq).
	 */
	spinlock_t pm_gate_lock;	/* the pm_* fields below */
	bool pm_unverified;
	bool pm_sleeping;
	u64 pm_gen;
	unsigned int pm_users;
	wait_queue_head_t pm_wq;
	u32 dispext_protect, dispext_lock;	/* PROTECT and PROTECT_LOCK as adopted */
	/* The register writes around a firmware-driven suspend, from the device tree. */
	struct apple_dart_sleep_list sleep_prepare;
	struct apple_dart_sleep_list sleep_restore;
	struct apple_dart_sleep_list sleep_restore_late;
	u32 sleep_enable[BITS_TO_U32(DART_MAX_STREAMS)];
	/* Its own config words at the sleep, which the restore keeps. */
	u32 sleep_cfg[20];

	/* Retained radio/display state left in place across suspend-to-idle. */
	bool s2idle_kept;
	/* Resources reachable by a retained domain outlive device removal. */
	bool retained;
	bool retained_mtp;
	bool retained_mtp_translated;
	bool retained_mtp_narrow;
	bool retained_mtp_narrowed;
	/*
	 * A narrowed live coprocessor DART stays active across committed deep
	 * sleep while DRAM (and its page tables) is powered down. It enters
	 * DART pass-through (keeping the loader's DAPF) only across the
	 * committed sleep and restores narrowed translation on return.
	 */
	bool sleep_passthrough_active;
	bool sleep_passthrough_failed;
	bool sleep_passthrough_lost;
	bool sleep_passthrough_log_err;
	bool sleep_passthrough_entry_err;
	bool sleep_passthrough_gl2_refused;
	bool sleep_passthrough_err_ttbr;
	u16 sleep_passthrough_err_sid;
	u32 sleep_passthrough_entry_tcr0;
	u32 sleep_passthrough_err_got;
	u32 sleep_passthrough_err_want;
	/* Cold ANE owns SID0 only; all other streams remain inherited. */
	bool cold_ane;
	/* Outside GL2 DMA MMIO mediation boundary (set from monitor inventory). */
	bool gl2_unmediated;
	bool gl2_has_remap;
	bool gl2_tlbi_pending;
	bool gl2_translation_off;
	struct ratelimit_state gl2_refuse_rs;
	u16 managed_sids;
	bool managed_failed;
	/*
	 * The one page the radio's SID16 may reach, or 0 to keep its bypass.
	 * Its table is kept for the lifetime of the binding unless probe
	 * fails and tears the narrowing down before releasing the device.
	 */
	u64 sid16_page;
	struct io_pgtable_ops *sid16_ops;
	u32 sid16_ttbr;
	u32 sid16_init_tcr;
	u32 sid16_init_ttbr;
	bool sid16_init_enabled;
	/* Serialize owned TCR publication against IRQ quarantine. */
	spinlock_t managed_lock;
	struct apple_dart_sleep *sleep_record;
	struct apple_dart_cio *cio;
	bool cio_active;
	/* The CIO transaction is a system sleep's (apple_dart_cio_prepare()), not a runtime one. */
	bool cio_sleep;
	unsigned int sleep_writers;
	bool sleep_closed;

	/* Gen3: shared TLBI aperture and this DART's route in it */
	void __iomem *tlbi;
	u8 tlbi_route;

	DECLARE_BITMAP(remapped, DART_MAX_STREAMS);
	u8 remap_target[DART_MAX_STREAMS];

	dma_addr_t dma_min;
	dma_addr_t dma_max;
	dma_addr_t dma_offset;

	struct iommu_group *sid2group[DART_MAX_STREAMS];
	/* The device a fault message names for a stream, protected by @lock */
	struct device *sid2dev[DART_MAX_STREAMS];
	unsigned int sid_users[DART_MAX_STREAMS];
	struct iommu_device iommu;

	u32 save_tcr[DART_MAX_STREAMS];
	u32 save_ttbr[DART_MAX_STREAMS][DART_MAX_TTBR];
	bool state_saved;
	/* A locked DART's lock word and stream enables, see apple_dart_hw.sleep_clears_lock */
	u32 save_lock;
	u32 save_enable[DART_MAX_STREAMS / 32];
	bool locked_saved;

	u64 *locked_ttbr[DART_MAX_STREAMS][DART_MAX_TTBR];
	/* Values published by this driver into initially vacant root slots. */
	u64 *locked_owned[DART_MAX_STREAMS][DART_MAX_TTBR];
	/* Leaf tables behind the root slots firmware held when we attached. */
	struct apple_dart_fw_root *locked_fw[DART_MAX_STREAMS][DART_MAX_TTBR];
	/* Firmware's subtrees in a four-level locked root (TTBR 0 only). */
	struct apple_dart_fw_tree *locked_fw_tree[DART_MAX_STREAMS];
	/* Cached TCR_4LEVEL state for streams mapped via locked_ttbr. */
	DECLARE_BITMAP(locked_tcr_valid, DART_MAX_STREAMS);
	DECLARE_BITMAP(locked_tcr_four, DART_MAX_STREAMS);
	/*
	 * First DVA of the window of the domain using each locked stream.  The
	 * window can be the client's own (apple,dma-range on the client node)
	 * rather than the DART's.
	 */
	u64 locked_window[DART_MAX_STREAMS];
	/*
	 * First error of a TLB invalidate that failed while retiring a locked
	 * root, per stream. The hardware may still cache translations through
	 * the retired page tables, so apple_dart_domain_free() keeps the page
	 * tables of every domain on such a stream. It is never cleared: only
	 * the hardware could show that the TLB no longer holds those entries.
	 * The first error of each stream is logged.
	 */
	int locked_retire_err[DART_MAX_STREAMS];
	/* Physical address of each mapped locked root, as read from its TTBR. */
	phys_addr_t locked_phys[DART_MAX_STREAMS][DART_MAX_TTBR];
	/*
	 * Page-table configuration last published into each locked stream's
	 * roots, for the re-import after a resume from disk (the boot loader
	 * installs fresh firmware roots). Cleared when the stream's roots retire.
	 */
	struct io_pgtable_cfg *locked_cfg[DART_MAX_STREAMS];
};

/*
 * PCIe-C is a cable-powered aperture and can report a failed transaction as
 * an asynchronous external abort unless each access is completed before the
 * next instruction retires.  The DART reset sequence is only stable with
 * Device-nGnRnE attributes and a dsb sy + isb after every access.
 * ioremap_np() supplies the memory type, but writel() only supplies the
 * normal I/O ordering barrier on arm64, so add the barriers here for the
 * tunneled DART and leave all always-on DARTs on the normal fast path.
 */
static inline int __apple_dart_writel_addr(struct apple_dart *dart, u32 value,
					   void __iomem *addr, bool log_eagain)
{
	int ret;

	if (unlikely(dart->gl2_unmediated)) {
		writel(value, addr);
		return 0;
	}
	ret = apple_gl2_dma_dart_writel(value, addr);
	if (unlikely(ret < 0) && (log_eagain || ret != -EAGAIN) &&
	    dart->dev && dart->gl2_refuse_rs.interval &&
	    __ratelimit(&dart->gl2_refuse_rs))
		dev_err(dart->dev, "GL2 MMIO write refused: off=%#tx val=%#x rc=%d\n",
			addr - dart->regs, value, ret);
	return ret;
}

static inline int apple_dart_writel_addr(struct apple_dart *dart, u32 value,
					 void __iomem *addr)
{
	return __apple_dart_writel_addr(dart, value, addr, true);
}

static inline void apple_dart_writel(struct apple_dart *dart, u32 value,
				    u32 offset)
{
#if IS_ENABLED(CONFIG_APPLE_DART_KUNIT_TEST)
	/* Each file has its own copy: a stub redirects only the one it names, the core's. */
	KUNIT_STATIC_STUB_REDIRECT(apple_dart_writel, dart, value, offset);
#endif
	(void)apple_dart_writel_addr(dart, value, dart->regs + offset);
	if (unlikely(dart->tunneled)) {
		mb();
		isb();
	}
}

static inline int __apple_dart_writel_checked(struct apple_dart *dart,
					      u32 value, u32 offset,
					      bool log_eagain)
{
	int ret;

#if IS_ENABLED(CONFIG_APPLE_DART_KUNIT_TEST)
	if (!apple_gl2_dma_dart_active()) {
		apple_dart_writel(dart, value, offset);
		return 0;
	}
#endif
	ret = __apple_dart_writel_addr(dart, value, dart->regs + offset,
				       log_eagain);
	if (unlikely(dart->tunneled)) {
		mb();
		isb();
	}
	return ret;
}

static inline int apple_dart_writel_checked(struct apple_dart *dart, u32 value,
					    u32 offset)
{
	return __apple_dart_writel_checked(dart, value, offset, true);
}

static inline int apple_dart_writel_checked_quiet_eagain(struct apple_dart *dart,
							 u32 value, u32 offset)
{
	return __apple_dart_writel_checked(dart, value, offset, false);
}

static inline u32 apple_dart_readl(struct apple_dart *dart, u32 offset)
{
	u32 value = readl(dart->regs + offset);

	if (unlikely(dart->tunneled)) {
		mb();
		isb();
	}

	return value;
}

/*
 * Convenience struct to identify streams.
 *
 * The normal variant is used inside apple_dart_master_cfg which isn't written
 * to concurrently.
 * The atomic variant is used inside apple_dart_domain where we have to guard
 * against races from potential parallel calls to attach/detach_device.
 * Note that even inside the atomic variant the apple_dart pointer is not
 * protected: This pointer is initialized once under the domain init mutex
 * and never changed again afterwards. Devices with different dart pointers
 * cannot be attached to the same domain.
 *
 * @dart dart pointer
 * @sid stream id bitmap
 */
struct apple_dart_stream_map {
	struct apple_dart *dart;
	struct list_head v27_link;
	struct device *v27_dev;
	DECLARE_BITMAP(sidmap, DART_MAX_STREAMS);
};
struct apple_dart_atomic_stream_map {
	struct apple_dart *dart;
	atomic_long_t sidmap[BITS_TO_LONGS(DART_MAX_STREAMS)];
};

/*
 * This structure is attached to devices with dev_iommu_priv_set() on of_xlate
 * and contains a list of streams bound to this device.
 * So far the worst case seen is a single device with two streams
 * from different darts, such that this simple static array is enough.
 *
 * @streams: streams for this device
 */
struct apple_dart_master_cfg {
	/* Intersection of DART capabilitles */
	u32 supports_bypass : 1;
	u32 locked : 1;

	/*
	 * DMA aperture start and end to be overridden by "iommus"' phandle
	 * args. By default determined by DART's ias but may be outside of it.
	 */
	dma_addr_t dma_min;
	dma_addr_t dma_max;

	struct apple_dart_stream_map stream_maps[MAX_DARTS_PER_DEVICE];
};

/* apple-dart-core.c */
extern struct platform_driver apple_dart_driver;

bool apple_dart_fault_pending(struct apple_dart *dart);
void apple_dart_t8110_enable_errors(struct apple_dart *dart);

/* apple-dart-sleep.c */
int apple_dart_sleep_close(struct apple_dart *dart);

/* apple-dart-cio.c */
int apple_dart_cio_init(struct apple_dart *dart, resource_size_t size, bool skip);
void apple_dart_cio_release(struct apple_dart *dart);
#if IS_ENABLED(CONFIG_KUNIT)
int apple_dart_cio_claim(struct device *owner, struct apple_dart *dart,
			 struct apple_dart_cio **state);
int apple_dart_cio_gapf(struct apple_dart_cio *s, bool on);
#endif

#endif
