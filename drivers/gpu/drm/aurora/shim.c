// SPDX-License-Identifier: GPL-2.0-only

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/devcoredump.h>
#include <linux/device.h>
#include <linux/dma-resv.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>
#include <linux/soc/apple/aura-hibernate.h>
#include <linux/soc/apple/display.h>
#include <linux/soc/apple/mailbox.h>
#include <linux/soc/apple/rtkit.h>

#ifdef CONFIG_ARM64
#include <asm/arch_timer.h>
#endif

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
#include <kunit/device.h>
#include <kunit/test.h>
#endif

#include "shim_internal.h"

bool aurora_shim_cond_resched_or_fatal(void)
{
	cond_resched();
	return fatal_signal_pending(current);
}

#if IS_ENABLED(CONFIG_APPLE_MAILBOX)
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx)
{
	struct apple_mbox *mb = apple_mbox_get(dev, idx);

	return IS_ERR(mb) ? NULL : mb;
}

int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx)
{
	struct apple_mbox *mb = apple_mbox_get(dev, idx);

	if (IS_ERR(mb))
		return PTR_ERR(mb);
	return apple_mbox_ascwrap_v6_require_safe_cpu_lifecycle(mb);
}

int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox)
{
	return mbox ? apple_mbox_ascwrap_v6_start_cpu(mbox) : 0;
}

bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox)
{
	return mbox && apple_mbox_ascwrap_v6_stop_cpu(mbox) == 0;
}

/* The boot that resumed the image left the ASC CPU halted: drop the started mark, no MMIO. */
void aurora_shim_mbox_forget_cpu(struct apple_mbox *mbox)
{
	if (mbox)
		apple_mbox_ascwrap_v6_cpu_stopped(mbox);
}
#else
struct apple_mbox *aurora_shim_mbox_get(struct device *dev, int idx) { return NULL; }
int aurora_shim_mbox_check_lifecycle(struct device *dev, int idx) { return -ENODEV; }
int aurora_shim_mbox_start_cpu(struct apple_mbox *mbox) { return 0; }
bool aurora_shim_mbox_stop_cpu(struct apple_mbox *mbox) { return false; }
void aurora_shim_mbox_forget_cpu(struct apple_mbox *mbox) {}
#endif

int aurora_shim_rtkit_reinit_cold(struct apple_rtkit *rtk)
{
	if (!rtk)
		return -ENODEV;
	return apple_rtkit_reinit_cold_retaining_buffers(rtk);
}

int aurora_shim_hib_reprobe(struct device *dev)
{
	if (!IS_ENABLED(CONFIG_APPLE_AURA_HIBERNATE))
		return -EOPNOTSUPP;
	return aura_hibernate_reprobe_after_thaw(dev);
}

int aurora_shim_psd_set(struct device *dev, const char *name, u32 target)
{
	struct resource *res;
	void __iomem *base;
	int i, ret = -ETIMEDOUT;

	if (!dev || !name)
		return -EINVAL;
	res = platform_get_resource_byname(to_platform_device(dev),
					   IORESOURCE_MEM, name);
	if (!res || resource_size(res) < 0xc0)
		return -ENODEV;

	base = (res->flags & IORESOURCE_MEM_NONPOSTED) ?
		ioremap_np(res->start, resource_size(res)) :
		ioremap(res->start, resource_size(res));
	if (!base)
		return -ENOMEM;

	if ((readl(base + 0x80) & 7) == target) {
		ret = 0;
		goto out;
	}

	writel(target, base + 0x90);
	/* Reading +0x80 clears +0xbc ack; poll ack first, then sample state. */
	for (i = 0; i < 1000; i++) {
		if ((readl(base + 0xbc) & BIT(0)) || i >= 5) {
			if ((readl(base + 0x80) & 7) == target) {
				ret = 0;
				break;
			}
		}
		usleep_range(1000, 1200);
	}
	if (ret)
		dev_err(dev, "Aurora GPU: PSD %s -> %u timed out\n",
			name, target);
out:
	iounmap(base);
	return ret;
}

#if IS_ENABLED(CONFIG_APPLE_RTKIT)
struct aurora_boot_log_ctx {
	struct apple_rtkit *rtk;
	u64 log_msg;
	const atomic_t *shmem_ready;
	const atomic_t *crashed;
	int result;
};

static void aurora_boot_log_cb(void *data)
{
	struct aurora_boot_log_ctx *ctx = data;
	unsigned long deadline = jiffies + msecs_to_jiffies(1000);

	while (!atomic_read(ctx->shmem_ready)) {
		if (atomic_read(ctx->crashed)) {
			ctx->result = -EIO;
			return;
		}
		if (time_after(jiffies, deadline)) {
			ctx->result = -ETIMEDOUT;
			return;
		}
		usleep_range(500, 1000);
	}
	ctx->result = apple_rtkit_send_message(ctx->rtk, 1, ctx->log_msg,
					       NULL, false);
}
#endif

int aurora_shim_rtkit_boot_with_log(struct apple_rtkit *rtk, u64 log_msg,
				    const atomic_t *shmem_ready,
				    const atomic_t *crashed)
{
#if IS_ENABLED(CONFIG_APPLE_RTKIT)
	struct aurora_boot_log_ctx ctx = {
		.rtk = rtk,
		.log_msg = log_msg,
		.shmem_ready = shmem_ready,
		.crashed = crashed,
	};
	int ret = apple_rtkit_boot_with(rtk, aurora_boot_log_cb, &ctx);

	return ret ? ret : ctx.result;
#else
	(void)rtk;
	(void)log_msg;
	(void)shmem_ready;
	(void)crashed;
	return 0;
#endif
}

u64 aurora_shim_timer_freq(void)
{
#ifdef CONFIG_ARM64
	u64 f = arch_timer_get_cntfrq();

	return f ? f : 24000000ULL;
#else
	return 24000000ULL;
#endif
}

u64 aurora_shim_timer_counter(void)
{
#ifdef CONFIG_ARM64
	return __arch_counter_get_cntpct();
#else
	return ktime_get_raw_ns();
#endif
}

u64 aurora_shim_coarse_now_ns(void)
{
	return ktime_get_coarse_ns();
}

/* As in the G16 backend, only a native display handed over this boot
 * must be published before we power the GPU. Otherwise keep the boot fb.
 */
int aurora_shim_display_prepare(struct device *dev, const char *compat)
{
#if IS_ENABLED(CONFIG_DRM_APPLE)
	struct device_node *np = of_find_compatible_node(NULL, NULL, compat);
	int ret = 0;

	if (np && of_device_is_available(np))
		ret = apple_drm_link_device(dev, np);
	of_node_put(np);
	return ret;
#else
	return 0;
#endif
}

bool aurora_shim_module_try_get(void)
{
	return try_module_get(THIS_MODULE);
}

int aurora_shim_rtkit_set_rx_util_min(struct apple_rtkit *rtk, int util_min)
{
	if (!rtk)
		return -ENODEV;
	return apple_rtkit_set_rx_util_min(rtk, util_min);
}

/*
 * Publish a firmware crash log as a device coredump. RTKit frees its copy of
 * the log when the crashed callback returns, so the coredump gets its own.
 * devcoredump holds one coredump per device: while the first is held, the log
 * of a second coprocessor is dropped.
 */
void aurora_shim_save_crash_log(struct device *dev, const void *log,
				size_t size)
{
	void *copy;

	if (!dev || !log || !size)
		return;
	copy = vmalloc(size);
	if (!copy)
		return;
	memcpy(copy, log, size);
	dev_coredumpv(dev, copy, size, GFP_KERNEL);
}

#if IS_ENABLED(CONFIG_DRM_AURORA_KUNIT_TEST)
static void aurora_crash_log_save_test(struct kunit *test)
{
	static const u8 log[] = { 'E', 'H', 'L', 'C', 0, 0xa5, 0x5a, 0xff };
	const struct bin_attribute *data;
	struct kernfs_node *link;
	struct device *dev, *dump;
	u8 src[sizeof(log)], out[sizeof(log)] = {};

	if (!IS_ENABLED(CONFIG_DEV_COREDUMP))
		kunit_skip(test, "needs CONFIG_DEV_COREDUMP");
	dev = kunit_device_register(test, "aurora-crash-log");
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, dev);

	/* RTKit passes no log when it could not map or read the buffer. */
	aurora_shim_save_crash_log(dev, NULL, 0);
	aurora_shim_save_crash_log(dev, log, 0);
	aurora_shim_save_crash_log(NULL, log, sizeof(log));
	KUNIT_ASSERT_NULL(test, sysfs_get_dirent(dev->kobj.sd, "devcoredump"));

	/* The coredump outlives the caller's buffer. */
	memcpy(src, log, sizeof(log));
	aurora_shim_save_crash_log(dev, src, sizeof(src));
	memset(src, 0, sizeof(src));

	link = sysfs_get_dirent(dev->kobj.sd, "devcoredump");
	KUNIT_ASSERT_NOT_NULL(test, link);
	dump = kobj_to_dev(link->symlink.target_kn->priv);
	data = dump->class->dev_groups[0]->bin_attrs[0];
	KUNIT_EXPECT_EQ(test, data->read(NULL, &dump->kobj, data, out, 0,
					 sizeof(out)), sizeof(log));
	KUNIT_EXPECT_MEMEQ(test, out, log, sizeof(log));
	sysfs_put(link);
	dev_coredump_put(dev);
}

static struct kunit_case aurora_crash_log_cases[] = {
	KUNIT_CASE(aurora_crash_log_save_test),
	{}
};

static struct kunit_suite aurora_crash_log_suite = {
	.name = "aurora_crash_log",
	.test_cases = aurora_crash_log_cases,
};

kunit_test_suite(aurora_crash_log_suite);
#endif

void aurora_shim_warn_render_target(struct device *dev, int err, u32 width,
				    u32 height, u32 layers, u32 samples,
				    u32 utile_w, u32 utile_h, u64 tilemap,
				    u64 record, u64 tpc, u64 need, u64 avail)
{
	dev_warn_ratelimited(dev,
			     "KICK %pe: render target %ux%u layers=%u samples=%u utile=%ux%u tilemap=%#llx record=%#llx tpc=%#llx need=%#llx avail=%#llx [%s:%d]\n",
			     ERR_PTR(err), width, height, layers, samples,
			     utile_w, utile_h, tilemap, record, tpc, need, avail,
			     current->comm, task_pid_nr(current));
}

struct aurora_stage_a_sysfs {
	struct device_attribute attr;
	void *ctx;
	aurora_stage_a_show_fn show;
	aurora_stage_a_store_fn store;
};

static ssize_t aurora_stage_a_attr_show(struct device *dev,
					struct device_attribute *attr, char *buf)
{
	struct aurora_stage_a_sysfs *s =
		container_of(attr, struct aurora_stage_a_sysfs, attr);

	return s->show(s->ctx, buf, PAGE_SIZE);
}

static ssize_t aurora_stage_a_attr_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct aurora_stage_a_sysfs *s =
		container_of(attr, struct aurora_stage_a_sysfs, attr);
	int ret = s->store(s->ctx, buf, count);

	return ret < 0 ? ret : count;
}

static void aurora_stage_a_sysfs_remove(struct device *dev, void *data)
{
	struct aurora_stage_a_sysfs *s = data;

	device_remove_file(dev, &s->attr);
}

void aurora_shim_stage_a_sysfs_unregister(struct device *dev)
{
	/* Optional sysfs files borrow firmware-owned state. Drain readers before shutdown. */
	while (!devres_release(dev, aurora_stage_a_sysfs_remove, NULL, NULL))
		;
}

static int classic_vertex_clustering = -1;

static int classic_vertex_clustering_set(const char *val,
					 const struct kernel_param *kp)
{
	int v;
	int ret = kstrtoint(val, 0, &v);

	if (ret)
		return ret;
	if (v < -1 || v > 3)
		return -EINVAL;
	WRITE_ONCE(classic_vertex_clustering, v);
	return 0;
}

static const struct kernel_param_ops classic_vertex_clustering_ops = {
	.set = classic_vertex_clustering_set,
	.get = param_get_int,
};

module_param_cb(classic_vertex_clustering, &classic_vertex_clustering_ops,
		&classic_vertex_clustering, 0644);
MODULE_PARM_DESC(classic_vertex_clustering,
		 "Classic G15S/G15C multi-cluster vertex tiling (-1=per-GPU default, 0=off, 1=32x32 1x, 2=all 1x utiles [experimental], 3=all single-layer [experimental])");

int aurora_shim_classic_vertex_clustering(void)
{
	return READ_ONCE(classic_vertex_clustering);
}

static int aurora_sysfs_register(struct device *dev, const char *name,
				 void *ctx, aurora_stage_a_show_fn show,
				 aurora_stage_a_store_fn store)
{
	struct aurora_stage_a_sysfs *s;
	int ret;

	if (!dev || !name || !ctx || !show)
		return -EINVAL;
	s = devres_alloc(aurora_stage_a_sysfs_remove, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->ctx = ctx;
	s->show = show;
	s->store = store;
	sysfs_attr_init(&s->attr.attr);
	s->attr.attr.name = name;
	s->attr.attr.mode = store ? 0600 : 0444;
	s->attr.show = aurora_stage_a_attr_show;
	s->attr.store = store ? aurora_stage_a_attr_store : NULL;
	ret = device_create_file(dev, &s->attr);
	if (ret) {
		devres_free(s);
		return ret;
	}
	devres_add(dev, s);
	return 0;
}

int aurora_shim_stage_a_sysfs_register(struct device *dev, void *ctx,
				       aurora_stage_a_show_fn show,
				       aurora_stage_a_store_fn store)
{
	return store ? aurora_sysfs_register(dev, "stage_a_restart", ctx, show,
					     store) : -EINVAL;
}

int aurora_shim_memory_sysfs_register(struct device *dev, void *ctx,
				      aurora_stage_a_show_fn show)
{
	return aurora_sysfs_register(dev, "gpu_memory", ctx, show, NULL);
}

int aurora_shim_stats_sysfs_register(struct device *dev, void *ctx,
				     aurora_stage_a_show_fn show)
{
	return aurora_sysfs_register(dev, "agx_stats", ctx, show, NULL);
}

bool aurora_shim_dma_resv_trylock(struct dma_resv *resv)
{
	return dma_resv_trylock(resv);
}
