// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * ane_t6021_rtclient_drm.c — T6021 (H14 / M2) ANE DRM accel interface,
 * coherent BO allocation/reuse pool, program section copies, LOAD/CREATE/CALL
 * lifecycle, and firmware perf-mode / debugfs controls.
 */

#include <crypto/sha2.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/scatterlist.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <drm/ane_accel.h>
#include <drm/drm_accel.h>
#include <drm/drm_debugfs.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>

#include "ane_fw_ids.h"
#include "ane_mem.h"
#include "ane_t6021_rtclient.h"

/* Per-file handle counter and every per-fd list against same-fd concurrent
 * ioctls. A BO whose IOVA reached the firmware (fw_ref) never goes back to
 * the kernel: an io BO is parked for reuse (see ane_t6021_bo_release). Every
 * other BO frees at its last reference. Program sections are not BOs: a
 * program owns a kernel copy of them (struct ane_t6021_sec_copy).
 *
 * Per-BO cap: matvec weights emitted by the H14 compiler are bounded by
 * `reduction * columns * 2`, which reaches 20 MiB at (K,N)=(2048,5120).
 * The same cap serves an attention constant at (K,N)=(4096,4096), 32 MiB,
 * and any H14 softmax/reduction with an 8 MiB table. Total BO bytes
 * across all fds are capped separately (bo_total_max_mb) by an atomic
 * counter, enforced at alloc and released when the memory is really
 * freed. The section copies of the programs count against the same cap:
 * they stay until the firmware dropped the program, and one large model's
 * programs alone can hold gigabytes.
 * A cap of 0 refuses every BO_INIT with -ENOSPC; there is no unlimited
 * value. Every BO also needs IOVA below 4 GiB (32-bit DMA mask), so
 * allocations fail with -ENOMEM near that bound whatever the cap.
 * The 16 KiB alignment check is unchanged: every DMA site assumes it.
 */

static DEFINE_MUTEX(ane_t6021_bo_lock);
static u32 ane_t6021_next_handle = 1;
ANE_T6021_KUNIT_VISIBLE atomic64_t ane_t6021_bo_total_bytes = ATOMIC64_INIT(0);

unsigned int ane_t6021_bo_total_max_mb = 12288;
module_param_named(bo_total_max_mb, ane_t6021_bo_total_max_mb, uint, 0444);
MODULE_PARM_DESC(bo_total_max_mb,
		 "Cap on the BO bytes held at one time, in MiB (default 12288)");

static int ane_t6021_bo_total_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%lld\n",
			  (long long)atomic64_read(&ane_t6021_bo_total_bytes));
}

static int ane_t6021_bo_total_set(const char *val,
				  const struct kernel_param *kp)
{
	return -EPERM;
}

static const struct kernel_param_ops ane_t6021_bo_total_ops = {
	.set = ane_t6021_bo_total_set,
	.get = ane_t6021_bo_total_get,
};
module_param_cb(bo_total_bytes, &ane_t6021_bo_total_ops, NULL, 0444);
MODULE_PARM_DESC(bo_total_bytes,
		 "Read only: the BO bytes counted against bo_total_max_mb now");

/* Parked io BOs: their last user is gone, the IOVA stays mapped and the
 * bytes stay counted. BO_INIT of the same page-aligned size takes one,
 * so held memory stays at the peak of concurrent io BOs instead of
 * growing with every process until the BO cap refuses BO_INIT.
 */
static LIST_HEAD(ane_t6021_bo_pool);
static LIST_HEAD(ane_t6021_bo_held);
u64 ane_t6021_bo_epoch = 1;
static DEFINE_SPINLOCK(ane_t6021_bo_pool_lock);

/* Final put: the last handle or mapping is gone. The firmware must never
 * see a freed IOVA, so a current-generation fw_ref BO is retained: an io BO
 * goes to the pool, unless a quarantined firmware may still write it. Every
 * other BO frees here, so the BO cap bounds only the memory the firmware
 * may touch.
 */
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
void *(*ane_t6021_test_bo_dma_alloc_hook)(struct device *dev,
						 size_t size,
						 dma_addr_t *dma, gfp_t gfp);
void (*ane_t6021_test_bo_dma_free_hook)(struct device *dev, size_t size,
					       void *cpu, dma_addr_t dma);
#endif

static void *ane_t6021_bo_dma_alloc(struct device *dev, size_t size,
				    dma_addr_t *dma, gfp_t gfp)
{
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
	if (ane_t6021_test_bo_dma_alloc_hook)
		return ane_t6021_test_bo_dma_alloc_hook(dev, size, dma, gfp);
#endif
	return dma_alloc_coherent(dev, size, dma, gfp);
}

static void ane_t6021_bo_dma_free(struct device *dev, size_t size, void *cpu,
				  dma_addr_t dma)
{
#if IS_BUILTIN(CONFIG_KUNIT) && IS_BUILTIN(CONFIG_DRM_ACCEL_ANE_KUNIT_TEST) && \
	!defined(MODULE)
	if (ane_t6021_test_bo_dma_free_hook) {
		ane_t6021_test_bo_dma_free_hook(dev, size, cpu, dma);
		return;
	}
#endif
	dma_free_coherent(dev, size, cpu, dma);
}

static void ane_t6021_bo_destroy(struct ane_t6021_bo *bo)
{
	size_t alloc_size = bo->alloc_size ?: PAGE_ALIGN(bo->size);

	atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
	ane_t6021_bo_dma_free(bo->dev, alloc_size, bo->cpu, bo->dma);
	kfree(bo);
}

static void ane_t6021_bo_release(struct kref *ref)
{
	struct ane_t6021_bo *bo = container_of(ref, struct ane_t6021_bo,
					       refcount);
	bool release;

	spin_lock(&ane_t6021_bo_pool_lock);
	release = !bo->fw_ref || bo->fw_epoch != ane_t6021_bo_epoch;
	if (!release) {
		if (atomic_read(&ane_t6021_quarantined))
			list_add_tail(&bo->node, &ane_t6021_bo_held);
		else
			list_add_tail(&bo->node, &ane_t6021_bo_pool);
	}
	spin_unlock(&ane_t6021_bo_pool_lock);
	if (release)
		ane_t6021_bo_destroy(bo);
}

/* After verified restart, closed BOs are reclaimable and live old BOs
 * become ordinary client-owned memory until published to firmware again.
 */
void ane_t6021_bo_new_epoch(void)
{
	struct ane_t6021_bo *bo, *next;
	LIST_HEAD(reap);

	spin_lock(&ane_t6021_bo_pool_lock);
	ane_t6021_bo_epoch++;
	list_splice_init(&ane_t6021_bo_pool, &reap);
	list_splice_init(&ane_t6021_bo_held, &reap);
	spin_unlock(&ane_t6021_bo_pool_lock);
	list_for_each_entry_safe(bo, next, &reap, node) {
		list_del(&bo->node);
		ane_t6021_bo_destroy(bo);
	}
}

/* bo_lock and a live handle protect the BO while its IOVA is published. */
ANE_T6021_KUNIT_VISIBLE void ane_t6021_bo_publish(struct ane_t6021_bo *bo)
{
	bo->fw_epoch = ane_t6021_bo_epoch;
	bo->fw_ref = true;
}

/* A parked io BO of SIZE's page-aligned size, or NULL. */
static struct ane_t6021_bo *ane_t6021_bo_pool_take(size_t size)
{
	size_t alloc_size = PAGE_ALIGN(size);
	struct ane_t6021_bo *bo;

	if (atomic_read(&ane_t6021_quarantined))
		return NULL;
	spin_lock(&ane_t6021_bo_pool_lock);
	list_for_each_entry(bo, &ane_t6021_bo_pool, node) {
		if ((bo->alloc_size ?: PAGE_ALIGN(bo->size)) == alloc_size) {
			list_del(&bo->node);
			spin_unlock(&ane_t6021_bo_pool_lock);
			return bo;
		}
	}
	spin_unlock(&ane_t6021_bo_pool_lock);
	return NULL;
}

/* A user mapping holds its BO's memory until it is torn down: open
 * (fork, mremap split) takes a reference, close drops it. A BO the
 * user freed while mapped stays allocated until the last mapping
 * goes away.
 */
static void ane_t6021_vm_open(struct vm_area_struct *vma)
{
	kref_get(&((struct ane_t6021_bo *)vma->vm_private_data)->refcount);
}

static void ane_t6021_vm_close(struct vm_area_struct *vma)
{
	kref_put(&((struct ane_t6021_bo *)vma->vm_private_data)->refcount,
		 ane_t6021_bo_release);
}

static const struct vm_operations_struct ane_t6021_vm_ops = {
	.open = ane_t6021_vm_open,
	.close = ane_t6021_vm_close,
};

/* ---- LOAD / CREATE / CALL wrappers ---- */

/* Two loads of byte-identical sections share one program and one process.
 * The key is SHA-256 over every section's id, size and bytes, taken over the
 * program's own kernel copy of the sections that the firmware reads and no
 * client can map or change, so a client can only reach a program whose bytes
 * it also supplied. Every file holds a reference on each program it loaded.
 * The last close unloads a program, at most ANE_T6021_FW_RESIDENT_MAX
 * programs are resident, and a program a file still holds loads again on
 * its next use after it was unloaded for room or a restart
 * (ane_t6021_lifetime.h). Protected by ane_t6021_fw_lock.
 */
struct ane_t6021_progtab ane_t6021_progtab;
static struct ane_fw_ids ane_t6021_ids;

static_assert(sizeof(ane_t6021_progtab.progs[0].digest) == SHA256_DIGEST_SIZE);

static struct ane_t6021_prog *ane_t6021_prog_find(const u8 *digest)
{
	return ane_t6021_progtab_find(&ane_t6021_progtab, digest);
}

static struct ane_t6021_prog *ane_t6021_prog_by_id(u32 prog_id)
{
	return ane_t6021_progtab_by_id(&ane_t6021_progtab, prog_id);
}

/* The LIVE program PROG_ID if this file holds a reference on it. */
static struct ane_t6021_prog *ane_t6021_prog_owned(struct ane_t6021_fd *fd,
						   u32 prog_id, int *err)
{
	struct ane_t6021_prog *p;

	if (!fd || !ane_t6021_fdprogs_has(&fd->progs, prog_id)) {
		*err = -ENOENT;
		return NULL;
	}
	p = ane_t6021_prog_by_id(prog_id);
	/* A program a restart or eviction took out of the firmware stays known
	 * while a file holds it. One that is gone failed in a way that left
	 * the firmware uncertain: load it again.
	 */
	*err = p ? 0 : -ESTALE;
	return p;
}

static int ane_t6021_unload_cmd(void *ctx, u16 opcode, u32 fw_prog, u32 fw_proc)
{
	struct ane_rtclient *ane = ctx;
	struct ane_legacy_buffer *command = ane->cmd_buf;
	size_t length = opcode == ANE_T6021_CMD_TERMINATE_PROCESS ? 0x10 : 0x0c;
	int ret;

	if (ane_t6021_pm_submit_error(ane->sleep_pm.state))
		return -EHOSTDOWN;
	if (!command || atomic_read(&ane_t6021_quarantined))
		return -ENODEV;
	memset(command->cpu, 0, SZ_16K);
	*(__le32 *)((u8 *)command->cpu + 0x08) = cpu_to_le32(fw_prog);
	if (opcode == ANE_T6021_CMD_TERMINATE_PROCESS)
		*(__le32 *)((u8 *)command->cpu + 0x0c) = cpu_to_le32(fw_proc);
	/* A failed command has already quarantined and tried a restart. */
	ret = ane_rtclient_command(ane, command, length, opcode, 1, 3000);
	if (ret)
		return ret;
	/* Terminating a process frees its spill buffers; their FREE requests
	 * can land after the acknowledgment and must be answered before the
	 * next command or the firmware stays locked.
	 */
	ret = ane_rtclient_malloc_settle(ane, 10);
	if (ret) {
		atomic_set(&ane_t6021_quarantined, 1);
		if (!ane->recovering)
			ane_rtclient_recover(ane);
	}
	return ret;
}

/* Firmware side of an unload. Zero only when both commands were acked. */
static int ane_t6021_prog_unload_op(void *ctx, struct ane_t6021_prog *p)
{
	struct ane_rtclient *ane = ctx;
	int ret;

	if (!ane)
		return -ENODEV;
	ret = ane_t6021_prog_unload_cmds(p, ane_t6021_unload_cmd, ane);
	dev_dbg(ane->dev, "unload program %u (fw %u/%d): %d (fw allocations live %u, %zu bytes)\n",
		p->prog_id, p->fw_prog_id, (int)p->fw_proc_id, ret,
		ane->legacy_live, ane->legacy_bytes);
	return ret;
}

/* A program's kernel copy of one section: kernel pages mapped for the same
 * device as the BOs, never mapped to userspace and not written after
 * PROG_LOAD filled it. The pages are mapped DMA_TO_DEVICE, which the DMA
 * API maps read-only in the IOMMU: the engine, which runs every client's
 * jobs in the same DART domain, can read the copy but not change it after
 * it was checked. Counted against bo_total_max_mb like a BO.
 */
struct ane_t6021_sec_copy {
	struct device *dev;
	struct page **pages;
	unsigned int npages;
	struct sg_table sgt;
	void *cpu;
	dma_addr_t dma;
	size_t size;			/* allocated bytes, page aligned */
};

static void ane_t6021_sec_copy_put_pages(struct ane_t6021_sec_copy *c)
{
	unsigned int i;

	for (i = 0; i < c->npages; i++)
		if (c->pages[i])
			__free_page(c->pages[i]);
	kvfree(c->pages);
}

/* The mapping must be one IOVA range: a LOAD record names iova + size. */
static bool ane_t6021_sec_copy_contiguous(const struct ane_t6021_sec_copy *c)
{
	struct scatterlist *sg;
	dma_addr_t next = c->dma;
	unsigned int i;

	for_each_sgtable_dma_sg(&c->sgt, sg, i) {
		if (sg_dma_address(sg) != next)
			return false;
		next += sg_dma_len(sg);
	}
	return next - c->dma == c->size;
}

ANE_T6021_KUNIT_VISIBLE struct ane_t6021_sec_copy *
ane_t6021_sec_copy_alloc(struct ane_rtclient *ane, u64 size)
{
	struct ane_t6021_sec_copy *c;
	size_t alloc;
	unsigned int i;
	int ret = -ENOMEM;

	/* No BO holds more, so a larger section is refused anyway. */
	if (size > ANE_T6021_BO_MAX)
		return ERR_PTR(-EINVAL);
	alloc = PAGE_ALIGN(max_t(size_t, size, 1));
	if (atomic64_add_return(alloc, &ane_t6021_bo_total_bytes) >
	    (s64)ane_t6021_bo_total_max_mb << 20) {
		atomic64_sub(alloc, &ane_t6021_bo_total_bytes);
		return ERR_PTR(-ENOSPC);
	}
	/* As for a BO: one BO can back every section, so this is new memory. */
	if (!ane_mem_has_headroom(alloc))
		goto err_account;
	c = kzalloc_obj(*c);
	if (!c)
		goto err_account;
	c->dev = ane->dev;
	c->size = alloc;
	c->npages = alloc >> PAGE_SHIFT;
	c->pages = kvcalloc(c->npages, sizeof(*c->pages), GFP_KERNEL);
	if (!c->pages)
		goto err_free;
	/* Zeroed: the device reads the tail past the section too. */
	for (i = 0; i < c->npages; i++) {
		c->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO |
					 __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
		if (!c->pages[i])
			goto err_pages;
	}
	if (sg_alloc_table_from_pages(&c->sgt, c->pages, c->npages, 0, alloc,
				      GFP_KERNEL))
		goto err_pages;
	if (dma_map_sgtable(c->dev, &c->sgt, DMA_TO_DEVICE, 0))
		goto err_sgt;
	c->dma = sg_dma_address(c->sgt.sgl);
	/* The same IOVA rules as a BO (see ane_t6021_bo_init_locked()). */
	if (!ane_t6021_sec_copy_contiguous(c) || !IS_ALIGNED(c->dma, SZ_16K) ||
	    (ane->fw && !ane_t6021_fw_alias_iova_ok(ane->fw, c->dma, alloc))) {
		ret = -ERANGE;
		goto err_unmap;
	}
	c->cpu = vmap(c->pages, c->npages, VM_MAP, PAGE_KERNEL);
	if (!c->cpu)
		goto err_unmap;
	return c;

err_unmap:
	dma_unmap_sgtable(c->dev, &c->sgt, DMA_TO_DEVICE, 0);
err_sgt:
	sg_free_table(&c->sgt);
err_pages:
	ane_t6021_sec_copy_put_pages(c);
err_free:
	kfree(c);
err_account:
	atomic64_sub(alloc, &ane_t6021_bo_total_bytes);
	return ERR_PTR(ret);
}

/* Hand what the CPU wrote to the copy over to the device. */
static void ane_t6021_sec_copy_sync(struct ane_t6021_sec_copy *c)
{
	dma_sync_sgtable_for_device(c->dev, &c->sgt, DMA_TO_DEVICE);
}

static void ane_t6021_sec_copy_free(struct ane_t6021_sec_copy *c)
{
	vunmap(c->cpu);
	dma_unmap_sgtable(c->dev, &c->sgt, DMA_TO_DEVICE, 0);
	sg_free_table(&c->sgt);
	ane_t6021_sec_copy_put_pages(c);
	atomic64_sub(c->size, &ane_t6021_bo_total_bytes);
	kfree(c);
}

/* The firmware no longer reads the sections: free the program's copies. */
static void ane_t6021_prog_release_op(void *ctx, struct ane_t6021_prog *p)
{
	unsigned int i;

	for (i = 0; i < ANE_T6021_PROG_SECS; i++) {
		if (!p->sec[i])
			continue;
		ane_t6021_sec_copy_free(p->sec[i]);
		p->sec[i] = NULL;
	}
}

/*
 * LOAD_PROGRAM (0x200) from the program's own section records: one 0x30-byte
 * record per section at its identity slot (slot = id - 1; tdprop id 7 lands
 * at slot 6 and slot 5 stays empty when id 6 is absent). flags bit0 = 1, id
 * at +0x04, iova at +0x18, size at +0x20. The firmware writes the program ID
 * back at +0x1b8. Used for the first load and for every reload after an
 * eviction or a restart; every record names the program's kernel copy of
 * the section, which lives until the firmware dropped the program for good.
 */
static int ane_rtclient_send_load(struct ane_rtclient *ane,
				  struct ane_t6021_prog *p)
{
	struct ane_legacy_buffer *command = ane->cmd_buf;
	u8 *cmd;
	u32 fw_prog;
	int ret;

	if (!command || atomic_read(&ane_t6021_quarantined))
		return -ENODEV;
	cmd = command->cpu;
	memset(cmd, 0, SZ_16K);
	ane_t6021_load_records(cmd, p);
	*(__le32 *)(cmd + 0x1b8) = cpu_to_le32(U32_MAX);
	/* The LOAD command is 0x1C0 bytes: the nine 0x30 records end at
	 * 0x1b8, ProgramId at +0x1b8, 8 bytes of zero tail.
	 */
	BUILD_BUG_ON(sizeof(struct ane_csne_cmd_load_program) != 0x1b8);
	ret = ane_rtclient_command(ane, command, 0x1c0, CSNE_CMD_LOAD_PROGRAM,
				   1, 5000);
	if (ret)
		return ret;
	fw_prog = le32_to_cpu(*(__le32 *)(cmd + 0x1b8));
	/* A LOAD acked without an id leaves the program HELD. */
	if (fw_prog == U32_MAX)
		return -EPROTO;
	p->fw_prog_id = fw_prog;
	return 0;
}

static int ane_t6021_prog_load_op(void *ctx, struct ane_t6021_prog *p)
{
	struct ane_rtclient *ane = ctx;
	int ret = ane_rtclient_send_load(ane, p);

	dev_dbg(ane->dev, "reload program %u: %d (fw %u)\n", p->prog_id, ret,
		p->fw_prog_id);
	return ret;
}

/* CREATE_PROCESS (0x202): programId at +8, the firmware writes the
 * process ID back at +0xc.
 */
static int ane_t6021_prog_create_op(void *ctx, struct ane_t6021_prog *p)
{
	struct ane_rtclient *ane = ctx;
	struct ane_legacy_buffer *command = ane->cmd_buf;
	u8 *cmd;
	u32 fw_proc;
	int ret;

	if (!command || atomic_read(&ane_t6021_quarantined))
		return -ENODEV;
	cmd = command->cpu;
	memset(cmd, 0, SZ_16K);
	*(__le32 *)(cmd + 0x08) = cpu_to_le32(p->fw_prog_id);
	*(__le32 *)(cmd + 0x0c) = cpu_to_le32(U32_MAX);
	ret = ane_rtclient_command(ane, command, 0x10, CSNE_CMD_CREATE_PROCESS,
				   1, 3000);
	if (ret)
		return ret;
	fw_proc = le32_to_cpu(*(__le32 *)(cmd + 0x0c));
	if (fw_proc == U32_MAX)
		return -EPROTO;
	p->fw_proc_id = fw_proc;
	return 0;
}

static int ane_t6021_prog_restart_op(void *ctx)
{
	return ane_rtclient_restart(ctx);
}

const struct ane_t6021_progtab_ops ane_t6021_progtab_ops = {
	.unload = ane_t6021_prog_unload_op,
	.release = ane_t6021_prog_release_op,
	.load = ane_t6021_prog_load_op,
	.create = ane_t6021_prog_create_op,
	.restart = ane_t6021_prog_restart_op,
};

/* The BO of this file that holds section @sec, or NULL. Under bo_lock. */
static struct ane_t6021_bo *
ane_t6021_sec_bo_locked(struct ane_t6021_fd *fd,
			const struct drm_ane_section *sec)
{
	struct ane_t6021_bo *b;

	lockdep_assert_held(&ane_t6021_bo_lock);
	list_for_each_entry(b, &fd->bos, node) {
		if (b->handle != sec->bo_handle)
			continue;
		if (sec->size > b->size || sec->offset > b->size - sec->size)
			return NULL;
		return b;
	}
	return NULL;
}

/* Copy PROG_LOAD's section table out of user memory and check it, and check
 * the generic binds, which are accepted for ABI compatibility and unused.
 * Called without ane_t6021_fw_lock: a fault on user memory can wait for as
 * long as the file system behind it likes (FUSE), and every other client's
 * ioctls and close would wait with it. Returns the table, to be freed by the
 * caller, or an ERR_PTR.
 */
static struct drm_ane_section *
ane_t6021_prog_load_copy(struct ane_rtclient *ane,
			 const struct drm_ane_prog_load *user)
{
	struct drm_ane_section *sections;
	struct drm_ane_generic_bind *binds;
	int i, j;

	BUILD_BUG_ON(DRM_ANE_MAX_SECTIONS != ANE_T6021_LOAD_SEC_COUNT);
	/* H16 requires the original HWX, not caller-asserted section identity. */
	if (ane->soc->platform)
		return ERR_PTR(-EOPNOTSUPP);
	if (user->pad || user->section_count < 1 ||
	    user->section_count > ANE_T6021_LOAD_SEC_COUNT ||
	    user->generic_count > DRM_ANE_MAX_BINDS)
		return ERR_PTR(-EINVAL);

	if (user->generic_count) {
		binds = memdup_array_user(u64_to_user_ptr(user->generic_ptr),
					  user->generic_count, sizeof(*binds));
		if (IS_ERR(binds))
			return ERR_CAST(binds);
		for (i = 0; i < user->generic_count; i++) {
			if (binds[i].pad) {
				kfree(binds);
				return ERR_PTR(-EINVAL);
			}
		}
		kfree(binds);
	}

	sections = memdup_array_user(u64_to_user_ptr(user->sections_ptr),
				     user->section_count, sizeof(*sections));
	if (IS_ERR(sections))
		return sections;

	/* The record slot IS the section identity (slot =
	 * id - 1; tdprop id 7 lands at slot 6 and slot 5 stays empty
	 * when id 6 is not supplied). Reject out-of-range and
	 * duplicate ids before building the wire image.
	 */
	for (i = 0; i < user->section_count; i++) {
		if (sections[i].id < 1 ||
		    sections[i].id > ANE_T6021_LOAD_SEC_COUNT)
			goto invalid;
		for (j = i + 1; j < user->section_count; j++)
			if (sections[i].id == sections[j].id)
				goto invalid;
	}
	return sections;

invalid:
	kfree(sections);
	return ERR_PTR(-EINVAL);
}

/* Build a LOAD_PROGRAM (0x200) message in a kernel-owned buffer. The
 * section bytes are copied out of the BOs that SECTIONS, the caller's checked
 * table (ane_t6021_prog_load_copy()), names into kernel memory the program
 * owns. Returns 0 with *prog_id set on success.
 */
static int ane_rtclient_load_program(struct ane_rtclient *ane,
				     struct drm_file *file,
				     const struct drm_ane_prog_load *user,
				     const struct drm_ane_section *sections,
				     __u32 *prog_id)
{
	struct ane_t6021_fd *fd = file->driver_priv;
	struct ane_t6021_prog *cached, *prog = NULL;
	struct ane_t6021_secs secs = {};
	bool sent = false;
	int td_flags = 0;
	u32 key, gen;
	u8 digest[SHA256_DIGEST_SIZE];
	int ret, i;

	lockdep_assert_held(&ane_t6021_fw_lock);
	if (!fd)
		return -EINVAL;

	/* Copy every section out of the caller's buffer into kernel memory no
	 * client can map, then key and check the copies: identical sections
	 * share one firmware program (see the table), and the bytes keyed and
	 * checked here are the bytes every LOAD of the program names. Each
	 * copy is made with one read of the buffer, under bo_lock.
	 */
	/* Every section must name a BO of this file that holds it. A program
	 * already in the table has its own checked copies, so look it up from
	 * the caller's bytes first: loading it again takes no copies and no
	 * part of bo_total_max_mb. Bytes changed meanwhile only change the
	 * key; they are never what the firmware reads.
	 */
	{
		struct ane_t6021_secs view = {};

		mutex_lock(&ane_t6021_bo_lock);
		for (i = 0; i < user->section_count; i++) {
			struct ane_t6021_bo *bo;
			unsigned int slot = sections[i].id - 1;

			bo = ane_t6021_sec_bo_locked(fd, &sections[i]);
			if (!bo)
				break;
			view.mem[slot] = bo;
			view.cpu[slot] = (u8 *)bo->cpu + sections[i].offset;
			view.size[slot] = sections[i].size;
		}
		if (i == user->section_count)
			ane_t6021_secs_key(&view, digest);
		mutex_unlock(&ane_t6021_bo_lock);
		if (i < user->section_count) {
			ret = -EINVAL;
			goto out;
		}
	}
	cached = ane_t6021_prog_find(digest);
	if (cached) {
		ret = ane_t6021_fdprogs_ref(&ane_t6021_progtab, &fd->progs,
					    cached);
		if (!ret)
			*prog_id = cached->prog_id;
		goto out;
	}
	for (i = 0; i < user->section_count; i++) {
		struct ane_t6021_sec_copy *c;
		struct ane_t6021_bo *bo;
		unsigned int slot = sections[i].id - 1;

		c = ane_t6021_sec_copy_alloc(ane, sections[i].size);
		if (IS_ERR(c)) {
			ret = PTR_ERR(c);
			goto out;
		}
		/* Looked up again: the BO may have been freed meanwhile. */
		mutex_lock(&ane_t6021_bo_lock);
		bo = ane_t6021_sec_bo_locked(fd, &sections[i]);
		if (bo)
			ane_t6021_secs_fill(&secs, slot, c, c->cpu, c->dma,
					    (const u8 *)bo->cpu +
					    sections[i].offset,
					    sections[i].size);
		mutex_unlock(&ane_t6021_bo_lock);
		if (bo)
			ane_t6021_sec_copy_sync(c);
		if (!bo) {
			ane_t6021_sec_copy_free(c);
			ret = -EINVAL;
			goto out;
		}
	}
	td_flags = ane_t6021_secs_key(&secs, digest);
	/* A program that opens or closes on the wrong task wedges the firmware
	 * for every client; refuse it before the firmware sees it.
	 */
	if (td_flags) {
		dev_info_ratelimited(ane->dev,
				     "LOAD refused: TD first/last task flags malformed\n");
		ret = td_flags;
		goto out;
	}
	cached = ane_t6021_prog_find(digest);
	if (cached) {
		/* A resident cache entry or a non-resident program is reused as
		 * is; it goes back into the firmware on its next use.
		 */
		ret = ane_t6021_fdprogs_ref(&ane_t6021_progtab, &fd->progs,
					    cached);
		if (!ret)
			*prog_id = cached->prog_id;
		goto out;
	}
	/* Check the file can hold the reference before the firmware loads a
	 * program nobody could then unload.
	 */
	if (!ane_t6021_fdprogs_room(&ane_t6021_progtab, &fd->progs)) {
		ret = -ENOSPC;
		goto out;
	}
	if (!ane->cmd_buf) {
		ret = -ENODEV;
		goto out;
	}
	/* Room first: a restart frees every unreferenced slot. */
	ret = ane_t6021_progtab_make_room(&ane_t6021_progtab, NULL,
					  &ane_t6021_progtab_ops, ane);
	if (ret)
		goto out;
	ret = ane_fw_id_alloc(&ane_t6021_ids, &key);
	if (ret)
		goto out;
	prog = ane_t6021_progtab_reserve(&ane_t6021_progtab, digest);
	if (!prog) {
		ret = -ENOSPC;
		goto out;
	}
	gen = ane_t6021_progtab.gen;
	/* The program owns the copies from here, until the firmware dropped it
	 * for good (or forever if uncertain).
	 */
	ane_t6021_secs_give(&secs, prog);
	/* Generic binds are accepted for ABI compatibility and unused: the
	 * LOAD record already carries iova + size, and the generic section
	 * image is prepared by userspace (generic.bin).
	 */
	sent = true;
	ret = ane_rtclient_send_load(ane, prog);
	if (!ret) {
		ane_t6021_progtab_commit(&ane_t6021_progtab, prog, key,
					 prog->fw_prog_id);
		/* Room was checked under the same lock. */
		ret = ane_t6021_fdprogs_ref(&ane_t6021_progtab, &fd->progs, prog);
		if (WARN_ON(ret))
			goto out;
		*prog_id = key;
		dev_dbg(ane->dev, "loaded program %u (fw %u) (fw allocations live %u, %zu bytes)\n",
			key, prog->fw_prog_id, ane->legacy_live, ane->legacy_bytes);
	} else if (ane_t6021_progtab.gen != gen) {
		/* A firmware restart already released the reservation. */
		prog = NULL;
	}

out:
	/* The firmware never saw these IOVAs: give the reservation back. */
	if (prog && !sent)
		ane_t6021_progtab_cancel(prog, &ane_t6021_progtab_ops, ane);
	/* Copies no program took (a cached program, or a failed load). */
	for (i = 0; i < ANE_T6021_PROG_SECS; i++)
		if (secs.mem[i])
			ane_t6021_sec_copy_free(secs.mem[i]);
	return ret;
}

static int ane_rtclient_create_process(struct ane_rtclient *ane,
				       struct drm_file *file,
				       __u32 prog_id, __u32 *proc_id)
{
	struct ane_t6021_prog *prog;
	int ret;

	/* H16 uses 0x258 bytes; its body is not the H14 0x10-byte body. */
	if (ane->soc->platform)
		return -EOPNOTSUPP;
	prog = ane_t6021_prog_owned(file->driver_priv, prog_id, &ret);
	if (!prog)
		return ret;
	/* One firmware process per program, shared by its files. The public
	 * process ID stays the same when a restart or an eviction replaces
	 * the firmware process.
	 */
	ret = ane_t6021_progtab_ensure(&ane_t6021_progtab, prog, true,
				       &ane_t6021_progtab_ops, ane);
	if (ret)
		return ret;
	prog->proc_id = prog->prog_id;
	*proc_id = prog->proc_id;
	return 0;
}

/* H16 consumes only backend-owned process resources. The ABI-2 section
 * loader and short process packet cannot create an entry in h16_processes.
 */
static int ane_rtclient_h16_call(struct ane_rtclient *ane, struct drm_file *file,
				 const struct drm_ane_exec *user)
{
	struct ane_t6021_fd *fd = file->driver_priv;
	struct ane_h16_process *process = NULL, *p;
	struct ane_h16_execute_buffer buffers[ANE_H16_LEGACY_SURFACES];
	struct ane_t6021_bo *bos[ANE_H16_LEGACY_SURFACES] = {};
	struct drm_ane_exec_io *ios;
	struct ane_h16_pending request = {};
	struct ane_h16_execute call = {};
	unsigned int i, j, pinned = 0;
	int ret = -EOPNOTSUPP;

	if (!fd || user->pad || user->priority != 5 || user->count < 2 ||
	    user->count > ANE_H16_LEGACY_SURFACES || user->timeout_ms > 30000)
		return -EINVAL;
	ios = memdup_user(u64_to_user_ptr(user->io_ptr),
			  array_size(user->count, sizeof(*ios)));
	if (IS_ERR(ios))
		return PTR_ERR(ios);
	mutex_lock(&ane_t6021_fw_lock);
	if (ane_rtclient_admit(ane)) {
		ret = -EHOSTDOWN;
		goto out;
	}
	if (atomic_read(&ane_t6021_quarantined) || ane->pending.quarantined) {
		ret = -EIO;
		goto out;
	}
	list_for_each_entry(p, &fd->h16_processes, owner_node) {
		if (p->key.program == user->prog_id &&
		    p->key.process == user->proc_id) {
			process = p;
			break;
		}
	}
	if (!process)
		goto out;
	ret = ane_h16_hwx_snapshot_check(&process->original);
	if (!ret)
		ret = ane_h16_resources_validate(&process->original.info,
						 process->resources, process->resource_count);
	if (ret)
		goto out;
	if (user->count != process->resource_count || !ane->cmd_buf ||
	    process->key.program == U32_MAX || process->key.process == U32_MAX ||
	    process->key.procedure == U32_MAX) {
		ret = -EINVAL;
		goto out;
	}
	for (i = 0; i < user->count; i++) {
		struct ane_t6021_bo *b;
		const struct ane_h16_resource *r = &process->resources[i];
		const struct ane_legacy_buffer *m = &process->mappings[i];

		if (ios[i].flags || ios[i].reserved ||
		    ios[i].buffer_id != r->buffer.index || ios[i].type != r->buffer.class ||
		    ios[i].size != r->buffer.size || !m->cpu ||
		    m->dma != r->buffer.mapping_dva || m->size != r->buffer.mapping_size) {
			ret = -EINVAL;
			goto out;
		}
		for (j = 0; j < i; j++) {
			if (ios[j].bo_handle == ios[i].bo_handle) {
				ret = -EINVAL;
				goto out;
			}
		}
		mutex_lock(&ane_t6021_bo_lock);
		list_for_each_entry(b, &fd->bos, node) {
			if (b->handle == ios[i].bo_handle && b->owner == fd &&
			    b->size >= ios[i].size) {
				kref_get(&b->refcount);
				bos[pinned++] = b;
				break;
			}
		}
		mutex_unlock(&ane_t6021_bo_lock);
		if (pinned != i + 1) {
			ret = -ENOENT;
			goto out;
		}
		buffers[i] = r->buffer;
	}
	/* All user-facing BOs are staging only. Concurrent mmap writes cannot
	 * change code, input snapshots or firmware-visible output allocations.
	 */
	for (i = 0; i < user->count; i++) {
		if (process->resources[i].permissions == 1)
			memcpy(process->mappings[i].cpu, bos[i]->cpu, buffers[i].size);
		else
			memset(process->mappings[i].cpu, 0xff, buffers[i].size);
	}
	request.key = process->key;
	request.deadline = jiffies + msecs_to_jiffies(user->timeout_ms ?: 5000);
	ret = ane_h16_pending_insert(&ane->pending, &request, jiffies);
	if (ret)
		goto out;
	call.key = request.key;
	call.buffers = buffers;
	call.buffer_count = user->count;
	/* Custom BAR selectors/values have no validated process map yet. */
	ret = ane_h16_execute_encode(ane->cmd_buf->cpu, ANE_H16_EXECUTE_BASE_SIZE, &call);
	if (ret) {
		ane_h16_pending_remove(&ane->pending, &request);
		goto out;
	}
	ane->waiting = &request;
	/* Coherent allocations require ordering, not streaming-map sync calls. */
	wmb();
	dma_wmb();
	ret = ane_rtclient_command(ane, ane->cmd_buf, ANE_H16_EXECUTE_BASE_SIZE,
				   ANE_H16_EXECUTE, 7, user->timeout_ms ?: 5000);
	ane->waiting = NULL;
	if (ret || !request.terminal || request.status) {
		ret = ret ?: -EIO;
		ane_h16_pending_abort(&ane->pending, &request, ret);
		atomic_set(&ane_t6021_quarantined, 1);
		goto out;
	}
	dma_rmb();
	for (i = 0; i < user->count; i++)
		if (process->resources[i].permissions == 2)
			memcpy(bos[i]->cpu, process->mappings[i].cpu, buffers[i].size);
	/* Private DMA mappings remain resident for the entire process lifetime,
	 * including after terminal failure or an uncertain transport outcome.
	 */
out:
	while (pinned)
		kref_put(&bos[--pinned]->refcount, ane_t6021_bo_release);
	mutex_unlock(&ane_t6021_fw_lock);
	kfree(ios);
	return ret;
}

static int ane_rtclient_procedure_call(struct ane_rtclient *ane,
				       struct drm_file *file,
				       const struct drm_ane_exec *user)
{
	struct drm_ane_exec_io *ios;
	struct ane_t6021_bo **exec_bos;
	struct ane_legacy_buffer *command;
	struct ane_t6021_prog *program;
	struct ane_t6021_fd *fd = file->driver_priv;
	size_t ios_size;
	size_t cmd_size;
	int ret, i, pinned = 0;

	if (ane->soc->platform)
		return ane_rtclient_h16_call(ane, file, user);
	if (user->pad || user->count < 1 || user->count > DRM_ANE_MAX_BINDS ||
	    user->priority < 2 || user->priority > 7 || !fd)
		return -EINVAL;

	ios_size = (size_t)user->count * sizeof(*ios);
	ios = kmalloc(ios_size, GFP_KERNEL);
	if (!ios)
		return -ENOMEM;
	if (copy_from_user(ios, u64_to_user_ptr(user->io_ptr), ios_size)) {
		kfree(ios);
		return -EFAULT;
	}
	for (i = 0; i < user->count; i++) {
		if (ios[i].flags || ios[i].reserved) {
			kfree(ios);
			return -EINVAL;
		}
	}

	cmd_size = sizeof(struct ane_csne_cmd_procedure_call) +
		   (size_t)user->count * sizeof(struct ane_csne_io_elem);
	if (cmd_size > SZ_16K) {
		kfree(ios);
		return -E2BIG;
	}

	exec_bos = kcalloc(user->count, sizeof(*exec_bos), GFP_KERNEL);
	if (!exec_bos) {
		kfree(ios);
		return -ENOMEM;
	}

	mutex_lock(&ane_t6021_fw_lock);
	if (ane_rtclient_admit(ane)) {
		ret = -EHOSTDOWN;
		goto unlock;
	}
	if (atomic_read(&ane_t6021_quarantined)) {
		ret = -ETIMEDOUT;
		goto unlock;
	}
	program = ane_t6021_prog_owned(fd, user->prog_id, &ret);
	if (!program)
		goto unlock;
	if (program->proc_id == U32_MAX || program->proc_id != user->proc_id) {
		ret = -ESTALE;
		goto unlock;
	}
	/* Load it and its process again if an eviction or a restart took
	 * them out of the firmware. This may restart the firmware.
	 */
	ret = ane_t6021_progtab_ensure(&ane_t6021_progtab, program, true,
				       &ane_t6021_progtab_ops, ane);
	if (ret)
		goto unlock;
	command = ane->cmd_buf;
	if (!command) {
		ret = -ENODEV;
		goto unlock;
	}
	memset(command->cpu, 0, SZ_16K);
	{
		u8 *cmd = command->cpu;

		*(__le32 *)(cmd + 0x08) = cpu_to_le32(program->fw_prog_id);
		*(__le32 *)(cmd + 0x0c) = cpu_to_le32(program->fw_proc_id);
		*(__le64 *)(cmd + 0x10) = cpu_to_le64(0);
		*(__le32 *)(cmd + 0x18) = cpu_to_le32(user->priority);
		/*
		 * The firmware echoes the CALL cookie in its progress and finish
		 * events. A late finish for the preceding program must not
		 * release this program's output buffers to the reader.
		 */
		ane->call_cookie++;
		if (!ane->call_cookie)
			ane->call_cookie++;
		*(__le64 *)(cmd + 0x20) = cpu_to_le64(ane->call_cookie);
		*(__le32 *)(cmd + 0x28) = cpu_to_le32(user->count);
		for (i = 0; i < user->count; i++) {
			struct ane_t6021_bo *bo = NULL, *b;
			u64 slot_base = 0x60 + (u64)i * 0x30;
			u64 iova;

			mutex_lock(&ane_t6021_bo_lock);
			list_for_each_entry(b, &fd->bos, node) {
				if (b->handle == ios[i].bo_handle) {
					bo = b;
					break;
				}
			}
			if (!bo || ios[i].size > bo->size) {
				mutex_unlock(&ane_t6021_bo_lock);
				ret = -EINVAL;
				goto unlock;
			}
			/* Keep this IO element out of the reuse pool until completion. */
			kref_get(&bo->refcount);
			exec_bos[pinned++] = bo;
			ane_t6021_bo_publish(bo);
			iova = bo->dma;
			mutex_unlock(&ane_t6021_bo_lock);
			*(__le32 *)(cmd + slot_base + 0x00) = cpu_to_le32(1);
			*(__le32 *)(cmd + slot_base + 0x04) =
				cpu_to_le32(ios[i].buffer_id);
			*(__le32 *)(cmd + slot_base + 0x08) =
				cpu_to_le32(ios[i].type);
			*(__le64 *)(cmd + slot_base + 0x18) =
				cpu_to_le64(iova);
			*(__le64 *)(cmd + slot_base + 0x20) =
				cpu_to_le64(ios[i].size);
		}
		/* Drain the CPU write buffers so the input BOs the user
		 * filled through its uncached mapping are in DRAM before
		 * the fw starts reading them.
		 */
		wmb();
		ret = ane_rtclient_command(ane, command,
					   cmd_size,
							       CSNE_CMD_PROCEDURE_CALL,
							       1,
							       user->timeout_ms ?
							       user->timeout_ms : 5000);
	}
unlock:
	/* Command failures latch quarantine before these final puts. */
	while (pinned)
		kref_put(&exec_bos[--pinned]->refcount, ane_t6021_bo_release);
	kfree(exec_bos);
	mutex_unlock(&ane_t6021_fw_lock);
	kfree(ios);
	return ret;
}

/* ---- DRM accel glue (minimal BO + ioctl table) ---- */

ANE_T6021_KUNIT_VISIBLE int ane_t6021_bo_init_locked(struct drm_device *drm, void *data,
				    struct drm_file *file)
{
	struct drm_ane_bo_init *args = data;
	struct ane_t6021_fd *fd = file->driver_priv;
	struct ane_t6021_bo *bo;
	struct ane_rtclient *ane = to_ane_t6021_drm(drm)->ane;
	size_t alloc_size;

	if (ane_rtclient_admit(ane))
		return -EHOSTDOWN;
	if (atomic_read(&ane_t6021_quarantined) || READ_ONCE(ane->recovering))
		return -EIO;
	if (args->pad || args->size == 0 || args->size > ANE_T6021_BO_MAX ||
	    !fd)
		return -EINVAL;
	alloc_size = PAGE_ALIGN(args->size);
	/* A parked io BO is already mapped and counted; its old contents
	 * belong to another process, so it is zeroed like a new one.
	 */
	bo = ane_t6021_bo_pool_take(alloc_size);
	if (bo) {
		memset(bo->cpu, 0, alloc_size);
		goto publish;
	}
	/* Global coherent-memory accounting. Each BO is 16 KiB-aligned;
	 * a BO whose IOVA reaches the firmware is never freed (held or
	 * pooled), so this bound caps the memory that outlives its
	 * users.
	 */
	if (atomic64_add_return(alloc_size, &ane_t6021_bo_total_bytes) >
	    (s64)ane_t6021_bo_total_max_mb << 20) {
		atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
		return -ENOSPC;
	}
	if (!ane_mem_has_headroom(alloc_size)) {
		atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
		return -ENOMEM;
	}
	bo = kzalloc_obj(*bo);
	if (!bo) {
		atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
		return -ENOMEM;
	}
	bo->cpu = ane_t6021_bo_dma_alloc(drm->dev, alloc_size, &bo->dma,
					 GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
	if (!bo->cpu) {
		atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
		kfree(bo);
		return -ENOMEM;
	}
	/* Every fw-visible DMA surface must be 16 KiB aligned and clear
	 * of the firmware entry alias (the same invariant
	 * ane_rtclient_legacy_alloc enforces).
	 */
	if (!IS_ALIGNED(bo->dma, SZ_16K) ||
	    (ane->fw && !ane_t6021_fw_alias_iova_ok(ane->fw, bo->dma,
						    alloc_size))) {
		ane_t6021_bo_dma_free(drm->dev, alloc_size, bo->cpu, bo->dma);
		atomic64_sub(alloc_size, &ane_t6021_bo_total_bytes);
		kfree(bo);
		return -ERANGE;
	}
	bo->alloc_size = alloc_size;
publish:
	bo->size = args->size;
	bo->owner = fd;
	bo->dev = drm->dev;
	kref_init(&bo->refcount); /* the handle holds this reference */
	mutex_lock(&ane_t6021_bo_lock);
	bo->handle = ane_t6021_next_handle++;
	if (bo->handle == 0)
		bo->handle = ane_t6021_next_handle++;
	list_add_tail(&bo->node, &fd->bos);
	mutex_unlock(&ane_t6021_bo_lock);
	args->handle = bo->handle;
	/* mmap offset = the handle; libane mmaps the fd at exactly this
	 * offset and ane_t6021_mmap resolves the BO from vm_pgoff.
	 */
	args->offset = (u64)bo->handle << PAGE_SHIFT;
	return 0;
}

static int ane_t6021_bo_init_ioctl(struct drm_device *drm, void *data,
				   struct drm_file *file)
{
	int ret;

	mutex_lock(&ane_t6021_fw_lock);
	ret = ane_t6021_bo_init_locked(drm, data, file);
	mutex_unlock(&ane_t6021_fw_lock);
	return ret;
}

/* Drop one handle owned by this fd. The kref may keep the memory
 * alive past this call — a user mapping still holds a reference — so
 * the final ane_t6021_bo_release makes the free-or-hold decision.
 */
ANE_T6021_KUNIT_VISIBLE void ane_t6021_bo_drop(struct ane_t6021_bo *bo)
{
	list_del(&bo->node);
	kref_put(&bo->refcount, ane_t6021_bo_release);
}

static int ane_t6021_bo_free_locked(struct drm_device *drm, void *data,
				  struct drm_file *file)
{
	struct drm_ane_bo_free *args = data;
	struct ane_t6021_fd *fd = file->driver_priv;
	struct ane_t6021_bo *bo = NULL, *b;

	if (!fd)
		return -ENODEV;
	if (args->pad)
		return -EINVAL;
	mutex_lock(&ane_t6021_bo_lock);
	list_for_each_entry(b, &fd->bos, node) {
		if (b->handle == args->handle) {
			bo = b;
			break;
		}
	}
	if (bo)
		ane_t6021_bo_drop(bo);
	mutex_unlock(&ane_t6021_bo_lock);
	return bo ? 0 : -ENOENT;
}

static int ane_t6021_bo_free_ioctl(struct drm_device *drm, void *data,
				 struct drm_file *file)
{
	struct ane_t6021_drm *adrm = to_ane_t6021_drm(drm);
	int ret;

	mutex_lock(&ane_t6021_fw_lock);
	ret = ane_rtclient_admit(adrm->ane);
	if (!ret)
		ret = ane_t6021_bo_free_locked(drm, data, file);
	mutex_unlock(&ane_t6021_fw_lock);
	return ret;
}

/* Resolve the BO a user mmap names (BO_INIT returned offset = handle
 * << PAGE_SHIFT) and map the coherent buffer cacheably — the device
 * half coheres through the DART (IOMMU_CACHE), so reads after EXEC
 * observe the firmware's writes without extra sync. The mapping takes
 * one BO reference: it survives BO_FREE until the vma is gone.
 */
ANE_T6021_KUNIT_VISIBLE int ane_t6021_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *file = filp->private_data;
	struct ane_t6021_fd *fd = file->driver_priv;
	struct drm_device *drm = file->minor->dev;
	struct ane_t6021_bo *bo = NULL, *b;
	size_t size;
	u32 handle;
	int ret;

	if (!fd)
		return -ENODEV;
	if (vma->vm_end <= vma->vm_start)
		return -EINVAL;
	size = vma->vm_end - vma->vm_start;
	/* vm_pgoff is the BO_INIT offset in pages: handle << PAGE_SHIFT
	 * >> PAGE_SHIFT == handle.
	 */
	if (!vma->vm_pgoff || vma->vm_pgoff > U32_MAX)
		return -EINVAL;
	handle = (u32)vma->vm_pgoff;
	mutex_lock(&ane_t6021_bo_lock);
	list_for_each_entry(b, &fd->bos, node) {
		if (b->handle == handle && b->owner == fd) {
			kref_get(&b->refcount);
			bo = b;
			break;
		}
	}
	if (!bo || size > PAGE_ALIGN(bo->size)) {
		mutex_unlock(&ane_t6021_bo_lock);
		if (bo)
			kref_put(&bo->refcount, ane_t6021_bo_release);
		return -ENOENT;
	}
	vma->vm_pgoff = 0;
	ret = dma_mmap_coherent(drm->dev, vma, bo->cpu, bo->dma, size);
	mutex_unlock(&ane_t6021_bo_lock);
	if (ret) {
		kref_put(&bo->refcount, ane_t6021_bo_release);
		return ret;
	}
	/* The vma owns the lookup reference: close (and open on fork)
	 * go through ane_t6021_vm_ops.
	 */
	vma->vm_private_data = bo;
	vma->vm_ops = &ane_t6021_vm_ops;
	return 0;
}

static int ane_t6021_open(struct drm_device *drm, struct drm_file *file)
{
	struct ane_t6021_fd *fd;

	fd = kzalloc_obj(*fd);
	if (!fd)
		return -ENOMEM;
	INIT_LIST_HEAD(&fd->bos);
	INIT_LIST_HEAD(&fd->h16_processes);
	file->driver_priv = fd;
	return 0;
}

static void ane_t6021_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct ane_t6021_fd *fd = file->driver_priv;
	struct ane_t6021_bo *bo, *tmp;
	struct ane_h16_process *process, *next;

	if (!fd)
		return;
	mutex_lock(&ane_t6021_fw_lock);
	/* Revoke per-file authority, retaining device-owned DMA allocations. */
	list_for_each_entry_safe(process, next, &fd->h16_processes, owner_node)
		list_del_init(&process->owner_node);
	/* Unload every program this file was the last user of. A failed
	 * unload holds the program and its sections until a verified restart.
	 */
	if (ane_t6021_progtab_fd_close(&ane_t6021_progtab, &fd->progs,
				       &ane_t6021_progtab_ops,
				       to_ane_t6021_drm(drm)->ane))
		dev_warn(drm->dev, "program unload failed; sections held until the firmware restarts\n");
	mutex_lock(&ane_t6021_bo_lock);
	list_for_each_entry_safe(bo, tmp, &fd->bos, node)
		ane_t6021_bo_drop(bo);
	mutex_unlock(&ane_t6021_bo_lock);
	mutex_unlock(&ane_t6021_fw_lock);
	kfree(fd);
	file->driver_priv = NULL;
}

static int ane_t6021_get_caps_ioctl(struct drm_device *drm, void *data,
				    struct drm_file *file)
{
	struct drm_ane_get_caps *args = data;

	if (args->flags || args->pad)
		return -EINVAL;

	*args = (struct drm_ane_get_caps) {
		/* The ABI 3 limits after the first 32 bytes stay zero. */
		.size = offsetof(struct drm_ane_get_caps, h16_max_surfaces),
		.abi_version = DRM_ANE_ABI_V2,
		.chip_family = DRM_ANE_CHIP_H14,
		.section_size = sizeof(struct drm_ane_section),
		.bind_size = sizeof(struct drm_ane_generic_bind),
		.exec_io_size = sizeof(struct drm_ane_exec_io),
	};
	return 0;
}

static int ane_t6021_submit_ioctl(struct drm_device *drm, void *data,
				  struct drm_file *file)
{
	return -ENOTTY; /* ABI 1 SUBMIT is rejected on T6021/M2 */
}

ANE_T6021_KUNIT_VISIBLE int ane_t6021_prog_load_ioctl(struct drm_device *drm, void *data,
				     struct drm_file *file)
{
	struct ane_t6021_drm *adrm = to_ane_t6021_drm(drm);
	struct drm_ane_prog_load *args = data;
	struct drm_ane_section *sections;
	int ret;

	sections = ane_t6021_prog_load_copy(adrm->ane, args);
	if (IS_ERR(sections))
		return PTR_ERR(sections);

	mutex_lock(&ane_t6021_fw_lock);
	if (ane_rtclient_admit(adrm->ane))
		ret = -EHOSTDOWN;
	else if (atomic_read(&ane_t6021_quarantined))
		ret = -ETIMEDOUT;
	else
		ret = ane_rtclient_load_program(adrm->ane, file, args, sections,
						&args->prog_id_out);
	mutex_unlock(&ane_t6021_fw_lock);
	kfree(sections);
	return ret;
}

/* Firmware perf mode (ane_t6021_perf_mode_cmd()): sent at every firmware
 * power-on on T8112, as macOS does, and again after each restart. Writing 1
 * to /sys/module/ane_t6021/parameters/fw_perf_mode sends it at run time on
 * a SoC that does not send it at power-on; it reads back whether it was
 * sent. Only 1 is accepted: no other value is known to be safe.
 */
struct ane_rtclient *ane_t6021_perf_ane;
bool ane_t6021_fw_perf_mode;


/* Send the perf-mode property on the command channel and remember it, so a
 * firmware restart sends it again. Caller holds the command buffer.
 */
int ane_rtclient_send_perf_mode(struct ane_rtclient *ane,
				       unsigned long deadline)
{
	struct ane_legacy_buffer *command = ane->cmd_buf;
	size_t len;
	int ret;

	memset(command->cpu, 0, SZ_16K);
	len = ane_t6021_perf_mode_cmd(command->cpu);
	ret = ane_rtclient_legacy_exchange(ane, command, len,
					   CSNE_CMD_CH_PROPERTY_WRITE, 1,
					   deadline);
	if (!ret) {
		ane_t6021_fw_perf_mode = true;
		ane->desired_perf = true;
	}
	return ret;
}

/* debugfs fw_memory: what the firmware holds now. */
int ane_t6021_fw_memory_show(struct seq_file *m, void *v)
{
	struct drm_debugfs_entry *entry = m->private;
	struct ane_rtclient *ane = entry->file.data;
	struct ane_t6021_progtab_stats st;
	int ret;

	ret = mutex_lock_interruptible(&ane_t6021_fw_lock);
	if (ret)
		return ret;
	ane_t6021_progtab_count(&ane_t6021_progtab, &st);
	seq_printf(m, "allocations: %u\nbytes: %zu\nhigh_water: %u\n",
		   ane->legacy_live, ane->legacy_bytes, ane->legacy_allocated);
	seq_printf(m, "programs: %u\nheld: %u\nresident: %u\ncached: %u\n",
		   st.live, st.held, st.resident, st.cached);
	seq_printf(m, "resident_max: %u\nrestarts: %u\nfw_generation: %u\nquarantined: %d\n",
		   ANE_T6021_FW_RESIDENT_MAX, ane_t6021_progtab.restarts,
		   ane_t6021_progtab.gen, atomic_read(&ane_t6021_quarantined));
	mutex_unlock(&ane_t6021_fw_lock);
	return 0;
}

ANE_T6021_KUNIT_VISIBLE int ane_t6021_perf_mode_set(const char *val,
				   const struct kernel_param *kp)
{
	struct ane_rtclient *ane;
	struct ane_legacy_buffer *command;
	bool on;
	int ret;

	ret = kstrtobool(val, &on);
	if (ret)
		return ret;
	if (!on)
		return -EINVAL;
	mutex_lock(&ane_t6021_fw_lock);
	if (ane_t6021_fw_perf_mode) {
		mutex_unlock(&ane_t6021_fw_lock);
		return 0;
	}
	ane = ane_t6021_perf_ane;
	if (!ane) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -ENODEV;
	}
	if (ane_rtclient_admit(ane)) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -EHOSTDOWN;
	}
	if (atomic_read(&ane_t6021_quarantined)) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -ETIMEDOUT;
	}
	command = ane->cmd_buf;
	if (!command) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -ENODEV;
	}
	memset(command->cpu, 0, SZ_16K);
	ret = ane_rtclient_command(ane, command,
				   ane_t6021_perf_mode_cmd(command->cpu),
				   CSNE_CMD_CH_PROPERTY_WRITE, 1, 3000);
	if (!ret) {
		ane_t6021_fw_perf_mode = true;
		ane->desired_perf = true;
		dev_info(ane->dev, "fw perf mode set\n");
	}
	mutex_unlock(&ane_t6021_fw_lock);
	return ret;
}

static const struct kernel_param_ops ane_t6021_perf_mode_ops = {
	.set = ane_t6021_perf_mode_set,
	.get = param_get_bool,
};
module_param_cb(fw_perf_mode, &ane_t6021_perf_mode_ops, &ane_t6021_fw_perf_mode, 0644);
MODULE_PARM_DESC(fw_perf_mode,
		 "Write 1 once to set the firmware perf mode; reads back whether it was sent");

static int ane_t6021_proc_create_ioctl(struct drm_device *drm, void *data,
				       struct drm_file *file)
{
	struct ane_t6021_drm *adrm = to_ane_t6021_drm(drm);
	struct drm_ane_proc_create *args = data;
	int ret;

	mutex_lock(&ane_t6021_fw_lock);
	if (ane_rtclient_admit(adrm->ane)) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -EHOSTDOWN;
	}
	if (atomic_read(&ane_t6021_quarantined)) {
		mutex_unlock(&ane_t6021_fw_lock);
		return -ETIMEDOUT;
	}
	args->proc_id_out = 0;
	ret = ane_rtclient_create_process(adrm->ane, file, args->prog_id,
					  &args->proc_id_out);
	mutex_unlock(&ane_t6021_fw_lock);
	return ret;
}

static int ane_t6021_exec_ioctl(struct drm_device *drm, void *data,
				struct drm_file *file)
{
	struct ane_t6021_drm *adrm = to_ane_t6021_drm(drm);
	struct drm_ane_exec *args = data;

	return ane_rtclient_procedure_call(adrm->ane, file, args);
}

static const struct drm_ioctl_desc ane_t6021_ioctls[] = {
	DRM_IOCTL_DEF_DRV(ANE_GET_CAPS, ane_t6021_get_caps_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_BO_INIT, ane_t6021_bo_init_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_BO_FREE, ane_t6021_bo_free_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_SUBMIT, ane_t6021_submit_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_PROG_LOAD, ane_t6021_prog_load_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_PROC_CREATE, ane_t6021_proc_create_ioctl, 0),
	DRM_IOCTL_DEF_DRV(ANE_EXEC, ane_t6021_exec_ioctl, 0),
};

/* Driver fops: the accel-core entry points plus our BO mmap (the core
 * default maps only GEM objects; this driver keeps its own BO table,
 * so .mmap resolves the handle from BO_INIT's returned offset).
 */
static const struct file_operations ane_t6021_fops = {
	.owner = THIS_MODULE,
	.fop_flags = FOP_UNSIGNED_OFFSET,
	.open = accel_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = ane_t6021_mmap,
};

/* Version reported through DRM_IOCTL_VERSION: ABI 2 (T6021).
 * DRIVER_COMPUTE_ACCEL puts the node at /dev/accel/accelN.
 */
const struct drm_driver ane_t6021_drm_driver = {
	.driver_features = DRIVER_GEM | DRIVER_COMPUTE_ACCEL,
	.open = ane_t6021_open,
	.postclose = ane_t6021_postclose,
	.ioctls = ane_t6021_ioctls,
	.num_ioctls = ARRAY_SIZE(ane_t6021_ioctls),
	.fops = &ane_t6021_fops,
	.major = DRM_ANE_ABI_V2,
	.minor = 0,
	.name = "ane",
	.desc = "Apple Neural Engine (T6021/M2)",
};
