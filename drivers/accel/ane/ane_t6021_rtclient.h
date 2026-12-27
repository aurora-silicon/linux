/* SPDX-License-Identifier: GPL-2.0-only OR MIT */
/*
 * ane_t6021_rtclient.h — Internal shared definitions for the T6021 (H14 / M2)
 * ANE rtclient driver units.
 */

#ifndef __ANE_T6021_RTCLIENT_H__
#define __ANE_T6021_RTCLIENT_H__

#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/sizes.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include <drm/drm_device.h>

#include "ane_fw_platform.h"
#include "ane_fw_protocol.h"
#include "ane_h16_pending.h"
#include "ane_h16_protocol.h"
#include "ane_h16_resources.h"
#include "ane_stats.h"
#include "ane_t6021.h"
#include "ane_t6021_boot.h"
#include "ane_t6021_lifetime.h"
#include "ane_t6021_pm.h"

struct apple_rtkit;
struct device_node;
struct dev_pm_ops;
struct drm_driver;
struct drm_file;
struct file;
struct kernel_param;
struct reset_control;
struct seq_file;
struct vm_area_struct;

struct ane_t6021_sec_copy;

/* Doorbell (IPI) block, engine + 0x1844000: set +0, pending +0x8000,
 * ack +0xc000 (an interrupt is handled by reading +0x184c000 and writing
 * +0x1850000, with no SoC difference).
 */
#define ANE_IPI_OFF			0x1844000

/* CPU_STATUS bits (m1n1 ASCRegs shape). On T8112 RUNNING is clear while
 * the firmware is live and IDLE (WFI) is set whenever it waits, so STOPPED
 * is the only stop predicate.
 */
#define ANE_ASC_CPU_STATUS_RUNNING	BIT(0)
#define ANE_ASC_CPU_STATUS_STOPPED	BIT(1)
#define ANE_ASC_CPU_STATUS_IDLE		BIT(5)

/* Legacy 13.5 POWER_DOWN: exactly the 8-byte header (any other length
 * asserts). The firmware stops its timers, requests its power state and
 * waits in WFI for good. It never posts a completion: its slot stays
 * firmware-owned. The dispatcher zeroes the completion field at +6 on
 * entry, which is the only sign the command was taken.
 */
#define ANE_T6021_CMD_POWER_DOWN	0x000b
#define ANE_T6021_POWER_DOWN_LEN	8
#define ANE_T6021_DISPATCH_MARK		0xa55a

/* Caps on the live firmware allocations (SHAREDMALLOC) and the command
 * buffer. A FREE from the firmware releases its slot and bytes.
 */
#define ANE_LEGACY_ALLOCS		8192
#define ANE_LEGACY_BYTES		SZ_512M

/* Per-BO cap (see ane_t6021_rtclient_drm.c). */
#define ANE_T6021_BO_MAX		SZ_1G

#define ANE_RTCLIENT_MAX_DARTS		4

struct ane_t6021_fd;
struct ane_rtclient_restart;

/* Populated only by an original-container loader and decoded process reply.
 * Those interfaces remain refused until their complete wire contract exists.
 * The firmware mutex protects this list and every pending UUID operation.
 */
struct ane_h16_process {
	struct list_head node;
	struct list_head owner_node;
	struct ane_h16_hwx_snapshot original;
	struct ane_h16_request_key key;
	struct ane_h16_resource resources[ANE_H16_LEGACY_SURFACES];
	struct ane_legacy_buffer mappings[ANE_H16_LEGACY_SURFACES];
	u32 resource_count;
};

/* Retain every old arena until a fresh firmware boot is validated. */
struct ane_rtclient_retired {
	struct list_head node;
	struct ane_legacy_buffer *buffers;
	u32 allocated;
	size_t bytes;
	struct ane_t6021_boot_allocs boot;
};

/* Multi-domain genpd attach, ownership-correct and idempotent. */
struct ane_rtclient_pd {
	struct list_head list;
	struct device *dev;
	struct device **pd_dev;
	struct device_link **pd_link;
	int count;

	/* Notifier on power-domains[0] (ane_sys_cpu): counts its power-offs
	 * and keeps the T8112 power gate in step with it.
	 */
	struct notifier_block pwgate_nb;
	void __iomem *pwgate_base;
	void __iomem *pwgate;
	bool pwgate_nb_added;
	bool pwgate_opened;
	unsigned int cpu_off_count;
};

struct ane_rtclient_cycle {
	struct ane_rtclient *ane;
	struct ane_rtclient_pd *pd;
};

struct ane_rtclient_restart {
	struct ane_rtclient *ane;
	struct ane_rtclient_cycle cycle;
	struct ane_rtclient_retired *retired;
	struct ane_legacy_buffer *fresh;
	bool live;		/* POWER_DOWN never reached the firmware */
	bool unplanned;		/* timeout recovery: the firmware cannot answer */
	bool busy;		/* core never stopped; domains contain it */
	/* DARTs held powered while a busy core is powered off. */
	struct device *dart[ANE_RTCLIENT_MAX_DARTS];
	unsigned int darts;
	/* System sleep: ane_sys_cpu power-off count when the ASC stopped. */
	bool cpu_off_known;
	unsigned int cpu_off_mark;
};

struct ane_rtclient {
	struct device *dev;
	void __iomem *engine;
	void __iomem *doorbell;
	struct ane_engine_chunk engine_chunks[2];
	u32 engine_chunk_count;
	void __iomem *pmgr;
	void __iomem *set;
	bool recovering;
	bool engine_ps_valid;
	u32 engine_ps_off;
	bool registered;
	bool desired_perf;
	struct list_head retired;
	u32 retired_count;
	u32 retired_allocated;
	size_t retired_bytes;
	const struct ane_t602x_soc *soc;
	struct apple_rtkit *rtk;
	struct reset_control *cpu_rst;
	struct delayed_work poll_work;
	struct ane_t6021_pm sleep_pm;
	struct ane_rtclient_restart *sleep_restart;
	/* A system resume left the firmware restart to sleep_work. */
	bool sleep_deferred;
	/* The deferred restart must power-cycle a CPU that stayed on. */
	bool sleep_cycle;
	struct work_struct sleep_work;

	/* fw_start=1 view over the shared boot/fwload helpers. */
	struct ane_t6021 *fw;

	/* A CPU we released is (or may be) running: state HELD — surfaces,
	 * rings, IRQ, power links preserved; no unwind; reboot reclaims
	 * (wedged-pin rule).
	 */
	bool held;

	bool boot_done;

	/* ChMan descriptor table validated against the 'IPC ' surface. */
	bool chman_ok;
	struct ane_fw_channel channels[ANE_FW_CHANNELS];
	u8 channel_snapshot[ANE_FW_TABLE_SIZE];
	u64 channel_table_offset;
	struct ane_h16_pending_table pending;
	struct ane_h16_pending *waiting;
	u64 call_cookie; /* current legacy CALL, under ane_t6021_fw_lock */
	struct list_head h16_processes;
	struct ane_legacy_buffer *legacy_buffers;
	u32 legacy_allocated;	/* high-water mark of the table */
	u32 legacy_live;	/* slots in use now */
	size_t legacy_bytes;
	u32 legacy_malloc_cursor;
	u32 legacy_cmd_cursor[ANE_T6021_CHMAN_COUNT];
	/* One reusable 16 KiB command buffer for every host command
	 * (CONFIG_GET + the three ioctls). Protocol-legal to reuse: an
	 * exchange returns 0 only after the IO slot flipped back to
	 * host-owned with a zero status (the completion
	 * predicate), so the firmware has fully consumed the previous
	 * command. The legacy_buffers table stays for fw MALLOC replies,
	 * which the firmware may reference forever (held until reboot).
	 */
	struct ane_legacy_buffer *cmd_buf;

	/*
	 * Producer-side stats (see ane_stats.h). stats=0 or a failed
	 * ring allocation leaves stats_slots NULL, which is the one
	 * hot-path gate: no files, no counter updates.
	 */
	struct ane_stats_counters stats_ctrs;
	struct ane_stats_ring stats_ring;
	struct ane_stats_ring_entry *stats_slots;
};

/* Per-open BO ownership (drm_file->driver_priv). Handles live in the
 * fd's list; closing the fd drops its handles (postclose). The
 * coherent buffers themselves live as long as something references
 * them: a user mapping, or the firmware (see ane_t6021_bo_release).
 */
struct ane_t6021_fd {
	struct list_head bos;
	struct list_head h16_processes;
	/* H14 programs this file loaded; under ane_t6021_fw_lock. */
	struct ane_t6021_fdprogs progs;
};

struct ane_t6021_bo {
	struct list_head node;
	struct ane_t6021_fd *owner;
	u32 handle;
	struct kref refcount;		/* handle + user mappings */
	void *cpu;			/* coherent mapping */
	dma_addr_t dma;
	size_t size;
	size_t alloc_size;		/* PAGE_ALIGN'd DMA allocation size */
	u64 fw_epoch;
	bool fw_ref;			/* the firmware received this IOVA */
	struct device *dev;
};

struct ane_t6021_drm {
	struct drm_device drm;
	struct device *dev;
	struct ane_rtclient *ane;
};

static inline void __iomem *
ane_rtclient_engine_ptr(const struct ane_rtclient *ane, u32 off, u32 size)
{
	return ane_engine_chunk_lookup(ane->engine_chunks,
				       ane->engine_chunk_count, off, size);
}

static inline struct ane_t6021_drm *to_ane_t6021_drm(struct drm_device *drm)
{
	return container_of(drm, struct ane_t6021_drm, drm);
}

/* Shared synchronization and state (ane_t6021_rtclient_main.c) */
extern struct mutex ane_t6021_fw_lock;
extern atomic_t ane_t6021_quarantined;
extern int ane_t6021_fw_start_table_mode;
extern bool ane_t6021_fw_start_rtb_mode;
extern bool ane_t6021_scratch3_ack;
extern bool ane_t6021_legacy_only;
extern bool ane_t6021_legacy_query;

const struct ane_fw_platform *
ane_rtclient_platform(struct device_node *np, const struct ane_t602x_soc *soc);

/* Legacy ChMan transport & TD tracing (ane_t6021_rtclient_transport.c) */
int ane_rtclient_legacy_alloc(struct ane_rtclient *ane, u64 size);
void ane_rtclient_validate_chman(struct ane_rtclient *ane);
int ane_rtclient_malloc_settle(struct ane_rtclient *ane, unsigned int quiet_ms);
int ane_rtclient_legacy_exchange(struct ane_rtclient *ane,
				 struct ane_legacy_buffer *command,
				 size_t length, u16 opcode,
				 unsigned int channel, unsigned long deadline);
int ane_rtclient_legacy_post(struct ane_rtclient *ane,
			     struct ane_legacy_buffer *command,
			     size_t length, u16 opcode, unsigned int channel);
u16 ane_rtclient_cmd_mark(struct ane_legacy_buffer *command);
int ane_rtclient_command(struct ane_rtclient *ane,
			 struct ane_legacy_buffer *command,
			 size_t length, u16 opcode, unsigned int channel,
			 unsigned int timeout_ms);
void ane_t6021_trace_free(void);

/* DRM accel, BO pool, programs & perf mode (ane_t6021_rtclient_drm.c) */
extern unsigned int ane_t6021_bo_total_max_mb;
extern u64 ane_t6021_bo_epoch;
extern struct ane_t6021_progtab ane_t6021_progtab;
extern const struct ane_t6021_progtab_ops ane_t6021_progtab_ops;
extern struct ane_rtclient *ane_t6021_perf_ane;
extern bool ane_t6021_fw_perf_mode;
extern const struct drm_driver ane_t6021_drm_driver;

void ane_t6021_bo_new_epoch(void);
int ane_rtclient_send_perf_mode(struct ane_rtclient *ane,
				unsigned long deadline);
int ane_t6021_fw_memory_show(struct seq_file *m, void *v);

/* Genpd, restart/recovery & system PM (ane_t6021_rtclient_pm.c) */
extern const struct ane_t6021_pm_ops ane_rtclient_sleep_ops;
extern const struct dev_pm_ops ane_rtclient_sleep_pm;

int ane_rtclient_attach_genpd(struct ane_rtclient *ane);
void ane_rtclient_detach_genpd(struct device *dev);
int ane_rtclient_recover(struct ane_rtclient *ane);
int ane_rtclient_restart(struct ane_rtclient *ane);
int ane_rtclient_admit(struct ane_rtclient *ane);
void ane_rtclient_sleep_work(struct work_struct *work);

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
#define ANE_T6021_KUNIT_VISIBLE

extern atomic64_t ane_t6021_bo_total_bytes;
extern void *(*ane_t6021_test_bo_dma_alloc_hook)(struct device *dev,
						 size_t size,
						 dma_addr_t *dma, gfp_t gfp);
extern void (*ane_t6021_test_bo_dma_free_hook)(struct device *dev, size_t size,
					       void *cpu, dma_addr_t dma);

int ane_t6021_bo_init_locked(struct drm_device *drm, void *data,
			     struct drm_file *file);
void ane_t6021_bo_publish(struct ane_t6021_bo *bo);
void ane_t6021_bo_drop(struct ane_t6021_bo *bo);
int ane_t6021_mmap(struct file *filp, struct vm_area_struct *vma);
int ane_t6021_prog_load_ioctl(struct drm_device *drm, void *data,
			      struct drm_file *file);
struct ane_t6021_sec_copy *ane_t6021_sec_copy_alloc(struct ane_rtclient *ane,
						    u64 size);
int ane_t6021_perf_mode_set(const char *val, const struct kernel_param *kp);
#else
#define ANE_T6021_KUNIT_VISIBLE static
#endif

#endif /* __ANE_T6021_RTCLIENT_H__ */
