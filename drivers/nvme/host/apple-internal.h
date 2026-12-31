/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Apple ANS NVM Express device driver: what apple.c shares with the T6050 sleep code in
 * apple-m5-sleep.c.
 */
#ifndef _APPLE_NVME_INTERNAL_H_
#define _APPLE_NVME_INTERNAL_H_

#include <linux/bits.h>
#include <linux/blk-crypto-profile.h>
#include <linux/blk-mq.h>
#include <linux/hrtimer.h>
#include <linux/kref.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/mempool.h>
#include <linux/mutex.h>
#include <linux/notifier.h>
#include <linux/spinlock.h>
#include <linux/types.h>
#include <linux/workqueue.h>

#include "nvme.h"
#include "apple-m5-policy.h"

struct apple_nvmmu_tcb;
struct apple_rtkit;
struct apple_sart;
struct device_link;
struct dma_pool;
struct reset_control;

#define APPLE_ANS_COPROC_CPU_CONTROL	 0x44
#define APPLE_ANS_COPROC_CPU_CONTROL_RUN BIT(4)
#define APPLE_ANS_COPROC_CPU_STATUS	 0x48

#define APPLE_ANS_BOOT_STATUS	 0x1300
#define APPLE_ANS_BOOT_STATUS_OK 0xde71ce55

#define APPLE_NVMMU_NUM_TCBS	  0x28100
#define APPLE_NVMMU_ASQ_TCB_BASE  0x28108
#define APPLE_NVMMU_IOSQ_TCB_BASE 0x28110
#define APPLE_NVMMU_TCB_INVAL	  0x28118
#define APPLE_NVMMU_TCB_STAT	  0x28120

/* Packed CQ consumer cursor: low 16 bits = cq_head, bit 16 = cq_phase. */
#define APPLE_NVME_CQ_HEAD_MASK		GENMASK(15, 0)
#define APPLE_NVME_CQ_PHASE_SHIFT	16

/*
 * The Apple NVMe controller only supports a single admin and a single IO queue
 * which are both limited to 64 entries and share a single interrupt.
 *
 * The completion queue works as usual. The submission "queue" instead is
 * an array indexed by the command tag on this hardware. Commands must also be
 * present in the NVMMU's tcb array. They are triggered by writing their tag to
 * a MMIO register.
 */
struct apple_nvme_queue {
	struct nvme_command *sqes;
	struct nvme_completion *cqes;
	struct apple_nvmmu_tcb *tcbs;

	dma_addr_t sq_dma_addr;
	dma_addr_t cq_dma_addr;
	dma_addr_t tcb_dma_addr;

	u32 __iomem *sq_db;
	u32 __iomem *cq_db;

	u16 sq_tail;
	u32 cq_state;

	bool is_adminq;
	bool enabled;
	bool tcb_retyped;
	struct page *tcb_page;
	size_t tcb_alloc_size;
};

static inline u32 apple_nvme_cq_state(u16 head, u8 phase)
{
	return head | ((u32)(phase & 1) << APPLE_NVME_CQ_PHASE_SHIFT);
}

static inline u16 apple_nvme_cq_head(u32 state)
{
	return state & APPLE_NVME_CQ_HEAD_MASK;
}

static inline u8 apple_nvme_cq_phase(u32 state)
{
	return (state >> APPLE_NVME_CQ_PHASE_SHIFT) & 1;
}

static inline bool apple_nvme_queue_enabled(struct apple_nvme_queue *q)
{
	/* Pair with apple_nvme_enable_queue(). */
	return smp_load_acquire(&q->enabled);
}

static inline void apple_nvme_enable_queue(struct apple_nvme_queue *q)
{
	/* Publish queue initialization before setting q->enabled. */
	smp_store_release(&q->enabled, true);
}

static inline bool apple_nvme_cqe_pending(struct apple_nvme_queue *q)
{
	u32 state = READ_ONCE(q->cq_state);
	struct nvme_completion *hcqe = &q->cqes[apple_nvme_cq_head(state)];

	return (le16_to_cpu(READ_ONCE(hcqe->status)) & 1) ==
	       apple_nvme_cq_phase(state);
}

struct apple_nvme_hw {
	const struct apple_nvme_m5_policy *m5_sleep;
	bool has_lsq_nvmmu;
	bool has_queue_count;
	blk_features_t ns_features;
	bool has_separate_nvmmu;
	bool nvmmu_aliased_in_nvme;
	/*
	 * T6040: the linear submission queue doorbells are in the NVMMU block
	 * (the "nvme" block ends at 0x10000), and LINEAR_SQ_CTRL is left as the
	 * firmware set it.
	 */
	bool lsq_in_nvmmu;
	bool needs_ioq_registers;
	/* T8132 needs a PMGR reset when starting a stopped coprocessor. */
	bool cold_reset;
	/* Firmware-driven suspend has been traced on this controller. */
	bool sleep_traced;
	/* ... or derived and never run: only with nvme_apple.sleep_untested */
	bool sleep_untested;
	/* The last endpoint map reply from that trace */
	u32 sleep_epmap_last_mask;
	/* Higher namespaces are the firmware's, and a Flush to one faults the controller. */
	u32 sleep_flush_max_nsid;
	/* CC.SHN for a sleep, as read back from the OS the sleep was traced on. */
	u32 sleep_shn;
	/* The ANS is never reset through PMGR here, so no reset is named. */
	bool reset_optional;
	/* Pre-M4 controller that warm-idles and warm-restarts across deep sleep. */
	bool warm_sleep;
	bool secure_reg_layout;
	/* Also send the NVMe shutdown notification (CC.SHN) on removal. */
	bool shutdown_notify;
	unsigned int poweroff_budget_ms;
	/* A reset with the controller enabled wedges ANS: disable it at a panic. */
	bool panic_quiesce;
	u32 max_queue_depth;
	unsigned long quirks;
};

#if IS_ENABLED(CONFIG_NVME_APPLE_KUNIT_TEST)
struct apple_nvme;

struct apple_nvme_late_cqe_ops {
	ktime_t (*now)(struct apple_nvme *anv);
	void (*delay)(struct apple_nvme *anv);
	void (*before_relock)(struct apple_nvme *anv);
	void (*arm_timer)(struct apple_nvme *anv, ktime_t delay);
	unsigned int wait_iters;
	unsigned int lock_roundtrips;
};
#endif

struct apple_nvme {
	int shutdown_result;
	int stop_result;
	struct device *dev;
	struct apple_nvme_m5_sleep m5;
	struct kref ref;
	/* Serializes the post-M4 controller disable with reset and teardown. */
	struct mutex disable_lock;
	/* Protects reset_ready against RTKit crash callbacks. */
	spinlock_t event_lock;
	bool reset_ready;
	bool handoff_disabled;
	struct list_head quarantine_node;
	resource_size_t controller_start;
	/* The linear SQ doorbells are in the NVMMU block. */
	bool lsq_in_nvmmu;
	bool quarantined;
	bool detached;
	bool removing;
	bool abort_reset;
	bool recover_to_live;
	bool suspended;
	ktime_t final_shutdown_start;
	/* This suspend is firmware-driven: ANS will lose power at its end. */
	bool sleep_stop;
	bool s2idle_power_off;
	bool sleep_idled;
	u32 sleep_csts;
	/* ANS came back across a sleep, or failed to. reset_work picks these up. */
	bool sleep_restarted;
	/* A firmware sleep took ANS's power: its next start is from that power-on */
	bool fw_sleep_restart;
	/* This suspend idled ANS for a firmware sleep, whether or not the sleep happened */
	bool fw_sleep_idled;
	/* The SART power word as it was before that sleep */
	u32 sart_power;
	bool sleep_failed;
	/* Run bit set after a sleep, and not yet reported on. */
	bool sleep_restarting;
	ktime_t sleep_run_time;
	bool sleep_registered;
	bool t8122_warm_sleep;
	/* A refused warm sleep: the session's buffers are still mapped in the SART. */
	bool t8122_warm_refused;
	/*
	 * After a refused warm sleep ANS comes back on its old session's buffers and
	 * asks for none: they are kept, allocated and in the SART, until ANS has been
	 * shut down cleanly (apple_nvme_rtkit_shutdown()).
	 */
	bool shmem_defer;
	struct list_head kept_shmem;
	/* Disables the controller at a panic, as the final shutdown does (panic_quiesce). */
	struct notifier_block panic_nb;
	unsigned long recovery_flags;

	void __iomem *mmio_coproc;
	void __iomem *mmio_nvme;
	void __iomem *mmio_nvmmu;
	void __iomem *mmio_nvmmu_regs;
	phys_addr_t nvmmu_reg_pa;
	bool nvmmu_mediated;
	struct page **shadow_prp_pages;
	phys_addr_t *shadow_prp_pas;
	unsigned int shadow_prp_count;
	const struct apple_nvme_hw *hw;

	struct device **pd_dev;
	struct device_link **pd_link;
	int pd_count;

	struct apple_sart *sart;
	struct apple_rtkit *rtk;
	struct reset_control *reset;
	bool owns_rtkit;
	bool inherited_rtkit;

	struct dma_pool *prp_page_pool;
	struct dma_pool *prp_small_pool;
	mempool_t *iod_mempool;

	struct nvme_ctrl ctrl;
	struct work_struct remove_work;
	struct work_struct recovery_work;

	struct apple_nvme_queue adminq;
	struct apple_nvme_queue ioq;

	struct blk_mq_tag_set admin_tagset;
	struct blk_mq_tag_set tagset;

	int irq;
	spinlock_t lock;
	/* Non-polled (admin + interrupt I/O) requests submitted to hardware. */
	unsigned int irq_inflight;
	/* Admin requests submitted to hardware (subset of irq_inflight). */
	unsigned int admin_inflight;
	/* Deferred fallback timer for late I/O CQEs when a poller claimed the IRQ. */
	struct hrtimer late_cqe_timer;
	/*
	 * Controller stops that completed: a cleared CC.EN the controller
	 * acknowledged, or, pre-M4, ANS held in reset.
	 */
	atomic_t stops;
	/* A poller consumed completions the CQ interrupt was raised for. */
	bool polled_cqes;
#if IS_ENABLED(CONFIG_NVME_APPLE_KUNIT_TEST)
	struct apple_nvme_late_cqe_ops *late_cqe_ops;
#endif

	/*
	 * Delayed cache flush handling state
	 */
	struct nvme_ns *flush_ns;
	unsigned long flush_interval;
	unsigned long last_flush;
	struct delayed_work flush_dwork;
	struct blk_crypto_profile crypto_profile;
};

/* Bit in recovery_flags: recovery_work owns the next controller stop. */
#define APPLE_NVME_RECOVERY_PENDING 0

static inline bool apple_nvme_m5_retained(struct apple_nvme *anv)
{
	return READ_ONCE(anv->quarantined) || READ_ONCE(anv->m5.rebuild_aborted);
}

extern struct mutex apple_nvme_quarantine_lock;
extern struct list_head apple_nvme_quarantines;

void apple_nvme_disable_queue(struct apple_nvme_queue *q);
void apple_nvme_set_reset_ready(struct apple_nvme *anv, bool ready);
void apple_nvme_quarantine(struct apple_nvme *anv, int error);
void apple_nvme_keep_link_powered(struct apple_nvme *anv);

/* apple-m5-sleep.c */
void apple_nvme_m5_freeze_admin(struct apple_nvme *anv);
void apple_nvme_m5_unfreeze_admin(struct apple_nvme *anv);
void apple_nvme_m5_fail_locked(struct apple_nvme *anv, int error);
int apple_nvme_m5_prepare(struct apple_nvme *anv);
int apple_nvme_emergency_shutdown(struct apple_nvme *anv, u32 *status);
int apple_nvme_m5_suspend_late(struct apple_nvme *anv);
int apple_nvme_m5_resume_early(struct apple_nvme *anv);
int apple_nvme_m5_resume(struct apple_nvme *anv);

#if IS_ENABLED(CONFIG_NVME_APPLE_KUNIT_TEST)
struct block_device;
struct page;

bool apple_nvme_m5_managed_ans(void);
bool apple_nvme_m5_rtkit_running(struct apple_nvme *anv);
int apple_nvme_m5_read_media_page(struct block_device *bdev, struct page *page);
int apple_nvme_m5_check_media(struct apple_nvme *anv, bool resume);
#endif

#endif
