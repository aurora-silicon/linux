// SPDX-License-Identifier: GPL-2.0-only OR MIT
/*
 * Accel node with ABI version 3, for H15 to H18 and for a T8112 with a
 * handed-over firmware. It exists only with a boot loader hand-off that the
 * driver accepts. Programs, sections and scratch live in private kernel
 * mappings; userspace passes the original HWX, the host-built sections and
 * plain input/output buffers, never DVAs, firmware IDs or commands. A process
 * may map its program's surfaces (inputs and outputs only) and run requests on
 * them in place, without copies.
 */
#include <linux/atomic.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-mapping.h>
#include <linux/dma-resv.h>
#include <linux/file.h>
#include <linux/highmem.h>
#include <linux/iosys-map.h>
#include <linux/ktime.h>
#include <linux/mm.h>
#include <linux/pm_runtime.h>
#include <linux/sizes.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/rwsem.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/sysfs.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <drm/drm_accel.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_syncobj.h>
#include <drm/ane_accel.h>

#include "ane_h16_accel.h"
#include "ane_mem.h"

/* Coalesce bursts of parked FD closes (e.g. process exit) into one wake. */
#define ANE_H16_CLOSE_WAKE_MS 20

struct ane_h16_accel {
	struct drm_device drm;
	struct ane_h16_session *session;
	/*
	 * The static platform of the engine, read once at register. Runtime
	 * resume rewrites the transport, so unlocked readers use this copy.
	 */
	const struct ane_fw_platform *soc;
	/* Ordered queue for H16_EXEC_SYNC. */
	struct workqueue_struct *sync_wq;
	/* Async wake queued when an O_NONBLOCK request hits a parked engine. */
	struct work_struct wake_work;
	/* Coalesced wake queued when postclose() defers on a parked engine. */
	struct delayed_work close_wake_work;
	bool wake_work_ready;
	atomic_t wake_err;
};

struct ane_h16_accel_file {
	/* Pins the program lifetime across LOAD and an EXECUTE's copy phases. */
	struct mutex lock;
	struct ane_h16_program *program;
	/* Under lock: a LOAD was admitted and is reading its HWX unlocked. */
	bool loading;
	/* Tracks in-flight H16_EXEC_SYNC work so close drains before teardown. */
	struct rw_semaphore sync_rwsem;
	spinlock_t sync_lock;
	struct list_head sync_jobs;
	struct dma_fence *bank_last_fence[ANE_H16_MAX_BANKS];
	unsigned int sync_inflight;
	wait_queue_head_t sync_done;
	bool closing;
};

static struct ane_h16_accel *to_h16_accel(struct drm_device *drm)
{
	return container_of(drm, struct ane_h16_accel, drm);
}

static void ane_h16_wake_work(struct work_struct *work)
{
	struct ane_h16_accel *a = container_of(work, struct ane_h16_accel, wake_work);
	int idx, ret;

	if (!drm_dev_enter(&a->drm, &idx))
		return;
	if (READ_ONCE(a->session->parked) && !READ_ONCE(a->session->wake_blocked) &&
	    a->session->ops->wake) {
		ret = a->session->ops->wake(a->session->ctx, NULL);
		if (ret && ret != -EAGAIN)
			atomic_set(&a->wake_err, ret);
		else if (!ret)
			atomic_set(&a->wake_err, 0);
	}
	drm_dev_exit(idx);
}

static void ane_h16_schedule_close_wake(struct ane_h16_session *s)
{
	struct ane_h16_accel *a = s->accel;

	if (a && s->ops->wake && READ_ONCE(a->wake_work_ready))
		schedule_delayed_work(&a->close_wake_work,
				      msecs_to_jiffies(ANE_H16_CLOSE_WAKE_MS));
}

static void ane_h16_close_wake_work(struct work_struct *work)
{
	struct ane_h16_accel *a = container_of(to_delayed_work(work),
					       struct ane_h16_accel,
					       close_wake_work);
	bool has_deferred = false;
	int idx;

	if (!drm_dev_enter(&a->drm, &idx))
		return;
	if (a->session && a->session->ops->wake &&
	    READ_ONCE(a->session->parked) &&
	    !READ_ONCE(a->session->wake_blocked)) {
		mutex_lock(a->session->lock);
		has_deferred = !list_empty(&a->session->deferred) ||
			       !list_empty(&a->session->deferred_exports) ||
			       a->session->spare_bytes > ANE_H16_SPARE_BYTES;
		mutex_unlock(a->session->lock);
		if (has_deferred)
			a->session->ops->wake(a->session->ctx, NULL);
	}
	drm_dev_exit(idx);
}

static void ane_h16_wake_work_cancel(struct drm_device *drm, void *res)
{
	struct ane_h16_accel *a = res;

	WRITE_ONCE(a->wake_work_ready, false);
	disable_work_sync(&a->wake_work);
	disable_delayed_work_sync(&a->close_wake_work);
}

/*
 * Enter the session from under the file lock without waiting there for a
 * wake: only try a->lock, and admit only an engine that is neither asleep nor
 * parked. On 0,
 * a->lock is held. When an O_NONBLOCK request sees a parked engine, trigger an
 * asynchronous wake so a later retry can succeed, and return -EAGAIN. A
 * blocking request gets -EINPROGRESS instead: it drops its own locks, waits in
 * ane_h16_wait_awake(), retakes them, checks its request again and calls back
 * with @woken set. Holding f->lock (or sync_rwsem) never waits for a wake or
 * for system sleep, so O_NONBLOCK requests on the same file never wait behind
 * one, and the freezer never finds a task waiting with them held.
 *
 * @woken admits as the blocking session enter does after its wait: it takes
 * a->lock and admits once the engine is not asleep.
 */
static int ane_h16_enter(struct ane_h16_accel *a, bool nonblock, bool woken)
{
	struct ane_h16_session *s = a->session;
	int ret;

	if (woken) {
		/*
		 * Queue for the lock rather than try it, so two woken requests
		 * cannot keep taking it from each other. Whoever holds it is
		 * running a request or parking the engine, never waiting for
		 * a wake or for system sleep.
		 */
		if (mutex_lock_interruptible(s->lock))
			return -ERESTARTSYS;
		if (!s->asleep && !s->parked)
			goto entered;
		mutex_unlock(s->lock);
		return -EINPROGRESS;
	}
	ret = ane_h16_session_enter(s, true);
	if (!ret)
		goto entered;
	if (!nonblock)
		return -EINPROGRESS;
	if (READ_ONCE(a->wake_work_ready) && READ_ONCE(s->parked) &&
	    !READ_ONCE(s->wake_blocked) && s->ops->wake) {
		int err = atomic_xchg(&a->wake_err, 0);

		if (err)
			return err;
		schedule_work(&a->wake_work);
	}
	return ret;

entered:
	atomic_set(&a->wake_err, 0);
	return 0;
}

/*
 * Wake a parked engine and wait out system sleep for a blocking request that
 * ane_h16_enter() turned away, with none of the request's locks held. When
 * @wake_held is non-NULL, any runtime-PM reference acquired by the wake stays
 * held across the caller's re-entry and admission so the engine cannot park
 * again in between; the caller drops it with ane_h16_session_wake_put() once
 * no driver lock is held.
 */
static int ane_h16_wait_awake(struct ane_h16_accel *a, bool *wake_held)
{
	int ret;

	ane_h16_session_wake_put(a->session, wake_held);
	ret = ane_h16_session_enter_hold(a->session, false, wake_held);
	if (ret)
		return ret;
	mutex_unlock(a->session->lock);
	return 0;
}

/*
 * ane_h16_enter() for a request that holds only f->lock: f->lock is held on
 * return, a->lock too on 0. A blocking request drops f->lock while it waits
 * for the engine, so the caller reads the file's state only after this.
 * Any wake runtime-PM reference is returned in *@wake_held and must be
 * released by the caller after dropping f->lock (and a->lock on 0).
 */
static int ane_h16_enter_file(struct ane_h16_accel *a, struct ane_h16_accel_file *f,
			      bool nonblock, bool *wake_held)
{
	bool woken = false;
	int ret;

	for (;;) {
		ret = ane_h16_enter(a, nonblock, woken);
		if (ret != -EINPROGRESS)
			return ret;
		mutex_unlock(&f->lock);
		ret = ane_h16_wait_awake(a, wake_held);
		mutex_lock(&f->lock);
		if (ret)
			return ret;
		woken = true;
	}
}

/*
 * Take the file lock for a request. O_NONBLOCK only tries it: the request
 * holding it may be queued for a->lock behind a sleep or park step, or may be
 * running on the engine, and O_NONBLOCK waits for neither.
 */
static int ane_h16_file_lock(struct ane_h16_accel_file *f, bool nonblock)
{
	if (!nonblock) {
		mutex_lock(&f->lock);
		return 0;
	}
	return mutex_trylock(&f->lock) ? 0 : -EAGAIN;
}

/*
 * Most surfaces a program on this engine may have: the early bound of every
 * surface count and index a caller passes, before the loaded program's own
 * count applies. Engines without a qualified larger limit keep the legacy one.
 */
static u32 ane_h16_max_surfaces(const struct ane_h16_accel *a)
{
	u32 surfaces, outputs;

	ane_h16_hwx_limits(a->soc ? a->soc->hwx_subtype : 0, &surfaces, &outputs);
	return surfaces;
}

static int ane_h16_get_caps_ioctl(struct drm_device *drm, void *data,
				  struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	const struct ane_fw_platform *soc = a->soc;
	struct drm_ane_get_caps *args = data;
	u32 surfaces, outputs;
	int idx;

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	if (args->flags || args->pad) {
		drm_dev_exit(idx);
		return -EINVAL;
	}
	if (!soc) {
		drm_dev_exit(idx);
		return -ENODEV;
	}
	ane_h16_hwx_limits(soc->hwx_subtype, &surfaces, &outputs);
	*args = (struct drm_ane_get_caps) {
		.size = sizeof(*args),
		.abi_version = DRM_ANE_ABI_V3,
		.chip_family = soc->chip_family,
		.section_size = sizeof(struct drm_ane_h16_section),
		.exec_io_size = sizeof(struct drm_ane_h16_buffer),
		.h16_max_surfaces = surfaces,
		.h16_max_outputs = outputs,
		.cap_flags = DRM_ANE_CAP_H16_NO_REPLAY_SNAPSHOT |
			     DRM_ANE_CAP_H16_EXTERNAL_SURFACES |
			     ((a->session && a->session->ops &&
			       a->session->ops->map_sgt &&
			       a->session->ops->unmap_sgt)
				      ? DRM_ANE_CAP_H16_FOREIGN_DMABUF
				      : 0),
	};
	drm_dev_exit(idx);
	return 0;
}

static int ane_h16_sections_copy(const struct drm_ane_h16_load *args,
				 void *aux[ANE_H16_AUX_COUNT],
				 size_t aux_size[ANE_H16_AUX_COUNT])
{
	struct drm_ane_h16_section sections[DRM_ANE_H16_SECTIONS];
	unsigned int i;

	BUILD_BUG_ON(DRM_ANE_H16_SECTIONS != ANE_H16_AUX_COUNT);
	BUILD_BUG_ON(DRM_ANE_H16_SECTION_MIN != ANE_H16_AUX_MIN);
	BUILD_BUG_ON(DRM_ANE_H16_SECTION_MAX != ANE_H16_AUX_MAX);
	if (args->section_count != DRM_ANE_H16_SECTIONS)
		return -EINVAL;
	if (copy_from_user(sections, u64_to_user_ptr(args->sections_ptr), sizeof(sections)))
		return -EFAULT;
	for (i = 0; i < DRM_ANE_H16_SECTIONS; i++) {
		const struct drm_ane_h16_section *s = &sections[i];
		unsigned int kind = s->kind - DRM_ANE_H16_SECTION_GENERIC;
		void *bytes;

		if (s->kind < DRM_ANE_H16_SECTION_GENERIC ||
		    s->kind > DRM_ANE_H16_SECTION_TEXT_PROPERTIES || aux[kind] ||
		    s->size < ANE_H16_AUX_MIN || s->size > ANE_H16_AUX_MAX ||
		    !IS_ALIGNED(s->size, 4))
			return -EINVAL;
		/* Charged to the caller's memory cgroup, as the HWX copy is. */
		if (!ane_mem_has_headroom(s->size))
			return -ENOMEM;
		bytes = kmalloc(s->size, GFP_USER | __GFP_ACCOUNT | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
		if (!bytes)
			return -ENOMEM;
		aux[kind] = bytes;
		aux_size[kind] = s->size;
		if (copy_from_user(bytes, u64_to_user_ptr(s->data_ptr), s->size))
			return -EFAULT;
	}
	return 0;
}

/*
 * Pin runtime PM awake for a request that ane_h16_enter() admitted; called
 * with a->lock held. Never resumes the device itself, so it never waits for
 * a parked engine to boot and blocking callers never carry an RPM reference
 * into the freezable system-sleep wait in ane_h16_session_enter().
 *
 * Returns 1 with a reference held (drop it with pm_runtime_put_autosuspend()),
 * 0 when runtime PM is not in use, -EAGAIN for O_NONBLOCK while a runtime PM
 * transition is in progress, or -EINPROGRESS when a blocking caller must drop
 * every driver lock, call ane_h16_rpm_settle() and enter again.
 */
static int ane_h16_rpm_pin(struct ane_h16_accel *a, bool nonblock)
{
	int rpm;

	if (!a->drm.dev || !pm_runtime_enabled(a->drm.dev))
		return 0;
	rpm = pm_runtime_get_if_active(a->drm.dev);
	if (rpm > 0) {
		pm_runtime_mark_last_busy(a->drm.dev);
		return 1;
	}
	if (rpm < 0 || pm_runtime_status_suspended(a->drm.dev))
		return 0;
	return nonblock ? -EAGAIN : -EINPROGRESS;
}

/*
 * Wait out the runtime PM transition that ane_h16_rpm_pin() reported, with no
 * driver lock held: runtime suspend drains admitted requests under them.
 */
static int ane_h16_rpm_settle(struct ane_h16_accel *a)
{
	pm_runtime_mark_last_busy(a->drm.dev);
	pm_runtime_barrier(a->drm.dev);
	if (signal_pending(current)) {
		pm_request_autosuspend(a->drm.dev);
		return -ERESTARTSYS;
	}
	return 0;
}

/*
 * Admit a LOAD before it copies anything: a refused LOAD allocates nothing.
 * A file loads one program, and has one LOAD in flight at a time, which then
 * reads its sections and HWX with no lock held. A program lost across system
 * sleep is released here, as the caller is reloading.
 */
static int ane_h16_load_admit(struct ane_h16_accel *a, struct ane_h16_accel_file *f,
			      bool nonblock)
{
	bool wake_held = false;
	int ret;

	ret = ane_h16_file_lock(f, nonblock);
	if (ret)
		return ret;
	if (f->loading || READ_ONCE(f->sync_inflight)) {
		ret = -EBUSY;
		goto unlock;
	}
	ret = ane_h16_enter_file(a, f, nonblock, &wake_held);
	if (ret)
		goto unlock;
	/* Waiting for the engine dropped f->lock: check again. */
	if (f->loading || READ_ONCE(f->sync_inflight)) {
		ret = -EBUSY;
		goto unlock_session;
	}
	if (f->program && ane_h16_program_lost(a->session, f->program) &&
	    !ane_h16_session_close(a->session, f->program)) {
		ane_h16_session_put(a->session, f->program);
		f->program = NULL;
	}
	if (f->program)
		ret = -EBUSY;
	else
		f->loading = true;
	if (!ret && a->drm.dev && pm_runtime_enabled(a->drm.dev))
		pm_runtime_mark_last_busy(a->drm.dev);
unlock_session:
	mutex_unlock(a->session->lock);
unlock:
	mutex_unlock(&f->lock);
	ane_h16_session_wake_put(a->session, &wake_held);
	return ret;
}

/*
 * Without DRM_ANE_H16_LOAD_SURFACES the caller has room for the legacy
 * surfaces only and expects exactly one output, whatever the engine allows.
 */
static int ane_h16_load_legacy(const struct ane_h16_hwx *hwx)
{
	unsigned int i, outputs = 0;

	if (hwx->surface_count > DRM_ANE_H16_SURFACES)
		return -ENOEXEC;
	for (i = 0; i < hwx->surface_count; i++)
		outputs += hwx->surfaces[i].direction == 2;
	return outputs == ANE_H16_LEGACY_OUTPUTS ? 0 : -ENOEXEC;
}

struct ane_h16_dmabuf {
	struct ane_h16_export *export;
	size_t size;
	bool writable;
};

static const struct dma_buf_ops ane_h16_dmabuf_rw_ops;
static const struct dma_buf_ops ane_h16_dmabuf_ro_ops;

static void ane_h16_release_external_surfaces(struct ane_h16_external_surface *ext,
					      unsigned int count)
{
	unsigned int i;

	if (!ext)
		return;
	for (i = 0; i < count; i++)
		ane_h16_export_put(ext[i].export);
	kfree(ext);
}

static int ane_h16_import_external_surfaces(struct ane_h16_accel *a,
					    const struct drm_ane_h16_load *args,
					    const struct ane_h16_hwx *hwx,
					    unsigned int bank_count,
					    struct ane_h16_external_surface **out,
					    unsigned int *out_count)
{
	const unsigned int expected = bank_count * hwx->surface_count;
	struct ane_h16_external_surface *ext;
	s32 *fds;
	unsigned int i, j;
	int ret = 0;

	if (!(args->flags & DRM_ANE_H16_LOAD_EXTERNAL_SURFACES))
		return 0;
	if (args->external_surface_count != expected)
		return -EINVAL;
	fds = memdup_array_user(u64_to_user_ptr(args->external_surfaces_ptr),
				expected, sizeof(*fds));
	if (IS_ERR(fds))
		return PTR_ERR(fds);
	ext = kcalloc(expected, sizeof(*ext), GFP_KERNEL);
	if (!ext) {
		kfree(fds);
		return -ENOMEM;
	}
	for (i = 0; i < expected; i++) {
		const struct ane_h16_hwx_surface *surf;
		struct ane_h16_dmabuf *d;
		struct ane_h16_export *e;
		struct dma_buf *dmabuf;
		bool fd_writable;

		if (fds[i] == -1)
			continue;
		if (fds[i] < -1) {
			ret = -EINVAL;
			break;
		}
		dmabuf = dma_buf_get(fds[i]);
		if (IS_ERR(dmabuf)) {
			ret = PTR_ERR(dmabuf);
			break;
		}
		if (dmabuf->ops != &ane_h16_dmabuf_rw_ops &&
		    dmabuf->ops != &ane_h16_dmabuf_ro_ops) {
			struct dma_buf_attachment *attach;
			struct sg_table *sgt;
			enum dma_data_direction dir;

			if (!a->drm.dev || !a->session || !a->session->ops ||
			    !a->session->ops->map_sgt || !a->session->ops->unmap_sgt) {
				dma_buf_put(dmabuf);
				ret = -EINVAL;
				break;
			}
			surf = &hwx->surfaces[i % hwx->surface_count];
			fd_writable = !!(dmabuf->file->f_mode & FMODE_WRITE);
			if (surf->direction == 2 && !fd_writable) {
				dma_buf_put(dmabuf);
				ret = -EACCES;
				break;
			}
			if (!dmabuf->size || dmabuf->size > ANE_H16_SURFACE_BYTES_MAX ||
			    !IS_ALIGNED(dmabuf->size, SZ_16K) ||
			    dmabuf->size < surf->allocation) {
				dma_buf_put(dmabuf);
				ret = -EINVAL;
				break;
			}
			for (j = 0; j < i; j++) {
				if (ext[j].export && ext[j].export->foreign &&
				    ext[j].export->foreign_dmabuf == dmabuf) {
					ret = -EINVAL;
					break;
				}
			}
			if (ret) {
				dma_buf_put(dmabuf);
				break;
			}
			dir = surf->direction == 2 ? DMA_BIDIRECTIONAL : DMA_TO_DEVICE;
			attach = dma_buf_attach(dmabuf, a->drm.dev);
			if (IS_ERR(attach)) {
				ret = PTR_ERR(attach);
				dma_buf_put(dmabuf);
				break;
			}
			sgt = dma_buf_map_attachment_unlocked(attach, dir);
			if (IS_ERR(sgt)) {
				ret = PTR_ERR(sgt);
				dma_buf_detach(dmabuf, attach);
				dma_buf_put(dmabuf);
				break;
			}
			e = kzalloc_obj(*e);
			if (!e) {
				dma_buf_unmap_attachment_unlocked(attach, sgt, dir);
				dma_buf_detach(dmabuf, attach);
				dma_buf_put(dmabuf);
				ret = -ENOMEM;
				break;
			}
			refcount_set(&e->ref, 1);
			e->session = a->session;
			e->write = surf->direction == 2;
			e->external = true;
			e->foreign = true;
			e->foreign_dmabuf = dmabuf;
			e->foreign_attach = attach;
			e->foreign_sgt = sgt;
			e->foreign_size = dmabuf->size;
			e->foreign_dir = dir;
			INIT_LIST_HEAD(&e->node);
			ext[i] = (struct ane_h16_external_surface) {
				.export = e,
				.writable = fd_writable,
			};
			continue;
		}
		d = dmabuf->priv;
		e = d ? d->export : NULL;
		if (!e || e->session != a->session ||
		    !ane_fw_surface_valid(&e->surface) ||
		    !IS_ALIGNED(e->surface.dva, SZ_16K) ||
		    !IS_ALIGNED(e->surface.size, SZ_16K)) {
			dma_buf_put(dmabuf);
			ret = -EINVAL;
			break;
		}
		surf = &hwx->surfaces[i % hwx->surface_count];
		fd_writable = d->writable && !!(dmabuf->file->f_mode & FMODE_WRITE);
		if (surf->direction == 2 && (!e->write || !fd_writable)) {
			dma_buf_put(dmabuf);
			ret = -EACCES;
			break;
		}
		if (e->surface.size < surf->allocation ||
		    d->size < surf->allocation) {
			dma_buf_put(dmabuf);
			ret = -EINVAL;
			break;
		}
		for (j = 0; j < i; j++) {
			if (ext[j].export == e) {
				ret = -EINVAL;
				break;
			}
		}
		if (ret) {
			dma_buf_put(dmabuf);
			break;
		}
		ane_h16_export_get(e);
		ext[i] = (struct ane_h16_external_surface) {
			.export = e,
			.writable = fd_writable,
		};
		dma_buf_put(dmabuf);
	}
	kfree(fds);
	if (ret) {
		ane_h16_release_external_surfaces(ext, expected);
		return ret;
	}
	*out = ext;
	*out_count = expected;
	return 0;
}

static int ane_h16_load_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	struct drm_ane_h16_load *args = data;
	struct ane_h16_hwx_snapshot *snapshot;
	void *aux[ANE_H16_AUX_COUNT] = {};
	size_t aux_size[ANE_H16_AUX_COUNT] = {};
	struct ane_h16_external_surface *ext_surfaces = NULL;
	unsigned int ext_count = 0;
	struct ane_h16_program *program = NULL;
	const bool nonblock = file->filp->f_flags & O_NONBLOCK;
	const bool has_ext = !!(args->flags & DRM_ANE_H16_LOAD_EXTERNAL_SURFACES);
	bool rpm_held = false, wake_held = false, woken = false, entered = false;
	unsigned int i, bank_count;
	int idx, ret;

	BUILD_BUG_ON(DRM_ANE_H16_SURFACES != ANE_H16_LEGACY_SURFACES);
	BUILD_BUG_ON(DRM_ANE_H16_SURFACES_MAX != ANE_H16_SURFACES_MAX);
	BUILD_BUG_ON(DRM_ANE_H16_MAX_BANKS != ANE_H16_MAX_BANKS);
	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	if ((args->flags & ~(DRM_ANE_H16_LOAD_SURFACES |
			     DRM_ANE_H16_LOAD_EXTERNAL_SURFACES)) ||
	    memchr_inv(args->reserved, 0, sizeof(args->reserved)) ||
	    args->bank_count > DRM_ANE_H16_MAX_BANKS ||
	    args->external_pad) {
		drm_dev_exit(idx);
		return -EINVAL;
	}
	bank_count = args->bank_count ? args->bank_count : 1;
	if (has_ext) {
		if (!args->external_surfaces_ptr ||
		    !args->external_surface_count ||
		    args->external_surface_count > bank_count * ane_h16_max_surfaces(a)) {
			drm_dev_exit(idx);
			return -EINVAL;
		}
	} else if (args->external_surfaces_ptr || args->external_surface_count) {
		drm_dev_exit(idx);
		return -EINVAL;
	}
	ret = ane_h16_load_admit(a, f, nonblock);
	drm_dev_exit(idx);
	if (ret)
		return ret;
	/* The parsed HWX it holds is too large for the stack. */
	snapshot = kzalloc_obj(*snapshot);
	if (!snapshot) {
		ret = -ENOMEM;
		mutex_lock(&f->lock);
		goto unlock;
	}
	/*
	 * No lock or DRM SRCU read-side section is held while user memory is
	 * read: faulting it in can wait for as long as whoever backs it likes,
	 * and mmap() of the node takes the file and node locks under the
	 * process mmap lock.
	 */
	ret = ane_h16_sections_copy(args, aux, aux_size);
	if (!ret)
		ret = ane_h16_hwx_snapshot_from_user(u64_to_user_ptr(args->hwx_ptr),
						     args->hwx_size, snapshot);
	if (!ret && !(args->flags & DRM_ANE_H16_LOAD_SURFACES))
		ret = ane_h16_load_legacy(&snapshot->info);
	if (!ret && has_ext)
		ret = ane_h16_import_external_surfaces(a, args, &snapshot->info,
						       bank_count, &ext_surfaces,
						       &ext_count);
	if (ret) {
		mutex_lock(&f->lock);
		goto unlock;
	}
	if (!drm_dev_enter(drm, &idx)) {
		ret = -ENODEV;
		mutex_lock(&f->lock);
		goto unlock;
	}
	entered = true;
	/*
	 * Enter the session first so O_NONBLOCK sees -EAGAIN during sleep or
	 * suspend transitions and blocking callers never carry an RPM reference
	 * into the freezable sleep wait. Once active under a->lock, pin runtime
	 * PM awake across ane_h16_session_load_unlocked(), which drops a->lock
	 * while validating and mapping the HWX.
	 */
	for (;;) {
		mutex_lock(&f->lock);
		ret = ane_h16_enter(a, nonblock, woken);
		if (ret == -EINPROGRESS) {
			mutex_unlock(&f->lock);
			ret = ane_h16_wait_awake(a, &wake_held);
			if (ret) {
				mutex_lock(&f->lock);
				goto unlock;
			}
			woken = true;
			continue;
		}
		if (ret)
			goto unlock;
		ret = ane_h16_rpm_pin(a, nonblock);
		if (ret != -EINPROGRESS)
			break;
		mutex_unlock(a->session->lock);
		mutex_unlock(&f->lock);
		ane_h16_session_wake_put(a->session, &wake_held);
		ret = ane_h16_rpm_settle(a);
		if (ret) {
			mutex_lock(&f->lock);
			goto unlock;
		}
	}
	if (ret < 0) {
		mutex_unlock(a->session->lock);
		goto unlock;
	}
	rpm_held = ret > 0;
	/* Only this LOAD sets the program while the file is loading. */
	ret = ane_h16_session_load_external_unlocked(a->session, snapshot,
						     (const void *const *)aux,
						     aux_size, bank_count,
						     ext_surfaces, ext_count,
						     &program);
	if (!ret) {
		const struct ane_h16_hwx *hwx = &program->hwx;

		f->program = program;
		args->surface_count = program->resource_count;
		for (i = 0; i < ANE_H16_SURFACES_MAX; i++) {
			u64 size = i < program->resource_count ?
				program->resources[i].buffer.size : 0;
			u32 direction = i < program->resource_count ?
				hwx->surfaces[i].direction : 0;

			if (i < DRM_ANE_H16_SURFACES) {
				args->surface_size[i] = size;
				args->surface_direction[i] = direction;
			} else {
				args->ext_surface_size[i - DRM_ANE_H16_SURFACES] = size;
				args->ext_surface_direction[i - DRM_ANE_H16_SURFACES] = direction;
			}
		}
	}
	mutex_unlock(a->session->lock);
unlock:
	f->loading = false;
	mutex_unlock(&f->lock);
	ane_h16_session_wake_put(a->session, &wake_held);
	if (rpm_held) {
		pm_runtime_mark_last_busy(a->drm.dev);
		pm_runtime_put_autosuspend(a->drm.dev);
	}
	if (entered)
		drm_dev_exit(idx);
	ane_h16_release_external_surfaces(ext_surfaces, ext_count);
	/* Release the imported HWX snapshot outside all driver locks. */
	if (snapshot && snapshot->bytes)
		ane_h16_hwx_snapshot_destroy(snapshot);
	kfree(snapshot);
	for (i = 0; i < ANE_H16_AUX_COUNT; i++)
		kfree(aux[i]);
	return ret;
}

/*
 * The user memory of one EXECUTE buffer, taken before any driver lock: its
 * pages pinned, or, where they cannot be pinned (VM_PFNMAP and VM_IO
 * mappings, such as a GEM-shmem or dma-buf heap mmap), a kernel bounce copy.
 * Faulting user memory in can wait for as long as whoever backs it likes, and
 * mmap() of the node takes the file and node locks under the process mmap
 * lock, so no lock of ours is held then. Under the node lock the request
 * copies through the kernel mapping of the pinned pages or the bounce copy,
 * neither of which faults; a bounced output goes back to user memory after
 * both locks are dropped.
 */
struct ane_h16_user_buffer {
	struct page **pages;
	void *bounce;
	u64 ptr;
	unsigned int count;
	size_t offset;
	size_t size;
	bool write, dirty;
};

static int ane_h16_user_pin(struct ane_h16_user_buffer *u, u64 ptr, size_t size, bool write)
{
	int ret;

	*u = (struct ane_h16_user_buffer) {
		.offset = offset_in_page(ptr),
		.size = size,
		.write = write,
	};
	/* At most INT_MAX pages, checked before the page count can wrap. */
	if (!size || ptr + size < ptr || size > (size_t)INT_MAX * PAGE_SIZE - u->offset)
		return -EFAULT;
	u->count = DIV_ROUND_UP(u->offset + size, PAGE_SIZE);
	u->pages = kvmalloc_array(u->count, sizeof(*u->pages), GFP_KERNEL);
	if (!u->pages)
		return -ENOMEM;
	ret = pin_user_pages_fast(ptr & PAGE_MASK, u->count, write ? FOLL_WRITE : 0, u->pages);
	if (ret == u->count)
		return 0;
	if (ret > 0)
		unpin_user_pages(u->pages, ret);
	kvfree(u->pages);
	u->pages = NULL;
	return ret < 0 ? ret : -EFAULT;
}

static void ane_h16_user_unpin(struct ane_h16_user_buffer *u)
{
	if (!u->pages)
		return;
	unpin_user_pages_dirty_lock(u->pages, u->count, u->dirty);
	kvfree(u->pages);
	u->pages = NULL;
}

/*
 * Whether [ptr, ptr + size) is completely mapped with the requested access
 * and reaches a VM_PFNMAP or VM_IO mapping, whose pages cannot be pinned.
 */
static bool ane_h16_user_unpinnable(u64 ptr, size_t size, bool write)
{
	struct mm_struct *mm = current->mm;
	struct vm_area_struct *vma;
	unsigned long need = write ? VM_WRITE : VM_READ;
	u64 addr = ptr, end = ptr + size;
	bool unpinnable = false;

	if (!mm || !size || end < ptr)
		return false;
	mmap_read_lock(mm);
	while (addr < end) {
		vma = find_vma(mm, addr);
		if (!vma || vma->vm_start > addr || !(vma->vm_flags & need)) {
			unpinnable = false;
			break;
		}
		if (vma->vm_flags & (VM_PFNMAP | VM_IO))
			unpinnable = true;
		addr = vma->vm_end;
	}
	mmap_read_unlock(mm);
	return unpinnable;
}

/* A kernel copy of the buffer; an input is read into it now. */
static int ane_h16_user_bounce(struct ane_h16_user_buffer *u, u64 ptr, size_t size, bool write)
{
	*u = (struct ane_h16_user_buffer) { .size = size, .write = write };
	u->bounce = kvmalloc(size, GFP_KERNEL_ACCOUNT);
	if (!u->bounce)
		return -ENOMEM;
	u->ptr = ptr;
	if (!write && copy_from_user(u->bounce, u64_to_user_ptr(ptr), size)) {
		kvfree(u->bounce);
		u->bounce = NULL;
		return -EFAULT;
	}
	return 0;
}

/*
 * Take one buffer with no lock held: pin it, or bounce it when it lies in a
 * mapping whose pages cannot be pinned. An input is read into the bounce copy
 * now, and fails here as copy_from_user() would; an output is written back by
 * ane_h16_user_put(). Unmapped memory and read-only outputs still fail here.
 */
static int ane_h16_user_get(struct ane_h16_user_buffer *u, u64 ptr, size_t size, bool write)
{
	int ret = ane_h16_user_pin(u, ptr, size, write);

	if (ret != -EFAULT || !ane_h16_user_unpinnable(ptr, size, write))
		return ret;
	return ane_h16_user_bounce(u, ptr, size, write);
}

/* Release one buffer after both locks are dropped; a bounced output goes back now. */
static int ane_h16_user_put(struct ane_h16_user_buffer *u)
{
	int ret = 0;

	if (!u->bounce) {
		ane_h16_user_unpin(u);
		return 0;
	}
	if (u->dirty && copy_to_user(u64_to_user_ptr(u->ptr), u->bounce, u->size))
		ret = -EFAULT;
	kvfree(u->bounce);
	u->bounce = NULL;
	return ret;
}

/*
 * Copy between cpu and the pinned pages or the bounce copy. It cannot fault:
 * safe under the node lock.
 */
static void ane_h16_user_copy(struct ane_h16_user_buffer *u, void *cpu, bool to_user)
{
	size_t done = 0, offset = u->offset;
	unsigned int i;

	if (u->bounce) {
		if (to_user)
			memcpy(u->bounce, cpu, u->size);
		else
			memcpy(cpu, u->bounce, u->size);
		u->dirty |= to_user;
		return;
	}
	for (i = 0; i < u->count; i++) {
		size_t n = min_t(size_t, PAGE_SIZE - offset, u->size - done);
		u8 *page = kmap_local_page(u->pages[i]);

		if (to_user) {
			memcpy(page + offset, (u8 *)cpu + done, n);
			flush_dcache_page(u->pages[i]);
		} else {
			memcpy((u8 *)cpu + done, page + offset, n);
		}
		kunmap_local(page);
		done += n;
		offset = 0;
	}
	if (to_user)
		u->dirty = true;
}

/* The loaded program still takes these buffers, as they were pinned. */
static int ane_h16_exec_fits(struct ane_h16_accel_file *f, u32 count, bool in_place,
			     const struct drm_ane_h16_buffer *buffers,
			     const struct ane_h16_user_buffer *user)
{
	struct ane_h16_program *p = f->program;
	unsigned int i;

	if (!p || count != p->resource_count)
		return -EINVAL;
	for (i = 0; i < count && !in_place; i++) {
		bool write = p->resources[i].permissions == 2;

		if (buffers[i].size != p->resources[i].buffer.size || user[i].write != write)
			return -EINVAL;
		if (!p->surfaces[i] || !p->surfaces[i]->cpu)
			return -EOPNOTSUPP;
		if (!write && (p->ext_ro & BIT(i)))
			return -EACCES;
	}
	return 0;
}

static struct dma_fence *ane_h16_get_bank_pending(struct ane_h16_accel_file *f,
						  unsigned int bank)
{
	struct dma_fence *prev;
	unsigned long flags;

	spin_lock_irqsave(&f->sync_lock, flags);
	prev = f->bank_last_fence[bank] ? dma_fence_get(f->bank_last_fence[bank]) : NULL;
	spin_unlock_irqrestore(&f->sync_lock, flags);
	if (prev && dma_fence_is_signaled(prev)) {
		dma_fence_put(prev);
		return NULL;
	}
	return prev;
}

/* Caller holds s->lock. Returns the first unsignaled shared-surface fence, if any. */
static struct dma_fence *ane_h16_get_surface_pending(struct ane_h16_program *p,
						     unsigned int bank)
{
	unsigned int i;

	for (i = 0; i < p->resource_count; i++) {
		struct ane_h16_export *e = ane_h16_program_export(p, bank, i);
		struct dma_fence *ef;

		if (!e || !e->last_fence)
			continue;
		ef = e->last_fence;
		if (dma_fence_is_signaled(ef)) {
			e->last_fence = NULL;
			dma_fence_put(ef);
			continue;
		}
		return dma_fence_get(ef);
	}
	return NULL;
}

static int ane_h16_wait_bank_fence(struct dma_fence *prev, bool nonblock)
{
	int ret;

	if (!prev)
		return 0;
	if (nonblock) {
		dma_fence_enable_signaling(prev);
		ret = dma_fence_is_signaled(prev) ? 0 : -EAGAIN;
	} else {
		ret = dma_fence_wait(prev, true);
	}
	dma_fence_put(prev);
	return ret;
}

static int ane_h16_wait_bank_idle(struct ane_h16_accel_file *f,
				  unsigned int bank, bool nonblock)
{
	return ane_h16_wait_bank_fence(ane_h16_get_bank_pending(f, bank), nonblock);
}

static const char *ane_h16_fence_driver_name(struct dma_fence *fence)
{
	return "ane";
}

static const char *ane_h16_fence_timeline_name(struct dma_fence *fence)
{
	return "ane-h16-exec";
}

static const struct dma_fence_ops ane_h16_fence_ops = {
	.get_driver_name = ane_h16_fence_driver_name,
	.get_timeline_name = ane_h16_fence_timeline_name,
};

struct ane_h16_blocking_fence {
	struct dma_fence fence;
	spinlock_t lock;	/* protects @fence */
};

static_assert(offsetof(struct ane_h16_blocking_fence, fence) == 0);

struct ane_h16_foreign_resv_set {
	struct dma_resv *resvs[ANE_H16_SURFACES_MAX];
	bool is_output[ANE_H16_SURFACES_MAX];
	struct dma_fence *fences[ANE_H16_SURFACES_MAX];
	struct ww_acquire_ctx ticket;
	unsigned int count;
	bool locked;
};

static void ane_h16_foreign_resv_collect(struct ane_h16_foreign_resv_set *set,
					 struct ane_h16_program *p,
					 unsigned int bank)
{
	const struct ane_h16_resource *res = ane_h16_program_resources(p, bank);
	unsigned int i, j;

	set->count = 0;
	set->locked = false;
	if (!res)
		return;
	for (i = 0; i < p->resource_count; i++) {
		struct ane_h16_export *e = ane_h16_program_export(p, bank, i);
		bool is_out = res[i].permissions == 2;
		struct dma_resv *resv;

		if (!e || !e->foreign || !e->foreign_dmabuf)
			continue;
		resv = e->foreign_dmabuf->resv;
		for (j = 0; j < set->count; j++) {
			if (set->resvs[j] == resv) {
				set->is_output[j] |= is_out;
				break;
			}
		}
		if (j == set->count) {
			set->resvs[set->count] = resv;
			set->is_output[set->count] = is_out;
			set->fences[set->count] = NULL;
			set->count++;
		}
	}
}

static void ane_h16_foreign_resv_unlock(struct ane_h16_foreign_resv_set *set)
{
	unsigned int i;

	if (!set->locked)
		return;
	for (i = 0; i < set->count; i++)
		dma_resv_unlock(set->resvs[i]);
	ww_acquire_fini(&set->ticket);
	set->locked = false;
}

static void ane_h16_foreign_resv_put_fences(struct ane_h16_foreign_resv_set *set)
{
	unsigned int i;

	for (i = 0; i < set->count; i++) {
		dma_fence_put(set->fences[i]);
		set->fences[i] = NULL;
	}
	if (!set->locked)
		set->count = 0;
}

/*
 * Acquire all distinct foreign dma-buf reservation locks with a wound-wait
 * ticket, reserve one completion-fence slot in each, and snapshot prior
 * conflicting exporter fences. Called under f->lock and strictly BEFORE
 * acquiring s->lock so reclaim-capable allocations happen outside s->lock and
 * every submit (async or blocking) orders foreign reservations and session
 * state together under strict two-phase locking.
 */
static int ane_h16_foreign_resv_lock_prepare(struct ane_h16_foreign_resv_set *set,
					     bool nonblock)
{
	unsigned int i, j;
	int contended = -1, ret = 0;

	if (!set->count)
		return 0;

	ww_acquire_init(&set->ticket, &reservation_ww_class);
	if (nonblock) {
		for (i = 0; i < set->count; i++) {
			if (!ww_mutex_trylock(&set->resvs[i]->lock,
					      &set->ticket)) {
				for (j = 0; j < i; j++)
					dma_resv_unlock(set->resvs[j]);
				ww_acquire_fini(&set->ticket);
				return -EAGAIN;
			}
		}
	} else {
retry:
		for (i = 0; i < set->count; i++) {
			if ((int)i == contended)
				continue;
			ret = dma_resv_lock_interruptible(set->resvs[i],
							  &set->ticket);
			if (ret == -EDEADLK) {
				for (j = 0; j < i; j++)
					dma_resv_unlock(set->resvs[j]);
				if (contended > (int)i)
					dma_resv_unlock(set->resvs[contended]);
				ret = dma_resv_lock_slow_interruptible(set->resvs[i],
								       &set->ticket);
				if (ret) {
					ww_acquire_fini(&set->ticket);
					return ret == -EINTR ? -ERESTARTSYS : ret;
				}
				contended = i;
				goto retry;
			}
			if (ret) {
				for (j = 0; j < i; j++)
					dma_resv_unlock(set->resvs[j]);
				if (contended > (int)i)
					dma_resv_unlock(set->resvs[contended]);
				ww_acquire_fini(&set->ticket);
				return ret == -EINTR ? -ERESTARTSYS : ret;
			}
		}
	}
	ww_acquire_done(&set->ticket);
	set->locked = true;

	for (i = 0; i < set->count; i++) {
		ret = dma_resv_reserve_fences(set->resvs[i], 1);
		if (ret)
			goto err_unlock;
	}
	for (i = 0; i < set->count; i++) {
		enum dma_resv_usage wait_usage = set->is_output[i] ?
			DMA_RESV_USAGE_READ : DMA_RESV_USAGE_WRITE;

		ret = dma_resv_get_singleton(set->resvs[i], wait_usage,
					     &set->fences[i]);
		if (ret)
			goto err_unlock;
	}
	return 0;

err_unlock:
	ane_h16_foreign_resv_unlock(set);
	ane_h16_foreign_resv_put_fences(set);
	return ret;
}

static struct dma_fence *
ane_h16_foreign_resv_first_pending(struct ane_h16_foreign_resv_set *set,
				   bool nonblock)
{
	unsigned int i;

	for (i = 0; i < set->count; i++) {
		struct dma_fence *f = set->fences[i];

		if (!f)
			continue;
		if (nonblock)
			dma_fence_enable_signaling(f);
		if (!dma_fence_is_signaled(f)) {
			set->fences[i] = NULL;
			return f;
		}
	}
	return NULL;
}

static void ane_h16_foreign_resv_publish(struct ane_h16_foreign_resv_set *set,
					 struct dma_fence *fence)
{
	unsigned int i;

	for (i = 0; i < set->count; i++) {
		enum dma_resv_usage sig_usage = set->is_output[i] ?
			DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;

		dma_resv_add_fence(set->resvs[i], fence, sig_usage);
	}
}

static struct dma_fence *ane_h16_check_pending_fence(struct dma_fence *prev,
						     bool nonblock)
{
	if (!prev)
		return NULL;
	if (nonblock) {
		dma_fence_enable_signaling(prev);
		if (dma_fence_is_signaled(prev)) {
			dma_fence_put(prev);
			return NULL;
		}
	}
	return prev;
}

static int ane_h16_exec_sync_blocking(struct drm_device *drm,
				      struct ane_h16_accel_file *f,
				      u32 count, unsigned int bank,
				      bool nonblock,
				      struct dma_fence *in_fence);

static int ane_h16_exec_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	struct drm_ane_h16_exec *args = data;
	struct drm_ane_h16_buffer *buffers = NULL;
	struct ane_h16_user_buffer *user = NULL;
	struct ane_h16_program *p;
	u64 start, locked, copied, done;
	bool wake_held = false;
	unsigned int i;
	int idx, ret = 0;

	const bool in_place = args->flags & DRM_ANE_H16_EXEC_IN_PLACE;
	const bool nonblock = file->filp->f_flags & O_NONBLOCK;

	if (drm_dev_is_unplugged(drm))
		return -ENODEV;
	if ((args->flags & ~DRM_ANE_H16_EXEC_IN_PLACE) || !args->count ||
	    args->count > ane_h16_max_surfaces(a) || (in_place && args->buffers_ptr))
		return -EINVAL;
	if (in_place)
		return ane_h16_exec_sync_blocking(drm, f, args->count, 0,
						  nonblock, NULL);
	/*
	 * Sized by the bounded count before any lock is taken, and checked
	 * against the loaded program below. Copy mode rejects foreign surfaces
	 * because they have no kernel CPU mapping.
	 */
	buffers = memdup_array_user(u64_to_user_ptr(args->buffers_ptr), args->count,
				    sizeof(*buffers));
	if (IS_ERR(buffers))
		return PTR_ERR(buffers);
	user = kvcalloc(args->count, sizeof(*user), GFP_KERNEL);
	if (!user) {
		kfree(buffers);
		return -ENOMEM;
	}
	ret = ane_h16_wait_bank_idle(f, 0, nonblock);
	if (ret)
		goto out;
	start = ktime_get_ns();
	/*
	 * Copy-mode requests check buffers against the loaded program and pin
	 * user memory unlocked.
	 */
	ret = ane_h16_file_lock(f, nonblock);
	if (ret)
		goto out;
	p = f->program;
	if (!p || args->count != p->resource_count)
		ret = -EINVAL;
	for (i = 0; i < args->count && !ret; i++) {
		if (buffers[i].size != p->resources[i].buffer.size)
			ret = -EINVAL;
		else if (!p->surfaces[i] || !p->surfaces[i]->cpu)
			ret = -EOPNOTSUPP;
		else if (p->resources[i].permissions == 1 && (p->ext_ro & BIT(i)))
			ret = -EACCES;
		user[i].write = p->resources[i].permissions == 2;
	}
	mutex_unlock(&f->lock);
	if (ret)
		goto out;
	for (i = 0; i < args->count; i++) {
		ret = ane_h16_user_get(&user[i], buffers[i].ptr, buffers[i].size,
				       user[i].write);
		if (ret)
			goto unpin;
	}
retry_dev:
	if (!drm_dev_enter(drm, &idx)) {
		ret = -ENODEV;
		goto unpin;
	}
	/*
	 * Checked before entering, so a request the program no longer fits
	 * never wakes the engine, and again after: entering may drop f->lock
	 * to wait for it. A blocking acquire that meets system sleep drops
	 * every lock to wait it out, then starts over.
	 */
	for (;;) {
		struct dma_fence *prev;

		ret = ane_h16_file_lock(f, nonblock);
		if (ret)
			goto exit_dev;
		ret = ane_h16_exec_fits(f, args->count, false, buffers, user);
		if (!ret)
			ret = ane_h16_enter_file(a, f, nonblock, &wake_held);
		if (ret)
			goto unlock_file;
		ret = ane_h16_exec_fits(f, args->count, false, buffers, user);
		if (ret)
			goto unlock;
		p = f->program;
		if (p->closed) {
			ret = -EINVAL;
			goto unlock;
		}
		prev = ane_h16_get_bank_pending(f, 0);
		if (!prev)
			prev = ane_h16_get_surface_pending(p, 0);
		if (prev) {
			mutex_unlock(a->session->lock);
			mutex_unlock(&f->lock);
			ane_h16_session_wake_put(a->session, &wake_held);
			drm_dev_exit(idx);
			ret = ane_h16_wait_bank_fence(prev, nonblock);
			if (ret)
				goto unpin;
			goto retry_dev;
		}
		ret = ane_h16_session_acquire(a->session, p, nonblock);
		if (ret != -EINPROGRESS)
			break;
		mutex_unlock(a->session->lock);
		mutex_unlock(&f->lock);
		ret = ane_h16_wait_awake(a, &wake_held);
		if (ret)
			goto exit_dev;
	}
	if (ret)
		goto unlock;
	locked = ktime_get_ns();
	/* This program's shared surfaces are ours through the final copy-out. */
	for (i = 0; i < args->count; i++) {
		if (p->resources[i].permissions == 1)
			ane_h16_user_copy(&user[i], p->surfaces[i]->cpu, false);
	}
	ane_h16_session_sync(a->session, p, true);
	copied = ktime_get_ns();
	ret = ane_h16_session_run(a->session, p);
	if (ret)
		goto release;
	done = ktime_get_ns();
	ane_h16_session_sync(a->session, p, false);
	for (i = 0; i < args->count; i++)
		if (p->resources[i].permissions == 2)
			ane_h16_user_copy(&user[i], p->surfaces[i]->cpu, true);
	if (!ret) {
		u64 end = ktime_get_ns();
		const u64 *ns = a->session->timing.ns;

		ane_h16_session_account(a->session, locked - start, copied - locked, end - done,
					end - start);
		drm_dbg_driver(drm,
			       "EXECUTE us: lock %llu in %llu prep %llu open %llu ack %llu report %llu done %llu close %llu fin %llu out %llu fw %llu all %llu polls %llu\n",
			       div_u64(locked - start, 1000),
			       div_u64(copied - locked, 1000),
			       div_u64(ns[ANE_H16_T_PREPARE], 1000),
			       div_u64(ns[ANE_H16_T_GATE_OPEN], 1000),
			       div_u64(ns[ANE_H16_T_SUBMIT_ACK], 1000),
			       div_u64(ns[ANE_H16_T_ACK_REPORT], 1000),
			       div_u64(ns[ANE_H16_T_REPORT_DONE], 1000),
			       div_u64(ns[ANE_H16_T_GATE_CLOSE], 1000),
			       div_u64(ns[ANE_H16_T_FINISH], 1000),
			       div_u64(end - done, 1000),
			       div_u64(ns[ANE_H16_T_FIRMWARE], 1000),
			       div_u64(end - start, 1000), a->session->timing.polls);
	}
release:
	ane_h16_session_release(a->session, p);
unlock:
	mutex_unlock(a->session->lock);
unlock_file:
	mutex_unlock(&f->lock);
exit_dev:
	ane_h16_session_wake_put(a->session, &wake_held);
	drm_dev_exit(idx);
unpin:
	for (i = 0; i < args->count; i++) {
		int put = ane_h16_user_put(&user[i]);

		if (put && !ret)
			ret = put;
	}
out:
	kfree(buffers);
	kvfree(user);
	return ret;
}

static void ane_h16_vm_open(struct vm_area_struct *vma)
{
	ane_h16_export_get(vma->vm_private_data);
}

static void ane_h16_vm_close(struct vm_area_struct *vma)
{
	ane_h16_export_put(vma->vm_private_data);
}

static const struct vm_operations_struct ane_h16_vm_ops = {
	.open = ane_h16_vm_open,
	.close = ane_h16_vm_close,
};

/*
 * Map a prefix of surface i of the file's program at DRM_ANE_H16_MMAP_OFFSET(i).
 * Inputs may be written, outputs only read. The pages are the surface's own,
 * held by the mapping (struct ane_h16_export) until it is gone.
 *
 * VFS calls ->mmap() with current->mm->mmap_lock held for writing, so this
 * path never waits for a parked engine to boot, for system sleep, or on
 * contended file/session locks: freezing here can deadlock the freezer against
 * another thread blocked on mmap_lock, and waiting behind a wake blocks other
 * threads in the same process. When the engine is parked, asleep, or busy it
 * schedules an asynchronous wake if appropriate and returns -EAGAIN.
 */
static int ane_h16_mmap_entered(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *file = filp->private_data;
	struct ane_h16_accel *a = to_h16_accel(file->minor->dev);
	struct ane_h16_accel_file *f = file->driver_priv;
	const u64 offset = (u64)vma->vm_pgoff << PAGE_SHIFT;
	const unsigned long pages = vma_pages(vma);
	struct ane_h16_export *e = NULL, *pre;
	struct ane_h16_program *p;
	unsigned long n, i;
	struct page **list;
	unsigned int index;
	bool input = false;
	int ret;

	/*
	 * Surfaces are 16 KiB blocks of order-0 pages only with 16 KiB pages;
	 * a smaller page would map the tail pages of a higher-order block.
	 */
	if (PAGE_SIZE != SZ_16K)
		return -EOPNOTSUPP;
	if (!pages || offset & GENMASK_ULL(31, 0) || offset >> 32 < 1 ||
	    offset >> 32 > ane_h16_max_surfaces(a) || (vma->vm_flags & VM_EXEC))
		return -EINVAL;
	index = (offset >> 32) - 1;
	pre = kzalloc_obj(*pre);
	if (!pre)
		return -ENOMEM;
	ret = ane_h16_file_lock(f, true);
	if (ret) {
		kfree(pre);
		return ret;
	}
	p = f->program;
	if (!p || p->closed || index >= p->resource_count ||
	    !p->surfaces[index] || !p->surfaces[index]->cpu ||
	    pages > DIV_ROUND_UP(p->resources[index].buffer.size, PAGE_SIZE) ||
	    pages > p->surfaces[index]->size >> PAGE_SHIFT ||
	    ((vma->vm_flags & VM_WRITE) &&
	     (p->resources[index].permissions != 1 || (p->ext_ro & BIT(index))))) {
		mutex_unlock(&f->lock);
		kfree(pre);
		return -EINVAL;
	}
	ret = ane_h16_enter(a, true, false);
	if (ret) {
		mutex_unlock(&f->lock);
		kfree(pre);
		return ret;
	}
	input = p->resources[index].permissions == 1 && !(p->ext_ro & BIT(index));
	ret = ane_h16_session_export_with(a->session, p, index, &pre, &e);
	mutex_unlock(a->session->lock);
	mutex_unlock(&f->lock);
	kfree(pre);
	if (ret)
		return ret;

	if (!e->surface.cpu || !is_vmalloc_addr(e->surface.cpu)) {
		ane_h16_export_put(e);
		return -EINVAL;
	}
	list = kvmalloc_array(pages, sizeof(*list), GFP_KERNEL);
	if (!list) {
		ane_h16_export_put(e);
		return -ENOMEM;
	}
	for (i = 0; i < pages; i++) {
		list[i] = vmalloc_to_page(e->surface.cpu + i * PAGE_SIZE);
		if (!list[i]) {
			kvfree(list);
			ane_h16_export_put(e);
			return -EINVAL;
		}
	}
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	vm_flags_clear(vma, VM_MAYEXEC);
	if (!input)
		vm_flags_clear(vma, VM_MAYWRITE);
	vma->vm_private_data = e;
	vma->vm_ops = &ane_h16_vm_ops;
	n = pages;
	ret = vm_insert_pages(vma, vma->vm_start, list, &n);
	kvfree(list);
	if (ret) {
		/* The failed mmap is unmapped without our close: drop the reference here. */
		vma->vm_ops = NULL;
		vma->vm_private_data = NULL;
		ane_h16_export_put(e);
	}
	return ret;
}

static int ane_h16_mmap(struct file *filp, struct vm_area_struct *vma)
{
	struct drm_file *file = filp->private_data;
	struct drm_device *drm = file->minor->dev;
	int idx, ret;

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	ret = ane_h16_mmap_entered(filp, vma);
	drm_dev_exit(idx);
	return ret;
}

static int ane_h16_exec_in_place(struct ane_h16_accel *a,
				 struct ane_h16_accel_file *f,
				 u32 count, unsigned int bank,
				 bool nonblock,
				 struct dma_fence **wait_fence)
{
	struct ane_h16_foreign_resv_set resv_set = {};
	struct ane_h16_blocking_fence *bf = NULL;
	struct ane_h16_program *p;
	struct dma_fence *prev;
	u64 start, locked, copied, done;
	bool wake_held = false, woken = false;
	bool bf_published = false, signalling_cookie = false;
	int ret = 0;

	if (bank >= ANE_H16_MAX_BANKS)
		return -EINVAL;
	start = ktime_get_ns();
	for (;;) {
		ret = ane_h16_file_lock(f, nonblock);
		if (ret)
			goto out;
		p = f->program;
		if (!p || p->closed || count != p->resource_count ||
		    bank >= ane_h16_program_banks(p)) {
			ret = -EINVAL;
			goto unlock_file;
		}
		prev = ane_h16_check_pending_fence(ane_h16_get_bank_pending(f, bank),
						   nonblock);
		if (prev) {
			if (!nonblock && wait_fence)
				*wait_fence = prev;
			else
				dma_fence_put(prev);
			ret = -EAGAIN;
			goto unlock_file;
		}
		ane_h16_foreign_resv_collect(&resv_set, p, bank);
		if (resv_set.count) {
			if (!bf) {
				bf = kzalloc_obj(*bf);
				if (!bf) {
					ret = -ENOMEM;
					goto unlock_file;
				}
			}
			ret = ane_h16_foreign_resv_lock_prepare(&resv_set,
								nonblock);
			if (ret)
				goto unlock_file;
			prev = ane_h16_foreign_resv_first_pending(&resv_set,
								  nonblock);
			if (prev) {
				ane_h16_foreign_resv_unlock(&resv_set);
				mutex_unlock(&f->lock);
				ane_h16_foreign_resv_put_fences(&resv_set);
				if (!nonblock && wait_fence)
					*wait_fence = prev;
				else
					dma_fence_put(prev);
				ret = -EAGAIN;
				goto out;
			}
		}
		ret = ane_h16_enter(a, nonblock, woken);
		if (ret == -EINPROGRESS) {
			ane_h16_foreign_resv_unlock(&resv_set);
			mutex_unlock(&f->lock);
			ane_h16_foreign_resv_put_fences(&resv_set);
			ret = ane_h16_wait_awake(a, &wake_held);
			if (ret)
				goto out;
			woken = true;
			continue;
		}
		if (ret)
			goto unlock_resv;
		if (p->closed || bank >= ane_h16_program_banks(p)) {
			ret = -EINVAL;
			goto unlock;
		}
		prev = ane_h16_check_pending_fence(ane_h16_get_bank_pending(f, bank),
						   nonblock);
		if (!prev)
			prev = ane_h16_check_pending_fence(ane_h16_get_surface_pending(p, bank),
							   nonblock);
		if (prev) {
			mutex_unlock(a->session->lock);
			ane_h16_foreign_resv_unlock(&resv_set);
			mutex_unlock(&f->lock);
			ane_h16_foreign_resv_put_fences(&resv_set);
			if (!nonblock && wait_fence)
				*wait_fence = prev;
			else
				dma_fence_put(prev);
			ret = -EAGAIN;
			goto out;
		}
		if (resv_set.count) {
			/*
			 * Never sleep inside acquire while holding foreign
			 * dma_resv locks: try nonblocking acquire first, then
			 * drop s->lock and dma_resv locks before waiting on
			 * s->wake or system sleep.
			 */
			ret = ane_h16_session_acquire_bank(a->session, p, bank,
							   true);
			if (ret != -EAGAIN || nonblock)
				break;
			mutex_unlock(a->session->lock);
			ane_h16_foreign_resv_unlock(&resv_set);
			ane_h16_foreign_resv_put_fences(&resv_set);
			if (READ_ONCE(a->session->asleep) ||
			    READ_ONCE(a->session->parked)) {
				mutex_unlock(&f->lock);
				ret = ane_h16_wait_awake(a, &wake_held);
				if (ret)
					goto out;
				woken = true;
				continue;
			}
			ret = ane_h16_session_wait_available_bank(a->session, p,
								  bank);
			mutex_unlock(&f->lock);
			if (ret)
				goto out;
			woken = true;
			continue;
		}
		ret = ane_h16_session_acquire_bank(a->session, p, bank, nonblock);
		if (ret != -EINPROGRESS)
			break;
		/* System sleep: wait it out with no lock held, then start over. */
		mutex_unlock(a->session->lock);
		mutex_unlock(&f->lock);
		ret = ane_h16_wait_awake(a, &wake_held);
		if (ret)
			goto out;
		woken = true;
	}
	if (ret)
		goto unlock;
	if (resv_set.count) {
		spin_lock_init(&bf->lock);
		dma_fence_init(&bf->fence, &ane_h16_fence_ops, &bf->lock,
			       dma_fence_context_alloc(1), 1);
		signalling_cookie = dma_fence_begin_signalling();
		ane_h16_foreign_resv_publish(&resv_set, &bf->fence);
		bf_published = true;
		ane_h16_foreign_resv_unlock(&resv_set);
	}
	locked = ktime_get_ns();
	ane_h16_session_sync_bank(a->session, p, bank, true);
	copied = ktime_get_ns();
	if (bf_published)
		a->session->transport->no_reclaim++;
	ret = ane_h16_session_run_bank(a->session, p, bank);
	if (bf_published)
		a->session->transport->no_reclaim--;
	if (ret)
		goto release;
	done = ktime_get_ns();
	ane_h16_session_sync_bank(a->session, p, bank, false);
	ane_h16_session_account(a->session, locked - start, copied - locked,
				ktime_get_ns() - done, ktime_get_ns() - start);
release:
	ane_h16_session_release_bank(a->session, p, bank);
	if (bf_published) {
		if (ret < 0)
			dma_fence_set_error(&bf->fence, ret);
		dma_fence_signal(&bf->fence);
		dma_fence_end_signalling(signalling_cookie);
	}
unlock:
	mutex_unlock(a->session->lock);
unlock_resv:
	ane_h16_foreign_resv_unlock(&resv_set);
unlock_file:
	mutex_unlock(&f->lock);
out:
	if (bf_published)
		dma_fence_put(&bf->fence);
	else
		kfree(bf);
	ane_h16_foreign_resv_put_fences(&resv_set);
	ane_h16_session_wake_put(a->session, &wake_held);
	return ret;
}

static struct sg_table *ane_h16_dmabuf_build_sgt(struct ane_h16_dmabuf *d)
{
	unsigned long nr_pages = d->size >> PAGE_SHIFT;
	struct sg_table *sgt;
	struct page **pages;
	unsigned long i;
	int ret;

	if (!nr_pages || !d->export || !d->export->surface.cpu ||
	    !is_vmalloc_addr(d->export->surface.cpu))
		return ERR_PTR(-EINVAL);

	pages = kvmalloc_array(nr_pages, sizeof(*pages), GFP_KERNEL);
	if (!pages)
		return ERR_PTR(-ENOMEM);

	for (i = 0; i < nr_pages; i++) {
		pages[i] = vmalloc_to_page(d->export->surface.cpu + i * PAGE_SIZE);
		if (!pages[i]) {
			kvfree(pages);
			return ERR_PTR(-EINVAL);
		}
	}

	sgt = kzalloc_obj(*sgt);
	if (!sgt) {
		kvfree(pages);
		return ERR_PTR(-ENOMEM);
	}

	ret = sg_alloc_table_from_pages(sgt, pages, nr_pages, 0, d->size, GFP_KERNEL);
	kvfree(pages);
	if (ret) {
		kfree(sgt);
		return ERR_PTR(ret);
	}
	return sgt;
}

static struct sg_table *ane_h16_dmabuf_map_dma_buf(struct dma_buf_attachment *attach,
						   enum dma_data_direction dir)
{
	struct ane_h16_dmabuf *d = attach->dmabuf->priv;
	struct sg_table *sgt;
	int ret;

	if (dir == DMA_NONE)
		return ERR_PTR(-EINVAL);

	sgt = ane_h16_dmabuf_build_sgt(d);
	if (IS_ERR(sgt))
		return sgt;

	ret = dma_map_sgtable(attach->dev, sgt, dir, DMA_ATTR_SKIP_CPU_SYNC);
	if (ret) {
		sg_free_table(sgt);
		kfree(sgt);
		return ERR_PTR(ret);
	}
	return sgt;
}

static void ane_h16_dmabuf_unmap_dma_buf(struct dma_buf_attachment *attach,
					 struct sg_table *sgt,
					 enum dma_data_direction dir)
{
	if (!sgt)
		return;
	dma_unmap_sgtable(attach->dev, sgt, dir, DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(sgt);
	kfree(sgt);
}

static void ane_h16_dmabuf_release(struct dma_buf *dmabuf)
{
	struct ane_h16_dmabuf *d = dmabuf->priv;

	ane_h16_export_put(d->export);
	kfree(d);
}

static int ane_h16_dmabuf_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct ane_h16_dmabuf *d = dmabuf->priv;
	unsigned long pages = vma_pages(vma);
	unsigned long total = d->size >> PAGE_SHIFT;
	unsigned long pgoff = vma->vm_pgoff;
	unsigned long n, i;
	struct page **list;
	int ret;

	if (!d->writable && (vma->vm_flags & VM_WRITE))
		return -EACCES;
	if (PAGE_SIZE != SZ_16K)
		return -EOPNOTSUPP;
	if (!d->export || !d->export->surface.cpu ||
	    !is_vmalloc_addr(d->export->surface.cpu) ||
	    (vma->vm_flags & VM_EXEC) ||
	    !pages || pgoff > total || pages > total - pgoff)
		return -EINVAL;

	list = kvmalloc_array(pages, sizeof(*list), GFP_KERNEL);
	if (!list)
		return -ENOMEM;
	for (i = 0; i < pages; i++) {
		list[i] = vmalloc_to_page(d->export->surface.cpu +
					  (pgoff + i) * PAGE_SIZE);
		if (!list[i]) {
			kvfree(list);
			return -EINVAL;
		}
	}

	ane_h16_export_get(d->export);
	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP | VM_DONTCOPY);
	vm_flags_clear(vma, VM_MAYEXEC);
	if (!d->writable)
		vm_flags_clear(vma, VM_MAYWRITE);
	vma->vm_private_data = d->export;
	vma->vm_ops = &ane_h16_vm_ops;
	n = pages;
	ret = vm_insert_pages(vma, vma->vm_start, list, &n);
	kvfree(list);
	if (ret) {
		vma->vm_ops = NULL;
		vma->vm_private_data = NULL;
		ane_h16_export_put(d->export);
	}
	return ret;
}

static int ane_h16_dmabuf_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct ane_h16_dmabuf *d = dmabuf->priv;

	if (!d->export || !d->export->surface.cpu)
		return -ENOMEM;
	iosys_map_set_vaddr(map, d->export->surface.cpu);
	return 0;
}

static void ane_h16_dmabuf_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	iosys_map_clear(map);
}

static int ane_h16_dmabuf_begin_cpu_access(struct dma_buf *dmabuf,
					   enum dma_data_direction dir)
{
	struct ane_h16_dmabuf *d = dmabuf->priv;

	if (dir == DMA_NONE)
		return -EINVAL;
	if (dir != DMA_TO_DEVICE)
		ane_h16_export_sync(d->export, false);
	return 0;
}

static int ane_h16_dmabuf_end_cpu_access(struct dma_buf *dmabuf,
					 enum dma_data_direction dir)
{
	struct ane_h16_dmabuf *d = dmabuf->priv;

	if (dir == DMA_NONE)
		return -EINVAL;
	if (d->writable && dir != DMA_FROM_DEVICE)
		ane_h16_export_sync(d->export, true);
	return 0;
}

static const struct dma_buf_ops ane_h16_dmabuf_rw_ops = {
	.map_dma_buf = ane_h16_dmabuf_map_dma_buf,
	.unmap_dma_buf = ane_h16_dmabuf_unmap_dma_buf,
	.begin_cpu_access = ane_h16_dmabuf_begin_cpu_access,
	.end_cpu_access = ane_h16_dmabuf_end_cpu_access,
	.release = ane_h16_dmabuf_release,
	.mmap = ane_h16_dmabuf_mmap,
	.vmap = ane_h16_dmabuf_vmap,
	.vunmap = ane_h16_dmabuf_vunmap,
};

/*
 * Read-only exports (outputs and inputs exported without DRM_RDWR) omit
 * .vmap/.vunmap so dma_buf_vmap() refuses writable kernel aliases cleanly
 * with -EINVAL without triggering the DMA-BUF core's WARN_ON_ONCE.
 */
static const struct dma_buf_ops ane_h16_dmabuf_ro_ops = {
	.map_dma_buf = ane_h16_dmabuf_map_dma_buf,
	.unmap_dma_buf = ane_h16_dmabuf_unmap_dma_buf,
	.begin_cpu_access = ane_h16_dmabuf_begin_cpu_access,
	.end_cpu_access = ane_h16_dmabuf_end_cpu_access,
	.release = ane_h16_dmabuf_release,
	.mmap = ane_h16_dmabuf_mmap,
};

static struct dma_buf *
ane_h16_dmabuf_wrap_export(struct ane_h16_export *e, size_t size, u32 flags,
			   bool writable)
{
	struct dma_buf_export_info exp_info = {};
	struct ane_h16_dmabuf *d;
	struct dma_buf *dmabuf;

	d = kzalloc_obj(*d);
	if (!d)
		return ERR_PTR(-ENOMEM);
	d->export = e;
	d->size = size;
	d->writable = writable;

	exp_info.exp_name = KBUILD_MODNAME;
	exp_info.owner = THIS_MODULE;
	exp_info.ops = writable ? &ane_h16_dmabuf_rw_ops : &ane_h16_dmabuf_ro_ops;
	exp_info.size = size;
	exp_info.flags = (flags & DRM_CLOEXEC) | (writable ? O_RDWR : O_RDONLY);
	exp_info.priv = d;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf))
		kfree(d);
	return dmabuf;
}

static struct dma_buf *
ane_h16_dmabuf_export_surface(struct ane_h16_accel *a,
			      struct ane_h16_accel_file *f,
			      bool nonblock, unsigned int bank,
			      u32 index, u32 flags)
{
	struct ane_h16_export *e = NULL, *pre;
	struct ane_h16_program *p;
	struct ane_fw_surface *surf;
	struct dma_buf *dmabuf;
	size_t size = 0;
	bool input = false, wake_held = false;
	int ret;

	if ((flags & ~(DRM_CLOEXEC | DRM_RDWR)) ||
	    index >= ane_h16_max_surfaces(a) || bank >= ANE_H16_MAX_BANKS)
		return ERR_PTR(-EINVAL);

	pre = kzalloc_obj(*pre);
	if (!pre)
		return ERR_PTR(-ENOMEM);
	ret = ane_h16_file_lock(f, nonblock);
	if (ret) {
		kfree(pre);
		return ERR_PTR(ret);
	}
	ret = ane_h16_enter_file(a, f, nonblock, &wake_held);
	if (ret) {
		mutex_unlock(&f->lock);
		ane_h16_session_wake_put(a->session, &wake_held);
		kfree(pre);
		return ERR_PTR(ret);
	}
	p = f->program;
	surf = (p && !p->closed) ? ane_h16_program_surface(p, bank, index) : NULL;
	if (!p || p->closed || bank >= ane_h16_program_banks(p) ||
	    index >= p->resource_count || !surf || !surf->cpu) {
		ret = -EINVAL;
	} else {
		bool ext_ro = bank ? !!(p->extra_banks[bank - 1].ext_ro & BIT(index))
				   : !!(p->ext_ro & BIT(index));

		input = p->resources[index].permissions == 1 && !ext_ro;
		if (!input && (flags & DRM_RDWR)) {
			ret = -EACCES;
		} else {
			size = min_t(size_t,
				     round_up(p->resources[index].buffer.size, PAGE_SIZE),
				     surf->size);
			if (!size)
				ret = -EINVAL;
			else
				ret = ane_h16_session_export_bank_with(a->session, p,
								       bank, index,
								       &pre, &e);
			if (!ret && !e->last_fence) {
				struct dma_fence *prev = ane_h16_get_bank_pending(f, bank);

				if (prev)
					e->last_fence = prev;
			}
		}
	}
	mutex_unlock(a->session->lock);
	mutex_unlock(&f->lock);
	ane_h16_session_wake_put(a->session, &wake_held);
	kfree(pre);
	if (ret)
		return ERR_PTR(ret);

	dmabuf = ane_h16_dmabuf_wrap_export(e, size, flags,
					    input && (flags & DRM_RDWR));
	if (IS_ERR(dmabuf))
		ane_h16_export_put(e);
	return dmabuf;
}

static int ane_h16_export_dmabuf_ioctl(struct drm_device *drm, void *data,
				       struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	struct drm_ane_h16_export_dmabuf *args = data;
	struct dma_buf *dmabuf;
	int idx, fd;

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	if (memchr_inv(args->reserved, 0, sizeof(args->reserved))) {
		drm_dev_exit(idx);
		return -EINVAL;
	}

	dmabuf = ane_h16_dmabuf_export_surface(a, f,
					       file->filp->f_flags & O_NONBLOCK,
					       args->bank_idx, args->index,
					       args->flags);
	drm_dev_exit(idx);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	fd = dma_buf_fd(dmabuf, args->flags & DRM_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}
	args->fd = fd;
	return 0;
}

static struct dma_buf *
ane_h16_surface_create_dmabuf(struct ane_h16_accel *a, u64 size, u32 flags,
			      bool nonblock)
{
	struct ane_h16_export *e = NULL;
	struct dma_buf *dmabuf;
	u64 aligned_size;
	bool writable, rpm_held = false, wake_held = false, woken = false;
	int ret;

	if (!a->session)
		return ERR_PTR(-ENODEV);
	if (!size || size > ANE_H16_SURFACE_BYTES_MAX ||
	    (flags & ~(DRM_CLOEXEC | DRM_RDWR)))
		return ERR_PTR(-EINVAL);
	aligned_size = round_up(size, SZ_16K);
	writable = !!(flags & DRM_RDWR);
	if (!READ_ONCE(a->session->spare_count) &&
	    !ane_mem_has_headroom(aligned_size))
		return ERR_PTR(-ENOMEM);

	for (;;) {
		ret = ane_h16_enter(a, nonblock, woken);
		if (ret == -EINPROGRESS) {
			ret = ane_h16_wait_awake(a, &wake_held);
			if (ret)
				goto out_put;
			woken = true;
			continue;
		}
		if (ret)
			goto out_put;
		ret = ane_h16_rpm_pin(a, nonblock);
		if (ret != -EINPROGRESS)
			break;
		mutex_unlock(a->session->lock);
		ane_h16_session_wake_put(a->session, &wake_held);
		ret = ane_h16_rpm_settle(a);
		if (ret)
			goto out_put;
	}
	if (ret < 0) {
		mutex_unlock(a->session->lock);
		goto out_put;
	}
	rpm_held = ret > 0;
	ret = ane_h16_session_surface_create_unlocked(a->session, aligned_size,
						      writable, &e);
	mutex_unlock(a->session->lock);
out_put:
	ane_h16_session_wake_put(a->session, &wake_held);
	if (rpm_held) {
		pm_runtime_mark_last_busy(a->drm.dev);
		pm_runtime_put_autosuspend(a->drm.dev);
	}
	if (ret)
		return ERR_PTR(ret);

	dmabuf = ane_h16_dmabuf_wrap_export(e, e->surface.size, flags, writable);
	if (IS_ERR(dmabuf))
		ane_h16_export_put(e);
	return dmabuf;
}

static int ane_h16_surface_create_ioctl(struct drm_device *drm, void *data,
					struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct drm_ane_h16_surface_create *args = data;
	struct dma_buf *dmabuf;
	size_t actual_size;
	int idx, fd;

	if (!drm_dev_enter(drm, &idx))
		return -ENODEV;
	dmabuf = ane_h16_surface_create_dmabuf(a, args->size, args->flags,
					       file->filp->f_flags & O_NONBLOCK);
	drm_dev_exit(idx);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	actual_size = dmabuf->size;
	fd = dma_buf_fd(dmabuf, args->flags & DRM_CLOEXEC);
	if (fd < 0) {
		dma_buf_put(dmabuf);
		return fd;
	}
	args->size = actual_size;
	args->fd = fd;
	return 0;
}

#define ANE_H16_SYNC_MAX_PREVS (1 + 2 * ANE_H16_SURFACES_MAX)

struct ane_h16_sync_job;

struct ane_h16_sync_dep {
	struct ane_h16_sync_job *job;
	struct dma_fence *fence;
	struct dma_fence_cb cb;
};

struct ane_h16_sync_job {
	struct dma_fence fence;
	spinlock_t fence_lock;
	struct ane_h16_accel *accel;
	struct ane_h16_accel_file *file;
	struct ane_h16_program *program;
	struct dma_fence *in_fence;
	struct dma_fence_cb cb;
	struct ane_h16_sync_dep prevs[ANE_H16_SYNC_MAX_PREVS];
	unsigned int prev_count;
	struct ane_h16_export *exports[ANE_H16_SURFACES_MAX];
	unsigned int export_count;
	struct work_struct work;
	struct list_head wait_node;
	atomic_t deps;
	atomic_t dispatched;
	unsigned int bank;
	int cancel_err;
	bool on_wait_list;
	bool rpm_held;
};

static void ane_h16_sync_dep_done(struct ane_h16_sync_job *job)
{
	if (atomic_dec_and_test(&job->deps) &&
	    atomic_cmpxchg(&job->dispatched, 0, 1) == 0)
		queue_work(job->accel->sync_wq, &job->work);
}

static void ane_h16_sync_fence_cb(struct dma_fence *fence,
				  struct dma_fence_cb *cb)
{
	struct ane_h16_sync_job *job = container_of(cb, struct ane_h16_sync_job, cb);

	ane_h16_sync_dep_done(job);
	dma_fence_put(&job->fence);
}

static void ane_h16_sync_prev_cb(struct dma_fence *fence,
				 struct dma_fence_cb *cb)
{
	struct ane_h16_sync_dep *dep = container_of(cb, struct ane_h16_sync_dep, cb);
	struct ane_h16_sync_job *job = dep->job;

	ane_h16_sync_dep_done(job);
	dma_fence_put(&job->fence);
}

/* Add @prev to @job->prevs if unsignaled and not already present. */
static bool ane_h16_sync_add_prev(struct ane_h16_sync_job *job,
				  struct dma_fence *prev)
{
	unsigned int i;

	if (!prev || dma_fence_is_signaled(prev))
		return false;
	for (i = 0; i < job->prev_count; i++)
		if (job->prevs[i].fence == prev)
			return false;
	if (WARN_ON_ONCE(job->prev_count >= ANE_H16_SYNC_MAX_PREVS))
		return false;
	job->prevs[job->prev_count].job = job;
	job->prevs[job->prev_count].fence = dma_fence_get(prev);
	job->prev_count++;
	return true;
}

/*
 * Run an already-validated, pinned program from a dma_fence signaling worker:
 * takes only a->lock (never f->lock), never invokes a parked wake/cold-boot,
 * and forbids reclaim-capable SHAREDMALLOC allocations during execution.
 */
static int ane_h16_exec_sync_run(struct ane_h16_accel *a,
				 struct ane_h16_program *p,
				 unsigned int bank)
{
	struct ane_h16_session *s = a->session;
	u64 start, locked, copied, done;
	int ret;

	start = ktime_get_ns();
	mutex_lock(a->session->lock);
	if (s->asleep || s->parked) {
		ret = -ECANCELED;
		goto unlock;
	}
	if (!p || p->closed || bank >= ane_h16_program_banks(p)) {
		ret = -EINVAL;
		goto unlock;
	}
	ret = ane_h16_session_acquire_sync_bank(s, p, bank);
	if (ret)
		goto unlock;
	locked = ktime_get_ns();
	ane_h16_session_sync_bank(s, p, bank, true);
	copied = ktime_get_ns();
	s->transport->no_reclaim++;
	ret = ane_h16_session_run_bank(s, p, bank);
	s->transport->no_reclaim--;
	if (ret)
		goto release;
	done = ktime_get_ns();
	ane_h16_session_sync_bank(s, p, bank, false);
	ane_h16_session_account(s, locked - start, copied - locked,
				ktime_get_ns() - done, ktime_get_ns() - start);
release:
	ane_h16_session_release_bank(s, p, bank);
unlock:
	mutex_unlock(a->session->lock);
	return ret;
}

static void ane_h16_sync_work(struct work_struct *work)
{
	struct ane_h16_sync_job *job = container_of(work, struct ane_h16_sync_job, work);
	struct ane_h16_accel *a = job->accel;
	struct ane_h16_accel_file *f = job->file;
	struct dma_fence *last = NULL;
	unsigned long flags;
	bool cookie;
	int idx, ret;

	spin_lock_irqsave(&f->sync_lock, flags);
	if (job->on_wait_list) {
		list_del_init(&job->wait_node);
		job->on_wait_list = false;
	}
	spin_unlock_irqrestore(&f->sync_lock, flags);

	cookie = dma_fence_begin_signalling();
	if (READ_ONCE(job->cancel_err)) {
		ret = READ_ONCE(job->cancel_err);
	} else if (READ_ONCE(f->closing)) {
		ret = -ECANCELED;
	} else if (job->in_fence && job->in_fence->error < 0) {
		ret = job->in_fence->error;
	} else if (!drm_dev_enter(&a->drm, &idx)) {
		ret = -ENODEV;
	} else {
		ret = ane_h16_exec_sync_run(a, job->program, job->bank);
		drm_dev_exit(idx);
	}

	if (ret < 0)
		dma_fence_set_error(&job->fence, ret);
	dma_fence_signal(&job->fence);
	dma_fence_end_signalling(cookie);

	if (job->rpm_held) {
		pm_runtime_mark_last_busy(a->drm.dev);
		pm_runtime_put_autosuspend(a->drm.dev);
	}
	for (unsigned int i = 0; i < job->prev_count; i++)
		dma_fence_put(job->prevs[i].fence);
	dma_fence_put(job->in_fence);
	if (a->session && a->session->lock &&
	    (job->export_count || job->program)) {
		struct dma_fence *cleared[2 * ANE_H16_SURFACES_MAX];
		unsigned int i, n_cleared = 0;

		mutex_lock(a->session->lock);
		for (i = 0; i < job->export_count; i++) {
			struct ane_h16_export *e = job->exports[i];

			if (e->last_fence && dma_fence_is_signaled(e->last_fence) &&
			    n_cleared < ARRAY_SIZE(cleared)) {
				cleared[n_cleared++] = e->last_fence;
				e->last_fence = NULL;
			}
		}
		if (job->program) {
			for (i = 0; i < job->program->resource_count; i++) {
				struct ane_h16_export *e =
					ane_h16_program_export(job->program,
							       job->bank, i);

				if (e && e->last_fence &&
				    dma_fence_is_signaled(e->last_fence) &&
				    n_cleared < ARRAY_SIZE(cleared)) {
					cleared[n_cleared++] = e->last_fence;
					e->last_fence = NULL;
				}
			}
		}
		mutex_unlock(a->session->lock);
		for (i = 0; i < n_cleared; i++)
			dma_fence_put(cleared[i]);
		for (i = 0; i < job->export_count; i++)
			ane_h16_export_put(job->exports[i]);
	}
	spin_lock_irqsave(&f->sync_lock, flags);
	if (f->bank_last_fence[job->bank] == &job->fence) {
		last = f->bank_last_fence[job->bank];
		f->bank_last_fence[job->bank] = NULL;
	}
	if (--f->sync_inflight == 0)
		wake_up_all(&f->sync_done);
	spin_unlock_irqrestore(&f->sync_lock, flags);
	dma_fence_put(last);
	dma_fence_put(&job->fence);
}

static void ane_h16_file_cancel_sync(struct ane_h16_accel *a,
				     struct ane_h16_accel_file *f)
{
	struct dma_fence *last[ANE_H16_MAX_BANKS];
	unsigned long flags;
	unsigned int b;

	down_write(&f->sync_rwsem);
	spin_lock_irqsave(&f->sync_lock, flags);
	WRITE_ONCE(f->closing, true);
	for (b = 0; b < ANE_H16_MAX_BANKS; b++) {
		last[b] = f->bank_last_fence[b];
		f->bank_last_fence[b] = NULL;
	}
	while (!list_empty(&f->sync_jobs)) {
		struct ane_h16_sync_job *job =
			list_first_entry(&f->sync_jobs, struct ane_h16_sync_job,
					 wait_node);
		struct dma_fence *prevs[ANE_H16_SYNC_MAX_PREVS];
		struct dma_fence *in;
		unsigned int i, prev_count;
		bool removed = false;

		list_del_init(&job->wait_node);
		job->on_wait_list = false;
		dma_fence_get(&job->fence);
		in = job->in_fence ? dma_fence_get(job->in_fence) : NULL;
		prev_count = job->prev_count;
		for (i = 0; i < prev_count; i++)
			prevs[i] = dma_fence_get(job->prevs[i].fence);
		spin_unlock_irqrestore(&f->sync_lock, flags);

		for (i = 0; i < prev_count; i++) {
			if (dma_fence_remove_callback(prevs[i], &job->prevs[i].cb)) {
				removed = true;
				dma_fence_put(&job->fence);
			}
			dma_fence_put(prevs[i]);
		}
		if (in) {
			if (dma_fence_remove_callback(in, &job->cb)) {
				removed = true;
				dma_fence_put(&job->fence);
			}
			dma_fence_put(in);
		}
		if (removed) {
			WRITE_ONCE(job->cancel_err, -ECANCELED);
			if (atomic_cmpxchg(&job->dispatched, 0, 1) == 0)
				queue_work(a->sync_wq, &job->work);
		}
		dma_fence_put(&job->fence);
		spin_lock_irqsave(&f->sync_lock, flags);
	}
	spin_unlock_irqrestore(&f->sync_lock, flags);
	up_write(&f->sync_rwsem);

	for (b = 0; b < ANE_H16_MAX_BANKS; b++)
		dma_fence_put(last[b]);

	wait_event(f->sync_done, ({
		bool done;

		spin_lock_irqsave(&f->sync_lock, flags);
		done = (f->sync_inflight == 0);
		spin_unlock_irqrestore(&f->sync_lock, flags);
		done;
	}));
}

static int ane_h16_exec_sync_submit(struct ane_h16_accel *a,
				    struct ane_h16_accel_file *f,
				    u32 count, unsigned int bank, bool nonblock,
				    struct dma_fence *in_fence,
				    struct dma_fence **out_fence,
				    struct sync_file **out_sync_file)
{
	struct ane_h16_foreign_resv_set resv_set = {};
	struct ane_h16_sync_job *job;
	struct sync_file *sync_file = NULL;
	struct dma_fence *old_fences[ANE_H16_SYNC_MAX_PREVS];
	struct dma_fence_chain *chains[ANE_H16_SURFACES_MAX] = {};
	unsigned int n_chains = min_t(u32, count, ANE_H16_SURFACES_MAX);
	unsigned int i, old_count = 0, chain_used = 0;
	unsigned long flags;
	bool wake_held = false, woken = false, cookie = false;
	int ret;

	if (!a->sync_wq)
		return -ENODEV;
	if (bank >= ANE_H16_MAX_BANKS)
		return -EINVAL;

	job = kzalloc_obj(*job);
	if (!job)
		return -ENOMEM;

	/*
	 * Each job may wait on an independent external in_fence and complete
	 * out of submission order; give each job its own fence context so
	 * SYNC_IOC_MERGE never collapses an earlier pending fence behind a
	 * later ready one.
	 */
	spin_lock_init(&job->fence_lock);
	dma_fence_init(&job->fence, &ane_h16_fence_ops, &job->fence_lock,
		       dma_fence_context_alloc(1), 1);

	if (out_sync_file) {
		sync_file = sync_file_create(&job->fence);
		if (!sync_file) {
			dma_fence_put(&job->fence);
			return -ENOMEM;
		}
	}

	/*
	 * Pre-allocate fence chain nodes outside s->lock so chaining
	 * e->last_fence never performs reclaim-capable allocations under
	 * s->lock. Unused nodes are freed after unlocking.
	 */
	for (i = 0; i < n_chains; i++) {
		chains[i] = dma_fence_chain_alloc();
		if (!chains[i]) {
			ret = -ENOMEM;
			goto fail;
		}
	}

	job->accel = a;
	job->file = f;
	job->bank = bank;
	INIT_WORK(&job->work, ane_h16_sync_work);
	INIT_LIST_HEAD(&job->wait_node);
	atomic_set(&job->dispatched, 0);

	/*
	 * Refuse a file with nothing to run before entering, so a bad request
	 * never wakes a parked engine. Acquire all distinct foreign dma_resv
	 * locks (with reservation slot allocation and prior fence snapshots)
	 * after f->lock and strictly before s->lock so foreign reservations,
	 * e->last_fence, and bank_last_fence are ordered and published together
	 * under strict two-phase locking. Every wait for the engine drops all
	 * locks (including foreign dma_resv locks) first.
	 */
	for (;;) {
		down_read(&f->sync_rwsem);
		ret = ane_h16_file_lock(f, nonblock);
		if (ret) {
			up_read(&f->sync_rwsem);
			goto fail;
		}
		if (f->closing || !f->program || f->program->closed ||
		    count != f->program->resource_count ||
		    bank >= ane_h16_program_banks(f->program)) {
			ret = -EINVAL;
			goto unlock_file;
		}
		ane_h16_foreign_resv_collect(&resv_set, f->program, bank);
		ret = ane_h16_foreign_resv_lock_prepare(&resv_set, nonblock);
		if (ret)
			goto unlock_file;
		ret = ane_h16_enter(a, nonblock, woken);
		if (ret == -EINPROGRESS) {
			ane_h16_foreign_resv_unlock(&resv_set);
			mutex_unlock(&f->lock);
			up_read(&f->sync_rwsem);
			ane_h16_foreign_resv_put_fences(&resv_set);
			ret = ane_h16_wait_awake(a, &wake_held);
			if (ret)
				goto fail;
			woken = true;
			continue;
		}
		if (ret)
			goto unlock_resv;
		if (f->program->closed ||
		    bank >= ane_h16_program_banks(f->program))
			ret = -EINVAL;
		else
			ret = ane_h16_rpm_pin(a, nonblock);
		if (ret != -EINPROGRESS)
			break;
		mutex_unlock(a->session->lock);
		ane_h16_foreign_resv_unlock(&resv_set);
		mutex_unlock(&f->lock);
		up_read(&f->sync_rwsem);
		ane_h16_foreign_resv_put_fences(&resv_set);
		ane_h16_session_wake_put(a->session, &wake_held);
		ret = ane_h16_rpm_settle(a);
		if (ret)
			goto fail;
	}
	if (ret >= 0) {
		struct ane_h16_program *p = f->program;
		struct dma_fence *old_last;
		int deps = 1;

		job->rpm_held = ret > 0;
		ret = 0;
		job->program = p;
		/*
		 * Read and replace all shared-surface last_fence entries,
		 * bank_last_fence, and foreign dma_resv fences together while
		 * holding both foreign dma_resv locks and s->lock so every
		 * submission across all files, banks, ANE surfaces, and foreign
		 * dma-bufs obeys one acyclic order.
		 */
		for (i = 0; i < p->resource_count; i++) {
			struct ane_h16_export *e = ane_h16_program_export(p, bank, i);
			struct dma_fence *prev;

			if (!e)
				continue;
			prev = e->last_fence;
			if (prev && !dma_fence_is_signaled(prev)) {
				struct dma_fence_chain *chain = chains[chain_used++];

				ane_h16_sync_add_prev(job, prev);
				dma_fence_chain_init(chain, prev,
						     dma_fence_get(&job->fence),
						     ++e->fence_seqno);
				e->last_fence = &chain->base;
			} else {
				if (prev)
					old_fences[old_count++] = prev;
				e->last_fence = dma_fence_get(&job->fence);
			}
			ane_h16_export_get(e);
			job->exports[job->export_count++] = e;
		}
		for (i = 0; i < resv_set.count; i++)
			ane_h16_sync_add_prev(job, resv_set.fences[i]);
		spin_lock_irqsave(&f->sync_lock, flags);
		f->sync_inflight++;
		old_last = f->bank_last_fence[bank];
		if (old_last) {
			old_fences[old_count++] = old_last;
			ane_h16_sync_add_prev(job, old_last);
		}
		f->bank_last_fence[bank] = dma_fence_get(&job->fence);
		deps += job->prev_count;
		if (in_fence) {
			job->in_fence = dma_fence_get(in_fence);
			deps++;
		}
		atomic_set(&job->deps, deps);
		if (job->prev_count || job->in_fence) {
			list_add_tail(&job->wait_node, &f->sync_jobs);
			job->on_wait_list = true;
		}
		spin_unlock_irqrestore(&f->sync_lock, flags);
		cookie = dma_fence_begin_signalling();
		ane_h16_foreign_resv_publish(&resv_set, &job->fence);
	}
	mutex_unlock(a->session->lock);
unlock_resv:
	ane_h16_foreign_resv_unlock(&resv_set);
unlock_file:
	mutex_unlock(&f->lock);
	if (ret) {
		ane_h16_foreign_resv_put_fences(&resv_set);
		for (i = 0; i < old_count; i++)
			dma_fence_put(old_fences[i]);
		up_read(&f->sync_rwsem);
		goto fail;
	}

	if (out_fence)
		*out_fence = dma_fence_get(&job->fence);
	if (out_sync_file)
		*out_sync_file = sync_file;

	for (i = 0; i < job->prev_count; i++) {
		dma_fence_get(&job->fence);
		if (dma_fence_add_callback(job->prevs[i].fence,
					   &job->prevs[i].cb,
					   ane_h16_sync_prev_cb) == -ENOENT) {
			dma_fence_put(&job->fence);
			ane_h16_sync_dep_done(job);
		}
	}
	if (job->in_fence) {
		dma_fence_get(&job->fence);
		if (dma_fence_add_callback(job->in_fence, &job->cb,
					   ane_h16_sync_fence_cb) == -ENOENT) {
			dma_fence_put(&job->fence);
			ane_h16_sync_dep_done(job);
		}
	}
	ane_h16_sync_dep_done(job);
	dma_fence_end_signalling(cookie);
	ane_h16_foreign_resv_put_fences(&resv_set);
	for (i = 0; i < old_count; i++)
		dma_fence_put(old_fences[i]);
	for (i = chain_used; i < n_chains; i++)
		dma_fence_chain_free(chains[i]);
	up_read(&f->sync_rwsem);
	ane_h16_session_wake_put(a->session, &wake_held);
	return 0;

fail:
	for (i = chain_used; i < n_chains; i++)
		dma_fence_chain_free(chains[i]);
	ane_h16_session_wake_put(a->session, &wake_held);
	if (sync_file)
		fput(sync_file->file);
	dma_fence_set_error(&job->fence, ret);
	dma_fence_signal(&job->fence);
	dma_fence_put(&job->fence);
	return ret;
}

/*
 * The input fence of a synchronous H16_EXEC_SYNC. O_NONBLOCK does not wait for
 * one that is still pending: it may be another request's, on this file too.
 * Signaling is enabled before the status is read, as a wait would: a fence
 * array collects its children's errors only then.
 */
static int ane_h16_in_fence_wait(struct dma_fence *fence, bool nonblock)
{
	int ret;

	if (nonblock) {
		dma_fence_enable_signaling(fence);
		ret = dma_fence_get_status(fence);
		if (!ret)
			return -EAGAIN;
		return ret < 0 ? ret : 0;
	}
	ret = dma_fence_wait(fence, true);
	if (!ret && fence->error < 0)
		ret = fence->error;
	return ret;
}

static int ane_h16_exec_sync_blocking(struct drm_device *drm,
				      struct ane_h16_accel_file *f,
				      u32 count, unsigned int bank,
				      bool nonblock,
				      struct dma_fence *in_fence)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	int idx, ret;

	if (bank >= ANE_H16_MAX_BANKS)
		return -EINVAL;
	if (in_fence) {
		/*
		 * Wait on the dependency fence outside the DRM SRCU read-side
		 * section so device unplug cannot block behind an unsignaled
		 * fence.
		 */
		ret = ane_h16_in_fence_wait(in_fence, nonblock);
		if (ret)
			return ret;
	}
	/*
	 * Wait on any prior asynchronous job for this bank outside the DRM
	 * SRCU read-side section as well: it may itself be waiting on an
	 * unsubmitted input fence, so waiting inside drm_dev_enter() would
	 * stall drm_dev_unplug() in synchronize_srcu().
	 */
	ret = ane_h16_wait_bank_idle(f, bank, nonblock);
	if (ret)
		return ret;

	for (;;) {
		struct dma_fence *wait_fence = NULL;

		if (drm_dev_is_unplugged(drm))
			return -ENODEV;
		if (!drm_dev_enter(drm, &idx))
			return -ENODEV;
		ret = ane_h16_exec_in_place(a, f, count, bank, nonblock,
					    &wait_fence);
		drm_dev_exit(idx);
		if (!wait_fence)
			return ret;
		ret = ane_h16_wait_bank_fence(wait_fence, false);
		if (ret)
			return ret;
		if (signal_pending(current))
			return -ERESTARTSYS;
	}
}

static int ane_h16_exec_sync_ioctl(struct drm_device *drm, void *data,
				   struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	struct drm_ane_h16_exec_sync *args = data;
	struct dma_fence *in_fence = NULL;
	struct sync_file *sync_file = NULL;
	int idx, out_fd = -1;
	int ret;

	if (drm_dev_is_unplugged(drm))
		return -ENODEV;

	if (args->buffers_ptr ||
	    !(args->flags & DRM_ANE_H16_EXEC_IN_PLACE) ||
	    (args->flags & ~(DRM_ANE_H16_EXEC_IN_PLACE | DRM_ANE_H16_EXEC_SYNC_OUT_FENCE)) ||
	    !args->count || args->count > ane_h16_max_surfaces(a) ||
	    args->in_fence_fd < -1 || args->bank_idx >= DRM_ANE_H16_MAX_BANKS ||
	    memchr_inv(args->reserved, 0, sizeof(args->reserved)))
		return -EINVAL;

	if (args->in_fence_fd >= 0) {
		in_fence = sync_file_get_fence(args->in_fence_fd);
		if (!in_fence)
			return -EINVAL;
	}

	if (!(args->flags & DRM_ANE_H16_EXEC_SYNC_OUT_FENCE)) {
		args->out_fence_fd = -1;
		ret = ane_h16_exec_sync_blocking(drm, f, args->count, args->bank_idx,
						 file->filp->f_flags & O_NONBLOCK,
						 in_fence);
		dma_fence_put(in_fence);
		return ret;
	}

	out_fd = get_unused_fd_flags(O_CLOEXEC);
	if (out_fd < 0) {
		dma_fence_put(in_fence);
		return out_fd;
	}

	if (!drm_dev_enter(drm, &idx)) {
		dma_fence_put(in_fence);
		put_unused_fd(out_fd);
		return -ENODEV;
	}
	ret = ane_h16_exec_sync_submit(a, f, args->count, args->bank_idx,
				       file->filp->f_flags & O_NONBLOCK,
				       in_fence, NULL, &sync_file);
	drm_dev_exit(idx);
	dma_fence_put(in_fence);
	if (ret) {
		put_unused_fd(out_fd);
		return ret;
	}

	fd_install(out_fd, sync_file->file);
	args->out_fence_fd = out_fd;
	return 0;
}

static int ane_h16_find_wait_fence(struct drm_file *file, u32 handle,
				   u64 point, bool wait_for_submit,
				   struct dma_fence **fence)
{
	u64 wait_flags = wait_for_submit ? DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT : 0;
	int ret;

	ret = drm_syncobj_find_fence(file, handle, point, wait_flags, fence);
	if (ret == -EINVAL && !wait_for_submit) {
		struct drm_syncobj *syncobj = drm_syncobj_find(file, handle);

		if (!syncobj)
			return -ENOENT;
		if (point) {
			struct dma_fence *cur = drm_syncobj_fence_get(syncobj);

			/*
			 * Only remap to -EAGAIN when no fence is attached yet
			 * or the syncobj already holds a timeline chain; a
			 * non-zero wait_point on a binary syncobj is -EINVAL.
			 */
			if (!cur || to_dma_fence_chain(cur))
				ret = -EAGAIN;
			dma_fence_put(cur);
		} else {
			ret = -EAGAIN;
		}
		drm_syncobj_put(syncobj);
	}
	return ret;
}

static int ane_h16_exec_timeline_ioctl(struct drm_device *drm, void *data,
				       struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	struct drm_ane_h16_exec_timeline *args = data;
	const bool nonblock = file->filp->f_flags & O_NONBLOCK;
	struct drm_syncobj *out_syncobj = NULL;
	struct dma_fence_chain *chain = NULL;
	struct dma_fence *in_fence = NULL;
	struct dma_fence *out_fence = NULL;
	int idx, ret;

	if (drm_dev_is_unplugged(drm))
		return -ENODEV;

	if (!(args->flags & DRM_ANE_H16_EXEC_IN_PLACE) ||
	    (args->flags & ~DRM_ANE_H16_EXEC_IN_PLACE) ||
	    !args->count || args->count > ane_h16_max_surfaces(a) ||
	    args->bank_idx >= DRM_ANE_H16_MAX_BANKS ||
	    memchr_inv(args->reserved, 0, sizeof(args->reserved)) ||
	    (!args->wait_syncobj && args->wait_point) ||
	    (!args->signal_syncobj && args->signal_point))
		return -EINVAL;

	/*
	 * Reject requests with no matching loaded program before waiting for
	 * a future timeline point in drm_syncobj_find_fence().
	 */
	ret = ane_h16_file_lock(f, nonblock);
	if (ret)
		return ret;
	if (f->closing || !f->program || args->count != f->program->resource_count ||
	    args->bank_idx >= ane_h16_program_banks(f->program))
		ret = -EINVAL;
	mutex_unlock(&f->lock);
	if (ret)
		return ret;

	if (args->signal_syncobj) {
		out_syncobj = drm_syncobj_find(file, args->signal_syncobj);
		if (!out_syncobj)
			return -ENOENT;
		if (args->signal_point) {
			/* Allocate chain node up front so completion cannot fail under OOM. */
			chain = dma_fence_chain_alloc();
			if (!chain) {
				drm_syncobj_put(out_syncobj);
				return -ENOMEM;
			}
		}
	}

	if (args->wait_syncobj) {
		/*
		 * Asynchronous submissions (signal_syncobj != 0) must return
		 * immediately without blocking on an unsubmitted wait point:
		 * require an already-materialized wait fence and return
		 * -EAGAIN otherwise, matching O_NONBLOCK. Only blocking
		 * synchronous submissions (signal_syncobj == 0) wait for
		 * submission.
		 */
		ret = ane_h16_find_wait_fence(file, args->wait_syncobj,
					      args->wait_point,
					      !nonblock && !out_syncobj,
					      &in_fence);
		if (ret) {
			dma_fence_chain_free(chain);
			if (out_syncobj)
				drm_syncobj_put(out_syncobj);
			return ret;
		}
	}

	if (!out_syncobj) {
		ret = ane_h16_exec_sync_blocking(drm, f, args->count,
						 args->bank_idx, nonblock,
						 in_fence);
		dma_fence_put(in_fence);
		return ret;
	}

	if (!drm_dev_enter(drm, &idx)) {
		dma_fence_put(in_fence);
		dma_fence_chain_free(chain);
		drm_syncobj_put(out_syncobj);
		return -ENODEV;
	}
	ret = ane_h16_exec_sync_submit(a, f, args->count, args->bank_idx,
				       nonblock, in_fence, &out_fence, NULL);
	drm_dev_exit(idx);
	dma_fence_put(in_fence);
	if (ret) {
		dma_fence_chain_free(chain);
		drm_syncobj_put(out_syncobj);
		return ret;
	}

	if (args->signal_point)
		drm_syncobj_add_point(out_syncobj, chain, out_fence,
				      args->signal_point);
	else
		drm_syncobj_replace_fence(out_syncobj, out_fence);

	dma_fence_put(out_fence);
	drm_syncobj_put(out_syncobj);
	return 0;
}

static int ane_h16_open(struct drm_device *drm, struct drm_file *file)
{
	struct ane_h16_accel_file *f = kzalloc_obj(*f);

	if (!f)
		return -ENOMEM;
	mutex_init(&f->lock);
	init_rwsem(&f->sync_rwsem);
	spin_lock_init(&f->sync_lock);
	INIT_LIST_HEAD(&f->sync_jobs);
	f->sync_inflight = 0;
	init_waitqueue_head(&f->sync_done);
	file->driver_priv = f;
	return 0;
}

/* TERMINATE and UNLOAD on close. Firmware-visible memory stays until reboot. */
static void ane_h16_postclose(struct drm_device *drm, struct drm_file *file)
{
	struct ane_h16_accel *a = to_h16_accel(drm);
	struct ane_h16_accel_file *f = file->driver_priv;
	int idx, ret;

	ane_h16_file_cancel_sync(a, f);
	/*
	 * After unplug, the backend may already have disabled runtime PM and
	 * torn down transport state: leave any loaded program on s->held
	 * instead of issuing live firmware TERMINATE/UNLOAD traffic.
	 */
	if (a->session && drm_dev_enter(drm, &idx)) {
		bool deferred = false;

		mutex_lock(a->session->lock);
		if (f->program) {
			/* Quarantined before this close: nothing failed here. */
			bool quarantined = a->session->quarantined;

			ret = ane_h16_session_close(a->session, f->program);
			deferred = ret == -EINPROGRESS;
			/*
			 * -EINPROGRESS: deferred to the end of system sleep. -EIO on an
			 * already quarantined session: no firmware traffic was tried, and
			 * the program's memory stays mapped with every other mapping
			 * until reboot, since the quarantined firmware may still read it.
			 */
			if (ret == -EIO && quarantined)
				drm_dbg(drm, "program kept until reboot: engine quarantined\n");
			else if (ret && ret != -EINPROGRESS)
				drm_err(drm,
					"program teardown failed %d; session quarantined\n", ret);
			else if (!ret)
				ane_h16_session_put(a->session, f->program);
		}
		mutex_unlock(a->session->lock);
		/*
		 * Deferred on a runtime-parked engine, the close would wait for the
		 * next request's wake and keep all of the program's memory mapped
		 * until then, which for an on-demand client is most of the time.
		 * Schedule a short coalesced wake so a burst of closes (such as a
		 * multi-program process exiting after park) defers every closing
		 * program first and runs one wake with zero unnecessary replays.
		 * A system sleep in progress keeps it deferred to the end of sleep.
		 */
		if (deferred && a->session->ops->wake &&
		    READ_ONCE(a->session->parked) &&
		    !READ_ONCE(a->session->wake_blocked) &&
		    READ_ONCE(a->wake_work_ready))
			schedule_delayed_work(&a->close_wake_work,
					      msecs_to_jiffies(ANE_H16_CLOSE_WAKE_MS));
		drm_dev_exit(idx);
	}
	mutex_destroy(&f->lock);
	kfree(f);
}

static const struct drm_ioctl_desc ane_h16_ioctls[] = {
	DRM_IOCTL_DEF_DRV(ANE_GET_CAPS, ane_h16_get_caps_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_LOAD, ane_h16_load_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_EXEC, ane_h16_exec_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_EXPORT_DMABUF, ane_h16_export_dmabuf_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_EXEC_SYNC, ane_h16_exec_sync_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_EXEC_TIMELINE, ane_h16_exec_timeline_ioctl, DRM_RENDER_ALLOW),
	DRM_IOCTL_DEF_DRV(ANE_H16_SURFACE_CREATE, ane_h16_surface_create_ioctl, DRM_RENDER_ALLOW),
};

/*
 * No GEM objects: DRM_ACCEL_FOPS with the driver's own surface .mmap
 * (drm_gem_mmap needs DRIVER_GEM). The DRM core refuses to open a file whose
 * fops lack FOP_UNSIGNED_OFFSET.
 */
static const struct file_operations ane_h16_fops = {
	.owner = THIS_MODULE,
	.fop_flags = FOP_UNSIGNED_OFFSET,
	.open = accel_open,
	.release = drm_release,
	.unlocked_ioctl = drm_ioctl,
	.compat_ioctl = drm_compat_ioctl,
	.poll = drm_poll,
	.read = drm_read,
	.llseek = noop_llseek,
	.mmap = ane_h16_mmap,
};

static const struct drm_driver ane_h16_drm_driver = {
	.driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_SYNCOBJ |
			   DRIVER_SYNCOBJ_TIMELINE,
	.open = ane_h16_open,
	.postclose = ane_h16_postclose,
	.ioctls = ane_h16_ioctls,
	.num_ioctls = ARRAY_SIZE(ane_h16_ioctls),
	.fops = &ane_h16_fops,
	.major = DRM_ANE_ABI_V3,
	.minor = 4,
	.name = "ane",
	.desc = "Apple Neural Engine (H16 and later)",
};

/*
 * ane_stats and wedged on the ANE device, as ane.ko and ane_t6021 have them
 * (Documentation/ABI/testing/sysfs-class-accel-ane), for the node's lifetime.
 * Both are lock-free reads, so a hung request cannot block them.
 */
struct ane_h16_sysfs {
	struct ane_h16_session *session;
	struct device_attribute stats, wedged;
	struct attribute *attrs[3];
	struct attribute_group group;
};

static ssize_t ane_h16_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ane_h16_sysfs *sys = container_of(attr, struct ane_h16_sysfs, stats);

	return ane_stats_emit(buf, &sys->session->sysfs_ctrs);
}

/*
 * 1 while the session is quarantined: a request hung or failed with an
 * uncertain outcome, and requests are refused until a recovery or a system
 * sleep proves the old firmware gone. A parked or sleeping engine is not
 * wedged: the next request brings it up.
 */
static ssize_t ane_h16_wedged_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct ane_h16_sysfs *sys = container_of(attr, struct ane_h16_sysfs, wedged);

	return sysfs_emit(buf, "%d\n", READ_ONCE(sys->session->quarantined));
}

static struct ane_h16_sysfs *ane_h16_sysfs_add(struct device *dev,
					       struct ane_h16_session *session)
{
	struct ane_h16_sysfs *sys = devm_kzalloc(dev, sizeof(*sys), GFP_KERNEL);
	int ret;

	if (!sys)
		return ERR_PTR(-ENOMEM);
	sys->session = session;
	sysfs_attr_init(&sys->stats.attr);
	sys->stats.attr.name = "ane_stats";
	sys->stats.attr.mode = 0444;
	sys->stats.show = ane_h16_stats_show;
	sysfs_attr_init(&sys->wedged.attr);
	sys->wedged.attr.name = "wedged";
	sys->wedged.attr.mode = 0444;
	sys->wedged.show = ane_h16_wedged_show;
	sys->attrs[0] = &sys->stats.attr;
	sys->attrs[1] = &sys->wedged.attr;
	sys->group.attrs = sys->attrs;
	ret = devm_device_add_group(dev, &sys->group);
	return ret ? ERR_PTR(ret) : sys;
}

static void ane_h16_sync_wq_destroy(struct drm_device *drm, void *res)
{
	destroy_workqueue(res);
}

static void ane_h16_accel_do_unplug(struct ane_h16_accel *a)
{
	WRITE_ONCE(a->wake_work_ready, false);
	disable_work_sync(&a->wake_work);
	disable_delayed_work_sync(&a->close_wake_work);
	drm_dev_unplug(&a->drm);
}

void ane_h16_accel_unplug(struct ane_h16_session *session)
{
	struct ane_h16_accel *a;

	if (!session)
		return;
	if (session->lock) {
		mutex_lock(session->lock);
		session->schedule_close_wake = NULL;
		a = session->accel;
		session->accel = NULL;
		mutex_unlock(session->lock);
	} else {
		a = xchg(&session->accel, NULL);
	}
	if (a)
		ane_h16_accel_do_unplug(a);
}

static void ane_h16_accel_unplug_action(void *res)
{
	struct ane_h16_accel *a = res;

	ane_h16_accel_unplug(a->session);
}

static struct ane_h16_accel *
ane_h16_accel_register_dev(struct device *dev, struct ane_h16_session *session)
{
	struct ane_h16_sysfs *sys;
	struct ane_h16_accel *a;
	int ret;

	/*
	 * The session's serializing mutex must outlive the DRM accel object:
	 * retained backends keep their PM notifier and asynchronous export
	 * release work active after device removal and DRM release.
	 */
	if (!session->lock) {
		mutex_init(&session->own_lock);
		session->lock = &session->own_lock;
	}

	a = devm_drm_dev_alloc(dev, &ane_h16_drm_driver, struct ane_h16_accel, drm);
	if (IS_ERR(a))
		return a;
	a->session = session;
	a->soc = session->transport ? session->transport->soc : NULL;
	a->sync_wq = alloc_ordered_workqueue("ane-h16-sync", WQ_HIGHPRI | WQ_MEM_RECLAIM);
	if (!a->sync_wq)
		return ERR_PTR(-ENOMEM);
	ret = drmm_add_action_or_reset(&a->drm, ane_h16_sync_wq_destroy, a->sync_wq);
	if (ret)
		return ERR_PTR(ret);
	INIT_WORK(&a->wake_work, ane_h16_wake_work);
	INIT_DELAYED_WORK(&a->close_wake_work, ane_h16_close_wake_work);
	ret = drmm_add_action_or_reset(&a->drm, ane_h16_wake_work_cancel, a);
	if (ret)
		return ERR_PTR(ret);
	WRITE_ONCE(a->wake_work_ready, true);
	ret = drm_dev_register(&a->drm, 0);
	if (ret)
		return ERR_PTR(ret);
	mutex_lock(session->lock);
	session->schedule_close_wake = ane_h16_schedule_close_wake;
	WRITE_ONCE(session->accel, a);
	mutex_unlock(session->lock);
	ret = devm_add_action_or_reset(dev, ane_h16_accel_unplug_action, a);
	if (ret)
		return ERR_PTR(ret);
	/* The node works without them: report and go on. */
	sys = ane_h16_sysfs_add(dev, session);
	if (IS_ERR(sys))
		drm_warn(&a->drm, "no ane_stats or wedged in sysfs (%pe)\n", sys);
	drm_info(&a->drm, "H%u accel node ready (ABI 3, %s)\n",
		 session->transport->soc->chip_family,
		 ane_fw_transport_switch_safe(session->transport) ?
		 "programs switch within one firmware boot" : "one loaded program at a time");
	return a;
}

int ane_h16_accel_register(struct device *dev, struct ane_h16_session *session)
{
	return PTR_ERR_OR_ZERO(ane_h16_accel_register_dev(dev, session));
}

MODULE_IMPORT_NS("DMA_BUF");
