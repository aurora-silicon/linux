// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * ane_t6021_rtclient.c — T6021 (H14 / M2) installed ANE driver.
 *
 * One module, two surfaces:
 *   - boot/transport: fenced Linux-context firmware start (fw_start=1
 *     default), shared boot/fwload helpers, then the legacy 13.5 ChMan
 *     transport for the three load-time commands (LOAD_PROGRAM 0x200,
 *     CREATE_PROCESS 0x202, PROCEDURE_CALL 0x204) driven through the
 *     ioctls in this file;
 *   - DRM accel: BO_INIT/BO_FREE plus PROG_LOAD/PROC_CREATE/EXEC per
 *     include/uapi/drm/ane_accel.h (ABI 2). Sections arrive in BOs
 *     the user supplies and PROG_LOAD copies them into kernel memory;
 *     one global mutex serializes every firmware
 *     command; completion = the legacy exchange's reply PLUS the
 *     firmware's finish event on the IO_T2H ring. EXEC also returns the
 *     fw's target-to-host slots (drained after every exchange).
 *
 * The compiled defaults are the configuration that boots the firmware:
 * a bare `insmod ane_t6021.ko` runs the whole sequence (fw_load=1
 * fw_start=1 legacy_only=1 legacy_query=1 scratch3_ack=1 poll_rx=1 ...).
 * Remaining parameters are overridable from sysfs for bisection only.
 *
 * Division of labor:
 *  - CPU start: from kernel context — the m1n1 RTBuddy path stays
 *    dormant (no MGMT session comes up) and the 13.5 (22G74) selene
 *    image brings up the legacy ChMan transport after DONE without
 *    RTKit. Boot is fenced in ane_t6021_boot.c (entry fold, RVBAR
 *    skip-or-fold, scratch, RUN, poll A/B, publish/wake).
 *  - genpd/pmgr: Runtime PM + the DT power-domains binding owns the
 *    raise; probe verifies ACTUAL on ane_cpu (pmgr window) before
 *    the first engine read (G1 gate). The pre-CPU engine table block
 *    is NOT written by default (preboot_table_mode = 2 = SKIP: the
 *    block has wedged the machine). The macOS-form mpm_off step is
 *    skipped: the boot-raised ane_sys_mpm stays on; the boot writes do
 *    not depend on it.
 *  - mailbox: ane_rtclient_validate_chman sees the 'IPC ' surface the
 *    fw published during boot; the three load-time commands travel
 *    the IO ring (channel 1) over ane_rtclient_legacy_exchange. Each
 *    command advances the cursor on the next 64-byte slot — resending
 *    to slot 0 wedges the ring.
 *  - non-posted MMIO (DT "nonposted-mmio" -> IORESOURCE_MEM_NONPOSTED)
 *    is mandatory throughout the ANE aperture; posted writel hangs the
 *    machine.
 *  - Firmware alias: the staged copy (own memory, default) or, with
 *    fw_alias_reserved=1, the iBoot-reserved SEG0/SEGi phys
 *    is aliased at the latched RVBAR entry; the subsequent kernel writes
 *    into the entry region translate through dart-ane0 instead of
 *    faulting.
 */


#include <linux/atomic.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iommu.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/slab.h>
#include <linux/soc/apple/rtkit.h>
#include <linux/workqueue.h>

#include <drm/ane_accel.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>

#include "ane_fw_cold.h"
#include "ane_t6021_rtclient.h"

/* Boot-time module parameters — defaults are the configuration that
 * boots the firmware, with fw_alias_reserved defaulting to own memory.
 * fw_load, fw_extra_ram and fw_alias_reserved live in
 * ane_t6021_fwload.c and boot_prevent_nap in ane_t6021_boot.c (single
 * registration each). Remaining knobs are overridable from sysfs for
 * bisection only.
 */
static bool fw_start = true;
module_param(fw_start, bool, 0444);
MODULE_PARM_DESC(fw_start,
		 "Fenced Linux-context firmware start: stage + alias, then the boot sequence; default on.");

int ane_t6021_fw_start_table_mode = 2;
module_param_named(fw_start_table_mode, ane_t6021_fw_start_table_mode, int, 0444);
MODULE_PARM_DESC(fw_start_table_mode,
		 "Pre-CPU engine table block: 0 abort, 1 write, 2 skip (default).");

bool ane_t6021_fw_start_rtb_mode;
module_param_named(fw_start_rtb_mode, ane_t6021_fw_start_rtb_mode, bool, 0444);
MODULE_PARM_DESC(fw_start_rtb_mode,
		 "RTBuddy/RTKit-app-endpoint select; default off (legacy ChMan transport).");

/* Drive RX by apple_rtkit_poll from a workqueue even though a recv
 * IRQ exists (default on: the raw recv line is not relied on, so the
 * worker is what services HELLO/EPMAP).
 */
static bool poll_rx = true;
module_param(poll_rx, bool, 0444);
MODULE_PARM_DESC(poll_rx,
		 "Drive RX by apple_rtkit_poll from a workqueue (default on).");

/* STARTEP every fw-announced app endpoint (>= 0x20) after a successful
 * RTKit handshake (default on).
 */
static bool start_app_eps = true;
module_param(start_app_eps, bool, 0444);
MODULE_PARM_DESC(start_app_eps,
		 "STARTEP every fw-announced app endpoint after the handshake (default on).");

bool ane_t6021_scratch3_ack = true;
module_param_named(scratch3_ack, ane_t6021_scratch3_ack, bool, 0444);
MODULE_PARM_DESC(scratch3_ack,
		 "After DONE, write SCRATCH3 = 0x08042006 (host ack). Default on; 0 withholds.");

bool ane_t6021_legacy_only = true;
module_param_named(legacy_only, ane_t6021_legacy_only, bool, 0444);
MODULE_PARM_DESC(legacy_only,
		 "Use the pinned 13.5 legacy ChMan transport (default on).");

bool ane_t6021_legacy_query = true;
module_param_named(legacy_query, ane_t6021_legacy_query, bool, 0444);
MODULE_PARM_DESC(legacy_query,
		 "Service bounded startup allocations and CONFIG_GET; default on.");

/* 0 (default) skips RTKit in legacy mode, so the ANE mailbox never
 * starts: the 13.5 firmware sends no HELLO (-ETIME after
 * 1000 ms), and starting the mailbox enables AIC2 884, a level line
 * that then fires ~700,000 times/s (one CPU of hardirq time). A
 * firmware that speaks RTKit needs hello_wait_ms=1000.
 */
static unsigned int hello_wait_ms;
module_param(hello_wait_ms, uint, 0444);
MODULE_PARM_DESC(hello_wait_ms,
		 "RTKit HELLO wait in legacy mode; 0 (default) skips RTKit and leaves the mailbox stopped. A firmware that speaks RTKit needs 1000.");

/*
 * Producer-side stats (ane_stats sysfs, ane_timeline debugfs), read
 * once at probe. stats=0 keeps the hot path at its single predictable
 * branch (the NULL stats_slots check) and no files are created. Same
 * name and meaning as ane.ko's parameter.
 */
static bool stats = true;
module_param(stats, bool, 0444);
MODULE_PARM_DESC(stats,
		 "Expose ane_stats sysfs and ane_timeline debugfs (default 1; 0 = no files and the hot path skips the counters)");

static bool perf_mode_at_boot = true;
module_param(perf_mode_at_boot, bool, 0444);
MODULE_PARM_DESC(perf_mode_at_boot,
		 "T8112: set the firmware perf mode at power-on, as macOS does (default 1)");

/* Mark the device quarantined: a timed-out command left the firmware
 * queue state unknown. The only safe next step is to refuse further
 * ioctls until a verified firmware restart reclaims the old surfaces.
 */
atomic_t ane_t6021_quarantined = ATOMIC_INIT(0);

/* Serializes every firmware command (LOAD/CREATE/CALL) so the
 * cursor-on-next-64-byte-slot rule and the PMGR/TM gate cannot race.
 */
DEFINE_MUTEX(ane_t6021_fw_lock);

static bool ane_rtclient_probe_failed_dirty;
static DEFINE_MUTEX(ane_rtclient_probe_guard_lock);
static struct ane_rtclient *ane_rtclient_active;

/* ---- RTKit ops (kept on the boot path; the legacy ChMan transport
 * is used by the ioctls once probe confirms legacy_only / chman_ok).
 */

static void ane_rtclient_recv(void *cookie, u8 ep, u64 message)
{
	struct ane_rtclient *ane = cookie;

	dev_dbg(ane->dev,
		"rtkit app msg: ep=%#x msg=%016llx\n", ep, message);
}

static void ane_rtclient_crashed(void *cookie, const void *crashlog,
				 size_t size)
{
	struct ane_rtclient *ane = cookie;

	dev_err(ane->dev, "rtkit: coprocessor crashed (crashlog %zu bytes)\n",
		size);
	print_hex_dump(KERN_ERR, "ANE crashlog: ", DUMP_PREFIX_OFFSET, 16, 1,
		       crashlog, min_t(size_t, size, 256), false);
}

static int ane_rtclient_shmem_setup(void *cookie,
				    struct apple_rtkit_shmem *bfr)
{
	struct ane_rtclient *ane = cookie;

	if (bfr->iova) {
		dev_warn(ane->dev,
			 "rtkit: fw-provided shmem iova=%pad size=%#zx — refused\n",
			 &bfr->iova, bfr->size);
		return -EINVAL;
	}
	bfr->buffer = dma_alloc_coherent(ane->dev, bfr->size, &bfr->iova,
					 GFP_KERNEL);
	if (!bfr->buffer)
		return -ENOMEM;
	if (ane->fw && !ane_t6021_fw_alias_iova_ok(ane->fw, bfr->iova,
						   bfr->size)) {
		dev_err(ane->dev,
			"rtkit: shmem grant %pad+%#zx overlaps the fw alias — refusing\n",
			&bfr->iova, bfr->size);
		dma_free_coherent(ane->dev, bfr->size, bfr->buffer, bfr->iova);
		bfr->buffer = NULL;
		return -EBUSY;
	}
	return 0;
}

static void ane_rtclient_shmem_destroy(void *cookie,
				       struct apple_rtkit_shmem *bfr)
{
	struct ane_rtclient *ane = cookie;

	if (!bfr->buffer)
		return;
	if (ane->held) {
		dev_warn(ane->dev,
			 "rtkit: shmem %pad HELD (CPU started) — not freed\n",
			 &bfr->iova);
		return;
	}
	dma_free_coherent(ane->dev, bfr->size, bfr->buffer, bfr->iova);
}

static const struct apple_rtkit_ops ane_rtclient_rtkit_ops = {
	.crashed = ane_rtclient_crashed,
	.recv_message = ane_rtclient_recv,
	.shmem_setup = ane_rtclient_shmem_setup,
	.shmem_destroy = ane_rtclient_shmem_destroy,
};

/* ---- poll worker: RX fallback, the recv line is not relied on ----
 * Runs every 10 ms until the handshake completes,
 * then every second while poll_rx stays on. Armed BEFORE the host ack
 * so the fw's HELLO is never missed.
 */
static void ane_rtclient_post_boot(struct work_struct *w)
{
	struct ane_rtclient *ane =
		container_of(to_delayed_work(w), struct ane_rtclient,
			     poll_work);

	apple_rtkit_poll(ane->rtk);

	if (!ane->boot_done) {
		schedule_delayed_work(&ane->poll_work, msecs_to_jiffies(10));
		return;
	}

	if (poll_rx)
		schedule_delayed_work(&ane->poll_work, HZ);
}

/* STARTEP every fw-announced app endpoint (>= 0x20; the fw mgmt
 * dispatcher starts an endpoint on flag bit 1). Same call every Asahi
 * RTKit client makes.
 */
static void ane_rtclient_start_app_eps(struct ane_rtclient *ane)
{
	int ep;

	for (ep = 0x20; ep < 0x100; ep++) {
		int ret;

		if (!apple_rtkit_has_endpoint(ane->rtk, ep))
			continue;
		ret = apple_rtkit_start_ep(ane->rtk, ep);
		dev_dbg(ane->dev, "rtkit: STARTEP app ep %#x -> %pe\n",
			ep, ERR_PTR(ret));
	}
}

/*
 * The shared firmware platform a matched ANE binds through, or NULL for the
 * H13/H14 rtclient: the SoC's own platform, or (T8112) the one the boot
 * loader's preload hand-off selects. Decided from the DT alone, so probe,
 * sleep, remove and sysfs always agree.
 */
const struct ane_fw_platform *
ane_rtclient_platform(struct device_node *np, const struct ane_t602x_soc *soc)
{
	if (!soc)
		return NULL;
	if (soc->platform)
		return soc->platform;
	if (soc->handoff_platform && ane_fw_preload_handoff(np, soc->handoff_platform))
		return soc->handoff_platform;
	return NULL;
}

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
static void (*ane_t6021_test_iounmap_hook)(void __iomem *addr);
#endif

static void ane_rtclient_unmap_engine(struct ane_rtclient *ane)
{
	u32 i;

	for (i = ane->engine_chunk_count; i-- > 0; ) {
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
		if (ane_t6021_test_iounmap_hook) {
			ane_t6021_test_iounmap_hook(ane->engine_chunks[i].base);
			continue;
		}
#endif
		iounmap(ane->engine_chunks[i].base);
	}
	ane->engine_chunk_count = 0;
	ane->engine = NULL;
	ane->doorbell = NULL;
	if (ane->fw) {
		ane->fw->base[ANE_T6021_REG_ENGINE] = NULL;
		ane->fw->engine_chunk_count = 0;
	}
}

static int ane_rtclient_map_engine(struct platform_device *pdev,
				   struct ane_rtclient *ane,
				   const struct resource *r_eng)
{
	static const struct {
		u32 off;
		u32 size;
	} req[] = {
		{ ANE_T6021_BOOT_REG_TABLE0, sizeof(u32) },
		{ ANE_T6021_BOOT_REG_TABLE1, sizeof(u32) },
		{ ANE_T6021_BOOT_REG_TABLE2, sizeof(u32) },
		{ ANE_ASC_RVBAR, sizeof(u64) },
		{ ANE_T6021_BOOT_REG_TICK, sizeof(u32) },
		{ ANE_ASC_CPU_CONTROL, sizeof(u32) },
		{ ANE_ASC_CPU_STATUS, sizeof(u32) },
		{ ANE_MBI_SCRATCH0, 8 * sizeof(u32) },
		{ ANE_IPI_OFF, 0xc004 },
	};
	resource_size_t eng_size = resource_size(r_eng);
	struct resource *r_hi;
	void __iomem *va;
	unsigned int i;
	int ret;

	/* ASC RVBAR and CPU control/status are indexed directly off engine. */
	if (eng_size < ANE_ASC_CPU_STATUS + sizeof(u32) || eng_size > U32_MAX)
		return -EINVAL;
	va = ioremap_np(r_eng->start, eng_size);
	if (!va)
		return -ENOMEM;
	ane->engine = va;
	ane->engine_chunks[0].off = 0;
	ane->engine_chunks[0].size = (u32)eng_size;
	ane->engine_chunks[0].base = va;
	ane->engine_chunk_count = 1;

	r_hi = platform_get_resource_byname(pdev, IORESOURCE_MEM, "engine-hi");
	if (r_hi) {
		resource_size_t hi_size = resource_size(r_hi);
		u32 hi_off;

		ret = ane_engine_chunk_check_hi(r_eng->start, eng_size,
						r_hi->start, hi_size, &hi_off);
		if (ret)
			goto err_unmap;
		va = ioremap_np(r_hi->start, hi_size);
		if (!va) {
			ret = -ENOMEM;
			goto err_unmap;
		}
		ane->engine_chunks[1].off = hi_off;
		ane->engine_chunks[1].size = (u32)hi_size;
		ane->engine_chunks[1].base = va;
		ane->engine_chunk_count = 2;
	}

	for (i = 0; i < ARRAY_SIZE(req); i++) {
		if (!ane_rtclient_engine_ptr(ane, req[i].off, req[i].size)) {
			dev_err(&pdev->dev,
				"engine address ranges miss %#x (+%#x)\n",
				req[i].off, req[i].size);
			ret = -EINVAL;
			goto err_unmap;
		}
	}
	if (ane->soc->trace_td_off &&
	    !ane_rtclient_engine_ptr(ane, ane->soc->trace_td_off,
				     sizeof(u32))) {
		dev_err(&pdev->dev,
			"engine address ranges miss trace_td %#x\n",
			ane->soc->trace_td_off);
		ret = -EINVAL;
		goto err_unmap;
	}
	{
		u32 db_off = ane->soc->platform ?
			     ane->soc->platform->doorbell : ANE_IPI_OFF;

		ane->doorbell = ane_rtclient_engine_ptr(ane, db_off, 0xc004);
		if (!ane->doorbell) {
			dev_err(&pdev->dev,
				"engine address ranges miss doorbell %#x (+0xc004)\n",
				db_off);
			ret = -EINVAL;
			goto err_unmap;
		}
	}
	return 0;

err_unmap:
	ane_rtclient_unmap_engine(ane);
	return ret;
}

static int ane_rtclient_probe_inner(struct platform_device *pdev,
				    bool *hardware_touched)
{
	struct device *dev = &pdev->dev;
	struct resource *res;
	struct ane_rtclient *ane;
	struct ane_t6021 *a;
	u32 cpu_status, ps_cpu;
	u64 rvbar;
	int ret;

	if (!ane_t6021_fwload_options_ok()) {
		dev_err(dev,
			"invalid firmware RAM-grant options; refusing before power access\n");
		return -EINVAL;
	}

	if (!ane_t6021_fwload_placement_ok(dev)) {
		dev_err(dev,
			"fw_alias_reserved=1, but no no-map /reserved-memory node covers the iBoot firmware windows (this aura does not reserve them); refusing before power access, ANE off\n");
		return -ENODEV;
	}

	/* Early, BEFORE any allocation/power: legacy_only must never be
	 * rejected after the CPU release, where an unwind could drop
	 * domains under a running ASC.
	 */
	if (ane_t6021_legacy_only && (!fw_start || ane_t6021_fw_start_rtb_mode)) {
		dev_err(dev,
			"legacy_only=1 requires fw_start=1 and fw_start_rtb_mode=0\n");
		return -EINVAL;
	}
	if (ane_t6021_legacy_query && !ane_t6021_legacy_only) {
		dev_err(dev, "legacy_query requires legacy_only=1\n");
		return -EINVAL;
	}
	if (fw_start && ane_t6021_fwload_requested()) {
		ret = ane_t6021_fwload_check(dev);
		/*
		 * Missing firmware is normal before omarchy-ane-firmware-fetch
		 * has run. ane_t6021_fwload_check() already logged an info
		 * note and touched no hardware; bind quietly with NULL drvdata
		 * so fw_devlink lets our PMGR power-domain suppliers reach
		 * sync_state() instead of keeping boot-on domains pinned on.
		 *
		 * The DARTs' device links hold them active until this device
		 * runtime suspends for the first time. It never will, so
		 * release them here. Otherwise they, ane_sys and ane_cpu stay
		 * powered although nothing uses the ANE.
		 */
		if (ret == -ENODEV) {
			pm_runtime_set_suspended(dev);
			return 0;
		}
		if (ret)
			return dev_err_probe(dev, ret, "firmware preflight failed\n");
	}

	ane = devm_kzalloc(dev, sizeof(*ane), GFP_KERNEL);
	if (!ane)
		return -ENOMEM;
	ane->legacy_buffers = devm_kcalloc(dev, ANE_LEGACY_ALLOCS,
					   sizeof(*ane->legacy_buffers),
					   GFP_KERNEL);
	if (!ane->legacy_buffers)
		return -ENOMEM;
	ane->dev = dev;
	INIT_LIST_HEAD(&ane->h16_processes);
	ane->soc = of_device_get_match_data(dev);
	platform_set_drvdata(pdev, ane);
	INIT_DELAYED_WORK(&ane->poll_work, ane_rtclient_post_boot);
	INIT_WORK(&ane->sleep_work, ane_rtclient_sleep_work);
	ane->sleep_pm = (struct ane_t6021_pm) {
		.fw_lock = &ane_t6021_fw_lock,
		.ops = &ane_rtclient_sleep_ops,
		.ctx = ane,
		.state = ANE_T6021_PM_ACTIVE,
	};
	INIT_LIST_HEAD(&ane->retired);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;
	if (!(res->flags & IORESOURCE_MEM_NONPOSTED))
		dev_warn(dev, "engine window is not flagged non-posted\n");
	ret = ane_rtclient_map_engine(pdev, ane, res);
	if (ret)
		return ret;
	ane->cpu_rst = devm_reset_control_get_optional_exclusive(dev, NULL);
	if (IS_ERR(ane->cpu_rst))
		return dev_err_probe(dev, PTR_ERR(ane->cpu_rst),
				     "ane_cpu reset control\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	*hardware_touched = true;
	ret = ane_rtclient_attach_genpd(ane);
	if (ret)
		return dev_err_probe(dev, ret, "extra genpd attach\n");
	pm_runtime_enable(dev);
	ret = pm_runtime_resume_and_get(dev);
	if (ret) {
		pm_runtime_disable(dev);
		return dev_err_probe(dev, ret, "genpd raise failed\n");
	}

	ane->pmgr = devm_of_iomap(dev, dev->of_node, 1, NULL);
	if (IS_ERR(ane->pmgr)) {
		ret = PTR_ERR(ane->pmgr);
		pm_runtime_put_sync_suspend(dev);
		pm_runtime_disable(dev);
		return dev_err_probe(dev, ret,
				     "pmgr window map failed; G1 gate cannot run\n");
	}
	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		u64 first = ane->soc->pmu_pa + ane->soc->ps_off;

		if (first >= res->start && first <= res->end &&
		    res->end - first >= 6 * 8 + sizeof(u32) - 1) {
			ane->engine_ps_off = first - res->start;
			ane->engine_ps_valid = true;
		}
	}
	ps_cpu = readl(ane->pmgr + ane->soc->ps_cpu_off);
	dev_dbg(dev, "ane_cpu ACTUAL = 0x%x\n", ps_cpu);
	if (FIELD_GET(ANE_PS_ACTUAL, ps_cpu) != ANE_PS_ON) {
		pm_runtime_put_sync_suspend(dev);
		pm_runtime_disable(dev);
		return -EPROBE_DEFER;
	}
	/* T8112: the power gate notifier opened the gate before ane_sys_cpu
	 * turned on. A gate that still reads closed means the state was
	 * already on without it (no power-up ran), so refuse before any
	 * engine read.
	 */
	if (ane->soc->pwgate_off) {
		void __iomem *set = devm_of_iomap(dev, dev->of_node, 2, NULL);

		u32 gate = IS_ERR(set) ? U32_MAX :
			   readl(set + ane->soc->pwgate_off);

		ane->set = set;

		dev_dbg(dev, "PWGATE = 0x%x\n", gate);
		if (gate & GENMASK(29, 28)) {
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return dev_err_probe(dev, -ENODEV,
					     "PWGATE closed; refusing before any engine read\n");
		}
	}

	cpu_status = readl(ane->engine + ANE_ASC_CPU_STATUS);
	rvbar = readq(ane->engine + ANE_ASC_RVBAR);
	dev_dbg(dev,
		"BOOT-PHASE engine reads ok: CPU_STATUS = 0x%x, RVBAR = %016llx (bit0=%u)\n",
		cpu_status, rvbar, (u32)(rvbar & 1));

	if (!(cpu_status & ANE_ASC_CPU_STATUS_RUNNING)) {
		if (!fw_start) {
			dev_err(dev,
				"ANE firmware not alive (CPU_STATUS 0x%x) — start it from a quiesce context, or retry with fw_start=1\n",
				cpu_status);
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return -EPROBE_DEFER;
		}

		/* fw_start order: staging requires fw_load and an
		 * IOMMU-mapped device BEFORE any allocation/staging.
		 */
		if (!ane_t6021_fwload_requested()) {
			dev_err(dev,
				"fw_start: requires fw_load=1 (no staged firmware)\n");
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return -EINVAL;
		}
		if (!device_iommu_mapped(dev)) {
			dev_err(dev,
				"fw_start: device not IOMMU-mapped — a staged DVA/entry alias would be untranslated; refusing\n");
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return -EINVAL;
		}

		a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
		if (!a) {
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return -ENOMEM;
		}
		a->dev = dev;
		a->base[ANE_T6021_REG_ENGINE] = ane->engine;
		memcpy(a->engine_chunks, ane->engine_chunks,
		       sizeof(a->engine_chunks));
		a->engine_chunk_count = ane->engine_chunk_count;
		a->irq = -1;
		a->power_gated = true;
		ane->fw = a;

		dev_dbg(dev, "BOOT-PHASE fwload stage+alias begin\n");
		ret = ane_t6021_fwload_probe(a);
		if (ret) {
			dev_err_probe(dev, ret, "fw_start: staging failed\n");
			ane_t6021_fwload_remove(a);
			ane->fw = NULL;
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return ret;
		}
		if (!ane_t6021_rvbar_entry_ok(a->fw_iova)) {
			dev_err(dev, "fw_start: staged iova %pad invalid\n",
				&a->fw_iova);
			ane_t6021_fwload_remove(a);
			ane->fw = NULL;
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return -EINVAL;
		}

		dev_dbg(dev, "BOOT-PHASE dispatch (table_mode=%d)\n",
			ane_t6021_fw_start_table_mode);
		ret = ane_t6021_boot_start(a, 0, ane_t6021_fw_start_table_mode,
					   ane_t6021_fw_start_rtb_mode);
		if (ret == -ENODATA || ret == -EAGAIN ||
		    ret == -EBUSY || ret == -ECANCELED) {
			ane_t6021_fwload_remove(a);
			ane->fw = NULL;
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
			return ret;
		}

		ane->held = true;
		cpu_status = readl(ane->engine + ANE_ASC_CPU_STATUS);
		dev_info(dev,
			 "BOOT-PHASE sequence returned %pe (cpu_started=%u fw_alive=%u booted=%u) CPU_STATUS=0x%x\n",
			 ERR_PTR(ret), a->cpu_started, a->fw_alive, a->booted,
			 cpu_status);
		if (!a->fw_alive && !ane_t6021_fw_start_rtb_mode) {
			dev_err(dev,
				"fw_start: poll A timeout, no READY — HELD until reboot, RTKit handshake skipped\n");
			return 0;
		}
	}

	if (ane_t6021_legacy_only) {
		int cfg_err = 0;

		ane_rtclient_validate_chman(ane);
		if (ane->fw && ane->fw->booted && ane_t6021_scratch3_ack &&
		    ane->chman_ok &&
		    ane_t6021_chman_host_init(ane->fw->boot_ipc,
					      ane->fw->boot_ipc_size,
					     ane->fw->boot_ipc_iova)) {
			int hello_ret = 0;

			dma_wmb();
			dev_dbg(dev,
				"LEGACY P8 host ack: SCRATCH3 <- %08x\n",
				ANE_T6021_BOOT_ACK);
			/* hello_wait_ms > 0 only: init rtkit and arm the RX
			 * poll worker BEFORE writing the ack, so a HELLO
			 * after the ack is not missed. The 13.5 fw sends none.
			 */
			if (hello_wait_ms && !ane->rtk) {
				ane->rtk = devm_apple_rtkit_init(dev, ane,
								 NULL, 0,
								&ane_rtclient_rtkit_ops);
				if (IS_ERR(ane->rtk)) {
					dev_err(dev,
						"LEGACY hello: rtkit init %pe\n",
						ane->rtk);
					ane->rtk = NULL;
				} else {
					schedule_delayed_work(&ane->poll_work,
							      msecs_to_jiffies(10));
				}
			}
			writel(ANE_T6021_BOOT_ACK,
			       ane_rtclient_engine_ptr(ane,
						       ANE_MBI_SCRATCH0 + 4 * 3,
						       sizeof(u32)));
			if (ane->rtk) {
				unsigned long hello_deadline =
					jiffies + msecs_to_jiffies(hello_wait_ms);

				dev_dbg(dev, "LEGACY hello: boot begin (%u ms)\n",
					hello_wait_ms);
				do {
					hello_ret = apple_rtkit_boot(ane->rtk);
				} while (hello_ret == -ETIME &&
					 time_before(jiffies, hello_deadline));
				dev_info(dev,
					 "LEGACY hello: boot %pe running=%d crashed=%d\n",
					 ERR_PTR(hello_ret),
					 apple_rtkit_is_running(ane->rtk),
					 apple_rtkit_is_crashed(ane->rtk));
				if (!hello_ret) {
					ane->boot_done = true;
					if (start_app_eps)
						ane_rtclient_start_app_eps(ane);
				} else {
					cancel_delayed_work_sync(&ane->poll_work);
				}
			}
		} else {
			dev_warn(dev,
				 "LEGACY ack withheld (booted=%u scratch3_ack=%u chman_ok=%u)\n",
				 ane->fw ? ane->fw->booted : 0,
				 ane_t6021_scratch3_ack, ane->chman_ok);
		}
		if (ane->chman_ok) {
			/* One reusable command buffer for the transport
			 * (CONFIG_GET + every ioctl); reuse is legal
			 * because each exchange completes with the slot
			 * host-owned again. The rest of the table is
			 * for fw MALLOC replies only.
			 */
			int slot = ane_rtclient_legacy_alloc(ane, SZ_16K);

			if (slot >= 0)
				ane->cmd_buf = &ane->legacy_buffers[slot];
			else
				cfg_err = -ENOMEM;
		}
		if (!cfg_err && ane_t6021_legacy_query && ane->chman_ok) {
			/* CONFIG_GET (opcode 0x03) keeps the legacy ChMan
			 * transport armed for the ioctls; the reply's
			 * word +0x08 must be nonzero. The
			 * boot heap + 'IPC ' allocations stay HELD until
			 * reboot.
			 */
			struct ane_legacy_buffer *command = ane->cmd_buf;
			unsigned long query_deadline = jiffies + msecs_to_jiffies(3000);
			int qret;

			if (command) {
				memset(command->cpu, 0, SZ_16K);
				qret = ane_rtclient_legacy_exchange(ane, command, 16, 0x03, 1,
								    query_deadline);
				dev_dbg(dev,
					"LEGACY CONFIG_GET words %08x %08x result=%d (DMA remains held)\n",
					READ_ONCE(((u32 *)command->cpu)[1]),
					READ_ONCE(((u32 *)command->cpu)[2]),
					qret);
				if (qret) {
					cfg_err = qret;
				} else if (!READ_ONCE(((u32 *)command->cpu)[2])) {
					dev_err(dev,
						"LEGACY CONFIG_GET reply word +0x08 zero\n");
					cfg_err = -EPROTO;
				} else if (perf_mode_at_boot &&
					   ane->soc == &ane_t8112_soc) {
					/* As macOS at power-on; restarts send it
					 * again (desired_perf). A refusal leaves
					 * the ring usable and the default mode.
					 */
					qret = ane_rtclient_send_perf_mode(ane, query_deadline);
					if (!qret)
						dev_info(dev, "fw perf mode set at power-on\n");
					else if (qret == -EREMOTEIO)
						dev_warn(dev, "fw perf mode refused; default mode kept\n");
					else
						cfg_err = qret;
				}
			} else {
				cfg_err = -ENOMEM;
			}
		}
		ane->boot_done = true;
		if (cfg_err) {
			dev_err(dev,
				"install: CONFIG_GET failed (%d) — refusing to register DRM device (ioctls would run on an unproven ring)\n",
				cfg_err);
			if (!ane->held) {
				pm_runtime_put_sync_suspend(dev);
				pm_runtime_disable(dev);
			}
			return cfg_err;
		}
	} else {
		unsigned long deadline;
		int boot_ret;

		ane->rtk = devm_apple_rtkit_init(dev, ane, NULL, 0,
						 &ane_rtclient_rtkit_ops);
		if (IS_ERR(ane->rtk)) {
			ret = PTR_ERR(ane->rtk);
			ane->rtk = NULL;
			dev_err_probe(dev, ret, "apple_rtkit_init failed\n");
			goto err_pm_or_hold;
		}
		/* RX fallback worker first: the fw's HELLO must not be
		 * missed, and the recv line is not relied on.
		 */
		schedule_delayed_work(&ane->poll_work, msecs_to_jiffies(10));
		deadline = jiffies + msecs_to_jiffies(hello_wait_ms);
		do {
			boot_ret = apple_rtkit_boot(ane->rtk);
		} while (boot_ret == -ETIME && time_before(jiffies, deadline));
		if (boot_ret) {
			dev_err(dev, "rtkit boot handshake failed: %pe\n",
				ERR_PTR(boot_ret));
			cancel_delayed_work_sync(&ane->poll_work);
			ret = boot_ret;
			goto err_pm_or_hold;
		}
		ane->boot_done = true;
		if (start_app_eps)
			ane_rtclient_start_app_eps(ane);
	}

	if (!ane->chman_ok) {
		dev_err(dev,
			"install: ChMan table not validated — refusing to register DRM device (ioctls would stall the ring)\n");
		cancel_delayed_work_sync(&ane->poll_work);
		if (!ane->held) {
			pm_runtime_put_sync_suspend(dev);
			pm_runtime_disable(dev);
		}
		return -EPROTO;
	}

	/* Producer-side stats: preallocate the ring at probe; the files
	 * and the hot-path branch key off stats_slots.
	 */
	if (stats) {
		ane->stats_slots = devm_kcalloc(dev,
						1u << ANE_STATS_RING_ORDER_DEFAULT,
						sizeof(*ane->stats_slots),
						GFP_KERNEL);
		if (ane->stats_slots) {
			ane_stats_counters_init(&ane->stats_ctrs,
						&ane->stats_ring,
						ANE_STATS_RING_ORDER_DEFAULT);
			ane->stats_ring.slots = ane->stats_slots;
		} else {
			dev_warn(dev,
				 "ane_stats ring allocation failed; stats disabled\n");
		}
	}

	{
		struct ane_t6021_drm *adrm;
		int drmret;

		/* This kernel dropped drm_dev_init; the resource-managed
		 * alloc registers the same ABI-2 device.
		 */
		adrm = devm_drm_dev_alloc(dev, &ane_t6021_drm_driver,
					  struct ane_t6021_drm, drm);
		if (IS_ERR(adrm)) {
			ret = dev_err_probe(dev, PTR_ERR(adrm),
					    "drm device alloc\n");
			goto err_pm_or_hold;
		}
		adrm->dev = dev;
		adrm->ane = ane;
		if (ane->stats_slots)
			drm_debugfs_add_file(&adrm->drm, "ane_timeline",
					     ane_timeline_show,
					     &ane->stats_ring);
		if (!ane->soc->platform)
			drm_debugfs_add_file(&adrm->drm, "fw_memory",
					     ane_t6021_fw_memory_show, ane);
		drmret = drm_dev_register(&adrm->drm, 0);
		if (!drmret)
			ane->registered = true;
		if (drmret) {
			dev_err_probe(dev, drmret, "drm_dev_register\n");
			ret = drmret;
			goto err_pm_or_hold;
		}
		mutex_lock(&ane_t6021_fw_lock);
		WRITE_ONCE(ane_t6021_perf_ane, ane);
		mutex_unlock(&ane_t6021_fw_lock);
		dev_info(dev,
			 "loaded ane_t6021 (DRM major %d minor %d; ABI 2; legacy_only=%u chman_ok=%u booted=%u; state %s; BO cap %u MiB)\n",
			 DRM_ANE_ABI_V2, 0,
			 ane_t6021_legacy_only, ane->chman_ok,
			 ane->fw ? ane->fw->booted : 0,
			 ane->held ? "HELD" : "ready", ane_t6021_bo_total_max_mb);
	}

	return 0;

err_pm_or_hold:
	if (ane->held) {
		dev_warn(dev,
			 "probe failed after CPU start (%pe) — binding fenced; power/rings/IRQ HELD until reboot\n",
			 ERR_PTR(ret));
	} else {
		pm_runtime_put_sync_suspend(dev);
		pm_runtime_disable(dev);
	}
	return ret;
}

static int ane_rtclient_probe(struct platform_device *pdev)
{
	const struct ane_t602x_soc *soc = of_device_get_match_data(&pdev->dev);
	const struct ane_fw_platform *platform = ane_rtclient_platform(pdev->dev.of_node, soc);
	bool hardware_touched = false;
	int ret;

	if (!soc)
		return -ENODEV;
	/* Later generations, and a handed-over preload, cannot enter H14 boot paths. */
	if (platform) {
		ret = ane_fw_platform_probe(pdev, platform);
		if (!ret)
			device_enable_async_suspend(&pdev->dev);
		return ret;
	}

	mutex_lock(&ane_rtclient_probe_guard_lock);
	if (ane_rtclient_probe_failed_dirty || ane_rtclient_active) {
		mutex_unlock(&ane_rtclient_probe_guard_lock);
		dev_err(&pdev->dev,
			"ANE already owned or previous probe left hardware dirty; refusing another binding\n");
		return -EBUSY;
	}

	ret = ane_rtclient_probe_inner(pdev, &hardware_touched);
	if (!ret) {
		ane_rtclient_active = platform_get_drvdata(pdev);
		device_enable_async_suspend(&pdev->dev);
	}
	if (ret) {
		struct ane_rtclient *ane = platform_get_drvdata(pdev);

		if (ane)
			cancel_delayed_work_sync(&ane->poll_work);
		if (hardware_touched) {
			ane_rtclient_probe_failed_dirty = true;
			dev_err(&pdev->dev,
				"probe failed after hardware access; reboot required before retry\n");
		}
		if (!ane || !ane->held) {
			if (ane)
				ane_rtclient_unmap_engine(ane);
			ane_rtclient_detach_genpd(&pdev->dev);
		}
	}
	mutex_unlock(&ane_rtclient_probe_guard_lock);
	return ret;
}

static void ane_rtclient_remove(struct platform_device *pdev)
{
	const struct ane_t602x_soc *soc = of_device_get_match_data(&pdev->dev);
	struct ane_rtclient *ane = platform_get_drvdata(pdev);

	if (ane_rtclient_platform(pdev->dev.of_node, soc)) {
		ane_fw_platform_remove(pdev);
		return;
	}
	if (!ane)
		return;

	mutex_lock(&ane_t6021_fw_lock);
	if (ane_t6021_perf_ane == ane) {
		WRITE_ONCE(ane_t6021_perf_ane, NULL);
		ane_t6021_fw_perf_mode = false;
	}
	mutex_unlock(&ane_t6021_fw_lock);

	cancel_delayed_work_sync(&ane->poll_work);
	cancel_work_sync(&ane->sleep_work);

	if (ane->held) {
		dev_warn(&pdev->dev,
			 "remove HELD: no teardown — reboot reclaims\n");
	} else {
		struct ane_rtclient_restart *rs;

		mutex_lock(&ane_t6021_fw_lock);
		rs = ane->sleep_restart;
		ane->sleep_restart = NULL;
		ane->sleep_cycle = false;
		WRITE_ONCE(ane->sleep_deferred, false);
		mutex_unlock(&ane_t6021_fw_lock);
		if (rs) {
			if (rs->fresh && ane->dev)
				devm_kfree(ane->dev, rs->fresh);
			kfree(rs->retired);
			kfree(rs);
		}
		ane_rtclient_unmap_engine(ane);
	}

	mutex_lock(&ane_rtclient_probe_guard_lock);
	if (ane_rtclient_active == ane)
		ane_rtclient_active = NULL;
	if (ane->held)
		ane_rtclient_probe_failed_dirty = true;
	mutex_unlock(&ane_rtclient_probe_guard_lock);
}

static const struct ane_t602x_soc ane_t8122_soc = {
	.platform = &ane_t8122_platform,
};

static const struct ane_t602x_soc ane_t6030_soc = {
	.platform = &ane_t6030_platform,
};

static const struct ane_t602x_soc ane_t6031_soc = {
	.platform = &ane_t6031_platform,
};

static const struct ane_t602x_soc ane_h16_soc = {
	.platform = &ane_h16_platform,
};

static const struct ane_t602x_soc ane_t8132_soc = {
	.platform = &ane_t8132_platform,
};

static const struct ane_t602x_soc ane_h17_soc = {
	.platform = &ane_h17_platform,
};

static const struct ane_t602x_soc ane_t6050_soc = {
	.platform = &ane_t6050_platform,
};

static const struct ane_t602x_soc ane_t8142_soc = {
	.platform = &ane_t8142_platform,
};

static const struct ane_t602x_soc ane_t8152_soc = {
	.platform = &ane_t8152_platform,
};

static const struct of_device_id ane_rtclient_of_match[] = {
	{ .compatible = "apple,t6020-ane", .data = &ane_t6020_soc },
	{ .compatible = "apple,t6021-ane", .data = &ane_t6021_soc },
	{ .compatible = "apple,t6022-ane", .data = &ane_t6022_soc },
	{ .compatible = "apple,t8112-ane", .data = &ane_t8112_soc },
	{ .compatible = "apple,t8122-ane", .data = &ane_t8122_soc },
	{ .compatible = "apple,t6041-ane", .data = &ane_h16_soc },
	{ .compatible = "apple,t8132-ane", .data = &ane_t8132_soc },
	{ .compatible = "apple,t8140-ane", .data = &ane_h17_soc },
	{ .compatible = "apple,t6050-ane", .data = &ane_t6050_soc },
	{ .compatible = "apple,t8142-ane", .data = &ane_t8142_soc },
	{ .compatible = "apple,t8152-ane", .data = &ane_t8152_soc },
	{ .compatible = "apple,t6030-ane", .data = &ane_t6030_soc },
	{ .compatible = "apple,t6031-ane", .data = &ane_t6031_soc },
	{ }
};
MODULE_DEVICE_TABLE(of, ane_rtclient_of_match);

/*
 * ane_stats: cumulative busy_ns/jobs for this device (mode 0444, no
 * root needed). Formatting lives in ane_stats_emit() (ane_stats.h),
 * shared with ane.ko.
 */
static ssize_t ane_stats_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct ane_rtclient *ane = dev_get_drvdata(dev);

	return ane_stats_emit(buf, &ane->stats_ctrs);
}
static DEVICE_ATTR_RO(ane_stats);

static ssize_t wedged_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct ane_rtclient *ane = dev_get_drvdata(dev);

	/* A restart left pending by system resume is not a wedge: the first
	 * client finishes it (ane_rtclient_admit()) and its outcome sets FAILED.
	 */
	return sysfs_emit(buf, "%d\n", atomic_read(&ane_t6021_quarantined) ||
			  (READ_ONCE(ane->recovering) &&
			   !READ_ONCE(ane->sleep_deferred)) ||
			  !READ_ONCE(ane->registered) ||
			  READ_ONCE(ane->sleep_pm.state) == ANE_T6021_PM_FAILED);
}
static DEVICE_ATTR_RO(wedged);

static ssize_t reset_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct ane_rtclient *ane = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&ane_t6021_fw_lock);
	ret = ane_rtclient_recover(ane);
	mutex_unlock(&ane_t6021_fw_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(reset);

static struct attribute *ane_t6021_stats_attrs[] = {
	&dev_attr_ane_stats.attr,
	&dev_attr_wedged.attr,
	&dev_attr_reset.attr,
	NULL,
};

/* ane_stats appears only when stats=1 gave the device a ring. */
static umode_t ane_t6021_stats_is_visible(struct kobject *kobj,
					  struct attribute *attr, int n)
{
	struct device *dev = kobj_to_dev(kobj);
	const struct ane_t602x_soc *soc = of_device_get_match_data(dev);
	struct ane_rtclient *ane = dev_get_drvdata(dev);

	if (ane_rtclient_platform(dev->of_node, soc) || !ane)
		return 0;
	if (attr == &dev_attr_ane_stats.attr && !ane->stats_slots)
		return 0;
	return attr->mode;
}

static const struct attribute_group ane_t6021_stats_group = {
	.attrs = ane_t6021_stats_attrs,
	.is_visible = ane_t6021_stats_is_visible,
};

static const struct attribute_group *ane_t6021_stats_groups[] = {
	&ane_t6021_stats_group,
	NULL,
};

static struct platform_driver ane_rtclient_driver = {
	.driver = {
		.name = "ane_t6021",
		.of_match_table = ane_rtclient_of_match,
		.dev_groups = ane_t6021_stats_groups,
		.pm = pm_ptr(&ane_rtclient_sleep_pm),
		.suppress_bind_attrs = true,
	},
	.probe = ane_rtclient_probe,
	.remove = ane_rtclient_remove,
};

static bool ane_rtclient_registered;

static int __init ane_rtclient_init(void)
{
	const struct of_device_id *match;
	struct device_node *np;
	int ret;

	/* platform_probe() powers a single genpd, and DMA configuration
	 * happens even earlier. Refuse later generations before registering
	 * the driver, including disabled nodes, so these core paths cannot
	 * precede the ownership and firmware preflight. These SoCs have one
	 * ANE generation; refusing registration cannot hide an H14 engine.
	 */
	for_each_matching_node_and_match(np, ane_rtclient_of_match, &match) {
		const struct ane_t602x_soc *soc = match->data;
		const struct ane_fw_platform *platform = ane_rtclient_platform(np, soc);
		struct platform_device *pdev;

		if (!platform)
			continue;
		if (!of_device_is_available(np))
			continue;
		pdev = of_find_device_by_node(np);
		of_node_put(np);
		if (!pdev) {
			pr_info("ane: H16 ANE: firmware transport unvalidated; keeping disabled\n");
			return 0;
		}
		if (ane_fw_platform_staged(platform)) {
			ret = ane_fw_staged_init(pdev, platform);
			/* No loader hand-off: the probe below refuses quietly. */
			if (ret == -ENODEV)
				ret = 0;
		} else {
			ret = ane_fw_platform_preflight(pdev, platform);
		}
		put_device(&pdev->dev);
		if (ret) {
			/*
			 * Skip platform_driver_register() so the core never
			 * configures DMA or powers genpd for a refused ANE,
			 * while keeping ane_t6021 loaded so peer consumers
			 * (apple-isp) can resolve apple_ane_* and run without
			 * MLVNR.
			 */
			return 0;
		}
		ane_rtclient_driver.driver_managed_dma = true;
		break;
	}

	WRITE_ONCE(ane_rtclient_probe_failed_dirty, false);
	ret = platform_driver_register(&ane_rtclient_driver);
	if (ret) {
		ane_fw_staged_exit();
		ane_t6021_trace_free();
	} else {
		ane_rtclient_registered = true;
		ane_fw_staged_start();
	}
	return ret;
}
module_init(ane_rtclient_init);

static void __exit ane_rtclient_exit(void)
{
	if (ane_rtclient_registered) {
		platform_driver_unregister(&ane_rtclient_driver);
		ane_rtclient_registered = false;
	}
	ane_fw_staged_exit();
	ane_t6021_trace_free();
}
module_exit(ane_rtclient_exit);

MODULE_LICENSE("Dual MIT/GPL");
MODULE_DESCRIPTION("Apple Neural Engine firmware driver with H16/H17 preflight");

#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
#include <drm/drm_file.h>
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/kthread.h>
#include <linux/limits.h>
#include <linux/mm.h>

struct ane_t6021_rtclient_test_state {
	struct ane_rtclient *saved_perf_ane;
	struct ane_rtclient *saved_active;
	bool saved_fw_perf_mode;
	bool saved_probe_failed_dirty;
	int saved_quarantined;
};

static void ane_t6021_rtclient_test_restore(void *data)
{
	struct ane_t6021_rtclient_test_state *st = data;

	mutex_lock(&ane_t6021_fw_lock);
	WRITE_ONCE(ane_t6021_perf_ane, st->saved_perf_ane);
	ane_t6021_fw_perf_mode = st->saved_fw_perf_mode;
	atomic_set(&ane_t6021_quarantined, st->saved_quarantined);
	mutex_unlock(&ane_t6021_fw_lock);

	mutex_lock(&ane_rtclient_probe_guard_lock);
	ane_rtclient_active = st->saved_active;
	ane_rtclient_probe_failed_dirty = st->saved_probe_failed_dirty;
	mutex_unlock(&ane_rtclient_probe_guard_lock);
}

static void ane_t6021_rtclient_test_save_globals(struct kunit *test)
{
	struct ane_t6021_rtclient_test_state *st;

	st = kunit_kzalloc(test, sizeof(*st), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, st);

	mutex_lock(&ane_t6021_fw_lock);
	st->saved_perf_ane = READ_ONCE(ane_t6021_perf_ane);
	st->saved_fw_perf_mode = ane_t6021_fw_perf_mode;
	st->saved_quarantined = atomic_read(&ane_t6021_quarantined);
	mutex_unlock(&ane_t6021_fw_lock);

	mutex_lock(&ane_rtclient_probe_guard_lock);
	st->saved_active = ane_rtclient_active;
	st->saved_probe_failed_dirty = ane_rtclient_probe_failed_dirty;
	mutex_unlock(&ane_rtclient_probe_guard_lock);

	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  ane_t6021_rtclient_test_restore,
						  st),
			0);
}

static void ane_t6021_test_noop_work(struct work_struct *work)
{
}

struct ane_t6021_perf_race_ctx {
	struct completion started;
	struct completion done;
	int ret;
};

static int ane_t6021_perf_set_thread(void *data)
{
	struct ane_t6021_perf_race_ctx *ctx = data;

	complete(&ctx->started);
	ctx->ret = ane_t6021_perf_mode_set("1", NULL);
	complete(&ctx->done);
	return 0;
}

static void ane_t6021_perf_mode_rereads_under_lock_test(struct kunit *test)
{
	struct ane_t6021_perf_race_ctx ctx = {
		.started = COMPLETION_INITIALIZER_ONSTACK(ctx.started),
		.done = COMPLETION_INITIALIZER_ONSTACK(ctx.done),
	};
	struct ane_rtclient *ane;
	struct task_struct *t;

	ane_t6021_rtclient_test_save_globals(test);

	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ane);
	ane->sleep_pm.state = ANE_T6021_PM_FAILED;

	mutex_lock(&ane_t6021_fw_lock);
	WRITE_ONCE(ane_t6021_perf_ane, ane);
	ane_t6021_fw_perf_mode = false;
	atomic_set(&ane_t6021_quarantined, 0);

	t = kthread_run(ane_t6021_perf_set_thread, &ctx, "ane-perf-race");
	if (IS_ERR(t)) {
		WRITE_ONCE(ane_t6021_perf_ane, NULL);
		mutex_unlock(&ane_t6021_fw_lock);
		KUNIT_FAIL(test, "kthread_run failed: %pe", t);
		return;
	}
	if (!wait_for_completion_timeout(&ctx.started, HZ)) {
		WRITE_ONCE(ane_t6021_perf_ane, NULL);
		mutex_unlock(&ane_t6021_fw_lock);
		wait_for_completion(&ctx.done);
		KUNIT_FAIL(test, "perf setter thread did not start");
		return;
	}
	/* Let the setter reach mutex_lock(&ane_t6021_fw_lock). */
	msleep(20);

	/*
	 * Simulate concurrent device removal clearing ane_t6021_perf_ane while
	 * holding ane_t6021_fw_lock. Once unlocked, ane_t6021_perf_mode_set()
	 * must observe NULL and return -ENODEV instead of dereferencing the
	 * stale ane pointer (which would return -EHOSTDOWN via admit()).
	 */
	WRITE_ONCE(ane_t6021_perf_ane, NULL);
	mutex_unlock(&ane_t6021_fw_lock);

	if (!wait_for_completion_timeout(&ctx.done, 2 * HZ)) {
		wait_for_completion(&ctx.done);
		KUNIT_FAIL(test, "perf setter thread timed out");
		return;
	}
	KUNIT_EXPECT_EQ(test, ctx.ret, -ENODEV);
}

struct ane_t6021_remove_race_ctx {
	struct platform_device *pdev;
	struct completion started;
	struct completion done;
};

static int ane_t6021_remove_thread(void *data)
{
	struct ane_t6021_remove_race_ctx *ctx = data;

	complete(&ctx->started);
	ane_rtclient_remove(ctx->pdev);
	complete_all(&ctx->done);
	return 0;
}

static void ane_t6021_remove_serializes_perf_test(struct kunit *test)
{
	struct ane_t6021_remove_race_ctx ctx = {
		.started = COMPLETION_INITIALIZER_ONSTACK(ctx.started),
		.done = COMPLETION_INITIALIZER_ONSTACK(ctx.done),
	};
	struct platform_device *pdev;
	struct ane_rtclient *ane;
	struct task_struct *t;

	ane_t6021_rtclient_test_save_globals(test);

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, ane);

	INIT_DELAYED_WORK(&ane->poll_work, ane_t6021_test_noop_work);
	INIT_WORK(&ane->sleep_work, ane_t6021_test_noop_work);
	pdev->dev.driver = &ane_rtclient_driver.driver;
	platform_set_drvdata(pdev, ane);
	ctx.pdev = pdev;

	mutex_lock(&ane_t6021_fw_lock);
	WRITE_ONCE(ane_t6021_perf_ane, ane);
	ane_t6021_fw_perf_mode = true;

	t = kthread_run(ane_t6021_remove_thread, &ctx, "ane-remove-race");
	if (IS_ERR(t)) {
		mutex_unlock(&ane_t6021_fw_lock);
		KUNIT_FAIL(test, "kthread_run failed: %pe", t);
		return;
	}
	if (!wait_for_completion_timeout(&ctx.started, HZ)) {
		mutex_unlock(&ane_t6021_fw_lock);
		wait_for_completion(&ctx.done);
		KUNIT_FAIL(test, "remove thread did not start");
		return;
	}

	/*
	 * remove() must wait on ane_t6021_fw_lock while a perf_mode command is
	 * in flight, so devres cannot free ane underneath the lock holder.
	 */
	KUNIT_EXPECT_EQ(test,
			wait_for_completion_timeout(&ctx.done,
						    msecs_to_jiffies(50)),
			0UL);

	mutex_unlock(&ane_t6021_fw_lock);

	if (!wait_for_completion_timeout(&ctx.done, 2 * HZ)) {
		wait_for_completion(&ctx.done);
		KUNIT_FAIL(test, "remove thread timed out");
		return;
	}
	KUNIT_EXPECT_NULL(test, READ_ONCE(ane_t6021_perf_ane));
	KUNIT_EXPECT_FALSE(test, ane_t6021_fw_perf_mode);
}

static void __iomem *ane_t6021_test_last_unmapped;
static unsigned int ane_t6021_test_unmap_count;

static void ane_t6021_test_record_iounmap(void __iomem *addr)
{
	ane_t6021_test_last_unmapped = addr;
	ane_t6021_test_unmap_count++;
}

static void ane_t6021_test_clear_iounmap_hook(void *data)
{
	ane_t6021_test_iounmap_hook = NULL;
	ane_t6021_test_last_unmapped = NULL;
	ane_t6021_test_unmap_count = 0;
}

static void ane_t6021_remove_unmaps_nonheld_engine_test(struct kunit *test)
{
	void __iomem *const sentinel = (void __iomem *)0xdeadbeefUL;
	struct platform_device *pdev;
	struct ane_rtclient *ane;

	ane_t6021_rtclient_test_save_globals(test);

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, ane);

	INIT_DELAYED_WORK(&ane->poll_work, ane_t6021_test_noop_work);
	INIT_WORK(&ane->sleep_work, ane_t6021_test_noop_work);
	pdev->dev.driver = &ane_rtclient_driver.driver;
	platform_set_drvdata(pdev, ane);

	ane_t6021_test_last_unmapped = NULL;
	ane_t6021_test_unmap_count = 0;
	ane_t6021_test_iounmap_hook = ane_t6021_test_record_iounmap;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  ane_t6021_test_clear_iounmap_hook,
						  NULL),
			0);

	/* Non-held remove must unmap and clear ane->engine. */
	ane->held = false;
	ane->engine = sentinel;
	ane->engine_chunks[0].base = sentinel;
	ane->engine_chunk_count = 1;
	ane_rtclient_remove(pdev);
	KUNIT_EXPECT_NULL(test, ane->engine);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_unmap_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, ane_t6021_test_last_unmapped, sentinel);

	/* Non-held probe unwind helper must also unmap and clear ane->engine. */
	ane->held = false;
	ane->engine = sentinel;
	ane->engine_chunks[0].base = sentinel;
	ane->engine_chunk_count = 1;
	ane_rtclient_unmap_engine(ane);
	KUNIT_EXPECT_NULL(test, ane->engine);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_unmap_count, 2U);

	/* HELD remove must preserve ane->engine without calling iounmap. */
	ane->held = true;
	ane->engine = sentinel;
	ane->engine_chunks[0].base = sentinel;
	ane->engine_chunk_count = 1;
	ane_rtclient_remove(pdev);
	KUNIT_EXPECT_PTR_EQ(test, ane->engine, sentinel);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_unmap_count, 2U);
}

struct ane_t6021_mmap_test_ctx {
	struct file filp;
	struct drm_file dfile;
	struct drm_minor minor;
	struct drm_device drm;
	struct ane_t6021_fd fd;
	struct ane_t6021_bo bo;
	struct vm_area_struct vma;
};

static void ane_t6021_mmap_bounds_test(struct kunit *test)
{
	struct ane_t6021_mmap_test_ctx *ctx;

	ctx = kunit_kzalloc(test, sizeof(*ctx), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ctx);

	INIT_LIST_HEAD(&ctx->fd.bos);
	ctx->dfile.driver_priv = &ctx->fd;
	ctx->dfile.minor = &ctx->minor;
	ctx->minor.dev = &ctx->drm;
	ctx->filp.private_data = &ctx->dfile;

	ctx->bo.handle = 1;
	ctx->bo.owner = &ctx->fd;
	ctx->bo.size = PAGE_SIZE;
	kref_init(&ctx->bo.refcount);
	kref_get(&ctx->bo.refcount);
	list_add_tail(&ctx->bo.node, &ctx->fd.bos);

	/*
	 * Upper bits in vm_pgoff must be rejected with -EINVAL rather than
	 * silently truncated to u32 handle 1 (which would hit BO lookup and
	 * return -ENOENT on an oversized VMA or alias handle 1 on a matching
	 * VMA).
	 */
	ctx->vma.vm_start = 0x10000;
	ctx->vma.vm_end = 0x10000 + 2 * PAGE_SIZE;
	ctx->vma.vm_pgoff = (1UL << 32) | 1UL;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -EINVAL);

	ctx->vma.vm_end = 0x10000 + PAGE_SIZE;
	ctx->vma.vm_pgoff = (1UL << 32) | 99UL;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -EINVAL);

	ctx->vma.vm_pgoff = 1UL << 32;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -EINVAL);

	/* Zero-length and inverted VMAs must be rejected with -EINVAL. */
	ctx->vma.vm_start = 0x10000;
	ctx->vma.vm_end = 0x10000;
	ctx->vma.vm_pgoff = 99UL;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -EINVAL);

	ctx->vma.vm_start = 0x20000;
	ctx->vma.vm_end = 0x10000;
	ctx->vma.vm_pgoff = 99UL;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -EINVAL);

	/* Valid in-range but non-existent handle still returns -ENOENT. */
	ctx->vma.vm_start = 0x10000;
	ctx->vma.vm_end = 0x10000 + PAGE_SIZE;
	ctx->vma.vm_pgoff = 99UL;
	KUNIT_EXPECT_EQ(test, ane_t6021_mmap(&ctx->filp, &ctx->vma), -ENOENT);

	KUNIT_EXPECT_EQ(test, kref_read(&ctx->bo.refcount), 2U);
}

static size_t ane_t6021_test_last_alloc_size;
static size_t ane_t6021_test_last_free_size;
static unsigned int ane_t6021_test_alloc_count;
static unsigned int ane_t6021_test_free_count;
static u8 ane_t6021_test_bo_backing[PAGE_SIZE] __aligned(PAGE_SIZE);

static void *ane_t6021_test_bo_dma_alloc(struct device *dev, size_t size,
					 dma_addr_t *dma, gfp_t gfp)
{
	if (size > sizeof(ane_t6021_test_bo_backing))
		return NULL;
	ane_t6021_test_last_alloc_size = size;
	ane_t6021_test_alloc_count++;
	*dma = 0x100000;
	return ane_t6021_test_bo_backing;
}

static void ane_t6021_test_bo_dma_free(struct device *dev, size_t size,
				       void *cpu, dma_addr_t dma)
{
	ane_t6021_test_last_free_size = size;
	ane_t6021_test_free_count++;
}

static void ane_t6021_test_clear_bo_dma_hooks(void *data)
{
	ane_t6021_bo_new_epoch();
	ane_t6021_test_bo_dma_alloc_hook = NULL;
	ane_t6021_test_bo_dma_free_hook = NULL;
	ane_t6021_test_last_alloc_size = 0;
	ane_t6021_test_last_free_size = 0;
	ane_t6021_test_alloc_count = 0;
	ane_t6021_test_free_count = 0;
}

static void ane_t6021_bo_pool_dma_size_test(struct kunit *test)
{
	struct ane_t6021_drm *adrm = kunit_kzalloc(test, sizeof(*adrm), GFP_KERNEL);
	struct ane_rtclient *ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	struct ane_t6021 *fw = kunit_kzalloc(test, sizeof(*fw), GFP_KERNEL);
	struct ane_t6021_fd *fd = kunit_kzalloc(test, sizeof(*fd), GFP_KERNEL);
	struct drm_file *dfile = kunit_kzalloc(test, sizeof(*dfile), GFP_KERNEL);
	struct drm_ane_bo_init args = {};
	struct ane_t6021_bo *bo;
	s64 bytes_before;

	KUNIT_ASSERT_NOT_NULL(test, adrm);
	KUNIT_ASSERT_NOT_NULL(test, ane);
	KUNIT_ASSERT_NOT_NULL(test, fw);
	KUNIT_ASSERT_NOT_NULL(test, fd);
	KUNIT_ASSERT_NOT_NULL(test, dfile);

	ane_t6021_rtclient_test_save_globals(test);
	ane_t6021_test_last_alloc_size = 0;
	ane_t6021_test_last_free_size = 0;
	ane_t6021_test_alloc_count = 0;
	ane_t6021_test_free_count = 0;
	ane_t6021_test_bo_dma_alloc_hook = ane_t6021_test_bo_dma_alloc;
	ane_t6021_test_bo_dma_free_hook = ane_t6021_test_bo_dma_free;
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  ane_t6021_test_clear_bo_dma_hooks,
						  NULL),
			0);

	INIT_LIST_HEAD(&fd->bos);
	dfile->driver_priv = fd;
	adrm->ane = ane;
	ane->sleep_pm.state = ANE_T6021_PM_ACTIVE;
	atomic_set(&ane_t6021_quarantined, 0);
	bytes_before = atomic64_read(&ane_t6021_bo_total_bytes);

	/*
	 * Sub-page BO must allocate, alias-check, and free using PAGE_ALIGN
	 * so pool reuse across different sub-page sizes never mismatches
	 * dma_alloc_coherent / dma_free_coherent sizes.
	 */
	mutex_lock(&ane_t6021_fw_lock);
	args.size = 64;
	KUNIT_ASSERT_EQ(test, ane_t6021_bo_init_locked(&adrm->drm, &args, dfile), 0);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_alloc_count, 1U);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_last_alloc_size, (size_t)PAGE_SIZE);

	bo = list_first_entry(&fd->bos, struct ane_t6021_bo, node);
	ane_t6021_bo_publish(bo);
	ane_t6021_bo_drop(bo);

	/* Reuse pooled BO with a larger size in the same page bucket. */
	memset(&args, 0, sizeof(args));
	args.size = PAGE_SIZE;
	KUNIT_ASSERT_EQ(test, ane_t6021_bo_init_locked(&adrm->drm, &args, dfile), 0);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_alloc_count, 1U);

	bo = list_first_entry(&fd->bos, struct ane_t6021_bo, node);
	ane_t6021_bo_drop(bo);
	ane_t6021_bo_new_epoch();

	KUNIT_EXPECT_EQ(test, ane_t6021_test_free_count, 1U);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_last_free_size,
			ane_t6021_test_last_alloc_size);
	KUNIT_EXPECT_EQ(test, ane_t6021_test_last_free_size, (size_t)PAGE_SIZE);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ane_t6021_bo_total_bytes), bytes_before);

	/*
	 * Firmware alias overlapping the sub-page tail [dma + 1024, dma + 2048)
	 * must reject a 64-byte BO because the full PAGE_SIZE backing is mapped
	 * and reused by the pool.
	 */
	fw->fw_alias_extn = 1;
	fw->fw_alias_ext_iova[0] = 0x100400;
	fw->fw_alias_ext_len[0] = 0x400;
	ane->fw = fw;
	memset(&args, 0, sizeof(args));
	args.size = 64;
	KUNIT_EXPECT_EQ(test, ane_t6021_bo_init_locked(&adrm->drm, &args, dfile),
			-ERANGE);
	if (!list_empty(&fd->bos)) {
		bo = list_first_entry(&fd->bos, struct ane_t6021_bo, node);
		ane_t6021_bo_drop(bo);
	}
	KUNIT_EXPECT_EQ(test, atomic64_read(&ane_t6021_bo_total_bytes), bytes_before);
	mutex_unlock(&ane_t6021_fw_lock);
}

static void ane_t6021_remove_clears_active_and_sleep_restart_test(struct kunit *test)
{
	struct platform_device *pdev;
	struct ane_rtclient *ane;
	struct ane_rtclient_restart *rs;

	ane_t6021_rtclient_test_save_globals(test);

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_NOT_NULL(test, ane);

	INIT_DELAYED_WORK(&ane->poll_work, ane_t6021_test_noop_work);
	INIT_WORK(&ane->sleep_work, ane_t6021_test_noop_work);
	pdev->dev.driver = &ane_rtclient_driver.driver;
	platform_set_drvdata(pdev, ane);

	/* Non-held remove must clear ane_rtclient_active and free sleep_restart. */
	rs = kzalloc_obj(*rs);
	KUNIT_ASSERT_NOT_NULL(test, rs);
	rs->retired = kzalloc_obj(*rs->retired);
	if (!rs->retired) {
		kfree(rs);
		KUNIT_FAIL(test, "failed to allocate retired");
		return;
	}
	ane->held = false;
	ane->sleep_restart = rs;
	ane->sleep_deferred = true;
	ane->sleep_cycle = true;
	mutex_lock(&ane_rtclient_probe_guard_lock);
	ane_rtclient_active = ane;
	ane_rtclient_probe_failed_dirty = false;
	mutex_unlock(&ane_rtclient_probe_guard_lock);

	ane_rtclient_remove(pdev);

	KUNIT_EXPECT_NULL(test, ane_rtclient_active);
	KUNIT_EXPECT_FALSE(test, ane_rtclient_probe_failed_dirty);
	KUNIT_EXPECT_NULL(test, ane->sleep_restart);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(ane->sleep_deferred));

	/* Clean up leaked rs on unpatched negative-control runs. */
	if (ane->sleep_restart) {
		kfree(ane->sleep_restart->retired);
		kfree(ane->sleep_restart);
		ane->sleep_restart = NULL;
	}

	/* HELD remove must clear dangling ane_rtclient_active and latch dirty. */
	ane->held = true;
	mutex_lock(&ane_rtclient_probe_guard_lock);
	ane_rtclient_active = ane;
	ane_rtclient_probe_failed_dirty = false;
	mutex_unlock(&ane_rtclient_probe_guard_lock);

	ane_rtclient_remove(pdev);

	KUNIT_EXPECT_NULL(test, ane_rtclient_active);
	KUNIT_EXPECT_TRUE(test, ane_rtclient_probe_failed_dirty);
}

/* PROG_LOAD must read user memory before it takes ane_t6021_fw_lock: a fault
 * there can wait on user space. The quarantine check runs under the lock, so
 * a bad pointer reported in place of the quarantine was read before it.
 */
static void ane_t6021_prog_load_copies_before_lock_test(struct kunit *test)
{
	static const struct ane_t602x_soc soc = {};
	struct drm_ane_prog_load args = {
		.section_count = 1,
		.sections_ptr = (u64)TASK_SIZE_MAX,
	};
	struct ane_t6021_drm *adrm;
	struct ane_rtclient *ane;
	struct ane_t6021_fd *fd;
	struct drm_file *file;

	ane_t6021_rtclient_test_save_globals(test);
	adrm = kunit_kzalloc(test, sizeof(*adrm), GFP_KERNEL);
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	fd = kunit_kzalloc(test, sizeof(*fd), GFP_KERNEL);
	file = kunit_kzalloc(test, sizeof(*file), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, adrm);
	KUNIT_ASSERT_NOT_NULL(test, ane);
	KUNIT_ASSERT_NOT_NULL(test, fd);
	KUNIT_ASSERT_NOT_NULL(test, file);
	ane->soc = &soc;
	adrm->ane = ane;
	file->driver_priv = fd;

	atomic_set(&ane_t6021_quarantined, 1);
	KUNIT_EXPECT_EQ(test, ane_t6021_prog_load_ioctl(&adrm->drm, &args, file),
			-EFAULT);

	/* The generic binds are read before the lock as well. */
	args.generic_count = 1;
	args.generic_ptr = (u64)TASK_SIZE_MAX;
	KUNIT_EXPECT_EQ(test, ane_t6021_prog_load_ioctl(&adrm->drm, &args, file),
			-EFAULT);
}

/*
 * A section copy as large as all memory must be refused, as a BO of that size
 * is, and not send the system into an OOM kill.
 */
static void ane_t6021_sec_copy_headroom_test(struct kunit *test)
{
	u64 size = (u64)totalram_pages() << PAGE_SHIFT;
	struct ane_t6021_sec_copy *c;
	struct ane_rtclient *ane;
	s64 before;

	if (size > ANE_T6021_BO_MAX)
		kunit_skip(test, "no section can be as large as this memory");
	ane = kunit_kzalloc(test, sizeof(*ane), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ane);

	before = atomic64_read(&ane_t6021_bo_total_bytes);
	c = ane_t6021_sec_copy_alloc(ane, size);
	KUNIT_EXPECT_EQ(test, PTR_ERR_OR_ZERO(c), -ENOMEM);
	KUNIT_EXPECT_EQ(test, atomic64_read(&ane_t6021_bo_total_bytes), before);
}

static struct kunit_case ane_t6021_rtclient_test_cases[] = {
	KUNIT_CASE(ane_t6021_perf_mode_rereads_under_lock_test),
	KUNIT_CASE(ane_t6021_remove_serializes_perf_test),
	KUNIT_CASE(ane_t6021_remove_unmaps_nonheld_engine_test),
	KUNIT_CASE(ane_t6021_mmap_bounds_test),
	KUNIT_CASE(ane_t6021_bo_pool_dma_size_test),
	KUNIT_CASE(ane_t6021_remove_clears_active_and_sleep_restart_test),
	KUNIT_CASE(ane_t6021_prog_load_copies_before_lock_test),
	KUNIT_CASE(ane_t6021_sec_copy_headroom_test),
	{}
};

static struct kunit_suite ane_t6021_rtclient_test_suite = {
	.name = "ane-t6021-rtclient",
	.test_cases = ane_t6021_rtclient_test_cases,
};

kunit_test_suite(ane_t6021_rtclient_test_suite);
#endif
